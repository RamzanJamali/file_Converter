#include "renderers/CsvWriter.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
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

std::string quoteField(const std::string& field)
{
    if (field.find_first_of(",\"\n\r") == std::string::npos) {
        return field;
    }
    std::string out = "\"";
    for (const char c : field) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out += c;
        }
    }
    out += '"';
    return out;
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

std::vector<std::vector<std::string>> tableGrid(const Table& table)
{
    const std::size_t columns = tableColumns(table);
    std::vector<std::vector<std::string>> rows;
    if (columns == 0) {
        return rows;
    }
    for (const auto& row : table.rows) {
        std::vector<std::string> grid(columns, "");
        std::size_t col = 0;
        for (const TableCell& cell : row) {
            if (col >= columns) {
                break;
            }
            // Paragraphs inside a cell are joined with '\n' by
            // TableCell::plainText().
            grid[col] = cell.plainText();
            col += static_cast<std::size_t>(std::max(1, cell.colspan));
        }
        rows.push_back(std::move(grid));
    }
    return rows;
}

} // namespace

Format CsvWriter::format() const
{
    return Format::Csv;
}

ConvertResult CsvWriter::render(const Document& doc, const std::string& outputPath,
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

    // First table in the body blocks wins; only when there is none
    // do body paragraphs become one-column rows (images skipped).
    const Table* firstTable = nullptr;
    for (const Section& section : doc.sections) {
        for (const Block& block : section.blocks) {
            if (const Table* table = std::get_if<Table>(&block)) {
                firstTable = table;
                break;
            }
        }
        if (firstTable != nullptr) {
            break;
        }
    }

    std::vector<std::vector<std::string>> rows;
    if (firstTable != nullptr) {
        rows = tableGrid(*firstTable);
    } else {
        for (const Section& section : doc.sections) {
            for (const Block& block : section.blocks) {
                if (const Paragraph* paragraph =
                        std::get_if<Paragraph>(&block)) {
                    const std::string text = paragraph->plainText();
                    if (!text.empty()) {
                        rows.push_back(std::vector<std::string>{text});
                    }
                }
            }
        }
    }

    // RFC 4180: CRLF row separators with a final CRLF; UTF-8, no BOM.
    std::string content;
    for (const auto& row : rows) {
        for (std::size_t i = 0; i < row.size(); ++i) {
            if (i > 0) {
                content += ',';
            }
            content += quoteField(row[i]);
        }
        content += "\r\n";
    }

    std::ofstream out(outputPath, std::ios::binary | std::ios::trunc);
    if (!out) {
        return ConvertResult{false, "Cannot open output file: " + outputPath};
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!out) {
        return ConvertResult{false, "Failed to write output file: " + outputPath};
    }
    return ConvertResult{true, ""};
}

} // namespace fc
