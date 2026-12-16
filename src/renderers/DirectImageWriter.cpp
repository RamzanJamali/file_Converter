#include "renderers/DirectImageWriter.hpp"

#include "core/ConverterRegistry.hpp"
#include "core/Formats.hpp"
#include "renderers/ImageWriter.hpp"

#ifdef FC_HAVE_SVG_PARSER
#include "parsers/SvgImageParser.hpp"
#endif

#include <leptonica/allheaders.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif

namespace fc {
namespace {

struct LeptonicaPixDeleter {
    void operator()(Pix* pix) const
    {
        if (pix != nullptr) pixDestroy(&pix);
    }
};
using LeptonicaPixPtr = std::unique_ptr<Pix, LeptonicaPixDeleter>;

bool createParentDirectories(const std::string& outputPath, std::string& error)
{
    const std::filesystem::path parent =
        std::filesystem::path(outputPath).parent_path();
    if (parent.empty()) return true;
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec || !std::filesystem::is_directory(parent, ec)) {
        error = "Cannot create output directory: " + parent.string();
        return false;
    }
    return true;
}

bool writeBytesFile(const std::string& path, const unsigned char* data,
                    std::size_t len, std::string& error)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "Cannot open output file: " + path;
        return false;
    }
    out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
    if (!out) {
        error = "Failed to write output file: " + path;
        return false;
    }
    out.close();
    if (!out) {
        error = "Failed to write output file: " + path;
        return false;
    }
    return true;
}

int resolveJpegQuality(const ConversionOptions& opts)
{
    return opts.image.quality <= 0
               ? 90
               : std::max(1, std::min(100, opts.image.quality));
}

ConvertResult unsupported()
{
    return ConvertResult{false, kDirectUnsupportedMarker};
}

// Minimal JPEG APP1/EXIF orientation reader (this Leptonica build
// exposes no EXIF-orientation API). Returns 1..8, or 1 when absent
// or unparseable. Bounds-checked throughout.
int jpegExifOrientation(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) return 1;
    std::vector<unsigned char> buf(65536, 0);
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    const std::size_t n = static_cast<std::size_t>(in.gcount());
    if (n < 4 || buf[0] != 0xFF || buf[1] != 0xD8) return 1;
    std::size_t pos = 2;
    while (pos + 4 <= n) {
        if (buf[pos] != 0xFF) return 1;
        const unsigned char marker = buf[pos + 1];
        if (marker == 0xD9 || marker == 0xDA) break; // EOI / SOS
        const std::size_t segLen =
            (static_cast<std::size_t>(buf[pos + 2]) << 8) | buf[pos + 3];
        if (segLen < 2 || pos + 2 + segLen > n) return 1;
        if (marker == 0xE1 && segLen >= 8 &&
            buf[pos + 4] == 'E' && buf[pos + 5] == 'x' && buf[pos + 6] == 'i' &&
            buf[pos + 7] == 'f' && buf[pos + 8] == 0 && buf[pos + 9] == 0) {
            const std::size_t tiff = pos + 10;
            const std::size_t tiffEnd = pos + 2 + segLen;
            if (tiff + 8 > tiffEnd) return 1;
            const bool le = buf[tiff] == 'I' && buf[tiff + 1] == 'I';
            const bool be = buf[tiff] == 'M' && buf[tiff + 1] == 'M';
            if (!le && !be) return 1;
            const auto u16 = [&](std::size_t off) -> unsigned int {
                return le ? (buf[off] | (buf[off + 1] << 8))
                          : ((buf[off] << 8) | buf[off + 1]);
            };
            const auto u32 = [&](std::size_t off) -> std::uint32_t {
                return le ? (static_cast<std::uint32_t>(buf[off]) |
                             (static_cast<std::uint32_t>(buf[off + 1]) << 8) |
                             (static_cast<std::uint32_t>(buf[off + 2]) << 16) |
                             (static_cast<std::uint32_t>(buf[off + 3]) << 24))
                          : ((static_cast<std::uint32_t>(buf[off]) << 24) |
                             (static_cast<std::uint32_t>(buf[off + 1]) << 16) |
                             (static_cast<std::uint32_t>(buf[off + 2]) << 8) |
                             static_cast<std::uint32_t>(buf[off + 3]));
            };
            if (u16(tiff + 2) != 42) return 1;
            const std::size_t ifd = tiff + u32(tiff + 4);
            if (ifd + 2 > tiffEnd) return 1;
            const unsigned int count = u16(ifd);
            for (unsigned int i = 0; i < count; ++i) {
                const std::size_t rec = ifd + 2 + static_cast<std::size_t>(i) * 12;
                if (rec + 12 > tiffEnd) break;
                if (u16(rec) == 0x0112 && u16(rec + 2) == 3 && u32(rec + 4) >= 1) {
                    const unsigned int v = u16(rec + 8);
                    return (v >= 1 && v <= 8) ? static_cast<int>(v) : 1;
                }
            }
            return 1;
        }
        pos += 2 + segLen;
    }
    return 1;
}

