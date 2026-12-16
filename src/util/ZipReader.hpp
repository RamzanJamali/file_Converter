#pragma once

// Minimal read-only ZIP reader (Phase 2D), used by parsers whose file
// format is a ZIP container (OOXML .docx/.xlsx/...). Whole-file read:
// the End Of Central Directory is located by scanning the tail of the
// file, the central directory is walked, and each entry's data is
// extracted (STORED copy or raw-DEFLATE inflate via zlib).
//
// Limitations (v1): encrypted entries are rejected; only compression
// methods 0 (stored) and 8 (deflate) are supported; a single entry
// inflating past 256 MiB aborts the read (zip-bomb guard). ZIP64
// central-directory counts/sizes/offsets are understood.

#include <cstdint>
#include <string>
#include <vector>

namespace fc {

struct ZipEntry {
    std::string name;
    std::vector<std::uint8_t> data;
};

// Reads the ZIP file at `path` and extracts every entry into `out`
// (cleared on entry). Directory entries (names ending in '/') are
// included with empty data. On failure returns false and sets `error`
// to a clear message (the caller may prefix the file path).
bool readZipFile(const std::string& path, std::vector<ZipEntry>& out, std::string& error);

// Finds an entry by exact name match first; falls back to a normalized
// match (backslashes converted to '/', leading '/' or "./" stripped on
// both sides). Returns nullptr when no entry matches.
const ZipEntry* findZipEntry(const std::vector<ZipEntry>& entries, const std::string& name);

} // namespace fc
