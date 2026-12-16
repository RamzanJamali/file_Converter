#include "parsers/PdfParser.hpp"

#include "ocr/OcrService.hpp"
#include "util/PdfiumInit.hpp"

#include <fpdf_doc.h>
#include <fpdf_edit.h>
#include <fpdf_text.h>
#include <leptonica/allheaders.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

// NOTE: NOMINMAX is defined in util/PdfiumInit.hpp before it includes
// <fpdfview.h> (which pulls in windows.h); this translation unit
// includes PdfiumInit.hpp above, before the other PDFium headers.

namespace fc {
namespace {

// ---------------------------------------------------------------------------
// Small string helpers
// ---------------------------------------------------------------------------

void appendUtf8(std::string& out, std::uint32_t cp)
{
    // Surrogates and out-of-range values become U+FFFD.
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        cp = 0xFFFD;
    }
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string utf8Of(std::uint32_t cp)
{
    std::string out;
    appendUtf8(out, cp);
    return out;
}

std::string lowerCopy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool containsCI(const std::string& haystack, const std::string& needle)
{
    return lowerCopy(haystack).find(lowerCopy(needle)) != std::string::npos;
}

bool endsWithCI(const std::string& s, const std::string& suffix)
{
    if (suffix.size() > s.size()) return false;
    return lowerCopy(s.substr(s.size() - suffix.size())) == lowerCopy(suffix);
}

bool isSpaceCp(std::uint32_t cp)
{
    return cp == 32 || cp == 9;
}

// Font family cleanup: drop a subset prefix ("ABCDEF+Arial" -> "Arial")
// and strip trailing style suffixes ("Arial-Bold" -> "Arial"). The raw
// name is used (unstripped) for Bold/Italic detection by the caller.
std::string cleanFontFamily(const std::string& rawName)
{
    std::string name = rawName;
    const std::size_t plus = name.find('+');
    if (plus != std::string::npos && plus > 0 && plus < name.size() - 1) {
        name = name.substr(plus + 1);
    }
    static const char* const kSuffixes[] = {
        "-BoldItalic", "-ItalicBold", "-Bold", "-Italic", "-Oblique",
        ",BoldItalic", ",ItalicBold", ",Bold", ",Italic", ",Oblique"};
    bool stripped = true;
    while (stripped) {
        stripped = false;
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
            name.pop_back();
        }
        for (const char* suffix : kSuffixes) {
            const std::string suf(suffix);
            if (name.size() > suf.size() && endsWithCI(name, suf)) {
                name.resize(name.size() - suf.size());
                stripped = true;
                break;
            }
        }
    }
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
        name.pop_back();
    }
    return name;
}

double medianOf(std::vector<double> values, double fallback)
{
    if (values.empty()) return fallback;
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    if (n % 2 == 1) return values[n / 2];
    return (values[n / 2 - 1] + values[n / 2]) * 0.5;
}

// ---------------------------------------------------------------------------
// Raw extraction model (filled from PDFium, no PDFium pointers retained)
// ---------------------------------------------------------------------------

struct CharInfo {
    std::uint32_t cp = 0;   // unicode codepoint; '\n' marks a line break
    std::string text;       // UTF-8 encoding of cp
    RunStyle style;
    double originX = 0;
    double originY = 0;
    double x0 = 0;
    double y0 = 0;
    double x1 = 0;
    double y1 = 0;
    bool lineBreak = false;
};

struct Fragment {
    std::vector<CharInfo> chars;
    std::size_t seq = 0; // synthesized block order index on the page
    double x0 = 0;
    double y0 = 0;
    double x1 = 0;
    double y1 = 0;

    double yCenter() const { return (y0 + y1) * 0.5; }
    double height() const { return std::max(0.0, y1 - y0); }
};

struct RawImage {
    ImageBlock block;
    std::size_t seq = 0;
    double y0 = 0;
    double x0 = 0;
};

struct RawPage {
    double mbX0 = 0;
    double mbY0 = 0;
    double mbW = 0;
    double mbH = 0;
    std::vector<Fragment> fragments;
    std::vector<RawImage> images;
    std::size_t textCharCount = 0;
    // Set when the page had zero text characters: single page render
    // (150 dpi, or the OCR dpi when OCR is enabled for scanned pages).
    bool hasPageRender = false;
    ImageBlock pageRender;
    // Phase 3E1b: OCR paragraphs for a scanned page (source == OCR),
    // appended after pageRender by assemblePage. Empty when OCR is
    // gated off, cancelled, or failed (failure is swallowed: the
    // page-image block alone is the documented fallback).
    std::vector<Paragraph> ocrParagraphs;
};

// Style facts read from the embedded font program itself (OS/2
// table): usWeightClass and the fsSelection italic bit. This is
// needed because PDF dictionaries are not reliable style signals --
// e.g. PdfRenderer writes every font as /BaseFont /Font with
// /Flags 4 and no /FontWeight, so PDFium reports name "Font" and
// weight 400 for bold and regular faces alike, while the embedded
// programs differ (usWeightClass 700 vs 400; probe-verified). The
// previous extractor got this from the loaded face's weight, which
// is the same underlying signal.
struct EmbeddedFontInfo {
    std::string family;
    int weightClass = 0;
    bool italic = false;
    bool haveData = false;
};

EmbeddedFontInfo inspectEmbeddedFont(FPDF_FONT font)
{
    EmbeddedFontInfo info;
    if (font == nullptr) return info;
    const std::size_t famNeed = FPDFFont_GetFamilyName(font, nullptr, 0);
    if (famNeed > 0) {
        std::vector<char> buf(famNeed, '\0');
        const std::size_t got = FPDFFont_GetFamilyName(font, buf.data(), famNeed);
        if (got > 0) info.family.assign(buf.data(), got - 1);
    }
    std::size_t need = 0;
    if (!FPDFFont_GetFontData(font, nullptr, 0, &need) || need <= 12) {
        return info;
    }
    std::vector<unsigned char> data(need, 0);
    std::size_t got = 0;
    if (!FPDFFont_GetFontData(font, data.data(), need, &got) || got <= 12) {
        return info;
    }
    const auto be16 = [&data](std::size_t off) -> unsigned int {
        return (static_cast<unsigned int>(data[off]) << 8) | data[off + 1];
    };
    const auto be32 = [&data](std::size_t off) -> std::uint32_t {
        return (static_cast<std::uint32_t>(data[off]) << 24) |
               (static_cast<std::uint32_t>(data[off + 1]) << 16) |
               (static_cast<std::uint32_t>(data[off + 2]) << 8) |
               static_cast<std::uint32_t>(data[off + 3]);
    };
    std::size_t faceOff = 0;
    if (data[0] == 't' && data[1] == 't' && data[2] == 'c' && data[3] == 'f') {
        if (got < 12) return info;
        faceOff = be32(8); // first face in the collection
    }
    if (faceOff + 12 > got) return info;
    const unsigned int numTables = be16(faceOff + 4);
    for (unsigned int t = 0; t < numTables; ++t) {
        const std::size_t rec = faceOff + 12 + static_cast<std::size_t>(t) * 16;
        if (rec + 16 > got) break;
        if (data[rec] != 'O' || data[rec + 1] != 'S' || data[rec + 2] != '/' ||
            data[rec + 3] != '2') {
            continue;
        }
        const std::size_t off = be32(rec + 8);
        const std::size_t len = be32(rec + 12);
        if (off + 64 <= got && len >= 64) {
            info.weightClass = static_cast<int>(be16(off + 4));
            info.italic = (be16(off + 62) & 1) != 0; // fsSelection bit 0
            info.haveData = true;
        }
        break;
    }
    return info;
}

