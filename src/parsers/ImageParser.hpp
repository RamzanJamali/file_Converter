#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Raster-image parser (Phase 2C1): one ImageParser instance per raster
// format (Png/Jpeg/Bmp/Tiff/Webp/Gif); the registry will hold one
// instance per format. Constructor precondition: fmt is one of those
// six formats (no assert needed).
//
// parse() produces a Document with title = file stem, ONE default
// Section, and one ImageBlock per page/frame (TIFF pages; first frame
// only for GIF -- a leptonica pixReadMem limitation). Each block's
// bytes are a PNG re-encode (JPEG fallback, with a JPEG mime type, if
// PNG writing fails), mimeType accordingly, sourcePath = input path,
// altText = input filename, and widthPt/heightPt = pixel size at
// 96 dpi (px * 72 / 96). SVG is deliberately NOT handled here; it is
// deferred to the MuPDF phase.
class ImageParser : public IParser {
public:
    explicit ImageParser(Format fmt);
    Format format() const override { return fmt_; }
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;

private:
    Format fmt_;
};

} // namespace fc
