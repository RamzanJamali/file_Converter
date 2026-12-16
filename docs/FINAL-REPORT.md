# Final Report — File Converter (standalone C++)

Status: **FINAL POLISH complete.** One static `FileConverter.exe`
(~67.1 MB), no product-code changes in this final task (only
`.gitignore` additions and documentation), scripted real-GUI
conversion matrix **9/9 PASS**, standalone-folder proof **PASS**,
final verification (configure/build/tests/dumpbin) **PASS**.

## Architecture

All conversions funnel through one wx-free document model:

```
 input file ──► IParser (by Format) ──► fc::Document ──► IRenderer (by Format) ──► output file
                                              ▲
 GUI (wxWidgets, MainFrame/SettingsPanel)     │  ConvertService + ConverterRegistry
        │  JobQueue (worker thread) ──────────┘  (registerAllConverters)
        └─ Settings (FileConverter.ini next to the .exe)
```

- **`fc::Document`** (`src/core/DocumentModel.*`): sections (page
  setup, headers/footers), blocks (`Paragraph` with styled
  `TextRun`s, `Table` with cells, `ImageBlock` with bytes/MIME),
  styles, and plain-text extraction. Parsers produce it; renderers
  consume it; no format-to-format shortcuts exist.
- **Core** (`src/core/`): `Formats` (extension/`Format` enum),
  `ConverterRegistry` + `registerAllConverters()` (compile-guard
  driven registration), `ConvertService` (one-file conversion,
  OCR-context enrichment, encrypted-PDF password retry plumbing),
  `Job`/`JobQueue` (background queue with progress/cancel),
  `Options`/`Settings` (INI in the exe's directory).
- **Parsers** (`src/parsers/`, 15 registered): Text, Markdown, CSV,
  DOCX (OOXML via ZipReader+pugixml), XLSX, legacy DOC (CFB +
  piece table + FKP CHPX/PAPX), legacy XLS (BIFF8), PDF (MuPDF
  `stext` geometry), SVG (MuPDF rasterisation), and raster images
  PNG/JPEG/BMP/TIFF/WebP/GIF (Leptonica + libtiff multi-page).
- **Renderers** (`src/renderers/`, 8 registered): PdfRenderer (own
  PDF writer: HarfBuzz shaping, full font embedding, layout/
  pagination, OCR searchable overlay), DocxWriter, XlsxWriter,
  TextWriter, MarkdownWriter, CsvWriter, ImageWriter (PNG/JPEG via
  a temporary PDF + MuPDF rasterisation).
- **OCR** (`src/ocr/`): `IOcrEngine` interface with a Tesseract
  engine (embedded `eng.traineddata` resource, extracted to
  `%TEMP%\fileconverter_ocr\tessdata` on first use) and a Windows
  OCR engine (WinRT `Windows.Media.Ocr`, headers generated at
  configure time); `OcrService` implements Auto
  (Windows → Tesseract fallback) and is driven from
  `PdfParser`/`ImageParser` and the PDF renderer's overlay.
- **Util** (`src/util/`): ZipReader/ZipWriter (store+deflate,
  ZIP64-aware, size-bomb guard), OleCompoundFile (read-only CFB).
- **GUI** (`src/gui/`, `src/app/`): wxWidgets `MainFrame` (file
  list, dynamic output-format dropdown built from the registry,
  log, drag-drop/pickers) and `SettingsPanel` (PDF/image/OCR/
  Word/Excel/Text options matching the INI sections).

## Phase table

Detail for every row is in the linked phase report. Test totals
grow monotonically to the final **core_smoke 562 checks** /
**pdf_smoke 249 checks** (both reproduced in final verification,
below).

| Phase | Content | Report | Core tests after | PDF tests after |
|---|---|---|---|---|
| 0A/0B | CMake/vcpkg scaffold; static wxWidgets `/MT` build proven standalone | phase0 | — | — |
| 0C1–0C3 | Static-link probes: HarfBuzz+FriBidi+TIFF, Tesseract+Leptonica, MuPDF | phase0 | — | — |
| 1A | wx-free core: DocumentModel, Formats, registry/job interfaces | phase1 | 57 | — |
| 1B | ConvertService/JobQueue/Settings; wx GUI shell (static queue UI) | phase1 | 104 | — |
| 2A | TextParser + MarkdownParser | phase2 | 161 | — |
| 2B | PdfRenderer (own PDF writer) + `pdf_smoke` target | phase2 | 161 | 19 |
| 2C1 | ImageParser (raster → ImageBlocks, multi-page TIFF) | phase2 | 223 | 19 |
| 2C2 | Registry wiring, dynamic GUI output list, first scripted GUI E2E | phase2 | 223 | 41 |
| 2D | ZipReader + DocxParser (OOXML → Document) | phase2 | 269 | 41 |
| 2E | XlsxParser (+Excel number-format helpers) | phase2 | 315 | 41 |
| 3A | PdfParser (MuPDF stext → Document, geometry heuristics) | phase3 | 315 | 66 |
| 3B1 | TextWriter, MarkdownWriter, CsvWriter, CsvParser | phase3 | 372 | 68 |
| 3B2 | ZipWriter + DocxWriter (Document → .docx) | phase3 | 409 | 73 |
| 3B3 | XlsxWriter (Document → .xlsx) | phase3 | 445 | 78 |
| 3B4 | ImageWriter (Document → PNG/JPEG pages) | phase3 | 445 | 106 |
| 3E1a | OCR interface + Tesseract engine + OcrService | phase3 | 445 | 132 |
| 3E1b | OCR in PdfParser/ImageParser + GUI OCR toggles | phase3 | 445 | 171 |
| 3B5 | SvgImageParser (SVG → raster Document via MuPDF) | phase3 | 562† | 194 |
| 3E2 | Searchable-PDF OCR overlay in PdfRenderer | phase3 | 562† | 219 |
| 3E3 | Windows OCR (WinRT) + Auto fallback to Tesseract | phase3 | 562† | 234 |
| 3E4 | Encrypted-PDF password prompt plumbing (GUI + service) | phase3 | 562 | **249** |
| 4A1 | OleCompoundFile (CFB read-only parser) | phase4 | 476† | 171† |
| 4A2 | DocParser (legacy Word `.doc`) | phase4 | 510† | 171† |
| 4B | XlsParser (legacy Excel `.xls`, BIFF8) | phase4 | 558† | 171† |
| 4A2b | DocParser FKP formatting (CHPX/PAPX subsets) | phase4 | **562†** | 171† |
| Final polish | This task: tidiness, README/FINAL-REPORT, GUI matrix 9/9, standalone proof, root exe copy | this file | **562** | **249** |

† Merge-order note: Phase 4 was executed/merged between 3E1b and
3B5 (its reports verify against a core baseline of 445 and
pdf_smoke 171, unchanged by Phase 4's core-only additions:
445 → 476 → 510 → 558 → 562). The later Phase 3 subphases
(3B5, 3E2–3E4) then verified against the merged core total 562
while raising pdf_smoke 171 → 194 → 219 → 234 → 249. Final
totals, reproduced in final verification above: **core 562,
pdf 249**.

## Final conversion matrix (implementation status)

Registry at runtime (all-ON build, GUI log line verified in the
GUI matrix run and screenshot): **15 parsers, 8 renderers**.
Parsers: Text, Markdown, CSV, Doc, Xls, Docx, Xlsx, Pdf, Svg,
Png, Jpeg, Bmp, Tiff, Webp, Gif. Renderers: Pdf, Docx, Xlsx,
Text, Markdown, Csv, Png (ImageWriter), Jpeg (ImageWriter).
There are **no** `.doc`/`.xls` writers and **no**
BMP/TIFF/WebP/GIF/SVG writers.

✓ = implemented · ✓~ = implemented, best-effort/heuristic (see
*Known limitations*) · — = not offered

| Input ↓ \ Output → | PDF | Word (.docx) | Excel (.xlsx) | Text | Markdown | CSV | PNG | JPEG |
|---|---|---|---|---|---|---|---|---|
| `.docx` | ✓ | ✓ | ✓~ | ✓ | ✓ | ✓~ first table | ✓ | ✓ |
| `.doc` (legacy) | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ |
| `.xlsx` | ✓ | ✓~ | ✓ | ✓ | ✓ | ✓ first sheet | ✓ | ✓ |
| `.xls` (legacy, BIFF8) | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ | ✓~ |
| `.txt` | ✓ | ✓ | ✓~ | ✓ | ✓ | ✓~ | ✓ | ✓ |
| `.md` | ✓ | ✓ | ✓~ | ✓ | ✓ | ✓~ | ✓ | ✓ |
| `.csv` (input) | ✓ | ✓~ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ |
| Raster images PNG/JPG/BMP/TIFF/WebP/GIF | ✓ | ✓~ | ✓~ | ✓~¹ | ✓~¹ | — | ✓ | ✓ |
| SVG | ✓² | ✓~² | ✓~² | ✓~² | ✓~² | — | ✓² | ✓² |
| PDF | ✓³ | ✓~⁴ | ✓~⁴ | ✓ | ✓~ | ✓~ first table | ✓ | ✓ |

¹ Alt text unless OCR is enabled (then OCR text appended/first).
² Rasterised at parse time; no OCR in the SVG parser. ³ Re-render
of the parsed model, not a page copy. ⁴ Geometry-heuristic
reconstruction (see limitations).

## Verification evidence

### Final build (this task)

Configure (preset `msvc-static-release`, `$env:VCPKG_ROOT` set,
`-DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON
-DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON
-DFC_WITH_WINDOWS_OCR=ON -DFC_BUILD_TESTS=ON`): **PASS**, exit 0 —
`FC_HAVE_HARFBUZZ/FRIBIDI/TIFF/TESSERACT/MUPDF/PDF_RENDERER/
IMAGE_PARSER/DOCX_PARSER/XLSX_PARSER/PDF_PARSER/SVG_PARSER/
IMAGE_RENDERER/OCR_TESSERACT/WINDOWS_OCR` all `ON`; vcpkg: "All
requested packages are currently installed." Build: **PASS**,
exit 0.

- `core_smoke`: **562 checks, 0 failures, PASS** (exit 0).
- `pdf_smoke`: **249/249 checks passed, PASS** (exit 0). (Stderr
  noise from Leptonica temp-file workarounds and MuPDF's expected
  corrupt-fixture repair warnings is pre-existing and harmless.)
- `tools\verify-standalone.ps1` (dumpbin `/dependents`):
  **PASS**, exit 0 — **66 DLL dependents, all Windows system /
  `api-ms-win-*`** (named system DLLs include ADVAPI32, bcrypt,
  COMCTL32, COMDLG32, CRYPT32, GDI32, gdiplus, IPHLPAPI,
  KERNEL32, MSIMG32, ole32, OLEACC, OLEAUT32, RPCRT4, Secur32,
  SHELL32, SHLWAPI, USER32, UxTheme, WS2_32, WSOCK32, XmlLite);
  no MSVC-runtime or third-party DLLs.

### Executable sizes (final, `build\Release\`)

| Exe | Bytes |
|---|---|
| `FileConverter.exe` | 67,098,624 |
| `core_smoke.exe` | 3,557,888 |
| `pdf_smoke.exe` | 62,554,112 (test-only; carries MuPDF) |

`FileConverter.exe` was copied to the repo root
(`.\FileConverter.exe`, gitignored via `/FileConverter.exe`).
SHA-256 (both paths identical, verified with `Get-FileHash`):

```
6A7C63C52F2C107B…  (first 16: 6A7C63C52F2C107B)
6A7C63C52F2C107BA6C9E387B3CC9E1A7E38E58A09303222933A180088AF0B04 (full)
```

### Standalone-folder proof

`build\Release\FileConverter.exe` copied **alone** into
`%TEMP%\fc_standalone_test\` (no other files), launched with that
directory as the working directory: after 3 s the process was
alive with `MainWindowTitle == "File Converter"` and
`Responding == True`; it closed cleanly on `CloseMainWindow`
(no kill needed), and **`FileConverter.ini` was created next to
the exe** in that folder (settings-on-close; `[pdf]`/`[image]`/
`[ocr]`… sections present). Folder deleted afterwards. Result:
**PASS**. (No `FileConverter.ini` was left in `build\Release`.)

### Scripted real-GUI conversion matrix (9 cases)

Method (Phase 2C2 technique): per conversion, a fresh launch of
`build\Release\FileConverter.exe` with the destination preset via
`FileConverter.ini` next to the exe (`[app] lastOutputDir=<temp
out dir>`, `openOutputFolderAfterConvert=0`) before launch; files
added through the real native picker ("Select files to convert",
filename field AutomationId 1148, full path pasted + Enter);
foreground seized with the `AttachThreadInput` trick and physical
mouse clicks (wx controls expose no UIA Invoke/ExpandCollapse
patterns — they appear as `ControlType.Pane`); **Convert** clicked
physically; output polled ≤45 s and verified by magic bytes/
content; app closed via WM_CLOSE. The preset INI was removed after
every run, and all temp inputs/outputs were deleted afterwards.

Output-format selection, honestly: the dropdown's
`ExpandCollapsePattern` is unsupported on the wx `Pane` combo
(verified exception), the physical arrow-click popup items were
not exposed anywhere in the UIA RawView tree (verified), so the
format was selected by keyboard with **UIA readback** — the
combo's UIA Name was read after every Down/Up step until it equalled
the exact target item (discovered order: Plain text (.txt) (.txt) →
Markdown (.md) (.md) → CSV (.csv) (.csv) → Word (.docx) (.docx) →
Excel (.xlsx) (.xlsx) → PDF (.pdf) → PNG image (.png) (.png) →
JPEG image (.jpg) (.jpg)). Case (h) needed no movement (Text is
the default selection). GUI log `Succeeded:` lines were captured
per case.

| # | Conversion (real GUI) | Result | Evidence |
|---|---|---|---|
| a | temp `.txt` ("Matrix text hello 2468") → PDF | **PASS** | `%PDF` magic, 562,789 bytes (>10 KB) |
| b | `tests\fixtures\sample.docx` → PDF | **PASS** | `%PDF`, 3,362,529 bytes |
| c | `tests\fixtures\sample.xlsx` → PDF | **PASS*** | `%PDF`, 1,558,803 bytes |
| d | temp `.md` ("# Matrix MD … Body text 1357") → PDF | **PASS** | `%PDF`, 1,098,687 bytes |
| e | temp 64×32 blue PNG (System.Drawing) → PDF | **PASS** | `%PDF`, 1,531 bytes |
| f | `tests\fixtures\real_sample.doc` → PDF | **PASS** | `%PDF`, 563,593 bytes (legacy .doc) |
| g | `tests\fixtures\sample.xlsx` → Word (.docx) | **PASS** | `PK` zip magic (`504B0304…`), 2,956 bytes (>1 KB) |
| h | output of (a) PDF → Text | **PASS** | contains "Matrix text hello", 23 bytes |
| i | output of (a) PDF → PNG | **PASS** | PNG signature `89504E47…`, 41,565 bytes (>5 KB) |

\* Case (c) note (honest automation record): in the first full
matrix run, (c)'s two scripted attempts failed as
**FAIL-AUTOMATION** before any product behaviour — stuck at
"picker dialog not found" (the Add Files click did not open the
picker; foreground had not been acquired on attempt 1). No
product failure was claimed or observed. A targeted retry of (c)
only then **PASS**ed on its first attempt (evidence above, and
the screenshot below is that run). Final tally: **9/9 PASS**, no
product-code changes were made or needed, and no `Failed` row was
observed in the UI for any case.

Screenshot (real capture of the app window at the successful
final state of case (c)): `docs/gui-final-matrix.png` (53,542
bytes) — shows "Convert to: PDF (.pdf)", row `sample.pdf /
Succeeded / 100%`, and the log lines `Added 1 file(s).`,
`Queued 1 file(s) -> PDF`, `[sample.xlsx] Succeeded: …`.

## Known limitations (consolidated)

- **Legacy `.doc` (subset reader):** no formatting runs in the
  base reader (single default run per paragraph, default A4);
  FKP phase adds CHPX/PAPX char/paragraph subsets for the main
  story only. Style *definitions* are not resolved (incl.
  ToggleOperand), `Pcd.prm` overlays are not applied, sprms
  beyond the implemented tables (indents, tabs, line spacing,
  borders/shading, many char effects, eastAsia/symbol/complex-
  script font slots, table-row PAPX) are skipped by size,
  header-story runs stay default, headers only via PlcfHdd
  story 7 of section 0, tables are marker-reconstructed (no
  widths/merges/shading), footnotes/comments/endnotes/textboxes
  dropped; non-complex (CLX-less), encrypted and Word95/6 files
  rejected.
- **Legacy `.xls`:** BIFF8 only in practice (BIFF5/older attempted
  with BIFF8 layouts will garble or error; pre-BIFF5 rejected);
  1-byte strings decoded as CP1252 regardless of CODEPAGE;
  style-XF inheritance (`ixfParent`) unresolved; borders not
  parsed; patterned fills ignored (solid only); row heights and
  hidden rows/columns compressed out (hidden sheets included);
  hyperlinks basic (URL not parsed); charts/pivots/images/drawings
  skipped; print titles/headers/footers/fit-to-page ignored
  (paper/orientation/margins honoured); grid clamped to BIFF8
  limits (65535×255); SummaryInformation not read.
- **PDF → Word/Excel/Text/Markdown/CSV (heuristic reconstruction):**
  gap-based table detection (≥60% shared-break support; ragged/
  justified text can false-positive or miss), `hasHeaderRow`
  always false, no merged/spanning inference, reading order =
  stext order (multi-column can interleave), LTR horizontal text
  assumed (RTL/vertical not handled), header/footer bands not
  separated, paragraph spacing not recovered, heading levels from
  size-ratio vs document median (levels 5–6 never produced),
  list detection can misread body text starting "- "/"12. ",
  space-insertion is an edge-to-edge gap heuristic, PageSetup
  always Custom with zero margins.
- **Searchable-PDF OCR overlay:** bounds-less OCR flows as visible
  following text; only a contiguous OCR group immediately after
  its image is overlaid; overlay positions derive from recorded
  union bounds + a simple baseline approximation — extractable
  in reading order but boxes are approximate, not glyph-tight
  (upstream line boxes can be whole-page fallbacks).
  Pages with a native text layer are never OCRed (even partly
  scanned pages).
- **OCR generally:** English Tesseract data embedded only (other
  languages need on-disk tessdata; Windows OCR needs the OS
  language pack); Auto = Windows OCR first, then Tesseract;
  no OSD/orientation detection; no heading/list/table inference
  from OCR (gap+size grouping only); preprocessing best-effort
  (retry-on-original only when no lines found); Windows OCR
  reports confidence 0.0 and ignores preprocess/dpi/
  preserveLayout options; embedded data extraction needs a
  writable `%TEMP%`; the encrypted-PDF GUI prompt itself was
  covered by compile/startup/`pdf_smoke` tests, not by an
  interactive scripted GUI run (Phase 3E4).
- **PDF generation:** fonts embedded **in full, no subsetting**
  (Latin-only ≈1.2 MB compressed for Arial regular+bold; CJK
  fallback faces push files to many MB — internal smoke PDF
  13,471,834 bytes); primary resolution skips `.ttc` files;
  codepoints no resolver covers render as `.notdef` with no
  ToUnicode entry; non-JPEG images re-encoded via Leptonica
  (alpha flattened); tables: rowspan basic, rows taller than a
  page overflow, header/footer = paragraphs only; lists use
  simple indent+prefix (no hanging indent).
- **Word/Excel writers:** model limits propagate — no hyperlink
  URLs, footnotes/fields/textboxes in .docx (images always inline
  in their own paragraph, no dedup; shared bullet/decimal
  numbering restarts; borders always emitted); .xlsx carries
  values only (formulas/dates flattened to display text by the
  parser/model, coarse number-format inference, row heights
  automatic, print titles row 1 only, images anchored
  sequentially below content, column widths inverse-approximate).
- **Images:** animated GIFs = first frame only; only TIFF is
  multi-page on input; ImageWriter goes through a temporary PDF
  (full shaping pass per conversion), PNG/JPEG output only,
  multi-page = multiple files (`_p<N>` siblings, stale siblings
  not cleaned), dpi clamped 36–1200 (very large/slow at 1200),
  device-RGB only (no alpha/CMYK preservation). SVG is rasterised
  at parse (≤100 pages, opaque RGB over white, no text
  extraction, no OCR in the SVG parser).
- **Text/Markdown/CSV edges:** Markdown subset only (no HTML,
  reference links/images, autolinks, indented code, nested
  blockquotes; link URLs dropped by the model); MarkdownWriter
  cannot emit blockquotes or links (single-run monospace ⇒ fence
  heuristic); CSV is first-table/single-sheet only; TextWriter
  images degrade to alt text/`[Image]`; accepted text encodings
  are exactly UTF-8/UTF-16LE/Windows-1252 by name.
- **Licensing TODO:** MuPDF is AGPL-3.0-or-later — distributing
  this binary needs licence advice (AGPL compliance or a
  commercial MuPDF licence); a collected `LICENSES` file is
  still TODO (see README).

## File layout map

Repository root: `FileConverter.exe` (final copy, this task;
gitignored), `README.md`, `CMakeLists.txt`, `CMakePresets.json`
(preset `msvc-static-release`), `vcpkg.json` (pinned baseline
`c39b22bc…`; deps: wxwidgets, harfbuzz, fribidi, tiff, tesseract,
libmupdf, zlib, freetype, pugixml), `.gitignore`.

- `src/main.cpp`, `src/app/` (App), `src/core/` (DocumentModel,
  Formats, IConverter, ConverterRegistry, RegisterConverters,
  ConvertService, Job/JobQueue, Options, Settings),
  `src/parsers/` (Text, Markdown, Csv, Docx, Xlsx, Doc, Xls, Pdf,
  SvgImage, Image + TextDecode + ExcelNumberFormat),
  `src/renderers/` (Pdf, Docx, Xlsx, Text, Markdown, Csv, Image),
  `src/ocr/` (IOcrEngine, OcrService, TesseractEngine,
  WindowsOcrEngine), `src/util/` (ZipReader, ZipWriter,
  OleCompoundFile), `src/gui/` (MainFrame, SettingsPanel).
- `tests/core_smoke.cpp`, `tests/pdf_smoke.cpp`,
  `tests/fixtures/` (`sample.docx`, `sample.xlsx` generated fixtures;
  `real_sample.doc`/`real_sample.xls` Apache POI samples;
  `make_fixtures.ps1`).
- `tools/verify-standalone.ps1` (dumpbin dependents check).
- `assets/tessdata.rc` + `assets/tessdata/eng.traineddata`
  (embedded Tesseract English data, ~15.4 MB).
- `docs/` — `phase0-report.md` … `phase4-report.md`,
  `gui-e2e-2c2.png` (Phase 2C2 GUI E2E), `gui-final-matrix.png`
  (this task's GUI matrix screenshot), `FINAL-REPORT.md` (this file).
- `build/Release/` — `FileConverter.exe`, `core_smoke.exe`,
  `pdf_smoke.exe` (build output; `FileConverter.ini` appears here
  only transiently when the build-dir exe runs — none is left).

## Final-polish tidiness record

Removed in this task (repo root): stray build intermediates
`DocumentModel.obj`, `ExcelNumberFormat.obj`, `Formats.obj`,
`manual.obj`, `XlsxParser.obj`, `XlsxWriter.obj`, `ZipReader.obj`,
`ZipWriter.obj`; and `build\Release\FileConverter.ini` (leftover
settings from earlier GUI runs). No `fc_*` files and no stray
`.pdf`/`.docx`/`.ini` files were present in the repo root.
`.gitignore` gained `/FileConverter.exe` and `FileConverter.ini`.
No product code was changed; no git init/commit was performed.
All GUI-matrix temp inputs/outputs, the standalone-test folder,
and every intermediate `FileConverter.ini` were cleaned up.
