#pragma once

#include <string>

namespace fc {

enum class Format {
    Unknown,
    Pdf,
    Docx,
    Xlsx,
    Csv,
    Doc,
    Xls,
    Text,
    Markdown,
    Png,
    Jpeg,
    Bmp,
    Tiff,
    Webp,
    Gif,
    Svg
};

// Accepts ".docx", "docx" or a full path such as "C:\x\a.PDF"
// (case-insensitive, last extension wins). Returns Unknown for
// extension-less names and unrecognised extensions.
Format formatFromExtension(const std::string& extOrPath);

// Canonical extension with leading dot, e.g. ".pdf" (Jpeg -> ".jpg").
// Unknown -> "".
std::string extensionForFormat(Format format);

std::string displayName(Format format);

std::string mimeForFormat(Format format);

} // namespace fc
