#include "parsers/DocxParser.hpp"

#include "util/ZipReader.hpp"

#include <pugixml.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fc {

namespace {

// ---------------------------------------------------------------------------
// XML helpers (local names, namespace prefixes ignored)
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
        const long long v = std::stoll(s, &used);
        if (used == 0) {
            return std::nullopt;
        }
        return v;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<double> attrTwipsToPt(const pugi::xml_node& node, const std::string& local)
{
    const auto raw = attrByLocal(node, local);
    if (!raw) {
        return std::nullopt;
    }
    const auto v = parseIntValue(*raw);
    if (!v) {
        return std::nullopt;
    }
    return static_cast<double>(*v) / 20.0;
}

// w:b / w:i / w:strike style booleans: present without w:val (or a
// true-ish val) means true; 0/false/off (case-insensitive) means false.
bool boolElementValue(const pugi::xml_node& node)
{
    const auto val = attrByLocal(node, "val");
    if (!val) {
        return true;
    }
    const std::string v = lowerCopy(*val);
    return !(v == "0" || v == "false" || v == "off" || v == "none");
}

std::optional<Color> parseHexColor(const std::string& raw)
{
    std::string s = lowerCopy(raw);
    s.erase(std::remove_if(s.begin(), s.end(),
                           [](unsigned char c) { return std::isspace(c) != 0; }),
            s.end());
    if (s == "auto") {
        return Color{0, 0, 0, 255};
    }
    const auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    if (s.size() == 6) {
        int r0 = hexVal(s[0]), r1 = hexVal(s[1]), g0 = hexVal(s[2]);
        int g1 = hexVal(s[3]), b0 = hexVal(s[4]), b1 = hexVal(s[5]);
        if (r0 < 0 || r1 < 0 || g0 < 0 || g1 < 0 || b0 < 0 || b1 < 0) {
            return std::nullopt;
        }
        return Color{static_cast<std::uint8_t>(r0 * 16 + r1),
                     static_cast<std::uint8_t>(g0 * 16 + g1),
                     static_cast<std::uint8_t>(b0 * 16 + b1), 255};
    }
    if (s.size() == 3) {
        int r = hexVal(s[0]), g = hexVal(s[1]), b = hexVal(s[2]);
        if (r < 0 || g < 0 || b < 0) {
            return std::nullopt;
        }
        return Color{static_cast<std::uint8_t>(r * 17), static_cast<std::uint8_t>(g * 17),
                     static_cast<std::uint8_t>(b * 17), 255};
    }
    return std::nullopt;
}

Alignment alignmentFromJc(const std::string& jc)
{
    const std::string v = lowerCopy(jc);
    if (v == "center") return Alignment::Center;
    if (v == "right" || v == "end") return Alignment::Right;
    if (v == "both" || v == "distribute") return Alignment::Justify;
    return Alignment::Left; // left/start/anything else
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

std::string normalizeKey(const std::string& s)
{
    std::string out;
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) != 0) {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return out;
}

bool stylesEqual(const RunStyle& a, const RunStyle& b)
{
    return a.fontFamily == b.fontFamily &&
           std::fabs(a.fontSizePt - b.fontSizePt) < 1e-9 &&
           a.bold == b.bold && a.italic == b.italic &&
           a.underline == b.underline && a.strikethrough == b.strikethrough &&
           a.color == b.color;
}

bool loadXml(const std::uint8_t* data, std::size_t size, pugi::xml_document& doc,
             pugi::xml_parse_result& result)
{
    result = doc.load_buffer(data, size);
    return result.status == pugi::status_ok;
}

// ---------------------------------------------------------------------------
// Style / numbering records
// ---------------------------------------------------------------------------

struct RPrProps {
    std::optional<std::string> fontFamily;
    std::optional<double> fontSizePt;
    std::optional<bool> bold;
    std::optional<bool> italic;
    std::optional<bool> underline;
    std::optional<bool> strikethrough;
    std::optional<Color> color;
};

struct PPrProps {
    std::optional<Alignment> alignment;
    std::optional<double> spaceBeforePt;
    std::optional<double> spaceAfterPt;
    std::optional<double> lineSpacing;
    std::optional<int> numId;
    std::optional<int> ilvl;
};

struct StyleDef {
    std::string id;
    std::string name;
    std::string basedOn;
    std::optional<RPrProps> rpr;
    std::optional<PPrProps> ppr;
};

struct NumLevel {
    std::string numFmt;
    std::string lvlText;
};

struct SectionMeta {
    std::string headerPart;
    std::string footerPart;
};

struct Seg {
    Paragraph para;
    std::vector<Block> extras; // ImageBlocks / textbox Paragraphs after para
};

struct ParaResult {
    std::vector<Seg> segments; // >= 1; page breaks split segments
};

// ---------------------------------------------------------------------------
// Parser implementation
// ---------------------------------------------------------------------------

class Impl {
public:
    std::vector<ZipEntry> zip;
    Document doc;
    std::vector<SectionMeta> metas;
    std::map<std::string, StyleDef> stylesById;
    RPrProps docDefaultsRpr;
    PPrProps docDefaultsPpr;
    std::map<int, std::map<int, NumLevel>> abstractNums; // abstractId -> ilvl -> level
    std::map<int, int> numToAbstract;                    // numId -> abstractId
    std::map<std::string, std::map<std::string, std::string>> relsCache;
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
                collectDescendantsByLocal(relsDoc.first_child(), "Relationship", relNodes);
                if (relNodes.empty()) {
                    collectDescendantsByLocal(relsDoc, "Relationship", relNodes);
                }
                for (const pugi::xml_node& rel : relNodes) {
                    const std::string id = attrByLocalOr(rel, "Id");
                    const std::string target = attrByLocalOr(rel, "Target");
                    if (id.empty() || target.empty()) {
                        continue;
                    }
                    const std::string mode = lowerCopy(attrByLocalOr(rel, "TargetMode"));
                    if (mode == "external") {
                        rels[id] = target;
                    } else if (!target.empty() && target.front() == '/') {
                        rels[id] = normalizePathSegments(target.substr(1));
                    } else {
                        rels[id] = normalizePathSegments(dir + target);
                    }
                }
            }
        }
        return relsCache.emplace(partPath, std::move(rels)).first->second;
    }

    // ---- property extraction ----

    static void applyRPr(RPrProps& dst, const RPrProps& src)
    {
        if (src.fontFamily) dst.fontFamily = src.fontFamily;
        if (src.fontSizePt) dst.fontSizePt = src.fontSizePt;
        if (src.bold) dst.bold = src.bold;
        if (src.italic) dst.italic = src.italic;
        if (src.underline) dst.underline = src.underline;
        if (src.strikethrough) dst.strikethrough = src.strikethrough;
        if (src.color) dst.color = src.color;
    }

    static void applyPPr(PPrProps& dst, const PPrProps& src)
    {
        if (src.alignment) dst.alignment = src.alignment;
        if (src.spaceBeforePt) dst.spaceBeforePt = src.spaceBeforePt;
        if (src.spaceAfterPt) dst.spaceAfterPt = src.spaceAfterPt;
        if (src.lineSpacing) dst.lineSpacing = src.lineSpacing;
        if (src.numId) dst.numId = src.numId;
        if (src.ilvl) dst.ilvl = src.ilvl;
    }

    std::optional<RPrProps> extractRPr(const pugi::xml_node& rPr) const
    {
        if (!rPr) {
            return std::nullopt;
        }
        RPrProps props;
        if (const pugi::xml_node fonts = childByLocal(rPr, "rFonts")) {
            std::string family = attrByLocalOr(fonts, "ascii");
            if (family.empty()) family = attrByLocalOr(fonts, "hAnsi");
            if (family.empty()) family = attrByLocalOr(fonts, "eastAsia");
            if (!family.empty()) props.fontFamily = family;
        }
        if (const pugi::xml_node sz = childByLocal(rPr, "sz")) {
            if (const auto v = parseIntValue(attrByLocalOr(sz, "val"))) {
                props.fontSizePt = static_cast<double>(*v) / 2.0;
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
            props.underline = !(val && lowerCopy(*val) == "none");
        }
        if (const pugi::xml_node color = childByLocal(rPr, "color")) {
            if (const auto c = parseHexColor(attrByLocalOr(color, "val"))) {
                props.color = *c;
            }
        }
        return props;
    }

    std::optional<PPrProps> extractPPr(const pugi::xml_node& pPr) const
    {
        if (!pPr) {
            return std::nullopt;
        }
        PPrProps props;
        if (const pugi::xml_node jc = childByLocal(pPr, "jc")) {
            props.alignment = alignmentFromJc(attrByLocalOr(jc, "val"));
        }
        if (const pugi::xml_node spacing = childByLocal(pPr, "spacing")) {
            if (const auto before = attrTwipsToPt(spacing, "before")) {
                props.spaceBeforePt = *before;
            }
            if (const auto after = attrTwipsToPt(spacing, "after")) {
                props.spaceAfterPt = *after;
            }
            // w:line with lineRule=auto is a multiple of single
            // spacing in 1/240ths of a line (OOXML ST_LineSpacing).
            const std::string lineRule = attrByLocalOr(spacing, "lineRule");
            if (lowerCopy(lineRule) == "auto") {
                if (const auto line = parseIntValue(attrByLocalOr(spacing, "line"))) {
                    props.lineSpacing = static_cast<double>(*line) / 240.0;
                }
            }
        }
        if (const pugi::xml_node numPr = childByLocal(pPr, "numPr")) {
            if (const auto sub = childByLocal(numPr, "numId")) {
                if (const auto v = parseIntValue(attrByLocalOr(sub, "val"))) {
                    props.numId = static_cast<int>(*v);
                }
            }
            props.ilvl = 0;
            if (const auto sub = childByLocal(numPr, "ilvl")) {
                if (const auto v = parseIntValue(attrByLocalOr(sub, "val"))) {
                    props.ilvl = static_cast<int>(*v);
                }
            }
        }
        // w:ind (left/firstLine/hanging) is intentionally not mapped:
        // the model has no paragraph-indent field (listLevel comes
        // from numPr only).
        return props;
    }

    // Style chain root..leaf (basedOn resolved recursively, cycle-safe).
    std::vector<std::string> styleChain(const std::string& styleId) const
    {
        std::vector<std::string> chain;
        std::set<std::string> visited;
        const std::function<void(const std::string&)> visit =
            [&](const std::string& id) {
                if (id.empty() || visited.count(id) != 0) {
                    return;
                }
                visited.insert(id);
                const auto it = stylesById.find(id);
                if (it == stylesById.end()) {
                    return;
                }
                visit(it->second.basedOn);
                chain.push_back(id);
            };
        visit(styleId);
        return chain;
    }

    const StyleDef* findStyleById(const std::string& id) const
    {
        const auto it = stylesById.find(id);
        return it == stylesById.end() ? nullptr : &it->second;
    }

    const StyleDef* findStyleByIdOrName(const std::string& query) const
    {
        if (const StyleDef* byId = findStyleById(query)) {
            return byId;
        }
        const std::string wanted = normalizeKey(query);
        for (const auto& kv : stylesById) {
            if (normalizeKey(kv.first) == wanted ||
                normalizeKey(kv.second.name) == wanted) {
                return &kv.second;
            }
        }
        return nullptr;
    }

    RPrProps resolveStyleRPr(const std::string& styleId) const
    {
        RPrProps eff = docDefaultsRpr;
        for (const std::string& id : styleChain(styleId)) {
            if (const StyleDef* style = findStyleById(id)) {
                if (style->rpr) {
                    applyRPr(eff, *style->rpr);
                }
            }
        }
        return eff;
    }

    PPrProps resolveStylePPr(const std::string& styleId) const
    {
        PPrProps eff = docDefaultsPpr;
        for (const std::string& id : styleChain(styleId)) {
            if (const StyleDef* style = findStyleById(id)) {
                if (style->ppr) {
                    applyPPr(eff, *style->ppr);
                }
            }
        }
        return eff;
    }

    int headingLevelForStyle(const std::string& styleId) const
    {
        const auto levelForKey = [](const std::string& key) -> int {
            const std::string k = normalizeKey(key);
            if (k == "title") {
                return 1; // documented v1 mapping: Title -> H1-level
            }
            if (k.size() == 8 && k.compare(0, 7, "heading") == 0 &&
                k[7] >= '1' && k[7] <= '6') {
                return k[7] - '0';
            }
            return 0;
        };
        // Direct style first, then ancestors root..leaf.
        if (const StyleDef* direct = findStyleById(styleId)) {
            if (const int lvl = levelForKey(direct->id)) return lvl;
            if (const int lvl = levelForKey(direct->name)) return lvl;
        }
        for (const std::string& id : styleChain(styleId)) {
            const StyleDef* style = findStyleById(id);
            if (style == nullptr) continue;
            if (const int lvl = levelForKey(style->id)) return lvl;
            if (const int lvl = levelForKey(style->name)) return lvl;
        }
        return 0;
    }

    ListKind resolveListKind(int numId, int ilvl) const
    {
        const auto numIt = numToAbstract.find(numId);
        if (numIt == numToAbstract.end()) {
            return ListKind::Bullet; // numPr present but unresolvable
        }
        const auto absIt = abstractNums.find(numIt->second);
        if (absIt == abstractNums.end()) {
            return ListKind::Bullet;
        }
        const auto lvlIt = absIt->second.find(ilvl);
        if (lvlIt == absIt->second.end()) {
            return ListKind::Bullet;
        }
        const std::string fmt = lowerCopy(lvlIt->second.numFmt);
        if (fmt == "bullet") {
            return ListKind::Bullet;
        }
        static const std::set<std::string> kNumbered = {
            "decimal", "decimalzero", "upperroman", "lowerroman", "upperletter",
            "lowerletter", "ordinal", "ordinaltext", "cardinaltext", "hex",
            "chicago", "ideographdigital", "japanesecounting", "koreannumbering",
            "aiueo", "iroha", "none"};
        if (fmt != "none" && kNumbered.count(fmt) != 0) {
            return ListKind::Numbered;
        }
        return ListKind::Bullet; // none/other (documented)
    }

    static RunStyle toRunStyle(const RPrProps& props)
    {
        RunStyle style; // defaults: 11pt black, empty family
        if (props.fontFamily) style.fontFamily = *props.fontFamily;
        if (props.fontSizePt) style.fontSizePt = *props.fontSizePt;
        if (props.bold) style.bold = *props.bold;
        if (props.italic) style.italic = *props.italic;
        if (props.underline) style.underline = *props.underline;
        if (props.strikethrough) style.strikethrough = *props.strikethrough;
        if (props.color) style.color = *props.color;
        return style;
    }

    // ---- sections ----

    void ensureSection()
    {
        if (doc.sections.empty()) {
            doc.sections.push_back(Section{});
            metas.push_back(SectionMeta{});
        }
        while (metas.size() < doc.sections.size()) {
            metas.push_back(SectionMeta{});
        }
    }

    void startNewSectionCloneCurrent()
    {
        ensureSection();
        Section section;
        section.page = doc.sections.back().page;
        doc.sections.push_back(std::move(section));
        metas.push_back(metas.back());
    }

    PageSetup pageSetupFromSectPr(const pugi::xml_node& sectPr) const
    {
        PageSetup setup;
        if (const pugi::xml_node pgSz = childByLocal(sectPr, "pgSz")) {
            if (const auto w = attrTwipsToPt(pgSz, "w")) setup.widthPt = *w;
            if (const auto h = attrTwipsToPt(pgSz, "h")) setup.heightPt = *h;
            // orient is used as-is: OOXML stores w/h already oriented.
            const auto approx = [](double a, double b) {
                return std::fabs(a - b) < 6.0;
            };
            if (approx(setup.widthPt, 595.28) && approx(setup.heightPt, 841.89)) {
                setup.kind = PageKind::A4;
            } else if (approx(setup.widthPt, 612.0) && approx(setup.heightPt, 792.0)) {
                setup.kind = PageKind::Letter;
            } else if (approx(setup.widthPt, 841.89) && approx(setup.heightPt, 1190.55)) {
                setup.kind = PageKind::A3;
            } else {
                setup.kind = PageKind::Custom;
            }
        }
        if (const pugi::xml_node pgMar = childByLocal(sectPr, "pgMar")) {
            if (const auto v = attrTwipsToPt(pgMar, "top")) setup.marginTopPt = *v;
            if (const auto v = attrTwipsToPt(pgMar, "right")) setup.marginRightPt = *v;
            if (const auto v = attrTwipsToPt(pgMar, "bottom")) setup.marginBottomPt = *v;
            if (const auto v = attrTwipsToPt(pgMar, "left")) setup.marginLeftPt = *v;
            // header/footer/gutter margins are ignored.
        }
        return setup;
    }

    SectionMeta metaFromSectPr(const pugi::xml_node& sectPr, const std::string& partPath)
    {
        SectionMeta meta;
        const auto pickPart = [&](const std::string& refLocal) -> std::string {
            const std::vector<pugi::xml_node> refs = childrenByLocal(sectPr, refLocal);
            if (refs.empty()) {
                return "";
            }
            pugi::xml_node chosen = refs.front();
            for (const pugi::xml_node& ref : refs) {
                const std::string type = lowerCopy(attrByLocalOr(ref, "type"));
                if (type.empty() || type == "default") {
                    chosen = ref;
                    break;
                }
            }
            const std::string relId = attrByLocalOr(chosen, "id");
            if (relId.empty()) {
                return "";
            }
            const auto& rels = relsForPart(partPath);
            const auto it = rels.find(relId);
            return it == rels.end() ? std::string() : it->second;
        };
        meta.headerPart = pickPart("headerReference");
        meta.footerPart = pickPart("footerReference");
        return meta;
    }

    void applySectPr(const pugi::xml_node& sectPr, const std::string& partPath)
    {
        ensureSection();
        doc.sections.back().page = pageSetupFromSectPr(sectPr);
        metas.back() = metaFromSectPr(sectPr, partPath);
    }

    // ---- paragraph / run parsing ----

    static void appendRunText(Seg& seg, const std::string& text, const RunStyle& style)
    {
        if (text.empty()) {
            return;
        }
        if (!seg.para.runs.empty() && stylesEqual(seg.para.runs.back().style, style)) {
            seg.para.runs.back().text += text;
            return;
        }
        TextRun run;
        run.text = text;
        run.style = style;
        seg.para.runs.push_back(std::move(run));
    }

    static std::string mimeForTarget(const std::string& targetPath)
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
        return ""; // emf/wmf/unknown: image skipped (documented)
    }

    void extractDrawing(const pugi::xml_node& drawing, const std::string& partPath, Seg& seg)
    {
        // Textbox: parse its paragraphs as normal blocks after the
        // current paragraph (documented basic support).
        if (const pugi::xml_node txbx = findFirstDescendantByLocal(drawing, "txbxContent")) {
            for (const pugi::xml_node& pNode : childrenByLocal(txbx, "p")) {
                ParaResult result = parseParagraphNode(pNode, partPath);
                for (Seg& s : result.segments) {
                    seg.extras.push_back(Block(std::move(s.para)));
                    for (Block& extra : s.extras) {
                        seg.extras.push_back(std::move(extra));
                    }
                }
            }
            return;
        }
        std::string relId;
        if (const pugi::xml_node blip = findFirstDescendantByLocal(drawing, "blip")) {
            relId = attrByLocalOr(blip, "embed");
        }
        if (relId.empty()) {
            if (const pugi::xml_node imagedata =
                    findFirstDescendantByLocal(drawing, "imagedata")) {
                relId = attrByLocalOr(imagedata, "id");
            }
        }
        if (relId.empty()) {
            return;
        }
        const auto& rels = relsForPart(partPath);
        const auto relIt = rels.find(relId);
        if (relIt == rels.end()) {
            return;
        }
        const std::string targetPath = relIt->second;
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
        // Size precedence (Phase B2-fix): (1) the pic's own
        // pic:spPr/a:xfrm/a:ext, (2) wp:extent as a direct child of
        // the wp:anchor/wp:inline wrapper holding this drawing,
        // (3) an a:ext scoped strictly inside the pic element.
        // Never take extents from sibling shapes/connectors in the
        // drawing (the previous first-descendant search grabbed a
        // connector's near-zero extent for anchored pictures).
        {
            bool haveSize = false;
            const auto applyExt = [&](const pugi::xml_node& ext) {
                if (!ext || haveSize) return;
                const auto cx = parseIntValue(attrByLocalOr(ext, "cx"));
                const auto cy = parseIntValue(attrByLocalOr(ext, "cy"));
                if (cx && cy && *cx > 0 && *cy > 0) {
                    image.widthPt = static_cast<double>(*cx) * 72.0 / 914400.0;
                    image.heightPt = static_cast<double>(*cy) * 72.0 / 914400.0;
                    haveSize = true;
                }
            };
            const pugi::xml_node pic = findFirstDescendantByLocal(drawing, "pic");
            if (pic) {
                if (const pugi::xml_node spPr = childByLocal(pic, "spPr")) {
                    if (const pugi::xml_node xfrm = childByLocal(spPr, "xfrm")) {
                        applyExt(childByLocal(xfrm, "ext"));
                    }
                }
            }
            if (!haveSize) {
                if (const pugi::xml_node wrapper = drawing.parent()) {
                    applyExt(childByLocal(wrapper, "extent"));
                }
            }
            if (!haveSize && pic) {
                applyExt(findFirstDescendantByLocal(pic, "ext"));
            }
        }
        if (const pugi::xml_node docPr = findFirstDescendantByLocal(drawing, "docPr")) {
            image.altText = attrByLocalOr(docPr, "descr");
            if (image.altText.empty()) {
                image.altText = attrByLocalOr(docPr, "title");
            }
        }
        seg.extras.push_back(Block(std::move(image)));
    }

    void parseRun(const pugi::xml_node& runNode, const std::string& partPath,
                  const RPrProps& baseProps, const std::optional<RPrProps>& extraProps,
                  Seg& seg, std::vector<Seg>& segments, const Paragraph& paraTemplate)
    {
        RPrProps eff = baseProps;
        if (extraProps) {
            applyRPr(eff, *extraProps);
        }
        const pugi::xml_node rPr = childByLocal(runNode, "rPr");
        if (rPr) {
            if (const pugi::xml_node rStyle = childByLocal(rPr, "rStyle")) {
                const std::string charStyleId = attrByLocalOr(rStyle, "val");
                if (!charStyleId.empty()) {
                    applyRPr(eff, resolveStyleRPr(charStyleId));
                }
            }
            if (const auto direct = extractRPr(rPr)) {
                applyRPr(eff, *direct);
            }
        }
        const RunStyle style = toRunStyle(eff);
        for (pugi::xml_node child = runNode.first_child(); child; child = child.next_sibling()) {
            if (!isElement(child)) {
                continue;
            }
            const std::string ln = localName(child.name());
            if (ln == "rPr") {
                continue;
            } else if (ln == "t") {
                appendRunText(seg, elementText(child), style);
            } else if (ln == "tab") {
                appendRunText(seg, "\t", style);
            } else if (ln == "br") {
                if (lowerCopy(attrByLocalOr(child, "type")) == "page") {
                    // Page break: flush the current segment; the walker
                    // starts a new Section between segments. The model
                    // has no page-break block (documented representation).
                    segments.push_back(std::move(seg));
                    seg = Seg{};
                    seg.para = paraTemplate;
                } else {
                    appendRunText(seg, "\n", style);
                }
            } else if (ln == "cr") {
                appendRunText(seg, "\n", style);
            } else if (ln == "drawing" || ln == "pict") {
                extractDrawing(child, partPath, seg);
            }
            // w:sym, w:lastRenderedPageBreak, footnote/endnote/comment
            // references, field instructions: ignored (documented).
        }
    }

    void walkParaChildren(const pugi::xml_node& node, const std::string& partPath,
                          const RPrProps& baseProps,
                          const std::optional<RPrProps>& extraProps,
                          Seg& seg, std::vector<Seg>& segments,
                          const Paragraph& paraTemplate)
    {
        for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
            if (!isElement(child) || checkCancelled()) {
                continue;
            }
            const std::string ln = localName(child.name());
            if (ln == "pPr") {
                continue;
            } else if (ln == "r") {
                parseRun(child, partPath, baseProps, extraProps, seg, segments, paraTemplate);
            } else if (ln == "del") {
                continue; // deleted revisions skipped: final view only
            } else if (ln == "ins" || ln == "smartTag" || ln == "fldSimple") {
                walkParaChildren(child, partPath, baseProps, extraProps, seg, segments,
                                 paraTemplate);
            } else if (ln == "hyperlink") {
                std::optional<RPrProps> combined = extraProps;
                if (const StyleDef* linkStyle = findStyleByIdOrName("Hyperlink")) {
                    RPrProps merged = combined.has_value() ? *combined : RPrProps{};
                    applyRPr(merged, resolveStyleRPr(linkStyle->id));
                    combined = merged;
                }
                walkParaChildren(child, partPath, baseProps, combined, seg, segments,
                                 paraTemplate);
            } else if (ln == "sdt") {
                if (const pugi::xml_node content = childByLocal(child, "sdtContent")) {
                    walkParaChildren(content, partPath, baseProps, extraProps, seg, segments,
                                     paraTemplate);
                }
            } else if (ln == "AlternateContent") {
                if (const pugi::xml_node choice = childByLocal(child, "Choice")) {
                    walkParaChildren(choice, partPath, baseProps, extraProps, seg, segments,
                                     paraTemplate);
                }
            } else {
                // Generic wrapper descent (bookmarks etc. are leaves and
                // simply contribute nothing).
                walkParaChildren(child, partPath, baseProps, extraProps, seg, segments,
                                 paraTemplate);
            }
        }
    }

    ParaResult parseParagraphNode(const pugi::xml_node& pNode, const std::string& partPath)
    {
        ParaResult result;
        const pugi::xml_node pPr = childByLocal(pNode, "pPr");
        std::string styleId;
        if (const pugi::xml_node pStyle = childByLocal(pPr, "pStyle")) {
            styleId = attrByLocalOr(pStyle, "val");
        }
        PPrProps effP = resolveStylePPr(styleId);
        if (const auto direct = extractPPr(pPr)) {
            applyPPr(effP, *direct);
        }
        Paragraph tmpl;
        tmpl.alignment = effP.alignment.value_or(Alignment::Left);
        tmpl.spaceBeforePt = effP.spaceBeforePt.value_or(0.0);
        tmpl.spaceAfterPt = effP.spaceAfterPt.value_or(0.0);
        tmpl.lineSpacing = effP.lineSpacing.value_or(0.0);
        tmpl.headingLevel = headingLevelForStyle(styleId);
        if (effP.numId || effP.ilvl) {
            const int ilvl = effP.ilvl.value_or(0);
            tmpl.listLevel = ilvl;
            tmpl.listKind = effP.numId ? resolveListKind(*effP.numId, ilvl)
                                       : ListKind::Bullet;
        }
        const RPrProps baseRpr = resolveStyleRPr(styleId);
        Seg seg;
        seg.para = tmpl;
        walkParaChildren(pNode, partPath, baseRpr, std::nullopt, seg, result.segments, tmpl);
        result.segments.push_back(std::move(seg));
        return result;
    }

    // ---- tables ----

    void collectCellContent(const pugi::xml_node& tc, const std::string& partPath,
                            TableCell& cell)
    {
        for (pugi::xml_node child = tc.first_child(); child; child = child.next_sibling()) {
            if (!isElement(child) || checkCancelled()) {
                continue;
            }
            const std::string ln = localName(child.name());
            if (ln == "tcPr") {
                continue;
            } else if (ln == "p") {
                ParaResult result = parseParagraphNode(child, partPath);
                for (Seg& seg : result.segments) {
                    cell.paragraphs.push_back(std::move(seg.para));
                    for (Block& extra : seg.extras) {
                        if (const Paragraph* textboxPara = std::get_if<Paragraph>(&extra)) {
                            cell.paragraphs.push_back(*textboxPara);
                        }
                        // Inline images inside cells are dropped (the
                        // cell model holds paragraphs only; documented).
                    }
                }
            } else if (ln == "tbl") {
                flattenNestedTable(child, partPath, cell);
            } else if (ln == "sdt") {
                if (const pugi::xml_node content = childByLocal(child, "sdtContent")) {
                    collectCellContent(content, partPath, cell);
                }
            } else if (ln == "ins") {
                collectCellContent(child, partPath, cell);
            }
        }
    }

    void flattenNestedTable(const pugi::xml_node& tblNode, const std::string& partPath,
                            TableCell& cell)
    {
        // Nested tables are flattened (documented simple recursion):
        // each nested row becomes one paragraph joining its cells'
        // plain texts with ' '.
        Table nested = parseTableNode(tblNode, partPath);
        for (const auto& row : nested.rows) {
            std::string joined;
            bool first = true;
            for (const TableCell& nestedCell : row) {
                std::string text = nestedCell.plainText();
                std::replace(text.begin(), text.end(), '\n', ' ');
                if (text.empty()) {
                    continue;
                }
                if (!first) {
                    joined += ' ';
                }
                first = false;
                joined += text;
            }
            if (!joined.empty()) {
                Paragraph para;
                TextRun run;
                run.text = joined;
                para.runs.push_back(std::move(run));
                cell.paragraphs.push_back(std::move(para));
            }
        }
    }

    Table parseTableNode(const pugi::xml_node& tblNode, const std::string& partPath)
    {
        Table table;
        if (const pugi::xml_node grid = childByLocal(tblNode, "tblGrid")) {
            for (const pugi::xml_node& col : childrenByLocal(grid, "gridCol")) {
                if (const auto w = attrTwipsToPt(col, "w")) {
                    table.columnWidthsPt.push_back(*w);
                }
            }
        }
        struct ActiveMerge {
            int startRow = 0;
            int startCellIdx = 0;
        };
        std::map<int, ActiveMerge> activeByCol;
        int rowIndex = 0;
        for (const pugi::xml_node& tr : childrenByLocal(tblNode, "tr")) {
            if (checkCancelled()) {
                break;
            }
            if (rowIndex == 0) {
                if (const pugi::xml_node trPr = childByLocal(tr, "trPr")) {
                    if (childByLocal(trPr, "tblHeader")) {
                        table.hasHeaderRow = true;
                    }
                }
            }
            std::vector<TableCell> row;
            int colCursor = 0;
            for (const pugi::xml_node& tc : childrenByLocal(tr, "tc")) {
                const pugi::xml_node tcPr = childByLocal(tc, "tcPr");
                int gridSpan = 1;
                if (const pugi::xml_node span = childByLocal(tcPr, "gridSpan")) {
                    if (const auto v = parseIntValue(attrByLocalOr(span, "val"))) {
                        gridSpan = std::max(1, static_cast<int>(*v));
                    }
                }
                bool isRestart = false;
                bool isContinue = false;
                if (const pugi::xml_node vMerge = childByLocal(tcPr, "vMerge")) {
                    if (lowerCopy(attrByLocalOr(vMerge, "val")) == "restart") {
                        isRestart = true;
                    } else {
                        isContinue = true;
                    }
                }
                if (isContinue) {
                    // Covered by the span above: grow its rowspan and
                    // do not add a cell to this row (documented).
                    const auto it = activeByCol.find(colCursor);
                    if (it != activeByCol.end() &&
                        it->second.startRow < static_cast<int>(table.rows.size()) &&
                        it->second.startCellIdx <
                            static_cast<int>(table.rows[static_cast<std::size_t>(
                                                     it->second.startRow)]
                                                 .size())) {
                        table.rows[static_cast<std::size_t>(it->second.startRow)]
                                  [static_cast<std::size_t>(it->second.startCellIdx)]
                                      .rowspan += 1;
                    }
                    colCursor += gridSpan;
                    continue;
                }
                TableCell cell;
                cell.colspan = gridSpan;
                if (const pugi::xml_node shd = childByLocal(tcPr, "shd")) {
                    if (const auto fill = parseHexColor(attrByLocalOr(shd, "fill"))) {
                        cell.fill = *fill;
                    }
                }
                if (const pugi::xml_node tcBorders = childByLocal(tcPr, "tcBorders")) {
                    bool allNone = true;
                    bool sawEdge = false;
                    for (const char* edgeName : {"top", "left", "bottom", "right"}) {
                        if (const pugi::xml_node edge = childByLocal(tcBorders, edgeName)) {
                            sawEdge = true;
                            if (lowerCopy(attrByLocalOr(edge, "val")) != "none") {
                                allNone = false;
                            }
                        }
                    }
                    if (sawEdge && allNone) {
                        cell.border = false;
                    }
                }
                if (const pugi::xml_node jc = childByLocal(tcPr, "jc")) {
                    cell.alignment = alignmentFromJc(attrByLocalOr(jc, "val"));
                }
                collectCellContent(tc, partPath, cell);
                if (cell.paragraphs.empty()) {
                    cell.paragraphs.push_back(Paragraph{});
                }
                const int cellIdx = static_cast<int>(row.size());
                row.push_back(std::move(cell));
                if (isRestart) {
                    for (int c = colCursor; c < colCursor + gridSpan; ++c) {
                        activeByCol[c] = ActiveMerge{rowIndex, cellIdx};
                    }
                } else {
                    for (int c = colCursor; c < colCursor + gridSpan; ++c) {
                        activeByCol.erase(c);
                    }
                }
                colCursor += gridSpan;
            }
            table.rows.push_back(std::move(row));
            ++rowIndex;
        }
        return table;
    }

    // ---- body / header-footer walks ----

    void walkBody(const pugi::xml_node& container, const std::string& partPath)
    {
        for (pugi::xml_node child = container.first_child(); child; child = child.next_sibling()) {
            if (!isElement(child) || checkCancelled()) {
                continue;
            }
            const std::string ln = localName(child.name());
            if (ln == "p") {
                ensureSection();
                pugi::xml_node paraSectPr;
                if (const pugi::xml_node pPr = childByLocal(child, "pPr")) {
                    paraSectPr = childByLocal(pPr, "sectPr");
                }
                ParaResult result = parseParagraphNode(child, partPath);
                const std::size_t segCount = result.segments.size();
                for (std::size_t i = 0; i < segCount; ++i) {
                    Seg& seg = result.segments[i];
                    doc.sections.back().blocks.push_back(Block(std::move(seg.para)));
                    for (Block& extra : seg.extras) {
                        doc.sections.back().blocks.push_back(std::move(extra));
                    }
                    if (i + 1 < segCount) {
                        startNewSectionCloneCurrent();
                    }
                }
                if (paraSectPr) {
                    // Paragraph-level sectPr terminates this section,
                    // unless its type is continuous: a continuous
                    // break merges into the current section with its
                    // page setup kept (mid-stream pgSz/pgMar changes
                    // are a documented limitation).
                    const pugi::xml_node typeNode = childByLocal(paraSectPr, "type");
                    const bool continuous =
                        typeNode && lowerCopy(attrByLocalOr(typeNode, "val")) == "continuous";
                    if (!continuous) {
                        applySectPr(paraSectPr, partPath);
                        doc.sections.push_back(Section{});
                        metas.push_back(SectionMeta{});
                    }
                }
            } else if (ln == "tbl") {
                ensureSection();
                doc.sections.back().blocks.push_back(Block(parseTableNode(child, partPath)));
            } else if (ln == "sectPr") {
                // Body-level sectPr (usually the final one): applies
                // its setup to the section being built (documented v1;
                // the final sectPr also seeds section 0 -- see parse()).
                applySectPr(child, partPath);
            } else if (ln == "sdt") {
                if (const pugi::xml_node content = childByLocal(child, "sdtContent")) {
                    walkBody(content, partPath);
                }
            } else if (ln == "ins") {
                walkBody(child, partPath);
            }
            // bookmarkStart/bookmarkEnd/proofErr/etc.: ignored.
        }
    }

    void walkHeaderFooter(const pugi::xml_node& container, const std::string& partPath,
                          std::vector<Block>& out)
    {
        for (pugi::xml_node child = container.first_child(); child; child = child.next_sibling()) {
            if (!isElement(child) || checkCancelled()) {
                continue;
            }
            const std::string ln = localName(child.name());
            if (ln == "p") {
                ParaResult result = parseParagraphNode(child, partPath);
                for (Seg& seg : result.segments) {
                    out.push_back(Block(std::move(seg.para)));
                    for (Block& extra : seg.extras) {
                        out.push_back(std::move(extra));
                    }
                }
            } else if (ln == "tbl") {
                // Tables in headers/footers are flattened to their
                // cells' paragraphs (documented).
                Table table = parseTableNode(child, partPath);
                for (auto& row : table.rows) {
                    for (TableCell& cell : row) {
                        for (Paragraph& para : cell.paragraphs) {
                            out.push_back(Block(std::move(para)));
                        }
                    }
                }
            } else if (ln == "sdt") {
                if (const pugi::xml_node content = childByLocal(child, "sdtContent")) {
                    walkHeaderFooter(content, partPath, out);
                }
            } else if (ln == "ins") {
                walkHeaderFooter(child, partPath, out);
            }
        }
    }
};

