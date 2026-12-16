#include "renderers/TextWriter.hpp"

#include "parsers/TextDecode.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace fc {

namespace {

bool createParentDirectories(const std::string& outputPath, std::string& error)
{
    const std::filesystem::path path(outputPath);
    const std::filesystem::path parent = path.parent_path();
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

std::string toUpper(std::string_view s)
{
    std::string out(s);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return out;
}

// One entry per Unicode code point, holding its original UTF-8 bytes.
// Invalid bytes are kept as single-byte entries.
std::vector<std::string> splitCodePoints(std::string_view s)
{
    std::vector<std::string> cps;
    std::size_t pos = 0;
    while (pos < s.size()) {
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (parsers_detail::decodeUtf8At(s, pos, cp, len)) {
            cps.push_back(std::string(s.substr(pos, len)));
            pos += len;
        } else {
            cps.push_back(std::string(s.substr(pos, 1)));
            ++pos;
        }
    }
    return cps;
}

std::string joinStrings(const std::vector<std::string>& parts,
                        const std::string& separator)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out += separator;
        }
        out += parts[i];
    }
    return out;
}

// Word-wraps one '\n'-free segment at width code points. Words are
// separated by single spaces (runs of spaces collapse and leading
// spaces are dropped in wrap mode); a word longer than width is
// hard-broken into width-sized chunks.
std::string wrapSegment(std::string_view segment, int width)
{
    if (width <= 0) {
        return std::string(segment);
    }
    const std::size_t w = static_cast<std::size_t>(width);
    const std::vector<std::string> cps = splitCodePoints(segment);
    if (cps.size() <= w) {
        return std::string(segment);
    }

    std::vector<std::string> lines;
    std::vector<std::string> current;
    const auto flushCurrent = [&]() {
        if (!current.empty()) {
            lines.push_back(joinStrings(current, ""));
            current.clear();
        }
    };
    const auto addWord = [&](const std::vector<std::string>& word) {
        if (!current.empty() && current.size() + 1 + word.size() <= w) {
            current.push_back(" ");
            current.insert(current.end(), word.begin(), word.end());
            return;
        }
        flushCurrent(); // word starts a fresh line (possibly hard-broken)
        if (word.size() <= w) {
            current = word;
            return;
        }
        std::size_t offset = 0;
        while (word.size() - offset > w) {
            lines.push_back(joinStrings(
                std::vector<std::string>(word.begin() + static_cast<std::ptrdiff_t>(offset),
                                         word.begin() + static_cast<std::ptrdiff_t>(offset + w)),
                ""));
            offset += w;
        }
        current.assign(word.begin() + static_cast<std::ptrdiff_t>(offset), word.end());
    };

    std::size_t i = 0;
    while (i < cps.size()) {
        if (cps[i] == " ") {
            ++i; // separator space; addWord re-inserts one when it fits
            continue;
        }
        const std::size_t wordStart = i;
        while (i < cps.size() && cps[i] != " ") {
            ++i;
        }
        addWord(std::vector<std::string>(
            cps.begin() + static_cast<std::ptrdiff_t>(wordStart),
            cps.begin() + static_cast<std::ptrdiff_t>(i)));
    }
    flushCurrent();
    return joinStrings(lines, "\n");
}

// Wraps each '\n' segment of a paragraph independently, so existing
// line breaks are preserved and table lines are never wrapped here
// (tables do not go through this function).
std::string wrapParagraphText(const std::string& text, int width)
{
    if (width <= 0) {
        return text;
    }
    std::vector<std::string> wrapped;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t newline = text.find('\n', start);
        const std::string_view segment =
            newline == std::string::npos
                ? std::string_view(text).substr(start)
                : std::string_view(text).substr(start, newline - start);
        wrapped.push_back(wrapSegment(segment, width));
        if (newline == std::string::npos) {
            break;
        }
        start = newline + 1;
    }
    return joinStrings(wrapped, "\n");
}

std::string encodeUtf16Le(std::string_view utf8)
{
    std::string out;
    out += static_cast<char>(0xFF); // BOM
    out += static_cast<char>(0xFE);
    const auto appendUnit = [&out](std::uint32_t unit) {
        out += static_cast<char>(unit & 0xFF);
        out += static_cast<char>((unit >> 8) & 0xFF);
    };
    std::size_t pos = 0;
    while (pos < utf8.size()) {
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (!parsers_detail::decodeUtf8At(utf8, pos, cp, len)) {
            cp = static_cast<unsigned char>(utf8[pos]);
            len = 1;
        }
        pos += len;
        if (cp < 0x10000) {
            appendUnit(cp);
        } else {
            const std::uint32_t v = cp - 0x10000;
            appendUnit(0xD800 + (v >> 10));
            appendUnit(0xDC00 + (v & 0x3FF));
        }
    }
    return out;
}

