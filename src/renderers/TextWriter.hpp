#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase 3B1 plain-text renderer (Format::Text). Body blocks only:
// section header/footer blocks are NOT written. Paragraphs become
// their plainText(), tables become rows of cells joined by " | "
// (rows joined by '\n'), and images become their altText (or
// "[Image]" when altText is empty). Blocks are joined by a blank
// line ("\n\n", which also gives the blank line after a table),
// sections likewise, and a non-empty file ends with exactly one
// '\n'. An empty document writes an empty (0-byte) file regardless
// of encoding. opts.text.encoding selects UTF-8 (no BOM),
// UTF-16LE (BOM FF FE, surrogate pairs) or Windows-1252 (reverse
// CP1252 mapping, unmappable code points become '?'); any other
// string is an error. opts.text.wrapWidth > 0 word-wraps paragraph
// text (not table lines or existing '\n' segments) counting UTF-8
// code points, hard-breaking words longer than the width. Parent
// directories of the output path are created when needed.
class TextWriter : public IRenderer {
public:
    Format format() const override;
    ConvertResult render(const Document& doc, const std::string& outputPath,
                           const ConversionOptions& opts,
                           const ConversionContext& ctx) override;
};

} // namespace fc
