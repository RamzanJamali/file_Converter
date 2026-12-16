#include "renderers/DocxWriter.hpp"

#include "util/ZipWriter.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fc {

namespace {

const char* const kXmlDecl = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
const char* const kNsW = "http://schemas.openxmlformats.org/wordprocessingml/2006/main";
const char* const kNsR = "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
const char* const kNsWp = "http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing";
const char* const kNsA = "http://schemas.openxmlformats.org/drawingml/2006/main";
const char* const kNsPic = "http://schemas.openxmlformats.org/drawingml/2006/picture";
const char* const kPkgRelsNs = "http://schemas.openxmlformats.org/package/2006/relationships";
const char* const kContentTypesNs = "http://schemas.openxmlformats.org/package/2006/content-types";

const char* const kRelOfficeDocument =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument";
const char* const kRelCoreProperties =
    "http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties";
const char* const kRelStyles =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles";
const char* const kRelNumbering =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/numbering";
const char* const kRelImage =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/image";
const char* const kRelHeader =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/header";
const char* const kRelFooter =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/footer";

std::string toLowerCopy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Escapes &, <, > and strips XML-invalid control characters (< 0x20
// except tab/LF/CR). Bytes >= 0x80 pass through (UTF-8 preserved).
std::string escapeXmlText(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (const unsigned char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        default:
            if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') {
                break; // strip invalid XML character
            }
            out += static_cast<char>(c);
            break;
        }
    }
    return out;
}

// escapeXmlText plus attribute quoting.
std::string escapeXmlAttr(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (const unsigned char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:
            if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') {
                break;
            }
            out += static_cast<char>(c);
            break;
        }
    }
    return out;
}

long long ptToTwips(double pt)
{
    return std::llround(pt * 20.0);
}

long long ptToEmu(double pt)
{
    return std::llround(pt * 914400.0 / 72.0);
}

int clampInt(int v, int lo, int hi)
{
    return std::min(hi, std::max(lo, v));
}

std::string hexColor(const Color& color)
{
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02X%02X%02X",
                  static_cast<unsigned>(color.r), static_cast<unsigned>(color.g),
                  static_cast<unsigned>(color.b));
    return buf;
}

std::string extensionForMime(const std::string& mimeType)
{
    std::string mime = toLowerCopy(mimeType);
    const std::size_t semi = mime.find(';');
    if (semi != std::string::npos) {
        mime = mime.substr(0, semi);
    }
    while (!mime.empty() && (mime.front() == ' ' || mime.front() == '\t')) {
        mime.erase(mime.begin());
    }
    while (!mime.empty() && (mime.back() == ' ' || mime.back() == '\t')) {
        mime.pop_back();
    }
    if (mime == "image/png") return "png";
    if (mime == "image/jpeg") return "jpg";
    if (mime == "image/gif") return "gif";
    if (mime == "image/bmp") return "bmp";
    if (mime == "image/webp") return "webp";
    if (mime == "image/tiff") return "tiff";
    return "png";
}

std::string mimeForExtension(const std::string& extLower)
{
    if (extLower == "png") return "image/png";
    if (extLower == "jpg" || extLower == "jpeg") return "image/jpeg";
    if (extLower == "gif") return "image/gif";
    if (extLower == "bmp") return "image/bmp";
    if (extLower == "webp") return "image/webp";
    if (extLower == "tif" || extLower == "tiff") return "image/tiff";
    return "application/octet-stream";
}

struct MediaItem {
    std::string filename; // word/media/imageN.<ext>
    std::string extension;
    std::string mime;
    std::vector<std::uint8_t> bytes;
};

struct RelEntry {
    std::string id;
    std::string type;
    std::string target;
    bool external = false;
};

// Assigns rId1, rId2, ... in registration order, deduplicating on
// (type, target, external). One instance per part (document, each
// header/footer); the .rels file for a part is built from its entries
// after that part's XML is complete.
class RelIds {
public:
    std::string add(const std::string& type, const std::string& target,
                    bool external = false)
    {
        const std::string key = type + '\n' + target + (external ? "\next" : "");
        const auto it = idByKey_.find(key);
        if (it != idByKey_.end()) {
            return it->second;
        }
        const std::string id = "rId" + std::to_string(next_++);
        entries_.push_back(RelEntry{id, type, target, external});
        idByKey_.emplace(key, id);
        return id;
    }

    const std::vector<RelEntry>& entries() const { return entries_; }
    bool empty() const { return entries_.empty(); }

private:
    int next_ = 1;
    std::map<std::string, std::string> idByKey_;
    std::vector<RelEntry> entries_;
};

struct PartContext {
    RelIds* rels = nullptr; // rels of the part being written
    bool inTableCell = false;
    const Section* section = nullptr; // page setup for table widths
};

std::string normalizeBreaks(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            out += '\n';
            if (i + 1 < text.size() && text[i + 1] == '\n') {
                ++i;
            }
        } else {
            out += text[i];
        }
    }
    return out;
}

std::vector<std::string> splitOnChar(const std::string& text, char delim)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t pos = text.find(delim, start);
        if (pos == std::string::npos) {
            out.push_back(text.substr(start));
            break;
        }
        out.push_back(text.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

double contentWidthPt(const PageSetup* page)
{
    if (page == nullptr) {
        return 468.0;
    }
    const double w = page->widthPt > 0 ? page->widthPt : 595.28;
    const double cw = w - page->marginLeftPt - page->marginRightPt;
    return cw > 0 ? cw : 468.0;
}

std::uint16_t be16At(const std::vector<std::uint8_t>& data, std::size_t pos)
{
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[pos]) << 8) |
                                      data[pos + 1]);
}

std::uint32_t be32At(const std::vector<std::uint8_t>& data, std::size_t pos)
{
    return (static_cast<std::uint32_t>(data[pos]) << 24) |
           (static_cast<std::uint32_t>(data[pos + 1]) << 16) |
           (static_cast<std::uint32_t>(data[pos + 2]) << 8) |
           static_cast<std::uint32_t>(data[pos + 3]);
}

