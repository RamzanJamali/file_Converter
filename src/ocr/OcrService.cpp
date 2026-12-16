// OCR service (Phase 3E1a). See OcrService.hpp.
//
// Grouping rules (v1, documented):
//  - Lines are sorted by (yPx, then xPx).
//  - Consecutive lines stay in one paragraph while the vertical gap
//    (next.y - previous bottom) is <= 0.8 * previous line height,
//    unless the line-height ratio between the two lines exceeds
//    1.6 (heading-ish size change breaks the paragraph).
//  - A paragraph is a single TextRun whose text is the line texts
//    joined with '\n' (per-word runs are unnecessary in v1).
//  - Style: fontFamily "", fontSizePt = clamp(median line height
//    px * 72/dpi, 7, 28) with dpi = opts.dpi (<= 0 -> 300).
//  - source = OCR, ocrConfidence = mean line confidence clamped to
//    0..1, ocrBounds = union bbox converted px -> pt (* 72/dpi).
//  - Heading detection is skipped in v1: every paragraph is body
//    (headingLevel 0).

#include "ocr/OcrService.hpp"

#ifdef FC_HAVE_OCR_TESSERACT
#include "ocr/TesseractEngine.hpp"
#endif
#ifdef FC_HAVE_WINDOWS_OCR
#include "ocr/WindowsOcrEngine.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace fc {
namespace {

std::string trimCopy(const std::string& s)
{
    const std::string ws = " \t\r\n\f\v";
    const std::size_t first = s.find_first_not_of(ws);
    if (first == std::string::npos) {
        return std::string();
    }
    const std::size_t last = s.find_last_not_of(ws);
    return s.substr(first, last - first + 1);
}

double clamp01(double v)
{
    if (!(v >= 0.0)) {
        return 0.0;
    }
    return std::min(v, 1.0);
}

double medianOf(std::vector<double> values)
{
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const std::size_t mid = values.size() / 2;
    if (values.size() % 2 == 1) {
        return values[mid];
    }
    return 0.5 * (values[mid - 1] + values[mid]);
}

Paragraph paragraphFromLines(const std::vector<OcrLine>& lines, double dpi)
{
    const double scale = 72.0 / dpi;
    Paragraph para;
    para.source = TextSource::OCR;
    para.headingLevel = 0; // heading detection skipped in v1

    std::string joined;
    std::vector<double> heights;
    double confSum = 0.0;
    int confCount = 0;
    double minX = 0;
    double minY = 0;
    double maxX = 0;
    double maxY = 0;
    bool firstBox = true;
    for (const OcrLine& line : lines) {
        const std::string text = trimCopy(line.text());
        if (!text.empty()) {
            if (!joined.empty()) {
                joined += '\n';
            }
            joined += text;
        }
        if (line.hPx > 0) {
            heights.push_back(line.hPx);
        }
        confSum += line.confidence;
        ++confCount;
        const double x2 = line.xPx + line.wPx;
        const double y2 = line.yPx + line.hPx;
        if (firstBox) {
            minX = line.xPx;
            minY = line.yPx;
            maxX = x2;
            maxY = y2;
            firstBox = false;
        } else {
            minX = std::min(minX, line.xPx);
            minY = std::min(minY, line.yPx);
            maxX = std::max(maxX, x2);
            maxY = std::max(maxY, y2);
        }
    }

    double medianHeightPx = medianOf(heights);
    if (!(medianHeightPx > 0.0)) {
        medianHeightPx = dpi * 11.0 / 72.0; // fall back to an 11pt line
    }
    const double fontSizePt =
        std::clamp(medianHeightPx * scale, 7.0, 28.0);

    TextRun run;
    run.text = joined;
    run.style.fontFamily = "";
    run.style.fontSizePt = fontSizePt;
    para.runs.push_back(std::move(run));

    para.ocrConfidence = confCount > 0 ? clamp01(confSum / confCount) : 0.0;
    para.ocrBounds = RectD{minX * scale, minY * scale,
                           std::max(0.0, (maxX - minX) * scale),
                           std::max(0.0, (maxY - minY) * scale)};
    return para;
}

#ifdef FC_HAVE_WINDOWS_OCR
// Phase 3E3 Auto composite: Windows OCR first, Tesseract as the
// fallback. When Windows OCR fails for ANY reason (including a
// missing OS language pack, whose error contains "language pack"),
// the request is delegated to Tesseract and the Tesseract result
// (success or error) is returned; the Windows error is reported
// only when no Tesseract engine is compiled in. When no Windows
// engine is compiled in this class is not used at all (Auto is
// plain Tesseract, the 3E1a behaviour).
class AutoOcrEngine : public IOcrEngine {
public:
    std::string name() const override
    {
        return "Auto (Windows OCR -> Tesseract)";
    }

