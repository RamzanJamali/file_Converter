#include "util/OleCompoundFile.hpp"

#include <algorithm>
#include <fstream>
#include <unordered_set>
#include <utility>

namespace fc {

namespace {

constexpr std::uint32_t kFreeSect = 0xFFFFFFFFu;
constexpr std::uint32_t kEndOfChain = 0xFFFFFFFEu;
constexpr std::uint32_t kNoStream = 0xFFFFFFFFu;
constexpr std::uint64_t kMaxFileBytes = 512ull * 1024 * 1024; // 512 MiB
constexpr std::size_t kMaxDirEntries = 10000;
constexpr int kMaxTreeDepth = 32;

std::uint16_t readLe16(const std::uint8_t* p)
{
    return static_cast<std::uint16_t>(p[0] |
           (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t readLe32(const std::uint8_t* p)
{
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t readLe64(const std::uint8_t* p)
{
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    }
    return v;
}

std::uint16_t readLe16At(const std::vector<std::uint8_t>& buf, std::uint64_t off)
{
    return readLe16(buf.data() + static_cast<std::size_t>(off));
}

std::uint32_t readLe32At(const std::vector<std::uint8_t>& buf, std::uint64_t off)
{
    return readLe32(buf.data() + static_cast<std::size_t>(off));
}

void appendUtf8(std::string& out, std::uint32_t cp)
{
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// `byteLen` is the directory name length in bytes (including the
// terminating NUL when present). Unpaired surrogates become U+FFFD.
std::string utf16LeToUtf8(const std::uint8_t* data, std::size_t byteLen)
{
    std::size_t units = byteLen / 2;
    if (units > 0 && readLe16(data + (units - 1) * 2) == 0) {
        --units; // terminating NUL
    }
    std::string out;
    for (std::size_t i = 0; i < units; ++i) {
        const std::uint16_t u = readLe16(data + i * 2);
        std::uint32_t cp;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 < units) {
                const std::uint16_t u2 = readLe16(data + (i + 1) * 2);
                if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                    cp = 0x10000u + ((static_cast<std::uint32_t>(u) - 0xD800u) << 10) +
                         (static_cast<std::uint32_t>(u2) - 0xDC00u);
                    ++i;
                } else {
                    cp = 0xFFFD;
                }
            } else {
                cp = 0xFFFD;
            }
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            cp = 0xFFFD;
        } else {
            cp = u;
        }
        appendUtf8(out, cp);
    }
    return out;
}

char lowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equalsIgnoreCase(const std::string& a, const std::string& b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (lowerAscii(a[i]) != lowerAscii(b[i])) {
            return false;
        }
    }
    return true;
}

std::string normalizeLookup(const std::string& name)
{
    std::string out = name;
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.size() >= 2 && out[0] == '.' && out[1] == '/') {
        out.erase(0, 2);
    }
    while (!out.empty() && out.front() == '/') {
        out.erase(out.begin());
    }
    while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

std::string leafName(const std::string& path)
{
    const std::size_t pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

} // namespace

bool OleCompoundFile::sectorBytes(std::uint32_t sector, const char* what,
                                  const std::uint8_t*& outPtr, std::string& error) const
{
    const std::uint64_t offset =
        (static_cast<std::uint64_t>(sector) + 1) * sectorSize_;
    if (offset > bytes_.size() || sectorSize_ > bytes_.size() - offset) {
        error = "Truncated OLE file: sector " + std::to_string(sector) + " for " +
                what + " is beyond the end of the file";
        return false;
    }
    outPtr = bytes_.data() + static_cast<std::size_t>(offset);
    return true;
}

bool OleCompoundFile::readFatChain(std::uint32_t startSector, bool hasSize,
                                   std::uint64_t size, const char* what,
                                   std::vector<std::uint8_t>& out,
                                   std::string& error) const
{
    out.clear();
    error.clear();
    if (hasSize && size == 0) {
        return true;
    }
    if (startSector == kEndOfChain || startSector == kFreeSect) {
        error = std::string("Truncated OLE file: missing sector chain for ") + what;
        return false;
    }

    const std::uint64_t cap = static_cast<std::uint64_t>(fat_.size()) + 1;
    std::unordered_set<std::uint32_t> visited;
    std::uint32_t cur = startSector;
    while (cur != kEndOfChain) {
        if (cur == kFreeSect) {
            error = std::string("Corrupt OLE file: free sector in chain for ") + what;
            out.clear();
            return false;
        }
        if (!visited.insert(cur).second) {
            error = std::string("Corrupt OLE file: cyclic sector chain for ") + what;
            out.clear();
            return false;
        }
        if (visited.size() > cap) {
            error = std::string("Corrupt OLE file: sector chain too long for ") + what;
            out.clear();
            return false;
        }
        const std::uint8_t* ptr = nullptr;
        if (!sectorBytes(cur, what, ptr, error)) {
            out.clear();
            return false;
        }
        std::uint64_t take = sectorSize_;
        if (hasSize) {
            const std::uint64_t remaining = size - out.size();
            take = std::min<std::uint64_t>(take, remaining);
        }
        out.insert(out.end(), ptr, ptr + static_cast<std::size_t>(take));
        if (hasSize && out.size() >= size) {
            break;
        }
        if (cur >= fat_.size()) {
            error = "Corrupt OLE file: FAT entry out of range for sector " +
                    std::to_string(cur) + " in " + what;
            out.clear();
            return false;
        }
        cur = fat_[cur];
    }
    if (hasSize && out.size() < size) {
        error = std::string("Truncated OLE file: sector chain for ") + what +
                " ended before " + std::to_string(size) + " bytes";
        out.clear();
        return false;
    }
    return true;
}

bool OleCompoundFile::readMiniStream(const DirEntry& entry,
                                     std::vector<std::uint8_t>& out,
                                     std::string& error) const
{
    out.clear();
    error.clear();
    if (entry.streamSize == 0) {
        return true;
    }
    const std::string what = entry.name.empty() ? "mini stream" : entry.name;
    if (entry.startSector == kEndOfChain || entry.startSector == kFreeSect) {
        error = "Truncated OLE file: missing mini-sector chain for stream " + what;
        return false;
    }
    if (miniFat_.empty() || miniStream_.empty()) {
        error = "Truncated OLE file: no mini stream for stream " + what;
        return false;
    }

    const std::uint64_t cap = static_cast<std::uint64_t>(miniFat_.size()) + 1;
    std::unordered_set<std::uint32_t> visited;
    std::uint32_t cur = entry.startSector;
    while (out.size() < entry.streamSize) {
        if (cur == kEndOfChain) {
            error = "Truncated OLE file: mini-sector chain for stream " + what +
                    " ended before " + std::to_string(entry.streamSize) + " bytes";
            out.clear();
            return false;
        }
        if (cur == kFreeSect) {
            error = "Corrupt OLE file: free mini sector in stream " + what;
            out.clear();
            return false;
        }
        if (!visited.insert(cur).second) {
            error = "Corrupt OLE file: cyclic mini-sector chain for stream " + what;
            out.clear();
            return false;
        }
        if (visited.size() > cap) {
            error = "Corrupt OLE file: mini-sector chain too long for stream " + what;
            out.clear();
            return false;
        }
        if (cur >= miniFat_.size()) {
            error = "Corrupt OLE file: MiniFAT entry out of range for mini sector " +
                    std::to_string(cur) + " in stream " + what;
            out.clear();
            return false;
        }
        const std::uint64_t offset = static_cast<std::uint64_t>(cur) * miniSectorSize_;
        if (offset > miniStream_.size() ||
            miniSectorSize_ > miniStream_.size() - offset) {
            error = "Truncated OLE file: mini sector " + std::to_string(cur) +
                    " for stream " + what + " is beyond the mini stream";
            out.clear();
            return false;
        }
        const std::uint64_t remaining = entry.streamSize - out.size();
        const std::uint64_t take = std::min<std::uint64_t>(miniSectorSize_, remaining);
        const std::uint8_t* ptr = miniStream_.data() + static_cast<std::size_t>(offset);
        out.insert(out.end(), ptr, ptr + static_cast<std::size_t>(take));
        if (out.size() >= entry.streamSize) {
            break;
        }
        cur = miniFat_[cur];
    }
    return true;
}

bool OleCompoundFile::walkTree(std::uint32_t siblingIndex, const std::string& parentPath,
                               int depth, std::string& error)
{
    if (siblingIndex == kNoStream) {
        return true;
    }
    if (depth > kMaxTreeDepth) {
        error = "Corrupt OLE file: directory tree too deep";
        return false;
    }

    // Iterative in-order walk of the left/right sibling BST: the
    // left spine goes on an explicit stack, so a degenerate sibling
    // chain cannot overflow the call stack. Storage children are
    // descended recursively (bounded by kMaxTreeDepth).
    std::vector<std::uint32_t> stack;
    std::uint32_t cur = siblingIndex;
    while (cur != kNoStream || !stack.empty()) {
        while (cur != kNoStream) {
            if (cur >= entries_.size()) {
                error = "Corrupt OLE file: directory entry index out of range";
                return false;
            }
            if (visited_[cur] != 0) {
                error = "Corrupt OLE file: cyclic directory tree";
                return false;
            }
            visited_[cur] = 1;
            stack.push_back(cur);
            cur = entries_[cur].left;
        }
        cur = stack.back();
        stack.pop_back();

        const DirEntry& entry = entries_[cur];
        if (entry.type == 2) { // stream
            StreamRef ref;
            ref.path = parentPath.empty() ? entry.name : parentPath + "/" + entry.name;
            ref.entryIndex = cur;
            streams_.push_back(std::move(ref));
        } else if (entry.type == 1) { // storage
            if (entry.child != kNoStream) {
                const std::string childPath =
                    parentPath.empty() ? entry.name : parentPath + "/" + entry.name;
                if (!walkTree(entry.child, childPath, depth + 1, error)) {
                    return false;
                }
            }
        } else if (entry.type == 5) { // nested root: children keep the parent path
            if (entry.child != kNoStream &&
                !walkTree(entry.child, parentPath, depth, error)) {
                return false;
            }
        }
        // Type 0 (unknown/empty) and other types contribute no stream.

        cur = entries_[cur].right;
    }
    return true;
}

int OleCompoundFile::findStream(const std::string& name) const
{
    const std::string wanted = normalizeLookup(name);
    if (wanted.empty()) {
        return -1;
    }
    for (std::size_t i = 0; i < streams_.size(); ++i) {
        if (equalsIgnoreCase(streams_[i].path, wanted)) {
            return static_cast<int>(i);
        }
    }
    if (wanted.find('/') == std::string::npos) {
        for (std::size_t i = 0; i < streams_.size(); ++i) {
            if (equalsIgnoreCase(leafName(streams_[i].path), wanted)) {
                return static_cast<int>(i);
            }
        }
    }
    return -1;
}

bool OleCompoundFile::open(const std::vector<std::uint8_t>& bytes, std::string& error)
{
    error.clear();
    const auto clearState = [this]() {
        bytes_.clear();
        sectorSize_ = 512;
        miniSectorSize_ = 64;
        miniCutoff_ = 4096;
        majorVersion_ = 3;
        fat_.clear();
        miniFat_.clear();
        miniStream_.clear();
        entries_.clear();
        streams_.clear();
        visited_.clear();
    };
    clearState();

    if (bytes.size() > kMaxFileBytes) {
        error = "OLE file too large";
        return false;
    }
    static const std::uint8_t kSignature[8] = {0xD0, 0xCF, 0x11, 0xE0,
                                               0xA1, 0xB1, 0x1A, 0xE1};
    if (bytes.size() < 512) {
        bool sigMatches = bytes.size() >= 8;
        for (std::size_t i = 0; sigMatches && i < 8; ++i) {
            sigMatches = bytes[i] == kSignature[i];
        }
        if (!sigMatches) {
            error = "Not an OLE compound file (bad signature)";
        } else {
            error = "Truncated OLE file: header is incomplete";
        }
        return false;
    }
    for (std::size_t i = 0; i < 8; ++i) {
        if (bytes[i] != kSignature[i]) {
            error = "Not an OLE compound file (bad signature)";
            return false;
        }
    }

    const std::uint16_t byteOrder = readLe16At(bytes, 28);
    if (byteOrder == 0xFEFF) {
        error = "Big-endian OLE compound files are not supported (little-endian only)";
        return false;
    }
    if (byteOrder != 0xFFFE) {
        error = "Invalid OLE byte order";
        return false;
    }
    majorVersion_ = readLe16At(bytes, 26);
    if (majorVersion_ != 3 && majorVersion_ != 4) {
        error = "Unsupported OLE major version " + std::to_string(majorVersion_);
        clearState();
        return false;
    }
    const std::uint16_t sectorShift = readLe16At(bytes, 30);
    if (sectorShift < 9 || sectorShift > 12) {
        error = "Invalid OLE sector shift";
        clearState();
        return false;
    }
    sectorSize_ = 1u << sectorShift;
    const std::uint16_t miniSectorShift = readLe16At(bytes, 32);
    if (miniSectorShift > 20) {
        error = "Invalid OLE mini sector shift";
        clearState();
        return false;
    }
    miniSectorSize_ = 1u << miniSectorShift;
    if (miniSectorSize_ == 0 || miniSectorSize_ > sectorSize_) {
        error = "Invalid OLE mini sector size";
        clearState();
        return false;
    }
    miniCutoff_ = readLe32At(bytes, 56);
    const std::uint32_t firstDirSector = readLe32At(bytes, 48);
    const std::uint32_t firstMiniFatSector = readLe32At(bytes, 60);
    const std::uint32_t numMiniFatSectors = readLe32At(bytes, 64);
    const std::uint32_t firstDifatSector = readLe32At(bytes, 68);

    bytes_ = bytes;

    // DIFAT: 109 header entries, then DIFAT sector chains (each
    // sector holds sectorSize_/4 - 1 entries plus a next pointer).
    std::vector<std::uint32_t> fatSectorIds;
    const auto pushFatId = [&fatSectorIds](std::uint32_t id) {
        if (id != kFreeSect && id != kEndOfChain) {
            fatSectorIds.push_back(id);
        }
    };
    for (std::uint32_t i = 0; i < 109; ++i) {
        pushFatId(readLe32At(bytes_, 76 + static_cast<std::uint64_t>(i) * 4));
    }
    {
        std::unordered_set<std::uint32_t> seen;
        const std::uint64_t cap = bytes_.size() / sectorSize_ + 1;
        std::uint32_t cur = firstDifatSector;
        while (cur != kEndOfChain && cur != kFreeSect) {
            if (!seen.insert(cur).second) {
                error = "Corrupt OLE file: cyclic DIFAT chain";
                clearState();
                return false;
            }
            if (seen.size() > cap) {
                error = "Corrupt OLE file: DIFAT chain too long";
                clearState();
                return false;
            }
            const std::uint8_t* ptr = nullptr;
            if (!sectorBytes(cur, "DIFAT", ptr, error)) {
                clearState();
                return false;
            }
            const std::uint32_t entriesPerSector = sectorSize_ / 4 - 1;
            for (std::uint32_t i = 0; i < entriesPerSector; ++i) {
                pushFatId(readLe32(ptr + static_cast<std::size_t>(i) * 4));
            }
            cur = readLe32(ptr + static_cast<std::size_t>(entriesPerSector) * 4);
        }
    }
    if (fatSectorIds.empty()) {
        error = "Corrupt OLE file: missing FAT sectors";
        clearState();
        return false;
    }

    // FAT: the listed FAT sectors, each a u32 array.
    fat_.reserve(fatSectorIds.size() * (sectorSize_ / 4));
    for (const std::uint32_t id : fatSectorIds) {
        const std::uint8_t* ptr = nullptr;
        if (!sectorBytes(id, "FAT", ptr, error)) {
            clearState();
            return false;
        }
        for (std::uint32_t i = 0; i < sectorSize_ / 4; ++i) {
            fat_.push_back(readLe32(ptr + static_cast<std::size_t>(i) * 4));
        }
    }

    // Directory: chain from firstDirSector via the FAT.
    if (firstDirSector == kEndOfChain || firstDirSector == kFreeSect) {
        error = "Corrupt OLE file: missing directory";
        clearState();
        return false;
    }
    std::vector<std::uint8_t> dirBytes;
    if (!readFatChain(firstDirSector, false, 0, "directory", dirBytes, error)) {
        clearState();
        return false;
    }
    const std::size_t entryCount = dirBytes.size() / 128;
    if (entryCount > kMaxDirEntries) {
        error = "Corrupt OLE file: too many directory entries";
        clearState();
        return false;
    }
    entries_.reserve(entryCount);
    for (std::size_t i = 0; i < entryCount; ++i) {
        const std::uint8_t* e = dirBytes.data() + i * 128;
        const std::uint16_t nameLen = readLe16(e + 64);
        if (nameLen > 64 || (nameLen % 2) != 0) {
            error = "Corrupt OLE file: invalid directory entry name length";
            clearState();
            return false;
        }
        DirEntry entry;
        entry.name = nameLen >= 2 ? utf16LeToUtf8(e, nameLen) : std::string();
        entry.type = e[66];
        entry.left = readLe32(e + 68);
        entry.right = readLe32(e + 72);
        entry.child = readLe32(e + 76);
        entry.startSector = readLe32(e + 116);
        entry.streamSize = (majorVersion_ == 3)
                               ? readLe32(e + 120)
                               : readLe64(e + 120);
        entries_.push_back(std::move(entry));
    }

    std::size_t rootIndex = entries_.size();
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].type == 5) {
            rootIndex = i;
            break;
        }
    }
    if (rootIndex >= entries_.size()) {
        error = "Corrupt OLE file: missing root entry";
        clearState();
        return false;
    }

    visited_.assign(entries_.size(), 0);
    visited_[rootIndex] = 1; // a tree link back to the root is a cycle
    streams_.clear();
    if (entries_[rootIndex].child != kNoStream &&
        !walkTree(entries_[rootIndex].child, "", 0, error)) {
        clearState();
        return false;
    }

    // MiniFAT: chain from firstMiniFatSector via the FAT.
    miniFat_.clear();
    if (firstMiniFatSector != kEndOfChain && firstMiniFatSector != kFreeSect &&
        numMiniFatSectors > 0) {
        std::vector<std::uint8_t> miniFatBytes;
        if (!readFatChain(firstMiniFatSector, false, 0, "MiniFAT", miniFatBytes, error)) {
            clearState();
            return false;
        }
        const std::uint64_t expected =
            static_cast<std::uint64_t>(numMiniFatSectors) * sectorSize_;
        if (miniFatBytes.size() > expected) {
            miniFatBytes.resize(static_cast<std::size_t>(expected));
        }
        for (std::size_t i = 0; i + 4 <= miniFatBytes.size(); i += 4) {
            miniFat_.push_back(readLe32(miniFatBytes.data() + i));
        }
    }

    // Mini stream: the root entry's stream, always via the FAT.
    miniStream_.clear();
    if (entries_[rootIndex].streamSize > 0) {
        if (!readFatChain(entries_[rootIndex].startSector, true,
                          entries_[rootIndex].streamSize, "mini stream",
                          miniStream_, error)) {
            clearState();
            return false;
        }
    }
    return true;
}

