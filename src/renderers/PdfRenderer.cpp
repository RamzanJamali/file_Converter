// PdfRenderer (Phase 2B): fc::Document -> PDF.
//
// Own low-level PDF writer (classic xref table), own layout/pagination
// engine, HarfBuzz shaping on a FreeType backend, zlib stream compression
// and FULL font embedding (no subsetting in v1 -- generated PDFs are
// larger, roughly one full TTF per used font, but extraction/validity are
// reliable). MuPDF is deliberately not used here; it is only used by
// tests/pdf_smoke.cpp to reopen and validate the output.
//
// Page resolution rule (documented choice):
//   Section.page (points) is used as-is, EXCEPT when the PdfOptions page
//   settings differ from their built-in defaults (choice != A4, landscape,
//   custom size != 210x297mm, or any margin != 15mm), or when Section.page
//   has no positive size. In that case the page size/margins are recomputed
//   from PdfOptions (mm -> pt, landscape swaps width/height) and override
//   the section setup. With default ConversionOptions the section wins.
//
// HarfBuzz scale handling: an hb_font is created per (font file, size)
// from an FT_Face sized with FT_Set_Char_Size(size*64, 72dpi), as required
// by hb-ft.h ("set face size before creating hb-font"). Glyph advances are
// converted with advancePt = hbAdvance * fontSizePt / hbFontScaleX, which
// is correct whether the FT backend reports positions in 26.6-pixel units
// (scale = ppem*64) or design units (scale = upem).

#if !defined(FC_HAVE_HARFBUZZ)
#error "PdfRenderer.cpp requires HarfBuzz (FC_HAVE_HARFBUZZ) and FreeType"
#endif

#include "renderers/PdfRenderer.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MODULE_H // FT_Done_Library
#include <hb-ft.h>
#include <hb.h>
#include <zlib.h>
#ifdef FC_HAVE_LEPTONICA
#include <leptonica/allheaders.h>
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fc {
namespace {

// ---------------------------------------------------------------- utilities

std::string lowerAscii(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool containsLower(const std::string& lowerHaystack, const char* needle)
{
    return lowerHaystack.find(needle) != std::string::npos;
}

// Decode one UTF-8 code point at byte pos. Returns {codepoint, byteLength};
// invalid bytes decode as U+FFFD with length 1.
std::pair<std::uint32_t, std::size_t> decodeUtf8Next(const std::string& s, std::size_t pos)
{
    if (pos >= s.size()) {
        return {0xFFFDu, 0};
    }
    const unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) {
        return {b0, 1};
    }
    auto cont = [&](std::size_t k) -> int {
        if (pos + k >= s.size()) return -1;
        const unsigned char b = static_cast<unsigned char>(s[pos + k]);
        return (b >= 0x80 && b < 0xC0) ? (b & 0x3F) : -1;
    };
    if ((b0 & 0xE0) == 0xC0) {
        const int c1 = cont(1);
        if (c1 >= 0) return {static_cast<std::uint32_t>(((b0 & 0x1F) << 6) | c1), 2};
    } else if ((b0 & 0xF0) == 0xE0) {
        const int c1 = cont(1), c2 = cont(2);
        if (c1 >= 0 && c2 >= 0) {
            return {static_cast<std::uint32_t>(((b0 & 0x0F) << 12) | (c1 << 6) | c2), 3};
        }
    } else if ((b0 & 0xF8) == 0xF0) {
        const int c1 = cont(1), c2 = cont(2), c3 = cont(3);
        if (c1 >= 0 && c2 >= 0 && c3 >= 0) {
            return {static_cast<std::uint32_t>(((b0 & 0x07) << 18) | (c1 << 12) | (c2 << 6) | c3), 4};
        }
    }
    return {0xFFFDu, 1};
}

void encodeUtf8(std::uint32_t cp, std::string& out)
{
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

std::size_t countCodepoints(const std::string& s)
{
    std::size_t n = 0;
    for (std::size_t i = 0; i < s.size();) {
        i += std::max<std::size_t>(decodeUtf8Next(s, i).second, 1);
        ++n;
    }
    return n;
}

// PDF number: fixed 3-decimal, trailing zeros trimmed, "-0" -> "0".
std::string fmtNum(double v)
{
    if (!std::isfinite(v)) v = 0;
    if (std::fabs(v) < 0.0005) v = 0;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.3f", v);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}

std::string fmtColorComp(std::uint8_t v) { return fmtNum(static_cast<double>(v) / 255.0); }

std::string hexUpper(const std::uint8_t* data, std::size_t n)
{
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    out.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        out.push_back(digits[(data[i] >> 4) & 0xF]);
        out.push_back(digits[data[i] & 0xF]);
    }
    return out;
}

std::string hexU32(std::uint32_t v, int bytes)
{
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    for (int i = bytes * 2 - 1; i >= 0; --i) {
        out.push_back(digits[(v >> (i * 4)) & 0xF]);
    }
    return out;
}

bool readFileBytes(const std::string& path, std::vector<std::uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) return false;
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<std::size_t>(size));
    if (size > 0 && !in.read(reinterpret_cast<char*>(out.data()), size)) return false;
    return true;
}

bool readU16(const std::vector<std::uint8_t>& b, std::size_t off, std::uint16_t& v)
{
    if (off + 2 > b.size()) return false;
    v = static_cast<std::uint16_t>((b[off] << 8) | b[off + 1]);
    return true;
}
bool readI16(const std::vector<std::uint8_t>& b, std::size_t off, std::int16_t& v)
{
    std::uint16_t u = 0;
    if (!readU16(b, off, u)) return false;
    v = static_cast<std::int16_t>(u);
    return true;
}
bool readU32(const std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t& v)
{
    if (off + 4 > b.size()) return false;
    v = (static_cast<std::uint32_t>(b[off]) << 24) | (static_cast<std::uint32_t>(b[off + 1]) << 16) |
        (static_cast<std::uint32_t>(b[off + 2]) << 8) | static_cast<std::uint32_t>(b[off + 3]);
    return true;
}
bool readI32(const std::vector<std::uint8_t>& b, std::size_t off, std::int32_t& v)
{
    std::uint32_t u = 0;
    if (!readU32(b, off, u)) return false;
    v = static_cast<std::int32_t>(u);
    return true;
}

std::string sanitizePostScriptName(const std::string& in)
{
    std::string out;
    for (unsigned char c : in) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('-');
        }
    }
    while (out.size() > 63) out.pop_back();
    if (out.empty()) out = "Font";
    if (out[0] >= '0' && out[0] <= '9') out = "F" + out;
    return out;
}

std::string filenameStem(std::string path)
{
    const std::size_t slash = path.find_last_of("\\/");
    if (slash != std::string::npos) path = path.substr(slash + 1);
    const std::size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) path = path.substr(0, dot);
    return path;
}

std::string exeDirectory()
{
    char buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0) return std::string();
    std::string path(buf, n);
    const std::size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

// PDF string for Info dict: printable ASCII escaped, otherwise UTF-16BE hex.
std::string pdfInfoString(const std::string& utf8)
{
    bool ascii = true;
    for (unsigned char c : utf8) {
        if (c < 32 || c > 126) { ascii = false; break; }
    }
    if (ascii) {
        std::string out = "(";
        for (char c : utf8) {
            if (c == '(' || c == ')' || c == '\\') out.push_back('\\');
            out.push_back(c);
        }
        out.push_back(')');
        return out;
    }
    std::string out = "<FEFF";
    for (std::size_t i = 0; i < utf8.size();) {
        const auto [cp, len] = decodeUtf8Next(utf8, i);
        i += std::max<std::size_t>(len, 1);
        if (cp >= 0x10000) {
            const std::uint32_t v = cp - 0x10000;
            out += hexU32(0xD800 + (v >> 10), 2);
            out += hexU32(0xDC00 + (v & 0x3FF), 2);
        } else {
            out += hexU32(cp, 2);
        }
    }
    out.push_back('>');
    return out;
}

std::string utf16beHexOfUtf8(const std::string& utf8)
{
    std::string out;
    for (std::size_t i = 0; i < utf8.size();) {
        const auto [cp, len] = decodeUtf8Next(utf8, i);
        i += std::max<std::size_t>(len, 1);
        if (cp >= 0x10000) {
            const std::uint32_t v = cp - 0x10000;
            out += hexU32(0xD800 + (v >> 10), 2);
            out += hexU32(0xDC00 + (v & 0x3FF), 2);
        } else {
            out += hexU32(cp, 2);
        }
    }
    return out;
}

// zlib-compressed stream object body (FlateDecode) or raw fallback.
std::string makeStreamObject(const std::string& extraDict, const std::string& raw)
{
    std::string data = raw;
    bool compressed = false;
    if (!raw.empty()) {
        uLongf bound = compressBound(static_cast<uLong>(raw.size()));
        std::string comp(bound, '\0');
        uLongf compLen = bound;
        if (compress2(reinterpret_cast<Bytef*>(comp.data()), &compLen,
                      reinterpret_cast<const Bytef*>(raw.data()),
                      static_cast<uLong>(raw.size()), 6) == Z_OK) {
            comp.resize(compLen);
            data = std::move(comp);
            compressed = true;
        }
    } else {
        // Compress empty content too (valid empty Flate stream).
        uLongf bound = compressBound(0);
        std::string comp(bound, '\0');
        uLongf compLen = bound;
        if (compress2(reinterpret_cast<Bytef*>(comp.data()), &compLen,
                      reinterpret_cast<const Bytef*>(raw.data()), 0, 6) == Z_OK) {
            comp.resize(compLen);
            data = std::move(comp);
            compressed = true;
        }
    }
    std::string dict = "<< ";
    if (!extraDict.empty()) {
        dict += extraDict;
        dict += ' ';
    }
    dict += "/Length " + std::to_string(data.size());
    if (compressed) dict += " /Filter /FlateDecode";
    dict += " >>\nstream\n";
    dict += data;
    dict += "\nendstream";
    return dict;
}

// ---------------------------------------------------------------- fonts

struct FontInfo;

struct GlyphPos {
    std::uint32_t gid = 0;
    double advPt = 0;
    double xOffPt = 0;
    double yOffPt = 0;
    FontInfo* font = nullptr; // font that produced this glyph (fallback-aware)
    std::uint32_t cluster = 0;
    std::uint32_t clusterEnd = 0;
};

struct HbEntry {
    FT_Face face = nullptr;
    hb_font_t* font = nullptr;
    double scaleX = 0;
};

struct FontInfo {
    std::string filePath;
    std::vector<std::uint8_t> bytes; // kept alive for FT faces + embedding
    FT_Face metricsFace = nullptr;   // dedicated face at 1024ppem for widths
    std::unordered_map<std::uint32_t, std::uint32_t> cmap;    // cp -> gid
    std::unordered_map<std::uint32_t, std::uint32_t> reverse; // gid -> cp (first wins)
    std::string baseFont; // PostScript name, sanitised
    int upem = 1000;
    int bbox1000[4] = {0, -200, 1000, 800};
    int ascent1000 = 800;
    int descent1000 = -200;
    int italicAngle = 0;
    int pdfIndex = -1;
    std::set<std::uint32_t> usedGids;
    // Glyphs with no cmap reverse entry (e.g. ligatures): first shaping
    // cluster's text, used for the ToUnicode CMap.
    std::unordered_map<std::uint32_t, std::string> gidExtraUnicode;
    std::map<long long, HbEntry> hbBySizeH; // size*100 -> entry
    std::unordered_map<std::string, std::vector<GlyphPos>> shapeCache;
    std::unordered_map<std::uint32_t, int> widthCache;

    ~FontInfo()
    {
        for (auto& kv : hbBySizeH) {
            if (kv.second.font != nullptr) hb_font_destroy(kv.second.font);
            if (kv.second.face != nullptr) FT_Done_Face(kv.second.face);
        }
        if (metricsFace != nullptr) FT_Done_Face(metricsFace);
    }
    FontInfo(const FontInfo&) = delete;
    FontInfo& operator=(const FontInfo&) = delete;
    FontInfo() = default;
};

// Parse the 'name' table; prefer nameID 6 (PostScript) over 4.
std::string parsePostScriptName(const std::vector<std::uint8_t>& b, std::size_t off, std::size_t len)
{
    std::uint16_t count = 0, stringOffset = 0;
    if (!readU16(b, off, count) || !readU16(b, off + 4, stringOffset)) return std::string();
    const std::size_t limit = std::min(b.size(), off + len);
    std::string best;
    int bestScore = 1 << 30;
    for (std::uint16_t i = 0; i < count; ++i) {
        const std::size_t rec = off + 6 + static_cast<std::size_t>(i) * 12;
        std::uint16_t platform = 0, encoding = 0, language = 0, nameId = 0, recLen = 0, recOff = 0;
        if (!readU16(b, rec, platform) || !readU16(b, rec + 2, encoding) ||
            !readU16(b, rec + 4, language) || !readU16(b, rec + 6, nameId) ||
            !readU16(b, rec + 8, recLen) || !readU16(b, rec + 10, recOff)) {
            break;
        }
        if (nameId != 6 && nameId != 4) continue;
        const std::size_t strPos = off + stringOffset + recOff;
        if (strPos + recLen > limit || strPos + recLen > b.size()) continue;
        int platformRank = 4;
        if (platform == 3 && (encoding == 1 || encoding == 10)) platformRank = 0;
        else if (platform == 0) platformRank = 1;
        else if (platform == 3) platformRank = 2;
        else if (platform == 1) platformRank = 3;
        const int langRank = (language == 0x409) ? 0 : ((language == 0) ? 1 : 2);
        const int score = ((nameId == 6) ? 0 : 100) + platformRank * 10 + langRank;
        if (score >= bestScore) continue;
        std::string decoded;
        if (platform == 3 || platform == 0) {
            for (std::size_t p = strPos; p + 1 < strPos + recLen; p += 2) {
                std::uint32_t cp = (static_cast<std::uint32_t>(b[p]) << 8) | b[p + 1];
                if (cp >= 0xD800 && cp <= 0xDBFF && p + 3 < strPos + recLen) {
                    const std::uint32_t lo = (static_cast<std::uint32_t>(b[p + 2]) << 8) | b[p + 3];
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 2;
                    }
                }
                encodeUtf8(cp, decoded);
            }
        } else if (platform == 1) {
            for (std::size_t p = strPos; p < strPos + recLen; ++p) {
                decoded.push_back(static_cast<char>(b[p]));
            }
        } else {
            continue;
        }
        best = std::move(decoded);
        bestScore = score;
    }
    return sanitizePostScriptName(best);
}

