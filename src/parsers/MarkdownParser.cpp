#include "parsers/MarkdownParser.hpp"

#include "parsers/TextDecode.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

// Phase 2A Markdown subset (line-based; GFM tables included).
// Supported: fenced code (``` / ~~~), ATX headings, basic Setext headings,
// GFM tables, bullet/numbered lists (flattened, level = indent/2 capped
// at 4), blockquotes (all runs italic), horizontal rules (emitted as a
// Paragraph with run "-----"), and paragraphs. Inline: **bold**,
// __bold__, *italic*, _italic_, ***bold-italic***, ~~strike~~, `code`
// (Consolas), [text](url) (text only, URL dropped), ![alt](path) images
// (local files only), backslash escapes of ASCII punctuation. Unmatched
// markers are emitted literally; nested emphasis is best-effort.
// Heading spacing is per-level: H1 12/6, H2 10/5, H3 8/4, H4-H5 6/3,
// H6 4/2 (spaceBefore/spaceAfter, pts).
// Limitations: no indented code blocks, no HTML blocks/inline HTML, no
// reference links/images, no autolinks, no link titles kept (dropped),
// no remote (http/https/data:) images fetched (alt text run instead),
// no nested blockquotes (only the first '>' is stripped), no lazy
// blockquote/list continuations (list continuations must be indented),
// no loose lists (a blank line ends the item), no backslash hard breaks,
// table cells are single-line (no pipes via \| splitting beyond \|
// unescaping), emphasis flanking rules are approximated (markers whose
// content starts/ends with whitespace stay literal; '_' does not open
// inside a word).

namespace fc {

namespace {

bool isSpaceTab(char c)
{
    return c == ' ' || c == '\t';
}

bool isAsciiPunct(char c)
{
    return (c >= '!' && c <= '/') || (c >= ':' && c <= '@') ||
           (c >= '[' && c <= '`') || (c >= '{' && c <= '~');
}

bool isAlnumAscii(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z');
}

std::string trimView(std::string_view s)
{
    while (!s.empty() && isSpaceTab(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && isSpaceTab(s.back())) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

std::string trimRightView(std::string_view s)
{
    while (!s.empty() && isSpaceTab(s.back())) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

std::string trimLeftView(std::string_view s)
{
    while (!s.empty() && isSpaceTab(s.front())) {
        s.remove_prefix(1);
    }
    return std::string(s);
}

bool isBlankLine(std::string_view s)
{
    for (const char c : s) {
        if (!isSpaceTab(c)) {
            return false;
        }
    }
    return true;
}

// Visual columns of leading whitespace (space = 1, tab = 4).
std::size_t leadingIndentColumns(std::string_view s)
{
    std::size_t columns = 0;
    for (const char c : s) {
        if (c == ' ') {
            ++columns;
        } else if (c == '\t') {
            columns += 4;
        } else {
            break;
        }
    }
    return columns;
}

// Content after up to 3 leading spaces; nullopt when indented 4+ spaces
// (or a tab) deep, i.e. not a block marker position.
std::optional<std::string_view> afterUpTo3Spaces(std::string_view s)
{
    std::size_t i = 0;
    while (i < s.size() && s[i] == ' ' && i < 3) {
        ++i;
    }
    if (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        return std::nullopt;
    }
    return s.substr(i);
}

std::vector<std::string> splitLines(const std::string& text)
{
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t newline = text.find('\n', start);
        if (newline == std::string::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, newline - start));
        start = newline + 1;
    }
    return lines;
}

// Join paragraph lines: segments trimmed, joined with ' ', except a line
// ending in 2+ spaces (hard break) joins with '\n'.
std::string joinMarkdownLines(const std::vector<std::string>& rawLines)
{
    std::string out;
    for (std::size_t i = 0; i < rawLines.size(); ++i) {
        if (i > 0) {
            const std::string& prev = rawLines[i - 1];
            std::size_t trailingSpaces = 0;
            while (trailingSpaces < prev.size() &&
                   prev[prev.size() - 1 - trailingSpaces] == ' ') {
                ++trailingSpaces;
            }
            out += (trailingSpaces >= 2 ? '\n' : ' ');
        }
        out += trimView(rawLines[i]);
    }
    return out;
}

bool sameStyle(const RunStyle& a, const RunStyle& b)
{
    return a.fontFamily == b.fontFamily && a.fontSizePt == b.fontSizePt &&
           a.bold == b.bold && a.italic == b.italic &&
           a.underline == b.underline && a.strikethrough == b.strikethrough &&
           a.color == b.color;
}

// ---------------------------------------------------------------- inline

using InlineItem = std::variant<TextRun, ImageBlock>;

struct InlineContext {
    std::filesystem::path baseDir;
};

// Finds the next occurrence of marker at/after from, skipping
// backslash-escaped characters. Returns nullopt if none.
std::optional<std::size_t> findMarker(std::string_view text, std::size_t from,
                                      std::string_view marker)
{
    std::size_t i = from;
    while (i < text.size()) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            i += 2;
            continue;
        }
        if (text.compare(i, marker.size(), marker) == 0) {
            return i;
        }
        ++i;
    }
    return std::nullopt;
}

// Closing single '*'/'_' for emphasis: a lone marker (for '*', a '**'
// pair is skipped over when it has its own closing '**') whose content
// does not end with whitespace. For '_' the closing marker must not be
// followed by an alphanumeric (intraword rule).
std::optional<std::size_t> findSingleClosing(std::string_view text,
                                             std::size_t from, char marker)
{
    std::size_t i = from;
    while (i < text.size()) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            i += 2;
            continue;
        }
        if (text[i] == marker && i > from && !isSpaceTab(text[i - 1])) {
            if (marker == '*') {
                std::size_t run = 0;
                while (i + run < text.size() && text[i + run] == '*') {
                    ++run;
                }
                if (run >= 2) {
                    const auto afterPair = findMarker(text, i + 2, "**");
                    if (afterPair) {
                        i = *afterPair + 2;
                        continue;
                    }
                    return i; // unbalanced '**': first '*' closes
                }
            }
            if (marker == '_' && i + 1 < text.size() &&
                isAlnumAscii(text[i + 1])) {
                ++i;
                continue;
            }
            return i;
        }
        ++i;
    }
    return std::nullopt;
}