bool OleCompoundFile::openFile(const std::string& path, std::string& error)
{
    error.clear();
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        error = "Cannot open file: " + path;
        return false;
    }
    const std::streampos end = in.tellg();
    if (end < 0) {
        error = "Cannot open file: " + path;
        return false;
    }
    if (static_cast<std::uint64_t>(end) > kMaxFileBytes) {
        error = "OLE file too large: " + path;
        return false;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(end));
    if (end > 0) {
        in.seekg(0, std::ios::beg);
        in.read(reinterpret_cast<char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
        if (!in) {
            error = "Failed to read file: " + path;
            return false;
        }
    }
    return open(bytes, error);
}

std::vector<std::string> OleCompoundFile::streamNames() const
{
    std::vector<std::string> out;
    out.reserve(streams_.size());
    for (const StreamRef& ref : streams_) {
        out.push_back(ref.path);
    }
    return out;
}

bool OleCompoundFile::hasStream(const std::string& name) const
{
    return findStream(name) >= 0;
}

bool OleCompoundFile::readStream(const std::string& name, std::vector<std::uint8_t>& out,
                                 std::string& error) const
{
    out.clear();
    error.clear();
    const int index = findStream(name);
    if (index < 0) {
        error = "Stream not found: " + name;
        return false;
    }
    const DirEntry entry = entries_[streams_[static_cast<std::size_t>(index)].entryIndex];
    if (entry.streamSize == 0) {
        out.clear(); // zero-size streams are empty even with ENDOFCHAIN start
        return true;
    }
    if (entry.streamSize > kMaxFileBytes) {
        error = "OLE stream too large: " + name;
        return false;
    }
    std::vector<std::uint8_t> data;
    if (entry.streamSize < miniCutoff_) {
        if (!readMiniStream(entry, data, error)) {
            out.clear();
            return false;
        }
    } else {
        const std::string what = entry.name.empty() ? name : entry.name;
        if (!readFatChain(entry.startSector, true, entry.streamSize, what.c_str(), data,
                          error)) {
            out.clear();
            return false;
        }
    }
    out = std::move(data);
    return true;
}

} // namespace fc
