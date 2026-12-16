#pragma once

// Conversion options. Unlike DocumentModel (PDF points), margins and
// custom page sizes here are millimetres, as configured by the user.

#include "core/Formats.hpp"

#include <string>

namespace fc {

struct MarginsMm {
    double top = 15;
    double right = 15;
    double bottom = 15;
    double left = 15;
};

enum class PageChoice { A4, Letter, A3, Custom };

struct PageOptions {
    PageChoice choice = PageChoice::A4;
    bool landscape = false;
    double customWidthMm = 210;
    double customHeightMm = 297;
    MarginsMm margins;
};

struct PdfOptions {
    PageOptions page;
    int dpi = 300;
    int jpegQuality = 90;
    bool fitToPage = true;
    bool searchableTextLayer = false; // OCR text over image pages
};

struct ImageOptions {
    Format format = Format::Png;
    int dpi = 300;
    int quality = 90;
};

enum class OcrEngineChoice { Auto, Tesseract, Windows };

struct OcrOptions {
    bool enabled = true;
    bool ocrImages = true;
    std::string language = "eng";
    int dpi = 300;
    bool preprocess = true;
    bool preserveLayout = true;
    bool autoOcrScannedPdf = true;
    OcrEngineChoice engine = OcrEngineChoice::Auto;
};

struct WordOptions {
    bool editable = true;
    bool pageImageFallback = false;
    int fallbackImageDpi = 200;
};

struct ExcelOptions {
    bool fitToPage = true;
    bool repeatHeaderRow = true;
    std::string sheetName = "Sheet1";
    bool pageImageFallback = false;
    int fallbackImageDpi = 200;
};

struct TextOptions {
    std::string encoding = "UTF-8";
    int wrapWidth = 0; // 0 = no wrap
};

struct ConversionOptions {
    PdfOptions pdf;
    ImageOptions image;
    OcrOptions ocr;
    WordOptions word;
    ExcelOptions excel;
    TextOptions text;
};

} // namespace fc
