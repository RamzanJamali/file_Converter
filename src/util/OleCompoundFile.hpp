#pragma once

// Read-only OLE Compound File Binary (CFB) parser (Phase 4A1), used by
// later legacy-format parsers (Doc etc.) whose container is an OLE
// compound file. Whole-file read: the header, DIFAT/FAT, directory
// tree, MiniFAT and mini stream are parsed up front, and individual
// streams are then copied out on demand.
//
// Supported: CFB v3 (512-byte sectors) and v4 (4096-byte sectors),
// little-endian files only, header DIFAT array plus DIFAT sector
// chains, regular FAT chains, mini-stream/MiniFAT chains, and the
// directory red-black tree stored as left/right/child sibling links.
// Stream lookup is case-insensitive (ASCII), accepts '/'-separated
// paths ("Storage/Stream") or a plain stream name, and preserves
// control-character names such as "\x05SummaryInformation".
//
// Limits: read-only; files over 512 MiB are rejected; directory
// entries over 10000, tree depth over 32, and sector/mini-sector
// chain cycles or runs longer than the FAT are errors. All offsets
// and counts are bounds-checked against the in-memory file bytes.

#include <cstdint>
#include <string>
#include <vector>

namespace fc {

class OleCompoundFile {
public:
    // Parses `bytes` as an OLE compound file. On success the object
    // holds the directory/FAT/mini-stream tables and individual
    // streams can be read with readStream(). On failure returns
    // false, sets `error`, and leaves the object empty.
    bool open(const std::vector<std::uint8_t>& bytes, std::string& error);

    // Reads the file at `path` into memory, then behaves like open().
    bool openFile(const std::string& path, std::string& error);

    // All stream entries (storages and the root entry excluded), as
    // '/'-joined paths for nested streams (e.g. "Storage/Stream");
    // root-level streams are plain names. Empty before a successful
    // open().
    std::vector<std::string> streamNames() const;

    // Copies the named stream into `out` (cleared on failure). The
    // name is matched case-insensitively (ASCII) as a '/'-separated
    // path or, when it contains no '/', as a plain leaf stream name.
    // A literal name containing the \x05 control character (e.g.
    // "\x05SummaryInformation" as a std::string) is matched as-is.
    // Missing streams fail with "Stream not found: <name>".
    bool readStream(const std::string& name, std::vector<std::uint8_t>& out,
                    std::string& error) const;

    // True when a stream with that name/path exists (same matching
    // rules as readStream()).
    bool hasStream(const std::string& name) const;

private:
    struct DirEntry {
        std::string name; // UTF-8 decoded; bytes of the raw name
        std::uint8_t type = 0; // 0 unknown, 1 storage, 2 stream, 5 root
        std::uint32_t left = 0xFFFFFFFFu;
        std::uint32_t right = 0xFFFFFFFFu;
        std::uint32_t child = 0xFFFFFFFFu;
        std::uint32_t startSector = 0xFFFFFFFEu;
        std::uint64_t streamSize = 0;
    };

    struct StreamRef {
        std::string path; // '/' joined, storage prefixes included
        std::size_t entryIndex = 0;
    };

    // Pointer to sector `sector` inside bytes_ (sectorSize_ bytes).
    // Bounds-checked; on failure `error` mentions the sector.
    bool sectorBytes(std::uint32_t sector, const char* what,
                     const std::uint8_t*& outPtr, std::string& error) const;

    // Follows a FAT chain starting at `startSector`. When `hasSize`
    // is true exactly `size` bytes are produced (the chain must
    // reach that far); otherwise the chain is followed to
    // ENDOFCHAIN. Cycle/step caps use the FAT size.
    bool readFatChain(std::uint32_t startSector, bool hasSize, std::uint64_t size,
                      const char* what, std::vector<std::uint8_t>& out,
                      std::string& error) const;

    // Follows a MiniFAT chain inside miniStream_.
    bool readMiniStream(const DirEntry& entry, std::vector<std::uint8_t>& out,
                        std::string& error) const;

    // Walks the sibling tree rooted at `siblingIndex` (left/right
    // links) under `parentPath`, descending into storages. Fills
    // streams_; visited/depth/entry caps are enforced.
    bool walkTree(std::uint32_t siblingIndex, const std::string& parentPath,
                  int depth, std::string& error);

    int findStream(const std::string& name) const;

    std::vector<std::uint8_t> bytes_;
    std::uint32_t sectorSize_ = 512;
    std::uint32_t miniSectorSize_ = 64;
    std::uint32_t miniCutoff_ = 4096;
    std::uint16_t majorVersion_ = 3;
    std::vector<std::uint32_t> fat_;
    std::vector<std::uint32_t> miniFat_;
    std::vector<std::uint8_t> miniStream_;
    std::vector<DirEntry> entries_;
    std::vector<StreamRef> streams_;
    std::vector<char> visited_; // per-open tree-walk marks, by entry
};

} // namespace fc
