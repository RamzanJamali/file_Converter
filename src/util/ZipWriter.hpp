#pragma once

// Minimal ZIP writer (Phase 3B2), used by renderers whose file format
// is a ZIP container (OOXML .docx/...). Whole-archive write in entry
// order: each entry is CRC'd with zlib crc32() and either stored
// (method 0) or raw-DEFLATE compressed (method 8, zlib level 6,
// windowBits -15) when that actually shrinks it. Local headers carry
// a FIXED DOS timestamp (1980-01-01 00:00:00) and no data descriptor,
// so identical input produces byte-identical archives. The central
// directory and EOCD are plain (non-ZIP64) records; archives needing
// ZIP64 are rejected rather than approximated. Parent directories of
// the output path are created when needed. Duplicate entry names are
// the caller's responsibility (entries are written in given order).

#include <cstdint>
#include <string>
#include <vector>

namespace fc {

struct ZipWriteEntry {
    std::string name;
    std::vector<std::uint8_t> data;
};

// Writes `entries` (in given order) as a ZIP archive at `path`. On
// failure returns false, sets `error` to a clear message, and removes
// the partial output file when one was created.
bool writeZipFile(const std::string& path, const std::vector<ZipWriteEntry>& entries,
                  std::string& error);

} // namespace fc
