#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Plain-text parser (Phase 2A): decoded UTF-8 text -> one default
// section; blank-line-separated paragraph groups become Paragraph blocks
// (see TextParser.cpp for the decoding/paragraph rules).
class TextParser : public IParser {
public:
    Format format() const override;
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
