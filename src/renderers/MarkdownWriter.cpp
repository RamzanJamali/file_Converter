#include "renderers/MarkdownWriter.hpp"

#include <algorithm>
#include <cctype>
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

std::string toLower(std::string_view s)
{
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool isMonoFont(const std::string& fontFamily)
{
    const std::string lower = toLower(fontFamily);
    return lower.find("consolas") != std::string::npos ||
           lower.find("courier") != std::string::npos ||
           lower.find("mono") != std::string::npos;
}

// Escapes only \ ` * _ [ ] and, inside tables, |. Everything else
// (including UTF-8 multibyte sequences) passes through unchanged.
std::string escapeMd(std::string_view text, bool inTable)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c == '\\' || c == '`' || c == '*' || c == '_' || c == '[' ||
            c == ']' || (inTable && c == '|')) {
            out += '\\';
        }
        out += c;
    }
    return out;
}

// Splits on '\n', "\r\n" and lone '\r' (all become one segment break).
std::vector<std::string> splitTextLines(std::string_view text)
{
    std::vector<std::string> lines;
    std::string current;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\r' || c == '\n') {
            lines.push_back(current);
            current.clear();
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
                ++i;
            }
        } else {
            current += c;
        }
    }
    lines.push_back(current);
    return lines;
}

struct InlineOptions {
    bool inTable = false;
    std::string newlineSeparator = "  \n"; // Markdown hard break
};

std::string inlineSegment(const std::string& segment, const TextRun& run,
                          bool inTable)
{
    if (segment.empty()) {
        return "";
    }
    if (isMonoFont(run.style.fontFamily)) {
        // Code span: literal text, no other wrapping or escaping.
        return "`" + segment + "`";
    }
    const std::string escaped = escapeMd(segment, inTable);
    const RunStyle& style = run.style;
    if (!style.bold && !style.italic && !style.strikethrough) {
        return escaped;
    }
    // Keep surrounding spaces outside the markers so that e.g. a
    // styled run "word " still parses back as emphasis followed by
    // a space instead of literal markers.
    std::size_t lead = 0;
    while (lead < escaped.size() &&
           (escaped[lead] == ' ' || escaped[lead] == '\t')) {
        ++lead;
    }
    std::size_t trailEnd = escaped.size();
    while (trailEnd > lead &&
           (escaped[trailEnd - 1] == ' ' || escaped[trailEnd - 1] == '\t')) {
        --trailEnd;
    }
    if (trailEnd == lead) {
        return escaped; // all whitespace
    }
    std::string core = escaped.substr(lead, trailEnd - lead);
    if (style.bold && style.italic) {
        core = "***" + core + "***";
    } else if (style.bold) {
        core = "**" + core + "**";
    } else if (style.italic) {
        core = "*" + core + "*";
    }
    if (style.strikethrough) {
        core = "~~" + core + "~~";
    }
    return escaped.substr(0, lead) + core + escaped.substr(trailEnd);
}

std::string inlineParagraph(const Paragraph& paragraph,
                            const InlineOptions& options)
{
    std::string out;
    for (const TextRun& run : paragraph.runs) {
        const std::vector<std::string> segments = splitTextLines(run.text);
        for (std::size_t i = 0; i < segments.size(); ++i) {
            if (i > 0) {
                out += options.newlineSeparator;
            }
            out += inlineSegment(segments[i], run, options.inTable);
        }
    }
    return out;
}

// Fenced-code heuristic: every non-empty run uses a monospace font
// and the paragraph is either multi-line or a single run (the shape
// the Markdown parser produces for a fence). Such paragraphs are
// emitted with their plain text inside a ``` fence.
bool isFenceParagraph(const Paragraph& paragraph)
{
    bool anyText = false;
    std::size_t textRuns = 0;
    for (const TextRun& run : paragraph.runs) {
        if (run.text.empty()) {
            continue;
        }
        anyText = true;
        ++textRuns;
        if (!isMonoFont(run.style.fontFamily)) {
            return false;
        }
    }
    if (!anyText) {
        return false;
    }
    const std::string plain = paragraph.plainText();
    return plain.find('\n') != std::string::npos ||
           plain.find('\r') != std::string::npos || textRuns == 1;
}

