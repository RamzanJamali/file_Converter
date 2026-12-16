#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase 3B2 Word renderer (Format::Docx): fc::Document -> OOXML .docx
// package written with fc::writeZipFile. XML is built by hand (no
// pugixml): parts are [Content_Types].xml, _rels/.rels,
// docProps/core.xml, word/document.xml, word/styles.xml,
// word/numbering.xml (only when any list paragraph exists, including
// in headers/footers/tables), word/_rels/document.xml.rels, per-
// section word/header{N}.xml / word/footer{N}.xml parts (only for
// sections with non-empty header/footer) plus their .rels files when
// they reference images, and word/media/image{N}.<ext> for images
// that have bytes (block.bytes, else block.sourcePath when readable;
// otherwise the block degrades to an alt-text paragraph). One model
// Section becomes one OOXML section (section-break paragraph between
// sections, final body-level sectPr). See docs/phase3-report.md
// (Phase 3B2) for the full mapping and limitations.
class DocxWriter : public IRenderer {
public:
    Format format() const override;
    ConvertResult render(const Document& doc, const std::string& outputPath,
                           const ConversionOptions& opts,
                           const ConversionContext& ctx) override;
};

} // namespace fc
