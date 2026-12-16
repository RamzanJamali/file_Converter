#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase 3B1 CSV renderer (Format::Csv). Uses the FIRST table found
// in the document body blocks (section header/footer blocks are
// ignored); if the document has no table, each body paragraph
// becomes a one-column row and images are skipped. Output is
// UTF-8 without BOM (opts.text.encoding is ignored) following
// RFC 4180: fields containing ',', '"', '\n' or '\r' are quoted
// with internal quotes doubled, rows are joined by CRLF and the
// file ends with a final CRLF. A colspan cell's text goes in its
// first column and covered columns are empty. An empty result is
// an empty file. Parent directories of the output path are created.
class CsvWriter : public IRenderer {
public:
    Format format() const override;
    ConvertResult render(const Document& doc, const std::string& outputPath,
                           const ConversionOptions& opts,
                           const ConversionContext& ctx) override;
};

} // namespace fc
