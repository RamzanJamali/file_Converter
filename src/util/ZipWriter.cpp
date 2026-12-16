#include "util/ZipWriter.hpp"

#include <zlib.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>
#include <vector>

namespace fc {

namespace {

constexpr std::uint32_t kSigLocal = 0x04034b50;   // PK\x03\x04
constexpr std::uint32_t kSigCentral = 0x02014b50; // PK\x01\x02
constexpr std::uint32_t kSigEocd = 0x06054b50;    // PK\x05\x06
constexpr std::uint16_t kVersion = 20;            // 2.0 (deflate)
constexpr std::uint16_t kFlagUtf8 = 0x0800;       // bit 11: UTF-8 names
constexpr std::uint16_t kDosDate19800101 = 0x0021; // ((1980-1980)<<9)|(1<<5)|1
constexpr std::uint16_t kDosTimeMidnight = 0x0000;
constexpr std::uint16_t kMethodStored = 0;
constexpr std::uint16_t kMethodDeflate = 8;

struct CentralInfo {
    std::string name;
    std::uint16_t method = kMethodStored;
    std::uint32_t crc = 0;
    std::uint32_t compSize = 0;
    std::uint32_t uncompSize = 0;
    std::uint32_t localOffset = 0;
};

// Raw-DEFLATE compresses `data` at level 6 (deflateInit2, -15).
bool deflateRaw(const std::vector<std::uint8_t>& data, std::vector<std::uint8_t>& out)
{
    z_stream strm{};
    if (deflateInit2(&strm, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }
    strm.next_in = const_cast<Bytef*>(data.data());
    strm.avail_in = static_cast<uInt>(data.size()); // size guarded by caller
    std::array<std::uint8_t, 65536> chunk{};
    int rc = Z_OK;
    while (rc == Z_OK) {
        strm.next_out = chunk.data();
        strm.avail_out = static_cast<uInt>(chunk.size());
        rc = deflate(&strm, Z_FINISH);
        const std::size_t produced = chunk.size() - strm.avail_out;
        if (produced > 0) {
            out.insert(out.end(), chunk.begin(),
                       chunk.begin() + static_cast<std::ptrdiff_t>(produced));
        }
        if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
            break;
        }
        if (rc == Z_STREAM_END) {
            break;
        }
        if (rc == Z_BUF_ERROR && produced == 0) {
            rc = -1; // no progress possible: treat as failure
            break;
        }
    }
    deflateEnd(&strm);
    return rc == Z_STREAM_END;
}

class ArchiveWriter {
public:
    explicit ArchiveWriter(std::ofstream& out) : out_(out) {}

    bool u16(std::uint16_t v)
    {
        const std::array<std::uint8_t, 2> bytes = {
            static_cast<std::uint8_t>(v & 0xFF),
            static_cast<std::uint8_t>((v >> 8) & 0xFF)};
        return bytesOut(bytes.data(), bytes.size());
    }

    bool u32(std::uint32_t v)
    {
        const std::array<std::uint8_t, 4> bytes = {
            static_cast<std::uint8_t>(v & 0xFF),
            static_cast<std::uint8_t>((v >> 8) & 0xFF),
            static_cast<std::uint8_t>((v >> 16) & 0xFF),
            static_cast<std::uint8_t>((v >> 24) & 0xFF)};
        return bytesOut(bytes.data(), bytes.size());
    }

    bool bytesOut(const void* data, std::size_t size)
    {
        if (size == 0) {
            return out_.good();
        }
        out_.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        if (!out_) {
            return false;
        }
        offset_ += size;
        return true;
    }

    bool stringOut(const std::string& s)
    {
        return bytesOut(s.data(), s.size());
    }

    std::uint64_t offset() const { return offset_; }

private:
    std::ofstream& out_;
    std::uint64_t offset_ = 0;
};

} // namespace

bool writeZipFile(const std::string& path, const std::vector<ZipWriteEntry>& entries,
                  std::string& error)
{
    error.clear();

    if (entries.size() > std::numeric_limits<std::uint16_t>::max()) {
        error = "Too many ZIP entries (non-ZIP64 limit is 65535)";
        return false;
    }
    for (const ZipWriteEntry& entry : entries) {
        if (entry.name.empty()) {
            error = "ZIP entry with empty name";
            return false;
        }
        if (entry.name.size() > std::numeric_limits<std::uint16_t>::max()) {
            error = "ZIP entry name too long: " + entry.name;
            return false;
        }
        if (entry.data.size() > std::numeric_limits<std::uint32_t>::max()) {
            error = "ZIP entry too large (non-ZIP64 limit is 4 GiB): " + entry.name;
            return false;
        }
    }

    // Create parent directories when needed.
    {
        const std::filesystem::path outPath(path);
        const std::filesystem::path parent = outPath.parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
            if (ec || !std::filesystem::is_directory(parent, ec)) {
                error = "Cannot create output directory: " + parent.string();
                return false;
            }
        }
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "Cannot open output file: " + path;
        return false;
    }
    ArchiveWriter writer(out);

