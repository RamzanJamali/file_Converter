// Windows OCR engine (Phase 3E3). See WindowsOcrEngine.hpp.
//
// WinRT usage (all projection headers generated at configure time
// into <build>/winrt_gen by cppwinrt.exe; only this TU includes
// them):
//  - winrt::init_apartment(multi_threaded) once per thread
//    (thread_local flag). A thread that already has an apartment
//    the other model returns RPC_E_CHANGED_MODE (0x80010106) from
//    CoInitializeEx; that case is treated as "already initialized"
//    and recognition proceeds on the existing apartment. Any other
//    failure is an error. This runs only on the thread calling
//    recognize() (a conversion worker), never on the GUI thread at
//    startup.
//  - Image bytes -> InMemoryRandomAccessStream via DataWriter
//    (WriteBytes + StoreAsync().get() + DetachStream), Seek(0),
//    then BitmapDecoder::CreateAsync(stream).get() and
//    decoder.GetSoftwareBitmapAsync().get(). Failures in this
//    decode stage report exactly "Windows OCR: could not decode
//    image".
//  - Language: opts.language is mapped through the table below
//    (Tesseract-style codes -> BCP-47 tags). A tag containing '-'
//    passes through unchanged; an empty language means "eng".
//    Anything unmapped fails with "Unsupported Windows OCR
//    language '<lang>'". OcrEngine::TryCreateFromLanguage
//    returning null means the OS OCR language pack for the tag is
//    not installed: the error contains the substring
//    "language pack" (Auto fallback keys on it in OcrService).
//  - Recognition: engine.RecognizeAsync(bitmap).get(). Lines and
//    words come from winrt::Windows::Media::Ocr::OcrLine/OcrWord.
//    The WinRT API exposes NO confidence on OcrLine/OcrWord (the
//    generated IOcrWord has only BoundingRect + Text), so
//    confidence is reported as 0.0 for every line and word.
//    Line boxes are the union of their word rects (pixels).
//  - opts.preprocess/dpi/preserveLayout are ignored: Windows OCR
//    applies its own internal preprocessing and layout analysis.
//
// Limitations: recognition languages are the per-language OCR
// packs installed with the OS (Settings > Time & language >
// Language packs); a missing pack is an error here, not a silent
// fallback (OcrService's Auto engine supplies the fallback).
// Cancellation is checked between stages; an in-flight .get() is
// not interruptible.

#include "ocr/WindowsOcrEngine.hpp"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace fc {
namespace {

using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Globalization;
using namespace winrt::Windows::Graphics::Imaging;
using namespace winrt::Windows::Media::Ocr;
using namespace winrt::Windows::Storage::Streams;

std::string hexCode(int32_t v)
{
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "0x%08X",
                  static_cast<unsigned int>(static_cast<uint32_t>(v)));
    return buf;
}

std::string lowerAscii(std::string s)
{
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

// Tesseract-style language code -> BCP-47 tag. A tag containing
// '-' passes through unchanged. Returns "" when unmapped.
std::string mapLanguageTag(const std::string& language)
{
    if (language.find('-') != std::string::npos) {
        return language;
    }
    const std::string lang = lowerAscii(language);
    if (lang.empty() || lang == "eng") return "en-US";
    if (lang == "deu") return "de-DE";
    if (lang == "fra") return "fr-FR";
    if (lang == "spa") return "es-ES";
    if (lang == "ita") return "it-IT";
    if (lang == "por") return "pt-BR";
    if (lang == "jpn") return "ja-JP";
    if (lang == "kor") return "ko-KR";
    if (lang == "zho" || lang == "chi") return "zh-CN";
    if (lang == "rus") return "ru-RU";
    if (lang == "ara") return "ar-SA";
    if (lang == "hin") return "hi-IN";
    if (lang == "nld") return "nl-NL";
    if (lang == "swe") return "sv-SE";
    if (lang == "pol") return "pl-PL";
    if (lang == "tur") return "tr-TR";
    if (lang == "vie") return "vi-VN";
    if (lang == "tha") return "th-TH";
    if (lang == "ukr") return "uk-UA";
    return std::string();
}

// Init the WinRT apartment once per calling thread. Returns true
// when ready (including the already-initialized case).
bool ensureWinRtApartment(std::string& error)
{
    thread_local bool initialized = false;
    if (initialized) {
        return true;
    }
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        initialized = true;
        return true;
    } catch (const winrt::hresult_error& e) {
        constexpr int32_t rpcEChangedMode = static_cast<int32_t>(0x80010106u);
        if (e.code().value == rpcEChangedMode) {
            // Apartment already initialized on this thread (either
            // model): proceed on it.
            initialized = true;
            return true;
        }
        error = "Windows OCR: could not initialize WinRT apartment (HRESULT " +
                hexCode(e.code().value) + ")";
        return false;
    }
}

} // namespace

std::string WindowsOcrEngine::name() const
{
    return "Windows OCR";
}

