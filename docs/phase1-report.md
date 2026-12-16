# Phase 1 Report

Status: Phase 1A wx-free core layer: DONE

## Phase 1A — wx-free core layer (DocumentModel, formats, options, jobs, parser/renderer registry, settings) + console smoke test

Phase 1A adds a purely standard-library C++20 core layer under `src/core/`
(no wxWidgets includes anywhere in `src/core/`), wires it into the existing
`FileConverter` target and an optional `core_smoke` console test, and leaves
the Phase 0 GUI spike (`src/main.cpp`) functionally untouched.
`docs/phase0-report.md` is preserved unchanged.

### Files created

| File | Contents |
|---|---|
| `src/core/DocumentModel.hpp` (+ `DocumentModel.cpp`) | `Color`, `RectD`, `TextSource`, `RunStyle`, `TextRun`, `Alignment`, `ListKind`, `Paragraph`, `TableCell`, `Table`, `ImageBlock`, `Block` (`std::variant`), `PageKind`, `PageSetup`, `Section`, `Document`, with `plainText()` helpers. |
| `src/core/Formats.hpp` (+ `Formats.cpp`) | `Format` enum; `formatFromExtension()` (accepts `.docx`, `docx`, and full paths like `C:\x\a.PDF`, case-insensitive, last extension wins); `extensionForFormat()`, `displayName()`, `mimeForFormat()`. |
| `src/core/Options.hpp` | Header-only: `MarginsMm`, `PageChoice`/`PageOptions`, `PdfOptions`, `ImageOptions`, `OcrEngineChoice`/`OcrOptions`, `WordOptions`, `ExcelOptions`, `TextOptions`, `ConversionOptions`. |
| `src/core/Job.hpp` | Header-only: `JobStatus`, `ConversionJob`, `IProgressSink`, `ConversionContext` (`isCancelled()` / `report()`, null-safe). |
| `src/core/IConverter.hpp` | Header-only: `ConvertResult`, `IParser`, `IRenderer` interfaces. |
| `src/core/ConverterRegistry.hpp` (+ `ConverterRegistry.cpp`) | Owns parsers/renderers (`unique_ptr`); `addParser`/`addRenderer`, null-safe `findParser`/`findRenderer` (`nullptr` if absent), `parserFormats()`/`rendererFormats()`, `canConvert()`. |
| `src/core/Settings.hpp` (+ `Settings.cpp`) | wx-free INI persistence: `AppSettings`, `saveSettings()`, `loadSettings()`. |
| `tests/core_smoke.cpp` | Console smoke test (no framework, tiny `CHECK` macro): document model, formats, option defaults, settings roundtrip, registry stubs, cancellation flag. |

All core/test includes use the `src`-root style `#include "core/..."`;
`src` is on the include path of both `FileConverter` and `core_smoke`.

### Files edited

- `CMakeLists.txt` (surgical only):
  - `FC_CORE_SOURCES` = `DocumentModel.cpp`, `Formats.cpp`,
    `ConverterRegistry.cpp`, `Settings.cpp` (Options/Job/IConverter are
    header-only), added to `FileConverter` via `target_sources`.
  - `src` added to `FileConverter`'s `target_include_directories`
    (existing `${wxWidgets_INCLUDE_DIRS}` unchanged).
  - New `option(FC_BUILD_TESTS "Build core_smoke test" OFF)`; when ON,
    builds console executable `core_smoke` from `tests/core_smoke.cpp`
    plus `${FC_CORE_SOURCES}` (global C++20 / MSVC runtime settings
    inherited; not a WIN32-subsystem app).
  - All `FC_WITH_*` probe blocks, including the LibArchive per-config
    workaround, are untouched.
- `docs/phase1-report.md` — this report (new file).
- No other files edited. `src/main.cpp` was not modified; no converter
  implementations beyond test stubs; no new vcpkg dependencies; no git commit.

### Design decisions