RunStyle styleFromChar(FPDF_TEXTPAGE textPage, int index,
                       std::unordered_map<FPDF_FONT, EmbeddedFontInfo>& fontCache)
{
    RunStyle style;
    // Font name (UTF-8, length returned includes the trailing NUL)
    // and PDF font-descriptor flags, via two-call sizing.
    // Descriptor flag bits (PDF 1.7 section 5.7.1): bit 2 (value 2)
    // is Italic, bit 18 (value 262144) is ForceBold. The name remains
    // a Bold/Italic signal for conventionally named fonts (spike:
    // Helvetica and Helvetica-Bold both report weight 0 / flags 32
    // via the text-page APIs), but the embedded program's OS/2
    // weight/italic bits (cached per font object) are authoritative
    // when available -- see EmbeddedFontInfo above.
    std::string rawName;
    int flags = 0;
    const unsigned long need =
        FPDFText_GetFontInfo(textPage, index, nullptr, 0, &flags);
    if (need > 0) {
        std::vector<char> buf(need, '\0');
        const unsigned long got =
            FPDFText_GetFontInfo(textPage, index, buf.data(), need, &flags);
        if (got > 0) {
            rawName.assign(buf.data(), got - 1); // drop the trailing NUL
        }
    }
    EmbeddedFontInfo emb;
    if (FPDF_PAGEOBJECT textObject = FPDFText_GetTextObject(textPage, index)) {
        if (FPDF_FONT font = FPDFTextObj_GetFont(textObject)) {
            auto it = fontCache.find(font);
            if (it == fontCache.end()) {
                it = fontCache.emplace(font, inspectEmbeddedFont(font)).first;
            }
            emb = it->second;
        }
    }
    const bool boldByName = containsCI(rawName, "Bold");
    const bool italicByName =
        containsCI(rawName, "Italic") || containsCI(rawName, "Oblique");
    style.fontFamily =
        cleanFontFamily(!emb.family.empty() ? emb.family : rawName);
    const double size = FPDFText_GetFontSize(textPage, index);
    style.fontSizePt = (size > 0 && std::isfinite(size)) ? size : 11.0;
    style.bold = boldByName || (flags & (1 << 18)) != 0 ||
                 emb.weightClass >= 600;
    style.italic = italicByName || (flags & 2) != 0 || emb.italic;
    // Documented limitation: PDFium exposes no per-character
    // underline/strikethrough information, so both stay false
    // (previously sourced from the old extractor's style flags).
    style.underline = false;
    style.strikethrough = false;
    // Fill color; on failure the default opaque black is kept.
    unsigned int r = 0, g = 0, b = 0, a = 0;
    if (FPDFText_GetFillColor(textPage, index, &r, &g, &b, &a)) {
        const auto clamp255 = [](unsigned int v) {
            return static_cast<std::uint8_t>(v > 255 ? 255 : v);
        };
        style.color.r = clamp255(r);
        style.color.g = clamp255(g);
        style.color.b = clamp255(b);
        style.color.a = a == 0 ? 255 : clamp255(a);
    }
    return style;
}

bool sameStyle(const RunStyle& a, const RunStyle& b)
{
    return a.fontFamily == b.fontFamily &&
           std::fabs(a.fontSizePt - b.fontSizePt) <= 0.01 &&
           a.bold == b.bold && a.italic == b.italic &&
           a.underline == b.underline && a.strikethrough == b.strikethrough &&
           a.color == b.color;
}

// ---------------------------------------------------------------------------
// PDFium handle RAII (FPDF_* handle typedefs are already pointers, so
// the unique_ptr element types are the remove_pointer_t forms).
// ---------------------------------------------------------------------------

using PdfiumDocumentHandle = std::remove_pointer_t<FPDF_DOCUMENT>;
using PdfiumPageHandle = std::remove_pointer_t<FPDF_PAGE>;
using PdfiumTextPageHandle = std::remove_pointer_t<FPDF_TEXTPAGE>;
using PdfiumBitmapHandle = std::remove_pointer_t<FPDF_BITMAP>;

struct PdfiumDocumentDeleter {
    void operator()(PdfiumDocumentHandle* doc) const
    {
        if (doc != nullptr) FPDF_CloseDocument(doc);
    }
};
struct PdfiumPageDeleter {
    void operator()(PdfiumPageHandle* page) const
    {
        if (page != nullptr) FPDF_ClosePage(page);
    }
};
struct PdfiumTextPageDeleter {
    void operator()(PdfiumTextPageHandle* textPage) const
    {
        if (textPage != nullptr) FPDFText_ClosePage(textPage);
    }
};
struct PdfiumBitmapDeleter {
    void operator()(PdfiumBitmapHandle* bitmap) const
    {
        if (bitmap != nullptr) FPDFBitmap_Destroy(bitmap);
    }
};
struct LeptonicaPixDeleter {
    void operator()(Pix* pix) const
    {
        if (pix != nullptr) pixDestroy(&pix);
    }
};

using PdfiumDocumentPtr =
    std::unique_ptr<PdfiumDocumentHandle, PdfiumDocumentDeleter>;
using PdfiumPagePtr = std::unique_ptr<PdfiumPageHandle, PdfiumPageDeleter>;
using PdfiumTextPagePtr =
    std::unique_ptr<PdfiumTextPageHandle, PdfiumTextPageDeleter>;
using PdfiumBitmapPtr =
    std::unique_ptr<PdfiumBitmapHandle, PdfiumBitmapDeleter>;
using LeptonicaPixPtr = std::unique_ptr<Pix, LeptonicaPixDeleter>;

// Convert a PDFium bitmap (Gray/BGR/BGRx/BGRA[+Premul]) to a
// Leptonica 32bpp Pix. Negative stride means bottom-up storage
// (first stored row is the bottom line), mirrored by pointer math.
// Alpha is preserved for BGRA formats, opaque otherwise. Unsupported
// formats fail cleanly (callers treat failure as "skip this image").
LeptonicaPixPtr pdfiumBitmapToPix(FPDF_BITMAP bitmap)
{
    if (bitmap == nullptr) return nullptr;
    const int format = FPDFBitmap_GetFormat(bitmap);
    int bytesPerPixel = 0;
    switch (format) {
        case FPDFBitmap_Gray: bytesPerPixel = 1; break;
        case FPDFBitmap_BGR: bytesPerPixel = 3; break;
        case FPDFBitmap_BGRx:
        case FPDFBitmap_BGRA:
        case FPDFBitmap_BGRA_Premul: bytesPerPixel = 4; break;
        default: return nullptr;
    }
    const int w = FPDFBitmap_GetWidth(bitmap);
    const int h = FPDFBitmap_GetHeight(bitmap);
    const int stride = FPDFBitmap_GetStride(bitmap);
    const auto* buffer =
        static_cast<const unsigned char*>(FPDFBitmap_GetBuffer(bitmap));
    const long long absStride =
        stride < 0 ? -static_cast<long long>(stride) : stride;
    if (w <= 0 || h <= 0 || buffer == nullptr || stride == 0 ||
        absStride < static_cast<long long>(w) * bytesPerPixel) {
        return nullptr;
    }
    LeptonicaPixPtr lpix(pixCreate(w, h, 32));
    if (lpix == nullptr) return nullptr;
    const bool bottomUp = stride < 0;
    const l_int32 wpl = pixGetWpl(lpix.get());
    l_uint32* data = pixGetData(lpix.get());
    for (int y = 0; y < h; ++y) {
        l_uint32* dstRow = data + static_cast<std::size_t>(y) * wpl;
        const unsigned char* srcRow =
            buffer + static_cast<std::size_t>(bottomUp ? (h - 1 - y) : y) *
                         static_cast<std::size_t>(absStride);
        for (int x = 0; x < w; ++x) {
            const unsigned char* px =
                srcRow + static_cast<std::size_t>(x) * bytesPerPixel;
            unsigned char r = 0, g = 0, b = 0, a = 255;
            if (format == FPDFBitmap_Gray) {
                r = g = b = px[0];
            } else {
                b = px[0];
                g = px[1];
                r = px[2];
                if (format == FPDFBitmap_BGRA ||
                    format == FPDFBitmap_BGRA_Premul) {
                    a = px[3];
                }
            }
            dstRow[x] = (static_cast<l_uint32>(r) << 24) |
                        (static_cast<l_uint32>(g) << 16) |
                        (static_cast<l_uint32>(b) << 8) |
                        static_cast<l_uint32>(a);
        }
    }
    return lpix;
}

// Encode a PDFium bitmap as PNG bytes via a Leptonica Pix. Callers
// treat failure as "skip this image", never as a hard parse error.
bool bitmapToPngBytes(FPDF_BITMAP bitmap, std::vector<std::uint8_t>& outBytes)
{
    LeptonicaPixPtr pix = pdfiumBitmapToPix(bitmap);
    if (pix == nullptr) return false;
    l_uint8* data = nullptr;
    std::size_t len = 0;
    if (pixWriteMemPng(&data, &len, pix.get(), 0.0f) != 0 ||
        data == nullptr || len == 0) {
        if (data != nullptr) LEPT_FREE(data);
        return false;
    }
    outBytes.assign(data, data + len);
    LEPT_FREE(data);
    return true;
}

// PNG bytes for one embedded image object: prefer the page-context
// rendered bitmap (mask + matrix applied), fall back to the raw
// decoded bitmap. Both are caller-owned and destroyed here.
bool imageObjectToPngBytes(FPDF_DOCUMENT doc, FPDF_PAGE page,
                           FPDF_PAGEOBJECT imageObject,
                           std::vector<std::uint8_t>& outBytes)
{
    PdfiumBitmapPtr bitmap(
        FPDFImageObj_GetRenderedBitmap(doc, page, imageObject));
    if (bitmap == nullptr) {
        bitmap.reset(FPDFImageObj_GetBitmap(imageObject));
    }
    if (bitmap == nullptr) return false;
    return bitmapToPngBytes(bitmap.get(), outBytes);
}

