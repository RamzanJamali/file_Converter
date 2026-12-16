# Phase 2 Report

## Phase 2A — TextParser and MarkdownParser (fc::Document producers)

Status: Phase 2A: DONE

Phase 2A adds the first real parsers, producing `fc::Document` values:
`fc::TextParser` for `Format::Text` and `fc::MarkdownParser` for
`Format::Markdown`. Both are linked into `FileConverter` and
`core_smoke` but deliberately **not yet registered** with
`ConverterRegistry` anywhere (GUI/registry wiring happens in a later
phase), and there is no PDF rendering. Both parsers check
`ctx.isCancelled()` first and return `{false, "Cancelled"}`; progress
reporting is not used. Unreadable inputs fail with
`"Cannot open input file: <path>"`. On success `out` is replaced with a
freshly built document (one default `Section`, empty header/footer).

### Files created / edited

Created:

| File | Contents |
|---|---|
| `src/parsers/TextDecode.hpp` | Header-only internal (`fc::parsers_detail`) byte→UTF-8 helpers shared by both parsers (documented choice, instead of duplicating logic): strict UTF-8 validation/sanitising, UTF-16LE/BE decoding, Windows-1252 decoding, BOM-less UTF-16LE heuristic, newline normalisation, binary file reading. |
| `src/parsers/TextParser.hpp` (+ `.cpp`) | `TextParser : public IParser`, `format() == Format::Text`. |
| `src/parsers/MarkdownParser.hpp` (+ `.cpp`) | `MarkdownParser : public IParser`, `format() == Format::Markdown` (line-based block parser + inline parser in one translation unit). |
| `docs/phase2-report.md` | This report (new file). |

Edited:

- `CMakeLists.txt` — added `FC_PARSER_SOURCES`
  (`src/parsers/TextDecode.hpp`, `src/parsers/TextParser.cpp`,
  `src/parsers/MarkdownParser.cpp`) and added it via `target_sources`
  to both `FileConverter` and `core_smoke`. Nothing else touched (all
  `FC_WITH_*` probe blocks unchanged).
- `tests/core_smoke.cpp` — appended the Phase 2A test block; all 104
  pre-existing checks kept unchanged.

### TextParser decoding rules

Applied in order to the raw file bytes (all inside
`parsers_detail::decodeTextBytes`):

1. UTF-8 BOM (`EF BB BF`): stripped.
2. UTF-16LE BOM (`FF FE`): decode little-endian code units, honouring
   surrogate pairs; unpaired surrogates become U+FFFD; an odd trailing
   byte is ignored. UTF-16BE BOM (`FE FF`) likewise (big-endian).
3. No BOM, BOM-less UTF-16LE heuristic: strict UTF-8 validation fails
   **and** at least half of the LE code-unit pairs (minimum 2) have a
   zero high byte with a non-zero low byte → decode as UTF-16LE.
   (Pure-ASCII BOM-less UTF-16LE happens to be valid UTF-8 here once
   NULs are dropped — see below — so this only fires when peers such
   as `λ` make strict UTF-8 fail.)
4. No BOM and strictly valid UTF-8 (no overlong forms, no surrogates,
   nothing above U+10FFFF): taken as UTF-8.
5. Otherwise: Windows-1252 decode — `0x00–0x7F` ASCII, the full
   `0x80–0x9F` table (e.g. `0x80`→U+20AC, `0x93`→U+201C, `0x97`→
   U+2014; the five undefined bytes map to the C1 controls of the same
   value), and `0xA0–0xFF` as Latin-1 (U+00A0–U+00FF).

After decoding: CRLF and lone CR are normalised to LF, and NUL
bytes/code points are **dropped** (documented choice).

Paragraphs: split on blank lines (empty after trimming trailing
spaces/tabs). Consecutive non-blank lines form ONE `Paragraph` whose
single `TextRun` joins the lines with `'\n'` (trailing spaces/tabs
trimmed per line, leading spaces preserved). Run style defaults:
`fontFamily=""` (renderer default), 11pt. `Document.title` is the
filename stem. An empty/whitespace-only file yields a document with
one default section, no blocks, `ok=true`. `Document::plainText()`
therefore naturally contains the text.

### MarkdownParser — supported subset

Input: read as UTF-8 (BOM stripped, invalid sequences replaced with
U+FFFD, one replacement per bad byte — no Windows-1252 fallback),
CRLF/lone CR→LF (NULs dropped by the shared normaliser). One default
section. `Document.title` is the first H1's plain text, else the
filename stem.

Blocks (line-based):

- **Fenced code** ```` ``` ```` / `~~~` (3+ fence chars, info string
  ignored): one `Paragraph` with a single Consolas 9pt run, code lines
  joined with `'\n'` (no trailing newline, lines unmodified). An
  unterminated fence consumes the rest of the file as code.
- **ATX headings**: 1–6 `#` + space/EOL (optional closing `#` run
  stripped), inline-parsed. Heading spacing (pts) is per-level (H1
  12/6, H2 10/5, H3 8/4, H4–H5 6/3, H6 4/2 — documented choice).
- **Setext headings** (basic): a paragraph text line followed by
  `===` (H1) or `---` (H2); multi-line setext paragraph text also
  works (converted in the paragraph branch), but not across
  list/table/HR contexts.
- **GFM tables**: header line containing `|` followed by a separator
  line of `---` cells (`:` alignment → left/right/center applied to
  every cell in the column; header cell count must equal separator
  cell count). `Table{hasHeaderRow=true, columnWidthsPt empty}`,
  header + body rows, cells trimmed and inline-parsed, short rows
  padded/truncated to the column count. Body ends at a blank line, a
  line without `|`, or a line starting another block.
- **Lists**: `^(\s*)([-*+]|\d+[.)])\s+(.*)$` → one `Paragraph` per
  item, `listLevel = indent/2` capped at 4 (tab = 4 columns). Indented
  continuation lines (indent ≥ 2, not a new item) append to the item
  with `'\n'`. Nested items are flattened into levelled paragraphs.
- **Blockquotes**: consecutive `>` lines (one optional space stripped)
  → one `Paragraph`; **all runs italic** (documented approximation,
  including inline markup inside).
- **Horizontal rules**: `---`/`***`/`___` (3+) alone → a `Paragraph`
  whose single run is `"-----"` (documented).
- **Paragraphs**: consecutive non-blank lines not starting another
  block, joined with `' '` (each line trimmed), except lines ending
  with 2+ spaces (hard break) join with `'\n'`.

Inline:

- `**bold**`/`__bold__`, `*italic*`/`_italic_`, `***both***` (and
  `___both___`), `~~strike~~`, `` `code` `` (Consolas, surrounding
  size; ```` ``code`` ```` runs supported), backslash escapes of ASCII
  punctuation → the literal character. Unmatched markers and markers
  whose content starts/ends with whitespace stay literal; `_` does
  not open emphasis intraword (`snake_case` is safe). Nested emphasis
  is handled by recursion (best-effort). Adjacent same-style runs are
  merged.
- `[text](url)`: runs of `text` only — the URL is dropped (documented).
- `![alt](path)`: an `ImageBlock` **instead of** a run; path resolved
  relative to the Markdown file's directory (`<...>` destinations and
  dropped titles supported). Existing file → bytes read, MIME by
  extension (png/jpg/jpeg/gif/webp/svg, else
  `application/octet-stream`), `altText=alt`, `widthPt=heightPt=0`
  (auto), `sourcePath` set. Missing file or remote
  (`http://`/`https://`/`//`/`data:`) destination → a run containing
  only the alt text; parsing never fails for images. An image inside
  a heading/paragraph/list splits it into separate blocks; inside a
  table cell it degrades to its alt text.

### MarkdownParser — explicit limitations

- No indented code blocks (4-space indent becomes paragraph text).
- No HTML blocks or inline HTML, no reference links/images, no
  autolinks, no link/image titles kept, no backslash hard breaks.
- No remote image fetching (see above); no URL decoding of paths.
- No nested blockquotes (only the first `>` is stripped; `>>` leaves a
  literal `>`), no lazy blockquote continuations.
- No loose lists (a blank line ends an item); list markers do not
  renumber (item numbers are ignored beyond `Numbered`); ordered
  lists interrupt a paragraph only when starting at 1.
- Table cells are single-line; emphasis flanking rules are
  approximated; deeply/mis-nested emphasis is best-effort.

### Tests (tests/core_smoke.cpp, appended Phase 2A block)

Temp files under `std::filesystem::temp_directory_path()` with
`fc2a_*` names, all removed at the end of the block; the direct
parser classes are used (`parsers/TextParser.hpp`,
`parsers/MarkdownParser.hpp`).

Text: (a) UTF-8 `"Hello\n\nWorld\n"` → `plainText()` contains Hello
and World, doc title = stem, exactly 2 `Paragraph` blocks with texts
`"Hello"`/`"World"`. (b) CRLF/lone-CR `"a\r\nb\r\n\r\nc\r"` →
paragraphs `"a\nb"` and `"c"`. (c) UTF-16LE BOM bytes for `"café λ"`
(constructed in-test) → `plainText()` contains the UTF-8 bytes
`caf\xC3\xA9 \xCE\xBB` exactly. (d) empty file → `ok`, 1 section,
0 blocks. (e) missing file → `!ok`, error contains
`"Cannot open input file"`. Plus: pre-cancelled context → `!ok`,
`"Cancelled"`, and `format()` checks for both parsers.

Markdown (sample with H1, bold/italic/code/link paragraph, bullet and
numbered lists, blockquote, fenced cpp block, 2×2 GFM table): heading
paragraph `headingLevel==1` with text `"Title"` (also the doc title);
bold run containing `"bold"`; italic run `"it"`; code run
`fontFamily=="Consolas"`, text `"code"`; `Bullet` and `Numbered` list
paragraphs exist; blockquote paragraph (`"quoted"`) runs all italic;
fence paragraph (Consolas) contains `"int x;"`; `Table` block with
`hasHeaderRow`, 2 rows × 2 cols, `rows[1][0].plainText()=="1"`,
`rows[0][1].plainText()=="B"`. Images: `![alt](missing.png)` → parse
`ok` (alt run, no `ImageBlock`); `![alt](fc2a_img.png)` with a real
4-byte PNG file written by the test → an `ImageBlock` exists with
`altText=="alt"`, `mimeType=="image/png"`, 4 bytes.

### Verification

