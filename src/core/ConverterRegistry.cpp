#include "core/ConverterRegistry.hpp"

namespace fc {

void ConverterRegistry::addParser(std::unique_ptr<IParser> parser)
{
    if (!parser) {
        return;
    }
    const Format f = parser->format();
    for (auto& existing : parsers_) {
        if (existing->format() == f) {
            existing = std::move(parser); // replace duplicate-format registration
            return;
        }
    }
    parsers_.push_back(std::move(parser));
}

void ConverterRegistry::addRenderer(std::unique_ptr<IRenderer> renderer)
{
    if (!renderer) {
        return;
    }
    const Format f = renderer->format();
    for (auto& existing : renderers_) {
        if (existing->format() == f) {
            existing = std::move(renderer); // replace duplicate-format registration
            return;
        }
    }
    renderers_.push_back(std::move(renderer));
}

IParser* ConverterRegistry::findParser(Format format) const
{
    for (const auto& parser : parsers_) {
        if (parser->format() == format) {
            return parser.get();
        }
    }
    return nullptr;
}

IRenderer* ConverterRegistry::findRenderer(Format format) const
{
    for (const auto& renderer : renderers_) {
        if (renderer->format() == format) {
            return renderer.get();
        }
    }
    return nullptr;
}

std::vector<Format> ConverterRegistry::rendererFormats() const
{
    std::vector<Format> out;
    out.reserve(renderers_.size());
    for (const auto& renderer : renderers_) {
        out.push_back(renderer->format());
    }
    return out;
}

std::vector<Format> ConverterRegistry::parserFormats() const
{
    std::vector<Format> out;
    out.reserve(parsers_.size());
    for (const auto& parser : parsers_) {
        out.push_back(parser->format());
    }
    return out;
}

void ConverterRegistry::setDirectImageFn(DirectImageFn fn)
{
    directImageFn = std::move(fn);
}

namespace {

// Conversion matrix (single source of truth, mirrors the README
// matrix): document/text/spreadsheet inputs may convert to all
// eight offered outputs; raster images and SVG may convert to all
// except CSV (a flat cell grid has no meaningful representation of
// a single image). Registration checks live in canConvert below.
bool matrixAllows(Format from, Format to)
{
    switch (from) {
        case Format::Pdf:
        case Format::Docx:
        case Format::Doc:
        case Format::Xlsx:
        case Format::Xls:
        case Format::Text:
        case Format::Markdown:
        case Format::Csv:
            return true;
        case Format::Png:
        case Format::Jpeg:
        case Format::Bmp:
        case Format::Tiff:
        case Format::Webp:
        case Format::Gif:
        case Format::Svg:
            return to != Format::Csv;
        default:
            return false;
    }
}

} // namespace

bool ConverterRegistry::canConvert(Format from, Format to) const
{
    if (from == Format::Unknown || to == Format::Unknown) {
        return false;
    }
    return matrixAllows(from, to) && findParser(from) != nullptr &&
           findRenderer(to) != nullptr;
}

} // namespace fc
