// SvgImageParser (Phase 3B5, migrated MuPDF -> resvg in migration
// Phase 4): SVG -> fc::Document via resvg rasterization. resvg is
// single-page, so the result is always exactly one PNG ImageBlock in
// a single default Section; vectors/text are rasterized away (no
// editable text is recovered, no OCR is performed).
//
// The input is parsed from its file BYTES
// (resvg_parse_tree_from_data, which also accepts gzip .svgz data),
// avoiding any path-encoding issues; the resources dir is still set
// from the input path so relative <image href> references resolve.
// System fonts are loaded once per process into a shared options
// object (see sharedResvgOptions below).
//
// Flattening: resvg renders premultiplied RGBA8888. To preserve the
// previous behavior (opaque PNGs on a white background), each pixel
// is composited over WHITE -- out_c = premult_c + (255 - alpha) per
// channel -- and stored into a Leptonica 32bpp Pix with alpha=255.
// Transparent SVG regions therefore become white; the SVG alpha is
// intentionally not preserved in the resulting PNG.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "parsers/SvgImageParser.hpp"

#include <leptonica/allheaders.h>
#include <resvg/resvg.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace fc {
namespace {

std::string stemOf(const std::string& path)
{
    return std::filesystem::path(path).stem().string();
}

bool readFileBytes(const std::string& path, std::vector<std::uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    out.assign(std::istreambuf_iterator<char>(in),
               std::istreambuf_iterator<char>());
    return !out.empty();
}

// Render DPI: ctx.options image.dpi when options are present, else 150;
// <= 0 falls back to 150; clamped to 36..600.
int resolveDpi(const ConversionContext& ctx)
{
    int dpi = ctx.options != nullptr ? ctx.options->image.dpi : 150;
    if (dpi <= 0) {
        dpi = 150;
    }
    return std::max(36, std::min(600, dpi));
}

// Process-lifetime shared resvg options: created lazily on first use
// (magic static), dpi fixed at 72 so physical units (in/mm/pt) map
// 1:1 onto points (user units) -- verified: 25.4mm, 72pt and 1in all
// report a 72x72 image size at dpi 72, while unitless px sizes are
// unaffected by the dpi option. resvg_options_load_system_fonts() is
// slow (~1.5 s), so it runs exactly once here. The handle is
// deliberately never destroyed: it is a process-lifetime FFI object,
// and parse() calls are serial (JobQueue single worker), so the
// per-call resvg_options_set_resources_dir() mutation is safe.
resvg_options* sharedResvgOptions()
{
    static resvg_options* options = []() {
        resvg_options* opt = resvg_options_create();
        if (opt != nullptr) {
            resvg_options_set_dpi(opt, 72.0f);
            resvg_options_load_system_fonts(opt);
        }
        return opt;
    }();
    return options;
}

const char* resvgErrorText(int32_t rc)
{
    switch (rc) {
        case RESVG_OK:
            return "no error";
        case RESVG_ERROR_NOT_AN_UTF8_STR:
            return "input is not valid UTF-8";
        case RESVG_ERROR_SVGZ_UNSUPPORTED:
            return "SVGZ decoding is unsupported";
        case RESVG_ERROR_FILE_OPEN_FAILED:
            return "failed to open file";
        case RESVG_ERROR_MALFORMED_GZIP:
            return "malformed gzip data";
        case RESVG_ERROR_ELEMENTS_LIMIT_REACHED:
            return "SVG element limit reached";
        case RESVG_ERROR_INVALID_SIZE:
            return "SVG has no valid size";
        case RESVG_ERROR_PARSING_FAILED:
            return "failed to parse SVG";
        default:
            return nullptr; // caller formats the numeric code
    }
}

std::string resvgErrorMessage(int32_t rc)
{
    const char* text = resvgErrorText(rc);
    if (text != nullptr) {
        return std::string("resvg error: ") + text;
    }
    return "resvg error: unknown resvg error (" + std::to_string(rc) + ")";
}

struct ResvgTreeDeleter {
    void operator()(resvg_render_tree* tree) const
    {
        if (tree != nullptr) {
            resvg_tree_destroy(tree);
        }
    }
};
using ResvgTreePtr = std::unique_ptr<resvg_render_tree, ResvgTreeDeleter>;

struct LeptonicaPixDeleter {
    void operator()(Pix* pix) const
    {
        if (pix != nullptr) {
            pixDestroy(&pix);
        }
    }
};
using LeptonicaPixPtr = std::unique_ptr<Pix, LeptonicaPixDeleter>;

} // namespace

