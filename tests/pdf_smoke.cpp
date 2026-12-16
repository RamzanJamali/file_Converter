// Phase 2B pdf_smoke: renders a Document with PdfRenderer and reopens the
// result with PDFium (validation only -- PDFium is not used by the renderer),
// checking page count and extracted text. Also renders an empty document.

#include "core/ConvertService.hpp"
#include "core/ConverterRegistry.hpp"
#include "core/DocumentModel.hpp"
#include "core/IConverter.hpp"
#include "core/Job.hpp"
#include "core/Options.hpp"
#include "core/RegisterConverters.hpp"
#include "renderers/PdfRenderer.hpp"
#ifdef FC_HAVE_IMAGE_RENDERER
#include "renderers/ImageWriter.hpp"
#endif
#ifdef FC_HAVE_OCR_TESSERACT
#include "ocr/IOcrEngine.hpp"
#include "ocr/OcrService.hpp"
#include "ocr/TesseractEngine.hpp"
#endif
#include "renderers/DocxWriter.hpp"
#include "renderers/XlsxWriter.hpp"
#ifdef FC_HAVE_PDF_PARSER
#include "parsers/PdfParser.hpp"
#endif
#ifdef FC_HAVE_SVG_PARSER
#include "parsers/SvgImageParser.hpp"
#endif
#ifdef FC_HAVE_DOCX_PARSER
#include "parsers/DocxParser.hpp"
#endif
#ifdef FC_HAVE_XLSX_PARSER
#include "parsers/XlsxParser.hpp"
#endif

#include "util/PdfiumInit.hpp"

#include <fpdf_text.h>
#include <leptonica/allheaders.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef FC_ENCRYPTED_FIXTURE_PATH
#define FC_ENCRYPTED_FIXTURE_PATH "tests/fixtures/encrypted_secret123.pdf"
#endif

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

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

TextRun makeRun(const std::string& text, double sizePt = 11.0, bool bold = false,
                const std::string& family = "Arial")
{
    TextRun run;
    run.text = text;
    run.style.fontFamily = family;
    run.style.fontSizePt = sizePt;
    run.style.bold = bold;
    return run;
}

Paragraph makePara(const std::string& text)
{
    Paragraph para;
    para.runs.push_back(makeRun(text));
    return para;
}

TableCell makeCell(const std::string& text)
{
    TableCell cell;
    cell.paragraphs.push_back(makePara(text));
    return cell;
}

// Extract all text from a PDF with PDFium (per-character
// FPDFText_GetUnicode as UTF-8). Returns false on failure. Generated
// (synthetic) characters are included as-is; validation only needs
// substring presence.
bool extractTextWithPdfium(const std::string& path, std::string& outText,
                           int& pageCount)
{
    outText.clear();
    pageCount = 0;
    ensurePdfiumInitialized();
    FPDF_DOCUMENT doc = FPDF_LoadDocument(path.c_str(), "");
    if (doc == nullptr) {
        std::cerr << "PDFium error: FPDF_LoadDocument failed (FPDF_GetLastError()="
                  << FPDF_GetLastError() << ")\n";
        return false;
    }
    bool ok = true;
    pageCount = FPDF_GetPageCount(doc);
    for (int p = 0; ok && p < pageCount; ++p) {
        FPDF_PAGE page = FPDF_LoadPage(doc, p);
        if (page == nullptr) {
            ok = false;
            break;
        }
        FPDF_TEXTPAGE textPage = FPDFText_LoadPage(page);
        if (textPage != nullptr) {
            const int charCount = FPDFText_CountChars(textPage);
            for (int i = 0; i < charCount; ++i) {
                unsigned int cp = FPDFText_GetUnicode(textPage, i);
                if (cp == 0) continue;
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                    cp = 0xFFFD;
                }
                if (cp < 0x80) {
                    outText.push_back(static_cast<char>(cp));
                } else if (cp < 0x800) {
                    outText.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    outText.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else if (cp < 0x10000) {
                    outText.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    outText.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    outText.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    outText.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                    outText.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                    outText.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    outText.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
            }
            FPDFText_ClosePage(textPage);
        }
        outText.push_back('\n');
        FPDF_ClosePage(page);
    }
    FPDF_CloseDocument(doc);
    return ok;
}

#ifdef FC_HAVE_PDF_PARSER
// ---- Phase 3E4: encrypted-PDF fixture helpers (checked-in fixture) ----
// makeEncryptedPdfFixture copies the checked-in AES-256 fixture
// (tests/fixtures/encrypted_secret123.pdf: user password "secret123",
// owner password "owner123", content "SecretText 777") to encPath.
// The source path comes from FC_ENCRYPTED_FIXTURE_PATH (set by
// CMakeLists.txt on pdf_smoke only). plainPath is unused now (kept
// for signature compatibility). Returns false when the fixture is
// unavailable, which the 3E4 checks below treat as "skip".
bool makeEncryptedPdfFixture(const std::string& plainPath, const std::string& encPath)
{
    (void)plainPath;
    std::error_code ec;
    const std::filesystem::path src(FC_ENCRYPTED_FIXTURE_PATH);
    if (!std::filesystem::is_regular_file(src, ec)) {
        std::cerr << "encrypted fixture source not found: " << src << '\n';
        return false;
    }
    std::filesystem::copy_file(src, encPath,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        std::cerr << "encrypted fixture copy failed: " << ec.message() << '\n';
        return false;
    }
    return std::filesystem::is_regular_file(encPath, ec) &&
           std::filesystem::file_size(encPath, ec) > 0;
}

// Reopen semantics: no password must fail with FPDF_ERR_PASSWORD and
// "secret123" must open.
bool checkEncryptedPdfFixture(const std::string& encPath)
{
    ensurePdfiumInitialized();
    FPDF_DOCUMENT doc = FPDF_LoadDocument(encPath.c_str(), "");
    const bool needsPassword = doc == nullptr && FPDF_GetLastError() == FPDF_ERR_PASSWORD;
    if (doc != nullptr) {
        FPDF_CloseDocument(doc);
        return false;
    }
    doc = FPDF_LoadDocument(encPath.c_str(), "secret123");
    const bool opened = doc != nullptr;
    if (doc != nullptr) FPDF_CloseDocument(doc);
    return needsPassword && opened;
}
#endif // FC_HAVE_PDF_PARSER

std::string readHead(const std::string& path, std::size_t n)
{
    std::ifstream in(path, std::ios::binary);
    std::string out(n, '\0');
    if (!in) return std::string();
    in.read(out.data(), static_cast<std::streamsize>(n));
    out.resize(static_cast<std::size_t>(in.gcount()));
    return out;
}

} // namespace

