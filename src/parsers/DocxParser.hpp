#pragma once

#include "core/IConverter.hpp"

namespace fc {

// OOXML .docx parser (Phase 2D): ZIP package -> fc::Document.
//
// Reads word/document.xml plus word/styles.xml, word/numbering.xml,
// word/_rels/document.xml.rels (per-part rels for headers/footers and
// images), docProps/core.xml, and header/footer parts. Styles are
// resolved through basedOn chains over docDefaults; runs get the
// effective character formatting, paragraphs the effective paragraph
// formatting (alignment, spacing, list kind/level, heading level).
// Tables keep grid column widths, colspan, simple rowspan (vMerge)
// coverage, and cell shading. Inline images become ImageBlock blocks
// immediately following their paragraph (documented approximation --
// the model has no inline images).
class DocxParser : public IParser {
public:
    Format format() const override { return Format::Docx; }
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
