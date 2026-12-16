#include "core/Formats.hpp"

#include <algorithm>
#include <cctype>

namespace fc {

namespace {

std::string toLowerAscii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

} // namespace

Format formatFromExtension(const std::string& extOrPath)
{
    // Basename after the last path separator.
    std::size_t sep = extOrPath.find_last_of("/\\");
    std::string base = (sep == std::string::npos) ? extOrPath : extOrPath.substr(sep + 1);

    std::string ext;
    std::size_t dot = base.find_last_of('.');
    if (dot == std::string::npos) {
        // Bare extension such as "docx" (no dot, no path).
        ext = base;
    } else {
        if (dot + 1 >= base.size()) {
            return Format::Unknown; // trailing dot, no extension
        }
        ext = base.substr(dot + 1);
    }
    ext = toLowerAscii(ext);

    if (ext == "pdf") return Format::Pdf;
    if (ext == "docx") return Format::Docx;
    if (ext == "xlsx") return Format::Xlsx;
    if (ext == "csv") return Format::Csv;
    if (ext == "doc") return Format::Doc;
    if (ext == "xls") return Format::Xls;
    if (ext == "txt") return Format::Text;
    if (ext == "md" || ext == "markdown") return Format::Markdown;
    if (ext == "png") return Format::Png;
    if (ext == "jpg" || ext == "jpeg") return Format::Jpeg;
    if (ext == "bmp") return Format::Bmp;
    if (ext == "tif" || ext == "tiff") return Format::Tiff;
    if (ext == "webp") return Format::Webp;
    if (ext == "gif") return Format::Gif;
    if (ext == "svg") return Format::Svg;
    return Format::Unknown;
}

std::string extensionForFormat(Format format)
{
    switch (format) {
    case Format::Pdf: return ".pdf";
    case Format::Docx: return ".docx";
    case Format::Xlsx: return ".xlsx";
    case Format::Csv: return ".csv";
    case Format::Doc: return ".doc";
    case Format::Xls: return ".xls";
    case Format::Text: return ".txt";
    case Format::Markdown: return ".md";
    case Format::Png: return ".png";
    case Format::Jpeg: return ".jpg";
    case Format::Bmp: return ".bmp";
    case Format::Tiff: return ".tiff";
    case Format::Webp: return ".webp";
    case Format::Gif: return ".gif";
    case Format::Svg: return ".svg";
    case Format::Unknown: return "";
    }
    return "";
}

std::string displayName(Format format)
{
    switch (format) {
    case Format::Pdf: return "PDF";
    case Format::Docx: return "Word (.docx)";
    case Format::Xlsx: return "Excel (.xlsx)";
    case Format::Csv: return "CSV (.csv)";
    case Format::Doc: return "Word (.doc)";
    case Format::Xls: return "Excel (.xls)";
    case Format::Text: return "Plain text (.txt)";
    case Format::Markdown: return "Markdown (.md)";
    case Format::Png: return "PNG image (.png)";
    case Format::Jpeg: return "JPEG image (.jpg)";
    case Format::Bmp: return "BMP image (.bmp)";
    case Format::Tiff: return "TIFF image (.tiff)";
    case Format::Webp: return "WebP image (.webp)";
    case Format::Gif: return "GIF image (.gif)";
    case Format::Svg: return "SVG (.svg)";
    case Format::Unknown: return "Unknown";
    }
    return "Unknown";
}

std::string mimeForFormat(Format format)
{
    switch (format) {
    case Format::Pdf: return "application/pdf";
    case Format::Docx: return "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
    case Format::Xlsx: return "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet";
    case Format::Csv: return "text/csv";
    case Format::Doc: return "application/msword";
    case Format::Xls: return "application/vnd.ms-excel";
    case Format::Text: return "text/plain";
    case Format::Markdown: return "text/markdown";
    case Format::Png: return "image/png";
    case Format::Jpeg: return "image/jpeg";
    case Format::Bmp: return "image/bmp";
    case Format::Tiff: return "image/tiff";
    case Format::Webp: return "image/webp";
    case Format::Gif: return "image/gif";
    case Format::Svg: return "image/svg+xml";
    case Format::Unknown: return "application/octet-stream";
    }
    return "application/octet-stream";
}

} // namespace fc
