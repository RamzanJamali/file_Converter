#pragma once

#include "core/Formats.hpp"
#include "core/IConverter.hpp"

#include <functional>
#include <memory>
#include <vector>

namespace fc {

// Marker error returned by the direct-image hook when the input
// kind is not handled directly; ConvertService falls through to
// the model path on exactly this message.
inline constexpr const char* kDirectUnsupportedMarker = "__direct_unsupported__";

// Owns the registered parsers/renderers. Registering a second
// parser/renderer for a format already present REPLACES the previous
// one (the old instance is destroyed); registration order is otherwise
// preserved for the *Formats() listings. A null unique_ptr is ignored.
// find*() are null-safe: they return nullptr when no matching
// parser/renderer is registered.
class ConverterRegistry {
public:
    void addParser(std::unique_ptr<IParser> parser);
    void addRenderer(std::unique_ptr<IRenderer> renderer);

    IParser* findParser(Format format) const;
    IRenderer* findRenderer(Format format) const;

    std::vector<Format> rendererFormats() const;
    std::vector<Format> parserFormats() const;

    // True iff a parser for `from` and a renderer for `to` are both
    // registered. Unknown on either side is never convertible.
    bool canConvert(Format from, Format to) const;

    // Phase B3/B2-fix: optional direct-to-image hook (PDF or raster
    // image or SVG in, PNG/JPEG out at native size, bypassing the
    // Document model). Set by registerAllConverters when the
    // PDFium image writer is built; empty otherwise. Kept as a
    // type-erased function so core headers stay free of engine
    // types. ConvertService prefers it for eligible jobs; a result
    // whose error equals kDirectUnsupportedMarker falls through to
    // the normal model path instead of failing.
    using DirectImageFn =
        std::function<ConvertResult(const std::string&, const std::string&,
                                    const ConversionOptions&, const ConversionContext&)>;
    DirectImageFn directImageFn;
    void setDirectImageFn(DirectImageFn fn);

private:
    std::vector<std::unique_ptr<IParser>> parsers_;
    std::vector<std::unique_ptr<IRenderer>> renderers_;
};

} // namespace fc
