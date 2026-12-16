#include "parsers/CsvParser.hpp"

#include "parsers/TextDecode.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace fc {

namespace {

std::vector<std::vector<std::string>> parseCsvRows(const std::string& text)
{
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> currentRow;
    std::string currentField;
    bool inQuotes = false;
    bool fieldStarted = false; // current field has content or a quote
    bool rowPending = false;   // current row awaits its EOF flush

    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (inQuotes) {
            rowPending = true;
            if (c == '"') {
                if (i + 1 < text.size() && text[i + 1] == '"') {
                    currentField += '"'; // "" escape
                    i += 2;
                } else {
                    inQuotes = false;
                    ++i;
                }
            } else {
                currentField += c; // commas/newlines are data here
                ++i;
            }
        } else if (c == '"' && !fieldStarted) {
            inQuotes = true;
            fieldStarted = true;
            rowPending = true;
            ++i;
        } else if (c == ',') {
            currentRow.push_back(currentField);
            currentField.clear();
            fieldStarted = false;
            rowPending = true;
            ++i;
        } else if (c == '\r' || c == '\n') {
            currentRow.push_back(currentField);
            rows.push_back(std::move(currentRow));
            currentRow.clear();
            currentField.clear();
            fieldStarted = false;
            rowPending = false;
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
                ++i; // CRLF is one row break
            }
            ++i;
        } else {
            currentField += c;
            fieldStarted = true;
            rowPending = true;
            ++i;
        }
    }
    // EOF inside quotes is accepted leniently (field taken as-is);
    // a trailing row break already flushed the last row above, so
    // it does not produce an extra empty row here.
    if (rowPending || !currentRow.empty() || fieldStarted ||
        !currentField.empty()) {
        currentRow.push_back(currentField);
        rows.push_back(std::move(currentRow));
    }
    return rows;
}

} // namespace

Format CsvParser::format() const
{
    return Format::Csv;
}

ConvertResult CsvParser::parse(const std::string& inputPath, Document& out,
                               const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    std::string rawBytes;
    if (!parsers_detail::readFileBytes(inputPath, rawBytes)) {
        return ConvertResult{false, "Cannot open input file: " + inputPath};
    }

    // Same decoding as TextParser (see parsers/TextDecode.hpp), but
    // newlines are NOT normalised: '\n'/'\r' inside quoted fields
    // are field data and must be preserved verbatim.
    const std::string text = parsers_detail::decodeTextBytes(rawBytes);
    const std::vector<std::vector<std::string>> rows = parseCsvRows(text);

    Document doc;
    doc.title = std::filesystem::path(inputPath).stem().string();
    Section section; // the single default section (also for empty files)

    if (!rows.empty()) {
        std::size_t columns = 0;
        for (const auto& row : rows) {
            columns = std::max(columns, row.size());
        }
        Table table;
        table.hasHeaderRow = true; // columnWidthsPt stays empty (auto)
        for (const auto& rowFields : rows) {
            std::vector<TableCell> row;
            for (std::size_t col = 0; col < columns; ++col) {
                TableCell cell;
                Paragraph paragraph;
                TextRun run; // defaults: plain text run
                run.text = col < rowFields.size() ? rowFields[col] : std::string{};
                paragraph.runs.push_back(std::move(run));
                cell.paragraphs.push_back(std::move(paragraph));
                row.push_back(std::move(cell));
            }
            table.rows.push_back(std::move(row));
        }
        section.blocks.push_back(std::move(table));
    }

    doc.sections.push_back(std::move(section));
    out = std::move(doc);
    return ConvertResult{true, ""};
}

} // namespace fc