// ---------------------------------------------------------------------------
// Part-level (styles / numbering / core props) parsing, degrade-on-error
// ---------------------------------------------------------------------------

void parseStylesPart(Impl& impl)
{
    const ZipEntry* entry = impl.findPart("word/styles.xml");
    if (entry == nullptr) {
        return;
    }
    pugi::xml_document stylesDoc;
    pugi::xml_parse_result res;
    if (!loadXml(entry->data.data(), entry->data.size(), stylesDoc, res)) {
        return; // malformed non-document part: degrade (documented)
    }
    const pugi::xml_node root = stylesDoc.first_child();
    if (!root) {
        return;
    }
    if (const pugi::xml_node defaults = childByLocal(root, "docDefaults")) {
        pugi::xml_node rPrNode;
        if (const pugi::xml_node rPrDefault = childByLocal(defaults, "rPrDefault")) {
            rPrNode = childByLocal(rPrDefault, "rPr");
        }
        if (!rPrNode) {
            rPrNode = childByLocal(defaults, "rPr");
        }
        if (const auto props = impl.extractRPr(rPrNode)) {
            impl.docDefaultsRpr = *props;
        }
        pugi::xml_node pPrNode;
        if (const pugi::xml_node pPrDefault = childByLocal(defaults, "pPrDefault")) {
            pPrNode = childByLocal(pPrDefault, "pPr");
        }
        if (!pPrNode) {
            pPrNode = childByLocal(defaults, "pPr");
        }
        if (const auto props = impl.extractPPr(pPrNode)) {
            impl.docDefaultsPpr = *props;
        }
    }
    for (const pugi::xml_node& styleNode : childrenByLocal(root, "style")) {
        StyleDef def;
        def.id = attrByLocalOr(styleNode, "styleId");
        if (def.id.empty()) {
            continue;
        }
        if (const pugi::xml_node name = childByLocal(styleNode, "name")) {
            def.name = attrByLocalOr(name, "val");
        }
        if (const pugi::xml_node basedOn = childByLocal(styleNode, "basedOn")) {
            def.basedOn = attrByLocalOr(basedOn, "val");
        }
        def.rpr = impl.extractRPr(childByLocal(styleNode, "rPr"));
        def.ppr = impl.extractPPr(childByLocal(styleNode, "pPr"));
        impl.stylesById[def.id] = std::move(def);
    }
}

