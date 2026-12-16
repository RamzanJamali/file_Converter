#include "core/DocumentModel.hpp"

namespace fc {

std::string Paragraph::plainText() const
{
    std::string out;
    for (const TextRun& run : runs) {
        out += run.text;
    }
    return out;
}

std::string TableCell::plainText() const
{
    std::string out;
    bool first = true;
    for (const Paragraph& p : paragraphs) {
        if (!first) {
            out += '\n';
        }
        first = false;
        out += p.plainText();
    }
    return out;
}

namespace {

std::string blockPlainText(const Block& block)
{
    struct Visitor {
        std::string operator()(const Paragraph& p) const
        {
            return p.plainText();
        }
        std::string operator()(const Table& t) const
        {
            std::string out;
            bool firstRow = true;
            for (const auto& row : t.rows) {
                if (!firstRow) {
                    out += '\n';
                }
                firstRow = false;
                bool firstCell = true;
                for (const TableCell& cell : row) {
                    if (!firstCell) {
                        out += '\t';
                    }
                    firstCell = false;
                    out += cell.plainText();
                }
            }
            return out;
        }
        std::string operator()(const ImageBlock& img) const
        {
            return img.altText;
        }
    };
    return std::visit(Visitor{}, block);
}

void appendBlocks(std::string& out, const std::vector<Block>& blocks)
{
    for (const Block& block : blocks) {
        std::string text = blockPlainText(block);
        if (text.empty()) {
            continue;
        }
        if (!out.empty() && out.back() != '\n') {
            out += '\n';
        }
        out += text;
    }
}

} // namespace

std::string Document::plainText() const
{
    std::string out;
    for (const Section& section : sections) {
        appendBlocks(out, section.header);
        appendBlocks(out, section.blocks);
        appendBlocks(out, section.footer);
    }
    return out;
}

} // namespace fc