Commands run (from repo root, each shell block setting the vcpkg root):

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
```

- Configure: **PASS**, exit 0; all five probes still ON
  (`FC_HAVE_HARFBUZZ/FRIBIDI/TIFF/TESSERACT/MUPDF=ON`); vcpkg reported
  `All requested packages are currently installed.`
- Build: **PASS**, exit 0 (`FileConverter` + `core_smoke`); no
  warnings on the final build (one `/W4` shadow warning in the new
  Markdown code was fixed during development).
- `core_smoke`: **161 checks, 0 failures, PASS**, exit 0 — before
  **104**, after **161** (+57 new Phase 2A checks, all 104
  pre-existing checks kept).
- GUI smoke (start `FileConverter.exe`, wait 3 s, kill):
  `SMOKE PASS: File Converter process running after 3s
  PID=20948 ... Responding=True` / stopped. (Parsers are linked but
  unregistered, so GUI behaviour is unchanged, as intended.)
- Exe sizes: `FileConverter.exe` **43,954,176 bytes** (unchanged from
  Phase 1B-GUI — the parser objects are linked via `target_sources`
  but unreferenced until registry wiring, so the GUI link is
  size-identical); `core_smoke.exe` 513,536 bytes.
- Standalone check (`powershell -ExecutionPolicy Bypass -File
  tools\verify-standalone.ps1`): **PASS**, exit 0 — same 20 system
  DLLs, `PASS: no non-system/third-party DLL dependencies found.`

### Constraints honoured

No GUI edits, no registry wiring (registration deferred to a later
phase), no PDF code, no new vcpkg dependencies, CMake changes confined
to `FC_PARSER_SOURCES` + two `target_sources` lines, no git commit.

## Phase 2B — PdfRenderer (Document → PDF)

Status: Phase 2B: DONE

Phase 2B adds `fc::PdfRenderer` (`IRenderer`, `Format::Pdf`):
`src/renderers/PdfRenderer.hpp/.cpp`, rendering an `fc::Document` to a PDF
file with an **own low-level PDF writer** (classic xref table) and an own
layout/pagination engine. HarfBuzz (FreeType backend) does shaping; zlib
compresses streams at level 6; Leptonica is used only to re-encode
non-JPEG images to JPEG (and for pixel dimensions). **MuPDF is not used
by the renderer** — it appears only in `tests/pdf_smoke.cpp`, which
reopens the generated PDF and validates page count / extracted text.
The renderer is compiled and linked into `FileConverter` but deliberately
**not registered** with `ConverterRegistry` yet (GUI/registry wiring is
the next task), so GUI behaviour is unchanged.

### Files created / edited

Created:

| File | Contents |
|---|---|
| `src/renderers/PdfRenderer.hpp` (+ `.cpp`, ~2,400 lines) | `PdfRenderer : public IRenderer` plus, in one translation unit: font resolver/embedding, HarfBuzz shaping, layout/pagination, table/image handling, and the PDF serializer. |
| `tests/pdf_smoke.cpp` | Console test target `pdf_smoke`: builds a smoke `Document`, renders it, reopens the PDF with MuPDF (stext extraction), and renders an empty document. |

Edited:

- `vcpkg.json` — added explicit `"zlib"` and `"freetype"` dependencies
  (both were already transitive; now direct).
- `CMakeLists.txt` — added `FC_RENDERER_SOURCES`
  (`src/renderers/PdfRenderer.cpp`) + `FC_HAVE_PDF_RENDERER` status
  line; a Phase 2B block that, when `FC_HAVE_HARFBUZZ` is on, runs
  `find_package(ZLIB REQUIRED)` / `find_package(Freetype REQUIRED)`,
  and — when the plain `leptonica` target exists (via Tesseract) —
  adds the renderer source to `FileConverter` with
  `FC_HAVE_LEPTONICA=1` and links `Freetype::Freetype` + `ZLIB::ZLIB`;
  plus the `pdf_smoke` executable target, created only if
  `FC_BUILD_TESTS AND FC_WITH_MUPDF AND FC_WITH_HARFBUZZ AND
  FC_WITH_TESSERACT` (Leptonica is needed to synthesize the smoke JPEG)
  and linked against `harfbuzz::harfbuzz`, `Freetype::Freetype`,
  `ZLIB::ZLIB`, `leptonica`, `unofficial::libmupdf::libmupdf`.
  `core_smoke` is untouched.

### Font resolution and embedding

Run styles resolve to a font **file** by family (case-insensitive
substring) + bold/italic variant:

| Family contains | Variants (regular / bold / italic / bold-italic) |
|---|---|
| `mono`, `consol`, `courier` | consola/cour, consolab/courbd, consolai/couri, consolaz/consolabi/courbi |
| `calibri` | calibri, calibrib, calibrii, calibriz |
| `cambria` | times (regular; `cambria.ttc` skipped), cambriab, cambriai, cambriaz |
| `times`, `georgia`, `serif`, `garamond` | times/georgia, timesbd/georgiab, timesi/georgiai, timesbi/georgiaz |
| anything else (`arial`, `helvet`, `segoe`, `sans`, empty, unknown) | arial/segoeui, arialbd/segoeuib, arialdi/segoeuii, arialbi/segoeuiz |

Search order: `<exeDir>/assets/fonts`, then `C:\Windows\Fonts`. A missing
variant falls back to the same family's regular face, then Arial regular,
then Liberation/DejaVu/Noto names; if nothing loads the render fails with
`"No usable font found for family: …"`. Each distinct file is loaded once
(same file reached via different family spellings is shared, not
re-embedded). `.ttc` candidates are skipped in primary resolution;
`OTTO`/CFF and non-sfnt files are rejected as unusable candidates.

Each font is parsed by hand: table directory, `cmap` formats 4 and 12
(best Unicode subtable), `head` (unitsPerEm, bbox), `hhea`
(ascender/descender), `post` (italic angle), and `name` ID 6/4
(PostScript name; sanitised filename stem as fallback). FreeType gets a
memory face per file (`FT_New_Memory_Face`, kept alive for the whole
render) used at 1024 ppem for 1000-em glyph widths.

**Full embedding, no subsetting (v1):** every used font's complete file
is embedded as a `FontFile2` stream (FlateDecode, `/Length1` = original
size) under a Type0 → CIDFontType2 font (`/Identity-H`,
`/CIDToGIDMap /Identity`, `/DW 1000`, `/W` widths for used glyphs,
FontDescriptor with Flags 4, table-derived bbox/ascent/descent/italic
angle, CapHeight 700, StemV 80) plus a ToUnicode CMap (gid → Unicode
from the reversed cmap; ligature glyphs without a cmap reverse entry
map to their shaping cluster text; gid 0 is omitted).

**Per-codepoint fallback (deviation from a pure single-font model,
required for correctness):** Arial/Times/Consolas contain no CJK glyphs,
so clusters shaping to `.notdef` (gid 0) are re-shaped codepoint by
codepoint with the first system font covering that codepoint
(candidates include Deng/simhei/TTF faces and — because Windows ships
CJK coverage mainly as TTCs — single-face **extraction** from
`msyh.ttc`, `simsun.ttc`, `msjh.ttc`, etc.: one TTC face's tables are
copied into a standalone TTF with recomputed checksums, which is then
treated like any other font). Fallback fonts are embedded only once
they actually cover a needed codepoint. Codepoints no candidate covers
(e.g. most emoji) stay `.notdef` and extract as nothing.

### HarfBuzz shaping

One `hb_font` per (font file, point size): a dedicated `FT_Face` is
sized with `FT_Set_Char_Size(size*64, 72, 72)` **before**
`hb_ft_font_create_referenced`, per hb-ft.h. Advances convert as
`advancePt = hbAdvance × fontSizePt / hbFontScaleX` (either backend unit
convention gives the same result). Shaping uses
`hb_buffer_add_utf8` + `hb_buffer_guess_segment_properties` + `hb_shape`;
results are cached per (font, size, text). `'\n'` in run text forces a
line break; tabs expand to 4 spaces (documented approximation);
consecutive spaces collapse to one separator.

### Layout and pagination

Page geometry follows the rule stated in `PdfRenderer.cpp`:
**`Section.page` (points) is used as-is, except** when the PdfOptions
page settings differ from their built-in defaults (choice ≠ A4,
landscape, custom size ≠ 210×297 mm, or any margin ≠ 15 mm) or the
section size is non-positive — then size/margins are recomputed from
PdfOptions (mm→pt, landscape swaps). Default options therefore honour
the section (e.g. 20 mm margins), an explicit Letter/landscape choice
overrides it. Each `Section` after the first starts a new page; pages
may carry different MediaBoxes.

- **Wrapping:** greedy word wrap over style-homogeneous segments
  (consecutive same-style words shaped together); words wider than the
  line are hard-split by codepoint. Line height = 1.2 × max run size;
  headings 1–6 scale run sizes by {2.0, 1.6, 1.4, 1.25, 1.15, 1.05},
  force bold, and keep-with-next breaks the page if a heading would
  start within two lines of the bottom.
- **Alignment:** Left/Center/Right are honoured; Justify distributes
  slack as TJ adjustments on space glyphs of non-last lines (the `Tw`
  operator does not apply to two-byte CID codes, so TJ is used instead).
- **Lists:** consecutive same-level/same-kind items share a counter
  (reset on any non-list paragraph or level/kind change); `•  `/`N.  `
  prefix in the default font on the first line; indent = level × 18 pt
  for all lines of the item (wrapped lines are not hung-indent aligned
  beyond that — documented simplification).
- **Tables:** column widths from `columnWidthsPt` (scaled to content
  width) or from max plain-text codepoint counts per column; cell
  padding 4 pt; row height = max cell content + 8 pt; fills and borders
  (0.5 pt or `borderWidthPt`, `borderColor`) are emitted before cell
  text. Rows are never split when they fit a whole page; the header row
  repeats after a page break when `hasHeaderRow`. `rowspan` is basic:
  content renders in the first row only (height is not distributed over
  spanned rows) and covered slots still draw border rectangles. A row
  taller than a full page is drawn overflowing the page bottom
  (documented limitation). `colspan` widths are summed.
- **Images:** JPEGs pass through with `DCTDecode` (DeviceGray/RGB/CMYK
  chosen from SOF component count, CMYK gets the inverting Decode
  array); everything else is re-encoded to JPEG via Leptonica
  (`pixReadMem` → `pixWriteMemJpeg` at `pdf.jpegQuality`; alpha is
  flattened by Leptonica's JPEG writer). Display size honours explicit
  `widthPt`/`heightPt`, else natural size at 96 dpi, clamped (aspect
  preserved) to the content box. Undecodable images are skipped.
- **Header/footer:** `Paragraph` blocks only (tables/images ignored),
  on every page of the section; header first baseline at
  `pageH − marginTop/2`, footer last baseline at `marginBottom/2`.
- Empty documents (or sections) still produce one blank page each.

Text is shown per segment as `BT /F<n> <size> Tf <colour> rg <x> <y> Td
[<gid>…] TJ ET` with per-glyph TJ adjustments
`adj = W[gid] − advance1000(glyph)`, so glyphs land on HarfBuzz advances
despite integer `/W` widths; glyphs with non-zero Y offsets or fallback
fonts split into separate text objects. Underline/strikethrough are
drawn as filled rectangles after the segment text.

### PDF serialization

Deterministic numbering: 1 Catalog, 2 Pages, then Page objects, Contents
streams (FlateDecode, zlib level 6),
five objects per font (Type0, CIDFont, FontDescriptor, FontFile2,
ToUnicode), Image XObjects, and the Info object (Title/Author as
escaped ASCII or UTF-16BE hex strings). Classic xref table with byte
offsets, `%%EOF`. Progress is reported via a local `ConversionJob`
(between blocks and pages) when a sink is present; cancellation is
checked per block/line/row/page and, like any error, removes the
partial output file.

### Tests (tests/pdf_smoke.cpp)

`pdf_smoke` (19 checks) builds a document titled "PDF Smoke" with an H1
heading, a mixed-style paragraph (`Hello ` + bold `wörld café ` +
`lambda λ and Chinese 中文测试 end.`), a ~40× repeated sentence
paragraph to force page 2, two bullets, two numbered items, a 2×2 table
(header fill, `Alpha`/`42`), and a 16×16 Leptonica-generated grey JPEG
shown at 100×100 pt. It renders with default (A4) options and checks:
render ok, file exists, size > 50,000 bytes, `%PDF`magic, then — via
MuPDF stext extraction — pages ≥ 2 and the substrings `Smoke Heading`,
`w`, `lambda`, the UTF-8 bytes for `中文`, `Alpha`, `42`. An empty
document must render to a valid 1-page PDF. Temp files are removed.

### Verification

Commands run (from repo root, each shell block setting the vcpkg root):

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
.\build\Release\pdf_smoke.exe
```

