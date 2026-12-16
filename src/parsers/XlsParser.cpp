#include "parsers/XlsParser.hpp"

#include "core/Job.hpp"
#include "parsers/ExcelNumberFormat.hpp"
#include "parsers/TextDecode.hpp"
#include "util/OleCompoundFile.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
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
// Record layouts verified against [MS-XLS] (Microsoft Learn, fetched
// 2026-12-14) and against Apache POI's SampleSS.xls / xlrd / LibreOffice
// sources; see docs/phase4-report.md Phase 4B for the full table.
//
//  FONT (0x0031): dyHeight u16 @0, grbit u16 @2 (bit0 bold in the BIFF
//    convention used by POI/xlrd, bit1 italic, bit2 underline, bit3
//    strike-out; MS-XLS renames bit0 unused1 and carries bold in bls),
//    icv u16 @4, bls u16 @6 (700 = bold), sss u16 @8, uls u8 @10,
//    family u8 @11, charset u8 @12, unused u8 @13, name =
//    ShortXLUnicodeString (cch u8, flags u8, chars) @14.
//  FontIndex: ifnt < 4 is a zero-based Font index, ifnt > 4 is one-based
//    (index 4 does not exist). Implemented xlrd-style: a dummy font is
//    inserted at slot 4 when the 5th Font record arrives, so ifnt indexes
//    the fonts vector directly.
//  XF (0x00E0, 20 bytes BIFF8): ifnt u16 @0, ifmt u16 @2, option word
//    u16 @4 (fLocked bit0, fHidden bit1, fStyle bit2 = 1 for a cell style
//    XF, f123Prefix bit3, ixfParent bits4-15), alignment byte @6
//    (alc bits0-2), borders, then u32 @14 with fls (fill pattern) at
//    bits26-31, and u16 @18 packing icvFore (bits0-6) and icvBack
//    (bits7-13). Cell ixfe indexes ALL XF records (MS-XLS XFIndex; in
//    SampleSS.xls ixfe is 15/62/63 with only three cell XFs), NOT the
//    cell-XF subset -- this supersedes the task anchor.
//  SST (0x00FC) strings are XLUnicodeRichExtendedString: cch u16,
//    flags u8 (fHighByte bit0, fExtSt bit2, fRichSt bit3 -- spec order,
//    the task's bit3/bit4 assignment is superseded), optional cRun u16,
//    optional cbExtRst i32, chars, FormatRun[cRun] (ich u16, ifnt u16),
//    ExtRst[cbExtRst]. CONTINUE (0x003C) handling is a state machine in
//    SegReader below: mid-character splits carry NO options byte (the
//    first byte completes the character); character-boundary splits
//    inside char data start with a fresh options byte whose bit0 sets
//    the char size for the remainder; header/run/ext splits continue
//    directly with no extra byte.
//  RK: fX100 bit0, fInt bit1, num in bits2-31 (signed integer when fInt,
//    else the 30 most significant bits of an IEEE754 double).
//  Row (0x0208): hidden = fDyZero, byte @12 bit5. ColInfo (0x007D):
//    colFirst u16, colLast u16, width u16 @4 (1/256 char), ixfe u16 @6,
//    flags u16 @8 (fHidden bit0, fUserSet bit1).
//  PageSetup (0x00A1, 34 bytes): paperSize u16 @0, scale, pageStart,
//    fitWidth, fitHeight, options u16 @10 (bit1 = portrait, bit6 = no
//    orientation; LibreOffice EXC_SETUP_PORTRAIT 0x0002, xlwt packing
//    <8H2dH -- POI's "landscape" label for 0x02 is inverted), hres/vres
//    u16s, header/footer margin doubles, copies u16. Margins come from
//    Margin (0x00B6, four doubles L/R/T/B, supported defensively) and/or
//    the separate Left/Right/Top/BottomMargin records 0x0026-0x0029
//    (one double each; what POI/LibreOffice write).
// ---------------------------------------------------------------------------

std::uint16_t readU16At(const std::uint8_t* p, std::size_t avail, std::size_t off,
                        std::uint16_t fallback = 0)
{
    if (off + 2 > avail) {
        return fallback;
    }
    return static_cast<std::uint16_t>(p[off] |
                                      (static_cast<std::uint16_t>(p[off + 1]) << 8));
}

std::uint32_t readU32At(const std::uint8_t* p, std::size_t avail, std::size_t off,
                        std::uint32_t fallback = 0)
{
    if (off + 4 > avail) {
        return fallback;
    }
    return static_cast<std::uint32_t>(p[off]) |
           (static_cast<std::uint32_t>(p[off + 1]) << 8) |
           (static_cast<std::uint32_t>(p[off + 2]) << 16) |
           (static_cast<std::uint32_t>(p[off + 3]) << 24);
}