// Minimal PNG IHDR / JPEG SOF pixel-dimension sniffing. Returns pixel
// dimensions in out params on success.
bool sniffPixelDims(const std::vector<std::uint8_t>& data, double& widthPx, double& heightPx)
{
    // PNG: 8-byte signature, then IHDR length(4)+type(4), width BE32
    // at 16, height BE32 at 20.
    static const std::uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (data.size() >= 24 && std::equal(kPngSig, kPngSig + 8, data.begin())) {
        const std::uint32_t w = be32At(data, 16);
        const std::uint32_t h = be32At(data, 20);
        if (w > 0 && h > 0) {
            widthPx = static_cast<double>(w);
            heightPx = static_cast<double>(h);
            return true;
        }
        return false;
    }
    // JPEG: FF D8, then segments; SOFn payload is precision(1),
    // height BE16, width BE16 after the 2-byte length.
    if (data.size() >= 4 && data[0] == 0xFF && data[1] == 0xD8) {
        const auto isSof = [](unsigned marker) {
            switch (marker) {
            case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC5: case 0xC6:
            case 0xC7: case 0xC9: case 0xCA: case 0xCB: case 0xCD: case 0xCE:
            case 0xCF:
                return true;
            default:
                return false;
            }
        };
        std::size_t pos = 2;
        while (pos + 1 < data.size()) {
            if (data[pos] != 0xFF) {
                return false;
            }
            unsigned marker = data[pos + 1];
            while (marker == 0xFF) { // fill bytes before the marker code
                ++pos;
                if (pos + 1 >= data.size()) {
                    return false;
                }
                marker = data[pos + 1];
            }
            if (marker == 0xD8 || marker == 0x01 ||
                (marker >= 0xD0 && marker <= 0xD7)) {
                pos += 2; // standalone markers carry no length
                continue;
            }
            if (pos + 3 >= data.size()) {
                return false;
            }
            const unsigned len = be16At(data, pos + 2);
            if (len < 2) {
                return false;
            }
            if (isSof(marker)) {
                if (pos + 8 >= data.size() || len < 7) {
                    return false;
                }
                const unsigned h = be16At(data, pos + 5);
                const unsigned w = be16At(data, pos + 7);
                if (w > 0 && h > 0) {
                    widthPx = static_cast<double>(w);
                    heightPx = static_cast<double>(h);
                    return true;
                }
                return false;
            }
            pos += 2 + len;
        }
    }
    return false;
}

std::string jcValue(Alignment alignment)
{
    switch (alignment) {
    case Alignment::Center: return "center";
    case Alignment::Right: return "right";
    case Alignment::Justify: return "both";
    case Alignment::Left: return "left";
    }
    return "left";
}

bool blocksHaveList(const std::vector<Block>& blocks);

bool paragraphHasList(const Paragraph& para)
{
    return para.listKind != ListKind::None;
}