// Render a whole page to PNG bytes at `dpi`: white-filled BGRA
// bitmap at ceil(pagePt * dpi / 72) pixels, rendered in place.
bool renderPageToPngBytes(FPDF_PAGE page, double dpi, double pageWidthPt,
                          double pageHeightPt,
                          std::vector<std::uint8_t>& outBytes)
{
    const int px = std::max(
        1, static_cast<int>(std::ceil(pageWidthPt * dpi / 72.0)));
    const int py = std::max(
        1, static_cast<int>(std::ceil(pageHeightPt * dpi / 72.0)));
    PdfiumBitmapPtr bitmap(FPDFBitmap_Create(px, py, 1));
    if (bitmap == nullptr) return false;
    if (!FPDFBitmap_FillRect(bitmap.get(), 0, 0, px, py, 0xFFFFFFFFu)) {
        return false;
    }
    FPDF_RenderPageBitmap(bitmap.get(), page, 0, 0, px, py, 0, 0);
    return bitmapToPngBytes(bitmap.get(), outBytes);
}

struct ExtractResult {
    bool ok = true;
    std::string error;
};

// 2D affine (PDF convention: x' = a*x + c*y + e, y' = b*x + d*y + f).
struct Affine2D {
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
};

// Composition outer o inner (apply inner first, then outer).
Affine2D composeAffine(const Affine2D& outer, const Affine2D& inner)
{
    Affine2D r;
    r.a = outer.a * inner.a + outer.c * inner.b;
    r.b = outer.b * inner.a + outer.d * inner.b;
    r.c = outer.a * inner.c + outer.c * inner.d;
    r.d = outer.b * inner.c + outer.d * inner.d;
    r.e = outer.a * inner.e + outer.c * inner.f + outer.e;
    r.f = outer.b * inner.e + outer.d * inner.f + outer.f;
    return r;
}

void applyAffine(const Affine2D& m, double x, double y, double& ox, double& oy)
{
    ox = m.a * x + m.c * y + m.e;
    oy = m.b * x + m.d * y + m.f;
}

// Recursively walk page objects collecting embedded images. FORM
// objects recurse into their children with the composed matrix
// (FPDFPageObj_GetBounds on a form child is relative to the form, so
// corners are transformed by the accumulated parent matrix into
// page space; verified against spike/phase5-fixtures/form-image.pdf:
// child bounds [0,0,200,200] under a form translated by (150,250)
// land at page bounds [150,250,350,450]). Bounds are converted from
// PDF coordinates (y-up) to the downstream frame (y-down).
// Images with zero area or no intersection with the page rect are
// skipped, matching the previous behavior.
void collectImageObject(FPDF_DOCUMENT doc, FPDF_PAGE page, FPDF_PAGEOBJECT obj,
                        const Affine2D& parentMatrix, int depth, double pageW,
                        double pageH, const std::string& inputPath, RawPage& raw,
                        std::size_t& nextSeq)
{
    if (obj == nullptr || depth > 20) return;
    const int type = FPDFPageObj_GetType(obj);
    FS_MATRIX fm{};
    Affine2D own;
    if (FPDFPageObj_GetMatrix(obj, &fm)) {
        own = Affine2D{fm.a, fm.b, fm.c, fm.d, fm.e, fm.f};
    }
    const Affine2D composed = composeAffine(parentMatrix, own);
    if (type == FPDF_PAGEOBJ_FORM) {
        const int n = FPDFFormObj_CountObjects(obj);
        for (int i = 0; i < n; ++i) {
            FPDF_PAGEOBJECT child =
                FPDFFormObj_GetObject(obj, static_cast<unsigned long>(i));
            if (child != nullptr) {
                collectImageObject(doc, page, child, composed, depth + 1, pageW,
                                   pageH, inputPath, raw, nextSeq);
            }
        }
        return;
    }
    if (type != FPDF_PAGEOBJ_IMAGE) return;
    FPDF_BOOL active = 1;
    if (FPDFPageObj_GetIsActive(obj, &active) && !active) return;
    float l = 0, b = 0, r = 0, t = 0;
    if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) return;
    const double corners[4][2] = {{l, b}, {r, b}, {l, t}, {r, t}};
    double x0 = 0, y0b = 0, x1 = 0, y1t = 0;
    for (int i = 0; i < 4; ++i) {
        double px = 0, py = 0;
        applyAffine(parentMatrix, corners[i][0], corners[i][1], px, py);
        if (i == 0) {
            x0 = x1 = px;
            y0b = y1t = py;
        } else {
            x0 = std::min(x0, px);
            x1 = std::max(x1, px);
            y0b = std::min(y0b, py);
            y1t = std::max(y1t, py);
        }
    }
    const double w = x1 - x0;
    const double h = y1t - y0b;
    if (!(w > 0) || !(h > 0)) return;
    if (x1 <= 0 || x0 >= pageW || y1t <= 0 || y0b >= pageH) return;
    std::vector<std::uint8_t> png;
    if (!imageObjectToPngBytes(doc, page, obj, png)) return;
    RawImage image;
    image.seq = nextSeq++;
    image.x0 = x0;
    image.y0 = pageH - y1t;
    image.block.sourcePath = inputPath;
    image.block.mimeType = "image/png";
    image.block.bytes = std::move(png);
    image.block.widthPt = w;
    image.block.heightPt = h;
    raw.images.push_back(std::move(image));
}