bool emphasisContentOk(std::string_view inner)
{
    return !inner.empty() && !isSpaceTab(inner.front()) &&
           !isSpaceTab(inner.back());
}

// Parses "[text](dest)" with text starting at bracketPos (the '[').
// linkText/dest are raw inner slices; endPos is just past ')'.
bool tryParseLinkLike(std::string_view text, std::size_t bracketPos,
                      std::string_view& linkText, std::string_view& destRaw,
                      std::size_t& endPos)
{
    int depth = 0;
    std::size_t closeBracket = std::string_view::npos;
    for (std::size_t i = bracketPos; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            ++i;
            continue;
        }
        if (text[i] == '[') {
            ++depth;
        } else if (text[i] == ']' && --depth == 0) {
            closeBracket = i;
            break;
        }
    }
    if (closeBracket == std::string_view::npos ||
        closeBracket + 1 >= text.size() || text[closeBracket + 1] != '(') {
        return false;
    }
    const auto closeParen = findMarker(text, closeBracket + 2, ")");
    if (!closeParen) {
        return false;
    }
    linkText = text.substr(bracketPos + 1, closeBracket - bracketPos - 1);
    destRaw = text.substr(closeBracket + 2, *closeParen - closeBracket - 2);
    endPos = *closeParen + 1;
    return true;
}

// Destination token of "(...)": "<dest>" or first whitespace-separated
// token (any title after it is dropped).
std::string extractDestination(std::string_view raw)
{
    const std::string trimmed = trimView(raw);
    if (!trimmed.empty() && trimmed.front() == '<') {
        const std::size_t close = trimmed.find('>');
        if (close != std::string::npos) {
            return trimmed.substr(1, close - 1);
        }
    }
    std::size_t end = 0;
    while (end < trimmed.size() && !isSpaceTab(trimmed[end])) {
        ++end;
    }
    return trimmed.substr(0, end);
}

std::string mimeForImagePath(const std::filesystem::path& path)
{
    std::string ext = path.extension().string();
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    // ImageBlock mime by extension (unknown extensions keep the file
    // but are reported as application/octet-stream).
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    if (ext == ".svg") return "image/svg+xml";
    return "application/octet-stream";
}

class InlineParser {
public:
    explicit InlineParser(InlineContext ctx) : m_ctx(std::move(ctx)) {}