- **Units:** `DocumentModel` sizes/positions are PDF points (1/72") —
  `PageSetup` (A4 = 595.28 × 841.89 pt, ~20 mm margins = 56.7 pt),
  `RunStyle::fontSizePt`, paragraph spacing, table column widths/border,
  image sizes, OCR bounds. Millimetres appear only in the options layer
  (`Options.hpp` margins/custom page size), as user settings.
- **`plainText()` joining:** `Paragraph` concatenates run texts with no
  separator; `TableCell` joins paragraphs with `'\n'`; `Document` joins
  blocks with `'\n'`, table rows with `'\n'` and cells within a row with
  `'\t'` (header → blocks → footer per section); image blocks contribute
  their `altText` only. Empty blocks contribute nothing.
- **Formats:** a trailing-dot name (`"file."`) and unrecognised/no
  extensions yield `Format::Unknown`; a bare token with no dot is treated
  as the extension itself, so both `".docx"` and `"docx"` work and
  `"noext"` is `Unknown`. Canonical extensions: `Jpeg → ".jpg"`,
  `Tiff → ".tiff"`, `Text → ".txt"`, `Markdown → ".md"`,
  `Unknown → ""` (and `application/octet-stream` MIME).
- **Registry duplicate behaviour:** registering a second parser/renderer
  for a format already present **replaces** the previous instance (old one
  destroyed, position preserved); a null `unique_ptr` is ignored.
  `canConvert(from, to)` is true iff a parser for `from` **and** a renderer
  for `to` are both registered; `Unknown` on either side is never
  convertible.
- **Settings authoritative fields (single source of truth):**
  `AppSettings` has exactly three fields — `ConversionOptions defaults`,
  `std::string lastOutputDir`, `bool openOutputFolderAfterConvert`.
  There is deliberately **no** separate `autoOcrScannedPdf` or
  `lastLanguage` field: `defaults.ocr.autoOcrScannedPdf` and
  `defaults.ocr.language` are authoritative and must be read/written
  directly (no mirroring to keep in sync).
- **Settings INI format:** sections `[pdf]` (`dpi`, `jpegQuality`,
  `fitToPage`, `searchableTextLayer`, `page` = A4|Letter|A3|Custom,
  `landscape`, `customWidthMm`, `customHeightMm`, `margin{Top,Right,
  Bottom,Left}Mm`), `[image]` (`format` as extension e.g. `png`,
  `dpi`, `quality`), `[ocr]` (`language`, `dpi`, `preprocess`,
  `preserveLayout`, `autoOcrScannedPdf`, `engine` =
  Auto|Tesseract|Windows), `[word]` (`editable`, `pageImageFallback`,
  `fallbackImageDpi`), `[excel]` (`fitToPage`, `repeatHeaderRow`,
  `sheetName`, `pageImageFallback`, `fallbackImageDpi`), `[text]`
  (`encoding`, `wrapWidth`), `[app]` (`lastOutputDir`,
  `openOutputFolderAfterConvert`). Booleans are written as `1`/`0`.
  Parsing trims whitespace, ignores blank lines, `#`/`;` comments and
  unknown sections/keys, matches keys and enum/boolean values
  case-insensitively, and accepts `1/0`, `true/false`, `yes/no`, `on/off`.
  Absent keys keep their current `inout` values; invalid numbers/booleans
  are ignored rather than failing the load.
- **`loadSettings` contract:** returns `true` if the file was opened and
  read; returns `false` if the file is absent/cannot be opened, leaving
  `inout` completely unchanged (defaults retained). `saveSettings`
  truncates/writes the whole file and returns `false` with `error` set if
  it cannot be opened/written (parent directories are not created).

### Verification

Commands run (from repo root, each shell block setting the vcpkg root):

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
```

- Configure: **PASS**, exit 0. All five probes still ON
  (`FC_HAVE_HARFBUZZ=ON`, `FC_HAVE_FRIBIDI=ON`, `FC_HAVE_TIFF=ON`,
  `FC_HAVE_TESSERACT=ON`, `FC_HAVE_MUPDF=ON`); vcpkg reported
  `All requested packages are currently installed.`
- Build: **PASS**, exit 0, no warnings shown. Output excerpts:

  ```
  main.cpp
  DocumentModel.cpp
  Formats.cpp
  ConverterRegistry.cpp
  Settings.cpp
  FileConverter.vcxproj -> build\Release\FileConverter.exe
  core_smoke.cpp
  DocumentModel.cpp
  Formats.cpp
  ConverterRegistry.cpp
  Settings.cpp
  core_smoke.vcxproj -> build\Release\core_smoke.exe
  ```

- `core_smoke` (57 checks: document model incl. heading/body/table/image
  and `plainText()` joins, format mapping incl. `a.PDF`/`photo.JPG`/
  `sheet.XLSX`/`noext`, option defaults `pdf.dpi==300`,
  `ocr.language=="eng"`, `excel.sheetName=="Sheet1"`, settings roundtrip
  via `%TEMP%\fc_settings_test.ini` — pdf dpi 150, ocr language `deu`,
  left margin 25, sheet `Data` — plus missing-file behaviour, registry
  `FakeParser`/`FakeRenderer` stubs incl. `canConvert(Docx,Pdf)` true and
  `canConvert(Svg,Pdf)` false, and `ConversionContext::isCancelled()`):

  ```
  core_smoke: 57 checks, 0 failures
  PASS
  ```
  Exit code 0. Executable size 372,736 bytes.

- GUI smoke (start `FileConverter.exe`, wait 3 s, kill):
  `SMOKE PASS: FileConverter process running after 3s PID=17876` / stopped.
- GUI exe size: **43,486,208 bytes** (Phase 0 final: 43,485,696 bytes;
  +512 bytes from the now-linked core sources; GUI behaviour unchanged).
- Standalone check (`powershell -ExecutionPolicy Bypass -File
  tools\verify-standalone.ps1`): **PASS**, exit 0. Full output:

  ```
  Executable: build\Release\FileConverter.exe
  dumpbin:    C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207\bin\Hostx64\x64\dumpbin.exe

  ADVAPI32.dll -> OK
  bcrypt.dll -> OK
  COMCTL32.dll -> OK
  CRYPT32.dll -> OK
  GDI32.dll -> OK
  gdiplus.dll -> OK
  IPHLPAPI.DLL -> OK
  KERNEL32.dll -> OK
  MSIMG32.dll -> OK
  ole32.dll -> OK
  OLEACC.dll -> OK
  RPCRT4.dll -> OK
  Secur32.dll -> OK
  SHELL32.dll -> OK
  SHLWAPI.dll -> OK
  USER32.dll -> OK
  UxTheme.dll -> OK
  WS2_32.dll -> OK
  WSOCK32.dll -> OK

  PASS: no non-system/third-party DLL dependencies found.
  ```

  Identical verdict/list to the Phase 0C3 run (same 20 system DLLs);
  core sources added no DLL dependencies and no edit to
  `verify-standalone.ps1` was needed.

### Constraints honoured

No GUI/behaviour edits (`src/main.cpp` untouched), no converter
implementations beyond the `core_smoke` stubs, no new vcpkg dependencies,
no git commit, `docs/phase0-report.md` preserved, LibArchive workaround
and all `FC_WITH_*` probe blocks unchanged.

---

## Phase 1B-core — ConversionJob id, ConvertService orchestration, threaded JobQueue

Status: Phase 1B-core (wx-free): DONE

Phase 1B-core adds the conversion orchestration layer on top of the
Phase 1A core: a per-job `id`, a `convertFile()` service that drives one
registry parser/renderer pair end to end, and a sequential single-worker
`JobQueue` that runs conversions on a background thread with progress
callbacks. Everything remains wx-free; `src/main.cpp` was not edited
(the only change to `CMakeLists.txt` is two added core source files).

### Files created / edited

Created:

| File | Contents |
|---|---|
| `src/core/ConvertService.hpp` (+ `ConvertService.cpp`) | `ConvertResult convertFile(const ConverterRegistry&, ConversionJob&, const ConversionContext&)` — the orchestration described below. |
| `src/core/JobQueue.hpp` (+ `JobQueue.cpp`) | `JobQueue` — threaded FIFO queue (single worker) with `enqueue`/`cancel`/`cancelAll`/`snapshot`/`busy`/`start`/`shutdown`. |

Edited:

- `src/core/Job.hpp` — added `std::string id;` as the **first** field of
  `ConversionJob`. No other changes.
- `CMakeLists.txt` — added `src/core/ConvertService.cpp` and
  `src/core/JobQueue.cpp` to `FC_CORE_SOURCES` (linked into both
  `FileConverter` and `core_smoke`). Nothing else touched.
- `tests/core_smoke.cpp` — appended Phase 1B checks (see Verification);
  all 57 Phase 1A checks kept unchanged.
- `docs/phase1-report.md` — this section.

### ConvertService semantics (`convertFile`)

Steps execute in this exact order, reporting through
`ConversionContext::report()` at every status/progress change:

1. If `ctx.isCancelled()` up front → `Cancelled` path: status
   `Cancelled`, `errorMessage = "Cancelled"`, report, return
   `{false, "Cancelled"}`.
2. Format derivation, stored back into the job: `inputFormat == Unknown`
   → `formatFromExtension(job.inputPath)`; `outputFormat == Unknown` and
   `outputPath` non-empty → `formatFromExtension(job.outputPath)`.
3. Either format still `Unknown` → fail:
   `"Could not determine input/output file format from extension."`
4. `!std::filesystem::exists(job.inputPath)` → fail:
   `"Input file not found: <path>"` (checked with `error_code` overload).
5. Empty `outputPath` → derived as
   `parent(input) / (stem + "_converted" + extensionForFormat(outputFormat))`
   (e.g. `C:\tmp\fc_input.txt` → `C:\tmp\fc_input_converted.pdf`).
6. Parser lookup fails → `"No parser registered for <displayName> files yet."`;
   renderer lookup fails → `"No renderer registered for <displayName> files yet."`
7. Status `Running`, `progress = 0.05`, report.
8. `parser->parse(...)`; if cancelled now → `Cancelled` path; else if the
   parse result carries an error, fail with that error verbatim.
9. `progress = 0.5`, report; `renderer->render(...)`; cancelled check as
   above; render error fails verbatim.
10. Success: status `Succeeded`, `progress = 1.0`, `errorMessage` cleared,
    report, return `{true, ""}`.

Failure helper (parser/renderer errors, format/existence/registry
failures): status `Failed`, `errorMessage = <msg>`, report, return
`{false, <msg>}`. Cancellation takes precedence over a parse/render error
when both are present. Error strings table:

| Situation | `errorMessage` / `ConvertResult.error` |
|---|---|
| Cancelled (before/during) | `"Cancelled"` |
| Unknown input or output format | `"Could not determine input/output file format from extension."` |
| Missing input file | `"Input file not found: <job.inputPath>"` |
| No parser registered | `"No parser registered for <displayName(inputFormat)> files yet."` |
| No renderer registered | `"No renderer registered for <displayName(outputFormat)> files yet."` |
| Parser/renderer returned error | that error string, verbatim |

### JobQueue semantics

- **Single worker, FIFO:** one worker thread pops jobs from a deque in
  enqueue order; only one handler invocation runs at a time (`busy()` —
  atomic — is `true` while a handler is executing).
- **IDs:** `enqueue()` assigns `"job-N"` from a monotonic counter
  (under mutex), forces `status = Queued`, stores the job, wakes the
  worker, then invokes the update callback with a snapshot copy **after
  unlocking**; it returns the assigned id.
- **Progress sink:** the worker builds a `ConversionContext` whose
  `IProgressSink` merges `status`/`progress`/`errorMessage` from each
  reported job into the stored copy under the mutex and then invokes
  the update callback after unlocking. The handler receives a
  **worker-local copy** of the job; the stored job is updated only via
  the sink merge and the final store when the handler returns, so
  `snapshot()` can never race handler mutations. The callback is never
  invoked while the internal mutex is held (it may call
  `snapshot()`/`busy()`/`cancel()` re-entrantly), and exceptions thrown
  by the callback are swallowed so the worker thread survives.
- **Final status reconciliation after the handler returns:** an existing
  `Cancelled` status is kept; otherwise a set cancel flag forces
  `Cancelled`/`"Cancelled"` (unless the handler already finished
  `Succeeded` successfully); otherwise a failed result with status still
  `Running`/`Queued` becomes `Failed` with the result's error; otherwise
  a successful result with status still `Running`/`Queued` (handler did
  not set a final status) becomes `Succeeded` with `progress = 1.0`.
  Handler exceptions are caught (`std::exception::what()`, or
  `"Unknown exception"`; `"No handler"` if no handler was supplied) and
  fed through the same reconciliation instead of killing the worker.
- **Cancel:** `cancel(id)` / `cancelAll()` only set the per-job atomic
  cancel flag — they never write job fields from another thread. The
  transition to `Cancelled` happens cooperatively: a running handler
  observes `ctx.isCancelled()` (ConvertService checks after parse and
  after render), and a not-yet-started job is marked `Cancelled` by the
  worker without invoking the handler.
- **`start()`** is idempotent and spawns the worker; jobs enqueued
  before `start()` are queued and run once it starts.
- **`shutdown()` (idempotent; also called by the destructor):** sets the
  stop flag, cancels **all** known jobs, wakes the worker, and joins it.
  The in-flight job stops cooperatively via its cancel flag; still-queued
  jobs are drained and marked `Cancelled` without running the handler.
  A second `shutdown()` is a no-op.
- **Enqueue after shutdown is dropped (documented behaviour):** the job
  is not queued, no update callback fires, `snapshot()` is unchanged,
  and `enqueue()` returns an empty string. `start()` after `shutdown()`
  is likewise a no-op — the queue never restarts.
- **Deviations from the letter of the spec:** (a) the handler mutates a
  worker-local copy rather than the stored job (see sink note above;
  externally observable behaviour via `snapshot()`/callbacks is the same
  but race-free); (b) `enqueue()` after shutdown returns `""` to signal
  the drop; (c) success-without-final-status and exception handling as
  described under reconciliation. No public API beyond the spec was added
  (copy operations are deleted; the class is mutex/thread-owning).

### Verification

Commands run (from repo root, each shell block setting the vcpkg root):

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
```

- Configure: **PASS**, exit 0; all five probes still ON.
- Build: **PASS**, exit 0, no warnings shown:

  ```
  ConverterRegistry.cpp
  ConvertService.cpp
  JobQueue.cpp
  FileConverter.vcxproj -> build\Release\FileConverter.exe
  core_smoke.cpp
  core_smoke.vcxproj -> build\Release\core_smoke.exe
  ```

- `core_smoke`: **104 checks, 0 failures, PASS** (57 Phase 1A checks +
  47 new Phase 1B checks; run three consecutive times with identical
  results, exit 0 each). New coverage:
  - `FakeTextParser` (whole file → 1 section / 1 paragraph) and
    `FakePdfRenderer` (writes `doc.plainText()`) registered for
    Text → Pdf; direct `convertFile` on `%TEMP%\fc_input.txt`
    (`"hello queue"`, empty `outputPath`, explicit `outputFormat=Pdf`)
    derives `inputFormat=Text` and output
    `%TEMP%\fc_input_converted.pdf`, ends `Succeeded` at
    `progress == 1.0`, and the output file contains `"hello queue"`.
    (One test-only fix during development: MSVC's
    `temp_directory_path()` may end with a separator, so the parent-path
    comparison trims trailing separators — implementation unaffected.)
  - Missing parser: explicit `Svg -> Pdf` against an empty registry →
    `!ok`, `Failed`, error contains `"No parser"`.
  - Pre-cancelled context (atomic flag `true`): `!ok` with
    `"Cancelled"`, status `Cancelled`, and no output file created.
  - `JobQueue` end-to-end: handler wraps `convertFile`; update callback
    counts invocations and records last status per id under a mutex.
    `start()` called twice (idempotent); two jobs enqueued to distinct
    outputs; both ids non-empty and unique; polling `snapshot()` every
    50 ms reaches both `Succeeded` well within 5 s; both output files
    exist with `"hello queue"`; `busy()` clears; update count > 0 and
    final per-id statuses are `Succeeded`;
    `cancelAll()` + double `shutdown()` are safe; a post-shutdown
    `enqueue()` returns `""`, does not grow the snapshot, and creates no
    file. Temp inputs/outputs are cleaned up afterwards.
- GUI smoke (start `FileConverter.exe`, wait 3 s, kill):
  `SMOKE PASS: FileConverter process running after 3s PID=2260` / stopped.
- Exe sizes: `FileConverter.exe` **43,486,208 bytes** (unchanged from
  Phase 1A — the new core units are referenced only by `core_smoke`, so
  the GUI link is byte-size identical); `core_smoke.exe` 433,152 bytes.
- Standalone check (`powershell -ExecutionPolicy Bypass -File
  tools\verify-standalone.ps1`): **PASS**, exit 0 — same 20 system DLLs,
  `PASS: no non-system/third-party DLL dependencies found.`

### Constraints honoured

No GUI edits (`src/main.cpp` untouched; CMake change limited to the two
`FC_CORE_SOURCES` entries), no real converter implementations (only
`core_smoke` fakes), no new dependencies, no git commit,
`docs/phase0-report.md` preserved.

---

## Phase 1B-GUI — real (converter-less) GUI shell on the Phase 1 core

Status: Phase 1B-GUI: DONE

Phase 1B-GUI replaces the Phase 0 spike window with the real File
Converter GUI shell. The shell is fully wired to the Phase 1A/1B core
(`AppSettings` persistence, `ConversionOptions` editing, and the
`JobQueue` + `convertFile` pipeline), but **no parsers/renderers are
implemented or registered yet**: `MainFrame` owns an empty
`fc::ConverterRegistry`, so every conversion honestly ends as a per-file
`Failed` row with
`"No parser registered for <displayName> files yet."` from
`ConvertService`. No fake converters were added to the app (the
`FakeParser`/`FakePdfRenderer` stubs remain only inside `core_smoke`).

### Files created / edited

Created:

| File | Contents |
|---|---|
| `src/app/App.hpp` (+ `App.cpp`) | `FileConverterApp : public wxApp` holding `fc::AppSettings m_settings` and `m_settingsPath`. `OnInit()` derives the exe directory via `wxStandardPaths::Get().GetExecutablePath()` + `wxFileName`, sets `m_settingsPath = <exeDir>/FileConverter.ini`, calls `fc::loadSettings()`, then creates/shows `MainFrame(settings, path)` and `SetTopWindow(frame)`. |
| `src/gui/MainFrame.hpp` (+ `MainFrame.cpp`) | Main window (1180x720, min 900x560, title `File Converter`): file list, output-format/destination controls, Convert/Cancel/Open Output Folder, overall gauge, log, drop targets, job-queue wiring, settings save on close/destruction. |
| `src/gui/SettingsPanel.hpp` (+ `SettingsPanel.cpp`) | Scrolling (`wxScrolledWindow`, `SetScrollRate(0,10)`) settings editor with PDF/Image/OCR/Word/Excel/Text `wxStaticBoxSizer` sections; `setOptions()` / `applyTo()` map every control to/from `fc::ConversionOptions`. |

Edited:

- `src/main.cpp` — spike replaced by exactly
  `#include "app/App.hpp"` + `wxIMPLEMENT_APP(FileConverterApp);`
  (the `FC_HAVE_*` version logging moved into `MainFrame`'s initial log,
  using the same library version calls/labels as the old spike).
- `CMakeLists.txt` — one added line only:
  `target_sources(FileConverter PRIVATE src/app/App.cpp src/gui/MainFrame.cpp src/gui/SettingsPanel.cpp)`
  (`core_smoke` unchanged; all `FC_WITH_*` probe blocks and the
  LibArchive workaround untouched).
- `docs/phase1-report.md` — this section.

### Control / settings mapping (`SettingsPanel`)

Each section is a `wxStaticBoxSizer` inside the vertical sizer.
Slider+spin pairs use a `SliderSpin{slider, spin, valueLabel}` helper
(`MakeSliderSpin`): a row of label / slider (proportion 1) / spin ctrl /
value-label-with-unit, with `wxEVT_SLIDER` and `wxEVT_SPINCTRL` bindings
keeping slider, spin and label synchronised (clamped to range).
`applyTo() const` reads every control and guards every `wxChoice` with
`GetSelection() != -1` (a missing selection leaves the field unchanged);
`setOptions()` pushes every field.

| Section | Controls | `ConversionOptions` fields |
|---|---|---|
| PDF | page `wxChoice` [A4, Letter, A3, Custom]; Landscape checkbox; custom width/height `wxSpinCtrlDouble` (10-1000 mm); 4 margin spins (0-50 mm, step 0.5, 1 digit); DPI slider+spin (72-600); JPEG quality slider+spin (10-100); Fit to page; Searchable text layer | `pdf.page.{choice,landscape,customWidthMm,customHeightMm,margins}`, `pdf.{dpi,jpegQuality,fitToPage,searchableTextLayer}` |
| Image | format `wxChoice` [PNG, JPEG, BMP, TIFF, WebP, GIF]; DPI slider+spin; quality slider+spin | `image.{format,dpi,quality}` |
| OCR | language `wxTextCtrl`; engine `wxChoice` [Auto, Tesseract, Windows]; DPI slider+spin; Preprocess / Preserve layout / Auto OCR scanned PDF checkboxes | `ocr.{language,engine,dpi,preprocess,preserveLayout,autoOcrScannedPdf}` |
| Word | Editable, Page image fallback checkboxes; fallback DPI spin (72-600) | `word.{editable,pageImageFallback,fallbackImageDpi}` |
| Excel | Fit to page, Repeat header row, Page image fallback checkboxes; sheet name text; fallback DPI spin | `excel.{fitToPage,repeatHeaderRow,pageImageFallback,sheetName,fallbackImageDpi}` |
| Text | encoding `wxChoice` [UTF-8, UTF-16LE, Windows-1252]; wrap width spin (0-500) | `text.{encoding,wrapWidth}` |

### MainFrame behaviour

- **Layout:** top row (Add Files... / Add Folder... / Remove / Clear,
  stretch spacer, "Convert to:" `wxChoice`
  [PDF (.pdf), Word (.docx), Excel (.xlsx), Text (.txt),
  Markdown (.md), PNG (.png), JPEG (.jpg)] default PDF,
  "Destination:" `wxDirPickerCtrl`, "Open output folder after convert"
  checkbox initialised from settings); middle row = file `wxListCtrl`
  (`wxLC_REPORT | wxLC_SINGLE_SEL`; Input file 340 / Type 90 / Size 80 /
  Output 100 / Status 110 / Progress 80) with Convert (bold 12pt) /
  Cancel / Open Output Folder buttons below it, plus the ~330px-wide
  `SettingsPanel` on the right; bottom = overall `wxGauge(0..100)` and a
  read-only multiline log (~110px). Destination picker initial value is
  `settings.lastOutputDir` if set, else the Documents folder; changing
  it updates `settings.lastOutputDir` live (`wxEVT_DIRPICKER_CHANGED`).
- **Adding files:** dialog, drag-and-drop (`wxFileDropTarget` on both
  the frame and the list), or Add Folder... (recursive,
  sorted) feed `AddPaths()`, which keeps only regular files
  (`std::filesystem::is_regular_file`), de-duplicates case-insensitively
  by full path, derives the type with `formatFromExtension()` +
  `displayName()`, formats sizes (`B`/`KB`/`MB`/`GB`/`TB`), and logs
  added/skipped/duplicate counts. Remove/Clear are refused while a
  batch is running. Convert is enabled only when the list is non-empty,
  no batch is in flight and the queue is not busy.
- **Convert:** applies the panel to `settings.defaults`, snapshots the
  chosen output `Format`, the destination dir, and builds per-file
  output names from the input stem + canonical extension, suffixing
  `_2`, `_3`, ... to avoid duplicate output names within the batch
  (case-insensitive). Each entry is enqueued as a `ConversionJob`
  (options = settings defaults) through the real queue; rows show the
  output file name, `Queued`, `0%`. The queue handler is
  `[this](job, ctx) { return fc::convertFile(m_registry, job, ctx); }`
  and the update callback marshals back to the GUI thread with
  `wxEvtHandler::CallAfter` (wx 3.3 removed the global `wxCallAfter`
  free function; see Verification notes) guarded by `m_shuttingDown`.
- **Job updates:** `OnJobUpdate()` (GUI thread) looks the row up in the
  `jobId -> row` map, updates Status/Progress (`int(progress*100)%`),
  logs each terminal transition once as
  `[<base name>] <Status>: <outputPath | errorMessage>`, and
  `UpdateOverall()` sets the gauge from terminal rows / batch total.
  When the batch completes, Convert is re-enabled and, if
  "Open output folder after convert" is set and at least one job
  succeeded, the output folder is opened (`wxLaunchDefaultApplication`,
  logging failure). Cancel calls `cancelAll()`.
- **Empty-registry behaviour (Phase 1B):** because `m_registry` has no
  parsers, `convertFile` fails each job at parser lookup, so Convert
  produces one honest `Failed` row per file (progress `0%`) with the
  log line `[name] Failed: No parser registered for <type> files yet.`
  No output files are created. The initial log reports
  `Converters registered: 0 (Phase 2+ adds parsers/renderers)` computed
  from `m_registry.parserFormats().size()`, after the preserved
  `FC_HAVE_*` library version lines (HarfBuzz, FriBidi, TIFF,
  Tesseract/Leptonica, MuPDF context probe).
- **Settings lifecycle:** `App` loads `<exeDir>/FileConverter.ini`
  before creating the frame; the frame pushes `settings.defaults` into
  the panel and the destination/open-after controls. `SaveSettings()`
  (panel `applyTo` + destination + checkbox -> `fc::saveSettings`) runs
  on `wxEVT_CLOSE_WINDOW` (`SaveSettings(); Destroy();`) and again,
  idempotently, in `~MainFrame` **before** `m_queue->shutdown()` while
  the controls are still alive. Save failures are logged.

### Known limitations of the 1B GUI

- No conversions can succeed yet (empty registry by design); every
  Convert batch ends `Failed` per file until Phase 2 registers real
  parsers/renderers.
- Paths are carried as UTF-8 `std::string` (per the core API); the
  core's `std::filesystem::path(std::string)` on Windows therefore
  expects ANSI-decodable paths for non-ASCII names.
- The output-format choice is a single fixed list (no per-input
  filtering/same-format hiding), and the custom page-size spins are
  only meaningful when Page = Custom.
- Removing files is refused while a batch runs; re-converting re-queues
  every listed file (no per-row selection conversion in 1B).

### Verification

Commands run (from repo root, each shell block setting the vcpkg root):

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
```

- Configure: **PASS**, exit 0; all five probes still ON
  (`FC_HAVE_HARFBUZZ/FRIBIDI/TIFF/TESSERACT/MUPDF=ON`).
- Build: **PASS**, exit 0, no warnings shown. One compile fix was
  needed during development: wxWidgets 3.3.3 has no global
  `wxCallAfter()` free function, so the queue update callback uses
  `this->CallAfter(...)` (`wxEvtHandler::CallAfter`, `wx/event.h`)
  instead — same deferred GUI-thread semantics, and pending calls are
  discarded with the handler on destruction. The slider-row layout was
  also tightened (label 110->85px, spin 70->58px, value label 55->48px)
  after a screenshot showed the value labels clipped at the panel edge.
- `core_smoke`: **104 checks, 0 failures, PASS**, exit 0 (unchanged).
- GUI smoke (Start-Process, sleep 3s, Stop-Process):
  `MainWindowTitle=File Converter`, `Responding=True`, process running.
- Interactive end-to-end drive (scripted mouse/keyboard against the
  running GUI, screenshots inspected): added `alpha.txt` (13 B) and
  `beta.txt` (12 B) via the real file dialog — rows showed
  `Plain text (.txt)`, sizes, `Ready`/`—`; clicked Convert ->
  rows became `alpha.pdf`/`beta.pdf`, `Failed`, `0%`, gauge completed
  and Convert re-enabled; log showed
  `Queued 2 file(s) -> PDF`,
  `[alpha.txt] Failed: No parser registered for Plain text (.txt) files yet.`,
  `[beta.txt] Failed: No parser registered for Plain text (.txt) files yet.`
  Settings panel scrolled (mouse wheel) correctly through
  OCR/Word/Excel/Text with all defaults shown.
- Settings roundtrip through the GUI: normal close (`WM_CLOSE`, exit 0)
  wrote `build\Release\FileConverter.ini` with all defaults and
  `lastOutputDir=%USERPROFILE%\Documents`; after hand-editing the INI
  (`pdf dpi=150`, `landscape=1`, `ocr language=deu`) and relaunching,
  the panel showed Landscape checked, PDF DPI `150 dpi`, language
  `deu`, and closing again preserved those values in the INI
  (load -> panel -> save verified). The test INI was deleted afterwards.
- Exe size: `FileConverter.exe` **43,954,176 bytes**
  (Phase 1B-core: 43,486,208 bytes; the increase is the linked GUI
  shell replacing the spike). `core_smoke.exe` 433,152 bytes.
- Standalone check (`powershell -ExecutionPolicy Bypass -File
  tools\verify-standalone.ps1`): **PASS**, exit 0 — every listed DLL
  `OK`, verdict `PASS: no non-system/third-party DLL dependencies found.`

### Constraints honoured

No parsers/renderers implemented, no fake registry entries in the app,
no new dependencies, no git commit, `docs/phase0-report.md` preserved,
CMake change confined to the single GUI `target_sources` line (all
`FC_WITH_*` blocks / LibArchive workaround untouched), `core_smoke`
unchanged.
