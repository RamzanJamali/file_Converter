<p align="center"><img src="assets/icon/icon-256.png" width="96" alt="FileConverter icon"></p>

# File Converter

File Converter is a standalone Windows desktop app (single static
`FileConverter.exe`, ~35 MiB) that converts documents, spreadsheets,
text, Markdown, images and PDFs into one another through a common
internal document model: a file is parsed into an `fc::Document`,
then rendered out in the chosen format. It is built in C++20 with
wxWidgets, PDFium, resvg, Tesseract/Leptonica, HarfBuzz and related libraries,
all linked statically (`/MT`) — the shipped program is one `.exe`
with no DLLs of its own to install.

## Download-and-run

- From **GitHub Releases**, download
  `FileConverter-<version>-win64.zip` — it contains
  `FileConverter.exe` plus `LICENSE`, `LICENSES`, `NOTICE` and
  this README — unzip anywhere and run `FileConverter.exe`
  (no installer). A copy of the exe is also in this repository's
  root; the canonical build output is
  `build\Release\FileConverter.exe`. To produce the release zip
  yourself, run `tools\make-release.ps1` after a build.
- Requires **Windows 10/11 64-bit**. No Python, no .NET, no runtime
  installs — everything except the Windows system libraries is static
  inside the `.exe` (verified with `dumpbin /dependents`; see
  `tools\verify-standalone.ps1`).
- Settings are saved to **`FileConverter.ini` next to the `.exe`**
  (written on exit, read at startup; delete it to reset to defaults).
  Sections: `[pdf]`, `[image]`, `[ocr]`, `[word]`, `[excel]`,
  `[text]`, `[app]` (including `lastOutputDir` and
  `openOutputFolderAfterConvert`).
- PDF output uses the **fonts installed on your Windows system**
  (Arial/Times/Consolas families and per-codepoint fallbacks are
  resolved from `C:\Windows\Fonts` at conversion time and embedded
  into the generated PDF).

## Features / conversion matrix

Inputs are detected by extension. Output formats offered in the
"Convert to:" dropdown are exactly the registered renderers. In the
matrix below, **✓** = implemented, **✓~** = implemented with the
best-effort/heuristic behaviour noted in *Known limitations*,
**—** = no renderer (not offered):

| Input ↓ \ Output → | PDF | Word | Excel | Text | Markdown | CSV | PNG | JPEG |
|---|---|---|---|---|---|---|---|---|
| Word `.docx` | ✓ | ✓ | ✓~ | ✓ | ✓ | ✓~ (first table) | ✓ | ✓ |
| Word legacy `.doc` | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ (marker tables) | ✓~ | ✓~ |
| Excel `.xlsx` | ✓ | ✓~ | ✓ | ✓ | ✓ | ✓ (first sheet/table) | ✓ | ✓ |
| Excel legacy `.xls` | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ |
| Text `.txt` | ✓ | ✓ | ✓~ | ✓ | ✓ | ✓~ | ✓ | ✓ |
| Markdown `.md` | ✓ | ✓ | ✓~ | ✓ | ✓ | ✓~ | ✓ | ✓ |
| CSV `.csv` | ✓ | ✓~ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ |
| Images PNG/JPG/BMP/TIFF/WebP/GIF | ✓ | ✓~ | ✓~ | ✓~¹ | ✓~¹ | — | ✓ | ✓ |
| Images SVG | ✓² | ✓~² | ✓~² | ✓~² | ✓~² | — | ✓² | ✓² |
| PDF | ✓³ | ✓~⁴ | ✓~⁴ | ✓ | ✓~ | ✓~ (first table) | ✓ | ✓ |

Notes:

- "Word" output is **`.docx`** only (there is no legacy `.doc`
  writer); "Excel" output is **`.xlsx`** only (no `.xls` writer).
- Image *output* is **PNG/JPEG only** (no BMP/TIFF/WebP/GIF/SVG
  writers). Multi-page documents produce one image per page
  (`name.png`, `name_p2.png`, …).
- ¹ Image → text formats yield the image's alt text unless OCR is
  enabled, in which case recognised text is appended (see *OCR*).
- ² SVG is rasterised at parse time (resvg): vectors and `<text>`
  are not preserved as editable content, and the SVG parser does
  not run OCR.
- ³ PDF → PDF re-renders the parsed document (layout is
  reconstructed, not copied page-for-page).
- ⁴ PDF → Word/Excel is a heuristic reconstruction from geometry
  (see *PDF reverse fidelity*, below) — editable content, not the
  original layout, formulas or styles.