    std::vector<InlineItem> parse(std::string_view text, const RunStyle& base)
    {
        std::vector<InlineItem> items;
        parseInto(text, base, items);
        mergeAdjacent(items);
        return items;
    }

private:
    static void mergeAdjacent(std::vector<InlineItem>& items)
    {
        std::vector<InlineItem> merged;
        for (InlineItem& item : items) {
            if (auto* run = std::get_if<TextRun>(&item)) {
                if (run->text.empty()) {
                    continue;
                }
                if (!merged.empty()) {
                    if (auto* prev = std::get_if<TextRun>(&merged.back());
                        prev != nullptr && sameStyle(prev->style, run->style)) {
                        prev->text += run->text;
                        continue;
                    }
                }
            }
            merged.push_back(std::move(item));
        }
        items = std::move(merged);
    }

    static void pushRun(std::vector<InlineItem>& out, const RunStyle& style,
                        const std::string& text)
    {
        if (text.empty()) {
            return;
        }
        TextRun run;
        run.text = text;
        run.style = style;
        out.push_back(std::move(run));
    }

    void handleImage(std::string_view altRaw, std::string_view destRaw,
                     const RunStyle& style, std::vector<InlineItem>& out)
    {
        const std::string alt = trimView(altRaw);
        const std::string dest = extractDestination(destRaw);
        const bool remote =
            dest.starts_with("http://") || dest.starts_with("https://") ||
            dest.starts_with("//") || dest.starts_with("data:");
        if (!dest.empty() && !remote) {
            std::filesystem::path resolved(dest);
            if (resolved.is_relative()) {
                resolved = m_ctx.baseDir / resolved;
            }
            std::error_code ec;
            if (std::filesystem::is_regular_file(resolved, ec)) {
                std::string bytes;
                if (parsers_detail::readFileBytes(resolved.string(), bytes)) {
                    ImageBlock image;
                    image.bytes.assign(bytes.begin(), bytes.end());
                    image.mimeType = mimeForImagePath(resolved);
                    image.sourcePath = resolved.string();
                    image.widthPt = 0; // auto
                    image.heightPt = 0; // auto
                    image.altText = alt;
                    out.push_back(std::move(image));
                    return;
                }
            }
        }
        // Missing/remote image: alt text only, never a failure.
        pushRun(out, style, alt);
    }

