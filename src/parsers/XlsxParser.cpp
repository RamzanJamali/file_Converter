#include "parsers/XlsxParser.hpp"

#include "parsers/ExcelNumberFormat.hpp"
#include "util/ZipReader.hpp"

#include <pugixml.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fc {

namespace {

// ---------------------------------------------------------------------------
// XML helpers (local names, namespace prefixes ignored; spreadsheetML
// sheet/style parts usually use the default namespace unprefixed)
// ---------------------------------------------------------------------------

std::string localName(const std::string& name)
{
    const std::size_t pos = name.rfind(':');
    return pos == std::string::npos ? name : name.substr(pos + 1);
}

std::string lowerCopy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trimCopy(const std::string& s)
{
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) --e;
    return s.substr(b, e - b);
}

bool isElement(const pugi::xml_node& node)
{
    return node.type() == pugi::node_element;
}

pugi::xml_node childByLocal(const pugi::xml_node& node, const std::string& local)
{
    if (!node) {
        return pugi::xml_node();
    }
    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
        if (isElement(child) && localName(child.name()) == local) {
            return child;
        }
    }
    return pugi::xml_node();
}

std::vector<pugi::xml_node> childrenByLocal(const pugi::xml_node& node, const std::string& local)
{
    std::vector<pugi::xml_node> out;
    if (!node) {
        return out;
    }
    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
        if (isElement(child) && localName(child.name()) == local) {
            out.push_back(child);
        }
    }
    return out;
}

std::optional<std::string> attrByLocal(const pugi::xml_node& node, const std::string& local)
{
    if (!node) {
        return std::nullopt;
    }
    for (pugi::xml_attribute attr = node.first_attribute(); attr; attr = attr.next_attribute()) {
        if (localName(attr.name()) == local) {
            return std::string(attr.value());
        }
    }
    return std::nullopt;
}

std::string attrByLocalOr(const pugi::xml_node& node, const std::string& local,
                          const std::string& fallback = "")
{
    const auto v = attrByLocal(node, local);
    return v.has_value() ? *v : fallback;
}

pugi::xml_node findFirstDescendantByLocal(const pugi::xml_node& node, const std::string& local)
{
    if (!node) {
        return pugi::xml_node();
    }
    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
        if (!isElement(child)) {
            continue;
        }
        if (localName(child.name()) == local) {
            return child;
        }
        pugi::xml_node found = findFirstDescendantByLocal(child, local);
        if (found) {
            return found;
        }
    }
    return pugi::xml_node();
}

void collectDescendantsByLocal(const pugi::xml_node& node, const std::string& local,
                               std::vector<pugi::xml_node>& out)
{
    if (!node) {
        return;
    }
    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
        if (!isElement(child)) {
            continue;
        }
        if (localName(child.name()) == local) {
            out.push_back(child);
        }
        collectDescendantsByLocal(child, local, out);
    }
}

std::string elementText(const pugi::xml_node& node)
{
    std::string out;
    if (!node) {
        return out;
    }
    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
            out += child.text().get();
        }
    }
    return out;
}