- Configure: **PASS**, exit 0; all five probes still ON, plus
  `FC_HAVE_PDF_RENDERER=ON`; vcpkg installed the new explicit
  `zlib`/`freetype` dependencies (already present transitively).
- Build: **PASS**, exit 0 (`FileConverter` + `core_smoke` +
  `pdf_smoke`); no warnings on the final build (the `/W4` `max` macro
  clash and a `FT_MODULE_H` include were fixed during development; the
  test's MuPDF `fz_try` setjmp scope carries a targeted C4611 pragma).
- `core_smoke`: **161 checks, 0 failures, PASS** — unchanged from 2A.
- `pdf_smoke`: **19/19 checks, PASS**, exit 0. MuPDF reports **2
  pages** and 5,389 extracted bytes containing `Smoke Heading`, `w`
  (from `wörld`), `lambda`, `中文`, `Alpha`, `42`; the empty document
  yields exactly **1 page**. Generated smoke PDF size:
  **13,471,834 bytes** (> 50,000 required) — large because the CJK
  fallback embeds the full extracted Microsoft YaHei face (see
  Limitations); Arial regular + bold alone account for ~1.2 MB
  compressed.
- GUI smoke (start `FileConverter.exe`, wait 3 s, kill):
  `alive=True responding=True`, then stopped cleanly. (The renderer is
  linked but unregistered, so GUI behaviour is unchanged.)
- Exe sizes: `FileConverter.exe` **43,962,368 bytes** (+8,192 vs 2A —
  the renderer object is linked but unreferenced until registry wiring,
  so the GUI link is size-identical for practical purposes; font files
  are embedded into *generated PDFs*, never into the exe);
  `core_smoke.exe` 513,536 bytes; `pdf_smoke.exe` 41,773,056 bytes
  (test-only, carries MuPDF).
- Standalone check (`powershell -ExecutionPolicy Bypass -File
  tools\verify-standalone.ps1`, dumpbin-based): **PASS**, exit 0 —
  same system DLLs only, `PASS: no non-system/third-party DLL
  dependencies found.`

### Limitations / deviations

- **Full font embedding, no subsetting:** every used font is embedded
  whole (compressed). The smoke PDF's 13.5 MB is mostly the fallback
  YaHei face pulled in by four CJK characters; typical Latin-only
  documents embed Arial regular+bold at ~1.2 MB compressed. Subsetting
  is future work.
- **TTC handling:** primary resolution skips `.ttc` files (Cambria
  regular therefore falls back to Times). TTC support exists only as
  single-face extraction for per-codepoint fallback fonts.
- **Missing glyphs:** codepoints no resolver/fallback font covers
  (most emoji outside the fallback candidates) render as `.notdef`
  and have no ToUnicode mapping, so they extract as nothing.
- **Tables:** `rowspan` content/height is basic (see above); rows
  taller than a page overflow instead of splitting; header/footer
  blocks render paragraphs only.
- **Lists** use simple indent + inline prefix (no hanging indent);
  nested list counters restart when levels interleave.
- **Images:** non-JPEG images are re-encoded through Leptonica to
  JPEG (alpha flattened); `altText` is ignored in PDF v1; undecodable
  images are silently skipped.
- Tabs become 4 spaces, space runs collapse, and justification is via
  TJ space adjustments rather than `Tw` (see above).
- No registry/GUI wiring (next task), no other renderers/parsers, no
  git commit.

## Phase 2C1 — ImageParser (raster image → Document of ImageBlocks)

Status: Phase 2C1: DONE

Phase 2C1 adds `fc::ImageParser` (`IParser`), converting a raster image
file (PNG/JPEG/BMP/TIFF/WebP/GIF) into an `fc::Document` with one
`ImageBlock` per page/frame. It is an **instance-per-format** design
(`explicit ImageParser(Format)`, constructor precondition: one of the
six raster formats): the next task's registry wiring will hold one
instance per raster format. The parser is linked into `FileConverter`
and `core_smoke` but deliberately **not registered** yet, and there are
no GUI changes. **SVG is deferred to the MuPDF phase** (documented in
`ImageParser.hpp`): `Format::Svg` is not a `ImageParser` format.
Cancellation is checked first and per TIFF page; progress reporting is
skipped (the `TextParser` precedent).

### Files created / edited

Created:

| File | Contents |
|---|---|
| `src/parsers/ImageParser.hpp` (+ `.cpp`) | `ImageParser : public IParser` (member-inline `format()`), TIFF-magic/multi-page libtiff path plus the Leptonica single-image path, PNG (JPEG fallback) re-encode. |

Edited:

- `CMakeLists.txt` — `src/parsers/ImageParser.cpp` is **appended to
  `FC_PARSER_SOURCES` and added to both `FileConverter` and
  `core_smoke`** (with `leptonica` + `TIFF::TIFF` links; duplicates of
  the existing `FileConverter` links are harmless), guarded by
  `if(TARGET leptonica AND TARGET TIFF::TIFF)` and a new
  `FC_HAVE_IMAGE_PARSER` status line. The guard cannot live in the
  early `FC_PARSER_SOURCES` definition: that list is consumed by
  `target_sources` near the top of the file, **before** the
  `find_package(Tesseract)` / `find_package(TIFF)` blocks that create
  the `leptonica` / `TIFF::TIFF` targets. `core_smoke` additionally
  gets `FC_HAVE_IMAGE_PARSER=1` so its Phase 2C1 tests (which include
  the leptonica/tiff headers) compile only in that configuration —
  verified below with TIFF/Tesseract OFF.
- `tests/core_smoke.cpp` — appended the Phase 2C1 test block (guarded
  by `FC_HAVE_IMAGE_PARSER`); all 161 pre-existing checks kept.
- `docs/phase2-report.md` — this section.

### Decode paths

Input bytes are read first (`"Cannot open input file: <path>"` on
failure), then:

1. **TIFF special path first** — when the bytes start with classic
   TIFF magic (`49 49 2A 00` little-endian or `4D 4D 00 2A`
   big-endian) **or** this instance is `Format::Tiff`. LibTIFF runs
   over the in-memory byte vector via `TIFFClientOpen("memory.tiff",
   "r", …)` with small `MemoryIO` read/write(none)/seek/close/size
   callbacks over the vector and null map/unmap procs (no temp file).
   LibTIFF error/warning handlers are temporarily replaced with
   silent ones (and restored afterwards) so probing stays quiet.
   Pages are iterated with `TIFFNumberOfDirectories` /
   `TIFFSetDirectory`; per directory `TIFFTAG_IMAGEWIDTH` /
   `TIFFTAG_IMAGELENGTH` are read, the page is decoded with
   `TIFFReadRGBAImageOriented(…, ORIENTATION_TOPLEFT, 0)` into a
   `w*h` `uint32_t` raster, and copied into a 32bpp `Pix` with
   `pixSetPixel`. Packed TIFF pixels are integer **ABGR** (R in the
   low byte), extracted with the `TIFFGetR/G/B/A` macros from
   `tiffio.h` rather than by assuming a memory byte order, then
   recombined as Leptonica 32bpp `(r<<24)|(g<<16)|(b<<8)|a`.
   Undecodable or zero-size directories are skipped; pages already
   decoded are kept. If the libtiff path yields zero pages it falls
   through to the Leptonica path, and if that also fails the error is
   `"Could not decode TIFF image: <path>"`.
2. **General path** (all other raster formats, plus the TIFF
   fallback): `pixReadMem(bytes.data(), bytes.size())` — handles
   png/jpeg/gif/bmp/webp/tiff(first page). Null →
   `"Could not decode image file (unsupported or corrupt): <path>"`.
   **Animated GIFs yield their first frame only** (leptonica
   `pixReadMem` limitation).

Every decoded `Pix` is re-encoded with `pixWriteMemPng(…, 0)`; on
failure it falls back to `pixWriteMemJpeg` at quality 90. (On Windows
Leptonica has no `fmemopen`, so these memory writers print an `Info`
line about their temp-file workaround to stderr — acceptable, as in
earlier phases.)

**TIFF row-order finding (verified empirically):**
`TIFFReadRGBAImageOriented` with `ORIENTATION_TOPLEFT` fills the
raster with **row 0 = the top row** of the image, so the raster is
copied top-first directly into the Pix (whose rows are also
top-to-bottom) with **no row flipping**. The test page (stored row 0
red, row 1 green, written top-first via `TIFFWriteScanline`) decodes
to a Pix/PNG whose top row is red-dominant and bottom row
green-dominant; see Tests.

### Document shape

`Document.title` is the file stem; **one** default `Section` (default
`PageSetup`, empty header/footer); one `ImageBlock` per page/frame
(TIFF pages in order), each with `bytes` = the PNG re-encode,
`mimeType = "image/png"` (or `"image/jpeg"` when the JPEG fallback
fired — the mime always matches the actual bytes), `sourcePath` =
input path, `altText` = input filename, and natural size at 96 dpi:
`widthPt = px*72/96`, `heightPt = px*72/96` (the renderer's natural
size rule). A decode failure is always an error result — never an
empty-document success.

### Tests (tests/core_smoke.cpp, appended Phase 2C1 block)

Guarded by `FC_HAVE_IMAGE_PARSER`; fixtures are generated in-test
under `temp_directory_path()` with `fc2c_*` names and removed
afterwards. A `Pix` helper builds solid 32bpp images
(`pixSetPixel` loop) and writes them with `pixWriteMemPng/Jpeg/Gif`.

- **PNG** 16×8: parse ok, title = stem, 1 section, 1 `ImageBlock`,
  `mimeType == "image/png"`, `bytes.size() > 50`,
  `widthPt == 16*72/96`, `heightPt == 8*72/96`, `sourcePath` and
  `altText` (filename) checked.
- **JPEG** 12×6: parse ok, 1 block, PNG re-encode, sizes checked.
- **GIF** 8×4: parse ok, 1 block. Fixture note: `pixWriteMemGif`
  exists in this Leptonica, but a plain 32bpp pix fails
  ("failed to create GIF color map" — its writer converts to a
  colormap, and a 1-color map is rejected by giflib's
  `MakeMapObject`), so the fixture is an 8bpp pix with a hand-built
  2-color colormap (blue used, white padding).
- **TIFF 2-page** (written in-test with libtiff: 4×2, `PHOTOMETRIC_RGB`,
  contig, rows written top-first; page 1 top row red / bottom row
  green, page 2 all blue): parse ok, **2 blocks** in order, 4×2
  sizes at 96 dpi; the block PNGs are decoded back with
  `pixReadMemPng`/`pixConvertTo32` and `pixGetPixel` asserts page 1
  (0,0) is red-dominant and (0,1) green-dominant (the row-order
  check above), and page 2 is blue-dominant.
- **Corrupt** (`"not an image"` in `fc2c_bad.png`): `!ok`, non-empty
  error. **Missing file**: `!ok`, error contains
  `"Cannot open input file"`. Plus `format()` checks for each
  instance and a pre-cancelled-context check (`"Cancelled"`).

### Verification

Commands run (from repo root, each shell block setting the vcpkg root,
preset `msvc-static-release`, all `FC_WITH_*=ON` + `FC_BUILD_TESTS=ON`
unless noted):

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
.\build\Release\pdf_smoke.exe
```

- Configure: **PASS**; all five probes ON plus `FC_HAVE_PDF_RENDERER=ON`
  and `FC_HAVE_IMAGE_PARSER=ON`.
- Build: **PASS**, no warnings (`/W4`). 
- `core_smoke`: **223 checks, 0 failures, PASS** — before **161**,
  after **223** (+62 new Phase 2C1 checks, all pre-existing kept).
  (Leptonica prints its expected `Error in pixReadMem: Unknown
  format` line for the corrupt fixture, and `Info … temp file`
  lines for the JPEG writer — both harmless stderr noise.)
- `pdf_smoke`: **19/19 checks, PASS** — 2 pages, empty doc 1 page,
  generated PDF 13,471,834 bytes (unchanged).
- **OFF-config check**: reconfigured with `FC_WITH_TIFF=OFF` +
  `FC_WITH_TESSERACT=OFF` (others ON, tests ON): configure warns
  `FC_HAVE_IMAGE_PARSER=OFF` (and, pre-existing, `PdfRenderer`
  unavailable), build **PASS**, `core_smoke` **161 checks, PASS**
  (Phase 2C1 code excluded). The all-ON configuration was then
  restored and rebuilt, with the 223/PDF results above re-confirmed.
- GUI smoke (start `FileConverter.exe`, wait 3 s, kill):
  `alive=True responding=True PID=21024`, then stopped cleanly. (The
  parser is linked but unregistered, so GUI behaviour is unchanged.)
- Exe sizes: `FileConverter.exe` **43,962,368 bytes** (unchanged from
  2B — the parser object is linked but unreferenced until registry
  wiring); `core_smoke.exe` 2,706,944 bytes (now actually links
  leptonica + libtiff); `pdf_smoke.exe` 41,773,056 bytes (unchanged).
- Standalone check (`powershell -ExecutionPolicy Bypass -File
  tools\verify-standalone.ps1`, dumpbin-based): **PASS**, exit 0 —
  the same 20 system DLLs, `PASS: no non-system/third-party DLL
  dependencies found.`

### Limitations / deviations

- **SVG deferred:** `ImageParser` handles only the six raster
  formats; SVG parsing belongs to the MuPDF phase. (Constructing an
  `ImageParser` with `Format::Svg` violates its precondition and
  would fall into the Leptonica path and fail to decode.)
- **GIF:** animated GIFs give the first frame only (Leptonica
  limitation); no per-frame blocks.
- **Multi-page:** only TIFF is multi-page (one block per directory,
  in order); all other formats yield a single block. BMP/WebP take
  the Leptonica path but have no dedicated fixture in this phase
  (PNG/JPEG/GIF/TIFF are tested).
- **TIFF details:** undecodable/zero-size directories are skipped
  and earlier pages kept; absurd `w*h` dimensions stop the page
  loop; the in-memory callbacks make libtiff's global error/warning
  handlers be swapped (silence) during the decode and restored
  afterwards, which is not safe against concurrent TIFF decodes on
  other threads. BigTIFF magic is not sniffed by the magic check,
  but a `Format::Tiff` instance still routes to the libtiff path.
- **JPEG fallback mime:** if PNG re-encoding fails and JPEG (q90)
  succeeds, the block's `mimeType` is `"image/jpeg"` to match the
  bytes (rather than always `"image/png"`).
- Progress is not reported (single-shot decode; cancel checks are
  at entry, per TIFF directory, and before the fallback encode).
- No registry/GUI wiring (next task), no SVG, no other parsers, no
  git commit.

## Phase 2C2 — Registry wiring, dynamic output list, end-to-end tests

Status: Phase 2C2: DONE

Phase 2C2 wires the existing converters into the app: a shared,
wx-free `fc::registerAllConverters()` registers every parser/renderer
compiled into the calling target; `MainFrame` registers them at
startup and builds its output-format dropdown dynamically from the
registry (the hard-coded format list is gone); `pdf_smoke` gains
`ConvertService` end-to-end checks (txt/md/png → PDF through the real
registry), and a scripted real-GUI run (add file via the native picker
dialog, click Convert) produced a PDF with log/screenshot evidence.

### Guard-name verification (CMakeLists.txt, read first)

The task statement assumed both guards already existed as compile
definitions. Verified reality before this phase:

- `FC_HAVE_PDF_RENDERER` existed **only as a CMake variable**
  (`set(FC_HAVE_PDF_RENDERER OFF/ON)` + status line). The Phase 2B
  block defined only `FC_HAVE_LEPTONICA=1` on `FileConverter`; there
  was no `FC_HAVE_PDF_RENDERER=1` compile definition anywhere.
- `FC_HAVE_IMAGE_PARSER=1` was defined **only on `core_smoke`**, not
  on `FileConverter` or `pdf_smoke`.

Phase 2C2 therefore adds the missing compile definitions on exactly
the targets that compile the guarded sources: `FC_HAVE_PDF_RENDERER=1`
on `FileConverter` (Phase 2B block) and on `pdf_smoke`;
`FC_HAVE_IMAGE_PARSER=1` on `FileConverter` (Phase 2C1 block,
`core_smoke` already had it) and on `pdf_smoke` (only when
`TIFF::TIFF` exists). `RegisterConverters.cpp` then uses the real
macro names `#ifdef FC_HAVE_IMAGE_PARSER` / `#ifdef FC_HAVE_PDF_RENDERER`
as specified. `core_smoke` deliberately does **not** define
`FC_HAVE_PDF_RENDERER` (no `PdfRenderer.cpp` there), so the renderer
block is excluded there and it compiles with parsers only.

### Files created / edited

Created:

| File | Contents |
|---|---|
| `src/core/RegisterConverters.hpp` (+ `.cpp`) | wx-free `void registerAllConverters(ConverterRegistry&)`; header documents the guards and the CMake-variable history above. Always registers `TextParser` + `MarkdownParser`; under `FC_HAVE_IMAGE_PARSER` one `ImageParser` per raster format (Png, Jpeg, Bmp, Tiff, Webp, Gif); under `FC_HAVE_PDF_RENDERER` one `PdfRenderer`. |
| `docs/gui-e2e-2c2.png` | Real screenshot of the `File Converter` window captured during the scripted GUI run below (56,904 bytes; app window region only). |

Edited:

- `CMakeLists.txt` — `src/core/RegisterConverters.cpp` added to
  `FC_CORE_SOURCES` (so `FileConverter`, `core_smoke` and `pdf_smoke`
  all compile it); the two compile-definition additions above;
  `pdf_smoke` now also compiles `${FC_PARSER_SOURCES}` (Text/Markdown
  always, `ImageParser.cpp` when leptonica+TIFF exist — appended to
  the variable before the `pdf_smoke` block) and links `TIFF::TIFF`
  when that target exists.
- `src/gui/MainFrame.hpp` — new member
  `std::vector<fc::Format> m_outputFormats` (parallel to the output
  `wxChoice` items); stale “empty registry” member comment updated.
- `src/gui/MainFrame.cpp` — surgical edits only (no layout change):
  includes `core/RegisterConverters.hpp`; ctor calls
  `fc::registerAllConverters(m_registry)` **before** creating
  `m_outputChoice` and builds the choice from
  `m_registry.rendererFormats()` (item =
  `displayName(fmt) + " (" + extensionForFormat(fmt) + ")"`); empty
  registry falls back to one `"PDF (.pdf)"` item with
  `m_outputFormats = {Format::Pdf}`; `OnConvert` now uses
  `m_outputFormats[sel]` with bounds checking (hard-coded parallel
  array removed); the stale “Empty registry in Phase 1B” queue
  comment updated; initial log line is now
  `Registered converters: %d parsers, %d renderers (PDF output).`
  with the real counts.
- `tests/pdf_smoke.cpp` — appended Phase 2C2 block (all 19
  pre-existing checks unchanged); see Tests.
- `docs/phase2-report.md` — this section.

### Registration contents (all-ON build)

- `FileConverter` / `pdf_smoke`: **8 parsers** (Text, Markdown, Png,
  Jpeg, Bmp, Tiff, Webp, Gif) + **1 renderer** (Pdf). The GUI log
  line reads exactly
  `Registered converters: 8 parsers, 1 renderers (PDF output).`
- `core_smoke`: 8 parsers, 0 renderers (by design, see guards).

Behaviour notes: since PdfRenderer is currently the only renderer,
the output dropdown shows the single item `PDF (.pdf)`. The
hard-coded Word/Excel/Text/Markdown/PNG/JPEG items are gone, so
unsupported outputs fail honestly in the GUI only via a missing
parser (per-file Failed row from `ConvertService`), never via a
misleading dropdown entry. Cosmetic note for future renderers:
`displayName()` for most formats already embeds its extension
(e.g. “Word (.docx)”), so the mandated item formula would double
the parenthesis for those; for Pdf (`displayName == "PDF"`) it is
exact. Left as specified.

### Tests (tests/pdf_smoke.cpp, appended Phase 2C2 block)

New checks (+22, total **41**): registry — `canConvert(Text,Pdf)`,
`(Markdown,Pdf)`, `(Png,Pdf)`, `(Jpeg,Pdf)` true (image pair guarded
by `FC_HAVE_IMAGE_PARSER`, defined in the all-ON build), and
`!(Pdf,Pdf)` / `!(Docx,Pdf)` (no PDF/Docx parser yet) = 6. Text
E2E — temp txt `"End to end wiring works 12345."` →
`convertFile` → Pdf: ok, `JobStatus::Succeeded`, exists,
size > 20,000, `%PDF` head, MuPDF reopen ok, pages ≥ 1, extracted
text contains `12345` = 8 (observed PDF 562,850 bytes, 1 page).
Markdown E2E — temp `"# E2E Head\n\nBody **bold** text."` → Pdf:
ok, exists, MuPDF reopen ok, pages ≥ 1 = 4. PNG E2E — 16×8 pix
written with Leptonica `pixWriteMemPng` (as in `core_smoke`):
write ok, Png→Pdf ok, exists, size > 0 = 4 (observed PDF
1,500 bytes — image-only document, no font embedded). All temp
files removed by the block.

### Scripted GUI E2E (real GUI interaction)

Method (stepwise, screenshot-verified between actions; destination
preset in the exe-dir `FileConverter.ini` **before** launch —
`[app] lastOutputDir=<temp out dir>`, `openOutputFolderAfterConvert=0`
— as permitted; Add + Convert were still done through the GUI):

1. Temp input `%TEMP%\fc2c2_gui_src\gui_e2e.txt`
   (`"GUI end to end wiring works 67890."`); launched
   `build\Release\FileConverter.exe`.
2. Foreground was seized with the `AttachThreadInput` trick (plain
   `SetForegroundWindow` is blocked by the foreground lock while the
   agent window owns the foreground; wx buttons expose no UIA
   InvokePattern — all wx controls report as `ControlType.Pane` —
   so a verified-foreground **physical mouse click** at the button's
   UIA bounding rect was used for both Add Files… and Convert).
3. The real native picker (“Select files to convert”, `#32770`,
   found as a descendant of the main frame in UIA — desktop-top-level
   polling misses this owned dialog) opened; the full input path was
   pasted into the File-name field (AutomationId 1148) with
   Ctrl+A/Ctrl+V, an incidental “File not found” popup (from an
   earlier automation misstep in the same session) was dismissed with
   its OK button, the full path was re-pasted into the 1148 Edit
   control, and Enter confirmed the dialog. Log: `Added 1 file(s).`
4. Physical click on **Convert** (enabled), output polled (found on
   the first 1 s poll, well within the 30 s budget). Log:
   `Queued 1 file(s) -> PDF` then
   `[gui_e2e.txt] Succeeded: C:\Users\…\Temp\fc2c2_gui_out\gui_e2e.pdf`.
5. Evidence: **output file**
   `%TEMP%\fc2c2_gui_out\gui_e2e.pdf`, **562,887 bytes**, `%PDF`
   head verified; grid row shows `gui_e2e.pdf` / **Succeeded** /
   100 %; **screenshot** `docs/gui-e2e-2c2.png` (56,904 bytes, real
   capture of the app window at that moment, log lines visible).
   App closed cleanly via `CloseMainWindow` (WM_CLOSE; exited within
   5 s, no force-kill). The preset/test `FileConverter.ini` in
   `build\Release` and all `fc2c2_gui_*` temp files were removed
   afterwards and verified absent; no `FileConverter` process left.

Earlier failed attempts (for the record): (a) physical click without
verified foreground — click landed on the background agent window;
(b) UIA InvokePattern — unsupported on wx `Pane` controls;
(c) 25 s desktop-top-level dialog polling — owned picker dialog is
not a desktop child in UIA, so it was missed (the stepwise
main-descendant search used in the successful run is what found it).

### Verification

Commands run (from repo root, each shell block setting the vcpkg root):

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
.\build\Release\pdf_smoke.exe
```

- Configure: **PASS**, exit 0; probes ON plus
  `FC_HAVE_PDF_RENDERER=ON`, `FC_HAVE_IMAGE_PARSER=ON`.
- Build: **PASS**, exit 0, no warnings (`/W4`).
- `core_smoke`: **223 checks, 0 failures, PASS** — unchanged count
  (RegisterConverters compiles there parser-only by design).
- `pdf_smoke`: **41/41 checks, PASS** — before 19, after 41 (+22).
  Existing smoke PDF still 13,471,834 bytes / 2 pages; new E2E txt
  PDF 562,850 bytes / 1 page.
- GUI smoke (start, wait 3 s): `alive=True responding=True`,
  title `File Converter`, closed cleanly. (The full scripted GUI
  E2E above supersedes this smoke.)
- Standalone check (`tools\verify-standalone.ps1`, dumpbin-based):
  **PASS**, exit 0 — system DLLs only,
  `PASS: no non-system/third-party DLL dependencies found.`
- Exe sizes: `FileConverter.exe` **44,925,952 bytes**;
  `core_smoke.exe` 2,706,944 bytes; `pdf_smoke.exe` 41,906,688 bytes.
- Residue check: `build\Release\FileConverter.ini` absent after
  cleanup (verified `exists=False`); no `fc2c2_*` leftovers in TEMP.

### Limitations / deviations

- Registration is compile-guard-driven per target: a build without
  HarfBuzz/Leptonica registers no PdfRenderer (GUI falls back to the
  single disabled-looking `PDF (.pdf)` entry and conversions fail
  honestly per-file); a build without TIFF/Leptonica registers no
  image parsers. `core_smoke` never registers a renderer.
- Only the PDF renderer exists, so the dynamic dropdown currently
  has exactly one item; the double-parenthesis cosmetic noted above
  awaits any future non-PDF renderer.
- The GUI E2E destination was preset via the settings INI (stated
  above); file adding and conversion were real dialog/button
  interactions. Automation scripts were ad-hoc PowerShell/UIA
  helpers in TEMP (not committed to the repo); only their verified
  screenshot was kept, at `docs/gui-e2e-2c2.png`.
- No new parsers/renderers, no MainFrame layout changes, no git commit.

## Phase 2D — ZipReader util + DocxParser (OOXML .docx → Document)

Status: Phase 2D: DONE

Phase 2D adds a minimal ZIP reader (`src/util/ZipReader.hpp/.cpp`,
namespace `fc`) and `fc::DocxParser` (`IParser`, `Format::Docx`),
converting OOXML `.docx` packages to `fc::Document` with strict
formatting fidelity (styles, runs, lists, tables, images, sections,
headers/footers). New vcpkg dependency: `"pugixml"` (1.16 at the
pinned baseline; target verified from
`build/vcpkg_installed/x64-windows-static/share/pugixml/pugixml-config.cmake`
as **`pugixml::pugixml`**, an INTERFACE target over `pugixml::static`).
ZLIB was already an explicit dependency (`find_package(ZLIB REQUIRED)`
→ `ZLIB::ZLIB` for the raw inflate). The parser is registered in
`registerAllConverters()` under `#ifdef FC_HAVE_DOCX_PARSER` (same
guard pattern as `FC_HAVE_IMAGE_PARSER`/`FC_HAVE_PDF_RENDERER`), and
is compiled+linked into `FileConverter`, `core_smoke` and `pdf_smoke`
only when both `pugixml::pugixml` and `ZLIB::ZLIB` targets exist
(sources appended to `FC_PARSER_SOURCES` after the `find_package`
blocks, exactly like ImageParser — the early list is consumed before
those blocks run).