    void parseInto(std::string_view text, const RunStyle& style,
                   std::vector<InlineItem>& out)
    {
        std::string buf;
        const auto flush = [&]() {
            pushRun(out, style, buf);
            buf.clear();
        };

        std::size_t i = 0;
        while (i < text.size()) {
            const char c = text[i];

            // Backslash escape of ASCII punctuation -> literal char.
            if (c == '\\' && i + 1 < text.size() &&
                isAsciiPunct(text[i + 1])) {
                buf += text[i + 1];
                i += 2;
                continue;
            }

            // Code span: a run of backticks closed by an equal run.
            if (c == '`') {
                std::size_t runLen = 0;
                while (i + runLen < text.size() && text[i + runLen] == '`') {
                    ++runLen;
                }
                std::optional<std::size_t> close;
                for (std::size_t j = i + runLen; j < text.size();) {
                    if (text[j] != '`') {
                        ++j;
                        continue;
                    }
                    std::size_t len = 0;
                    while (j + len < text.size() && text[j + len] == '`') {
                        ++len;
                    }
                    if (len == runLen) {
                        close = j;
                        break;
                    }
                    j += len;
                }
                if (close) {
                    flush();
                    std::string_view content =
                        text.substr(i + runLen, *close - i - runLen);
                    // CommonMark: strip one leading+trailing space when
                    // present on both sides and content is not all spaces.
                    if (content.size() >= 2 && content.front() == ' ' &&
                        content.back() == ' ' &&
                        trimView(content).size() > 0) {
                        content = content.substr(1, content.size() - 2);
                    }
                    RunStyle codeStyle = style;
                    codeStyle.fontFamily = "Consolas";
                    pushRun(out, codeStyle, std::string(content));
                    i = *close + runLen;
                    continue;
                }
                buf.append(text.substr(i, runLen));
                i += runLen;
                continue;
            }

            // Image: ![alt](dest)
            if (c == '!' && i + 1 < text.size() && text[i + 1] == '[') {
                std::string_view alt;
                std::string_view dest;
                std::size_t end = 0;
                if (tryParseLinkLike(text, i + 1, alt, dest, end)) {
                    flush();
                    handleImage(alt, dest, style, out);
                    i = end;
                    continue;
                }
                buf += c;
                ++i;
                continue;
            }

            // Link: [text](url) -> runs of text only, URL dropped.
            if (c == '[') {
                std::string_view linkText;
                std::string_view dest;
                std::size_t end = 0;
                if (tryParseLinkLike(text, i, linkText, dest, end)) {
                    flush();
                    parseInto(linkText, style, out);
                    i = end;
                    continue;
                }
                buf += c;
                ++i;
                continue;
            }

            // Strikethrough ~~x~~
            if (c == '~' && i + 1 < text.size() && text[i + 1] == '~') {
                const auto close = findMarker(text, i + 2, "~~");
                if (close && emphasisContentOk(text.substr(i + 2, *close - i - 2))) {
                    flush();
                    RunStyle strike = style;
                    strike.strikethrough = true;
                    parseInto(text.substr(i + 2, *close - i - 2), strike, out);
                    i = *close + 2;
                    continue;
                }
            }

            const bool underscoreWord =
                (c == '_') && i > 0 && isAlnumAscii(text[i - 1]);

            // ***x*** / ___x***: bold + italic (best-effort nesting).
            if ((c == '*' || (c == '_' && !underscoreWord)) && i + 2 < text.size() &&
                text[i + 1] == c && text[i + 2] == c) {
                const std::string marker(3, c);
                const auto close = findMarker(text, i + 3, marker);
                if (close &&
                    emphasisContentOk(text.substr(i + 3, *close - i - 3))) {
                    flush();
                    RunStyle both = style;
                    both.bold = true;
                    both.italic = true;
                    parseInto(text.substr(i + 3, *close - i - 3), both, out);
                    i = *close + 3;
                    continue;
                }
            }

            // **x** / __x__: bold.
            if ((c == '*' || (c == '_' && !underscoreWord)) && i + 1 < text.size() &&
                text[i + 1] == c) {
                const std::string marker(2, c);
                const auto close = findMarker(text, i + 2, marker);
                if (close &&
                    emphasisContentOk(text.substr(i + 2, *close - i - 2))) {
                    flush();
                    RunStyle bold = style;
                    bold.bold = true;
                    parseInto(text.substr(i + 2, *close - i - 2), bold, out);
                    i = *close + 2;
                    continue;
                }
            }

            // *x* / _x_: italic.
            if (c == '*' || (c == '_' && !underscoreWord)) {
                const auto close = findSingleClosing(text, i + 1, c);
                if (close && emphasisContentOk(text.substr(i + 1, *close - i - 1))) {
                    flush();
                    RunStyle italic = style;
                    italic.italic = true;
                    parseInto(text.substr(i + 1, *close - i - 1), italic, out);
                    i = *close + 1;
                    continue;
                }
            }

            buf += c;
            ++i;
        }
        flush();
    }

    InlineContext m_ctx;
};

std::string inlinePlainText(const std::vector<InlineItem>& items)
{
    std::string out;
    for (const InlineItem& item : items) {
        if (const auto* run = std::get_if<TextRun>(&item)) {
            out += run->text;
        } else if (const auto* image = std::get_if<ImageBlock>(&item)) {
            out += image->altText;
        }
    }
    return out;
}

// Emits inline items as blocks: runs accumulate into Paragraphs shaped
// by tmpl; each ImageBlock splits the paragraph and becomes its own
// block. A paragraph with no runs is still emitted when the segment
// produced no blocks at all (e.g. an empty heading/list item).
void appendInlineBlocks(std::vector<Block>& blocks,
                        const std::vector<InlineItem>& items,
                        const Paragraph& tmpl)
{
    Paragraph current = tmpl;
    const std::size_t blocksBefore = blocks.size();
    for (const InlineItem& item : items) {
        if (const auto* run = std::get_if<TextRun>(&item)) {
            current.runs.push_back(*run);
        } else if (const auto* image = std::get_if<ImageBlock>(&item)) {
            if (!current.runs.empty()) {
                blocks.push_back(std::move(current));
                current = tmpl;
            }
            blocks.push_back(*image);
        }
    }
    if (!current.runs.empty() || blocks.size() == blocksBefore) {
        blocks.push_back(std::move(current));
    }
}

