// Tesseract OCR engine (Phase 3E1a). See TesseractEngine.hpp.
//
// Language data resolution (per language, cached behind a mutex):
//  (a) embedded RT_RCDATA resource id 1001 (assets/tessdata.rc ->
//      assets/tessdata/eng.traineddata, "eng" only), extracted to
//      <temp>/fileconverter_ocr/tessdata/eng.traineddata. The file is
//      written only when missing or its size differs from the
//      resource size. The resolved datapath is that tessdata dir's
//      parent (<temp>/fileconverter_ocr).
//  (b) filesystem fallback, in order: <exeDir>/assets/tessdata,
//      <exeDir>/tessdata, <cwd>/assets/tessdata,
//      <exeDir>/../../assets/tessdata (dev build layout: exe in
//      build/Release). The resolved datapath is the parent of the
//      tessdata dir found (or the dir itself when the traineddata
//      sits directly in a non-"tessdata" dir).
// TessBaseAPI::Init is then tried with the tessdata directory form
// first and the parent form second, because Tesseract versions
// differ on whether the datapath names the tessdata directory
// itself or its parent (verified for 5.5.5: given the parent it
// looks for <parent>/eng.traineddata and fails, given the tessdata
// dir it loads <tessdata>/eng.traineddata); the first successful
// Init wins. If nothing resolves, the error is
// "OCR language data not found (eng.traineddata)".
//
// Preprocessing (opts.preprocess): grayscale via pixConvertTo8 when
// the decoded depth is not 8, then Leptonica adaptive Otsu
// (pixOtsuAdaptiveThreshold with a 2000x2000 tile -- Leptonica 1.87
// rejects tile sizes < 16, so 0 is not usable). If Otsu
// fails, the grayscale image is used; if that is unavailable, the
// original. If OCR on a preprocessed image yields no lines, it is
// retried once on the original image (binarization can hurt on
// clean rendered text; Tesseract thresholds internally anyway).
//
// Page segmentation: preserveLayout -> PSM_AUTO, otherwise
// PSM_SINGLE_BLOCK (documented v1 mapping; no OSD/orientation).

#include "ocr/TesseractEngine.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <leptonica/allheaders.h>
#include <tesseract/baseapi.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace fc {
namespace {

struct PixDeleter {
    void operator()(Pix* pix) const
    {
        if (pix != nullptr) {
            pixDestroy(&pix);
        }
    }
};
using PixPtr = std::unique_ptr<Pix, PixDeleter>;

double clamp01(double v)
{
    if (!(v >= 0.0)) {
        return 0.0; // also catches NaN
    }
    return std::min(v, 1.0);
}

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

// Whitespace-split tokens of a fallback line text, as word boxes
// spread evenly across the line bbox.
std::vector<OcrWordBox> wordsFromText(const std::string& text, double lineX,
                                      double lineY, double lineW, double lineH,
                                      double confidence)
{
    std::vector<std::string> tokens;
    std::string token;
    for (char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
            if (!token.empty()) {
                tokens.push_back(token);
                token.clear();
            }
        } else {
            token += c;
        }
    }
    if (!token.empty()) {
        tokens.push_back(token);
    }

    std::vector<OcrWordBox> words;
    words.reserve(tokens.size());
    const double n = tokens.empty() ? 1.0 : static_cast<double>(tokens.size());
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        OcrWordBox word;
        word.text = tokens[i];
        word.xPx = lineX + lineW * (static_cast<double>(i) / n);
        word.yPx = lineY;
        word.wPx = lineW / n;
        word.hPx = lineH;
        word.confidence = confidence;
        words.push_back(std::move(word));
    }
    return words;
}

std::string exeDirPath()
{
    char buf[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return std::string();
    }
    std::error_code ec;
    const std::filesystem::path dir =
        std::filesystem::path(std::string(buf, len)).parent_path();
    return dir.string();
}

