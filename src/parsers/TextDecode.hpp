#pragma once

// Internal byte->UTF-8 decoding helpers shared by TextParser and
// MarkdownParser (Phase 2A). Header-only by design (tiny, internal).
//
// Documents the decoding contract used by the callers:
//  * TextParser (decodeTextBytes): UTF-8 BOM stripped; UTF-16LE/BE BOM
//    decoded (surrogate pairs honoured, odd trailing byte ignored,
//    unpaired surrogates become U+FFFD); no BOM + strictly valid UTF-8 is
//    taken as UTF-8; no BOM + invalid UTF-8 falls back to Windows-1252
//    (full 0x80-0x9F table, 0xA0-0xFF as Latin-1). A BOM-less UTF-16LE
//    heuristic (strict UTF-8 invalid and >=50% of LE pairs have a zero
//    high byte) is applied before the Windows-1252 fallback.
//  * MarkdownParser (decodeMarkdownBytes): UTF-8 BOM stripped, invalid
//    UTF-8 sequences replaced with U+FFFD (no Windows-1252 fallback).
//  * NUL code points/bytes are dropped by decodeTextBytes and by
//    normalizeNewlines (documented choice for plain-text input).

#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>

namespace fc::parsers_detail {

inline void appendUtf8(std::string& out, std::uint32_t cp)
{
    if (cp == 0) {
        return; // NULs are dropped (see header comment)
    }
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

// Strict one-code-point UTF-8 decode at pos. Rejects overlong forms,
// surrogates (U+D800-U+DFFF) and values above U+10FFFF.
inline bool decodeUtf8At(std::string_view s, std::size_t pos, std::uint32_t& cp,
                         std::size_t& len)
{
    if (pos >= s.size()) {
        return false;
    }
    const auto byteAt = [&s](std::size_t i) -> unsigned char {
        return static_cast<unsigned char>(s[i]);
    };
    const unsigned char b0 = byteAt(pos);
    if (b0 < 0x80) {
        cp = b0;
        len = 1;
        return true;
    }
    std::size_t need = 0;
    std::uint32_t value = 0;
    std::uint32_t minimum = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        need = 2;
        value = b0 & 0x1F;
        minimum = 0x80;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        need = 3;
        value = b0 & 0x0F;
        minimum = 0x800;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        need = 4;
        value = b0 & 0x07;
        minimum = 0x10000;
    } else {
        return false; // continuation byte, 0xC0/0xC1, or 0xF5+
    }
    if (pos + need > s.size()) {
        return false;
    }
    for (std::size_t k = 1; k < need; ++k) {
        const unsigned char bk = byteAt(pos + k);
        if (bk < 0x80 || bk > 0xBF) {
            return false;
        }
        value = (value << 6) | (bk & 0x3F);
    }
    if (value < minimum || value > 0x10FFFF ||
        (value >= 0xD800 && value <= 0xDFFF)) {
        return false;
    }
    cp = value;
    len = need;
    return true;
}

inline bool isValidUtf8(std::string_view s)
{
    std::size_t i = 0;
    while (i < s.size()) {
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (!decodeUtf8At(s, i, cp, len)) {
            return false;
        }
        i += len;
    }
    return true;
}

// Replaces each invalid UTF-8 byte with U+FFFD and advances one byte
// (a truncated multi-byte sequence therefore yields one U+FFFD per byte).
inline std::string sanitizeUtf8(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (decodeUtf8At(s, i, cp, len)) {
            out.append(s.substr(i, len));
            i += len;
        } else {
            appendUtf8(out, 0xFFFD);
            i += 1;
        }
    }
    return out;
}

inline std::string decodeUtf16(std::string_view bytes, bool littleEndian)
{
    std::string out;
    const std::size_t pairs = bytes.size() / 2; // odd trailing byte ignored
    const auto unitAt = [&bytes, littleEndian](std::size_t index) -> std::uint32_t {
        const auto b0 = static_cast<unsigned char>(bytes[index * 2]);
        const auto b1 = static_cast<unsigned char>(bytes[index * 2 + 1]);
        return littleEndian ? (static_cast<std::uint32_t>(b0) |
                               (static_cast<std::uint32_t>(b1) << 8))
                            : ((static_cast<std::uint32_t>(b0) << 8) | b1);
    };
    for (std::size_t i = 0; i < pairs; ++i) {
        const std::uint32_t unit = unitAt(i);
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            // High surrogate: combine with a following low surrogate.
            if (i + 1 < pairs) {
                const std::uint32_t next = unitAt(i + 1);
                if (next >= 0xDC00 && next <= 0xDFFF) {
                    const std::uint32_t cp =
                        0x10000 + ((unit - 0xD800) << 10) + (next - 0xDC00);
                    appendUtf8(out, cp);
                    ++i;
                    continue;
                }
            }
            appendUtf8(out, 0xFFFD);
        } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
            appendUtf8(out, 0xFFFD); // unpaired low surrogate
        } else {
            appendUtf8(out, unit); // appendUtf8 drops U+0000
        }
    }
    return out;
}