// Extract one page's raw fragments/images into `raw` (declared by the
// caller before this call). On a PDFium load failure the partially
// filled `raw` is discarded by the caller.
ExtractResult extractPage(FPDF_DOCUMENT doc, int pageNumber,
                          const std::string& inputPath, RawPage& raw,
                          const ConversionContext& convCtx)
{
    // Phase 3E1b OCR gating for scanned pages: only when the caller
    // supplied options with OCR enabled and auto-OCR of scanned PDFs
    // on. Hand-built contexts (options == nullptr) never OCR.
    const OcrOptions* oo =
        (convCtx.options && convCtx.options->ocr.enabled &&
         convCtx.options->ocr.autoOcrScannedPdf)
            ? &convCtx.options->ocr
            : nullptr;
    const double renderDpi = oo ? (oo->dpi > 0 ? oo->dpi : 300) : 150.0;

    ExtractResult result;
    PdfiumPagePtr page(FPDF_LoadPage(doc, pageNumber));
    if (page == nullptr) {
        result.ok = false;
        result.error = "FPDF_LoadPage failed for page " +
                       std::to_string(pageNumber) + " (FPDF_GetLastError()=" +
                       std::to_string(FPDF_GetLastError()) + ")";
        return result;
    }
    const double pageW = static_cast<double>(FPDF_GetPageWidthF(page.get()));
    const double pageH = static_cast<double>(FPDF_GetPageHeightF(page.get()));
    raw.mbX0 = 0;
    raw.mbY0 = 0;
    raw.mbW = pageW;
    raw.mbH = pageH;

    std::size_t blockSeq = 0; // last text block index used (for image seqs)
    constexpr double kPi = 3.14159265358979323846;
    const auto angularDiff = [](double a, double b) {
        double d = std::fmod(std::fabs(a - b), 2.0 * 3.14159265358979323846);
        if (d > 3.14159265358979323846) {
            d = 2.0 * 3.14159265358979323846 - d;
        }
        return d;
    };

    // Text: iterate PDFium characters in index (content) order,
    // skipping generated characters (synthetic line breaks and
    // inter-object spaces). Coordinates are converted from PDFium
    // (y-up, origin bottom-left) to the downstream frame
    // (y-down): origin (x, pageH - y); box (l,r,b,t) ->
    // (l, pageH - t, r, pageH - b).
    {
        PdfiumTextPagePtr textPage(FPDFText_LoadPage(page.get()));
        // Per-page embedded-font inspection cache (font objects are
        // owned by the text page/document during extraction).
        std::unordered_map<FPDF_FONT, EmbeddedFontInfo> fontCache;
        if (textPage != nullptr) {
            const int charCount = FPDFText_CountChars(textPage.get());
            Fragment fragment;
            bool haveFragment = false;
            double prevTheta = 0;
            double prevOriginX = 0;
            double prevOriginY = 0;
            double prevSize = 0;
            bool havePrev = false;

            const auto flushFragment = [&]() {
                if (haveFragment && !fragment.chars.empty()) {
                    fragment.x0 = fragment.chars.front().x0;
                    fragment.y0 = fragment.chars.front().y0;
                    fragment.x1 = fragment.chars.front().x1;
                    fragment.y1 = fragment.chars.front().y1;
                    for (const CharInfo& ci : fragment.chars) {
                        fragment.x0 = std::min(fragment.x0, ci.x0);
                        fragment.y0 = std::min(fragment.y0, ci.y0);
                        fragment.x1 = std::max(fragment.x1, ci.x1);
                        fragment.y1 = std::max(fragment.y1, ci.y1);
                    }
                    raw.fragments.push_back(std::move(fragment));
                }
                fragment = Fragment{};
                haveFragment = false;
            };

            for (int i = 0; i < charCount; ++i) {
                if (FPDFText_IsGenerated(textPage.get(), i) == 1) continue;
                const unsigned int rawCp = FPDFText_GetUnicode(textPage.get(), i);
                if (rawCp == 0) continue; // no unicode mapping at all
                CharInfo ci;
                ci.cp = rawCp;
                if (ci.cp > 0x10FFFF || (ci.cp >= 0xD800 && ci.cp <= 0xDFFF)) {
                    ci.cp = 0xFFFD; // invalid/surrogate -> U+FFFD
                }
                ci.text = utf8Of(ci.cp);
                ci.style = styleFromChar(textPage.get(), i, fontCache);
                const double fontSize = ci.style.fontSizePt;

                double ox = 0, oy = 0;
                const bool hasOrigin =
                    FPDFText_GetCharOrigin(textPage.get(), i, &ox, &oy) != 0;
                const double originX = hasOrigin ? ox : 0.0;
                const double originY = pageH - (hasOrigin ? oy : 0.0);

                // PDFium char angle is clockwise-positive in y-up
                // space; negate into the downstream (CCW-positive) theta.
                float angleRaw = FPDFText_GetCharAngle(textPage.get(), i);
                if (!(angleRaw >= 0)) angleRaw = 0;
                double theta = std::fmod(2.0 * kPi - angleRaw, 2.0 * kPi);
                if (theta < 0) theta += 2.0 * kPi;

                // Box: prefer the loose (cell) box -- the tight ink
                // box is degenerate for spaces and makes line
                // y-centers glyph-content-dependent, unlike the
                // cell quads downstream expects. Fall back to the
                // tight box, then to a synthetic box at the origin.
                double bl = 0, br = 0, bb = 0, bt = 0;
                bool hasBox = false;
                FS_RECTF loose{};
                if (FPDFText_GetLooseCharBox(textPage.get(), i, &loose) != 0) {
                    bl = loose.left;
                    br = loose.right;
                    bb = loose.bottom;
                    bt = loose.top;
                    hasBox = true;
                } else if (FPDFText_GetCharBox(textPage.get(), i, &bl, &br, &bb,
                                               &bt) != 0) {
                    hasBox = true;
                }
                double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
                if (hasBox) {
                    x0 = std::min(bl, br);
                    x1 = std::max(bl, br);
                    y0 = pageH - std::max(bb, bt);
                    y1 = pageH - std::min(bb, bt);
                } else {
                    x0 = x1 = originX;
                    y0 = y1 = originY;
                }
                // Expand degenerate boxes (e.g. spaces from the tight
                // fallback) in the baseline frame rotated by theta:
                // ensure at least 0.8*size above and 0.25*size below
                // the baseline. u = baseline direction, v = glyph-up
                // direction, both in the downstream (y-down) frame.
                {
                    const double ux = std::cos(theta);
                    const double uy = -std::sin(theta);
                    const double vx = -std::sin(theta);
                    const double vy = -std::cos(theta);
                    double umin = 0, umax = 0, vmin = 0, vmax = 0;
                    const double corners[4][2] = {
                        {x0, y0}, {x0, y1}, {x1, y0}, {x1, y1}};
                    for (int c = 0; c < 4; ++c) {
                        const double dx = corners[c][0] - originX;
                        const double dy = corners[c][1] - originY;
                        const double pu = dx * ux + dy * uy;
                        const double pv = dx * vx + dy * vy;
                        if (c == 0) {
                            umin = umax = pu;
                            vmin = vmax = pv;
                        } else {
                            umin = std::min(umin, pu);
                            umax = std::max(umax, pu);
                            vmin = std::min(vmin, pv);
                            vmax = std::max(vmax, pv);
                        }
                    }
                    if (vmax - vmin < 0.5 * fontSize) {
                        vmin = std::min(vmin, -0.25 * fontSize);
                        vmax = std::max(vmax, 0.8 * fontSize);
                        double nx0 = 0, ny0 = 0, nx1 = 0, ny1 = 0;
                        const double us[2] = {umin, umax};
                        const double vs[2] = {vmin, vmax};
                        for (int a = 0; a < 2; ++a) {
                            for (int b2 = 0; b2 < 2; ++b2) {
                                const double px2 =
                                    originX + ux * us[a] + vx * vs[b2];
                                const double py2 =
                                    originY + uy * us[a] + vy * vs[b2];
                                if (a == 0 && b2 == 0) {
                                    nx0 = nx1 = px2;
                                    ny0 = ny1 = py2;
                                } else {
                                    nx0 = std::min(nx0, px2);
                                    nx1 = std::max(nx1, px2);
                                    ny0 = std::min(ny0, py2);
                                    ny1 = std::max(ny1, py2);
                                }
                            }
                        }
                        x0 = nx0;
                        x1 = nx1;
                        y0 = ny0;
                        y1 = ny1;
                    }
                }
                ci.originX = originX;
                ci.originY = originY;
                ci.x0 = x0;
                ci.x1 = x1;
                ci.y0 = y0;
                ci.y1 = y1;

                // Fragment synthesis: break on angle change, baseline
                // jump, or font-size change vs the previous real char.
                // The block sequence (downstream "same block" grouping
                // and reading order) only advances when the break is
                // not a plausible next-line transition (same angle and
                // size, moving down by at most ~3 lines' height, back
                // toward the left margin) -- consecutive lines of a
                // paragraph then share a block, as with the previous extractor blocks.
                if (havePrev) {
                    const bool angleChange = angularDiff(theta, prevTheta) > 0.01;
                    const bool sizeChange =
                        std::fabs(fontSize - prevSize) > 0.01;
                    const bool baselineJump =
                        std::fabs(originY - prevOriginY) > 0.5 * fontSize;
                    if (angleChange || sizeChange || baselineJump) {
                        flushFragment();
                        const bool plausibleNextLine =
                            !angleChange && !sizeChange && originY > prevOriginY &&
                            (originY - prevOriginY) <= 3.0 * fontSize &&
                            originX <= prevOriginX + fontSize;
                        if (!plausibleNextLine) ++blockSeq;
                    }
                }
                if (!haveFragment) {
                    fragment = Fragment{};
                    fragment.seq = blockSeq;
                    haveFragment = true;
                }
                fragment.chars.push_back(std::move(ci));
                ++raw.textCharCount;
                prevTheta = theta;
                prevOriginX = originX;
                prevOriginY = originY;
                prevSize = fontSize;
                havePrev = true;
            }
            flushFragment();
        }
    }

    // Embedded images in page-object (content) order. Their block
    // sequences follow all text blocks on the page: downstream sorts
    // primarily by seq, so text/images interleave only approximately
    // (the known approximation vs the previous block order).
    {
        std::size_t nextSeq = raw.fragments.empty() ? 0 : blockSeq + 1;
        const int objectCount = FPDFPage_CountObjects(page.get());
        for (int i = 0; i < objectCount; ++i) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page.get(), i);
            if (obj != nullptr) {
                collectImageObject(doc, page.get(), obj, Affine2D{}, 0, pageW,
                                   pageH, inputPath, raw, nextSeq);
            }
        }
    }

    if (raw.textCharCount == 0) {
        // Scanned/textless page: represent the whole page as one
        // rendered image. This replaces the embedded-image blocks
        // collected above. Rendered at renderDpi (150 dpi normally,
        // the OCR dpi when scanned-page OCR is gated on below).
        std::vector<std::uint8_t> png;
        if (renderPageToPngBytes(page.get(), renderDpi, raw.mbW, raw.mbH, png)) {
            raw.pageRender.bytes = std::move(png);
            raw.pageRender.mimeType = "image/png";
            raw.pageRender.sourcePath = inputPath;
            raw.pageRender.widthPt = raw.mbW;
            raw.pageRender.heightPt = raw.mbH;
            raw.hasPageRender = true;
        }
    }
    // Page/text-page/image handles close here via RAII (page render
    // above already consumed the page handle).

    // Phase 3E1b: OCR the rendered page image. The page ImageBlock
    // is always kept as the fallback; OCR paragraphs are appended
    // after it by assemblePage. Any OCR failure (no engine,
    // undecodable, cancelled mid-recognize) is swallowed --
    // image-only, and the parse still succeeds. A cancellation
    // observed before OCR is likewise honoured by the caller's
    // post-page checks.
    if (result.ok && raw.hasPageRender && oo != nullptr && !convCtx.isCancelled()) {
        std::vector<Paragraph> paras;
        const ConvertResult ocrRes =
            ocrImageToDocument(raw.pageRender.bytes, *oo, convCtx, paras);
        if (ocrRes.ok) {
            raw.ocrParagraphs = std::move(paras);
        }
    }
    return result;
}

