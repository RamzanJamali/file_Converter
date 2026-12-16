#include "core/ConvertService.hpp"
#include "core/ConverterRegistry.hpp"
#include "core/DocumentModel.hpp"
#include "core/Formats.hpp"
#include "core/IConverter.hpp"
#include "core/Job.hpp"
#include "core/JobQueue.hpp"
#include "core/Options.hpp"
#include "core/RegisterConverters.hpp"
#include "core/Settings.hpp"
#include "parsers/CsvParser.hpp"
#include "parsers/DocParser.hpp"
#include "parsers/XlsParser.hpp"
#include "parsers/ImageParser.hpp"
#include "parsers/MarkdownParser.hpp"
#include "parsers/TextParser.hpp"
#include "renderers/CsvWriter.hpp"
#include "renderers/DocxWriter.hpp"
#include "renderers/MarkdownWriter.hpp"
#include "renderers/XlsxWriter.hpp"
#include "renderers/TextWriter.hpp"
#include "util/OleCompoundFile.hpp"
#ifdef FC_HAVE_IMAGE_PARSER
#include <leptonica/allheaders.h>
#include <tiffio.h>
#endif
#ifdef FC_HAVE_DOCX_PARSER
#include "parsers/DocxParser.hpp"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#ifdef FC_HAVE_XLSX_PARSER
#include "parsers/ExcelNumberFormat.hpp"
#include "parsers/XlsxParser.hpp"
#include "util/ZipReader.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::cerr << "FAIL line " << __LINE__ << ": " << #cond << '\n'; \
        }                                                               \
    } while (0)

using namespace fc;

TableCell makeCell(const std::string& text)
{
    TableCell cell;
    Paragraph p;
    TextRun run;
    run.text = text;
    p.runs.push_back(run);
    cell.paragraphs.push_back(std::move(p));
    return cell;
}

class FakeParser : public IParser {
public:
    Format format() const override { return Format::Docx; }
    ConvertResult parse(const std::string& /*inputPath*/, Document& out,
                          const ConversionContext& /*ctx*/) override
    {
        out.title = "stub";
        return ConvertResult{true, ""};
    }
};

class FakeRenderer : public IRenderer {
public:
    Format format() const override { return Format::Pdf; }
    ConvertResult render(const Document& /*doc*/, const std::string& /*outputPath*/,
                           const ConversionOptions& /*opts*/,
                           const ConversionContext& /*ctx*/) override
    {
        return ConvertResult{true, ""};
    }
};

// Reads the whole input file into a one-section/one-paragraph Document.
class FakeTextParser : public IParser {
public:
    Format format() const override { return Format::Text; }
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& /*ctx*/) override
    {
        std::ifstream in(inputPath, std::ios::binary);
        if (!in) {
            return ConvertResult{false, "FakeTextParser: cannot open input"};
        }
        std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());

        Paragraph paragraph;
        TextRun run;
        run.text = text;
        paragraph.runs.push_back(std::move(run));

        Section section;
        section.blocks.push_back(std::move(paragraph));
        out.sections.push_back(std::move(section));
        return ConvertResult{true, ""};
    }
};

// Writes doc.plainText() verbatim to the output path.
class FakePdfRenderer : public IRenderer {
public:
    Format format() const override { return Format::Pdf; }
    ConvertResult render(const Document& doc, const std::string& outputPath,
                           const ConversionOptions& /*opts*/,
                           const ConversionContext& /*ctx*/) override
    {
        std::ofstream out(outputPath, std::ios::binary);
        if (!out) {
            return ConvertResult{false, "FakePdfRenderer: cannot open output"};
        }
        out << doc.plainText();
        if (!out) {
            return ConvertResult{false, "FakePdfRenderer: write failed"};
        }
        return ConvertResult{true, ""};
    }
};

std::string readWholeFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return "";
    }
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

// Phase 4A1 test-only CFB writer fixture (NOT shipped code): builds a
// minimal valid CFB v3 file holding `streams` in the given order.
// Sector layout: [mini stream][MiniFAT][regular streams][FAT][DIFAT
// sectors, only when more than 109 FAT sectors][directory]. Streams
// below the 4096 cutoff live in the mini stream (64-byte mini
// sectors, consecutive MiniFAT chains); larger streams get regular
// FAT chains. Directory entry 0 is the root (its stream is the mini
// stream container); stream entries 1..N form a degenerate sibling
// BST under it (each entry's right link = next entry, left =
// NOSTREAM) that readers must handle.
struct TestCfbAlloc {
    std::uint32_t startSector = 0xFFFFFFFEu;
    std::size_t miniStart = 0;
    std::size_t miniSectors = 0;
    std::size_t regularSectors = 0;
    bool isMini = false;
    bool isEmpty = false;
};

std::vector<std::uint8_t> makeTestCfb(
    const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& streams)
{
    constexpr std::uint32_t kSector = 512;
    constexpr std::uint32_t kMini = 64;
    constexpr std::uint32_t kCutoff = 4096;
    constexpr std::uint32_t kFree = 0xFFFFFFFFu;
    constexpr std::uint32_t kEnd = 0xFFFFFFFEu;
    constexpr std::uint32_t kFatSect = 0xFFFFFFFDu;
    constexpr std::uint32_t kDifSect = 0xFFFFFFFCu;

    const auto sectorsFor = [](std::size_t bytes, std::size_t unit) -> std::size_t {
        return bytes == 0 ? 0 : (bytes + unit - 1) / unit;
    };
    const auto put16 = [](std::vector<std::uint8_t>& buf, std::size_t off,
                          std::uint16_t v) {
        buf[off] = static_cast<std::uint8_t>(v & 0xFF);
        buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    };
    const auto put32 = [](std::vector<std::uint8_t>& buf, std::size_t off,
                          std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            buf[off + static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
        }
    };
    const auto put64 = [](std::vector<std::uint8_t>& buf, std::size_t off,
                          std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            buf[off + static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
        }
    };

    std::vector<TestCfbAlloc> allocs(streams.size());
    std::size_t ministreamBytes = 0;
    std::size_t miniSectorTotal = 0;
    std::size_t regularSectorTotal = 0;
    for (std::size_t i = 0; i < streams.size(); ++i) {
        const std::size_t size = streams[i].second.size();
        TestCfbAlloc& a = allocs[i];
        if (size == 0) {
            a.isEmpty = true;
        } else if (size < kCutoff) {
            a.isMini = true;
            a.miniSectors = sectorsFor(size, kMini);
            a.miniStart = miniSectorTotal;
            miniSectorTotal += a.miniSectors;
            ministreamBytes += a.miniSectors * kMini;
        } else {
            a.regularSectors = sectorsFor(size, kSector);
            regularSectorTotal += a.regularSectors;
        }
    }

    const std::size_t entriesPerFatSector = kSector / 4;
    const std::size_t miniStreamSectors = sectorsFor(ministreamBytes, kSector);
    const std::size_t miniFatSectors =
        miniStreamSectors == 0 ? 0 : sectorsFor(miniSectorTotal, entriesPerFatSector);
    const std::size_t dirSectors =
        std::max<std::size_t>(1, sectorsFor((streams.size() + 1) * 128, kSector));

    // FAT/DIFAT sector counts depend on the total sector count (and
    // vice versa); fixed-point iterate from a small guess.
    std::size_t fatSectors = 1;
    std::size_t difatSectors = 0;
    std::size_t totalSectors = 0;
    for (int iter = 0; iter < 16; ++iter) {
        totalSectors = miniStreamSectors + miniFatSectors + regularSectorTotal +
                       fatSectors + difatSectors + dirSectors;
        std::size_t needFat = sectorsFor(totalSectors, entriesPerFatSector);
        if (needFat == 0) {
            needFat = 1;
        }
        const std::size_t needDifat =
            needFat <= 109 ? 0
                           : sectorsFor(needFat - 109, entriesPerFatSector - 1);
        if (needFat == fatSectors && needDifat == difatSectors) {
            break;
        }
        fatSectors = needFat;
        difatSectors = needDifat;
    }
    totalSectors = miniStreamSectors + miniFatSectors + regularSectorTotal +
                   fatSectors + difatSectors + dirSectors;

    std::uint32_t cursor = 0;
    const std::uint32_t ministreamStart =
        miniStreamSectors > 0 ? cursor : kEnd;
    cursor += static_cast<std::uint32_t>(miniStreamSectors);
    const std::uint32_t miniFatStart = miniFatSectors > 0 ? cursor : kEnd;
    cursor += static_cast<std::uint32_t>(miniFatSectors);
    for (TestCfbAlloc& a : allocs) {
        if (a.regularSectors > 0) {
            a.startSector = cursor;
            cursor += static_cast<std::uint32_t>(a.regularSectors);
        }
    }
    const std::uint32_t fatStart = cursor;
    cursor += static_cast<std::uint32_t>(fatSectors);
    const std::uint32_t difatStart = difatSectors > 0 ? cursor : kEnd;
    cursor += static_cast<std::uint32_t>(difatSectors);
    const std::uint32_t dirStart = cursor;
    cursor += static_cast<std::uint32_t>(dirSectors);

    std::vector<std::uint8_t> file((totalSectors + 1) * kSector, 0);
    const auto copyAt = [&file](std::size_t off, const std::uint8_t* data,
                                std::size_t len) {
        if (len > 0) {
            std::copy(data, data + len, file.begin() + static_cast<std::ptrdiff_t>(off));
        }
    };
    const auto sectorOff = [](std::uint32_t sector) -> std::size_t {
        return (static_cast<std::size_t>(sector) + 1) * kSector;
    };

    // Mini stream container bytes.
    std::vector<std::uint8_t> ministream(ministreamBytes, 0);
    for (std::size_t i = 0; i < streams.size(); ++i) {
        if (allocs[i].isMini) {
            const std::size_t off = allocs[i].miniStart * kMini;
            std::copy(streams[i].second.begin(), streams[i].second.end(),
                      ministream.begin() + static_cast<std::ptrdiff_t>(off));
        }
    }
    if (ministreamBytes > 0) {
        copyAt(sectorOff(ministreamStart), ministream.data(), ministream.size());
    }

    // MiniFAT entries, consecutive chains per mini stream.
    std::vector<std::uint32_t> miniFat(miniFatSectors * entriesPerFatSector, kFree);
    for (const TestCfbAlloc& a : allocs) {
        for (std::size_t j = 0; j < a.miniSectors; ++j) {
            const std::size_t idx = a.miniStart + j;
            miniFat[idx] = (j + 1 < a.miniSectors) ? static_cast<std::uint32_t>(idx + 1)
                                                   : kEnd;
        }
    }
    for (std::size_t s = 0; s < miniFatSectors; ++s) {
        const std::size_t off = sectorOff(miniFatStart + static_cast<std::uint32_t>(s));
        for (std::size_t e = 0; e < entriesPerFatSector; ++e) {
            put32(file, off + e * 4, miniFat[s * entriesPerFatSector + e]);
        }
    }

    // Regular stream bytes.
    for (std::size_t i = 0; i < streams.size(); ++i) {
        if (allocs[i].regularSectors > 0) {
            copyAt(sectorOff(allocs[i].startSector), streams[i].second.data(),
                   streams[i].second.size());
        }
    }

    // FAT entries for every chain, then the FAT sectors themselves.
    std::vector<std::uint32_t> fat(fatSectors * entriesPerFatSector, kFree);
    const auto setChain = [&fat](std::uint32_t start, std::size_t count) {
        for (std::size_t j = 0; j < count; ++j) {
            fat[start + j] = (j + 1 < count) ? start + static_cast<std::uint32_t>(j + 1)
                                             : kEnd;
        }
    };
    if (miniStreamSectors > 0) {
        setChain(ministreamStart, miniStreamSectors);
    }
    if (miniFatSectors > 0) {
        setChain(miniFatStart, miniFatSectors);
    }
    for (const TestCfbAlloc& a : allocs) {
        if (a.regularSectors > 0) {
            setChain(a.startSector, a.regularSectors);
        }
    }
    setChain(dirStart, dirSectors);
    for (std::size_t i = 0; i < fatSectors; ++i) {
        fat[fatStart + i] = kFatSect;
    }
    for (std::size_t i = 0; i < difatSectors; ++i) {
        fat[difatStart + i] = kDifSect;
    }
    for (std::size_t s = 0; s < fatSectors; ++s) {
        const std::size_t off = sectorOff(fatStart + static_cast<std::uint32_t>(s));
        for (std::size_t e = 0; e < entriesPerFatSector; ++e) {
            put32(file, off + e * 4, fat[s * entriesPerFatSector + e]);
        }
    }

    // DIFAT sectors (only beyond the 109 header entries): 127 FAT
    // ids per sector plus the next-DIFAT pointer.
    for (std::size_t d = 0; d < difatSectors; ++d) {
        const std::size_t off = sectorOff(difatStart + static_cast<std::uint32_t>(d));
        for (std::size_t e = 0; e < entriesPerFatSector - 1; ++e) {
            const std::size_t fatIdx = 109 + d * (entriesPerFatSector - 1) + e;
            put32(file, off + e * 4,
                  fatIdx < fatSectors ? fatStart + static_cast<std::uint32_t>(fatIdx)
                                      : kFree);
        }
        put32(file, off + (entriesPerFatSector - 1) * 4,
              d + 1 < difatSectors ? difatStart + static_cast<std::uint32_t>(d + 1)
                                   : kEnd);
    }

    // Directory entries: [0] root, then one stream entry each.
    std::vector<std::uint8_t> dir(dirSectors * kSector, 0);
    const auto writeEntry = [&dir, &put16, &put32, &put64](
                                std::size_t index, const std::string& name,
                                std::uint8_t type, std::uint32_t left,
                                std::uint32_t right, std::uint32_t child,
                                std::uint32_t start, std::uint64_t size) {
        const std::size_t base = index * 128;
        for (std::size_t i = 0; i < name.size() && i < 31; ++i) {
            put16(dir, base + i * 2,
                  static_cast<std::uint16_t>(static_cast<unsigned char>(name[i])));
        }
        const std::size_t nameLen = (std::min<std::size_t>(name.size(), 31) + 1) * 2;
        put16(dir, base + 64, static_cast<std::uint16_t>(nameLen));
        dir[base + 66] = type;
        put32(dir, base + 68, left);
        put32(dir, base + 72, right);
        put32(dir, base + 76, child);
        put32(dir, base + 116, start);
        put64(dir, base + 120, size);
    };
    writeEntry(0, "Root Entry", 5, kFree, kFree,
               streams.empty() ? kFree : 1, ministreamStart, ministreamBytes);
    for (std::size_t i = 0; i < streams.size(); ++i) {
        const TestCfbAlloc& a = allocs[i];
        const std::uint32_t start = a.isEmpty ? kEnd
                                      : a.isMini ? static_cast<std::uint32_t>(a.miniStart)
                                                 : a.startSector;
        const std::uint32_t right = (i + 1 < streams.size())
                                        ? static_cast<std::uint32_t>(i + 2)
                                        : kFree;
        writeEntry(i + 1, streams[i].first, 2, kFree, right, kFree, start,
                   streams[i].second.size());
    }
    copyAt(sectorOff(dirStart), dir.data(), dir.size());

    // Header (512 bytes).
    const std::uint8_t signature[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
    std::copy(signature, signature + 8, file.begin());
    put16(file, 24, 0x003E); // minor version
    put16(file, 26, 3);      // major version 3
    put16(file, 28, 0xFFFE); // little-endian byte order
    put16(file, 30, 9);      // sector shift -> 512
    put16(file, 32, 6);      // mini sector shift -> 64
    put32(file, 40, 0);      // number of directory sectors (v3: 0)
    put32(file, 44, static_cast<std::uint32_t>(fatSectors));
    put32(file, 48, dirStart);
    put32(file, 52, 0); // transaction signature
    put32(file, 56, kCutoff);
    put32(file, 60, miniFatSectors > 0 ? miniFatStart : kEnd);
    put32(file, 64, static_cast<std::uint32_t>(miniFatSectors));
    put32(file, 68, difatSectors > 0 ? difatStart : kEnd);
    put32(file, 72, static_cast<std::uint32_t>(difatSectors));
    for (std::uint32_t i = 0; i < 109; ++i) {
        put32(file, 76 + static_cast<std::size_t>(i) * 4,
              i < fatSectors ? fatStart + i : kFree);
    }
    return file;
}

} // namespace

