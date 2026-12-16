#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Legacy Word .doc parser (Phase 4A2): OLE compound file ->
// WordDocument stream FIB (MS-DOC) -> CLX piece table in the
// 0Table/1Table stream -> main story text -> fc::Document.
//
// Text extraction only in v1: paragraphs (single default-styled run
// each), basic tables reconstructed from the 0x07 cell markers, and
// page-break (0x0C) sections with the default page setup. The odd
// page header story of section 0 is extracted via PlcfHdd when that
// table is present and valid (Stories in MS-DOC section 2.3.3);
// footnotes, comments, endnotes and textboxes are not emitted.
// Title/author come from the OLE SummaryInformation property set when
// readable (failures degrade to empty metadata, then the file stem).
//
// Character/paragraph formatting (FKP/CHPX/PAPX/SPRM, styles) is
// explicitly deferred: see docs/phase4-report.md Phase 4A2 for the
// researched outline. Pure stdlib + OleCompoundFile + TextDecode.
class DocParser : public IParser {
public:
    Format format() const override { return Format::Doc; }
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