int main()
{
    std::error_code ec;
    const std::filesystem::path tmpDir = std::filesystem::temp_directory_path(ec);
    const std::string pdfPath = (tmpDir / "fc_pdf_smoke.pdf").string();
    const std::string emptyPdfPath = (tmpDir / "fc_pdf_smoke_empty.pdf").string();
    std::filesystem::remove(pdfPath, ec);
    std::filesystem::remove(emptyPdfPath, ec);

    PdfRenderer renderer;
    CHECK(renderer.format() == Format::Pdf);
    ConversionOptions opts; // defaults: A4
    ConversionContext ctx;

    // ---- build the smoke document ----
    Document doc;
    doc.title = "PDF Smoke";
    doc.author = "Phase 2B";
    Section section;
    section.page = PageSetup{}; // A4 defaults

    {
        Paragraph heading;
        heading.headingLevel = 1;
        heading.spaceBeforePt = 6;
        heading.spaceAfterPt = 6;
        heading.runs.push_back(makeRun("Smoke Heading", 14.0, true));
        section.blocks.push_back(std::move(heading));
    }
    {
        Paragraph body;
        body.spaceAfterPt = 6;
        body.runs.push_back(makeRun("Hello "));
        body.runs.push_back(makeRun("w\xC3\xB6rld caf\xC3\xA9 ", 11.0, true)); // wörld café
        body.runs.push_back(makeRun("lambda \xCE\xBB and Chinese \xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95 end.")); // lambda λ ... 中文测试
        section.blocks.push_back(std::move(body));
    }
    {
        // Long paragraph (~120 words repeated) to force a second page.
        const std::string sentence =
            "The quick brown fox jumps over the lazy dog while the PDF renderer "
            "shapes each glyph with HarfBuzz and embeds the full font file. ";
        std::string longText;
        for (int i = 0; i < 40; ++i) longText += sentence;
        Paragraph para = makePara(longText);
        para.spaceAfterPt = 6;
        section.blocks.push_back(std::move(para));
    }
    {
        Paragraph b1 = makePara("First bullet item");
        b1.listKind = ListKind::Bullet;
        section.blocks.push_back(std::move(b1));
        Paragraph b2 = makePara("Second bullet item");
        b2.listKind = ListKind::Bullet;
        section.blocks.push_back(std::move(b2));
    }
    {
        Paragraph n1 = makePara("First numbered item");
        n1.listKind = ListKind::Numbered;
        section.blocks.push_back(std::move(n1));
        Paragraph n2 = makePara("Second numbered item");
        n2.listKind = ListKind::Numbered;
        section.blocks.push_back(std::move(n2));
    }
    {
        Table table;
        table.hasHeaderRow = true;
        TableCell h1 = makeCell("Name");
        h1.fill = Color{220, 220, 220, 255};
        TableCell h2 = makeCell("Value");
        h2.fill = Color{220, 220, 220, 255};
        table.rows.push_back({h1, h2});
        table.rows.push_back({makeCell("Alpha"), makeCell("42")});
        section.blocks.push_back(std::move(table));
    }
    {
        // 16x16 grey JPEG via Leptonica.
        Pix* pix = pixCreate(16, 16, 8);
        CHECK(pix != nullptr);
        if (pix != nullptr) {
            pixSetAllGray(pix, 200);
            std::uint8_t* data = nullptr;
            std::size_t size = 0;
            const l_ok rc = pixWriteMemJpeg(&data, &size, pix, 90, 0);
            CHECK(rc == 0 && data != nullptr && size > 0);
            ImageBlock image;
            if (data != nullptr) {
                image.bytes.assign(data, data + size);
                std::free(data);
            }
            pixDestroy(&pix);
            image.mimeType = "image/jpeg";
            image.widthPt = 100;
            image.heightPt = 100;
            CHECK(!image.bytes.empty());
            section.blocks.push_back(std::move(image));
        }
    }
    doc.sections.push_back(std::move(section));

    // ---- render ----
    const ConvertResult result = renderer.render(doc, pdfPath, opts, ctx);
    if (!result.ok) std::cerr << "render failed: " << result.error << '\n';
    CHECK(result.ok);

    std::uintmax_t fileSize = 0;
    CHECK(std::filesystem::exists(pdfPath));
    if (std::filesystem::exists(pdfPath)) {
        fileSize = std::filesystem::file_size(pdfPath, ec);
    }
    std::cout << "pdf_smoke output: " << pdfPath << " size=" << fileSize << '\n';
    CHECK(fileSize > 50000); // full Arial (+bold) embedding => well over 50 KB
    CHECK(readHead(pdfPath, 4) == "%PDF");

    // ---- PDFium validation ----
    std::string extracted;
    int pageCount = 0;
    const bool pdfiumOk = extractTextWithPdfium(pdfPath, extracted, pageCount);
    CHECK(pdfiumOk);
    std::cout << "PDFium pages=" << pageCount << " extractedBytes=" << extracted.size() << '\n';
    CHECK(pageCount >= 2);
    CHECK(extracted.find("Smoke Heading") != std::string::npos);
    CHECK(extracted.find("w") != std::string::npos);
    CHECK(extracted.find("lambda") != std::string::npos);
    CHECK(extracted.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos); // 中文
    CHECK(extracted.find("Alpha") != std::string::npos);
    CHECK(extracted.find("42") != std::string::npos);

    // ---- empty document: one blank page ----
    {
        Document emptyDoc;
        emptyDoc.title = "Empty";
        Section emptySection;
        emptyDoc.sections.push_back(std::move(emptySection));
        const ConvertResult emptyResult = renderer.render(emptyDoc, emptyPdfPath, opts, ctx);
        if (!emptyResult.ok) std::cerr << "empty render failed: " << emptyResult.error << '\n';
        CHECK(emptyResult.ok);
        std::string emptyText;
        int emptyPages = 0;
        CHECK(extractTextWithPdfium(emptyPdfPath, emptyText, emptyPages));
        std::cout << "PDFium empty pages=" << emptyPages << '\n';
        CHECK(emptyPages == 1);
    }

    // ---- Phase 2C2 end-to-end wiring ----
    // registerAllConverters() + ConvertService: real parsers
    // (Text/Markdown/Image) -> PdfRenderer, validated with PDFium.
    // In this target FC_HAVE_PDF_RENDERER is defined (see CMakeLists);
    // the image-parser checks additionally need FC_HAVE_IMAGE_PARSER
    // (defined for pdf_smoke only when TIFF::TIFF exists).
    {
        ConverterRegistry reg;
        registerAllConverters(reg);
        CHECK(reg.canConvert(Format::Text, Format::Pdf));
        CHECK(reg.canConvert(Format::Markdown, Format::Pdf));
        CHECK(reg.canConvert(Format::Pdf, Format::Text));      // Phase 3B1 writers
        CHECK(reg.canConvert(Format::Pdf, Format::Markdown));  // Phase 3B1 writers
        CHECK(reg.canConvert(Format::Pdf, Format::Docx));      // Phase 3B2 DocxWriter
        CHECK(reg.canConvert(Format::Pdf, Format::Xlsx));      // Phase 3B3 XlsxWriter
#ifdef FC_HAVE_IMAGE_PARSER
        CHECK(reg.canConvert(Format::Png, Format::Pdf));
        CHECK(reg.canConvert(Format::Jpeg, Format::Pdf));
#endif
#ifdef FC_HAVE_PDF_PARSER
        CHECK(reg.canConvert(Format::Pdf, Format::Pdf)); // Phase 3A: PdfParser + PdfRenderer
#else
        CHECK(!reg.canConvert(Format::Pdf, Format::Pdf)); // no PDF parser yet
#endif
#ifdef FC_HAVE_DOCX_PARSER
        CHECK(reg.canConvert(Format::Docx, Format::Pdf)); // Phase 2D parser
#else
        CHECK(!reg.canConvert(Format::Docx, Format::Pdf)); // no Docx parser yet
#endif

        const ConversionContext e2eCtx;

        // Text -> PDF
        const std::string txtPath = (tmpDir / "fc2c2_e2e.txt").string();
        const std::string txtPdfPath = (tmpDir / "fc2c2_e2e_txt.pdf").string();
        {
            std::ofstream out(txtPath, std::ios::binary);
            out << "End to end wiring works 12345.\n";
        }
        ConversionJob txtJob;
        txtJob.inputPath = txtPath;
        txtJob.outputPath = txtPdfPath;
        txtJob.inputFormat = Format::Text;
        txtJob.outputFormat = Format::Pdf;
        const ConvertResult txtResult = convertFile(reg, txtJob, e2eCtx);
        if (!txtResult.ok) std::cerr << "txt->pdf failed: " << txtResult.error << '\n';
        CHECK(txtResult.ok);
        CHECK(txtJob.status == JobStatus::Succeeded);
        std::uintmax_t txtPdfSize = 0;
        CHECK(std::filesystem::exists(txtPdfPath));
        if (std::filesystem::exists(txtPdfPath) && !ec) {
            txtPdfSize = std::filesystem::file_size(txtPdfPath, ec);
        }
        std::cout << "e2e txt->pdf: " << txtPdfPath << " size=" << txtPdfSize << '\n';
        CHECK(txtPdfSize > 20000); // font embed
        CHECK(readHead(txtPdfPath, 4) == "%PDF");
        std::string txtExtracted;
        int txtPages = 0;
        CHECK(extractTextWithPdfium(txtPdfPath, txtExtracted, txtPages));
        std::cout << "e2e txt PDFium pages=" << txtPages << '\n';
        CHECK(txtPages >= 1);
        CHECK(txtExtracted.find("12345") != std::string::npos);

        // Markdown -> PDF
        const std::string mdPath = (tmpDir / "fc2c2_e2e.md").string();
        const std::string mdPdfPath = (tmpDir / "fc2c2_e2e_md.pdf").string();
        {
            std::ofstream out(mdPath, std::ios::binary);
            out << "# E2E Head\n\nBody **bold** text.\n";
        }
        ConversionJob mdJob;
        mdJob.inputPath = mdPath;
        mdJob.outputPath = mdPdfPath;
        mdJob.inputFormat = Format::Markdown;
        mdJob.outputFormat = Format::Pdf;
        const ConvertResult mdResult = convertFile(reg, mdJob, e2eCtx);
        if (!mdResult.ok) std::cerr << "md->pdf failed: " << mdResult.error << '\n';
        CHECK(mdResult.ok);
        CHECK(std::filesystem::exists(mdPdfPath));
        std::string mdExtracted;
        int mdPages = 0;
        CHECK(extractTextWithPdfium(mdPdfPath, mdExtracted, mdPages));
        CHECK(mdPages >= 1);

#ifdef FC_HAVE_IMAGE_PARSER
        // PNG -> PDF (16x8 pix via Leptonica, as in core_smoke image tests)
        const std::string pngPath = (tmpDir / "fc2c2_e2e.png").string();
        const std::string pngPdfPath = (tmpDir / "fc2c2_e2e_png.pdf").string();
        {
            Pix* pix = pixCreate(16, 8, 32);
            bool wrote = false;
            if (pix != nullptr) {
                const l_uint32 val = (200u << 24) | (30u << 16) | (30u << 8) | 255u;
                for (int y = 0; y < 8; ++y) {
                    for (int x = 0; x < 16; ++x) {
                        pixSetPixel(pix, x, y, val);
                    }
                }
                std::uint8_t* data = nullptr;
                std::size_t size = 0;
                const l_ok rc = pixWriteMemPng(&data, &size, pix, 0.0f);
                wrote = (rc == 0 && data != nullptr && size > 0);
                if (wrote) {
                    std::ofstream out(pngPath, std::ios::binary);
                    out.write(reinterpret_cast<const char*>(data),
                              static_cast<std::streamsize>(size));
                    wrote = out.good();
                }
                if (data != nullptr) std::free(data);
                pixDestroy(&pix);
            }
            CHECK(wrote);
        }
        ConversionJob pngJob;
        pngJob.inputPath = pngPath;
        pngJob.outputPath = pngPdfPath;
        pngJob.inputFormat = Format::Png;
        pngJob.outputFormat = Format::Pdf;
        const ConvertResult pngResult = convertFile(reg, pngJob, e2eCtx);
        if (!pngResult.ok) std::cerr << "png->pdf failed: " << pngResult.error << '\n';
        CHECK(pngResult.ok);
        CHECK(std::filesystem::exists(pngPdfPath));
        std::uintmax_t pngPdfSize = 0;
        if (std::filesystem::exists(pngPdfPath)) {
            pngPdfSize = std::filesystem::file_size(pngPdfPath, ec);
        }
        std::cout << "e2e png->pdf: " << pngPdfPath << " size=" << pngPdfSize << '\n';
        CHECK(pngPdfSize > 0);
        std::filesystem::remove(pngPath, ec);
        std::filesystem::remove(pngPdfPath, ec);
#endif

        std::filesystem::remove(txtPath, ec);
        std::filesystem::remove(txtPdfPath, ec);
        std::filesystem::remove(mdPath, ec);
        std::filesystem::remove(mdPdfPath, ec);
    }

#ifdef FC_HAVE_PDF_PARSER
    // ---- Phase 3A: PdfParser (PDFium text extraction -> Document) round-trip ----
    // Dedicated document rendered with PdfRenderer, then parsed back with
    // PdfParser. Heading/bold/list/table checks are hard CHECKs: a
    // failure here means the heuristic genuinely failed (see
    // docs/phase3-report.md), not a weakened assertion.
    {
        const std::string roundtripPdfPath = (tmpDir / "fc_pdf_parse_roundtrip.pdf").string();
        std::filesystem::remove(roundtripPdfPath, ec);

        Document rtDoc;
        rtDoc.title = "Parse Roundtrip";
        rtDoc.author = "Lead";
        Section rtSection;
        rtSection.page = PageSetup{}; // A4 defaults
        {
            Paragraph heading;
            heading.headingLevel = 1;
            heading.spaceBeforePt = 6;
            heading.spaceAfterPt = 6;
            heading.runs.push_back(makeRun("Smoke Heading", 14.0, true)); // renders 28pt
            rtSection.blocks.push_back(std::move(heading));
        }
        {
            Paragraph body;
            body.spaceAfterPt = 6;
            body.runs.push_back(makeRun("Hello "));
            body.runs.push_back(makeRun("boldword", 11.0, true));
            body.runs.push_back(makeRun(" plain \xCE\xBB \xE4\xB8\xAD\xE6\x96\x87 end.")); // λ 中文
            rtSection.blocks.push_back(std::move(body));
        }
        {
            Paragraph b1 = makePara("BulletItemOne");
            b1.listKind = ListKind::Bullet;
            rtSection.blocks.push_back(std::move(b1));
            Paragraph b2 = makePara("BulletItemTwo");
            b2.listKind = ListKind::Bullet;
            rtSection.blocks.push_back(std::move(b2));
        }
        {
            Paragraph n1 = makePara("NumberedItemOne");
            n1.listKind = ListKind::Numbered;
            rtSection.blocks.push_back(std::move(n1));
        }
        {
            Table table;
            table.hasHeaderRow = true;
            TableCell h1 = makeCell("Name");
            h1.fill = Color{220, 220, 220, 255};
            TableCell h2 = makeCell("Value");
            h2.fill = Color{220, 220, 220, 255};
            table.rows.push_back({h1, h2});
            table.rows.push_back({makeCell("Alpha"), makeCell("42")});
            rtSection.blocks.push_back(std::move(table));
        }
        {
            // Long paragraph (~120 words repeated) to force a second page.
            const std::string sentence =
                "The quick brown fox jumps over the lazy dog while the PDF renderer "
                "shapes each glyph with HarfBuzz and embeds the full font file. ";
            std::string longText;
            for (int i = 0; i < 40; ++i) longText += sentence;
            Paragraph para = makePara(longText);
            para.spaceAfterPt = 6;
            rtSection.blocks.push_back(std::move(para));
        }
        rtDoc.sections.push_back(std::move(rtSection));

        const ConvertResult rtRender = renderer.render(rtDoc, roundtripPdfPath, opts, ctx);
        if (!rtRender.ok) std::cerr << "roundtrip render failed: " << rtRender.error << '\n';
        CHECK(rtRender.ok);

        PdfParser pdfParser;
        CHECK(pdfParser.format() == Format::Pdf);
        Document parsed;
        const ConvertResult parseResult = pdfParser.parse(roundtripPdfPath, parsed, ctx);
        if (!parseResult.ok) std::cerr << "PdfParser failed: " << parseResult.error << '\n';
        CHECK(parseResult.ok);
        CHECK(parsed.title.find("Parse Roundtrip") != std::string::npos);
        std::cout << "PdfParser roundtrip: sections=" << parsed.sections.size()
                  << " plainTextBytes=" << parsed.plainText().size() << '\n';
        CHECK(parsed.sections.size() >= 2); // one section per PDF page

        bool foundHeading = false;
        bool foundBold = false;
        bool foundBullet = false;
        bool foundNumbered = false;
        bool foundTable = false;
        for (const Section& parsedSection : parsed.sections) {
            for (const Block& block : parsedSection.blocks) {
                if (std::holds_alternative<Paragraph>(block)) {
                    const Paragraph& para = std::get<Paragraph>(block);
                    const std::string text = para.plainText();
                    if (para.headingLevel >= 1 &&
                        text.find("Smoke Heading") != std::string::npos) {
                        foundHeading = true;
                    }
                    if (para.listKind == ListKind::Bullet &&
                        text.find("BulletItemOne") != std::string::npos) {
                        foundBullet = true;
                    }
                    if (para.listKind == ListKind::Numbered &&
                        text.find("NumberedItemOne") != std::string::npos) {
                        foundNumbered = true;
                    }
                    for (const TextRun& run : para.runs) {
                        if (run.style.bold &&
                            run.text.find("boldword") != std::string::npos) {
                            foundBold = true;
                        }
                    }
                } else if (std::holds_alternative<Table>(block)) {
                    const Table& table = std::get<Table>(block);
                    bool hasAlpha = false;
                    bool has42 = false;
                    for (const auto& row : table.rows) {
                        for (const TableCell& cell : row) {
                            if (cell.plainText() == "Alpha") hasAlpha = true;
                            if (cell.plainText() == "42") has42 = true;
                        }
                    }
                    if (hasAlpha && has42) foundTable = true;
                }
            }
        }
        CHECK(foundHeading);
        CHECK(foundBold);
        const std::string rtText = parsed.plainText();
        CHECK(rtText.find("\xCE\xBB") != std::string::npos);         // λ
        CHECK(rtText.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos); // 中文
        CHECK(rtText.find("Alpha") != std::string::npos);
        CHECK(foundBullet);
        CHECK(foundNumbered);
        CHECK(foundTable);

        // Pdf -> Pdf end to end through the registry (parser + renderer).
        {
            ConverterRegistry reg2;
            registerAllConverters(reg2);
            CHECK(reg2.canConvert(Format::Pdf, Format::Pdf));
            const std::string pdfPdfPath = (tmpDir / "fc_pdf_parse_roundtrip2.pdf").string();
            ConversionJob job;
            job.inputPath = roundtripPdfPath;
            job.outputPath = pdfPdfPath;
            job.inputFormat = Format::Pdf;
            job.outputFormat = Format::Pdf;
            const ConvertResult e2eResult = convertFile(reg2, job, ConversionContext{});
            if (!e2eResult.ok) std::cerr << "pdf->pdf failed: " << e2eResult.error << '\n';
            CHECK(e2eResult.ok);
            std::string exText;
            int exPages = 0;
            CHECK(extractTextWithPdfium(pdfPdfPath, exText, exPages));
            CHECK(exText.find("Smoke Heading") != std::string::npos);
            std::filesystem::remove(pdfPdfPath, ec);
        }

        // Image-only PDF: one JPEG, no text. The parsed page must carry an
        // ImageBlock (page render, Phase 3A) and no phantom text.
        {
            Document imgDoc;
            Section imgSection;
            imgSection.page = PageSetup{};
            Pix* pix = pixCreate(16, 16, 32);
            CHECK(pix != nullptr);
            if (pix != nullptr) {
                const l_uint32 val = (200u << 24) | (30u << 16) | (30u << 8) | 255u;
                for (int y = 0; y < 16; ++y) {
                    for (int x = 0; x < 16; ++x) {
                        pixSetPixel(pix, x, y, val);
                    }
                }
                std::uint8_t* data = nullptr;
                std::size_t size = 0;
                const l_ok rc = pixWriteMemJpeg(&data, &size, pix, 90, 0);
                CHECK(rc == 0 && data != nullptr && size > 0);
                ImageBlock image;
                if (data != nullptr) {
                    image.bytes.assign(data, data + size);
                    std::free(data);
                }
                pixDestroy(&pix);
                image.mimeType = "image/jpeg";
                image.widthPt = 200;
                image.heightPt = 200;
                imgSection.blocks.push_back(std::move(image));
            }
            imgDoc.sections.push_back(std::move(imgSection));

            const std::string imgPdfPath = (tmpDir / "fc_pdf_parse_imageonly.pdf").string();
            const ConvertResult imgRender = renderer.render(imgDoc, imgPdfPath, opts, ctx);
            if (!imgRender.ok) std::cerr << "image-only render failed: " << imgRender.error << '\n';
            CHECK(imgRender.ok);

            Document imgParsed;
            const ConvertResult imgParse = pdfParser.parse(imgPdfPath, imgParsed, ctx);
            if (!imgParse.ok) std::cerr << "image-only parse failed: " << imgParse.error << '\n';
            CHECK(imgParse.ok);
            bool anyImage = false;
            bool anyTextPara = false;
            for (const Section& parsedSection : imgParsed.sections) {
                for (const Block& block : parsedSection.blocks) {
                    if (std::holds_alternative<ImageBlock>(block)) {
                        anyImage = true;
                    } else if (std::holds_alternative<Paragraph>(block) &&
                               !std::get<Paragraph>(block).plainText().empty()) {
                        anyTextPara = true;
                    }
                }
            }
            CHECK(anyImage);
            CHECK(!anyTextPara);
            CHECK(imgParsed.plainText().find("Smoke") == std::string::npos);
            std::filesystem::remove(imgPdfPath, ec);
        }

        // Corrupt input must fail cleanly.
        {
            const std::string corruptPath = (tmpDir / "fc_pdf_corrupt.pdf").string();
            {
                std::ofstream out(corruptPath, std::ios::binary);
                out << "this is not a pdf at all, just garbage bytes........";
            }
            Document corruptDoc;
            const ConvertResult corruptResult = pdfParser.parse(corruptPath, corruptDoc, ctx);
            std::cout << "corrupt parse error: " << corruptResult.error << '\n';
            CHECK(!corruptResult.ok);
            std::filesystem::remove(corruptPath, ec);
        }

        std::filesystem::remove(roundtripPdfPath, ec);
    }
#endif

#ifdef FC_HAVE_DOCX_PARSER
    // ---- Phase 3B2: DocxWriter (Document -> .docx) round-trip ----
    // Tiny heading document written by DocxWriter and reparsed with
    // DocxParser (compiled into pdf_smoke under FC_HAVE_DOCX_PARSER).
    {
        Document docxDoc;
        docxDoc.title = "Docx Smoke";
        Section docxSection;
        {
            Paragraph heading;
            heading.headingLevel = 1;
            heading.runs.push_back(makeRun("Smoke Heading", 14.0, true));
            docxSection.blocks.push_back(std::move(heading));
        }
        docxSection.blocks.push_back(makePara("Docx body text"));
        docxDoc.sections.push_back(std::move(docxSection));

        DocxWriter docxWriter;
        CHECK(docxWriter.format() == Format::Docx);
        const std::string docxPath = (tmpDir / "fc3b2_smoke.docx").string();
        std::filesystem::remove(docxPath, ec);
        const ConvertResult docxResult = docxWriter.render(docxDoc, docxPath, opts, ctx);
        if (!docxResult.ok) std::cerr << "DocxWriter failed: " << docxResult.error << '\n';
        CHECK(docxResult.ok);

        DocxParser docxParser;
        Document docxParsed;
        const ConvertResult docxParse = docxParser.parse(docxPath, docxParsed, ctx);
        if (!docxParse.ok) std::cerr << "DocxParser failed: " << docxParse.error << '\n';
        CHECK(docxParse.ok);
        bool docxHeadingFound = false;
        for (const Section& parsedSection : docxParsed.sections) {
            for (const Block& block : parsedSection.blocks) {
                if (const Paragraph* para = std::get_if<Paragraph>(&block)) {
                    if (para->headingLevel >= 1 &&
                        para->plainText().find("Smoke Heading") != std::string::npos) {
                        docxHeadingFound = true;
                    }
                }
            }
        }
        CHECK(docxHeadingFound);
        std::filesystem::remove(docxPath, ec);
    }
#endif

#ifdef FC_HAVE_XLSX_PARSER
    // ---- Phase 3B3: XlsxWriter (Document -> .xlsx) round-trip ----
    // Tiny heading document written by XlsxWriter and reparsed with
    // XlsxParser (compiled into pdf_smoke under FC_HAVE_XLSX_PARSER).
    {
        Document xlsxDoc;
        xlsxDoc.title = "Xlsx Smoke";
        Section xlsxSection;
        {
            Paragraph heading;
            heading.headingLevel = 1;
            heading.runs.push_back(makeRun("SheetText", 14.0, true));
            xlsxSection.blocks.push_back(std::move(heading));
        }
        xlsxDoc.sections.push_back(std::move(xlsxSection));

        XlsxWriter xlsxWriter;
        CHECK(xlsxWriter.format() == Format::Xlsx);
        const std::string xlsxPath = (tmpDir / "fc3b3_smoke.xlsx").string();
        std::filesystem::remove(xlsxPath, ec);
        const ConvertResult xlsxResult = xlsxWriter.render(xlsxDoc, xlsxPath, opts, ctx);
        if (!xlsxResult.ok) std::cerr << "XlsxWriter failed: " << xlsxResult.error << '\n';
        CHECK(xlsxResult.ok);

        XlsxParser xlsxParser;
        Document xlsxParsed;
        const ConvertResult xlsxParse = xlsxParser.parse(xlsxPath, xlsxParsed, ctx);
        if (!xlsxParse.ok) std::cerr << "XlsxParser failed: " << xlsxParse.error << '\n';
        CHECK(xlsxParse.ok);
        CHECK(xlsxParsed.plainText().find("SheetText") != std::string::npos);
        std::filesystem::remove(xlsxPath, ec);
    }
#endif

#ifdef FC_HAVE_IMAGE_RENDERER
    // ---- Phase 3B4: ImageWriter (Document -> PNG/JPEG pages) ----
    // Dedicated 2-page A4 document rendered through the PdfRenderer
    // intermediate and rasterized by PDFium at 72 dpi (1pt = 1px).
    {
        Document imgwDoc;
        imgwDoc.title = "ImageWriter Smoke";
        Section imgwSection;
        imgwSection.page = PageSetup{}; // A4 defaults
        {
            Paragraph heading;
            heading.headingLevel = 1;
            heading.spaceBeforePt = 6;
            heading.spaceAfterPt = 6;
            heading.runs.push_back(makeRun("Raster Page One", 14.0, true));
            imgwSection.blocks.push_back(std::move(heading));
        }
        {
            // Long paragraph (~60 repeats) to force a second page.
            const std::string sentence =
                "The quick brown fox jumps over the lazy dog while the PDF renderer "
                "shapes each glyph with HarfBuzz and embeds the full font file. ";
            std::string longText;
            for (int i = 0; i < 60; ++i) longText += sentence;
            Paragraph para = makePara(longText);
            para.spaceAfterPt = 6;
            imgwSection.blocks.push_back(std::move(para));
        }
        imgwDoc.sections.push_back(std::move(imgwSection));

        ConversionOptions imgOpts = opts;
        imgOpts.image.dpi = 72; // 1pt = 1px: A4 -> 595x842
        imgOpts.image.quality = 85;

        // ---- PNG ----
        const std::string pngMain = (tmpDir / "fc_imgw_main.png").string();
        const std::string pngPage2 = (tmpDir / "fc_imgw_main_p2.png").string();
        const std::string pngPage3 = (tmpDir / "fc_imgw_main_p3.png").string();
        std::filesystem::remove(pngMain, ec);
        std::filesystem::remove(pngPage2, ec);
        std::filesystem::remove(pngPage3, ec);

        ImageWriter pngWriter(Format::Png);
        CHECK(pngWriter.format() == Format::Png);
        const ConvertResult pngResult =
            pngWriter.render(imgwDoc, pngMain, imgOpts, ctx);
        if (!pngResult.ok) std::cerr << "ImageWriter PNG failed: " << pngResult.error << '\n';
        CHECK(pngResult.ok);

        std::uintmax_t pngSize = 0;
        CHECK(std::filesystem::exists(pngMain));
        if (std::filesystem::exists(pngMain)) pngSize = std::filesystem::file_size(pngMain, ec);
        std::cout << "ImageWriter PNG page1: " << pngMain << " size=" << pngSize << '\n';
        CHECK(pngSize > 5000);

        std::uintmax_t pngSize2 = 0;
        CHECK(std::filesystem::exists(pngPage2));
        if (std::filesystem::exists(pngPage2)) pngSize2 = std::filesystem::file_size(pngPage2, ec);
        std::cout << "ImageWriter PNG page2: " << pngPage2 << " size=" << pngSize2 << '\n';
        CHECK(pngSize2 > 1000);

        Pix* pngPix = pixRead(pngMain.c_str());
        CHECK(pngPix != nullptr);
        if (pngPix != nullptr) {
            const int pngW = pixGetWidth(pngPix);
            const int pngH = pixGetHeight(pngPix);
            std::cout << "ImageWriter PNG page1 dims=" << pngW << "x" << pngH << '\n';
            CHECK(pngW > 500);
            CHECK(pngH > 700);
            pixDestroy(&pngPix);
        }
        Pix* pngPix2 = pixRead(pngPage2.c_str());
        CHECK(pngPix2 != nullptr);
        if (pngPix2 != nullptr) {
            const int pngW2 = pixGetWidth(pngPix2);
            const int pngH2 = pixGetHeight(pngPix2);
            std::cout << "ImageWriter PNG page2 dims=" << pngW2 << "x" << pngH2 << '\n';
            CHECK(pngW2 > 0);
            CHECK(pngH2 > 0);
            pixDestroy(&pngPix2);
        }

        // ---- JPEG (Leptonica encode path) ----
        const std::string jpgMain = (tmpDir / "fc_imgw_main.jpg").string();
        const std::string jpgPage2 = (tmpDir / "fc_imgw_main_p2.jpg").string();
        const std::string jpgPage3 = (tmpDir / "fc_imgw_main_p3.jpg").string();
        std::filesystem::remove(jpgMain, ec);
        std::filesystem::remove(jpgPage2, ec);
        std::filesystem::remove(jpgPage3, ec);

        ImageWriter jpgWriter(Format::Jpeg);
        CHECK(jpgWriter.format() == Format::Jpeg);
        const ConvertResult jpgResult =
            jpgWriter.render(imgwDoc, jpgMain, imgOpts, ctx);
        if (!jpgResult.ok) std::cerr << "ImageWriter JPEG failed: " << jpgResult.error << '\n';
        CHECK(jpgResult.ok);

        std::uintmax_t jpgSize = 0;
        CHECK(std::filesystem::exists(jpgMain));
        if (std::filesystem::exists(jpgMain)) jpgSize = std::filesystem::file_size(jpgMain, ec);
        std::cout << "ImageWriter JPEG page1: " << jpgMain << " size=" << jpgSize << '\n';
        CHECK(jpgSize > 0);
        const std::string jpgHead = readHead(jpgMain, 2);
        CHECK(jpgHead.size() == 2 &&
              static_cast<unsigned char>(jpgHead[0]) == 0xFF &&
              static_cast<unsigned char>(jpgHead[1]) == 0xD8);
        Pix* jpgPix = pixRead(jpgMain.c_str());
        CHECK(jpgPix != nullptr);
        if (jpgPix != nullptr) {
            const int jpgW = pixGetWidth(jpgPix);
            const int jpgH = pixGetHeight(jpgPix);
            std::cout << "ImageWriter JPEG page1 dims=" << jpgW << "x" << jpgH << '\n';
            CHECK(jpgW > 0);
            CHECK(jpgH > 0);
            pixDestroy(&jpgPix);
        }

        // ---- Registry: Pdf/Text -> Png/Jpeg, and the ImageParser
        // back-parse closes the loop on the PNG written above. ----
        {
            ConverterRegistry imgwReg;
            registerAllConverters(imgwReg);
            CHECK(imgwReg.canConvert(Format::Pdf, Format::Png));
            CHECK(imgwReg.canConvert(Format::Text, Format::Jpeg));
#ifdef FC_HAVE_IMAGE_PARSER
            IParser* pngParser = imgwReg.findParser(Format::Png);
            CHECK(pngParser != nullptr);
            if (pngParser != nullptr) {
                Document imgParsed;
                const ConvertResult backParse =
                    pngParser->parse(pngMain, imgParsed, ctx);
                if (!backParse.ok) {
                    std::cerr << "ImageParser back-parse failed: " << backParse.error << '\n';
                }
                CHECK(backParse.ok);
                int imageBlocks = 0;
                for (const Section& parsedSection : imgParsed.sections) {
                    for (const Block& block : parsedSection.blocks) {
                        if (std::holds_alternative<ImageBlock>(block)) ++imageBlocks;
                    }
                }
                std::cout << "ImageWriter PNG back-parse ImageBlocks=" << imageBlocks << '\n';
                CHECK(imageBlocks == 1);
            }
#endif
        }

        // ---- Empty document: one blank page, no _p2 file ----
        {
            const std::string emptyPng = (tmpDir / "fc_imgw_empty.png").string();
            const std::string emptyPng2 = (tmpDir / "fc_imgw_empty_p2.png").string();
            std::filesystem::remove(emptyPng, ec);
            std::filesystem::remove(emptyPng2, ec);
            Document emptyDoc;
            const ConvertResult emptyResult =
                pngWriter.render(emptyDoc, emptyPng, imgOpts, ctx);
            if (!emptyResult.ok) std::cerr << "ImageWriter empty failed: " << emptyResult.error << '\n';
            CHECK(emptyResult.ok);
            CHECK(std::filesystem::exists(emptyPng));
            CHECK(!std::filesystem::exists(emptyPng2));
            std::filesystem::remove(emptyPng, ec);
            std::filesystem::remove(emptyPng2, ec);
        }

        std::filesystem::remove(pngMain, ec);
        std::filesystem::remove(pngPage2, ec);
        std::filesystem::remove(pngPage3, ec);
        std::filesystem::remove(jpgMain, ec);
        std::filesystem::remove(jpgPage2, ec);
        std::filesystem::remove(jpgPage3, ec);
    }
#endif

    // ---- Phase 3E1a: Tesseract OCR engine + OcrService ----
    // Builds a text image with ImageWriter (200 dpi PNG), then runs
    // TesseractEngine and ocrImageToDocument over its bytes. The
    // recognized text is printed for evidence either way.
#if defined(FC_HAVE_OCR_TESSERACT) && defined(FC_HAVE_IMAGE_RENDERER)
    {
        Document ocrDoc;
        ocrDoc.title = "OCR Smoke";
        Section ocrSection;
        ocrSection.page = PageSetup{}; // A4 defaults
        {
            Paragraph para;
            para.runs.push_back(makeRun("OCR Round Trip 12345", 14.0, true));
            ocrSection.blocks.push_back(std::move(para));
        }
        ocrDoc.sections.push_back(std::move(ocrSection));

        ConversionOptions ocrImgOpts = opts;
        ocrImgOpts.image.dpi = 200;
        ocrImgOpts.image.quality = 90;
        const std::string ocrPng = (tmpDir / "fc_ocr_main.png").string();
        const std::string ocrPng2 = (tmpDir / "fc_ocr_main_p2.png").string();
        std::filesystem::remove(ocrPng, ec);
        std::filesystem::remove(ocrPng2, ec);

        ImageWriter ocrWriter(Format::Png);
        CHECK(ocrWriter.format() == Format::Png);
        const ConvertResult ocrImgResult =
            ocrWriter.render(ocrDoc, ocrPng, ocrImgOpts, ctx);
        if (!ocrImgResult.ok) {
            std::cerr << "OCR test ImageWriter failed: " << ocrImgResult.error << '\n';
        }
        CHECK(ocrImgResult.ok);
        CHECK(std::filesystem::exists(ocrPng));

        std::vector<std::uint8_t> ocrBytes;
        {
            std::ifstream in(ocrPng, std::ios::binary);
            CHECK(in.good());
            ocrBytes.assign(std::istreambuf_iterator<char>(in),
                            std::istreambuf_iterator<char>());
        }
        CHECK(!ocrBytes.empty());
        std::cout << "OCR test PNG bytes=" << ocrBytes.size() << '\n';

        OcrOptions ocrOpts;
        ocrOpts.language = "eng";
        ocrOpts.dpi = 200;
        ocrOpts.preprocess = true;
        ocrOpts.preserveLayout = true;
        ocrOpts.engine = OcrEngineChoice::Tesseract;

        // Direct engine.
        TesseractEngine engine;
        CHECK(engine.name() == "Tesseract");
        OcrResult ocrResult;
        const ConvertResult recResult = engine.recognize(ocrBytes, ocrOpts, ctx, ocrResult);
        if (!recResult.ok) {
            std::cerr << "TesseractEngine failed: " << recResult.error << '\n';
        }
        CHECK(recResult.ok);
        std::string joined;
        for (const OcrLine& line : ocrResult.lines) {
            if (!joined.empty()) {
                joined += '\n';
            }
            joined += line.text();
        }
        std::cout << "OCR direct recognized text: [" << joined
                  << "] lines=" << ocrResult.lines.size()
                  << " imagePx=" << ocrResult.imageWidthPx << "x"
                  << ocrResult.imageHeightPx << '\n';
        CHECK(!ocrResult.lines.empty());
        CHECK(joined.find("OCR") != std::string::npos);
        CHECK(joined.find("12345") != std::string::npos);
        CHECK(ocrResult.imageWidthPx > 0);
        CHECK(ocrResult.imageHeightPx > 0);

        // OcrService: image bytes -> OCR paragraphs.
        std::vector<Paragraph> ocrParas;
        const ConvertResult svcResult =
            ocrImageToDocument(ocrBytes, ocrOpts, ctx, ocrParas);
        if (!svcResult.ok) {
            std::cerr << "ocrImageToDocument failed: " << svcResult.error << '\n';
        }
        CHECK(svcResult.ok);
        CHECK(ocrParas.size() >= 1);
        std::string svcText;
        for (const Paragraph& para : ocrParas) {
            svcText += para.plainText();
            svcText += '\n';
        }
        std::cout << "OCR service text: [" << svcText << "]\n";
        CHECK(svcText.find("OCR") != std::string::npos);
        if (!ocrParas.empty()) {
            CHECK(ocrParas[0].source == TextSource::OCR);
            std::cout << "OCR service paragraph0 confidence="
                      << ocrParas[0].ocrConfidence << '\n';
            CHECK(ocrParas[0].ocrConfidence >= 0.0);
            CHECK(ocrParas[0].ocrConfidence <= 1.0);
            CHECK(ocrParas[0].ocrBounds.has_value());
            if (ocrParas[0].ocrBounds.has_value()) {
                CHECK(ocrParas[0].ocrBounds->w > 0);
                CHECK(ocrParas[0].ocrBounds->h > 0);
            }
        }

        // Engine factory expectations for 3E1a (Windows/Auto flip
        // under Phase 3E3 when FC_HAVE_WINDOWS_OCR is compiled in).
#ifdef FC_HAVE_WINDOWS_OCR
        CHECK(makeOcrEngine(OcrEngineChoice::Windows) != nullptr);
#else
        CHECK(makeOcrEngine(OcrEngineChoice::Windows) == nullptr);
#endif
        std::unique_ptr<IOcrEngine> autoEngine = makeOcrEngine(OcrEngineChoice::Auto);
        CHECK(autoEngine != nullptr);
        if (autoEngine != nullptr) {
#ifdef FC_HAVE_WINDOWS_OCR
            CHECK(autoEngine->name() == "Auto (Windows OCR -> Tesseract)");
#else
            CHECK(autoEngine->name() == "Tesseract");
#endif
        }
        CHECK(makeOcrEngine(OcrEngineChoice::Tesseract) != nullptr);

        // Corrupt bytes must fail.
        const std::vector<std::uint8_t> corrupt = {'n', 'o', 't', ' ', 'a',
                                                   'n', ' ', 'i', 'm', 'g'};
        OcrResult corruptOut;
        const ConvertResult corruptResult = engine.recognize(corrupt, ocrOpts, ctx, corruptOut);
        CHECK(!corruptResult.ok);

        std::filesystem::remove(ocrPng, ec);
        std::filesystem::remove(ocrPng2, ec);
    }
#endif

    // ---- Phase 3E3: Windows OCR engine (WinRT) + Auto fallback ----
    // Reuses the 3E1a pattern (200 dpi text PNG via ImageWriter).
    // Direct Windows recognition has two passing branches: ok with
    // real text (OS language pack installed), or the documented
    // "language pack" error (pack missing on this machine); the
    // branch taken is printed. Auto must succeed either way (via
    // Windows, or via its Tesseract fallback).
#ifdef FC_HAVE_WINDOWS_OCR
#if defined(FC_HAVE_IMAGE_RENDERER)
    {
        Document winDoc;
        winDoc.title = "OCR Smoke";
        Section winSection;
        winSection.page = PageSetup{}; // A4 defaults
        {
            Paragraph para;
            para.runs.push_back(makeRun("OCR Round Trip 12345", 14.0, true));
            winSection.blocks.push_back(std::move(para));
        }
        winDoc.sections.push_back(std::move(winSection));

        ConversionOptions winImgOpts = opts;
        winImgOpts.image.dpi = 200;
        winImgOpts.image.quality = 90;
        const std::string winPng = (tmpDir / "fc_ocr_win.png").string();
        std::filesystem::remove(winPng, ec);

        ImageWriter winWriter(Format::Png);
        CHECK(winWriter.format() == Format::Png);
        const ConvertResult winImgResult =
            winWriter.render(winDoc, winPng, winImgOpts, ctx);
        if (!winImgResult.ok) {
            std::cerr << "Windows OCR test ImageWriter failed: "
                      << winImgResult.error << '\n';
        }
        CHECK(winImgResult.ok);

        std::vector<std::uint8_t> winBytes;
        {
            std::ifstream in(winPng, std::ios::binary);
            CHECK(in.good());
            winBytes.assign(std::istreambuf_iterator<char>(in),
                            std::istreambuf_iterator<char>());
        }
        CHECK(!winBytes.empty());

        const auto joinLines = [](const OcrResult& r) {
            std::string joined;
            for (const OcrLine& line : r.lines) {
                if (!joined.empty()) {
                    joined += '\n';
                }
                joined += line.text();
            }
            return joined;
        };

        // Direct Windows engine.
        std::unique_ptr<IOcrEngine> winEngine =
            makeOcrEngine(OcrEngineChoice::Windows);
        CHECK(winEngine != nullptr);
        if (winEngine != nullptr) {
            CHECK(winEngine->name() == "Windows OCR");
            OcrOptions winOpts;
            winOpts.language = "eng";
            winOpts.dpi = 200;
            winOpts.preprocess = true;
            winOpts.preserveLayout = true;
            winOpts.engine = OcrEngineChoice::Windows;
            OcrResult winResult;
            const ConvertResult winRec =
                winEngine->recognize(winBytes, winOpts, ctx, winResult);
            if (winRec.ok) {
                const std::string joined = joinLines(winResult);
                std::cout << "Windows OCR direct recognized text: [" << joined
                          << "] lines=" << winResult.lines.size()
                          << " imagePx=" << winResult.imageWidthPx << "x"
                          << winResult.imageHeightPx << '\n';
                CHECK(!winResult.lines.empty());
                CHECK(joined.find("OCR") != std::string::npos);
                CHECK(joined.find("12345") != std::string::npos);
                CHECK(winResult.imageWidthPx > 0);
                CHECK(winResult.imageHeightPx > 0);
                bool anyWordBox = false;
                for (const OcrLine& line : winResult.lines) {
                    for (const OcrWordBox& word : line.words) {
                        if (word.wPx > 0 && word.hPx > 0) {
                            anyWordBox = true;
                        }
                    }
                }
                CHECK(anyWordBox);
            } else {
                // No OS language pack on this machine: the error
                // must say so (Auto keys its fallback on it).
                std::cout << "Windows OCR SKIP-RECOGNIZE (no language pack "
                             "on this machine): "
                          << winRec.error << '\n';
                CHECK(winRec.error.find("language pack") != std::string::npos);
            }
        }

        // Auto engine: must succeed via Windows or Tesseract.
        std::unique_ptr<IOcrEngine> autoWinEngine =
            makeOcrEngine(OcrEngineChoice::Auto);
        CHECK(autoWinEngine != nullptr);
        if (autoWinEngine != nullptr) {
            OcrOptions autoOpts;
            autoOpts.language = "eng";
            autoOpts.dpi = 200;
            autoOpts.preprocess = true;
            autoOpts.preserveLayout = true;
            autoOpts.engine = OcrEngineChoice::Auto;
            OcrResult autoResult;
            const ConvertResult autoRec =
                autoWinEngine->recognize(winBytes, autoOpts, ctx, autoResult);
            if (!autoRec.ok) {
                std::cerr << "Auto OCR failed: " << autoRec.error << '\n';
            }
            CHECK(autoRec.ok);
            const std::string autoJoined = joinLines(autoResult);
            std::cout << "Auto OCR recognized text: [" << autoJoined << "]\n";
            CHECK(autoJoined.find("OCR") != std::string::npos);
        }

        std::filesystem::remove(winPng, ec);
    }
#endif
#endif

    // ---- Phase 3E1b: OCR wired into PdfParser + ImageParser ----
    // Reuses the 3E1a pattern: a text page is rendered with
    // ImageWriter(Png) at 200 dpi and its bytes feed every case.
#if defined(FC_HAVE_OCR_TESSERACT) && defined(FC_HAVE_PDF_PARSER) && \
    defined(FC_HAVE_IMAGE_RENDERER) && defined(FC_HAVE_IMAGE_PARSER)
    {
        const auto readWholeFile = [](const std::string& path) {
            std::ifstream in(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in),
                               std::istreambuf_iterator<char>());
        };
        const auto scanBlocks = [](const Document& doc, bool& hasImage,
                                   bool& hasOcrPara) {
            hasImage = false;
            hasOcrPara = false;
            for (const Section& section : doc.sections) {
                for (const Block& block : section.blocks) {
                    if (std::holds_alternative<ImageBlock>(block)) {
                        hasImage = true;
                    } else if (const Paragraph* para =
                                   std::get_if<Paragraph>(&block)) {
                        if (para->source == TextSource::OCR) {
                            hasOcrPara = true;
                        }
                    }
                }
            }
        };

        // Text page PNG bytes (200 dpi), via the 3E1a pattern.
        Document textDoc;
        textDoc.title = "OCR 3E1b";
        Section textSection;
        textSection.page = PageSetup{}; // A4 defaults
        {
            Paragraph para;
            para.runs.push_back(makeRun("OCR Round Trip 12345", 14.0, true));
            textSection.blocks.push_back(std::move(para));
        }
        textDoc.sections.push_back(std::move(textSection));

        ConversionOptions textImgOpts = opts;
        textImgOpts.image.dpi = 200;
        textImgOpts.image.quality = 90;
        const std::string textPngGen = (tmpDir / "fc_3e1b_textgen.png").string();
        std::filesystem::remove(textPngGen, ec);
        ImageWriter textWriter(Format::Png);
        const ConvertResult textImgResult =
            textWriter.render(textDoc, textPngGen, textImgOpts, ctx);
        if (!textImgResult.ok) {
            std::cerr << "3E1b text PNG generation failed: " << textImgResult.error << '\n';
        }
        CHECK(textImgResult.ok);
        CHECK(std::filesystem::exists(textPngGen));
        std::vector<std::uint8_t> textPagePng;
        {
            std::ifstream in(textPngGen, std::ios::binary);
            CHECK(in.good());
            textPagePng.assign(std::istreambuf_iterator<char>(in),
                               std::istreambuf_iterator<char>());
        }
        CHECK(!textPagePng.empty());

        // a. Scanned PDF: image-only page through PdfRenderer.
        Document scannedDoc;
        Section scannedSection;
        scannedSection.page = PageSetup{}; // A4 size, zero margins below
        scannedSection.page.marginTopPt = 0;
        scannedSection.page.marginRightPt = 0;
        scannedSection.page.marginBottomPt = 0;
        scannedSection.page.marginLeftPt = 0;
        {
            ImageBlock image;
            image.bytes = textPagePng;
            image.mimeType = "image/png";
            image.widthPt = 595;
            image.heightPt = 842;
            scannedSection.blocks.push_back(std::move(image));
        }
        scannedDoc.sections.push_back(std::move(scannedSection));
        const std::string scannedPdf = (tmpDir / "fc_3e1b_scanned.pdf").string();
        std::filesystem::remove(scannedPdf, ec);
        const ConvertResult scannedRender = renderer.render(scannedDoc, scannedPdf, opts, ctx);
        if (!scannedRender.ok) {
            std::cerr << "3E1b scanned PDF render failed: " << scannedRender.error << '\n';
        }
        CHECK(scannedRender.ok);
        CHECK(std::filesystem::exists(scannedPdf));

        PdfParser ocrPdfParser;

        // Direct parse, ctx.options == nullptr: image only, no OCR.
        {
            Document noOcrDoc;
            ConversionContext noOptsCtx;
            CHECK(noOptsCtx.options == nullptr);
            const ConvertResult noOcrParse =
                ocrPdfParser.parse(scannedPdf, noOcrDoc, noOptsCtx);
            if (!noOcrParse.ok) {
                std::cerr << "3E1b scanned parse (no opts) failed: " << noOcrParse.error << '\n';
            }
            CHECK(noOcrParse.ok);
            bool hasImage = false;
            bool hasOcrPara = false;
            scanBlocks(noOcrDoc, hasImage, hasOcrPara);
            CHECK(hasImage);
            CHECK(!hasOcrPara);
            CHECK(noOcrDoc.plainText().find("Round Trip") == std::string::npos);
        }

        // Direct parse, manual ctx with OCR options (defaults on).
        {
            ConversionOptions manualOpts;
            manualOpts.ocr.dpi = 200;
            ConversionContext manualCtx;
            manualCtx.options = &manualOpts;
            manualCtx.outputFormat = Format::Text;
            CHECK(manualOpts.ocr.enabled);
            CHECK(manualOpts.ocr.autoOcrScannedPdf);
            Document manualDoc;
            const ConvertResult manualParse =
                ocrPdfParser.parse(scannedPdf, manualDoc, manualCtx);
            if (!manualParse.ok) {
                std::cerr << "3E1b scanned parse (manual OCR ctx) failed: "
                          << manualParse.error << '\n';
            }
            CHECK(manualParse.ok);
            bool hasImage = false;
            bool hasOcrPara = false;
            scanBlocks(manualDoc, hasImage, hasOcrPara);
            CHECK(hasImage);
            CHECK(hasOcrPara);
            const std::string manualText = manualDoc.plainText();
            std::cout << "3E1b scanned manual OCR plainText: [" << manualText << "]\n";
            CHECK(manualText.find("OCR") != std::string::npos);
            CHECK(manualText.find("12345") != std::string::npos);
        }

        ConverterRegistry reg3e1b;
        registerAllConverters(reg3e1b);

        // Via ConvertService + registry: Pdf -> Text.
        {
            CHECK(reg3e1b.canConvert(Format::Pdf, Format::Text));
            const std::string scannedTxt = (tmpDir / "fc_3e1b_scanned.txt").string();
            std::filesystem::remove(scannedTxt, ec);
            ConversionJob job;
            job.inputPath = scannedPdf;
            job.outputPath = scannedTxt;
            job.inputFormat = Format::Pdf;
            job.outputFormat = Format::Text;
            job.options.ocr.dpi = 200; // enabled + autoOcr default true
            const ConvertResult conv = convertFile(reg3e1b, job, ConversionContext{});
            if (!conv.ok) {
                std::cerr << "3E1b Pdf->Text failed: " << conv.error << '\n';
            }
            CHECK(conv.ok);
            CHECK(job.status == JobStatus::Succeeded);
            const std::string txt = readWholeFile(scannedTxt);
            std::cout << "3E1b Pdf->Text txt: [" << txt << "]\n";
            CHECK(txt.find("OCR") != std::string::npos);
            CHECK(txt.find("12345") != std::string::npos);
            std::filesystem::remove(scannedTxt, ec);
        }

        // b. Image -> Text end to end (bytes written to a temp .png).
        const std::string textPngPath = (tmpDir / "fc_3e1b_text.png").string();
        std::filesystem::remove(textPngPath, ec);
        {
            std::ofstream out(textPngPath, std::ios::binary);
            CHECK(out.good());
            out.write(reinterpret_cast<const char*>(textPagePng.data()),
                      static_cast<std::streamsize>(textPagePng.size()));
            CHECK(out.good());
        }
        {
            CHECK(reg3e1b.canConvert(Format::Png, Format::Text));
            const std::string imgTxt = (tmpDir / "fc_3e1b_img.txt").string();
            std::filesystem::remove(imgTxt, ec);
            ConversionJob job;
            job.inputPath = textPngPath;
            job.outputPath = imgTxt;
            job.inputFormat = Format::Png;
            job.outputFormat = Format::Text;
            job.options.ocr.dpi = 200;
            const ConvertResult conv = convertFile(reg3e1b, job, ConversionContext{});
            if (!conv.ok) {
                std::cerr << "3E1b Png->Text failed: " << conv.error << '\n';
            }
            CHECK(conv.ok);
            CHECK(job.status == JobStatus::Succeeded);
            const std::string txt = readWholeFile(imgTxt);
            std::cout << "3E1b Png->Text txt: [" << txt << "]\n";
            CHECK(txt.find("OCR") != std::string::npos);
            CHECK(txt.find("12345") != std::string::npos);
            std::filesystem::remove(imgTxt, ec);
        }
        {
            // Negative: OCR disabled -> image alt text only, no OCR text.
            const std::string imgTxtOff = (tmpDir / "fc_3e1b_img_disabled.txt").string();
            std::filesystem::remove(imgTxtOff, ec);
            ConversionJob job;
            job.inputPath = textPngPath;
            job.outputPath = imgTxtOff;
            job.inputFormat = Format::Png;
            job.outputFormat = Format::Text;
            job.options.ocr.dpi = 200;
            job.options.ocr.enabled = false;
            const ConvertResult conv = convertFile(reg3e1b, job, ConversionContext{});
            if (!conv.ok) {
                std::cerr << "3E1b Png->Text (OCR off) failed: " << conv.error << '\n';
            }
            CHECK(conv.ok);
            const std::string txt = readWholeFile(imgTxtOff);
            std::cout << "3E1b Png->Text (OCR off) txt: [" << txt << "]\n";
            CHECK(txt.find("Round Trip") == std::string::npos);
            std::filesystem::remove(imgTxtOff, ec);
        }

        // c. Image -> Pdf gating: ocrImages defaults on but the Pdf
        // target without searchableTextLayer must suppress image OCR.
        // Method: PDFium text extraction via extractTextWithPdfium.
        {
            CHECK(reg3e1b.canConvert(Format::Png, Format::Pdf));
            const std::string imgPdf = (tmpDir / "fc_3e1b_from_img.pdf").string();
            std::filesystem::remove(imgPdf, ec);
            ConversionJob job;
            job.inputPath = textPngPath;
            job.outputPath = imgPdf;
            job.inputFormat = Format::Png;
            job.outputFormat = Format::Pdf;
            job.options.ocr.dpi = 200;
            CHECK(job.options.ocr.ocrImages); // default true
            CHECK(!job.options.pdf.searchableTextLayer); // default false
            const ConvertResult conv = convertFile(reg3e1b, job, ConversionContext{});
            if (!conv.ok) {
                std::cerr << "3E1b Png->Pdf failed: " << conv.error << '\n';
            }
            CHECK(conv.ok);
            std::string pdfText;
            int pdfPages = 0;
            CHECK(extractTextWithPdfium(imgPdf, pdfText, pdfPages));
            std::cout << "3E1b Png->Pdf pages=" << pdfPages
                      << " extractedText: [" << pdfText << "]\n";
            CHECK(pdfPages >= 1);
            CHECK(pdfText.find("Round Trip") == std::string::npos);
            std::filesystem::remove(imgPdf, ec);
        }

        std::filesystem::remove(textPngGen, ec);
        std::filesystem::remove(scannedPdf, ec);
        std::filesystem::remove(textPngPath, ec);
    }
