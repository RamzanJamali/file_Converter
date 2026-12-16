#pragma once

#include "core/IConverter.hpp"

namespace fc {

// PDF parser (Phase 3A, PDFium since migration Phase 5):
// PDFium text extraction -> fc::Document.
//
// PDFium is initialized once per process (util/PdfiumInit.hpp); the
// document is opened with an empty password first, then with the
// caller-provided password (ctx.password) on FPDF_ERR_PASSWORD (both
// user and owner passwords open). Per page, FPDFText_* characters are
// converted from PDF (y-up) coordinates to the internal y-down frame
// (generated synthetic characters are skipped; loose char boxes are
// preferred, degenerate boxes expanded around the baseline) and
// synthesized into line fragments/blocks (breaks on angle, baseline
// jump, or font-size change; consecutive lines of a paragraph share
// a block sequence). Embedded images are collected by walking page
// objects (recursing into form XObjects with composed matrices) and
// encoded to PNG via Leptonica. Text lines from all blocks of a page
// are merged into logical lines by baseline proximity, then assembled
// into paragraphs (heading levels inferred from font-size ratios
// against the document median size, list kind/level from bullet or
// numbering prefixes and indentation, alignment from block geometry)
// and gap-based tables. A page with zero text characters becomes a
// single page-render ImageBlock (150 dpi, or the OCR dpi when
// scanned-page OCR is gated on -- Phase 3E1b appends the OCR
// paragraphs after that image block). Known limitations vs the
// previous extractor: underline/strikethrough are always false (no
// PDFium per-character equivalent), and text/image reading order is
// approximated (text blocks first, then images in object order).
//
// Only built when PDFium is available (FC_HAVE_PDF_PARSER, see
// CMakeLists.txt); RegisterConverters guards registration with the
// same define. See docs/phase3-report.md for the heuristic tables
// and the limitations of this v1.
class PdfParser : public IParser {
public:
    Format format() const override { return Format::Pdf; }
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
