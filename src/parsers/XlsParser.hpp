#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Legacy Excel .xls parser (Phase 4B): OLE compound file -> "Workbook"
// stream (BIFF8, [MS-XLS]) -> fc::Document, one Section + one Table per
// worksheet. Cell values become their formatted display text (number
// formats via parsers/ExcelNumberFormat.hpp, RK/MULRK decoded, cached
// formula results only -- formulas are never evaluated). Mirror of
// XlsxParser's grid model: hidden rows/columns are compressed out,
// merges omit covered cells, column widths use the fixed 7px MDW
// approximation, row heights are ignored.
//
// Verified layouts and the deviations from the initial task anchors
// (global XF indexing, FontIndex skipping index 4, SST CONTINUE
// state machine, packed XF fill fields, FONT bold via weight/bit0)
// are documented in docs/phase4-report.md Phase 4B. Pure stdlib +
// OleCompoundFile + TextDecode + ExcelNumberFormat.
class XlsParser : public IParser {
public:
    Format format() const override { return Format::Xls; }
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
