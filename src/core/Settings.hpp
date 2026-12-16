#pragma once

// wx-free INI persistence for AppSettings.
//
// Single-source-of-truth decision: there is deliberately NO separate
// autoOcrScannedPdf or lastLanguage field on AppSettings. The
// authoritative values are defaults.ocr.autoOcrScannedPdf and
// defaults.ocr.language inside ConversionOptions; callers must read /
// write those, not a mirrored copy here. AppSettings therefore has
// exactly: ConversionOptions defaults, lastOutputDir, and
// openOutputFolderAfterConvert.
//
// INI layout (booleans written as 1/0):
//   [pdf]   dpi, jpegQuality, fitToPage, searchableTextLayer, page,
//           landscape, customWidthMm, customHeightMm,
//           marginTopMm, marginRightMm, marginBottomMm, marginLeftMm
//           (page = A4|Letter|A3|Custom)
//   [image] format (extension, e.g. png / .jpg), dpi, quality
//   [ocr]   language, dpi, preprocess, preserveLayout,
//           autoOcrScannedPdf, engine (Auto|Tesseract|Windows)
//   [word]  editable, pageImageFallback, fallbackImageDpi
//   [excel] fitToPage, repeatHeaderRow, sheetName,
//           pageImageFallback, fallbackImageDpi
//   [text]  encoding, wrapWidth
//   [app]   lastOutputDir, openOutputFolderAfterConvert
//
// Parsing is robust: lines are trimmed, blank lines and comments
// (# or ;) are ignored, unknown sections/keys are ignored, keys and
// enum/boolean values are matched case-insensitively, and boolean
// values 1/0, true/false, yes/no, on/off are all accepted. Keys
// absent from the file keep their current (inout) values.

#include "core/Options.hpp"

#include <string>

namespace fc {

struct AppSettings {
    ConversionOptions defaults;
    std::string lastOutputDir;
    bool openOutputFolderAfterConvert = false;
};

// Writes all settings to iniPath (truncating). Returns false and sets
// `error` if the file cannot be opened/written (e.g. parent directory
// does not exist; directories are not created).
bool saveSettings(const AppSettings& settings, const std::string& iniPath, std::string& error);

// Loads settings from iniPath into `inout` (fields present in the file
// overwrite, absent fields keep their current values). Returns true if
// the file was opened and read; returns false if the file is absent /
// cannot be opened, in which case `inout` is left completely unchanged
// (so callers keep their defaults).
bool loadSettings(AppSettings& inout, const std::string& iniPath);

} // namespace fc