std::string utf16LeToUtf8(const unsigned char* bytes, std::size_t byteLen)
{
    std::string out;
    const std::size_t units = byteLen / 2;
    for (std::size_t i = 0; i < units; ++i) {
        const std::uint32_t u =
            static_cast<std::uint32_t>(bytes[2 * i]) |
            (static_cast<std::uint32_t>(bytes[2 * i + 1]) << 8);
        if (u == 0) break;
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < units) {
            const std::uint32_t lo =
                static_cast<std::uint32_t>(bytes[2 * (i + 1)]) |
                (static_cast<std::uint32_t>(bytes[2 * (i + 1) + 1]) << 8);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                appendUtf8(out, 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
                ++i;
                continue;
            }
        }
        // Lone surrogates become U+FFFD inside appendUtf8.
        appendUtf8(out, u);
    }
    return out;
}

// Document metadata tag ("Title", "Author", ...) via FPDF_GetMetaText
// (UTF-16LE buffer, byte length including trailing zeros; two-call
// sizing). Returns empty when the tag is absent.
std::string lookupMetadata(FPDF_DOCUMENT doc, const char* key)
{
    const unsigned long need = FPDF_GetMetaText(doc, key, nullptr, 0);
    if (need == 0) return std::string();
    std::vector<unsigned char> buf(need, 0);
    const unsigned long got = FPDF_GetMetaText(doc, key, buf.data(), need);
    if (got == 0) return std::string();
    return utf16LeToUtf8(buf.data(), got);
}

// ---------------------------------------------------------------------------
// Logical lines: line fragments merged across blocks by baseline
// ---------------------------------------------------------------------------

struct LogicalLine {
    std::vector<CharInfo> chars;        // sorted by originX
    std::vector<std::size_t> blockSeqs; // blocks this line came from
    std::size_t minSeq = std::numeric_limits<std::size_t>::max();
    double x0 = 0;
    double y0 = 0;
    double x1 = 0;
    double y1 = 0;
    double dominantSize = 11.0;

    double yCenter() const { return (y0 + y1) * 0.5; }
    double height() const { return std::max(0.0, y1 - y0); }
    double lineHeight() const
    {
        const double h = height();
        return h > 0 ? h : std::max(dominantSize, 1.0);
    }
};

double dominantSizeOf(const std::vector<CharInfo>& chars)
{
    std::vector<double> sizes;
    sizes.reserve(chars.size());
    for (const CharInfo& ci : chars) {
        if (!ci.lineBreak && !isSpaceCp(ci.cp) && ci.style.fontSizePt > 0) {
            sizes.push_back(ci.style.fontSizePt);
        }
    }
    if (sizes.empty()) {
        for (const CharInfo& ci : chars) {
            if (!ci.lineBreak && ci.style.fontSizePt > 0) {
                sizes.push_back(ci.style.fontSizePt);
            }
        }
    }
    return medianOf(std::move(sizes), 11.0);
}

void finishLine(LogicalLine& line)
{
    std::stable_sort(line.chars.begin(), line.chars.end(),
                     [](const CharInfo& a, const CharInfo& b) {
                         return a.originX < b.originX;
                     });
    line.dominantSize = dominantSizeOf(line.chars);
}

std::vector<LogicalLine> buildLogicalLines(const RawPage& raw)
{
    std::vector<const Fragment*> fragments;
    fragments.reserve(raw.fragments.size());
    for (const Fragment& fragment : raw.fragments) {
        fragments.push_back(&fragment);
    }
    std::sort(fragments.begin(), fragments.end(),
              [](const Fragment* a, const Fragment* b) {
                  if (a->yCenter() != b->yCenter()) return a->yCenter() < b->yCenter();
                  return a->x0 < b->x0;
              });

    std::vector<LogicalLine> lines;
    for (const Fragment* fragment : fragments) {
        bool merge = false;
        if (!lines.empty()) {
            LogicalLine& current = lines.back();
            const double tolerance =
                0.5 * std::max(current.lineHeight(),
                               std::max(fragment->height(), fragment->chars.front().style.fontSizePt));
            merge = std::fabs(fragment->yCenter() - current.yCenter()) < tolerance;
        }
        if (!merge) {
            LogicalLine line;
            line.chars = fragment->chars;
            line.blockSeqs.push_back(fragment->seq);
            line.minSeq = fragment->seq;
            line.x0 = fragment->x0;
            line.y0 = fragment->y0;
            line.x1 = fragment->x1;
            line.y1 = fragment->y1;
            finishLine(line);
            lines.push_back(std::move(line));
        } else {
            LogicalLine& current = lines.back();
            current.chars.insert(current.chars.end(), fragment->chars.begin(),
                                 fragment->chars.end());
            if (std::find(current.blockSeqs.begin(), current.blockSeqs.end(),
                          fragment->seq) == current.blockSeqs.end()) {
                current.blockSeqs.push_back(fragment->seq);
            }
            current.minSeq = std::min(current.minSeq, fragment->seq);
            current.x0 = std::min(current.x0, fragment->x0);
            current.y0 = std::min(current.y0, fragment->y0);
            current.x1 = std::max(current.x1, fragment->x1);
            current.y1 = std::max(current.y1, fragment->y1);
            finishLine(current);
        }
    }
    return lines;
}

// Break centers between consecutive non-space characters whose edge-to-edge
// gap exceeds 18pt. Table columns are inferred from these.
std::vector<double> lineBreakCenters(const LogicalLine& line)
{
    std::vector<double> centers;
    const CharInfo* previous = nullptr;
    for (const CharInfo& ci : line.chars) {
        if (isSpaceCp(ci.cp)) continue;
        if (previous != nullptr && ci.x0 - previous->x1 > 18.0) {
            centers.push_back((previous->x1 + ci.x0) * 0.5);
        }
        previous = &ci;
    }
    return centers;
}

// Insert a synthetic space where the edge-to-edge gap between consecutive
// non-space characters exceeds 0.6 * font size (separate text operations
// for separate words carry no space glyph). Edge-to-edge is used rather
// than origin-to-origin because wide glyphs (w, m) have advances above
// 0.6em, which would splice false spaces into words such as "boldword".
std::vector<CharInfo> withInsertedSpaces(const std::vector<CharInfo>& chars)
{
    std::vector<CharInfo> out;
    out.reserve(chars.size() + 4);
    for (std::size_t i = 0; i < chars.size(); ++i) {
        if (i > 0) {
            const CharInfo& previous = chars[i - 1];
            const CharInfo& current = chars[i];
            const double size = previous.style.fontSizePt > 0 ? previous.style.fontSizePt : 11.0;
            if (!isSpaceCp(previous.cp) && !isSpaceCp(current.cp) &&
                previous.cp != '-' &&
                current.originX >= previous.originX &&
                current.x0 - previous.x1 > 0.6 * size) {
                CharInfo space = previous;
                space.cp = 32;
                space.text = " ";
                space.originX = (previous.x1 + current.x0) * 0.5;
                space.x0 = space.x1 = space.originX;
                out.push_back(std::move(space));
            }
        }
        out.push_back(chars[i]);
    }
    return out;
}

void trimEdgeSpaces(std::vector<CharInfo>& chars)
{
    std::size_t begin = 0;
    while (begin < chars.size() && isSpaceCp(chars[begin].cp)) ++begin;
    std::size_t end = chars.size();
    while (end > begin && isSpaceCp(chars[end - 1].cp)) --end;
    if (begin > 0 || end < chars.size()) {
        chars.erase(chars.begin() + static_cast<std::ptrdiff_t>(end), chars.end());
        chars.erase(chars.begin(), chars.begin() + static_cast<std::ptrdiff_t>(begin));
    }
}

std::vector<TextRun> runsFromChars(const std::vector<CharInfo>& chars)
{
    std::vector<TextRun> runs;
    for (const CharInfo& ci : chars) {
        if (runs.empty() || !sameStyle(runs.back().style, ci.style)) {
            TextRun run;
            run.text = ci.text;
            run.style = ci.style;
            runs.push_back(std::move(run));
        } else {
            runs.back().text += ci.text;
        }
    }
    return runs;
}

int headingLevelForRatio(double ratio)
{
    if (ratio >= 1.75) return 1;
    if (ratio >= 1.45) return 2;
    if (ratio >= 1.25) return 3;
    if (ratio >= 1.12) return 4;
    return 0;
}

