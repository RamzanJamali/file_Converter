#include "parsers/DocParser.hpp"

#include "parsers/TextDecode.hpp"
#include "util/OleCompoundFile.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace fc {

namespace {

// ---------------------------------------------------------------------------
// MS-DOC FIB layout (verified against [MS-DOC] Fib / FibBase / FibRgLw97 /
// FibRgFcLcb97 and against real POI Word97 files; see phase4-report).
//
// FibBase (32 B):   wIdent @0 (0xA5EC), nFib @2, flags @10 (u16):
//                   bit2 fComplex, bit8 fEncrypted, bit9 fWhichTblStm.
// csw (u16 @32) = 0x000E, fibRgW97 @34 (28 B),
// cslw (u16 @62) = 0x0016, fibRgLw97 @64 (22 u32s):
//                   idx0 cbMac @64, idx3 ccpText @76, idx4 ccpFtn @80,
//                   idx5 ccpHdd @84, idx7 ccpAtn @92, idx8 ccpEdn @96.
// cbRgFcLcb (u16 @152), fibRgFcLcbBlob @154 (pairs of u32 fc/lcb):
//                   fcClx field idx66 @418, lcbClx idx67 @422;
//                   fcPlcfHdd idx22 @242, lcbPlcfHdd idx23 @246.
// ---------------------------------------------------------------------------
constexpr std::size_t kFibFlagsOff = 10;
constexpr std::size_t kFibCswOff = 32;
constexpr std::size_t kFibCslwOff = 62;
constexpr std::size_t kFibRgLwOff = 64;
constexpr std::size_t kFibCbRgFcLcbOff = 152;
constexpr std::size_t kFibRgFcLcbBlobOff = 154;
constexpr std::size_t kFibFcClxOff = kFibRgFcLcbBlobOff + 66 * 4; // 418
constexpr std::size_t kFibLcbClxOff = kFibFcClxOff + 4;           // 422
constexpr std::size_t kFibFcPlcfHddOff = kFibRgFcLcbBlobOff + 22 * 4; // 242
constexpr std::size_t kFibLcbPlcfHddOff = kFibFcPlcfHddOff + 4;       // 246
// [MS-DOC] FibRgFcLcb97 pair indices (each pair = fc u32, lcb u32 in the
// Table stream): fcStshf idx2/3, fcPlcfBteChpx idx24/25,
// fcPlcfBtePapx idx26/27, fcSttbfFfn idx30/31. Order verified against the
// FibRgFcLcb97 field list and real_sample.doc (see phase4-report 4A2b).
constexpr std::size_t kFibFcStshfOff = kFibRgFcLcbBlobOff + 2 * 4;       // 162
constexpr std::size_t kFibLcbStshfOff = kFibFcStshfOff + 4;              // 166
constexpr std::size_t kFibFcPlcfBteChpxOff = kFibRgFcLcbBlobOff + 24 * 4; // 250
constexpr std::size_t kFibLcbPlcfBteChpxOff = kFibFcPlcfBteChpxOff + 4;   // 254
constexpr std::size_t kFibFcPlcfBtePapxOff = kFibRgFcLcbBlobOff + 26 * 4; // 258
constexpr std::size_t kFibLcbPlcfBtePapxOff = kFibFcPlcfBtePapxOff + 4;   // 262
constexpr std::size_t kFibFcSttbfFfnOff = kFibRgFcLcbBlobOff + 30 * 4;   // 274
constexpr std::size_t kFibLcbSttbfFfnOff = kFibFcSttbfFfnOff + 4;        // 278

// cbRgFcLcb must at least cover the fcClx/lcbClx pair (field idx 67).
constexpr std::uint32_t kMinCbRgFcLcb = 68;
// Sanity cap on decoded character positions (pieces are bounds-checked
// against the stream first; this only guards absurd piece tables).
constexpr std::uint64_t kMaxStoryCps = 100000000ULL;

std::uint16_t readU16(const std::vector<std::uint8_t>& buf, std::size_t off)
{
    return static_cast<std::uint16_t>(buf[off] |
                                      (static_cast<std::uint16_t>(buf[off + 1]) << 8));
}

std::uint32_t readU32(const std::vector<std::uint8_t>& buf, std::size_t off)
{
    return static_cast<std::uint32_t>(buf[off]) |
           (static_cast<std::uint32_t>(buf[off + 1]) << 8) |
           (static_cast<std::uint32_t>(buf[off + 2]) << 16) |
           (static_cast<std::uint32_t>(buf[off + 3]) << 24);
}

std::int32_t readI32(const std::vector<std::uint8_t>& buf, std::size_t off)
{
    return static_cast<std::int32_t>(readU32(buf, off));
}

std::string hexU16(std::uint16_t v)
{
    char tmp[8];
    std::snprintf(tmp, sizeof(tmp), "0x%04X", v);
    return tmp;
}

// --- FKP formatting state (Phase 4A2b) -------------------------------------
// One CharFmtState per story CP holding the *effective* direct formatting
// from CHPX (defaults = unset). Sprm application overwrites only the fields
// a grpprl specifies, mirroring Word's delta model; a run whose grpprl
// specifies nothing new therefore keeps the defaults (11pt, no font name,
// black) at flush time, which is exactly the pre-4A2b behavior.
struct CharFmtState {
    bool bold = false;
    bool italic = false;
    bool underline = false;
    bool strikethrough = false;
    bool hasSize = false;
    double sizePt = 11.0;
    int fontIdx = -1; // index into SttbfFfn font names; -1 = unset
    bool hasColor = false;
    Color color{0, 0, 0, 255};
    bool operator==(const CharFmtState&) const = default;
};

// Paragraph formatting resolved at PAPX build time (heading level already
// mapped through the style tables), keyed by the CP of the paragraph/cell
// terminating mark (0x0D / 0x07).
struct ParaFmtResolved {
    int headingLevel = 0; // 0 = body, 1..6 headings
    bool hasAlignment = false;
    Alignment alignment = Alignment::Left;
    bool hasSpaceBefore = false;
    double spaceBeforePt = 0;
    bool hasSpaceAfter = false;
    double spaceAfterPt = 0;
};

// Decoded piece geometry for FC<->CP conversion. byteStart is the plain
// WordDocument-stream byte offset of the piece's first character:
// uncompressed fc30, compressed fc30/2 (bits above 30 masked, as in the
// existing piece decoder).
struct PieceInfo {
    std::uint32_t cpBegin = 0;
    std::uint32_t cpEnd = 0;
    std::uint64_t byteStart = 0;
    bool compressed = false;
};

struct ParaSeg {
    std::vector<TextRun> runs;
    ParaFmtResolved fmt;
};

Paragraph makeParagraphFromSeg(const ParaSeg& seg)
{
    Paragraph p;
    if (seg.runs.empty()) {
        TextRun run; // single default-styled empty run, as in 4A2
        p.runs.push_back(std::move(run));
    } else {
        p.runs = seg.runs;
    }
    p.headingLevel = seg.fmt.headingLevel;
    if (seg.fmt.hasAlignment) {
        p.alignment = seg.fmt.alignment;
    }
    if (seg.fmt.hasSpaceBefore) {
        p.spaceBeforePt = seg.fmt.spaceBeforePt;
    }
    if (seg.fmt.hasSpaceAfter) {
        p.spaceAfterPt = seg.fmt.spaceAfterPt;
    }
    return p;
}

TableCell makeCellFromSegs(const std::vector<ParaSeg>& segs)
{
    TableCell cell;
    for (const ParaSeg& s : segs) {
        cell.paragraphs.push_back(makeParagraphFromSeg(s));
    }
    if (cell.paragraphs.empty()) {
        ParaSeg empty;
        cell.paragraphs.push_back(makeParagraphFromSeg(empty));
    }
    return cell;
}

RunStyle effectiveStyle(const CharFmtState& fmt,
                        const std::vector<std::string>* fontNames)
{
    RunStyle rs;
    if (fmt.fontIdx >= 0 && fontNames != nullptr &&
        static_cast<std::size_t>(fmt.fontIdx) < fontNames->size()) {
        rs.fontFamily = (*fontNames)[static_cast<std::size_t>(fmt.fontIdx)];
    }
    rs.fontSizePt = fmt.hasSize ? fmt.sizePt : 11.0;
    rs.bold = fmt.bold;
    rs.italic = fmt.italic;
    rs.underline = fmt.underline;
    rs.strikethrough = fmt.strikethrough;
    rs.color = fmt.hasColor ? fmt.color : Color{0, 0, 0, 255};
    return rs;
}

bool sameStyle(const RunStyle& a, const RunStyle& b)
{
    return a.fontFamily == b.fontFamily &&
           std::fabs(a.fontSizePt - b.fontSizePt) < 1e-9 && a.bold == b.bold &&
           a.italic == b.italic && a.underline == b.underline &&
           a.strikethrough == b.strikethrough && a.color == b.color;
}

// Sprm operand size from spra (bits13-15 of the sprm word, [MS-DOC] Sprm):
// 0/1 -> 1 byte, 2/4/5 -> 2 bytes, 3 -> 4 bytes, 7 -> 3 bytes,
// 6 -> variable (first operand byte is the length of the rest; the two
// documented exceptions sprmTDefTable/sprmPChgTabs do not occur in the
// char/para subsets applied here and simply get skipped by that rule).
bool sprmOperandLen(std::uint16_t sprm, const std::uint8_t* data,
                    std::size_t len, std::size_t pos, std::size_t& opLen)
{
    (void)sprm;
    const unsigned spra = (sprm >> 13) & 7u;
    switch (spra) {
    case 0:
    case 1:
        opLen = 1;
        break;
    case 2:
    case 4:
    case 5:
        opLen = 2;
        break;
    case 3:
        opLen = 4;
        break;
    case 7:
        opLen = 3;
        break;
    case 6:
        if (pos >= len) {
            return false; // missing length byte
        }
        opLen = data[pos]; // caller accounts for the length byte itself
        return true;
    default:
        opLen = 0;
        break;
    }
    return pos + opLen <= len;
}

std::uint16_t operandU16(const std::uint8_t* p)
{
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

// [MS-DOC] ToggleOperand: 0=off, 1=on, 0x80=match style, 0x81=opposite of
// style. Style character properties are not resolved in this phase (see
// Limitations), so 0x80 is treated as the (normal-style) default false and
// 0x81 as true; any other non-zero value is treated as on (task rule).
bool toggleValue(std::uint8_t v)
{
    return v != 0 && v != 0x80;
}

// [MS-DOC] Ico palette (17 entries). Index 0 is cvAuto.
void applyIco(std::uint8_t ico, CharFmtState& st)
{
    static constexpr std::array<Color, 17> kIco = {
        Color{0, 0, 0, 255},       // 0 auto (cleared below)
        Color{0, 0, 0, 255},       // 1 black
        Color{0, 0, 255, 255},     // 2 blue
        Color{0, 255, 255, 255},   // 3 cyan
        Color{0, 255, 0, 255},     // 4 green
        Color{255, 0, 255, 255},   // 5 magenta
        Color{255, 0, 0, 255},     // 6 red
        Color{255, 255, 0, 255},   // 7 yellow
        Color{255, 255, 255, 255}, // 8 white
        Color{0, 0, 128, 255},     // 9 dark blue
        Color{0, 128, 128, 255},   // 10 dark cyan
        Color{0, 128, 0, 255},     // 11 dark green
        Color{128, 0, 128, 255},   // 12 dark magenta (spec table lists
                                   // 0x0C and 0x0D identically)
        Color{128, 0, 128, 255},   // 13 dark magenta
        Color{128, 128, 0, 255},   // 14 dark yellow
        Color{128, 128, 128, 255}, // 15 dark gray
        Color{192, 192, 192, 255}, // 16 silver
    };
    if (ico == 0 || ico >= kIco.size()) {
        st.hasColor = false;
        return;
    }
    st.hasColor = true;
    st.color = kIco[ico];
}

// [MS-DOC] COLORREF: bytes R, G, B, fAuto. fAuto=0xFF is cvAuto (unset);
// fAuto=0 uses the RGB bytes as-is.
void applyColorRef(const std::uint8_t* op, CharFmtState& st)
{
    if (op[3] == 0xFF) {
        st.hasColor = false;
        return;
    }
    if (op[3] != 0) {
        return; // unspecified fAuto value: leave unset (guard)
    }
    st.hasColor = true;
    st.color = Color{op[0], op[1], op[2], 255};
}

// Apply one CHPX grpprl (sprm+operand sequence) to st. Returns false when
// the grpprl is malformed; properties parsed before the defect stay applied
// and the rest of this grpprl is skipped (never fails the whole parse).
bool applyCharGrpprl(const std::uint8_t* data, std::size_t len,
                     CharFmtState& st,
                     const std::vector<std::string>* fontNames)
{
    std::size_t pos = 0;
    while (pos < len) {
        if (pos + 2 > len) {
            return false;
        }
        const std::uint16_t sprm = operandU16(data + pos);
        pos += 2;
        const unsigned spra = (sprm >> 13) & 7u;
        const unsigned sgc = (sprm >> 10) & 7u;
        const std::uint16_t ispmd = static_cast<std::uint16_t>(sprm & 0x1FFu);
        const bool fSpec = (sprm & 0x0200u) != 0;
        std::size_t opLen = 0;
        if (spra == 6) {
            if (pos >= len) {
                return false;
            }
            opLen = data[pos];
            ++pos; // length byte consumed, operand follows
            if (pos + opLen > len) {
                return false;
            }
        } else {
            if (!sprmOperandLen(sprm, data, len, pos, opLen)) {
                return false;
            }
        }
        const std::uint8_t* op = data + pos;
        if (sgc == 2) { // character property
            // Primary match on the full sprm word ([MS-DOC] Character
            // Properties: CFBold 0x0835, CFItalic 0x0836, CFStrike 0x0837
            // -- note 0x083B is CFCaps -- CKul 0x2A3E, CIco 0x2A42 with
            // fSpec=1, CHps 0x4A43, CRgFtc0 0x4A4F, CCv 0x6870).
            bool handled = true;
            switch (sprm) {
            case 0x0835:
                if (opLen >= 1) st.bold = toggleValue(op[0]);
                break;
            case 0x0836:
                if (opLen >= 1) st.italic = toggleValue(op[0]);
                break;
            case 0x0837:
                if (opLen >= 1) st.strikethrough = toggleValue(op[0]);
                break;
            case 0x2A3E:
                if (opLen >= 1) st.underline = op[0] != 0; // Kul != kulNone
                break;
            case 0x2A42:
                if (opLen >= 1) applyIco(op[0], st);
                break;
            case 0x6870:
                if (opLen >= 4) applyColorRef(op, st);
                break;
            case 0x4A43:
                if (opLen >= 2) {
                    const std::uint16_t half = operandU16(op);
                    if (half >= 2 && half <= 3276) {
                        st.hasSize = true;
                        st.sizePt = half / 2.0;
                    }
                }
                break;
            case 0x4A4F:
                if (opLen >= 2 && fontNames != nullptr) {
                    const auto idx = static_cast<std::int16_t>(operandU16(op));
                    if (idx >= 0 &&
                        static_cast<std::size_t>(idx) < fontNames->size() &&
                        !(*fontNames)[static_cast<std::size_t>(idx)].empty()) {
                        st.fontIdx = idx;
                    }
                }
                break;
            default:
                handled = false; // try ispmd fallback below
                break;
            }
            if (!handled) {
                // Fallback by ispmd (covers fSpec variants of the same
                // properties, e.g. CKul/CIco written with fSpec=0).
                switch (ispmd) {
                case 0x35:
                    if (opLen >= 1) st.bold = toggleValue(op[0]);
                    break;
                case 0x36:
                    if (opLen >= 1) st.italic = toggleValue(op[0]);
                    break;
                case 0x37:
                    if (opLen >= 1) st.strikethrough = toggleValue(op[0]);
                    break;
                case 0x3E:
                    if (opLen >= 1) st.underline = op[0] != 0;
                    break;
                case 0x42:
                    if (fSpec && opLen >= 1) applyIco(op[0], st);
                    break;
                case 0x70:
                    if (!fSpec && opLen >= 4) applyColorRef(op, st);
                    break;
                case 0x43:
                    if (opLen >= 2) {
                        const std::uint16_t half = operandU16(op);
                        if (half >= 2 && half <= 3276) {
                            st.hasSize = true;
                            st.sizePt = half / 2.0;
                        }
                    }
                    break;
                case 0x4F:
                    if (opLen >= 2 && fontNames != nullptr) {
                        const auto idx =
                            static_cast<std::int16_t>(operandU16(op));
                        if (idx >= 0 &&
                            static_cast<std::size_t>(idx) < fontNames->size() &&
                            !(*fontNames)[static_cast<std::size_t>(idx)].empty()) {
                            st.fontIdx = idx;
                        }
                    }
                    break;
                default:
                    break; // all other character sprms: skipped
                }
            }
        }
        pos += opLen;
    }
    return true;
}

// Raw paragraph properties collected from one PAPX grpprl plus the
// GrpPrlAndIstd leader istd.
struct ParaFmtRaw {
    int istd = 0; // leader istd, overridden by sprmPIstd when present
    bool hasIsprmIstd = false;
    std::optional<int> outLvl;
    std::optional<Alignment> alignment;
    std::optional<double> spaceBeforePt;
    std::optional<double> spaceAfterPt;
};

Alignment mapJustification(std::uint8_t jc)
{
    switch (jc) { // [MS-DOC] sprmPJc / sprmPJc80 value lists
    case 1:
        return Alignment::Center;
    case 2:
        return Alignment::Right;
    case 3:
    case 4:
    case 5:
    case 7:
    case 8:
    case 9:
        return Alignment::Justify;
    default: // 0 left, 6 indented, anything else: physical left
        return Alignment::Left;
    }
}

// Paragraph subset: PIstd 0x4600 (u16), PJc 0x2461 (u8), PJc80 0x2403 (u8),
// POutLvl 0x2640 (u8), PDyaBefore 0xA413 / PDyaAfter 0xA414 (u16 twips;
// 20 twips = 1pt). Malformed grpprl -> stop, keep what was parsed.
bool applyParaGrpprl(const std::uint8_t* data, std::size_t len, ParaFmtRaw& raw)
{
    std::size_t pos = 0;
    while (pos < len) {
        if (pos + 2 > len) {
            return false;
        }
        const std::uint16_t sprm = operandU16(data + pos);
        pos += 2;
        const unsigned spra = (sprm >> 13) & 7u;
        const unsigned sgc = (sprm >> 10) & 7u;
        const std::uint16_t ispmd = static_cast<std::uint16_t>(sprm & 0x1FFu);
        std::size_t opLen = 0;
        if (spra == 6) {
            if (pos >= len) {
                return false;
            }
            opLen = data[pos];
            ++pos;
            if (pos + opLen > len) {
                return false;
            }
        } else {
            if (!sprmOperandLen(sprm, data, len, pos, opLen)) {
                return false;
            }
        }
        const std::uint8_t* op = data + pos;
        if (sgc == 1) { // paragraph property
            const auto applySpacing = [&](bool before) {
                if (opLen < 2) {
                    return;
                }
                const std::uint16_t twips = operandU16(op);
                if (twips > 0x7BC0) {
                    return;
                }
                if (before) {
                    raw.spaceBeforePt = twips / 20.0;
                } else {
                    raw.spaceAfterPt = twips / 20.0;
                }
            };
            switch (sprm) {
            case 0x4600: // sprmPIstd
                if (opLen >= 2) {
                    raw.istd = operandU16(op);
                    raw.hasIsprmIstd = true;
                }
                break;
            case 0x2461: // sprmPJc
            case 0x2403: // sprmPJc80
                if (opLen >= 1) {
                    raw.alignment = mapJustification(op[0]);
                }
                break;
            case 0x2640: // sprmPOutLvl
                if (opLen >= 1 && op[0] <= 9) {
                    raw.outLvl = op[0];
                }
                break;
            case 0xA413: // sprmPDyaBefore
                applySpacing(true);
                break;
            case 0xA414: // sprmPDyaAfter
                applySpacing(false);
                break;
            default:
                switch (ispmd) {
                case 0x00:
                    if (opLen >= 2) {
                        raw.istd = operandU16(op);
                        raw.hasIsprmIstd = true;
                    }
                    break;
                case 0x03:
                case 0x61:
                    if (opLen >= 1) {
                        raw.alignment = mapJustification(op[0]);
                    }
                    break;
                case 0x40:
                    if (opLen >= 1 && op[0] <= 9) {
                        raw.outLvl = op[0];
                    }
                    break;
                case 0x13:
                    applySpacing(true);
                    break;
                case 0x14:
                    applySpacing(false);
                    break;
                default:
                    break; // all other paragraph sprms: skipped
                }
                break;
            }
        }
        pos += opLen;
    }
    return true;
}

std::string asciiLower(std::string s)
{
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

std::string trimAscii(const std::string& s)
{
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) {
        ++b;
    }
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) {
        --e;
    }
    return s.substr(b, e - b);
}

// Heading level for a paragraph style index. Order: style name (primary
// name before any ',' alias separator; "heading N" / "headingN" /
// "title" -> 1), then the built-in style id sti (HEADING_1-like values
// 1..9), then the spec fixed-index rule ([MS-DOC] sprmPIstd: istd 1..9
// also specifies outline level istd-1, so heading level ==min(istd,6)).
// Returns 0 for body text.
int headingLevelFor(int istd, const std::vector<std::string>& styleNames,
                    const std::vector<int>& styleSti)
{
    if (istd < 0) {
        return 0;
    }
    if (static_cast<std::size_t>(istd) < styleNames.size()) {
        const std::string& full = styleNames[static_cast<std::size_t>(istd)];
        const std::string primary =
            trimAscii(asciiLower(full.substr(0, full.find(','))));
        if (primary == "title") {
            return 1;
        }
        if (primary.rfind("heading", 0) == 0) {
            const std::string rest = trimAscii(primary.substr(7));
            bool allDigits = !rest.empty();
            int level = 0;
            for (char c : rest) {
                if (c < '0' || c > '9') {
                    allDigits = false;
                    break;
                }
                level = level * 10 + (c - '0');
            }
            if (allDigits && level >= 1 && level <= 9) {
                return std::min(level, 6);
            }
        }
    }
    if (static_cast<std::size_t>(istd) < styleSti.size()) {
        const int sti = styleSti[static_cast<std::size_t>(istd)];
        if (sti >= 1 && sti <= 9) {
            return std::min(sti, 6);
        }
    }
    if (istd >= 1 && istd <= 9) {
        return std::min(istd, 6);
    }
    return 0;
}

// Decode charCount UTF-16LE code units at buf[off..] to UTF-8
// (surrogate pairs combined, unpaired -> U+FFFD). Caller bounds-checks.
void decodeUtf16Units(const std::vector<std::uint8_t>& buf, std::size_t off,
                      std::size_t charCount, std::string& out)
{
    std::vector<char32_t> cps;
    cps.reserve(charCount);
    for (std::size_t i = 0; i < charCount; ++i) {
        cps.push_back(static_cast<char32_t>(readU16(buf, off + i * 2)));
    }
    for (std::size_t i = 0; i < cps.size(); ++i) {
        std::uint32_t cp = cps[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < cps.size() &&
            cps[i + 1] >= 0xDC00 && cps[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (cps[i + 1] - 0xDC00);
            ++i;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        parsers_detail::appendUtf8(out, cp);
    }
}

// Convert a WordDocument-stream byte offset (an FKP rgfc / PlcBte aFC
// value) to a CP. Per [MS-DOC] Determining Paragraph Boundaries step 3
// and the PlcBteChpx/Papx worked examples, these offsets are *decoded*
// stream offsets (compressed text: fcPcd/2), NOT FcCompressed words, so
// no bit masking or halving is applied here; an offset exactly at a
// piece end maps to that piece's end CP.
std::optional<std::int64_t> fcToCp(std::uint64_t fc,
                                   const std::vector<PieceInfo>& pieces)
{
    for (const PieceInfo& p : pieces) {
        const std::uint64_t cnt = p.cpEnd - p.cpBegin;
        const std::uint64_t byteEnd =
            p.byteStart + cnt * (p.compressed ? 1u : 2u);
        if (fc >= p.byteStart && fc < byteEnd) {
            const std::uint64_t delta = fc - p.byteStart;
            const std::uint64_t cpOff = p.compressed ? delta : delta / 2;
            return static_cast<std::int64_t>(p.cpBegin + cpOff);
        }
        if (fc == byteEnd) {
            return static_cast<std::int64_t>(p.cpEnd);
        }
    }
    return std::nullopt;
}

// Tokenizes one story CP range (main story, or one header story) whose
// characters are stored one char32_t per CP (uncompressed pieces keep
// raw UTF-16 code units, surrogates combined here). Page breaks start
// a new section unless headerMode (then they only flush).
struct StoryTokenizer {
    const ConversionContext* ctx = nullptr;
    bool headerMode = false;
    bool cancelled = false;
    // Phase 4A2b formatting maps (nullptr = all defaults, as in 4A2).
    // charFmts is indexed by story CP; paraFmts by terminating-mark CP.
    const std::vector<CharFmtState>* charFmts = nullptr;
    const std::vector<std::optional<ParaFmtResolved>>* paraFmts = nullptr;
    const std::vector<std::string>* fontNames = nullptr;

    std::vector<Section> sections{Section{}};
    std::vector<TextRun> curRuns;
    std::vector<ParaSeg> cellParas;
    std::vector<TableCell> curCells;
    std::vector<std::vector<TableCell>> tableRows;

    bool curHasText() const
    {
        for (const TextRun& r : curRuns) {
            if (!r.text.empty()) {
                return true;
            }
        }
        return false;
    }

    void appendScalar(std::uint32_t cp, std::size_t cpIdx)
    {
        CharFmtState fmt;
        if (charFmts != nullptr && cpIdx < charFmts->size()) {
            fmt = (*charFmts)[cpIdx];
        }
        const RunStyle rs = effectiveStyle(fmt, fontNames);
        std::string utf8;
        parsers_detail::appendUtf8(utf8, cp);
        if (!curRuns.empty() && sameStyle(curRuns.back().style, rs)) {
            curRuns.back().text += utf8;
        } else {
            TextRun run;
            run.text = std::move(utf8);
            run.style = rs;
            curRuns.push_back(std::move(run));
        }
    }

    ParaSeg finishSeg(std::optional<std::size_t> endCp)
    {
        ParaSeg seg;
        seg.runs = std::move(curRuns);
        curRuns.clear();
        if (endCp.has_value() && paraFmts != nullptr &&
            *endCp < paraFmts->size() && (*paraFmts)[*endCp].has_value()) {
            seg.fmt = *(*paraFmts)[*endCp];
        }
        return seg;
    }

    void flushTableRows()
    {
        if (tableRows.empty()) {
            return;
        }
        Table table;
        table.rows = tableRows;
        tableRows.clear();
        sections.back().blocks.push_back(std::move(table));
    }

    void pushParagraphSeg(ParaSeg seg)
    {
        sections.back().blocks.push_back(makeParagraphFromSeg(seg));
    }

    void pushCell(std::optional<std::size_t> endCp)
    {
        std::vector<ParaSeg> paras = std::move(cellParas);
        cellParas.clear();
        const bool had = curHasText();
        ParaSeg cur = finishSeg(endCp);
        if (had || paras.empty()) {
            paras.push_back(std::move(cur));
        }
        curCells.push_back(makeCellFromSegs(paras));
    }

    bool inCell() const { return !curCells.empty() || !cellParas.empty(); }

    void completePendingCellAndRow(std::optional<std::size_t> endCp)
    {
        if (!cellParas.empty() || !curCells.empty()) {
            if (curHasText() || !cellParas.empty()) {
                pushCell(endCp);
            }
            if (!curCells.empty()) {
                tableRows.push_back(curCells);
                curCells.clear();
            }
        }
    }

    void onParagraphMark(std::size_t endCp) // 0x0D
    {
        if (inCell()) {
            cellParas.push_back(finishSeg(endCp));
        } else {
            if (!tableRows.empty()) {
                flushTableRows();
            }
            pushParagraphSeg(finishSeg(endCp)); // empty paragraphs preserved
        }
    }

    void onCellMark(std::size_t endCp) // 0x07
    {
        if (curHasText() || !cellParas.empty()) {
            pushCell(endCp);
        } else if (!curCells.empty()) {
            tableRows.push_back(curCells);
            curCells.clear();
        }
        // else: stray cell mark with nothing pending -- ignored
    }

    void onPageBreak(std::size_t endCp) // 0x0C
    {
        completePendingCellAndRow(endCp);
        if (!tableRows.empty()) {
            flushTableRows();
        }
        if (curHasText()) {
            pushParagraphSeg(finishSeg(endCp));
        }
        if (!headerMode) {
            Section next;
            next.page = sections.back().page; // clone current (default) setup
            sections.push_back(std::move(next));
        }
    }

    static std::string joinCellTexts(const std::vector<TableCell>& cells)
    {
        std::string out;
        bool first = true;
        for (const TableCell& c : cells) {
            if (!first) {
                out += " | ";
            }
            first = false;
            out += c.plainText();
        }
        return out;
    }

    // EOF handling: completed rows flush as a Table block; a pending
    // row that never got its row-end marker becomes a paragraph whose
    // cell texts are joined with " | " (documented v1 rule).
    void finishIncomplete()
    {
        if (inCell()) {
            if (curHasText() || !cellParas.empty()) {
                pushCell(std::nullopt);
            }
            if (!tableRows.empty()) {
                flushTableRows();
            }
            if (!curCells.empty()) {
                ParaSeg seg;
                TextRun run;
                run.text = joinCellTexts(curCells);
                seg.runs.push_back(std::move(run));
                pushParagraphSeg(std::move(seg));
                curCells.clear();
            }
        } else {
            if (!tableRows.empty()) {
                flushTableRows();
            }
            if (curHasText()) {
                pushParagraphSeg(finishSeg(std::nullopt));
            }
        }
        if (sections.empty()) {
            sections.push_back(Section{});
        }
    }

    void feedRange(const std::vector<char32_t>& story, std::size_t begin,
                   std::size_t end)
    {
        std::size_t i = begin;
        while (i < end) {
            if ((i - begin) % 4096 == 0 && ctx != nullptr && ctx->isCancelled()) {
                cancelled = true;
                return;
            }
            const std::size_t cpIdx = i; // formatting CP of this scalar
            std::uint32_t cp = static_cast<std::uint32_t>(story[i]);
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (i + 1 < end) {
                    const std::uint32_t lo =
                        static_cast<std::uint32_t>(story[i + 1]);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        ++i;
                    } else {
                        cp = 0xFFFD; // unpaired high surrogate
                    }
                } else {
                    cp = 0xFFFD;
                }
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                cp = 0xFFFD; // unpaired low surrogate
            }
            ++i;
            switch (cp) {
            case 0x0D:
                onParagraphMark(cpIdx);
                break;
            case 0x07:
                onCellMark(cpIdx);
                break;
            case 0x0C:
                onPageBreak(cpIdx);
                break;
            case 0x0B:
                appendScalar(0x0A, cpIdx); // '\n' inside the paragraph
                break;
            case 0x09:
                appendScalar(0x09, cpIdx); // '\t'
                break;
            default:
                if (cp >= 0x20 && cp != 0x7F) {
                    appendScalar(cp, cpIdx);
                } // other C0 controls and DEL are dropped
                break;
            }
        }
    }
};

struct Piece {
    std::uint32_t cpBegin = 0;
    std::uint32_t cpEnd = 0;
    std::uint32_t rawFc = 0; // FcCompressed word from the Pcd
};

std::uint16_t readU16Ptr(const std::uint8_t* buf, std::size_t off)
{
    return static_cast<std::uint16_t>(buf[off] |
                                      (static_cast<std::uint16_t>(buf[off + 1]) << 8));
}

std::uint32_t readU32Ptr(const std::uint8_t* buf, std::size_t off)
{
    return static_cast<std::uint32_t>(buf[off]) |
           (static_cast<std::uint32_t>(buf[off + 1]) << 8) |
           (static_cast<std::uint32_t>(buf[off + 2]) << 16) |
           (static_cast<std::uint32_t>(buf[off + 3]) << 24);
}

// --- SttbfFfn font table ([MS-DOC] STTB non-extended + FFN) ------------------
// cData u16, cbExtra u16 (spec MUST be 0; honored as a per-entry skip when
// non-zero), then per entry: cchData u8 (byte length of the FFN record),
// FFN bytes, cbExtra bytes. FFN fixed head is 39 bytes (ffid + wWeight +
// chs + ixchSzAlt + panose[10] + fs[24]); xszFfn follows as a
// NUL-terminated UTF-16LE font name. Best-effort: any inconsistency stops
// the table and keeps the names collected so far.
std::vector<std::string> parseSttbfFfn(const std::vector<std::uint8_t>& table,
                                       std::uint32_t fc, std::uint32_t lcb)
{
    std::vector<std::string> names;
    if (lcb < 4 || static_cast<std::uint64_t>(fc) + lcb > table.size()) {
        return names;
    }
    const std::size_t end = static_cast<std::size_t>(fc) + lcb;
    if (readU16(table, fc) == 0xFFFF) {
        return names; // extended STTB: not the SttbfFfn form, bail out
    }
    const std::uint32_t cData = readU16(table, fc);
    const std::uint32_t cbExtra = readU16(table, fc + 2);
    if (cData > 0x7FF0) {
        return names;
    }
    std::size_t p = static_cast<std::size_t>(fc) + 4;
    names.reserve(cData);
    for (std::uint32_t i = 0; i < cData; ++i) {
        if (p >= end) {
            break;
        }
        const std::size_t cch = table[p];
        ++p;
        if (p + cch > end) {
            break;
        }
        std::string name;
        if (cch >= 39) {
            const std::size_t nameOff = p + 39;
            const std::size_t nameEnd = p + cch;
            std::size_t units = 0;
            while (nameOff + (units + 1) * 2 <= nameEnd &&
                   readU16(table, nameOff + units * 2) != 0) {
                ++units;
            }
            if (units > 0 && units <= 512) {
                decodeUtf16Units(table, nameOff, units, name);
            }
        }
        names.push_back(std::move(name));
        p += cch + cbExtra;
        if (p > end) {
            break;
        }
    }
    return names;
}

// --- STSH style names ([MS-DOC] STSH -> LPStshi -> rglpstd -> LPStd/STD) ---
// STSH starts with LPStshi (cbStshi u16 + stshi). stshi begins with cstd
// u16 and cbSTDBaseInFile u16 (the fixed STD prefix size, 18 in
// real_sample.doc: StdfBase 10 + StdfPost2000OrNone 8). Each LPStd is
// cbStd i16 + std[cbStd], stored on even-byte boundaries relative to the
// STSH start. STD = Stdf (prefix above; sti = low 12 bits of its first
// u16) then XstzName (cch u16 + UTF-16LE chars + NUL u16). Names are
// best-effort: the candidate prefix sizes (cbSTDBaseInFile, then 18, then
// 10) are validated by the Xstz terminator before use. Style *definitions*
// (UPX grpprls) are out of scope.
void parseStshStyles(const std::vector<std::uint8_t>& table, std::uint32_t fc,
                     std::uint32_t lcb, std::vector<std::string>& names,
                     std::vector<int>& sti)
{
    names.clear();
    sti.clear();
    if (lcb < 2 || static_cast<std::uint64_t>(fc) + lcb > table.size()) {
        return;
    }
    const std::size_t stshEnd = static_cast<std::size_t>(fc) + lcb;
    const std::uint32_t cbStshi = readU16(table, fc);
    const std::size_t rglpstd = static_cast<std::size_t>(fc) + 2 + cbStshi;
    if (rglpstd < fc || rglpstd > stshEnd) {
        return;
    }
    std::size_t baseSize = 18;
    if (static_cast<std::size_t>(fc) + 6 <= stshEnd) {
        const std::uint32_t v = readU16(table, fc + 2 + 2); // cbSTDBaseInFile
        if (v >= 10 && v <= 64) {
            baseSize = v;
        }
    }
    std::size_t p = rglpstd;
    while (p + 2 <= stshEnd && names.size() < 4096) {
        const auto cbStd = static_cast<std::int16_t>(readU16(table, p));
        if (cbStd < 0) {
            break;
        }
        const std::size_t stdOff = p + 2;
        const std::size_t stdEnd = stdOff + static_cast<std::size_t>(cbStd);
        if (stdEnd > stshEnd) {
            break;
        }
        std::string name;
        int styleSti = -1;
        if (cbStd > 0) {
            if (cbStd >= 2) {
                styleSti = readU16(table, stdOff) & 0xFFF;
            }
            const std::size_t candidates[3] = {baseSize, 18, 10};
            for (std::size_t cand : candidates) {
                if (cand + 2 > static_cast<std::size_t>(cbStd)) {
                    continue;
                }
                const std::size_t cch = readU16(table, stdOff + cand);
                if (cch == 0 || cch > 512) {
                    continue;
                }
                const std::size_t termOff = stdOff + cand + 2 + cch * 2;
                if (termOff + 2 > stdEnd) {
                    continue;
                }
                if (readU16(table, termOff) != 0) {
                    continue;
                }
                decodeUtf16Units(table, stdOff + cand + 2, cch, name);
                break;
            }
        }
        names.push_back(std::move(name));
        sti.push_back(styleSti);
        p = stdEnd;
        if (((p - fc) & 1u) != 0) {
            ++p; // LPStd entries sit on even-byte boundaries
        }
    }
    // names/sti stay parallel by construction.
}

// --- PlcBteChpx / PlcBtePapx ([MS-DOC] PLC over FC offsets) -----------------
// Layout: aFC[n+1] u32 stream offsets, then aPn[n] PnFkp* u32s (pn = low
// 22 bits; FKP page at pn*512 in the WordDocument stream). Hence
// lcb = 8n+4. Returns false on any structural defect (caller then skips
// formatting entirely for that table).
struct BinEntry {
    std::uint32_t fc = 0;
    std::uint32_t pn = 0;
};

bool parsePlcBte(const std::vector<std::uint8_t>& table, std::uint32_t fc,
                 std::uint32_t lcb, std::vector<BinEntry>& out)
{
    out.clear();
    if (lcb < 4 || (lcb - 4) % 8 != 0 ||
        static_cast<std::uint64_t>(fc) + lcb > table.size()) {
        return false;
    }
    const std::size_t n = (lcb - 4) / 8;
    if (n == 0) {
        return false;
    }
    out.reserve(n);
    std::uint32_t prev = 0;
    for (std::size_t i = 0; i <= n; ++i) {
        const std::uint32_t v = readU32(table, fc + i * 4);
        if (i > 0 && v <= prev) {
            out.clear();
            return false; // aFC must strictly ascend (no duplicates)
        }
        prev = v;
    }
    for (std::size_t i = 0; i < n; ++i) {
        BinEntry e;
        e.fc = readU32(table, fc + i * 4);
        e.pn = readU32(table, fc + (n + 1) * 4 + i * 4) & 0x3FFFFFu;
        out.push_back(e);
    }
    return true;
}

// Apply CHPX pages to charFmts[0..mainEnd). [MS-DOC] ChpxFkp: 512 B with
// crun (1..0x65) in the last byte, rgfc[crun+1] u32 stream offsets, then
// rgb[crun] bytes (Chpx offset = byte*2 within the page, 0 = none); each
// Chpx is cb u8 + cb grpprl bytes. Any structural inconsistency aborts
// further CHPX application (already-applied ranges stay); the parse
// itself never fails for formatting problems.
void applyChpxPages(const std::vector<std::uint8_t>& word,
                    const std::vector<BinEntry>& bins,
                    const std::vector<PieceInfo>& pieces,
                    std::size_t mainEnd,
                    const std::vector<std::string>* fontNames,
                    std::vector<CharFmtState>& charFmts)
{
    for (const BinEntry& bin : bins) {
        const std::uint64_t pageOff =
            static_cast<std::uint64_t>(bin.pn) * 512u;
        if (pageOff + 512 > word.size()) {
            return; // guard: FKP page outside the stream -> stop CHPX
        }
        const std::uint8_t* page = word.data() + pageOff;
        const unsigned crun = page[511];
        if (crun == 0 || crun > 0x65) {
            return; // guard: spec crun range 1..0x65
        }
        const std::size_t rgbOff = static_cast<std::size_t>(crun + 1) * 4;
        if (rgbOff + crun > 511) {
            return; // guard: rgfc/rgb would overrun the page
        }
        std::vector<std::uint32_t> rgfc;
        rgfc.reserve(crun + 1);
        for (unsigned i = 0; i <= crun; ++i) {
            rgfc.push_back(readU32Ptr(page, i * 4));
        }
        bool bad = false;
        for (unsigned i = 1; i <= crun; ++i) {
            if (rgfc[i] < rgfc[i - 1]) {
                bad = true; // rgfc must ascend
                break;
            }
        }
        if (bad) {
            return;
        }
        for (unsigned i = 0; i < crun; ++i) {
            const std::uint8_t rgbByte = page[rgbOff + i];
            if (rgbByte == 0) {
                continue; // no Chpx for this run: defaults
            }
            const std::size_t chpxOff = static_cast<std::size_t>(rgbByte) * 2;
            if (chpxOff >= 512) {
                return; // guard: offset outside the page
            }
            const std::size_t cb = page[chpxOff];
            if (chpxOff + 1 + cb > 512) {
                return; // guard: Chpx overruns the page
            }
            const std::optional<std::int64_t> cpStart =
                fcToCp(rgfc[i], pieces);
            const std::optional<std::int64_t> cpEnd =
                fcToCp(rgfc[i + 1], pieces);
            if (!cpStart.has_value() || !cpEnd.has_value()) {
                continue; // range outside the pieces: skip this run
            }
            const std::int64_t lo =
                std::max<std::int64_t>(*cpStart, 0);
            const std::int64_t hi = std::min<std::int64_t>(
                *cpEnd, static_cast<std::int64_t>(mainEnd));
            if (lo >= hi) {
                continue;
            }
            CharFmtState st; // each run starts from the defaults
            (void)applyCharGrpprl(page + chpxOff + 1, cb, st, fontNames);
            for (std::int64_t cp = lo; cp < hi; ++cp) {
                charFmts[static_cast<std::size_t>(cp)] = st;
            }
        }
    }
}

// Apply PAPX pages. [MS-DOC] PapxFkp: 512 B with cpara (1..0x1D) in the
// last byte, rgfc[cpara+1] u32 stream offsets, then rgbx[cpara] 13-byte
// BxPap entries (bOffset u8 + 12 reserved bytes; PapxInFkp at
// bOffset*2 within the page, 0 = defaults). PapxInFkp: cb u8 sizing the
// GrpPrlAndIstd (cb!=0: 2*cb-1 bytes; cb==0: cb' u8 then 2*cb' bytes),
// whose first u16 is the leader istd followed by the paragraph grpprl.
// The resolved format is keyed by the CP of the paragraph's terminating
// mark (range end CP - 1). Guards mirror applyChpxPages.
void applyPapxPages(const std::vector<std::uint8_t>& word,
                    const std::vector<BinEntry>& bins,
                    const std::vector<PieceInfo>& pieces,
                    std::size_t mainEnd,
                    const std::vector<std::string>& styleNames,
                    const std::vector<int>& styleSti,
                    std::vector<std::optional<ParaFmtResolved>>& paraFmts)
{
    for (const BinEntry& bin : bins) {
        const std::uint64_t pageOff =
            static_cast<std::uint64_t>(bin.pn) * 512u;
        if (pageOff + 512 > word.size()) {
            return; // guard: FKP page outside the stream -> stop PAPX
        }
        const std::uint8_t* page = word.data() + pageOff;
        const unsigned cpara = page[511];
        if (cpara == 0 || cpara > 0x1D) {
            return; // guard: spec cpara range 1..0x1D
        }
        const std::size_t rgbxOff = static_cast<std::size_t>(cpara + 1) * 4;
        if (rgbxOff + static_cast<std::size_t>(cpara) * 13 > 511) {
            return; // guard: rgfc/rgbx would overrun the page
        }
        std::vector<std::uint32_t> rgfc;
        rgfc.reserve(cpara + 1);
        for (unsigned i = 0; i <= cpara; ++i) {
            rgfc.push_back(readU32Ptr(page, i * 4));
        }
        bool bad = false;
        for (unsigned i = 1; i <= cpara; ++i) {
            if (rgfc[i] < rgfc[i - 1]) {
                bad = true;
                break;
            }
        }
        if (bad) {
            return;
        }
        for (unsigned i = 0; i < cpara; ++i) {
            const std::size_t bxOff =
                rgbxOff + static_cast<std::size_t>(i) * 13;
            const std::uint8_t bOffset = page[bxOff];
            if (bOffset == 0) {
                continue; // default paragraph properties
            }
            const std::size_t papxOff = static_cast<std::size_t>(bOffset) * 2;
            if (papxOff >= 512) {
                return; // guard: offset outside the page
            }
            const std::size_t cb = page[papxOff];
            std::size_t grpStart = 0;
            std::size_t grpLen = 0;
            if (cb != 0) {
                grpStart = papxOff + 1;
                grpLen = 2 * cb - 1;
            } else {
                if (papxOff + 1 >= 512) {
                    return;
                }
                const std::size_t cbp = page[papxOff + 1];
                if (cbp == 0) {
                    return; // guard: empty extended PapxInFkp
                }
                grpStart = papxOff + 2;
                grpLen = 2 * cbp;
            }
            if (grpStart + grpLen > 512 || grpLen < 2) {
                return; // guard: GrpPrlAndIstd overruns page / too short
            }
            ParaFmtRaw raw;
            raw.istd = readU16Ptr(page, grpStart); // leader istd
            (void)applyParaGrpprl(page + grpStart + 2, grpLen - 2, raw);

            const std::optional<std::int64_t> cpStart =
                fcToCp(rgfc[i], pieces);
            const std::optional<std::int64_t> cpEnd =
                fcToCp(rgfc[i + 1], pieces);
            if (!cpStart.has_value() || !cpEnd.has_value()) {
                continue;
            }
            if (*cpEnd <= *cpStart || *cpEnd > static_cast<std::int64_t>(mainEnd) ||
                *cpStart < 0) {
                continue; // empty, or paragraph ends outside the main story
            }
            const std::size_t endCp = static_cast<std::size_t>(*cpEnd - 1);

            ParaFmtResolved resolved;
            int hl = headingLevelFor(raw.istd, styleNames, styleSti);
            if (hl == 0 && raw.outLvl.has_value() &&
                !(raw.istd >= 1 && raw.istd <= 9)) {
                // [MS-DOC] sprmPOutLvl is ignored for istd 1..9; outline
                // level 9 means body text.
                if (*raw.outLvl <= 8) {
                    hl = std::min(*raw.outLvl + 1, 6);
                }
            }
            resolved.headingLevel = hl;
            if (raw.alignment.has_value()) {
                resolved.hasAlignment = true;
                resolved.alignment = *raw.alignment;
            }
            if (raw.spaceBeforePt.has_value()) {
                resolved.hasSpaceBefore = true;
                resolved.spaceBeforePt = *raw.spaceBeforePt;
            }
            if (raw.spaceAfterPt.has_value()) {
                resolved.hasSpaceAfter = true;
                resolved.spaceAfterPt = *raw.spaceAfterPt;
            }
            (void)raw.hasIsprmIstd; // istd already folded into raw.istd
            paraFmts[endCp] = resolved;
        }
    }
}

// --- SummaryInformation (MS-OLEPS PropertySetStream) -----------------------
// Header 28 B: ByteOrder u16 (0xFFFE), Version u16, SystemIdentifier u32,
// CLSID 16 B, NumPropertySets u32; then per set FMTID (16 B) + offset u32
// from stream start. Section: Size u32, NumProperties u32, then
// (PropertyId u32, Offset u32 from section start) pairs. Value:
// type u32 (VT_LPSTR 30: u32 byte length + CP1252 bytes; VT_LPWSTR 31:
// u32 byte length + UTF-16LE). PIDSI_TITLE=2, PIDSI_AUTHOR=4.
// All failures degrade to empty strings (metadata is best-effort).
void parseSummaryInformation(const std::vector<std::uint8_t>& si,
                             std::string& title, std::string& author)
{
    title.clear();
    author.clear();
    if (si.size() < 28 || readU16(si, 0) != 0xFFFE) {
        return;
    }
    const std::uint32_t numSets = readU32(si, 24);
    if (numSets == 0 || numSets > 16) {
        return;
    }
    // FMTID_SummaryInformation {F29F85E0-4FF9-1068-AB91-08002B27B3D9} in
    // on-disk GUID byte order (first three fields little-endian).
    static constexpr std::array<std::uint8_t, 16> kFmtId = {
        0xE0, 0x85, 0x9F, 0xF2, 0xF9, 0x4F, 0x68, 0x10,
        0xAB, 0x91, 0x08, 0x00, 0x2B, 0x27, 0xB3, 0xD9};
    std::size_t sectionOff = 0;
    bool haveSection = false;
    for (std::uint32_t s = 0; s < numSets; ++s) {
        const std::size_t entryOff = 28 + static_cast<std::size_t>(s) * 20;
        if (entryOff + 20 > si.size()) {
            return;
        }
        bool match = true;
        for (int b = 0; b < 16; ++b) {
            if (si[entryOff + static_cast<std::size_t>(b)] != kFmtId[b]) {
                match = false;
                break;
            }
        }
        const std::uint32_t off = readU32(si, entryOff + 16);
        if (match) {
            sectionOff = off;
            haveSection = true;
            break;
        }
        if (s == 0) {
            sectionOff = off; // lenient fallback: first section
            haveSection = true;
        }
    }
    if (!haveSection) {
        return;
    }
    if (sectionOff + 8 > si.size()) {
        return;
    }
    const std::uint32_t count = readU32(si, sectionOff + 4);
    if (count > 10000 || sectionOff + 8 + static_cast<std::size_t>(count) * 8 > si.size()) {
        return;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t entryOff = sectionOff + 8 + static_cast<std::size_t>(i) * 8;
        const std::uint32_t pid = readU32(si, entryOff);
        if (pid != 2 && pid != 4) {
            continue;
        }
        const std::size_t valOff = sectionOff + readU32(si, entryOff + 4);
        if (valOff + 8 > si.size()) {
            continue;
        }
        const std::uint32_t type = readU32(si, valOff);
        const std::uint32_t byteLen = readU32(si, valOff + 4);
        const std::size_t dataOff = valOff + 8;
        if (dataOff + byteLen > si.size()) {
            continue;
        }
        std::string value;
        if (type == 31 || type == 2) {
            // VT_LPWSTR (31); type 2 accepted leniently for title/author
            // pids only (a numeric VT_I2 under these pids is meaningless).
            const std::size_t units = byteLen / 2;
            std::vector<char32_t> cps;
            cps.reserve(units);
            for (std::size_t u = 0; u < units; ++u) {
                const std::uint16_t unit = static_cast<std::uint16_t>(
                    si[dataOff + u * 2] | (si[dataOff + u * 2 + 1] << 8));
                if (unit == 0) {
                    break; // NUL-terminated
                }
                cps.push_back(unit);
            }
            // Combine surrogate pairs / replace unpaired.
            for (std::size_t u = 0; u < cps.size(); ++u) {
                std::uint32_t cp = cps[u];
                if (cp >= 0xD800 && cp <= 0xDBFF && u + 1 < cps.size() &&
                    cps[u + 1] >= 0xDC00 && cps[u + 1] <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (cps[u + 1] - 0xDC00);
                    ++u;
                } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                    cp = 0xFFFD;
                }
                parsers_detail::appendUtf8(value, cp);
            }
        } else if (type == 30) {
            // VT_LPSTR: byte length includes the NUL terminator.
            std::size_t n = byteLen;
            while (n > 0 && si[dataOff + n - 1] == 0) {
                --n;
            }
            for (std::size_t u = 0; u < n; ++u) {
                parsers_detail::appendUtf8(
                    value, parsers_detail::windows1252CodePoint(si[dataOff + u]));
            }
        } else {
            continue;
        }
        if (pid == 2) {
            title = value;
        } else {
            author = value;
        }
    }
}

} // namespace