// Parse cmap formats 4 and 12; returns false if no usable subtable.
bool parseCmap(const std::vector<std::uint8_t>& b, std::size_t cmapOff, std::size_t cmapLen,
               std::unordered_map<std::uint32_t, std::uint32_t>& out)
{
    std::uint16_t nTables = 0;
    if (!readU16(b, cmapOff + 2, nTables)) return false;
    int bestRank = 1 << 30;
    std::size_t bestOff = 0;
    std::uint16_t bestFormat = 0;
    for (std::uint16_t i = 0; i < nTables; ++i) {
        const std::size_t rec = cmapOff + 4 + static_cast<std::size_t>(i) * 8;
        std::uint16_t platform = 0, encoding = 0;
        std::uint32_t subOff = 0;
        if (!readU16(b, rec, platform) || !readU16(b, rec + 2, encoding) || !readU32(b, rec + 4, subOff)) {
            break;
        }
        const std::size_t sub = cmapOff + subOff;
        std::uint16_t format = 0;
        if (!readU16(b, sub, format)) continue;
        if (format != 4 && format != 12) continue;
        int platformRank;
        if (platform == 3 && encoding == 10) platformRank = 0;
        else if (platform == 0) platformRank = 1;
        else if (platform == 3 && encoding == 1) platformRank = 2;
        else if (platform == 3) platformRank = 3;
        else platformRank = 4;
        const int rank = platformRank * 10 + ((format == 12) ? 0 : 1);
        if (rank < bestRank) {
            bestRank = rank;
            bestOff = sub;
            bestFormat = format;
        }
    }
    if (bestFormat == 0) return false;
    const std::size_t tableEnd = std::min(b.size(), cmapOff + cmapLen);
    auto inTable = [&](std::size_t off, std::size_t need) { return off + need <= tableEnd; };

    if (bestFormat == 4) {
        std::uint16_t segCountX2 = 0;
        if (!readU16(b, bestOff + 6, segCountX2)) return false;
        const std::size_t segCount = segCountX2 / 2;
        const std::size_t endOff = bestOff + 14;
        const std::size_t startOff = endOff + 2 * segCount + 2;
        const std::size_t deltaOff = startOff + 2 * segCount;
        const std::size_t rangeOffOff = deltaOff + 2 * segCount;
        for (std::size_t i = 0; i < segCount; ++i) {
            std::uint16_t endCode = 0, startCode = 0, rangeOff = 0;
            std::int16_t delta = 0;
            if (!inTable(endOff + 2 * i, 2) || !inTable(startOff + 2 * i, 2) ||
                !inTable(deltaOff + 2 * i, 2) || !inTable(rangeOffOff + 2 * i, 2)) {
                break;
            }
            readU16(b, endOff + 2 * i, endCode);
            readU16(b, startOff + 2 * i, startCode);
            readI16(b, deltaOff + 2 * i, delta);
            readU16(b, rangeOffOff + 2 * i, rangeOff);
            if (startCode == 0xFFFF && endCode == 0xFFFF) continue;
            for (std::uint32_t cp = startCode; cp <= endCode; ++cp) {
                if (cp == 0xFFFF) continue;
                std::uint32_t gid = 0;
                if (rangeOff == 0) {
                    gid = (cp + static_cast<std::uint32_t>(delta)) & 0xFFFFu;
                } else {
                    const std::size_t glyphAddr = rangeOffOff + 2 * i + rangeOff + 2 * (cp - startCode);
                    std::uint16_t g = 0;
                    if (!inTable(glyphAddr, 2) || !readU16(b, glyphAddr, g)) continue;
                    if (g != 0) gid = (g + static_cast<std::uint32_t>(delta)) & 0xFFFFu;
                }
                if (gid != 0) out[cp] = gid;
            }
        }
    } else { // format 12
        std::uint32_t nGroups = 0;
        if (!readU32(b, bestOff + 12, nGroups)) return false;
        for (std::uint32_t i = 0; i < nGroups; ++i) {
            const std::size_t grp = bestOff + 16 + static_cast<std::size_t>(i) * 12;
            std::uint32_t start = 0, end = 0, startGlyph = 0;
            if (!inTable(grp, 12) || !readU32(b, grp, start) || !readU32(b, grp + 4, end) ||
                !readU32(b, grp + 8, startGlyph)) {
                break;
            }
            if (end < start || end > 0x110000) continue;
            for (std::uint32_t cp = start; cp <= end; ++cp) {
                const std::uint32_t gid = startGlyph + (cp - start);
                if (gid != 0 && gid < 65536) out[cp] = gid;
            }
        }
    }
    return !out.empty();
}

enum class FontCategory { Mono, Serif, Calibri, Cambria, ArialSans, Verdana };

// Variant lists indexed [0]=regular [1]=bold [2]=italic [3]=bold+italic.
std::array<std::vector<std::string>, 4> fontCandidates(FontCategory cat)
{
    switch (cat) {
        case FontCategory::Mono:
            return std::array<std::vector<std::string>, 4>{
                {{"consola.ttf", "cour.ttf"},
                 {"consolab.ttf", "courbd.ttf"},
                 {"consolai.ttf", "couri.ttf"},
                 {"consolaz.ttf", "consolabi.ttf", "courbi.ttf"}}};
        case FontCategory::Serif:
            return std::array<std::vector<std::string>, 4>{
                {{"times.ttf", "georgia.ttf"},
                 {"timesbd.ttf", "georgiab.ttf"},
                 {"timesi.ttf", "georgiai.ttf"},
                 {"timesbi.ttf", "georgiaz.ttf"}}};
        case FontCategory::Calibri:
            return std::array<std::vector<std::string>, 4>{
                {{"calibri.ttf"}, {"calibrib.ttf"}, {"calibrii.ttf"}, {"calibriz.ttf"}}};
        case FontCategory::Cambria:
            // cambria.ttc is deliberately skipped (TTC not supported);
            // the regular face falls back to Times, bold/italic faces
            // exist as standalone TTFs on Windows.
            return std::array<std::vector<std::string>, 4>{
                {{"times.ttf"},
                 {"cambriab.ttf", "timesbd.ttf"},
                 {"cambriai.ttf", "timesi.ttf"},
                 {"cambriaz.ttf", "timesbi.ttf"}}};
        case FontCategory::Verdana:
            // Verdana is much wider than Arial; without its own
            // category it fell through to ArialSans (trace-verified:
            // Verdana runs resolved to cached arial.ttf despite
            // verdana.ttf being installed).
            return std::array<std::vector<std::string>, 4>{
                {{"verdana.ttf"}, {"verdanab.ttf"}, {"verdanai.ttf"}, {"verdanaz.ttf"}}};
        case FontCategory::ArialSans:
        default:
            return std::array<std::vector<std::string>, 4>{
                {{"arial.ttf", "segoeui.ttf"},
                 {"arialbd.ttf", "segoeuib.ttf"},
                 {"ariali.ttf", "segoeuii.ttf"},
                 {"arialbi.ttf", "segoeuiz.ttf"}}};
    }
}

FontCategory categoryForFamily(const std::string& family)
{
    const std::string fam = lowerAscii(family);
    if (containsLower(fam, "mono") || containsLower(fam, "consol") || containsLower(fam, "courier")) {
        return FontCategory::Mono;
    }
    if (containsLower(fam, "verdana")) return FontCategory::Verdana;
    if (containsLower(fam, "calibri")) return FontCategory::Calibri;
    if (containsLower(fam, "cambria")) return FontCategory::Cambria;
    if (containsLower(fam, "times") || containsLower(fam, "georgia") || containsLower(fam, "serif") ||
        containsLower(fam, "garamond")) {
        return FontCategory::Serif;
    }
    return FontCategory::ArialSans; // arial/helvet/segoe/sans/""/unknown
}

// --- TTC single-face extraction -------------------------------------------
// Primary font resolution deliberately skips .ttc files (see the Cambria
// rule in fontCandidates), but the per-codepoint fallback needs CJK fonts
// that Windows ships only as TTCs (e.g. msyh.ttc). Extracting one face into
// a standalone TTF (copied tables, recomputed checksums) gives a normal
// FontFile2-embeddable font program.

std::uint32_t ttcFaceCount(const std::vector<std::uint8_t>& b)
{
    if (b.size() < 12 || std::string(reinterpret_cast<const char*>(b.data()), 4) != "ttcf") return 0;
    std::uint32_t n = 0;
    if (!readU32(b, 8, n) || n == 0 || n > 64) return 0;
    return n;
}

bool extractTtcFace(const std::vector<std::uint8_t>& ttc, std::uint32_t faceIdx,
                    std::vector<std::uint8_t>& out)
{
    out.clear();
    const std::uint32_t faces = ttcFaceCount(ttc);
    if (faceIdx >= faces) return false;
    const std::size_t offsetsAt = 12 + static_cast<std::size_t>(faceIdx) * 4;
    std::uint32_t faceOff = 0;
    std::uint32_t version = 0;
    std::uint16_t numTables = 0;
    if (!readU32(ttc, offsetsAt, faceOff) || !readU32(ttc, faceOff, version) ||
        !readU16(ttc, faceOff + 4, numTables) || numTables == 0) {
        return false;
    }
    struct TableRec {
        std::array<std::uint8_t, 4> tag{};
        std::uint32_t offset = 0;
        std::uint32_t length = 0;
        std::uint32_t newOffset = 0;
        std::uint32_t checksum = 0;
    };
    std::vector<TableRec> records;
    for (std::uint16_t i = 0; i < numTables; ++i) {
        const std::size_t rec = faceOff + 12 + static_cast<std::size_t>(i) * 16;
        if (rec + 16 > ttc.size()) return false;
        TableRec r;
        std::memcpy(r.tag.data(), ttc.data() + rec, 4);
        if (!readU32(ttc, rec + 8, r.offset) || !readU32(ttc, rec + 12, r.length)) return false;
        if (static_cast<std::size_t>(r.offset) + r.length > ttc.size()) return false;
        records.push_back(r);
    }
    auto pushU16 = [&](std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v >> 8));
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    };
    auto pushU32 = [&](std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v >> 24));
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    };
    auto writeU32 = [&](std::size_t at, std::uint32_t v) {
        out[at] = static_cast<std::uint8_t>(v >> 24);
        out[at + 1] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
        out[at + 2] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        out[at + 3] = static_cast<std::uint8_t>(v & 0xFF);
    };
    // Header + directory placeholders, then table data (4-byte aligned).
    for (int i = 0; i < 12; ++i) out.push_back(0);
    for (std::size_t i = 0; i < records.size(); ++i) {
        for (int k = 0; k < 16; ++k) out.push_back(0);
    }
    std::size_t headNewOffset = 0;
    bool haveHead = false;
    for (TableRec& r : records) {
        while (out.size() % 4 != 0) out.push_back(0);
        r.newOffset = static_cast<std::uint32_t>(out.size());
        const bool isHead = (r.tag[0] == 'h' && r.tag[1] == 'e' && r.tag[2] == 'a' && r.tag[3] == 'd');
        if (isHead) {
            haveHead = true;
            headNewOffset = r.newOffset;
        }
        for (std::uint32_t k = 0; k < r.length; ++k) {
            std::uint8_t byte = ttc[r.offset + k];
            if (isHead && k >= 8 && k < 12) byte = 0; // zero checksumAdjustment for now
            out.push_back(byte);
        }
    }
    auto tableChecksum = [&](const TableRec& r) {
        std::uint32_t sum = 0;
        const std::size_t padded = (static_cast<std::size_t>(r.length) + 3) / 4 * 4;
        for (std::size_t p = 0; p < padded; p += 4) {
            std::uint32_t word = 0;
            for (int b = 0; b < 4; ++b) {
                const std::size_t at = static_cast<std::size_t>(r.newOffset) + p + static_cast<std::size_t>(b);
                word = (word << 8) | (at < out.size() ? out[at] : 0);
            }
            sum += word;
        }
        return sum;
    };
    // Header fields: searchRange/entrySelector/rangeShift for the directory.
    int entrySelector = 0;
    while ((1 << (entrySelector + 1)) <= numTables) ++entrySelector;
    const std::uint16_t searchRange = static_cast<std::uint16_t>((1 << entrySelector) * 16);
    const std::uint16_t rangeShift =
        static_cast<std::uint16_t>(numTables * 16 - searchRange);
    writeU32(0, version);
    out[4] = static_cast<std::uint8_t>(numTables >> 8);
    out[5] = static_cast<std::uint8_t>(numTables & 0xFF);
    out[6] = static_cast<std::uint8_t>(searchRange >> 8);
    out[7] = static_cast<std::uint8_t>(searchRange & 0xFF);
    out[8] = static_cast<std::uint8_t>(entrySelector);
    out[9] = 0;
    out[10] = static_cast<std::uint8_t>(rangeShift >> 8);
    out[11] = static_cast<std::uint8_t>(rangeShift & 0xFF);
    (void)pushU16;
    (void)pushU32;
    for (std::size_t i = 0; i < records.size(); ++i) {
        TableRec& r = records[i];
        r.checksum = tableChecksum(r);
        const std::size_t dirAt = 12 + i * 16;
        std::memcpy(out.data() + dirAt, r.tag.data(), 4);
        writeU32(dirAt + 4, r.checksum);
        writeU32(dirAt + 8, r.newOffset);
        writeU32(dirAt + 12, r.length);
    }
    if (haveHead) {
        std::uint32_t total = 0;
        const std::size_t padded = (out.size() + 3) / 4 * 4;
        for (std::size_t p = 0; p < padded; p += 4) {
            std::uint32_t word = 0;
            for (int b = 0; b < 4; ++b) {
                const std::size_t at = p + static_cast<std::size_t>(b);
                word = (word << 8) | (at < out.size() ? out[at] : 0);
            }
            total += word;
        }
        writeU32(headNewOffset + 8, 0xB1B0AFBAu - total);
    }
    return !out.empty();
}