std::string renderFence(const Paragraph& paragraph)
{
    std::vector<std::string> lines;
    for (const std::string& line : splitTextLines(paragraph.plainText())) {
        lines.push_back(line);
    }
    while (!lines.empty() && lines.back().empty()) {
        lines.pop_back();
    }
    return "```\n" + joinStrings(lines, "\n") + "\n```";
}

std::string trimSpacesTabs(std::string_view s)
{
    std::size_t begin = 0;
    while (begin < s.size() && (s[begin] == ' ' || s[begin] == '\t')) {
        ++begin;
    }
    std::size_t end = s.size();
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t')) {
        --end;
    }
    return std::string(s.substr(begin, end - begin));
}

std::string cellMarkdownText(const TableCell& cell)
{
    std::vector<std::string> paragraphs;
    for (const Paragraph& paragraph : cell.paragraphs) {
        paragraphs.push_back(inlineParagraph(
            paragraph, InlineOptions{true, "<br>"}));
    }
    return joinStrings(paragraphs, "<br>");
}

// Expands a table row to the full grid width: a colspan cell's text
// goes in its first column, covered columns stay empty, and rows
// shorter than the grid are padded with empty cells.
std::vector<std::string> expandedRow(const std::vector<TableCell>& row,
                                     std::size_t columns,
                                     const std::vector<std::string>& cellTexts)
{
    std::vector<std::string> grid(columns, "");
    std::size_t col = 0;
    for (std::size_t i = 0; i < row.size() && col < columns; ++i) {
        grid[col] = cellTexts[i];
        const int span = std::max(1, row[i].colspan);
        col += static_cast<std::size_t>(span);
    }
    return grid;
}

std::size_t tableColumns(const Table& table)
{
    std::size_t columns = 0;
    for (const auto& row : table.rows) {
        std::size_t width = 0;
        for (const TableCell& cell : row) {
            width += static_cast<std::size_t>(std::max(1, cell.colspan));
        }
        columns = std::max(columns, width);
    }
    return columns;
}

std::string renderTable(const Table& table)
{
    if (table.rows.empty()) {
        return "";
    }
    const std::size_t columns = tableColumns(table);
    if (columns == 0) {
        return "";
    }
    std::vector<std::string> lines;
    for (std::size_t r = 0; r < table.rows.size(); ++r) {
        std::vector<std::string> cellTexts;
        for (const TableCell& cell : table.rows[r]) {
            cellTexts.push_back(cellMarkdownText(cell));
        }
        const std::vector<std::string> grid =
            expandedRow(table.rows[r], columns, cellTexts);
        lines.push_back("| " + joinStrings(grid, " | ") + " |");
        if (r == 0) {
            // The first row is the GFM header row regardless of
            // hasHeaderRow (valid GFM needs a separator after it).
            const std::vector<std::string> separator(columns, "---");
            lines.push_back("| " + joinStrings(separator, " | ") + " |");
        }
    }
    return joinStrings(lines, "\n");
}

std::vector<std::string> splitOnNewline(std::string_view text)
{
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t newline = text.find('\n', start);
        if (newline == std::string::npos) {
            lines.push_back(std::string(text.substr(start)));
            break;
        }
        lines.push_back(std::string(text.substr(start, newline - start)));
        start = newline + 1;
    }
    return lines;
}

} // namespace

Format MarkdownWriter::format() const
{
    return Format::Markdown;
}