bool tableHasList(const Table& table)
{
    for (const auto& row : table.rows) {
        for (const TableCell& cell : row) {
            for (const Paragraph& para : cell.paragraphs) {
                if (paragraphHasList(para)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool blocksHaveList(const std::vector<Block>& blocks)
{
    for (const Block& block : blocks) {
        if (const Paragraph* para = std::get_if<Paragraph>(&block)) {
            if (paragraphHasList(*para)) {
                return true;
            }
        } else if (const Table* table = std::get_if<Table>(&block)) {
            if (tableHasList(*table)) {
                return true;
            }
        }
    }
    return false;
}

bool sectionHasList(const Section& section)
{
    return blocksHaveList(section.header) || blocksHaveList(section.blocks) ||
           blocksHaveList(section.footer);
}

class WriterImpl {
public:
    const ConversionContext* ctx = nullptr;
    std::vector<MediaItem> media;
    int nextDrawingId = 1;

    bool checkCancelled()
    {
        return ctx != nullptr && ctx->isCancelled();
    }

    int addImage(const std::vector<std::uint8_t>& bytes, const std::string& mime)
    {
        MediaItem item;
        item.extension = extensionForMime(mime);
        item.mime = mimeForExtension(item.extension);
        item.filename = "word/media/image" + std::to_string(media.size() + 1) + "." +
                        item.extension;
        item.bytes = bytes;
        media.push_back(std::move(item));
        return static_cast<int>(media.size()) - 1;
    }

    static bool loadImageBytes(const ImageBlock& block, std::vector<std::uint8_t>& out)
    {
        if (!block.bytes.empty()) {
            out = block.bytes;
            return true;
        }
        if (!block.sourcePath.empty()) {
            std::ifstream in(block.sourcePath, std::ios::binary);
            if (in) {
                out.assign(std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>());
                return !out.empty();
            }
        }
        return false;
    }

    // Full <w:rPr>...</w:rPr> for a run style, or "" when empty.
    static std::string runStyleXml(const RunStyle& style)
    {
        std::string inner;
        if (!style.fontFamily.empty()) {
            const std::string fam = escapeXmlAttr(style.fontFamily);
            inner += "<w:rFonts w:ascii=\"" + fam + "\" w:hAnsi=\"" + fam + "\"/>";
        }
        if (style.bold) {
            inner += "<w:b/>";
        }
        if (style.italic) {
            inner += "<w:i/>";
        }
        if (style.strikethrough) {
            inner += "<w:strike/>";
        }
        if (!(style.color.r == 0 && style.color.g == 0 && style.color.b == 0)) {
            inner += "<w:color w:val=\"" + hexColor(style.color) + "\"/>";
        }
        if (style.fontSizePt > 0) {
            const long long sz = std::llround(style.fontSizePt * 2.0);
            if (sz > 0) {
                inner += "<w:sz w:val=\"" + std::to_string(sz) + "\"/>";
                inner += "<w:szCs w:val=\"" + std::to_string(sz) + "\"/>";
            }
        }
        if (style.underline) {
            inner += "<w:u w:val=\"single\"/>";
        }
        if (inner.empty()) {
            return "";
        }
        return "<w:rPr>" + inner + "</w:rPr>";
    }

    std::string writeParagraph(const Paragraph& para, PartContext& partCtx)
    {
        (void)partCtx; // paragraph runs carry no images/rels in the model
        std::string xml = "<w:p>";

        const bool isHeading = para.headingLevel > 0;
        const bool isList = para.listKind != ListKind::None;
        std::string pPr;
        if (isHeading) {
            pPr += "<w:pStyle w:val=\"Heading" +
                   std::to_string(clampInt(para.headingLevel, 1, 6)) + "\"/>";
        } else if (isList) {
            pPr += "<w:pStyle w:val=\"ListParagraph\"/>";
        }
        if (isHeading) {
            pPr += "<w:keepNext/>";
        }
        if (isList) {
            const int ilvl = clampInt(para.listLevel, 0, 8);
            const int numId = (para.listKind == ListKind::Bullet) ? 1 : 2;
            pPr += "<w:numPr><w:ilvl w:val=\"" + std::to_string(ilvl) +
                   "\"/><w:numId w:val=\"" + std::to_string(numId) +
                   "\"/></w:numPr>";
        }
        if (para.spaceBeforePt > 0 || para.spaceAfterPt > 0 || para.lineSpacing > 0) {
            pPr += "<w:spacing";
            if (para.spaceBeforePt > 0) {
                pPr += " w:before=\"" + std::to_string(ptToTwips(para.spaceBeforePt)) + "\"";
            }
            if (para.spaceAfterPt > 0) {
                pPr += " w:after=\"" + std::to_string(ptToTwips(para.spaceAfterPt)) + "\"";
            }
            if (para.lineSpacing > 0) {
                pPr += " w:line=\"" +
                       std::to_string(static_cast<long long>(std::llround(para.lineSpacing * 240.0))) +
                       "\" w:lineRule=\"auto\"";
            }
            pPr += "/>";
        }
        pPr += "<w:jc w:val=\"" + jcValue(para.alignment) + "\"/>";
        if (!pPr.empty()) {
            xml += "<w:pPr>" + pPr + "</w:pPr>";
        }

        for (const TextRun& run : para.runs) {
            const std::string rPr = runStyleXml(run.style);
            const std::vector<std::string> lines =
                splitOnChar(normalizeBreaks(run.text), '\n');
            for (std::size_t li = 0; li < lines.size(); ++li) {
                if (li > 0) {
                    xml += "<w:r>" + rPr + "<w:br/></w:r>";
                }
                const std::vector<std::string> segments = splitOnChar(lines[li], '\t');
                for (std::size_t si = 0; si < segments.size(); ++si) {
                    if (si > 0) {
                        xml += "<w:r>" + rPr + "<w:tab/></w:r>";
                    }
                    if (!segments[si].empty()) {
                        xml += "<w:r>" + rPr +
                               "<w:t xml:space=\"preserve\">" +
                               escapeXmlText(segments[si]) + "</w:t></w:r>";
                    }
                }
            }
        }

        xml += "</w:p>";
        return xml;
    }

    std::string writeImageBlock(const ImageBlock& block, PartContext& partCtx)
    {
        std::vector<std::uint8_t> bytes;
        if (!loadImageBytes(block, bytes)) {
            // No bytes available: degrade to an alt-text paragraph.
            if (block.altText.empty()) {
                return "<w:p/>";
            }
            Paragraph para;
            TextRun run;
            run.text = block.altText;
            para.runs.push_back(std::move(run));
            return writeParagraph(para, partCtx);
        }

        const int mediaIdx = addImage(bytes, block.mimeType);
        const MediaItem& item = media[static_cast<std::size_t>(mediaIdx)];
        const std::string relTarget = item.filename.substr(std::string("word/").size());
        std::string relId;
        if (partCtx.rels != nullptr) {
            relId = partCtx.rels->add(kRelImage, relTarget);
        }

        double wPt = block.widthPt;
        double hPt = block.heightPt;
        if (!(wPt > 0 && hPt > 0)) {
            double pxW = 0.0;
            double pxH = 0.0;
            if (sniffPixelDims(bytes, pxW, pxH)) {
                // Sniffed pixels are shown at 96 dpi (parser parity).
                if (wPt <= 0) {
                    wPt = pxW * 72.0 / 96.0;
                }
                if (hPt <= 0) {
                    hPt = pxH * 72.0 / 96.0;
                }
            }
        }
        if (wPt <= 0) {
            wPt = 144.0;
        }
        if (hPt <= 0) {
            hPt = 108.0;
        }
        long long cx = ptToEmu(wPt);
        long long cy = ptToEmu(hPt);
        if (cx <= 0) {
            cx = ptToEmu(144.0);
        }
        if (cy <= 0) {
            cy = ptToEmu(108.0);
        }

        const int drawingId = nextDrawingId++;
        const std::string imageName = "Image " + std::to_string(drawingId);
        const std::string cxStr = std::to_string(cx);
        const std::string cyStr = std::to_string(cy);
        const std::string idStr = std::to_string(drawingId);

        std::string xml = "<w:p><w:r><w:drawing>";
        xml += "<wp:inline distT=\"0\" distB=\"0\" distL=\"0\" distR=\"0\">";
        xml += "<wp:extent cx=\"" + cxStr + "\" cy=\"" + cyStr + "\"/>";
        xml += "<wp:docPr id=\"" + idStr + "\" name=\"" + escapeXmlAttr(imageName) +
               "\" descr=\"" + escapeXmlAttr(block.altText) + "\"/>";
        xml += "<a:graphic><a:graphicData "
               "uri=\"http://schemas.openxmlformats.org/drawingml/2006/picture\">";
        xml += "<pic:pic>";
        xml += "<pic:nvPicPr><pic:cNvPr id=\"" + idStr + "\" name=\"" +
               escapeXmlAttr(imageName) +
               "\"/><pic:cNvPicPr/></pic:nvPicPr>";
        xml += "<pic:blipFill><a:blip r:embed=\"" + escapeXmlAttr(relId) +
               "\"/><a:stretch><a:fillRect/></a:stretch></pic:blipFill>";
        xml += "<pic:spPr><a:xfrm><a:ext cx=\"" + cxStr + "\" cy=\"" + cyStr +
               "\"/></a:xfrm>";
        xml += "<a:prstGeom prst=\"rect\"><a:avLst/></a:prstGeom></pic:spPr>";
        xml += "</pic:pic></a:graphicData></a:graphic></wp:inline>";
        xml += "</w:drawing></w:r></w:p>";
        return xml;
    }

    std::string writeTable(const Table& table, PartContext& partCtx)
    {
        struct Started {
            int col = 0;
            int span = 1;
            int rowspan = 1;
        };

        // Pass 1: grid column count. active[c] = number of rows
        // (including the current one) that column c stays covered by
        // a rowspan started in an earlier row. Model rows omit
        // covered cells, so placement skips columns with active > 0.
        std::size_t gridCols = 0;
        {
            std::vector<int> active;
            for (const auto& row : table.rows) {
                const std::vector<int> before = active;
                std::vector<Started> started;
                int col = 0;
                for (const TableCell& cell : row) {
                    while (col < static_cast<int>(before.size()) && before[col] > 0) {
                        ++col;
                    }
                    const int span = std::max(1, cell.colspan);
                    started.push_back(Started{col, span, std::max(1, cell.rowspan)});
                    col += span;
                    gridCols = std::max(gridCols, static_cast<std::size_t>(col));
                }
                gridCols = std::max(gridCols, before.size());
                const int extent =
                    std::max(static_cast<int>(before.size()), col);
                std::vector<int> after(static_cast<std::size_t>(extent), 0);
                for (int c = 0; c < extent; ++c) {
                    if (c < static_cast<int>(before.size()) && before[c] > 0) {
                        after[static_cast<std::size_t>(c)] = before[static_cast<std::size_t>(c)] - 1;
                    }
                }
                for (const Started& s : started) {
                    if (s.rowspan > 1) {
                        for (int c = s.col; c < s.col + s.span && c < extent; ++c) {
                            after[static_cast<std::size_t>(c)] = s.rowspan - 1;
                        }
                    }
                }
                active = std::move(after);
            }
        }

        // Column widths (twips): the model's widths as-is when they
        // match the grid, else the content width split equally.
        std::vector<long long> widths(gridCols, 0);
        if (gridCols > 0) {
            double givenSum = 0.0;
            for (const double w : table.columnWidthsPt) {
                givenSum += w;
            }
            const bool useGiven =
                table.columnWidthsPt.size() == gridCols && givenSum > 0;
            if (useGiven) {
                for (std::size_t i = 0; i < gridCols; ++i) {
                    widths[i] = std::max(0LL, ptToTwips(table.columnWidthsPt[i]));
                }
            } else {
                const PageSetup* page =
                    partCtx.section != nullptr ? &partCtx.section->page : nullptr;
                long long total = ptToTwips(contentWidthPt(page));
                if (total <= 0) {
                    total = 468LL * 20LL;
                }
                const long long base =
                    total / static_cast<long long>(gridCols);
                const long long rem =
                    total % static_cast<long long>(gridCols);
                for (std::size_t i = 0; i < gridCols; ++i) {
                    widths[i] = base + (static_cast<long long>(i) < rem ? 1 : 0);
                }
            }
        }

        const auto widthSum = [&widths](int start, int span) {
            long long sum = 0;
            for (int c = start; c < start + span; ++c) {
                if (c >= 0 && c < static_cast<int>(widths.size())) {
                    sum += widths[static_cast<std::size_t>(c)];
                }
            }
            return sum;
        };

        const auto borderEdgeNone = [](const char* edge) {
            return std::string("<w:") + edge +
                   " w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>";
        };

        std::string xml = "<w:tbl>";
        xml += "<w:tblPr><w:tblW w:w=\"0\" w:type=\"auto\"/><w:tblBorders>";
        for (const char* edge : {"top", "left", "bottom", "right", "insideH", "insideV"}) {
            xml += std::string("<w:") + edge +
                   " w:val=\"single\" w:sz=\"4\" w:space=\"0\" w:color=\"auto\"/>";
        }
        xml += "</w:tblBorders></w:tblPr>";

        if (gridCols > 0) {
            xml += "<w:tblGrid>";
            for (const long long w : widths) {
                xml += "<w:gridCol w:w=\"" + std::to_string(w) + "\"/>";
            }
            xml += "</w:tblGrid>";
        } else {
            xml += "<w:tblGrid/>";
        }

        const auto continueCellXml = [&](int col, int span) {
            std::string cell = "<w:tc><w:tcPr>";
            cell += "<w:tcW w:w=\"" + std::to_string(widthSum(col, span)) +
                    "\" w:type=\"dxa\"/>";
            if (span > 1) {
                cell += "<w:gridSpan w:val=\"" + std::to_string(span) + "\"/>";
            }
            cell += "<w:vMerge/></w:tcPr><w:p/></w:tc>";
            return cell;
        };

        // Pass 2: emit rows. activeRem/activeSpan describe coverage
        // carried into the current row (rows remaining including the
        // current one, and the covering cell's colspan per column).
        // Before each model cell, columns covered from above emit
        // vMerge-continue cells; cells starting a rowspan register
        // activeRem = rowspan-1 for the following rows; carried
        // coverage decrements by one per row.
        std::vector<int> activeRem;
        std::vector<int> activeSpan;
        for (std::size_t r = 0; r < table.rows.size(); ++r) {
            if (checkCancelled()) {
                break;
            }
            const auto& row = table.rows[r];
            const std::vector<int> beforeRem = activeRem;
            const std::vector<int> beforeSpan = activeSpan;

            xml += "<w:tr>";
            if (r == 0 && table.hasHeaderRow) {
                xml += "<w:trPr><w:tblHeader w:val=\"true\"/></w:trPr>";
            }

            std::vector<Started> started;
            int col = 0;
            const auto emitContinues = [&]() {
                while (col < static_cast<int>(beforeRem.size()) &&
                       beforeRem[static_cast<std::size_t>(col)] > 0) {
                    const int span =
                        col < static_cast<int>(beforeSpan.size())
                            ? std::max(1, beforeSpan[static_cast<std::size_t>(col)])
                            : 1;
                    xml += continueCellXml(col, span);
                    col += span;
                }
            };

            for (const TableCell& cell : row) {
                emitContinues();
                const int span = std::max(1, cell.colspan);
                const int rowspan = std::max(1, cell.rowspan);

                xml += "<w:tc><w:tcPr>";
                xml += "<w:tcW w:w=\"" + std::to_string(widthSum(col, span)) +
                       "\" w:type=\"dxa\"/>";
                if (span > 1) {
                    xml += "<w:gridSpan w:val=\"" + std::to_string(span) + "\"/>";
                }
                if (rowspan > 1) {
                    xml += "<w:vMerge w:val=\"restart\"/>";
                }
                if (!cell.border) {
                    xml += "<w:tcBorders>" + borderEdgeNone("top") +
                           borderEdgeNone("left") + borderEdgeNone("bottom") +
                           borderEdgeNone("right") + "</w:tcBorders>";
                }
                if (cell.fill.has_value()) {
                    xml += "<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"" +
                           hexColor(*cell.fill) + "\"/>";
                }
                xml += "</w:tcPr>";

                PartContext cellCtx = partCtx;
                cellCtx.inTableCell = true;
                if (cell.paragraphs.empty()) {
                    xml += "<w:p/>";
                } else {
                    for (const Paragraph& para : cell.paragraphs) {
                        xml += writeParagraph(para, cellCtx);
                    }
                }
                xml += "</w:tc>";

                if (rowspan > 1) {
                    started.push_back(Started{col, span, rowspan});
                }
                col += span;
            }
            emitContinues(); // trailing covered columns
            xml += "</w:tr>";

            const int extent =
                std::max(static_cast<int>(beforeRem.size()), col);
            std::vector<int> newRem(static_cast<std::size_t>(extent), 0);
            std::vector<int> newSpan(static_cast<std::size_t>(extent), 1);
            for (int c = 0; c < extent; ++c) {
                if (c < static_cast<int>(beforeRem.size()) &&
                    beforeRem[static_cast<std::size_t>(c)] > 0) {
                    newRem[static_cast<std::size_t>(c)] =
                        beforeRem[static_cast<std::size_t>(c)] - 1;
                    if (c < static_cast<int>(beforeSpan.size())) {
                        newSpan[static_cast<std::size_t>(c)] =
                            beforeSpan[static_cast<std::size_t>(c)];
                    }
                }
            }
            for (const Started& s : started) {
                for (int c = s.col; c < s.col + s.span && c < extent; ++c) {
                    newRem[static_cast<std::size_t>(c)] = s.rowspan - 1;
                    newSpan[static_cast<std::size_t>(c)] = s.span;
                }
            }
            activeRem = std::move(newRem);
            activeSpan = std::move(newSpan);
        }

        xml += "</w:tbl>";
        return xml;
    }

    std::string writeBlock(const Block& block, PartContext& partCtx)
    {
        if (const Paragraph* para = std::get_if<Paragraph>(&block)) {
            return writeParagraph(*para, partCtx);
        }
        if (const Table* table = std::get_if<Table>(&block)) {
            return writeTable(*table, partCtx);
        }
        if (const ImageBlock* image = std::get_if<ImageBlock>(&block)) {
            return writeImageBlock(*image, partCtx);
        }
        return "";
    }
};

std::string buildStylesXml()
{
    const std::string rFonts =
        "<w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\"/>";
    std::string xml = kXmlDecl;
    xml += "<w:styles xmlns:w=\"" + std::string(kNsW) + "\">";
    xml += "<w:docDefaults><w:rPrDefault><w:rPr>" + rFonts +
           "<w:sz w:val=\"22\"/><w:szCs w:val=\"22\"/></w:rPr></w:rPrDefault>"
           "<w:pPrDefault><w:pPr><w:spacing w:after=\"0\"/></w:pPr></w:pPrDefault>"
           "</w:docDefaults>";

    // Normal (default paragraph style).
    xml += "<w:style w:type=\"paragraph\" w:default=\"1\" w:styleId=\"Normal\">"
           "<w:name w:val=\"Normal\"/><w:qFormat/><w:rPr>" +
           rFonts +
           "<w:sz w:val=\"22\"/><w:szCs w:val=\"22\"/></w:rPr></w:style>";

    // Title (28 pt).
    xml += "<w:style w:type=\"paragraph\" w:styleId=\"Title\">"
           "<w:name w:val=\"Title\"/><w:basedOn w:val=\"Normal\"/>"
           "<w:next w:val=\"Normal\"/><w:qFormat/>"
           "<w:pPr><w:keepNext/><w:spacing w:before=\"240\" w:after=\"120\"/></w:pPr>"
           "<w:rPr>" +
           rFonts +
           "<w:sz w:val=\"56\"/><w:szCs w:val=\"56\"/></w:rPr></w:style>";

    // Heading1..6 (half-point sizes 32/28/26/24/22/22, bold).
    static const int kHeadingSz[6] = {32, 28, 26, 24, 22, 22};
    static const int kHeadingBefore[6] = {240, 240, 200, 200, 160, 160};
    static const int kHeadingAfter[6] = {120, 120, 100, 100, 80, 80};
    for (int level = 1; level <= 6; ++level) {
        const std::string id = "Heading" + std::to_string(level);
        const std::string sz = std::to_string(kHeadingSz[level - 1]);
        xml += "<w:style w:type=\"paragraph\" w:styleId=\"" + id + "\">"
               "<w:name w:val=\"heading " +
               std::to_string(level) +
               "\"/><w:basedOn w:val=\"Normal\"/><w:next w:val=\"Normal\"/>"
               "<w:uiPriority w:val=\"9\"/><w:qFormat/>"
               "<w:pPr><w:keepNext/><w:keepLines/>"
               "<w:spacing w:before=\"" +
               std::to_string(kHeadingBefore[level - 1]) + "\" w:after=\"" +
               std::to_string(kHeadingAfter[level - 1]) +
               "\"/><w:outlineLvl w:val=\"" + std::to_string(level - 1) +
               "\"/></w:pPr>"
               "<w:rPr>" +
               rFonts + "<w:b/><w:sz w:val=\"" + sz + "\"/><w:szCs w:val=\"" + sz +
               "\"/></w:rPr></w:style>";
    }

    // ListParagraph (numbering itself comes from direct numPr).
    xml += "<w:style w:type=\"paragraph\" w:styleId=\"ListParagraph\">"
           "<w:name w:val=\"List Paragraph\"/><w:basedOn w:val=\"Normal\"/>"
           "<w:pPr><w:spacing w:after=\"0\"/></w:pPr>"
           "<w:rPr>" +
           rFonts +
           "<w:sz w:val=\"22\"/><w:szCs w:val=\"22\"/></w:rPr></w:style>";

    // Hyperlink character style.
    xml += "<w:style w:type=\"character\" w:styleId=\"Hyperlink\">"
           "<w:name w:val=\"Hyperlink\"/><w:uiPriority w:val=\"99\"/>"
           "<w:rPr>" +
           rFonts +
           "<w:color w:val=\"0563C1\"/><w:u w:val=\"single\"/></w:rPr></w:style>";

    xml += "</w:styles>";
    return xml;
}

std::string buildNumberingXml()
{
    const auto buildAbstract = [](int abstractId, bool bullet) {
        std::string xml = "<w:abstractNum w:abstractNumId=\"" +
                          std::to_string(abstractId) + "\">";
        xml += "<w:multiLevelType w:val=\"multilevel\"/>";
        for (int lvl = 0; lvl <= 8; ++lvl) {
            const std::string lvlText =
                bullet ? std::string("\xE2\x80\xA2")
                       : ("%" + std::to_string(lvl + 1) + ".");
            xml += "<w:lvl w:ilvl=\"" + std::to_string(lvl) + "\">";
            xml += "<w:start w:val=\"1\"/>";
            xml += bullet ? "<w:numFmt w:val=\"bullet\"/>"
                          : "<w:numFmt w:val=\"decimal\"/>";
            xml += "<w:lvlText w:val=\"" + escapeXmlAttr(lvlText) + "\"/>";
            xml += "<w:lvlJc w:val=\"left\"/>";
            xml += "<w:pPr><w:ind w:left=\"" + std::to_string((lvl + 1) * 360) +
                   "\" w:hanging=\"360\"/></w:pPr>";
            if (bullet) {
                xml += "<w:rPr><w:rFonts w:ascii=\"Symbol\" w:hAnsi=\"Symbol\"/></w:rPr>";
            }
            xml += "</w:lvl>";
        }
        xml += "</w:abstractNum>";
        return xml;
    };

    std::string xml = kXmlDecl;
    xml += "<w:numbering xmlns:w=\"" + std::string(kNsW) + "\">";
    xml += buildAbstract(0, true);
    xml += buildAbstract(1, false);
    xml += "<w:num w:numId=\"1\"><w:abstractNumId w:val=\"0\"/></w:num>";
    xml += "<w:num w:numId=\"2\"><w:abstractNumId w:val=\"1\"/></w:num>";
    xml += "</w:numbering>";
    return xml;
}

std::string buildRelsXml(const RelIds& rels)
{
    std::string xml = kXmlDecl;
    xml += "<Relationships xmlns=\"" + std::string(kPkgRelsNs) + "\">";
    for (const RelEntry& entry : rels.entries()) {
        xml += "<Relationship Id=\"" + escapeXmlAttr(entry.id) + "\" Type=\"" +
               escapeXmlAttr(entry.type) + "\" Target=\"" +
               escapeXmlAttr(entry.target) + "\"";
        if (entry.external) {
            xml += " TargetMode=\"External\"";
        }
        xml += "/>";
    }
    xml += "</Relationships>";
    return xml;
}

std::string buildRootRelsXml()
{
    std::string xml = kXmlDecl;
    xml += "<Relationships xmlns=\"" + std::string(kPkgRelsNs) + "\">";
    xml += "<Relationship Id=\"rId1\" Type=\"" + std::string(kRelOfficeDocument) +
           "\" Target=\"word/document.xml\"/>";
    xml += "<Relationship Id=\"rId2\" Type=\"" + std::string(kRelCoreProperties) +
           "\" Target=\"docProps/core.xml\"/>";
    xml += "</Relationships>";
    return xml;
}

std::string buildCoreXml(const Document& doc)
{
    std::string xml = kXmlDecl;
    xml += "<cp:coreProperties "
           "xmlns:cp=\"http://schemas.openxmlformats.org/package/2006/metadata/core-properties\" "
           "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
           "xmlns:dcterms=\"http://purl.org/dc/terms/\" "
           "xmlns:dcmitype=\"http://purl.org/dc/dcmitype/\" "
           "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">";
    // creator before title: the core-properties sequence order.
    if (!doc.author.empty()) {
        xml += "<dc:creator>" + escapeXmlText(doc.author) + "</dc:creator>";
    }
    if (!doc.title.empty()) {
        xml += "<dc:title>" + escapeXmlText(doc.title) + "</dc:title>";
    }
    xml += "</cp:coreProperties>";
    return xml;
}

std::string buildSectPrXml(const Section& section, const std::string& headerRelId,
                           const std::string& footerRelId)
{
    long long wTwips = 11906;
    long long hTwips = 16838;
    bool landscape = false;
    if (section.page.widthPt > 0 && section.page.heightPt > 0) {
        wTwips = ptToTwips(section.page.widthPt);
        hTwips = ptToTwips(section.page.heightPt);
        if (wTwips <= 0) {
            wTwips = 11906;
        }
        if (hTwips <= 0) {
            hTwips = 16838;
        }
        landscape = section.page.widthPt > section.page.heightPt;
    }

    const auto marginTwips = [](double pt) {
        return pt > 0 ? ptToTwips(pt) : 0LL;
    };

    std::string xml = "<w:sectPr>";
    if (!headerRelId.empty()) {
        xml += "<w:headerReference w:type=\"default\" r:id=\"" +
               escapeXmlAttr(headerRelId) + "\"/>";
    }
    if (!footerRelId.empty()) {
        xml += "<w:footerReference w:type=\"default\" r:id=\"" +
               escapeXmlAttr(footerRelId) + "\"/>";
    }
    xml += "<w:pgSz w:w=\"" + std::to_string(wTwips) + "\" w:h=\"" +
           std::to_string(hTwips) + "\"";
    if (landscape) {
        xml += " w:orient=\"landscape\"";
    }
    xml += "/>";
    xml += "<w:pgMar w:top=\"" + std::to_string(marginTwips(section.page.marginTopPt)) +
           "\" w:right=\"" + std::to_string(marginTwips(section.page.marginRightPt)) +
           "\" w:bottom=\"" + std::to_string(marginTwips(section.page.marginBottomPt)) +
           "\" w:left=\"" + std::to_string(marginTwips(section.page.marginLeftPt)) +
           "\" w:header=\"720\" w:footer=\"720\" w:gutter=\"0\"/>";
    xml += "</w:sectPr>";
    return xml;
}

std::string buildContentTypesXml(const std::vector<MediaItem>& media, bool hasNumbering,
                                 const std::vector<std::string>& headerParts,
                                 const std::vector<std::string>& footerParts)
{
    std::string xml = kXmlDecl;
    xml += "<Types xmlns=\"" + std::string(kContentTypesNs) + "\">";
    xml += "<Default Extension=\"rels\" "
           "ContentType=\"application/vnd.openxmlformats-officedocument.package.relationships+xml\"/>";
    xml += "<Default Extension=\"xml\" ContentType=\"application/xml\"/>";

    std::vector<std::string> imageExts;
    for (const MediaItem& item : media) {
        if (std::find(imageExts.begin(), imageExts.end(), item.extension) ==
            imageExts.end()) {
            imageExts.push_back(item.extension);
        }
    }
    for (const std::string& ext : imageExts) {
        xml += "<Default Extension=\"" + escapeXmlAttr(ext) + "\" ContentType=\"" +
               escapeXmlAttr(mimeForExtension(ext)) + "\"/>";
    }

    const auto overridePart = [&xml](const std::string& partName,
                                     const std::string& contentType) {
        xml += "<Override PartName=\"/" + escapeXmlAttr(partName) +
               "\" ContentType=\"" + escapeXmlAttr(contentType) + "\"/>";
    };
    overridePart("word/document.xml",
                 "application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml");
    overridePart("word/styles.xml",
                 "application/vnd.openxmlformats-officedocument.wordprocessingml.styles+xml");
    if (hasNumbering) {
        overridePart("word/numbering.xml",
                     "application/vnd.openxmlformats-officedocument.wordprocessingml.numbering+xml");
    }
    overridePart("docProps/core.xml",
                 "application/vnd.openxmlformats-officedocument.core-properties+xml");
    for (const std::string& part : headerParts) {
        overridePart(part,
                     "application/vnd.openxmlformats-officedocument.wordprocessingml.header+xml");
    }
    for (const std::string& part : footerParts) {
        overridePart(part,
                     "application/vnd.openxmlformats-officedocument.wordprocessingml.footer+xml");
    }

    xml += "</Types>";
    return xml;
}

std::string wordNamespacesOpen()
{
    return " xmlns:w=\"" + std::string(kNsW) + "\" xmlns:r=\"" + std::string(kNsR) +
           "\" xmlns:wp=\"" + std::string(kNsWp) + "\" xmlns:a=\"" +
           std::string(kNsA) + "\" xmlns:pic=\"" + std::string(kNsPic) + "\"";
}

struct GeneratedPart {
    std::string partName; // word/header1.xml etc.
    std::string xml;
    RelIds rels;
};

struct SectionPartsInfo {
    int headerIndex = -1;
    int footerIndex = -1;
    std::string headerRelId;
    std::string footerRelId;
};

void appendStringPart(std::vector<ZipWriteEntry>& entries, const std::string& name,
                      const std::string& content)
{
    ZipWriteEntry entry;
    entry.name = name;
    entry.data.assign(content.begin(), content.end());
    entries.push_back(std::move(entry));
}

} // namespace

Format DocxWriter::format() const
{
    return Format::Docx;
}

ConvertResult DocxWriter::render(const Document& doc, const std::string& outputPath,
                                   const ConversionOptions& /*opts*/,
                                   const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    WriterImpl impl;
    impl.ctx = &ctx;

    const auto reportProgress = [&ctx, &outputPath](double frac) {
        ConversionJob job;
        job.outputPath = outputPath;
        job.outputFormat = Format::Docx;
        job.status = JobStatus::Running;
        job.progress = std::min(1.0, std::max(0.0, frac));
        ctx.report(job);
    };
    reportProgress(0.0);

    // No sections: one implicit default (A4) section still produces a
    // valid package.
    Section implicitSection;
    std::vector<const Section*> sections;
    if (doc.sections.empty()) {
        sections.push_back(&implicitSection);
    } else {
        for (const Section& section : doc.sections) {
            sections.push_back(&section);
        }
    }

    bool hasList = false;
    for (const Section* section : sections) {
        if (sectionHasList(*section)) {
            hasList = true;
            break;
        }
    }

    // Header/footer parts first (they own their rels; images they
    // reference join the global media store).
    std::vector<GeneratedPart> headers;
    std::vector<GeneratedPart> footers;
    std::vector<SectionPartsInfo> infos(sections.size());
    int headerSeq = 1;
    int footerSeq = 1;
    for (std::size_t i = 0; i < sections.size(); ++i) {
        const Section* section = sections[i];
        SectionPartsInfo info;

        const auto buildSidePart = [&](const std::vector<Block>& blocks,
                                       const char* fileStem, const char* rootTag,
                                       int seq) -> GeneratedPart {
            GeneratedPart part;
            part.partName = std::string("word/") + fileStem + std::to_string(seq) + ".xml";
            PartContext partCtx;
            partCtx.section = section;
            partCtx.rels = &part.rels;
            std::string body;
            for (const Block& block : blocks) {
                if (impl.checkCancelled()) {
                    break;
                }
                body += impl.writeBlock(block, partCtx);
            }
            part.xml = std::string(kXmlDecl) + "<w:" + rootTag + wordNamespacesOpen() +
                       ">" + body + "</w:" + rootTag + ">";
            return part;
        };

        if (!section->header.empty()) {
            info.headerIndex = static_cast<int>(headers.size());
            headers.push_back(buildSidePart(section->header, "header", "hdr", headerSeq++));
        }
        if (!section->footer.empty()) {
            info.footerIndex = static_cast<int>(footers.size());
            footers.push_back(buildSidePart(section->footer, "footer", "ftr", footerSeq++));
        }
        infos[i] = info;
        if (impl.checkCancelled()) {
            return ConvertResult{false, "Cancelled"};
        }
        reportProgress(0.05 + 0.15 * static_cast<double>(i + 1) /
                                  static_cast<double>(sections.size()));
    }

    // Document rels: styles, numbering (when used), then header/footer
    // parts. Images register as the body is written below.
    RelIds docRels;
    docRels.add(kRelStyles, "styles.xml");
    if (hasList) {
        docRels.add(kRelNumbering, "numbering.xml");
    }
    for (std::size_t i = 0; i < sections.size(); ++i) {
        if (infos[i].headerIndex >= 0) {
            const std::string& partName =
                headers[static_cast<std::size_t>(infos[i].headerIndex)].partName;
            infos[i].headerRelId =
                docRels.add(kRelHeader, partName.substr(std::string("word/").size()));
        }
        if (infos[i].footerIndex >= 0) {
            const std::string& partName =
                footers[static_cast<std::size_t>(infos[i].footerIndex)].partName;
            infos[i].footerRelId =
                docRels.add(kRelFooter, partName.substr(std::string("word/").size()));
        }
    }

    // word/document.xml body: blocks per section, a section-break
    // paragraph after every section but the last, and a body-level
    // sectPr for the final section.
    std::string documentBody;
    PartContext docCtx;
    docCtx.rels = &docRels;
    for (std::size_t i = 0; i < sections.size(); ++i) {
        const Section* section = sections[i];
        docCtx.section = section;
        docCtx.inTableCell = false;
        for (const Block& block : section->blocks) {
            if (impl.checkCancelled()) {
                return ConvertResult{false, "Cancelled"};
            }
            documentBody += impl.writeBlock(block, docCtx);
        }
        if (impl.checkCancelled()) {
            return ConvertResult{false, "Cancelled"};
        }
        reportProgress(0.2 + 0.6 * static_cast<double>(i + 1) /
                                   static_cast<double>(sections.size()));
        if (i + 1 < sections.size()) {
            documentBody += "<w:p><w:pPr>" +
                            buildSectPrXml(*section, infos[i].headerRelId,
                                           infos[i].footerRelId) +
                            "</w:pPr></w:p>";
        }
    }
    documentBody += buildSectPrXml(*sections.back(), infos.back().headerRelId,
                                   infos.back().footerRelId);

    const std::string documentXml =
        std::string(kXmlDecl) + "<w:document" + wordNamespacesOpen() + "><w:body>" +
        documentBody + "</w:body></w:document>";

    if (impl.checkCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    reportProgress(0.85);

    // Assemble the package in a fixed part order (deterministic).
    std::vector<std::string> headerPartNames;
    for (const GeneratedPart& part : headers) {
        headerPartNames.push_back(part.partName);
    }
    std::vector<std::string> footerPartNames;
    for (const GeneratedPart& part : footers) {
        footerPartNames.push_back(part.partName);
    }

    std::vector<ZipWriteEntry> entries;
    appendStringPart(entries, "[Content_Types].xml",
                     buildContentTypesXml(impl.media, hasList, headerPartNames,
                                          footerPartNames));
    appendStringPart(entries, "_rels/.rels", buildRootRelsXml());
    appendStringPart(entries, "docProps/core.xml", buildCoreXml(doc));
    appendStringPart(entries, "word/document.xml", documentXml);
    appendStringPart(entries, "word/styles.xml", buildStylesXml());
    if (hasList) {
        appendStringPart(entries, "word/numbering.xml", buildNumberingXml());
    }
    appendStringPart(entries, "word/_rels/document.xml.rels", buildRelsXml(docRels));

    const auto appendSideParts = [&entries](const std::vector<GeneratedPart>& parts) {
        for (const GeneratedPart& part : parts) {
            appendStringPart(entries, part.partName, part.xml);
            if (!part.rels.empty()) {
                const std::string fileName = part.partName.substr(part.partName.rfind('/') + 1);
                appendStringPart(entries,
                                 "word/_rels/" + fileName + ".rels",
                                 buildRelsXml(part.rels));
            }
        }
    };
    appendSideParts(headers);
    appendSideParts(footers);

    for (const MediaItem& item : impl.media) {
        ZipWriteEntry entry;
        entry.name = item.filename;
        entry.data = item.bytes;
        entries.push_back(std::move(entry));
    }

    if (impl.checkCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    std::string zipError;
    if (!writeZipFile(outputPath, entries, zipError)) {
        return ConvertResult{false, zipError};
    }

    reportProgress(1.0);
    return ConvertResult{true, ""};
}

} // namespace fc