ConvertResult WindowsOcrEngine::recognize(const std::vector<std::uint8_t>& imageBytes,
                                          const OcrOptions& opts,
                                          const ConversionContext& ctx,
                                          OcrResult& out)
{
    out = OcrResult{};
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    if (imageBytes.empty()) {
        return ConvertResult{false, "Windows OCR: could not decode image"};
    }

    const std::string language = opts.language.empty() ? std::string("eng") : opts.language;
    const std::string tag = mapLanguageTag(language);
    if (tag.empty()) {
        return ConvertResult{false,
                             "Unsupported Windows OCR language '" + language + "'"};
    }

    std::string initError;
    if (!ensureWinRtApartment(initError)) {
        return ConvertResult{false, initError};
    }
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    try {
        // Bytes -> stream -> SoftwareBitmap (decode stage).
        SoftwareBitmap bitmap{nullptr};
        try {
            InMemoryRandomAccessStream stream;
            DataWriter writer(stream);
            writer.WriteBytes(winrt::array_view<const uint8_t>(
                imageBytes.data(),
                static_cast<uint32_t>(imageBytes.size())));
            writer.StoreAsync().get();
            writer.DetachStream();
            stream.Seek(0);
            BitmapDecoder decoder = BitmapDecoder::CreateAsync(stream).get();
            bitmap = decoder.GetSoftwareBitmapAsync().get();
        } catch (const winrt::hresult_error&) {
            return ConvertResult{false, "Windows OCR: could not decode image"};
        }
        if (bitmap == nullptr) {
            return ConvertResult{false, "Windows OCR: could not decode image"};
        }
        if (ctx.isCancelled()) {
            return ConvertResult{false, "Cancelled"};
        }

        const uint32_t width = bitmap.PixelWidth();
        const uint32_t height = bitmap.PixelHeight();
        const uint32_t maxDim = OcrEngine::MaxImageDimension();
        if (maxDim > 0 && (width > maxDim || height > maxDim)) {
            return ConvertResult{
                false, "Windows OCR: image exceeds maximum dimension " +
                           std::to_string(maxDim) + "px"};
        }

        // Language pack gate: null engine == not installed.
        // (BCP-47 tags are ASCII; hstring takes a wide view.)
        std::wstring tagWide;
        tagWide.reserve(tag.size());
        for (const char c : tag) {
            tagWide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
        }
        OcrEngine engine{nullptr};
        try {
            engine = OcrEngine::TryCreateFromLanguage(Language(winrt::hstring(tagWide)));
        } catch (const winrt::hresult_error& e) {
            return ConvertResult{false,
                                 "Windows OCR: could not create engine for language '" +
                                     tag + "' (HRESULT " + hexCode(e.code().value) + ")"};
        }
        if (engine == nullptr) {
            return ConvertResult{false,
                                 "Windows OCR language pack for '" + tag +
                                     "' is not installed"};
        }

        const auto ocrResult = engine.RecognizeAsync(bitmap).get();
        if (ctx.isCancelled()) {
            return ConvertResult{false, "Cancelled"};
        }

        OcrResult result;
        result.imageWidthPx = static_cast<double>(width);
        result.imageHeightPx = static_cast<double>(height);

        for (const auto& winLine : ocrResult.Lines()) {
            OcrLine line;
            line.confidence = 0.0; // WinRT OcrLine exposes no confidence.
            bool haveBox = false;
            double minX = 0, minY = 0, maxX = 0, maxY = 0;
            for (const auto& winWord : winLine.Words()) {
                const std::string text = winrt::to_string(winWord.Text());
                if (text.empty()) {
                    continue;
                }
                const Rect rect = winWord.BoundingRect();
                OcrWordBox word;
                word.text = text;
                word.xPx = rect.X;
                word.yPx = rect.Y;
                word.wPx = rect.Width;
                word.hPx = rect.Height;
                word.confidence = 0.0; // WinRT OcrWord exposes no confidence.
                line.words.push_back(std::move(word));

                const double x2 = rect.X + rect.Width;
                const double y2 = rect.Y + rect.Height;
                if (!haveBox) {
                    minX = rect.X;
                    minY = rect.Y;
                    maxX = x2;
                    maxY = y2;
                    haveBox = true;
                } else {
                    minX = minX < rect.X ? minX : rect.X;
                    minY = minY < rect.Y ? minY : rect.Y;
                    maxX = maxX > x2 ? maxX : x2;
                    maxY = maxY > y2 ? maxY : y2;
                }
            }
            if (line.words.empty()) {
                continue;
            }
            if (haveBox) {
                line.xPx = minX;
                line.yPx = minY;
                line.wPx = maxX - minX;
                line.hPx = maxY - minY;
            }
            result.lines.push_back(std::move(line));
        }

        out = std::move(result);
        return ConvertResult{true, ""};
    } catch (const winrt::hresult_error& e) {
        return ConvertResult{false,
                             "Windows OCR failed (HRESULT " +
                                 hexCode(e.code().value) + ")"};
    } catch (const std::exception& e) {
        return ConvertResult{false, std::string("Windows OCR failed: ") + e.what()};
    }
}

} // namespace fc