ConvertResult MarkdownWriter::render(const Document& doc,
                                     const std::string& outputPath,
                                     const ConversionOptions& /*opts*/,
                                     const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    std::string error;
    if (!createParentDirectories(outputPath, error)) {
        return ConvertResult{false, error};
    }

    std::string out;
    bool lastWasList = false;

    struct ListState {
        bool active = false;
        ListKind kind = ListKind::None;
        int level = 0;
        int counter = 1;
    };
    ListState listState;

    const auto appendBlock = [&](const std::string& rendered, bool isList) {
        if (rendered.empty()) {
            return;
        }
        if (!out.empty()) {
            // List items stay tight (single newline); every other
            // block boundary is a blank line.
            out += (isList && lastWasList) ? "\n" : "\n\n";
        }
        out += rendered;
        lastWasList = isList;
    };

    // Body blocks only: section header/footer blocks are ignored.
    for (const Section& section : doc.sections) {
        listState = ListState{};
        for (const Block& block : section.blocks) {
            if (const Paragraph* paragraph = std::get_if<Paragraph>(&block)) {
                if (paragraph->plainText().empty()) {
                    continue;
                }
                if (paragraph->headingLevel > 0) {
                    listState = ListState{};
                    const int level = std::min(6, paragraph->headingLevel);
                    const std::string content = trimSpacesTabs(
                        inlineParagraph(*paragraph, InlineOptions{false, " "}));
                    if (content.empty()) {
                        continue;
                    }
                    appendBlock(std::string(static_cast<std::size_t>(level), '#') +
                                    " " + content,
                                false);
                } else if (paragraph->listKind != ListKind::None) {
                    const bool sameList = listState.active &&
                                          listState.kind == paragraph->listKind &&
                                          listState.level == paragraph->listLevel;
                    if (!sameList) {
                        listState = ListState{true, paragraph->listKind,
                                              paragraph->listLevel, 1};
                    }
                    std::string marker;
                    if (paragraph->listKind == ListKind::Numbered) {
                        marker = std::to_string(listState.counter) + ". ";
                        ++listState.counter;
                    } else {
                        marker = "- ";
                    }
                    const int level = std::max(0, paragraph->listLevel);
                    const std::string indent =
                        std::string(static_cast<std::size_t>(level) * 2, ' ');
                    const std::string prefix = indent + marker;
                    const std::string continuation(prefix.size(), ' ');
                    const std::string content =
                        inlineParagraph(*paragraph, InlineOptions{});
                    std::vector<std::string> lines = splitOnNewline(content);
                    if (lines.empty()) {
                        lines.push_back("");
                    }
                    std::vector<std::string> itemLines;
                    itemLines.push_back(prefix + lines[0]);
                    for (std::size_t i = 1; i < lines.size(); ++i) {
                        itemLines.push_back(continuation + lines[i]);
                    }
                    std::string rendered = joinStrings(itemLines, "\n");
                    while (!rendered.empty() &&
                           (rendered.back() == ' ' || rendered.back() == '\t')) {
                        rendered.pop_back();
                    }
                    appendBlock(rendered, true);
                } else if (isFenceParagraph(*paragraph)) {
                    listState = ListState{};
                    appendBlock(renderFence(*paragraph), false);
                } else {
                    listState = ListState{};
                    appendBlock(inlineParagraph(*paragraph, InlineOptions{}),
                                false);
                }
            } else if (const Table* table = std::get_if<Table>(&block)) {
                listState = ListState{};
                appendBlock(renderTable(*table), false);
            } else if (const ImageBlock* image =
                           std::get_if<ImageBlock>(&block)) {
                listState = ListState{};
                appendBlock("![" + escapeMd(image->altText, false) + "](" +
                                image->sourcePath + ")",
                            false);
            }
        }
    }

    // Exactly one trailing newline; an empty document is an empty file.
    std::string bytes;
    if (!out.empty()) {
        while (!out.empty() &&
               (out.back() == '\n' || out.back() == '\r' ||
                out.back() == ' ' || out.back() == '\t')) {
            out.pop_back();
        }
        if (!out.empty()) {
            bytes = out + "\n";
        }
    }

    std::ofstream file(outputPath, std::ios::binary | std::ios::trunc);
    if (!file) {
        return ConvertResult{false, "Cannot open output file: " + outputPath};
    }
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!file) {
        return ConvertResult{false, "Failed to write output file: " + outputPath};
    }
    return ConvertResult{true, ""};
}

} // namespace fc
