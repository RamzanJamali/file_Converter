#pragma once

#include "core/ConverterRegistry.hpp"

namespace fc {

// Registers every converter compiled into the calling target.
//
// Always: TextParser (Format::Text), MarkdownParser
// (Format::Markdown) and CsvParser (Format::Csv; Phase 3B1) --
// their sources are unconditional members of FC_PARSER_SOURCES;
// plus the Phase 3B1 TextWriter/MarkdownWriter/CsvWriter renderers,
// the Phase 3B2 DocxWriter renderer and the Phase 3B3 XlsxWriter
// renderer (FC_RENDERER_SOURCES_BASE, also unconditional; both need
// only the unconditional ZipWriter util, unlike the guarded
// DocxParser/XlsxParser parsers below).
//
// #ifdef FC_HAVE_IMAGE_PARSER: one ImageParser per raster format
// (Png, Jpeg, Bmp, Tiff, Webp, Gif). That macro is a compile
// definition set by CMake only on targets that compile
// src/parsers/ImageParser.cpp (FileConverter, core_smoke, pdf_smoke;
// requires the leptonica + TIFF::TIFF targets).
//
// #ifdef FC_HAVE_PDF_RENDERER: PdfRenderer (Format::Pdf). Note on
// the guard name (verified in CMakeLists.txt, Phase 2C2): before
// this phase FC_HAVE_PDF_RENDERER existed only as a CMake variable
// (OFF/ON status line), not as a compile definition; the Phase 2B
// block defined only FC_HAVE_LEPTONICA=1 on FileConverter. Phase
// 2C2 adds FC_HAVE_PDF_RENDERER=1 as a compile definition on exactly
// the targets that compile src/renderers/PdfRenderer.cpp
// (FileConverter and pdf_smoke), so this #ifdef is the real guard.
// core_smoke deliberately does not define it (PdfRenderer.cpp is
// not in core_smoke), so there the renderer block is excluded.
//
// #ifdef FC_HAVE_DOCX_PARSER / FC_HAVE_XLSX_PARSER: DocxParser
// (Format::Docx, Phase 2D) and XlsxParser (Format::Xlsx, Phase 2E).
// Those macros are compile definitions set by CMake only on targets
// that compile the parser sources (FileConverter, core_smoke,
// pdf_smoke; requires the pugixml::pugixml + ZLIB::ZLIB targets).
//
// #ifdef FC_HAVE_IMAGE_RENDERER: ImageWriter(Format::Png) and
// ImageWriter(Format::Jpeg) (Phase 3B4, Document -> raster pages via
// a PdfRenderer intermediate + PDFium rasterization). That macro is
// a compile definition set by CMake only on targets that compile
// src/renderers/ImageWriter.cpp (FileConverter and pdf_smoke;
// requires the pdfium and leptonica targets). core_smoke
// deliberately does not define it, so it never links PDFium for
// this writer.
//
// #ifdef FC_HAVE_SVG_PARSER: SvgImageParser (Format::Svg; Phase 3B5,
// SVG -> Document via resvg rasterization). That macro is a compile
// definition set by CMake only on targets that compile
// src/parsers/SvgImageParser.cpp (FileConverter and pdf_smoke, in
// the FC_WITH_RESVG branch via FC_PARSER_SOURCES_RESVG).
// core_smoke deliberately does not define it, so it never links
// resvg for this parser.
//
// wx-free: this header/translation unit may be used by the GUI and
// by the console smoke tests alike.
void registerAllConverters(ConverterRegistry& registry);

} // namespace fc
