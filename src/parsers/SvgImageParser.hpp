#pragma once

#include "core/IConverter.hpp"

namespace fc {

// SVG parser (Phase 3B5, resvg since migration Phase 4):
// SVG -> fc::Document via resvg rasterization.
//
// The input file bytes are parsed with resvg_parse_tree_from_data()
// (gzip .svgz data is accepted too); the shared resvg options carry
// dpi 72 (so physical units map 1:1 to points), system fonts loaded
// once per process, and a resources dir set per call from the input
// path's parent directory for relative <image href> resolution.
// resvg is single-page: the image is rasterized once at the
// requested DPI (ctx.options image.dpi, else 150; <= 0 -> 150;
// clamped to 36..600) over premultiplied RGBA, composited over
// WHITE (transparent regions become white, matching the previous
// opaque output; alpha is intentionally not preserved), and encoded
// to PNG via a Leptonica Pix + pixWriteMemPng(). The result is one
// default Section holding one ImageBlock (mimeType "image/png",
// sourcePath = inputPath, widthPt/heightPt from the resvg image
// size, altText = file stem); Document.title is the file stem.
// Vectors and text are NOT preserved as editable content -- the
// page is a raster image. No OCR is performed here.
//
// Only built when resvg is available (FC_HAVE_SVG_PARSER, see
// CMakeLists.txt); RegisterConverters guards registration with the
// same define. See docs/phase3-report.md (Phase 3B5) for details.
class SvgImageParser : public IParser {
public:
    Format format() const override { return Format::Svg; }
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
