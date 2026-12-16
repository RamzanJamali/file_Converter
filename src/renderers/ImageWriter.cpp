// ImageWriter (Phase 3B4): fc::Document -> PNG/JPEG pages.
//
// Pipeline: PdfRenderer -> unique temporary PDF -> PDFium page
// rasterization (white-filled BGRA bitmap rendered at the requested
// dpi) -> Leptonica 32bpp Pix -> PNG via pixWriteMemPng, or JPEG via
// pixWriteMemJpeg. Page 0 is written to outputPath exactly; later
// pages are written next to it as "<stem>_p<N><ext>".
//
// All PDFium handles (document/page/bitmap) and Leptonica Pixes are
// held by small RAII wrappers below, so every path -- including
// cancellation and mid-loop failure -- closes its handles exactly
// once.
// Note: leptonica prints a "no fmemopen" Info line on stderr from
// pixWriteMem* on Windows -- pre-existing, accepted noise (also seen
// in the existing JPEG tests).

// fpdfview.h pulls in windows.h; keep std::max/std::min usable
// (same guard as PdfRenderer.cpp).
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "renderers/ImageWriter.hpp"

#include "renderers/PdfRenderer.hpp"
#include "util/PdfiumInit.hpp"

#include <fpdf_edit.h> // FPDFPage_GetRotation
#include <fpdfview.h>
#include <leptonica/allheaders.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

namespace fc {
namespace {

bool createParentDirectories(const std::string& outputPath, std::string& error)
{
    const std::filesystem::path parent =
        std::filesystem::path(outputPath).parent_path();
    if (parent.empty()) {
        return true;
    }
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec || !std::filesystem::is_directory(parent, ec)) {
        error = "Cannot create output directory: " + parent.string();
        return false;
    }
    return true;
}

// Unique temporary PDF path in the system temp directory:
// fc_imgw_<counter>_<steady-clock>_<system-clock>_<random>.pdf.
std::filesystem::path makeUniqueTempPdfPath()
{
    static std::atomic<unsigned long long> counter{0};
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return std::filesystem::path();
    }
    for (int attempt = 0; attempt < 100; ++attempt) {
        const unsigned long long n = counter.fetch_add(1);
        const auto steady =
            std::chrono::steady_clock::now().time_since_epoch().count();
        const auto system =
            std::chrono::system_clock::now().time_since_epoch().count();
        unsigned long long rnd = 0;
        try {
            std::random_device rd;
            rnd = (static_cast<unsigned long long>(rd()) << 32) |
                  static_cast<unsigned long long>(rd());
        } catch (...) {
            rnd = 0;
        }
        std::ostringstream oss;
        oss << "fc_imgw_" << n << "_" << static_cast<unsigned long long>(steady)
            << "_" << static_cast<unsigned long long>(system) << "_" << rnd
            << ".pdf";
        const std::filesystem::path candidate = dir / oss.str();
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return std::filesystem::path();
}

// Page 0 -> outputPath exactly; page i > 0 -> same directory with
// the extension replaced by extensionForFormat(fmt) and "_p<i+1>"
// appended to the stem.
std::filesystem::path pageOutputPath(const std::string& outputPath, int pageIndex,
                                     Format fmt)
{
    const std::filesystem::path out(outputPath);
    if (pageIndex == 0) {
        return out;
    }
    std::string ext = extensionForFormat(fmt);
    if (ext.empty()) {
        ext = out.extension().string();
    }
    const std::string name = out.stem().string() + "_p" +
                             std::to_string(pageIndex + 1) + ext;
    return out.parent_path() / name;
}

bool writeBytesFile(const std::filesystem::path& path,
                    const std::vector<std::uint8_t>& bytes, std::string& error)
{
    if (bytes.empty()) {
        error = "Failed to encode image page: " + path.string();
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "Cannot open output file: " + path.string();
        return false;
    }
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        error = "Failed to write output file: " + path.string();
        return false;
    }
    out.close();
    if (!out) {
        error = "Failed to write output file: " + path.string();
        return false;
    }
    return true;
}

void removeFiles(const std::vector<std::filesystem::path>& paths)
{
    std::error_code ec;
    for (const std::filesystem::path& path : paths) {
        std::filesystem::remove(path, ec);
    }
}

// RAII handle wrappers: each PDFium/Leptonica handle is destroyed
// exactly once, on every exit path (incl. break/cancel/failure).
// FPDF_* handle typedefs are already pointers (e.g. FPDF_DOCUMENT
// is fpdf_document_t__*), so the unique_ptr element types are the
// remove_pointer_t forms -- unique_ptr<FPDF_DOCUMENT> would store a
// pointer-to-pointer.
using PdfiumDocumentHandle = std::remove_pointer_t<FPDF_DOCUMENT>;
using PdfiumPageHandle = std::remove_pointer_t<FPDF_PAGE>;
using PdfiumBitmapHandle = std::remove_pointer_t<FPDF_BITMAP>;