ConvertResult DocParser::parse(const std::string& inputPath, Document& out,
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

    std::vector<std::uint8_t> word;
    if (!ole.readStream("WordDocument", word, oleError)) {
        return ConvertResult{
            false, "Not a Word document (missing WordDocument stream): " +
                       inputPath};
    }

    // --- FIB ---------------------------------------------------------------
    if (word.size() < kFibFcClxOff + 8) {
        return ConvertResult{
            false, "Truncated WordDocument stream (FIB too short): " +
                       inputPath};
    }
    const std::uint16_t wIdent = readU16(word, 0);
    if (wIdent != 0xA5EC) {
        return ConvertResult{
            false, "Not a Word document (bad FIB wIdent " + hexU16(wIdent) +
                       "): " + inputPath};
    }
    const std::uint16_t nFib = readU16(word, 2);
    // [MS-DOC] Fib: cbRgFcLcb depends on nFib (0x00C1->0x5D, 0x00D9->0x6C,
    // 0x0101->0x88, 0x010C->0xA4, 0x0112->0xB7). The fcClx pair sits at the
    // same blob index (66) for every listed version, so all of them share
    // this parser's offsets; anything else is rejected with a clear error.
    bool nFibOk = false;
    for (std::uint16_t v :
         {static_cast<std::uint16_t>(0x00C1), static_cast<std::uint16_t>(0x00D9),
          static_cast<std::uint16_t>(0x0101), static_cast<std::uint16_t>(0x010C),
          static_cast<std::uint16_t>(0x0112)}) {
        nFibOk = nFibOk || nFib == v;
    }
    if (!nFibOk) {
        return ConvertResult{
            false, "Unsupported Word .doc FIB version (nFib=" + hexU16(nFib) +
                       "): only nFib 0x00C1 (and spec-listed compatible "
                       "0x00D9/0x0101/0x010C/0x0112) are supported: " +
                       inputPath};
    }
    if (readU16(word, kFibCswOff) != 0x000E ||
        readU16(word, kFibCslwOff) != 0x0016) {
        return ConvertResult{
            false, "Corrupt FIB (bad csw/cslw counts): " + inputPath};
    }
    const std::uint16_t flags = readU16(word, kFibFlagsOff);
    const bool fEncrypted = (flags & 0x0100) != 0;   // FibBase bit 8
    const bool fWhichTblStm = (flags & 0x0200) != 0; // FibBase bit 9
    // FibBase bit 2 (fComplex) means "last save was incremental"; it does
    // NOT mean "has a CLX". Verified on real Word97 files (fComplex=0 yet
    // a valid CLX is present), so it is not gated on here -- a missing CLX
    // is rejected below as a non-complex layout.
    if (fEncrypted) {
        return ConvertResult{false, "Encrypted .doc not supported: " + inputPath};
    }
    const std::uint32_t cbRgFcLcb = readU16(word, kFibCbRgFcLcbOff);
    if (cbRgFcLcb < kMinCbRgFcLcb) {
        return ConvertResult{
            false, "Corrupt FIB (cbRgFcLcb too small for fcClx): " + inputPath};
    }
    const std::int32_t cbMac = readI32(word, kFibRgLwOff + 0 * 4);
    const std::int32_t ccpText = readI32(word, kFibRgLwOff + 3 * 4);
    const std::int32_t ccpFtn = readI32(word, kFibRgLwOff + 4 * 4);
    const std::int32_t ccpHdd = readI32(word, kFibRgLwOff + 5 * 4);
    const std::int32_t ccpAtn = readI32(word, kFibRgLwOff + 7 * 4);
    const std::int32_t ccpEdn = readI32(word, kFibRgLwOff + 8 * 4);
    if (ccpText < 0 || ccpFtn < 0 || ccpHdd < 0 || ccpAtn < 0 || ccpEdn < 0) {
        return ConvertResult{
            false, "Corrupt FIB (negative character counts): " + inputPath};
    }
    const std::uint32_t fcClx = readU32(word, kFibFcClxOff);
    const std::uint32_t lcbClx = readU32(word, kFibLcbClxOff);
    if (lcbClx == 0) {
        return ConvertResult{false, "Non-complex .doc layout not supported: " +
                                         inputPath};
    }

    // --- Table stream + CLX -------------------------------------------------
    // [MS-DOC] 1Table/0Table: fWhichTblStm selects the Table stream that
    // holds the Clx (fcClx/lcbClx are offsets in that stream). Fall back
    // to the other table stream, then (documented leniency) to the
    // WordDocument stream itself, when the selected stream is absent.
    std::vector<std::uint8_t> table;
    std::string tableError;
    const std::string preferredTable = fWhichTblStm ? "1Table" : "0Table";
    const std::string otherTable = fWhichTblStm ? "0Table" : "1Table";
    bool haveTable = ole.readStream(preferredTable, table, tableError);
    if (!haveTable) {
        haveTable = ole.readStream(otherTable, table, tableError);
    }
    const std::vector<std::uint8_t>* clxBuf = nullptr;
    if (haveTable) {
        if (static_cast<std::uint64_t>(fcClx) + lcbClx > table.size()) {
            return ConvertResult{
                false, "Truncated CLX in Table stream: " + inputPath};
        }
        clxBuf = &table;
    } else {
        if (static_cast<std::uint64_t>(fcClx) + lcbClx > word.size()) {
            return ConvertResult{false,
                                 "Truncated CLX (no Table stream): " + inputPath};
        }
        clxBuf = &word;
    }
    const std::size_t clxBegin = fcClx;
    const std::size_t clxEnd = clxBegin + lcbClx;

    std::vector<Piece> pieces;
    std::size_t plcOff = 0;
    std::size_t plcLen = 0;
    bool havePcdt = false;
    {
        std::size_t pos = clxBegin;
        while (pos < clxEnd) {
            const std::uint8_t clxt = (*clxBuf)[pos];
            if (clxt == 0x01) { // Prc: clxt, cbGrpprl u16, GrpPrl bytes
                if (pos + 3 > clxEnd) {
                    return ConvertResult{false, "Truncated CLX Prc entry: " +
                                                      inputPath};
                }
                const std::uint16_t cb = readU16(*clxBuf, pos + 1);
                if (pos + 3 + cb > clxEnd) {
                    return ConvertResult{false, "Truncated CLX Prc entry: " +
                                                      inputPath};
                }
                pos += 3 + cb;
            } else if (clxt == 0x02) { // Pcdt: clxt, lcb u32, PlcPcd
                if (pos + 5 > clxEnd) {
                    return ConvertResult{false, "Truncated CLX Pcdt entry: " +
                                                      inputPath};
                }
                const std::uint32_t lcb = readU32(*clxBuf, pos + 1);
                if (pos + 5 + lcb > clxEnd) {
                    return ConvertResult{false, "Truncated CLX Pcdt entry: " +
                                                      inputPath};
                }
                plcOff = pos + 5;
                plcLen = lcb;
                havePcdt = true;
                break; // Pcdt is the last Clx entry
            } else {
                char tmp[64];
                std::snprintf(tmp, sizeof(tmp),
                              "Unknown CLX entry type 0x%02X: ", clxt);
                return ConvertResult{false, std::string(tmp) + inputPath};
            }
        }
    }
    if (!havePcdt) {
        return ConvertResult{false, "Non-complex .doc layout not supported "
                                    "(CLX has no Pcdt): " +
                                         inputPath};
    }
    // PlcPcd ([MS-DOC] PLC): n Pcds -> (n+1) CPs + n*8 bytes; n=(lcb-4)/12.
    if (plcLen < 4 || (plcLen - 4) % 12 != 0) {
        return ConvertResult{false, "Corrupt PlcPcd size in CLX: " + inputPath};
    }
    const std::size_t pieceCount = (plcLen - 4) / 12;
    if (pieceCount == 0) {
        return ConvertResult{false, "Corrupt PlcPcd (no pieces) in CLX: " +
                                         inputPath};
    }
    pieces.reserve(pieceCount);
    std::uint32_t prevCp = 0;
    for (std::size_t i = 0; i <= pieceCount; ++i) {
        const std::uint32_t cp = readU32(*clxBuf, plcOff + i * 4);
        if (i == 0) {
            if (cp != 0) {
                return ConvertResult{
                    false, "Corrupt piece table (first CP is not 0): " +
                               inputPath};
            }
        } else {
            if (cp <= prevCp) {
                char tmp[96];
                std::snprintf(tmp, sizeof(tmp),
                              "Corrupt piece table (CPs not ascending at "
                              "piece %zu): ",
                              i);
                return ConvertResult{false, std::string(tmp) + inputPath};
            }
            // piece i-1 spans [prevCp, cp)
            const std::size_t pcdOff = plcOff + (pieceCount + 1) * 4 + (i - 1) * 8;
            Piece piece;
            piece.cpBegin = prevCp;
            piece.cpEnd = cp;
            piece.rawFc = readU32(*clxBuf, pcdOff + 2); // after flags u16
            pieces.push_back(piece);
        }
        prevCp = cp;
    }
    const std::uint64_t totalCps = pieces.back().cpEnd;
    if (totalCps > kMaxStoryCps) {
        return ConvertResult{false, "Corrupt piece table (story too large): " +
                                         inputPath};
    }

    // --- Decode pieces into one story (one char32_t per CP) ----------------
    std::uint64_t wordLimit = word.size();
    if (cbMac > 0 && static_cast<std::uint64_t>(cbMac) < wordLimit) {
        wordLimit = static_cast<std::uint64_t>(cbMac);
    }
    std::vector<char32_t> story;
    story.reserve(static_cast<std::size_t>(totalCps));
    std::vector<PieceInfo> pieceInfos;
    pieceInfos.reserve(pieces.size());
    for (std::size_t pi = 0; pi < pieces.size(); ++pi) {
        const Piece& piece = pieces[pi];
        const std::uint64_t cnt = piece.cpEnd - piece.cpBegin;
        const bool compressed = (piece.rawFc & 0x40000000u) != 0; // bit30
        const std::uint32_t fc30 = piece.rawFc & 0x3FFFFFFFu;
        const auto pieceError = [&pi, &inputPath](const char* what) {
            char tmp[128];
            std::snprintf(tmp, sizeof(tmp), "Corrupt .doc piece %zu (%s): ", pi,
                          what);
            return ConvertResult{false, std::string(tmp) + inputPath};
        };
        {
            PieceInfo info;
            info.cpBegin = piece.cpBegin;
            info.cpEnd = piece.cpEnd;
            info.compressed = compressed;
            info.byteStart = compressed ? fc30 / 2 : fc30;
            pieceInfos.push_back(info);
        }
        if (compressed) {
            if ((fc30 & 1u) != 0) {
                return pieceError("odd compressed fc");
            }
            const std::uint64_t byteOff = fc30 / 2;
            if (byteOff + cnt > wordLimit) {
                return pieceError("text exceeds WordDocument stream");
            }
            for (std::uint64_t k = 0; k < cnt; ++k) {
                if ((k & 4095) == 0 && ctx.isCancelled()) {
                    return ConvertResult{false, "Cancelled"};
                }
                story.push_back(parsers_detail::windows1252CodePoint(
                    word[static_cast<std::size_t>(byteOff + k)]));
            }
        } else {
            const std::uint64_t byteOff = fc30;
            if (byteOff + cnt * 2 > wordLimit) {
                return pieceError("text exceeds WordDocument stream");
            }
            for (std::uint64_t k = 0; k < cnt; ++k) {
                if ((k & 4095) == 0 && ctx.isCancelled()) {
                    return ConvertResult{false, "Cancelled"};
                }
                const std::size_t off = static_cast<std::size_t>(byteOff + k * 2);
                story.push_back(static_cast<char32_t>(
                    word[off] | (static_cast<std::uint32_t>(word[off + 1]) << 8)));
            }
        }
    }
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    // Main story is CPs [0, ccpText). A short story is tolerated unless
    // ccpText is positive and no text decoded at all (documented choice).
    if (ccpText > 0 && story.empty()) {
        return ConvertResult{
            false, "Corrupt .doc (empty text story): " + inputPath};
    }
    const std::size_t mainEnd =
        std::min<std::size_t>(static_cast<std::size_t>(ccpText), story.size());

    // --- FKP character/paragraph formatting (Phase 4A2b, best-effort) -----
    // Locators live in the Table stream (same selection as the CLX). Any
    // absence or inconsistency simply leaves the defaults in place: the
    // synthetic fixture has no FKP pages and keeps its 4A2 output
    // byte-for-byte, and a corrupt bin table never fails the parse.
    // A pair is only read when cbRgFcLcb (count of u32 fields) covers it.
    std::vector<CharFmtState> charFmts(mainEnd);
    std::vector<std::optional<ParaFmtResolved>> paraFmts(mainEnd);
    std::vector<std::string> fontNames;
    std::vector<std::string> styleNames;
    std::vector<int> styleSti;
    if (haveTable) {
        const auto readPair = [&](std::size_t fcOff, std::size_t lcbOff,
                                  std::uint32_t fieldIdx, std::uint32_t& fcOut,
                                  std::uint32_t& lcbOut) {
            fcOut = 0;
            lcbOut = 0;
            if (cbRgFcLcb <= fieldIdx + 1) {
                return;
            }
            fcOut = readU32(word, fcOff);
            lcbOut = readU32(word, lcbOff);
        };
        std::uint32_t fcTmp = 0;
        std::uint32_t lcbTmp = 0;
        readPair(kFibFcSttbfFfnOff, kFibLcbSttbfFfnOff, 31, fcTmp, lcbTmp);
        if (lcbTmp > 0) {
            fontNames = parseSttbfFfn(table, fcTmp, lcbTmp);
        }
        readPair(kFibFcStshfOff, kFibLcbStshfOff, 3, fcTmp, lcbTmp);
        if (lcbTmp > 0) {
            parseStshStyles(table, fcTmp, lcbTmp, styleNames, styleSti);
        }
        std::vector<BinEntry> bins;
        readPair(kFibFcPlcfBteChpxOff, kFibLcbPlcfBteChpxOff, 25, fcTmp, lcbTmp);
        if (lcbTmp > 0 && parsePlcBte(table, fcTmp, lcbTmp, bins)) {
            applyChpxPages(word, bins, pieceInfos, mainEnd,
                           fontNames.empty() ? nullptr : &fontNames, charFmts);
        }
        readPair(kFibFcPlcfBtePapxOff, kFibLcbPlcfBtePapxOff, 27, fcTmp, lcbTmp);
        if (lcbTmp > 0 && parsePlcBte(table, fcTmp, lcbTmp, bins)) {
            applyPapxPages(word, bins, pieceInfos, mainEnd, styleNames,
                           styleSti, paraFmts);
        }
    }

    StoryTokenizer tokenizer;
    tokenizer.ctx = &ctx;
    tokenizer.charFmts = &charFmts;
    tokenizer.paraFmts = &paraFmts;
    tokenizer.fontNames = fontNames.empty() ? nullptr : &fontNames;
    tokenizer.feedRange(story, 0, mainEnd);
    if (tokenizer.cancelled || ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    tokenizer.finishIncomplete();

    Document doc;
    doc.sections = std::move(tokenizer.sections);
    if (doc.sections.empty()) {
        doc.sections.push_back(Section{});
    }

    // --- Header story of section 0 (only via a valid PlcfHdd) --------------
    // Story order ([MS-DOC] 2.3.1-2.3.3 + PlcPcd aCP note): main, footnote,
    // header, comment, endnote, textbox, header-textbox, plus one guard
    // CP after the last story. The header document therefore starts at
    // CP ccpText+ccpFtn. PlcfHdd (CP-only PLC, CPs relative to the header
    // document) splits it into stories: 0-5 separators, then per section
    // even-header, odd-header, even-footer, odd-footer, first-header,
    // first-footer. Story 7 is section 0's odd header; the CP at its end
    // is a guard paragraph mark that is not content. Without a valid
    // PlcfHdd the header is skipped (documented v1 choice).
    if (ccpHdd > 0 && haveTable && !doc.sections.empty()) {
        const std::uint32_t fcPlcfHdd = readU32(word, kFibFcPlcfHddOff);
        const std::uint32_t lcbPlcfHdd = readU32(word, kFibLcbPlcfHddOff);
        if (lcbPlcfHdd >= 9 * 4 && (lcbPlcfHdd % 4) == 0 &&
            static_cast<std::uint64_t>(fcPlcfHdd) + lcbPlcfHdd <= table.size()) {
            const auto hddCp = [&table, fcPlcfHdd](std::size_t idx) {
                return readU32(table, fcPlcfHdd + idx * 4);
            };
            const std::uint32_t storyBegin = hddCp(7);
            const std::uint32_t storyEnd = hddCp(8);
            const std::uint64_t headerStart =
                static_cast<std::uint64_t>(ccpText) + ccpFtn;
            if (hddCp(6) <= storyBegin && storyEnd > storyBegin &&
                storyEnd <= static_cast<std::uint32_t>(ccpHdd) &&
                headerStart + storyEnd <= story.size()) {
                std::size_t begin = static_cast<std::size_t>(headerStart + storyBegin);
                std::size_t end = static_cast<std::size_t>(headerStart + storyEnd);
                if (end > begin && story[end - 1] == 0x0D) {
                    --end; // guard paragraph mark is not content
                }
                if (end > begin) {
                    StoryTokenizer headerTok;
                    headerTok.ctx = &ctx;
                    headerTok.headerMode = true;
                    headerTok.feedRange(story, begin, end);
                    if (headerTok.cancelled || ctx.isCancelled()) {
                        return ConvertResult{false, "Cancelled"};
                    }
                    headerTok.finishIncomplete();
                    if (!headerTok.sections.empty()) {
                        doc.sections[0].header =
                            std::move(headerTok.sections[0].blocks);
                    }
                }
            }
        }
    }

    // --- SummaryInformation metadata (best-effort) --------------------------
    {
        std::vector<std::uint8_t> si;
        std::string siError;
        if (ole.readStream("\x05SummaryInformation", si, siError)) {
            parseSummaryInformation(si, doc.title, doc.author);
        }
    }
    if (doc.title.empty()) {
        doc.title = std::filesystem::path(inputPath).stem().string();
    }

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