double readDoubleAt(const std::uint8_t* p, std::size_t avail, std::size_t off)
{
    if (off + 8 > avail) {
        return 0.0;
    }
    const std::uint32_t lo = readU32At(p, avail, off);
    const std::uint32_t hi = readU32At(p, avail, off + 4);
    const std::uint64_t bits =
        static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

std::string hexU16(std::uint16_t v)
{
    char tmp[8];
    std::snprintf(tmp, sizeof(tmp), "0x%04X", v);
    return tmp;
}

bool stylesEqual(const RunStyle& a, const RunStyle& b)
{
    return a.fontFamily == b.fontFamily &&
           std::fabs(a.fontSizePt - b.fontSizePt) < 1e-9 && a.bold == b.bold &&
           a.italic == b.italic && a.underline == b.underline &&
           a.strikethrough == b.strikethrough && a.color == b.color;
}

void appendRun(Paragraph& para, const RunStyle& style, const std::string& text)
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

// Converts per-character units (raw UTF-16 units for 2-byte chars,
// already-decoded CP1252 code points for 1-byte chars) to UTF-8:
// surrogate pairs combine, unpaired surrogates become U+FFFD, U+0000
// is dropped by appendUtf8. Also builds unitIndex -> scalarIndex.
std::vector<std::uint32_t> unitsToScalars(const std::vector<std::uint32_t>& units,
                                          std::vector<std::size_t>& unitToScalar)
{
    std::vector<std::uint32_t> scalars;
    scalars.reserve(units.size());
    unitToScalar.assign(units.size() + 1, 0);
    std::size_t i = 0;
    while (i < units.size()) {
        const std::size_t scalarIdx = scalars.size();
        std::uint32_t cp = units[i];
        std::size_t consumed = 1;
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (i + 1 < units.size() && units[i + 1] >= 0xDC00 &&
                units[i + 1] <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (units[i + 1] - 0xDC00);
                consumed = 2;
            } else {
                cp = 0xFFFD;
            }
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        for (std::size_t k = 0; k < consumed; ++k) {
            unitToScalar[i + k] = scalarIdx;
        }
        scalars.push_back(cp);
        i += consumed;
    }
    unitToScalar[units.size()] = scalars.size();
    return scalars;
}

std::string scalarsToUtf8(const std::vector<std::uint32_t>& scalars, std::size_t begin,
                          std::size_t end)
{
    std::string out;
    const std::size_t b = std::min(begin, scalars.size());
    const std::size_t e = std::min(end, scalars.size());
    for (std::size_t i = b; i < e; ++i) {
        parsers_detail::appendUtf8(out, scalars[i]);
    }
    return out;
}

// Decodes a ShortXLUnicodeString (cch u8 + flags u8 + chars) or, with
// lenLen2, an XLUnicodeString (cch u16 + flags u8 + chars) from a span.
// Tolerant: stops at the span end and returns what decoded.
std::string decodeLengthPrefixedString(const std::uint8_t* p, std::size_t avail,
                                       bool lenLen2)
{
    std::size_t pos = 0;
    std::uint32_t cch = 0;
    if (lenLen2) {
        if (avail < 2) {
            return "";
        }
        cch = readU16At(p, avail, 0);
        pos = 2;
    } else {
        if (avail < 1) {
            return "";
        }
        cch = p[0];
        pos = 1;
    }
    if (pos >= avail) {
        return "";
    }
    const bool high = (p[pos] & 0x01) != 0;
    ++pos;
    std::vector<std::uint32_t> units;
    units.reserve(cch);
    for (std::uint32_t i = 0; i < cch; ++i) {
        if (high) {
            if (pos + 2 > avail) {
                break;
            }
            units.push_back(static_cast<std::uint32_t>(p[pos]) |
                            (static_cast<std::uint32_t>(p[pos + 1]) << 8));
            pos += 2;
        } else {
            if (pos + 1 > avail) {
                break;
            }
            units.push_back(parsers_detail::windows1252CodePoint(p[pos]));
            ++pos;
        }
    }
    std::vector<std::size_t> map;
    const std::vector<std::uint32_t> scalars = unitsToScalars(units, map);
    return scalarsToUtf8(scalars, 0, scalars.size());
}

// ---------------------------------------------------------------------------
// Segmented reader over a base record payload plus its CONTINUE payloads.
// Non-char data (headers, formatting runs, phonetic bytes) continues
// directly across segment boundaries. Char data uses the BIFF8 CONTINUE
// rule: a break in the middle of a 2-byte character continues with NO
// options byte (the first byte completes the character); a break at a
// character boundary inside char data starts the next segment with a
// fresh options byte whose bit0 sets the char size for the remainder.
// ---------------------------------------------------------------------------
class SegReader {
public:
    using Span = std::pair<const std::uint8_t*, std::size_t>;

    explicit SegReader(std::vector<Span> segs) : segs_(std::move(segs)) {}

    std::size_t remainingInSeg() const
    {
        if (segIdx_ >= segs_.size()) {
            return 0;
        }
        return segs_[segIdx_].second - pos_;
    }

    bool advanceDirect()
    {
        ++segIdx_;
        pos_ = 0;
        while (segIdx_ < segs_.size() && segs_[segIdx_].second == 0) {
            ++segIdx_;
        }
        return segIdx_ < segs_.size();
    }

    bool advanceChars(bool& highByte)
    {
        ++segIdx_;
        pos_ = 0;
        while (segIdx_ < segs_.size() && segs_[segIdx_].second == 0) {
            ++segIdx_;
        }
        if (segIdx_ >= segs_.size()) {
            return false;
        }
        highByte = (segs_[segIdx_].first[0] & 0x01) != 0;
        pos_ = 1;
        return true;
    }

    bool readU8Direct(std::uint8_t& out)
    {
        while (remainingInSeg() == 0) {
            if (!advanceDirect()) {
                return false;
            }
        }
        out = segs_[segIdx_].first[pos_++];
        return true;
    }

    bool readU16Direct(std::uint16_t& out)
    {
        std::uint8_t a = 0, b = 0;
        if (!readU8Direct(a) || !readU8Direct(b)) {
            return false;
        }
        out = static_cast<std::uint16_t>(a | (static_cast<std::uint16_t>(b) << 8));
        return true;
    }

    bool readU32Direct(std::uint32_t& out)
    {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            std::uint8_t b = 0;
            if (!readU8Direct(b)) {
                return false;
            }
            v |= static_cast<std::uint32_t>(b) << (8 * i);
        }
        out = v;
        return true;
    }

    bool skipDirect(std::size_t count)
    {
        while (count > 0) {
            if (remainingInSeg() == 0) {
                if (!advanceDirect()) {
                    return false;
                }
            }
            const std::size_t take = std::min(count, remainingInSeg());
            pos_ += take;
            count -= take;
        }
        return true;
    }

    // Reads one character. On entry highByte is the current char mode;
    // it may change when a boundary CONTINUE options byte is consumed.
    // wasHigh reports the mode the character was actually read in.
    bool readChar(bool& highByte, std::uint32_t& value, bool& wasHigh)
    {
        while (true) {
            const std::size_t rem = remainingInSeg();
            if (rem == 0) {
                if (!advanceChars(highByte)) {
                    return false;
                }
                continue;
            }
            if (highByte) {
                if (rem >= 2) {
                    const std::uint8_t* p = segs_[segIdx_].first + pos_;
                    value = static_cast<std::uint32_t>(p[0]) |
                            (static_cast<std::uint32_t>(p[1]) << 8);
                    pos_ += 2;
                    wasHigh = true;
                    return true;
                }
                // rem == 1: split mid-character. The next segment has NO
                // options byte; its first byte completes this character.
                const std::uint8_t lo = segs_[segIdx_].first[pos_];
                if (!advanceDirect()) {
                    return false;
                }
                if (remainingInSeg() < 1) {
                    return false;
                }
                const std::uint8_t hi = segs_[segIdx_].first[pos_++];
                value = static_cast<std::uint32_t>(lo) |
                        (static_cast<std::uint32_t>(hi) << 8);
                wasHigh = true;
                return true;
            }
            value = segs_[segIdx_].first[pos_++];
            wasHigh = false;
            return true;
        }
    }

private:
    std::vector<Span> segs_;
    std::size_t segIdx_ = 0;
    std::size_t pos_ = 0;
};

struct FormatRunInfo {
    std::uint16_t ich = 0;
    std::uint16_t ifnt = 0;
};

struct RichStringData {
    std::vector<std::uint32_t> units; // raw units (2-byte) / CP1252 cps (1-byte)
    std::vector<FormatRunInfo> runs;
};