// Detect a list prefix at the start of `chars` (leading spaces already
// trimmed). Returns the number of leading chars to strip (0 = none) and
// sets kind. Bullet: U+2022, U+00B7, '-', '*' followed by a space, then
// all following spaces. Numbered: ^\d{1,3}[.)]\s (digits, '.' or ')',
// whitespace), then following whitespace.
std::size_t stripListPrefix(const std::vector<CharInfo>& chars, ListKind& kind)
{
    kind = ListKind::None;
    if (chars.empty()) return 0;
    const std::uint32_t first = chars[0].cp;
    if ((first == 0x2022 || first == 0x00B7 || first == '-' || first == '*') &&
        chars.size() > 1 && isSpaceCp(chars[1].cp)) {
        std::size_t strip = 1;
        while (strip < chars.size() && isSpaceCp(chars[strip].cp)) ++strip;
        kind = ListKind::Bullet;
        return strip;
    }
    std::size_t digits = 0;
    while (digits < chars.size() && chars[digits].cp >= '0' && chars[digits].cp <= '9') {
        ++digits;
    }
    if (digits >= 1 && digits <= 3 && digits + 1 < chars.size() &&
        (chars[digits].cp == '.' || chars[digits].cp == ')') &&
        isSpaceCp(chars[digits + 1].cp)) {
        std::size_t strip = digits + 1;
        while (strip < chars.size() && isSpaceCp(chars[strip].cp)) ++strip;
        kind = ListKind::Numbered;
        return strip;
    }
    return 0;
}

struct PageGeom {
    double x0 = 0;
    double width = 0;
};

// List kind of a single logical line, from its own prefix (leading
// spaces skipped). Used during paragraph grouping: a line that starts
// a new list item always begins a new paragraph, because consecutive
// list items are drawn tightly and typically land in one block
// (the gap/size rules alone would merge them into one paragraph whose
// single listKind could not represent items of differing kinds).
ListKind lineListKind(const LogicalLine& line)
{
    std::vector<CharInfo> head;
    head.reserve(16);
    for (const CharInfo& ci : line.chars) {
        if (head.empty() && isSpaceCp(ci.cp)) continue;
        head.push_back(ci);
        if (head.size() >= 16) break;
    }
    ListKind kind = ListKind::None;
    stripListPrefix(head, kind);
    return kind;
}

Paragraph paragraphFromLines(const std::vector<const LogicalLine*>& lines,
                             const PageGeom& page, double documentMedian,
                             double contentMinX0)
{
    std::vector<CharInfo> chars;
    for (std::size_t li = 0; li < lines.size(); ++li) {
        if (li > 0) {
            CharInfo breakMark;
            breakMark.cp = '\n';
            breakMark.text = "\n";
            breakMark.lineBreak = true;
            // Style of the previous line's last char so the '\n' merges
            // into the previous run; fall back to this line's first char.
            const LogicalLine& previous = *lines[li - 1];
            const LogicalLine& current = *lines[li];
            if (!previous.chars.empty()) {
                breakMark.style = previous.chars.back().style;
            } else if (!current.chars.empty()) {
                breakMark.style = current.chars.front().style;
            }
            chars.push_back(std::move(breakMark));
        }
        std::vector<CharInfo> lineChars = withInsertedSpaces(lines[li]->chars);
        chars.insert(chars.end(), lineChars.begin(), lineChars.end());
    }
    trimEdgeSpaces(chars);

    Paragraph paragraph;
    paragraph.source = TextSource::Native;

    ListKind listKind = ListKind::None;
    const std::size_t strip = stripListPrefix(chars, listKind);
    if (strip > 0) {
        chars.erase(chars.begin(), chars.begin() + static_cast<std::ptrdiff_t>(strip));
        trimEdgeSpaces(chars);
        paragraph.listKind = listKind;
    }

    double blockX0 = lines.front()->x0;
    double blockX1 = lines.front()->x1;
    for (const LogicalLine* line : lines) {
        blockX0 = std::min(blockX0, line->x0);
        blockX1 = std::max(blockX1, line->x1);
    }
    if (paragraph.listKind != ListKind::None) {
        const double indent = blockX0 - contentMinX0;
        int level = static_cast<int>(indent / 20.0);
        level = std::max(0, std::min(4, level));
        paragraph.listLevel = level;
    }

    const double medianSize = dominantSizeOf(chars);
    const double ratio = medianSize / (documentMedian > 0 ? documentMedian : 11.0);
    paragraph.headingLevel = headingLevelForRatio(ratio);

    // Line spacing (Phase B1 D4): median consecutive-line pitch
    // (line y-center diffs) over the dominant size, for paragraphs
    // with at least 3 lines. 0 leaves the renderer default (1.2x).
    if (lines.size() >= 3 && medianSize > 0) {
        std::vector<double> pitches;
        for (std::size_t li = 1; li < lines.size(); ++li) {
            const double pitch = lines[li]->yCenter() - lines[li - 1]->yCenter();
            if (pitch > 0) pitches.push_back(pitch);
        }
        if (pitches.size() >= 2) {
            const double medianPitch = medianOf(pitches, 0.0);
            if (medianPitch > 0) {
                paragraph.lineSpacing =
                    std::max(1.0, std::min(2.0, medianPitch / medianSize));
            }
        }
    }

    const double blockWidth = blockX1 - blockX0;
    const double pageCenterX = page.x0 + page.width * 0.5;
    // Same-left-edge guard: lines sharing a common left edge are
    // left-aligned even when the block happens to be centered by
    // symmetric margins (full-width margin-to-margin text) -- the
    // center-proximity test alone false-positives on those.
    double minLineX0 = lines.front()->x0;
    double maxLineX0 = lines.front()->x0;
    for (const LogicalLine* line : lines) {
        minLineX0 = std::min(minLineX0, line->x0);
        maxLineX0 = std::max(maxLineX0, line->x0);
    }
    const double leftTol = std::max(2.0, 0.2 * (documentMedian > 0 ? documentMedian : 11.0));
    const bool sameLeftEdge = (maxLineX0 - minLineX0) <= leftTol;
    if (!sameLeftEdge && blockWidth <= 0.65 * page.width &&
        std::fabs((blockX0 + blockX1) * 0.5 - pageCenterX) <= page.width * 0.04) {
        paragraph.alignment = Alignment::Center;
    } else if (sameLeftEdge && [&]() {
                   // Right-edge spread over all lines except a
                   // possibly short last line (justified paragraphs).
                   double lo = lines.front()->x1;
                   double hi = lo;
                   const std::size_t upto =
                       lines.size() > 1 ? lines.size() - 1 : lines.size();
                   for (std::size_t li = 0; li < upto; ++li) {
                       lo = std::min(lo, lines[li]->x1);
                       hi = std::max(hi, lines[li]->x1);
                   }
                   const double rightTol =
                       std::max(3.0, 0.3 * (documentMedian > 0 ? documentMedian : 11.0));
                   return (hi - lo) <= rightTol;
               }()) {
        // Symmetric guard (Phase B1): full-width text sharing both
        // edges is justified, not right-aligned -- the Right test
        // below would otherwise fire on margin-to-margin lines
        // whose last lines must start at the left margin.
        paragraph.alignment = Alignment::Justify;
    } else {
        std::size_t rightAligned = 0;
        for (const LogicalLine* line : lines) {
            if (blockX1 - line->x1 <= 2.0) ++rightAligned;
        }
        // Phase B2: a wide block whose lines share a left edge is
        // never Right (left-aligned/justified full-width text whose
        // right edges merely end near the margin); genuine right
        // alignment has varying left edges.
        if (!(sameLeftEdge && blockWidth > 0.5 * page.width) && rightAligned * 2 > lines.size() &&
            blockX1 > page.x0 + 0.75 * page.width) {
            paragraph.alignment = Alignment::Right;
        }
    }

    paragraph.runs = runsFromChars(chars);
    return paragraph;
}

// ---------------------------------------------------------------------------
// Table detection (gap-based, on logical lines)
// ---------------------------------------------------------------------------

struct FoundTable {
    Table table;
    std::size_t minSeq = 0;
    double y0 = 0;
    double x0 = 0;
};

Paragraph cellParagraphFromChars(std::vector<CharInfo> chars)
{
    std::vector<CharInfo> spaced = withInsertedSpaces(chars);
    trimEdgeSpaces(spaced);
    Paragraph paragraph;
    paragraph.source = TextSource::Native;
    paragraph.runs = runsFromChars(spaced);
    return paragraph;
}