// (a) Embedded resource. Only the "eng" resource ships in 3E1a.
bool tryEmbeddedData(const std::string& language, std::string& outDatapath)
{
    if (language != "eng") {
        return false;
    }
    HMODULE module = GetModuleHandleA(nullptr);
    if (module == nullptr) {
        return false;
    }
    HRSRC rsrc = FindResourceA(module, MAKEINTRESOURCEA(1001), MAKEINTRESOURCEA(10)); // RT_RCDATA
    if (rsrc == nullptr) {
        return false;
    }
    const DWORD rsize = SizeofResource(module, rsrc);
    if (rsize == 0) {
        return false;
    }
    HGLOBAL loaded = LoadResource(module, rsrc);
    if (loaded == nullptr) {
        return false;
    }
    const void* data = LockResource(loaded);
    if (data == nullptr) {
        return false;
    }

    std::error_code ec;
    const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return false;
    }
    const std::filesystem::path tessDir = base / "fileconverter_ocr" / "tessdata";
    const std::filesystem::path file = tessDir / "eng.traineddata";
    std::filesystem::create_directories(tessDir, ec);
    if (ec) {
        return false;
    }

    bool needWrite = true;
    if (std::filesystem::exists(file, ec)) {
        ec.clear();
        const auto existing = std::filesystem::file_size(file, ec);
        if (!ec && existing == rsize) {
            needWrite = false;
        }
    }
    if (needWrite) {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(rsize));
        out.close();
        if (!out) {
            return false;
        }
    }
    outDatapath = tessDir.parent_path().string();
    return true;
}

// (b) Filesystem fallback search.
bool tryFilesystemData(const std::string& language, std::string& outDatapath)
{
    std::error_code ec;
    std::vector<std::filesystem::path> dirs;
    const std::string exeDir = exeDirPath();
    if (!exeDir.empty()) {
        const std::filesystem::path exe(exeDir);
        dirs.push_back(exe / "assets" / "tessdata");
        dirs.push_back(exe / "tessdata");
    }
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (!ec) {
        dirs.push_back(cwd / "assets" / "tessdata");
    }
    if (!exeDir.empty()) {
        dirs.push_back(std::filesystem::path(exeDir) / ".." / ".." / "assets" / "tessdata");
    }

    const std::string fileName = language + ".traineddata";
    for (const std::filesystem::path& dir : dirs) {
        ec.clear();
        if (!std::filesystem::exists(dir / fileName, ec)) {
            continue;
        }
        std::filesystem::path resolved =
            (dir.filename() == "tessdata") ? dir.parent_path() : dir;
        resolved = resolved.lexically_normal();
        outDatapath = resolved.string();
        return true;
    }
    return false;
}

bool resolveDatapath(const std::string& language, std::string& outDatapath)
{
    static std::mutex cacheMutex;
    static std::map<std::string, std::string> cache;
    std::lock_guard<std::mutex> lock(cacheMutex);
    const auto found = cache.find(language);
    if (found != cache.end()) {
        outDatapath = found->second;
        return true;
    }
    std::string resolved;
    if (!tryEmbeddedData(language, resolved) && !tryFilesystemData(language, resolved)) {
        return false;
    }
    cache[language] = resolved;
    outDatapath = resolved;
    return true;
}

// Both datapath conventions (the tessdata directory itself, and
// its parent containing tessdata/), tessdata-directory form first
// (see the file header for the verified Init behaviour).
std::vector<std::string> datapathCandidates(const std::string& resolved)
{
    const std::filesystem::path path(resolved);
    const std::string tessForm =
        path.filename() == "tessdata" ? resolved : (path / "tessdata").string();
    std::vector<std::string> candidates;
    candidates.push_back(tessForm);
    if (tessForm != resolved) {
        candidates.push_back(resolved);
    }
    return candidates;
}

} // namespace

std::string TesseractEngine::name() const
{
    return "Tesseract";
}

