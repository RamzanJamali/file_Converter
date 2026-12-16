#include "core/ConvertService.hpp"

#include "core/DocumentModel.hpp"
#include "core/Formats.hpp"

#include <filesystem>

namespace fc {

namespace {

ConvertResult failJob(ConversionJob& job, const ConversionContext& ctx,
                      const std::string& message)
{
    job.status = JobStatus::Failed;
    job.errorMessage = message;
    ctx.report(job);
    return ConvertResult{false, message};
}

ConvertResult cancelledJob(ConversionJob& job, const ConversionContext& ctx)
{
    job.status = JobStatus::Cancelled;
    job.errorMessage = "Cancelled";
    ctx.report(job);
    return ConvertResult{false, "Cancelled"};
}

} // namespace

ConvertResult convertFile(const ConverterRegistry& registry, ConversionJob& job,
                          const ConversionContext& ctx)
{
    // a. Already cancelled before any work starts.
    if (ctx.isCancelled()) {
        return cancelledJob(job, ctx);
    }

    // b. Derive formats from extensions where not explicitly set.
    if (job.inputFormat == Format::Unknown) {
        job.inputFormat = formatFromExtension(job.inputPath);
    }
    if (job.outputFormat == Format::Unknown && !job.outputPath.empty()) {
        job.outputFormat = formatFromExtension(job.outputPath);
    }

    // Phase 3E1a options plumbing: enriched copy of ctx carrying the
    // job's options and the (now derived) output format, passed to
    // the parser and renderer below. Progress/cancel pointers are
    // copied, so reporting and cancellation behave exactly as with ctx.
    ConversionContext enriched = ctx;
    enriched.options = &job.options;
    enriched.outputFormat = job.outputFormat;
    enriched.password = job.password; // Phase 3E4: runtime-only, never persisted

    // c. Both formats must be known by now.
    if (job.inputFormat == Format::Unknown || job.outputFormat == Format::Unknown) {
        return failJob(job, enriched,
                       "Could not determine input/output file format from extension.");
    }

    // d. Input must exist.
    {
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::path(job.inputPath), ec)) {
            return failJob(job, enriched, "Input file not found: " + job.inputPath);
        }
    }

    // e. Derive a default output path next to the input file.
    if (job.outputPath.empty()) {
        std::filesystem::path input(job.inputPath);
        std::filesystem::path output =
            input.parent_path() /
            (input.stem().string() + "_converted" + extensionForFormat(job.outputFormat));
        job.outputPath = output.string();
    }

    // f. Matrix + registration gate (single source of truth:
    // ConverterRegistry::canConvert). Preserves the specific
    // missing-parser/renderer messages; matrix violations (e.g.
    // raster image -> CSV) get the generic unsupported message.
    if (!registry.canConvert(job.inputFormat, job.outputFormat)) {
        if (registry.findParser(job.inputFormat) == nullptr) {
            return failJob(job, enriched, "No parser registered for " +
                                              displayName(job.inputFormat) + " files yet.");
        }
        if (registry.findRenderer(job.outputFormat) == nullptr) {
            return failJob(job, enriched, "No renderer registered for " +
                                              displayName(job.outputFormat) + " files yet.");
        }
        return failJob(job, enriched,
                       "Conversion from " + displayName(job.inputFormat) + " to " +
                           displayName(job.outputFormat) + " is not supported.");
    }

    // f0. Direct-image path (Phases B3/B2-fix): eligible inputs
    // (PDF, single raster images, SVG) to PNG/JPEG render/transcode
    // directly at native size via the registered hook, bypassing
    // parse+render. The hook's unsupported marker falls through to
    // the model path below. Status/progress/error semantics mirror
    // steps g-j.
    const bool directEligibleInput =
        job.inputFormat == Format::Pdf || job.inputFormat == Format::Png ||
        job.inputFormat == Format::Jpeg || job.inputFormat == Format::Bmp ||
        job.inputFormat == Format::Webp || job.inputFormat == Format::Gif ||
        job.inputFormat == Format::Svg;
    if (directEligibleInput &&
        (job.outputFormat == Format::Png || job.outputFormat == Format::Jpeg) &&
        registry.directImageFn) {
        job.status = JobStatus::Running;
        job.progress = 0.05;
        enriched.report(job);
        ConvertResult directResult =
            registry.directImageFn(job.inputPath, job.outputPath, job.options, enriched);
        if (enriched.isCancelled()) {
            return cancelledJob(job, enriched);
        }
        if (directResult.ok) {
            job.status = JobStatus::Succeeded;
            job.progress = 1.0;
            job.errorMessage.clear();
            enriched.report(job);
            return ConvertResult{true, ""};
        }
        if (directResult.error != kDirectUnsupportedMarker) {
            return failJob(job, enriched, directResult.error);
        }
        // Unsupported-marker: fall through to the model path below.
    }

    // f. Parser/renderer lookup (existence already verified above).
    IParser* parser = registry.findParser(job.inputFormat);
    IRenderer* renderer = registry.findRenderer(job.outputFormat);

    // g. Running.
    job.status = JobStatus::Running;
    job.progress = 0.05;
    enriched.report(job);

    // h. Parse.
    Document doc;
    ConvertResult parseResult = parser->parse(job.inputPath, doc, enriched);
    if (enriched.isCancelled()) {
        return cancelledJob(job, enriched);
    }
    if (!parseResult.ok) {
        return failJob(job, enriched, parseResult.error);
    }

    // i. Render.
    job.progress = 0.5;
    enriched.report(job);
    ConvertResult renderResult =
        renderer->render(doc, job.outputPath, job.options, enriched);
    if (enriched.isCancelled()) {
        return cancelledJob(job, enriched);
    }
    if (!renderResult.ok) {
        return failJob(job, enriched, renderResult.error);
    }

    // j. Done.
    job.status = JobStatus::Succeeded;
    job.progress = 1.0;
    job.errorMessage.clear();
    enriched.report(job);
    return ConvertResult{true, ""};
}

} // namespace fc
