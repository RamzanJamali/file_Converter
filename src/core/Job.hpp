#pragma once

#include "core/Formats.hpp"
#include "core/Options.hpp"

#include <atomic>
#include <string>

namespace fc {

enum class JobStatus { Queued, Running, Succeeded, Failed, Cancelled };

struct ConversionJob {
    std::string id;
    std::string inputPath;
    std::string outputPath;
    Format inputFormat = Format::Unknown;
    Format outputFormat = Format::Unknown;
    ConversionOptions options;
    JobStatus status = JobStatus::Queued;
    double progress = 0.0; // 0..1
    std::string errorMessage;
    // Phase 3E4: runtime-only user password for an encrypted input
    // (e.g. a password-protected PDF). Never persisted to settings.
    std::string password;
};

struct IProgressSink {
    virtual ~IProgressSink() = default;
    virtual void onProgress(const ConversionJob& job) = 0;
};

struct ConversionContext {
    IProgressSink* progress = nullptr;
    const std::atomic<bool>* cancelRequested = nullptr;
    // Phase 3E1a options plumbing: set by ConvertService (enriched
    // copy) so parsers/renderers can read the job's options and the
    // derived output format from the context alone. Null/Unknown
    // when a context is built by hand (existing call sites).
    const ConversionOptions* options = nullptr;
    Format outputFormat = Format::Unknown;
    // Phase 3E4: runtime-only password copied from the ConversionJob
    // by ConvertService (see ConvertService.cpp); parsers that open
    // encrypted inputs (PdfParser) authenticate with it. Never
    // persisted to settings.
    std::string password;

    bool isCancelled() const
    {
        return cancelRequested != nullptr && cancelRequested->load();
    }

    void report(const ConversionJob& job) const
    {
        if (progress != nullptr) {
            progress->onProgress(job);
        }
    }
};

} // namespace fc
