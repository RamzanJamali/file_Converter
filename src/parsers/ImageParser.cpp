// ImageParser (Phase 2C1): raster image file -> fc::Document with one
// ImageBlock per page/frame.
//
// Decode paths:
//  - TIFF (bytes carry TIFF magic, or this instance is Format::Tiff):
//    libtiff over an in-memory byte vector (TIFFClientOpen with custom
//    read/seek/size callbacks; see MemoryIO below), one ImageBlock per
//    directory/page via TIFFReadRGBAImageOriented(ORIENTATION_TOPLEFT).
//    If that yields no pages, fall through to the Leptonica path; if
//    that also fails the error is "Could not decode TIFF image: ...".
//  - Everything else (png/jpeg/gif/bmp/webp, and the TIFF fallback):
//    leptonica pixReadMem(bytes). Animated GIFs yield their first
//    frame only (pixReadMem limitation, documented).
//
// Every decoded Pix is re-encoded to PNG bytes (pixWriteMemPng); if
// that fails we fall back to JPEG (quality 90) and report the JPEG
// mime type on the block. Natural size rule: widthPt = px*72/96
// (96 dpi), same formula the PDF renderer uses for natural sizes.
//
// TIFF row order: TIFFReadRGBAImageOriented with ORIENTATION_TOPLEFT
// fills the raster with row 0 = top row of the image (verified
// empirically by the fc2c TIFF test: a page whose stored row 0 is red
// and row 1 is green decodes to a Pix whose top row is red). The
// raster is therefore copied row-by-row, top first, into the Pix
// (whose rows are also top-to-bottom) with no flipping.
//
// OCR (Phase 3E1b): when the conversion context carries options with
// OCR enabled + ocrImages, and the target is textual (Text/Markdown/
// Docx/Xlsx/Csv) or a PDF with searchableTextLayer, each decoded
// page's PNG bytes are also OCR'd and the resulting Paragraphs
// (source == OCR) are appended AFTER that page's ImageBlock. Writers
// decide how to use the pairing: Text/Markdown emit the OCR text,
// Docx includes both image and text, and for PDF the paragraphs
// render as a following text page/page content -- NOT an invisible
// overlay on the image (PdfRenderer limitation, overlay deferred).
// Any OCR failure is swallowed (image-only document, parse still
// succeeds); cancellation before OCR is checked and propagates via
// the post-decode check in parse().

#include "parsers/ImageParser.hpp"

#include "ocr/OcrService.hpp"