ConvertResult SvgImageParser::parse(const std::string& inputPath, Document& out,
                                    const ConversionContext& ctx)
{
    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    const std::string stem = stemOf(inputPath);
    const int dpi = resolveDpi(ctx);

    std::vector<std::uint8_t> fileBytes;
    if (!readFileBytes(inputPath, fileBytes)) {
        return ConvertResult{false,
                             "resvg error: cannot read SVG file: " + inputPath};
    }

    resvg_options* options = sharedResvgOptions();
    if (options == nullptr) {
        return ConvertResult{false, "resvg error: cannot create resvg options"};
    }
    // Relative <image href> resolution against the input's directory.
    // (Kept alive for the call; resvg copies it. Empty parent -> NULL.)
    const std::string resourcesDir =
        std::filesystem::path(inputPath).parent_path().string();
    resvg_options_set_resources_dir(
        options, resourcesDir.empty() ? nullptr : resourcesDir.c_str());

    ResvgTreePtr treeOwner;
    {
        resvg_render_tree* tree = nullptr;
        const int32_t rc = resvg_parse_tree_from_data(
            reinterpret_cast<const char*>(fileBytes.data()), fileBytes.size(),
            options, &tree);
        treeOwner.reset(tree);
        if (rc != RESVG_OK || tree == nullptr) {
            return ConvertResult{false, resvgErrorMessage(rc)};
        }
    }
    const resvg_render_tree* tree = treeOwner.get();

    if (resvg_is_image_empty(tree)) {
        return ConvertResult{false, "resvg error: SVG has no pages"};
    }
    const resvg_size size = resvg_get_image_size(tree);
    const double widthPt = static_cast<double>(size.width);
    const double heightPt = static_cast<double>(size.height);
    if (!(widthPt > 0.0) || !(heightPt > 0.0) ||
        !std::isfinite(widthPt) || !std::isfinite(heightPt)) {
        return ConvertResult{false, "resvg error: SVG page has zero size"};
    }

    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    const float scale = static_cast<float>(dpi) / 72.0f;
    const auto px = static_cast<std::uint32_t>(std::ceil(widthPt * scale));
    const auto py = static_cast<std::uint32_t>(std::ceil(heightPt * scale));
    if (px == 0 || py == 0 ||
        static_cast<std::uint64_t>(px) * py > (UINT64_MAX / 4)) {
        return ConvertResult{false, "resvg error: SVG page has zero size"};
    }

    std::vector<char> rgba;
    try {
        rgba.resize(static_cast<std::size_t>(px) * py * 4);
    } catch (const std::bad_alloc&) {
        return ConvertResult{false,
                             "resvg error: cannot allocate render buffer"};
    }
    const resvg_transform transform{scale, 0.0f, 0.0f, scale, 0.0f, 0.0f};
    resvg_render(tree, transform, px, py, rgba.data());

    // Premultiplied RGBA8888 over white -> Leptonica 32bpp Pix
    // (alpha forced to 255); see the file-top flattening note.
    LeptonicaPixPtr lpix(pixCreate(static_cast<int>(px),
                                   static_cast<int>(py), 32));
    if (lpix == nullptr) {
        return ConvertResult{false, "resvg error: cannot allocate pix"};
    }
    const l_int32 wpl = pixGetWpl(lpix.get());
    l_uint32* data = pixGetData(lpix.get());
    for (std::uint32_t y = 0; y < py; ++y) {
        l_uint32* dstRow = data + static_cast<std::size_t>(y) * wpl;
        const unsigned char* srcRow = reinterpret_cast<const unsigned char*>(
            rgba.data() + static_cast<std::size_t>(y) * px * 4);
        for (std::uint32_t x = 0; x < px; ++x) {
            const unsigned char* src = srcRow + static_cast<std::size_t>(x) * 4;
            const int a = src[3];
            const int inv = 255 - a;
            const auto overWhite = [inv](unsigned char premult) {
                const int v = static_cast<int>(premult) + inv;
                return static_cast<l_uint32>(v > 255 ? 255 : v);
            };
            dstRow[x] = (overWhite(src[0]) << 24) |
                        (overWhite(src[1]) << 16) |
                        (overWhite(src[2]) << 8) | 255u;
        }
    }

    ImageBlock block;
    {
        l_uint8* pngData = nullptr;
        std::size_t pngLen = 0;
        const l_ok rc = pixWriteMemPng(&pngData, &pngLen, lpix.get(), 0.0f);
        if (rc != 0 || pngData == nullptr || pngLen == 0) {
            if (pngData != nullptr) {
                LEPT_FREE(pngData);
            }
            return ConvertResult{false,
                                 "resvg error: failed to encode SVG page as PNG"};
        }
        block.bytes.assign(pngData, pngData + pngLen);
        LEPT_FREE(pngData);
    }
    block.mimeType = "image/png";
    block.sourcePath = inputPath;
    block.widthPt = widthPt;
    block.heightPt = heightPt;
    block.altText = stem;

    if (ctx.isCancelled()) {
        return ConvertResult{false, "Cancelled"};
    }

    Document parsed;
    parsed.title = stem;
    Section section; // the single default section
    section.blocks.push_back(Block(std::move(block)));
    parsed.sections.push_back(std::move(section));

    // Single-page parser: the old per-page reports collapse to this
    // one final report.
    ConversionJob job;
    job.inputPath = inputPath;
    job.inputFormat = Format::Svg;
    job.status = JobStatus::Running;
    job.progress = 1.0;
    ctx.report(job);

    out = std::move(parsed);
    return ConvertResult{true, std::string()};
}

} // namespace fc
