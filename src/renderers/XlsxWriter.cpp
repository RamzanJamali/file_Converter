#include "renderers/XlsxWriter.hpp"

#include "util/ZipWriter.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fc {

namespace {

const char* const kXmlDecl = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
const char* const kNsMain = "http://schemas.openxmlformats.org/spreadsheetml/2006/main";
const char* const kNsR = "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
const char* const kNsXdr = "http://schemas.openxmlformats.org/drawingml/2006/spreadsheetDrawing";
const char* const kNsA = "http://schemas.openxmlformats.org/drawingml/2006/main";
const char* const kPkgRelsNs = "http://schemas.openxmlformats.org/package/2006/relationships";
const char* const kContentTypesNs = "http://schemas.openxmlformats.org/package/2006/content-types";

const char* const kRelOfficeDocument =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument";
const char* const kRelCoreProperties =
    "http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties";
const char* const kRelWorksheet =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet";
const char* const kRelStyles =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles";
const char* const kRelSharedStrings =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/sharedStrings";
const char* const kRelDrawing =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/drawing";
const char* const kRelImage =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/image";

std::string toLowerCopy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trimCopy(const std::string& s)
{
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])) != 0) {
        ++b;
    }
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) {
        --e;
    }
    return s.substr(b, e - b);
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

std::string hexRgb(const Color& color)
{
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02X%02X%02X", static_cast<unsigned>(color.r),
                  static_cast<unsigned>(color.g), static_cast<unsigned>(color.b));
    return buf;
}

std::string hexArgb(const Color& color)
{
    return "FF" + hexRgb(color);
}

long long ptToEmu(double pt)
{
    return std::llround(pt * 914400.0 / 72.0);
}

// Compact decimal without printf artifacts (0.5, 0.7875, 11, ...).
std::string formatDecimal(double value)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6g", value);
    return buf;
}

std::string formatFixed2(double value)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f", value);
    return buf;
}

// Percent values go through stod/100 per spec: 15 significant digits,
// trailing zeros (and a bare trailing dot) removed.
std::string formatPercentValue(double value)
{
    std::ostringstream oss;
    oss << std::setprecision(15) << value;
    std::string s = oss.str();
    if (s.find_first_of("eE") == std::string::npos &&
        s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') {
            s.pop_back();
        }
        if (!s.empty() && s.back() == '.') {
            s.pop_back();
        }
    }
    if (s.empty() || s == "-0") {
        s = "0";
    }
    return s;
}

std::string colLetter(int oneBased)
{
    std::string out;
    int n = oneBased;
    while (n > 0) {
        --n;
        out.push_back(static_cast<char>('A' + (n % 26)));
        n /= 26;
    }
    std::reverse(out.begin(), out.end());
    return out.empty() ? "A" : out;
}