class FontResolver {
public:
    FT_Library library = nullptr;
    std::string error;
    std::vector<std::unique_ptr<FontInfo>> fonts; // pdfIndex order

    FontResolver()
    {
        if (FT_Init_FreeType(&library) != 0) {
            library = nullptr;
            error = "FreeType initialization failed";
            return;
        }
        const std::string exe = exeDirectory();
        if (!exe.empty()) searchDirs.push_back(exe + "\\assets\\fonts");
        searchDirs.push_back(R"(C:\Windows\Fonts)");
    }
    ~FontResolver()
    {
        fonts.clear();
        // Pooled fallback faces belong to `library` too and must be
        // destroyed before it: member destruction runs after this
        // body, so without this clear their FT_Done_Face calls hit a
        // freed library (crash when a codepoint is covered by no
        // fallback candidate and fonts remain pooled).
        fallbackPool_.clear();
        if (library != nullptr) FT_Done_Library(library);
    }
    FontResolver(const FontResolver&) = delete;
    FontResolver& operator=(const FontResolver&) = delete;

    FontInfo* resolve(const std::string& family, bool bold, bool italic)
    {
        const std::string key = lowerAscii(family) + "|" + (bold ? "b" : "") + (italic ? "i" : "");
        const auto cached = byKey.find(key);
        if (cached != byKey.end()) return cached->second;

        const FontCategory cat = categoryForFamily(family);
        const auto lists = fontCandidates(cat);
        const int variant = (bold ? 1 : 0) + (italic ? 2 : 0);
        const auto arialLists = fontCandidates(FontCategory::ArialSans);

        std::vector<std::string> candidates;
        std::unordered_set<std::string> seen;
        auto addList = [&](const std::vector<std::string>& names) {
            for (const std::string& dir : searchDirs) {
                for (const std::string& name : names) {
                    std::string path = dir + "\\" + name;
                    if (seen.insert(lowerAscii(path)).second) candidates.push_back(std::move(path));
                }
            }
        };
        addList(lists[static_cast<std::size_t>(variant)]);
        addList(lists[0]);        // same family, regular
        addList(arialLists[0]);   // Arial regular
        addList({"LiberationSans-Regular.ttf", "LiberationSerif-Regular.ttf", "DejaVuSans.ttf",
                 "DejaVuSerif.ttf", "NotoSans-Regular.ttf"});

        for (const std::string& path : candidates) {
            const std::string low = lowerAscii(path);
            if (low.size() >= 4 && low.compare(low.size() - 4, 4, ".ttc") == 0) continue; // TTC skipped
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec)) continue;
            if (failedPaths.count(path) != 0) continue;
            const auto existing = byPath.find(path);
            if (existing != byPath.end()) {
                byKey[key] = existing->second; // same file already loaded/embedded
                return existing->second;
            }
            std::unique_ptr<FontInfo> font = loadFont(path);
            if (font == nullptr) {
                failedPaths.insert(path);
                continue;
            }
            font->pdfIndex = static_cast<int>(fonts.size());
            FontInfo* raw = font.get();
            fonts.push_back(std::move(font));
            byPath[path] = raw;
            byKey[key] = raw;
            return raw;
        }
        error = "No usable font found for family: " + (family.empty() ? std::string("(default)") : family);
        return nullptr;
    }

    // HarfBuzz shaping at a given point size with a single font (see scale
    // note at file top). Public shapeText() adds codepoint fallback.
    std::vector<GlyphPos> shapeWithSingleFont(FontInfo* font, double sizePt, const std::string& utf8)
    {
        std::vector<GlyphPos> result;
        if (font == nullptr || utf8.empty() || library == nullptr) return result;
        const long long sizeH = std::llround(sizePt * 100.0);

        HbEntry* entry = hbEntryFor(font, sizePt, sizeH);
        if (entry == nullptr || entry->font == nullptr) {
            return result;
        }
        hb_buffer_t* buffer = hb_buffer_create();
        if (buffer == nullptr) return result;
        hb_buffer_add_utf8(buffer, utf8.data(), static_cast<int>(utf8.size()), 0, -1);
        hb_buffer_guess_segment_properties(buffer);
        hb_shape(entry->font, buffer, nullptr, 0);
        unsigned int count = 0;
        const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buffer, &count);
        const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buffer, &count);
        const double divisor = (entry->scaleX > 0) ? entry->scaleX : static_cast<double>(font->upem);
        const double factor = sizePt / divisor;
        result.reserve(count);
        for (unsigned int i = 0; i < count; ++i) {
            GlyphPos g;
            g.gid = infos[i].codepoint;
            g.advPt = positions[i].x_advance * factor;
            g.xOffPt = positions[i].x_offset * factor;
            g.yOffPt = positions[i].y_offset * factor;
            g.font = font;
            g.cluster = infos[i].cluster;
            {
                unsigned int clusterEnd = static_cast<unsigned int>(utf8.size());
                for (unsigned int j = i + 1; j < count; ++j) {
                    if (infos[j].cluster > infos[i].cluster) {
                        clusterEnd = infos[j].cluster;
                        break;
                    }
                }
                g.clusterEnd = clusterEnd;
            }
            result.push_back(g);
            font->usedGids.insert(g.gid);
            // Record a unicode mapping for glyphs the cmap cannot reverse
            // (ligatures etc.) from the shaping cluster's source text.
            if (g.gid != 0 && font->reverse.find(g.gid) == font->reverse.end() &&
                font->gidExtraUnicode.find(g.gid) == font->gidExtraUnicode.end()) {
                const unsigned int cluster = infos[i].cluster;
                if (cluster < utf8.size()) {
                    unsigned int clusterEnd = static_cast<unsigned int>(utf8.size());
                    for (unsigned int j = i + 1; j < count; ++j) {
                        if (infos[j].cluster > cluster) {
                            clusterEnd = infos[j].cluster;
                            break;
                        }
                    }
                    if (clusterEnd > cluster && clusterEnd <= utf8.size()) {
                        font->gidExtraUnicode[g.gid] = utf8.substr(cluster, clusterEnd - cluster);
                    }
                }
            }
        }
        hb_buffer_destroy(buffer);
        return result;
    }

    // Shaping with per-codepoint fallback: clusters that shape to .notdef
    // (gid 0) in the primary font (e.g. CJK in Arial, emoji) are re-shaped
    // codepoint-by-codepoint with a covering fallback font when one is
    // available on the system. Results are cached on the primary font.
    std::vector<GlyphPos> shapeText(FontInfo* font, double sizePt, const std::string& utf8)
    {
        if (font == nullptr || utf8.empty()) return {};
        const long long sizeH = std::llround(sizePt * 100.0);
        std::string cacheKey = std::to_string(sizeH) + '\x1f' + utf8;
        const auto cached = font->shapeCache.find(cacheKey);
        if (cached != font->shapeCache.end()) return cached->second;

        std::vector<GlyphPos> shaped = shapeWithSingleFont(font, sizePt, utf8);
        bool anyMissing = false;
        for (const GlyphPos& g : shaped) {
            if (g.gid == 0) { anyMissing = true; break; }
        }
        if (anyMissing) {
            std::vector<GlyphPos> resolved;
            for (const GlyphPos& g : shaped) {
                if (g.gid != 0) {
                    resolved.push_back(g);
                    continue;
                }
                std::string clusterText;
                if (g.cluster < utf8.size() && g.clusterEnd > g.cluster &&
                    g.clusterEnd <= utf8.size()) {
                    clusterText = utf8.substr(g.cluster, g.clusterEnd - g.cluster);
                }
                if (clusterText.empty()) {
                    resolved.push_back(g);
                    continue;
                }
                std::vector<GlyphPos> replacements;
                bool allOk = true;
                for (std::size_t pos = 0; pos < clusterText.size();) {
                    const auto [cp, len] = decodeUtf8Next(clusterText, pos);
                    const std::size_t byteLen = std::max<std::size_t>(len, 1);
                    const std::string cpStr = clusterText.substr(pos, byteLen);
                    FontInfo* fb = fallbackFontFor(cp);
                    if (fb == nullptr || fb == font) { allOk = false; break; }
                    std::vector<GlyphPos> sub = shapeWithSingleFont(fb, sizePt, cpStr);
                    if (sub.empty() || sub.front().gid == 0) { allOk = false; break; }
                    for (GlyphPos& sg : sub) {
                        sg.cluster = g.cluster;
                        sg.clusterEnd = g.clusterEnd;
                        replacements.push_back(std::move(sg));
                    }
                    pos += byteLen;
                }
                if (allOk && !replacements.empty()) {
                    for (GlyphPos& sg : replacements) resolved.push_back(std::move(sg));
                } else {
                    resolved.push_back(g); // stays .notdef (documented limitation)
                }
            }
            shaped = std::move(resolved);
        }
        font->shapeCache.emplace(std::move(cacheKey), shaped);
        return shaped;
    }

    double textWidthPt(FontInfo* font, double sizePt, const std::string& utf8)
    {
        double w = 0;
        for (const GlyphPos& g : shapeText(font, sizePt, utf8)) w += g.advPt;
        return w;
    }

    double spaceWidthPt(FontInfo* font, double sizePt)
    {
        const double w = textWidthPt(font, sizePt, " ");
        return w > 0 ? w : sizePt * 0.3;
    }

    // Glyph advance in thousandths of an em (for the PDF /W array).
    int width1000(FontInfo* font, std::uint32_t gid)
    {
        if (font == nullptr || font->metricsFace == nullptr) return gid == 0 ? 1000 : 500;
        const auto it = font->widthCache.find(gid);
        if (it != font->widthCache.end()) return it->second;
        int width = gid == 0 ? 1000 : 500;
        if (FT_Load_Glyph(font->metricsFace, gid, FT_LOAD_NO_HINTING) == 0) {
            const double advPx = static_cast<double>(font->metricsFace->glyph->advance.x) / 64.0;
            width = static_cast<int>(std::llround(advPx / 1024.0 * 1000.0));
            if (width < 0) width = 0;
        }
        font->widthCache[gid] = width;
        return width;
    }

