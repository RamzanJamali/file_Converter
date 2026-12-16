#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase 3B3 Excel renderer (Format::Xlsx): fc::Document -> OOXML .xlsx
// package written with fc::writeZipFile. XML is built by hand (no
// pugixml): parts are [Content_Types].xml, _rels/.rels,
// docProps/core.xml, xl/workbook.xml, xl/_rels/workbook.xml.rels,
// xl/styles.xml, xl/sharedStrings.xml, xl/worksheets/sheet{N}.xml
// (one per model Section; no sections -> one implicit default A4
// sheet), xl/worksheets/_rels/sheet{N}.xml.rels and
// xl/drawings/drawing{N}.xml only for sheets with drawable images,
// and xl/media/image{N}.<ext> for image bytes. Cell values are typed
// by inference (bool/error/numeric/shared-string; see the Phase 3B3
// section of docs/phase3-report.md). Options used: opts.excel
// {fitToPage, repeatHeaderRow, sheetName}; pageImageFallback and
// fallbackImageDpi are ignored (page-image fallback is a Word/PDF-side
// concept and has no effect here).
class XlsxWriter : public IRenderer {
public:
    Format format() const override;
    ConvertResult render(const Document& doc, const std::string& outputPath,
                           const ConversionOptions& opts,
                           const ConversionContext& ctx) override;
};

} // namespace fc