std::string extensionForMime(const std::string& mimeType)
{
    std::string mime = toLowerCopy(mimeType);
    const std::size_t semi = mime.find(';');
    if (semi != std::string::npos) {
        mime = mime.substr(0, semi);
    }
    mime = trimCopy(mime);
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

// Minimal PNG IHDR / JPEG SOF pixel-dimension sniffing (same logic as
// DocxWriter, kept local: no shared util exists for it).
bool sniffPixelDims(const std::vector<std::uint8_t>& data, double& widthPx,
                    double& heightPx)
{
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
            while (marker == 0xFF) {
                ++pos;
                if (pos + 1 >= data.size()) {
                    return false;
                }
                marker = data[pos + 1];
            }
            if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
                pos += 2;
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

// ---------------------------------------------------------------------------
// Style-table keys
// ---------------------------------------------------------------------------

struct FontKey {
    std::string family; // normalized: empty became "Calibri"
    double sizePt = 11.0; // normalized: <= 0 became 11
    bool bold = false;
    bool italic = false;
    bool underline = false;
    bool strikethrough = false;
    Color color{0, 0, 0, 255}; // alpha normalized to 255
    bool operator==(const FontKey&) const = default;
};

FontKey fontKeyOf(const RunStyle& style)
{
    FontKey key;
    key.family = style.fontFamily.empty() ? "Calibri" : style.fontFamily;
    key.sizePt = style.fontSizePt > 0 ? style.fontSizePt : 11.0;
    key.bold = style.bold;
    key.italic = style.italic;
    key.underline = style.underline;
    key.strikethrough = style.strikethrough;
    key.color = Color{style.color.r, style.color.g, style.color.b, 255};
    return key;
}

FontKey defaultFontKey()
{
    FontKey key;
    key.family = "Calibri";
    return key;
}

std::string fontKeyString(const FontKey& key)
{
    char sizeBuf[32];
    std::snprintf(sizeBuf, sizeof(sizeBuf), "%.17g", key.sizePt);
    return key.family + '|' + sizeBuf + '|' + (key.bold ? '1' : '0') +
           (key.italic ? '1' : '0') + (key.underline ? '1' : '0') +
           (key.strikethrough ? '1' : '0') + '|' + hexRgb(key.color);
}

struct XfKey {
    int fontId = 0;
    int fillId = 0;
    int borderId = 0;
    int numFmtId = 0;
    Alignment alignment = Alignment::Left;
    bool operator==(const XfKey&) const = default;
};

std::string xfKeyString(const XfKey& key)
{
    return std::to_string(key.fontId) + "," + std::to_string(key.fillId) + "," +
           std::to_string(key.borderId) + "," + std::to_string(key.numFmtId) + "," +
           std::to_string(static_cast<int>(key.alignment));
}

std::string alignmentValue(Alignment alignment)
{
    switch (alignment) {
    case Alignment::Center: return "center";
    case Alignment::Right: return "right";
    case Alignment::Justify: return "justify";
    case Alignment::Left: return "left";
    }
    return "left";
}

// ---------------------------------------------------------------------------
// Effective runs / cell text
// ---------------------------------------------------------------------------

struct EffRun {
    std::string text;
    FontKey style;
};

// Flattens paragraphs the way TableCell::plainText() joins them: runs
// concatenated, paragraphs separated by one '\n' (attached to the first
// run of the following paragraph, or a synthetic run for an empty
// paragraph). Run texts have CR/CRLF normalised to '\n' first.
std::vector<EffRun> flattenParagraphs(const std::vector<Paragraph>& paragraphs)
{
    std::vector<EffRun> out;
    for (std::size_t pi = 0; pi < paragraphs.size(); ++pi) {
        const Paragraph& para = paragraphs[pi];
        if (para.runs.empty()) {
            if (pi > 0) {
                EffRun run;
                run.text = "\n";
                run.style = out.empty() ? defaultFontKey() : out.back().style;
                out.push_back(std::move(run));
            }
            continue;
        }
        for (std::size_t ri = 0; ri < para.runs.size(); ++ri) {
            EffRun run;
            run.text = normalizeBreaks(para.runs[ri].text);
            if (ri == 0 && pi > 0) {
                run.text = "\n" + run.text;
            }
            run.style = fontKeyOf(para.runs[ri].style);
            out.push_back(std::move(run));
        }
    }
    return out;
}

std::string concatEff(const std::vector<EffRun>& runs)
{
    std::string out;
    for (const EffRun& run : runs) {
        out += run.text;
    }
    return out;
}

bool richDistinct(const std::vector<EffRun>& runs)
{
    for (std::size_t i = 1; i < runs.size(); ++i) {
        if (!(runs[i].style == runs[0].style)) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Cell value inference
// ---------------------------------------------------------------------------

struct Inference {
    enum class Kind { String, Bool, Error, Number };
    Kind kind = Kind::String;
    std::string value; // Bool: "1"/"0"; Error: the error text; Number: cleaned <v>
    int numFmtId = 0;
    bool hasCustom = false;
    std::string customFormatCode;
};

bool isErrorText(const std::string& text)
{
    static const char* const kErrors[] = {"#DIV/0!", "#N/A", "#NAME?", "#NULL!",
                                          "#NUM!", "#REF!", "#VALUE!", "#GETTING_DATA"};
    for (const char* error : kErrors) {
        if (text == error) {
            return true;
        }
    }
    return false;
}

bool allDigits(const std::string& s)
{
    for (const unsigned char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return !s.empty();
}

struct MantissaInfo {
    bool grouped = false;
    int decimals = 0;
};

// Validates a mantissa against plain ^\d+(\.\d+)?$, grouped
// ^\d{1,3}(,\d{3})+(\.\d+)?$ or ^\.\d+$. When allowDecimal is false a
// '.' is rejected outright (parenthesized integers).
bool parseMantissa(const std::string& mantissa, bool allowDecimal, MantissaInfo& info)
{
    info = MantissaInfo{};
    if (mantissa.empty()) {
        return false;
    }
    std::string intPart = mantissa;
    std::string fracPart;
    const std::size_t dot = mantissa.find('.');
    if (dot != std::string::npos) {
        if (!allowDecimal) {
            return false;
        }
        if (mantissa.find('.', dot + 1) != std::string::npos) {
            return false;
        }
        intPart = mantissa.substr(0, dot);
        fracPart = mantissa.substr(dot + 1);
        if (!allDigits(fracPart)) {
            return false;
        }
        info.decimals = static_cast<int>(fracPart.size());
    }
    if (intPart.find(',') != std::string::npos) {
        info.grouped = true;
        std::size_t start = 0;
        bool first = true;
        while (start <= intPart.size()) {
            const std::size_t comma = intPart.find(',', start);
            const std::string part = intPart.substr(
                start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!allDigits(part)) {
                return false;
            }
            if (first) {
                if (part.size() > 3) {
                    return false;
                }
                first = false;
            } else if (part.size() != 3) {
                return false;
            }
            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
        return true;
    }
    if (intPart.empty()) {
        return dot != std::string::npos; // "^\.\d+$" (digits already checked)
    }
    return allDigits(intPart);
}

std::string stripCommas(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (c != ',') {
            out.push_back(c);
        }
    }
    return out;
}

// Strict numeric analysis of already-trimmed text. On success fills
// `out` (kind Number) and returns true.
bool analyzeNumeric(const std::string& trimmed, Inference& out)
{
    std::string s = trimmed;

    // Parenthesized negative: integer grouped/plain inside parens only.
    if (s.size() >= 3 && s.front() == '(' && s.back() == ')') {
        const std::string inner = s.substr(1, s.size() - 2);
        MantissaInfo info;
        if (!parseMantissa(inner, false, info)) {
            return false;
        }
        out.kind = Inference::Kind::Number;
        out.value = "-" + stripCommas(inner);
        out.numFmtId = 37; // #,##0 ;(#,##0)
        out.hasCustom = false;
        return true;
    }

    bool negative = false;
    bool currency = false;
    bool percent = false;
    if (!s.empty() && s.front() == '-') {
        negative = true;
        s.erase(s.begin());
    }
    if (!s.empty() && s.front() == '$') {
        currency = true;
        s.erase(s.begin());
        if (!negative && !s.empty() && s.front() == '-') {
            negative = true;
            s.erase(s.begin());
        }
    }
    if (!s.empty() && s.back() == '%') {
        percent = true;
        s.pop_back();
    }
    if (s.empty()) {
        return false;
    }

    // Optional exponent suffix.
    std::string mantissa = s;
    std::string exponent;
    bool hasExponent = false;
    const std::size_t epos = s.find_first_of("eE");
    if (epos != std::string::npos) {
        const std::string expPart = s.substr(epos);
        std::size_t i = 1;
        if (i < expPart.size() && (expPart[i] == '+' || expPart[i] == '-')) {
            ++i;
        }
        if (i >= expPart.size() || !allDigits(expPart.substr(i))) {
            return false;
        }
        hasExponent = true;
        exponent = expPart;
        mantissa = s.substr(0, epos);
    }

    MantissaInfo info;
    if (!parseMantissa(mantissa, true, info)) {
        return false;
    }

    const int d = info.decimals;
    const std::string cleaned =
        (negative ? "-" : "") + stripCommas(mantissa) + exponent;

    out.kind = Inference::Kind::Number;
    out.hasCustom = false;
    out.numFmtId = 0;
    out.customFormatCode.clear();

    if (percent) {
        double parsed = 0.0;
        try {
            parsed = std::stod(cleaned);
        } catch (...) {
            return false;
        }
        out.value = formatPercentValue(parsed / 100.0);
        out.numFmtId = (d == 0) ? 9 : 10; // 0% / 0.00%
        return true;
    }
    if (hasExponent) {
        // General format, value as written (commas stripped).
        out.value = cleaned;
        out.numFmtId = 0;
        return true;
    }
    out.value = cleaned;
    if (currency) {
        out.numFmtId = 44; // $#,##0.00 (parser approximation)
        return true;
    }
    if (info.grouped) {
        if (d == 0) {
            out.numFmtId = 3; // #,##0
        } else if (d == 2) {
            out.numFmtId = 4; // #,##0.00
        } else {
            out.hasCustom = true;
            out.customFormatCode = "#,##0." + std::string(static_cast<std::size_t>(d), '0');
        }
    } else {
        if (d == 0) {
            out.numFmtId = 1; // 0
        } else if (d == 2) {
            out.numFmtId = 2; // 0.00
        } else {
            out.hasCustom = true;
            out.customFormatCode = "0." + std::string(static_cast<std::size_t>(d), '0');
        }
    }
    return true;
}

// Inference for one effective-run cell. Rich multi-style runs skip
// typing entirely (shared string). Booleans require exactly one run.
Inference inferCell(const std::vector<EffRun>& runs, const std::string& trimmed)
{
    Inference inf;
    if (trimmed.empty() || richDistinct(runs)) {
        return inf;
    }
    if (runs.size() == 1 && trimmed == "TRUE") {
        inf.kind = Inference::Kind::Bool;
        inf.value = "1";
        return inf;
    }
    if (runs.size() == 1 && trimmed == "FALSE") {
        inf.kind = Inference::Kind::Bool;
        inf.value = "0";
        return inf;
    }
    if (isErrorText(trimmed)) {
        inf.kind = Inference::Kind::Error;
        inf.value = trimmed;
        return inf;
    }
    analyzeNumeric(trimmed, inf);
    return inf;
}

// ---------------------------------------------------------------------------
// Shared strings
// ---------------------------------------------------------------------------

std::string spacePreserveAttr(const std::string& text)
{
    if (text.empty()) {
        return "";
    }
    const unsigned char first = static_cast<unsigned char>(text.front());
    const unsigned char last = static_cast<unsigned char>(text.back());
    if (std::isspace(first) != 0 || std::isspace(last) != 0) {
        return " xml:space=\"preserve\"";
    }
    return "";
}

// <rPr> for one rich run. Flags are emitted explicitly (including
// val="0"/"none" falses) so a later run can override the cell font's
// true flags on reparse; color/size/family are always emitted.
std::string richRunPrXml(const FontKey& style)
{
    std::string inner;
    inner += "<rFonts latin=\"" + escapeXmlAttr(style.family) + "\"/>";
    inner += style.bold ? "<b/>" : "<b val=\"0\"/>";
    inner += style.italic ? "<i/>" : "<i val=\"0\"/>";
    inner += style.strikethrough ? "<strike/>" : "<strike val=\"0\"/>";
    inner += "<color rgb=\"" + hexArgb(style.color) + "\"/>";
    inner += "<sz val=\"" + formatDecimal(style.sizePt) + "\"/>";
    inner += style.underline ? "<u/>" : "<u val=\"none\"/>";
    return "<rPr>" + inner + "</rPr>";
}

std::string buildSiXml(const std::vector<EffRun>& runs)
{
    if (!richDistinct(runs)) {
        const std::string text = concatEff(runs);
        return "<si><t" + spacePreserveAttr(text) + ">" + escapeXmlText(text) +
               "</t></si>";
    }
    std::string xml = "<si>";
    for (const EffRun& run : runs) {
        xml += "<r>" + richRunPrXml(run.style) + "<t" +
               spacePreserveAttr(run.text) + ">" + escapeXmlText(run.text) +
               "</t></r>";
    }
    xml += "</si>";
    return xml;
}

struct SharedStrings {
    // Keyed by the serialized <si> itself (text + run styles), which
    // deduplicates exactly what uniqueCount counts.
    std::map<std::string, int> indexByXml;
    std::vector<std::string> siXmls;
    long long total = 0;

    int add(const std::string& siXml)
    {
        ++total;
        const auto it = indexByXml.find(siXml);
        if (it != indexByXml.end()) {
            return it->second;
        }
        const int idx = static_cast<int>(siXmls.size());
        indexByXml.emplace(siXml, idx);
        siXmls.push_back(siXml);
        return idx;
    }
};

// ---------------------------------------------------------------------------
// Relationships / media / parts helpers
// ---------------------------------------------------------------------------

struct RelEntry {
    std::string id;
    std::string type;
    std::string target;
};

class RelIds {
public:
    std::string add(const std::string& type, const std::string& target)
    {
        const std::string key = type + '\n' + target;
        const auto it = idByKey_.find(key);
        if (it != idByKey_.end()) {
            return it->second;
        }
        const std::string id = "rId" + std::to_string(next_++);
        entries_.push_back(RelEntry{id, type, target});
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

std::string buildRelsXml(const RelIds& rels)
{
    std::string xml = kXmlDecl;
    xml += "<Relationships xmlns=\"" + std::string(kPkgRelsNs) + "\">";
    for (const RelEntry& entry : rels.entries()) {
        xml += "<Relationship Id=\"" + escapeXmlAttr(entry.id) + "\" Type=\"" +
               escapeXmlAttr(entry.type) + "\" Target=\"" + escapeXmlAttr(entry.target) +
               "\"/>";
    }
    xml += "</Relationships>";
    return xml;
}

struct MediaItem {
    std::string filename; // xl/media/imageN.<ext>
    std::string extension;
    std::vector<std::uint8_t> bytes;
};

void appendStringPart(std::vector<ZipWriteEntry>& entries, const std::string& name,
                      const std::string& content)
{
    ZipWriteEntry entry;
    entry.name = name;
    entry.data.assign(content.begin(), content.end());
    entries.push_back(std::move(entry));
}

// ---------------------------------------------------------------------------
// Sheet names
// ---------------------------------------------------------------------------

std::string trimSheetNameEdges(std::string s)
{
    const auto trimmable = [](char c) { return c == ' ' || c == '\'' || c == '\t'; };
    while (!s.empty() && trimmable(s.front())) {
        s.erase(s.begin());
    }
    while (!s.empty() && trimmable(s.back())) {
        s.pop_back();
    }
    return s;
}

// Truncates to at most `maxCodePoints` UTF-8 code points (invalid bytes
// count as one each).
std::string truncateCodePoints(const std::string& s, std::size_t maxCodePoints)
{
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < s.size() && count < maxCodePoints) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t len = 1;
        if ((c & 0x80) == 0) {
            len = 1;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        i += len;
        ++count;
    }
    if (i > s.size()) {
        i = s.size();
    }
    return s.substr(0, i);
}

std::string sanitizeSheetName(const std::string& raw, int oneBasedIndex)
{
    std::string s = raw;
    for (char& c : s) {
        switch (c) {
        case '[': case ']': case ':': case '*': case '?': case '/': case '\\':
            c = '_';
            break;
        default:
            break;
        }
    }
    s = trimSheetNameEdges(s);
    s = truncateCodePoints(s, 31);
    s = trimSheetNameEdges(s);
    if (s.empty()) {
        s = "Sheet" + std::to_string(oneBasedIndex);
    }
    return s;
}

std::string makeUniqueSheetName(const std::string& base, std::set<std::string>& usedLower)
{
    if (usedLower.insert(toLowerCopy(base)).second) {
        return base;
    }
    for (int n = 2;; ++n) {
        const std::string suffix = "_" + std::to_string(n);
        std::string candidate = trimSheetNameEdges(
            truncateCodePoints(base, 31 - suffix.size())) +
            suffix;
        if (usedLower.insert(toLowerCopy(candidate)).second) {
            return candidate;
        }
    }
}

// ---------------------------------------------------------------------------
// Page setup helpers
// ---------------------------------------------------------------------------

int paperSizeFor(const PageSetup& page, const double*& outW, const double*& outH)
{
    static const double kA4W = 595.28, kA4H = 841.89;
    static const double kLetterW = 612.0, kLetterH = 792.0;
    static const double kA3W = 841.89, kA3H = 1190.55;
    struct Candidate {
        int id;
        const double* w;
        const double* h;
    };
    static const Candidate kCandidates[] = {
        {9, &kA4W, &kA4H}, {1, &kLetterW, &kLetterH}, {8, &kA3W, &kA3H}};
    const double w = page.widthPt > 0 ? page.widthPt : kA4W;
    const double h = page.heightPt > 0 ? page.heightPt : kA4H;
    outW = &w;
    outH = &h;
    for (const Candidate& cand : kCandidates) {
        const bool portrait = std::fabs(w - *cand.w) <= 2.0 && std::fabs(h - *cand.h) <= 2.0;
        const bool landscape =
            std::fabs(w - *cand.h) <= 2.0 && std::fabs(h - *cand.w) <= 2.0;
        if (portrait || landscape) {
            return cand.id;
        }
    }
    return 9; // A4 fallback
}

double marginInches(double pt)
{
    return pt > 0 ? pt / 72.0 : 0.0;
}

// ---------------------------------------------------------------------------
// Writer implementation (style tables + shared strings + media)
// ---------------------------------------------------------------------------

struct PendingImage {
    std::vector<std::uint8_t> bytes;
    std::string mimeType;
    double widthPt = 0;
    double heightPt = 0;
    std::string altText;
};

struct SheetBuild {
    std::string xml;         // worksheet part
    std::string relsXml;     // sheet rels (empty when no drawing)
    std::string drawingXml;  // drawing part (empty when no drawing)
    std::string drawingPart; // e.g. xl/drawings/drawing2.xml
    RelIds drawingRels;
    bool hasDrawing = false;
    int firstTableStartRow = -1;
    bool firstTableHasHeader = false;
};

class WriterImpl {
public:
    const ConversionContext* ctx = nullptr;
    SharedStrings shared;
    std::vector<MediaItem> media;
    int nextDrawingId = 1;

    // Style tables (built by the pre-scan, then looked up during sheet
    // emission; registrations are idempotent map hits).
    std::vector<FontKey> fonts;
    std::map<std::string, int> fontIds;
    std::vector<Color> solidFills; // fill ids start at 2
    std::map<std::string, int> fillIds;
    std::vector<std::pair<int, std::string>> customFormats; // (id, code), id order
    std::map<std::string, int> customFormatIds;
    std::vector<XfKey> cellXfs;
    std::map<std::string, int> xfIds;

    WriterImpl()
    {
        fonts.push_back(defaultFontKey());
        fontIds.emplace(fontKeyString(defaultFontKey()), 0);
        cellXfs.push_back(XfKey{});
        xfIds.emplace(xfKeyString(XfKey{}), 0);
    }

    bool checkCancelled() const
    {
        return ctx != nullptr && ctx->isCancelled();
    }

    int fontIdFor(const FontKey& key)
    {
        const std::string ks = fontKeyString(key);
        const auto it = fontIds.find(ks);
        if (it != fontIds.end()) {
            return it->second;
        }
        const int id = static_cast<int>(fonts.size());
        fonts.push_back(key);
        fontIds.emplace(ks, id);
        return id;
    }

    int fillIdFor(const std::optional<Color>& fill)
    {
        if (!fill.has_value()) {
            return 0;
        }
        const std::string ks = hexRgb(*fill);
        const auto it = fillIds.find(ks);
        if (it != fillIds.end()) {
            return it->second;
        }
        const int id = 2 + static_cast<int>(solidFills.size());
        solidFills.push_back(Color{fill->r, fill->g, fill->b, 255});
        fillIds.emplace(ks, id);
        return id;
    }

    int customFormatId(const std::string& code)
    {
        const auto it = customFormatIds.find(code);
        if (it != customFormatIds.end()) {
            return it->second;
        }
        const int id = 164 + static_cast<int>(customFormats.size());
        customFormats.push_back({id, code});
        customFormatIds.emplace(code, id);
        return id;
    }

    int xfIdFor(int fontId, int fillId, int borderId, int numFmtId, Alignment alignment)
    {
        const XfKey key{fontId, fillId, borderId, numFmtId, alignment};
        const std::string ks = xfKeyString(key);
        const auto it = xfIds.find(ks);
        if (it != xfIds.end()) {
            return it->second;
        }
        const int id = static_cast<int>(cellXfs.size());
        cellXfs.push_back(key);
        xfIds.emplace(ks, id);
        return id;
    }

    static FontKey firstRunFont(const std::vector<EffRun>& runs)
    {
        return runs.empty() ? defaultFontKey() : runs.front().style;
    }

    int numFmtIdFor(const Inference& inf)
    {
        return inf.hasCustom ? customFormatId(inf.customFormatCode) : inf.numFmtId;
    }

    int tableCellXfId(const TableCell& cell, const std::vector<EffRun>& runs)
    {
        const int fontId = fontIdFor(firstRunFont(runs));
        const int fillId = fillIdFor(cell.fill);
        const int borderId = cell.border ? 1 : 0;
        const Inference inf = inferCell(runs, trimCopy(concatEff(runs)));
        const int numFmtId = numFmtIdFor(inf);
        return xfIdFor(fontId, fillId, borderId, numFmtId, cell.alignment);
    }

    int paragraphXfId(const Paragraph& para, const std::vector<EffRun>& runs)
    {
        const int fontId = fontIdFor(firstRunFont(runs));
        return xfIdFor(fontId, 0, 0, 0, para.alignment);
    }

    // Pre-scan: registers fonts/fills/custom formats/xfs for every
    // table cell and paragraph-as-row cell, in document order.
    void prescanSection(const Section& section)
    {
        for (const Block& block : section.blocks) {
            if (const Paragraph* para = std::get_if<Paragraph>(&block)) {
                (void)paragraphXfId(*para, flattenParagraphs({*para}));
            } else if (const Table* table = std::get_if<Table>(&block)) {
                for (const auto& row : table->rows) {
                    for (const TableCell& cell : row) {
                        (void)tableCellXfId(cell, flattenParagraphs(cell.paragraphs));
                    }
                }
            }
        }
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

    int addMedia(const std::vector<std::uint8_t>& bytes, const std::string& mime)
    {
        MediaItem item;
        item.extension = extensionForMime(mime);
        item.filename = "xl/media/image" + std::to_string(media.size() + 1) + "." +
                        item.extension;
        item.bytes = bytes;
        media.push_back(std::move(item));
        return static_cast<int>(media.size()) - 1;
    }

    std::string tableCellXml(const TableCell& cell, int row, int colZeroBased)
    {
        const std::vector<EffRun> runs = flattenParagraphs(cell.paragraphs);
        const int xfId = tableCellXfId(cell, runs);
        const std::string ref = colLetter(colZeroBased + 1) + std::to_string(row);
        const std::string sAttr = " s=\"" + std::to_string(xfId) + "\"";
        const std::string trimmed = trimCopy(concatEff(runs));
        if (trimmed.empty()) {
            // Styled empty cell: fills/borders/font survive the round-trip.
            return "<c r=\"" + ref + "\"" + sAttr + "/>";
        }
        const Inference inf = inferCell(runs, trimmed);
        if (inf.kind == Inference::Kind::Bool) {
            return "<c r=\"" + ref + "\"" + sAttr + " t=\"b\"><v>" + inf.value +
                   "</v></c>";
        }
        if (inf.kind == Inference::Kind::Error) {
            return "<c r=\"" + ref + "\"" + sAttr + " t=\"e\"><v>" +
                   escapeXmlText(inf.value) + "</v></c>";
        }
        if (inf.kind == Inference::Kind::Number) {
            return "<c r=\"" + ref + "\"" + sAttr + "><v>" + inf.value + "</v></c>";
        }
        const int idx = shared.add(buildSiXml(runs));
        return "<c r=\"" + ref + "\"" + sAttr + " t=\"s\"><v>" + std::to_string(idx) +
               "</v></c>";
    }

    std::string paragraphCellXml(const Paragraph& para, int row)
    {
        const std::vector<EffRun> runs = flattenParagraphs({para});
        const int xfId = paragraphXfId(para, runs);
        const std::string ref = "A" + std::to_string(row);
        const std::string sAttr = " s=\"" + std::to_string(xfId) + "\"";
        if (trimCopy(concatEff(runs)).empty()) {
            return "<c r=\"" + ref + "\"" + sAttr + "/>";
        }
        // Paragraph-as-row cells are always shared strings (rich-capable);
        // numeric/bool inference is a table-cell feature.
        const int idx = shared.add(buildSiXml(runs));
        return "<c r=\"" + ref + "\"" + sAttr + " t=\"s\"><v>" + std::to_string(idx) +
               "</v></c>";
    }

    SheetBuild buildSheet(const Section& section, std::size_t sheetIndex,
                          const ConversionOptions& opts)
    {
        SheetBuild built;
        std::string rowsXml;
        std::vector<std::string> merges;
        std::vector<PendingImage> images;
        int maxRow = 0;
        int maxCol = 0;
        int curRow = 1;
        bool placedContent = false;

        for (const Block& block : section.blocks) {
            if (checkCancelled()) {
                break;
            }
            if (const Paragraph* para = std::get_if<Paragraph>(&block)) {
                if (placedContent) {
                    ++curRow; // blank separator row between blocks
                }
                rowsXml += "<row r=\"" + std::to_string(curRow) + "\">" +
                           paragraphCellXml(*para, curRow) + "</row>";
                maxRow = std::max(maxRow, curRow);
                maxCol = std::max(maxCol, 1);
                ++curRow;
                placedContent = true;
            } else if (const Table* table = std::get_if<Table>(&block)) {
                if (placedContent) {
                    ++curRow;
                }
                if (built.firstTableStartRow < 0) {
                    built.firstTableStartRow = curRow;
                    built.firstTableHasHeader = table->hasHeaderRow;
                }
                struct Started {
                    int col = 0;
                    int span = 1;
                    int rowspan = 1;
                };
                // active[c] = rows (incl. current) column c (0-based)
                // stays covered by a rowspan from an earlier row. Model
                // rows omit covered cells, so placement skips them.
                std::vector<int> active;
                for (const auto& row : table->rows) {
                    if (checkCancelled()) {
                        break;
                    }
                    const std::vector<int> before = active;
                    std::string rowXml;
                    std::vector<Started> started;
                    int col = 0;
                    for (const TableCell& cell : row) {
                        while (col < static_cast<int>(before.size()) && before[col] > 0) {
                            ++col;
                        }
                        const int span = std::max(1, cell.colspan);
                        const int rowspan = std::max(1, cell.rowspan);
                        rowXml += tableCellXml(cell, curRow, col);
                        if (span > 1 || rowspan > 1) {
                            merges.push_back(colLetter(col + 1) +
                                             std::to_string(curRow) + ":" +
                                             colLetter(col + span) +
                                             std::to_string(curRow + rowspan - 1));
                        }
                        if (rowspan > 1) {
                            started.push_back(Started{col, span, rowspan});
                        }
                        maxRow = std::max(maxRow, curRow + rowspan - 1);
                        maxCol = std::max(maxCol, col + span);
                        col += span;
                    }
                    if (!rowXml.empty()) {
                        rowsXml += "<row r=\"" + std::to_string(curRow) + "\">" + rowXml +
                                   "</row>";
                    }
                    const int extent = std::max(static_cast<int>(before.size()), col);
                    std::vector<int> after(static_cast<std::size_t>(extent), 0);
                    for (int c = 0; c < extent; ++c) {
                        if (c < static_cast<int>(before.size()) && before[c] > 0) {
                            after[static_cast<std::size_t>(c)] =
                                before[static_cast<std::size_t>(c)] - 1;
                        }
                    }
                    for (const Started& s : started) {
                        for (int c = s.col; c < s.col + s.span && c < extent; ++c) {
                            after[static_cast<std::size_t>(c)] = s.rowspan - 1;
                        }
                    }
                    active = std::move(after);
                    ++curRow;
                }
                if (!table->rows.empty()) {
                    placedContent = true;
                }
            } else if (const ImageBlock* image = std::get_if<ImageBlock>(&block)) {
                PendingImage pending;
                if (loadImageBytes(*image, pending.bytes)) {
                    pending.mimeType = image->mimeType;
                    pending.widthPt = image->widthPt;
                    pending.heightPt = image->heightPt;
                    pending.altText = image->altText;
                    images.push_back(std::move(pending));
                }
                // Images occupy no rows; they anchor below all content.
            }
        }

        // Drawings: one anchor per image, starting two rows below the
        // last content row (maxRow+2 in 1-based terms).
        std::string drawingRelId;
        if (!images.empty()) {
            built.hasDrawing = true;
            built.drawingPart = "xl/drawings/drawing" +
                                std::to_string(sheetIndex + 1) + ".xml";
            RelIds sheetRels;
            drawingRelId = sheetRels.add(kRelDrawing, "../drawings/drawing" +
                                                          std::to_string(sheetIndex + 1) +
                                                          ".xml");
            built.relsXml = buildRelsXml(sheetRels);

            std::string drawingXml = kXmlDecl;
            drawingXml += "<xdr:wsDr xmlns:xdr=\"" + std::string(kNsXdr) +
                          "\" xmlns:a=\"" + std::string(kNsA) + "\" xmlns:r=\"" +
                          std::string(kNsR) + "\">";
            for (std::size_t i = 0; i < images.size(); ++i) {
                const PendingImage& image = images[i];
                const int mediaIdx = addMedia(image.bytes, image.mimeType);
                const MediaItem& item = media[static_cast<std::size_t>(mediaIdx)];
                const std::string relTarget =
                    "../" + item.filename.substr(std::string("xl/").size());
                const std::string relId = built.drawingRels.add(kRelImage, relTarget);

                double wPt = image.widthPt;
                double hPt = image.heightPt;
                if (!(wPt > 0 && hPt > 0)) {
                    double pxW = 0.0;
                    double pxH = 0.0;
                    if (sniffPixelDims(image.bytes, pxW, pxH)) {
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

                const long long anchorRowZeroBased =
                    static_cast<long long>(maxRow) + 1 + static_cast<long long>(i);
                const int drawingId = nextDrawingId++;
                const std::string imageName = "Image " + std::to_string(drawingId);
                const std::string cxStr = std::to_string(cx);
                const std::string cyStr = std::to_string(cy);

                drawingXml += "<xdr:oneCellAnchor>";
                drawingXml += "<xdr:from><xdr:col>0</xdr:col><xdr:colOff>0</xdr:colOff>"
                              "<xdr:row>" +
                              std::to_string(anchorRowZeroBased) +
                              "</xdr:row><xdr:rowOff>0</xdr:rowOff></xdr:from>";
                drawingXml += "<xdr:ext cx=\"" + cxStr + "\" cy=\"" + cyStr + "\"/>";
                drawingXml += "<xdr:pic>";
                drawingXml += "<xdr:nvPicPr><xdr:cNvPr id=\"" +
                              std::to_string(drawingId) + "\" name=\"" +
                              escapeXmlAttr(imageName) + "\"";
                if (!image.altText.empty()) {
                    drawingXml += " descr=\"" + escapeXmlAttr(normalizeBreaks(image.altText)) +
                                  "\"";
                }
                drawingXml += "/></xdr:nvPicPr>";
                drawingXml += "<xdr:blipFill><a:blip r:embed=\"" + escapeXmlAttr(relId) +
                              "\"/><a:stretch><a:fillRect/></a:stretch></xdr:blipFill>";
                drawingXml += "<xdr:spPr><a:xfrm><a:ext cx=\"" + cxStr + "\" cy=\"" +
                              cyStr + "\"/></a:xfrm>";
                drawingXml += "<a:prstGeom prst=\"rect\"><a:avLst/></a:prstGeom>"
                              "</xdr:spPr>";
                drawingXml += "</xdr:pic></xdr:oneCellAnchor>";
            }
            drawingXml += "</xdr:wsDr>";
            built.drawingXml = drawingXml;
        }

        // <cols> from the first table in this section with widths.
        std::string colsXml;
        for (const Block& block : section.blocks) {
            const Table* table = std::get_if<Table>(&block);
            if (table == nullptr || table->columnWidthsPt.empty()) {
                continue;
            }
            colsXml = "<cols>";
            for (std::size_t i = 0; i < table->columnWidthsPt.size(); ++i) {
                // Inverse of the parser's (chars*7+5)*0.75 pt formula.
                double chars = ((table->columnWidthsPt[i] / 0.75) - 5.0) / 7.0;
                chars = std::min(255.0, std::max(0.0, chars));
                const std::string idx = std::to_string(i + 1);
                colsXml += "<col min=\"" + idx + "\" max=\"" + idx + "\" width=\"" +
                           formatFixed2(chars) + "\" customWidth=\"1\"/>";
            }
            colsXml += "</cols>";
            break;
        }

        const double* pageW = nullptr;
        const double* pageH = nullptr;
        const int paper = paperSizeFor(section.page, pageW, pageH);
        const bool fit = opts.excel.fitToPage;
        const bool landscape = *pageW > *pageH;

        std::string xml = kXmlDecl;
        xml += "<worksheet xmlns=\"" + std::string(kNsMain) + "\" xmlns:r=\"" +
               std::string(kNsR) + "\">";
        if (fit) {
            xml += "<sheetPr><pageSetUpPr fitToPage=\"1\"/></sheetPr>";
        }
        const std::string dimension =
            maxRow > 0 ? "A1:" + colLetter(maxCol) + std::to_string(maxRow) : "A1";
        xml += "<dimension ref=\"" + dimension + "\"/>";
        xml += "<sheetViews><sheetView workbookViewId=\"0\"";
        if (sheetIndex == 0) {
            xml += " tabSelected=\"1\"";
        }
        xml += "/></sheetViews>";
        xml += "<sheetFormatPr defaultColWidth=\"10\" baseColWidth=\"8\" "
               "defaultRowHeight=\"15\" customHeight=\"0\"/>";
        xml += colsXml;
        if (rowsXml.empty()) {
            xml += "<sheetData/>";
        } else {
            xml += "<sheetData>" + rowsXml + "</sheetData>";
        }
        if (!merges.empty()) {
            xml += "<mergeCells count=\"" + std::to_string(merges.size()) + "\">";
            for (const std::string& merge : merges) {
                xml += "<mergeCell ref=\"" + escapeXmlAttr(merge) + "\"/>";
            }
            xml += "</mergeCells>";
        }
        xml += "<pageMargins left=\"" + formatDecimal(marginInches(section.page.marginLeftPt)) +
               "\" right=\"" + formatDecimal(marginInches(section.page.marginRightPt)) +
               "\" top=\"" + formatDecimal(marginInches(section.page.marginTopPt)) +
               "\" bottom=\"" + formatDecimal(marginInches(section.page.marginBottomPt)) +
               "\" header=\"0.3\" footer=\"0.3\"/>";
        xml += "<pageSetup paperSize=\"" + std::to_string(paper) + "\" orientation=\"" +
               (landscape ? "landscape" : "portrait") + "\"";
        if (fit) {
            xml += " fitToWidth=\"1\" fitToHeight=\"0\"";
        }
        xml += "/>";
        if (built.hasDrawing) {
            xml += "<drawing r:id=\"" + escapeXmlAttr(drawingRelId) + "\"/>";
        }
        xml += "</worksheet>";
        built.xml = xml;
        return built;
    }

    std::string stylesXml() const
    {
        std::string xml = kXmlDecl;
        xml += "<styleSheet xmlns=\"" + std::string(kNsMain) + "\">";

        if (!customFormats.empty()) {
            xml += "<numFmts count=\"" + std::to_string(customFormats.size()) + "\">";
            for (const auto& entry : customFormats) {
                xml += "<numFmt numFmtId=\"" + std::to_string(entry.first) +
                       "\" formatCode=\"" + escapeXmlAttr(entry.second) + "\"/>";
            }
            xml += "</numFmts>";
        }

        xml += "<fonts count=\"" + std::to_string(fonts.size()) + "\">";
        for (const FontKey& font : fonts) {
            xml += "<font>";
            if (font.bold) {
                xml += "<b/>";
            }
            if (font.italic) {
                xml += "<i/>";
            }
            if (font.underline) {
                xml += "<u/>";
            }
            if (font.strikethrough) {
                xml += "<strike/>";
            }
            xml += "<sz val=\"" + formatDecimal(font.sizePt) + "\"/>";
            xml += "<color rgb=\"" + hexArgb(font.color) + "\"/>";
            xml += "<name val=\"" +
                   escapeXmlAttr(font.family.empty() ? "Calibri" : font.family) + "\"/>";
            xml += "</font>";
        }
        xml += "</fonts>";

        xml += "<fills count=\"" + std::to_string(2 + solidFills.size()) + "\">";
        xml += "<fill><patternFill patternType=\"none\"/></fill>";
        xml += "<fill><patternFill patternType=\"gray125\"/></fill>";
        for (const Color& fill : solidFills) {
            xml += "<fill><patternFill patternType=\"solid\"><fgColor rgb=\"" +
                   hexArgb(fill) +
                   "\"/><bgColor indexed=\"64\"/></patternFill></fill>";
        }
        xml += "</fills>";

        xml += "<borders count=\"2\">";
        xml += "<border/>";
        xml += "<border><left style=\"thin\"/><right style=\"thin\"/><top style=\"thin\"/>"
               "<bottom style=\"thin\"/></border>";
        xml += "</borders>";

        xml += "<cellStyleXfs count=\"1\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" "
               "borderId=\"0\" xfId=\"0\"/></cellStyleXfs>";

        xml += "<cellXfs count=\"" + std::to_string(cellXfs.size()) + "\">";
        for (const XfKey& xf : cellXfs) {
            xml += "<xf numFmtId=\"" + std::to_string(xf.numFmtId) + "\" fontId=\"" +
                   std::to_string(xf.fontId) + "\" fillId=\"" + std::to_string(xf.fillId) +
                   "\" borderId=\"" + std::to_string(xf.borderId) + "\" xfId=\"0\"";
            if (xf.numFmtId != 0) {
                xml += " applyNumberFormat=\"1\"";
            }
            if (xf.fontId != 0) {
                xml += " applyFont=\"1\"";
            }
            if (xf.fillId != 0) {
                xml += " applyFill=\"1\"";
            }
            if (xf.borderId != 0) {
                xml += " applyBorder=\"1\"";
            }
            const bool hasAlignment = xf.alignment != Alignment::Left;
            if (hasAlignment) {
                xml += " applyAlignment=\"1\"";
            }
            if (hasAlignment) {
                xml += "><alignment horizontal=\"" + alignmentValue(xf.alignment) +
                       "\" vertical=\"center\"/></xf>";
            } else {
                xml += "/>";
            }
        }
        xml += "</cellXfs>";
        xml += "</styleSheet>";
        return xml;
    }

    std::string sharedStringsXml() const
    {
        std::string xml = kXmlDecl;
        xml += "<sst xmlns=\"" + std::string(kNsMain) + "\" count=\"" +
               std::to_string(shared.total) + "\" uniqueCount=\"" +
               std::to_string(shared.siXmls.size()) + "\">";
        for (const std::string& si : shared.siXmls) {
            xml += si;
        }
        xml += "</sst>";
        return xml;
    }
};

std::string buildCoreXml(const Document& doc)
{
    std::string xml = kXmlDecl;
    xml += "<cp:coreProperties "
           "xmlns:cp=\"http://schemas.openxmlformats.org/package/2006/metadata/core-properties\" "
           "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
           "xmlns:dcterms=\"http://purl.org/dc/terms/\" "
           "xmlns:dcmitype=\"http://purl.org/dc/dcmitype/\" "
           "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">";
    if (!doc.author.empty()) {
        xml += "<dc:creator>" + escapeXmlText(doc.author) + "</dc:creator>";
    }
    if (!doc.title.empty()) {
        xml += "<dc:title>" + escapeXmlText(doc.title) + "</dc:title>";
    }
    xml += "</cp:coreProperties>";
    return xml;
}

std::string buildRootRelsXml()
{
    std::string xml = kXmlDecl;
    xml += "<Relationships xmlns=\"" + std::string(kPkgRelsNs) + "\">";
    xml += "<Relationship Id=\"rId1\" Type=\"" + std::string(kRelOfficeDocument) +
           "\" Target=\"xl/workbook.xml\"/>";
    xml += "<Relationship Id=\"rId2\" Type=\"" + std::string(kRelCoreProperties) +
           "\" Target=\"docProps/core.xml\"/>";
    xml += "</Relationships>";
    return xml;
}

std::string buildContentTypesXml(std::size_t sheetCount,
                                 const std::vector<SheetBuild>& sheets)
{
    std::string xml = kXmlDecl;
    xml += "<Types xmlns=\"" + std::string(kContentTypesNs) + "\">";
    xml += "<Default Extension=\"rels\" "
           "ContentType=\"application/vnd.openxmlformats-officedocument.package.relationships+xml\"/>";
    xml += "<Default Extension=\"xml\" ContentType=\"application/xml\"/>";
    const auto imageDefault = [&xml](const char* ext) {
        xml += std::string("<Default Extension=\"") + ext + "\" ContentType=\"" +
               mimeForExtension(ext) + "\"/>";
    };
    imageDefault("png");
    imageDefault("jpg");
    imageDefault("jpeg");
    imageDefault("gif");
    imageDefault("bmp");
    imageDefault("webp");

    const auto overridePart = [&xml](const std::string& partName,
                                     const std::string& contentType) {
        xml += "<Override PartName=\"/" + escapeXmlAttr(partName) + "\" ContentType=\"" +
               escapeXmlAttr(contentType) + "\"/>";
    };
    overridePart("xl/workbook.xml",
                 "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml");
    for (std::size_t i = 0; i < sheetCount; ++i) {
        overridePart("xl/worksheets/sheet" + std::to_string(i + 1) + ".xml",
                     "application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml");
    }
    overridePart("xl/styles.xml",
                 "application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml");
    overridePart("xl/sharedStrings.xml",
                 "application/vnd.openxmlformats-officedocument.spreadsheetml.sharedStrings+xml");
    overridePart("docProps/core.xml",
                 "application/vnd.openxmlformats-officedocument.core-properties+xml");
    for (const SheetBuild& sheet : sheets) {
        if (sheet.hasDrawing) {
            overridePart(sheet.drawingPart,
                         "application/vnd.openxmlformats-officedocument.drawing+xml");
        }
    }
    xml += "</Types>";
    return xml;
}

} // namespace

Format XlsxWriter::format() const
{
    return Format::Xlsx;
}

ConvertResult XlsxWriter::render(const Document& doc, const std::string& outputPath,
                                 const ConversionOptions& opts,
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
        job.outputFormat = Format::Xlsx;
        job.status = JobStatus::Running;
        job.progress = std::min(1.0, std::max(0.0, frac));
        ctx.report(job);
    };
    reportProgress(0.0);

    // No sections: one implicit default (A4) section still produces a
    // valid single-sheet workbook.
    Section implicitSection;
    std::vector<const Section*> sections;
    if (doc.sections.empty()) {
        sections.push_back(&implicitSection);
    } else {
        for (const Section& section : doc.sections) {
            sections.push_back(&section);
        }
    }

    // Sheet names: the configured name applies only to a single-sheet
    // workbook; otherwise Sheet{idx+1}. Sanitized and deduplicated
    // case-insensitively.
    std::vector<std::string> sheetNames;
    {
        std::set<std::string> usedLower;
        for (std::size_t i = 0; i < sections.size(); ++i) {
            std::string raw;
            if (sections.size() == 1 && !opts.excel.sheetName.empty()) {
                raw = opts.excel.sheetName;
            } else {
                raw = "Sheet" + std::to_string(i + 1);
            }
            sheetNames.push_back(
                makeUniqueSheetName(sanitizeSheetName(raw, static_cast<int>(i + 1)),
                                    usedLower));
        }
    }

    // Style tables first: fonts/fills/custom number formats/xfs are
    // all registered by scanning every cell before any sheet is built.
    for (const Section* section : sections) {
        impl.prescanSection(*section);
    }
    if (impl.checkCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    std::vector<SheetBuild> sheets;
    sheets.reserve(sections.size());
    for (std::size_t i = 0; i < sections.size(); ++i) {
        if (impl.checkCancelled()) {
            return ConvertResult{false, "Cancelled"};
        }
        sheets.push_back(impl.buildSheet(*sections[i], i, opts));
        reportProgress(0.05 + 0.75 * static_cast<double>(i + 1) /
                                  static_cast<double>(sections.size()));
    }
    if (impl.checkCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    reportProgress(0.85);

    // Workbook relationships: sheets in order, then styles/sharedStrings.
    RelIds workbookRels;
    std::vector<std::string> sheetRelIds;
    for (std::size_t i = 0; i < sections.size(); ++i) {
        sheetRelIds.push_back(workbookRels.add(
            kRelWorksheet, "worksheets/sheet" + std::to_string(i + 1) + ".xml"));
    }
    workbookRels.add(kRelStyles, "styles.xml");
    workbookRels.add(kRelSharedStrings, "sharedStrings.xml");

    // xl/workbook.xml (+ Print_Titles defined names).
    std::string workbookXml = kXmlDecl;
    workbookXml += "<workbook xmlns=\"" + std::string(kNsMain) + "\" xmlns:r=\"" +
                   std::string(kNsR) + "\">";
    workbookXml += "<bookViews><workbookView activeTab=\"0\"/></bookViews>";
    workbookXml += "<sheets>";
    for (std::size_t i = 0; i < sections.size(); ++i) {
        workbookXml += "<sheet name=\"" + escapeXmlAttr(sheetNames[i]) +
                       "\" sheetId=\"" + std::to_string(i + 1) + "\" r:id=\"" +
                       escapeXmlAttr(sheetRelIds[i]) + "\"/>";
    }
    workbookXml += "</sheets>";
    if (opts.excel.repeatHeaderRow) {
        std::string definedNames;
        for (std::size_t i = 0; i < sheets.size(); ++i) {
            if (sheets[i].firstTableStartRow == 1 && sheets[i].firstTableHasHeader) {
                std::string quoted = sheetNames[i];
                std::string escaped;
                for (const char c : quoted) {
                    if (c == '\'') {
                        escaped += "''";
                    } else {
                        escaped.push_back(c);
                    }
                }
                definedNames += "<definedName name=\"_xlnm.Print_Titles\" localSheetId=\"" +
                                std::to_string(i) + "\">'" + escapeXmlText(escaped) +
                                "'!$1:$1</definedName>";
            }
        }
        if (!definedNames.empty()) {
            workbookXml += "<definedNames>" + definedNames + "</definedNames>";
        }
    }
    workbookXml += "</workbook>";

    if (impl.checkCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    // Assemble the package in a fixed part order (deterministic).
    // Everything is generated in memory first; the archive is written
    // by a single writeZipFile call at the end, so a failure before
    // that point leaves no partial output file behind.
    std::vector<ZipWriteEntry> entries;
    appendStringPart(entries, "[Content_Types].xml",
                     buildContentTypesXml(sections.size(), sheets));
    appendStringPart(entries, "_rels/.rels", buildRootRelsXml());
    appendStringPart(entries, "docProps/core.xml", buildCoreXml(doc));
    appendStringPart(entries, "xl/workbook.xml", workbookXml);
    appendStringPart(entries, "xl/_rels/workbook.xml.rels", buildRelsXml(workbookRels));
    appendStringPart(entries, "xl/styles.xml", impl.stylesXml());
    appendStringPart(entries, "xl/sharedStrings.xml", impl.sharedStringsXml());

    for (std::size_t i = 0; i < sheets.size(); ++i) {
        const std::string sheetName =
            "xl/worksheets/sheet" + std::to_string(i + 1) + ".xml";
        appendStringPart(entries, sheetName, sheets[i].xml);
        if (sheets[i].hasDrawing) {
            appendStringPart(entries,
                             "xl/worksheets/_rels/sheet" + std::to_string(i + 1) +
                                 ".xml.rels",
                             sheets[i].relsXml);
        }
    }
    for (const SheetBuild& sheet : sheets) {
        if (sheet.hasDrawing) {
            appendStringPart(entries, sheet.drawingPart, sheet.drawingXml);
            const std::string fileName =
                sheet.drawingPart.substr(sheet.drawingPart.rfind('/') + 1);
            if (!sheet.drawingRels.empty()) {
                appendStringPart(entries, "xl/drawings/_rels/" + fileName + ".rels",
                                 buildRelsXml(sheet.drawingRels));
            }
        }
    }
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