private:
    std::vector<std::string> searchDirs;
    std::unordered_map<std::string, FontInfo*> byKey;
    std::unordered_map<std::string, FontInfo*> byPath;
    std::unordered_set<std::string> failedPaths;
    // Per-codepoint fallback fonts (only promoted into `fonts` -- and thus
    // embedded -- once they actually cover a needed codepoint).
    std::vector<FontInfo*> fallbackLoaded_;
    std::vector<std::unique_ptr<FontInfo>> fallbackPool_;
    std::unordered_map<std::uint32_t, FontInfo*> fallbackByCp_;
    std::unordered_set<std::string> fallbackTriedPaths_;

    static bool fontCovers(FontInfo* font, std::uint32_t cp)
    {
        if (font == nullptr) return false;
        const auto it = font->cmap.find(cp);
        return it != font->cmap.end() && it->second != 0;
    }

    FontInfo* promoteFallback(std::unique_ptr<FontInfo> font)
    {
        font->pdfIndex = static_cast<int>(fonts.size());
        FontInfo* raw = font.get();
        fonts.push_back(std::move(font));
        fallbackLoaded_.push_back(raw);
        byPath[raw->filePath] = raw;
        return raw;
    }

    FontInfo* promotePooled(FontInfo* raw)
    {
        for (std::size_t i = 0; i < fallbackPool_.size(); ++i) {
            if (fallbackPool_[i].get() == raw) {
                std::unique_ptr<FontInfo> held = std::move(fallbackPool_[i]);
                fallbackPool_.erase(fallbackPool_.begin() + static_cast<long>(i));
                return promoteFallback(std::move(held));
            }
        }
        return raw;
    }

    std::vector<std::string> fallbackCandidatePaths()
    {
        static const std::vector<std::string> names = {
            "msyh.ttc", "Deng.ttf", "deng.ttf", "simhei.ttf", "simsun.ttc", "SimsunExtG.ttf",
            "simsunb.ttf", "malgun.ttf", "msjh.ttc", "msgothic.ttc", "YuGothR.ttc",
            "NotoSansCJK.ttc", "NotoSansSC-Regular.ttf"};
        std::vector<std::string> out;
        std::unordered_set<std::string> seen;
        for (const std::string& dir : searchDirs) {
            for (const std::string& name : names) {
                std::string path = dir + "\\" + name;
                if (seen.insert(lowerAscii(path)).second) out.push_back(std::move(path));
            }
        }
        return out;
    }

    FontInfo* fallbackFontFor(std::uint32_t cp)
    {
        const auto cached = fallbackByCp_.find(cp);
        if (cached != fallbackByCp_.end()) return cached->second;
        for (FontInfo* font : fallbackLoaded_) {
            if (fontCovers(font, cp)) {
                fallbackByCp_[cp] = font;
                return font;
            }
        }
        for (const auto& pooled : fallbackPool_) {
            if (fontCovers(pooled.get(), cp)) {
                FontInfo* promoted = promotePooled(pooled.get());
                fallbackByCp_[cp] = promoted;
                return promoted;
            }
        }
        for (const std::string& path : fallbackCandidatePaths()) {
            if (fallbackTriedPaths_.count(path) != 0) continue;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec)) continue;
            fallbackTriedPaths_.insert(path);
            const std::string low = lowerAscii(path);
            const bool isTtc = low.size() >= 4 && low.compare(low.size() - 4, 4, ".ttc") == 0;
            if (isTtc) {
                std::vector<std::uint8_t> ttcBytes;
                if (!readFileBytes(path, ttcBytes)) continue;
                const std::uint32_t faces = ttcFaceCount(ttcBytes);
                for (std::uint32_t faceIdx = 0; faceIdx < faces; ++faceIdx) {
                    std::vector<std::uint8_t> extracted;
                    if (!extractTtcFace(ttcBytes, faceIdx, extracted)) continue;
                    std::unique_ptr<FontInfo> temp =
                        loadFontFromBytes(path + "#" + std::to_string(faceIdx), std::move(extracted));
                    if (temp == nullptr) continue;
                    if (fontCovers(temp.get(), cp)) {
                        FontInfo* promoted = promoteFallback(std::move(temp));
                        fallbackByCp_[cp] = promoted;
                        return promoted;
                    }
                    fallbackPool_.push_back(std::move(temp));
                }
            } else {
                std::unique_ptr<FontInfo> temp = loadFont(path);
                if (temp == nullptr) continue;
                if (fontCovers(temp.get(), cp)) {
                    FontInfo* promoted = promoteFallback(std::move(temp));
                    fallbackByCp_[cp] = promoted;
                    return promoted;
                }
                fallbackPool_.push_back(std::move(temp));
            }
        }
        fallbackByCp_[cp] = nullptr;
        return nullptr;
    }

    HbEntry* hbEntryFor(FontInfo* font, double sizePt, long long sizeH)
    {
        const auto it = font->hbBySizeH.find(sizeH);
        if (it != font->hbBySizeH.end()) return &it->second;
        FT_Face face = nullptr;
        if (FT_New_Memory_Face(library, font->bytes.data(),
                               static_cast<FT_Long>(font->bytes.size()), 0, &face) != 0 ||
            face == nullptr) {
            return nullptr;
        }
        const FT_F26Dot6 sz = static_cast<FT_F26Dot6>(std::llround(sizePt * 64.0));
        FT_Set_Char_Size(face, sz, sz, 72, 72);
        hb_font_t* hb = hb_ft_font_create_referenced(face);
        if (hb == nullptr) {
            FT_Done_Face(face);
            return nullptr;
        }
        int sx = 0, sy = 0;
        hb_font_get_scale(hb, &sx, &sy);
        HbEntry entry;
        entry.face = face;
        entry.font = hb;
        entry.scaleX = sx;
        const auto inserted = font->hbBySizeH.emplace(sizeH, entry);
        return &inserted.first->second;
    }

    std::unique_ptr<FontInfo> loadFont(const std::string& path)
    {
        std::vector<std::uint8_t> bytes;
        if (!readFileBytes(path, bytes)) return nullptr;
        return loadFontFromBytes(path, std::move(bytes));
    }

    std::unique_ptr<FontInfo> loadFontFromBytes(const std::string& path,
                                                  std::vector<std::uint8_t> bytesIn)
    {
        std::vector<std::uint8_t> bytes = std::move(bytesIn);
        if (bytes.size() < 12) return nullptr;
        const std::string magic(reinterpret_cast<const char*>(bytes.data()), 4);
        if (magic == "ttcf") return nullptr; // TTC container: extract a face first
        if (magic == "OTTO") return nullptr; // CFF outlines: not CIDFontType2
        if (!(bytes[0] == 0x00 && bytes[1] == 0x01 && bytes[2] == 0x00 && bytes[3] == 0x00) &&
            magic != "true" && magic != "typ1") {
            return nullptr;
        }
        std::uint16_t numTables = 0;
        if (!readU16(bytes, 4, numTables)) return nullptr;
        std::unordered_map<std::string, std::pair<std::uint32_t, std::uint32_t>> tables;
        for (std::uint16_t i = 0; i < numTables; ++i) {
            const std::size_t rec = 12 + static_cast<std::size_t>(i) * 16;
            if (rec + 16 > bytes.size()) break;
            std::string tag(reinterpret_cast<const char*>(bytes.data() + rec), 4);
            std::uint32_t off = 0, len = 0;
            if (!readU32(bytes, rec + 8, off) || !readU32(bytes, rec + 12, len)) break;
            tables[tag] = {off, len};
        }
        const auto cmapIt = tables.find("cmap");
        if (cmapIt == tables.end()) return nullptr;

        auto font = std::make_unique<FontInfo>();
        font->filePath = path;
        font->bytes = std::move(bytes);
        const std::vector<std::uint8_t>& b = font->bytes;

        if (!parseCmap(b, cmapIt->second.first, cmapIt->second.second, font->cmap)) return nullptr;
        {
            std::map<std::uint32_t, std::uint32_t> sorted(font->cmap.begin(), font->cmap.end());
            for (const auto& kv : sorted) font->reverse.emplace(kv.second, kv.first);
        }
        auto tableOf = [&](const char* tag) -> const std::pair<std::uint32_t, std::uint32_t>* {
            const auto it = tables.find(tag);
            return it == tables.end() ? nullptr : &it->second;
        };
        int upem = 1000;
        if (const auto* head = tableOf("head")) {
            std::uint16_t v = 0;
            std::int16_t s = 0;
            if (readU16(b, head->first + 18, v) && v > 0) upem = v;
            const std::size_t o = head->first;
            if (readI16(b, o + 36, s)) font->bbox1000[0] = s;
            if (readI16(b, o + 38, s)) font->bbox1000[1] = s;
            if (readI16(b, o + 40, s)) font->bbox1000[2] = s;
            if (readI16(b, o + 42, s)) font->bbox1000[3] = s;
        }
        font->upem = upem;
        auto scale1000 = [&](int designValue) {
            return static_cast<int>(std::llround(static_cast<double>(designValue) * 1000.0 / upem));
        };
        for (int& v : font->bbox1000) v = scale1000(v);
        if (const auto* hhea = tableOf("hhea")) {
            std::int16_t s = 0;
            if (readI16(b, hhea->first + 4, s)) font->ascent1000 = scale1000(s);
            if (readI16(b, hhea->first + 6, s)) font->descent1000 = scale1000(s);
        }
        if (const auto* post = tableOf("post")) {
            std::int32_t angleFixed = 0;
            if (readI32(b, post->first + 4, angleFixed)) {
                font->italicAngle =
                    static_cast<int>(std::llround(static_cast<double>(angleFixed) / 65536.0));
            }
        }
        std::string psName;
        if (const auto* name = tableOf("name")) {
            psName = parsePostScriptName(b, name->first, name->second);
        }
        font->baseFont = psName.empty() ? sanitizePostScriptName(filenameStem(path)) : psName;

        FT_Face face = nullptr;
        if (FT_New_Memory_Face(library, font->bytes.data(),
                               static_cast<FT_Long>(font->bytes.size()), 0, &face) != 0 ||
            face == nullptr) {
            return nullptr;
        }
        if (FT_Set_Pixel_Sizes(face, 0, 1024) != 0) {
            FT_Done_Face(face);
            return nullptr;
        }
        font->metricsFace = face;
        return font;
    }
};

// ---------------------------------------------------------------- layout

struct StyleEff {
    FontInfo* font = nullptr;
    double sizePt = 11.0;
    Color color{0, 0, 0, 255};
    bool underline = false;
    bool strikethrough = false;
};

bool sameStyle(const StyleEff& a, const StyleEff& b)
{
    return a.font == b.font && std::llround(a.sizePt * 100) == std::llround(b.sizePt * 100) &&
           a.color == b.color && a.underline == b.underline && a.strikethrough == b.strikethrough;
}

struct Segment {
    StyleEff style;
    std::string text;
    std::vector<GlyphPos> glyphs;
    double widthPt = 0;
};

struct LayoutLine {
    std::vector<Segment> segs;
    double widthPt = 0;
    double maxSizePt = 11.0;
    Alignment alignment = Alignment::Left;
    double lineSpacing = 0; // 0 = renderer default (1.2x)
};

struct Piece {
    std::string text;
    StyleEff style;
};

struct WrapUnit {
    std::vector<Piece> pieces;
    bool spaceBefore = false;
    bool canBreakBefore = false; // hard-split CJK/long-word chunks
    double widthPt = 0;
};

struct Token {
    bool isBreak = false;
    WrapUnit unit;
};

struct PageGeom {
    double pageW = 595.28;
    double pageH = 841.89;
    double mT = 56.7;
    double mR = 56.7;
    double mB = 56.7;
    double mL = 56.7;
    double contentX() const { return mL; }
    double contentW() const { return pageW - mL - mR; }
    double contentH() const { return pageH - mT - mB; }
    double topY() const { return pageH - mT; }
};

double mmToPt(double mm) { return mm * 72.0 / 25.4; }

// See the page resolution rule at the top of this file.
PageGeom resolvePageGeom(const Section& section, const ConversionOptions& opts)
{
    const PageOptions& po = opts.pdf.page;
    const bool nonDefault = po.choice != PageChoice::A4 || po.landscape ||
                            po.customWidthMm != 210.0 || po.customHeightMm != 297.0 ||
                            po.margins.top != 15.0 || po.margins.right != 15.0 ||
                            po.margins.bottom != 15.0 || po.margins.left != 15.0;
    // Phase B1 D2b: all-zero section margins mean "unset" (the PDF
    // parser derives real margins for text sections and leaves 0
    // only for image-only/scanned sections) -- fall back to the
    // options margins below, except when the section starts with a
    // full-bleed image block (>=90% of the page in both dimensions,
    // e.g. a scanned page render, possibly followed by OCR text
    // that must flow onto following pages) where zero margins are
    // intentional.
    const bool allZeroMargins = section.page.marginTopPt == 0 &&
                                section.page.marginRightPt == 0 &&
                                section.page.marginBottomPt == 0 &&
                                section.page.marginLeftPt == 0;
    bool fullBleedImage = false;
    if (allZeroMargins && !section.blocks.empty()) {
        if (const ImageBlock* image = std::get_if<ImageBlock>(&section.blocks.front())) {
            fullBleedImage = image->widthPt >= 0.9 * section.page.widthPt &&
                             image->heightPt >= 0.9 * section.page.heightPt;
        }
    }
    if (!nonDefault && section.page.widthPt > 0 && section.page.heightPt > 0 &&
        !(allZeroMargins && !fullBleedImage)) {
        PageGeom g;
        g.pageW = section.page.widthPt;
        g.pageH = section.page.heightPt;
        g.mT = section.page.marginTopPt;
        g.mR = section.page.marginRightPt;
        g.mB = section.page.marginBottomPt;
        g.mL = section.page.marginLeftPt;
        return g;
    }
    double wMm = 210.0, hMm = 297.0;
    switch (po.choice) {
        case PageChoice::Letter: wMm = 215.9; hMm = 279.4; break;
        case PageChoice::A3: wMm = 297.0; hMm = 420.0; break;
        case PageChoice::Custom: wMm = po.customWidthMm; hMm = po.customHeightMm; break;
        case PageChoice::A4: default: break;
    }
    if (po.landscape) std::swap(wMm, hMm);
    PageGeom g;
    g.pageW = mmToPt(wMm);
    g.pageH = mmToPt(hMm);
    g.mT = mmToPt(po.margins.top);
    g.mR = mmToPt(po.margins.right);
    g.mB = mmToPt(po.margins.bottom);
    g.mL = mmToPt(po.margins.left);
    return g;
}

double headingFactor(int level)
{
    static const double factors[7] = {1.0, 2.0, 1.6, 1.4, 1.25, 1.15, 1.05};
    if (level < 1 || level > 6) return 1.0;
    return factors[level];
}

struct PageBuilder {
    PageGeom geom;
    std::string ops;
    bool hasBody = false;
};

struct ImageEntry {
    std::string jpeg;
    int wPx = 0;
    int hPx = 0;
    int components = 3;
};

// Where an image was actually drawn, in PDF content-stream coordinates
// (origin bottom-left, y growing up): x = left edge, topY = top edge.
struct ImageDrawnRect {
    double x = 0;
    double topY = 0;
    double w = 0;
    double h = 0;
};

bool parseJpegSof(const std::string& data, int& wPx, int& hPx, int& components)
{
    if (data.size() < 4 || static_cast<unsigned char>(data[0]) != 0xFF ||
        static_cast<unsigned char>(data[1]) != 0xD8) {
        return false;
    }
    std::size_t pos = 2;
    while (pos + 3 < data.size()) {
        if (static_cast<unsigned char>(data[pos]) != 0xFF) { ++pos; continue; }
        const unsigned char marker = static_cast<unsigned char>(data[pos + 1]);
        if (marker == 0xD9) break;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) { pos += 2; continue; }
        const std::size_t lenPos = pos + 2;
        const int segLen = (static_cast<int>(static_cast<unsigned char>(data[lenPos])) << 8) |
                           static_cast<unsigned char>(data[lenPos + 1]);
        if (segLen < 2) break;
        const bool isSof = (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 &&
                            marker != 0xCC);
        if (isSof) {
            if (lenPos + 6 >= data.size()) break;
            hPx = (static_cast<int>(static_cast<unsigned char>(data[lenPos + 3])) << 8) |
                  static_cast<unsigned char>(data[lenPos + 4]);
            wPx = (static_cast<int>(static_cast<unsigned char>(data[lenPos + 5])) << 8) |
                  static_cast<unsigned char>(data[lenPos + 6]);
            components = (lenPos + 7 < data.size())
                             ? static_cast<unsigned char>(data[lenPos + 7])
                             : 3;
            return wPx > 0 && hPx > 0;
        }
        pos += 2 + static_cast<std::size_t>(segLen);
    }
    return false;
}

class LayoutEngine {
public:
    LayoutEngine(const Document& doc, const ConversionOptions& opts, const ConversionContext& ctx,
                 FontResolver& resolver, const std::string& outputPath)
        : doc_(doc), opts_(opts), ctx_(ctx), resolver_(resolver), outputPath_(outputPath)
    {
        for (const Section& s : doc_.sections) totalBlocks_ += static_cast<int>(s.blocks.size());
    }

    std::vector<PageBuilder> pages;
    std::vector<ImageEntry> images;
    std::string error;

    bool failed() const { return !error.empty(); }

