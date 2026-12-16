#pragma once

// Windows OCR engine (Phase 3E3): fc::IOcrEngine backed by the
// WinRT Windows.Media.Ocr projection generated at CMake configure
// time into <build>/winrt_gen (see CMakeLists.txt, FC_WITH_WINDOWS_OCR).
// Only compiled into targets with FC_HAVE_WINDOWS_OCR=1 (FileConverter
// and pdf_smoke); OcrService's Auto choice tries this engine first
// and falls back to Tesseract (see OcrService.cpp). WinRT is
// initialized lazily on the calling (worker) thread inside
// recognize(), never at GUI startup. See WindowsOcrEngine.cpp for
// the language-tag mapping and limitations.

#include "ocr/IOcrEngine.hpp"

namespace fc {

class WindowsOcrEngine : public IOcrEngine {
public:
    std::string name() const override;
    ConvertResult recognize(const std::vector<std::uint8_t>& imageBytes,
                            const OcrOptions& opts,
                            const ConversionContext& ctx,
                            OcrResult& out) override;
};

} // namespace fc