std::optional<long long> parseIntValue(const std::string& s)
{
    try {
        std::size_t used = 0;
        const long long v = std::stoll(trimCopy(s), &used);
        if (used == 0) {
            return std::nullopt;
        }
        return v;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<double> parseDoubleValue(const std::string& s)
{
    try {
        std::size_t used = 0;
        const double v = std::stod(trimCopy(s), &used);
        if (used == 0) {
            return std::nullopt;
        }
        return v;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<double> attrDouble(const pugi::xml_node& node, const std::string& local)
{
    const auto raw = attrByLocal(node, local);
    if (!raw) {
        return std::nullopt;
    }
    return parseDoubleValue(*raw);
}

std::optional<int> attrInt(const pugi::xml_node& node, const std::string& local)
{
    const auto raw = attrByLocal(node, local);
    if (!raw) {
        return std::nullopt;
    }
    const auto v = parseIntValue(*raw);
    if (!v) {
        return std::nullopt;
    }
    return static_cast<int>(*v);
}

bool isTrueString(const std::string& s)
{
    const std::string v = lowerCopy(trimCopy(s));
    return v == "1" || v == "true" || v == "on" || v == "yes";
}

bool attrIsTrue(const pugi::xml_node& node, const std::string& local)
{
    const auto raw = attrByLocal(node, local);
    return raw.has_value() && isTrueString(*raw);
}

// Font/rPr boolean elements: present without val (or a true-ish val)
// means true; 0/false/off/none means false.
bool boolElementValue(const pugi::xml_node& node)
{
    const auto val = attrByLocal(node, "val");
    if (!val) {
        return true;
    }
    const std::string v = lowerCopy(trimCopy(*val));
    return !(v == "0" || v == "false" || v == "off" || v == "none");
}

std::optional<Color> parseHexColorRgb(const std::string& raw)
{
    std::string s = lowerCopy(trimCopy(raw));
    if (s == "auto") {
        return Color{0, 0, 0, 255};
    }
    const auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    // AARRGGBB: the alpha byte is ignored, RRGGBB is taken.
    if (s.size() == 8) {
        s = s.substr(2);
    }
    if (s.size() != 6) {
        return std::nullopt;
    }
    int v[6];
    for (int i = 0; i < 6; ++i) {
        v[i] = hexVal(s[static_cast<std::size_t>(i)]);
        if (v[i] < 0) {
            return std::nullopt;
        }
    }
    return Color{static_cast<std::uint8_t>(v[0] * 16 + v[1]),
                 static_cast<std::uint8_t>(v[2] * 16 + v[3]),
                 static_cast<std::uint8_t>(v[4] * 16 + v[5]), 255};
}

std::string normalizeZipName(std::string name)
{
    std::replace(name.begin(), name.end(), '\\', '/');
    while (name.size() >= 2 && name[0] == '.' && name[1] == '/') {
        name.erase(0, 2);
    }
    while (!name.empty() && name.front() == '/') {
        name.erase(name.begin());
    }
    return name;
}

std::string normalizePathSegments(const std::string& joined)
{
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= joined.size()) {
        const std::size_t slash = joined.find('/', start);
        const std::string seg = joined.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(seg);
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    std::string out;
    for (const std::string& p : parts) {
        if (!out.empty()) out += '/';
        out += p;
    }
    return out;
}

bool loadXml(const std::uint8_t* data, std::size_t size, pugi::xml_document& doc,
             pugi::xml_parse_result& result)
{
    result = doc.load_buffer(data, size);
    return result.status == pugi::status_ok;
}

bool stylesEqual(const RunStyle& a, const RunStyle& b)
{
    return a.fontFamily == b.fontFamily &&
           std::fabs(a.fontSizePt - b.fontSizePt) < 1e-9 &&
           a.bold == b.bold && a.italic == b.italic &&
           a.underline == b.underline && a.strikethrough == b.strikethrough &&
           a.color == b.color;
}

// Parses a cell reference ("B12", "$B$12") into 1-based column/row.
bool parseCellRef(const std::string& rawRef, int& col, int& row)
{
    const std::string ref = trimCopy(rawRef);
    std::size_t i = 0;
    long long colVal = 0;
    bool anyLetter = false;
    while (i < ref.size()) {
        const char c = ref[i];
        if (c == '$') {
            ++i;
            continue;
        }
        if (c < 'A' || (c > 'Z' && c < 'a') || c > 'z') {
            break;
        }
        anyLetter = true;
        colVal = colVal * 26 +
                 (std::toupper(static_cast<unsigned char>(c)) - 'A' + 1);
        ++i;
    }
    if (!anyLetter) {
        return false;
    }
    long long rowVal = 0;
    bool anyDigit = false;
    while (i < ref.size()) {
        const char c = ref[i];
        if (c == '$') {
            ++i;
            continue;
        }
        if (c < '0' || c > '9') {
            return false;
        }
        anyDigit = true;
        rowVal = rowVal * 10 + (c - '0');
        ++i;
    }
    if (!anyDigit || colVal < 1 || rowVal < 1 || colVal > 16384 || rowVal > 1048576) {
        return false;
    }
    col = static_cast<int>(colVal);
    row = static_cast<int>(rowVal);
    return true;
}

struct CellRange {
    int r1 = 1;
    int c1 = 1;
    int r2 = 1;
    int c2 = 1;
};

bool parseCellRange(const std::string& rawRef, CellRange& out)
{
    const std::string ref = trimCopy(rawRef);
    const std::size_t colon = ref.find(':');
    int c1 = 0, r1 = 0, c2 = 0, r2 = 0;
    if (colon == std::string::npos) {
        if (!parseCellRef(ref, c1, r1)) {
            return false;
        }
        c2 = c1;
        r2 = r1;
    } else {
        if (!parseCellRef(ref.substr(0, colon), c1, r1) ||
            !parseCellRef(ref.substr(colon + 1), c2, r2)) {
            return false;
        }
    }
    out.c1 = std::min(c1, c2);
    out.c2 = std::max(c1, c2);
    out.r1 = std::min(r1, r2);
    out.r2 = std::max(r1, r2);
    return true;
}

// Classic ECMA-376 default indexed palette, indices 0..63 (0 is the
// automatic/system foreground, rendered black; 1 is white). Indices
// 64/65 are the system foreground/background and are mapped to
// black/white in resolveColor (documented).
const std::uint32_t kIndexedPalette[64] = {
    0x000000, 0xFFFFFF, 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF, 0x00FFFF,
    0x000000, 0xFFFFFF, 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF, 0x00FFFF,
    0x800000, 0x008000, 0x000080, 0x808000, 0x800080, 0x008080, 0xC0C0C0, 0x808080,
    0x9999FF, 0x993366, 0xFFFFCC, 0xCCFFFF, 0x660066, 0xFF8080, 0x0066CC, 0xCCCCFF,
    0x000080, 0xFF00FF, 0xFFFF00, 0x00FFFF, 0x800080, 0x800000, 0x008080, 0x0000FF,
    0x00CCFF, 0xCCFFFF, 0xCCFFCC, 0xFFFF99, 0x99CCFF, 0xFF99CC, 0xCC99FF, 0xFFCC99,
    0x3366FF, 0x33CCCC, 0x99CC00, 0xFFCC00, 0xFF9900, 0xFF6600, 0x666699, 0x969696,
    0x003366, 0x339966, 0x003300, 0x333300, 0x993300, 0x993366, 0x333399, 0x333333};

std::map<std::string, Color> defaultThemeColors()
{
    // Office default-ish fallback palette (documented), used for any
    // scheme entry the theme part does not supply.
    const auto rgb = [](const char* hex) {
        return parseHexColorRgb(hex).value_or(Color{0, 0, 0, 255});
    };
    return {
        {"dk1", rgb("000000")}, {"lt1", rgb("FFFFFF")},
        {"dk2", rgb("44546A")}, {"lt2", rgb("E7E6E6")},
        {"accent1", rgb("4472C4")}, {"accent2", rgb("ED7D31")},
        {"accent3", rgb("A5A5A5")}, {"accent4", rgb("FFC000")},
        {"accent5", rgb("5B9BD5")}, {"accent6", rgb("70AD47")},
        {"hlink", rgb("0563C1")}, {"folHlink", rgb("954F72")}};
}

// Excel theme tint/shade adjustment via HSL: luminance is scaled
// toward black for negative tints and toward white for positive ones
// (newL = tint<0 ? L*(1+tint) : L*(1-tint)+tint), hue/saturation kept.
Color applyTint(const Color& base, double tint)
{
    if (tint == 0.0) {
        return base;
    }
    double r = base.r / 255.0;
    double g = base.g / 255.0;
    double b = base.b / 255.0;
    const double mx = std::max({r, g, b});
    const double mn = std::min({r, g, b});
    const double delta = mx - mn;
    double lum = (mx + mn) / 2.0;
    double sat = 0.0;
    double hue = 0.0; // in turns, 0..1
    if (delta > 0.0) {
        sat = lum < 0.5 ? delta / (mx + mn) : delta / (2.0 - mx - mn);
        if (mx == r) {
            hue = (g - b) / delta + (g < b ? 6.0 : 0.0);
        } else if (mx == g) {
            hue = (b - r) / delta + 2.0;
        } else {
            hue = (r - g) / delta + 4.0;
        }
        hue /= 6.0;
    }
    double newLum = tint < 0 ? lum * (1.0 + tint) : lum * (1.0 - tint) + tint;
    newLum = std::clamp(newLum, 0.0, 1.0);
    sat = std::clamp(sat, 0.0, 1.0);

    const double c = (1.0 - std::fabs(2.0 * newLum - 1.0)) * sat;
    const double x = c * (1.0 - std::fabs(std::fmod(hue * 6.0, 2.0) - 1.0));
    const double m = newLum - c / 2.0;
    double rr = 0.0, gg = 0.0, bb = 0.0;
    if (hue < 1.0 / 6.0) {
        rr = c; gg = x;
    } else if (hue < 2.0 / 6.0) {
        rr = x; gg = c;
    } else if (hue < 3.0 / 6.0) {
        gg = c; bb = x;
    } else if (hue < 4.0 / 6.0) {
        gg = x; bb = c;
    } else if (hue < 5.0 / 6.0) {
        rr = x; bb = c;
    } else {
        rr = c; bb = x;
    }
    const auto toByte = [](double v) {
        const double clamped = std::clamp(v, 0.0, 1.0);
        return static_cast<std::uint8_t>(std::floor(clamped * 255.0 + 0.5));
    };
    return Color{toByte(rr + m), toByte(gg + m), toByte(bb + m), 255};
}

Alignment alignmentFromHorizontal(const std::string& value)
{
    const std::string v = lowerCopy(trimCopy(value));
    if (v == "center") return Alignment::Center;
    if (v == "right" || v == "end") return Alignment::Right;
    if (v == "justify" || v == "fill" || v == "distribute") return Alignment::Justify;
    // left/start/default/general, and centerContinuous (no spanning
    // in the model for unmerged continuations; documented).
    return Alignment::Left;
}

std::string mimeForTarget(const std::string& targetPath)
{
    const std::size_t dot = targetPath.rfind('.');
    if (dot == std::string::npos) {
        return "";
    }
    const std::string ext = lowerCopy(targetPath.substr(dot + 1));
    if (ext == "png") return "image/png";
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "gif") return "image/gif";
    if (ext == "bmp") return "image/bmp";
    if (ext == "tif" || ext == "tiff") return "image/tiff";
    if (ext == "webp") return "image/webp";
    return "";
}

// ---------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------

struct RichProps {
    std::optional<std::string> fontFamily;
    std::optional<double> fontSizePt;
    std::optional<bool> bold;
    std::optional<bool> italic;
    std::optional<bool> underline;
    std::optional<bool> strikethrough;
    std::optional<Color> color;
};

struct SharedRun {
    std::string text;
    RichProps props;
};

struct XfRec {
    int fontId = 0;
    int fillId = 0;
    int numFmtId = 0;
    int borderId = 0;
    bool applyNumberFormatPresent = false;
    bool applyNumberFormat = false;
    bool hasAlignment = false;
    Alignment alignment = Alignment::Left;
};

struct ColInfo {
    bool hasWidth = false;
    double widthChars = 0.0;
    bool customWidth = false;
    bool hidden = false;
};

struct CellData {
    TableCell cell;
};

struct SheetInfo {
    std::string name;
    std::string partPath;
};

// ---------------------------------------------------------------------------
// Parser implementation
// ---------------------------------------------------------------------------

class Impl {
public:
    std::vector<ZipEntry> zip;
    Document doc;
    std::map<std::string, Color> themeColors = defaultThemeColors();
    std::map<std::string, std::string> workbookRels;     // Id -> part path
    std::map<std::string, std::string> workbookRelTypes; // Type -> part path
    std::map<std::string, std::map<std::string, std::string>> relsCache;
    std::vector<RunStyle> fonts{RunStyle{}};
    std::vector<std::optional<Color>> fills{std::nullopt};
    std::vector<bool> borders{false};
    std::vector<XfRec> cellXfs{XfRec{}};
    std::map<int, std::string> customFormats;
    std::vector<Color> indexedOverrides;
    std::vector<std::vector<SharedRun>> sharedStrings;
    bool date1904 = false;
    const ConversionContext* ctx = nullptr;
    bool cancelled = false;

    bool checkCancelled()
    {
        if (ctx != nullptr && ctx->isCancelled()) {
            cancelled = true;
        }
        return cancelled;
    }

    const ZipEntry* findPart(const std::string& name) const
    {
        if (const ZipEntry* exact = findZipEntry(zip, name)) {
            return exact;
        }
        const std::string wanted = lowerCopy(normalizeZipName(name));
        for (const ZipEntry& entry : zip) {
            if (lowerCopy(normalizeZipName(entry.name)) == wanted) {
                return &entry;
            }
        }
        return nullptr;
    }

    static std::string resolveRelTarget(const std::string& sourceDir,
                                        const std::string& target)
    {
        if (!target.empty() && target.front() == '/') {
            return normalizePathSegments(target.substr(1));
        }
        return normalizePathSegments(sourceDir + target);
    }

    const std::map<std::string, std::string>& relsForPart(const std::string& partPath)
    {
        const auto cached = relsCache.find(partPath);
        if (cached != relsCache.end()) {
            return cached->second;
        }
        std::map<std::string, std::string> rels;
        std::string dir;
        std::string filename = partPath;
        const std::size_t slash = partPath.rfind('/');
        if (slash != std::string::npos) {
            dir = partPath.substr(0, slash + 1);
            filename = partPath.substr(slash + 1);
        }
        const std::string relsPath = dir + "_rels/" + filename + ".rels";
        if (const ZipEntry* entry = findPart(relsPath)) {
            pugi::xml_document relsDoc;
            pugi::xml_parse_result res;
            if (loadXml(entry->data.data(), entry->data.size(), relsDoc, res)) {
                std::vector<pugi::xml_node> relNodes;
                collectDescendantsByLocal(relsDoc, "Relationship", relNodes);
                for (const pugi::xml_node& rel : relNodes) {
                    const std::string id = attrByLocalOr(rel, "Id");
                    const std::string target = attrByLocalOr(rel, "Target");
                    if (id.empty() || target.empty()) {
                        continue;
                    }
                    const std::string mode = lowerCopy(attrByLocalOr(rel, "TargetMode"));
                    if (mode == "external") {
                        rels[id] = target;
                    } else {
                        rels[id] = resolveRelTarget(dir, target);
                    }
                }
            }
        }
        return relsCache.emplace(partPath, std::move(rels)).first->second;
    }

    std::string partByRelTypeSuffix(const std::string& suffix) const
    {
        for (const auto& kv : workbookRelTypes) {
            const std::string& type = kv.first;
            if (type.size() >= suffix.size() &&
                type.compare(type.size() - suffix.size(), suffix.size(), suffix) == 0) {
                return kv.second;
            }
        }
        return "";
    }

    // ---- color resolution ----

    std::optional<Color> resolveColorNode(const pugi::xml_node& node) const
    {
        if (!node) {
            return std::nullopt;
        }
        if (const auto rgb = attrByLocal(node, "rgb")) {
            if (auto c = parseHexColorRgb(*rgb)) {
                return c;
            }
        }
        if (const auto themeIdx = attrInt(node, "theme")) {
            static const char* const kThemeOrder[12] = {
                "lt1", "dk1", "lt2", "dk2", "accent1", "accent2",
                "accent3", "accent4", "accent5", "accent6", "hlink", "folHlink"};
            if (*themeIdx >= 0 && *themeIdx < 12) {
                const auto it = themeColors.find(kThemeOrder[*themeIdx]);
                if (it != themeColors.end()) {
                    Color base = it->second;
                    if (const auto tint = attrDouble(node, "tint")) {
                        base = applyTint(base, *tint);
                    }
                    return base;
                }
            }
            return std::nullopt;
        }
        if (const auto indexed = attrInt(node, "indexed")) {
            if (*indexed >= 0 && *indexed < 64) {
                if (*indexed < static_cast<int>(indexedOverrides.size())) {
                    return indexedOverrides[static_cast<std::size_t>(*indexed)];
                }
                const std::uint32_t v = kIndexedPalette[*indexed];
                return Color{static_cast<std::uint8_t>(v >> 16),
                             static_cast<std::uint8_t>(v >> 8),
                             static_cast<std::uint8_t>(v), 255};
            }
            if (*indexed == 64) {
                return Color{0, 0, 0, 255}; // system foreground (documented)
            }
            if (*indexed == 65) {
                return Color{255, 255, 255, 255}; // system background
            }
            return std::nullopt;
        }
        if (attrIsTrue(node, "auto")) {
            return Color{0, 0, 0, 255};
        }
        return std::nullopt;
    }

    // ---- theme / styles / shared strings / core props ----

    void parseThemePart()
    {
        std::string path = "xl/theme/theme1.xml";
        if (findPart(path) == nullptr) {
            const std::string relPath = partByRelTypeSuffix("/theme");
            if (!relPath.empty()) {
                path = relPath;
            }
        }
        const ZipEntry* entry = findPart(path);
        if (entry == nullptr) {
            return; // fallback palette stays (documented)
        }
        pugi::xml_document themeDoc;
        pugi::xml_parse_result res;
        if (!loadXml(entry->data.data(), entry->data.size(), themeDoc, res)) {
            return; // degrade (documented)
        }
        pugi::xml_node scheme = findFirstDescendantByLocal(themeDoc, "clrScheme");
        if (!scheme) {
            return;
        }
        for (pugi::xml_node child = scheme.first_child(); child; child = child.next_sibling()) {
            if (!isElement(child)) {
                continue;
            }
            const std::string name = localName(child.name());
            if (themeColors.find(name) == themeColors.end()) {
                continue;
            }
            for (pugi::xml_node colorNode = child.first_child(); colorNode;
                 colorNode = colorNode.next_sibling()) {
                if (!isElement(colorNode)) {
                    continue;
                }
                const std::string kind = localName(colorNode.name());
                std::optional<std::string> hex;
                if (kind == "srgbClr") {
                    hex = attrByLocal(colorNode, "val");
                } else if (kind == "sysClr") {
                    hex = attrByLocal(colorNode, "lastClr");
                }
                if (hex) {
                    if (auto c = parseHexColorRgb(*hex)) {
                        themeColors[name] = *c;
                    }
                }
            }
        }
    }

    RunStyle parseFontNode(const pugi::xml_node& fontNode) const
    {
        RunStyle style; // defaults: family "", 11pt, black
        if (const pugi::xml_node name = childByLocal(fontNode, "name")) {
            const std::string family = attrByLocalOr(name, "val");
            if (!family.empty()) {
                style.fontFamily = family;
            }
        }
        if (const pugi::xml_node sz = childByLocal(fontNode, "sz")) {
            if (const auto v = attrDouble(sz, "val")) {
                style.fontSizePt = *v;
            }
        }
        if (const pugi::xml_node b = childByLocal(fontNode, "b")) {
            style.bold = boolElementValue(b);
        }
        if (const pugi::xml_node i = childByLocal(fontNode, "i")) {
            style.italic = boolElementValue(i);
        }
        if (const pugi::xml_node strike = childByLocal(fontNode, "strike")) {
            style.strikethrough = boolElementValue(strike);
        }
        if (const pugi::xml_node u = childByLocal(fontNode, "u")) {
            const auto val = attrByLocal(u, "val");
            style.underline = !(val && lowerCopy(trimCopy(*val)) == "none");
        }
        if (const pugi::xml_node color = childByLocal(fontNode, "color")) {
            if (const auto c = resolveColorNode(color)) {
                style.color = *c;
            }
        }
        return style;
    }

    void parseStylesPart()
    {
        std::string path = partByRelTypeSuffix("/styles");
        if (path.empty()) {
            path = "xl/styles.xml";
        }
        const ZipEntry* entry = findPart(path);
        if (entry == nullptr) {
            return; // defaults (documented)
        }
        pugi::xml_document stylesDoc;
        pugi::xml_parse_result res;
        if (!loadXml(entry->data.data(), entry->data.size(), stylesDoc, res)) {
            return; // malformed styles degrade to defaults (documented)
        }
        const pugi::xml_node root = stylesDoc.first_child();
        if (!root) {
            return;
        }
        if (const pugi::xml_node numFmts = childByLocal(root, "numFmts")) {
            for (const pugi::xml_node& fmt : childrenByLocal(numFmts, "numFmt")) {
                if (const auto id = attrInt(fmt, "numFmtId")) {
                    customFormats[*id] = attrByLocalOr(fmt, "formatCode");
                }
            }
        }
        if (const pugi::xml_node colors = childByLocal(root, "colors")) {
            if (const pugi::xml_node indexed = childByLocal(colors, "indexedColors")) {
                for (const pugi::xml_node& rgbNode : childrenByLocal(indexed, "rgbColor")) {
                    if (const auto rgb = attrByLocal(rgbNode, "rgb")) {
                        if (auto c = parseHexColorRgb(*rgb)) {
                            indexedOverrides.push_back(*c);
                            continue;
                        }
                    }
                    indexedOverrides.push_back(Color{0, 0, 0, 255});
                }
            }
        }
        if (const pugi::xml_node fontsNode = childByLocal(root, "fonts")) {
            std::vector<RunStyle> parsed;
            for (const pugi::xml_node& fontNode : childrenByLocal(fontsNode, "font")) {
                parsed.push_back(parseFontNode(fontNode));
            }
            if (!parsed.empty()) {
                fonts = std::move(parsed);
            }
        }
        if (const pugi::xml_node fillsNode = childByLocal(root, "fills")) {
            std::vector<std::optional<Color>> parsed;
            for (const pugi::xml_node& fillNode : childrenByLocal(fillsNode, "fill")) {
                std::optional<Color> fillColor;
                if (const pugi::xml_node pattern = childByLocal(fillNode, "patternFill")) {
                    const std::string patternType =
                        lowerCopy(attrByLocalOr(pattern, "patternType"));
                    if (patternType == "solid") {
                        if (const pugi::xml_node fg = childByLocal(pattern, "fgColor")) {
                            fillColor = resolveColorNode(fg);
                        }
                    }
                    // none / gray125 / other patterns: no fill (documented)
                }
                parsed.push_back(fillColor);
            }
            if (!parsed.empty()) {
                fills = std::move(parsed);
            }
        }
        if (const pugi::xml_node bordersNode = childByLocal(root, "borders")) {
            std::vector<bool> parsed;
            for (const pugi::xml_node& borderNode : childrenByLocal(bordersNode, "border")) {
                bool has = false;
                for (pugi::xml_node edge = borderNode.first_child(); edge;
                     edge = edge.next_sibling()) {
                    if (!isElement(edge)) {
                        continue;
                    }
                    const auto style = attrByLocal(edge, "style");
                    if (style && !trimCopy(*style).empty() &&
                        lowerCopy(trimCopy(*style)) != "none") {
                        has = true;
                    }
                }
                parsed.push_back(has);
            }
            if (!parsed.empty()) {
                borders = std::move(parsed);
            }
        }
        if (const pugi::xml_node cellXfsNode = childByLocal(root, "cellXfs")) {
            std::vector<XfRec> parsed;
            for (const pugi::xml_node& xfNode : childrenByLocal(cellXfsNode, "xf")) {
                XfRec xf;
                xf.fontId = attrInt(xfNode, "fontId").value_or(0);
                xf.fillId = attrInt(xfNode, "fillId").value_or(0);
                xf.numFmtId = attrInt(xfNode, "numFmtId").value_or(0);
                xf.borderId = attrInt(xfNode, "borderId").value_or(0);
                if (const auto apply = attrByLocal(xfNode, "applyNumberFormat")) {
                    xf.applyNumberFormatPresent = true;
                    xf.applyNumberFormat = isTrueString(*apply);
                }
                if (const pugi::xml_node alignment = childByLocal(xfNode, "alignment")) {
                    xf.hasAlignment = true;
                    xf.alignment =
                        alignmentFromHorizontal(attrByLocalOr(alignment, "horizontal"));
                    // vertical / wrapText are ignored (documented)
                }
                parsed.push_back(xf);
            }
            if (!parsed.empty()) {
                cellXfs = std::move(parsed);
            }
        }
    }

    RichProps extractRichProps(const pugi::xml_node& rPr) const
    {
        RichProps props;
        if (!rPr) {
            return props;
        }
        if (const pugi::xml_node fontsNode = childByLocal(rPr, "rFonts")) {
            std::string family = attrByLocalOr(fontsNode, "latin");
            if (family.empty()) family = attrByLocalOr(fontsNode, "ascii");
            if (family.empty()) family = attrByLocalOr(fontsNode, "hAnsi");
            if (!family.empty()) props.fontFamily = family;
        }
        if (const pugi::xml_node sz = childByLocal(rPr, "sz")) {
            if (const auto v = attrDouble(sz, "val")) {
                props.fontSizePt = *v;
            }
        }
        if (const pugi::xml_node b = childByLocal(rPr, "b")) {
            props.bold = boolElementValue(b);
        }
        if (const pugi::xml_node i = childByLocal(rPr, "i")) {
            props.italic = boolElementValue(i);
        }
        if (const pugi::xml_node strike = childByLocal(rPr, "strike")) {
            props.strikethrough = boolElementValue(strike);
        }
        if (const pugi::xml_node u = childByLocal(rPr, "u")) {
            const auto val = attrByLocal(u, "val");
            props.underline = !(val && lowerCopy(trimCopy(*val)) == "none");
        }
        if (const pugi::xml_node color = childByLocal(rPr, "color")) {
            if (const auto c = resolveColorNode(color)) {
                props.color = *c;
            }
        }
        return props;
    }

    // Runs of a shared-string <si> or an inline-string <is>: direct
    // <t> text, or <r> runs with optional <rPr> overrides. Phonetic
    // <rPh> subtrees are skipped.
    std::vector<SharedRun> parseRichTextNode(const pugi::xml_node& container) const
    {
        std::vector<SharedRun> runs;
        if (!container) {
            return runs;
        }
        for (pugi::xml_node child = container.first_child(); child;
             child = child.next_sibling()) {
            if (!isElement(child)) {
                continue;
            }
            const std::string ln = localName(child.name());
            if (ln == "t") {
                SharedRun run;
                run.text = elementText(child);
                runs.push_back(std::move(run));
            } else if (ln == "r") {
                SharedRun run;
                run.text = elementText(childByLocal(child, "t"));
                run.props = extractRichProps(childByLocal(child, "rPr"));
                runs.push_back(std::move(run));
            }
            // rPh (phonetic): skipped (documented)
        }
        return runs;
    }

    void parseSharedStringsPart()
    {
        std::string path = partByRelTypeSuffix("/sharedStrings");
        if (path.empty()) {
            path = "xl/sharedStrings.xml";
        }
        const ZipEntry* entry = findPart(path);
        if (entry == nullptr) {
            return;
        }
        pugi::xml_document sharedDoc;
        pugi::xml_parse_result res;
        if (!loadXml(entry->data.data(), entry->data.size(), sharedDoc, res)) {
            return; // degrade (documented)
        }
        const pugi::xml_node root = sharedDoc.first_child();
        if (!root) {
            return;
        }
        for (const pugi::xml_node& si : childrenByLocal(root, "si")) {
            sharedStrings.push_back(parseRichTextNode(si));
        }
    }

    void parseCorePropsPart()
    {
        const ZipEntry* entry = findPart("docProps/core.xml");
        if (entry == nullptr) {
            return;
        }
        pugi::xml_document coreDoc;
        pugi::xml_parse_result res;
        if (!loadXml(entry->data.data(), entry->data.size(), coreDoc, res)) {
            return; // best effort (documented)
        }
        const pugi::xml_node root = coreDoc.first_child();
        if (!root) {
            return;
        }
        if (const pugi::xml_node title = findFirstDescendantByLocal(root, "title")) {
            doc.title = elementText(title);
        }
        if (const pugi::xml_node creator = findFirstDescendantByLocal(root, "creator")) {
            doc.author = elementText(creator);
        }
    }

    void parseWorkbookRelTypes()
    {
        const ZipEntry* entry = findPart("xl/_rels/workbook.xml.rels");
        if (entry == nullptr) {
            return;
        }
        pugi::xml_document relsDoc;
        pugi::xml_parse_result res;
        if (!loadXml(entry->data.data(), entry->data.size(), relsDoc, res)) {
            return;
        }
        std::vector<pugi::xml_node> relNodes;
        collectDescendantsByLocal(relsDoc, "Relationship", relNodes);
        for (const pugi::xml_node& rel : relNodes) {
            const std::string type = attrByLocalOr(rel, "Type");
            const std::string target = attrByLocalOr(rel, "Target");
            if (type.empty() || target.empty()) {
                continue;
            }
            if (lowerCopy(attrByLocalOr(rel, "TargetMode")) == "external") {
                workbookRelTypes[type] = target;
            } else {
                workbookRelTypes[type] = resolveRelTarget("xl/", target);
            }
        }
    }

    // ---- cells ----

    static void appendRun(Paragraph& para, const RunStyle& style, const std::string& text)
    {
        if (text.empty()) {
            return;
        }
        if (!para.runs.empty() && stylesEqual(para.runs.back().style, style)) {
            para.runs.back().text += text;
            return;
        }
        TextRun run;
        run.text = text;
        run.style = style;
        para.runs.push_back(std::move(run));
    }

    CellData buildCell(const pugi::xml_node& cellNode, int cellRow, int cellCol,
                       const std::vector<CellRange>& hyperlinkRanges) const
    {
        const bool hasStyleAttr = attrByLocal(cellNode, "s").has_value();
        const int styleIdx = attrInt(cellNode, "s").value_or(0);

        XfRec xf;
        bool xfValid = false;
        if (styleIdx >= 0 && styleIdx < static_cast<int>(cellXfs.size())) {
            xf = cellXfs[static_cast<std::size_t>(styleIdx)];
            xfValid = true;
        }
        RunStyle baseStyle;
        if (xfValid && xf.fontId >= 0 &&
            xf.fontId < static_cast<int>(fonts.size())) {
            baseStyle = fonts[static_cast<std::size_t>(xf.fontId)];
        }
        const Alignment alignment =
            (xfValid && xf.hasAlignment) ? xf.alignment : Alignment::Left;

        const std::string type = lowerCopy(attrByLocalOr(cellNode, "t"));
        const pugi::xml_node vNode = childByLocal(cellNode, "v");
        // <f> formulas are ignored: the cached <v> result is displayed.
        const pugi::xml_node isNode = childByLocal(cellNode, "is");

        std::string display;
        std::vector<SharedRun> richRuns;
        bool isRich = false;
        if (type == "s") {
            if (vNode) {
                if (const auto idx = parseIntValue(elementText(vNode))) {
                    if (*idx >= 0 &&
                        *idx < static_cast<long long>(sharedStrings.size())) {
                        richRuns =
                            sharedStrings[static_cast<std::size_t>(*idx)];
                        isRich = true;
                    }
                }
            }
        } else if (type == "inlineStr") {
            if (isNode) {
                richRuns = parseRichTextNode(isNode);
                isRich = true;
            }
        } else if (type == "str" || type == "e" || type == "d") {
            // str: cached formula string; e: error text as-is; d: ISO
            // date string as-is (documented extra).
            if (vNode) {
                display = elementText(vNode);
            }
        } else if (type == "b") {
            if (vNode) {
                const std::string vt = lowerCopy(trimCopy(elementText(vNode)));
                display = (vt == "1" || vt == "true") ? "TRUE" : "FALSE";
            }
        } else {
            // Numeric (t="n" or absent): format the cached value.
            if (vNode) {
                const std::string vt = trimCopy(elementText(vNode));
                if (!vt.empty()) {
                    if (const auto number = parseDoubleValue(vt)) {
                        const bool apply =
                            xfValid ? (xf.applyNumberFormatPresent
                                           ? xf.applyNumberFormat
                                           : xf.numFmtId != 0)
                                    : false;
                        const int fmtId = (xfValid && apply) ? xf.numFmtId : 0;
                        display = formatExcelNumber(*number, fmtId, customFormats,
                                                    date1904);
                    } else {
                        display = vt;
                    }
                }
            }
        }

        Paragraph para;
        para.alignment = alignment;
        if (isRich) {
            for (const SharedRun& sharedRun : richRuns) {
                RunStyle style = baseStyle;
                const RichProps& p = sharedRun.props;
                if (p.fontFamily) style.fontFamily = *p.fontFamily;
                if (p.fontSizePt) style.fontSizePt = *p.fontSizePt;
                if (p.bold) style.bold = *p.bold;
                if (p.italic) style.italic = *p.italic;
                if (p.underline) style.underline = *p.underline;
                if (p.strikethrough) style.strikethrough = *p.strikethrough;
                if (p.color) style.color = *p.color;
                appendRun(para, style, sharedRun.text);
            }
        } else if (!display.empty()) {
            appendRun(para, baseStyle, display);
        }

        bool isHyperlink = false;
        for (const CellRange& range : hyperlinkRanges) {
            if (cellRow >= range.r1 && cellRow <= range.r2 &&
                cellCol >= range.c1 && cellCol <= range.c2) {
                isHyperlink = true;
                break;
            }
        }
        if (isHyperlink) {
            for (TextRun& run : para.runs) {
                run.style.underline = true;
                run.style.color = Color{5, 99, 193, 255}; // 0563C1
            }
        }

        TableCell cell;
        cell.paragraphs.push_back(std::move(para));
        cell.alignment = alignment;
        if (xfValid && xf.fillId >= 0 &&
            xf.fillId < static_cast<int>(fills.size())) {
            const auto& fill = fills[static_cast<std::size_t>(xf.fillId)];
            if (fill.has_value()) {
                cell.fill = *fill;
            }
        }
        // Border decision (documented): with an s attribute the cell's
        // border follows its xf borderId (a real border definition);
        // without one the cell keeps the table-default border.
        if (hasStyleAttr) {
            cell.border = xfValid && xf.borderId != 0 &&
                          (xf.borderId < 0 ||
                           xf.borderId >= static_cast<int>(borders.size()) ||
                           borders[static_cast<std::size_t>(xf.borderId)]);
        } else {
            cell.border = true;
        }

        CellData data;
        data.cell = std::move(cell);
        return data;
    }

    // ---- drawings ----

    void appendImage(const std::string& embedId, const std::string& drawingPart,
                     const pugi::xml_node& picNode, std::vector<Block>& blocks) const
    {
        if (embedId.empty()) {
            return;
        }
        const auto& rels = const_cast<Impl*>(this)->relsForPart(drawingPart);
        const auto it = rels.find(embedId);
        if (it == rels.end()) {
            return;
        }
        const std::string targetPath = it->second;
        const std::string mime = mimeForTarget(targetPath);
        if (mime.empty()) {
            return; // emf/wmf/unknown skipped (documented)
        }
        const ZipEntry* entry = findPart(targetPath);
        if (entry == nullptr) {
            return;
        }
        ImageBlock image;
        image.bytes = entry->data;
        image.mimeType = mime;
        image.sourcePath = targetPath;
        // Extents: prefer the pic's own a:ext / xdr:ext, else any
        // ext/extent in the drawing (best effort; pairing by pic is
        // the common case).
        pugi::xml_node ext;
        if (picNode) {
            ext = findFirstDescendantByLocal(picNode, "ext");
            if (!ext) {
                ext = findFirstDescendantByLocal(picNode, "extent");
            }
        }
        if (ext) {
            if (const auto cx = attrInt(ext, "cx")) {
                if (*cx > 0) {
                    image.widthPt = static_cast<double>(*cx) * 72.0 / 914400.0;
                }
            }
            if (const auto cy = attrInt(ext, "cy")) {
                if (*cy > 0) {
                    image.heightPt = static_cast<double>(*cy) * 72.0 / 914400.0;
                }
            }
        }
        if (picNode) {
            if (const pugi::xml_node cNvPr =
                    findFirstDescendantByLocal(picNode, "cNvPr")) {
                image.altText = attrByLocalOr(cNvPr, "descr");
                if (image.altText.empty()) {
                    image.altText = attrByLocalOr(cNvPr, "title");
                }
                if (image.altText.empty()) {
                    image.altText = attrByLocalOr(cNvPr, "name");
                }
            }
        }
        blocks.push_back(Block(std::move(image)));
    }

    void extractSheetImages(const std::string& sheetPartPath, const pugi::xml_node& root,
                            std::vector<Block>& blocks)
    {
        const pugi::xml_node drawing = childByLocal(root, "drawing");
        if (!drawing) {
            return;
        }
        const std::string relId = attrByLocalOr(drawing, "id");
        if (relId.empty()) {
            return;
        }
        const auto& sheetRels = relsForPart(sheetPartPath);
        const auto it = sheetRels.find(relId);
        if (it == sheetRels.end()) {
            return;
        }
        const std::string drawingPart = it->second;
        const ZipEntry* entry = findPart(drawingPart);
        if (entry == nullptr) {
            return;
        }
        pugi::xml_document drawingDoc;
        pugi::xml_parse_result res;
        if (!loadXml(entry->data.data(), entry->data.size(), drawingDoc, res)) {
            return; // missing/broken drawings are skipped silently
        }
        const pugi::xml_node drawRoot = drawingDoc.first_child();
        if (!drawRoot) {
            return;
        }
        std::vector<pugi::xml_node> pics;
        collectDescendantsByLocal(drawRoot, "pic", pics);
        if (!pics.empty()) {
            for (const pugi::xml_node& pic : pics) {
                const pugi::xml_node blip = findFirstDescendantByLocal(pic, "blip");
                const std::string embedId =
                    blip ? attrByLocalOr(blip, "embed") : std::string();
                appendImage(embedId, drawingPart, pic, blocks);
            }
            return;
        }
        std::vector<pugi::xml_node> blips;
        collectDescendantsByLocal(drawRoot, "blip", blips);
        for (const pugi::xml_node& blip : blips) {
            appendImage(attrByLocalOr(blip, "embed"), drawingPart, pugi::xml_node(),
                        blocks);
        }
    }

    // ---- one worksheet -> one Section ----

    bool parseSheet(const SheetInfo& sheet, Section& outSection, std::string& error)
    {
        const ZipEntry* entry = findPart(sheet.partPath);
        if (entry == nullptr) {
            error = "Failed to parse sheet '" + sheet.name +
                    "': missing part '" + sheet.partPath + "'";
            return false;
        }
        pugi::xml_document sheetDoc;
        pugi::xml_parse_result res;
        if (!loadXml(entry->data.data(), entry->data.size(), sheetDoc, res)) {
            error = "Failed to parse sheet '" + sheet.name + "': " +
                    res.description();
            return false;
        }
        const pugi::xml_node root = sheetDoc.first_child();
        if (!root) {
            error = "Failed to parse sheet '" + sheet.name + "': empty document";
            return false;
        }

        Section section;
        // Page setup / margins (inches -> pt).
        if (const pugi::xml_node pageSetup = childByLocal(root, "pageSetup")) {
            if (const auto paperSize = attrInt(pageSetup, "paperSize")) {
                switch (*paperSize) {
                case 1: // Letter
                    section.page.kind = PageKind::Letter;
                    section.page.widthPt = 612.0;
                    section.page.heightPt = 792.0;
                    break;
                case 5: // Legal
                    section.page.kind = PageKind::Custom;
                    section.page.widthPt = 612.0;
                    section.page.heightPt = 1008.0;
                    break;
                case 8: // A3
                    section.page.kind = PageKind::A3;
                    section.page.widthPt = 841.89;
                    section.page.heightPt = 1190.55;
                    break;
                case 9: // A4
                    section.page.kind = PageKind::A4;
                    section.page.widthPt = 595.28;
                    section.page.heightPt = 841.89;
                    break;
                default:
                    break; // unknown sizes keep the A4 default
                }
            }
            if (lowerCopy(attrByLocalOr(pageSetup, "orientation")) == "landscape") {
                std::swap(section.page.widthPt, section.page.heightPt);
            }
            // fitToPage / fitToWidth / fitToHeight are ignored.
        }
        if (const pugi::xml_node margins = childByLocal(root, "pageMargins")) {
            if (const auto v = attrDouble(margins, "left")) section.page.marginLeftPt = *v * 72.0;
            if (const auto v = attrDouble(margins, "right")) section.page.marginRightPt = *v * 72.0;
            if (const auto v = attrDouble(margins, "top")) section.page.marginTopPt = *v * 72.0;
            if (const auto v = attrDouble(margins, "bottom")) section.page.marginBottomPt = *v * 72.0;
            // header/footer distances are ignored (no model fields).
        }
        // printOptions (e.g. horizontalCentered) ignored (documented).

        // Column widths / hidden columns. MDW is fixed at 7px
        // (Calibri 11) for the width formula (documented approx).
        double defaultChars = 8.43;
        if (const pugi::xml_node formatPr = childByLocal(root, "sheetFormatPr")) {
            if (const auto v = attrDouble(formatPr, "defaultColWidth")) {
                defaultChars = *v;
            } else if (const auto base = attrDouble(formatPr, "baseColWidth")) {
                defaultChars = *base;
            }
        }
        const auto widthPtFromChars = [](double chars) {
            const double c = std::max(chars, 0.0);
            return (c * 7.0 + 5.0) * 72.0 / 96.0;
        };
        std::map<int, ColInfo> colInfos;
        std::set<int> hiddenCols;
        if (const pugi::xml_node cols = childByLocal(root, "cols")) {
            for (const pugi::xml_node& colNode : childrenByLocal(cols, "col")) {
                const int minCol = attrInt(colNode, "min").value_or(1);
                const int maxCol = attrInt(colNode, "max").value_or(minCol);
                ColInfo info;
                if (const auto w = attrDouble(colNode, "width")) {
                    info.hasWidth = true;
                    info.widthChars = *w;
                }
                info.customWidth = attrIsTrue(colNode, "customWidth");
                info.hidden = attrIsTrue(colNode, "hidden");
                const int lo = std::max(1, std::min(minCol, maxCol));
                const int hi = std::min(std::max(minCol, maxCol), 16384);
                for (int c = lo; c <= hi; ++c) {
                    colInfos[c] = info;
                    if (info.hidden) {
                        hiddenCols.insert(c);
                    } else {
                        hiddenCols.erase(c);
                    }
                }
            }
        }

        // Hyperlink ranges (single cell or range refs).
        std::vector<CellRange> hyperlinkRanges;
        if (const pugi::xml_node hyperlinks = childByLocal(root, "hyperlinks")) {
            for (const pugi::xml_node& link : childrenByLocal(hyperlinks, "hyperlink")) {
                CellRange range;
                if (parseCellRange(attrByLocalOr(link, "ref"), range)) {
                    hyperlinkRanges.push_back(range);
                }
            }
        }

        // Cells.
        std::map<std::pair<int, int>, CellData> cells;
        std::set<int> hiddenRows;
        int maxRowOrig = 0;
        int maxColOrig = 0;
        if (const pugi::xml_node sheetData = childByLocal(root, "sheetData")) {
            int sequentialRow = 1;
            for (const pugi::xml_node& rowNode : childrenByLocal(sheetData, "row")) {
                if (checkCancelled()) {
                    error = "Cancelled";
                    return false;
                }
                const int rowIdx = attrInt(rowNode, "r").value_or(sequentialRow);
                sequentialRow = rowIdx + 1;
                if (attrIsTrue(rowNode, "hidden")) {
                    // Hidden rows are skipped entirely: the model grid
                    // compresses them out (documented).
                    hiddenRows.insert(rowIdx);
                    continue;
                }
                int colCursor = 0;
                for (const pugi::xml_node& cellNode : childrenByLocal(rowNode, "c")) {
                    int cellCol = 0;
                    int cellRow = 0;
                    if (!parseCellRef(attrByLocalOr(cellNode, "r"), cellCol, cellRow)) {
                        cellCol = colCursor + 1;
                        cellRow = rowIdx;
                    }
                    colCursor = cellCol;
                    if (hiddenCols.count(cellCol) != 0) {
                        continue; // hidden columns are compressed out
                    }
                    cells[{cellRow, cellCol}] =
                        buildCell(cellNode, cellRow, cellCol, hyperlinkRanges);
                    maxRowOrig = std::max(maxRowOrig, cellRow);
                    maxColOrig = std::max(maxColOrig, cellCol);
                }
            }
        }
        if (checkCancelled()) {
            error = "Cancelled";
            return false;
        }

        // Merged cells.
        struct MergeInfo {
            int anchorRow = 1;
            int anchorCol = 1;
            int colspan = 1;
            int rowspan = 1;
        };
        std::map<std::pair<int, int>, MergeInfo> mergesByAnchor;
        std::set<std::pair<int, int>> covered;
        bool anyMerge = false;
        if (const pugi::xml_node mergeCellsNode = childByLocal(root, "mergeCells")) {
            for (const pugi::xml_node& mergeNode :
                 childrenByLocal(mergeCellsNode, "mergeCell")) {
                CellRange range;
                if (!parseCellRange(attrByLocalOr(mergeNode, "ref"), range)) {
                    continue;
                }
                std::vector<int> visibleRows;
                std::vector<int> visibleCols;
                for (int r = range.r1; r <= range.r2; ++r) {
                    if (hiddenRows.count(r) == 0) visibleRows.push_back(r);
                }
                for (int c = range.c1; c <= range.c2; ++c) {
                    if (hiddenCols.count(c) == 0) visibleCols.push_back(c);
                }
                if (visibleRows.empty() || visibleCols.empty()) {
                    continue;
                }
                MergeInfo info;
                info.anchorRow = visibleRows.front();
                info.anchorCol = visibleCols.front();
                info.colspan = static_cast<int>(visibleCols.size());
                info.rowspan = static_cast<int>(visibleRows.size());
                // Move the top-left cell's data to the (possibly
                // hidden-shifted) anchor when needed.
                const std::pair<int, int> origTop{range.r1, range.c1};
                const std::pair<int, int> anchor{info.anchorRow, info.anchorCol};
                if (anchor != origTop &&
                    cells.find(anchor) == cells.end() &&
                    cells.find(origTop) != cells.end()) {
                    cells[anchor] = cells[origTop];
                    cells.erase(origTop);
                }
                mergesByAnchor[anchor] = info;
                for (int r = range.r1; r <= range.r2; ++r) {
                    for (int c = range.c1; c <= range.c2; ++c) {
                        if (!(r == info.anchorRow && c == info.anchorCol)) {
                            covered.insert({r, c});
                        }
                    }
                }
                maxRowOrig = std::max(maxRowOrig, visibleRows.back());
                maxColOrig = std::max(maxColOrig, visibleCols.back());
                anyMerge = true;
            }
        }

        if (!cells.empty() || anyMerge) {
            Table table;
            table.hasHeaderRow = false; // Excel has no inherent header row
            std::vector<int> visibleRows;
            std::vector<int> visibleCols;
            for (int r = 1; r <= maxRowOrig; ++r) {
                if (hiddenRows.count(r) == 0) visibleRows.push_back(r);
            }
            for (int c = 1; c <= maxColOrig; ++c) {
                if (hiddenCols.count(c) == 0) visibleCols.push_back(c);
            }

            bool anyCustomWidth = false;
            for (int c : visibleCols) {
                const auto it = colInfos.find(c);
                if (it != colInfos.end() && it->second.customWidth &&
                    it->second.hasWidth) {
                    anyCustomWidth = true;
                }
            }
            if (anyCustomWidth) {
                for (int c : visibleCols) {
                    const auto it = colInfos.find(c);
                    if (it != colInfos.end() && it->second.customWidth &&
                        it->second.hasWidth) {
                        table.columnWidthsPt.push_back(
                            widthPtFromChars(it->second.widthChars));
                    } else {
                        table.columnWidthsPt.push_back(
                            widthPtFromChars(defaultChars));
                    }
                }
            }
            // No custom columns: columnWidthsPt stays empty (auto).

            for (int r : visibleRows) {
                std::vector<TableCell> rowCells;
                for (int c : visibleCols) {
                    const std::pair<int, int> key{r, c};
                    if (covered.count(key) != 0) {
                        continue; // covered merge slots are not cells
                    }
                    TableCell cell;
                    const auto cellIt = cells.find(key);
                    if (cellIt != cells.end()) {
                        cell = cellIt->second.cell;
                    } else {
                        cell.paragraphs.push_back(Paragraph{});
                        cell.border = true; // missing cells (documented)
                    }
                    const auto mergeIt = mergesByAnchor.find(key);
                    if (mergeIt != mergesByAnchor.end()) {
                        cell.colspan = std::max(1, mergeIt->second.colspan);
                        cell.rowspan = std::max(1, mergeIt->second.rowspan);
                    }
                    rowCells.push_back(std::move(cell));
                }
                table.rows.push_back(std::move(rowCells));
            }
            section.blocks.push_back(Block(std::move(table)));
        }

        // Drawing images are appended after the table (positions are
        // ignored; documented). Missing pieces skip silently.
        extractSheetImages(sheet.partPath, root, section.blocks);

        outSection = std::move(section);
        return true;
    }
};

} // namespace

ConvertResult XlsxParser::parse(const std::string& inputPath, Document& out,
                                const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    Impl impl;
    impl.ctx = &ctx;

    std::string zipError;
    if (!readZipFile(inputPath, impl.zip, zipError)) {
        return ConvertResult{false,
                             "Cannot read .xlsx ZIP archive '" + inputPath + "': " +
                                 zipError};
    }
    const ZipEntry* workbookEntry = impl.findPart("xl/workbook.xml");
    if (workbookEntry == nullptr) {
        return ConvertResult{false,
                             "Not a valid .xlsx (missing xl/workbook.xml): " +
                                 inputPath};
    }
    pugi::xml_document workbookDoc;
    pugi::xml_parse_result workbookRes;
    if (!loadXml(workbookEntry->data.data(), workbookEntry->data.size(), workbookDoc,
                 workbookRes)) {
        return ConvertResult{false, std::string("Failed to parse xl/workbook.xml: ") +
                                        workbookRes.description()};
    }
    const pugi::xml_node wbRoot = workbookDoc.first_child();
    if (!wbRoot) {
        return ConvertResult{false,
                             "Failed to parse xl/workbook.xml: empty document"};
    }

    impl.workbookRels = impl.relsForPart("xl/workbook.xml");
    impl.parseWorkbookRelTypes();

    if (const pugi::xml_node wbPr = childByLocal(wbRoot, "workbookPr")) {
        impl.date1904 = attrIsTrue(wbPr, "date1904");
    }

    std::vector<SheetInfo> sheets;
    if (const pugi::xml_node sheetsNode = childByLocal(wbRoot, "sheets")) {
        int position = 0;
        for (const pugi::xml_node& sheetNode : childrenByLocal(sheetsNode, "sheet")) {
            ++position;
            SheetInfo info;
            info.name = attrByLocalOr(sheetNode, "name");
            if (info.name.empty()) {
                info.name = "Sheet" + std::to_string(position);
            }
            const std::string relId = attrByLocalOr(sheetNode, "id");
            const auto it = impl.workbookRels.find(relId);
            if (it != impl.workbookRels.end()) {
                info.partPath = it->second;
            } else {
                info.partPath = "xl/worksheets/sheet" + std::to_string(position) + ".xml";
            }
            sheets.push_back(std::move(info));
        }
    }

    impl.parseCorePropsPart();
    impl.parseThemePart();
    impl.parseStylesPart();
    impl.parseSharedStringsPart();

    for (const SheetInfo& sheet : sheets) {
        if (impl.checkCancelled()) {
            return ConvertResult{false, "Cancelled"};
        }
        Section section;
        std::string sheetError;
        if (!impl.parseSheet(sheet, section, sheetError)) {
            return ConvertResult{false, sheetError};
        }
        impl.doc.sections.push_back(std::move(section));
    }
    if (impl.checkCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    if (impl.doc.title.empty()) {
        impl.doc.title = std::filesystem::path(inputPath).stem().string();
    }
    if (impl.doc.sections.empty()) {
        impl.doc.sections.push_back(Section{});
    }

    {
        ConversionJob job;
        job.inputPath = inputPath;
        job.progress = 1.0;
        ctx.report(job);
    }

    out = std::move(impl.doc);
    return ConvertResult{true, ""};
}

} // namespace fc