#endif

    // ---- Phase 3E2: searchable-PDF OCR overlay in PdfRenderer ----
    // Reuses the 3E1b scanned setup: a text page rendered with
    // ImageWriter(Png) at 200 dpi, embedded image-only via
    // PdfRenderer, then PdfParser with an OCR ctx (dpi 200) ->
    // parsedDoc holds ImageBlock + OCR paragraphs with bounds.
    // Rendering that with searchableTextLayer on must overlay the OCR
    // text invisibly (Tr 3) on the image page (1 page, extractable);
    // with it off, or with the bounds cleared, the OCR paragraphs
    // flow after the image (>= 2 pages) as before.
#if defined(FC_HAVE_OCR_TESSERACT) && defined(FC_HAVE_PDF_PARSER) && \
    defined(FC_HAVE_IMAGE_RENDERER)
    {
        // Text page PNG bytes (200 dpi), via the 3E1a/3E1b pattern.
        Document textDoc3e2;
        textDoc3e2.title = "OCR 3E2";
        Section textSection3e2;
        textSection3e2.page = PageSetup{}; // A4 defaults
        {
            Paragraph para;
            para.runs.push_back(makeRun("OCR Round Trip 12345", 14.0, true));
            textSection3e2.blocks.push_back(std::move(para));
        }
        textDoc3e2.sections.push_back(std::move(textSection3e2));

        ConversionOptions textImgOpts3e2 = opts;
        textImgOpts3e2.image.dpi = 200;
        textImgOpts3e2.image.quality = 90;
        const std::string textPngGen3e2 = (tmpDir / "fc_3e2_textgen.png").string();
        std::filesystem::remove(textPngGen3e2, ec);
        ImageWriter textWriter3e2(Format::Png);
        const ConvertResult textImgResult3e2 =
            textWriter3e2.render(textDoc3e2, textPngGen3e2, textImgOpts3e2, ctx);
        if (!textImgResult3e2.ok) {
            std::cerr << "3E2 text PNG generation failed: " << textImgResult3e2.error << '\n';
        }
        CHECK(textImgResult3e2.ok);
        CHECK(std::filesystem::exists(textPngGen3e2));
        std::vector<std::uint8_t> textPagePng3e2;
        {
            std::ifstream in(textPngGen3e2, std::ios::binary);
            CHECK(in.good());
            textPagePng3e2.assign(std::istreambuf_iterator<char>(in),
                                  std::istreambuf_iterator<char>());
        }
        CHECK(!textPagePng3e2.empty());

        // Scanned PDF: image-only page through PdfRenderer.
        Document scannedDoc3e2;
        Section scannedSection3e2;
        scannedSection3e2.page = PageSetup{}; // A4 size, zero margins below
        scannedSection3e2.page.marginTopPt = 0;
        scannedSection3e2.page.marginRightPt = 0;
        scannedSection3e2.page.marginBottomPt = 0;
        scannedSection3e2.page.marginLeftPt = 0;
        {
            ImageBlock image;
            image.bytes = textPagePng3e2;
            image.mimeType = "image/png";
            image.widthPt = 595;
            image.heightPt = 842;
            scannedSection3e2.blocks.push_back(std::move(image));
        }
        scannedDoc3e2.sections.push_back(std::move(scannedSection3e2));
        const std::string scannedPdf3e2 = (tmpDir / "fc_3e2_scanned.pdf").string();
        std::filesystem::remove(scannedPdf3e2, ec);
        const ConvertResult scannedRender3e2 =
            renderer.render(scannedDoc3e2, scannedPdf3e2, opts, ctx);
        if (!scannedRender3e2.ok) {
            std::cerr << "3E2 scanned PDF render failed: " << scannedRender3e2.error << '\n';
        }
        CHECK(scannedRender3e2.ok);
        CHECK(std::filesystem::exists(scannedPdf3e2));

        // Parse it back with OCR (dpi 200) -> parsedDoc for the renders.
        PdfParser ocrPdfParser3e2;
        ConversionOptions manualOpts3e2;
        manualOpts3e2.ocr.dpi = 200;
        ConversionContext manualCtx3e2;
        manualCtx3e2.options = &manualOpts3e2;
        manualCtx3e2.outputFormat = Format::Text;
        Document parsedDoc3e2;
        const ConvertResult manualParse3e2 =
            ocrPdfParser3e2.parse(scannedPdf3e2, parsedDoc3e2, manualCtx3e2);
        if (!manualParse3e2.ok) {
            std::cerr << "3E2 scanned parse (OCR ctx) failed: " << manualParse3e2.error << '\n';
        }
        CHECK(manualParse3e2.ok);

        // Precondition: ImageBlock + OCR paragraph(s) WITH bounds.
        bool hasImage3e2 = false;
        bool hasOcrBounds3e2 = false;
        int ocrParaCount3e2 = 0;
        for (const Section& section3e2 : parsedDoc3e2.sections) {
            for (const Block& block : section3e2.blocks) {
                if (std::holds_alternative<ImageBlock>(block)) {
                    hasImage3e2 = true;
                } else if (const Paragraph* para = std::get_if<Paragraph>(&block)) {
                    if (para->source == TextSource::OCR) {
                        ++ocrParaCount3e2;
                        if (para->ocrBounds.has_value() && para->ocrBounds->w > 0 &&
                            para->ocrBounds->h > 0) {
                            hasOcrBounds3e2 = true;
                            std::cout << "3E2 OCR bounds x=" << para->ocrBounds->x
                                      << " y=" << para->ocrBounds->y
                                      << " w=" << para->ocrBounds->w
                                      << " h=" << para->ocrBounds->h << '\n';
                        }
                    }
                }
            }
        }
        CHECK(hasImage3e2);
        CHECK(ocrParaCount3e2 >= 1);
        CHECK(hasOcrBounds3e2);
        CHECK(parsedDoc3e2.plainText().find("OCR") != std::string::npos);
        CHECK(parsedDoc3e2.plainText().find("12345") != std::string::npos);

        // searchableTextLayer on: OCR overlays the image invisibly --
        // still 1 page, and PDFium extraction finds the OCR text.
        ConversionOptions searchableOpts3e2 = opts;
        searchableOpts3e2.pdf.searchableTextLayer = true;
        const std::string searchablePdf3e2 = (tmpDir / "fc_3e2_searchable.pdf").string();
        std::filesystem::remove(searchablePdf3e2, ec);
        const ConvertResult searchableRender3e2 =
            renderer.render(parsedDoc3e2, searchablePdf3e2, searchableOpts3e2, ctx);
        if (!searchableRender3e2.ok) {
            std::cerr << "3E2 searchable render failed: " << searchableRender3e2.error << '\n';
        }
        CHECK(searchableRender3e2.ok);
        std::string searchableText3e2;
        int searchablePages3e2 = 0;
        CHECK(extractTextWithPdfium(searchablePdf3e2, searchableText3e2, searchablePages3e2));
        std::cout << "3E2 searchable pages=" << searchablePages3e2
                  << " extracted: [" << searchableText3e2 << "]\n";
        CHECK(searchablePages3e2 == 1);
        CHECK(searchableText3e2.find("OCR") != std::string::npos);
        CHECK(searchableText3e2.find("12345") != std::string::npos);

        // searchableTextLayer off (default): OCR paragraphs flow after
        // the full-page image onto a following page.
        ConversionOptions flowsOpts3e2 = opts;
        CHECK(!flowsOpts3e2.pdf.searchableTextLayer); // default false
        const std::string flowsPdf3e2 = (tmpDir / "fc_3e2_flows.pdf").string();
        std::filesystem::remove(flowsPdf3e2, ec);
        const ConvertResult flowsRender3e2 =
            renderer.render(parsedDoc3e2, flowsPdf3e2, flowsOpts3e2, ctx);
        if (!flowsRender3e2.ok) {
            std::cerr << "3E2 flows render failed: " << flowsRender3e2.error << '\n';
        }
        CHECK(flowsRender3e2.ok);
        std::string flowsText3e2;
        int flowsPages3e2 = 0;
        CHECK(extractTextWithPdfium(flowsPdf3e2, flowsText3e2, flowsPages3e2));
        std::cout << "3E2 flows pages=" << flowsPages3e2 << '\n';
        CHECK(flowsPages3e2 >= 2);

        // Bounds-less variant: OCR bounds cleared -> even with the
        // layer on, the paragraphs flow normally (>= 2 pages).
        Document noBoundsDoc3e2 = parsedDoc3e2;
        int clearedBounds3e2 = 0;
        for (Section& section3e2 : noBoundsDoc3e2.sections) {
            for (Block& block : section3e2.blocks) {
                if (Paragraph* para = std::get_if<Paragraph>(&block)) {
                    if (para->source == TextSource::OCR && para->ocrBounds.has_value()) {
                        para->ocrBounds.reset();
                        ++clearedBounds3e2;
                    }
                }
            }
        }
        CHECK(clearedBounds3e2 >= 1);
        const std::string noBoundsPdf3e2 = (tmpDir / "fc_3e2_nobounds.pdf").string();
        std::filesystem::remove(noBoundsPdf3e2, ec);
        const ConvertResult noBoundsRender3e2 =
            renderer.render(noBoundsDoc3e2, noBoundsPdf3e2, searchableOpts3e2, ctx);
        if (!noBoundsRender3e2.ok) {
            std::cerr << "3E2 no-bounds render failed: " << noBoundsRender3e2.error << '\n';
        }
        CHECK(noBoundsRender3e2.ok);
        std::string noBoundsText3e2;
        int noBoundsPages3e2 = 0;
        CHECK(extractTextWithPdfium(noBoundsPdf3e2, noBoundsText3e2, noBoundsPages3e2));
        std::cout << "3E2 no-bounds pages=" << noBoundsPages3e2 << '\n';
        CHECK(noBoundsPages3e2 >= 2);

        std::filesystem::remove(textPngGen3e2, ec);
        std::filesystem::remove(scannedPdf3e2, ec);
        std::filesystem::remove(searchablePdf3e2, ec);
        std::filesystem::remove(flowsPdf3e2, ec);
        std::filesystem::remove(noBoundsPdf3e2, ec);
    }