ConvertResult TesseractEngine::recognize(const std::vector<std::uint8_t>& imageBytes,
                                         const OcrOptions& opts,
                                         const ConversionContext& ctx,
                                         OcrResult& out)
{
    out = OcrResult{};
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    if (imageBytes.empty()) {
        return ConvertResult{false, "OCR: could not decode image"};
    }

    const std::string language = opts.language.empty() ? std::string("eng") : opts.language;
    std::string datapath;
    if (!resolveDatapath(language, datapath)) {
        return ConvertResult{false, "OCR language data not found (" + language +
                                        ".traineddata)"};
    }

    PixPtr original(pixReadMem(imageBytes.data(), imageBytes.size()));
    if (original == nullptr) {
        return ConvertResult{false, "OCR: could not decode image"};
    }
    const double imageW = static_cast<double>(pixGetWidth(original.get()));
    const double imageH = static_cast<double>(pixGetHeight(original.get()));

    tesseract::TessBaseAPI api;
    bool initialized = false;
    for (const std::string& candidate : datapathCandidates(datapath)) {
        if (api.Init(candidate.c_str(), language.c_str()) == 0) {
            initialized = true;
            break;
        }
    }
    if (!initialized) {
        return ConvertResult{false, "OCR init failed for language '" + language +
                                        "' (data missing?)"};
    }
    api.SetPageSegMode(opts.preserveLayout ? tesseract::PSM_AUTO
                                           : tesseract::PSM_SINGLE_BLOCK);
    // SetSourceResolution must follow SetImage (see runOnce below).

    // Preprocessing: grayscale, then adaptive Otsu (see file header).
    PixPtr gray;
    PixPtr binarized;
    Pix* workPix = original.get();
    bool preprocessed = false;
    if (opts.preprocess && !ctx.isCancelled()) {
        Pix* graySrc = original.get();
        if (pixGetDepth(original.get()) != 8) {
            Pix* converted = pixConvertTo8(original.get(), 0);
            if (converted != nullptr) {
                gray.reset(converted);
                graySrc = converted;
            }
        }
        // Leptonica 1.87 requires tile sizes >= 16 (0 is rejected
        // with an error line); 2000 is its documented example size,
        // with an image-width tile as a second attempt.
        const int widthTile =
            std::clamp(pixGetWidth(graySrc), 16, 2000);
        std::vector<int> tiles = {2000};
        if (widthTile != 2000) {
            tiles.push_back(widthTile);
        }
        for (const int tile : tiles) {
            Pix* thresholded = nullptr;
            const l_ok rc = pixOtsuAdaptiveThreshold(graySrc, tile, tile, 0, 0, 0.1f,
                                                     &thresholded, nullptr);
            if (rc == 0 && thresholded != nullptr) {
                binarized.reset(thresholded);
                break;
            }
            if (thresholded != nullptr) {
                pixDestroy(&thresholded);
            }
        }
        if (binarized != nullptr) {
            workPix = binarized.get();
            preprocessed = true;
        } else if (gray != nullptr) {
            workPix = gray.get();
            preprocessed = true;
        }
    }

    const auto runOnce = [&](Pix* img, OcrResult& result) {
        result.lines.clear();
        result.imageWidthPx = imageW;
        result.imageHeightPx = imageH;
        api.SetImage(img);
        if (opts.dpi > 0) {
            api.SetSourceResolution(opts.dpi);
        }
        std::unique_ptr<tesseract::ResultIterator> it(api.GetIterator());
        if (it == nullptr) {
            // Fallback: whole-page text, one synthesized line each.
            char* text = api.GetUTF8Text();
            if (text != nullptr) {
                const double conf = clamp01(api.MeanTextConf() / 100.0);
                std::string all = text;
                delete[] text;
                std::size_t start = 0;
                while (start <= all.size()) {
                    const std::size_t nl = all.find('\n', start);
                    const std::string piece =
                        trimCopy(all.substr(start, nl == std::string::npos
                                                       ? std::string::npos
                                                       : nl - start));
                    if (!piece.empty()) {
                        OcrLine line;
                        line.xPx = 0;
                        line.yPx = 0;
                        line.wPx = imageW;
                        line.hPx = imageH;
                        line.confidence = conf;
                        line.words = wordsFromText(piece, 0, 0, imageW, imageH, conf);
                        result.lines.push_back(std::move(line));
                    }
                    if (nl == std::string::npos) {
                        break;
                    }
                    start = nl + 1;
                }
            }
            return;
        }

        it->Begin();
        for (;;) {
            if (!ctx.isCancelled() && !it->Empty(tesseract::RIL_TEXTLINE)) {
                OcrLine line;
                int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
                if (it->BoundingBox(tesseract::RIL_TEXTLINE, &x1, &y1, &x2, &y2)) {
                    line.xPx = static_cast<double>(x1);
                    line.yPx = static_cast<double>(y1);
                    line.wPx = std::max(0, x2 - x1);
                    line.hPx = std::max(0, y2 - y1);
                }
                line.confidence =
                    clamp01(it->Confidence(tesseract::RIL_TEXTLINE) / 100.0);

                // Fallback line text (used only if no words come back).
                std::string lineText;
                {
                    char* lt = it->GetUTF8Text(tesseract::RIL_TEXTLINE);
                    if (lt != nullptr) {
                        lineText = trimCopy(lt);
                        delete[] lt;
                    }
                }

                it->RestartRow();
                for (int guard = 0; guard < 100000; ++guard) {
                    if (it->Empty(tesseract::RIL_WORD)) {
                        break;
                    }
                    OcrWordBox word;
                    char* wt = it->GetUTF8Text(tesseract::RIL_WORD);
                    if (wt != nullptr) {
                        word.text = trimCopy(wt);
                        delete[] wt;
                    }
                    int wx1 = 0, wy1 = 0, wx2 = 0, wy2 = 0;
                    if (it->BoundingBox(tesseract::RIL_WORD, &wx1, &wy1, &wx2, &wy2)) {
                        word.xPx = static_cast<double>(wx1);
                        word.yPx = static_cast<double>(wy1);
                        word.wPx = std::max(0, wx2 - wx1);
                        word.hPx = std::max(0, wy2 - wy1);
                    }
                    word.confidence =
                        clamp01(it->Confidence(tesseract::RIL_WORD) / 100.0);
                    const bool lastInLine = it->IsAtFinalElement(
                        tesseract::RIL_TEXTLINE, tesseract::RIL_WORD);
                    if (!word.text.empty()) {
                        line.words.push_back(std::move(word));
                    }
                    if (lastInLine || !it->Next(tesseract::RIL_WORD)) {
                        break;
                    }
                    if (it->IsAtBeginningOf(tesseract::RIL_TEXTLINE)) {
                        break; // crossed into the next line
                    }
                }
                if (line.words.empty() && !lineText.empty()) {
                    line.words = wordsFromText(lineText, line.xPx, line.yPx, line.wPx,
                                               line.hPx, line.confidence);
                }
                if (!trimCopy(line.text()).empty()) {
                    result.lines.push_back(std::move(line));
                }
            }
            if (ctx.isCancelled() || !it->Next(tesseract::RIL_TEXTLINE)) {
                break;
            }
        }
    };

    OcrResult result;
    runOnce(workPix, result);
    if (ctx.isCancelled()) {
        api.End();
        return ConvertResult{false, "Cancelled"};
    }
    // Binarization can hurt on clean rendered text: retry original.
    if (result.lines.empty() && preprocessed && workPix != original.get()) {
        OcrResult retry;
        runOnce(original.get(), retry);
        if (!retry.lines.empty()) {
            result = std::move(retry);
        }
    }

    out = std::move(result);
    api.End();
    return ConvertResult{true, ""};
}

} // namespace fc