// ---------------------------------------------------------------- blocks

struct FenceInfo {
    char ch = '`';
    std::size_t len = 0;
};

std::optional<FenceInfo> matchFenceOpen(std::string_view line)
{
    const auto content = afterUpTo3Spaces(line);
    if (!content || content->size() < 3) {
        return std::nullopt;
    }
    const char ch = (*content)[0];
    if (ch != '`' && ch != '~') {
        return std::nullopt;
    }
    std::size_t len = 0;
    while (len < content->size() && (*content)[len] == ch) {
        ++len;
    }
    if (len < 3) {
        return std::nullopt;
    }
    return FenceInfo{ch, len};
}

bool isFenceClose(std::string_view line, const FenceInfo& fence)
{
    const auto content = afterUpTo3Spaces(line);
    if (!content) {
        return false;
    }
    std::size_t len = 0;
    while (len < content->size() && (*content)[len] == fence.ch) {
        ++len;
    }
    return len >= fence.len && isBlankLine(content->substr(len));
}

// "# text" .. "###### text" (trailing closing #'s stripped).
std::optional<std::pair<int, std::string>> matchAtxHeading(std::string_view line)
{
    const auto content = afterUpTo3Spaces(line);
    if (!content) {
        return std::nullopt;
    }
    std::size_t level = 0;
    while (level < content->size() && (*content)[level] == '#') {
        ++level;
    }
    if (level == 0 || level > 6) {
        return std::nullopt;
    }
    if (level < content->size() &&
        !isSpaceTab((*content)[level])) {
        return std::nullopt;
    }
    std::string text = trimView(content->substr(level));
    // Strip an optional closing sequence ("## Title ##").
    std::size_t hashes = 0;
    while (hashes < text.size() && text[text.size() - 1 - hashes] == '#') {
        ++hashes;
    }
    if (hashes > 0 && hashes < text.size() &&
        isSpaceTab(text[text.size() - hashes - 1])) {
        text = trimRightView(
            std::string_view(text).substr(0, text.size() - hashes));
    } else if (hashes == text.size()) {
        text.clear();
    }
    return std::pair{static_cast<int>(level), std::move(text)};
}

bool isThematicBreak(std::string_view line)
{
    const auto content = afterUpTo3Spaces(line);
    if (!content) {
        return false;
    }
    std::string squashed;
    for (const char c : *content) {
        if (!isSpaceTab(c)) {
            squashed += c;
        }
    }
    if (squashed.size() < 3) {
        return false;
    }
    const char ch = squashed[0];
    if (ch != '-' && ch != '*' && ch != '_') {
        return false;
    }
    return std::all_of(squashed.begin(), squashed.end(),
                       [ch](char c) { return c == ch; });
}

// Setext underline: "===" (H1) or "---" (H2), one or more chars.
std::optional<int> setextLevel(std::string_view line)
{
    const std::string trimmed = trimView(line);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    if (std::all_of(trimmed.begin(), trimmed.end(),
                    [](char c) { return c == '='; })) {
        return 1;
    }
    if (std::all_of(trimmed.begin(), trimmed.end(),
                    [](char c) { return c == '-'; })) {
        return 2;
    }
    return std::nullopt;
}

struct ListMatch {
    std::size_t indentColumns = 0;
    bool numbered = false;
    int number = 0;
    std::string content;
};

std::optional<ListMatch> matchListItem(std::string_view line)
{
    std::size_t i = 0;
    std::size_t indent = 0;
    while (i < line.size() && isSpaceTab(line[i])) {
        indent += (line[i] == '\t' ? 4 : 1);
        ++i;
    }
    if (i >= line.size()) {
        return std::nullopt;
    }
    ListMatch match;
    match.indentColumns = indent;
    const char c = line[i];
    if (c == '-' || c == '*' || c == '+') {
        if (i + 1 < line.size() && !isSpaceTab(line[i + 1])) {
            return std::nullopt;
        }
        match.numbered = false;
        match.content = trimLeftView(line.substr(i + 1));
        return match;
    }
    if (c >= '0' && c <= '9') {
        std::size_t j = i;
        long value = 0;
        while (j < line.size() && line[j] >= '0' && line[j] <= '9') {
            value = value * 10 + (line[j] - '0');
            ++j;
        }
        if (j >= line.size() || (line[j] != '.' && line[j] != ')')) {
            return std::nullopt;
        }
        if (j + 1 < line.size() && !isSpaceTab(line[j + 1])) {
            return std::nullopt;
        }
        match.numbered = true;
        match.number = static_cast<int>(value);
        match.content = trimLeftView(line.substr(j + 1));
        return match;
    }
    return std::nullopt;
}