#include <leptonica/allheaders.h>
#include <tiffio.h>

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace fc {
namespace {

// Pix rows are top-to-bottom; natural size at 96 dpi.
double pxToPt(int px)
{
    return static_cast<double>(px) * 72.0 / 96.0;
}

std::string fileNameOf(const std::string& path)
{
    return std::filesystem::path(path).filename().string();
}

struct EncodedImage {
    std::vector<std::uint8_t> bytes;
    std::string mimeType;
    int widthPx = 0;
    int heightPx = 0;
};

// Encode a Pix to PNG bytes; on failure fall back to JPEG (quality 90).
// Caller keeps ownership of pix.
bool encodePixToImage(Pix* pix, EncodedImage& out)
{
    if (pix == nullptr) {
        return false;
    }
    out.widthPx = pixGetWidth(pix);
    out.heightPx = pixGetHeight(pix);
    if (out.widthPx <= 0 || out.heightPx <= 0) {
        return false;
    }

    l_uint8* data = nullptr;
    std::size_t size = 0;
    if (pixWriteMemPng(&data, &size, pix, 0.0f) == 0 && data != nullptr && size > 0) {
        out.bytes.assign(data, data + size);
        out.mimeType = "image/png";
        std::free(data);
        return true;
    }
    if (data != nullptr) {
        std::free(data);
        data = nullptr;
        size = 0;
    }
    if (pixWriteMemJpeg(&data, &size, pix, 90, 0) == 0 && data != nullptr && size > 0) {
        out.bytes.assign(data, data + size);
        out.mimeType = "image/jpeg";
        std::free(data);
        return true;
    }
    if (data != nullptr) {
        std::free(data);
    }
    out.bytes.clear();
    out.mimeType.clear();
    return false;
}

bool isTextualFormat(Format format)
{
    return format == Format::Text || format == Format::Markdown ||
           format == Format::Docx || format == Format::Xlsx ||
           format == Format::Csv;
}

// Phase 3E1b OCR gate for image inputs: options present, OCR enabled
// and ocrImages on, and a textual target (or PDF + searchableTextLayer).
bool wantOcr(const ConversionContext& ctx)
{
    if (ctx.options == nullptr || !ctx.options->ocr.enabled ||
        !ctx.options->ocr.ocrImages) {
        return false;
    }
    if (isTextualFormat(ctx.outputFormat)) {
        return true;
    }
    return ctx.outputFormat == Format::Pdf && ctx.options->pdf.searchableTextLayer;
}

// OCR one encoded page image (PNG bytes, or the JPEG fallback bytes)
// and append the resulting paragraphs after its ImageBlock. Any
// failure (no engine, decode error, cancelled) is swallowed: the
// image-only document remains valid and the parse still succeeds.
void appendOcrParagraphs(const std::vector<std::uint8_t>& pngBytes,
                         const ConversionContext& ctx, std::vector<Block>& blocks)
{
    if (pngBytes.empty() || !wantOcr(ctx)) {
        return;
    }
    if (ctx.isCancelled()) {
        return;
    }
    std::vector<Paragraph> paras;
    const ConvertResult ocrRes = ocrImageToDocument(pngBytes, ctx.options->ocr, ctx, paras);
    if (!ocrRes.ok) {
        return;
    }
    for (Paragraph& para : paras) {
        blocks.push_back(Block(std::move(para)));
    }
}

ImageBlock makeImageBlock(EncodedImage image, const std::string& inputPath,
                          const std::string& fileName)
{
    ImageBlock block;
    block.bytes = std::move(image.bytes);
    block.mimeType = std::move(image.mimeType);
    block.sourcePath = inputPath;
    block.widthPt = pxToPt(image.widthPx);
    block.heightPt = pxToPt(image.heightPx);
    block.altText = fileName;
    return block;
}

// Single-image decode via leptonica (png/jpeg/gif/bmp/webp, TIFF first
// page). Appends at most one block; returns false on any failure.
bool decodeLeptonicaSingle(const std::vector<std::uint8_t>& bytes,
                             const std::string& inputPath,
                             const std::string& fileName,
                             const ConversionContext& ctx,
                             std::vector<Block>& blocks)
{
    if (ctx.isCancelled() || bytes.empty()) {
        return false;
    }
    Pix* pix = pixReadMem(bytes.data(), bytes.size());
    if (pix == nullptr) {
        return false;
    }
    EncodedImage image;
    const bool ok = encodePixToImage(pix, image);
    pixDestroy(&pix);
    if (!ok) {
        return false;
    }
    // Keep the encoded bytes (PNG, or JPEG fallback) for OCR before
    // they move into the ImageBlock.
    const std::vector<std::uint8_t> pngBytes = image.bytes;
    blocks.push_back(Block(makeImageBlock(std::move(image), inputPath, fileName)));
    appendOcrParagraphs(pngBytes, ctx, blocks);
    return true;
}

// ------------------------------------------------------------- TIFF --

struct MemoryIO {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::int64_t pos = 0; // current offset (toff_t is int64 in libtiff)
};

tmsize_t memoryRead(thandle_t handle, void* buf, tmsize_t size)
{
    auto* io = static_cast<MemoryIO*>(handle);
    if (io == nullptr || buf == nullptr || size <= 0 || io->data == nullptr) {
        return 0;
    }
    if (io->pos < 0 || io->pos >= static_cast<std::int64_t>(io->size)) {
        return 0;
    }
    const std::size_t avail = io->size - static_cast<std::size_t>(io->pos);
    const std::size_t want = static_cast<std::size_t>(size);
    const std::size_t count = avail < want ? avail : want;
    std::memcpy(buf, io->data + static_cast<std::size_t>(io->pos), count);
    io->pos += static_cast<std::int64_t>(count);
    return static_cast<tmsize_t>(count);
}

tmsize_t memoryWrite(thandle_t /*handle*/, void* /*buf*/, tmsize_t /*size*/)
{
    return 0; // read-only
}

toff_t memorySeek(thandle_t handle, toff_t offset, int whence)
{
    auto* io = static_cast<MemoryIO*>(handle);
    if (io == nullptr) {
        return static_cast<toff_t>(-1);
    }
    std::int64_t base = 0;
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = io->pos;
        break;
    case SEEK_END:
        base = static_cast<std::int64_t>(io->size);
        break;
    default:
        return static_cast<toff_t>(-1);
    }
    const std::int64_t next = base + static_cast<std::int64_t>(offset);
    if (next < 0) {
        return static_cast<toff_t>(-1);
    }
    io->pos = next;
    return static_cast<toff_t>(next);
}

int memoryClose(thandle_t /*handle*/)
{
    return 0;
}

toff_t memorySize(thandle_t handle)
{
    auto* io = static_cast<MemoryIO*>(handle);
    return io != nullptr ? static_cast<toff_t>(io->size) : static_cast<toff_t>(0);
}

void silentTiffError(const char* /*module*/, const char* /*fmt*/, va_list /*ap*/)
{
}

bool hasTiffMagic(const std::vector<std::uint8_t>& bytes)
{
    if (bytes.size() < 4) {
        return false;
    }
    const bool littleEndian =
        bytes[0] == 0x49 && bytes[1] == 0x49 && bytes[2] == 0x2A && bytes[3] == 0x00;
    const bool bigEndian =
        bytes[0] == 0x4D && bytes[1] == 0x4D && bytes[2] == 0x00 && bytes[3] == 0x2A;
    return littleEndian || bigEndian;
}

enum class TiffStatus { Success, Failed, Cancelled };

// Multi-page TIFF decode from memory. Appends one block per page that
// decodes and encodes cleanly; partial success keeps the pages done.
TiffStatus decodeTiffPages(const std::vector<std::uint8_t>& bytes,
                             const std::string& inputPath,
                             const std::string& fileName,
                             const ConversionContext& ctx,
                             std::vector<Block>& blocks)
{
    if (bytes.empty()) {
        return TiffStatus::Failed;
    }
    MemoryIO io;
    io.data = bytes.data();
    io.size = bytes.size();
    io.pos = 0;

    // Keep libtiff's own diagnostics off stderr while probing; the
    // caller reports a single, stable error string instead.
    TIFFErrorHandler prevError = TIFFSetErrorHandler(silentTiffError);
    TIFFErrorHandler prevWarning = TIFFSetWarningHandler(silentTiffError);

    TIFF* tif = TIFFClientOpen("memory.tiff", "r", &io, memoryRead, memoryWrite,
                               memorySeek, memoryClose, memorySize, nullptr, nullptr);
    if (tif == nullptr) {
        TIFFSetErrorHandler(prevError);
        TIFFSetWarningHandler(prevWarning);
        return TiffStatus::Failed;
    }

    TiffStatus status = TiffStatus::Success;
    const tdir_t directoryCount = TIFFNumberOfDirectories(tif);
    for (tdir_t dir = 0; dir < directoryCount; ++dir) {
        if (ctx.isCancelled()) {
            status = TiffStatus::Cancelled;
            break;
        }
        if (dir > 0 && TIFFSetDirectory(tif, dir) != 1) {
            break;
        }
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        if (TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w) != 1 ||
            TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h) != 1 || w == 0 || h == 0) {
            continue; // unreadable directory: skip it
        }
        if (static_cast<std::size_t>(w) >
                std::numeric_limits<std::size_t>::max() / static_cast<std::size_t>(h)) {
            break; // absurd dimensions: stop rather than overflow
        }
        std::vector<std::uint32_t> raster(static_cast<std::size_t>(w) * h);
        if (TIFFReadRGBAImageOriented(tif, w, h, raster.data(),
                                      ORIENTATION_TOPLEFT, 0) != 1) {
            continue; // undecodable page: skip it
        }
        Pix* pix = pixCreate(static_cast<int>(w), static_cast<int>(h), 32);
        if (pix == nullptr) {
            break;
        }
        // Raster row 0 is the TOP row for ORIENTATION_TOPLEFT (see the
        // file-top note; verified by the fc2c TIFF pixel test), and Pix
        // rows are top-to-bottom, so copy directly. Packed TIFF pixels
        // are ABGR as an integer value -- use the TIFFGetR/G/B/A macros
        // from tiffio.h (R in the low byte) instead of assuming a
        // memory byte order. Leptonica 32bpp wants (r<<24)|(g<<16)|
        // (b<<8)|a.
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::uint32_t pixel =
                    raster[static_cast<std::size_t>(y) * w + x];
                const std::uint32_t value =
                    (static_cast<std::uint32_t>(TIFFGetR(pixel)) << 24) |
                    (static_cast<std::uint32_t>(TIFFGetG(pixel)) << 16) |
                    (static_cast<std::uint32_t>(TIFFGetB(pixel)) << 8) |
                    static_cast<std::uint32_t>(TIFFGetA(pixel));
                pixSetPixel(pix, static_cast<int>(x), static_cast<int>(y), value);
            }
        }
        EncodedImage image;
        const bool ok = encodePixToImage(pix, image);
        pixDestroy(&pix);
        if (!ok) {
            continue;
        }
        // Per-page OCR (3E1b) on this page's encoded bytes, appended
        // after this page's ImageBlock (image-first, as general path).
        const std::vector<std::uint8_t> pngBytes = image.bytes;
        blocks.push_back(Block(makeImageBlock(std::move(image), inputPath, fileName)));
        appendOcrParagraphs(pngBytes, ctx, blocks);
    }
    if (directoryCount == 0) {
        status = TiffStatus::Failed;
    }

    TIFFClose(tif);
    TIFFSetErrorHandler(prevError);
    TIFFSetWarningHandler(prevWarning);

    if (status == TiffStatus::Cancelled) {
        return status;
    }
    return blocks.empty() ? TiffStatus::Failed : TiffStatus::Success;
}

} // namespace