struct PdfiumDocumentDeleter {
    void operator()(PdfiumDocumentHandle* doc) const
    {
        if (doc != nullptr) {
            FPDF_CloseDocument(doc);
        }
    }
};
struct PdfiumPageDeleter {
    void operator()(PdfiumPageHandle* page) const
    {
        if (page != nullptr) {
            FPDF_ClosePage(page);
        }
    }
};
struct PdfiumBitmapDeleter {
    void operator()(PdfiumBitmapHandle* bitmap) const
    {
        if (bitmap != nullptr) {
            FPDFBitmap_Destroy(bitmap);
        }
    }
};
struct LeptonicaPixDeleter {
    void operator()(Pix* pix) const
    {
        if (pix != nullptr) {
            pixDestroy(&pix);
        }
    }
};

using PdfiumDocumentPtr =
    std::unique_ptr<PdfiumDocumentHandle, PdfiumDocumentDeleter>;
using PdfiumPagePtr = std::unique_ptr<PdfiumPageHandle, PdfiumPageDeleter>;
using PdfiumBitmapPtr =
    std::unique_ptr<PdfiumBitmapHandle, PdfiumBitmapDeleter>;
using LeptonicaPixPtr = std::unique_ptr<Pix, LeptonicaPixDeleter>;

// Convert a rendered PDFium bitmap to a Leptonica 32bpp Pix (RGBA
// packed: (r<<24)|(g<<16)|(b<<8)|a per pixel). The bitmaps created here
// (FPDFBitmap_Create with alpha=1) are BGRA, 4 bytes/pixel, top line
// first; BGRx (unused 4th byte, treated as opaque) is also accepted.
// Any other format is rejected rather than silently mis-decoded.
// A negative stride means bottom-up storage (first stored row is the
// bottom line), so source rows are mirrored by pointer math.
LeptonicaPixPtr pdfiumBitmapToPix(FPDF_BITMAP bitmap, std::string& error)
{
    if (bitmap == nullptr) {
        error = "PDFium rasterize error: null bitmap";
        return nullptr;
    }
    const int format = FPDFBitmap_GetFormat(bitmap);
    if (format != FPDFBitmap_BGRA && format != FPDFBitmap_BGRx) {
        error = "PDFium rasterize error: unsupported bitmap format " +
                std::to_string(format) + " (expected BGRA/BGRx)";
        return nullptr;
    }
    const int w = FPDFBitmap_GetWidth(bitmap);
    const int h = FPDFBitmap_GetHeight(bitmap);
    const int stride = FPDFBitmap_GetStride(bitmap);
    const auto* buffer =
        static_cast<const unsigned char*>(FPDFBitmap_GetBuffer(bitmap));
    const long long absStride =
        stride < 0 ? -static_cast<long long>(stride) : stride;
    if (w <= 0 || h <= 0 || buffer == nullptr || stride == 0 ||
        absStride < static_cast<long long>(w) * 4) {
        error = "PDFium rasterize error: invalid bitmap";
        return nullptr;
    }

    LeptonicaPixPtr lpix(pixCreate(w, h, 32));
    if (lpix == nullptr) {
        error = "PDFium rasterize error: cannot allocate pix";
        return nullptr;
    }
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
                srcRow + static_cast<std::size_t>(x) * 4;
            const unsigned char alpha =
                format == FPDFBitmap_BGRA ? px[3] : 255;
            // PDFium bytes are B,G,R,A; Leptonica 32bpp is R,G,B,A.
            dstRow[x] = (static_cast<l_uint32>(px[2]) << 24) |
                        (static_cast<l_uint32>(px[1]) << 16) |
                        (static_cast<l_uint32>(px[0]) << 8) |
                        static_cast<l_uint32>(alpha);
        }
    }
    return lpix;
}

// Encode a Pix as PNG (pixWriteMemPng) or JPEG (pixWriteMemJpeg at
// `quality`) memory bytes. Caller keeps ownership of pix.
bool pixToImageBytes(Pix* pix, Format fmt, int quality,
                     std::vector<std::uint8_t>& outBytes, std::string& error)
{
    outBytes.clear();
    if (pix == nullptr) {
        error = "PDFium rasterize error: null pix";
        return false;
    }
    l_uint8* data = nullptr;
    std::size_t len = 0;
    l_ok rc = 0;
    const char* what = nullptr;
    if (fmt == Format::Png) {
        rc = pixWriteMemPng(&data, &len, pix, 0.0f);
        what = "PNG";
    } else {
        rc = pixWriteMemJpeg(&data, &len, pix, quality, 0);
        what = "JPEG";
    }
    if (rc != 0 || data == nullptr || len == 0) {
        if (data != nullptr) {
            LEPT_FREE(data);
        }
        error = std::string("PDFium rasterize error: ") + what +
                " encoding failed";
        return false;
    }
    outBytes.assign(data, data + len);
    LEPT_FREE(data);
    return true;
}