    void run()
    {
        if (resolver_.library == nullptr) {
            error = resolver_.error.empty() ? "FreeType initialization failed" : resolver_.error;
            return;
        }
        if (doc_.sections.empty()) {
            currentSection_ = nullptr;
            geom_ = resolvePageGeom(defaultSection_, opts_);
            newPage();
            return;
        }
        for (std::size_t si = 0; si < doc_.sections.size() && !failed(); ++si) {
            const Section& section = doc_.sections[si];
            currentSection_ = &section;
            geom_ = resolvePageGeom(section, opts_);
            if (si > 0 && !pages.empty()) {
                newPage(); // each section after the first starts a new page
            } else if (pages.empty()) {
                newPage();
            }
            resetListState();
            for (std::size_t bi = 0; bi < section.blocks.size() && !failed(); ++bi) {
                if (ctx_.isCancelled()) { error = "Cancelled"; return; }
                const Block& block = section.blocks[bi];
                int consumedExtraBlocks = 0;
                if (const auto* para = std::get_if<Paragraph>(&block)) {
                    renderListParagraph(*para);
                } else if (const auto* table = std::get_if<Table>(&block)) {
                    renderTable(*table);
                } else if (const auto* image = std::get_if<ImageBlock>(&block)) {
                    // Phase 3E2 searchable-text overlay: with the layer on,
                    // a contiguous run of OCR paragraphs carrying bounds
                    // immediately after this image is drawn invisibly over
                    // it (render mode 3) and consumed, instead of flowing
                    // onto following pages. Any precondition failure (layer
                    // off, no positive natural size, no such group, or an
                    // undecodable image) leaves the normal flow untouched.
                    std::size_t groupEnd = bi + 1;
                    const bool overlayWanted = opts_.pdf.searchableTextLayer &&
                                               image->widthPt > 0 && image->heightPt > 0;
                    if (overlayWanted) {
                        while (groupEnd < section.blocks.size()) {
                            const auto* ocrPara =
                                std::get_if<Paragraph>(&section.blocks[groupEnd]);
                            if (ocrPara == nullptr || ocrPara->source != TextSource::OCR ||
                                !ocrPara->ocrBounds.has_value()) {
                                break;
                            }
                            ++groupEnd;
                        }
                    }
                    if (overlayWanted && groupEnd > bi + 1) {
                        const std::optional<ImageDrawnRect> drawn = renderImage(*image);
                        if (drawn.has_value() && !failed()) {
                            for (std::size_t gi = bi + 1; gi < groupEnd; ++gi) {
                                if (ctx_.isCancelled()) { error = "Cancelled"; break; }
                                const auto* ocrPara =
                                    std::get_if<Paragraph>(&section.blocks[gi]);
                                if (ocrPara != nullptr) {
                                    renderOcrOverlayParagraph(*ocrPara, *image, *drawn);
                                }
                                if (failed()) break;
                            }
                            if (!failed()) {
                                consumedExtraBlocks =
                                    static_cast<int>(groupEnd - (bi + 1));
                                bi = groupEnd - 1; // loop ++bi moves past the group
                            }
                        }
                        // No drawn rect (undecodable image): fall through
                        // with the OCR paragraphs flowing normally.
                    } else {
                        renderImage(*image);
                    }
                }
                if (failed()) return;
                processedBlocks_ += 1 + consumedExtraBlocks;
                if (totalBlocks_ > 0) {
                    reportProgress(static_cast<double>(processedBlocks_) / totalBlocks_ * 0.9);
                }
                if (ctx_.isCancelled()) { error = "Cancelled"; return; }
            }
        }
        if (pages.empty()) {
            currentSection_ = nullptr;
            geom_ = resolvePageGeom(defaultSection_, opts_);
            newPage();
        }
    }

private:
    const Document& doc_;
    const ConversionOptions& opts_;
    const ConversionContext& ctx_;
    FontResolver& resolver_;
    std::string outputPath_;
    Section defaultSection_;
    const Section* currentSection_ = nullptr;
    PageGeom geom_;
    double cursorTop_ = 0;
    double pageTopY_ = 0;
    int totalBlocks_ = 0;
    int processedBlocks_ = 0;

    // Invisible (Tr 3) overlay state for the current page content stream:
    // set by drawSegment in render mode 3, cleared by the first normal
    // chunk (which re-emits Tr 0) and by newPage() (fresh stream).
    bool invisibleTextActive_ = false;

    // list state (consecutive same level+kind share a counter)
    ListKind listKind_ = ListKind::None;
    int listLevel_ = -1;
    int listCounter_ = 0;
    bool listActive_ = false;

    void resetListState()
    {
        listKind_ = ListKind::None;
        listLevel_ = -1;
        listCounter_ = 0;
        listActive_ = false;
    }

    void reportProgress(double frac)
    {
        if (frac < 0) frac = 0;
        if (frac > 1) frac = 1;
        ConversionJob job;
        job.outputPath = outputPath_;
        job.outputFormat = Format::Pdf;
        job.status = JobStatus::Running;
        job.progress = frac;
        ctx_.report(job);
    }

    bool atPageTop() const { return std::fabs(cursorTop_ - pageTopY_) < 0.01; }
    bool fits(double height) const { return cursorTop_ - height >= geom_.mB - 1e-6; }

    void newPage()
    {
        PageBuilder page;
        page.geom = geom_;
        pages.push_back(std::move(page));
        invisibleTextActive_ = false; // each page is a fresh content stream
        cursorTop_ = geom_.topY();
        pageTopY_ = cursorTop_;
        renderHeaderFooter();
    }

    // ---------------- paragraph tokenizing / wrapping ----------------

    double effectiveRunSize(const Paragraph& para, const RunStyle& style) const
    {
        double size = style.fontSizePt > 0 ? style.fontSizePt : 11.0;
        if (para.headingLevel >= 1 && para.headingLevel <= 6) size *= headingFactor(para.headingLevel);
        return size;
    }

    StyleEff makeStyle(const Paragraph& para, const RunStyle& runStyle)
    {
        StyleEff eff;
        eff.sizePt = effectiveRunSize(para, runStyle);
        const bool bold = runStyle.bold || (para.headingLevel >= 1 && para.headingLevel <= 6);
        eff.underline = runStyle.underline;
        eff.strikethrough = runStyle.strikethrough;
        eff.color = runStyle.color;
        eff.font = resolver_.resolve(runStyle.fontFamily, bold, runStyle.italic);
        if (eff.font == nullptr && !failed()) {
            error = resolver_.error.empty() ? "No usable font found" : resolver_.error;
        }
        return eff;
    }

    // '\n' = forced break; tabs expand to 4 spaces (documented approx).
    std::vector<Token> tokenize(const Paragraph& para, double& fallbackSizePt)
    {
        fallbackSizePt = 11.0;
        if (!para.runs.empty()) {
            fallbackSizePt = effectiveRunSize(para, para.runs.front().style);
        }
        std::vector<Token> tokens;
        bool pendingSpace = false;
        bool prevIsBreak = true; // start-of-paragraph counts as a boundary
        for (const TextRun& run : para.runs) {
            StyleEff eff = makeStyle(para, run.style);
            if (failed()) return tokens;
            std::string expanded;
            expanded.reserve(run.text.size() + 4);
            for (char c : run.text) {
                if (c == '\t') expanded += "    ";
                else expanded.push_back(c);
            }
            std::size_t i = 0;
            while (i < expanded.size()) {
                const char c = expanded[i];
                if (c == '\n' || c == '\r') {
                    if (c == '\r' && i + 1 < expanded.size() && expanded[i + 1] == '\n') ++i;
                    Token tok;
                    tok.isBreak = true;
                    tokens.push_back(std::move(tok));
                    pendingSpace = false;
                    prevIsBreak = true;
                    ++i;
                } else if (c == ' ') {
                    pendingSpace = true;
                    prevIsBreak = false;
                    ++i;
                } else {
                    std::size_t j = i;
                    while (j < expanded.size() && expanded[j] != ' ' && expanded[j] != '\n' &&
                           expanded[j] != '\r') {
                        ++j;
                    }
                    Piece piece;
                    piece.text = expanded.substr(i, j - i);
                    piece.style = eff;
                    if (!tokens.empty() && !tokens.back().isBreak && !pendingSpace && !prevIsBreak) {
                        tokens.back().unit.pieces.push_back(std::move(piece));
                    } else {
                        Token tok;
                        tok.unit.pieces.push_back(std::move(piece));
                        tok.unit.spaceBefore = pendingSpace && !prevIsBreak && !tokens.empty();
                        tokens.push_back(std::move(tok));
                    }
                    pendingSpace = false;
                    prevIsBreak = false;
                    i = j;
                }
            }
        }
        for (Token& tok : tokens) {
            if (tok.isBreak) continue;
            double w = 0;
            for (const Piece& piece : tok.unit.pieces) {
                w += resolver_.textWidthPt(piece.style.font, piece.style.sizePt, piece.text);
            }
            tok.unit.widthPt = w;
        }
        return tokens;
    }

    std::vector<LayoutLine> layoutParagraph(const Paragraph& para, double availW, double firstAvailW,
                                              Alignment effAlign)
    {
        std::vector<LayoutLine> lines;
        double fallbackSize = 11.0;
        std::vector<Token> tokens = tokenize(para, fallbackSize);
        if (failed()) return lines;
        availW = std::max(availW, 1.0);
        firstAvailW = std::max(firstAvailW, 1.0);

        // Hard-split units wider than the narrowest line (long words, long
        // unspaced CJK strings) into single-codepoint, breakable chunks.
        const double splitLimit = std::min(availW, firstAvailW);
        std::vector<Token> expanded;
        for (Token& tok : tokens) {
            if (tok.isBreak || tok.unit.widthPt <= splitLimit + 0.01) {
                expanded.push_back(std::move(tok));
                continue;
            }
            bool firstSub = true;
            for (const Piece& piece : tok.unit.pieces) {
                for (std::size_t pos = 0; pos < piece.text.size();) {
                    const auto [cp, len] = decodeUtf8Next(piece.text, pos);
                    (void)cp;
                    const std::size_t byteLen = std::max<std::size_t>(len, 1);
                    Token sub;
                    sub.unit.spaceBefore = firstSub && tok.unit.spaceBefore;
                    sub.unit.canBreakBefore = true;
                    Piece subPiece;
                    subPiece.text = piece.text.substr(pos, byteLen);
                    subPiece.style = piece.style;
                    sub.unit.widthPt =
                        resolver_.textWidthPt(piece.style.font, piece.style.sizePt, subPiece.text);
                    sub.unit.pieces.push_back(std::move(subPiece));
                    expanded.push_back(std::move(sub));
                    firstSub = false;
                    pos += byteLen;
                }
            }
        }

        // Greedy wrap into lines of units.
        std::vector<std::vector<WrapUnit>> unitLines;
        std::vector<WrapUnit> cur;
        double curW = 0;
        int lineIndex = 0;
        auto availFor = [&](int idx) { return idx == 0 ? firstAvailW : availW; };
        auto lastPieceStyle = [&]() -> StyleEff {
            return cur.back().pieces.back().style;
        };
        for (Token& tok : expanded) {
            if (tok.isBreak) {
                unitLines.push_back(cur);
                cur.clear();
                curW = 0;
                ++lineIndex;
                continue;
            }
            WrapUnit& unit = tok.unit;
            const bool canBreak = unit.spaceBefore || unit.canBreakBefore;
            double sepW = 0;
            if (!cur.empty() && unit.spaceBefore) {
                const StyleEff prev = lastPieceStyle();
                sepW = resolver_.spaceWidthPt(prev.font, prev.sizePt);
            }
            if (!cur.empty() && canBreak && curW + sepW + unit.widthPt > availFor(lineIndex) + 1e-6) {
                unitLines.push_back(cur);
                cur.clear();
                curW = 0;
                ++lineIndex;
                cur.push_back(std::move(unit));
                curW = cur.back().widthPt;
            } else {
                if (!cur.empty() && unit.spaceBefore) curW += sepW;
                cur.push_back(std::move(unit));
                curW += cur.back().widthPt;
            }
        }
        if (!cur.empty() || unitLines.empty()) unitLines.push_back(cur);

        // Build shaped segments per line.
        for (const std::vector<WrapUnit>& units : unitLines) {
            LayoutLine line;
            line.alignment = effAlign;
            line.lineSpacing = para.lineSpacing;
            line.maxSizePt = fallbackSize;
            Segment seg;
            bool hasSeg = false;
            StyleEff prevStyle;
            bool havePrev = false;
            auto flushSeg = [&]() {
                if (!hasSeg) return;
                seg.glyphs = resolver_.shapeText(seg.style.font, seg.style.sizePt, seg.text);
                seg.widthPt = 0;
                for (const GlyphPos& g : seg.glyphs) seg.widthPt += g.advPt;
                line.widthPt += seg.widthPt;
                line.maxSizePt = std::max(line.maxSizePt, seg.style.sizePt);
                line.segs.push_back(std::move(seg));
                seg = Segment();
                hasSeg = false;
            };
            for (std::size_t ui = 0; ui < units.size(); ++ui) {
                const WrapUnit& unit = units[ui];
                for (std::size_t pi = 0; pi < unit.pieces.size(); ++pi) {
                    const Piece& piece = unit.pieces[pi];
                    if (ui > 0 && pi == 0 && unit.spaceBefore) {
                        // Collapsed separator lives in the previous segment.
                        const StyleEff spaceStyle = havePrev ? prevStyle : piece.style;
                        if (!hasSeg || !sameStyle(seg.style, spaceStyle)) {
                            flushSeg();
                            seg.style = spaceStyle;
                            hasSeg = true;
                        }
                        seg.text.push_back(' ');
                    }
                    if (!hasSeg || !sameStyle(seg.style, piece.style)) {
                        flushSeg();
                        seg.style = piece.style;
                        hasSeg = true;
                    }
                    seg.text += piece.text;
                    prevStyle = piece.style;
                    havePrev = true;
                }
            }
            flushSeg();
            if (line.segs.empty()) line.maxSizePt = fallbackSize;
            lines.push_back(std::move(line));
        }
        if (lines.empty()) {
            LayoutLine line;
            line.alignment = effAlign;
            line.lineSpacing = para.lineSpacing;
            line.maxSizePt = fallbackSize;
            lines.push_back(std::move(line));
        }
        return lines;
    }