- PDF → PNG/JPEG renders the original PDF pages directly with
  PDFium (pixel-faithful, no layout reconstruction); every other
  PDF output goes through the document model. Likewise,
  raster-image and SVG inputs transcode directly to PNG/JPEG at
  native size (JPEG EXIF orientation applied); image placement
  *inside* other formats (PDF/Word/Excel) still goes through the
  document model onto an A4 page. CSV output is not offered for
  raster-image/SVG inputs (enforced in the converter, matching
  the matrix above).

Legacy `.doc` support is a subset reader (OLE/CFB + piece table,
with FKP CHPX/PAPX formatting for the main story); `.xls` support
reads BIFF8 (Excel 97–2003) workbooks. CSV is first-table /
single-sheet only.

## OCR

OCR is available for scanned PDFs and for images converted to text
formats (and, with the searchable layer on, for image → PDF):

- **Scanned PDF:** a PDF page with no text layer is rendered to an
  image; if *"Auto OCR scanned PDF"* is on (OCR panel), the page is
  OCRed and the text is added. With *"Searchable text layer (OCR)"*
  on in the PDF panel and an image → PDF conversion, recognised
  text is overlaid as an invisible, extractable text layer over the
  page image.
- **Image → text:** with *"Enable OCR"* and *"OCR images (to text
  formats)"* on, raster images (and TIFF pages) are recognised to
  text for Text/Markdown (and the other writers).
- **Engines (Settings → OCR → Engine):** *Auto* tries the built-in
  **Windows OCR** (Windows.Media.Ocr, if a language pack for the
  chosen language is installed in Windows) and falls back to the
  embedded **Tesseract** engine. *Tesseract* uses the English
  (`eng`) trained data embedded in the `.exe` (~15 MB, unpacked to
  `%TEMP%\fileconverter_ocr\tessdata` on first use); other languages
  need a `tessdata` file on disk. *Windows* forces the OS engine.
- Toggles/options in the right-hand settings panel: Enable OCR,
  OCR images (to text formats), Auto OCR scanned PDF, Searchable
  text layer (OCR), Language, DPI, Preprocess, Preserve layout.
  OCR quality is best-effort: no orientation/OSD detection,
  multi-column pages can interleave, and the searchable overlay's
  word boxes are approximate (see *Known limitations*).

## PDF reverse fidelity (honesty note)

Converting **PDF → Word/Excel/Text/Markdown/CSV** reconstructs an
editable document from the PDF's extracted text and geometry
(PDFium text extraction): tables are inferred from column gaps, headings
from font-size ratios, lists from bullet/number prefixes. This is
a heuristic, not a layout copy — multi-column pages can interleave,
justified/ragged text can form false or missed tables, header/
footer bands are not separated, paragraph spacing is not recovered,
merged cells and column spans are not inferred, and right-to-left
or vertical text is not handled specially. Expect readable,
editable content with approximate structure, not a pixel-faithful
( or formula-faithful) recreation of the original file.

**Encrypted PDFs:** if a PDF is password-protected, the app prompts
for its password (once per file, kept only in memory for that
conversion — passwords are never written to `FileConverter.ini`).
Cancelling, or an empty/wrong password, fails that file; click
Convert to retry. User/owner passwords accepted via PDFium are
supported; certificate-encrypted PDFs are not.

## Building from source

Prerequisites: Visual Studio 2022 Build Tools (VCTools workload,
MSVC v143) with a Windows 10/11 SDK, CMake 3.24+, vcpkg, and a Rust
stable MSVC toolchain (≥ 1.89) for the resvg overlay port — cargo
from a rustup install lives in `%USERPROFILE%\.cargo\bin` (the port
finds it there even when it is not on `PATH`; the port build runs
`cargo build -p resvg-capi`).
From the repository root in PowerShell:

```powershell
git clone https://github.com/microsoft/vcpkg .vcpkg
.\.vcpkg\bootstrap-vcpkg.bat -disableMetrics
$env:VCPKG_ROOT = "$PWD\.vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_PDFIUM=ON -DFC_WITH_RESVG=ON -DFC_WITH_WINDOWS_OCR=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe   # core/parser/renderer checks (562)
.\build\Release\pdf_smoke.exe    # PDF/OCR round-trip checks (249)
powershell -ExecutionPolicy Bypass -File tools\verify-standalone.ps1
```