#endif

#ifdef FC_HAVE_SVG_PARSER
    // ---- Phase 3B5: SvgImageParser (SVG -> Document via resvg) ----
    // A 200x100pt SVG (red rect + white text) rasterized at the
    // default 150 dpi: PNG must be ~417x208 px (200*150/72,
    // 100*150/72) with a reddish pixel at (10,10) (the text glyphs
    // sit far from that corner).
    {
        SvgImageParser svgParser;
        CHECK(svgParser.format() == Format::Svg);

        const std::string svgPath = (tmpDir / "fc_3b5_smoke.svg").string();
        std::filesystem::remove(svgPath, ec);
        {
            std::ofstream out(svgPath, std::ios::binary);
            CHECK(out.good());
            out << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" "
                   "height=\"100\" viewBox=\"0 0 200 100\">"
                   "<rect x=\"0\" y=\"0\" width=\"200\" height=\"100\" "
                   "fill=\"#FF0000\"/>"
                   "<text x=\"10\" y=\"55\" font-family=\"Arial\" "
                   "font-size=\"24\" fill=\"#FFFFFF\">SVGText</text></svg>";
            CHECK(out.good());
        }

        // Direct parse (hand-built ctx carries no options -> 150 dpi).
        Document svgDoc;
        const ConvertResult svgParse = svgParser.parse(svgPath, svgDoc, ctx);
        if (!svgParse.ok) std::cerr << "SvgImageParser failed: " << svgParse.error << '\n';
        CHECK(svgParse.ok);
        CHECK(svgDoc.sections.size() == 1);

        int svgImageBlocks = 0;
        const ImageBlock* svgBlock = nullptr;
        for (const Section& svgSection : svgDoc.sections) {
            for (const Block& block : svgSection.blocks) {
                if (const ImageBlock* image = std::get_if<ImageBlock>(&block)) {
                    ++svgImageBlocks;
                    svgBlock = image;
                }
            }
        }
        CHECK(svgImageBlocks == 1);
        if (svgBlock != nullptr) {
            std::cout << "SvgImageParser: widthPt=" << svgBlock->widthPt
                      << " heightPt=" << svgBlock->heightPt
                      << " pngBytes=" << svgBlock->bytes.size() << '\n';
            CHECK(svgBlock->mimeType == "image/png");
            CHECK(std::fabs(svgBlock->widthPt - 200.0) <= 2.0);
            CHECK(std::fabs(svgBlock->heightPt - 100.0) <= 2.0);
            CHECK(svgBlock->bytes.size() > 500);

            Pix* svgPix = pixReadMemPng(svgBlock->bytes.data(), svgBlock->bytes.size());
            CHECK(svgPix != nullptr);
            Pix* svgPix32 = svgPix != nullptr ? pixConvertTo32(svgPix) : nullptr;
            if (svgPix != nullptr) pixDestroy(&svgPix);
            CHECK(svgPix32 != nullptr);
            if (svgPix32 != nullptr) {
                const int svgW = pixGetWidth(svgPix32);
                const int svgH = pixGetHeight(svgPix32);
                std::cout << "SvgImageParser PNG dims=" << svgW << "x" << svgH << '\n';
                CHECK(std::abs(svgW - 417) <= 4); // 200 * 150/72
                CHECK(std::abs(svgH - 208) <= 4); // 100 * 150/72
                l_uint32 svgVal = 0;
                CHECK(pixGetPixel(svgPix32, 10, 10, &svgVal) == 0);
                const int svgR = static_cast<int>((svgVal >> 24) & 0xff);
                const int svgG = static_cast<int>((svgVal >> 16) & 0xff);
                const int svgB = static_cast<int>((svgVal >> 8) & 0xff);
                std::cout << "SvgImageParser pixel(10,10) rgb=" << svgR << ','
                          << svgG << ',' << svgB << '\n';
                CHECK(svgR > 150 && svgG < 100 && svgB < 100);
                pixDestroy(&svgPix32);
            }
        }

        // Registry end to end: Svg -> Pdf (PDFium extraction must see 1 page).
        {
            ConverterRegistry svgReg;
            registerAllConverters(svgReg);
            CHECK(svgReg.canConvert(Format::Svg, Format::Pdf));
            const std::string svgPdfPath = (tmpDir / "fc_3b5_smoke.pdf").string();
            std::filesystem::remove(svgPdfPath, ec);
            ConversionJob svgJob;
            svgJob.inputPath = svgPath;
            svgJob.outputPath = svgPdfPath;
            svgJob.inputFormat = Format::Svg;
            svgJob.outputFormat = Format::Pdf;
            const ConvertResult svgE2e = convertFile(svgReg, svgJob, ConversionContext{});
            if (!svgE2e.ok) std::cerr << "Svg->Pdf failed: " << svgE2e.error << '\n';
            CHECK(svgE2e.ok);
            CHECK(std::filesystem::exists(svgPdfPath));
            std::string svgPdfText;
            int svgPdfPages = 0;
            CHECK(extractTextWithPdfium(svgPdfPath, svgPdfText, svgPdfPages));
            std::cout << "Svg->Pdf pages=" << svgPdfPages << '\n';
            CHECK(svgPdfPages == 1);
            std::filesystem::remove(svgPdfPath, ec);
        }

        // Corrupt input must fail cleanly (even if PDFium opens the
        // garbage as an empty doc, pages == 0 is an error there).
        {
            const std::string corruptSvgPath = (tmpDir / "fc_3b5_corrupt.svg").string();
            {
                std::ofstream out(corruptSvgPath, std::ios::binary);
                out << "this is not svg {{{";
            }
            Document corruptSvgDoc;
            const ConvertResult corruptSvgResult =
                svgParser.parse(corruptSvgPath, corruptSvgDoc, ctx);
            std::cout << "corrupt svg error: " << corruptSvgResult.error << '\n';
            CHECK(!corruptSvgResult.ok);
            CHECK(!corruptSvgResult.error.empty());
            std::filesystem::remove(corruptSvgPath, ec);
        }

        std::filesystem::remove(svgPath, ec);
    }