void resolveImageParams(const ConversionOptions& opts, int& dpi, int& quality)
{
    dpi = opts.image.dpi;
    if (dpi <= 0) {
        dpi = 150;
    } else {
        dpi = std::max(36, std::min(1200, dpi));
    }
    quality = opts.image.quality <= 0
                  ? 90
                  : std::max(1, std::min(100, opts.image.quality));
}

// Shared raster core (Phase B3): render every page of the PDF at
// pdfPath to PNG/JPEG files (page 0 -> outputPath, later pages ->
// "<stem>_p<N><ext>"), reporting per-page progress on ctx. Used for
// both the PdfRenderer temp PDF (Document path) and direct source
// PDFs (renderPdfDirectToImages). On cancellation/failure every file
// written by this run is removed. Password handling mirrors
// PdfParser: empty password first, then ctx.password on
// FPDF_ERR_PASSWORD (the unencrypted temp PDF never reaches the
// retry).
ConvertResult rasterizePdfFile(const std::string& pdfPath,
                               const std::string& outputPath, Format fmt, int dpi,
                               int quality, const ConversionContext& ctx)
{
    bool cancelled = false;
    bool failed = false;
    std::string errorMessage;
    std::vector<std::uint8_t> pageBytes;
    std::vector<std::filesystem::path> written;
    ConversionJob job;
    job.outputPath = outputPath;
    job.outputFormat = fmt;
    job.status = JobStatus::Running;

    // PDFium section in its own scope: the document handle is closed
    // (RAII) before any caller-side cleanup of the source file.
    {
        ensurePdfiumInitialized();
        PdfiumDocumentPtr document(FPDF_LoadDocument(pdfPath.c_str(), ""));
        if (document == nullptr) {
            const unsigned long lastError = FPDF_GetLastError();
            if (lastError == FPDF_ERR_PASSWORD) {
                if (!ctx.password.empty()) {
                    document.reset(
                        FPDF_LoadDocument(pdfPath.c_str(), ctx.password.c_str()));
                }
                if (document == nullptr) {
                    return ConvertResult{
                        false,
                        "PDF is password-protected (incorrect or missing password): " +
                            pdfPath};
                }
            } else {
                return ConvertResult{
                    false, "PDFium rasterize error: FPDF_LoadDocument failed "
                           "(FPDF_GetLastError()=" +
                              std::to_string(lastError) + ")"};
            }
        }
        const int pageCount = FPDF_GetPageCount(document.get());
        if (pageCount <= 0) {
            failed = true;
            errorMessage = "PDFium rasterize error: PDF has no pages";
        }
        for (int i = 0; !failed && !cancelled && i < pageCount; ++i) {
            if (ctx.isCancelled()) {
                cancelled = true;
                break;
            }
            pageBytes.clear();

            PdfiumPagePtr page(FPDF_LoadPage(document.get(), i));
            if (page == nullptr) {
                failed = true;
                errorMessage =
                    "PDFium rasterize error: FPDF_LoadPage failed for page " +
                    std::to_string(i) + " (FPDF_GetLastError()=" +
                    std::to_string(FPDF_GetLastError()) + ")";
                break;
            }
            const float wPt = FPDF_GetPageWidthF(page.get());
            const float hPt = FPDF_GetPageHeightF(page.get());
            if (!(wPt > 0.0f) || !(hPt > 0.0f) ||
                !std::isfinite(wPt) || !std::isfinite(hPt)) {
                failed = true;
                errorMessage =
                    "PDFium rasterize error: invalid page size for page " +
                    std::to_string(i);
                break;
            }
            // Page rotation (0/90/180/270 clockwise steps): wPt/hPt
            // from FPDF_GetPageWidthF/HeightF are already
            // rotation-adjusted (verified on a /Rotate 90 fixture:
            // width reports 792 for a 612x792 mediabox), so the pixel
            // size is taken from them directly and the rotation value
            // is passed through to the renderer -- the canonical
            // PDFium usage (cf. pdfium_test). Unrotated pages (all
            // PdfRenderer temp PDFs) are unaffected.
            const int rotation = FPDFPage_GetRotation(page.get());
            // 72 pt = 1 inch; round the pixel size up (min 1px).
            const int px = std::max(
                1, static_cast<int>(std::ceil(wPt * dpi / 72.0)));
            const int py = std::max(
                1, static_cast<int>(std::ceil(hPt * dpi / 72.0)));

            PdfiumBitmapPtr bitmap(FPDFBitmap_Create(px, py, 1));
            if (bitmap == nullptr) {
                failed = true;
                errorMessage =
                    "PDFium rasterize error: cannot create bitmap for page " +
                    std::to_string(i);
                break;
            }
            // White background (opaque 0xFFFFFFFF ARGB), then render
            // the page over it at exactly px x py.
            if (!FPDFBitmap_FillRect(bitmap.get(), 0, 0, px, py,
                                     0xFFFFFFFFu)) {
                failed = true;
                errorMessage =
                    "PDFium rasterize error: cannot fill bitmap for page " +
                    std::to_string(i);
                break;
            }
            FPDF_RenderPageBitmap(bitmap.get(), page.get(), 0, 0, px, py,
                                  rotation, 0);

            LeptonicaPixPtr pix = pdfiumBitmapToPix(bitmap.get(), errorMessage);
            if (pix == nullptr) {
                failed = true;
                break;
            }
            if (!pixToImageBytes(pix.get(), fmt, quality, pageBytes,
                                 errorMessage)) {
                failed = true;
                break;
            }

            const std::filesystem::path outPath =
                pageOutputPath(outputPath, i, fmt);
            // Recorded before writing so a partial file is also
            // cleaned up on failure/cancellation below.
            written.push_back(outPath);
            if (!writeBytesFile(outPath, pageBytes, errorMessage)) {
                failed = true;
                break;
            }

            job.progress = pageCount > 0
                               ? static_cast<double>(i + 1) /
                                     static_cast<double>(pageCount)
                               : 1.0;
            ctx.report(job); // ConversionContext::report guards a null sink
            // page/bitmap/pix RAII handles close at end of iteration.
        }
    }

    if (cancelled || ctx.isCancelled()) {
        removeFiles(written);
        return ConvertResult{false, "Cancelled"};
    }
    if (failed) {
        removeFiles(written);
        return ConvertResult{false, errorMessage.empty()
                                        ? "PDFium rasterize error: rasterization failed"
                                        : errorMessage};
    }
    return ConvertResult{true, std::string()};
}

} // namespace