// Apply an EXIF orientation (1..8) to a decoded Pix. Returns a new
// owned Pix (clone for identity). Direction of pixRotateOrth quads
// (1 = 90 CW) verified against PIL exif_transpose fixtures.
LeptonicaPixPtr applyExifOrientation(Pix* src, int orientation)
{
    switch (orientation) {
        case 2:
            return LeptonicaPixPtr(pixFlipLR(nullptr, src));
        case 3:
            return LeptonicaPixPtr(pixRotateOrth(src, 2));
        case 4:
            return LeptonicaPixPtr(pixFlipTB(nullptr, src));
        case 5: {
            LeptonicaPixPtr rotated(pixRotateOrth(src, 1));
            if (!rotated) return nullptr;
            return LeptonicaPixPtr(pixFlipLR(nullptr, rotated.get()));
        }
        case 6:
            return LeptonicaPixPtr(pixRotateOrth(src, 1));
        case 7: {
            LeptonicaPixPtr rotated(pixRotateOrth(src, 1));
            if (!rotated) return nullptr;
            return LeptonicaPixPtr(pixFlipTB(nullptr, rotated.get()));
        }
        case 8:
            return LeptonicaPixPtr(pixRotateOrth(src, 3));
        default:
            return LeptonicaPixPtr(pixClone(src));
    }
}

bool encodePixToFile(Pix* pix, Format fmt, int quality, const std::string& outputPath,
                     std::string& error)
{
    l_uint8* data = nullptr;
    std::size_t len = 0;
    l_ok rc = 0;
    if (fmt == Format::Png) {
        rc = pixWriteMemPng(&data, &len, pix, 0.0f);
    } else {
        rc = pixWriteMemJpeg(&data, &len, pix, quality, 0);
    }
    if (rc != 0 || data == nullptr || len == 0) {
        if (data != nullptr) LEPT_FREE(data);
        error = "Failed to encode image: " + outputPath;
        return false;
    }
    const bool ok = writeBytesFile(outputPath, data, len, error);
    LEPT_FREE(data);
    if (!ok) {
        std::error_code ec;
        std::filesystem::remove(outputPath, ec);
    }
    return ok;
}

} // namespace

ConvertResult renderDirectToImages(const std::string& inputPath,
                                   const std::string& outputPath,
                                   const ConversionOptions& opts,
                                   const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }
    const Format outFmt = formatFromExtension(outputPath);
    if (outFmt != Format::Png && outFmt != Format::Jpeg) {
        return unsupported();
    }
    const Format inFmt = formatFromExtension(inputPath);
    switch (inFmt) {
        case Format::Pdf:
            return renderPdfDirectToImages(inputPath, outputPath, opts, ctx);
        case Format::Png:
        case Format::Jpeg:
        case Format::Bmp:
        case Format::Webp:
        case Format::Gif: {
            std::string error;
            if (!createParentDirectories(outputPath, error)) {
                return ConvertResult{false, error};
            }
            LeptonicaPixPtr pix(pixRead(inputPath.c_str()));
            if (pix == nullptr) {
                return unsupported(); // let the model path try its decoders
            }
            if (inFmt == Format::Jpeg) {
                const int orientation = jpegExifOrientation(inputPath);
                if (orientation != 1) {
                    LeptonicaPixPtr oriented = applyExifOrientation(pix.get(), orientation);
                    if (oriented == nullptr) return unsupported();
                    pix = std::move(oriented);
                }
            }
            if (ctx.isCancelled()) {
                return ConvertResult{false, "Cancelled"};
            }
            if (!encodePixToFile(pix.get(), outFmt, resolveJpegQuality(opts),
                                 outputPath, error)) {
                return ConvertResult{false, error};
            }
            return ConvertResult{true, std::string()};
        }
#ifdef FC_HAVE_SVG_PARSER
        case Format::Svg: {
            SvgImageParser parser;
            Document doc;
            const ConvertResult parsed = parser.parse(inputPath, doc, ctx);
            if (!parsed.ok) {
                return parsed;
            }
            const ImageBlock* block = nullptr;
            for (const Section& section : doc.sections) {
                for (const Block& b : section.blocks) {
                    if (const ImageBlock* image = std::get_if<ImageBlock>(&b)) {
                        block = image;
                        break;
                    }
                }
                if (block != nullptr) break;
            }
            if (block == nullptr || block->bytes.empty()) {
                return unsupported();
            }
            std::string error;
            if (!createParentDirectories(outputPath, error)) {
                return ConvertResult{false, error};
            }
            if (ctx.isCancelled()) {
                return ConvertResult{false, "Cancelled"};
            }
            if (outFmt == Format::Png) {
                if (!writeBytesFile(outputPath, block->bytes.data(),
                                    block->bytes.size(), error)) {
                    std::error_code ec;
                    std::filesystem::remove(outputPath, ec);
                    return ConvertResult{false, error};
                }
                return ConvertResult{true, std::string()};
            }
            LeptonicaPixPtr pix(
                pixReadMem(block->bytes.data(), block->bytes.size()));
            if (pix == nullptr) return unsupported();
            if (!encodePixToFile(pix.get(), outFmt, resolveJpegQuality(opts),
                                 outputPath, error)) {
                return ConvertResult{false, error};
            }
            return ConvertResult{true, std::string()};
        }
#endif
        default:
            return unsupported();
    }
}

} // namespace fc