    // ---------------- segment / line drawing (content stream) ----------------

    bool isSpaceGlyph(const GlyphPos& g, FontInfo* font) const
    {
        if (font == nullptr) return false;
        const auto it = font->reverse.find(g.gid);
        return it != font->reverse.end() && it->second == 32;
    }

    // Returns the pen x after the segment. Justification is applied as TJ
    // adjustments on space glyphs (the Tw operator does not apply to
    // two-byte CID codes, so TJ is the reliable mechanism here).
    // renderMode is the PDF text rendering mode (Tr): 0 = normal (the
    // default everywhere except the Phase 3E2 OCR overlay, which passes
    // 3 = invisible but extractable). Mode 3 is re-emitted inside every
    // chunk's BT..ET so it cannot leak astray regardless of how a reader
    // treats Tr across text objects, and the first normal chunk after an
    // overlay re-emits Tr 0 once (tracked by invisibleTextActive_).
    double drawSegment(const Segment& seg, double startX, double baseline, double extraPerSpace,
                       std::string& ops, int renderMode = 0)
    {
        if (seg.glyphs.empty() || seg.style.font == nullptr) return startX;
        FontInfo* font = seg.style.font;
        const double size = seg.style.sizePt;
        double penX = startX;
        std::size_t i = 0;
        while (i < seg.glyphs.size()) {
            FontInfo* chunkFont = seg.glyphs[i].font != nullptr ? seg.glyphs[i].font : font;
            const double chunkXOff = seg.glyphs[i].xOffPt;
            const double chunkYOff = seg.glyphs[i].yOffPt;
            std::size_t j = i + 1;
            while (j < seg.glyphs.size() && seg.glyphs[j].font == seg.glyphs[i].font &&
                   std::fabs(seg.glyphs[j].yOffPt - chunkYOff) <= 0.01) {
                ++j;
            }
            const double chunkX = penX + chunkXOff;
            const double chunkY = baseline + chunkYOff;
            std::string trPrefix;
            if (renderMode == 3) {
                trPrefix = "3 Tr ";
                invisibleTextActive_ = true;
            } else if (invisibleTextActive_) {
                trPrefix = "0 Tr ";
                invisibleTextActive_ = false;
            }
            ops += "BT " + trPrefix + "/F" + std::to_string(chunkFont->pdfIndex + 1) + " " + fmtNum(size) + " Tf " +
                   fmtColorComp(seg.style.color.r) + " " + fmtColorComp(seg.style.color.g) + " " +
                   fmtColorComp(seg.style.color.b) + " rg ";
            ops += fmtNum(chunkX) + " " + fmtNum(chunkY) + " Td [";
            double chunkEndX = chunkX;
            for (std::size_t k = i; k < j; ++k) {
                const GlyphPos& g = seg.glyphs[k];
                double effAdv = g.advPt;
                if (isSpaceGlyph(g, chunkFont)) effAdv += extraPerSpace;
                if (k + 1 < j) effAdv += seg.glyphs[k + 1].xOffPt;
                ops += "<";
                ops += hexU32(g.gid, 2);
                ops += ">";
                if (k + 1 < j) {
                    const long long adj = std::llround(
                        static_cast<double>(resolver_.width1000(chunkFont, g.gid)) - effAdv * 1000.0 / size);
                    if (adj != 0) ops += " " + std::to_string(adj);
                }
                chunkEndX += effAdv;
                if (k + 1 >= j) {
                    // Last glyph of the chunk: its own x-offset was already
                    // in chunkX (first glyph) or in the previous glyph's
                    // adjustment (internal glyphs); nothing more to add.
                } else {
                    // effAdv already included the next glyph's x-offset.
                }
            }
            (void)chunkEndX;
            ops += "] TJ ET\n";
            // Advance the pen across this chunk (mirrors the TJ math).
            penX = chunkX;
            for (std::size_t k = i; k < j; ++k) {
                penX += seg.glyphs[k].advPt;
                if (isSpaceGlyph(seg.glyphs[k], chunkFont)) penX += extraPerSpace;
                if (k + 1 < j) penX += seg.glyphs[k + 1].xOffPt;
            }
            i = j;
        }
        const double x0 = startX + seg.glyphs.front().xOffPt;
        const double w = std::max(penX - x0, 0.0);
        const double thickness = std::max(size / 12.0, 0.3);
        const std::string color = fmtColorComp(seg.style.color.r) + " " +
                                  fmtColorComp(seg.style.color.g) + " " +
                                  fmtColorComp(seg.style.color.b) + " rg ";
        // Underline/strike rects are ordinary painting ops outside the
        // text object, so they would stay visible under Tr 3; suppress
        // them for invisible overlay text.
        if (renderMode != 3 && seg.style.underline) {
            const double y = baseline - size * 0.18 - thickness / 2.0;
            ops += "q " + color + fmtNum(x0) + " " + fmtNum(y) + " " + fmtNum(w) + " " +
                   fmtNum(thickness) + " re f Q\n";
        }
        if (renderMode != 3 && seg.style.strikethrough) {
            const double y = baseline + size * 0.32 - thickness / 2.0;
            ops += "q " + color + fmtNum(x0) + " " + fmtNum(y) + " " + fmtNum(w) + " " +
                   fmtNum(thickness) + " re f Q\n";
        }
        return penX;
    }

    void drawLine(const LayoutLine& line, double boxX, double boxW, double baseline, bool isLastLine,
                  int renderMode = 0)
    {
        if (pages.empty()) return;
        std::string& ops = pages.back().ops;
        double startX = boxX;
        double extraPerSpace = 0;
        if (line.alignment == Alignment::Center) {
            startX = boxX + std::max((boxW - line.widthPt) / 2.0, 0.0);
        } else if (line.alignment == Alignment::Right) {
            startX = boxX + std::max(boxW - line.widthPt, 0.0);
        } else if (line.alignment == Alignment::Justify && !isLastLine) {
            std::size_t spaces = 0;
            for (const Segment& seg : line.segs) {
                for (const GlyphPos& g : seg.glyphs) {
                    if (isSpaceGlyph(g, g.font != nullptr ? g.font : seg.style.font)) ++spaces;
                }
            }
            const double slack = boxW - line.widthPt;
            if (spaces > 0 && slack > 0) extraPerSpace = slack / static_cast<double>(spaces);
        }
        double x = startX;
        for (const Segment& seg : line.segs) {
            x = drawSegment(seg, x, baseline, extraPerSpace, ops, renderMode);
        }
    }

    static double lineHeightOf(const LayoutLine& line)
{
    return (line.lineSpacing > 0 ? line.lineSpacing : 1.2) * line.maxSizePt;
}

    // ---------------- header / footer ----------------

    void renderHeaderFooter()
    {
        if (currentSection_ == nullptr || pages.empty()) return;
        const double contentW = geom_.contentW();
        const double contentX = geom_.contentX();
        // Header: paragraphs only (tables/images skipped), first baseline
        // at pageH - marginTop/2, subsequent lines descend.
        {
            double baseline = geom_.pageH - geom_.mT / 2.0;
            bool first = true;
            for (const Block& block : currentSection_->header) {
                const auto* para = std::get_if<Paragraph>(&block);
                if (para == nullptr) continue;
                std::vector<LayoutLine> lines = layoutParagraph(*para, contentW, contentW, para->alignment);
                if (failed()) return;
                for (const LayoutLine& line : lines) {
                    if (!first) baseline -= lineHeightOf(line);
                    drawLine(line, contentX, contentW, baseline, true);
                    first = false;
                }
            }
        }
        // Footer: paragraphs only; last line baseline at marginBottom/2.
        {
            std::vector<LayoutLine> allLines;
            for (const Block& block : currentSection_->footer) {
                const auto* para = std::get_if<Paragraph>(&block);
                if (para == nullptr) continue;
                std::vector<LayoutLine> lines = layoutParagraph(*para, contentW, contentW, para->alignment);
                if (failed()) return;
                for (LayoutLine& line : lines) allLines.push_back(std::move(line));
            }
            double y = geom_.mB / 2.0;
            for (std::size_t idx = allLines.size(); idx-- > 0;) {
                const LayoutLine& line = allLines[idx];
                drawLine(line, contentX, contentW, y, true);
                y += lineHeightOf(line);
            }
        }
    }

    // ---------------- body blocks ----------------

    void renderBodyParagraph(const Paragraph& para, const std::string& listPrefix)
    {
        const double contentW = geom_.contentW();
        double indent = 0;
        if (para.listKind != ListKind::None) {
            indent = static_cast<double>(std::max(para.listLevel, 0)) * 18.0;
        }
        // List prefix: default (Arial regular) segment on the first line.
        Segment prefixSeg;
        bool hasPrefix = false;
        double prefixSize = 11.0;
        if (!para.runs.empty()) prefixSize = effectiveRunSize(para, para.runs.front().style);
        if (!listPrefix.empty()) {
            FontInfo* font = resolver_.resolve("", false, false);
            if (font == nullptr) {
                if (!failed()) error = resolver_.error;
                return;
            }
            prefixSeg.style.font = font;
            prefixSeg.style.sizePt = prefixSize;
            if (!para.runs.empty()) prefixSeg.style.color = para.runs.front().style.color;
            prefixSeg.text = listPrefix;
            prefixSeg.glyphs = resolver_.shapeText(font, prefixSize, listPrefix);
            prefixSeg.widthPt = 0;
            for (const GlyphPos& g : prefixSeg.glyphs) prefixSeg.widthPt += g.advPt;
            hasPrefix = true;
        }
        const double avail = std::max(contentW - indent, 1.0);
        const double firstAvail = std::max(avail - (hasPrefix ? prefixSeg.widthPt : 0.0), 1.0);
        std::vector<LayoutLine> lines = layoutParagraph(para, avail, firstAvail, para.alignment);
        if (failed()) return;
        if (hasPrefix && !lines.empty()) {
            LayoutLine& first = lines.front();
            first.widthPt += prefixSeg.widthPt;
            first.maxSizePt = std::max(first.maxSizePt, prefixSeg.style.sizePt);
            first.segs.insert(first.segs.begin(), prefixSeg);
        }
        // Keep-with-next for headings: do not strand a heading within two
        // lines of the bottom of the page.
        if (para.headingLevel >= 1 && para.headingLevel <= 6 && !lines.empty() && !atPageTop()) {
            const double needed = para.spaceBeforePt + 2.0 * lineHeightOf(lines.front());
            if (!fits(needed)) newPage();
        }
        for (std::size_t li = 0; li < lines.size(); ++li) {
            if (ctx_.isCancelled()) { error = "Cancelled"; return; }
            const LayoutLine& line = lines[li];
            const double lh = lineHeightOf(line);
            if (li == 0 && para.spaceBeforePt > 0) {
                if (!fits(para.spaceBeforePt + lh) && !atPageTop()) {
                    newPage();
                } else {
                    cursorTop_ -= para.spaceBeforePt;
                }
            }
            if (!fits(lh) && !atPageTop()) newPage();
            const double baseline = cursorTop_ - line.maxSizePt;
            drawLine(line, geom_.contentX() + indent, avail, baseline, li + 1 == lines.size());
            cursorTop_ -= lh;
            pages.back().hasBody = true;
        }
        cursorTop_ -= para.spaceAfterPt;
        if (para.listKind == ListKind::None) resetListState();
    }

    void renderListParagraph(const Paragraph& para)
    {
        std::string prefix;
        if (para.listKind != ListKind::None) {
            if (!listActive_ || para.listKind != listKind_ || para.listLevel != listLevel_) {
                listCounter_ = 1;
                listKind_ = para.listKind;
                listLevel_ = para.listLevel;
                listActive_ = true;
            } else {
                ++listCounter_;
            }
            if (para.listKind == ListKind::Bullet) {
                prefix = "\xE2\x80\xA2  "; // bullet + two spaces
            } else {
                prefix = std::to_string(listCounter_) + ".  ";
            }
        }
        renderBodyParagraph(para, prefix);
    }

    // ---------------- tables ----------------

    struct CellLayoutLine {
        LayoutLine line;
        double spaceBeforePt = 0;
    };
    struct CellPlacement {
        const TableCell* cell = nullptr;
        double x = 0;
        double w = 0;
        std::vector<CellLayoutLine> lines;
        double contentH = 0;
    };
    struct RowLayout {
        std::vector<CellPlacement> cells;
        std::vector<std::pair<double, double>> coveredRects; // (x, w) slots covered by rowspans
        double height = 0;
    };

    void renderTableRow(const RowLayout& row, const Table& table)
    {
        const double rowTop = cursorTop_;
        const double rowBottom = rowTop - row.height;
        std::string& ops = pages.back().ops;
        const double tableX = geom_.contentX();
        // Fills first, then borders, then text (on top).
        for (const CellPlacement& cell : row.cells) {
            if (cell.cell != nullptr && cell.cell->fill.has_value()) {
                const Color& c = *cell.cell->fill;
                ops += "q " + fmtColorComp(c.r) + " " + fmtColorComp(c.g) + " " +
                       fmtColorComp(c.b) + " rg " + fmtNum(cell.x) + " " + fmtNum(rowBottom) + " " +
                       fmtNum(cell.w) + " " + fmtNum(row.height) + " re f Q\n";
            }
        }
        {
            std::string path;
            for (const CellPlacement& cell : row.cells) {
                if (cell.cell != nullptr && cell.cell->border) {
                    path += fmtNum(cell.x) + " " + fmtNum(rowBottom) + " " + fmtNum(cell.w) + " " +
                            fmtNum(row.height) + " re ";
                }
            }
            for (const auto& rect : row.coveredRects) {
                path += fmtNum(rect.first) + " " + fmtNum(rowBottom) + " " + fmtNum(rect.second) +
                        " " + fmtNum(row.height) + " re ";
            }
            if (!path.empty()) {
                const double bw = table.borderWidthPt > 0 ? table.borderWidthPt : 0.5;
                ops += "q " + fmtColorComp(table.borderColor.r) + " " +
                       fmtColorComp(table.borderColor.g) + " " + fmtColorComp(table.borderColor.b) +
                       " RG " + fmtNum(bw) + " w " + path + "S Q\n";
            }
        }
        (void)tableX;
        for (const CellPlacement& cell : row.cells) {
            double cellCursor = rowTop - 4.0;
            const double innerX = cell.x + 4.0;
            const double innerW = std::max(cell.w - 8.0, 1.0);
            for (std::size_t li = 0; li < cell.lines.size(); ++li) {
                const CellLayoutLine& entry = cell.lines[li];
                cellCursor -= entry.spaceBeforePt;
                const double lh = lineHeightOf(entry.line);
                const double baseline = cellCursor - entry.line.maxSizePt;
                drawLine(entry.line, innerX, innerW, baseline, li + 1 == cell.lines.size());
                cellCursor -= lh;
            }
        }
        cursorTop_ = rowBottom;
        pages.back().hasBody = true;
    }