// Windows-1252: 0x00-0x7F ASCII, 0x80-0x9F per the table below
// (undefined bytes 0x81/0x8D/0x8F/0x90/0x9D map to the C1 controls of the
// same value), 0xA0-0xFF map to U+00A0-U+00FF (Latin-1).
inline std::uint32_t windows1252CodePoint(unsigned char b)
{
    if (b < 0x80 || b >= 0xA0) {
        return b;
    }
    static constexpr std::uint32_t kTable[32] = {
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
        0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
    };
    return kTable[b - 0x80];
}

inline std::string decodeWindows1252(std::string_view bytes)
{
    std::string out;
    out.reserve(bytes.size());
    for (const char ch : bytes) {
        appendUtf8(out, windows1252CodePoint(static_cast<unsigned char>(ch)));
    }
    return out;
}

inline std::string dropNuls(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        if (ch != '\0') {
            out += ch;
        }
    }
    return out;
}

// BOM-less UTF-16LE heuristic: strict UTF-8 validation failed and at
// least half of the little-endian code-unit pairs (minimum 2) have a
// zero high byte with a non-zero low byte (the ASCII-runs signature).
inline bool looksLikeBomlessUtf16Le(std::string_view bytes)
{
    if (bytes.size() < 4 || isValidUtf8(bytes)) {
        return false;
    }
    const std::size_t pairs = bytes.size() / 2;
    std::size_t zeroHigh = 0;
    for (std::size_t i = 0; i < pairs; ++i) {
        const auto lo = static_cast<unsigned char>(bytes[i * 2]);
        const auto hi = static_cast<unsigned char>(bytes[i * 2 + 1]);
        if (hi == 0 && lo != 0) {
            ++zeroHigh;
        }
    }
    return zeroHigh >= 2 && zeroHigh * 2 >= pairs;
}

inline std::string decodeTextBytes(std::string_view bytes)
{
    const auto firstByte = [&bytes](std::size_t i) -> unsigned char {
        return static_cast<unsigned char>(bytes[i]);
    };
    if (bytes.size() >= 3 && firstByte(0) == 0xEF && firstByte(1) == 0xBB &&
        firstByte(2) == 0xBF) {
        return dropNuls(bytes.substr(3)); // UTF-8 BOM
    }
    if (bytes.size() >= 2 && firstByte(0) == 0xFF && firstByte(1) == 0xFE) {
        return decodeUtf16(bytes.substr(2), true); // UTF-16LE BOM
    }
    if (bytes.size() >= 2 && firstByte(0) == 0xFE && firstByte(1) == 0xFF) {
        return decodeUtf16(bytes.substr(2), false); // UTF-16BE BOM
    }
    if (looksLikeBomlessUtf16Le(bytes)) {
        return decodeUtf16(bytes, true);
    }
    if (isValidUtf8(bytes)) {
        return dropNuls(bytes);
    }
    return decodeWindows1252(bytes);
}

inline std::string decodeMarkdownBytes(std::string_view bytes)
{
    std::string_view body = bytes;
    if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF &&
        static_cast<unsigned char>(body[1]) == 0xBB &&
        static_cast<unsigned char>(body[2]) == 0xBF) {
        body = body.substr(3); // UTF-8 BOM
    }
    return sanitizeUtf8(body);
}

// CRLF and lone CR become LF; NUL bytes are dropped.
inline std::string normalizeNewlines(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\r') {
            out += '\n';
            if (i + 1 < text.size() && text[i + 1] == '\n') {
                ++i;
            }
        } else if (c != '\0') {
            out += c;
        }
    }
    return out;
}

inline bool readFileBytes(const std::string& path, std::string& outBytes)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    outBytes.assign(std::istreambuf_iterator<char>(in),
                    std::istreambuf_iterator<char>());
    return true;
}

} // namespace fc::parsers_detail
