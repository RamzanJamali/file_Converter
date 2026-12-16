#pragma once

// OCR engine interface (Phase 3E1a). An engine turns raster image
// bytes (PNG/JPEG/... as accepted by Leptonica pixReadMem) into
// positioned text lines. OcrService (OcrService.hpp) groups those
// lines into fc::Paragraphs; parser integration is a later phase
// (3E1b), so nothing here touches Document parsing yet.

#include "core/IConverter.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace fc {

struct OcrWordBox {
    std::string text;
    double xPx = 0;
    double yPx = 0;
    double wPx = 0;
    double hPx = 0;
    double confidence = 0; // 0..1
};

struct OcrLine {
    std::vector<OcrWordBox> words;
    double xPx = 0;
    double yPx = 0;
    double wPx = 0;
    double hPx = 0;
    double confidence = 0; // 0..1

    // Word texts joined with single spaces (empty words skipped).
    std::string text() const
    {
        std::string out;
        for (const OcrWordBox& word : words) {
            if (word.text.empty()) {
                continue;
            }
            if (!out.empty()) {
                out += ' ';
            }
            out += word.text;
        }
        return out;
    }
};

struct OcrResult {
    std::vector<OcrLine> lines;
    double imageWidthPx = 0;
    double imageHeightPx = 0;
};

class IOcrEngine {
public:
    virtual ~IOcrEngine() = default;
    virtual std::string name() const = 0;
    virtual ConvertResult recognize(const std::vector<std::uint8_t>& imageBytes,
                                    const OcrOptions& opts,
                                    const ConversionContext& ctx,
                                    OcrResult& out) = 0;
};

} // namespace fc
