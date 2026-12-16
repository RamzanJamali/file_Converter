#pragma once

#include "core/ConverterRegistry.hpp"
#include "core/IConverter.hpp"
#include "core/Job.hpp"

namespace fc {

// Orchestrates one conversion: derives unknown formats from file
// extensions, derives a default output path when none was given,
// looks up a parser/renderer pair in `registry`, then runs
// parse -> render with progress/cancellation reporting on `job`.
ConvertResult convertFile(const ConverterRegistry& registry, ConversionJob& job,
                          const ConversionContext& ctx);

} // namespace fc
