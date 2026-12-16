#pragma once

// wx-free document model. All sizes/positions in this header are PDF points
// (1/72 inch) unless a name explicitly says otherwise (Write options in
// Options.hpp use mm for margins/page sizes at the conversion-options layer).

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace fc {

struct Color {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 255;
    bool operator==(const Color&) const = default;
};

struct RectD {
    double x = 0;
    double y = 0;
    double w = 0;
    double h = 0;
};

enum class TextSource { Native, OCR };

struct RunStyle {
    std::string fontFamily;
    double fontSizePt = 11.0;
    bool bold = false;
    bool italic = false;
    bool underline = false;
    bool strikethrough = false;
    Color color{0, 0, 0, 255};
};

struct TextRun {
    std::string text;
    RunStyle style;
};

enum class Alignment { Left, Center, Right, Justify };

enum class ListKind { None, Bullet, Numbered };

struct Paragraph {
    std::vector<TextRun> runs;
    Alignment alignment = Alignment::Left;
    double spaceBeforePt = 0;
    double spaceAfterPt = 0;
    double lineSpacing = 0; // 0 = renderer default (1.2x font size)
    int headingLevel = 0; // 0 = body, 1..6 = heading levels
    ListKind listKind = ListKind::None;
    int listLevel = 0;
    TextSource source = TextSource::Native;
    double ocrConfidence = 0; // 0..1 when source == OCR
    std::optional<RectD> ocrBounds;

    std::string plainText() const; // joins run texts, no separator
};

struct TableCell {
    std::vector<Paragraph> paragraphs;
    int colspan = 1;
    int rowspan = 1;
    Alignment alignment = Alignment::Left;
    std::optional<Color> fill;
    bool border = true;

    std::string plainText() const; // paragraphs joined with '\n'
};

struct Table {
    std::vector<std::vector<TableCell>> rows;
    std::vector<double> columnWidthsPt; // empty = auto
    bool hasHeaderRow = false;
    double borderWidthPt = 0.5;
    Color borderColor{0, 0, 0, 255};
};

struct ImageBlock {
    std::vector<std::uint8_t> bytes;
    std::string mimeType;   // e.g. "image/png"
    std::string sourcePath; // when not loaded in memory
    double widthPt = 0;
    double heightPt = 0;
    std::string altText;
};

using Block = std::variant<Paragraph, Table, ImageBlock>;

enum class PageKind { A4, Letter, A3, Custom };

struct PageSetup {
    PageKind kind = PageKind::A4;
    double widthPt = 595.28;  // A4 width in points
    double heightPt = 841.89; // A4 height in points
    double marginTopPt = 56.7;
    double marginRightPt = 56.7;
    double marginBottomPt = 56.7;
    double marginLeftPt = 56.7; // margins ~20 mm
};

struct Section {
    PageSetup page;
    std::vector<Block> header;
    std::vector<Block> blocks;
    std::vector<Block> footer;
};

struct Document {
    std::string title;
    std::string author;
    std::vector<Section> sections;

    // All paragraphs/cells joined sensibly: blocks separated by '\n',
    // table cells in a row separated by '\t', rows by '\n',
    // paragraphs inside a cell by '\n'. Image blocks contribute altText
    // if non-empty, otherwise nothing.
    std::string plainText() const;
};

} // namespace fc