#endif

#ifdef FC_HAVE_PDF_PARSER
    // ---- Phase 3E4: encrypted PDF (password plumbing) ----
    // Fixture: a small "SecretText 777" PDF rendered by PdfRenderer,
    // copied from the checked-in AES-256 fixture
    // (tests/fixtures/encrypted_secret123.pdf, user password "secret123").
    // Direct PdfParser ctx.password and registry-job password paths.
    {
        const std::string secretPlainPdf = (tmpDir / "fc_3e4_secret_plain.pdf").string();
        const std::string secretEncPdf = (tmpDir / "fc_3e4_secret_enc.pdf").string();
        std::filesystem::remove(secretPlainPdf, ec);
        std::filesystem::remove(secretEncPdf, ec);
        {
            Document secretDoc;
            Section secretSection;
            secretSection.page = PageSetup{};
            secretSection.blocks.push_back(makePara("SecretText 777"));
            secretDoc.sections.push_back(std::move(secretSection));
            const ConvertResult secretRender =
                renderer.render(secretDoc, secretPlainPdf, opts, ctx);
            if (!secretRender.ok) {
                std::cerr << "3E4 secret render failed: " << secretRender.error << '\n';
            }
            CHECK(secretRender.ok);
        }
        CHECK(std::filesystem::exists(secretPlainPdf));
        const bool fixtureCreated =
            makeEncryptedPdfFixture(secretPlainPdf, secretEncPdf);
        if (fixtureCreated && std::filesystem::exists(secretEncPdf)) {
            std::cout << "3E4 encrypted fixture created (AES-256, user password): "
                      << secretEncPdf << '\n';
            CHECK(checkEncryptedPdfFixture(secretEncPdf));

            PdfParser secretParser;
            // No password.
            {
                ConversionContext noPwdCtx;
                CHECK(noPwdCtx.password.empty());
                Document noPwdDoc;
                const ConvertResult res =
                    secretParser.parse(secretEncPdf, noPwdDoc, noPwdCtx);
                std::cout << "3E4 no-password parse error: " << res.error << '\n';
                CHECK(!res.ok);
                CHECK(res.error.find("password-protected") != std::string::npos);
            }
            // Wrong password.
            {
                ConversionContext wrongCtx;
                wrongCtx.password = "wrong";
                Document wrongDoc;
                const ConvertResult res =
                    secretParser.parse(secretEncPdf, wrongDoc, wrongCtx);
                std::cout << "3E4 wrong-password parse error: " << res.error << '\n';
                CHECK(!res.ok);
                CHECK(res.error.find("password-protected") != std::string::npos);
            }
            // Correct password.
            {
                ConversionContext goodCtx;
                goodCtx.password = "secret123";
                Document goodDoc;
                const ConvertResult res =
                    secretParser.parse(secretEncPdf, goodDoc, goodCtx);
                if (!res.ok) std::cerr << "3E4 correct-password parse failed: " << res.error << '\n';
                CHECK(res.ok);
                CHECK(goodDoc.plainText().find("SecretText") != std::string::npos);
            }

            // Registry E2E via ConvertService: job.password plumbing.
            ConverterRegistry reg3e4;
            registerAllConverters(reg3e4);
            const auto readWhole = [](const std::string& path) {
                std::ifstream in(path, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(in),
                                   std::istreambuf_iterator<char>());
            };
            {
                const std::string noPwdTxt = (tmpDir / "fc_3e4_nopwd.txt").string();
                std::filesystem::remove(noPwdTxt, ec);
                ConversionJob job;
                job.inputPath = secretEncPdf;
                job.outputPath = noPwdTxt;
                job.inputFormat = Format::Pdf;
                job.outputFormat = Format::Text;
                const ConvertResult res = convertFile(reg3e4, job, ConversionContext{});
                std::cout << "3E4 registry no-password error: " << res.error << '\n';
                CHECK(!res.ok);
                CHECK(job.errorMessage.find("password-protected") != std::string::npos);
                std::filesystem::remove(noPwdTxt, ec);
            }
            {
                const std::string goodTxt = (tmpDir / "fc_3e4_goodpwd.txt").string();
                std::filesystem::remove(goodTxt, ec);
                ConversionJob job;
                job.inputPath = secretEncPdf;
                job.outputPath = goodTxt;
                job.inputFormat = Format::Pdf;
                job.outputFormat = Format::Text;
                job.password = "secret123";
                const ConvertResult res = convertFile(reg3e4, job, ConversionContext{});
                if (!res.ok) std::cerr << "3E4 registry Pdf->Text failed: " << res.error << '\n';
                CHECK(res.ok);
                CHECK(job.status == JobStatus::Succeeded);
                const std::string txt = readWhole(goodTxt);
                std::cout << "3E4 registry Pdf->Text txt: [" << txt << "]\n";
                CHECK(txt.find("SecretText") != std::string::npos);
                std::filesystem::remove(goodTxt, ec);
            }
        } else {
            std::cout << "ENCRYPTED FIXTURE UNAVAILABLE (checked-in fixture copy "
                         "failed): password parse checks skipped\n";
        }
        std::filesystem::remove(secretPlainPdf, ec);
        std::filesystem::remove(secretEncPdf, ec);
    }
#endif

    std::filesystem::remove(pdfPath, ec);
    std::filesystem::remove(emptyPdfPath, ec);

    std::cout << "pdf_smoke: " << (g_checks - g_failures) << "/" << g_checks
              << " checks passed\n";
    if (g_failures == 0) {
        std::cout << "pdf_smoke PASS\n";
        return 0;
    }
    std::cout << "pdf_smoke FAIL (" << g_failures << " failures)\n";
    return 1;
}