void parseNumberingPart(Impl& impl)
{
    const ZipEntry* entry = impl.findPart("word/numbering.xml");
    if (entry == nullptr) {
        return;
    }
    pugi::xml_document numberingDoc;
    pugi::xml_parse_result res;
    if (!loadXml(entry->data.data(), entry->data.size(), numberingDoc, res)) {
        return; // degrade (documented)
    }
    const pugi::xml_node root = numberingDoc.first_child();
    if (!root) {
        return;
    }
    for (const pugi::xml_node& absNode : childrenByLocal(root, "abstractNum")) {
        const auto absId = parseIntValue(attrByLocalOr(absNode, "abstractNumId"));
        if (!absId) {
            continue;
        }
        std::map<int, NumLevel> levels;
        for (const pugi::xml_node& lvl : childrenByLocal(absNode, "lvl")) {
            const auto ilvl = parseIntValue(attrByLocalOr(lvl, "ilvl"));
            if (!ilvl) {
                continue;
            }
            NumLevel level;
            if (const pugi::xml_node fmt = childByLocal(lvl, "numFmt")) {
                level.numFmt = attrByLocalOr(fmt, "val");
            }
            if (const pugi::xml_node text = childByLocal(lvl, "lvlText")) {
                level.lvlText = attrByLocalOr(text, "val");
            }
            levels[static_cast<int>(*ilvl)] = std::move(level);
        }
        impl.abstractNums[static_cast<int>(*absId)] = std::move(levels);
    }
    for (const pugi::xml_node& numNode : childrenByLocal(root, "num")) {
        const auto numId = parseIntValue(attrByLocalOr(numNode, "numId"));
        if (!numId) {
            continue;
        }
        if (const pugi::xml_node absRef = childByLocal(numNode, "abstractNumId")) {
            if (const auto absId = parseIntValue(attrByLocalOr(absRef, "val"))) {
                impl.numToAbstract[static_cast<int>(*numId)] = static_cast<int>(*absId);
            }
        }
    }
}

