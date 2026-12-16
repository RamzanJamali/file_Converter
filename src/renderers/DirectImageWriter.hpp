#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase B2-fix direct image transcode (registered as the
// ConverterRegistry direct-image hook): renders/transcodes the
// *source* image at native size instead of round-tripping through
// the Document model onto an A4 page.
//  - PDF: delegates to renderPdfDirectToImages (ImageWriter.cpp).
//  - Png/Jpeg/Bmp/Webp/Gif: Leptonica decode (JPEG EXIF orientation
//    applied) -> PNG/JPEG encode at native pixel dimensions.
//    Tiff deliberately goes through the model path (multi-page).
//  - Svg: SvgImageParser's rasterized PNG bytes (JPEG re-encoded
//    via Leptonica when requested).
// Returns ConvertResult{false, kDirectUnsupportedMarker} for
// anything not handled here (incl. decode failures), so
// ConvertService falls through to the normal model path.
ConvertResult renderDirectToImages(const std::string& inputPath,
                                   const std::string& outputPath,
                                   const ConversionOptions& opts,
                                   const ConversionContext& ctx);

} // namespace fc
