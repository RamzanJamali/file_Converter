#pragma once

#include "core/DocumentModel.hpp"
#include "core/Formats.hpp"
#include "core/Job.hpp"
#include "core/Options.hpp"

#include <string>

namespace fc {

struct ConvertResult {
    bool ok = false;
    std::string error;
};

class IParser {
public:
    virtual ~IParser() = default;
    virtual Format format() const = 0;
    virtual ConvertResult parse(const std::string& inputPath, Document& out,
                                  const ConversionContext& ctx) = 0;
};

class IRenderer {
public:
    virtual ~IRenderer() = default;
    virtual Format format() const = 0;
    virtual ConvertResult render(const Document& doc, const std::string& outputPath,
                                   const ConversionOptions& opts,
                                   const ConversionContext& ctx) = 0;
};

} // namespace fc