void parseCorePropsPart(Impl& impl)
{
    const ZipEntry* entry = impl.findPart("docProps/core.xml");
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
        impl.doc.title = elementText(title);
    }
    if (const pugi::xml_node creator = findFirstDescendantByLocal(root, "creator")) {
        impl.doc.author = elementText(creator);
    }
}

} // namespace

ConvertResult DocxParser::parse(const std::string& inputPath, Document& out,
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
                             "Cannot read .docx ZIP archive '" + inputPath + "': " + zipError};
    }
    const ZipEntry* docEntry = impl.findPart("word/document.xml");
    if (docEntry == nullptr) {
        return ConvertResult{false,
                             "Not a valid .docx (missing word/document.xml): " + inputPath};
    }

    pugi::xml_document documentDoc;
    pugi::xml_parse_result parseRes;
    if (!loadXml(docEntry->data.data(), docEntry->data.size(), documentDoc, parseRes)) {
        return ConvertResult{false, std::string("Failed to parse word/document.xml: ") +
                                        parseRes.description()};
    }
    const pugi::xml_node docRoot = documentDoc.first_child();
    const pugi::xml_node body = childByLocal(docRoot, "body");
    if (!body) {
        return ConvertResult{false,
                             "Failed to parse word/document.xml: missing w:body"};
    }

    parseCorePropsPart(impl);
    parseStylesPart(impl);
    parseNumberingPart(impl);

    impl.doc.sections.push_back(Section{});
    impl.metas.push_back(SectionMeta{});

    // Seed section 0 with the (usual, final) body-level sectPr so that
    // page-break sections cloned from it inherit the same page setup
    // and header/footer parts (documented v1 approximation).
    {
        pugi::xml_node seedSectPr;
        for (pugi::xml_node child = body.first_child(); child; child = child.next_sibling()) {
            if (isElement(child) && localName(child.name()) == "sectPr") {
                seedSectPr = child;
            }
        }
        if (seedSectPr) {
            impl.applySectPr(seedSectPr, "word/document.xml");
        }
    }

    impl.walkBody(body, "word/document.xml");
    if (impl.checkCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    impl.ensureSection();
    const std::size_t sectionCount = impl.doc.sections.size();
    for (std::size_t i = 0; i < sectionCount; ++i) {
        const SectionMeta meta =
            i < impl.metas.size() ? impl.metas[i] : SectionMeta{};
        const auto fillPart = [&](const std::string& partPath, const char* containerLocal,
                                  std::vector<Block>& target) {
            if (partPath.empty() || impl.checkCancelled()) {
                return;
            }
            const ZipEntry* entry = impl.findPart(partPath);
            if (entry == nullptr) {
                return;
            }
            pugi::xml_document partDoc;
            pugi::xml_parse_result partRes;
            if (!loadXml(entry->data.data(), entry->data.size(), partDoc, partRes)) {
                return; // malformed header/footer part: degrade (documented)
            }
            const pugi::xml_node root = partDoc.first_child();
            pugi::xml_node container = childByLocal(root, containerLocal);
            if (!container) {
                container = root;
            }
            if (container) {
                impl.walkHeaderFooter(container, partPath, target);
            }
        };
        fillPart(meta.headerPart, "hdr", impl.doc.sections[i].header);
        fillPart(meta.footerPart, "ftr", impl.doc.sections[i].footer);
    }
    if (impl.checkCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    // Drop trailing sections that ended up with no content at all
    // (e.g. created after a paragraph-level sectPr on the final
    // paragraph); they would render as blank pages.
    while (impl.doc.sections.size() > 1) {
        const Section& last = impl.doc.sections.back();
        if (!last.blocks.empty() || !last.header.empty() || !last.footer.empty()) break;
        impl.doc.sections.pop_back();
        if (!impl.metas.empty()) impl.metas.pop_back();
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