    void renderTable(const Table& table)
    {
        if (table.rows.empty()) return;
        const double contentW = geom_.contentW();
        const double contentX = geom_.contentX();
        int nCols = 0;
        for (const auto& row : table.rows) {
            int cols = 0;
            for (const TableCell& cell : row) cols += std::max(cell.colspan, 1);
            nCols = std::max(nCols, cols);
        }
        if (nCols <= 0) return;

        // Column widths.
        std::vector<double> colW(static_cast<std::size_t>(nCols), 0);
        {
            std::vector<double> weights(static_cast<std::size_t>(nCols), 0);
            double sumGiven = 0;
            if (!table.columnWidthsPt.empty()) {
                for (int i = 0; i < nCols && i < static_cast<int>(table.columnWidthsPt.size()); ++i) {
                    weights[static_cast<std::size_t>(i)] = std::max(table.columnWidthsPt[static_cast<std::size_t>(i)], 0.0);
                    sumGiven += weights[static_cast<std::size_t>(i)];
                }
            }
            if (sumGiven <= 0) {
                for (const auto& row : table.rows) {
                    int c = 0;
                    for (const TableCell& cell : row) {
                        const int span = std::max(cell.colspan, 1);
                        const double len = static_cast<double>(
                            std::max<std::size_t>(countCodepoints(cell.plainText()), 1));
                        if (c < nCols) {
                            weights[static_cast<std::size_t>(c)] =
                                std::max(weights[static_cast<std::size_t>(c)], len / span);
                        }
                        c += span;
                    }
                }
                for (double& w : weights) {
                    if (w < 1) w = 1;
                }
            }
            double sum = 0;
            for (double w : weights) sum += w;
            if (sum <= 0) sum = 1;
            for (int i = 0; i < nCols; ++i) {
                colW[static_cast<std::size_t>(i)] =
                    contentW * weights[static_cast<std::size_t>(i)] / sum;
            }
        }
        // Phase B2 D5: when the table's natural width (from explicit
        // columnWidthsPt) exceeds the content width, scale cell glyphs
        // by the same factor the columns are scaled by, instead of
        // wrapping cell text mid-word at the unscaled font size.
        double fontScale = 1.0;
        if (!table.columnWidthsPt.empty()) {
            double natural = 0;
            for (double w : table.columnWidthsPt) natural += std::max(w, 0.0);
            if (natural > 0) fontScale = std::min(1.0, contentW / natural);
        }
        auto colX = [&](int col) {
            double x = contentX;
            for (int i = 0; i < col && i < nCols; ++i) x += colW[static_cast<std::size_t>(i)];
            return x;
        };
        auto spanW = [&](int col, int span) {
            double w = 0;
            for (int i = col; i < col + span && i < nCols; ++i) w += colW[static_cast<std::size_t>(i)];
            return w;
        };

        // Precompute every row (rowspan coverage tracked with a slot set;
        // spanning cell content is drawn in its first row only -- basic
        // rowspan support, documented in the report).
        std::vector<RowLayout> rowsLayout;
        std::set<std::pair<int, int>> covered;
        for (std::size_t r = 0; r < table.rows.size(); ++r) {
            RowLayout rl;
            const int rowIdx = static_cast<int>(r);
            for (int c = 0; c < nCols; ++c) {
                if (covered.count({rowIdx, c}) != 0) {
                    rl.coveredRects.push_back({colX(c), colW[static_cast<std::size_t>(c)]});
                }
            }
            int c = 0;
            for (const TableCell& cell : table.rows[r]) {
                while (c < nCols && covered.count({rowIdx, c}) != 0) ++c;
                if (c >= nCols) break;
                const int colspan = std::max(cell.colspan, 1);
                const int rowspan = std::max(cell.rowspan, 1);
                const double cellW = spanW(c, colspan);
                const double innerW = std::max(cellW - 8.0, 1.0);
                CellPlacement placement;
                placement.cell = &cell;
                placement.x = colX(c);
                placement.w = cellW;
                double prevSpaceAfter = 0;
                for (std::size_t pi = 0; pi < cell.paragraphs.size(); ++pi) {
                    const Paragraph& para = cell.paragraphs[pi];
                    // D5: scaled copy for layout (Document model is
                    // never mutated); spacing/alignment stay as authored.
                    Paragraph scaledPara;
                    const Paragraph* paraPtr = &para;
                    if (fontScale < 1.0) {
                        scaledPara = para;
                        for (TextRun& run : scaledPara.runs) {
                            run.style.fontSizePt *= fontScale;
                        }
                        paraPtr = &scaledPara;
                    }
                    const Alignment align = paraPtr->alignment != Alignment::Left
                                                ? paraPtr->alignment
                                                : cell.alignment;
                    std::vector<LayoutLine> lines =
                        layoutParagraph(*paraPtr, innerW, innerW, align);
                    if (failed()) return;
                    const double spaceBefore =
                        (pi == 0) ? 0.0 : prevSpaceAfter + para.spaceBeforePt;
                    for (std::size_t li = 0; li < lines.size(); ++li) {
                        CellLayoutLine entry;
                        entry.line = std::move(lines[li]);
                        entry.spaceBeforePt = (li == 0) ? spaceBefore : 0.0;
                        placement.contentH += entry.spaceBeforePt + lineHeightOf(entry.line);
                        placement.lines.push_back(std::move(entry));
                    }
                    prevSpaceAfter = para.spaceAfterPt;
                }
                for (int dr = 1; dr < rowspan; ++dr) {
                    for (int dc = 0; dc < colspan; ++dc) covered.insert({rowIdx + dr, c + dc});
                }
                rl.height = std::max(rl.height, placement.contentH + 8.0);
                rl.cells.push_back(std::move(placement));
                c += colspan;
            }
            rowsLayout.push_back(std::move(rl));
        }

        const double contentH = geom_.contentH();
        for (std::size_t ri = 0; ri < rowsLayout.size(); ++ri) {
            if (ctx_.isCancelled()) { error = "Cancelled"; return; }
            const RowLayout& rl = rowsLayout[ri];
            if (rl.height <= 0) continue;
            if (!fits(rl.height) && !atPageTop()) {
                // Rows are never split when they fit a whole page.
                newPage();
                if (table.hasHeaderRow && ri > 0 && !rowsLayout.empty()) {
                    renderTableRow(rowsLayout[0], table); // repeat header row
                }
                (void)contentH;
            }
            // A row taller than a full page is drawn overflowing the page
            // bottom (documented limitation; splitting cell paragraphs
            // across pages is not implemented in v1).
            renderTableRow(rl, table);
        }
        resetListState();
    }

    // ---------------- images ----------------

    bool prepareImage(const ImageBlock& image, ImageEntry& out)
    {
        std::vector<std::uint8_t> bytes = image.bytes;
        if (bytes.empty() && !image.sourcePath.empty()) {
            if (!readFileBytes(image.sourcePath, bytes)) return false;
        }
        if (bytes.empty()) return false;
        const bool isJpeg = bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xD8;
        if (isJpeg) {
            std::string data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            int w = 0, h = 0, comps = 3;
            if (parseJpegSof(data, w, h, comps)) {
                out.jpeg = std::move(data);
                out.wPx = w;
                out.hPx = h;
                out.components = comps;
                return true;
            }
            // Unparseable JPEG: fall through to the Leptonica re-encode.
        }
#ifdef FC_HAVE_LEPTONICA
        {
            Pix* pix = pixReadMem(bytes.data(), bytes.size());
            if (pix == nullptr) return false;
            const int w = pixGetWidth(pix);
            const int h = pixGetHeight(pix);
            std::uint8_t* data = nullptr;
            std::size_t size = 0;
            const int quality = std::max(1, std::min(opts_.pdf.jpegQuality, 100));
            const l_ok rc = pixWriteMemJpeg(&data, &size, pix, quality, 0);
            pixDestroy(&pix);
            if (rc != 0 || data == nullptr || size == 0) {
                if (data != nullptr) std::free(data);
                return false;
            }
            out.jpeg.assign(reinterpret_cast<const char*>(data), size);
            std::free(data);
            out.wPx = w;
            out.hPx = h;
            int w2 = 0, h2 = 0, comps = 3;
            if (parseJpegSof(out.jpeg, w2, h2, comps)) out.components = comps;
            return out.wPx > 0 && out.hPx > 0;
        }
#else
        (void)image;
        return false;
#endif
    }

    // Returns the rect actually drawn (layout/content-stream coords), or
    // nullopt when the image was undecodable and skipped.
    std::optional<ImageDrawnRect> renderImage(const ImageBlock& image)
    {
        ImageEntry entry;
        if (!prepareImage(image, entry)) {
            // Undecodable image: skipped (documented); layout continues.
            return std::nullopt;
        }
        const int idx = static_cast<int>(images.size());
        images.push_back(entry);
        const double contentW = geom_.contentW();
        const double contentH = geom_.contentH();
        const double naturalW = entry.wPx * 72.0 / 96.0;
        const double naturalH = entry.hPx * 72.0 / 96.0;
        double dispW = naturalW;
        double dispH = naturalH;
        if (image.widthPt > 0 && image.heightPt > 0) {
            dispW = image.widthPt;
            dispH = image.heightPt;
        } else if (image.widthPt > 0) {
            dispW = image.widthPt;
            dispH = image.widthPt * static_cast<double>(entry.hPx) / entry.wPx;
        } else if (image.heightPt > 0) {
            dispH = image.heightPt;
            dispW = image.heightPt * static_cast<double>(entry.wPx) / entry.hPx;
        }
        if (dispW > contentW && dispW > 0) {
            const double s = contentW / dispW;
            dispW *= s;
            dispH *= s;
        }
        if (dispH > contentH && dispH > 0) {
            const double s = contentH / dispH;
            dispW *= s;
            dispH *= s;
        }
        if (!fits(dispH) && !atPageTop()) newPage();
        const double drawnTopY = cursorTop_;
        const double yBottom = cursorTop_ - dispH;
        pages.back().ops += "q " + fmtNum(dispW) + " 0 0 " + fmtNum(dispH) + " " +
                            fmtNum(geom_.contentX()) + " " + fmtNum(yBottom) +
                            " cm /Im" + std::to_string(idx + 1) + " Do Q\n";
        cursorTop_ = yBottom;
        pages.back().hasBody = true;
        resetListState();
        return ImageDrawnRect{geom_.contentX(), drawnTopY, dispW, dispH};
    }

