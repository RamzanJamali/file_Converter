#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Markdown parser (Phase 2A subset): line-based block parse into one
// default section (see MarkdownParser.cpp for the supported subset and
// the explicit limitations).
class MarkdownParser : public IParser {
public:
    Format format() const override;
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