ImageWriter::ImageWriter(Format fmt) : fmt_(fmt)
{
}

Format ImageWriter::format() const
{
    return fmt_;
}

ConvertResult ImageWriter::render(const Document& doc, const std::string& outputPath,
                                  const ConversionOptions& opts,
                                  const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    if (fmt_ != Format::Png && fmt_ != Format::Jpeg) {
        return ConvertResult{false,
                             "Unsupported image format: " + displayName(fmt_)};
    }

    std::string error;
    if (!createParentDirectories(outputPath, error)) {
        return ConvertResult{false, error};
    }

    int dpi = 0;
    int quality = 0;
    resolveImageParams(opts, dpi, quality);

    const std::filesystem::path tempPdfPath = makeUniqueTempPdfPath();
    if (tempPdfPath.empty()) {
        return ConvertResult{false, "Cannot create temporary PDF path"};
    }
    const std::string tempPdf = tempPdfPath.string();

    PdfRenderer pdfRenderer;
    const ConvertResult rr = pdfRenderer.render(doc, tempPdf, opts, ctx);
    if (!rr.ok) {
        std::error_code ec;
        std::filesystem::remove(tempPdfPath, ec);
        return rr;
    }
    if (ctx.isCancelled()) {
        std::error_code ec;
        std::filesystem::remove(tempPdfPath, ec);
        return ConvertResult{false, "Cancelled"};
    }

    const ConvertResult result =
        rasterizePdfFile(tempPdf, outputPath, fmt_, dpi, quality, ctx);
    {
        std::error_code ec;
        std::filesystem::remove(tempPdfPath, ec);
    }
    return result;
}

ConvertResult renderPdfDirectToImages(const std::string& inputPdfPath,
                                      const std::string& outputPath,
                                      const ConversionOptions& opts,
                                      const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    const Format fmt = formatFromExtension(outputPath);
    if (fmt != Format::Png && fmt != Format::Jpeg) {
        return ConvertResult{false,
                             "Unsupported image format: " + displayName(fmt)};
    }
    std::string error;
    if (!createParentDirectories(outputPath, error)) {
        return ConvertResult{false, error};
    }
    int dpi = 0;
    int quality = 0;
    resolveImageParams(opts, dpi, quality);
    return rasterizePdfFile(inputPdfPath, outputPath, fmt, dpi, quality, ctx);
}


} // namespace fc