// Scan `lines` (geometric order) for runs of >=2 consecutive lines that
// share wide char-gap breaks (see lineBreakCenters). Supported break
// centers (present in >=60% of the run's lines, tolerance +/-8pt) split
// each line into cells by character origin. Consumed lines are flagged.
std::vector<FoundTable> detectTables(const std::vector<LogicalLine>& lines,
                                     std::vector<char>& consumed)
{
    std::vector<FoundTable> tables;
    const std::size_t n = lines.size();
    std::size_t i = 0;
    while (i < n) {
        if (consumed[i] || lineBreakCenters(lines[i]).empty()) {
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        while (j < n && !consumed[j] && !lineBreakCenters(lines[j]).empty()) {
            const double gap = lines[j].y0 - lines[j - 1].y1;
            if (gap > 2.5 * lines[j - 1].lineHeight()) break;
            ++j;
        }
        const std::size_t count = j - i;
        if (count < 2) {
            ++i;
            continue;
        }
        // Cluster break centers across the run (tolerance +/-8pt around
        // the running cluster mean); keep centers supported by >=60% of
        // the lines and at least 2 lines.
        std::vector<double> all;
        for (std::size_t k = i; k < j; ++k) {
            const std::vector<double> centers = lineBreakCenters(lines[k]);
            all.insert(all.end(), centers.begin(), centers.end());
        }
        std::sort(all.begin(), all.end());
        std::vector<double> supported;
        std::size_t clusterBegin = 0;
        for (std::size_t k = 1; k <= all.size(); ++k) {
            double mean = 0;
            if (k < all.size()) {
                // Running mean of the open cluster [clusterBegin, k).
                double sum = 0;
                for (std::size_t m = clusterBegin; m < k; ++m) sum += all[m];
                mean = sum / static_cast<double>(k - clusterBegin);
            }
            const bool clusterEnds =
                k == all.size() || std::fabs(all[k] - mean) > 8.0;
            if (clusterEnds) {
                double sum = 0;
                for (std::size_t m = clusterBegin; m < k; ++m) sum += all[m];
                const double center = sum / static_cast<double>(k - clusterBegin);
                std::size_t supportLines = 0;
                for (std::size_t r = i; r < j; ++r) {
                    for (const double c : lineBreakCenters(lines[r])) {
                        if (std::fabs(c - center) <= 8.0) {
                            ++supportLines;
                            break;
                        }
                    }
                }
                if (supportLines >= 2 && supportLines * 5 >= count * 3) {
                    supported.push_back(center);
                }
                clusterBegin = k;
            }
        }
        if (supported.empty()) {
            ++i; // retry from the next line; subgroups may still qualify
            continue;
        }
        std::sort(supported.begin(), supported.end());

        FoundTable found;
        found.minSeq = lines[i].minSeq;
        found.y0 = lines[i].y0;
        found.x0 = lines[i].x0;
        double groupX0 = lines[i].x0;
        double groupX1 = lines[i].x1;
        for (std::size_t k = i; k < j; ++k) {
            found.minSeq = std::min(found.minSeq, lines[k].minSeq);
            found.y0 = std::min(found.y0, lines[k].y0);
            found.x0 = std::min(found.x0, lines[k].x0);
            groupX0 = std::min(groupX0, lines[k].x0);
            groupX1 = std::max(groupX1, lines[k].x1);
        }

        const std::size_t nCols = supported.size() + 1;
        for (std::size_t k = i; k < j; ++k) {
            std::vector<std::vector<CharInfo>> cellChars(nCols);
            for (const CharInfo& ci : lines[k].chars) {
                std::size_t col = 0;
                while (col < supported.size() && ci.originX >= supported[col]) ++col;
                cellChars[col].push_back(ci);
            }
            std::vector<TableCell> row;
            row.reserve(nCols);
            for (std::vector<CharInfo>& chars : cellChars) {
                TableCell cell;
                cell.paragraphs.push_back(cellParagraphFromChars(std::move(chars)));
                row.push_back(std::move(cell));
            }
            found.table.rows.push_back(std::move(row));
        }

        std::vector<double> edges;
        edges.push_back(groupX0);
        edges.insert(edges.end(), supported.begin(), supported.end());
        edges.push_back(groupX1);
        bool widthsOk = edges.size() == nCols + 1;
        for (std::size_t e = 1; widthsOk && e < edges.size(); ++e) {
            if (edges[e] - edges[e - 1] <= 0) widthsOk = false;
        }
        if (widthsOk) {
            for (std::size_t e = 1; e < edges.size(); ++e) {
                found.table.columnWidthsPt.push_back(edges[e] - edges[e - 1]);
            }
        } else {
            const double each = (groupX1 - groupX0) / static_cast<double>(nCols);
            found.table.columnWidthsPt.assign(nCols, each);
        }
        found.table.hasHeaderRow = false;

        for (std::size_t k = i; k < j; ++k) consumed[k] = 1;
        tables.push_back(std::move(found));
        i = j;
    }
    return tables;
}

// ---------------------------------------------------------------------------
// Page assembly
// ---------------------------------------------------------------------------

struct EmitItem {
    Block block;
    std::size_t seq = 0;
    double y0 = 0;
    double x0 = 0;
};

Section assemblePage(const RawPage& raw, double documentMedian)
{
    Section section;
    section.page.kind = PageKind::Custom;
    section.page.widthPt = raw.mbW;
    section.page.heightPt = raw.mbH;
    section.page.marginTopPt = 0;
    section.page.marginRightPt = 0;
    section.page.marginBottomPt = 0;
    section.page.marginLeftPt = 0;

    if (raw.hasPageRender) {
        // Scanned page: the page image always comes first (fallback),
        // followed by any OCR paragraphs recognized from it (3E1b).
        section.blocks.push_back(Block(raw.pageRender));
        for (const Paragraph& para : raw.ocrParagraphs) {
            section.blocks.push_back(Block(para));
        }
        return section;
    }

    std::vector<LogicalLine> lines = buildLogicalLines(raw);
    std::sort(lines.begin(), lines.end(), [](const LogicalLine& a, const LogicalLine& b) {
        if (a.yCenter() != b.yCenter()) return a.yCenter() < b.yCenter();
        return a.x0 < b.x0;
    });

    double contentMinX0 = raw.mbX0;
    if (!lines.empty()) {
        contentMinX0 = lines.front().x0;
        for (const LogicalLine& line : lines) {
            contentMinX0 = std::min(contentMinX0, line.x0);
        }
    }
    const PageGeom pageGeom{raw.mbX0, raw.mbW};

    std::vector<char> consumed(lines.size(), 0);
    const std::vector<FoundTable> tables = detectTables(lines, consumed);

    std::vector<EmitItem> items;
    for (const FoundTable& found : tables) {
        EmitItem item;
        item.block = Block(found.table);
        item.seq = found.minSeq;
        item.y0 = found.y0;
        item.x0 = found.x0;
        items.push_back(std::move(item));
    }
    for (const RawImage& image : raw.images) {
        EmitItem item;
        item.block = Block(image.block);
        item.seq = image.seq;
        item.y0 = image.y0;
        item.x0 = image.x0;
        items.push_back(std::move(item));
    }

    // Paragraph grouping over the remaining logical lines (geometric
    // order): split on block discontinuity, on a line gap greater
    // than 1.5x the previous line height, or on a dominant-size change
    // by a ratio greater than 1.25 between consecutive lines.
    //
    // Phase B1 D3: pitch-relative breaks. Median consecutive-line
    // pitch (y-center diffs at similar dominant size) characterizes
    // normal line spacing on this page; a pitch well above the
    // median (and above median+2pt) marks a paragraph break even
    // when the absolute gap stays under 1.5x line height (loose-box
    // heights understate the true pitch). The excess pitch becomes
    // the new paragraph's spaceBeforePt.
    double medianPitch = 0;
    {
        std::vector<double> diffs;
        for (std::size_t li = 1; li < lines.size(); ++li) {
            const double ratio =
                std::max(lines[li].dominantSize, lines[li - 1].dominantSize) /
                std::max(1.0, std::min(lines[li].dominantSize, lines[li - 1].dominantSize));
            if (ratio <= 1.25) {
                const double d = lines[li].yCenter() - lines[li - 1].yCenter();
                if (d > 0) diffs.push_back(d);
            }
        }
        if (diffs.size() >= 3) medianPitch = medianOf(diffs, 0.0);
    }

    std::vector<const LogicalLine*> current;
    std::set<std::size_t> currentSeqs;
    double currentSpaceBefore = 0; // spaceBefore for the group being accumulated
    auto flushParagraph = [&]() {
        if (current.empty()) return;
        Paragraph paragraph = paragraphFromLines(current, pageGeom, documentMedian, contentMinX0);
        paragraph.spaceBeforePt = currentSpaceBefore;
        if (!paragraph.runs.empty()) {
            EmitItem item;
            item.seq = current.front()->minSeq;
            item.y0 = current.front()->y0;
            item.x0 = current.front()->x0;
            for (const LogicalLine* line : current) {
                item.seq = std::min(item.seq, line->minSeq);
                item.y0 = std::min(item.y0, line->y0);
                item.x0 = std::min(item.x0, line->x0);
            }
            item.block = Block(std::move(paragraph));
            items.push_back(std::move(item));
        }
        current.clear();
        currentSeqs.clear();
    };

    for (std::size_t li = 0; li < lines.size(); ++li) {
        if (consumed[li]) continue;
        const LogicalLine& line = lines[li];
        if (!current.empty()) {
            const LogicalLine& previous = *current.back();
            bool sameBlock = false;
            for (const std::size_t seq : line.blockSeqs) {
                if (currentSeqs.count(seq) != 0) sameBlock = true;
            }
            const double gap = line.y0 - previous.y1;
            const double ratio = std::max(line.dominantSize, previous.dominantSize) /
                                 std::max(1.0, std::min(line.dominantSize, previous.dominantSize));
            // A line carrying its own bullet/numbering prefix starts a
            // new list-item paragraph (see lineListKind).
            const bool startsListItem = lineListKind(line) != ListKind::None;
            const double pitch = line.yCenter() - previous.yCenter();
            const bool pitchBreak = medianPitch > 0 && pitch > medianPitch * 1.35 &&
                                    pitch > medianPitch + 2.0;
            if (!sameBlock || startsListItem || gap > 1.5 * previous.lineHeight() ||
                ratio > 1.25 || pitchBreak) {
                const double sp =
                    pitchBreak ? std::max(0.0, std::min(40.0, pitch - medianPitch)) : 0.0;
                flushParagraph();
                currentSpaceBefore = sp;
            }
        }
        current.push_back(&line);
        for (const std::size_t seq : line.blockSeqs) currentSeqs.insert(seq);
    }
    flushParagraph();

    // Reading order = block order (items carry the sequence of
    // their first block); y/x break ties.
    std::stable_sort(items.begin(), items.end(), [](const EmitItem& a, const EmitItem& b) {
        if (a.seq != b.seq) return a.seq < b.seq;
        if (a.y0 != b.y0) return a.y0 < b.y0;
        return a.x0 < b.x0;
    });
    for (EmitItem& item : items) {
        section.blocks.push_back(std::move(item.block));
    }
    return section;
}

// Phase B1 D2a: derive a document-level text frame from all
// text-bearing pages' fragment boxes and apply it as section
// margins (assemblePage leaves margins 0). Left/right/bottom edges
// span all text pages; the top edge comes from the first text page.
// Each margin is clamped to [0, 35% of the page dimension]; a frame
// narrower than 30% of the page width is treated as sparse/weird
// data and leaves margins at 0 (the renderer then falls back to
// options margins). Image-only/scanned sections keep 0 margins.
void applyDocumentTextFrame(const std::vector<RawPage>& pages,
                            std::vector<Section>& sections)
{
    bool haveText = false;
    bool seenFirstTextPage = false;
    double leftEdge = 0, rightEdge = 0, topEdge = 0, bottomEdge = 0;
    double firstPageW = 0;
    for (const RawPage& page : pages) {
        if (page.hasPageRender || page.fragments.empty()) continue;
        const bool isFirstTextPage = !seenFirstTextPage;
        if (isFirstTextPage) {
            seenFirstTextPage = true;
            firstPageW = page.mbW;
        }
        for (const Fragment& fragment : page.fragments) {
            if (!haveText) {
                leftEdge = fragment.x0;
                rightEdge = fragment.x1;
                topEdge = fragment.y0;
                bottomEdge = fragment.y1;
                haveText = true;
                continue;
            }
            leftEdge = std::min(leftEdge, fragment.x0);
            rightEdge = std::max(rightEdge, fragment.x1);
            bottomEdge = std::max(bottomEdge, fragment.y1);
            if (isFirstTextPage) topEdge = std::min(topEdge, fragment.y0);
        }
    }
    if (!haveText || firstPageW <= 0) return;
    if (rightEdge - leftEdge < 0.3 * firstPageW) return;

    const auto clampMargin = [](double v, double dim) {
        return std::max(0.0, std::min(v, 0.35 * dim));
    };
    const std::size_t n = std::min(pages.size(), sections.size());
    for (std::size_t i = 0; i < n; ++i) {
        const RawPage& page = pages[i];
        if (page.hasPageRender || page.fragments.empty()) continue;
        Section& section = sections[i];
        section.page.marginLeftPt = clampMargin(leftEdge - page.mbX0, page.mbW);
        section.page.marginRightPt =
            clampMargin(page.mbX0 + page.mbW - rightEdge, page.mbW);
        section.page.marginTopPt = clampMargin(topEdge - page.mbY0, page.mbH);
        section.page.marginBottomPt =
            clampMargin(page.mbY0 + page.mbH - bottomEdge, page.mbH);
    }
}

} // namespace

