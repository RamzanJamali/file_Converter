#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase 2B PDF renderer: fc::Document -> PDF with an own low-level PDF
// writer (classic xref), own layout/pagination engine, HarfBuzz shaping
// (FreeType backend) and full-font embedding. MuPDF is intentionally NOT
// used here; it is only used by tests/pdf_smoke.cpp to validate output.
class PdfRenderer : public IRenderer {
public:
    Format format() const override;
    ConvertResult render(const Document& doc, const std::string& outputPath,
                           const ConversionOptions& opts,
                           const ConversionContext& ctx) override;
};

} // namespace fc