### ZipReader

`readZipFile(path, out, error)` reads the whole file, locates the End
Of Central Directory record by scanning the last
`min(size, 65557+22)` bytes for signature `0x06054b50` (last fitting
occurrence), reads central-directory count/size/offset, and handles
ZIP64 (EOCD locator `0x07064b50` immediately before the EOCD →
ZIP64 EOCD record `0x06064b50`, plus the `0x0001` extra field for
per-entry sentinel sizes/offsets). Central headers
(`0x02014b50`) supply name/method/sizes/local offset; encrypted
entries (`flags & 1`) fail with `"Encrypted ZIP entries unsupported"`.
Entry data is located through the local header (`0x04034b50`):
method 0 is copied (size verified), method 8 is inflated with
`inflateInit2(&strm, -15)` in 64 KiB chunks (other methods fail with
`"Unsupported ZIP compression method N"`). Zip-bomb guard: a
declared or actual uncompressed size over **256 MiB** aborts with
`"ZIP entry too large"`; inflated size is validated against the
central-directory expectation. Directory entries (trailing `/`)
carry no data. `findZipEntry` does an exact match, then a normalized
match (backslash→slash, leading `/`/`./` stripped).

### DocxParser — feature mapping

| OOXML (.docx) feature | fc::Document mapping |
|---|---|
| `docProps/core.xml` `dc:title`/`dc:creator` | `Document.title`/`author` (best effort; title falls back to the file stem) |
| `w:docDefaults` rPr/pPr | base properties under every style chain |
| `w:style` + `w:basedOn` chains (recursive, cycle-guarded) | effective run/paragraph props: docDefaults ← ancestors root..style ← direct formatting. `w:rFonts` (`w:ascii`→`w:hAnsi`→`w:eastAsia`), `w:sz` half-points→pt (`w:szCs` ignored), `w:b`/`w:i`/`w:strike` (no `w:val` or true-ish val = true; `0/false/off` = false), `w:u` (val≠`none`), `w:color` (hex RRGGBB, `auto`→black) |
| Paragraph styles `Heading1..6`/`heading 1..6` (id or name, case-insensitive, ancestors included) and `Title` | `Paragraph.headingLevel` 1..6 (`Title` → 1, documented v1 mapping) |
| `w:pPr/w:jc`, `w:spacing` before/after (twips/20) | `alignment` (left/center/right/both+distribute→Justify) and `spaceBeforePt`/`spaceAfterPt` (direct pPr overrides style) |
| `w:numPr` (direct, else from style pPr) + `word/numbering.xml` (`numId`→`abstractNumId`→level `numFmt`) | `listKind`/`listLevel`: `bullet`→Bullet; decimal/lowerLetter/upperLetter/lowerRoman/upperRoman/ordinal/…→Numbered; `none`/other/unresolvable→Bullet (documented). Counters are the renderer's job (model carries kind+level only) |
| `w:hyperlink` | child runs parsed with the `Hyperlink` style's resolved rPr (when a `Hyperlink` style exists by id/name) under para+run formatting |
| `w:ins`/`w:smartTag`/`w:fldSimple`, body `w:sdt`/`w:sdtContent`, `mc:AlternateContent` Choice | descended (final-view text) |
| `w:tbl`/`w:tblGrid` (`gridCol` twips/20), `w:gridSpan`, `w:vMerge` restart/continue, `w:shd` fill, `w:tcBorders` all-`none`, first-row `w:tblHeader` | `Table.columnWidthsPt`, `cell.colspan`, simple rowspan bookkeeping by grid column (covered cells are **not** added to their row; the spanning cell's `rowspan` grows), `cell.fill`, `cell.border=false`, `hasHeaderRow` |
| `w:drawing`/`w:pict` image (`a:blip r:embed` → per-part rels → zip entry; `wp:extent`/`a:ext` EMU→pt `cx*72/914400`) | `ImageBlock` with mime by extension (png/jpg/jpeg/gif/bmp/tiff/webp; emf/wmf/unknown skipped), emitted as its **own block immediately after the paragraph** (model has no inline images — documented approximation) |
| `w:txbxContent` inside a drawing | its `w:p` paragraphs appended as blocks after the current paragraph (basic) |
| `w:br w:type="page"` in a run | current paragraph segment is flushed and a **new Section** (cloning current page setup/header-footer refs) begins — the model has no page-break block (documented) |
| `w:sectPr` (`w:pgSz`, `w:pgMar` twips/20; `headerReference`/`footerReference` `w:type="default"` else first, resolved via rels) | `Section.page` + header/footer parts parsed (per-part rels) into `section.header`/`footer`. The final body sectPr also **seeds section 0** and page-break clones inherit it — documented v1 approximation (see Limitations) |
| `w:ins` runs taken, `w:del` subtrees skipped | final-view revisions only (documented) |

Empty paragraphs are preserved (empty run list). Adjacent runs with
identical style are merged. Errors: missing `word/document.xml` →
`"Not a valid .docx (missing word/document.xml): <path>"` (exact name,
else case-insensitive search); malformed `document.xml` →
`"Failed to parse word/document.xml: <pugixml error>"`; malformed
styles/numbering/core-props/header/footer parts degrade (part
skipped) instead of failing the parse. Cancellation is checked first
and per top-level block; progress is reported once at completion.
Note on XML text: `pugixml` char mode passes UTF-8 through verbatim
(`w:t` text preserved as-is, incl. trailing spaces).

### Fixture (`tests/fixtures/sample.docx` + `make_fixtures.ps1`)

`tests/fixtures/make_fixtures.ps1` (PowerShell +
`System.IO.Compression`) stages the OOXML parts in a temp directory
and writes `sample.docx` (entries with `/` separators) next to the
script; it is idempotent. Regenerate with:

```
powershell -ExecutionPolicy Bypass -File tests\fixtures\make_fixtures.ps1
```

Parts/content: minimal `[Content_Types].xml` + `_rels/.rels`;
`docProps/core.xml` (title «Fixture Title», creator «Fixture
Author»); `word/styles.xml` (docDefaults Calibri 11; Normal; Title
16pt bold; Heading1 16pt bold `1F3864`; Heading2 13pt bold;
Hyperlink `0563C1` underline; ListParagraph); `word/numbering.xml`
(abstract 0 bullet, abstract 1 decimal; num 1→0, num 2→1);
`word/_rels/document.xml.rels` (rId1 styles, rId2 numbering, rId3
header1, rId4 footer1, rId5 image, rId6 external hyperlink);
`word/header1.xml` «Fixture Header» / `word/footer1.xml` «Fixture
Footer»; `word/media/image1.png` (1×1 transparent PNG, base64
inlined); `word/document.xml` body: Title para «Fixture Title»;
Heading1 «Quarterly Report»; Normal para mixing plain/bold/italic/
bold+italic/underline/strikeout/red(`FF0000`)/14pt runs; hyperlink
«examplelink»; two bullet and two numbered ListParagraphs; 2×2 table
(gridCol 3000/3000 twips, header cells shaded `D9E2F3`, row
Alpha/42) plus a third row with one `gridSpan=2` «WideCell» cell;
image paragraph (`wp:extent` 914400×457200 EMU = 1in×0.5in,
`r:embed` rId5); «BeforeBreak», page-break-only paragraph,
«AfterBreak»; final body `sectPr` A4 (11906×16838 twips, margins
1440/1800/1440/1800, header/footer refs rId3/rId4). Generated
`sample.docx` is 4,310 bytes and committed as a fixture (present in
the repo; not git-committed by this task).

Run twice before the build to confirm idempotency (both runs:
«Wrote …sample.docx (4310 bytes)», exit 0; entry list verified).

### Tests (tests/core_smoke.cpp, appended Phase 2D block)

Guarded by `#ifdef FC_HAVE_DOCX_PARSER`; fixture resolution tries
`tests/fixtures/sample.docx` relative to cwd, else
`<exeDir>\..\..\tests\fixtures\sample.docx` via
`GetModuleFileNameA` (verified PASS from a foreign cwd too). New
checks (+46): fixture found (×2), `format()==Docx`, pre-cancelled
context (`Cancelled`); parse ok; title/author; section 0 page
595±3 × 842±3 pt, top margin 72±2, left 90±2; Heading1 paragraph
(level 1, «Quarterly Report», bold run present); flag runs in the
mixed paragraph — boldword(bold), italicword(italic),
bothstyle(bold+italic), underword(underline), strikeout
(strikethrough), redword(color 255/0/0), big14(≈14pt + Calibri from
docDefaults/Normal); hyperlink run «examplelink» exists and is
blue-ish or underlined (Hyperlink style); ≥2 Bullet and ≥2 Numbered
paragraphs; table — 3 rows, header fill (217,226,243), cell «Alpha»,
wide cell colspan 2 «WideCell», column widths ≈150pt each; image —
ImageBlock ≈72×36pt (±2), `image/png`, non-empty bytes; page break —
≥2 sections with «AfterBreak» in a later section; header/footer of
section 0 contain «Fixture Header»/«Fixture Footer»; corrupt temp
file (`PK junk`) fails to parse.

`pdf_smoke` (unchanged check count, 41): the Phase 2C2 assertion
`!canConvert(Docx,Pdf)` flips to a positive check under
`#ifdef FC_HAVE_DOCX_PARSER` (the target now compiles the parser via
`FC_PARSER_SOURCES` and links `pugixml::pugixml`).

### Verification

Commands run (each shell block setting the vcpkg root; it installed
pugixml 1.16 on first configure):

```
$env:VCPKG_ROOT=".vcpkg"
powershell -ExecutionPolicy Bypass -File tests\fixtures\make_fixtures.ps1   (twice, idempotent)
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
.\build\Release\pdf_smoke.exe
```

- Configure: **PASS**, exit 0; all probes ON plus
  `FC_HAVE_PDF_RENDERER=ON`, `FC_HAVE_IMAGE_PARSER=ON`,
  **`FC_HAVE_DOCX_PARSER=ON`**; vcpkg: «All requested installations
  completed successfully» (pugixml:x64-windows-static@1.16).
- Build: **PASS**, exit 0, no warnings (`/W4`). One test-side defect
  found+fixed during development: commas inside a `Color{...}`
  literal split the `CHECK` macro arguments (hoisted to a variable).
- `core_smoke`: **269 checks, 0 failures, PASS** — before **223**,
  after **269** (+46 new Phase 2D checks). Also PASS when run from a
  foreign cwd (exe-dir fixture fallback). (Leptonica's expected
  stderr lines for the pre-existing image fixtures are unchanged.)
- `pdf_smoke`: **41/41 checks, PASS** — count unchanged; smoke PDF
  still 13,471,834 bytes / 2 pages; empty doc 1 page; txt/png E2E
  unchanged. The Docx registry check now asserts
  `canConvert(Docx,Pdf) == true`.
- GUI smoke (start FileConverter, wait 3 s, close): alive +
  responding, closed cleanly. (DocxParser registration means the GUI
  log now reads 9 parsers, 1 renderer in the all-ON build.)
- Standalone check (`tools\verify-standalone.ps1`): **PASS** — same
  20 system DLLs only.
- Exe sizes: `FileConverter.exe` **45,053,952 bytes** (+128,000 vs
  2C2 — the DocxParser object is now referenced/registered);
  `core_smoke.exe` 2,851,840 bytes; `pdf_smoke.exe` 42,037,248 bytes.

### Limitations / deviations

- **Final-view revisions only:** `w:ins` content is taken, `w:del`
  subtrees are skipped (documented simplification).
- **Inline images become following blocks:** the model has no inline
  images, so each drawing's `ImageBlock` is emitted immediately
  after its paragraph (paragraphs containing only an image yield an
  empty paragraph + image block — the common standalone case keeps
  its order).
- **Page breaks** split into new Sections cloning the current page
  setup/header-footer refs (no page-break block in the model).
- **Section semantics are approximate (v1):** the final body
  `sectPr` seeds section 0; body-level sectPr applies to the section
  being built; paragraph-level `w:sectPr` applies to the section it
  terminates, then a default section starts. Multi-section documents
  with differing per-section setups are NOT faithfully reproduced.
- **Header/footer:** `default` type (else first) only; even/first
  variants ignored. Tables inside headers/footers are flattened to
  their cells' paragraphs.
- **Textboxes:** basic — `w:txbxContent` paragraphs are appended
  after the containing paragraph (no geometry/anchoring).
- **Skipped entirely:** footnotes/endnotes/comments (references and
  parts), fields and field instructions (`w:instrText`/`fldChar`; the
  last rendered field result inside `w:fldSimple` runs is kept),
  SmartArt/charts/OLE/`w:pict` vector shapes, `w:sym` symbols,
  embedded fonts, `w:ind` paragraph indents (model has no field;
  list levels come from `numPr` only), theme fonts/colors (only the
  literal font name / hex color is used), `w:titlePg` (title-page
  header/footer variants).
- **Nested tables** inside cells are flattened: each nested row
  becomes one paragraph joining its cells' texts with `' '`.
- **ZipReader v1:** whole-file reads; stored/deflate only; encrypted
  and other-method entries fail the whole archive; 256 MiB per-entry
  inflate cap.
- No GUI changes, no other parsers, no git commit (fixture files
  simply present).

## Phase 2E — XlsxParser (.xlsx → Document) + ExcelNumberFormat

Status: Phase 2E: DONE

Phase 2E adds `fc::XlsxParser` (`IParser`, `Format::Xlsx`) and the
reusable `fc::formatExcelNumber` / `fc::isDateFormatId` helpers,
converting OOXML `.xlsx` packages to `fc::Document` with **one
`Section` + one `Table` per worksheet** (plus any drawing images
appended after the table), formatted cell display text, and rich
(shared-string) runs. It reuses the Phase 2D `ZipReader` + pugixml
stack and mirrors the Docx guard exactly: sources are appended to
`FC_PARSER_SOURCES` and added to `FileConverter` / `core_smoke` /
`pdf_smoke` only when both `pugixml::pugixml` and `ZLIB::ZLIB`
targets exist, with `FC_HAVE_XLSX_PARSER=1` defined on all three
targets and registration under `#ifdef FC_HAVE_XLSX_PARSER` in
`RegisterConverters.cpp`. No new vcpkg dependencies (pugixml + zlib
were already present). Namespace-prefixed and default-namespace
part names are normalized through local `localName()` helpers
copied/adapted locally in this parser (DocxParser untouched).

### Files created / edited

Created:

| File | Contents |
|---|---|
| `src/parsers/ExcelNumberFormat.hpp` (+ `.cpp`) | `formatExcelNumber(value, numFmtId, customFormats, date1904)` + `isDateFormatId(id, customFormats)` in namespace `fc`, for reuse by future writers. |
| `src/parsers/XlsxParser.hpp` (+ `.cpp`) | `XlsxParser : public IParser`, workbook/theme/styles/sharedStrings/sheet parsing, colors, merges, hyperlinks, drawings. |
| `tests/fixtures/sample.xlsx` | Generated fixture (4,330 bytes; see Fixture). |

Edited:

- `CMakeLists.txt` — `FC_HAVE_XLSX_PARSER` CMake variable +
  status line; `src/parsers/XlsxParser.cpp` +
  `src/parsers/ExcelNumberFormat.cpp` appended to
  `FC_PARSER_SOURCES` and added to `FileConverter`/`core_smoke`
  inside the existing Phase 2D pugixml/ZLIB guard (compile
  definitions `FC_HAVE_DOCX_PARSER=1 FC_HAVE_XLSX_PARSER=1` on
  both); `pdf_smoke` gets the matching `FC_HAVE_XLSX_PARSER=1`
  definition/link when the CMake variable is on (its sources come
  from `FC_PARSER_SOURCES`).
- `src/core/RegisterConverters.cpp` (+ `.hpp` doc comment) —
  `#ifdef FC_HAVE_XLSX_PARSER` include + `XlsxParser` registration.
- `tests/fixtures/make_fixtures.ps1` — appended a
  `Make-SampleXlsx` function (own stage dir/part writer/zip loop)
  called after the unchanged docx generation (docx still 4,310
  bytes, byte-identical behaviour).
- `tests/core_smoke.cpp` — appended the Phase 2E test block
  (guarded by `FC_HAVE_XLSX_PARSER`); all 269 pre-existing checks
  kept.
- `docs/phase2-report.md` — this section.

### XlsxParser — feature mapping

| OOXML (.xlsx) feature | fc::Document mapping |
|---|---|
| `xl/workbook.xml` sheets (workbook rels `r:id` → part, normalized for leading `/xl/` and relative `../` targets) + `workbookPr date1904` | one `Section` per sheet in workbook order; 1904 date system flag threaded into the number formatter |
| `docProps/core.xml` `dc:title`/`dc:creator` | `Document.title`/`author` (best effort; title falls back to file stem) |
| `xl/theme/theme1.xml` (or workbook-rel theme part) `clrScheme`: `srgbClr val` / `sysClr lastClr` per entry; missing entries keep the documented Office fallback palette (dk1 `000000`, lt1 `FFFFFF`, dk2 `44546A`, lt2 `E7E6E6`, accent1 `4472C4`, accent2 `ED7D31`, accent3 `A5A5A5`, accent4 `FFC000`, accent5 `5B9BD5`, accent6 `70AD47`, hlink `0563C1`, folHlink `954F72`) | theme-index → `Color` palette; theme index order lt1, dk1, lt2, dk2, accent1..6, hlink, folHlink |
| Color values: `rgb` (AARRGGBB, alpha ignored), `theme` (+ `tint`), `indexed` (full classic ECMA 64-entry palette embedded in the parser — 0 black/auto, 1 white, 2 red, 3 green, 4 blue, …; a custom `colors/indexedColors` palette in styles.xml overrides entries; 64/65 system fg/bg map to black/white), `auto` → black. Theme tint uses the standard HSL luminance adjustment (`tint<0: L*=1+tint`, else `L=L*(1-tint)+tint`, H/S preserved) | `RunStyle.color`, `TableCell.fill` |
| `xl/sharedStrings.xml` `si`: direct `t`, or rich `r` runs (text from `t`, overrides from `rPr`: `b/i/strike/u/sz/rFonts latin/color`); phonetic `rPh` subtrees skipped | shared-string runs merged over the cell font style when a cell references them |
| `xl/styles.xml`: `numFmts` (id → formatCode), `fonts` (name/sz/b/i/strike/u/color), `fills` (solid `fgColor` only; `none`/`gray125` → no fill), `borders` (any edge `style` ≠ none), `cellXfs` (`fontId/fillId/numFmtId/borderId/applyNumberFormat` + `alignment horizontal`) | base run style, cell fill, cell border, number format, cell/paragraph alignment. Border decision (documented): with an `s` attribute, `border = (xf.borderId != 0 && that border has a styled edge)`; without `s`, border = true; missing grid cells border = true. Alignment: left/center/right/justify, `fill`/`distribute` → Justify, `centerContinuous` → Left (documented); vertical/wrap ignored |
| Sheet `pageSetup` (`paperSize` 1 Letter 612×792, 5 Legal 612×1008 Custom, 8 A3 841.89×1190.55, 9 A4 595.28×841.89; `orientation=landscape` swaps w/h) + `pageMargins` (inches ×72) | `Section.page` (A4 default otherwise); fit-to-page and printOptions ignored |
| `sheetFormatPr` `defaultColWidth` (else `baseColWidth`, else 8.43) + `cols/col` (`width`, `customWidth`, `hidden`, min/max ranges). Width formula `(chars*7+5)*72/96` pt (MDW fixed 7px, documented) | hidden columns are **compressed out** of the grid (later columns shift left); `Table.columnWidthsPt` is set **only when any visible column is custom-width**, with default-width columns filled from `defaultColWidth` |
| `sheetData/row` (`r` fallback sequential, `hidden=1` rows skipped entirely — compressed out, documented; row heights ignored) + `c` (`r` ref fallback per-row cursor, `t`, `s`): `t=s` shared string (rich runs kept), `t=inlineStr` (`is` rich runs), `t=str` cached formula string, `t=b` → `TRUE`/`FALSE`, `t=e` error text as-is, numeric/`t=d` → `formatExcelNumber` (apply rule: `applyNumberFormat=1`, or absent-and-`numFmtId!=0`; missing `v` → empty; `<f>` formulas ignored, cached `<v>` displayed) | one `Paragraph` per cell with formatted display text + merged rich runs (adjacent equal styles merged) |
| `mergeCells/mergeCell` refs | top-left cell gets `colspan`/`rowspan` (clamped to the visible portion when hidden rows/cols intersect); covered slots are **not** added to their row vector (same convention as DocxParser, which the renderer consumes) |
| `hyperlinks/hyperlink` (`ref` single/range, `r:id`/`location`) | runs of matching cells get underline + color `0563C1` (documented) |
| `drawing` → sheet rels → drawing part `pic`/`a:blip r:embed` → drawing rels → media bytes; `a:ext`/`xdr:ext` EMU → pt (`cx*72/914400`) | `ImageBlock`s **appended after the table** (anchor positions ignored, documented); mime by extension (png/jpg/jpeg/gif/bmp/tiff/webp, others skipped); anything missing skips silently |
| Grid construction | rows 1..max visible row, cols 1..max visible col (hidden excluded) from the cells/merges only (`dimension` ignored); missing cells are empty `TableCell`s (border true); `Table.hasHeaderRow=false` always (Excel has no inherent header; printTitles ignored) |

Errors: unreadable ZIP → `"Cannot read .xlsx ZIP archive '<path>': …"`;
missing `xl/workbook.xml` →
`"Not a valid .xlsx (missing xl/workbook.xml): <path>"`; malformed
workbook → `"Failed to parse xl/workbook.xml: …"`; a missing or
malformed sheet part fails the whole parse with
`"Failed to parse sheet '<name>': …"` (documented). Malformed
theme/styles/sharedStrings/core-props parts degrade to defaults
instead of failing. Cancellation is checked first and per sheet/row.

### ExcelNumberFormat — supported subset

- Built-in ids mapped to patterns then run through the custom
  formatter: 0 General, 1 `0`, 2 `0.00`, 3 `#,##0`, 4 `#,##0.00`,
  9 `0%`, 10 `0.00%`, 11 `0.00E+00`, 14 `mm-dd-yy`, 15 `d-mmm-yy`,
  16 `d-mmm`, 17 `mmm-yy`, 18 `h:mm AM/PM`, 19 `h:mm:ss AM/PM`,
  20 `h:mm`, 21 `h:mm:ss`, 22 `m/d/yy h:mm`, 37 `#,##0 ;(#,##0)`,
  38 `#,##0 ;[Red](#,##0)`, 39/40 accounting 2dp variants,
  44 `$#,##0.00` (approx of `_("$"* #,##0.00_)`), 49 `@`. Unknown
  ids fall back to General. Custom formats (id ≥ 164 etc.) win
  over built-ins.
- General: integral values with |v| < 1e15 print as integers;
  otherwise `%.15g`, reformatted fixed-point (trailing zeros
  trimmed) instead of scientific for moderate magnitudes.
- Sections: `;` split outside quotes/brackets; 1 section =
  pos/zero/neg-with-`-`-prefix-on-absolute-value, 2 = pos&zero/neg,
  3 = pos/neg/zero (empty section renders nothing), 4th (text)
  ignored for numbers. Rounding is half-away-from-zero.
- Tokens: `0` mandatory, `#`/`?` optional, `.` decimal (trailing
  zeros trimmed to the `0` count), `,` grouping (trailing integer
  commas scale ÷1000), `%` multiplies by 100 per `%` and renders
  in place, `E+00`/`E-00` scientific (mantissa formatted per the
  cluster, exponent signed/padded per the pattern).
- Literals: `"..."` quoted (doubled `""` = one quote),
  `\`-escaped chars, `_x` → one space, `*x` fill skipped,
  `[...]` groups dropped (colors `[Red]`, conditions/currency
  codes) except elapsed `[h]`/`[mm]`/`[ss]`. `@` (whole-section
  or built-in 49) → General formatting of the value.
- Dates/times: `yyyy yy y`, `m mm` (month, or minutes after `h`
  or before `ss`), `mmm` (Jan…), `mmmm`, `mmmmm` (first letter),
  `d dd` (+ `ddd`/`dddd` weekday names), `h hh` (12-hour with
  AM/PM), `mm` minutes, `ss`, `AM/PM`, `A/P` (case preserved
  from the token), elapsed `[h]/[m]/[s]`. Fractional days → time
  of day, rounded to the smallest displayed unit. Epoch
  1899-12-30 (1904 system: 1904-01-01) applied uniformly, so
  Jan/Feb 1900 serials carry the accepted leap-bug shift;
  negative date serials render as `##########`.
- Date detection (for `isDateFormatId` and parser dispatch):
  outside quotes/brackets (elapsed groups kept), any `y`, `d`,
  `h`, `s`, `AM/PM`/`A/P`, or an `m` with no digit placeholders
  means date/time.

Verified by the direct checks below plus the fixture formats
`0.00`, `0.00%`, `0.0" kg"`, `mm-dd-yy`, `#,##0` rounding
(1234.5 → `1,235`), General, `#,##0;(#,##0)` negatives
(`(1,235)`), accounting `$#,##0.00`, and `h:mm:ss AM/PM`.

### Fixture (`tests/fixtures/sample.xlsx` + `make_fixtures.ps1`)

`Make-SampleXlsx` stages: minimal `[Content_Types].xml`
(rels/xml/png defaults + workbook/sheets/styles/sharedStrings/
theme/core overrides); `_rels/.rels`; `docProps/core.xml`
(title «Workbook Fixture», creator «Fixture Author»);
`xl/workbook.xml` (`date1904=0`, sheets Data rId1 / Second rId2);
`xl/_rels/workbook.xml.rels` (worksheets, styles rId3,
sharedStrings rId4, theme rId5); `xl/theme/theme1.xml` (Office
clrScheme dk1/lt1 sysClr, dk2 `44546A`, lt2 `E7E6E6`,
accent1 `4472C4`, accent2 `ED7D31`, accent3 `A5A5A5`,
accent4 `FFC000`, accent5 `5B9BD5`, accent6 `70AD47`,
hlink `0563C1`, folHlink `954F72`); `xl/sharedStrings.xml`
(8 strings: Name/Value/When/Note/Alpha/Beta, rich
«Rich»+bold-red«Text», WideMerged); `xl/styles.xml` (custom
fmt 164 `0.0" kg"`; fonts Calibri 11 / bold / italic 14; fills
none, gray125, solid `FFD9E2F3`, solid theme-4; borders empty
and all-thin; cellXfs 0..7 wiring those to formats 2/10/14/164,
the theme fill + center alignment, and the italic font);
`xl/worksheets/sheet1.xml` (defaultColWidth 10, custom cols
A=20/C=14; rows: styled headers s=1; Alpha / 1234.5 fmt2 /
44927 fmt14 / rich shared string; Beta / 0.5 fmt10 / 12.345
fmt164 / formula `B2*2` cached 2469; WideMerged s=6 merged
A4:B4 (B4 element omitted) / TRUE / `#DIV/0!`; pageMargins
0.5in, pageSetup A4 portrait); `xl/worksheets/sheet2.xml`
(empty `sheetData`). Generated `sample.xlsx` is 4,330 bytes.
The script was run twice before the build (idempotent:
«Wrote …sample.docx (4310 bytes)» + «Wrote …sample.xlsx
(4330 bytes)» both runs).

### Tests (tests/core_smoke.cpp, appended Phase 2E block)

Guarded by `#ifdef FC_HAVE_XLSX_PARSER`; fixture resolution
mirrors the docx block (cwd-relative, else exe-dir
`<exeDir>\..\..\tests\fixtures\sample.xlsx` via
`GetModuleFileNameA`; verified PASS from a foreign cwd too).
New checks (+46): fixture found (×2), `format()==Xlsx`,
pre-cancelled context (`Cancelled`); direct number-format
checks — `0.5` fmt10 `50.00%`, `1234.5` fmt3 `1,235`,
`12.345` fmt164 `12.3 kg`, `44927` fmt14 `01-01-23`,
`0.1234` fmt1 `0`, `-1234.5` fmt37 `(1,235)`, `1234.5` fmt44
`$1,234.50`, `0.75` fmt19 `6:00:00 PM`, `2469` General;
fixture parse — ok, title «Workbook Fixture», 2 sections,
section 0 top margin ≈36pt (±1.5), section 1 blocks empty;
table — 4 rows, row 1 has 4 cells, A1 «Name» + bold run +
fill (217,226,243), B2 `1234.50`, C2 `01-01-23`, D2
«RichText» with a «Rich» run and a bold red (255,0,0) «Text»
run, B3 `50.00%`, C3 `12.3 kg`, D3 `2469`, row 4 has 3 cells
(B4 covered), A4 colspan 2 «WideMerged» fill (68,114,196)
alignment Center, C4 `TRUE`, D4 `#DIV/0!`; column widths —
size 4, ≈108.75 / 56.25 / 77.25 pt (±2); corrupt temp file
fails to parse.

`pdf_smoke` (unchanged check count, 41): it now also compiles
the XlsxParser via `FC_PARSER_SOURCES` and registers it
(compile-definition/link only; no new checks there).

### Verification

Commands run (each shell block setting the vcpkg root,
preset `msvc-static-release`, all `FC_WITH_*=ON` +
`FC_BUILD_TESTS=ON`):

```
$env:VCPKG_ROOT=".vcpkg"
powershell -ExecutionPolicy Bypass -File tests\fixtures\make_fixtures.ps1   (twice, idempotent)
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON -DFC_BUILD_TESTS=ON
cmake --build --preset msvc-static-release
.\build\Release\core_smoke.exe
.\build\Release\pdf_smoke.exe
```

- Configure: **PASS**, exit 0; all probes ON plus
  `FC_HAVE_PDF_RENDERER=ON`, `FC_HAVE_IMAGE_PARSER=ON`,
  `FC_HAVE_DOCX_PARSER=ON`, **`FC_HAVE_XLSX_PARSER=ON`**;
  vcpkg: «All requested packages are currently installed».
- Build: **PASS**, exit 0, no warnings (`/W4`; one C4458
  shadow warning in the new parser was found and fixed during
  development).
- `core_smoke`: **315 checks, 0 failures, PASS** — before
  **269**, after **315** (+46 new Phase 2E checks). Also PASS
  from a foreign cwd (exe-dir fixture fallback).
- `pdf_smoke`: **41/41 checks, PASS** — count unchanged;
  smoke PDF still 13,471,834 bytes / 2 pages; empty doc
  1 page; txt/png E2E unchanged.
- GUI smoke (start FileConverter, wait 3 s, close):
  alive + responding (`File Converter` title), closed
  cleanly; the `FileConverter.ini` the app writes on exit
  (618 bytes) was removed afterwards. (XlsxParser
  registration means the GUI log now reads 10 parsers,
  1 renderer in the all-ON build, and .xlsx → PDF works
  through the registered parser.)
- Standalone check (`tools\verify-standalone.ps1`,
  dumpbin-based): **PASS** — same 20 system DLLs only.
- Exe sizes: `FileConverter.exe` **45,181,952 bytes**
  (+128,000 vs 2D); `core_smoke.exe` 2,992,128 bytes;
  `pdf_smoke.exe` 42,167,808 bytes.

### Limitations / deviations

- **Cached values only:** formulas are never evaluated; the
  cached `<v>` result is displayed (a formula cell with no
  cached value renders empty). Error cells show their cached
  error text.
- **Hidden rows/columns are compressed out** of the model
  grid (later rows/columns shift up/left); merged ranges
  intersecting hidden rows/columns are clamped to their
  visible portion anchored at the first visible cell.
- **Row heights ignored** (the model has no row-height
  field); **column widths are approximate** (fixed 7px MDW
  for Calibri 11 regardless of the workbook default font,
  `(chars*7+5)*0.75` pt; widths emitted only when at least
  one visible column is custom-width).
- **Drawings:** images are appended after the sheet table
  in document order; anchor positions/sizes beyond extents
  (floating offsets, cell anchoring) are ignored. Charts,
  drawing shapes/textboxes, pivots, sparklines are skipped.
- **Ignored features:** conditional formatting, data
  validations, freeze panes, filters, print titles/areas,
  page setup fit-to-page scaling, comments/notes, phonetic
  text, fraction number formats (`# ?/?` degrades to digit
  placeholders), bracket conditions in number formats
  (`[>=100]` etc. — groups are dropped, the section applies
  unconditionally), and locale-specific format codes.
- **Date quirks (documented):** the 1899-12-30 epoch is
  applied uniformly (Jan/Feb 1900 serials shift by the
  accepted leap-bug day); serial 0 in the 1900 system shows
  1899-12-30 rather than Excel's fictitious 1900-01-00;
  negative date serials render as `##########`.
- **Indexed colors 64/65** (system foreground/background)
  map to black/white; a custom styles palette overrides
  default entries index-by-index (documented choice).
- The ECMA indexed palette embedded here is the standard
  64-entry table (0 black, 1 white, 2 red, 3 green, …,
  63 `333333`); the parenthetical example values in the
  task brief (3=`EEECF1`, 4=`1F497D`, …) are the legacy
  default *theme* palette, not the indexed palette, and
  were not used for `indexed` colors.
- Hyperlinks are styled (underline + `0563C1`) but URLs are
  not kept (the model has no link field); internal
  (`location`) and external (`r:id`) links style alike.
- No CSV parser yet (`Format::Csv` remains unregistered),
  no GUI/renderer changes, no git commit (fixture files
  simply present).
