#pragma once

// Shared PDFium library initialization (migration Phase 3). Header-only:
// the first caller in the process runs FPDF_InitLibrary() exactly once
// (PDFium is not thread-safe and re-initialization is not supported);
// every later call is a no-op. Only compiled into targets where PDFium
// is present (see the FC_WITH_PDFIUM gating in CMakeLists.txt), so
// there is intentionally no availability guard here. Reused by the
// PDFium PdfParser rewrite in a later phase.

// fpdfview.h pulls in windows.h; keep std::max/std::min usable in
// including translation units (same guard as PdfRenderer.cpp).
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <fpdfview.h>

#include <mutex>

namespace fc {

inline std::once_flag pdfiumInitOnceFlag;

inline void ensurePdfiumInitialized()
{
    std::call_once(pdfiumInitOnceFlag, []() { FPDF_InitLibrary(); });
}

} // namespace fc
