#pragma once

#include "core/IConverter.hpp"

namespace fc {

// OOXML .xlsx parser (Phase 2E): ZIP package -> fc::Document, one
// Section per worksheet containing one Table (plus any drawing
// images appended after it). Cell values become their formatted
// display text (number formats via parsers/ExcelNumberFormat.hpp,
// cached formula results only -- formulas are never evaluated).
// See XlsxParser.cpp for the full mapping and documented
// simplifications (hidden rows/columns are compressed out, row
// heights are ignored, column widths use a fixed 7px MDW
// approximation, charts/pivots/conditional formatting/print titles
// are ignored).
class XlsxParser : public IParser {
public:
    Format format() const override { return Format::Xlsx; }
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
