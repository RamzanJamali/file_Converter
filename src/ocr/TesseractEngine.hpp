#pragma once

// Tesseract OCR engine (Phase 3E1a): fc::IOcrEngine backed by
// tesseract::TessBaseAPI + Leptonica. Only compiled into targets
// linked against Tesseract::libtesseract (FileConverter and
// pdf_smoke, FC_HAVE_OCR_TESSERACT=1 -- see CMakeLists.txt).
// See TesseractEngine.cpp and docs/phase3-report.md (Phase 3E1a)
// for language-data resolution, preprocessing and PSM mapping.

#include "ocr/IOcrEngine.hpp"

namespace fc {

class TesseractEngine : public IOcrEngine {
public:
    std::string name() const override;
    ConvertResult recognize(const std::vector<std::uint8_t>& imageBytes,
                            const OcrOptions& opts,
                            const ConversionContext& ctx,
                            OcrResult& out) override;
};

} // namespace fc