// Parses an XLUnicodeRichExtendedString (allowRichExt) or a plain
// XLUnicodeString from a segmented reader. Fills `out` incrementally;
// returns false when the segments run out before the string completes
// (callers decide: SST treats that as corrupt, sheet cells tolerate).
bool parseRichString(SegReader& reader, bool allowRichExt, RichStringData& out)
{
    out.units.clear();
    out.runs.clear();
    std::uint16_t cch = 0;
    if (!reader.readU16Direct(cch)) {
        return false;
    }
    std::uint8_t flags = 0;
    if (!reader.readU8Direct(flags)) {
        return cch == 0; // zero-length strings may omit the options byte
    }
    bool highByte = (flags & 0x01) != 0;
    const bool ext = allowRichExt && (flags & 0x04) != 0;
    const bool rich = allowRichExt && (flags & 0x08) != 0;
    std::uint16_t cRun = 0;
    std::int32_t cbExt = 0;
    if (rich && !reader.readU16Direct(cRun)) {
        return false;
    }
    if (ext) {
        std::uint32_t v = 0;
        if (!reader.readU32Direct(v)) {
            return false;
        }
        cbExt = static_cast<std::int32_t>(v);
        if (cbExt < 0) {
            return false;
        }
    }
    out.units.reserve(cch);
    for (std::uint32_t i = 0; i < cch; ++i) {
        std::uint32_t value = 0;
        bool wasHigh = false;
        if (!reader.readChar(highByte, value, wasHigh)) {
            return false;
        }
        out.units.push_back(wasHigh
                                ? value
                                : parsers_detail::windows1252CodePoint(
                                      static_cast<unsigned char>(value)));
    }
    if (rich) {
        out.runs.reserve(cRun);
        for (std::uint32_t i = 0; i < cRun; ++i) {
            FormatRunInfo run;
            if (!reader.readU16Direct(run.ich) || !reader.readU16Direct(run.ifnt)) {
                return false;
            }
            out.runs.push_back(run);
        }
    }
    if (ext && cbExt > 0 && !reader.skipDirect(static_cast<std::size_t>(cbExt))) {
        return false;
    }
    return true;
}

std::string richStringToUtf8(const RichStringData& rich)
{
    std::vector<std::size_t> map;
    const std::vector<std::uint32_t> scalars = unitsToScalars(rich.units, map);
    return scalarsToUtf8(scalars, 0, scalars.size());
}

// ---------------------------------------------------------------------------
// BIFF records over the Workbook stream
// ---------------------------------------------------------------------------

struct BiffRecord {
    std::uint16_t id = 0;
    std::size_t offset = 0; // offset of the record header in the stream
    const std::uint8_t* data = nullptr; // payload
    std::size_t length = 0;
};