    ConvertResult recognize(const std::vector<std::uint8_t>& imageBytes,
                            const OcrOptions& opts,
                            const ConversionContext& ctx,
                            OcrResult& out) override
    {
        WindowsOcrEngine windows;
        const ConvertResult winResult = windows.recognize(imageBytes, opts, ctx, out);
        if (winResult.ok) {
            return winResult;
        }
        if (ctx.isCancelled()) {
            return winResult;
        }
#ifdef FC_HAVE_OCR_TESSERACT
        // Any Windows failure falls back to Tesseract (missing
        // language pack included); its result wins either way.
        TesseractEngine tesseract;
        return tesseract.recognize(imageBytes, opts, ctx, out);
#else
        return winResult;
#endif
    }
};
#endif

} // namespace

std::unique_ptr<IOcrEngine> makeOcrEngine(OcrEngineChoice choice)
{
    switch (choice) {
    case OcrEngineChoice::Windows:
#ifdef FC_HAVE_WINDOWS_OCR
        return std::make_unique<WindowsOcrEngine>();
#else
        return nullptr;
#endif
    case OcrEngineChoice::Auto:
#ifdef FC_HAVE_WINDOWS_OCR
        return std::make_unique<AutoOcrEngine>();
#elif defined(FC_HAVE_OCR_TESSERACT)
        return std::make_unique<TesseractEngine>();
#else
        return nullptr;
#endif
    case OcrEngineChoice::Tesseract:
    default:
#ifdef FC_HAVE_OCR_TESSERACT
        return std::make_unique<TesseractEngine>();
#else
        return nullptr;
#endif
    }
}

ConvertResult ocrImageToDocument(const std::vector<std::uint8_t>& imageBytes,
                                 const OcrOptions& opts,
                                 const ConversionContext& ctx,
                                 std::vector<Paragraph>& outParagraphs)
{
    outParagraphs.clear();
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    std::unique_ptr<IOcrEngine> engine = makeOcrEngine(opts.engine);
    if (engine == nullptr) {
        return ConvertResult{false, "OCR engine not available for the selected engine."};
    }

    OcrResult result;
    const ConvertResult recognized = engine->recognize(imageBytes, opts, ctx, result);
    if (!recognized.ok) {
        return recognized;
    }
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    const double dpi = opts.dpi > 0 ? static_cast<double>(opts.dpi) : 300.0;
    std::sort(result.lines.begin(), result.lines.end(),
              [](const OcrLine& a, const OcrLine& b) {
                  if (a.yPx != b.yPx) {
                      return a.yPx < b.yPx;
                  }
                  return a.xPx < b.xPx;
              });

    std::vector<Paragraph> paragraphs;
    std::vector<OcrLine> current;
    const auto flush = [&]() {
        if (current.empty()) {
            return;
        }
        Paragraph para = paragraphFromLines(current, dpi);
        if (!trimCopy(para.plainText()).empty()) {
            paragraphs.push_back(std::move(para));
        }
        current.clear();
    };

    for (const OcrLine& line : result.lines) {
        if (trimCopy(line.text()).empty()) {
            continue;
        }
        if (current.empty()) {
            current.push_back(line);
            continue;
        }
        const OcrLine& prev = current.back();
        const double prevH = prev.hPx;
        const double gapY = line.yPx - (prev.yPx + prev.hPx);
        double ratio = 1.0;
        if (prevH > 0 && line.hPx > 0) {
            ratio = std::max(prevH, line.hPx) / std::min(prevH, line.hPx);
        }
        const bool sameParagraph =
            !(prevH > 0 && gapY > 0.8 * prevH) && !(ratio > 1.6);
        if (sameParagraph) {
            current.push_back(line);
        } else {
            flush();
            current.push_back(line);
        }
    }
    flush();

    outParagraphs = std::move(paragraphs);
    return ConvertResult{true, ""};
}

} // namespace fc