bool matchBlockquoteLine(std::string_view line, std::string& contentOut)
{
    const auto content = afterUpTo3Spaces(line);
    if (!content || content->empty() || (*content)[0] != '>') {
        return false;
    }
    std::string_view rest = content->substr(1);
    if (!rest.empty() && isSpaceTab(rest.front())) {
        rest.remove_prefix(1); // one optional space
    }
    contentOut = std::string(rest);
    return true;
}

// Splits a table row on unescaped '|', unescaping "\|" to '|', trimming
// cells, and dropping the empty edge cells from leading/trailing pipes.
std::vector<std::string> splitTableRow(std::string_view line)
{
    std::vector<std::string> cells;
    std::string current;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '|') {
            current += '|';
            ++i;
        } else if (line[i] == '|') {
            cells.push_back(trimView(current));
            current.clear();
        } else {
            current += line[i];
        }
    }
    cells.push_back(trimView(current));
    const std::string trimmed = trimView(line);
    if (!cells.empty() && !trimmed.empty() && trimmed.front() == '|') {
        cells.erase(cells.begin());
    }
    if (!cells.empty() && trimmed.size() > 1 && trimmed.back() == '|' &&
        trimmed[trimmed.size() - 2] != '\\') {
        cells.pop_back();
    }
    return cells;
}

bool parseTableSeparator(std::string_view line,
                         std::vector<Alignment>& alignments)
{
    const std::vector<std::string> cells = splitTableRow(line);
    if (cells.empty()) {
        return false;
    }
    alignments.clear();
    for (const std::string& cell : cells) {
        if (cell.empty()) {
            return false;
        }
        const bool leftColon = cell.front() == ':';
        const bool rightColon = cell.back() == ':';
        std::size_t dashes = 0;
        for (std::size_t i = 0; i < cell.size(); ++i) {
            const char c = cell[i];
            if (c == '-') {
                ++dashes;
                continue;
            }
            const bool edgeColon =
                (c == ':' && i == 0 && leftColon) ||
                (c == ':' && i + 1 == cell.size() && rightColon);
            if (!edgeColon) {
                return false;
            }
        }
        if (dashes == 0) {
            return false;
        }
        if (leftColon && rightColon) {
            alignments.push_back(Alignment::Center);
        } else if (rightColon) {
            alignments.push_back(Alignment::Right);
        } else {
            alignments.push_back(Alignment::Left);
        }
    }
    return true;
}

bool isTableStart(const std::vector<std::string>& lines, std::size_t index)
{
    if (lines[index].find('|') == std::string::npos || index + 1 >= lines.size()) {
        return false;
    }
    std::vector<Alignment> alignments;
    if (!parseTableSeparator(lines[index + 1], alignments)) {
        return false;
    }
    return splitTableRow(lines[index]).size() == alignments.size() &&
           !alignments.empty();
}

bool startsNewBlock(const std::vector<std::string>& lines, std::size_t index)
{
    const std::string& line = lines[index];
    if (matchFenceOpen(line) || matchAtxHeading(line) ||
        isThematicBreak(line) || isTableStart(lines, index)) {
        return true;
    }
    std::string quoteContent;
    if (matchBlockquoteLine(line, quoteContent)) {
        return true;
    }
    if (const auto item = matchListItem(line)) {
        // Bullet lists interrupt a paragraph; ordered lists only when
        // starting at 1 (CommonMark rule, documented approximation).
        return !item->numbered || item->number == 1;
    }
    return false;
}

// Per-level heading spacing (pts), documented in the file header.
void headingSpacing(int level, double& before, double& after)
{
    switch (level) {
    case 1: before = 12; after = 6; break;
    case 2: before = 10; after = 5; break;
    case 3: before = 8; after = 4; break;
    case 4: before = 6; after = 3; break;
    case 5: before = 6; after = 3; break;
    default: before = 4; after = 2; break; // level 6
    }
}

} // namespace