    // Phase 3E2: draw one OCR paragraph invisibly (Tr 3) over the image
    // it was recognized from, at its recorded bounds.
    //
    // Mapping: ocrBounds are in the natural image's point space with a
    // top-left origin ((px * 72/ocrDpi) from the page render; see
    // OcrService). The drawn rect is in PDF content-stream space
    // (y growing up from the bottom), so downward offsets from the
    // image top are subtracted from drawnTopY. Scales come from the
    // natural block size: scaleX = drawnW / widthPt, scaleY = drawnH /
    // heightPt, which absorbs any fit-to-page shrink of the image.
    //
    // Baseline approximation (documented): a paragraph's lines are
    // bounds.h / lineCount apart; line i's baseline sits one line
    // height below its slot top, lifted by 0.2 * font size (a descent
    // inset). Text extraction does not depend on the exact baseline,
    // and invisibility makes precision matter only for extraction
    // bounding-box sanity, so this is kept simple rather than shaped
    // from font metrics.
    void renderOcrOverlayParagraph(const Paragraph& para, const ImageBlock& image,
                                   const ImageDrawnRect& rect)
    {
        if (!para.ocrBounds.has_value() || pages.empty()) return;
        if (image.widthPt <= 0 || image.heightPt <= 0 || rect.w <= 0 || rect.h <= 0) return;
        const RectD& bounds = *para.ocrBounds;
        const double scaleX = rect.w / std::max(image.widthPt, 1e-9);
        const double scaleY = rect.h / std::max(image.heightPt, 1e-9);

        const std::string plain = para.plainText();
        int lineCount = 1;
        for (char c : plain) {
            if (c == '\n') ++lineCount;
        }
        double lineHeightPt = bounds.h > 0 ? bounds.h / lineCount : 0.0;
        if (!(lineHeightPt > 0)) {
            double fb = 11.0;
            if (!para.runs.empty()) fb = effectiveRunSize(para, para.runs.front().style);
            lineHeightPt = fb > 0 ? fb : 11.0;
        }

        // Split the runs into lines on '\n' (and CRLF/CR), preserving
        // each segment's run style; tabs expand to 4 spaces, as in the
        // normal tokenizer.
        std::vector<std::vector<TextRun>> lines(1);
        for (const TextRun& run : para.runs) {
            std::string pieceText;
            auto flushPiece = [&]() {
                if (!pieceText.empty()) {
                    TextRun piece;
                    piece.text = pieceText;
                    piece.style = run.style;
                    lines.back().push_back(std::move(piece));
                    pieceText.clear();
                }
            };
            for (std::size_t i = 0; i < run.text.size(); ++i) {
                const char c = run.text[i];
                if (c == '\r') {
                    flushPiece();
                    if (i + 1 < run.text.size() && run.text[i + 1] == '\n') ++i;
                    lines.emplace_back();
                } else if (c == '\n') {
                    flushPiece();
                    lines.emplace_back();
                } else if (c == '\t') {
                    pieceText += "    ";
                } else {
                    pieceText.push_back(c);
                }
            }
            flushPiece();
        }

        const double paraTopY = rect.topY - bounds.y * scaleY; // top edge, PDF y-up space
        const double overlayX = rect.x + bounds.x * scaleX;    // alignment ignored in overlay

        std::string& ops = pages.back().ops;
        ops += "3 Tr\n";
        for (std::size_t li = 0; li < lines.size(); ++li) {
            if (failed()) break;
            const std::vector<TextRun>& lineRuns = lines[li];
            bool anyText = false;
            double lineFontSize = 0; // scaled; max run size in the line
            for (const TextRun& run : lineRuns) {
                if (!run.text.empty()) anyText = true;
                if (run.style.fontSizePt > 0) {
                    lineFontSize = std::max(lineFontSize,
                                            effectiveRunSize(para, run.style) * scaleY);
                }
            }
            if (!anyText) continue;
            if (!(lineFontSize > 0)) lineFontSize = lineHeightPt * scaleY * 0.8;
            if (!(lineFontSize > 0)) lineFontSize = 11.0 * scaleY;
            if (!(lineFontSize > 0)) continue;
            const double baseline = paraTopY - static_cast<double>(li + 1) * lineHeightPt * scaleY +
                                    0.2 * lineFontSize;

            LayoutLine line;
            line.alignment = Alignment::Left; // x comes from bounds, not alignment
            line.maxSizePt = lineFontSize;
            for (const TextRun& run : lineRuns) {
                if (run.text.empty()) continue;
                StyleEff eff = makeStyle(para, run.style);
                if (failed()) break;
                double sz = run.style.fontSizePt > 0
                                ? effectiveRunSize(para, run.style) * scaleY
                                : lineFontSize;
                if (!(sz > 0)) sz = lineFontSize;
                eff.sizePt = sz;
                Segment seg;
                seg.style = eff;
                seg.text = run.text;
                seg.glyphs = resolver_.shapeText(eff.font, eff.sizePt, seg.text);
                seg.widthPt = 0;
                for (const GlyphPos& g : seg.glyphs) seg.widthPt += g.advPt;
                line.widthPt += seg.widthPt;
                line.segs.push_back(std::move(seg));
            }
            if (failed()) break;
            if (line.segs.empty()) continue;
            drawLine(line, overlayX, std::max(bounds.w * scaleX, line.widthPt), baseline, true, 3);
        }
        if (!pages.empty()) pages.back().ops += "0 Tr\n";
    }
};

// ---------------------------------------------------------------- PDF writer

std::string buildToUnicodeCMap(FontInfo* font, FontResolver& resolver)
{
    (void)resolver;
    std::string out;
    out += "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n";
    out += "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n";
    out += "/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n";
    out += "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n";
    struct Entry { std::uint32_t gid; std::string utf16be; };
    std::vector<Entry> entries;
    for (std::uint32_t gid : font->usedGids) {
        if (gid == 0) continue; // .notdef: no unicode mapping
        const auto rev = font->reverse.find(gid);
        if (rev != font->reverse.end()) {
            std::string utf8;
            encodeUtf8(rev->second, utf8);
            entries.push_back({gid, utf16beHexOfUtf8(utf8)});
        } else {
            const auto extra = font->gidExtraUnicode.find(gid);
            if (extra != font->gidExtraUnicode.end() && !extra->second.empty()) {
                entries.push_back({gid, utf16beHexOfUtf8(extra->second)});
            }
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.gid < b.gid; });
    for (std::size_t i = 0; i < entries.size(); i += 100) {
        const std::size_t chunk = std::min<std::size_t>(100, entries.size() - i);
        out += std::to_string(chunk) + " beginbfchar\n";
        for (std::size_t k = i; k < i + chunk; ++k) {
            out += "<" + hexU32(entries[k].gid, 2) + "> <" + entries[k].utf16be + ">\n";
        }
        out += "endbfchar\n";
    }
    out += "endcmap\nCMapName currentdict /CMap def\n/CIDInit /ProcSet findresource end\nend\n";
    return out;
}

bool writePdf(const Document& doc, const std::string& outputPath, LayoutEngine& engine,
              FontResolver& resolver, const ConversionContext& ctx, std::string& errorOut)
{
    const std::size_t nPages = engine.pages.size();
    const std::size_t nFonts = resolver.fonts.size();
    const std::size_t nImages = engine.images.size();

    const int pageObj0 = 3;
    const int contentObj0 = pageObj0 + static_cast<int>(nPages);
    const int fontObj0 = contentObj0 + static_cast<int>(nPages);
    const int imageObj0 = fontObj0 + static_cast<int>(nFonts) * 5;
    const int infoObj = imageObj0 + static_cast<int>(nImages);
    const int total = infoObj; // highest object number == object count

    std::vector<std::string> bodies(static_cast<std::size_t>(total) + 1);

    bodies[1] = "<< /Type /Catalog /Pages 2 0 R >>";
    {
        std::string kids;
        for (std::size_t i = 0; i < nPages; ++i) {
            kids += std::to_string(pageObj0 + static_cast<int>(i)) + " 0 R ";
        }
        bodies[2] = "<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(nPages) + " >>";
    }

    for (std::size_t i = 0; i < nPages; ++i) {
        const PageBuilder& page = engine.pages[i];
        std::string resources = "<< /Font <<";
        for (std::size_t f = 0; f < nFonts; ++f) {
            const int obj = fontObj0 + static_cast<int>(f) * 5;
            resources += " /F" + std::to_string(f + 1) + " " + std::to_string(obj) + " 0 R";
        }
        resources += " >>";
        if (!engine.images.empty()) {
            resources += " /XObject <<";
            for (std::size_t im = 0; im < nImages; ++im) {
                resources += " /Im" + std::to_string(im + 1) + " " +
                             std::to_string(imageObj0 + static_cast<int>(im)) + " 0 R";
            }
            resources += " >>";
        }
        resources += " >>";
        std::string body = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + fmtNum(page.geom.pageW) +
                           " " + fmtNum(page.geom.pageH) + "] /Resources " + resources +
                           " /Contents " +
                           std::to_string(contentObj0 + static_cast<int>(i)) + " 0 R >>";
        bodies[static_cast<std::size_t>(pageObj0 + static_cast<int>(i))] = std::move(body);
        bodies[static_cast<std::size_t>(contentObj0 + static_cast<int>(i))] =
            makeStreamObject("", page.ops);
        if (ctx.isCancelled()) {
            errorOut = "Cancelled";
            return false;
        }
        ConversionJob job;
        job.outputPath = outputPath;
        job.outputFormat = Format::Pdf;
        job.status = JobStatus::Running;
        job.progress = nPages == 0 ? 1.0
                                   : 0.9 + 0.1 * (static_cast<double>(i + 1) / nPages);
        ctx.report(job);
    }

    for (std::size_t f = 0; f < nFonts; ++f) {
        FontInfo* font = resolver.fonts[f].get();
        const int type0Obj = fontObj0 + static_cast<int>(f) * 5;
        const int cidObj = type0Obj + 1;
        const int descObj = type0Obj + 2;
        const int fileObj = type0Obj + 3;
        const int toUniObj = type0Obj + 4;
        const std::string base = font->baseFont;

        bodies[static_cast<std::size_t>(type0Obj)] =
            "<< /Type /Font /Subtype /Type0 /BaseFont /" + base +
            " /Encoding /Identity-H /DescendantFonts [" + std::to_string(cidObj) +
            " 0 R] /ToUnicode " + std::to_string(toUniObj) + " 0 R >>";

        std::string wArray = "[";
        for (std::uint32_t gid : font->usedGids) {
            wArray += std::to_string(gid) + " [" + std::to_string(resolver.width1000(font, gid)) + "] ";
        }
        wArray += "]";
        bodies[static_cast<std::size_t>(cidObj)] =
            "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /" + base +
            " /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>" +
            " /FontDescriptor " + std::to_string(descObj) + " 0 R /DW 1000 /W " + wArray +
            " /CIDToGIDMap /Identity >>";

        bodies[static_cast<std::size_t>(descObj)] =
            "<< /Type /FontDescriptor /FontName /" + base + " /Flags 4 /FontBBox [" +
            std::to_string(font->bbox1000[0]) + " " + std::to_string(font->bbox1000[1]) + " " +
            std::to_string(font->bbox1000[2]) + " " + std::to_string(font->bbox1000[3]) +
            "] /ItalicAngle " + std::to_string(font->italicAngle) + " /Ascent " +
            std::to_string(font->ascent1000) + " /Descent " + std::to_string(font->descent1000) +
            " /CapHeight 700 /StemV 80 /FontFile2 " + std::to_string(fileObj) + " 0 R >>";

        const std::string fontBytes(reinterpret_cast<const char*>(font->bytes.data()),
                                    font->bytes.size());
        bodies[static_cast<std::size_t>(fileObj)] =
            makeStreamObject("/Length1 " + std::to_string(font->bytes.size()), fontBytes);

        bodies[static_cast<std::size_t>(toUniObj)] =
            makeStreamObject("", buildToUnicodeCMap(font, resolver));
    }

    for (std::size_t im = 0; im < nImages; ++im) {
        const ImageEntry& entry = engine.images[im];
        std::string colorSpace = "/DeviceRGB";
        std::string decode;
        if (entry.components == 1) {
            colorSpace = "/DeviceGray";
        } else if (entry.components == 4) {
            colorSpace = "/DeviceCMYK";
            decode = " /Decode [1 0 1 0 1 0 1 0]";
        }
        std::string dict = "<< /Type /XObject /Subtype /Image /Width " + std::to_string(entry.wPx) +
                           " /Height " + std::to_string(entry.hPx) + " /ColorSpace " + colorSpace +
                           " /BitsPerComponent 8 /Filter /DCTDecode" + decode + " /Length " +
                           std::to_string(entry.jpeg.size()) + " >>\nstream\n";
        dict += entry.jpeg;
        dict += "\nendstream";
        bodies[static_cast<std::size_t>(imageObj0 + static_cast<int>(im))] = std::move(dict);
    }

    {
        std::string info = "<<";
        if (!doc.title.empty()) info += " /Title " + pdfInfoString(doc.title);
        if (!doc.author.empty()) info += " /Author " + pdfInfoString(doc.author);
        info += " /Creator (FileConverter PdfRenderer) /Producer (FileConverter) >>";
        bodies[static_cast<std::size_t>(infoObj)] = std::move(info);
    }

    std::ofstream out(outputPath, std::ios::binary | std::ios::trunc);
    if (!out) {
        errorOut = "Cannot open output file: " + outputPath;
        return false;
    }
    std::string header = "%PDF-1.5\n%";
    header.push_back(static_cast<char>(0xE2));
    header.push_back(static_cast<char>(0xE3));
    header.push_back(static_cast<char>(0xCF));
    header.push_back(static_cast<char>(0xD3));
    header.push_back('\n');
    out.write(header.data(), static_cast<std::streamsize>(header.size()));

    std::vector<long long> offsets(static_cast<std::size_t>(total) + 1, 0);
    for (int i = 1; i <= total; ++i) {
        offsets[static_cast<std::size_t>(i)] = static_cast<long long>(out.tellp());
        const std::string objHeader = std::to_string(i) + " 0 obj\n";
        out.write(objHeader.data(), static_cast<std::streamsize>(objHeader.size()));
        const std::string& body = bodies[static_cast<std::size_t>(i)];
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        out.write("\nendobj\n", 8);
        if (!out) {
            errorOut = "Failed writing output file: " + outputPath;
            return false;
        }
    }
    const long long xrefPos = static_cast<long long>(out.tellp());
    std::string xref = "xref\n0 " + std::to_string(total + 1) + "\n0000000000 65535 f \n";
    for (int i = 1; i <= total; ++i) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010lld 00000 n \n", offsets[static_cast<std::size_t>(i)]);
        xref += buf;
    }
    xref += "trailer\n<< /Size " + std::to_string(total + 1) + " /Root 1 0 R /Info " +
            std::to_string(infoObj) + " 0 R >>\nstartxref\n" + std::to_string(xrefPos) + "\n%%EOF\n";
    out.write(xref.data(), static_cast<std::streamsize>(xref.size()));
    out.flush();
    if (!out) {
        errorOut = "Failed writing output file: " + outputPath;
        return false;
    }
    return true;
}

void removePartialFile(const std::string& path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

Format PdfRenderer::format() const { return Format::Pdf; }

ConvertResult PdfRenderer::render(const Document& doc, const std::string& outputPath,
                                    const ConversionOptions& opts, const ConversionContext& ctx)
{
    try {
        if (ctx.isCancelled()) {
            removePartialFile(outputPath);
            return {false, "Cancelled"};
        }
        FontResolver resolver;
        if (resolver.library == nullptr) {
            removePartialFile(outputPath);
            return {false, resolver.error.empty() ? "FreeType initialization failed" : resolver.error};
        }
        LayoutEngine engine(doc, opts, ctx, resolver, outputPath);
        engine.run();
        if (!engine.error.empty()) {
            removePartialFile(outputPath);
            return {false, engine.error};
        }
        if (ctx.isCancelled()) {
            removePartialFile(outputPath);
            return {false, "Cancelled"};
        }
        std::string writeError;
        if (!writePdf(doc, outputPath, engine, resolver, ctx, writeError)) {
            removePartialFile(outputPath);
            return {false, writeError.empty() ? "Failed to write PDF" : writeError};
        }
        return {true, ""};
    } catch (const std::exception& e) {
        removePartialFile(outputPath);
        return {false, e.what()};
    } catch (...) {
        removePartialFile(outputPath);
        return {false, "Unknown error while rendering PDF"};
    }
}

} // namespace fc
