#include "util/ZipReader.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>

namespace fc {

namespace {

constexpr std::uint32_t kSigEocd = 0x06054b50;        // PK\x05\x06
constexpr std::uint32_t kSigZip64Eocd = 0x06064b50;   // PK\x06\x06
constexpr std::uint32_t kSigZip64Locator = 0x07064b50; // PK\x06\x07
constexpr std::uint32_t kSigCentral = 0x02014b50;     // PK\x01\x02
constexpr std::uint32_t kSigLocal = 0x04034b50;       // PK\x03\x04
constexpr std::uint64_t kMaxEntryBytes = 256ull * 1024 * 1024; // 256 MiB

bool hasBytes(const std::vector<std::uint8_t>& buf, std::uint64_t off, std::uint64_t len)
{
    return off <= buf.size() && len <= buf.size() - off;
}

std::uint16_t readLe16(const std::vector<std::uint8_t>& buf, std::uint64_t off)
{
    return static_cast<std::uint16_t>(buf[static_cast<std::size_t>(off)] |
           (static_cast<std::uint16_t>(buf[static_cast<std::size_t>(off + 1)]) << 8));
}

std::uint32_t readLe32(const std::vector<std::uint8_t>& buf, std::uint64_t off)
{
    return static_cast<std::uint32_t>(buf[static_cast<std::size_t>(off)]) |
           (static_cast<std::uint32_t>(buf[static_cast<std::size_t>(off + 1)]) << 8) |
           (static_cast<std::uint32_t>(buf[static_cast<std::size_t>(off + 2)]) << 16) |
           (static_cast<std::uint32_t>(buf[static_cast<std::size_t>(off + 3)]) << 24);
}

std::uint64_t readLe64(const std::vector<std::uint8_t>& buf, std::uint64_t off)
{
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(buf[static_cast<std::size_t>(off + i)]) << (8 * i);
    }
    return v;
}

std::string normalizeName(const std::string& name)
{
    std::string out = name;
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.size() >= 2 && out[0] == '.' && out[1] == '/') {
        out.erase(0, 2);
    }
    while (!out.empty() && out.front() == '/') {
        out.erase(out.begin());
    }
    return out;
}

// Inflates `compSize` raw-DEFLATE bytes at `data` into `out`.
// `expectedSize` is the central-directory uncompressed size, or
// kUnknownSize when the archive does not state one.
bool inflateEntry(const std::uint8_t* data, std::size_t compSize,
                  std::uint64_t expectedSize, bool hasExpected,
                  const std::string& entryName,
                  std::vector<std::uint8_t>& out, std::string& error)
{
    if (hasExpected && expectedSize > kMaxEntryBytes) {
        error = "ZIP entry too large: " + entryName;
        return false;
    }
    z_stream strm{};
    strm.next_in = const_cast<Bytef*>(data);
    // avail_in is uInt (32-bit); feed the input in bounded chunks.
    strm.avail_in = static_cast<uInt>(std::min<std::size_t>(
        compSize, static_cast<std::size_t>(std::numeric_limits<uInt>::max())));
    if (inflateInit2(&strm, -15) != Z_OK) {
        error = "Failed to initialize inflate for ZIP entry: " + entryName;
        return false;
    }
    if (hasExpected && expectedSize <= kMaxEntryBytes) {
        out.reserve(static_cast<std::size_t>(expectedSize));
    }
    std::array<std::uint8_t, 65536> chunk{};
    int rc = Z_OK;
    while (rc == Z_OK) {
        strm.next_out = chunk.data();
        strm.avail_out = static_cast<uInt>(chunk.size());
        rc = inflate(&strm, Z_NO_FLUSH);
        const std::size_t produced = chunk.size() - strm.avail_out;
        if (produced > 0) {
            if (out.size() + produced > kMaxEntryBytes) {
                inflateEnd(&strm);
                error = "ZIP entry too large: " + entryName;
                return false;
            }
            out.insert(out.end(), chunk.begin(),
                       chunk.begin() + static_cast<std::ptrdiff_t>(produced));
        }
        if (rc == Z_STREAM_END) {
            break;
        }
        if (rc != Z_OK) {
            break;
        }
        if (strm.avail_in == 0 && produced == 0) {
            rc = Z_BUF_ERROR; // input exhausted before stream end
            break;
        }
        // Refill input when the pending chunk was consumed but more
        // compressed bytes remain (compSize > UINT_MAX files only).
        if (strm.avail_in == 0 && static_cast<std::size_t>(strm.total_in) < compSize) {
            const std::size_t done = static_cast<std::size_t>(strm.total_in);
            strm.next_in = const_cast<Bytef*>(data + done);
            strm.avail_in = static_cast<uInt>(std::min<std::size_t>(
                compSize - done,
                static_cast<std::size_t>(std::numeric_limits<uInt>::max())));
        }
    }
    inflateEnd(&strm);
    if (rc == Z_STREAM_END) {
        if (hasExpected && static_cast<std::uint64_t>(out.size()) != expectedSize) {
            error = "ZIP entry size mismatch: " + entryName;
            return false;
        }
        return true;
    }
    error = "Inflate failed for ZIP entry: " + entryName;
    return false;
}

} // namespace