Format MarkdownParser::format() const
{
    return Format::Markdown;
}

ConvertResult MarkdownParser::parse(const std::string& inputPath, Document& out,
                                    const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    std::string rawBytes;
    if (!parsers_detail::readFileBytes(inputPath, rawBytes)) {
        return ConvertResult{false, "Cannot open input file: " + inputPath};
    }

    // UTF-8 read: BOM stripped, invalid sequences -> U+FFFD (see
    // parsers/TextDecode.hpp). CRLF/lone CR normalised to LF.
    const std::string text = parsers_detail::normalizeNewlines(
        parsers_detail::decodeMarkdownBytes(rawBytes));
    const std::vector<std::string> lines = splitLines(text);

    const std::filesystem::path inputFsPath(inputPath);
    InlineContext inlineCtx{inputFsPath.parent_path()};
    InlineParser inlineParser(inlineCtx);

    Document doc;
    const std::string stem = inputFsPath.stem().string();
    doc.title = stem; // replaced by the first H1 below when present
    Section section;
    std::optional<std::string> firstH1;

    const auto noteH1 = [&firstH1](int level,
                                   const std::vector<InlineItem>& items) {
        if (level == 1 && !firstH1) {
            std::string plain = inlinePlainText(items);
            if (!trimView(plain).empty()) {
                firstH1 = std::move(plain);
            }
        }
    };

    std::size_t i = 0;
    while (i < lines.size()) {
        const std::string& line = lines[i];
        if (isBlankLine(line)) {
            ++i;
            continue;
        }

        // Fenced code: one Paragraph, Consolas 9pt, lines joined '\n'
        // (no trailing newline). Unterminated fence: rest of file.
        if (const auto fence = matchFenceOpen(line)) {
            ++i;
            std::vector<std::string> codeLines;
            while (i < lines.size() && !isFenceClose(lines[i], *fence)) {
                codeLines.push_back(lines[i]);
                ++i;
            }
            if (i < lines.size()) {
                ++i; // closing fence
            }
            Paragraph paragraph;
            TextRun run;
            for (std::size_t k = 0; k < codeLines.size(); ++k) {
                if (k > 0) {
                    run.text += '\n';
                }
                run.text += codeLines[k];
            }
            run.style.fontFamily = "Consolas";
            run.style.fontSizePt = 9.0;
            paragraph.runs.push_back(std::move(run));
            section.blocks.push_back(std::move(paragraph));
            continue;
        }

        // ATX heading.
        if (const auto heading = matchAtxHeading(line)) {
            Paragraph tmpl;
            tmpl.headingLevel = heading->first;
            headingSpacing(heading->first, tmpl.spaceBeforePt,
                           tmpl.spaceAfterPt);
            const std::vector<InlineItem> items =
                inlineParser.parse(heading->second, RunStyle{});
            noteH1(heading->first, items);
            appendInlineBlocks(section.blocks, items, tmpl);
            ++i;
            continue;
        }

        // GFM table.
        if (isTableStart(lines, i)) {
            std::vector<Alignment> alignments;
            parseTableSeparator(lines[i + 1], alignments);
            const std::size_t columns = alignments.size();
            Table table;
            table.hasHeaderRow = true; // columnWidthsPt stays empty (auto)
            const auto addRow = [&](const std::vector<std::string>& cells) {
                std::vector<TableCell> row;
                for (std::size_t col = 0; col < columns; ++col) {
                    TableCell cell;
                    cell.alignment = alignments[col];
                    const std::string cellText =
                        col < cells.size() ? trimView(cells[col]) : std::string{};
                    Paragraph cellParagraph;
                    const std::vector<InlineItem> items =
                        inlineParser.parse(cellText, RunStyle{});
                    // Images inside cells degrade to their alt text.
                    for (const InlineItem& item : items) {
                        if (const auto* run = std::get_if<TextRun>(&item)) {
                            cellParagraph.runs.push_back(*run);
                        } else if (const auto* image =
                                       std::get_if<ImageBlock>(&item)) {
                            if (!image->altText.empty()) {
                                TextRun altRun;
                                altRun.text = image->altText;
                                cellParagraph.runs.push_back(std::move(altRun));
                            }
                        }
                    }
                    cell.paragraphs.push_back(std::move(cellParagraph));
                    row.push_back(std::move(cell));
                }
                table.rows.push_back(std::move(row));
            };
            addRow(splitTableRow(line));
            i += 2; // header + separator
            while (i < lines.size() && !isBlankLine(lines[i]) &&
                   lines[i].find('|') != std::string::npos &&
                   !startsNewBlock(lines, i)) {
                addRow(splitTableRow(lines[i]));
                ++i;
            }
            section.blocks.push_back(std::move(table));
            continue;
        }

        // Blockquote: consecutive '>' lines -> one Paragraph; every run
        // italic (documented approximation).
        {
            std::string quoteContent;
            if (matchBlockquoteLine(line, quoteContent)) {
                std::vector<std::string> quoteLines;
                while (i < lines.size()) {
                    std::string content;
                    if (!matchBlockquoteLine(lines[i], content)) {
                        break;
                    }
                    quoteLines.push_back(std::move(content));
                    ++i;
                }
                RunStyle style;
                style.italic = true;
                const std::vector<InlineItem> items =
                    inlineParser.parse(joinMarkdownLines(quoteLines), style);
                appendInlineBlocks(section.blocks, items, Paragraph{});
                continue;
            }
        }

        // Horizontal rule -> Paragraph with run "-----" (documented).
        if (isThematicBreak(line)) {
            Paragraph paragraph;
            TextRun run;
            run.text = "-----";
            paragraph.runs.push_back(std::move(run));
            section.blocks.push_back(std::move(paragraph));
            ++i;
            continue;
        }

        // List item: one Paragraph per item. Indented continuation lines
        // append with '\n'; anything else starts a new block.
        if (const auto item = matchListItem(line)) {
            Paragraph tmpl;
            tmpl.listKind = item->numbered ? ListKind::Numbered
                                           : ListKind::Bullet;
            tmpl.listLevel = static_cast<int>(
                std::min<std::size_t>(4, item->indentColumns / 2));
            std::string contentText = item->content;
            ++i;
            while (i < lines.size() && !isBlankLine(lines[i]) &&
                   leadingIndentColumns(lines[i]) >= 2 &&
                   !matchListItem(lines[i])) {
                contentText += '\n';
                contentText += trimRightView(trimLeftView(lines[i]));
                ++i;
            }
            const std::vector<InlineItem> items =
                inlineParser.parse(contentText, RunStyle{});
            appendInlineBlocks(section.blocks, items, tmpl);
            continue;
        }

        // Setext heading (single-line paragraph text followed by ===/---;
        // multi-line text is handled inside the paragraph branch below).
        if (i + 1 < lines.size()) {
            if (const auto level = setextLevel(lines[i + 1])) {
                Paragraph tmpl;
                tmpl.headingLevel = *level;
                headingSpacing(*level, tmpl.spaceBeforePt, tmpl.spaceAfterPt);
                const std::vector<InlineItem> items =
                    inlineParser.parse(trimView(line), RunStyle{});
                noteH1(*level, items);
                appendInlineBlocks(section.blocks, items, tmpl);
                i += 2;
                continue;
            }
        }

        // Paragraph: consecutive non-blank lines that do not start
        // another block; a trailing ===/--- line turns it into a
        // Setext heading (basic support).
        {
            std::vector<std::string> paraLines;
            std::optional<int> setext;
            while (i < lines.size() && !isBlankLine(lines[i])) {
                if (!paraLines.empty()) {
                    if (const auto level = setextLevel(lines[i])) {
                        setext = level;
                        ++i;
                        break;
                    }
                    if (startsNewBlock(lines, i)) {
                        break;
                    }
                }
                paraLines.push_back(lines[i]);
                ++i;
            }
            Paragraph tmpl;
            if (setext) {
                tmpl.headingLevel = *setext;
                headingSpacing(*setext, tmpl.spaceBeforePt, tmpl.spaceAfterPt);
            }
            const std::vector<InlineItem> items = inlineParser.parse(
                joinMarkdownLines(paraLines), RunStyle{});
            if (setext) {
                noteH1(*setext, items);
            }
            appendInlineBlocks(section.blocks, items, tmpl);
            continue;
        }
    }

    if (firstH1) {
        doc.title = *firstH1;
    }
    doc.sections.push_back(std::move(section));
    out = std::move(doc);
    return ConvertResult{true, ""};
}

} // namespace fc
