#include "core/RegisterConverters.hpp"

#include "parsers/CsvParser.hpp"
#include "parsers/DocParser.hpp"
#include "parsers/MarkdownParser.hpp"
#include "parsers/TextParser.hpp"
#include "parsers/XlsParser.hpp"
#include "renderers/CsvWriter.hpp"
#include "renderers/DocxWriter.hpp"
#include "renderers/MarkdownWriter.hpp"
#include "renderers/XlsxWriter.hpp"
#include "renderers/TextWriter.hpp"

#ifdef FC_HAVE_IMAGE_PARSER
#include "parsers/ImageParser.hpp"
#endif

#ifdef FC_HAVE_DOCX_PARSER
#include "parsers/DocxParser.hpp"
#endif

#ifdef FC_HAVE_XLSX_PARSER
#include "parsers/XlsxParser.hpp"
#endif

#ifdef FC_HAVE_PDF_RENDERER
#include "renderers/PdfRenderer.hpp"
#endif

#ifdef FC_HAVE_PDF_PARSER
#include "parsers/PdfParser.hpp"
#endif

#ifdef FC_HAVE_SVG_PARSER
#include "parsers/SvgImageParser.hpp"
#endif

#ifdef FC_HAVE_IMAGE_RENDERER
#include "renderers/DirectImageWriter.hpp"
#include "renderers/ImageWriter.hpp"
#endif

#include <memory>

namespace fc {

void registerAllConverters(ConverterRegistry& registry)
{
    registry.addParser(std::make_unique<TextParser>());
    registry.addParser(std::make_unique<MarkdownParser>());
    registry.addParser(std::make_unique<CsvParser>());
    registry.addParser(std::make_unique<DocParser>()); // Phase 4A2, unconditional
    registry.addParser(std::make_unique<XlsParser>()); // Phase 4B, unconditional

    registry.addRenderer(std::make_unique<TextWriter>());
    registry.addRenderer(std::make_unique<MarkdownWriter>());
    registry.addRenderer(std::make_unique<CsvWriter>());
    registry.addRenderer(std::make_unique<DocxWriter>()); // Phase 3B2, unconditional
    registry.addRenderer(std::make_unique<XlsxWriter>()); // Phase 3B3, unconditional

#ifdef FC_HAVE_IMAGE_PARSER
    registry.addParser(std::make_unique<ImageParser>(Format::Png));
    registry.addParser(std::make_unique<ImageParser>(Format::Jpeg));
    registry.addParser(std::make_unique<ImageParser>(Format::Bmp));
    registry.addParser(std::make_unique<ImageParser>(Format::Tiff));
    registry.addParser(std::make_unique<ImageParser>(Format::Webp));
    registry.addParser(std::make_unique<ImageParser>(Format::Gif));
#endif

#ifdef FC_HAVE_DOCX_PARSER
    registry.addParser(std::make_unique<DocxParser>());
#endif

#ifdef FC_HAVE_XLSX_PARSER
    registry.addParser(std::make_unique<XlsxParser>());
#endif

#ifdef FC_HAVE_PDF_RENDERER
    registry.addRenderer(std::make_unique<PdfRenderer>());
#endif

#ifdef FC_HAVE_PDF_PARSER
    registry.addParser(std::make_unique<PdfParser>());
#endif

#ifdef FC_HAVE_SVG_PARSER
    registry.addParser(std::make_unique<SvgImageParser>()); // Phase 3B5
#endif

#ifdef FC_HAVE_IMAGE_RENDERER
    registry.addRenderer(std::make_unique<ImageWriter>(Format::Png));   // Phase 3B4
    registry.addRenderer(std::make_unique<ImageWriter>(Format::Jpeg));  // Phase 3B4
    // Phases B3/B2-fix: direct-to-image hook (native-size
    // transcode/render bypassing the Document model in
    // ConvertService).
    registry.setDirectImageFn(
        [](const std::string& in, const std::string& out, const ConversionOptions& opts,
           const ConversionContext& ctx) { return renderDirectToImages(in, out, opts, ctx); });
#endif
}

} // namespace fc
