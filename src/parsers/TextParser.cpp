#include "parsers/TextParser.hpp"

#include "parsers/TextDecode.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fc {

namespace {

std::string trimRightSpacesTabs(std::string_view s)
{
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

void flushParagraph(std::vector<Block>& blocks, const std::string& text)
{
    Paragraph paragraph;
    TextRun run; // defaults: fontFamily="" (renderer default), 11pt
    run.text = text;
    paragraph.runs.push_back(std::move(run));
    blocks.push_back(std::move(paragraph));
}

} // namespace

Format TextParser::format() const
{
    return Format::Text;
}

ConvertResult TextParser::parse(const std::string& inputPath, Document& out,
                                const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    std::string rawBytes;
    if (!parsers_detail::readFileBytes(inputPath, rawBytes)) {
        return ConvertResult{false, "Cannot open input file: " + inputPath};
    }

    // Decoding (see parsers/TextDecode.hpp): UTF-8 BOM stripped;
    // UTF-16LE/BE BOM decoded incl. surrogate pairs (odd trailing byte
    // ignored); no BOM -> strict UTF-8, invalid UTF-8 -> Windows-1252;
    // BOM-less UTF-16LE heuristic applied before the fallback.
    // NUL bytes are dropped. CRLF and lone CR are normalised to LF.
    const std::string text = parsers_detail::normalizeNewlines(
        parsers_detail::decodeTextBytes(rawBytes));

    Document doc;
    doc.title = std::filesystem::path(inputPath).stem().string();
    Section section; // the single default section (also for empty files)

    // Paragraphs: split on blank lines (empty after trimming trailing
    // spaces/tabs). Consecutive non-blank lines form ONE Paragraph whose
    // single TextRun joins the lines with '\n' (trailing spaces/tabs
    // trimmed per line, leading spaces preserved).
    std::string current;
    bool inParagraph = false;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t newline = text.find('\n', start);
        const std::string_view line =
            newline == std::string::npos
                ? std::string_view(text).substr(start)
                : std::string_view(text).substr(start, newline - start);
        const std::string trimmed = trimRightSpacesTabs(line);
        if (trimmed.empty()) {
            if (inParagraph) {
                flushParagraph(section.blocks, current);
                current.clear();
                inParagraph = false;
            }
        } else {
            if (inParagraph) {
                current += '\n';
            }
            current += trimmed;
            inParagraph = true;
        }
        if (newline == std::string::npos) {
            break;
        }
        start = newline + 1;
    }
    if (inParagraph) {
        flushParagraph(section.blocks, current);
    }

    doc.sections.push_back(std::move(section));
    out = std::move(doc);
    return ConvertResult{true, ""};
}

} // namespace fc