bool parseAllRecords(const std::vector<std::uint8_t>& stream,
                     std::vector<BiffRecord>& out, std::string& error)
{
    std::size_t pos = 0;
    while (pos + 4 <= stream.size()) {
        const std::uint16_t id = readU16At(stream.data(), stream.size(), pos);
        const std::uint16_t len = readU16At(stream.data(), stream.size(), pos + 2);
        if (pos + 4 + len > stream.size()) {
            error = "Corrupt .xls record at offset " + std::to_string(pos) +
                    " (record 0x" + [&] {
                        char tmp[8];
                        std::snprintf(tmp, sizeof(tmp), "%04X", id);
                        return std::string(tmp);
                    }() +
                    " extends past end of stream)";
            return false;
        }
        BiffRecord rec;
        rec.id = id;
        rec.offset = pos;
        rec.data = stream.data() + pos + 4;
        rec.length = len;
        out.push_back(rec);
        pos += 4 + len;
    }
    if (pos != stream.size()) {
        // 1-3 trailing bytes: tolerate all-zero padding, else corrupt.
        bool allZero = true;
        for (std::size_t i = pos; i < stream.size(); ++i) {
            allZero = allZero && stream[i] == 0;
        }
        if (!allZero) {
            error = "Corrupt .xls record at offset " + std::to_string(pos) +
                    " (truncated record header)";
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------

// Classic ECMA-376 default indexed palette, indices 0..63 -- kept in sync
// with XlsxParser.cpp's kIndexedPalette (documented there). For BIFF icv
// values 8..63 the icv equals the OOXML index (icv 8 = palette[0] = black
// = ECMA[8]); icv 0..7 built-in constants coincide with ECMA[0..7].
const std::uint32_t kIndexedPalette[64] = {
    0x000000, 0xFFFFFF, 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF, 0x00FFFF,
    0x000000, 0xFFFFFF, 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF, 0x00FFFF,
    0x800000, 0x008000, 0x000080, 0x808000, 0x800080, 0x008080, 0xC0C0C0, 0x808080,
    0x9999FF, 0x993366, 0xFFFFCC, 0xCCFFFF, 0x660066, 0xFF8080, 0x0066CC, 0xCCCCFF,
    0x000080, 0xFF00FF, 0xFFFF00, 0x00FFFF, 0x800080, 0x800000, 0x008080, 0x0000FF,
    0x00CCFF, 0xCCFFFF, 0xCCFFCC, 0xFFFF99, 0x99CCFF, 0xFF99CC, 0xCC99FF, 0xFFCC99,
    0x3366FF, 0x33CCCC, 0x99CC00, 0xFFCC00, 0xFF9900, 0xFF6600, 0x666699, 0x969696,
    0x003366, 0x339966, 0x003300, 0x333300, 0x993300, 0x993366, 0x333399, 0x333333};

struct FontRec {
    std::string name;
    std::uint16_t dyHeight = 0;
    std::uint16_t grbit = 0;
    std::uint16_t icv = 0x7FFF;
    std::uint16_t weight = 400;
    std::uint8_t uls = 0;
    bool isDummy = false; // inserted slot-4 placeholder (FontIndex skip)
};

struct XfRec {
    int fontIdx = 0; // raw ifnt; indexes fonts vector (dummy at 4 aligns it)
    int numFmtId = 0;
    bool isStyle = false; // fStyle bit: cell style XF vs cell XF
    int parentIdx = 0xFFF;
    int alc = 0; // horizontal alignment, HorizAlign value
    int fls = 0; // fill pattern; 1 = solid
    int icvFore = 0x40;
    int icvBack = 0x41;
};

struct SheetBound {
    std::uint32_t offset = 0;
    std::uint8_t state = 0; // hsState: 0 visible, 1 hidden, 2 very hidden
    std::uint8_t dt = 0;    // 0 worksheet, 1 macro sheet, 2 chart sheet
    std::string name;
};

struct WorkbookGlobals {
    std::vector<FontRec> fonts; // file order, dummy inserted at slot 4
    std::vector<RunStyle> fontStyles; // parallel to fonts, built post-palette
    std::vector<XfRec> allXfs;        // every XF record in file order
    std::vector<XfRec> styleXfs;      // fStyle == 1 subset (collected, see report)
    std::vector<XfRec> cellXfs;       // fStyle == 0 subset (collected, see report)
    std::map<int, std::string> customFormats;
    std::map<int, Color> paletteOverride; // icv (8+i) -> color
    std::vector<RichStringData> sst;
    std::vector<SheetBound> sheets;
    std::uint16_t codepage = 0;
    bool date1904 = false;
    bool biff5 = false;

    Color resolveIcv(int v) const
    {
        if (v == 0x7FFF || v == 0x40 || v == 0x4D || v == 0x4F || v == 0x51) {
            return Color{0, 0, 0, 255}; // automatic / window text / chart fg
        }
        if (v == 0x41 || v == 0x4E) {
            return Color{255, 255, 255, 255}; // window / chart background
        }
        if (v >= 8 && v <= 0x3F) {
            const auto it = paletteOverride.find(v);
            if (it != paletteOverride.end()) {
                return it->second;
            }
        }
        if (v >= 0 && v < 64) {
            const std::uint32_t rgb = kIndexedPalette[v];
            return Color{static_cast<std::uint8_t>(rgb >> 16),
                         static_cast<std::uint8_t>(rgb >> 8),
                         static_cast<std::uint8_t>(rgb), 255};
        }
        return Color{0, 0, 0, 255};
    }
};

RunStyle fontRecToStyle(const WorkbookGlobals& g, const FontRec& font)
{
    RunStyle style;
    style.fontFamily = font.name;
    if (font.dyHeight > 0) {
        style.fontSizePt = font.dyHeight / 20.0; // twips -> points
    }
    // Bold: weight >= 700 ([MS-XLS] bls) OR the legacy grbit bit0 used by
    // POI/xlrd writers. Italic bit1, underline bit2/uls, strike bit3.
    style.bold = font.weight >= 700 || (font.grbit & 0x0001) != 0;
    style.italic = (font.grbit & 0x0002) != 0;
    style.underline = font.uls != 0 || (font.grbit & 0x0004) != 0;
    style.strikethrough = (font.grbit & 0x0008) != 0;
    style.color = g.resolveIcv(font.icv);
    return style;
}

const XfRec& resolveXf(const WorkbookGlobals& g, int ixfe)
{
    static const XfRec kDefaultXf;
    if (ixfe >= 0 && ixfe < static_cast<int>(g.allXfs.size())) {
        return g.allXfs[static_cast<std::size_t>(ixfe)];
    }
    return kDefaultXf;
}

RunStyle styleForFontIndex(const WorkbookGlobals& g, int ifnt,
                           const RunStyle& fallback)
{
    if (ifnt >= 0 && ifnt < static_cast<int>(g.fontStyles.size()) &&
        ifnt < static_cast<int>(g.fonts.size()) &&
        !g.fonts[static_cast<std::size_t>(ifnt)].isDummy) {
        return g.fontStyles[static_cast<std::size_t>(ifnt)];
    }
    return fallback;
}

Alignment alignmentForAlc(int alc)
{
    switch (alc) {
    case 2:
        return Alignment::Center;
    case 3:
        return Alignment::Right;
    case 4: // fill
    case 5: // justify
    case 7: // distributed
        return Alignment::Justify;
    default: // 0 general, 1 left, 6 center-across (documented: no spanning)
        return Alignment::Left;
    }
}

std::optional<Color> fillForXf(const WorkbookGlobals& g, const XfRec& xf)
{
    if (xf.fls == 1) { // solid fill: only icvFore is rendered ([MS-XLS] CellXF)
        return g.resolveIcv(xf.icvFore);
    }
    return std::nullopt; // none and patterned fills ignored (documented)
}

void applyXfToCell(const WorkbookGlobals& g, const XfRec& xf, TableCell& cell)
{
    cell.alignment = alignmentForAlc(xf.alc);
    if (const auto fill = fillForXf(g, xf)) {
        cell.fill = *fill;
    }
    // Borders are not parsed in v1; cells keep the table-default border.
}

TableCell buildRichCell(const WorkbookGlobals& g, const XfRec& xf,
                        const RichStringData& rich)
{
    TableCell cell;
    Paragraph para;
    para.alignment = alignmentForAlc(xf.alc);
    const RunStyle base = styleForFontIndex(g, xf.fontIdx, RunStyle{});
    std::vector<std::size_t> unitToScalar;
    const std::vector<std::uint32_t> scalars = unitsToScalars(rich.units, unitToScalar);
    if (rich.runs.empty()) {
        appendRun(para, base, scalarsToUtf8(scalars, 0, scalars.size()));
    } else {
        std::vector<FormatRunInfo> runs = rich.runs;
        std::stable_sort(runs.begin(), runs.end(),
                         [](const FormatRunInfo& a, const FormatRunInfo& b) {
                             return a.ich < b.ich;
                         });
        std::size_t curUnit = 0;
        RunStyle curStyle = base;
        const auto emit = [&](std::size_t fromUnit, std::size_t toUnit) {
            const std::size_t fromScalar =
                fromUnit <= rich.units.size() ? unitToScalar[fromUnit]
                                               : scalars.size();
            const std::size_t toScalar =
                toUnit <= rich.units.size() ? unitToScalar[toUnit] : scalars.size();
            appendRun(para, curStyle, scalarsToUtf8(scalars, fromScalar, toScalar));
        };
        for (const FormatRunInfo& run : runs) {
            const std::size_t runUnit =
                std::min<std::size_t>(run.ich, rich.units.size());
            if (runUnit > curUnit) {
                emit(curUnit, runUnit);
                curUnit = runUnit;
            }
            curStyle = styleForFontIndex(g, run.ifnt, base);
        }
        emit(curUnit, rich.units.size());
    }
    cell.paragraphs.push_back(std::move(para));
    applyXfToCell(g, xf, cell);
    return cell;
}

TableCell buildPlainCell(const WorkbookGlobals& g, const XfRec& xf,
                         const std::string& text)
{
    TableCell cell;
    Paragraph para;
    para.alignment = alignmentForAlc(xf.alc);
    appendRun(para, styleForFontIndex(g, xf.fontIdx, RunStyle{}), text);
    cell.paragraphs.push_back(std::move(para));
    applyXfToCell(g, xf, cell);
    return cell;
}

TableCell buildStyledEmptyCell(const WorkbookGlobals& g, const XfRec& xf)
{
    TableCell cell;
    Paragraph para;
    para.alignment = alignmentForAlc(xf.alc);
    cell.paragraphs.push_back(std::move(para));
    applyXfToCell(g, xf, cell);
    return cell;
}

TableCell buildNumericCell(const WorkbookGlobals& g, const XfRec& xf, double value)
{
    return buildPlainCell(g, xf,
                          formatExcelNumber(value, xf.numFmtId, g.customFormats,
                                            g.date1904));
}

double decodeRK(std::uint32_t rk)
{
    const bool fX100 = (rk & 0x00000001u) != 0;
    const bool fInt = (rk & 0x00000002u) != 0;
    double value = 0.0;
    if (fInt) {
        value = static_cast<double>(static_cast<std::int32_t>(rk) >> 2);
    } else {
        const std::uint64_t bits =
            (static_cast<std::uint64_t>(rk & ~3u) << 32);
        std::memcpy(&value, &bits, sizeof(value));
    }
    if (fX100) {
        value /= 100.0;
    }
    return value;
}

std::string formulaErrorText(std::uint8_t code)
{
    switch (code) {
    case 0x00:
        return "#NULL!";
    case 0x07:
        return "#DIV/0!";
    case 0x0F:
        return "#VALUE!";
    case 0x17:
        return "#REF!";
    case 0x1D:
        return "#NAME?";
    case 0x24:
        return "#NUM!";
    case 0x2A:
        return "#N/A";
    case 0x2B:
        return "#GETTING_DATA";
    default:
        return "#N/A"; // documented fallback for unlisted codes
    }
}

// ---------------------------------------------------------------------------
// Globals substream
// ---------------------------------------------------------------------------

bool parseGlobals(const std::vector<BiffRecord>& records, WorkbookGlobals& g,
                  std::string& error)
{
    if (records.empty() || records[0].id != 0x0809) {
        error = "Not an Excel .xls (missing BOF record in Workbook stream)";
        return false;
    }
    const BiffRecord& bof = records[0];
    const std::uint16_t version = readU16At(bof.data, bof.length, 0);
    if (version == 0x0600) {
        g.biff5 = false;
    } else if (version == 0x0500) {
        // BIFF5-era ("Book" stream): attempted with BIFF8 layouts;
        // string/XF details differ and may garble or error (documented).
        g.biff5 = true;
    } else {
        error = "Unsupported BIFF version " + hexU16(version) +
                " in .xls (only BIFF8 0x0600 is supported; 0x0500 is attempted)";
        return false;
    }

    bool sawEof = false;
    for (std::size_t i = 1; i < records.size(); ++i) {
        const BiffRecord& rec = records[i];
        const std::uint8_t* p = rec.data;
        const std::size_t len = rec.length;
        switch (rec.id) {
        case 0x000A: // EOF: end of globals substream
            sawEof = true;
            break;
        case 0x0042: // CODEPAGE
            g.codepage = readU16At(p, len, 0);
            break;
        case 0x0022: // DATE1904
            g.date1904 = readU16At(p, len, 0) != 0;
            break;
        case 0x002F: // FILEPASS: encrypted workbook
            error = "Encrypted .xls not supported";
            return false;
        case 0x0031: { // FONT
            if (g.fonts.size() == 4) {
                FontRec dummy; // FontIndex 4 does not exist ([MS-XLS])
                dummy.isDummy = true;
                dummy.name = "Dummy Font";
                g.fonts.push_back(std::move(dummy));
            }
            FontRec font;
            font.dyHeight = readU16At(p, len, 0);
            font.grbit = readU16At(p, len, 2);
            font.icv = readU16At(p, len, 4);
            font.weight = readU16At(p, len, 6);
            font.uls = len > 10 ? p[10] : 0;
            if (len > 14) {
                font.name = decodeLengthPrefixedString(p + 14, len - 14, false);
            }
            g.fonts.push_back(std::move(font));
            break;
        }
        case 0x041E: { // FORMAT: ifmt u16 + XLUnicodeString
            if (len >= 2) {
                const std::uint16_t ifmt = readU16At(p, len, 0);
                g.customFormats[ifmt] =
                    decodeLengthPrefixedString(p + 2, len - 2, true);
            }
            break;
        }
        case 0x00E0: { // XF
            XfRec xf;
            xf.fontIdx = readU16At(p, len, 0);
            xf.numFmtId = readU16At(p, len, 2);
            const std::uint16_t opt = readU16At(p, len, 4);
            xf.isStyle = (opt & 0x0004) != 0;
            xf.parentIdx = (opt >> 4) & 0x0FFF;
            if (len > 6) {
                xf.alc = p[6] & 0x07;
            }
            if (len >= 20) {
                const std::uint32_t word14 = readU32At(p, len, 14);
                xf.fls = static_cast<int>((word14 >> 26) & 0x3F);
                const std::uint16_t fillWord = readU16At(p, len, 18);
                xf.icvFore = fillWord & 0x7F;
                xf.icvBack = (fillWord >> 7) & 0x7F;
            }
            g.allXfs.push_back(xf);
            if (xf.isStyle) {
                g.styleXfs.push_back(xf);
            } else {
                g.cellXfs.push_back(xf);
            }
            break;
        }
        case 0x0092: { // PALETTE: ccEntries u16 + (r,g,b,reserved)*n
            if (len >= 2) {
                const std::uint16_t cc = readU16At(p, len, 0);
                for (std::uint32_t k = 0; k < cc; ++k) {
                    const std::size_t off = 2 + static_cast<std::size_t>(k) * 4;
                    if (off + 4 > len) {
                        break;
                    }
                    g.paletteOverride[static_cast<int>(8 + k)] =
                        Color{p[off], p[off + 1], p[off + 2], 255};
                }
            }
            break;
        }
        case 0x0085: { // BOUNDSHEET8
            if (len >= 6) {
                SheetBound sheet;
                sheet.offset = readU32At(p, len, 0);
                sheet.state = p[4];
                sheet.dt = p[5];
                sheet.name = len > 6
                                 ? decodeLengthPrefixedString(p + 6, len - 6, false)
                                 : std::string();
                g.sheets.push_back(std::move(sheet));
            }
            break;
        }
        case 0x00FC: { // SST + CONTINUEs
            std::vector<SegReader::Span> segs;
            segs.emplace_back(p, len);
            std::size_t j = i + 1;
            while (j < records.size() && records[j].id == 0x003C) {
                segs.emplace_back(records[j].data, records[j].length);
                ++j;
            }
            SegReader reader(segs);
            std::uint32_t cstTotal = 0, cstUnique = 0;
            if (!reader.readU32Direct(cstTotal) || !reader.readU32Direct(cstUnique)) {
                error = "Corrupt .xls SST at offset " + std::to_string(rec.offset) +
                        " (truncated header)";
                return false;
            }
            (void)cstTotal;
            g.sst.clear();
            if (cstUnique <= 1000000u) {
                g.sst.reserve(cstUnique);
            }
            for (std::uint32_t s = 0; s < cstUnique; ++s) {
                RichStringData str;
                if (!parseRichString(reader, true, str)) {
                    error = "Corrupt .xls SST at offset " +
                            std::to_string(rec.offset) + " (string " +
                            std::to_string(s) + " truncated)";
                    return false;
                }
                g.sst.push_back(std::move(str));
            }
            i = j - 1; // loop increment lands on the first non-CONTINUE
            break;
        }
        default:
            break; // STYLE and everything else: ignored (documented)
        }
        if (sawEof) {
            break;
        }
    }
    if (!sawEof) {
        error = "Corrupt .xls (Workbook globals substream has no EOF record)";
        return false;
    }
    if (g.sheets.empty()) {
        error = "Not an Excel .xls (no BoundSheet records)";
        return false;
    }
    // Fonts convert after the whole globals pass so a PALETTE record
    // appearing after FONT records is still honored (palette_epilogue
    // ordering in xlrd; in practice PALETTE precedes SST).
    g.fontStyles.clear();
    g.fontStyles.reserve(g.fonts.size());
    for (const FontRec& font : g.fonts) {
        g.fontStyles.push_back(font.isDummy ? RunStyle{} : fontRecToStyle(g, font));
    }
    return true;
}

// ---------------------------------------------------------------------------
// One worksheet substream -> one Section
// ---------------------------------------------------------------------------

struct MergeRange {
    int r1 = 0, r2 = 0, c1 = 0, c2 = 0; // 0-based, normalized
};

struct ColInfoRec {
    double widthChars = 0.0;
    bool customWidth = false; // fUserSet
    bool hidden = false;
};

bool parseSheet(const std::vector<BiffRecord>& records, std::size_t beginIdx,
                const WorkbookGlobals& g, const ConversionContext& ctx,
                Section& outSection, std::string& error)
{
    Section section;
    std::map<std::pair<int, int>, TableCell> cells; // (row0, col0)
    std::set<int> hiddenRows;
    std::set<int> hiddenCols;
    std::map<int, ColInfoRec> colInfos;
    std::vector<MergeRange> merges;
    std::vector<MergeRange> hyperlinkRanges;
    double defColWidthChars = 10.0; // task default when no DEF_COLWIDTH
    bool haveDefColWidth = false;
    std::optional<std::uint16_t> paperSize;
    bool landscape = false;
    bool havePageSetup = false;

    struct PendingString {
        int row = 0, col = 0;
        RunStyle baseStyle;
    };
    std::optional<PendingString> pendingString;

    const auto addCell = [&](int row, int col, TableCell&& cell) {
        if (row < 0 || row > 65535 || col < 0 || col > 255) {
            return; // BIFF8 grid bounds (documented clamp)
        }
        cells[{row, col}] = std::move(cell);
    };

    // Records are [BOF ... EOF]; endIdx is the EOF record index.
    std::size_t endIdx = beginIdx;
    bool foundEof = false;
    for (std::size_t k = beginIdx; k < records.size(); ++k) {
        endIdx = k;
        if (records[k].id == 0x000A) {
            foundEof = true;
            break;
        }
    }
    if (!foundEof) {
        error = "Corrupt .xls sheet substream at offset " +
                std::to_string(records[beginIdx].offset) + " (no EOF record)";
        return false;
    }

    for (std::size_t ri = beginIdx + 1; ri < endIdx; ++ri) {
        if ((ri & 1023) == beginIdx % 1024 && ctx.isCancelled()) {
            error = "Cancelled";
            return false;
        }
        const BiffRecord& rec = records[ri];
        const std::uint8_t* p = rec.data;
        const std::size_t len = rec.length;

        // Collects this record's payload (from `skip` bytes in) plus any
        // immediately following CONTINUE payloads, and advances ri past
        // them. Used by LABEL/RSTRING/STRING (long cell strings).
        const auto gatherSegments = [&](std::size_t skip) {
            std::vector<SegReader::Span> segs;
            if (skip < len) {
                segs.emplace_back(p + skip, len - skip);
            } else {
                segs.emplace_back(p, 0);
            }
            std::size_t j = ri + 1;
            while (j < endIdx && records[j].id == 0x003C) {
                segs.emplace_back(records[j].data, records[j].length);
                ++j;
            }
            ri = j - 1;
            return segs;
        };

        switch (rec.id) {
        case 0x00A1: { // PAGESETUP (34 bytes; see header comment)
            if (len >= 12) {
                paperSize = readU16At(p, len, 0);
                const std::uint16_t options = readU16At(p, len, 10);
                const bool portrait = (options & 0x0002) != 0;
                const bool noOrientation = (options & 0x0040) != 0;
                landscape = !portrait && !noOrientation;
                havePageSetup = true;
            }
            break;
        }
        case 0x00B6: { // MARGIN: doubles L, R, T, B (H, F ignored)
            if (len >= 32) {
                const double l = readDoubleAt(p, len, 0);
                const double r = readDoubleAt(p, len, 8);
                const double t = readDoubleAt(p, len, 16);
                const double b = readDoubleAt(p, len, 24);
                if (std::isfinite(l)) section.page.marginLeftPt = l * 72.0;
                if (std::isfinite(r)) section.page.marginRightPt = r * 72.0;
                if (std::isfinite(t)) section.page.marginTopPt = t * 72.0;
                if (std::isfinite(b)) section.page.marginBottomPt = b * 72.0;
            }
            break;
        }
        case 0x0026: // LEFTMARGIN (single double; POI/LibreOffice style)
            if (len >= 8 && std::isfinite(readDoubleAt(p, len, 0))) {
                section.page.marginLeftPt = readDoubleAt(p, len, 0) * 72.0;
            }
            break;
        case 0x0027:
            if (len >= 8 && std::isfinite(readDoubleAt(p, len, 0))) {
                section.page.marginRightPt = readDoubleAt(p, len, 0) * 72.0;
            }
            break;
        case 0x0028:
            if (len >= 8 && std::isfinite(readDoubleAt(p, len, 0))) {
                section.page.marginTopPt = readDoubleAt(p, len, 0) * 72.0;
            }
            break;
        case 0x0029:
            if (len >= 8 && std::isfinite(readDoubleAt(p, len, 0))) {
                section.page.marginBottomPt = readDoubleAt(p, len, 0) * 72.0;
            }
            break;
        case 0x0055: // DEFCOLWIDTH: width in 1/256 char units
            if (len >= 2) {
                defColWidthChars = readU16At(p, len, 0) / 256.0;
                haveDefColWidth = true;
            }
            break;
        case 0x007D: { // COLINFO
            if (len >= 10) {
                const int firstCol = readU16At(p, len, 0);
                const int lastCol = std::min(static_cast<int>(readU16At(p, len, 2)), 255);
                const double widthChars = readU16At(p, len, 4) / 256.0;
                const std::uint16_t flags = readU16At(p, len, 8);
                ColInfoRec info;
                info.widthChars = widthChars;
                info.customWidth = (flags & 0x0002) != 0; // fUserSet
                info.hidden = (flags & 0x0001) != 0;      // fHidden
                for (int c = firstCol; c <= lastCol; ++c) {
                    if (c < 0) continue;
                    colInfos[c] = info;
                    if (info.hidden) {
                        hiddenCols.insert(c);
                    } else {
                        hiddenCols.erase(c);
                    }
                }
            }
            break;
        }
        case 0x0208: { // ROW: hidden = fDyZero, byte @12 bit5
            if (len >= 13) {
                const int rw = readU16At(p, len, 0);
                if ((p[12] & 0x20) != 0) {
                    hiddenRows.insert(rw);
                }
            }
            break;
        }
        case 0x00E5: { // MERGEDCELLS
            if (len >= 2) {
                const std::uint16_t cmcs = readU16At(p, len, 0);
                for (std::uint32_t k = 0; k < cmcs; ++k) {
                    const std::size_t off = 2 + static_cast<std::size_t>(k) * 8;
                    if (off + 8 > len) {
                        break;
                    }
                    MergeRange m;
                    m.r1 = std::min(static_cast<int>(readU16At(p, len, off)), 65535);
                    m.r2 = std::min(static_cast<int>(readU16At(p, len, off + 2)), 65535);
                    m.c1 = std::min(static_cast<int>(readU16At(p, len, off + 4)), 255);
                    m.c2 = std::min(static_cast<int>(readU16At(p, len, off + 6)), 255);
                    if (m.r2 < m.r1) std::swap(m.r1, m.r2);
                    if (m.c2 < m.c1) std::swap(m.c1, m.c2);
                    merges.push_back(m);
                }
            }
            break;
        }
        case 0x01B8: { // HYPERLINK: CellRange prefix only (target not parsed)
            if (len >= 8) {
                MergeRange m;
                m.r1 = std::min(static_cast<int>(readU16At(p, len, 0)), 65535);
                m.r2 = std::min(static_cast<int>(readU16At(p, len, 2)), 65535);
                m.c1 = std::min(static_cast<int>(readU16At(p, len, 4)), 255);
                m.c2 = std::min(static_cast<int>(readU16At(p, len, 6)), 255);
                if (m.r2 < m.r1) std::swap(m.r1, m.r2);
                if (m.c2 < m.c1) std::swap(m.c1, m.c2);
                hyperlinkRanges.push_back(m);
            }
            break;
        }
        case 0x0203: // NUMBER
            if (len >= 14) {
                const int row = readU16At(p, len, 0);
                const int col = readU16At(p, len, 2);
                const XfRec& xf = resolveXf(g, readU16At(p, len, 4));
                addCell(row, col, buildNumericCell(g, xf, readDoubleAt(p, len, 6)));
            }
            break;
        case 0x027E: // RK
            if (len >= 10) {
                const int row = readU16At(p, len, 0);
                const int col = readU16At(p, len, 2);
                const XfRec& xf = resolveXf(g, readU16At(p, len, 4));
                addCell(row, col,
                        buildNumericCell(g, xf, decodeRK(readU32At(p, len, 6))));
            }
            break;
        case 0x00BD: { // MULRK
            if (len >= 6) {
                const int row = readU16At(p, len, 0);
                const int colFirst = readU16At(p, len, 2);
                const int colLast = readU16At(p, len, len - 2);
                const std::size_t count = (len - 6) / 6;
                for (std::size_t k = 0; k < count; ++k) {
                    const int col = colFirst + static_cast<int>(k);
                    if (col > colLast) {
                        break;
                    }
                    const int xfIdx = readU16At(p, len, 4 + k * 6);
                    const std::uint32_t rk = readU32At(p, len, 6 + k * 6);
                    addCell(row, col,
                            buildNumericCell(g, resolveXf(g, xfIdx), decodeRK(rk)));
                }
            }
            break;
        }
        case 0x00BE: { // MULBLANK
            if (len >= 6) {
                const int row = readU16At(p, len, 0);
                const int colFirst = readU16At(p, len, 2);
                const int colLast = readU16At(p, len, len - 2);
                const std::size_t count = (len - 6) / 2;
                for (std::size_t k = 0; k < count; ++k) {
                    const int col = colFirst + static_cast<int>(k);
                    if (col > colLast) {
                        break;
                    }
                    addCell(row, col,
                            buildStyledEmptyCell(g, resolveXf(g, readU16At(p, len, 4 + k * 2))));
                }
            }
            break;
        }
        case 0x00FD: // LABELSST
            if (len >= 10) {
                const int row = readU16At(p, len, 0);
                const int col = readU16At(p, len, 2);
                const XfRec& xf = resolveXf(g, readU16At(p, len, 4));
                const std::uint32_t sstIdx = readU32At(p, len, 6);
                if (sstIdx < g.sst.size()) {
                    addCell(row, col, buildRichCell(g, xf, g.sst[sstIdx]));
                } else {
                    addCell(row, col, buildStyledEmptyCell(g, xf));
                }
            }
            break;
        case 0x0204: { // LABEL (XLUnicodeString direct text)
            if (len >= 6) {
                const int row = readU16At(p, len, 0);
                const int col = readU16At(p, len, 2);
                const XfRec& xf = resolveXf(g, readU16At(p, len, 4));
                SegReader reader(gatherSegments(6));
                RichStringData str;
                parseRichString(reader, false, str); // tolerant of truncation
                addCell(row, col, buildPlainCell(g, xf, richStringToUtf8(str)));
            }
            break;
        }
        case 0x00D6: { // RSTRING (cell-local rich string)
            if (len >= 6) {
                const int row = readU16At(p, len, 0);
                const int col = readU16At(p, len, 2);
                const XfRec& xf = resolveXf(g, readU16At(p, len, 4));
                SegReader reader(gatherSegments(6));
                RichStringData str;
                parseRichString(reader, true, str); // tolerant of truncation
                addCell(row, col, buildRichCell(g, xf, str));
            }
            break;
        }
        case 0x0006: { // FORMULA (cached result only; formula bytes ignored)
            if (len >= 14) {
                const int row = readU16At(p, len, 0);
                const int col = readU16At(p, len, 2);
                const XfRec& xf = resolveXf(g, readU16At(p, len, 4));
                const bool marker = p[12] == 0xFF && p[13] == 0xFF;
                if (marker && p[6] == 0x00) {
                    // String result follows in the next STRING record.
                    PendingString pending;
                    pending.row = row;
                    pending.col = col;
                    pending.baseStyle = styleForFontIndex(g, xf.fontIdx, RunStyle{});
                    pendingString = pending;
                    addCell(row, col, buildStyledEmptyCell(g, xf));
                } else if (marker && p[6] == 0x01) {
                    addCell(row, col,
                            buildPlainCell(g, xf, p[8] != 0 ? "TRUE" : "FALSE"));
                } else if (marker && p[6] == 0x02) {
                    addCell(row, col, buildPlainCell(g, xf, formulaErrorText(p[8])));
                } else {
                    addCell(row, col,
                            buildNumericCell(g, xf, readDoubleAt(p, len, 6)));
                }
            }
            break;
        }
        case 0x0207: { // STRING (formula string result)
            SegReader reader(gatherSegments(0));
            RichStringData str;
            parseRichString(reader, false, str); // tolerant of truncation
            if (pendingString.has_value()) {
                const auto key = std::make_pair(pendingString->row, pendingString->col);
                const auto it = cells.find(key);
                if (it != cells.end() && !it->second.paragraphs.empty()) {
                    Paragraph& para = it->second.paragraphs[0];
                    para.runs.clear();
                    appendRun(para, pendingString->baseStyle, richStringToUtf8(str));
                }
                pendingString.reset();
            }
            break;
        }
        case 0x0205: // BOOLERR
            if (len >= 8) {
                const int row = readU16At(p, len, 0);
                const int col = readU16At(p, len, 2);
                const XfRec& xf = resolveXf(g, readU16At(p, len, 4));
                const std::string text = p[7] != 0 ? formulaErrorText(p[6])
                                                   : (p[6] != 0 ? "TRUE" : "FALSE");
                addCell(row, col, buildPlainCell(g, xf, text));
            }
            break;
        case 0x00C1: // BLANK (styled empty)
            if (len >= 6) {
                const int row = readU16At(p, len, 0);
                const int col = readU16At(p, len, 2);
                addCell(row, col,
                        buildStyledEmptyCell(g, resolveXf(g, readU16At(p, len, 4))));
            }
            break;
        case 0x0200: // DIMENSION: ignored (extent computed from cells)
        case 0x003C: // stray CONTINUE (handled by gathering above): ignored
        default:
            break;
        }
    }
    if (ctx.isCancelled()) {
        error = "Cancelled";
        return false;
    }
    (void)haveDefColWidth;

    // Page setup is applied once (paper kind + orientation swap).
    if (havePageSetup && paperSize.has_value()) {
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
            break; // 0 / unknown sizes keep the A4 default
        }
        if (landscape) {
            std::swap(section.page.widthPt, section.page.heightPt);
        }
        // fitToPage / fitWidth / fitHeight / scale are ignored (documented).
    }

    // Hyperlinks: underline + 0563C1 on runs of covered cells (basic;
    // the target URL is not parsed, documented).
    if (!hyperlinkRanges.empty()) {
        for (auto& kv : cells) {
            const int r = kv.first.first;
            const int c = kv.first.second;
            bool linked = false;
            for (const MergeRange& range : hyperlinkRanges) {
                if (r >= range.r1 && r <= range.r2 && c >= range.c1 && c <= range.c2) {
                    linked = true;
                    break;
                }
            }
            if (linked) {
                for (Paragraph& para : kv.second.paragraphs) {
                    for (TextRun& run : para.runs) {
                        run.style.underline = true;
                        run.style.color = Color{5, 99, 193, 255}; // 0563C1
                    }
                }
            }
        }
    }

    // Merged cells (mirror of XlsxParser): covered slots are omitted,
    // the visible top-left becomes the anchor.
    struct MergeInfo {
        int anchorRow = 0;
        int anchorCol = 0;
        int colspan = 1;
        int rowspan = 1;
    };
    std::map<std::pair<int, int>, MergeInfo> mergesByAnchor;
    std::set<std::pair<int, int>> covered;
    bool anyMerge = false;
    int maxRowOrig = -1;
    int maxColOrig = -1;
    for (const auto& kv : cells) {
        maxRowOrig = std::max(maxRowOrig, kv.first.first);
        maxColOrig = std::max(maxColOrig, kv.first.second);
    }
    for (const MergeRange& range : merges) {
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
        const std::pair<int, int> origTop{range.r1, range.c1};
        const std::pair<int, int> anchor{info.anchorRow, info.anchorCol};
        if (anchor != origTop && cells.find(anchor) == cells.end() &&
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

    if ((!cells.empty() || anyMerge) && maxRowOrig >= 0 && maxColOrig >= 0) {
        Table table;
        table.hasHeaderRow = false; // Excel has no inherent header row
        std::vector<int> visibleRows;
        std::vector<int> visibleCols;
        for (int r = 0; r <= maxRowOrig; ++r) {
            if (hiddenRows.count(r) == 0) visibleRows.push_back(r);
        }
        for (int c = 0; c <= maxColOrig; ++c) {
            if (hiddenCols.count(c) == 0) visibleCols.push_back(c);
        }
        if (!visibleRows.empty() && !visibleCols.empty()) {
            const auto widthPtFromChars = [](double chars) {
                const double ch = std::max(chars, 0.0);
                return (ch * 7.0 + 5.0) * 0.75; // MDW 7px approximation
            };
            bool anyCustomWidth = false;
            for (int c : visibleCols) {
                const auto it = colInfos.find(c);
                if (it != colInfos.end() && it->second.customWidth) {
                    anyCustomWidth = true;
                }
            }
            if (anyCustomWidth) {
                for (int c : visibleCols) {
                    const auto it = colInfos.find(c);
                    if (it != colInfos.end() && it->second.customWidth) {
                        table.columnWidthsPt.push_back(
                            widthPtFromChars(it->second.widthChars));
                    } else {
                        table.columnWidthsPt.push_back(
                            widthPtFromChars(defColWidthChars));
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
                        cell = cellIt->second;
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
    }
    // Drawing/chart/pivot records are not parsed in v1 (documented):
    // a worksheet yields at most the one Table block above.

    outSection = std::move(section);
    return true;
}

} // namespace

ConvertResult XlsParser::parse(const std::string& inputPath, Document& out,
                               const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    OleCompoundFile ole;
    std::string oleError;
    if (!ole.openFile(inputPath, oleError)) {
        return ConvertResult{
            false, oleError.empty() ? ("Cannot open input file: " + inputPath)
                                     : oleError};
    }

    std::vector<std::uint8_t> stream;
    if (ole.hasStream("Workbook")) {
        if (!ole.readStream("Workbook", stream, oleError)) {
            return ConvertResult{false, oleError};
        }
    } else if (ole.hasStream("Book")) {
        // BIFF5-era stream name: attempt the parse with BIFF8 layouts;
        // BIFF5 string/XF differences may garble cells or error clearly
        // (documented limitation).
        if (!ole.readStream("Book", stream, oleError)) {
            return ConvertResult{false, oleError};
        }
    } else {
        return ConvertResult{
            false, "Not an Excel .xls (missing Workbook stream): " + inputPath};
    }

    std::vector<BiffRecord> records;
    std::string error;
    if (!parseAllRecords(stream, records, error)) {
        return ConvertResult{false, error};
    }
    if (records.empty()) {
        return ConvertResult{false, "Corrupt .xls (empty Workbook stream): " +
                                         inputPath};
    }

    WorkbookGlobals globals;
    if (!parseGlobals(records, globals, error)) {
        return ConvertResult{false, error};
    }
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    Document doc;
    for (const SheetBound& sheet : globals.sheets) {
        if (ctx.isCancelled()) {
            return ConvertResult{false, "Cancelled"};
        }
        // Sheets are parsed in BoundSheet order, hidden ones included
        // (state 1/2 documented choice), chart/macro sheets included
        // too (they simply yield no cell records -> empty section).
        std::size_t beginIdx = records.size();
        for (std::size_t i = 0; i < records.size(); ++i) {
            if (records[i].offset == sheet.offset) {
                beginIdx = i;
                break;
            }
        }
        if (beginIdx >= records.size()) {
            return ConvertResult{false,
                                 "Corrupt .xls (sheet '" + sheet.name +
                                     "' offset " + std::to_string(sheet.offset) +
                                     " is not at a record boundary): " + inputPath};
        }
        if (records[beginIdx].id != 0x0809) {
            return ConvertResult{false,
                                 "Corrupt .xls (sheet '" + sheet.name +
                                     "' does not start with a BOF record): " +
                                     inputPath};
        }
        Section section;
        if (!parseSheet(records, beginIdx, globals, ctx, section, error)) {
            return ConvertResult{false, error};
        }
        doc.sections.push_back(std::move(section));
    }
    if (doc.sections.empty()) {
        doc.sections.push_back(Section{});
    }
    // SummaryInformation metadata is not read in v1 (documented);
    // the title falls back to the file stem, as in the other parsers.
    doc.title = std::filesystem::path(inputPath).stem().string();

    {
        ConversionJob job;
        job.inputPath = inputPath;
        job.progress = 1.0;
        ctx.report(job);
    }

    out = std::move(doc);
    return ConvertResult{true, ""};
}

} // namespace fc