    const auto failWith = [&](const std::string& message) {
        error = message;
        out.close();
        std::error_code ec;
        std::filesystem::remove(path, ec); // drop the partial archive
        return false;
    };

    std::vector<CentralInfo> central;
    central.reserve(entries.size());

    for (const ZipWriteEntry& entry : entries) {
        // CRC32 over the raw data.
        uLong crc = crc32(0L, Z_NULL, 0);
        if (!entry.data.empty()) {
            crc = crc32(crc, entry.data.data(),
                        static_cast<uInt>(entry.data.size()));
        }

        // Compress; fall back to stored when deflate does not shrink
        // the payload by more than the 16-byte slack.
        std::vector<std::uint8_t> compressed;
        std::uint16_t method = kMethodStored;
        const std::vector<std::uint8_t>* storedData = &entry.data;
        if (!entry.data.empty()) {
            if (!deflateRaw(entry.data, compressed)) {
                return failWith("Compression failed for ZIP entry: " + entry.name);
            }
            if (compressed.size() + 16 < entry.data.size()) {
                method = kMethodDeflate;
            } else {
                compressed.clear();
            }
        }
        const std::vector<std::uint8_t>& payload =
            (method == kMethodDeflate) ? compressed : *storedData;

        if (writer.offset() > std::numeric_limits<std::uint32_t>::max()) {
            return failWith("ZIP archive too large (non-ZIP64 limit is 4 GiB)");
        }
        CentralInfo info;
        info.name = entry.name;
        info.method = method;
        info.crc = static_cast<std::uint32_t>(crc);
        info.compSize = static_cast<std::uint32_t>(payload.size());
        info.uncompSize = static_cast<std::uint32_t>(entry.data.size());
        info.localOffset = static_cast<std::uint32_t>(writer.offset());

        const auto nameLen = static_cast<std::uint16_t>(entry.name.size());
        const bool ok = writer.u32(kSigLocal) && writer.u16(kVersion) &&
                        writer.u16(kFlagUtf8) && writer.u16(method) &&
                        writer.u16(kDosTimeMidnight) && writer.u16(kDosDate19800101) &&
                        writer.u32(info.crc) && writer.u32(info.compSize) &&
                        writer.u32(info.uncompSize) && writer.u16(nameLen) &&
                        writer.u16(0) && writer.stringOut(entry.name) &&
                        writer.bytesOut(payload.data(), payload.size());
        if (!ok) {
            return failWith("Failed to write output file: " + path);
        }
        central.push_back(std::move(info));
    }

    // Central directory.
    if (writer.offset() > std::numeric_limits<std::uint32_t>::max()) {
        return failWith("ZIP archive too large (non-ZIP64 limit is 4 GiB)");
    }
    const std::uint32_t cdOffset = static_cast<std::uint32_t>(writer.offset());
    for (const CentralInfo& info : central) {
        const auto nameLen = static_cast<std::uint16_t>(info.name.size());
        const bool ok = writer.u32(kSigCentral) && writer.u16(kVersion) &&
                        writer.u16(kVersion) && writer.u16(kFlagUtf8) &&
                        writer.u16(info.method) && writer.u16(kDosTimeMidnight) &&
                        writer.u16(kDosDate19800101) && writer.u32(info.crc) &&
                        writer.u32(info.compSize) && writer.u32(info.uncompSize) &&
                        writer.u16(nameLen) && writer.u16(0) && writer.u16(0) &&
                        writer.u16(0) && writer.u16(0) && writer.u32(0) &&
                        writer.u32(info.localOffset) && writer.stringOut(info.name);
        if (!ok) {
            return failWith("Failed to write output file: " + path);
        }
    }
    const std::uint64_t cdSize64 = writer.offset() - cdOffset;
    if (cdSize64 > std::numeric_limits<std::uint32_t>::max()) {
        return failWith("ZIP central directory too large (non-ZIP64 limit is 4 GiB)");
    }

    // End of central directory.
    const auto count = static_cast<std::uint16_t>(central.size());
    const bool ok = writer.u32(kSigEocd) && writer.u16(0) && writer.u16(0) &&
                    writer.u16(count) && writer.u16(count) &&
                    writer.u32(static_cast<std::uint32_t>(cdSize64)) &&
                    writer.u32(cdOffset) && writer.u16(0);
    if (!ok) {
        return failWith("Failed to write output file: " + path);
    }

    out.flush();
    if (!out) {
        return failWith("Failed to write output file: " + path);
    }
    out.close();
    if (!out) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        error = "Failed to write output file: " + path;
        return false;
    }
    return true;
}

} // namespace fc
