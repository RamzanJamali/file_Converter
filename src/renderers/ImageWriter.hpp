#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase 3B4 raster image renderer (Format::Png / Format::Jpeg):
// fc::Document -> one raster image file per PDF page.
//
// Pipeline: PdfRenderer renders the document to a unique temporary
// PDF, then PDFium rasterizes each page of that PDF at
// opts.image.dpi (<= 0 -> 150, clamped to 36..1200; 72 dpi = 1pt/px)
// onto a white-filled BGRA bitmap. The bitmap is converted to a
// Leptonica 32bpp Pix, which is encoded as PNG with
// pixWriteMemPng or as JPEG with pixWriteMemJpeg at
// opts.image.quality (<= 0 -> 90, clamped to 1..100). Because layout
// comes entirely from PdfRenderer, the raster output is pixel-wise
// the PDF output at the chosen dpi.
//
// Page 0 goes to outputPath exactly; page i > 0 goes to
// "<stem>_p<i+1><extensionForFormat(format)>" in the same directory
// (e.g. out.png, out_p2.png, out_p3.png). Parent directories of the
// output path are created. On cancellation or any failure after the
// first page, every file written by this run is removed and the
// temporary PDF is deleted.
//
// Only Png and Jpeg instances are registered in this phase (see
// RegisterConverters.cpp); other formats are rejected by render().
// Only built when PDFium (and Leptonica, via the Tesseract block)
// are available (FC_HAVE_IMAGE_RENDERER, see CMakeLists.txt);
// core_smoke deliberately gets neither the source nor the define. See
// docs/phase3-report.md (Phase 3B4) for limitations.
//
// Phase B3 direct path: PDF -> PNG/JPEG conversions render the
// *source* PDF pages directly with PDFium (pixel-faithful, no
// Document-model reflow), via the ConverterRegistry hook wired in
// RegisterConverters.cpp and preferred by ConvertService. The
// output format is derived from outputPath's extension. Password
// handling mirrors PdfParser (ctx.password, same error text; the
// GUI retry prompt keys on it). All other paths (Document ->
// PNG/JPEG, PDF -> other formats) are unchanged.
class ImageWriter : public IRenderer {
public:
    explicit ImageWriter(Format fmt);

    Format format() const override;
    ConvertResult render(const Document& doc, const std::string& outputPath,
                           const ConversionOptions& opts,
                           const ConversionContext& ctx) override;

private:
    Format fmt_;
};

// Phase B3: render a PDF file's pages directly to PNG/JPEG images
// (same naming/dpi/quality/cleanup semantics as ImageWriter::render,
// but rasterizing the source PDF instead of a PdfRenderer temp PDF).
ConvertResult renderPdfDirectToImages(const std::string& inputPdfPath,
                                      const std::string& outputPath,
                                      const ConversionOptions& opts,
                                      const ConversionContext& ctx);

} // namespace fc