int main()
{
    // --- Document model ---
    Document doc;
    doc.title = "Smoke Doc";

    Section section; // A4 defaults

    Paragraph heading;
    heading.headingLevel = 1;
    {
        TextRun run;
        run.text = "Title";
        run.style.bold = true;
        heading.runs.push_back(run);
    }

    Paragraph body;
    {
        TextRun r1;
        r1.text = "Hello ";
        TextRun r2;
        r2.text = "world";
        body.runs.push_back(r1);
        body.runs.push_back(r2);
    }

    Table table;
    table.hasHeaderRow = true;
    table.columnWidthsPt = {200.0, 200.0};
    table.rows.push_back({makeCell("Name"), makeCell("Value")});
    table.rows.push_back({makeCell("Alpha"), makeCell("42")});

    ImageBlock image;
    image.bytes = {1, 2, 3};
    image.mimeType = "image/png";
    image.widthPt = 100;
    image.heightPt = 50;

    section.blocks.push_back(heading);
    section.blocks.push_back(body);
    section.blocks.push_back(table);
    section.blocks.push_back(image);
    doc.sections.push_back(std::move(section));

    const std::string docText = doc.plainText();
    CHECK(docText.find("Title") != std::string::npos);
    CHECK(docText.find("Alpha") != std::string::npos);
    CHECK(docText.find("Name") != std::string::npos);
    CHECK(body.plainText() == "Hello world");
    CHECK(heading.plainText() == "Title");
    CHECK(table.rows[1][0].plainText() == "Alpha");
    CHECK(doc.sections[0].blocks.size() == 4);
    CHECK(std::holds_alternative<ImageBlock>(doc.sections[0].blocks[3]));
    {
        const ImageBlock& img = std::get<ImageBlock>(doc.sections[0].blocks[3]);
        CHECK(img.bytes.size() == 3);
        CHECK(img.mimeType == "image/png");
        CHECK(img.widthPt == 100);
        CHECK(img.heightPt == 50);
    }

    // --- Formats ---
    CHECK(formatFromExtension(".docx") == Format::Docx);
    CHECK(formatFromExtension("a.PDF") == Format::Pdf);
    CHECK(formatFromExtension("x.md") == Format::Markdown);
    CHECK(formatFromExtension("noext") == Format::Unknown);
    CHECK(formatFromExtension("photo.JPG") == Format::Jpeg);
    CHECK(formatFromExtension("sheet.XLSX") == Format::Xlsx);
    CHECK(formatFromExtension("C:\\x\\a.PDF") == Format::Pdf);
    CHECK(formatFromExtension("docx") == Format::Docx);
    CHECK(extensionForFormat(Format::Pdf) == ".pdf");
    CHECK(extensionForFormat(Format::Jpeg) == ".jpg");
    CHECK(mimeForFormat(Format::Png) == "image/png");

    // --- Option defaults ---
    ConversionOptions defaults;
    CHECK(defaults.pdf.dpi == 300);
    CHECK(defaults.ocr.language == "eng");
    CHECK(defaults.excel.sheetName == "Sheet1");
    CHECK(defaults.pdf.page.choice == PageChoice::A4);

    // --- Settings roundtrip ---
    {
        AppSettings custom;
        custom.defaults.pdf.dpi = 150;
        custom.defaults.ocr.language = "deu";
        custom.defaults.pdf.page.margins.left = 25;
        custom.defaults.excel.sheetName = "Data";
        custom.defaults.pdf.page.landscape = true;
        custom.defaults.ocr.autoOcrScannedPdf = false;
        custom.lastOutputDir = "C:\\out";
        custom.openOutputFolderAfterConvert = true;

        std::filesystem::path iniPath =
            std::filesystem::temp_directory_path() / "fc_settings_test.ini";
        std::string error;
        bool saved = saveSettings(custom, iniPath.string(), error);
        CHECK(saved);

        AppSettings loaded;
        bool didLoad = loadSettings(loaded, iniPath.string());
        CHECK(didLoad);
        CHECK(loaded.defaults.pdf.dpi == 150);
        CHECK(loaded.defaults.ocr.language == "deu");
        CHECK(loaded.defaults.pdf.page.margins.left == 25);
        CHECK(loaded.defaults.excel.sheetName == "Data");
        CHECK(loaded.defaults.pdf.page.landscape == true);
        CHECK(loaded.defaults.ocr.autoOcrScannedPdf == false);
        CHECK(loaded.lastOutputDir == "C:\\out");
        CHECK(loaded.openOutputFolderAfterConvert == true);

        std::error_code ec;
        std::filesystem::remove(iniPath, ec);
        CHECK(!std::filesystem::exists(iniPath));

        // Missing file: loadSettings returns false, defaults retained.
        AppSettings untouched;
        CHECK(!loadSettings(untouched, iniPath.string()));
        CHECK(untouched.defaults.pdf.dpi == 300);
    }

    // --- Converter registry ---
    {
        ConverterRegistry registry;
        CHECK(registry.findParser(Format::Docx) == nullptr);
        CHECK(registry.findRenderer(Format::Pdf) == nullptr);

        registry.addParser(std::make_unique<FakeParser>());
        registry.addRenderer(std::make_unique<FakeRenderer>());

        CHECK(registry.findParser(Format::Docx) != nullptr);
        CHECK(registry.findRenderer(Format::Pdf) != nullptr);
        CHECK(registry.findParser(Format::Pdf) == nullptr);
        CHECK(registry.canConvert(Format::Docx, Format::Pdf));
        CHECK(!registry.canConvert(Format::Svg, Format::Pdf));
        CHECK(registry.parserFormats().size() == 1);
        CHECK(registry.rendererFormats().size() == 1);

        // The stub parser actually fills the document.
        Document stubDoc;
        ConversionContext ctx;
        ConvertResult result = registry.findParser(Format::Docx)->parse("in.docx", stubDoc, ctx);
        CHECK(result.ok);
        CHECK(stubDoc.title == "stub");

        // Null registrations are ignored.
        registry.addParser(nullptr);
        registry.addRenderer(nullptr);
        CHECK(registry.parserFormats().size() == 1);
        CHECK(registry.rendererFormats().size() == 1);
    }

    // --- ConversionContext cancellation ---
    {
        std::atomic<bool> flag{true};
        ConversionContext ctx;
        ctx.cancelRequested = &flag;
        CHECK(ctx.isCancelled());
        flag.store(false);
        CHECK(!ctx.isCancelled());

        ConversionContext noFlag;
        CHECK(!noFlag.isCancelled());
        noFlag.report(ConversionJob{}); // no sink: must be a safe no-op
        CHECK(true);
    }

    // --- Phase 1B: ConvertService + JobQueue ---
    {
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        const std::filesystem::path inputPath = tmpDir / "fc_input.txt";
        {
            std::ofstream in(inputPath, std::ios::binary);
            CHECK(in.good());
            in << "hello queue";
        }
        CHECK(std::filesystem::exists(inputPath));

        ConverterRegistry fcRegistry;
        fcRegistry.addParser(std::make_unique<FakeTextParser>());
        fcRegistry.addRenderer(std::make_unique<FakePdfRenderer>());

        // Direct convertFile: formats and output path are derived.
        ConversionJob directJob;
        CHECK(directJob.id.empty()); // new first field, default empty
        directJob.inputPath = inputPath.string();
        directJob.outputFormat = Format::Pdf;
        ConvertResult directResult = convertFile(fcRegistry, directJob, ConversionContext{});
        CHECK(directResult.ok);
        CHECK(directResult.error.empty());
        CHECK(directJob.status == JobStatus::Succeeded);
        CHECK(directJob.progress == 1.0);
        CHECK(directJob.errorMessage.empty());
        CHECK(directJob.inputFormat == Format::Text);
        CHECK(!directJob.outputPath.empty());
        {
            const std::filesystem::path derivedOut(directJob.outputPath);
            CHECK(derivedOut.filename().string() == "fc_input_converted.pdf");
            {
                // MSVC temp_directory_path() may carry a trailing separator.
                std::string parentStr = derivedOut.parent_path().string();
                std::string tmpStr = tmpDir.string();
                while (!parentStr.empty() &&
                       (parentStr.back() == '\\' || parentStr.back() == '/')) {
                    parentStr.pop_back();
                }
                while (!tmpStr.empty() &&
                       (tmpStr.back() == '\\' || tmpStr.back() == '/')) {
                    tmpStr.pop_back();
                }
                CHECK(parentStr == tmpStr);
            }
            CHECK(std::filesystem::exists(derivedOut));
            CHECK(readWholeFile(derivedOut).find("hello queue") != std::string::npos);
        }

        // Missing parser: empty registry, explicit Svg -> Pdf.
        {
            ConverterRegistry emptyRegistry;
            ConversionJob missingJob;
            missingJob.inputPath = inputPath.string();
            missingJob.inputFormat = Format::Svg;
            missingJob.outputFormat = Format::Pdf;
            ConvertResult missingResult =
                convertFile(emptyRegistry, missingJob, ConversionContext{});
            CHECK(!missingResult.ok);
            CHECK(missingJob.status == JobStatus::Failed);
            CHECK(missingJob.errorMessage.find("No parser") != std::string::npos);
            CHECK(missingResult.error.find("No parser") != std::string::npos);
        }

        // Pre-cancelled context: no work, Cancelled status.
        {
            std::atomic<bool> cancelledFlag{true};
            ConversionContext cancelledCtx;
            cancelledCtx.cancelRequested = &cancelledFlag;
            ConversionJob cancelledJob;
            cancelledJob.inputPath = inputPath.string();
            cancelledJob.inputFormat = Format::Text;
            cancelledJob.outputFormat = Format::Pdf;
            cancelledJob.outputPath = (tmpDir / "fc_cancelled.pdf").string();
            ConvertResult cancelledResult =
                convertFile(fcRegistry, cancelledJob, cancelledCtx);
            CHECK(!cancelledResult.ok);
            CHECK(cancelledResult.error == "Cancelled");
            CHECK(cancelledJob.status == JobStatus::Cancelled);
            CHECK(cancelledJob.errorMessage == "Cancelled");
            CHECK(!std::filesystem::exists(tmpDir / "fc_cancelled.pdf"));
        }

        // JobQueue end-to-end (async, single worker thread).
        {
            const std::filesystem::path out1 = tmpDir / "fc_queue1.pdf";
            const std::filesystem::path out2 = tmpDir / "fc_queue2.pdf";
            std::error_code ec;
            std::filesystem::remove(out1, ec);
            std::filesystem::remove(out2, ec);

            std::atomic<int> updateCount{0};
            std::mutex lastStatusMutex;
            std::map<std::string, JobStatus> lastStatusById;

            JobQueue queue(
                [&fcRegistry](ConversionJob& job, const ConversionContext& ctx) {
                    return convertFile(fcRegistry, job, ctx);
                },
                [&updateCount, &lastStatusMutex, &lastStatusById](const ConversionJob& job) {
                    ++updateCount;
                    std::lock_guard lock(lastStatusMutex);
                    lastStatusById[job.id] = job.status;
                });

            queue.start();
            queue.start(); // idempotent
            CHECK(!queue.busy());

            ConversionJob job1;
            job1.inputPath = inputPath.string();
            job1.outputFormat = Format::Pdf;
            job1.outputPath = out1.string();
            ConversionJob job2;
            job2.inputPath = inputPath.string();
            job2.outputFormat = Format::Pdf;
            job2.outputPath = out2.string();

            const std::string id1 = queue.enqueue(job1);
            const std::string id2 = queue.enqueue(job2);
            CHECK(!id1.empty());
            CHECK(!id2.empty());
            CHECK(id1 != id2);

            // Poll up to ~5 s for both jobs to succeed.
            std::vector<ConversionJob> snap;
            for (int i = 0; i < 100; ++i) {
                snap = queue.snapshot();
                if (snap.size() == 2 &&
                    snap[0].status == JobStatus::Succeeded &&
                    snap[1].status == JobStatus::Succeeded) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            snap = queue.snapshot();
            CHECK(snap.size() == 2);
            if (snap.size() == 2) {
                CHECK(snap[0].id == id1);
                CHECK(snap[1].id == id2);
                CHECK(snap[0].status == JobStatus::Succeeded);
                CHECK(snap[1].status == JobStatus::Succeeded);
                CHECK(snap[0].progress == 1.0);
                CHECK(snap[1].progress == 1.0);
            }
            CHECK(std::filesystem::exists(out1));
            CHECK(std::filesystem::exists(out2));
            CHECK(readWholeFile(out1).find("hello queue") != std::string::npos);
            CHECK(readWholeFile(out2).find("hello queue") != std::string::npos);

            // busy() clears once the worker finishes the last job.
            for (int i = 0; i < 100 && queue.busy(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            CHECK(!queue.busy());
            CHECK(updateCount.load() > 0);
            {
                std::lock_guard lock(lastStatusMutex);
                CHECK(lastStatusById[id1] == JobStatus::Succeeded);
                CHECK(lastStatusById[id2] == JobStatus::Succeeded);
            }

            queue.cancelAll();
            queue.shutdown();
            queue.shutdown(); // idempotent
            CHECK(!queue.busy());

            // Enqueue after shutdown is dropped (empty id, not queued).
            ConversionJob lateJob;
            lateJob.inputPath = inputPath.string();
            lateJob.outputFormat = Format::Pdf;
            lateJob.outputPath = (tmpDir / "fc_late.pdf").string();
            CHECK(queue.enqueue(lateJob).empty());
            CHECK(queue.snapshot().size() == 2);
            CHECK(!std::filesystem::exists(tmpDir / "fc_late.pdf"));

            std::filesystem::remove(out1, ec);
            std::filesystem::remove(out2, ec);
        }

        // Cleanup temp artifacts.
        {
            std::error_code ec;
            std::filesystem::remove(directJob.outputPath, ec);
            std::filesystem::remove(inputPath, ec);
            CHECK(!std::filesystem::exists(inputPath));
        }
    }

    // --- Phase 2A: TextParser + MarkdownParser ---
    {
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        std::vector<std::filesystem::path> cleanup;
        const auto writeText = [&cleanup](const std::filesystem::path& path,
                                          const std::string& bytes) {
            cleanup.push_back(path);
            std::ofstream out(path, std::ios::binary);
            out << bytes;
            return out.good();
        };
        const auto paragraphsOf = [](const Document& document) {
            std::vector<Paragraph> paragraphs;
            if (document.sections.size() == 1) {
                for (const Block& block : document.sections[0].blocks) {
                    if (const Paragraph* p = std::get_if<Paragraph>(&block)) {
                        paragraphs.push_back(*p);
                    }
                }
            }
            return paragraphs;
        };

        TextParser textParser;
        CHECK(textParser.format() == Format::Text);
        const ConversionContext ctx;

        // (a) UTF-8 plain text: blank line splits paragraphs.
        const std::filesystem::path pathA = tmpDir / "fc2a_text_a.txt";
        CHECK(writeText(pathA, "Hello\n\nWorld\n"));
        Document docA;
        const ConvertResult resultA = textParser.parse(pathA.string(), docA, ctx);
        CHECK(resultA.ok);
        CHECK(docA.sections.size() == 1);
        CHECK(docA.plainText().find("Hello") != std::string::npos);
        CHECK(docA.plainText().find("World") != std::string::npos);
        CHECK(docA.title == "fc2a_text_a");
        const std::vector<Paragraph> parasA = paragraphsOf(docA);
        CHECK(parasA.size() == 2);
        if (parasA.size() == 2) {
            CHECK(parasA[0].plainText() == "Hello");
            CHECK(parasA[1].plainText() == "World");
        }

        // (b) CRLF / lone CR normalisation.
        const std::filesystem::path pathB = tmpDir / "fc2a_text_b.txt";
        CHECK(writeText(pathB, "a\r\nb\r\n\r\nc\r"));
        Document docB;
        const ConvertResult resultB = textParser.parse(pathB.string(), docB, ctx);
        CHECK(resultB.ok);
        const std::vector<Paragraph> parasB = paragraphsOf(docB);
        CHECK(parasB.size() == 2);
        if (parasB.size() == 2) {
            CHECK(parasB[0].plainText() == "a\nb");
            CHECK(parasB[1].plainText() == "c");
        }

        // (c) UTF-16LE BOM encoding of "café λ" (U+00E9, U+03BB).
        const std::filesystem::path pathC = tmpDir / "fc2a_text_c.txt";
        cleanup.push_back(pathC);
        {
            const std::vector<unsigned char> bytes = {
                0xFF, 0xFE,             // BOM
                'c', 0x00, 'a', 0x00, 'f', 0x00,
                0xE9, 0x00,             // é
                ' ', 0x00,
                0xBB, 0x03,             // λ
            };
            std::ofstream out(pathC, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
            CHECK(out.good());
        }
        Document docC;
        const ConvertResult resultC = textParser.parse(pathC.string(), docC, ctx);
        CHECK(resultC.ok);
        const std::string expectedCafe = std::string("caf\xC3\xA9 \xCE\xBB");
        CHECK(docC.plainText().find(expectedCafe) != std::string::npos);
        const std::vector<Paragraph> parasC = paragraphsOf(docC);
        CHECK(parasC.size() == 1);
        if (parasC.size() == 1) {
            CHECK(parasC[0].plainText() == expectedCafe);
        }

        // (d) Empty file: ok, one default section, no blocks.
        const std::filesystem::path pathD = tmpDir / "fc2a_text_empty.txt";
        CHECK(writeText(pathD, ""));
        Document docD;
        const ConvertResult resultD = textParser.parse(pathD.string(), docD, ctx);
        CHECK(resultD.ok);
        CHECK(docD.sections.size() == 1);
        if (docD.sections.size() == 1) {
            CHECK(docD.sections[0].blocks.empty());
        }
        CHECK(docD.plainText().empty());

        // (e) Missing file.
        const std::filesystem::path pathE = tmpDir / "fc2a_missing_zzz.txt";
        cleanup.push_back(pathE);
        {
            std::error_code ec;
            std::filesystem::remove(pathE, ec);
        }
        Document docE;
        const ConvertResult resultE = textParser.parse(pathE.string(), docE, ctx);
        CHECK(!resultE.ok);
        CHECK(resultE.error.find("Cannot open input file") != std::string::npos);

        // Cancelled context is honoured before any file access.
        {
            std::atomic<bool> cancelledFlag{true};
            ConversionContext cancelledCtx;
            cancelledCtx.cancelRequested = &cancelledFlag;
            Document docCancelled;
            const ConvertResult resultCancelled =
                textParser.parse(pathA.string(), docCancelled, cancelledCtx);
            CHECK(!resultCancelled.ok);
            CHECK(resultCancelled.error == "Cancelled");
        }

        // Markdown sample exercising every supported block/inline kind.
        MarkdownParser markdownParser;
        CHECK(markdownParser.format() == Format::Markdown);
        const std::filesystem::path mdPath = tmpDir / "fc2a_sample.md";
        CHECK(writeText(mdPath,
                        "# Title\n\n"
                        "Para with **bold** and *it* and `code` and "
                        "[link](http://x).\n\n"
                        "- one\n- two\n\n"
                        "1. first\n2. second\n\n"
                        "> quoted\n\n"
                        "```cpp\nint x;\n```\n\n"
                        "| A | B |\n|---|---|\n| 1 | 2 |\n"));
        Document docMd;
        const ConvertResult resultMd =
            markdownParser.parse(mdPath.string(), docMd, ctx);
        CHECK(resultMd.ok);
        CHECK(docMd.title == "Title");

        bool foundHeading = false;
        bool foundBold = false;
        bool foundItalic = false;
        bool foundCode = false;
        bool foundBullet = false;
        bool foundNumbered = false;
        bool foundQuote = false;
        bool foundFence = false;
        const Table* tablePtr = nullptr;
        if (docMd.sections.size() == 1) {
            for (const Block& block : docMd.sections[0].blocks) {
                if (const Paragraph* p = std::get_if<Paragraph>(&block)) {
                    if (p->headingLevel == 1 && p->plainText() == "Title") {
                        foundHeading = true;
                    }
                    if (p->listKind == ListKind::Bullet) {
                        foundBullet = true;
                    }
                    if (p->listKind == ListKind::Numbered) {
                        foundNumbered = true;
                    }
                    if (p->plainText() == "quoted" && !p->runs.empty()) {
                        bool allItalic = true;
                        for (const TextRun& run : p->runs) {
                            allItalic = allItalic && run.style.italic;
                        }
                        foundQuote = allItalic;
                    }
                    for (const TextRun& run : p->runs) {
                        if (run.style.bold &&
                            run.text.find("bold") != std::string::npos) {
                            foundBold = true;
                        }
                        if (run.style.italic && run.text == "it") {
                            foundItalic = true;
                        }
                        if (run.style.fontFamily == "Consolas" &&
                            run.text == "code") {
                            foundCode = true;
                        }
                        if (run.style.fontFamily == "Consolas" &&
                            run.text.find("int x;") != std::string::npos) {
                            foundFence = true;
                        }
                    }
                } else if (const Table* t = std::get_if<Table>(&block)) {
                    tablePtr = t;
                }
            }
        }
        CHECK(foundHeading);
        CHECK(foundBold);
        CHECK(foundItalic);
        CHECK(foundCode);
        CHECK(foundBullet);
        CHECK(foundNumbered);
        CHECK(foundQuote);
        CHECK(foundFence);
        CHECK(tablePtr != nullptr);
        if (tablePtr != nullptr) {
            CHECK(tablePtr->hasHeaderRow);
            CHECK(tablePtr->rows.size() == 2);
            if (tablePtr->rows.size() == 2) {
                CHECK(tablePtr->rows[0].size() == 2);
                CHECK(tablePtr->rows[1].size() == 2);
                if (tablePtr->rows[0].size() == 2 &&
                    tablePtr->rows[1].size() == 2) {
                    CHECK(tablePtr->rows[1][0].plainText() == "1");
                    CHECK(tablePtr->rows[0][1].plainText() == "B");
                }
            }
        }

        // Missing image file: parse still succeeds.
        const std::filesystem::path mdMissingPath =
            tmpDir / "fc2a_img_missing.md";
        CHECK(writeText(mdMissingPath, "![alt](missing.png)\n"));
        Document docMissingImg;
        const ConvertResult resultMissingImg =
            markdownParser.parse(mdMissingPath.string(), docMissingImg, ctx);
        CHECK(resultMissingImg.ok);

        // Existing local image: an ImageBlock with alt text is emitted.
        const std::filesystem::path pngPath = tmpDir / "fc2a_img.png";
        cleanup.push_back(pngPath);
        {
            const std::vector<unsigned char> pngBytes = {0x89, 'P', 'N', 'G'};
            std::ofstream out(pngPath, std::ios::binary);
            out.write(reinterpret_cast<const char*>(pngBytes.data()),
                      static_cast<std::streamsize>(pngBytes.size()));
            CHECK(out.good());
        }
        const std::filesystem::path mdImagePath = tmpDir / "fc2a_img.md";
        CHECK(writeText(mdImagePath, "![alt](fc2a_img.png)\n"));
        Document docImg;
        const ConvertResult resultImg =
            markdownParser.parse(mdImagePath.string(), docImg, ctx);
        CHECK(resultImg.ok);
        bool foundImage = false;
        std::string foundAlt;
        std::string foundMime;
        std::size_t foundBytes = 0;
        if (docImg.sections.size() == 1) {
            for (const Block& block : docImg.sections[0].blocks) {
                if (const ImageBlock* image =
                        std::get_if<ImageBlock>(&block)) {
                    foundImage = true;
                    foundAlt = image->altText;
                    foundMime = image->mimeType;
                    foundBytes = image->bytes.size();
                }
            }
        }
        CHECK(foundImage);
        if (foundImage) {
            CHECK(foundAlt == "alt");
            CHECK(foundMime == "image/png");
            CHECK(foundBytes == 4);
        }

        // Cleanup temp files.
        {
            std::error_code ec;
            for (const std::filesystem::path& path : cleanup) {
                std::filesystem::remove(path, ec);
            }
        }
    }

#ifdef FC_HAVE_IMAGE_PARSER
    // --- Phase 2C1: ImageParser (raster -> ImageBlocks) ---
    {
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        std::vector<std::filesystem::path> cleanup;
        const ConversionContext ctx;

        const auto makeSolidPix = [](int w, int h, unsigned r, unsigned g, unsigned b) {
            Pix* pix = pixCreate(w, h, 32);
            if (pix == nullptr) {
                return pix;
            }
            const std::uint32_t val = (static_cast<std::uint32_t>(r) << 24) |
                                      (static_cast<std::uint32_t>(g) << 16) |
                                      (static_cast<std::uint32_t>(b) << 8) | 255u;
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    pixSetPixel(pix, x, y, val);
                }
            }
            return pix;
        };
        // kind: 0 = PNG, 1 = JPEG, 2 = GIF (pixWriteMemGif exists in
        // leptonica/allheaders.h, verified in this phase).
        const auto writePixFile = [&cleanup](const std::filesystem::path& path,
                                             Pix* pix, int kind) {
            cleanup.push_back(path);
            if (pix == nullptr) {
                return false;
            }
            l_uint8* data = nullptr;
            std::size_t sz = 0;
            l_ok rc = -1;
            if (kind == 0) {
                rc = pixWriteMemPng(&data, &sz, pix, 0.0f);
            } else if (kind == 1) {
                rc = pixWriteMemJpeg(&data, &sz, pix, 90, 0);
            } else {
                rc = pixWriteMemGif(&data, &sz, pix);
            }
            if (rc != 0 || data == nullptr || sz == 0) {
                if (data != nullptr) {
                    std::free(data);
                }
                return false;
            }
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(data),
                      static_cast<std::streamsize>(sz));
            std::free(data);
            return out.good();
        };
        const auto imageBlocksOf = [](const Document& document) {
            std::vector<ImageBlock> blocks;
            if (document.sections.size() == 1) {
                for (const Block& block : document.sections[0].blocks) {
                    if (const ImageBlock* image = std::get_if<ImageBlock>(&block)) {
                        blocks.push_back(*image);
                    }
                }
            }
            return blocks;
        };
        // Decodes block PNG bytes back to {ok,r,g,b} at (x,y).
        const auto decodePngPixel = [](const std::vector<std::uint8_t>& png, int x, int y) {
            std::array<int, 4> result{-1, -1, -1, -1};
            if (png.empty()) {
                return result;
            }
            Pix* raw = pixReadMemPng(png.data(), png.size());
            if (raw == nullptr) {
                raw = pixReadMem(png.data(), png.size());
            }
            if (raw == nullptr) {
                return result;
            }
            Pix* pix = pixConvertTo32(raw);
            pixDestroy(&raw);
            if (pix == nullptr) {
                return result;
            }
            l_uint32 val = 0;
            if (pixGetPixel(pix, x, y, &val) != 0) {
                pixDestroy(&pix);
                return result;
            }
            pixDestroy(&pix);
            result[0] = 1;
            result[1] = static_cast<int>((val >> 24) & 0xff);
            result[2] = static_cast<int>((val >> 16) & 0xff);
            result[3] = static_cast<int>((val >> 8) & 0xff);
            return result;
        };

        // PNG: 16x8 solid red-ish.
        ImageParser pngParser(Format::Png);
        CHECK(pngParser.format() == Format::Png);
        const std::filesystem::path pngPath = tmpDir / "fc2c_red.png";
        {
            Pix* pix = makeSolidPix(16, 8, 200, 30, 30);
            CHECK(pix != nullptr);
            CHECK(writePixFile(pngPath, pix, 0));
            if (pix != nullptr) {
                pixDestroy(&pix);
            }
        }
        Document docPng;
        const ConvertResult resultPng = pngParser.parse(pngPath.string(), docPng, ctx);
        CHECK(resultPng.ok);
        CHECK(docPng.title == "fc2c_red");
        CHECK(docPng.sections.size() == 1);
        const std::vector<ImageBlock> blocksPng = imageBlocksOf(docPng);
        CHECK(blocksPng.size() == 1);
        if (blocksPng.size() == 1) {
            CHECK(blocksPng[0].mimeType == "image/png");
            CHECK(blocksPng[0].bytes.size() > 50);
            CHECK(std::fabs(blocksPng[0].widthPt - (16 * 72.0 / 96.0)) < 1e-9);
            CHECK(std::fabs(blocksPng[0].heightPt - (8 * 72.0 / 96.0)) < 1e-9);
            CHECK(blocksPng[0].sourcePath == pngPath.string());
            CHECK(blocksPng[0].altText == "fc2c_red.png");
        }

        // JPEG: 12x6 solid green-ish (re-encoded to PNG by the parser).
        ImageParser jpegParser(Format::Jpeg);
        CHECK(jpegParser.format() == Format::Jpeg);
        const std::filesystem::path jpegPath = tmpDir / "fc2c_green.jpg";
        {
            Pix* pix = makeSolidPix(12, 6, 30, 200, 30);
            CHECK(pix != nullptr);
            CHECK(writePixFile(jpegPath, pix, 1));
            if (pix != nullptr) {
                pixDestroy(&pix);
            }
        }
        Document docJpeg;
        const ConvertResult resultJpeg = jpegParser.parse(jpegPath.string(), docJpeg, ctx);
        CHECK(resultJpeg.ok);
        const std::vector<ImageBlock> blocksJpeg = imageBlocksOf(docJpeg);
        CHECK(blocksJpeg.size() == 1);
        if (blocksJpeg.size() == 1) {
            CHECK(blocksJpeg[0].mimeType == "image/png");
            CHECK(blocksJpeg[0].bytes.size() > 50);
            CHECK(std::fabs(blocksJpeg[0].widthPt - (12 * 72.0 / 96.0)) < 1e-9);
            CHECK(std::fabs(blocksJpeg[0].heightPt - (6 * 72.0 / 96.0)) < 1e-9);
        }

        // GIF: 8x4 solid blue-ish.
        ImageParser gifParser(Format::Gif);
        CHECK(gifParser.format() == Format::Gif);
        const std::filesystem::path gifPath = tmpDir / "fc2c_blue.gif";
        {
            // pixWriteMemGif needs a colormapped 8bpp pix (a plain
            // 32bpp pix fails with "failed to create GIF color map",
            // and pixConvertTo8Colormap on a colormap-less pix does
            // not create one), so build an 8bpp pix with a one-color
            // colormap by hand. pixSetColormap takes ownership of
            // the cmap (pixDestroy destroys it).
            Pix* pix = pixCreate(8, 4, 8);
            CHECK(pix != nullptr);
            if (pix != nullptr) {
                PIXCMAP* cmap = pixcmapCreate(8);
                CHECK(cmap != nullptr);
                l_int32 colorIndex = -1;
                if (cmap != nullptr) {
                    CHECK(pixcmapAddNewColor(cmap, 30, 30, 200, &colorIndex) == 0);
                    CHECK(colorIndex == 0);
                    // A second (unused) color: leptonica's GIF writer
                    // rounds the color count up to a power of two and
                    // MakeMapObject rejects a 1-color map.
                    CHECK(pixcmapAddNewColor(cmap, 255, 255, 255, &colorIndex) == 0);
                    CHECK(pixSetColormap(pix, cmap) == 0);
                }
                for (int y = 0; y < 4; ++y) {
                    for (int x = 0; x < 8; ++x) {
                        pixSetPixel(pix, x, y, 0); // colormap index 0
                    }
                }
            }
            CHECK(writePixFile(gifPath, pix, 2));
            if (pix != nullptr) {
                pixDestroy(&pix);
            }
        }
        Document docGif;
        const ConvertResult resultGif = gifParser.parse(gifPath.string(), docGif, ctx);
        CHECK(resultGif.ok);
        const std::vector<ImageBlock> blocksGif = imageBlocksOf(docGif);
        CHECK(blocksGif.size() == 1);
        if (blocksGif.size() == 1) {
            CHECK(blocksGif[0].mimeType == "image/png");
            CHECK(blocksGif[0].bytes.size() > 50);
        }

        // TIFF, 2 pages written with libtiff: page 1 is 4x2 with a red
        // top row and a green bottom row (rows supplied top-first via
        // TIFFWriteScanline, row 0 = image top); page 2 is all blue.
        const auto writeTiffPage = [](TIFF* tif, std::uint32_t w, std::uint32_t h,
                                      const std::vector<std::uint8_t>& rgbTopFirst) {
            TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, w);
            TIFFSetField(tif, TIFFTAG_IMAGELENGTH, h);
            TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
            TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            const std::size_t rowBytes = static_cast<std::size_t>(w) * 3;
            for (std::uint32_t y = 0; y < h; ++y) {
                if (TIFFWriteScanline(
                        tif, const_cast<std::uint8_t*>(rgbTopFirst.data() + y * rowBytes),
                        y, 0) != 1) {
                    return false;
                }
            }
            return true;
        };
        ImageParser tiffParser(Format::Tiff);
        CHECK(tiffParser.format() == Format::Tiff);
        const std::filesystem::path tiffPath = tmpDir / "fc2c_two.tiff";
        cleanup.push_back(tiffPath);
        {
            std::vector<std::uint8_t> page1;
            for (int x = 0; x < 4; ++x) {
                page1.insert(page1.end(), {220, 20, 20}); // top row: red
            }
            for (int x = 0; x < 4; ++x) {
                page1.insert(page1.end(), {20, 200, 20}); // bottom row: green
            }
            std::vector<std::uint8_t> page2;
            for (int i = 0; i < 4 * 2; ++i) {
                page2.insert(page2.end(), {20, 20, 220}); // all blue
            }
            TIFF* tif = TIFFOpen(tiffPath.string().c_str(), "w");
            CHECK(tif != nullptr);
            if (tif != nullptr) {
                CHECK(writeTiffPage(tif, 4, 2, page1));
                CHECK(TIFFWriteDirectory(tif) != -1);
                CHECK(writeTiffPage(tif, 4, 2, page2));
                TIFFClose(tif);
            }
        }
        CHECK(std::filesystem::exists(tiffPath));
        Document docTiff;
        const ConvertResult resultTiff = tiffParser.parse(tiffPath.string(), docTiff, ctx);
        CHECK(resultTiff.ok);
        CHECK(docTiff.title == "fc2c_two");
        const std::vector<ImageBlock> blocksTiff = imageBlocksOf(docTiff);
        CHECK(blocksTiff.size() == 2);
        if (blocksTiff.size() == 2) {
            CHECK(blocksTiff[0].mimeType == "image/png");
            CHECK(std::fabs(blocksTiff[0].widthPt - (4 * 72.0 / 96.0)) < 1e-9);
            CHECK(std::fabs(blocksTiff[0].heightPt - (2 * 72.0 / 96.0)) < 1e-9);
            // Row-order check: stored top row must stay on top.
            const std::array<int, 4> top = decodePngPixel(blocksTiff[0].bytes, 0, 0);
            CHECK(top[0] == 1);
            CHECK(top[1] > 150); // red
            CHECK(top[2] < 80);
            const std::array<int, 4> bottom = decodePngPixel(blocksTiff[0].bytes, 0, 1);
            CHECK(bottom[0] == 1);
            CHECK(bottom[2] > 150); // green
            CHECK(bottom[1] < 80);
            const std::array<int, 4> page2px = decodePngPixel(blocksTiff[1].bytes, 0, 0);
            CHECK(page2px[0] == 1);
            CHECK(page2px[3] > 150); // blue
            CHECK(page2px[1] < 80);
        }

        // Corrupt input: not an image at all.
        const std::filesystem::path corruptPath = tmpDir / "fc2c_bad.png";
        cleanup.push_back(corruptPath);
        {
            std::ofstream out(corruptPath, std::ios::binary);
            out << "not an image";
            CHECK(out.good());
        }
        Document docCorrupt;
        const ConvertResult resultCorrupt = pngParser.parse(corruptPath.string(), docCorrupt, ctx);
        CHECK(!resultCorrupt.ok);
        CHECK(!resultCorrupt.error.empty());

        // Missing file.
        const std::filesystem::path missingPath = tmpDir / "fc2c_missing_zzz.png";
        cleanup.push_back(missingPath);
        {
            std::error_code ec;
            std::filesystem::remove(missingPath, ec);
        }
        Document docMissing;
        const ConvertResult resultMissing = pngParser.parse(missingPath.string(), docMissing, ctx);
        CHECK(!resultMissing.ok);
        CHECK(resultMissing.error.find("Cannot open input file") != std::string::npos);

        // Pre-cancelled context is honoured before any file access.
        {
            std::atomic<bool> cancelledFlag{true};
            ConversionContext cancelledCtx;
            cancelledCtx.cancelRequested = &cancelledFlag;
            Document docCancelled;
            const ConvertResult resultCancelled =
                pngParser.parse(pngPath.string(), docCancelled, cancelledCtx);
            CHECK(!resultCancelled.ok);
            CHECK(resultCancelled.error == "Cancelled");
        }

        // Cleanup temp files.
        {
            std::error_code ec;
            for (const std::filesystem::path& path : cleanup) {
                std::filesystem::remove(path, ec);
            }
        }
    }
#endif

#ifdef FC_HAVE_DOCX_PARSER
    // --- Phase 2D: DocxParser (OOXML .docx -> Document) ---
    // Fixture: tests/fixtures/sample.docx, generated by
    // tests/fixtures/make_fixtures.ps1 (regenerate with:
    //   powershell -ExecutionPolicy Bypass -File tests\fixtures\make_fixtures.ps1
    // ).
    {
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        const ConversionContext ctx;

        std::filesystem::path fixturePath;
        if (std::filesystem::exists(std::filesystem::path("tests/fixtures/sample.docx"))) {
            fixturePath = std::filesystem::path("tests/fixtures/sample.docx");
        } else {
            char exeBuf[MAX_PATH]{};
            const DWORD exeLen = GetModuleFileNameA(nullptr, exeBuf, MAX_PATH);
            if (exeLen > 0 && exeLen < MAX_PATH) {
                const std::filesystem::path candidate =
                    (std::filesystem::path(exeBuf).parent_path() / ".." / ".." /
                     "tests" / "fixtures" / "sample.docx")
                        .lexically_normal();
                if (std::filesystem::exists(candidate)) {
                    fixturePath = candidate;
                }
            }
        }
        CHECK(!fixturePath.empty());
        CHECK(std::filesystem::exists(fixturePath));

        DocxParser docxParser;
        CHECK(docxParser.format() == Format::Docx);

        // Pre-cancelled context is honoured before any file access.
        {
            std::atomic<bool> cancelledFlag{true};
            ConversionContext cancelledCtx;
            cancelledCtx.cancelRequested = &cancelledFlag;
            Document docCancelled;
            const ConvertResult resultCancelled =
                docxParser.parse(fixturePath.string(), docCancelled, cancelledCtx);
            CHECK(!resultCancelled.ok);
            CHECK(resultCancelled.error == "Cancelled");
        }

        if (std::filesystem::exists(fixturePath)) {
            Document docxDoc;
            const ConvertResult resultDocx =
                docxParser.parse(fixturePath.string(), docxDoc, ctx);
            if (!resultDocx.ok) {
                std::cerr << "docx parse failed: " << resultDocx.error << '\n';
            }
            CHECK(resultDocx.ok);
            CHECK(docxDoc.title == "Fixture Title");
            CHECK(docxDoc.author == "Fixture Author");
            CHECK(docxDoc.sections.size() >= 1);
            if (!docxDoc.sections.empty()) {
                const PageSetup& page = docxDoc.sections[0].page;
                CHECK(std::fabs(page.widthPt - 595.0) <= 3.0);
                CHECK(std::fabs(page.heightPt - 842.0) <= 3.0);
                CHECK(std::fabs(page.marginTopPt - 72.0) <= 2.0);
                CHECK(std::fabs(page.marginLeftPt - 90.0) <= 2.0);
            }

            struct ParaRef {
                const Paragraph* para;
                std::size_t sectionIdx;
            };
            std::vector<ParaRef> paras;
            std::vector<const Table*> tables;
            std::vector<const ImageBlock*> images;
            for (std::size_t s = 0; s < docxDoc.sections.size(); ++s) {
                for (const Block& block : docxDoc.sections[s].blocks) {
                    if (const Paragraph* p = std::get_if<Paragraph>(&block)) {
                        paras.push_back(ParaRef{p, s});
                    } else if (const Table* t = std::get_if<Table>(&block)) {
                        tables.push_back(t);
                    } else if (const ImageBlock* img = std::get_if<ImageBlock>(&block)) {
                        images.push_back(img);
                    }
                }
            }
            const auto findParaContaining =
                [&paras](const std::string& needle) -> const Paragraph* {
                for (const ParaRef& ref : paras) {
                    if (ref.para->plainText().find(needle) != std::string::npos) {
                        return ref.para;
                    }
                }
                return nullptr;
            };

            // Heading1 paragraph with a bold run.
            const Paragraph* h1Para = nullptr;
            for (const ParaRef& ref : paras) {
                if (ref.para->headingLevel == 1 &&
                    ref.para->plainText().find("Quarterly Report") !=
                        std::string::npos) {
                    h1Para = ref.para;
                    break;
                }
            }
            CHECK(h1Para != nullptr);
            if (h1Para != nullptr) {
                bool h1HasBold = false;
                for (const TextRun& run : h1Para->runs) {
                    h1HasBold = h1HasBold || run.style.bold;
                }
                CHECK(h1HasBold);
            }

            // Mixed inline formatting in one paragraph.
            const Paragraph* flagsPara = findParaContaining("boldword");
            CHECK(flagsPara != nullptr);
            if (flagsPara != nullptr) {
                const auto findRun =
                    [flagsPara](const std::string& text) -> const TextRun* {
                    for (const TextRun& run : flagsPara->runs) {
                        if (run.text == text) {
                            return &run;
                        }
                    }
                    return nullptr;
                };
                const TextRun* rBold = findRun("boldword");
                CHECK(rBold != nullptr && rBold->style.bold);
                const TextRun* rItalic = findRun("italicword");
                CHECK(rItalic != nullptr && rItalic->style.italic);
                const TextRun* rBoth = findRun("bothstyle");
                CHECK(rBoth != nullptr && rBoth->style.bold && rBoth->style.italic);
                const TextRun* rUnder = findRun("underword");
                CHECK(rUnder != nullptr && rUnder->style.underline);
                const TextRun* rStrike = findRun("strikeout");
                CHECK(rStrike != nullptr && rStrike->style.strikethrough);
                const TextRun* rRed = findRun("redword");
                CHECK(rRed != nullptr && rRed->style.color.r == 255 &&
                      rRed->style.color.g == 0 && rRed->style.color.b == 0);
                const TextRun* rBig = findRun("big14");
                CHECK(rBig != nullptr &&
                      std::fabs(rBig->style.fontSizePt - 14.0) < 0.01 &&
                      rBig->style.fontFamily == "Calibri");
            }

            // Hyperlink run picks up the Hyperlink character style.
            const TextRun* linkRun = nullptr;
            for (const ParaRef& ref : paras) {
                for (const TextRun& run : ref.para->runs) {
                    if (run.text == "examplelink") {
                        linkRun = &run;
                    }
                }
            }
            CHECK(linkRun != nullptr);
            if (linkRun != nullptr) {
                CHECK(linkRun->style.color.b > linkRun->style.color.r ||
                      linkRun->style.underline);
            }

            int bulletCount = 0;
            int numberedCount = 0;
            for (const ParaRef& ref : paras) {
                if (ref.para->listKind == ListKind::Bullet) {
                    ++bulletCount;
                }
                if (ref.para->listKind == ListKind::Numbered) {
                    ++numberedCount;
                }
            }
            CHECK(bulletCount >= 2);
            CHECK(numberedCount >= 2);

            // Table: 3 rows, shaded header, gridSpan wide cell, widths.
            CHECK(!tables.empty());
            if (!tables.empty()) {
                const Table* table = tables[0];
                CHECK(table->rows.size() == 3);
                if (table->rows.size() == 3 && table->rows[0].size() == 2 &&
                    table->rows[1].size() == 2 && table->rows[2].size() == 1) {
                    const Color expectedFill{217, 226, 243, 255};
                    CHECK(table->rows[0][0].fill.has_value() &&
                          *table->rows[0][0].fill == expectedFill);
                    CHECK(table->rows[1][0].plainText() == "Alpha");
                    CHECK(table->rows[2][0].colspan == 2);
                    CHECK(table->rows[2][0].plainText() == "WideCell");
                }
                CHECK(table->columnWidthsPt.size() == 2);
                if (table->columnWidthsPt.size() == 2) {
                    CHECK(std::fabs(table->columnWidthsPt[0] - 150.0) < 1.0 &&
                          std::fabs(table->columnWidthsPt[1] - 150.0) < 1.0);
                }
            }

            // Inline image becomes a following ImageBlock (1in x 0.5in).
            CHECK(!images.empty());
            if (!images.empty()) {
                const ImageBlock* image = images[0];
                CHECK(std::fabs(image->widthPt - 72.0) <= 2.0);
                CHECK(std::fabs(image->heightPt - 36.0) <= 2.0);
                CHECK(image->mimeType == "image/png");
                CHECK(!image->bytes.empty());
            }

            // Page break splits the document into >= 2 sections.
            CHECK(docxDoc.sections.size() >= 2);
            bool afterInLaterSection = false;
            for (const ParaRef& ref : paras) {
                if (ref.sectionIdx >= 1 &&
                    ref.para->plainText().find("AfterBreak") != std::string::npos) {
                    afterInLaterSection = true;
                }
            }
            CHECK(afterInLaterSection);

            // Header/footer of section 0 come from the sectPr parts.
            const auto blocksText = [](const std::vector<Block>& blocks) {
                std::string out;
                for (const Block& block : blocks) {
                    if (const Paragraph* p = std::get_if<Paragraph>(&block)) {
                        out += p->plainText();
                        out += '\n';
                    }
                }
                return out;
            };
            if (!docxDoc.sections.empty()) {
                CHECK(blocksText(docxDoc.sections[0].header)
                          .find("Fixture Header") != std::string::npos);
                CHECK(blocksText(docxDoc.sections[0].footer)
                          .find("Fixture Footer") != std::string::npos);
            }
        }

        // Corrupt input: not a ZIP at all.
        const std::filesystem::path corruptPath = tmpDir / "fc2d_corrupt.docx";
        {
            std::ofstream out(corruptPath, std::ios::binary);
            out << "PK junk";
            CHECK(out.good());
        }
        Document docCorrupt;
        const ConvertResult resultCorrupt =
            docxParser.parse(corruptPath.string(), docCorrupt, ctx);
        CHECK(!resultCorrupt.ok);
        {
            std::error_code ec;
            std::filesystem::remove(corruptPath, ec);
        }
    }
#endif

#ifdef FC_HAVE_XLSX_PARSER
    // --- Phase 2E: XlsxParser (OOXML .xlsx -> Document) ---
    // Fixture: tests/fixtures/sample.xlsx, generated by
    // tests/fixtures/make_fixtures.ps1 (regenerate with:
    //   powershell -ExecutionPolicy Bypass -File tests\fixtures\make_fixtures.ps1
    // ).
    {
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        const ConversionContext ctx;

        std::filesystem::path fixturePath;
        if (std::filesystem::exists(std::filesystem::path("tests/fixtures/sample.xlsx"))) {
            fixturePath = std::filesystem::path("tests/fixtures/sample.xlsx");
        } else {
            char exeBuf[MAX_PATH]{};
            const DWORD exeLen = GetModuleFileNameA(nullptr, exeBuf, MAX_PATH);
            if (exeLen > 0 && exeLen < MAX_PATH) {
                const std::filesystem::path candidate =
                    (std::filesystem::path(exeBuf).parent_path() / ".." / ".." /
                     "tests" / "fixtures" / "sample.xlsx")
                        .lexically_normal();
                if (std::filesystem::exists(candidate)) {
                    fixturePath = candidate;
                }
            }
        }
        CHECK(!fixturePath.empty());
        CHECK(std::filesystem::exists(fixturePath));

        XlsxParser xlsxParser;
        CHECK(xlsxParser.format() == Format::Xlsx);

        // Pre-cancelled context is honoured before any file access.
        {
            std::atomic<bool> cancelledFlag{true};
            ConversionContext cancelledCtx;
            cancelledCtx.cancelRequested = &cancelledFlag;
            Document docCancelled;
            const ConvertResult resultCancelled =
                xlsxParser.parse(fixturePath.string(), docCancelled, cancelledCtx);
            CHECK(!resultCancelled.ok);
            CHECK(resultCancelled.error == "Cancelled");
        }

        // Direct ExcelNumberFormat checks (no fixture needed).
        {
            const std::map<int, std::string> emptyFormats;
            CHECK(formatExcelNumber(0.5, 10, emptyFormats, false) == "50.00%");
            CHECK(formatExcelNumber(1234.5, 3, emptyFormats, false) == "1,235");
            const std::map<int, std::string> customFormats{{164, "0.0\" kg\""}};
            CHECK(formatExcelNumber(12.345, 164, customFormats, false) == "12.3 kg");
            CHECK(formatExcelNumber(44927, 14, emptyFormats, false) == "01-01-23");
            CHECK(formatExcelNumber(0.1234, 1, emptyFormats, false) == "0");
            CHECK(formatExcelNumber(-1234.5, 37, emptyFormats, false) == "(1,235)");
            CHECK(formatExcelNumber(1234.5, 44, emptyFormats, false) == "$1,234.50");
            CHECK(formatExcelNumber(0.75, 19, emptyFormats, false) == "6:00:00 PM");
            CHECK(formatExcelNumber(2469, 0, emptyFormats, false) == "2469");
        }

        if (std::filesystem::exists(fixturePath)) {
            Document xlsxDoc;
            const ConvertResult resultXlsx =
                xlsxParser.parse(fixturePath.string(), xlsxDoc, ctx);
            if (!resultXlsx.ok) {
                std::cerr << "xlsx parse failed: " << resultXlsx.error << '\n';
            }
            CHECK(resultXlsx.ok);
            CHECK(xlsxDoc.title == "Workbook Fixture");
            CHECK(xlsxDoc.sections.size() == 2);
            if (!xlsxDoc.sections.empty()) {
                CHECK(std::fabs(xlsxDoc.sections[0].page.marginTopPt - 36.0) <= 1.5);
            }
            if (xlsxDoc.sections.size() == 2) {
                CHECK(xlsxDoc.sections[1].blocks.empty());
            }

            const Table* table = nullptr;
            if (!xlsxDoc.sections.empty()) {
                for (const Block& block : xlsxDoc.sections[0].blocks) {
                    if (const Table* t = std::get_if<Table>(&block)) {
                        table = t;
                        break;
                    }
                }
            }
            CHECK(table != nullptr);
            if (table != nullptr) {
                CHECK(table->rows.size() == 4);
                if (table->rows.size() == 4) {
                    CHECK(table->rows[0].size() == 4);
                    if (table->rows[0].size() == 4 && table->rows[1].size() == 4 &&
                        table->rows[2].size() == 4) {
                        const TableCell& a1 = table->rows[0][0];
                        CHECK(a1.plainText() == "Name");
                        bool a1Bold = false;
                        for (const Paragraph& para : a1.paragraphs) {
                            for (const TextRun& run : para.runs) {
                                a1Bold = a1Bold || run.style.bold;
                            }
                        }
                        CHECK(a1Bold);
                        const Color expectedHeaderFill{217, 226, 243, 255};
                        CHECK(a1.fill.has_value() && *a1.fill == expectedHeaderFill);
                        CHECK(table->rows[1][1].plainText() == "1234.50");
                        CHECK(table->rows[1][2].plainText() == "01-01-23");
                        const TableCell& d2 = table->rows[1][3];
                        CHECK(d2.plainText() == "RichText");
                        bool foundRich = false;
                        bool foundBoldRedText = false;
                        for (const Paragraph& para : d2.paragraphs) {
                            for (const TextRun& run : para.runs) {
                                if (run.text == "Rich") {
                                    foundRich = true;
                                }
                                if (run.text == "Text" && run.style.bold &&
                                    run.style.color.r == 255 &&
                                    run.style.color.g == 0 &&
                                    run.style.color.b == 0) {
                                    foundBoldRedText = true;
                                }
                            }
                        }
                        CHECK(foundRich);
                        CHECK(foundBoldRedText);
                        CHECK(table->rows[2][1].plainText() == "50.00%");
                        CHECK(table->rows[2][2].plainText() == "12.3 kg");
                        CHECK(table->rows[2][3].plainText() == "2469");
                    }
                    // B4 is covered by the A4:B4 merge, so row 4 holds
                    // three cells (the merged cell spans two columns).
                    CHECK(table->rows[3].size() == 3);
                    if (table->rows[3].size() == 3) {
                        const TableCell& a4 = table->rows[3][0];
                        CHECK(a4.colspan == 2);
                        CHECK(a4.plainText() == "WideMerged");
                        const Color expectedAccentFill{68, 114, 196, 255};
                        CHECK(a4.fill.has_value() && *a4.fill == expectedAccentFill);
                        CHECK(a4.alignment == Alignment::Center);
                        CHECK(table->rows[3][1].plainText() == "TRUE");
                        CHECK(table->rows[3][2].plainText() == "#DIV/0!");
                    }
                }
                CHECK(table->columnWidthsPt.size() == 4);
                if (table->columnWidthsPt.size() == 4) {
                    CHECK(std::fabs(table->columnWidthsPt[0] - 108.75) <= 2.0);
                    CHECK(std::fabs(table->columnWidthsPt[1] - 56.25) <= 2.0);
                    CHECK(std::fabs(table->columnWidthsPt[2] - 77.25) <= 2.0);
                }
            }
        }

        // Corrupt input: not a ZIP at all.
        const std::filesystem::path corruptPath = tmpDir / "fc2e_corrupt.xlsx";
        {
            std::ofstream out(corruptPath, std::ios::binary);
            out << "garbage not a zip";
            CHECK(out.good());
        }
        Document docCorrupt;
        const ConvertResult resultCorrupt =
            xlsxParser.parse(corruptPath.string(), docCorrupt, ctx);
        CHECK(!resultCorrupt.ok);
        {
            std::error_code ec;
            std::filesystem::remove(corruptPath, ec);
        }
    }
#endif

    // --- Phase 3B1: TextWriter/MarkdownWriter/CsvWriter + CsvParser ---
    {
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        std::vector<std::filesystem::path> cleanup;
        const ConversionContext ctx;

        const auto styledRun = [](const std::string& text,
                                  const std::string& fontFamily, bool bold,
                                  bool italic, bool strike) {
            TextRun run;
            run.text = text;
            run.style.fontFamily = fontFamily;
            run.style.bold = bold;
            run.style.italic = italic;
            run.style.strikethrough = strike;
            return run;
        };

        // Rich document: H1, mixed-style paragraph, bullets, numbered
        // items, a 3x3 table and an image.
        Document richDoc;
        Section richSection;
        {
            Paragraph heading;
            heading.headingLevel = 1;
            heading.runs.push_back(styledRun("Doc Title", "", false, false, false));
            richSection.blocks.push_back(std::move(heading));
        }
        {
            Paragraph para;
            para.runs.push_back(styledRun("Hello ", "", false, false, false));
            para.runs.push_back(styledRun("boldword", "", true, false, false));
            para.runs.push_back(styledRun("italicword", "", false, true, false));
            para.runs.push_back(styledRun("strikeout", "", false, false, true));
            para.runs.push_back(styledRun("codeword", "Consolas", false, false, false));
            richSection.blocks.push_back(std::move(para));
        }
        {
            Paragraph b1;
            b1.listKind = ListKind::Bullet;
            b1.runs.push_back(styledRun("BulletOne", "", false, false, false));
            richSection.blocks.push_back(std::move(b1));
            Paragraph b2;
            b2.listKind = ListKind::Bullet;
            b2.runs.push_back(styledRun("BulletTwo", "", false, false, false));
            richSection.blocks.push_back(std::move(b2));
            Paragraph n1;
            n1.listKind = ListKind::Numbered;
            n1.runs.push_back(styledRun("First", "", false, false, false));
            richSection.blocks.push_back(std::move(n1));
            Paragraph n2;
            n2.listKind = ListKind::Numbered;
            n2.runs.push_back(styledRun("Second", "", false, false, false));
            richSection.blocks.push_back(std::move(n2));
        }
        {
            Table table;
            table.hasHeaderRow = true;
            table.rows.push_back({makeCell("Name"), makeCell("Value"), makeCell("Note")});
            table.rows.push_back({makeCell("Alpha"), makeCell("42"), makeCell("a,b")});
            table.rows.push_back(
                {makeCell("say \"hi\""), makeCell("x"), makeCell("line1\nline2")});
            richSection.blocks.push_back(std::move(table));
        }
        {
            ImageBlock image;
            image.altText = "pic";
            image.sourcePath = "img/pic.png";
            image.mimeType = "image/png";
            richSection.blocks.push_back(std::move(image));
        }
        richDoc.sections.push_back(std::move(richSection));

        const ConversionOptions defaultOpts;

        // TextWriter, default UTF-8.
        TextWriter textWriter;
        CHECK(textWriter.format() == Format::Text);
        const std::filesystem::path txtPath = tmpDir / "fc3b1_rich.txt";
        cleanup.push_back(txtPath);
        const ConvertResult textResult =
            textWriter.render(richDoc, txtPath.string(), defaultOpts, ctx);
        CHECK(textResult.ok);
        const std::string textContent = readWholeFile(txtPath);
        CHECK(textContent.find("Doc Title") != std::string::npos);
        CHECK(textContent.find("boldword") != std::string::npos);
        CHECK(textContent.find("Alpha | 42") != std::string::npos);
        CHECK(textContent.find("pic") != std::string::npos);
        CHECK(textContent.size() >= 2 && textContent.back() == '\n' &&
              textContent[textContent.size() - 2] != '\n');

        // Unknown encoding is an error naming the encoding.
        {
            ConversionOptions badOpts = defaultOpts;
            badOpts.text.encoding = "Bogus-9";
            const std::filesystem::path badPath = tmpDir / "fc3b1_bad.txt";
            cleanup.push_back(badPath);
            const ConvertResult badResult =
                textWriter.render(richDoc, badPath.string(), badOpts, ctx);
            CHECK(!badResult.ok);
            CHECK(badResult.error.find("Unsupported text encoding: Bogus-9") !=
                  std::string::npos);
        }

        // TextWriter UTF-16LE: BOM + LE pattern + TextParser round-trip.
        {
            ConversionOptions opts16 = defaultOpts;
            opts16.text.encoding = "UTF-16LE";
            const std::filesystem::path path16 = tmpDir / "fc3b1_rich16.txt";
            cleanup.push_back(path16);
            const ConvertResult result16 =
                textWriter.render(richDoc, path16.string(), opts16, ctx);
            CHECK(result16.ok);
            const std::string bytes16 = readWholeFile(path16);
            CHECK(bytes16.size() >= 2 &&
                  static_cast<unsigned char>(bytes16[0]) == 0xFF &&
                  static_cast<unsigned char>(bytes16[1]) == 0xFE);
            bool foundD16 = false;
            for (std::size_t i = 0; i + 1 < bytes16.size(); ++i) {
                if (bytes16[i] == 'D' && bytes16[i + 1] == '\0') {
                    foundD16 = true;
                    break;
                }
            }
            CHECK(foundD16);

            TextParser textParser;
            Document doc16;
            const ConvertResult parse16 =
                textParser.parse(path16.string(), doc16, ctx);
            CHECK(parse16.ok);
            CHECK(doc16.plainText().find("Doc Title") != std::string::npos);
        }

        // TextWriter wrapWidth=10: paragraph lines (everything before
        // the table) fit in 10 code points; the long second word of
        // the Hello paragraph is hard-broken after "Hello".
        {
            ConversionOptions wrapOpts = defaultOpts;
            wrapOpts.text.wrapWidth = 10;
            const std::filesystem::path wrapPath = tmpDir / "fc3b1_wrap.txt";
            cleanup.push_back(wrapPath);
            const ConvertResult wrapResult =
                textWriter.render(richDoc, wrapPath.string(), wrapOpts, ctx);
            CHECK(wrapResult.ok);
            const std::string wrapContent = readWholeFile(wrapPath);
            CHECK(wrapContent.find("Hello\n") != std::string::npos);
            bool linesShort = true;
            std::size_t start = 0;
            while (start <= wrapContent.size()) {
                const std::size_t newline = wrapContent.find('\n', start);
                const std::string line =
                    newline == std::string::npos
                        ? wrapContent.substr(start)
                        : wrapContent.substr(start, newline - start);
                if (line.find(" | ") != std::string::npos) {
                    break; // table lines are not wrapped
                }
                if (line.size() > 10) { // all-ASCII region: bytes == code points
                    linesShort = false;
                }
                if (newline == std::string::npos) {
                    break;
                }
                start = newline + 1;
            }
            CHECK(linesShort);
        }

        // MarkdownWriter.
        MarkdownWriter markdownWriter;
        CHECK(markdownWriter.format() == Format::Markdown);
        const std::filesystem::path mdPath = tmpDir / "fc3b1_rich.md";
        cleanup.push_back(mdPath);
        const ConvertResult mdResult =
            markdownWriter.render(richDoc, mdPath.string(), defaultOpts, ctx);
        CHECK(mdResult.ok);
        const std::string mdContent = readWholeFile(mdPath);
        CHECK(mdContent.find("# Doc Title") != std::string::npos);
        CHECK(mdContent.find("**boldword**") != std::string::npos);
        CHECK(mdContent.find("*italicword*") != std::string::npos);
        CHECK(mdContent.find("~~strikeout~~") != std::string::npos);
        CHECK(mdContent.find("`codeword`") != std::string::npos);
        CHECK(mdContent.find("- BulletOne") != std::string::npos);
        CHECK(mdContent.find("1. First") != std::string::npos);
        CHECK(mdContent.find("2. Second") != std::string::npos);
        CHECK(mdContent.find("| Name | Value | Note |") != std::string::npos);
        CHECK(mdContent.find("| --- | --- | --- |") != std::string::npos);
        CHECK(mdContent.find("a,b") != std::string::npos);
        CHECK(mdContent.find("![pic](img/pic.png)") != std::string::npos);

        // CsvWriter: CRLF framing, then a CsvParser round-trip.
        CsvWriter csvWriter;
        CHECK(csvWriter.format() == Format::Csv);
        const std::filesystem::path csvPath = tmpDir / "fc3b1_rich.csv";
        cleanup.push_back(csvPath);
        const ConvertResult csvResult =
            csvWriter.render(richDoc, csvPath.string(), defaultOpts, ctx);
        CHECK(csvResult.ok);
        const std::string csvBytes = readWholeFile(csvPath);
        CHECK(csvBytes.find("\r\n") != std::string::npos);
        CHECK(csvBytes.size() >= 2 &&
              csvBytes.substr(csvBytes.size() - 2) == "\r\n");

        CsvParser csvParser;
        CHECK(csvParser.format() == Format::Csv);
        Document csvDoc;
        const ConvertResult csvParse = csvParser.parse(csvPath.string(), csvDoc, ctx);
        CHECK(csvParse.ok);
        const Table* csvTable = nullptr;
        if (!csvDoc.sections.empty()) {
            for (const Block& block : csvDoc.sections[0].blocks) {
                if (const Table* table = std::get_if<Table>(&block)) {
                    csvTable = table;
                    break;
                }
            }
        }
        CHECK(csvTable != nullptr);
        if (csvTable != nullptr) {
            CHECK(csvTable->hasHeaderRow);
            CHECK(csvTable->rows.size() == 3);
            if (csvTable->rows.size() == 3 && csvTable->rows[0].size() == 3 &&
                csvTable->rows[1].size() == 3 && csvTable->rows[2].size() == 3) {
                CHECK(csvTable->rows[0][0].plainText() == "Name");
                CHECK(csvTable->rows[1][2].plainText() == "a,b");
                CHECK(csvTable->rows[2][0].plainText() == "say \"hi\"");
                CHECK(csvTable->rows[2][2].plainText() == "line1\nline2");
            }
        }

        // CsvParser direct: quoted multiline field, CRLF + LF endings.
        const std::filesystem::path directPath = tmpDir / "fc3b1_direct.csv";
        cleanup.push_back(directPath);
        {
            std::ofstream out(directPath, std::ios::binary);
            out << "\"a\nb\",c\r\n1,2";
            CHECK(out.good());
        }
        Document directDoc;
        const ConvertResult directResult =
            csvParser.parse(directPath.string(), directDoc, ctx);
        CHECK(directResult.ok);
        const Table* directTable = nullptr;
        if (!directDoc.sections.empty()) {
            for (const Block& block : directDoc.sections[0].blocks) {
                if (const Table* table = std::get_if<Table>(&block)) {
                    directTable = table;
                    break;
                }
            }
        }
        CHECK(directTable != nullptr);
        if (directTable != nullptr) {
            CHECK(directTable->rows.size() == 2);
            if (directTable->rows.size() == 2 &&
                directTable->rows[0].size() == 2 &&
                directTable->rows[1].size() == 2) {
                CHECK(directTable->rows[0][0].plainText() == "a\nb");
                CHECK(directTable->rows[0][1].plainText() == "c");
                CHECK(directTable->rows[1][0].plainText() == "1");
                CHECK(directTable->rows[1][1].plainText() == "2");
            }
        }

        // Missing input file.
        {
            const std::filesystem::path missingPath = tmpDir / "fc3b1_missing_zzz.csv";
            cleanup.push_back(missingPath);
            Document missingDoc;
            const ConvertResult missingResult =
                csvParser.parse(missingPath.string(), missingDoc, ctx);
            CHECK(!missingResult.ok);
            CHECK(missingResult.error.find("Cannot open input file") !=
                  std::string::npos);
        }

        // Registry wiring (core_smoke has no PdfParser/PdfRenderer).
        {
            ConverterRegistry registry;
            registerAllConverters(registry);
            CHECK(registry.canConvert(Format::Csv, Format::Markdown));
            CHECK(registry.canConvert(Format::Markdown, Format::Text));
            CHECK(!registry.canConvert(Format::Svg, Format::Text));
        }

        std::error_code ec;
        for (const std::filesystem::path& path : cleanup) {
            std::filesystem::remove(path, ec);
        }
    }

#ifdef FC_HAVE_DOCX_PARSER
    // --- Phase 3B2: DocxWriter (Document -> .docx) round-trip ---
    // Rich doc written by DocxWriter and reparsed with DocxParser:
    // title/author, heading, run styles (bold/color), bullet/numbered
    // lists, filled table cells, and a JPEG image block, plus a
    // rowspan table and an empty document.
    {
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        std::vector<std::filesystem::path> cleanup;
        const ConversionContext ctx;

        const auto makeWriterRun = [](const std::string& text) {
            TextRun run;
            run.text = text;
            return run;
        };

        Document writerDoc;
        writerDoc.title = "Writer Doc";
        writerDoc.author = "Docs";
        Section writerSection; // A4 defaults
        writerSection.page.marginTopPt = 72.0;
        writerSection.page.marginRightPt = 72.0;
        writerSection.page.marginBottomPt = 72.0;
        writerSection.page.marginLeftPt = 72.0;
        {
            Paragraph heading;
            heading.headingLevel = 1;
            TextRun run = makeWriterRun("HeadingWriter");
            run.style.bold = true;
            heading.runs.push_back(run);
            writerSection.blocks.push_back(std::move(heading));
        }
        {
            Paragraph para;
            {
                TextRun run = makeWriterRun("PlainCal");
                run.style.fontFamily = "Calibri";
                para.runs.push_back(run);
            }
            {
                TextRun run = makeWriterRun("boldword");
                run.style.bold = true;
                para.runs.push_back(run);
            }
            {
                TextRun run = makeWriterRun("italicword");
                run.style.italic = true;
                para.runs.push_back(run);
            }
            {
                TextRun run = makeWriterRun("underword");
                run.style.underline = true;
                para.runs.push_back(run);
            }
            {
                TextRun run = makeWriterRun("strikeout");
                run.style.strikethrough = true;
                para.runs.push_back(run);
            }
            {
                TextRun run = makeWriterRun("redword");
                run.style.color = Color{255, 0, 0, 255};
                para.runs.push_back(run);
            }
            {
                TextRun run = makeWriterRun("big14");
                run.style.fontSizePt = 14.0;
                para.runs.push_back(run);
            }
            writerSection.blocks.push_back(std::move(para));
        }
        const auto makeListPara = [&makeWriterRun](const std::string& text,
                                                   ListKind kind) {
            Paragraph para;
            para.listKind = kind;
            para.runs.push_back(makeWriterRun(text));
            return para;
        };
        writerSection.blocks.push_back(makeListPara("BulletOne", ListKind::Bullet));
        writerSection.blocks.push_back(makeListPara("BulletTwo", ListKind::Bullet));
        writerSection.blocks.push_back(makeListPara("NumOne", ListKind::Numbered));
        {
            Table table;
            table.columnWidthsPt = {180.0, 180.0};
            TableCell nameCell = makeCell("Name");
            nameCell.fill = Color{217, 226, 243, 255};
            TableCell valueCell = makeCell("Value");
            valueCell.fill = Color{217, 226, 243, 255};
            table.rows.push_back({nameCell, valueCell});
            table.rows.push_back({makeCell("Alpha"), makeCell("42")});
            writerSection.blocks.push_back(std::move(table));
        }
        {
            ImageBlock image;
            image.mimeType = "image/jpeg";
            image.widthPt = 72.0;
            image.heightPt = 36.0;
            image.altText = "WriterPic";
#ifdef FC_HAVE_IMAGE_PARSER
            Pix* pix = pixCreate(8, 8, 32);
            CHECK(pix != nullptr);
            if (pix != nullptr) {
                const l_uint32 val = (30u << 24) | (200u << 16) | (30u << 8) | 255u;
                for (int y = 0; y < 8; ++y) {
                    for (int x = 0; x < 8; ++x) {
                        pixSetPixel(pix, x, y, val);
                    }
                }
                l_uint8* data = nullptr;
                std::size_t size = 0;
                const l_ok rc = pixWriteMemJpeg(&data, &size, pix, 90, 0);
                CHECK(rc == 0 && data != nullptr && size > 0);
                if (data != nullptr) {
                    image.bytes.assign(data, data + size);
                    std::free(data);
                }
                pixDestroy(&pix);
            }
#endif
            if (image.bytes.empty()) {
                image.bytes = {0xFF, 0xD8, 0xFF, 0xD9}; // JPEG SOI/EOI fallback
            }
            CHECK(!image.bytes.empty());
            writerSection.blocks.push_back(std::move(image));
        }
        writerDoc.sections.push_back(std::move(writerSection));

        DocxWriter docxWriter;
        CHECK(docxWriter.format() == Format::Docx);
        const std::filesystem::path docxPath = tmpDir / "fc3b2_writer.docx";
        cleanup.push_back(docxPath);
        const ConversionOptions writerOpts;
        const ConvertResult writeResult =
            docxWriter.render(writerDoc, docxPath.string(), writerOpts, ctx);
        if (!writeResult.ok) {
            std::cerr << "DocxWriter failed: " << writeResult.error << '\n';
        }
        CHECK(writeResult.ok);
        CHECK(std::filesystem::exists(docxPath));
        std::uintmax_t docxSize = 0;
        {
            std::error_code ec;
            if (std::filesystem::exists(docxPath)) {
                docxSize = std::filesystem::file_size(docxPath, ec);
            }
        }
        CHECK(docxSize > 1000);

        DocxParser docxParser;
        Document parsedDoc;
        const ConvertResult parseResult =
            docxParser.parse(docxPath.string(), parsedDoc, ctx);
        if (!parseResult.ok) {
            std::cerr << "DocxParser reparse failed: " << parseResult.error << '\n';
        }
        CHECK(parseResult.ok);
        CHECK(parsedDoc.title == "Writer Doc");
        CHECK(parsedDoc.author == "Docs");
        CHECK(parsedDoc.sections.size() >= 1);

        bool foundHeading = false;
        bool foundBold = false;
        bool foundRed = false;
        bool foundBulletOne = false;
        bool foundNumberedOne = false;
        int bulletCount = 0;
        int numberedCount = 0;
        const Table* foundTable = nullptr;
        const ImageBlock* foundImage = nullptr;
        bool nameFillOk = false;
        bool alphaOk = false;
        bool value42Ok = false;
        const Color expectedFill{217, 226, 243, 255};
        for (const Section& parsedSection : parsedDoc.sections) {
            for (const Block& block : parsedSection.blocks) {
                if (const Paragraph* para = std::get_if<Paragraph>(&block)) {
                    if (para->headingLevel == 1 &&
                        para->plainText().find("HeadingWriter") != std::string::npos) {
                        foundHeading = true;
                    }
                    if (para->listKind == ListKind::Bullet) {
                        ++bulletCount;
                        if (para->plainText().find("BulletOne") != std::string::npos) {
                            foundBulletOne = true;
                        }
                    }
                    if (para->listKind == ListKind::Numbered) {
                        ++numberedCount;
                        if (para->plainText().find("NumOne") != std::string::npos) {
                            foundNumberedOne = true;
                        }
                    }
                    for (const TextRun& run : para->runs) {
                        if (run.style.bold &&
                            run.text.find("boldword") != std::string::npos) {
                            foundBold = true;
                        }
                        if (run.text == "redword" && run.style.color.r == 255 &&
                            run.style.color.g == 0 && run.style.color.b == 0) {
                            foundRed = true;
                        }
                    }
                } else if (const Table* table = std::get_if<Table>(&block)) {
                    if (foundTable == nullptr) {
                        foundTable = table;
                    }
                    for (const auto& row : table->rows) {
                        for (const TableCell& cell : row) {
                            if (cell.plainText() == "Name" && cell.fill.has_value() &&
                                *cell.fill == expectedFill) {
                                nameFillOk = true;
                            }
                            if (cell.plainText() == "Alpha") {
                                alphaOk = true;
                            }
                            if (cell.plainText() == "42") {
                                value42Ok = true;
                            }
                        }
                    }
                } else if (const ImageBlock* image =
                               std::get_if<ImageBlock>(&block)) {
                    if (foundImage == nullptr) {
                        foundImage = image;
                    }
                }
            }
        }
        CHECK(foundHeading);
        CHECK(foundBold);
        CHECK(foundRed);
        CHECK(bulletCount >= 1);
        CHECK(foundBulletOne);
        CHECK(numberedCount >= 1);
        CHECK(foundNumberedOne);
        CHECK(foundTable != nullptr);
        CHECK(nameFillOk);
        CHECK(alphaOk);
        CHECK(value42Ok);
        CHECK(foundImage != nullptr);
        if (foundImage != nullptr) {
            CHECK(std::fabs(foundImage->widthPt - 72.0) <= 3.0);
            CHECK(std::fabs(foundImage->heightPt - 36.0) <= 3.0);
            CHECK(foundImage->mimeType == "image/jpeg");
            CHECK(!foundImage->bytes.empty());
        }

        // Rowspan: CellA spans rows 0-1 in grid column 0; the model
        // row 1 omits the covered cell (parser-style), so the writer
        // must emit a vMerge-continue cell for it.
        {
            Document spanDoc;
            spanDoc.title = "Span Doc";
            Section spanSection;
            Table spanTable;
            spanTable.columnWidthsPt = {120.0, 120.0};
            TableCell cellA = makeCell("CellA");
            cellA.rowspan = 2;
            spanTable.rows.push_back({cellA, makeCell("CellB")});
            spanTable.rows.push_back({makeCell("CellC")});
            spanSection.blocks.push_back(std::move(spanTable));
            spanDoc.sections.push_back(std::move(spanSection));

            const std::filesystem::path spanPath = tmpDir / "fc3b2_span.docx";
            cleanup.push_back(spanPath);
            const ConvertResult spanWrite =
                docxWriter.render(spanDoc, spanPath.string(), writerOpts, ctx);
            if (!spanWrite.ok) {
                std::cerr << "DocxWriter rowspan failed: " << spanWrite.error << '\n';
            }
            CHECK(spanWrite.ok);

            Document spanParsed;
            const ConvertResult spanParse =
                docxParser.parse(spanPath.string(), spanParsed, ctx);
            CHECK(spanParse.ok);
            bool spanTableExists = false;
            bool cellASpan2 = false;
            bool cellCExists = false;
            for (const Section& parsedSection : spanParsed.sections) {
                for (const Block& block : parsedSection.blocks) {
                    if (const Table* table = std::get_if<Table>(&block)) {
                        spanTableExists = true;
                        for (const auto& row : table->rows) {
                            for (const TableCell& cell : row) {
                                if (cell.plainText() == "CellA" &&
                                    cell.rowspan == 2) {
                                    cellASpan2 = true;
                                }
                                if (cell.plainText() == "CellC") {
                                    cellCExists = true;
                                }
                            }
                        }
                    }
                }
            }
            CHECK(spanTableExists);
            CHECK(cellASpan2);
            CHECK(cellCExists);
        }

        // Empty document (no sections): still a valid package with an
        // implicit section on reparse.
        {
            Document emptyDoc;
            const std::filesystem::path emptyPath = tmpDir / "fc3b2_empty.docx";
            cleanup.push_back(emptyPath);
            const ConvertResult emptyWrite =
                docxWriter.render(emptyDoc, emptyPath.string(), writerOpts, ctx);
            if (!emptyWrite.ok) {
                std::cerr << "DocxWriter empty failed: " << emptyWrite.error << '\n';
            }
            CHECK(emptyWrite.ok);
            Document emptyParsed;
            const ConvertResult emptyParse =
                docxParser.parse(emptyPath.string(), emptyParsed, ctx);
            CHECK(emptyParse.ok);
            CHECK(emptyParsed.sections.size() >= 1);
        }

        // Registry wiring: DocxWriter is unconditional, DocxParser is
        // present in this guarded configuration.
        {
            ConverterRegistry registry;
            registerAllConverters(registry);
            CHECK(registry.canConvert(Format::Text, Format::Docx));
            CHECK(registry.canConvert(Format::Docx, Format::Text));
        }

        std::error_code ec;
        for (const std::filesystem::path& path : cleanup) {
            std::filesystem::remove(path, ec);
        }
    }
#endif

#ifdef FC_HAVE_XLSX_PARSER
    // --- Phase 3B3: XlsxWriter (Document -> .xlsx) round-trip ---
    // Rich table doc written by XlsxWriter and reparsed with
    // XlsxParser: header fill/bold, inferred numeric/percent/bool
    // typing, a colspan merge, Print_Titles defined name, plus a
    // paragraph-only document (sheet-name sanitizing) and an empty doc.
    {
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        std::vector<std::filesystem::path> cleanup;
        const ConversionContext ctx;

        Document xlsxDoc;
        xlsxDoc.title = "Xlsx Writer Doc";
        xlsxDoc.author = "Docs";
        Section xlsxSection; // A4 defaults
        xlsxSection.page.marginTopPt = 36.0;
        xlsxSection.page.marginRightPt = 36.0;
        xlsxSection.page.marginBottomPt = 36.0;
        xlsxSection.page.marginLeftPt = 36.0;
        {
            const auto headerCell = [](const std::string& text) {
                TableCell cell = makeCell(text);
                cell.fill = Color{217, 226, 243, 255};
                if (!cell.paragraphs.empty() && !cell.paragraphs[0].runs.empty()) {
                    cell.paragraphs[0].runs[0].style.bold = true;
                }
                return cell;
            };
            Table table;
            table.hasHeaderRow = true;
            table.rows.push_back(
                {headerCell("Name"), headerCell("Value"), headerCell("Flag")});
            table.rows.push_back(
                {makeCell("Alpha"), makeCell("1234.50"), makeCell("TRUE")});
            table.rows.push_back(
                {makeCell("Beta"), makeCell("50.00%"), makeCell("plain")});
            TableCell wideCell = makeCell("WideCell");
            wideCell.colspan = 2;
            table.rows.push_back({wideCell, makeCell("42")});
            xlsxSection.blocks.push_back(std::move(table));
        }
        xlsxDoc.sections.push_back(std::move(xlsxSection));

        ConversionOptions xlsxOpts;
        xlsxOpts.excel.repeatHeaderRow = true;
        XlsxWriter xlsxWriter;
        CHECK(xlsxWriter.format() == Format::Xlsx);
        const std::filesystem::path xlsxPath = tmpDir / "fc_xlsxwriter.xlsx";
        cleanup.push_back(xlsxPath);
        const ConvertResult xlsxWrite =
            xlsxWriter.render(xlsxDoc, xlsxPath.string(), xlsxOpts, ctx);
        if (!xlsxWrite.ok) {
            std::cerr << "XlsxWriter failed: " << xlsxWrite.error << '\n';
        }
        CHECK(xlsxWrite.ok);
        CHECK(std::filesystem::exists(xlsxPath));
        {
            std::error_code ec;
            std::uintmax_t xlsxSize = 0;
            if (std::filesystem::exists(xlsxPath)) {
                xlsxSize = std::filesystem::file_size(xlsxPath, ec);
            }
            CHECK(xlsxSize > 500);
        }

        // Raw package checks via ZipReader.
        {
            std::vector<ZipEntry> entries;
            std::string zipError;
            CHECK(readZipFile(xlsxPath.string(), entries, zipError));
            const ZipEntry* workbookEntry = findZipEntry(entries, "xl/workbook.xml");
            CHECK(workbookEntry != nullptr);
            if (workbookEntry != nullptr) {
                const std::string workbookXml(workbookEntry->data.begin(),
                                              workbookEntry->data.end());
                CHECK(workbookXml.find("Print_Titles") != std::string::npos);
            }
            CHECK(findZipEntry(entries, "xl/sharedStrings.xml") != nullptr);
        }

        XlsxParser xlsxParser;
        Document parsedXlsx;
        const ConvertResult xlsxParse =
            xlsxParser.parse(xlsxPath.string(), parsedXlsx, ctx);
        if (!xlsxParse.ok) {
            std::cerr << "XlsxParser reparse failed: " << xlsxParse.error << '\n';
        }
        CHECK(xlsxParse.ok);
        CHECK(parsedXlsx.sections.size() == 1);
        CHECK(parsedXlsx.title == "Xlsx Writer Doc");
        CHECK(parsedXlsx.author == "Docs");

        const Table* foundXlsxTable = nullptr;
        if (!parsedXlsx.sections.empty()) {
            for (const Block& block : parsedXlsx.sections[0].blocks) {
                if (const Table* table = std::get_if<Table>(&block)) {
                    foundXlsxTable = table;
                    break;
                }
            }
        }
        CHECK(foundXlsxTable != nullptr);
        if (foundXlsxTable != nullptr) {
            CHECK(foundXlsxTable->rows.size() == 4);
            if (foundXlsxTable->rows.size() == 4) {
                CHECK(foundXlsxTable->rows[0].size() == 3); // 3 grid columns
                const TableCell& nameCell = foundXlsxTable->rows[0][0];
                CHECK(nameCell.plainText() == "Name");
                CHECK((nameCell.fill.has_value() &&
                       *nameCell.fill == Color{217, 226, 243, 255}));
                CHECK(!nameCell.paragraphs.empty() &&
                      !nameCell.paragraphs[0].runs.empty() &&
                      nameCell.paragraphs[0].runs[0].style.bold);
                // B2: plain "1234.50" -> fmt 0.00 -> exact round-trip.
                CHECK(foundXlsxTable->rows[1][1].plainText() == "1234.50");
                CHECK(foundXlsxTable->rows[1][2].plainText() == "TRUE");
                // Percent cell at (row 2, col 1) -> fmt 0.00% of 0.5.
                CHECK(foundXlsxTable->rows[2][1].plainText() == "50.00%");
                CHECK(foundXlsxTable->rows[3][0].plainText() == "WideCell");
                CHECK(foundXlsxTable->rows[3][0].colspan == 2);
                if (foundXlsxTable->rows[3].size() >= 2) {
                    CHECK(foundXlsxTable->rows[3][1].plainText() == "42");
                }
            }
        }

        // Paragraph-only doc: column-A rows, sheet-name sanitizing.
        {
            Document paraDoc;
            Section paraSection;
            const auto makePara = [](const std::string& text) {
                Paragraph para;
                TextRun run;
                run.text = text;
                para.runs.push_back(run);
                return para;
            };
            paraSection.blocks.push_back(makePara("ParaOne"));
            paraSection.blocks.push_back(makePara("ParaTwo"));
            paraDoc.sections.push_back(std::move(paraSection));

            ConversionOptions paraOpts;
            paraOpts.excel.sheetName = "Bad:Name[]";
            const std::filesystem::path paraPath = tmpDir / "fc_xlsxwriter_para.xlsx";
            cleanup.push_back(paraPath);
            const ConvertResult paraWrite =
                xlsxWriter.render(paraDoc, paraPath.string(), paraOpts, ctx);
            if (!paraWrite.ok) {
                std::cerr << "XlsxWriter para failed: " << paraWrite.error << '\n';
            }
            CHECK(paraWrite.ok);

            std::vector<ZipEntry> entries;
            std::string zipError;
            CHECK(readZipFile(paraPath.string(), entries, zipError));
            const ZipEntry* workbookEntry = findZipEntry(entries, "xl/workbook.xml");
            CHECK(workbookEntry != nullptr);
            if (workbookEntry != nullptr) {
                const std::string workbookXml(workbookEntry->data.begin(),
                                              workbookEntry->data.end());
                // ':'->'_', '['->'_', ']'->'_' (no ':' can remain in the name).
                CHECK(workbookXml.find("Bad_Name__") != std::string::npos);
            }

            Document paraParsed;
            const ConvertResult paraParse =
                xlsxParser.parse(paraPath.string(), paraParsed, ctx);
            CHECK(paraParse.ok);
            CHECK(paraParsed.sections.size() >= 1);
            const Table* paraTable = nullptr;
            if (!paraParsed.sections.empty()) {
                for (const Block& block : paraParsed.sections[0].blocks) {
                    if (const Table* table = std::get_if<Table>(&block)) {
                        paraTable = table;
                        break;
                    }
                }
            }
            CHECK(paraTable != nullptr);
            if (paraTable != nullptr && !paraTable->rows.empty() &&
                !paraTable->rows[0].empty()) {
                CHECK(paraTable->rows[0][0].plainText() == "ParaOne");
            }
        }

        // Empty document (no sections): one implicit sheet, reparse ok.
        {
            Document emptyDoc;
            const std::filesystem::path emptyPath = tmpDir / "fc_xlsxwriter_empty.xlsx";
            cleanup.push_back(emptyPath);
            const ConvertResult emptyWrite =
                xlsxWriter.render(emptyDoc, emptyPath.string(), xlsxOpts, ctx);
            if (!emptyWrite.ok) {
                std::cerr << "XlsxWriter empty failed: " << emptyWrite.error << '\n';
            }
            CHECK(emptyWrite.ok);
            Document emptyParsed;
            const ConvertResult emptyParse =
                xlsxParser.parse(emptyPath.string(), emptyParsed, ctx);
            CHECK(emptyParse.ok);
            CHECK(emptyParsed.sections.size() >= 1);
        }

        {
            ConverterRegistry registry;
            registerAllConverters(registry);
            CHECK(registry.canConvert(Format::Text, Format::Xlsx));
        }

        std::error_code ec;
        for (const std::filesystem::path& path : cleanup) {
            std::filesystem::remove(path, ec);
        }
    }
#endif

    // --- Phase 4A1: OleCompoundFile (CFB read-only parser) ---
    {
        const auto writeBytes = [](const std::filesystem::path& path,
                                   const std::vector<std::uint8_t>& data) {
            std::ofstream out(path, std::ios::binary);
            if (!out) {
                return false;
            }
            if (!data.empty()) {
                out.write(reinterpret_cast<const char*>(data.data()),
                          static_cast<std::streamsize>(data.size()));
            }
            return static_cast<bool>(out);
        };

        std::vector<std::uint8_t> wordData(5000);
        for (std::size_t i = 0; i < wordData.size(); ++i) {
            wordData[i] = static_cast<std::uint8_t>(i % 251);
        }
        const std::vector<std::uint8_t> summaryData = {'s', 'u', 'm', 'm', 'a', 'r',
                                                       'y', '-', 'p', 'r', 'o', 'p',
                                                       's', '-', '1', '2', '3'};
        const std::vector<std::uint8_t> smallData = {'h', 'e', 'l', 'l', 'o', ' ',
                                                     'm', 'i', 'n', 'i'};
        const std::vector<std::pair<std::string, std::vector<std::uint8_t>>> cfbStreams = {
            {"WordDocument", wordData},
            {"\x05SummaryInformation", summaryData},
            {"Small", smallData},
            {"Empty", {}},
        };
        const std::vector<std::uint8_t> cfb = makeTestCfb(cfbStreams);
        CHECK(!cfb.empty());
        CHECK(cfb.size() % 512 == 0);

        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        const std::filesystem::path primaryPath = tmpDir / "fc_cfb_primary.bin";
        CHECK(writeBytes(primaryPath, cfb));
        // Preserved copy for independent validation with Python's
        // olefile (see docs/phase4-report.md): intentionally NOT
        // deleted below; it lives in the OS temp directory only.
        const std::filesystem::path preservedPath = tmpDir / "fc_cfb_fixture.bin";
        CHECK(writeBytes(preservedPath, cfb));
        std::cout << "fc_cfb_fixture preserved at " << preservedPath.string() << '\n';

        OleCompoundFile ole;
        std::string oleError;
        const bool oleOpen = ole.openFile(primaryPath.string(), oleError);
        if (!oleOpen) {
            std::cerr << "OleCompoundFile openFile failed: " << oleError << '\n';
        }
        CHECK(oleOpen);

        const std::vector<std::string> names = ole.streamNames();
        CHECK(names.size() == 4);
        const auto hasName = [&names](const std::string& wanted) {
            return std::find(names.begin(), names.end(), wanted) != names.end();
        };
        CHECK(hasName("WordDocument"));
        CHECK(hasName("\x05SummaryInformation"));
        CHECK(hasName("Small"));
        CHECK(hasName("Empty"));

        std::vector<std::uint8_t> out;
        CHECK(ole.readStream("WordDocument", out, oleError));
        CHECK(out == wordData);
        CHECK(ole.readStream("\x05SummaryInformation", out, oleError));
        CHECK(out == summaryData);
        CHECK(ole.readStream("Small", out, oleError));
        CHECK(out == smallData);
        CHECK(ole.readStream("Empty", out, oleError));
        CHECK(out.empty());

        // Case-insensitive lookup, plain names, hasStream.
        CHECK(ole.readStream("worddocument", out, oleError));
        CHECK(out == wordData);
        CHECK(ole.hasStream("WORDDOCUMENT"));
        CHECK(ole.hasStream("\x05summaryinformation"));
        CHECK(!ole.hasStream("NoSuchStream"));

        // Missing stream: failure, and the error names the stream.
        out.clear();
        CHECK(!ole.readStream("NoSuchStream", out, oleError));
        CHECK(oleError.find("NoSuchStream") != std::string::npos);

        // Direct open() from memory bytes.
        OleCompoundFile oleMem;
        CHECK(oleMem.open(cfb, oleError));
        CHECK(oleMem.hasStream("Small"));

        // Corrupt variants.
        std::vector<std::uint8_t> badSig = cfb;
        badSig[0] = 0;
        OleCompoundFile oleBad;
        CHECK(!oleBad.open(badSig, oleError));
        CHECK(oleError.find("bad signature") != std::string::npos);

        OleCompoundFile oleTrunc;
        std::vector<std::uint8_t> truncBytes(
            cfb.begin(), cfb.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(1000, cfb.size())));
        const bool truncOpen = oleTrunc.open(truncBytes, oleError);
        bool truncRead = false;
        if (truncOpen) {
            truncRead = oleTrunc.readStream("WordDocument", out, oleError);
        }
        CHECK(!truncOpen || !truncRead);

        const std::vector<std::uint8_t> emptyBytes;
        OleCompoundFile oleEmpty;
        CHECK(!oleEmpty.open(emptyBytes, oleError));

        std::error_code ec;
        std::filesystem::remove(primaryPath, ec);
    }

    // --- Phase 4A2: DocParser (legacy Word .doc) ---
    // Synthetic fixture built at MS-DOC spec offsets (see
    // docs/phase4-report.md Phase 4A2 for the verified FIB/CLX layout
    // and why the initial task anchors were superseded): FIB in the
    // WordDocument stream, CLX at fcClx=1024 in the 0Table stream
    // (fWhichTblStm=0; a copy is also placed in WordDocument), piece 1
    // uncompressed UTF-16LE at 2048, piece 2 compressed CP1252 at
    // 3072. A 9-CP header document ("HdrText\r\r", content mark +
    // guard) plus the spec's extra trailing guard CP follow the main
    // story so the PlcfHdd header path is exercised; ccpText counts
    // only the main story.
    {
        const auto writeBytes2 = [](const std::filesystem::path& path,
                                    const std::vector<std::uint8_t>& data) {
            std::ofstream out(path, std::ios::binary);
            if (!out) {
                return false;
            }
            if (!data.empty()) {
                out.write(reinterpret_cast<const char*>(data.data()),
                          static_cast<std::streamsize>(data.size()));
            }
            return static_cast<bool>(out);
        };
        const auto put16 = [](std::vector<std::uint8_t>& buf, std::size_t off,
                              std::uint16_t v) {
            buf[off] = static_cast<std::uint8_t>(v & 0xFF);
            buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        };
        const auto put32 = [](std::vector<std::uint8_t>& buf, std::size_t off,
                              std::uint32_t v) {
            for (int i = 0; i < 4; ++i) {
                buf[off + static_cast<std::size_t>(i)] =
                    static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
            }
        };

        std::vector<char32_t> mainStory;
        const auto appendAscii = [&mainStory](const char* s) {
            for (const char* p = s; *p != '\0'; ++p) {
                mainStory.push_back(static_cast<char32_t>(
                    static_cast<unsigned char>(*p)));
            }
        };
        appendAscii("Hello Para");
        mainStory.push_back(0x0D);
        const std::size_t piece1Len = mainStory.size(); // through first 0x0D
        appendAscii("W");
        mainStory.push_back(0x00F6); // ö
        appendAscii("rld");
        mainStory.push_back(0x0D);
        appendAscii("Alpha");
        mainStory.push_back(0x07);
        appendAscii("42");
        mainStory.push_back(0x07);
        mainStory.push_back(0x07);
        appendAscii("Beta");
        mainStory.push_back(0x07);
        appendAscii("7");
        mainStory.push_back(0x07);
        mainStory.push_back(0x07);
        appendAscii("AfterBreak");
        mainStory.push_back(0x0C);
        appendAscii("TailPara");
        mainStory.push_back(0x0D);
        const std::uint32_t ccpTextDoc = static_cast<std::uint32_t>(mainStory.size());

        std::vector<char32_t> fullStory = mainStory;
        for (char c : std::string("HdrText")) {
            fullStory.push_back(static_cast<char32_t>(static_cast<unsigned char>(c)));
        }
        fullStory.push_back(0x0D); // header content paragraph mark
        fullStory.push_back(0x0D); // header guard paragraph mark
        fullStory.push_back(0x0D); // extra trailing guard CP (PlcPcd sum+1)
        const std::uint32_t ccpHddDoc = 9;
        const std::uint32_t totalCps = static_cast<std::uint32_t>(fullStory.size());
        bool piece2AllLatin1 = true;
        for (std::size_t i = piece1Len; i < fullStory.size(); ++i) {
            piece2AllLatin1 = piece2AllLatin1 && fullStory[i] <= 0xFF;
        }
        CHECK(piece1Len == 11);
        CHECK(piece2AllLatin1);

        // CLX: one RgPrc entry (skipped by the parser), then Pcdt.
        std::vector<std::uint8_t> clx;
        const auto app16 = [&clx](std::uint16_t v) {
            clx.push_back(static_cast<std::uint8_t>(v & 0xFF));
            clx.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        };
        const auto app32 = [&clx](std::uint32_t v) {
            for (int i = 0; i < 4; ++i) {
                clx.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
            }
        };
        clx.push_back(0x01); // RgPrc
        app16(2);            // cbGrpprl
        clx.push_back(0x00);
        clx.push_back(0x00);
        clx.push_back(0x02); // Pcdt
        app32(28);           // PlcPcd lcb = 3*4 aCP + 2*8 aPcd
        app32(0);
        app32(static_cast<std::uint32_t>(piece1Len));
        app32(totalCps);
        app16(0);    // piece 0 flags
        app32(2048); // piece 0 fc (uncompressed UTF-16LE)
        app16(0);    // piece 0 prm
        app16(0);    // piece 1 flags
        app32((3072u << 1) | 0x40000000u); // compressed: (byteOff<<1)|bit30
        app16(0);                          // piece 1 prm
        CHECK(clx.size() == 38);

        // WordDocument stream with FIB at spec offsets + text pieces.
        std::vector<std::uint8_t> wd(8192, 0);
        put16(wd, 0, 0xA5EC);   // wIdent
        put16(wd, 2, 0x00C1);   // nFib
        put16(wd, 10, 0x1004);  // fComplex (bit2) + fExtChar (bit12)
        put16(wd, 32, 0x000E);  // csw
        put16(wd, 62, 0x0016);  // cslw
        put32(wd, 64, 8192);    // cbMac
        put32(wd, 76, ccpTextDoc);
        put32(wd, 84, ccpHddDoc);
        put16(wd, 152, 0x005D); // cbRgFcLcb for nFib 0x00C1
        put32(wd, 242, 512);    // fcPlcfHdd (in 0Table)
        put32(wd, 246, 56);     // lcbPlcfHdd (14 CPs)
        put32(wd, 418, 1024);   // fcClx
        put32(wd, 422, static_cast<std::uint32_t>(clx.size())); // lcbClx
        std::copy(clx.begin(), clx.end(), wd.begin() + 1024);
        for (std::size_t i = 0; i < piece1Len; ++i) {
            put16(wd, 2048 + i * 2, static_cast<std::uint16_t>(fullStory[i]));
        }
        for (std::size_t i = piece1Len; i < fullStory.size(); ++i) {
            wd[3072 + (i - piece1Len)] = static_cast<std::uint8_t>(fullStory[i]);
        }

        // 0Table stream: PlcfHdd at 512, CLX copy at 1024.
        std::vector<std::uint8_t> tbl(2048, 0);
        const std::array<std::uint32_t, 14> hddEntries = {
            0, 0, 0, 0, 0, 0, 0, 0, 8, 8, 8, 8, 8, 8};
        for (std::size_t i = 0; i < hddEntries.size(); ++i) {
            put32(tbl, 512 + i * 4, hddEntries[i]);
        }
        std::copy(clx.begin(), clx.end(), tbl.begin() + 1024);

        // SummaryInformation stream (MS-OLEPS layout): header 28 B,
        // one FMTID+offset pair, section with title (pid 2) and author
        // (pid 4) as VT_LPWSTR (31) length-prefixed UTF-16LE values.
        std::vector<std::uint8_t> si;
        {
            std::vector<std::uint8_t> sec;
            const auto sApp32 = [&sec](std::uint32_t v) {
                for (int i = 0; i < 4; ++i) {
                    sec.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
                }
            };
            const auto sApp16 = [&sec](std::uint16_t v) {
                sec.push_back(static_cast<std::uint8_t>(v & 0xFF));
                sec.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
            };
            const auto wideBytes = [](const char* s) {
                std::size_t n = 0;
                while (s[n] != '\0') {
                    ++n;
                }
                return static_cast<std::uint32_t>((n + 1) * 2);
            };
            const auto align4 = [](std::size_t v) { return (v + 3) & ~std::size_t(3); };
            const std::uint32_t titleBytes = wideBytes("Doc Title");
            const std::uint32_t authorBytes = wideBytes("Doc Author");
            const std::uint32_t titleOff = 8 + 2 * 8;
            const std::uint32_t authorOff =
                static_cast<std::uint32_t>(align4(titleOff + 8 + titleBytes));
            sApp32(0); // section size placeholder (patched below)
            sApp32(2); // property count
            sApp32(2);
            sApp32(titleOff);
            sApp32(4);
            sApp32(authorOff);
            while (sec.size() < titleOff) {
                sec.push_back(0);
            }
            sApp32(31); // VT_LPWSTR
            sApp32(titleBytes);
            for (const char* p = "Doc Title"; *p != '\0'; ++p) {
                sApp16(static_cast<std::uint16_t>(static_cast<unsigned char>(*p)));
            }
            sApp16(0);
            while (sec.size() < authorOff) {
                sec.push_back(0);
            }
            sApp32(31);
            sApp32(authorBytes);
            for (const char* p = "Doc Author"; *p != '\0'; ++p) {
                sApp16(static_cast<std::uint16_t>(static_cast<unsigned char>(*p)));
            }
            sApp16(0);
            while ((sec.size() % 4) != 0) {
                sec.push_back(0);
            }
            put32(sec, 0, static_cast<std::uint32_t>(sec.size()));
            const auto iApp16 = [&si](std::uint16_t v) {
                si.push_back(static_cast<std::uint8_t>(v & 0xFF));
                si.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
            };
            const auto iApp32 = [&si](std::uint32_t v) {
                for (int i = 0; i < 4; ++i) {
                    si.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
                }
            };
            iApp16(0xFFFE);
            iApp16(0);
            iApp32(0);
            for (int i = 0; i < 16; ++i) {
                si.push_back(0);
            }
            iApp32(1); // NumPropertySets
            const std::uint8_t fmtId[16] = {0xE0, 0x85, 0x9F, 0xF2, 0xF9, 0x4F,
                                            0x68, 0x10, 0xAB, 0x91, 0x08, 0x00,
                                            0x2B, 0x27, 0xB3, 0xD9};
            si.insert(si.end(), fmtId, fmtId + 16);
            iApp32(48); // section offset from stream start (28 + 20)
            si.insert(si.end(), sec.begin(), sec.end());
        }

        const std::vector<std::pair<std::string, std::vector<std::uint8_t>>> docStreams = {
            {"WordDocument", wd},
            {"0Table", tbl},
            {"\x05SummaryInformation", si},
        };
        const std::vector<std::uint8_t> docCfb = makeTestCfb(docStreams);
        CHECK(!docCfb.empty());

        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        const std::filesystem::path docPath = tmpDir / "fc_doc_fixture.doc";
        CHECK(writeBytes2(docPath, docCfb));

        DocParser docParser;
        CHECK(docParser.format() == Format::Doc);
        Document parsedDoc;
        ConversionContext docCtx;
        const ConvertResult docResult = docParser.parse(docPath.string(), parsedDoc, docCtx);
        if (!docResult.ok) {
            std::cerr << "DocParser synthetic parse failed: " << docResult.error << '\n';
        }
        CHECK(docResult.ok);
        CHECK(parsedDoc.title == "Doc Title");
        CHECK(parsedDoc.author == "Doc Author");

        const auto sectionPlain = [](const Section& section) {
            std::string out;
            struct V {
                std::string operator()(const Paragraph& p) const { return p.plainText(); }
                std::string operator()(const Table& t) const {
                    std::string s;
                    for (const auto& row : t.rows) {
                        for (const TableCell& c : row) {
                            s += c.plainText();
                            s += '\t';
                        }
                    }
                    return s;
                }
                std::string operator()(const ImageBlock&) const { return ""; }
            };
            for (const Block& b : section.blocks) {
                out += std::visit(V{}, b);
                out += '\n';
            }
            return out;
        };
        const auto hasParagraph = [&sectionPlain](const Document& d,
                                                  const std::string& text) {
            for (const Section& s : d.sections) {
                for (const Block& b : s.blocks) {
                    if (std::holds_alternative<Paragraph>(b) &&
                        std::get<Paragraph>(b).plainText() == text) {
                        return true;
                    }
                }
            }
            (void)sectionPlain;
            return false;
        };
        CHECK(hasParagraph(parsedDoc, "Hello Para"));
        {
            const std::string plain = parsedDoc.plainText();
            const std::string woerld = std::string("W") + "\xC3\xB6" + "rld";
            CHECK(plain.find(woerld) != std::string::npos);
        }
        // Table block: 2 rows x 2 cols with Alpha/42/Beta/7.
        bool foundTable = false;
        if (!parsedDoc.sections.empty()) {
            for (const Block& b : parsedDoc.sections[0].blocks) {
                if (std::holds_alternative<Table>(b)) {
                    const Table& t = std::get<Table>(b);
                    foundTable = true;
                    CHECK(t.rows.size() == 2);
                    if (t.rows.size() == 2) {
                        CHECK(t.rows[0].size() == 2);
                        CHECK(t.rows[1].size() == 2);
                        if (t.rows[0].size() == 2 && t.rows[1].size() == 2) {
                            CHECK(t.rows[0][0].plainText() == "Alpha");
                            CHECK(t.rows[0][1].plainText() == "42");
                            CHECK(t.rows[1][0].plainText() == "Beta");
                            CHECK(t.rows[1][1].plainText() == "7");
                        }
                    }
                }
            }
        }
        CHECK(foundTable);
        CHECK(parsedDoc.sections.size() >= 2);
        CHECK(hasParagraph(parsedDoc, "AfterBreak"));
        if (parsedDoc.sections.size() >= 2) {
            CHECK(sectionPlain(parsedDoc.sections[1]).find("TailPara") !=
                  std::string::npos);
        } else {
            CHECK(false);
        }
        // Header story (PlcfHdd story 7) lands in section 0's header.
        bool headerOk = false;
        if (!parsedDoc.sections.empty()) {
            for (const Block& b : parsedDoc.sections[0].header) {
                if (std::holds_alternative<Paragraph>(b) &&
                    std::get<Paragraph>(b).plainText() == "HdrText") {
                    headerOk = true;
                }
            }
        }
        CHECK(headerOk);
        {
            ConverterRegistry registry;
            registerAllConverters(registry);
            CHECK(registry.canConvert(Format::Doc, Format::Text));
        }

        // Corrupt inputs: CFB without WordDocument, garbage bytes.
        const std::vector<std::uint8_t> noWdCfb =
            makeTestCfb({{"Something", {1, 2, 3, 4}}});
        const std::filesystem::path noWdPath = tmpDir / "fc_doc_nowd.doc";
        CHECK(writeBytes2(noWdPath, noWdCfb));
        {
            Document corruptDoc;
            const ConvertResult r = docParser.parse(noWdPath.string(), corruptDoc, docCtx);
            CHECK(!r.ok);
            CHECK(r.error.find("Not a Word document") != std::string::npos);
        }
        const std::filesystem::path garbagePath = tmpDir / "fc_doc_garbage.doc";
        CHECK(writeBytes2(garbagePath, std::vector<std::uint8_t>{'n', 'o', 't', ' ', 'a', ' ', 'd', 'o', 'c'}));
        {
            Document corruptDoc;
            const ConvertResult r = docParser.parse(garbagePath.string(), corruptDoc, docCtx);
            CHECK(!r.ok);
        }

        // Real sample (Apache POI, Apache-2.0; see docs/phase4-report.md):
        // located by walking up from the working directory. Absent
        // fixture prints SKIP and passes.
        std::filesystem::path realPath;
        {
            std::filesystem::path dir = std::filesystem::current_path();
            for (int up = 0; up < 6; ++up) {
                const std::filesystem::path cand =
                    dir / "tests" / "fixtures" / "real_sample.doc";
                std::error_code ec;
                if (std::filesystem::exists(cand, ec)) {
                    realPath = cand;
                    break;
                }
                if (!dir.has_parent_path() || dir.parent_path() == dir) {
                    break;
                }
                dir = dir.parent_path();
            }
        }
        if (realPath.empty()) {
            std::cout << "SKIP real_sample.doc (tests/fixtures/real_sample.doc not found)\n";
            CHECK(true);
        } else {
            Document realDoc;
            const ConvertResult r = docParser.parse(realPath.string(), realDoc, docCtx);
            if (!r.ok) {
                std::cerr << "DocParser real sample parse failed: " << r.error << '\n';
            }
            CHECK(r.ok);
            const std::string realPlain = realDoc.plainText();
            CHECK(realPlain.size() > 100);
            CHECK(realPlain.find("I am a test document") != std::string::npos);
            CHECK(realDoc.title == "Test Document");
            CHECK(realDoc.author == "Nick Burch");
            std::cout << "real_sample.doc first160: "
                      << realPlain.substr(0, 160) << '\n';
            // Phase 4A2b FKP formatting evidence on the real file. The
            // CHPX dump (docs/phase4-report.md 4A2b) shows exactly two
            // runs: a defaults run (rsid sprms only) for page 1 and a
            // 16pt Arial Black blue run (CIco + CHps 32 + CRgFtc0 3 +
            // CCv) for page 2 -- no Bold/Italic sprms exist in this
            // file, so the bold check is replaced by the font-name
            // check below (decided from that dumped evidence).
            {
                std::map<std::string, int> combos;
                bool hasSize16InArialBlackPara = false;
                bool hasBlueRun = false;
                bool hasArialBlackFont = false;
                bool hasBoldRun = false;
                bool hasNonDefaultRun = false;
                const auto visitPara = [&](const Paragraph& p) {
                    const bool paraHasArialBlack =
                        p.plainText().find("Arial Black") != std::string::npos;
                    for (const TextRun& run : p.runs) {
                        if (run.text.empty()) {
                            continue;
                        }
                        const RunStyle& st = run.style;
                        std::string key =
                            "font=" +
                            (st.fontFamily.empty() ? std::string("<none>")
                                                   : st.fontFamily) +
                            " size=" + std::to_string(st.fontSizePt) +
                            " bold=" + (st.bold ? "1" : "0") +
                            " italic=" + (st.italic ? "1" : "0") +
                            " underline=" + (st.underline ? "1" : "0") +
                            " strike=" + (st.strikethrough ? "1" : "0") +
                            " color=(" + std::to_string(st.color.r) + "," +
                            std::to_string(st.color.g) + "," +
                            std::to_string(st.color.b) + ")";
                        combos[key]++;
                        if (paraHasArialBlack &&
                            std::fabs(st.fontSizePt - 16.0) <= 0.6) {
                            hasSize16InArialBlackPara = true;
                        }
                        if (static_cast<int>(st.color.b) >
                                static_cast<int>(st.color.r) + 30 &&
                            st.color.b > 80) {
                            hasBlueRun = true;
                        }
                        if (st.fontFamily == "Arial Black") {
                            hasArialBlackFont = true;
                        }
                        if (st.bold) {
                            hasBoldRun = true;
                        }
                        if (std::fabs(st.fontSizePt - 11.0) > 0.01 ||
                            !st.fontFamily.empty()) {
                            hasNonDefaultRun = true;
                        }
                    }
                };
                for (const Section& s : realDoc.sections) {
                    for (const Block& b : s.blocks) {
                        if (std::holds_alternative<Paragraph>(b)) {
                            visitPara(std::get<Paragraph>(b));
                        } else if (std::holds_alternative<Table>(b)) {
                            for (const auto& row : std::get<Table>(b).rows) {
                                for (const TableCell& c : row) {
                                    for (const Paragraph& p : c.paragraphs) {
                                        visitPara(p);
                                    }
                                }
                            }
                        }
                    }
                }
                for (const auto& kv : combos) {
                    std::cout << "real_sample.doc run combo x" << kv.second
                              << ": " << kv.first << '\n';
                }
                std::cout << "real_sample.doc fmt evidence:"
                          << " size16InArialBlackPara="
                          << (hasSize16InArialBlackPara ? 1 : 0)
                          << " blue=" << (hasBlueRun ? 1 : 0)
                          << " arialBlackFont=" << (hasArialBlackFont ? 1 : 0)
                          << " bold=" << (hasBoldRun ? 1 : 0)
                          << " nonDefault=" << (hasNonDefaultRun ? 1 : 0)
                          << '\n';
                CHECK(hasSize16InArialBlackPara);
                CHECK(hasBlueRun);
                CHECK(hasArialBlackFont);
                CHECK(hasNonDefaultRun);
            }
        }

        std::error_code ec;
        std::filesystem::remove(docPath, ec);
        std::filesystem::remove(noWdPath, ec);
        std::filesystem::remove(garbagePath, ec);
    }

    // --- Phase 4B: XlsParser (legacy Excel .xls, BIFF8) ---
    // Synthetic fixture built at the [MS-XLS] layouts verified in
    // docs/phase4-report.md Phase 4B (two deviations from the initial
    // task anchors, both proven against MS-XLS + SampleSS.xls: cell
    // ixfe indexes ALL XF records, so the fixture's global XF order is
    // [0]=style, [1]=plain, [2]=header, [3]=fmt2, [4]=fmt164,
    // [5]=fmt10; SST string flags are fHighByte bit0 / fExtSt bit2 /
    // fRichSt bit3). The LONG SST string is split mid-character across
    // SST + CONTINUE (CONTINUE carries NO options byte), exercising
    // the SegReader mid-char rule.
    {
        using Bytes = std::vector<std::uint8_t>;
        const auto writeFileBytes = [](const std::filesystem::path& path,
                                       const Bytes& data) {
            std::ofstream out(path, std::ios::binary);
            if (!out) {
                return false;
            }
            if (!data.empty()) {
                out.write(reinterpret_cast<const char*>(data.data()),
                          static_cast<std::streamsize>(data.size()));
            }
            return static_cast<bool>(out);
        };
        const auto push16 = [](Bytes& b, std::uint16_t v) {
            b.push_back(static_cast<std::uint8_t>(v & 0xFF));
            b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        };
        const auto push32 = [](Bytes& b, std::uint32_t v) {
            for (int i = 0; i < 4; ++i) {
                b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
            }
        };
        const auto pushDouble = [&push32](Bytes& b, double v) {
            std::uint64_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            push32(b, static_cast<std::uint32_t>(bits & 0xFFFFFFFFu));
            push32(b, static_cast<std::uint32_t>(bits >> 32));
        };
        const auto appendRec = [&push16](Bytes& stream, std::uint16_t id,
                                         const Bytes& payload) {
            push16(stream, id);
            push16(stream, static_cast<std::uint16_t>(payload.size()));
            stream.insert(stream.end(), payload.begin(), payload.end());
        };
        // ShortXLUnicodeString (lenLen 1) for names; XLUnicodeString
        // (lenLen 2) for FORMAT/LABEL/STRING/SST plain strings.
        const auto encShort = [&push16](const std::string& s, bool high) {
            Bytes b;
            b.push_back(static_cast<std::uint8_t>(s.size()));
            b.push_back(high ? 1 : 0);
            for (char ch : s) {
                if (high) {
                    push16(b, static_cast<std::uint16_t>(
                                  static_cast<unsigned char>(ch)));
                } else {
                    b.push_back(static_cast<std::uint8_t>(ch));
                }
            }
            return b;
        };
        const auto encU16Str = [&push16](const std::string& s, bool high) {
            Bytes b;
            push16(b, static_cast<std::uint16_t>(s.size()));
            b.push_back(high ? 1 : 0);
            for (char ch : s) {
                if (high) {
                    push16(b, static_cast<std::uint16_t>(
                                  static_cast<unsigned char>(ch)));
                } else {
                    b.push_back(static_cast<std::uint8_t>(ch));
                }
            }
            return b;
        };
        const auto makeFont = [&push16, &encShort](std::uint16_t dy,
                                                  std::uint16_t grbit,
                                                  std::uint16_t icv,
                                                  std::uint16_t weight,
                                                  const char* name) {
            Bytes b;
            push16(b, dy);
            push16(b, grbit);
            push16(b, icv);
            push16(b, weight);
            push16(b, 0); // sss
            b.push_back(0); // uls
            b.push_back(2); // family
            b.push_back(0); // charset
            b.push_back(0); // unused
            const Bytes nm = encShort(name, true);
            b.insert(b.end(), nm.begin(), nm.end());
            return b;
        };
        const auto makeXF = [&push16, &push32](std::uint16_t fontIdx,
                                               std::uint16_t fmtIdx, bool isStyle,
                                               std::uint16_t parent, std::uint8_t alc,
                                               std::uint8_t fls, std::uint8_t icvFore,
                                               std::uint8_t icvBack) {
            Bytes b;
            push16(b, fontIdx);
            push16(b, fmtIdx);
            const std::uint16_t opt = static_cast<std::uint16_t>(
                0x0001 | (isStyle ? 0x0004 : 0) | ((parent & 0x0FFF) << 4));
            push16(b, opt);
            push16(b, alc); // alignment byte @6 + trot byte @7 (0)
            push16(b, isStyle ? 0 : 0xFC00); // indent/used word @8
            push16(b, 0); // borders @10
            push16(b, 0); // border colors @12
            push32(b, static_cast<std::uint32_t>(fls) << 26); // @14: fls bits26-31
            push16(b, static_cast<std::uint16_t>(icvFore | (icvBack << 7))); // @18
            return b;
        };
        const auto bofPayload = [&push16, &push32](std::uint16_t type) {
            Bytes b;
            push16(b, 0x0600); // BIFF8 version
            push16(b, type);
            push16(b, 8105); // build
            push16(b, 1997); // year
            push32(b, 65729); // flags
            push32(b, 1030); // lowest-version flags (16-byte BOF per spec/sample)
            return b;
        };

        // SST entries (unique strings 0..5).
        Bytes sstEntries;
        const auto appendEntry = [&sstEntries](const Bytes& e) {
            sstEntries.insert(sstEntries.end(), e.begin(), e.end());
        };
        appendEntry(encU16Str("Name", false));  // 0 compressed
        appendEntry(encU16Str("Value", false)); // 1 compressed
        appendEntry(encU16Str("Alpha", true));  // 2 unicode
        appendEntry(encU16Str("Beta", false));  // 3 compressed
        { // 4 rich "RichText": run0 font0 "Rich", run1 font1 "Text"
            Bytes e;
            push16(e, 8);
            e.push_back(0x09); // fHighByte | fRichSt
            push16(e, 2);      // cRun
            for (char ch : std::string("RichText")) {
                push16(e, static_cast<std::uint16_t>(
                              static_cast<unsigned char>(ch)));
            }
            push16(e, 0);
            push16(e, 0); // FormatRun{ich=0, ifnt=0}
            push16(e, 4);
            push16(e, 1); // FormatRun{ich=4, ifnt=1}
            appendEntry(e);
        }
        const std::string longText = std::string(40, 'x') + "TAIL";
        const std::size_t longCharStart = 8 + sstEntries.size() + 3;
        appendEntry(encU16Str(longText, true)); // 5 LONG unicode
        Bytes sstPayload;
        push32(sstPayload, 7); // cstTotal (7 references below)
        push32(sstPayload, 6); // cstUnique
        sstPayload.insert(sstPayload.end(), sstEntries.begin(), sstEntries.end());
        const std::size_t splitOff = longCharStart + 3; // mid 2nd UTF-16 char
        CHECK(splitOff < sstPayload.size());
        const Bytes sstPart1(sstPayload.begin(),
                             sstPayload.begin() + static_cast<std::ptrdiff_t>(splitOff));
        const Bytes sstPart2(sstPayload.begin() + static_cast<std::ptrdiff_t>(splitOff),
                             sstPayload.end());

        const auto buildGlobals = [&appendRec, &bofPayload, &makeFont, &makeXF,
                                   &encShort, &encU16Str, &push16, &push32,
                                   &sstPart1, &sstPart2](std::uint32_t dataOff,
                                                         std::uint32_t emptyOff) {
            Bytes g;
            appendRec(g, 0x0809, bofPayload(0x0005)); // workbook globals
            { Bytes p; push16(p, 1252); appendRec(g, 0x0042, p); } // CODEPAGE
            { Bytes p; push16(p, 0); appendRec(g, 0x0022, p); }    // DATE1904=1900
            appendRec(g, 0x0031, makeFont(220, 0x0000, 8, 400, "Calibri"));
            appendRec(g, 0x0031, makeFont(220, 0x0001, 8, 700, "Calibri"));
            { // FORMAT 164: 0.0" kg"
                Bytes p;
                push16(p, 164);
                const Bytes s = encU16Str("0.0\" kg\"", true);
                p.insert(p.end(), s.begin(), s.end());
                appendRec(g, 0x041E, p);
            }
            // Global XF order (ixfe indexes this whole list):
            // 0 style, 1 plain, 2 header(bold/solid), 3 fmt2, 4 fmt164, 5 fmt10
            appendRec(g, 0x00E0, makeXF(0, 0, true, 0xFFF, 0, 0, 0x40, 0x41));
            appendRec(g, 0x00E0, makeXF(0, 0, false, 0, 0, 0, 0x40, 0x41));
            appendRec(g, 0x00E0, makeXF(1, 2, false, 0, 0, 1, 40, 0x40));
            appendRec(g, 0x00E0, makeXF(0, 2, false, 0, 0, 0, 0x40, 0x41));
            appendRec(g, 0x00E0, makeXF(0, 164, false, 0, 0, 0, 0x40, 0x41));
            appendRec(g, 0x00E0, makeXF(0, 10, false, 0, 0, 0, 0x40, 0x41));
            const auto boundSheet = [&push32, &encShort](std::uint32_t off,
                                                         const char* name) {
                Bytes p;
                push32(p, off);
                p.push_back(0); // hsState visible
                p.push_back(0); // dt worksheet
                const Bytes s = encShort(name, false);
                p.insert(p.end(), s.begin(), s.end());
                return p;
            };
            appendRec(g, 0x0085, boundSheet(dataOff, "Data"));
            appendRec(g, 0x0085, boundSheet(emptyOff, "Empty"));
            appendRec(g, 0x00FC, sstPart1);
            appendRec(g, 0x003C, sstPart2); // mid-char split: NO options byte
            appendRec(g, 0x000A, Bytes{});
            return g;
        };

        const auto buildSheetData = [&appendRec, &bofPayload, &push16, &push32,
                                     &pushDouble, &encU16Str]() {
            Bytes s;
            appendRec(s, 0x0809, bofPayload(0x0010)); // worksheet
            { // DIMENSION (ignored by the parser; filled plausibly)
                Bytes p;
                push16(p, 0); push16(p, 5); push16(p, 0); push16(p, 4);
                push16(p, 0); push32(p, 0);
                appendRec(s, 0x0200, p);
            }
            { // COLINFO col A: width 20 chars, fUserSet (custom)
                Bytes p;
                push16(p, 0); push16(p, 0); push16(p, 20 * 256); push16(p, 1);
                push16(p, 0x0002); push16(p, 0);
                appendRec(s, 0x007D, p);
            }
            { // PAGESETUP: paper 9 (A4), options portrait|validsettings
                Bytes p;
                push16(p, 9); push16(p, 100); push16(p, 0); push16(p, 1);
                push16(p, 1); push16(p, 0x0006); push16(p, 0); push16(p, 0);
                pushDouble(p, 0.3); pushDouble(p, 0.3); push16(p, 0);
                appendRec(s, 0x00A1, p);
            }
            { // MARGIN: 4 doubles, 0.5 inch each side
                Bytes p;
                pushDouble(p, 0.5); pushDouble(p, 0.5);
                pushDouble(p, 0.5); pushDouble(p, 0.5);
                appendRec(s, 0x00B6, p);
            }
            for (std::uint16_t rw = 0; rw < 5; ++rw) { // ROW records
                Bytes p;
                push16(p, rw); push16(p, 0); push16(p, 4); push16(p, 300);
                push16(p, 0); push16(p, 0);
                p.push_back(0); // flags byte @12 (not hidden)
                p.push_back(1); // reserved3 @13
                push16(p, 1);   // ixfe word @14
                appendRec(s, 0x0208, p);
            }
            const auto prefix = [&push16](std::uint16_t row, std::uint16_t col,
                                          std::uint16_t xf) {
                Bytes p;
                push16(p, row); push16(p, col); push16(p, xf);
                return p;
            };
            const auto addLabelSST = [&appendRec, &prefix, &push32, &s](
                                         std::uint16_t r, std::uint16_t c,
                                         std::uint16_t xf, std::uint32_t idx) {
                Bytes p = prefix(r, c, xf);
                push32(p, idx);
                appendRec(s, 0x00FD, p);
            };
            const auto addNumber = [&appendRec, &prefix, &pushDouble, &s](
                                       std::uint16_t r, std::uint16_t c,
                                       std::uint16_t xf, double v) {
                Bytes p = prefix(r, c, xf);
                pushDouble(p, v);
                appendRec(s, 0x0203, p);
            };
            addLabelSST(0, 0, 2, 0); // A1 "Name" header xf
            addLabelSST(0, 1, 2, 1); // B1 "Value" header xf
            addLabelSST(1, 0, 1, 2); // A2 "Alpha" plain
            addNumber(1, 1, 3, 1234.5); // B2 fmt2
            { // C2 RK integer 42
                Bytes p = prefix(1, 2, 1);
                push32(p, (42u << 2) | 2u);
                appendRec(s, 0x027E, p);
            }
            addLabelSST(2, 0, 1, 3); // A3 "Beta"
            addNumber(2, 1, 4, 12.345); // B3 fmt164 custom
            { // C3 MULRK one entry: double 0.5, xf fmt10
                Bytes p;
                push16(p, 2); push16(p, 2);
                push16(p, 5);
                double half = 0.5;
                std::uint64_t bits = 0;
                std::memcpy(&bits, &half, sizeof(bits));
                push32(p, static_cast<std::uint32_t>(bits >> 32));
                push16(p, 2);
                appendRec(s, 0x00BD, p);
            }
            addLabelSST(2, 3, 1, 4); // D3 rich "RichText"
            { // A4 FORMULA cached numeric 2469
                Bytes p = prefix(3, 0, 1);
                pushDouble(p, 2469.0);
                push16(p, 0); push32(p, 0); push16(p, 0);
                appendRec(s, 0x0006, p);
            }
            { // B4 FORMULA string-type + STRING "FormulaText"
                Bytes p = prefix(3, 1, 1);
                const std::uint8_t res[8] = {0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
                p.insert(p.end(), res, res + 8);
                push16(p, 0); push32(p, 0); push16(p, 0);
                appendRec(s, 0x0006, p);
                appendRec(s, 0x0207, encU16Str("FormulaText", false));
            }
            { // C4 BOOLERR TRUE
                Bytes p = prefix(3, 2, 1);
                p.push_back(1); p.push_back(0);
                appendRec(s, 0x0205, p);
            }
            appendRec(s, 0x00C1, prefix(3, 3, 2)); // D4 BLANK header-styled
            addLabelSST(4, 0, 1, 2); // A5 "Alpha" (merge anchor)
            addLabelSST(4, 2, 1, 5); // C5 LONG (SST CONTINUE)
            { // MERGEDCELLS A5:B5
                Bytes p;
                push16(p, 1);
                push16(p, 4); push16(p, 4); push16(p, 0); push16(p, 1);
                appendRec(s, 0x00E5, p);
            }
            appendRec(s, 0x000A, Bytes{});
            return s;
        };

        const Bytes sheetData = buildSheetData();
        Bytes sheetEmpty;
        appendRec(sheetEmpty, 0x0809, bofPayload(0x0010));
        appendRec(sheetEmpty, 0x000A, Bytes{});
        const Bytes globalsDummy = buildGlobals(0, 0);
        const std::uint32_t dataOff =
            static_cast<std::uint32_t>(globalsDummy.size());
        const std::uint32_t emptyOff =
            dataOff + static_cast<std::uint32_t>(sheetData.size());
        const Bytes globals = buildGlobals(dataOff, emptyOff);
        CHECK(globals.size() == globalsDummy.size()); // fixed-size offsets
        Bytes workbook = globals;
        workbook.insert(workbook.end(), sheetData.begin(), sheetData.end());
        workbook.insert(workbook.end(), sheetEmpty.begin(), sheetEmpty.end());

        const Bytes xlsCfb = makeTestCfb({{"Workbook", workbook}});
        CHECK(!xlsCfb.empty());
        const std::filesystem::path tmpDir = std::filesystem::temp_directory_path();
        const std::filesystem::path xlsPath = tmpDir / "fc_xls_fixture.xls";
        CHECK(writeFileBytes(xlsPath, xlsCfb));

        XlsParser xlsParser;
        CHECK(xlsParser.format() == Format::Xls);
        Document parsedXls;
        ConversionContext xlsCtx;
        const ConvertResult xlsResult =
            xlsParser.parse(xlsPath.string(), parsedXls, xlsCtx);
        if (!xlsResult.ok) {
            std::cerr << "XlsParser synthetic parse failed: " << xlsResult.error
                      << '\n';
        }
        CHECK(xlsResult.ok);
        CHECK(parsedXls.sections.size() == 2);

        const auto findTable = [](const Section& section) -> const Table* {
            for (const Block& b : section.blocks) {
                if (std::holds_alternative<Table>(b)) {
                    return &std::get<Table>(b);
                }
            }
            return nullptr;
        };
        const Table* table = parsedXls.sections.empty()
                                 ? nullptr
                                 : findTable(parsedXls.sections[0]);
        CHECK(table != nullptr);
        if (table != nullptr) {
            CHECK(table->rows.size() == 5);
            CHECK(!table->rows.empty() && table->rows[0].size() == 4);
            const auto cellAt = [table](std::size_t r, std::size_t c)
                -> const TableCell* {
                if (r >= table->rows.size() || c >= table->rows[r].size()) {
                    return nullptr;
                }
                return &table->rows[r][c];
            };
            const TableCell* a1 = cellAt(0, 0);
            CHECK(a1 != nullptr && a1->plainText() == "Name");
            CHECK(a1 != nullptr && !a1->paragraphs.empty() &&
                  !a1->paragraphs[0].runs.empty() &&
                  a1->paragraphs[0].runs[0].style.bold);
            CHECK(a1 != nullptr && a1->fill.has_value());
            if (a1 != nullptr && a1->fill.has_value()) {
                CHECK(*a1->fill == (Color{0, 204, 255, 255})); // icv40 palette
            }
            const TableCell* b2 = cellAt(1, 1);
            CHECK(b2 != nullptr && b2->plainText() == "1234.50");
            const TableCell* c2 = cellAt(1, 2);
            CHECK(c2 != nullptr && c2->plainText() == "42");
            const TableCell* a3 = cellAt(2, 0);
            CHECK(a3 != nullptr && a3->plainText() == "Beta");
            const TableCell* b3 = cellAt(2, 1);
            CHECK(b3 != nullptr && b3->plainText() == "12.3 kg");
            const TableCell* c3 = cellAt(2, 2);
            CHECK(c3 != nullptr && c3->plainText() == "50.00%");
            const TableCell* d3 = cellAt(2, 3);
            CHECK(d3 != nullptr && d3->plainText() == "RichText");
            bool richPlain = false, richBold = false;
            if (d3 != nullptr && !d3->paragraphs.empty()) {
                for (const TextRun& run : d3->paragraphs[0].runs) {
                    if (run.text == "Rich" && !run.style.bold) richPlain = true;
                    if (run.text == "Text" && run.style.bold) richBold = true;
                }
            }
            CHECK(richPlain);
            CHECK(richBold);
            const TableCell* a4 = cellAt(3, 0);
            CHECK(a4 != nullptr && a4->plainText() == "2469");
            const TableCell* b4 = cellAt(3, 1);
            CHECK(b4 != nullptr && b4->plainText() == "FormulaText");
            const TableCell* c4 = cellAt(3, 2);
            CHECK(c4 != nullptr && c4->plainText() == "TRUE");
            const TableCell* d4 = cellAt(3, 3);
            CHECK(d4 != nullptr && d4->fill.has_value() && d4->plainText().empty());
            const TableCell* a5 = cellAt(4, 0);
            CHECK(a5 != nullptr && a5->plainText() == "Alpha" && a5->colspan == 2);
            const TableCell* c5 = cellAt(4, 1); // B5 covered/omitted, C5 next
            CHECK(c5 != nullptr && c5->plainText() == longText);
            CHECK(table->columnWidthsPt.size() == 4);
            if (table->columnWidthsPt.size() == 4) {
                CHECK(std::fabs(table->columnWidthsPt[0] - 108.75) < 0.01);
            }
        }
        if (parsedXls.sections.size() == 2) {
            CHECK(parsedXls.sections[1].blocks.empty());
            CHECK(std::fabs(parsedXls.sections[0].page.marginTopPt - 36.0) < 0.01);
            CHECK(parsedXls.sections[0].page.kind == PageKind::A4);
            CHECK(std::fabs(parsedXls.sections[0].page.widthPt - 595.28) < 0.01);
        } else {
            CHECK(false);
        }
        {
            ConverterRegistry registry;
            registerAllConverters(registry);
            CHECK(registry.canConvert(Format::Xls, Format::Text));
        }

        // Corrupt inputs: CFB without Workbook (WordDocument only), garbage.
        const std::filesystem::path noWbPath = tmpDir / "fc_xls_nowb.xls";
        CHECK(writeFileBytes(noWbPath,
                             makeTestCfb({{"WordDocument", {1, 2, 3, 4}}})));
        {
            Document corruptXls;
            const ConvertResult r = xlsParser.parse(noWbPath.string(), corruptXls, xlsCtx);
            CHECK(!r.ok);
            CHECK(r.error.find("missing Workbook stream") != std::string::npos);
        }
        const std::filesystem::path garbageXlsPath = tmpDir / "fc_xls_garbage.xls";
        CHECK(writeFileBytes(garbageXlsPath,
                             Bytes{'n', 'o', 't', ' ', 'a', 'n', ' ', 'x', 'l', 's'}));
        {
            Document corruptXls;
            const ConvertResult r =
                xlsParser.parse(garbageXlsPath.string(), corruptXls, xlsCtx);
            CHECK(!r.ok);
        }

        // Real sample (Apache POI SampleSS.xls, Apache-2.0; see
        // docs/phase4-report.md): located by walking up from the working
        // directory. Absent fixture prints SKIP and passes.
        std::filesystem::path realXlsPath;
        {
            std::filesystem::path dir = std::filesystem::current_path();
            for (int up = 0; up < 6; ++up) {
                const std::filesystem::path cand =
                    dir / "tests" / "fixtures" / "real_sample.xls";
                std::error_code ec;
                if (std::filesystem::exists(cand, ec)) {
                    realXlsPath = cand;
                    break;
                }
                if (!dir.has_parent_path() || dir.parent_path() == dir) {
                    break;
                }
                dir = dir.parent_path();
            }
        }
        if (realXlsPath.empty()) {
            std::cout << "SKIP real_sample.xls (tests/fixtures/real_sample.xls "
                         "not found)\n";
            CHECK(true);
        } else {
            Document realXls;
            const ConvertResult r = xlsParser.parse(realXlsPath.string(), realXls, xlsCtx);
            if (!r.ok) {
                std::cerr << "XlsParser real sample parse failed: " << r.error << '\n';
            }
            CHECK(r.ok);
            CHECK(realXls.sections.size() >= 1);
            CHECK(realXls.sections.size() == 3);
            const std::string realPlain = realXls.plainText();
            CHECK(realPlain.size() > 100);
            CHECK(realPlain.find("Test spreadsheet") != std::string::npos);
            std::cout << "real_sample.xls first160: "
                      << realPlain.substr(0, 160) << '\n';
            // Global-XF-indexing proof on the real file: sheet 1 row 4
            // "This one is red" uses ixfe 62 (font icv 10 = red).
            if (realXls.sections.size() == 3) {
                const Table* t0 = findTable(realXls.sections[0]);
                CHECK(t0 != nullptr && t0->rows.size() > 3 &&
                      t0->rows[3].size() > 0 &&
                      t0->rows[3][0].plainText() == "This one is red");
                if (t0 != nullptr && t0->rows.size() > 3 && t0->rows[3].size() > 0 &&
                    !t0->rows[3][0].paragraphs.empty() &&
                    !t0->rows[3][0].paragraphs[0].runs.empty()) {
                    CHECK(t0->rows[3][0].paragraphs[0].runs[0].style.color ==
                          (Color{255, 0, 0, 255}));
                } else {
                    CHECK(false);
                }
                // Sheet 2 row 4: bold blue on yellow via ixfe 63.
                const Table* t1 = findTable(realXls.sections[1]);
                CHECK(t1 != nullptr && t1->rows.size() > 3 &&
                      t1->rows[3].size() > 0 &&
                      t1->rows[3][0].fill.has_value() &&
                      !t1->rows[3][0].paragraphs.empty() &&
                      !t1->rows[3][0].paragraphs[0].runs.empty() &&
                      t1->rows[3][0].paragraphs[0].runs[0].style.bold);
            } else {
                CHECK(false);
            }
        }

        std::error_code ec;
        std::filesystem::remove(xlsPath, ec);
        std::filesystem::remove(noWbPath, ec);
        std::filesystem::remove(garbageXlsPath, ec);
    }

    std::cout << "core_smoke: " << g_checks << " checks, " << g_failures << " failures\n";
    std::cout << (g_failures == 0 ? "PASS" : "FAIL") << '\n';
    return g_failures == 0 ? 0 : 1;
}