`$env:VCPKG_ROOT` must be set in each shell (the CMake preset reads
`$env{VCPKG_ROOT}`). The preset builds the `x64-windows-static`
triplet with the static MSVC runtime (`/MT`); outputs land in
`build\Release\` (`FileConverter.exe`, `core_smoke.exe`,
`pdf_smoke.exe`). Windows OCR headers are generated at configure
time from the SDK's `Windows.winmd` into `build\winrt_gen`
(nothing generated is checked in).

## Licenses

Licensed under Apache-2.0 — see `LICENSE`; third-party notices in
`LICENSES` (see also `NOTICE`).

The full upstream licence texts for every third-party component
linked into the single `.exe` are collected in the repo-root
**`LICENSES`** file (generated by `tools\make-licenses.ps1` from
the vcpkg-installed copyright files). Briefly:

- **PDFium 149.0.7809.0 — BSD-3-Clause.** Static prebuilt pinned
  via the vcpkg overlay port `vcpkg-overlays/pdfium`
  (kognitos/pdfium-static `chromium/7809` tarball, SHA-256/size
  pinned in the portfile; built with XFA and V8 disabled).
- **resvg 0.51.0 — Apache-2.0 OR MIT.** Built from the pinned
  upstream tag by `vcpkg-overlays/resvg` via cargo (`resvg-capi`,
  static MSVC CRT).
- **wxWidgets** — wxWindows Library Licence (LGPL-style with
  static-linking exception). **FriBidi** — LGPL-2.1-or-later,
  statically linked; corresponding sources for the LGPL
  components are available via the pinned vcpkg build (see
  *Building from source*), which is how this binary can be
  relinked with modified LGPL components.
- **Tesseract** — Apache-2.0. **Leptonica** — BSD-style.
  **HarfBuzz** — BSD/MIT-style.
  **libtiff** — BSD-style. **FreeType** — FTL (elected over GPL).
  **zstd** — BSD-3-Clause (elected over GPLv2).
  **zlib** — zlib licence. **pugixml** — MIT.

Test fixtures `real_sample.doc` / `real_sample.xls` are Apache POI
sample files (Apache-2.0). The bundled Tesseract English language
data (`assets/tessdata/eng.traineddata`, Apache-2.0, upstream
tesseract-ocr/tessdata) and the hand-authored application icon
(Apache-2.0, see `assets/icon/PROVENANCE.txt`) are likewise
covered in `LICENSES`. Per-phase build/verification detail,
limitation notes and evidence are in `docs/phase0-report.md` …
`docs/phase4-report.md`; the consolidated final report is
`docs/FINAL-REPORT.md`, and the MuPDF→PDFium+resvg migration
(Phases 1–6) is summarized in `docs/phase5-report.md`.

## Known limitations (summary)

- **Legacy `.doc`:** formatting comes from the FKP/CHPX/PAPX subset
  only — style *definitions* are not resolved, `Pcd.prm` overlays
  are not applied, many paragraph/character properties are skipped,
  header-story runs stay default, tables are marker-reconstructed
  (no widths/merges/shading), and footnotes/comments/textboxes,
  non-complex (CLX-less), encrypted and Word95/6 layouts are
  rejected/dropped.
- **Legacy `.xls`:** BIFF8 (Excel 97–2003) only in practice;
  style-XF inheritance unresolved, borders/pattern fills/charts/
  pivots/images/hyperlink targets not parsed, hidden rows/columns
  compressed out, coordinates clamped to the BIFF8 grid.
- **PDF → Word/Excel:** heuristic reconstruction (see above) —
  gap-based tables, size-based headings, no merged-cell or
  formula recovery, headers/footers not separated.
- **Searchable-PDF OCR overlay:** text boxes derive from recorded
  union bounds with a simple baseline approximation — extractable
  and in reading order, but boxes are approximate, not glyph-tight;
  bounds-less OCR output flows as visible following text instead.
- **PDF font embedding:** fonts are embedded **in full, no
  subsetting**, so generated PDFs are large (a Latin-only document
  embeds ~1 MB of compressed font; documents needing CJK fallback
  faces can reach many MB — the internal smoke PDF is ~13.5 MB).
- **PDF text styles/order:** underline and strikethrough are not
  recovered from PDF text (no per-character equivalent in PDFium),
  and mixed text+image pages order images after text blocks
  (approximation vs true content-stream interleave).
- **XFA / JavaScript PDFs:** the pinned PDFium build has XFA and
  V8 disabled (`pdf_enable_xfa=false`, `pdf_enable_v8=false`), so
  XFA forms and JavaScript are not processed by the PDF parser.
- Markdown subset (no HTML, reference links, indented code);
  animated GIFs give the first frame only; SVG is rasterised (no
  editable vectors, single page); image output is PNG/JPEG only;
  Excel output carries values (formulas/dates are flattened to
  display text by design of the document model); PDF pages with a
  native text layer are never OCRed, even if partly scanned.
  Full per-format lists are in `docs/FINAL-REPORT.md` and the
  phase reports.