ImageParser::ImageParser(Format fmt) : fmt_(fmt)
{
}

ConvertResult ImageParser::parse(const std::string& inputPath, Document& out,
                                   const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    std::vector<std::uint8_t> bytes;
    {
        std::ifstream in(inputPath, std::ios::binary);
        if (!in) {
            return ConvertResult{false, "Cannot open input file: " + inputPath};
        }
        bytes.assign(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
    }

    const std::string fileName = fileNameOf(inputPath);
    // ImageBlocks interleaved with any OCR paragraphs appended after
    // each image (Phase 3E1b); see appendOcrParagraphs.
    std::vector<Block> blocks;

    const bool wantsTiff = fmt_ == Format::Tiff || hasTiffMagic(bytes);
    if (wantsTiff) {
        // TIFF special path first (multi-page via libtiff in memory).
        const TiffStatus status =
            decodeTiffPages(bytes, inputPath, fileName, ctx, blocks);
        if (status == TiffStatus::Cancelled || ctx.isCancelled()) {
            return ConvertResult{false, "Cancelled"};
        }
        if (blocks.empty()) {
            // LibTIFF yielded nothing: fall through to leptonica's
            // single-image path (first page), then report TIFF failure.
            if (!decodeLeptonicaSingle(bytes, inputPath, fileName, ctx, blocks)) {
                if (ctx.isCancelled()) {
                    return ConvertResult{false, "Cancelled"};
                }
                return ConvertResult{false, "Could not decode TIFF image: " + inputPath};
            }
        }
    } else {
        if (!decodeLeptonicaSingle(bytes, inputPath, fileName, ctx, blocks)) {
            if (ctx.isCancelled()) {
                return ConvertResult{false, "Cancelled"};
            }
            return ConvertResult{false,
                                 "Could not decode image file (unsupported or corrupt): " +
                                     inputPath};
        }
    }
    if (blocks.empty()) { // never an empty-document success
        return ConvertResult{false,
                             wantsTiff ? "Could not decode TIFF image: " + inputPath
                                       : "Could not decode image file (unsupported or corrupt): " +
                                             inputPath};
    }
    if (ctx.isCancelled()) { // e.g. cancelled during/around OCR
        return ConvertResult{false, "Cancelled"};
    }

    Document doc;
    doc.title = std::filesystem::path(inputPath).stem().string();
    Section section; // the single default section
    for (Block& block : blocks) {
        section.blocks.push_back(std::move(block));
    }
    doc.sections.push_back(std::move(section));
    out = std::move(doc);
    return ConvertResult{true, ""};
}

} // namespace fc