bool readZipFile(const std::string& path, std::vector<ZipEntry>& out, std::string& error)
{
    out.clear();
    error.clear();

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "Cannot open ZIP file";
        return false;
    }
    std::vector<std::uint8_t> buf((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
    if (buf.size() < 22) {
        error = "Not a ZIP file (too small)";
        return false;
    }

    // Locate the End Of Central Directory record: scan the last
    // min(size, 65557 + 22) bytes from the end and take the last
    // signature occurrence whose comment length fits the file.
    const std::uint64_t tailLen = std::min<std::uint64_t>(
        buf.size(), 65557ull + 22ull);
    const std::uint64_t tailStart = buf.size() - tailLen;
    std::uint64_t eocdPos = buf.size(); // sentinel: not found
    for (std::uint64_t pos = buf.size() - 22;; --pos) {
        if (pos >= tailStart && readLe32(buf, pos) == kSigEocd) {
            const std::uint16_t commentLen = readLe16(buf, pos + 20);
            if (pos + 22 + commentLen <= buf.size()) {
                eocdPos = pos;
                break; // last fitting occurrence wins
            }
        }
        if (pos == tailStart || pos == 0) {
            break;
        }
    }
    if (eocdPos == buf.size()) {
        error = "Not a ZIP file (no end of central directory)";
        return false;
    }

    std::uint64_t entryCount = readLe16(buf, eocdPos + 10);
    std::uint64_t cdSize = readLe32(buf, eocdPos + 12);
    std::uint64_t cdOffset = readLe32(buf, eocdPos + 16);

    const bool needZip64 = entryCount == 0xFFFF || cdSize == 0xFFFFFFFFull ||
                           cdOffset == 0xFFFFFFFFull;
    if (needZip64) {
        // The ZIP64 locator sits immediately before the EOCD record.
        if (eocdPos < 20 || !hasBytes(buf, eocdPos - 20, 20) ||
            readLe32(buf, eocdPos - 20) != kSigZip64Locator) {
            error = "Corrupt ZIP64 end of central directory";
            return false;
        }
        const std::uint64_t zip64Pos = readLe64(buf, eocdPos - 20 + 8);
        if (!hasBytes(buf, zip64Pos, 56) || readLe32(buf, zip64Pos) != kSigZip64Eocd) {
            error = "Corrupt ZIP64 end of central directory";
            return false;
        }
        // Layout after signature: size(8), madeBy(2), needed(2),
        // disk(4), cdDisk(4), entriesThisDisk(8), totalEntries(8),
        // cdSize(8), cdOffset(8).
        if (entryCount == 0xFFFF) {
            entryCount = readLe64(buf, zip64Pos + 32);
        }
        if (cdSize == 0xFFFFFFFFull) {
            cdSize = readLe64(buf, zip64Pos + 40);
        }
        if (cdOffset == 0xFFFFFFFFull) {
            cdOffset = readLe64(buf, zip64Pos + 48);
        }
    }
    (void)cdSize; // bounds are enforced per central header below
    if (!hasBytes(buf, cdOffset, 0) || cdOffset > buf.size()) {
        error = "Corrupt ZIP central directory offset";
        return false;
    }

    std::uint64_t pos = cdOffset;
    for (std::uint64_t i = 0; i < entryCount; ++i) {
        if (!hasBytes(buf, pos, 46) || readLe32(buf, pos) != kSigCentral) {
            error = "Corrupt ZIP central directory";
            return false;
        }
        const std::uint16_t flags = readLe16(buf, pos + 8);
        const std::uint16_t method = readLe16(buf, pos + 10);
        std::uint64_t compSize = readLe32(buf, pos + 20);
        std::uint64_t uncompSize = readLe32(buf, pos + 24);
        bool hasExpected = uncompSize != 0xFFFFFFFFull;
        const std::uint16_t nameLen = readLe16(buf, pos + 28);
        const std::uint16_t extraLen = readLe16(buf, pos + 30);
        const std::uint16_t commentLen = readLe16(buf, pos + 32);
        std::uint64_t localOffset = readLe32(buf, pos + 42);
        if (!hasBytes(buf, pos + 46, static_cast<std::uint64_t>(nameLen) + extraLen + commentLen)) {
            error = "Truncated ZIP central directory";
            return false;
        }
        const std::string name(
            reinterpret_cast<const char*>(buf.data() + static_cast<std::size_t>(pos + 46)),
            nameLen);

        // ZIP64 extra field (id 0x0001) carries the real values for
        // whichever of uncompressed/compressed/offset are sentinel.
        std::uint64_t extraPos = pos + 46 + nameLen;
        const std::uint64_t extraEnd = extraPos + extraLen;
        while (extraPos + 4 <= extraEnd) {
            const std::uint16_t fieldId = readLe16(buf, extraPos);
            const std::uint16_t fieldSize = readLe16(buf, extraPos + 2);
            const std::uint64_t fieldData = extraPos + 4;
            if (fieldData + fieldSize > extraEnd) {
                break;
            }
            if (fieldId == 0x0001) {
                std::uint64_t p = fieldData;
                const std::uint64_t end = fieldData + fieldSize;
                if (uncompSize == 0xFFFFFFFFull && p + 8 <= end) {
                    uncompSize = readLe64(buf, p);
                    hasExpected = true;
                    p += 8;
                }
                if (compSize == 0xFFFFFFFFull && p + 8 <= end) {
                    compSize = readLe64(buf, p);
                    p += 8;
                }
                if (localOffset == 0xFFFFFFFFull && p + 8 <= end) {
                    localOffset = readLe64(buf, p);
                    p += 8;
                }
            }
            extraPos = fieldData + fieldSize;
        }

        if ((flags & 0x0001) != 0) {
            error = "Encrypted ZIP entries unsupported";
            return false;
        }

        ZipEntry entry;
        entry.name = name;
        const bool isDirectory = !name.empty() && name.back() == '/';
        if (!isDirectory) {
            // Locate the entry data via its local file header.
            if (!hasBytes(buf, localOffset, 30) || readLe32(buf, localOffset) != kSigLocal) {
                error = "Corrupt ZIP local file header for entry: " + name;
                return false;
            }
            const std::uint16_t localNameLen = readLe16(buf, localOffset + 26);
            const std::uint16_t localExtraLen = readLe16(buf, localOffset + 28);
            const std::uint64_t dataPos = localOffset + 30 + localNameLen + localExtraLen;
            if (!hasBytes(buf, dataPos, compSize)) {
                error = "Truncated ZIP entry data: " + name;
                return false;
            }
            const std::uint8_t* dataPtr = buf.data() + static_cast<std::size_t>(dataPos);
            if (method == 0) {
                if (hasExpected && compSize != uncompSize) {
                    error = "ZIP entry size mismatch: " + name;
                    return false;
                }
                if (uncompSize > kMaxEntryBytes) {
                    error = "ZIP entry too large: " + name;
                    return false;
                }
                entry.data.assign(dataPtr, dataPtr + static_cast<std::size_t>(compSize));
            } else if (method == 8) {
                if (!inflateEntry(dataPtr, static_cast<std::size_t>(compSize),
                                  uncompSize, hasExpected, name, entry.data, error)) {
                    return false;
                }
            } else {
                error = "Unsupported ZIP compression method " +
                        std::to_string(method) + " for entry: " + name;
                return false;
            }
        }
        out.push_back(std::move(entry));
        pos += 46ull + nameLen + extraLen + commentLen;
    }
    return true;
}

const ZipEntry* findZipEntry(const std::vector<ZipEntry>& entries, const std::string& name)
{
    for (const ZipEntry& entry : entries) {
        if (entry.name == name) {
            return &entry;
        }
    }
    const std::string wanted = normalizeName(name);
    for (const ZipEntry& entry : entries) {
        if (normalizeName(entry.name) == wanted) {
            return &entry;
        }
    }
    return nullptr;
}

} // namespace fc