ConvertResult PdfParser::parse(const std::string& inputPath, Document& out,
                               const ConversionContext& ctx)
{
    Document parsed;
    std::string errorMessage;
    bool cancelled = false;
    bool passwordProtected = false;
    bool pdfiumError = false;

    ensurePdfiumInitialized();

    // Open flow: empty password first (covers unprotected and
    // empty-user-password files). On FPDF_ERR_PASSWORD, try the
    // caller-provided password (ctx.password, plumbed from
    // ConversionJob by ConvertService); both the user and the owner
    // password open the document (verified against
    // spike/golden/encrypted.pdf: secret123 and owner123 both load).
    PdfiumDocumentPtr doc(FPDF_LoadDocument(inputPath.c_str(), ""));
    if (doc == nullptr) {
        const unsigned long lastError = FPDF_GetLastError();
        if (lastError == FPDF_ERR_PASSWORD) {
            if (!ctx.password.empty()) {
                doc.reset(FPDF_LoadDocument(inputPath.c_str(),
                                            ctx.password.c_str()));
            }
            if (doc == nullptr) {
                passwordProtected = true;
            }
        } else {
            pdfiumError = true;
            errorMessage = "FPDF_LoadDocument failed (FPDF_GetLastError()=" +
                           std::to_string(lastError) + ")";
        }
    }

    int pageCount = 0;
    std::vector<RawPage> pages;
    std::vector<double> sizeSamples;
    if (doc != nullptr && !passwordProtected) {
        parsed.title = lookupMetadata(doc.get(), "Title");
        parsed.author = lookupMetadata(doc.get(), "Author");
        pageCount = FPDF_GetPageCount(doc.get());
    }

    for (int p = 0; !passwordProtected && !pdfiumError && !cancelled &&
                    p < pageCount; ++p) {
        if (ctx.isCancelled()) {
            cancelled = true;
            break;
        }
        RawPage raw;
        const ExtractResult extracted =
            extractPage(doc.get(), p, inputPath, raw, ctx);
        if (!extracted.ok) {
            pdfiumError = true;
            errorMessage = extracted.error;
            break;
        }
        for (const Fragment& fragment : raw.fragments) {
            if (sizeSamples.size() >= 200000) break;
            for (const CharInfo& ci : fragment.chars) {
                if (sizeSamples.size() >= 200000) break;
                if (ci.style.fontSizePt > 0) sizeSamples.push_back(ci.style.fontSizePt);
            }
        }
        pages.push_back(std::move(raw));

        ConversionJob job;
        job.inputPath = inputPath;
        job.inputFormat = Format::Pdf;
        job.status = JobStatus::Running;
        job.progress = pageCount > 0
                           ? 0.95 * static_cast<double>(p + 1) / static_cast<double>(pageCount)
                           : 1.0;
        ctx.report(job);
    }
    // Document closes here via RAII (all extracted data is copied
    // into RawPages; no PDFium pointers are retained).

    if (passwordProtected) {
        return ConvertResult{
            false, "PDF is password-protected (incorrect or missing password): " + inputPath};
    }
    if (cancelled || ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    if (pdfiumError) {
        return ConvertResult{false, "PDFium error: " + errorMessage};
    }

    const double documentMedian = medianOf(sizeSamples, 11.0);
    for (const RawPage& raw : pages) {
        parsed.sections.push_back(assemblePage(raw, documentMedian));
    }
    applyDocumentTextFrame(pages, parsed.sections);

    ConversionJob job;
    job.inputPath = inputPath;
    job.inputFormat = Format::Pdf;
    job.status = JobStatus::Running;
    job.progress = 1.0;
    ctx.report(job);

    out = std::move(parsed);
    return ConvertResult{true, std::string()};
}


} // namespace fc