// Reverse of the CP1252 decoding table in parsers/TextDecode.hpp.
// Bytes 0x81/0x8D/0x8F/0x90/0x9D are undefined in CP1252, so the C1
// controls U+0081/U+008D/U+008F/U+0090/U+009D are unmappable here and
// become '?', as does every other code point with no CP1252 byte
// (U+0000-U+007F and U+00A0-U+00FF map directly).
bool codePointToWindows1252(std::uint32_t cp, unsigned char& byte)
{
    if (cp < 0x80 || (cp >= 0xA0 && cp <= 0xFF)) {
        byte = static_cast<unsigned char>(cp);
        return true;
    }
    for (unsigned int b = 0x80; b <= 0x9F; ++b) {
        if (b == 0x81 || b == 0x8D || b == 0x8F || b == 0x90 || b == 0x9D) {
            continue; // undefined in CP1252
        }
        if (parsers_detail::windows1252CodePoint(static_cast<unsigned char>(b)) == cp) {
            byte = static_cast<unsigned char>(b);
            return true;
        }
    }
    return false;
}

std::string encodeWindows1252(std::string_view utf8)
{
    std::string out;
    std::size_t pos = 0;
    while (pos < utf8.size()) {
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (!parsers_detail::decodeUtf8At(utf8, pos, cp, len)) {
            cp = static_cast<unsigned char>(utf8[pos]);
            len = 1;
        }
        pos += len;
        unsigned char byte = 0;
        out += codePointToWindows1252(cp, byte) ? static_cast<char>(byte) : '?';
    }
    return out;
}

std::string renderBlock(const Block& block, int wrapWidth)
{
    struct Visitor {
        int wrapWidth;
        std::string operator()(const Paragraph& paragraph) const
        {
            const std::string text = parsers_detail::normalizeNewlines(
                paragraph.plainText());
            return wrapWidth > 0 ? wrapParagraphText(text, wrapWidth) : text;
        }
        std::string operator()(const Table& table) const
        {
            std::vector<std::string> rows;
            for (const auto& row : table.rows) {
                std::vector<std::string> cells;
                for (const TableCell& cell : row) {
                    cells.push_back(parsers_detail::normalizeNewlines(
                        cell.plainText()));
                }
                rows.push_back(joinStrings(cells, " | "));
            }
            return joinStrings(rows, "\n");
        }
        std::string operator()(const ImageBlock& image) const
        {
            return image.altText.empty() ? std::string("[Image]") : image.altText;
        }
    };
    return std::visit(Visitor{wrapWidth}, block);
}

} // namespace

Format TextWriter::format() const
{
    return Format::Text;
}

ConvertResult TextWriter::render(const Document& doc, const std::string& outputPath,
                                   const ConversionOptions& opts,
                                   const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    enum class Encoding { Utf8, Utf16Le, Windows1252 };
    const std::string encodingName = toUpper(opts.text.encoding);
    Encoding encoding = Encoding::Utf8;
    if (encodingName == "UTF-8") {
        encoding = Encoding::Utf8;
    } else if (encodingName == "UTF-16LE") {
        encoding = Encoding::Utf16Le;
    } else if (encodingName == "WINDOWS-1252") {
        encoding = Encoding::Windows1252;
    } else {
        return ConvertResult{false,
                             "Unsupported text encoding: " + opts.text.encoding};
    }

    std::string error;
    if (!createParentDirectories(outputPath, error)) {
        return ConvertResult{false, error};
    }

    // Body blocks only: section header/footer blocks are ignored.
    std::vector<std::string> sectionTexts;
    for (const Section& section : doc.sections) {
        std::vector<std::string> blockTexts;
        for (const Block& block : section.blocks) {
            std::string text = renderBlock(block, opts.text.wrapWidth);
            if (!text.empty()) {
                blockTexts.push_back(std::move(text));
            }
        }
        if (!blockTexts.empty()) {
            sectionTexts.push_back(joinStrings(blockTexts, "\n\n"));
        }
    }
    std::string text = joinStrings(sectionTexts, "\n\n");
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }

    // An empty document writes an empty (0-byte) file, for every
    // supported encoding (documented choice, see TextWriter.hpp).
    std::string bytes;
    if (!text.empty()) {
        text += '\n'; // exactly one trailing newline at EOF
        switch (encoding) {
        case Encoding::Utf8:
            bytes = text; // UTF-8 as-is, no BOM
            break;
        case Encoding::Utf16Le:
            bytes = encodeUtf16Le(text);
            break;
        case Encoding::Windows1252:
            bytes = encodeWindows1252(text);
            break;
        }
    }

    std::ofstream out(outputPath, std::ios::binary | std::ios::trunc);
    if (!out) {
        return ConvertResult{false, "Cannot open output file: " + outputPath};
    }
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        return ConvertResult{false, "Failed to write output file: " + outputPath};
    }
    return ConvertResult{true, ""};
}

} // namespace fc
