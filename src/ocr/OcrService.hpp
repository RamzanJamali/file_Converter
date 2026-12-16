#pragma once

// OCR service (Phase 3E1a): engine factory + image-bytes ->
// OCR paragraphs (fc::Paragraph with source == TextSource::OCR).
// Compiled into every target via FC_CORE_SOURCES; the Tesseract
// engine is only referenced under FC_HAVE_OCR_TESSERACT (targets
// linked against Tesseract::libtesseract), so core_smoke gets the
// documented stub behaviour (factory returns nullptr). Parser
// integration (scanned-PDF pages, image parsers) is Phase 3E1b.

#include "core/DocumentModel.hpp"
#include "core/IConverter.hpp"
#include "ocr/IOcrEngine.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace fc {

// Windows -> WindowsOcrEngine when FC_HAVE_WINDOWS_OCR, else
// nullptr. Auto -> Windows-first/Tesseract-fallback composite
// when FC_HAVE_WINDOWS_OCR (Phase 3E3), else TesseractEngine when
// FC_HAVE_OCR_TESSERACT, else nullptr. Tesseract -> TesseractEngine
// when FC_HAVE_OCR_TESSERACT, else nullptr.
std::unique_ptr<IOcrEngine> makeOcrEngine(OcrEngineChoice choice);

// Recognizes imageBytes with the selected engine and groups the
// resulting lines into paragraphs (see OcrService.cpp for the
// grouping rules). An empty OCR result is ok with empty
// outParagraphs; an unavailable/failed engine propagates its error.
ConvertResult ocrImageToDocument(const std::vector<std::uint8_t>& imageBytes,
                                 const OcrOptions& opts,
                                 const ConversionContext& ctx,
                                 std::vector<Paragraph>& outParagraphs);

} // namespace fc
