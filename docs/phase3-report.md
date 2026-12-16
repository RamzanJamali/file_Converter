# Phase 3A report — PdfParser (MuPDF stext -> fc::Document)

Phase 3A implements `src/parsers/PdfParser.{hpp,cpp}`: a MuPDF structured-text
parser registered as the `Format::Pdf` parser, plus MuPDF round-trip tests in
`tests/pdf_smoke.cpp`. OCR integration is explicitly a later phase (3E); here,
pages without text become page-render `ImageBlock`s only.

## Files changed

- `src/parsers/PdfParser.hpp` (new), `src/parsers/PdfParser.cpp` (new)
- `src/core/RegisterConverters.cpp` — registers `PdfParser` under
  `#ifdef FC_HAVE_PDF_PARSER` (include and `addParser`, both guarded)
- `CMakeLists.txt` — new `FC_PARSER_SOURCES_MUPDF` variable
  (`src/parsers/PdfParser.cpp`); added to `FileConverter` in the
  `FC_WITH_MUPDF` success branch and to `pdf_smoke` in its own block, each
  only `if(TARGET unofficial::libmupdf::libmupdf)`, each with
  `FC_HAVE_PDF_PARSER=1`. `core_smoke` gets neither the source nor the
  define, so it never links MuPDF for this parser; its
  `RegisterConverters.cpp` compilation excludes `PdfParser` entirely.
- `tests/pdf_smoke.cpp` — Phase 3A round-trip tests (guarded by
  `FC_HAVE_PDF_PARSER`); the Pdf->Pdf `canConvert` check flipped to true
  under the same guard.
- `docs/phase3-report.md` (this file, new)

No writers, GUI layout, or OCR code were touched.

## MuPDF APIs used (libmupdf 1.28.7 vcpkg static, headers under
`build\vcpkg_installed\x64-windows-static\include\mupdf\`)

All signatures below were read from the installed headers (no guessing).

| API | Exact signature / location |
|---|---|
| Context | `fz_context *fz_new_context_imp(...)`; macro `fz_new_context(alloc, locks, max_store)` at `fitz/context.h:346`, used as `fz_new_context(NULL, NULL, FZ_STORE_DEFAULT)` per `parse()` call |
| Handlers | `void fz_register_document_handlers(fz_context *ctx)` at `fitz/document.h:445` |
| Open | `fz_document *fz_open_document(fz_context *ctx, const char *filename)` at `fitz/document.h:502` |
| Password | `int fz_needs_password(fz_context *ctx, fz_document *doc)` (`document.h:633`); `int fz_authenticate_password(fz_context *ctx, fz_document *doc, const char *password)` (`document.h:651`), tried with `""`, then `fz_needs_password` re-checked |
| Metadata (get) | `int fz_lookup_metadata(fz_context *ctx, fz_document *doc, const char *key, char *buf, size_t size)` at `document.h:972`; keys are `FZ_META_INFO_TITLE` = `"info:Title"` and `FZ_META_INFO_AUTHOR` = `"info:Author"` (`document.h:977-979`) — **not** bare `"title"`/`"author"`. Returns bytes needed incl. terminator, or -1. (`fz_set_metadata` at `document.h:987` exists but is not used by a parser.) |
| Pages | `int fz_count_pages(ctx, doc)` (`document.h:707`); `fz_page *fz_load_page(ctx, doc, int)` (`document.h:796`); `fz_rect fz_bound_page(ctx, page)` (`document.h:846`). `fz_rect` is `{float x0, y0, x1, y1}` (`fitz/geometry.h:231`) |
| stext device | `fz_stext_page *fz_new_stext_page(ctx, fz_rect mediabox)` (`fitz/structured-text.h:598`); `fz_device *fz_new_stext_device(ctx, page, const fz_stext_options *options)` (`structured-text.h:930`); options struct `{int flags; float scale; fz_rect clip; ...}` (`structured-text.h:776`) initialised with `fz_init_stext_options` (`:784`). We set `flags |= FZ_STEXT_PRESERVE_IMAGES (4) \| FZ_STEXT_COLLECT_STYLES (32768)` (`structured-text.h:198,211`) — without `PRESERVE_IMAGES` the device drops image blocks |
| Run page | `void fz_run_page(ctx, page, device, fz_matrix transform, fz_cookie *cookie)` (`document.h:868`), called with `fz_identity` + `NULL` cookie |
| Device/page/doc/context drops | `fz_close_device` (`fitz/device.h:406`) then `fz_drop_device` (`device.h:416`); `fz_drop_stext_page` (`structured-text.h:599`); `fz_drop_page` (`document.h:916`); `fz_drop_document` (`document.h:627`); `fz_drop_context` (`context.h:375`) — all on success and error paths |
| stext structs | `fz_stext_block {int type; int id; fz_rect bbox; union {t{first_line,last_line,flags}, i{transform, fz_image *image}, ...} u; prev,next}` (`structured-text.h:445`); block types `FZ_STEXT_BLOCK_TEXT=0`, `FZ_STEXT_BLOCK_IMAGE=1` (`:373`). `fz_stext_line {uint8_t wmode; uint8_t flags; fz_point dir; fz_rect bbox; first_char...}` (`:468`). `fz_stext_char {int c; uint16_t bidi; uint16_t flags; uint32_t argb; fz_point origin; fz_quad quad; float size; fz_font *font; next}` (`:482`) |
| Char color | **`argb` exists in 1.28** (`structured-text.h:487`: "sRGB hex color (alpha in top 8 bits, then r, then g, then b)"). The parser therefore uses the real color (with `COLLECT_STYLES` set); a zero word falls back to opaque black. Char flags (`:497`): `FZ_STEXT_STRIKEOUT=1`, `FZ_STEXT_UNDERLINE=2`, `FZ_STEXT_BOLD=8` |
| Char bbox | from `fz_quad {fz_point ul, ur, ll, lr}` (`geometry.h:780`): min/max of the four corners, computed inline (`fz_rect_from_quad` at `geometry.h:827` also exists but was not needed) |
| Font name | `const char *fz_font_name(fz_context *ctx, fz_font *font)` (`fitz/font.h:210`) |
| Image -> pixmap | `fz_pixmap *fz_get_pixmap_from_image(ctx, fz_image *image, const fz_irect *subarea, fz_matrix *ctm, int *w, int *h)` (`fitz/image.h:67`), called with all-NULL optionals (equivalent to `fz_get_unscaled_pixmap_from_image`, `image.h:78`). There is no `fz_extract_image` / `fz_new_pixmap_from_image` in these headers. The `fz_image*` from `block->u.i.image` is borrowed from the stext page; it is not dropped by the parser |
| Pixmap -> PNG bytes | `fz_buffer *fz_new_buffer_from_pixmap_as_png(ctx, pixmap, fz_color_params)` (`fitz/write-pixmap.h:298`) with `fz_default_color_params` (`fitz/color.h:79`); bytes read via `size_t fz_buffer_storage(ctx, buf, unsigned char **datap)` (`fitz/buffer.h:72`), buffer dropped with `fz_drop_buffer` (`buffer.h:63`). (There is no `fz_write_png` for a buffer target; `fz_write_pixmap_as_png` at `write-pixmap.h:255` writes to an `fz_output`.) `fz_new_buffer_from_image_as_png` (`write-pixmap.h:284`) also exists; the pixmap route was chosen |
| Page render | `fz_pixmap *fz_new_pixmap_from_page(ctx, page, fz_matrix ctm, fz_colorspace *cs, int alpha)` (`fitz/util.h:58`), called with `fz_scale(150.0f/72.0f, 150.0f/72.0f)` (`geometry.h:428`) and `fz_device_rgb(ctx)` (`color.h:297`), alpha 0 — i.e. 150 dpi RGB |
| Exceptions | `fz_try` / `fz_always` / `fz_catch` macros (`context.h:64-66`), `fz_var(var)` (`context.h:63`) for pointers modified inside the try, `const char *fz_caught_message(ctx)` (`context.h:133`). The whole parse body runs inside one `fz_try`; per-page extraction and per-image/per-page-render PNG conversion add nested `fz_try` blocks so one bad image cannot sink the page. MSVC C4611 is disabled around this translation unit (same pattern as the pdf_smoke MuPDF helper) |

## How a page becomes a Section

One Section per PDF page, always `PageSetup{kind=Custom, widthPt = mediabox
width, heightPt = mediabox height, margins = 0}` (writers treat `Custom` as
an explicit size). Title/author come from `info:Title` / `info:Author`.

Pipeline per page:

1. **Raw extraction** (in reading/stext order): text blocks become line
   *fragments* (chars with Unicode, style, origin, quad bbox), image blocks
   become PNG `ImageBlock`s (`mimeType="image/png"`, `sourcePath=inputPath`,
   `widthPt/heightPt` = block bbox size) taken from
   `fz_get_pixmap_from_image` -> PNG buffer. Per-char style: bold = font name
   contains "Bold" (case-insensitive) **or** `FZ_STEXT_BOLD` flag; italic =
   name contains "Italic"/"Oblique"; underline/strikethrough from flags;
   `fontSizePt` = char `size`; color = `argb` (see above); `fontFamily` =
   name with subset prefix (text before the first `+`) stripped and trailing
   `-Bold`/`-Italic`/`-Oblique`/`-BoldItalic`/`,Bold`/... suffixes stripped.
   Unicode: `ch->c <= 0` chars are skipped; surrogates/out-of-range map to
   U+FFFD; UTF-8 encoding is done locally.
2. **Logical-line merge**: fragments from all blocks of the page whose
   y-centers differ by less than `0.5 * max(lineHeight)` are merged into one
   logical line (chars sorted by origin x, originating block sequence numbers
   retained as the paragraph-split hint). This is what makes a table row
   whose cells are separate stext blocks become one line.
3. **Table detection** (below) consumes qualifying logical lines.
4. **Paragraph assembly** over the remaining logical lines (below).
5. Page items (paragraphs, tables, images) are emitted in stext block order
   (each item carries the sequence of its first block).

A page producing **zero text characters** instead becomes a single
150 dpi page-render `ImageBlock` (whole mediabox). This replaces any embedded
image blocks for that page and is the scanned-page representation the later
OCR phase (3E) will consume; no OCR is performed in 3A.

## Heuristics (v1)

### Headings

Document-wide median char font size (all sampled char sizes, capped at
200 000 samples; fallback 11pt). Per paragraph, dominant size = median size
of its non-space chars; ratio `r = dominant / median`:

| r | headingLevel |
|---|---|
| >= 1.75 | 1 |
| >= 1.45 | 2 |
| >= 1.25 | 3 |
| >= 1.12 | 4 |
| else | 0 (body) |

### Paragraph splits

Consecutive logical lines (geometric order on the page) stay in one
paragraph unless any of these fires: the line's stext block set is disjoint
from the paragraph's (block discontinuity); vertical gap
`next.y0 - prev.y1 > 1.5 * prev line height`; dominant-size ratio between
consecutive lines `> 1.25`; or the line itself starts a list item
(bullet/numbered prefix — added after the first round-trip run showed
tightly-drawn consecutive list items landing in a single stext block and
merging into one paragraph whose single `listKind` cannot represent both a
bullet and a numbered item; see Deviations). Lines inside a paragraph are
joined with `'\n'` (merged into the previous run when the style matches).

### Lists

On the paragraph's joined text (leading spaces already trimmed):

- Bullet: first char in {U+2022 `•`, U+00B7 `·`, `-`, `*`} followed by a
  space; the bullet char and all following spaces are stripped.
- Numbered: `^\d{1,3}[.)]\s` (1–3 digits, `.` or `)`, whitespace); the whole
  prefix including following whitespace is stripped.
- `listLevel = clamp(int(indent / 20), 0, 4)` where
  `indent = paragraph bbox x0 - page content min x0`.

### Alignment

With `pageW` = mediabox width: **Center** if block width `< 0.8*pageW` and
`|blockCenterX - pageCenterX| <= 0.04*pageW`; else **Right** if a majority
of lines have `x1` within 2pt of the block `x1` **and** block
`x1 > pageX0 + 0.75*pageW`; else **Left**. (Justify is never inferred.)

### Space insertion

Within a logical line (paragraph path and table cells), a synthetic space
is inserted between consecutive non-space chars when the **edge-to-edge**
gap `next.bbox.x0 - prev.bbox.x1 > 0.6 * prev font size`. Edge-to-edge is
used instead of origin-to-origin (see Deviations). MuPDF's own inserted
space chars suppress this (neither neighbour may be a space).

### Tables (gap-based)

Per logical line, break centers are midpoints of edge-to-edge gaps `> 18pt`
between consecutive non-space chars. A run of >= 2 consecutive lines (each
with >= 1 break, vertically close: gap `<= 2.5 * prev line height`) is a
table candidate; breaks are clustered across the run with ±8pt tolerance
around the running cluster mean, and centers supported by >= 60% of the
run's lines (and >= 2 lines) split the columns. Cells are the chars of each
line split by origin x against the centers (each cell = one `Paragraph`
with its runs, leading/trailing spaces trimmed).
`columnWidthsPt` = distances between successive edges
(`groupX0`, centers..., `groupX1`), so they sum to the group width.
`hasHeaderRow = false` always in v1.

## Round-trip test results (pdf_smoke, Phase 3A block)

Dedicated document (title "Parse Roundtrip", H1 "Smoke Heading" 14pt bold
run rendered at 28pt, body with bold "boldword" + `λ` + `中文`, two bullet
items, one numbered item, 2x2 table Name/Value + Alpha/42, long paragraph
forcing page 2) rendered by PdfRenderer, then parsed by PdfParser:

- parse ok; `doc.title` contains "Parse Roundtrip" ✓
- `sections.size() >= 2` (2 sections; one per page) ✓
- paragraph with `headingLevel >= 1` containing "Smoke Heading" ✓
- bold run containing "boldword" ✓ (no spurious space in the word)
- plain text contains `λ`, `中文`, `Alpha` ✓
- `ListKind::Bullet` paragraph containing "BulletItemOne" ✓
- `ListKind::Numbered` paragraph containing "NumberedItemOne" ✓
- `Table` block with cells exactly `"Alpha"` and `"42"` ✓ (gap-based
  detection worked on the renderer fixture via logical-line merging)
- Pdf->Pdf end-to-end through the registry (parser + renderer) with the
  re-rendered PDF re-validated by MuPDF ("Smoke Heading" found) ✓
- Image-only PDF (single red JPEG, no text): parse ok, at least one
  `ImageBlock` (the 150 dpi page render), zero text paragraphs, no "Smoke"
  in plain text ✓
- Corrupt `.pdf` (garbage bytes): parse fails — `MuPDF error: no objects
  found` (MuPDF also prints its xref-repair warnings to stderr) ✓

Plus the flipped registry check: Pdf->Pdf `canConvert` is now true under
`FC_HAVE_PDF_PARSER`.

## Verification

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(`FC_HAVE_PDF_PARSER=ON` in the status line):

- `core_smoke`: **315 checks, 0 failures PASS** (unchanged)
- `pdf_smoke`: **66/66 PASS** (was 41; +25 checks from this phase; the
  pre-existing flipped Pdf->Pdf check counts in both)
- GUI smoke: `FileConverter.exe` started, alive + responding after 3 s,
  closed cleanly via `CloseMainWindow`
- `dumpbin /dependents FileConverter.exe`: system DLLs only (COMCTL32,
  ole32, USER32, GDI32, WS2_32, bcrypt, CRYPT32, Secur32, IPHLPAPI,
  KERNEL32, ADVAPI32, SHLWAPI, RPCRT4, OLEACC, UxTheme, WINSPOOL, SHELL32,
  COMDLG32, MSIMG32, gdiplus, WSOCK32) — static linking intact, no vcpkg DLLs
- Sizes: `FileConverter.exe` 45.85 MB (48 072 704 bytes),
  `pdf_smoke.exe` 40.32 MB (42 280 448 bytes), `core_smoke.exe` 2.85 MB
  (2 992 128 bytes)
- No-MuPDF spot check: separate configure with `FC_WITH_MUPDF=OFF` (all
  other options ON, `FC_HAVE_PDF_PARSER=OFF`) built `core_smoke` and passed
  **315/315**, proving the guarded `RegisterConverters.cpp` path compiles and
  links without MuPDF. (Temporary build dir removed afterwards.)

## Limitations / deviations

- **Color**: `argb` is used when populated (needs `COLLECT_STYLES`); when
  MuPDF leaves it zero the run color falls back to opaque black.
  Alpha is forced to 255 when MuPDF reports 0 with a non-zero word.
- **No OCR (later phase 3E)**: textless pages are single page-render
  `ImageBlock`s; embedded images on text pages are extracted as PNGs.
  A failing embedded-image decode skips only that image.
- **Tables**: gap-based only — no ruling-line/vector table detection.
  Detection requires the >= 60% shared-break support rule, so ragged or
  heavily justified text can produce false tables or miss real ones.
  `hasHeaderRow` is always false; merged/spanning cells are not inferred.
- **Reading order** = stext (draw) order for emission, geometric order for
  grouping; multi-column pages can interleave wrongly. Horizontal LTR text
  is assumed: chars are sorted by origin x, so RTL/vertical lines
  (`wmode=1`, negative `dir`) are not handled specially in v1.
  Header/footer bands are not separated — all page content lands in the
  section `blocks`.
- **Deviation — space insertion metric**: the task text specified an
  origin-to-origin gap `> 0.6*size`. Applied literally, wide glyphs
  (`w`, `m` advances ≈ 0.9em) would splice false spaces into words
  ("boldw ord") and break the required round-trip check. The implemented
  edge-to-edge gap (`next.x0 - prev.x1 > 0.6*size`) preserves the intent
  (words drawn as separate operations without a space glyph) without the
  false positives.
- **Deviation — list-item paragraph split**: paragraph grouping also splits
  before any line carrying its own bullet/numbered prefix. The first
  round-trip run failed the numbered check without it (bullet + numbered
  items merged into one stext-block paragraph). Consequence: a wrapped
  body line that textually begins with e.g. "1. " will start a new
  paragraph — a documented v1 heuristic risk.
- **Heading heuristic**: purely size-ratio based against the document
  median; documents dominated by headings, or with a median skewed by
  captions/footnotes, can misclassify. Levels 5–6 are never produced.
- **Lists**: a body paragraph literally starting with "- ", "* " or
  "12. " is misread as a list item (prefix stripped). `spaceBeforePt` /
  `spaceAfterPt` are not recovered (left 0); paragraph fragmentation at
  stext block boundaries can split one logical paragraph into several.
- **Fonts**: family cleanup strips any `prefix+` subset tag (not just
  six-uppercase-letter tags) and the listed style suffixes; exotic family
  names ending in those suffixes lose them. Bold also honours MuPDF's
  synthetic-bold flag, which the task's name-only rule did not require.
- PageSetup is always `Custom` with zero margins regardless of the source
  mediabox origin; pages with a non-zero mediabox origin keep absolute
  coordinates internally (only sizes are exposed in the model).

## Phase 3B1 — TextWriter, MarkdownWriter, CsvWriter, CsvParser

Phase 3B1 adds the three text-family renderers plus the CSV parser:
`src/renderers/TextWriter.{hpp,cpp}` (`Format::Text`),
`src/renderers/MarkdownWriter.{hpp,cpp}` (`Format::Markdown`),
`src/renderers/CsvWriter.{hpp,cpp}` (`Format::Csv`) and
`src/parsers/CsvParser.{hpp,cpp}` (`Format::Csv`). No GUI, Docx/Xlsx
writer, or OCR code was touched; the GUI output-format list grows
automatically because it is driven by the registered renderers (in the
full build: Pdf, Text, Markdown, Csv).

### Registration / build wiring

- `CsvParser.cpp` joined the unconditional `FC_PARSER_SOURCES` list in
  `CMakeLists.txt`, so it builds into `FileConverter`, `core_smoke`
  and `pdf_smoke` with no library guard.
- New `FC_RENDERER_SOURCES_BASE` (`TextWriter.cpp`, `MarkdownWriter.cpp`,
  `CsvWriter.cpp`, pure stdlib) is added via `target_sources` to
  `FileConverter` (near the top of the file), `core_smoke` (inside the
  `FC_BUILD_TESTS` block) and `pdf_smoke` (inside its own block).
- `src/core/RegisterConverters.cpp` registers `CsvParser`, `TextWriter`,
  `MarkdownWriter` and `CsvWriter` unconditionally (the
  `RegisterConverters.hpp` comment was updated to match). `PdfParser`
  remains guarded to `FileConverter`/`pdf_smoke` only, so in
  `core_smoke` the new PDF-output conversions are absent while
  Csv<->Markdown/Text conversions are present.

### TextWriter rules

- Body blocks only (section `header`/`footer` ignored). Paragraph ->
  `plainText()`; table row cells joined `" | "`, rows `'\n'` (the blank
  line after a table comes from the block join); image ->
  `altText` if non-empty else `"[Image]"`. Blocks joined `"\n\n"`,
  sections likewise, exactly one trailing `'\n'` at EOF. An empty
  document writes an empty (0-byte) file for every supported encoding.
- `opts.text.encoding` (case-insensitive): `"UTF-8"` writes UTF-8 with
  no BOM; `"UTF-16LE"` writes BOM `FF FE` plus UTF-16LE including
  surrogate pairs; `"Windows-1252"` uses the reverse CP1252 mapping
  (U+0000-U+007F/U+00A0-U+00FF direct, the 0x80-0x9F specials inverted
  from the `TextDecode.hpp` table with the five undefined bytes
  0x81/0x8D/0x8F/0x90/0x9D excluded, everything else -> `'?'`). Any
  other string fails with `Unsupported text encoding: X`.
- `opts.text.wrapWidth > 0` word-wraps paragraph text by UTF-8 code
  points (existing `'\n'` segments are wrapped independently, table
  lines are never wrapped; words longer than the width are
  hard-broken; in wrap mode runs of spaces collapse to one and
  leading spaces are dropped).
- Output parent directories are created when needed (failure is an
  error); the context is checked for cancellation first.

### MarkdownWriter rules

- Headings: `'#' * clamp(level,1,6) + ' ' + inline runs` (newlines in a
  heading become spaces). Body paragraphs convert runs inline: `\``,
  `*`, `_`, `[`, `]` and `\` are backslash-escaped (only these, plus
  `|` inside tables); bold -> `**`, italic -> `*`, both -> `***`,
  strikethrough wraps as `~~...~~` around that; monospace runs
  (font family containing Consolas/Courier/`mono`, case-insensitive)
  -> `` `code` `` with no other wrapping or escaping; a `'\n'` inside
  run text becomes a `"  \n"` hard break. Underline, color and font
  size have no Markdown output. Spaces around a styled core are kept
  outside the markers so emphasis still re-parses.
- Fence heuristic: a paragraph whose non-empty runs are all monospace
  and that is either multi-line or a single run (the shape
  `MarkdownParser` produces for a fence) is emitted as a ```` ``` ````
  block with its plain text.
- Lists: consecutive list paragraphs at the same kind/level form a
  tight list; prefix is `"  " * listLevel` plus `"- "` or `"<n>. "`,
  the counter resets when kind/level changes or a non-list block
  intervenes, and continuation lines are indented past the marker.
- Tables are GFM: the first row is the header row regardless of
  `hasHeaderRow`, followed by a `"| --- |"` separator (one per grid
  column). A colspan cell's text occupies its first column and
  covered columns are empty; short rows are padded. Cell paragraphs
  are joined with `<br>` and inline `'\n'` also becomes `<br>`;
  `|` is escaped as `\|`.
- Images: `![alt](sourcePath)` (alt escaped as above, source path
  verbatim; empty path -> `![alt]()`). Blocks separated by a blank
  line, sections likewise; UTF-8 no BOM; trailing newline; empty
  document -> empty file; parent directories created; cancellation
  checked first.

### CsvWriter rules

- Uses the FIRST table found in the body blocks (later tables and all
  other blocks are ignored). With no table, each body paragraph
  becomes a one-column row; images are skipped. Cell text is
  `TableCell::plainText()` (paragraphs joined `'\n'`); colspan text
  goes in the first column with covered columns empty.
- RFC 4180: a field is quoted when it contains `,`, `"`, `'\n'` or
  `'\r'`, internal quotes are doubled, rows are joined with CRLF and
  the file ends with a final CRLF. UTF-8 without BOM;
  `opts.text.encoding` is ignored (documented). Empty result -> empty
  file; parent directories created; cancellation checked first.

### CsvParser rules

- File bytes are decoded with the shared `TextDecode.hpp` helpers
  exactly like `TextParser` (UTF-8/UTF-16 BOMs, BOM-less UTF-16LE
  heuristic, Windows-1252 fallback), but newlines are NOT normalised,
  so `'\n'`/`'\r'` inside quoted fields survive verbatim.
- RFC 4180 state machine: a quote opens a quoted field only at field
  start; inside quotes `""` is a literal quote and commas/newlines
  are data; rows break on CRLF or LF (a lone CR also breaks, a
  lenient extension); a trailing final newline adds no extra row; an
  unclosed quote at EOF is accepted with the field taken as-is.
- Result: document title = file stem, one section; if any rows were
  found, one `Table` with `hasHeaderRow=true`, rows padded to the
  widest row with empty cells, each cell a single Paragraph with a
  single run holding the raw field text. Empty file -> section with
  no blocks, `ok=true`. Missing file -> `Cannot open input file: ...`;
  cancellation is checked first.

### Tests (Phase 3B1 additions)

`tests/core_smoke.cpp` builds a rich document (H1 "Doc Title", a
paragraph with plain/bold/italic/strikethrough/Consolas-code runs,
two bullets, two numbered items, a 3x3 table `Name|Value|Note` /
`Alpha|42|a,b` / `say "hi"|x|line1\nline2`, and an image with alt
"pic" / source `img/pic.png`) and checks:

- TextWriter UTF-8 contains `Doc Title`, `boldword`, `Alpha | 42`,
  `pic`, and ends with exactly one `'\n'`; an unknown encoding fails
  with `Unsupported text encoding: Bogus-9`.
- TextWriter UTF-16LE starts `FF FE`, contains the LE `D` pattern,
  and round-trips through `TextParser` back to `Doc Title`.
- TextWriter `wrapWidth=10`: the paragraph region before the table
  has no line over 10 code points and the long second word is
  hard-broken after `Hello`.
- MarkdownWriter contains `# Doc Title`, `**boldword**`,
  `*italicword*`, `~~strikeout~~`, `` `codeword` ``, `- BulletOne`,
  `1. First`, `2. Second`, `| Name | Value | Note |`,
  `| --- | --- | --- |`, the unquoted `a,b` cell and
  `![pic](img/pic.png)`.
- CsvWriter framing is CRLF (including the final CRLF) and
  `CsvParser` round-trips the table: cell (0,0) `Name`, (1,2) `a,b`,
  (2,0) `say "hi"`, (2,2) `line1\nline2`.
- `CsvParser` on a hand-written `"a\nb",c\r\n1,2` file yields a
  2-row table with cell (0,0) `a\nb`; a missing file fails with
  `Cannot open input file`.
- Registry: `canConvert(Csv, Markdown)`, `canConvert(Markdown, Text)`
  are true and `canConvert(Svg, Text)` is false in `core_smoke`.

`tests/pdf_smoke.cpp` gained two checks in the Phase 2C2 registry
block: `canConvert(Pdf, Text)` and `canConvert(Pdf, Markdown)` are now
true there (`PdfParser` plus the new writers are all compiled in).

### Verification (Phase 3B1)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(status line shows every `FC_HAVE_*=ON`):

- `core_smoke`: **372 checks, 0 failures PASS** (was 315; +57)
- `pdf_smoke`: **68/68 PASS** (was 66; +2)
- GUI smoke: `FileConverter.exe` started, alive + responding after
  3 s, closed cleanly via `CloseMainWindow` (exit code 0)
- `dumpbin /dependents FileConverter.exe`: system DLLs only (COMCTL32,
  OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32, GDI32, WS2_32,
  bcrypt, CRYPT32, Secur32, IPHLPAPI, KERNEL32, WINSPOOL, SHELL32,
  OLEAUT32, COMDLG32, ADVAPI32, MSIMG32, gdiplus, WSOCK32) — static
  linking intact, no vcpkg DLLs
- Sizes: `FileConverter.exe` 45.90 MB (48 133 120 bytes),
  `core_smoke.exe` 2.93 MB (3 074 560 bytes),
  `pdf_smoke.exe` 40.38 MB (42 341 888 bytes)

### Limitations (Phase 3B1)

- **Markdown links**: the document model already drops link URLs
  (parser keeps text only), so the writer can only emit plain text —
  no `[text](url)` output is possible yet.
- **Underline/color/font size** have no Markdown (or text) rendering
  and are dropped by `MarkdownWriter`; strikethrough/bold/italic and
  monospace code are preserved.
- **Blockquotes are undetectable**: the model has no quote flag (the
  parser stores quotes as italic runs), so quotes come back as plain
  italic paragraphs, never `>` blocks.
- **Fence heuristic ambiguity**: a single-run monospace paragraph is
  indistinguishable from a one-line fenced block, so it is written as
  a fence; a fence whose code text itself contains a ```` ``` ````
  line will break out of the fence.
- **Horizontal rules**: a `"-----"` paragraph (the parser's HR shape)
  passes through as paragraph text and re-parses as a setext heading
  or thematic break depending on context — documented, accepted.
- **CSV is first-table/single-sheet only**: additional tables,
  paragraphs alongside a table, images and section headers/footers
  are not represented; Markdown/Text writers likewise ignore
  headers/footers (body blocks only).
- **TextWriter images** degrade to alt text or the `[Image]`
  placeholder; table colspan/rowspan and cell alignment are not
  represented in text output (rows are the stored cells joined).
- **CsvParser leniency**: characters after a closing quote are kept
  literally, a quote in the middle of an unquoted field is literal,
  and a lone CR breaks rows; strict RFC 4180 files parse identically.
- **Encoding names** are matched case-insensitively against exactly
  `UTF-8`, `UTF-16LE`, `Windows-1252`; other spellings (e.g. `UTF8`)
  are rejected as unsupported rather than guessed.

## Phase 3B2 — ZipWriter util + DocxWriter (Document -> .docx)

Phase 3B2 adds `src/util/ZipWriter.{hpp,cpp}` (a deterministic ZIP
writer mirroring `ZipReader`) and `src/renderers/DocxWriter.{hpp,cpp}`
(`Format::Docx`), which renders an `fc::Document` to a valid OOXML
`.docx` package by hand-built XML (no pugixml needed for writing).
Round-trip tests write with `DocxWriter` and reparse with the existing
`DocxParser`. No XlsxWriter, GUI layout, or OCR code was touched; the
GUI output-format list grows automatically (full build now also
offers Word/.docx). No test assertion was weakened: every check named
in the phase spec is implemented as a hard `CHECK` and passes.

### Files changed

- `src/util/ZipWriter.hpp` (new), `src/util/ZipWriter.cpp` (new)
- `src/renderers/DocxWriter.hpp` (new), `src/renderers/DocxWriter.cpp` (new)
- `CMakeLists.txt` — `ZipWriter.cpp` joins the unconditional
  `FC_CORE_SOURCES`; `DocxWriter.cpp` joins the unconditional
  `FC_RENDERER_SOURCES_BASE`; explicit `ZLIB::ZLIB` links (below)
- `src/core/RegisterConverters.cpp` + `.hpp` comment — `DocxWriter`
  registered unconditionally
- `tests/core_smoke.cpp` — Phase 3B2 round-trip block (+37 checks)
- `tests/pdf_smoke.cpp` — registry check + DocxWriter round-trip (+5)
- `docs/phase3-report.md` (this section)

### Build wiring decision (unconditional, documented)

Unlike `DocxParser` (guarded on `pugixml::pugixml` + `ZLIB::ZLIB`
under `FC_HAVE_DOCX_PARSER`), the writer side is **unconditional**:
`DocxWriter` needs only `ZipWriter` and manual XML strings, so it
joins `FC_RENDERER_SOURCES_BASE` with the Phase 3B1 writers, and
`ZipWriter.cpp` joins `FC_CORE_SOURCES` (compiled into
`FileConverter`, `core_smoke` and `pdf_smoke`). Because `FC_CORE_SOURCES`
is consumed near the top of `CMakeLists.txt` before any
`find_package(ZLIB)`, the links are added explicitly right after the
existing `find_package(ZLIB QUIET)` call: `ZLIB::ZLIB` is linked to
`FileConverter` and (when present) `core_smoke`; `pdf_smoke` already
links `ZLIB::ZLIB` in its own block. zlib is an explicit vcpkg
dependency (`vcpkg.json`), so the target always exists in the preset
build; if it were missing, the Phase 3B2 block warns and the
unconditional `ZipWriter` compile would fail to link (deliberately
loud, not silently skipped).

### ZipWriter (`fc::writeZipFile`)

- Entries are written in the given order (duplicate names are the
  caller's responsibility); parent directories are created.
- Per entry: CRC via zlib `crc32()`; payload raw-DEFLATE compressed
  via `deflateInit2` (windowBits -15, level 6, streamed) and stored
  instead (method 0) unless compression shrinks it by more than the
  16-byte slack (`compressed + 16 < raw` keeps method 8).
- Local headers: signature `0x04034b50`, version needed 20, flags bit
  11 (UTF-8 names), method, crc/sizes, name length, extra length 0,
  **no data descriptor**, and a **fixed DOS timestamp**
  (1980-01-01 00:00:00) — so identical input yields a byte-identical
  archive (verified: two renders of the same document produced the
  same SHA-256). Central directory (`0x02014b50`, version made by 20,
  external attributes 0, per-entry local offsets) and EOCD
  (`0x06054b50`, counts, CD size/offset) follow.
- Plain (non-ZIP64) records only: >65535 entries, names >65535 bytes,
  or any size/offset past 4 GiB fail with a clear error. On failure a
  partially written output file is removed.

### DocxWriter package parts

Written in this fixed order (empty document still gets an implicit
default A4 section, so the package is always valid):

| Part | Contents |
|---|---|
| `[Content_Types].xml` | Defaults for `rels`, `xml`, plus one per image extension actually used; Overrides for document, styles, numbering (lists only), core props, each header/footer part |
| `_rels/.rels` | `officeDocument -> word/document.xml`, `core-properties -> docProps/core.xml` |
| `docProps/core.xml` | `dc:creator` (author) then `dc:title` (title), each only when non-empty; no dates |
| `word/document.xml` | Body (below) |
| `word/styles.xml` | Static template (below) |
| `word/numbering.xml` | Only when any list paragraph exists anywhere (body, headers/footers, table cells) |
| `word/_rels/document.xml.rels` | Always: styles, numbering (when present), header/footer parts, and images referenced from the body |
| `word/header{N}.xml` / `word/footer{N}.xml` | Per section with non-empty header/footer blocks (`<w:hdr>`/`<w:ftr>` roots, own rels) |
| `word/_rels/header{N}.xml.rels` / `footer{N}...` | Only when that part references images |
| `word/media/image{N}.<ext>` | One copy per image block with bytes (no dedup) |

Per-part relationships use a small `RelIds` helper (`rId1`, `rId2`,
... in registration order, deduplicated on type+target): the document
part owns styles/numbering/header/footer/image rels; each
header/footer part owns only its own image rels.

`word/styles.xml` always contains: `docDefaults` (Calibri, `sz 22` =
11pt), `Normal` (default paragraph style), `Title` (28pt, `sz 56`),
`Heading1..6` (`basedOn Normal`, bold, half-point sizes
32/28/26/24/22/22, spacing before/after 240/120, 240/120, 200/100,
200/100, 160/80, 160/80 twips, `keepNext`, outline level),
`ListParagraph` (`basedOn Normal`) and the `Hyperlink` character
style (color `0563C1`, underline single).

`word/numbering.xml` has two shared abstracts: `abstractNumId 0`
(bullet `"•"`, Symbol font) and `abstractNumId 1` (decimal,
`lvlText "%1."` .. `"%9."`), each with 9 levels (`ilvl 0..8`, start 1,
left indent `(level+1)*360` twips, hanging 360), and `numId 1 -> 0`,
`numId 2 -> 1`.

### Model -> OOXML mapping

| Model | OOXML |
|---|---|
| `Document.title` / `author` | `dc:title` / `dc:creator` in `docProps/core.xml` (the parser reads them back as title/author) |
| `Section.page` | `w:sectPr` `pgSz` (twips = `round(pt*20)`; `11906x16838` when a dimension is <= 0; `orient=landscape` iff width > height) and `pgMar` (margins in twips clamped >= 0, header/footer 720, gutter 0) |
| `Section.header/footer` | `word/header{N}.xml` / `footer{N}.xml` parts referenced `w:type="default"` from that section's `sectPr` |
| Section sequence | One OOXML section per model section: blocks, then a section-break paragraph (`<w:p><w:pPr><w:sectPr>...`) after every section but the last, and the final body-level `sectPr` as the last body child |
| `Paragraph.headingLevel > 0` | `w:pStyle Heading{level}` (clamped 1..6) + `keepNext` |
| `Paragraph.listKind != None` | `w:pStyle ListParagraph` + `w:numPr` (`ilvl` = listLevel clamped 0..8, `numId` 1 = bullet / 2 = numbered) |
| `Paragraph.alignment` | `w:jc` (left/center/right/both), always emitted |
| `spaceBeforePt/spaceAfterPt > 0` | `w:spacing w:before/w:after` in twips |
| `TextRun` text | Split on `\n` -> `<w:br/>` between segments, on `\t` -> `<w:tab/>`; each chunk a `<w:r>` with `<w:t xml:space="preserve">` (CR/CRLF normalised to breaks first) |
| `RunStyle` | `w:rPr`: `rFonts` (ascii+hAnsi) when family non-empty, `b`, `i`, `strike`, `color` when not black, `sz`/`szCs` = `round(pt*2)` when > 0, `u val=single`. XML text escapes `&<>` and strips invalid control chars; attributes also escape quotes |
| `Table` | `tblPr` (`tblW 0/auto`, all borders single `sz=4` — see Limitations), `tblGrid`, `tblHeader` on row 0 iff `hasHeaderRow`; column widths used as-is in twips when `columnWidthsPt.size() == gridCols` and sum > 0, else the content width (page width minus margins, fallback 468pt) split equally |
| `TableCell.colspan/rowspan` | `gridSpan`; `vMerge val=restart` on the start cell and `<w:vMerge/>` continue cells (with the covering span's `tcW`) emitted before/between/after the model cells of each following row, reconstructing the grid the parser's omission-style rows imply |
| `TableCell.fill` | `w:shd w:val="clear" w:color="auto" w:fill="RRGGBB"` |
| `TableCell.border == false` | `w:tcBorders` with all four edges `val="none"` |
| `ImageBlock` (bytes from `bytes`, else readable `sourcePath`) | `word/media/image{N}.<ext merged from mime>` + inline drawing paragraph (`wp:inline`, extent in EMU = `round(pt*914400/72)`, `wp:docPr descr` = altText, `a:blip r:embed` to the referencing part's rels). Extent pt used as-is when both > 0, else PNG IHDR / JPEG SOF sniffing at 96dpi for the missing dimensions, else 144x108pt |
| `ImageBlock` without bytes | Degrades to a paragraph holding the altText run (or `<w:p/>`) |

### Tests (Phase 3B2 additions)

`tests/core_smoke.cpp` (guarded by `FC_HAVE_DOCX_PARSER`, so the
reparse uses the real parser) builds a rich document — A4 section with
72pt margins, title `Writer Doc`, author `Docs`, H1 bold
`HeadingWriter`, a mixed-style paragraph (`PlainCal` in Calibri,
`boldword`, `italicword`, `underword`, `strikeout`, red `redword`,
14pt `big14`), bullets `BulletOne`/`BulletTwo`, numbered `NumOne`, a
table with `D9E2F3`-filled `Name`/`Value` header cells and an
`Alpha`/`42` row, and a real 8x8 JPEG (Leptonica `pixWriteMemJpeg`)
at 72x36pt — then checks:

- render ok, file exists, size > 1000 bytes; `DocxWriter.format() ==
  Format::Docx`
- reparse ok; `title == "Writer Doc"`, `author == "Docs"`
- H1 paragraph (`headingLevel == 1`) containing `HeadingWriter`
- a bold run containing `boldword`; the `redword` run reparses with
  color (255,0,0)
- >= 1 bullet paragraph containing `BulletOne`; >= 1 numbered
  paragraph containing `NumOne`
- table: `Name` cell fill == (217,226,243), plus `Alpha` and `42`
  cells present
- `ImageBlock` exists with widthPt 72±3, heightPt 36±3,
  `image/jpeg`, non-empty bytes

Plus a dedicated rowspan document (row 0: `CellA` rowspan 2 + `CellB`;
row 1: only `CellC`, parser-style omission) whose round-trip must
recover a table where `CellA` has `rowspan == 2` and `CellC` exists,
and an empty document (no sections) that renders ok and reparses ok
with >= 1 section. Registry: `canConvert(Text, Docx)` and
`canConvert(Docx, Text)` are true in this configuration.

`tests/pdf_smoke.cpp` gained `canConvert(Pdf, Docx) == true` in the
registry block and a round-trip block: a tiny document (H1
`Smoke Heading` + body) rendered with `DocxWriter` and reparsed with
`DocxParser` recovers a heading paragraph containing `Smoke Heading`.

### Verification (Phase 3B2)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(status line shows every `FC_HAVE_*=ON`):

- `core_smoke`: **409 checks, 0 failures PASS** (was 372; +37)
- `pdf_smoke`: **73/73 PASS** (was 68; +5)
- GUI smoke: `FileConverter.exe` started, alive + responding after
  3 s, closed cleanly via `CloseMainWindow` (exit code 0)
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32, GDI32,
  WS2_32, bcrypt, CRYPT32, Secur32, IPHLPAPI, KERNEL32, WINSPOOL,
  SHELL32, OLEAUT32, COMDLG32, ADVAPI32, MSIMG32, gdiplus, WSOCK32)
  — static linking intact, no vcpkg DLLs
- Sizes: `FileConverter.exe` 46.01 MB (48 249 344 bytes),
  `core_smoke.exe` 3.06 MB (3 207 680 bytes),
  `pdf_smoke.exe` 40.49 MB (42 459 648 bytes)
- Extra manual check (not a smoke test): a two-section document with
  headers/footers, tab/newline runs, a list level, rowspan + colspan
  + borderless/filled cells, an image and a byte-less image was
  rendered and inspected with Python `zipfile` (all parts well-formed
  XML, `testzip` clean, every content-type override exists, every
  relationship target resolves) and reparsed with `DocxParser`
  (2 sections with correct page setups, headers/footers on the right
  sections, `CellA` rowspan 2, `border=false` and fill preserved,
  wide cell colspan 2). Rendering it twice gave identical SHA-256.

### Limitations (Phase 3B2)

- **No links/footnotes/fields**: the model stores no hyperlink URL
  (and no footnotes/endnotes/comments/fields/bookmarks/textboxes),
  so runs are emitted as styled text only — the `Hyperlink` character
  style exists in `styles.xml` but no `w:hyperlink` element is ever
  written, and URLs do not round-trip (they are not in the model).
- **Images**: no deduplication (each `ImageBlock` gets its own media
  copy), bytes come from memory or a readable `sourcePath` file at
  render time, and a block with neither degrades to an alt-text
  paragraph. Images are always inline in their own paragraph (no
  floating anchors, wrapping, rotation or cropping); the parser
  turns that paragraph back into an (empty) paragraph plus a
  following `ImageBlock`. Only PNG/JPEG dimensions are sniffed when
  the block size is missing (other formats fall back to 144x108pt);
  unknown mime types map to `.png` media.
- **Numbering**: a single bullet and a single decimal abstract are
  shared by every list (`numId` 1/2), so Word's per-`numId`+level
  counters mean separate lists of the same kind/level continue each
  other's numbering instead of restarting, and decimal level text is
  simplified (`%1.` .. `%9.` per level). Custom starts, formats and
  label text are not representable.
- **Sections**: exactly one OOXML section per model `Section`
  (section-break paragraph between, final body-level `sectPr`), with
  Word's default section type and `default` header/footer references
  only — no continuous sections, title pages, or even/odd
  headers/footers. Reparse therefore also yields the empty
  section-break paragraph as a block in the closed section.
- **Tables**: borders are always emitted (`single`, `sz 4`, color
  auto; `Table.borderWidthPt/borderColor` are not represented) except
  that a `border == false` cell gets all-none `tcBorders`. No cell
  margins/padding are emitted (Word defaults apply), no table
  alignment/fixed-layout (grid + `tblW auto` only), and cell
  alignment is carried by the cell paragraphs' `jc`, not `tcPr`. A
  rowspan extending past the last row, or grid coverage inconsistent
  with the model rows, degrades to whatever continue cells the
  remaining rows can carry.
- **Runs/styles**: explicit `false` bold/italic/strike/underline are
  emitted as absence (the template styles set none of them, except
  `Heading*` bold — so a heading run with `bold == false` still
  reparses bold from its paragraph style). Every run with
  `fontSizePt > 0` (the model default is 11) gets an explicit `sz`,
  so heading appearance in Word comes from the run sizes producers
  set, while `headingLevel` survives via the style regardless. Color
  alpha is ignored and black is omitted; only ascii/hAnsi fonts are
  written (no east-Asia/complex-script, highlight, or language).
- **Page setup**: only `pgSz`/`pgMar` (header/footer margin fixed at
  720 twips, gutter 0) — no columns, page borders, or vertical
  alignment; negative margins clamp to 0 and a non-positive page
  dimension falls back to the A4 pair.
- **ZipWriter**: plain ZIP only (no ZIP64, encryption, or data
  descriptors); entry counts/sizes past the classic limits are
  errors, and a failed write removes the partial output file.

## Phase 3B3 — XlsxWriter (Document -> .xlsx)

Phase 3B3 adds `src/renderers/XlsxWriter.{hpp,cpp}` (`Format::Xlsx`),
which renders an `fc::Document` to a valid OOXML `.xlsx` package by
hand-built XML (no pugixml needed for writing, no new dependencies:
only the unconditional `ZipWriter` from `FC_CORE_SOURCES`). It joins
`FC_RENDERER_SOURCES_BASE` unconditionally (like `DocxWriter`) and is
registered in `RegisterConverters.cpp` unconditionally. Round-trip
tests write with `XlsxWriter` and reparse with the existing
`XlsxParser`. No GUI layout or OCR code was touched; the GUI
output-format list grows automatically (full build now also offers
Excel/.xlsx). Every check named in the phase spec is implemented as a
hard `CHECK` and passes (the inferred formats make the required
`1234.50` / `50.00%` round-trips exact; see below).

### Files changed

- `src/renderers/XlsxWriter.hpp` (new), `src/renderers/XlsxWriter.cpp` (new)
- `CMakeLists.txt` — `XlsxWriter.cpp` joins the unconditional
  `FC_RENDERER_SOURCES_BASE` (consumed by `FileConverter`,
  `core_smoke` and `pdf_smoke`)
- `src/core/RegisterConverters.cpp` + `.hpp` comment — `XlsxWriter`
  registered unconditionally
- `tests/core_smoke.cpp` — Phase 3B3 round-trip block (+36 checks,
  guarded by `FC_HAVE_XLSX_PARSER` for the reparse/ZipReader parts)
- `tests/pdf_smoke.cpp` — registry check + XlsxWriter round-trip (+5)
- `docs/phase3-report.md` (this section)

### Options used / ignored

`opts.excel.fitToPage`, `opts.excel.repeatHeaderRow` and
`opts.excel.sheetName` are used. `opts.excel.pageImageFallback` and
`opts.excel.fallbackImageDpi` are **ignored** by this writer:
page-image fallback is a Word/PDF-side concept (a rendered page image
behind editable text), and an .xlsx sheet has no equivalent layer —
documented in the header comment.

### Package parts

Written in this fixed order by a single `writeZipFile` call after all
XML is generated in memory (a failure or cancellation before that
point leaves no partial output; cancellation is also checked between
sheets):

| Part | Contents |
|---|---|
| `[Content_Types].xml` | Defaults for `rels`, `xml`, and `png/jpg/jpeg/gif/bmp/webp`; Overrides for workbook, each worksheet, styles, sharedStrings, each drawing part, core props |
| `_rels/.rels` | `officeDocument -> xl/workbook.xml`, `core-properties -> docProps/core.xml` |
| `docProps/core.xml` | `dc:creator` (author) then `dc:title` (title), each only when non-empty |
| `xl/workbook.xml` | `bookViews` (`activeTab=0`), `sheets` (`sheetId` sequential, `r:id` into workbook rels), `definedNames` Print_Titles (below) |
| `xl/_rels/workbook.xml.rels` | Worksheets in order, then styles, then sharedStrings |
| `xl/styles.xml` | Style tables (below) |
| `xl/sharedStrings.xml` | `<sst count uniqueCount>` (below) |
| `xl/worksheets/sheet{N}.xml` | One per model Section |
| `xl/worksheets/_rels/sheet{N}.xml.rels` | Only when the sheet has a drawing (one `drawing` rel) |
| `xl/drawings/drawing{N}.xml` (+ `_rels`) | Only for sheets with drawable images; `N` = sheet index + 1 |
| `xl/media/image{N}.<ext>` | One copy per drawable `ImageBlock` (workbook-wide numbering, no dedup) |

Roots use the spreadsheetml main namespace (`worksheet`, `styleSheet`,
`sst`, `workbook`) and `xdr`/`a`/`r` for drawings.
Worksheet child order follows the schema sequence (`sheetPr`,
`dimension`, `sheetViews`, `sheetFormatPr`, `cols`, `sheetData`,
`mergeCells`, `pageMargins`, `pageSetup`, `drawing`).

### Sheet-per-section mapping

- **One sheet per `Section`** (no sections -> one implicit default
  A4 section). Section headers/footers are ignored (body blocks only).
- **Sheet name**: the configured `opts.excel.sheetName` applies only
  when the workbook has exactly one (effective) section; otherwise
  `Sheet{idx+1}`. Sanitizing replaces `[ ] : * ? / \` with `_`, trims
  spaces/apostrophes at both ends, truncates to 31 **code points**
  (UTF-8 aware), re-trims, maps empty to `Sheet{idx+1}`, then dedupes
  case-insensitively by appending `_2`, `_3`, ... (re-truncating the
  base so the suffix fits in 31). The name is XML-escaped in the
  workbook `name` attribute.
- **Paragraph block** -> one row whose **A cell** is the paragraph:
  always a (rich-capable) shared string, `xf` font from its first run,
  alignment from the paragraph, no fill/border. Heading level and
  list kind have no cell representation and are dropped. (Paragraphs
  inside a section that came from `XlsxParser` do not occur — xlsx
  docs reparse as tables — so docx/txt documents become single-column
  sheets, which the parser reads back as a one-column `Table`.)
- **Table block** -> consecutive rows starting at the current row
  cursor, cells placed left-to-right starting at column A. A blank
  separator row is left **between** row-occupying blocks (paragraph /
  table); image blocks occupy no rows (below). `colspan>1` /
  `rowspan>1` cells record a `mergeCell` ref covering the full span;
  colspan-covered positions emit nothing. Rowspan coverage from above
  is tracked (`active[col]` = rows remaining incl. current, mirroring
  `DocxWriter`'s vMerge logic): at each row the placement cursor skips
  covered columns (no cell emitted there) before placing the model
  cells, which is exactly the parser's omission-style row shape.
- **ImageBlock** (in section flow) -> collected for the sheet drawing,
  anchored sequentially **below all content**: 1-based anchor row =
  `maxRow + 2 + imageIndex` (so `xdr:row` = `maxRow + 1 + imageIndex`
  zero-based), column 0, `oneCellAnchor`, extent EMU =
  `round(pt * 914400 / 72)`. Bytes come from `block.bytes`, else a
  readable `sourcePath` file, else the image is skipped entirely.
  Extent pt is used as-is when both dimensions > 0, else PNG IHDR /
  JPEG SOF sniffing at 96 dpi for the missing dimensions, else
  144x108pt. Alt text goes to `xdr:cNvPr descr`.
- After all blocks: `dimension ref="A1:<maxColLetter><maxRow>"` (`A1`
  when empty); merge extents count toward both maxima.
  `sheetFormatPr` is `defaultColWidth="10" baseColWidth="8"
  defaultRowHeight="15" customHeight="0"`. `sheetViews` selects only
  the first sheet's tab.
- **Column widths**: from the first table in the section whose
  `columnWidthsPt` is non-empty, inverted from the parser's
  `pt = (chars*7 + 5) * 0.75` as `chars = ((pt/0.75) - 5) / 7`,
  clamped to 0..255, written with 2 decimals and `customWidth="1"`
  (`min=max=colIdx+1`).
- **Page setup**: `paperSize` matched by (w,h) within 2pt — A4->9,
  Letter->1, A3->8 (landscape-swapped pairs match too), A4 fallback;
  `orientation` landscape iff w > h. With `opts.excel.fitToPage`:
  `sheetPr/pageSetUpPr fitToPage="1"` plus
  `pageSetup fitToWidth="1" fitToHeight="0"`. `pageMargins` are
  pt/72 inches, header/footer 0.3.
- **Print titles**: when `opts.excel.repeatHeaderRow` is on, the
  section's first table has `hasHeaderRow`, and that table starts at
  row 1 of the sheet, a defined name
  `'_xlnm.Print_Titles' localSheetId=idx` -> `'{sheetName}'!$1:$1` is
  emitted (internal apostrophes doubled).

### Cell value inference (table cells)

Applied to the cell's trimmed plain text when the cell is a single
paragraph whose runs are all one style (runs concatenated, first-run
style used for the `xf`); rich multi-style runs skip typing and always
become rich shared strings. Paragraph-as-row cells never use inference
(always shared strings, above). Order:

| # | Text shape | Cell emission |
|---|---|---|
| 1 | empty (trimmed) | styled empty cell `<c r s/>` (see below) |
| 2 | `TRUE` / `FALSE` (exact, single run) | `t="b"`, `<v>1/0</v>` |
| 3 | one of `#DIV/0! #N/A #NAME? #NULL! #NUM! #REF! #VALUE! #GETTING_DATA` | `t="e"`, `<v>` = text |
| 4a | parenthesized integer `(1,235)` | negative value, fmt 37 (`#,##0 ;(#,##0)`); integer grouped/plain inside parens only |
| 4b | trailing `%` | value/100 (via `stod`, 15 significant digits, trailing zeros stripped), fmt 9 (`0%`) when no decimal point, else 10 (`0.00%`) |
| 4c | leading `$` (after optional `-`) | `$` stripped, fmt 44 (`$#,##0.00`) |
| 4d | exponent present (`1.20E+03`) | General fmt (0), value as written (commas stripped) |
| 4e | grouped `#,##0` family | d=0 -> 3, d=2 -> 4, else custom `#,##0.` + `0`*d |
| 4f | plain / `.5` family | d=0 -> 1 (`0`), d=2 -> 2 (`0.00`), else custom `0.` + `0`*d (d = digits after `.`) |
| 5 | anything else | shared string (`t="s"`) |

Numeric grammar is strict (hand-checked, no regex): optional leading
`-`, optional leading `$`, optional trailing `%`, then grouped
`^\d{1,3}(,\d{3})+(\.\d+)?$`, plain `^\d+(\.\d+)?$`, or `^\.\d+$`,
with an optional `e/E[+-]?\d+` exponent. The `<v>` payload is the
cleaned decimal string as written (commas/`$` removed, percent
divided), so `1234.50` (fmt 2) and `50.00%` (0.5, fmt 10) reparse
byte-exact through `ExcelNumberFormat`.

### Styles / shared strings strategy

Built by a pre-scan of every cell in document order (paragraph-as-row
cells included), before any sheet is emitted; sheet emission then
re-looks-up the same tables (registrations are idempotent):

- **Fonts**: distinct normalized run styles (family, size with <= 0
  -> 11, bold/italic/underline/strikethrough, RGB color) from each
  table cell's first-paragraph first-run style and each
  paragraph-as-row first-run style. Font 0 is forced to the default
  `{Calibri, 11, black, no flags}` even when unused; an empty family
  normalizes to Calibri. Font XML: `<font>[<b/>][<i/>][<u/>][<strike/>]
  <sz val="pt"/><color rgb="FFRRGGBB"/><name val="family"/></font>`.
- **Fills**: `[0]` pattern `none`, `[1]` pattern `gray125` (both
  mandatory), then distinct solid cell fills in first-seen order:
  `patternFill solid` + `fgColor rgb="FFRRGGBB"` + `bgColor indexed="64"`.
- **Borders**: `[0]` empty, `[1]` thin on all four sides; a table cell
  uses `[1]` iff `cell.border` is true. `borderWidthPt`/`borderColor`
  are not represented.
- **numFmts**: builtins (1,2,3,4,9,10,37,44) need no entries; custom
  decimal codes from inference (4e/4f) are registered from id 164 in
  first-encounter order, deduplicated by formatCode workbook-wide.
- **cellXfs**: xf 0 is the default tuple; entries dedupe by
  (fontId, fillId, borderId, numFmtId, horizontalAlign) with fillId 0
  when no fill. `applyNumberFormat/applyFont/applyFill/applyBorder/
  applyAlignment="1"` are emitted exactly when the corresponding id
  is non-zero / an alignment child is emitted. Alignment child
  `<alignment horizontal="center|right|justify" vertical="center"/>`
  is emitted only for non-Left alignment (table cells use
  `cell.alignment`, paragraph rows use `paragraph.alignment`). Every
  emitted `<c>` carries its `s` index (even `s="0"`): the parser
  treats a missing `s` as the border-default, so omitting it would
  resurrect borders on borderless cells. Empty cells are emitted as
  styled `<c r s/>` so fills/borders survive.
- **Shared strings**: dedupe key is the serialized `<si>` itself
  (run texts + styles); `count` = total string cells, `uniqueCount` =
  distinct `<si>` entries. Single-style cells emit
  `<si><t>text</t></si>` (original untrimmed text, paragraphs joined
  with `'\n'`); rich cells emit one `<r>` per run with an `<rPr>`
  built from that run's style (`rFonts latin`, explicit
  `<b/>`/`<b val="0"/>` etc. so later runs can override the cell
  font's flags on reparse, `sz`, `color rgb`, `<u/>`/`<u val="none"/>`).
  `xml:space="preserve"` is added when a text starts/ends with
  whitespace.

### Tests (Phase 3B3 additions)

`tests/core_smoke.cpp` (guarded by `FC_HAVE_XLSX_PARSER`) builds a
one-section A4 document (36pt margins, `opts.excel.repeatHeaderRow =
true`) whose table (`hasHeaderRow`) is: bold `D9E2F3`-filled
`Name|Value|Flag`; `Alpha|1234.50|TRUE`; `Beta|50.00%|plain`;
`WideCell` (colspan 2) + `42`. It then checks: render ok, file exists
and is > 500 bytes, `format() == Xlsx`; via `ZipReader` that
`xl/workbook.xml` contains `Print_Titles` and `xl/sharedStrings.xml`
exists; reparsed via `XlsxParser`: exactly 1 section, title/author
round-trip, table 4 rows x 3 grid columns, `Name` cell fill ==
(217,226,243) with a bold run, cell (1,1) `1234.50`, cell (1,2)
`TRUE`, cell (2,1) `50.00%`, `WideCell` colspan == 2 and `42` beside
it. A paragraph-only document (2 paragraphs, `sheetName =
"Bad:Name[]"`): write ok, workbook.xml contains `Bad_Name__`
(sanitized; no `:` remains), reparse ok with >= 1 section and table
cell A1 == `ParaOne`. An empty document: write ok, reparse ok.
Registry: `canConvert(Text, Xlsx)` is true.

`tests/pdf_smoke.cpp` gained `canConvert(Pdf, Xlsx) == true` in the
registry block and a round-trip block: a tiny document (H1
`SheetText`) rendered with `XlsxWriter` and reparsed with
`XlsxParser` has `SheetText` in its plain text.

Extra manual check (not a smoke test): a two-section document
(rowspan table with custom-decimal `1.234`, grouped `1,234.5`,
parenthesized `(1,235)`, `#N/A`, `$42.5`, exponent `1.20E+03`,
`FALSE`, a rich two-run cell, an empty cell, a PNG `ImageBlock` with
no pt size but 96x48 IHDR dims; second sheet with a paragraph then a
header table) was rendered and reparsed, and the package inspected
with Python `zipfile` (all parts well-formed XML, `testzip` clean,
every rel target and content-type override resolves). Results:
`SpanA` rowspan 2 with row 1 correctly shifted, `1.234` / `1,234.5` /
`(1,235)` / `#N/A` / `FALSE` exact, `$42.5` -> `$42.50` and
`1.20E+03` -> `1200` (documented fmt limits below), image reparse
72x36pt from the sniffed extent, column widths 150pt ->
150.015pt back, no Print_Titles (first table not a header row; second
sheet's table starts at row 3), sheet names `Sheet1`/`Sheet2`
(configured name ignored for multi-sheet). This check caught one bug
(font 0 was emitted with an empty family instead of Calibri because
the forced default key did not set the family); fixed and re-verified
before the totals below.

### Verification (Phase 3B3)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(status line shows every `FC_HAVE_*=ON`):

- `core_smoke`: **445 checks, 0 failures PASS** (was 409; +36)
- `pdf_smoke`: **78/78 PASS** (was 73; +5)
- GUI smoke: `FileConverter.exe` started, alive + responding after
  3 s (title "File Converter"), closed cleanly via `CloseMainWindow`
  (exit code 0)
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32, GDI32,
  WS2_32, bcrypt, CRYPT32, Secur32, IPHLPAPI, KERNEL32, WINSPOOL,
  SHELL32, OLEAUT32, COMDLG32, ADVAPI32, MSIMG32, gdiplus, WSOCK32)
  — static linking intact, no vcpkg DLLs
- Sizes: `FileConverter.exe` 46.13 MB (48 372 736 bytes),
  `core_smoke.exe` 3.19 MB (3 343 360 bytes),
  `pdf_smoke.exe` 40.62 MB (42 588 160 bytes)

### Limitations (Phase 3B3)

- **Dates are text**: the model carries no date type or number
  format (the parser already flattened xlsx dates to display text),
  so date-looking text round-trips as a shared string, never as a
  date-formatted serial.
- **Formulas are values-only**: the model stores no formulas, so
  cells are written as literal values/strings; a source formula's
  cached display text is all that can come back.
- **Inference buckets are coarse**: currency always uses fmt 44
  (`$42.5` -> `$42.50`, grouping added); percent only distinguishes
  `0%` (no decimal point) from `0.00%` (`50.0%` -> `50.00%`),
  grouped percents lose their grouping, and parenthesized negatives
  support integers only. Exponent forms use General (`1.20E+03` ->
  `1200`). Booleans require exact uppercase `TRUE`/`FALSE` in a
  single run (lowercase `true` stays a string), the error list is the
  eight literals in the table above, and numeric-looking identifiers
  (leading zeros, phone numbers) will be typed as numbers.
- **Rich styles beyond the first run live only in shared strings**,
  not in `cellXfs` (the cell font is always the first run's style);
  the parser applies rich `<rPr>` overrides over that base font, so
  an empty run family cannot be distinguished from the base family.
  Paragraph-as-row cells are always shared strings (no numeric/bool
  inference), and heading/list semantics are dropped there.
- **Row heights are automatic** (sheet default 15pt, `customHeight=0`
  on the format record only); wrapped/multi-line cell text does not
  size rows.
- **Print titles cover row 1 only**, and only when the sheet's first
  table is a header table starting at row 1 with
  `repeatHeaderRow` on.
- **Drawing anchors are sequential** below all content
  (`maxRow+2+imageIndex`): original in-flow image positions, floating
  anchors, wrapping, rotation and cropping are not represented, and
  an image with neither bytes nor a readable `sourcePath` is skipped
  (no alt-text cell fallback in a sheet grid).
- **Column widths are an inverse approximation**: only the first
  table per section with `columnWidthsPt` supplies widths, the
  2-decimal char width rounds (150pt -> 150.015pt on reparse), and
  tables without widths emit no `<cols>`.
- **Styles are a small subset**: solid fills only (patterns/textures
  have no model source), borders are only empty/thin-all-sides
  (`Table.borderWidthPt/borderColor` ignored), fonts carry
  latin family/size/flags/color only, and alignment is horizontal
  only (vertical always center, no wrap/indent/rotation).
- **Sections headers/footers are ignored** (body blocks only, like
  the other text-family writers); a docx/txt document becomes
  single-column sheets, and the parser reads every sheet back as one
  `Table` (plus trailing `ImageBlock`s), so paragraph/table block
  structure does not survive an xlsx round-trip beyond cell text.

## Phase 3B4 — ImageWriter (Document -> PNG/JPEG pages)

Phase 3B4 adds `src/renderers/ImageWriter.{hpp,cpp}`: one
`ImageWriter` class parameterized by `Format` (constructed for
`Format::Png` and `Format::Jpeg` only in this phase), registered
for both formats. There is deliberately **no direct Document ->
raster layout engine**: raster output goes through `PdfRenderer`,
so a PNG/JPEG page is exactly the corresponding PDF page
rasterized. No GUI code was touched; the GUI output-format list
grows automatically (it is driven by the registered renderers, so
the full build's dropdown now also offers PNG image (.png) and
JPEG image (.jpg)). No new dependencies: MuPDF and Leptonica are
already linked into the targets that compile it.

### Files changed

- `src/renderers/ImageWriter.hpp` (new), `src/renderers/ImageWriter.cpp` (new)
- `CMakeLists.txt` — new `FC_RENDERER_SOURCES_MUPDF` variable
  (`src/renderers/ImageWriter.cpp`); added to `FileConverter` in the
  `FC_WITH_MUPDF` success branch and to `pdf_smoke` in its own
  block, each only `if(TARGET unofficial::libmupdf::libmupdf)`,
  each with `FC_HAVE_IMAGE_RENDERER=1`, plus a
  `FC_HAVE_IMAGE_RENDERER` status line. The `FileConverter` side
  additionally requires the `leptonica` target (JPEG path; linked
  there via the Tesseract block, and always present in the
  `pdf_smoke` outer guard). `core_smoke` gets neither the source
  nor the define (verified in its generated project: no
  `ImageWriter.cpp` compile item, no `FC_HAVE_IMAGE_RENDERER`, no
  `libmupdf.lib`), so it never links MuPDF for this writer — and
  its `.exe` size is byte-count identical to Phase 3B3
  (3 343 360 bytes).
- `src/core/RegisterConverters.cpp` + `.hpp` comment — under
  `#ifdef FC_HAVE_IMAGE_RENDERER`, registers
  `ImageWriter(Format::Png)` and `ImageWriter(Format::Jpeg)`
- `tests/pdf_smoke.cpp` — Phase 3B4 block (+28 checks, guarded by
  `FC_HAVE_IMAGE_RENDERER`; the back-parse sub-check additionally
  needs `FC_HAVE_IMAGE_PARSER`)
- `docs/phase3-report.md` (this section)

### Pipeline

```
fc::Document
   |
   |  ctx.isCancelled()? -> {false,"Cancelled"} (before any file)
   |  unsupported fmt (not Png/Jpeg)? -> error
   |  create parent directories of outputPath
   v
PdfRenderer::render(doc, <temp>/fc_imgw_<n>_<clock>_<rand>.pdf)
   |  failure -> temp removed, PdfRenderer error returned as-is
   v
MuPDF (fresh fz_context, fz_register_document_handlers)
   fz_open_document(tempPdf); pageCount = fz_count_pages
   (pageCount <= 0 -> "MuPDF rasterize error: temporary PDF has no pages")
   for each page i:
      cancel check (between pages)
      pix = fz_new_pixmap_from_page(fz_scale(dpi/72, dpi/72),
                                    fz_device_rgb(ctx), alpha=0)
      Png : fz_new_buffer_from_pixmap_as_png -> fz_buffer_storage bytes
      Jpeg: pixmap samples -> Leptonica Pix -> pixWriteMemJpeg bytes
      write bytes (page 0 -> outputPath; page i -> <stem>_p<i+1><ext>)
      ctx.report(job{progress = (i+1)/pageCount})  // report() null-guards
      drop pixmap + page
   fz_catch -> "MuPDF rasterize error: <fz_caught_message>"
   drop buffer/pixmap/page/document/context; remove temp PDF
   success -> {true}
   cancel/MuPDF error/write-or-encode failure
           -> every file written this run is removed -> {false, ...}
```

- The temporary PDF path is
  `std::filesystem::temp_directory_path() / "fc_imgw_..."` with an
  atomic counter + steady/system clock ticks + a `random_device`
  suffix (retry loop if it already exists). It is removed on every
  path (PdfRenderer failure, success, cancellation, MuPDF error)
  and only after the MuPDF document/context are dropped (Windows
  file locking).
- The whole MuPDF section runs in one `fz_try`/`fz_catch` (the
  `PdfParser.cpp` pattern: all MuPDF pointers `fz_var`-registered
  before the try, C4611 disabled for the TU; the short-lived
  `ofstream`/Leptonica `Pix` objects exist only between MuPDF
  calls). Per iteration the pixmap and page are dropped before
  the next MuPDF call, so a throw mid-loop still cleans up via
  the catch-path drops.
- Progress is reported between pages through a local
  `ConversionJob` (`outputPath`/`outputFormat` set, status
  Running, `progress = (i+1)/pages`).
  `ConversionContext::report` already guards a null sink
  (`Job.hpp`), so no extra guard is needed.
- Every output path is recorded in the written-files list
  *before* it is written, so on cancellation, MuPDF error, or a
  write/encode failure, page files from this run (including a
  partially written current page) are removed; an empty encoded
  page is treated as an encode failure rather than an empty file.

### Multi-page naming

| Page | File |
|---|---|
| 0 | `outputPath` exactly as given |
| i > 0 | same directory, stem + `_p<i+1>` + `extensionForFormat(fmt)` (extension replaced) |

So `fc_imgw_main.png` yields `fc_imgw_main.png`,
`fc_imgw_main_p2.png`, `fc_imgw_main_p3.png`, ... and
`fc_imgw_main.jpg` yields `fc_imgw_main.jpg`,
`fc_imgw_main_p2.jpg`, .... A one-page document (including an
empty `Document{}`, which `PdfRenderer` renders as one blank
page) produces only the exact `outputPath`.

### Options used

- `opts.image.dpi`: rasterization resolution. `<= 0` -> 150;
  otherwise clamped to 36..1200. Scale is `dpi/72`, so 72 dpi is
  1px per point (A4 -> 596x842 px).
- `opts.image.quality` (JPEG only): `<= 0` -> 90; otherwise
  clamped to 1..100, passed to `pixWriteMemJpeg`.
- `opts.image.format` is ignored (the writer instance's
  constructor format is authoritative, like `ImageParser`).
- All `PdfOptions` flow through to the intermediate `PdfRenderer`
  render unchanged (page size/margins resolution is therefore
  identical to a direct PDF conversion).

### Encoders

- **PNG**: `fz_new_buffer_from_pixmap_as_png(ctx, pix,
  fz_default_color_params)` (same call/site as the page-render
  PNG path in `PdfParser.cpp`), bytes copied out with
  `fz_buffer_storage`, buffer dropped per page.
- **JPEG**: the pixmap is packed into a Leptonica `Pix` and
  encoded with `pixWriteMemJpeg(&data, &len, pix, quality, 0)`
  (output freed with `LEPT_FREE`, this build's
  `leptonica_free`/`free` macro — the same allocator
  `pixWriteMemJpeg` uses in the existing tests/renderer).
  Gray vs RGB is decided by `fz_pixmap_colorants` (1 = gray,
  >= 3 = RGB); bytes-per-pixel is `fz_pixmap_components` (which
  also counts alpha/spot planes). Since this renderer always
  rasterizes with `fz_device_rgb` and alpha 0, the normal case
  is 3 colorants / 3 components:
  - colorants == 1: depth-8 `Pix`; per row, `pixGetData` +
    `y*pixGetWpl` destination, `memcpy` of `w` bytes from
    `fz_pixmap_samples + y*fz_pixmap_stride` (per-pixel first
    byte when extra planes are present).
  - colorants >= 3: depth-32 `Pix`; per pixel, direct
    `l_uint32` stores of `(r<<24)|(g<<16)|(b<<8)|255` from the
    first three samples, stride-aware, extra planes ignored.
  - anything else (or non-positive dims/stride/samples) is a
    rasterize error.

  Leptonica's `Info in pixWriteMemJpeg: no fmemopen API ...`
  stderr line is pre-existing accepted noise (also produced by
  the Phase 2B/2C tests).

### Tests (Phase 3B4 additions)

`tests/pdf_smoke.cpp` (guarded by `FC_HAVE_IMAGE_RENDERER`) builds
a dedicated two-page A4 document — H1 `Raster Page One` plus a
~60-repeat long paragraph — and checks, at `dpi=72, quality=85`:

- PNG: render ok; `fc_imgw_main.png` exists, 134 046 bytes
  (> 5 000); `fc_imgw_main_p2.png` exists, 83 650 bytes
  (> 1 000); Leptonica `pixRead` gives both pages 596x842
  (w > 500, h > 700; page 2 dims > 0). Both writer `format()`s
  are checked.
- JPEG: render ok; `fc_imgw_main.jpg` exists (202 828 bytes),
  first two bytes `FF D8`; `pixRead` ok at 596x842.
- Registry: `canConvert(Pdf, Png)` and `canConvert(Text, Jpeg)`
  are true; the PNG written above re-parses through the
  registry's `Format::Png` parser (`ImageParser`) with exactly
  1 `ImageBlock` (loop closed).
- Empty `Document{}`: PNG render ok, page file exists, and no
  `_p2` file (exactly one page).
- All temporary outputs (including any `_p3` siblings) are
  removed before and after; `fc_imgw*` leftovers in the system
  temp directory after the run: none (the intermediate PDFs are
  deleted by the writer itself).

### Verification (Phase 3B4)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(status line shows every `FC_HAVE_*=ON`, including
`FC_HAVE_IMAGE_RENDERER=ON`):

- `core_smoke`: **445 checks, 0 failures PASS** (unchanged)
- `pdf_smoke`: **106/106 PASS** (was 78; +28)
- GUI smoke: `FileConverter.exe` started, alive + responding
  after 3 s (title "File Converter"), closed cleanly via
  `CloseMainWindow` (exit code 0). No GUI code changed — PNG/JPEG
  appear in the output dropdown through the existing dynamic
  renderer-format list.
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32,
  GDI32, WS2_32, bcrypt, CRYPT32, Secur32, IPHLPAPI, KERNEL32,
  WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32, MSIMG32,
  gdiplus, WSOCK32) — static linking intact, no vcpkg DLLs
- Sizes: `FileConverter.exe` 46.15 MB (48 396 800 bytes),
  `pdf_smoke.exe` 40.66 MB (42 635 776 bytes),
  `core_smoke.exe` 3.19 MB (3 343 360 bytes, identical to 3B3)

### Limitations (Phase 3B4)

- **Rasterization only via the PDF intermediate**: `ImageWriter`
  has no layout engine of its own. Fidelity is therefore exactly
  "PDF output rasterized" (same pagination, fonts, image
  placement), but the cost is a full `PdfRenderer` pass (font
  shaping/embedding) plus a temporary PDF file on disk per
  conversion, even for a one-page document. There is no
  direct-to-pixmap path and no way to rasterize at PDF-render
  time in one pass.
- **PNG/JPEG only**: `Bmp`, `Tiff`, `Webp` and `Gif` writers are
  not registered in v1 (an `ImageWriter` constructed with any of
  them rejects in `render()`), although Leptonica could encode
  BMP/TIFF/GIF and MuPDF offers additional pixmap encoders —
  future work if needed. The `ImageParser` side already accepts
  all six formats, so PNG/JPEG round-trip but e.g. Text -> BMP
  is not convertible yet.
- **Multi-page output is multiple files**: page 0 uses the exact
  output path and later pages get `_p<N>` siblings; there is no
  multi-page single-file image container and nothing warns the
  caller how many sibling files were produced (the
  `ConvertResult` carries no page list). Stale `_p<N>` files
  from an earlier, longer render to the same path are not
  cleaned up (only files written by *this* run are removed on
  failure/cancellation).
- **Resolution/memory**: dpi is clamped to 36..1200, but even so
  a 1200 dpi A4 page is ~9933x14043 px (~400 MB of samples, plus
  the Leptonica copy for JPEG) per page held in memory; very
  large page counts at high dpi can be slow and memory-heavy.
- **Color**: pages are rasterized in device RGB with no alpha
  (transparent page backgrounds become white, as in the PDF
  render) and JPEG always packs alpha 255; CMYK/spot separations
  in the intermediate PDF are converted to RGB by MuPDF, never
  preserved. PNG output carries MuPDF's default color params.
- **Temp-file intermediate**: the unique temp PDF lives in the
  system temp directory; on a full/read-only temp volume the
  `PdfRenderer` step fails and its error is returned unchanged.
  Concurrent conversions are safe (unique names + per-call MuPDF
  context), but Leptonica JPEG encoding is not made thread-safe
  beyond what the existing callers already assume.

## Phase 3E1a — OCR engine interface + Tesseract engine + OcrService

Phase 3E1a adds the OCR layer only: an `IOcrEngine` interface, a
Tesseract implementation (image bytes -> positioned OCR lines), an
`OcrService` factory/grouping layer (image bytes -> OCR
`Paragraph`s), options/context plumbing, and the embedded English
language data. **No parser integration yet** (scanned-PDF pages and
image parsers consuming OCR is Phase 3E1b), **no Windows OCR yet**
(later spike; the factory returns `nullptr` for it), and **no GUI
changes**. Tests live in `tests/pdf_smoke.cpp` (guarded by
`FC_HAVE_OCR_TESSERACT`).

### Language data download

- Source used: `https://raw.githubusercontent.com/tesseract-ocr/tessdata_best/main/eng.traineddata`
  (official `tesseract-ocr` org, `tessdata_best` repository, `main`
  branch — the best-LSTM English model), downloaded with
  `curl.exe -L --fail` to `assets/tessdata/eng.traineddata`.
- **Deviation — download URLs**: the URLs named in the phase task
  (`github.com/tessdata/eng/raw/main/eng.traineddata` and
  `raw.githubusercontent.com/tessdata/eng/main/eng.traineddata`)
  both return 404: there is no `tessdata/eng` GitHub repository
  (verified via the GitHub API; the real repos live under the
  `tesseract-ocr` org). The file above is the same upstream
  best-LSTM `eng.traineddata` from the official repository, so no
  data was fabricated and the embedding/extraction code paths are
  fully exercised by the tests below.
- Size: **15 400 601 bytes**; SHA-256
  `8280AED0782FE27257A68EA10FE7EF324CA0F8D85BD2FD145D1C2B560BCB66BA`
  (first bytes `18 00 00 00 FF FF FF FF ...`, non-empty).

### Files changed

- `src/ocr/IOcrEngine.hpp` (new), `src/ocr/TesseractEngine.hpp`
  (new), `src/ocr/TesseractEngine.cpp` (new),
  `src/ocr/OcrService.hpp` (new), `src/ocr/OcrService.cpp` (new)
- `assets/tessdata/eng.traineddata` (new, download above),
  `assets/tessdata.rc` (new: `1001 RCDATA "tessdata/eng.traineddata"`,
  path relative to the `.rc` file in `assets/`)
- `src/core/Options.hpp` — `OcrOptions` gains `enabled = true` and
  `ocrImages = true` (all existing fields unchanged)
- `src/core/Job.hpp` — `ConversionContext` gains
  `const ConversionOptions* options = nullptr` and
  `Format outputFormat = Format::Unknown` (defaults keep every
  existing hand-built context compiling unchanged)
- `src/core/ConvertService.cpp` — after format derivation (step b)
  an `enriched` copy of the context is built with
  `options = &job.options` and the derived `outputFormat`, and is
  passed to the parser and renderer (and used for the remaining
  report/cancel checks; the progress/cancel pointers are copied,
  so behaviour is otherwise identical)
- `CMakeLists.txt` — `project(... LANGUAGES CXX RC)`;
  `src/ocr/OcrService.cpp` joins the unconditional
  `FC_CORE_SOURCES`; new `FC_OCR_SOURCES_TESSERACT`
  (`src/ocr/TesseractEngine.cpp`) plus `FC_HAVE_OCR_TESSERACT=1`
  go only to `FileConverter` (in the `FC_WITH_TESSERACT` success
  branch, `if(TARGET Tesseract::libtesseract)`) and `pdf_smoke`
  (its own block, which now also links `Tesseract::libtesseract`
  — previously it linked only plain `leptonica`).
  `assets/tessdata.rc` joins the same two targets, guarded on
  `assets/tessdata/eng.traineddata` existing at configure time
  (missing data then falls back to the engine's filesystem search
  instead of failing the resource compile). `core_smoke` gets
  `OcrService.cpp` without the define, i.e. the null-factory stub,
  and neither the engine source nor the resource. A
  `FC_HAVE_OCR_TESSERACT` status line was added (ON in the preset
  build)
- `tests/pdf_smoke.cpp` — Phase 3E1a block (+26 checks, guarded by
  `FC_HAVE_OCR_TESSERACT` + `FC_HAVE_IMAGE_RENDERER`)
- `docs/phase3-report.md` (this section)

### Engine API (`src/ocr/IOcrEngine.hpp`, namespace `fc`)

- `OcrWordBox { std::string text; double xPx, yPx, wPx, hPx; double confidence; }`
  — confidence is 0..1.
- `OcrLine { std::vector<OcrWordBox> words; double xPx, yPx, wPx, hPx; double confidence; std::string text() const; }`
  — `text()` joins the (non-empty) word texts with single spaces,
  so every engine line must populate `words` (the Tesseract
  fallback paths synthesize word boxes from line text).
- `OcrResult { std::vector<OcrLine> lines; double imageWidthPx, imageHeightPx; }`
- `IOcrEngine`: `name()` plus
  `recognize(imageBytes, opts, ctx, out) -> ConvertResult`.

### TesseractEngine

- `name() == "Tesseract"`. `recognize`: cancellation first
  (`{false, "Cancelled"}`), empty/undecodable bytes ->
  `"OCR: could not decode image"` (Leptonica `pixReadMem`).
- **Language-data resolution** (cached per language behind a
  mutex), in order: (a) the embedded `RT_RCDATA` resource id 1001
  (eng only: `FindResourceA`/`LoadResource`/`LockResource`/
  `SizeofResource` on the EXE module; `RT_RCDATA` is passed as
  `MAKEINTRESOURCEA(10)` because the `FindResourceA` type is
  `LPCSTR`), extracted to
  `<temp>/fileconverter_ocr/tessdata/eng.traineddata` — directories
  created, file written only when missing or its size differs from
  the resource size; (b) filesystem fallback search:
  `<exeDir>/assets/tessdata`, `<exeDir>/tessdata`,
  `<cwd>/assets/tessdata`, `<exeDir>/../../assets/tessdata` (dev
  build layout). If nothing resolves:
  `"OCR language data not found (eng.traineddata)"` (language
  substituted). Verified end-to-end: after the test run the
  extracted temp file is 15 400 601 bytes with the same SHA-256 as
  `assets/tessdata/eng.traineddata`.
- **Init datapath**: the resolved datapath is the tessdata dir's
  parent. Init is tried with the tessdata-directory form
  (`<parent>/tessdata`) first and the parent form second — both
  conventions occur across Tesseract versions, and for the linked
  5.5.5 the parent form fails (`Error opening data file
  .../fileconverter_ocr/eng.traineddata`) while the tessdata form
  loads, which the first test run demonstrated. Total Init failure
  -> `"OCR init failed for language '<lang>' (data missing?)"`.
- **PSM mapping** (v1): `opts.preserveLayout` -> `PSM_AUTO`,
  otherwise `PSM_SINGLE_BLOCK`. `api.SetSourceResolution(opts.dpi)`
  is called after `SetImage` (the header requires that order;
  calling it before produces a Tesseract warning). No OSD.
- **Result walk**: `api.GetIterator()`; if null, fall back to
  `api.GetUTF8Text()` split into lines with evenly-spread
  synthesized word boxes and `MeanTextConf`. Otherwise walk
  `RIL_TEXTLINE` (note: the level enum is `RIL_TEXTLINE`/`RIL_WORD`
  in the 5.5 headers, and `Begin()` takes no level): per line take
  `BoundingBox(RIL_TEXTLINE)` and `Confidence(RIL_TEXTLINE)/100`,
  then `RestartRow()` and iterate `RIL_WORD`s until
  `IsAtFinalElement(RIL_TEXTLINE, RIL_WORD)` (with a
  beginning-of-next-line cross-check), collecting each word's
  text/bbox/`Confidence(RIL_WORD)/100`. Lines whose trimmed text
  is empty are skipped; a line with no words falls back to
  splitting its `GetUTF8Text(RIL_TEXTLINE)`. All `char*` results
  are `delete[]`ed, the iterator is destroyed before `api.End()`,
  and all `Pix` objects are RAII-freed.
- **Preprocessing + retry** (`opts.preprocess`): grayscale via
  `pixConvertTo8(pix, 0)` when depth != 8, then Leptonica adaptive
  Otsu `pixOtsuAdaptiveThreshold(gray, sx, sy, 0, 0, 0.1f, &bin,
  nullptr)` with a 2000x2000 tile (image-width tile as second
  attempt). **Deviation**: the task's suggested tile `0` is
  rejected by Leptonica 1.87 (`sx and sy must be >= 16`, printed
  on stderr), so 2000 — Leptonica's documented example tile — is
  used. If Otsu fails, the grayscale image is used; if that is
  unavailable, the original. If OCR on a preprocessed image
  yields no lines, it is retried once on the original image
  (binarization can hurt on clean rendered text; Tesseract
  thresholds internally anyway).

### OcrService

- `makeOcrEngine(choice)`: `Auto`/`Tesseract` ->
  `TesseractEngine` only under `FC_HAVE_OCR_TESSERACT`, else
  `nullptr`; `Windows` -> `nullptr` in 3E1a (later spike,
  documented in the header).
- `ocrImageToDocument`: null engine ->
  `"OCR engine not available for the selected engine."`; engine
  errors propagate unchanged; an empty OCR result is ok with
  empty `outParagraphs`. Grouping (v1): lines sorted by
  (yPx, xPx); consecutive lines stay in one paragraph while
  `next.y - prevBottom <= 0.8 * prevLineHeight`, unless the
  line-height ratio exceeds 1.6 (heading-ish size change breaks).
  Each paragraph is a single `TextRun` with the line texts joined
  `'\n'` (per-word runs are unnecessary in v1), `fontFamily = ""`,
  `fontSizePt = clamp(medianLineHeightPx * 72/dpi, 7, 28)` with
  `dpi = opts.dpi` (`<= 0` -> 300), `source = OCR`,
  `ocrConfidence` = mean line confidence clamped to 0..1,
  `ocrBounds` = union bbox converted px -> pt (`* 72/dpi`).
  Heading detection is skipped in v1 (all body paragraphs,
  documented).

### Tests (Phase 3E1a additions)

`tests/pdf_smoke.cpp` builds a one-paragraph document
(`OCR Round Trip 12345`, 14pt bold Arial), renders it with
`ImageWriter(Format::Png)` at 200 dpi (23 344 PNG bytes, page
1654x2339 px), and checks:

- direct `TesseractEngine.recognize` (eng, dpi 200, preprocess on):
  ok, 1 line, printed recognized text is exactly
  `[OCR Round Trip 12345]` (contains `OCR` and `12345`),
  `imageWidthPx/HeightPx > 0`
- `ocrImageToDocument`: ok, >= 1 paragraph, text contains `OCR`,
  `paragraph[0].source == TextSource::OCR`, printed
  `ocrConfidence = 0.95` (asserted within 0..1),
  `ocrBounds` present with width/height > 0
- factory: `makeOcrEngine(Windows) == nullptr`,
  `makeOcrEngine(Auto)` non-null with `name() == "Tesseract"`,
  `makeOcrEngine(Tesseract)` non-null
- corrupt bytes (`"not an img"`) -> `recognize` fails

### Verification (Phase 3E1a)

Preset `msvc-static-release`, all `FC_WITH_*=ON`,
`FC_BUILD_TESTS=ON` (`FC_HAVE_OCR_TESSERACT=ON` in the status
line):

- `core_smoke`: **445 checks, 0 failures PASS** (unchanged;
  `OcrService.cpp` compiles there as the null-factory stub)
- `pdf_smoke`: **132/132 PASS** (was 106; +26)
- GUI smoke: `FileConverter.exe` started, alive + responding
  after 3 s (title "File Converter"), closed cleanly via
  `CloseMainWindow` (exit code 0). No GUI code changed
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32,
  GDI32, WS2_32, bcrypt, CRYPT32, Secur32, IPHLPAPI, KERNEL32,
  WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32, MSIMG32,
  gdiplus, WSOCK32) — static linking intact, no vcpkg DLLs.
  `dumpbin /headers` shows `.rsrc` virtual size 15 405 056 bytes
  (0xEB1000) in `FileConverter.exe` — the embedded traineddata
  (existing dialog/icon resources share the section)
- Sizes: `FileConverter.exe` 60.84 MB (63 797 248 bytes; was
  48 396 800, +15 400 448 ≈ the embedded traineddata),
  `pdf_smoke.exe` 59.33 MB (62 216 704 bytes; was 42 635 776 —
  now also statically links `Tesseract::libtesseract`, which it
  previously did not), `core_smoke.exe` 3.19 MB (3 343 360 bytes,
  byte-count identical to 3B4: no engine, no resource)

### Limitations (Phase 3E1a)

- **No parser integration yet**: nothing calls `OcrService` from
  `PdfParser`/`ImageParser` (that is 3E1b), so scanned PDFs still
  become page-image `ImageBlock`s and conversions are unchanged
  except for the context plumbing. `ConvertService` only enriches
  the context; no parser/renderer consumes `options`/
  `outputFormat` from it yet.
- **Windows OCR engine pending**: `OcrEngineChoice::Windows`
  returns `nullptr` from the factory in 3E1a (later spike); the
  GUI engine choice already maps Auto/Tesseract/Windows, and
  selecting Windows currently yields the service's
  not-available error if a caller asks for OCR.
- **English only**: only `eng.traineddata` is embedded. Other
  `opts.language` values resolve through the filesystem fallback
  (or fail at Init with the data-missing error); there is no
  language-pack management.
- **No OSD/orientation**: PSM_AUTO without OSD is used, so rotated
  pages are not auto-detected or deskewed; `preserveLayout=false`
  maps to `PSM_SINGLE_BLOCK` and nothing finer in v1.
- **Line-joined runs**: each OCR paragraph is one run with lines
  joined by `'\n'`; per-word styling/positions are exposed only
  at the `IOcrEngine` level (`OcrWordBox`), not in the document
  model. Heading/list/table structure is not inferred (all body
  paragraphs); grouping is the gap + size-ratio heuristic above,
  so multi-column pages sort strictly by (y, x) and can
  interleave columns.
- **Preprocessing is best-effort**: adaptive Otsu at a 2000px tile
  serves clean rendered/binary pages well, but speckled scans may
  still OCR worse binarized — mitigated only by the
  retry-on-original when the preprocessed pass finds no lines at
  all (not a quality comparison when both passes find lines).
- **Extraction side effect**: the embedded data is written to
  `<temp>/fileconverter_ocr/tessdata/` on first use (size-checked
  thereafter, cached per language behind a mutex). A read-only
  temp dir with no filesystem-fallback data fails resolution.
  The same extraction code path is exercised by both
  `FileConverter.exe` and `pdf_smoke.exe` (identical `.rc`
  wiring); the GUI binary's resource was verified via the
  `.rsrc` section size above, the extraction itself via
  `pdf_smoke`.

## Phase 3E1b — OCR in PdfParser + ImageParser, GUI OCR toggles

`OcrService` (3E1a) is now consumed by both parsers, gated by the
job options that `ConvertService` enriches into the
`ConversionContext` (3E1a plumbing). No CMake change was needed:
`OcrService.cpp` is in `FC_CORE_SOURCES` (every target) and the
Tesseract engine definition is already present on `FileConverter`
and `pdf_smoke`; `core_smoke` links the null-factory stub.

### Gating matrix

- **PdfParser, scanned (zero-text) pages**
  (`src/parsers/PdfParser.cpp`): OCR runs only when
  `ctx.options != nullptr && options.ocr.enabled &&
  options.ocr.autoOcrScannedPdf`. The page is rendered at
  `ocr.dpi` (`<= 0` -> 300) when gated on, else at the previous
  fixed 150 dpi. Hand-built contexts (`options == nullptr`, all
  pre-3E1a call sites) never OCR.
- **ImageParser, all image inputs** (`src/parsers/ImageParser.cpp`):
  helper `wantOcr(ctx)` = `ctx.options != nullptr &&
  ocr.enabled && ocr.ocrImages && (isTextual(ctx.outputFormat) ||
  (ctx.outputFormat == Format::Pdf &&
  options.pdf.searchableTextLayer))`, where textual = Text,
  Markdown, Docx, Xlsx, Csv. Applied on the Leptonica general path
  and per page on the libtiff TIFF path, always on that page's
  encoded PNG bytes (JPEG fallback bytes when PNG encode fails).
  `core_smoke`'s ImageParser tests pass contexts without options,
  so no OCR runs there (expectations unchanged).

### Append-after-image semantics

Both parsers keep the image first and append OCR `Paragraph`s
(`source == TextSource::OCR`) after it, per page/section:

- **PdfParser**: `RawPage::ocrParagraphs` filled after the MuPDF
  extraction cleanup (outside the `fz_try`); `assemblePage` emits
  the page-render `ImageBlock` first, then the OCR paragraphs.
- **ImageParser**: decode helpers now build a `std::vector<Block>`
  (ImageBlocks interleaved with OCR paragraphs); the single
  section then carries image, OCR, image, OCR, ... in page order.
  Writers decide what to do with the pairing: Text/Markdown emit
  the OCR text (plus the image's alt text), Docx includes both
  image and text, Xlsx/Csv take the text forms. For **PDF targets**
  the OCR paragraphs render as following text content — a
  following text page, **not** an invisible overlay on the image
  (PdfRenderer overlay is deferred; documented in the
  ImageParser.cpp header comment). *(Superseded by Phase 3E2
  below: with `searchableTextLayer` on, PdfRenderer now draws the
  bounded OCR group invisibly over its image; the following-page
  flow remains the fallback when the layer is off or bounds are
  missing.)*

### Failure / cancellation policy

- OCR failure (no engine — e.g. the `core_smoke` stub or Windows
  engine choice — undecodable bytes, empty result) is **swallowed**
  in both parsers: the image-only document is returned and the
  parse still succeeds. The page image is always appended first
  as the fallback.
- Cancellation is checked before each OCR call; a cancellation
  observed during/around OCR propagates as a `Cancelled` parse
  failure (PdfParser via its existing post-page checks,
  ImageParser via a new post-decode `ctx.isCancelled()` check).

### GUI toggles (`src/gui/SettingsPanel.cpp/.hpp`)

The OCR section gains two checkboxes wired through
`setOptions`/`applyTo` like every other control:
`m_ocrEnabled` — "Enable OCR" (`ocr.enabled`, default on);
`m_ocrImages` — "OCR images (to text formats)" (`ocr.ocrImages`,
default on). No ids/events: the panel is read back wholesale by
`applyTo`, consistent with the existing checkboxes.

### Files changed

- `src/parsers/PdfParser.cpp` — `ocr/OcrService.hpp` include;
  `renderPageToPngBytes` takes a dpi; `extractPage` takes the
  `ConversionContext`, computes the OCR gate + render dpi, and
  OCRs the rendered page after MuPDF cleanup into
  `RawPage::ocrParagraphs`; `assemblePage` appends them after
  the image block
- `src/parsers/PdfParser.hpp` — doc comment updated for the
  OCR-dpi render / appended paragraphs (was "no OCR happens here")
- `src/parsers/ImageParser.cpp` — `ocr/OcrService.hpp` include;
  `wantOcr`/`isTextualFormat`/`appendOcrParagraphs` helpers;
  decode helpers build `std::vector<Block>`; header comment
  documents append-after-image + the PDF overlay limitation;
  post-decode cancellation check in `parse()`
- `src/gui/SettingsPanel.hpp/.cpp` — `m_ocrEnabled` / `m_ocrImages`
  checkboxes + `setOptions`/`applyTo` wiring
- `tests/pdf_smoke.cpp` — Phase 3E1b block (+39 checks, guarded by
  `FC_HAVE_OCR_TESSERACT && FC_HAVE_PDF_PARSER && FC_HAVE_IMAGE_RENDERER
  && FC_HAVE_IMAGE_PARSER`)
- `docs/phase3-report.md` (this section)

### Tests (Phase 3E1b additions)

The block reuses the 3E1a pattern (one-paragraph document
`OCR Round Trip 12345`, `ImageWriter(Png)` at 200 dpi, 23 344
PNG bytes) and checks:

- **Scanned PDF**: that PNG embedded full-page (595x842 pt, zero
  margins) via PdfRenderer -> `fc_3e1b_scanned.pdf`.
  - Direct `PdfParser`, `ctx.options == nullptr`: ok, >= 1
    `ImageBlock`, **no** `Paragraph` with `source == OCR`,
    `plainText()` has no "Round Trip".
  - Direct parse, manual ctx (`options.ocr.dpi = 200`,
    outputFormat Text): ok, has ImageBlock **and** >= 1 OCR
    paragraph, `plainText()` is exactly `OCR Round Trip 12345`
    (printed).
  - Via `ConvertService`+registry, Pdf->Text (`ocr.dpi = 200`,
    defaults enabled/auto on): ok/`Succeeded`, `.txt` is
    `[Image]` + blank line + `OCR Round Trip 12345` (printed:
    the TextWriter `[Image]` placeholder for the alt-text-less
    page image, then the OCR paragraph).
- **Image->Text E2E**: the PNG bytes written to a temp `.png`.
  - Registry Png->Text (`ocr.dpi = 200`): ok/`Succeeded`, `.txt`
    is `fc_3e1b_text.png` (ImageParser alt text) + blank line +
    `OCR Round Trip 12345` (printed).
  - Negative (`ocr.enabled = false`): ok, `.txt` is only
    `fc_3e1b_text.png` — no "Round Trip" (printed), so OCR was
    correctly gated off.
- **Image->Pdf gating**: Png->Pdf with defaults asserted
  (`ocrImages == true`, `searchableTextLayer == false`): ok;
  MuPDF stext extraction via the existing `extractTextWithMuPdf`
  helper reports **1 page, extracted text empty** (printed) —
  no "Round Trip", so OCR was correctly suppressed for the PDF
  target (it would otherwise have appended a following text page).
- All temp files removed (verified: no `fc_3e1b*` leftovers in
  `%TEMP%`).

### Verification (Phase 3E1b)

Preset `msvc-static-release`, all `FC_WITH_*=ON`,
`FC_BUILD_TESTS=ON` (`FC_HAVE_OCR_TESSERACT=ON` etc. in the
status line); `VCPKG_ROOT` set per shell block (the in-repo
`.vcpkg`):

- build: clean, no warnings shown (FileConverter, core_smoke,
  pdf_smoke relinked)
- `core_smoke`: **445 checks, 0 failures PASS** (unchanged — its
  ImageParser contexts carry no options, so no OCR runs against
  the stub service)
- `pdf_smoke`: **171/171 PASS** (was 132; +39), total wall time
  ~5.7 s including the three 200-dpi OCR runs
- GUI smoke: `FileConverter.exe` started, alive + responding
  after 3 s (title "File Converter"), closed cleanly via
  `CloseMainWindow` (exit code 0) — the panel changes compile
  and the app runs
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32,
  GDI32, WS2_32, XmlLite, bcrypt, CRYPT32, Secur32, IPHLPAPI,
  KERNEL32, WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32,
  MSIMG32, gdiplus, WSOCK32) — no new dependencies (no CMake
  link changes in this phase)
- Sizes: `FileConverter.exe` 63.79 MiB (66 893 312 bytes; was
  63 797 248 in 3E1a — PdfParser/ImageParser now reference the
  OCR service on the GUI target, plus section padding),
  `pdf_smoke.exe` 59.35 MiB (62 230 016 bytes; was 62 216 704),
  `core_smoke.exe` 3.19 MiB (3 344 384 bytes; was 3 343 360)

### Limitations (Phase 3E1b)

- **No PDF text overlay** *(superseded by Phase 3E2 below)*:
  Pdf-target OCR produced following text content (a text page after
  the image), not an invisible searchable layer over the image;
  `searchableTextLayer` gated *whether* OCR ran for PDF targets,
  but the renderer did not overlay it (deferred, per the phase
  scope). Phase 3E2 implements the overlay in PdfRenderer;
  following-page flow remains the fallback when
  `searchableTextLayer` is off or the OCR paragraphs carry no
  bounds.
- **Scanned-page granularity**: a zero-text PDF page yields one
  image + its OCR paragraphs; pages with a native text layer
  never OCR (even partially-scanned mixed pages), and OCR
  paragraphs carry no position-based interleaving with native
  blocks (they always follow the page image).
- **ImageParser alt text precedes OCR text** in Text/Markdown
  output (the file name line printed above) — inherent to the
  append-after-image document shape and the writers.
- **TIFF OCR is per decoded page**, gated identically; a TIFF
  that falls back to the Leptonica single-image path OCRs its
  first page only (same first-page limitation as the image
  decode itself).
- Windows OCR remains unavailable (factory `nullptr`, swallowed
  as image-only), as in 3E1a.

## Phase 3B5 — SvgImageParser (SVG -> Document via MuPDF rasterization)

Phase 3B5 adds `src/parsers/SvgImageParser.{hpp,cpp}` (`Format::Svg`):
an SVG file becomes a one-section `Document` holding one PNG
`ImageBlock` per MuPDF page, rasterized at parse time. No GUI code was
touched; the GUI input-format list grows automatically (it is driven
by the registered parsers, so the full build's dropdown now also
offers SVG (.svg) input). No new dependencies: MuPDF was already
linked into the targets that compile it.

### Files changed

- `src/parsers/SvgImageParser.hpp` (new), `src/parsers/SvgImageParser.cpp` (new)
- `CMakeLists.txt` — `SvgImageParser.cpp` joins
  `FC_PARSER_SOURCES_MUPDF` alongside `PdfParser.cpp`; the same
  `if(TARGET unofficial::libmupdf::libmupdf)` branches that add
  `PdfParser` to `FileConverter` and `pdf_smoke` also add
  `FC_HAVE_SVG_PARSER=1` (plus `FC_HAVE_SVG_PARSER OFF/=ON` variable
  plumbing and a status line). `core_smoke` gets neither the source
  nor the define, so it never links MuPDF for this parser
- `src/core/RegisterConverters.cpp` + `.hpp` comment — under
  `#ifdef FC_HAVE_SVG_PARSER`, registers `SvgImageParser`
- `tests/pdf_smoke.cpp` — Phase 3B5 block (+23 checks, guarded by
  `FC_HAVE_SVG_PARSER`)
- `docs/phase3-report.md` (this section)

### Pipeline

```
SvgImageParser::parse(inputPath, out, ctx)
   |  ctx.isCancelled()? -> {false,"Cancelled"} (before any MuPDF work)
   v
fresh fz_context (fz_new_context(NULL,NULL,FZ_STORE_DEFAULT))
fz_register_document_handlers; whole MuPDF body in fz_try/fz_catch
   |
   |  open (nested fz_try, see "Open path" below)
   |    primary:  fz_open_document(ctx, inputPath)
   |    fallback: fz_open_document_with_stream(ctx, inputPath, stream)
   |              over fz_open_memory(file bytes), magic = inputPath
   |  pageCount = fz_count_pages   (<= 0 -> "SVG has no pages")
   |  for page in 0 .. min(pageCount, 100)-1:
   |     cancel check (per page)
   |     page   = fz_load_page(ctx, doc, page)
   |     rect   = fz_bound_page(ctx, page)
   |              widthPt = x1-x0, heightPt = y1-y0
   |              (<= 0 -> "SVG page has zero size")
   |     pixmap = fz_new_pixmap_from_page(ctx, page, fz_scale(dpi/72, dpi/72),
   |                                      fz_device_rgb(ctx), alpha=0)
   |     bytes  = fz_new_buffer_from_pixmap_as_png -> fz_buffer_storage
   |     ImageBlock{bytes, mimeType="image/png", sourcePath=inputPath,
   |                widthPt, heightPt, altText=stem}
   |     drop buffer/pixmap/page; ctx.report(progress per page)
   v
drop document (+ fallback stream, if any), drop context (all paths)
Document{title=stem, sections=[Section(default PageSetup,
                                        one ImageBlock per page)]}
```

- **Open path (verified)**: the primary `fz_open_document` path is the
  one the tests exercise — a temporary probe print (added, run, then
  removed) showed `primary ok` for both the direct parse and the
  registry Svg->Pdf conversion, with the stream fallback never taken.
  The fallback is retained per the phase spec: read the file bytes and
  retry with `fz_open_document_with_stream`. **Deviation**: there is
  no `fz_open_stream` in the installed MuPDF 1.28 headers; the
  in-memory stream constructor is `fz_open_memory(ctx, data, len)`
  (`fitz/stream.h:103`), which borrows the caller's bytes, so the byte
  buffer lives in `parse()` until the document is dropped (document
  dropped before the stream, which the document also references).
- **DPI source**: `ctx.options ? ctx.options->image.dpi : 150`, then
  `<= 0 -> 150`, clamped to 36..600. Hand-built contexts (all direct
  `parse()` call sites) carry no options, so they rasterize at
  150 dpi; conversions through `ConvertService` carry the job options,
  whose `image.dpi` defaults to 300, so a registry Svg->Pdf conversion
  rasterizes at 300 dpi (the smoke test asserts page count there, not
  pixel dimensions).
- **Result shape**: exactly one section with the default `PageSetup`
  (the section page size is not matched to the SVG page; the image
  extent travels on each `ImageBlock`), `title` = file stem, one
  `ImageBlock` per page (same `altText` = stem on every page).
  Progress is reported per page plus a final 1.0 through a local
  `ConversionJob` (the `PdfParser` pattern).
- **Cleanup**: the per-page render carries its own nested
  `fz_try`/`fz_catch` and drops buffer/pixmap/page on every path; the
  parse body drops document/stream/context on success, MuPDF error,
  zero-size, no-pages, and cancellation paths alike (`fz_var` on all
  MuPDF pointers, C4611 disabled for the TU, as in `PdfParser.cpp`).

### Tests (Phase 3B5 additions)

`tests/pdf_smoke.cpp` (guarded by `FC_HAVE_SVG_PARSER`) writes a
200x100 SVG (red `<rect>` background, white `SVGText` `<text>`) and
checks:

- direct parse (`SvgImageParser`, options-less ctx -> 150 dpi): ok,
  `format() == Svg`, exactly 1 section with exactly 1 `ImageBlock`,
  `mimeType == "image/png"`, `widthPt` 200±2, `heightPt` 100±2,
  PNG bytes > 500. Measured: `widthPt=200 heightPt=100
  pngBytes=4464`.
- Leptonica `pixReadMemPng` + `pixConvertTo32`: measured PNG
  **417x209** px (`w` 417±4, `h` 208±4 at 150 dpi; the exact
  100*150/72 = 208.33 rounds up in the pixmap), pixel (10,10) =
  **(255,0,0)** (`r>150, g<100, b<100` asserted) — the red rect
  background, well clear of the text glyphs.
- Registry end to end: `canConvert(Svg, Pdf) == true`; Svg->Pdf via
  `convertFile` ok, output exists, and the existing MuPDF validation
  helper reports exactly 1 page.
- Corrupt `.svg` (garbage bytes): parse fails with a non-empty error.
  Measured error: `MuPDF SVG error: expected svg element (found
  (null))`. **Deviation from the phase spec's expectation**: the
  `pages == 0` branch ("SVG has no pages") is *not* what fires here —
  MuPDF's SVG handler accepts the `.svg` name at open and throws
  lazily during page counting/loading, which the outer `fz_catch`
  reports. The branch still covers genuinely page-less documents.
- All temp files (`fc_3b5_*`) removed.

### Verification (Phase 3B5)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(`FC_HAVE_SVG_PARSER=ON` in the status line); `VCPKG_ROOT` set per
shell block (the in-repo `.vcpkg`):

- build: clean. (One environment fix was needed first: the empty
  `build\vcpkg_installed\x64-windows-static\bin` directory had to be
  recreated so the vcpkg `z-applocal` post-build step succeeds for
  the static triplet — the first build linked all three executables
  and failed only at that copy step for `pdf_smoke`.)
- `core_smoke`: **562 checks, 0 failures PASS** (unchanged)
- `pdf_smoke`: **194/194 PASS** (was 171; +23)
- GUI smoke: `FileConverter.exe` started, alive + responding after
  3 s (title "File Converter"), closed cleanly via `CloseMainWindow`
  (exit code 0). No GUI code changed — SVG appears in the input
  dropdown through the existing dynamic parser-format list.
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32, GDI32,
  WS2_32, XmlLite, bcrypt, CRYPT32, Secur32, IPHLPAPI, KERNEL32,
  WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32, MSIMG32, gdiplus,
  WSOCK32) — static linking intact, no vcpkg DLLs
- Sizes: `FileConverter.exe` 63.93 MB (67 039 744 bytes),
  `pdf_smoke.exe` 59.49 MB (62 383 104 bytes),
  `core_smoke.exe` 3.39 MB (3 557 376 bytes)

### Limitations (Phase 3B5)

- **Rasterized at parse**: the SVG is rendered to a bitmap when
  parsed, at the DPI above. Vectors, shapes, gradients and text are
  *not* preserved as editable/searchable document content (no text
  is extracted from `<text>` elements), and later writers can only
  scale the bitmap — raising output resolution afterwards cannot
  recover vector fidelity.
- **No OCR in `SvgImageParser`**: unlike `ImageParser`/`PdfParser`,
  this parser never runs OCR over the raster, so Svg->Text/Markdown
  yields only the stem alt text / `[Image]` placeholder. (OCR wiring
  would be a follow-up phase, gated like the other parsers.)
- **Page cap**: at most 100 pages are rasterized
  (`min(pageCount, 100)`); additional pages are silently dropped.
  Ordinary single-page SVGs are unaffected (MuPDF reports SVG input
  as one page).
- **Single default section**: all pages land in one section with the
  default `PageSetup`; unlike `PdfParser` (one `Custom` section per
  page), the section page size does not follow each SVG page.
- **Opaque RGB raster**: pages render in device RGB with alpha off,
  so transparent SVG regions composite over MuPDF's white page
  background instead of staying transparent.
- **External references** (linked images/fonts by relative URI)
  follow MuPDF's document-handler resolution and are not specially
  handled or tested here; the in-memory fallback path in particular
  has no on-disk base directory beyond the magic filename.
- **Corrupt input fails lazily**: a garbage `.svg` opens by name and
  throws during counting/loading (`expected svg element (found
  (null))`), not via the `SVG has no pages` branch (see Tests).

## Phase 3E2 — searchable-PDF OCR overlay in PdfRenderer

With `options.pdf.searchableTextLayer` on, an `ImageBlock`
immediately followed by OCR paragraphs carrying `ocrBounds` now
renders as a searchable page: the image is drawn as before and the
OCR text is drawn **invisibly over it** (PDF text rendering mode
3, `Tr`), staying extractable, instead of flowing onto following
pages as visible text. This supersedes the 3E1b "following text
page" behavior for PDF targets when the layer is on and bounds are
present (see the amended notes in the 3E1b section above); every
other case flows exactly as before. Only
`src/renderers/PdfRenderer.cpp`, tests, and these docs changed —
no parser/options/CMake changes, no new dependencies.

### Overlay algorithm (`LayoutEngine::renderOcrOverlayParagraph`)

- **Drawn rect**: `renderImage` now returns the rect actually
  drawn (`ImageDrawnRect{x, topY, w, h}` in content-stream
  coordinates, captured after any page break it caused), or
  `nullopt` for an undecodable (skipped) image.
- **Scale** from the image's natural block size:
  `scaleX = drawnW / max(widthPt, eps)`,
  `scaleY = drawnH / max(heightPt, eps)` — so a fit-to-page shrink
  of the image scales the text layer with it. A block with
  `widthPt <= 0` or `heightPt <= 0` never overlays.
- **Lines**: per paragraph, `lineCount = count('\n' in
  plainText()) + 1` and `lineHeightPt = bounds.h / lineCount`
  (falling back to the first run's effective size / 11 pt when
  `bounds.h <= 0`). The paragraph's runs are split into lines on
  `'\n'`/`'\r\n'`/`'\r'` (tabs expanded to 4 spaces, as the normal
  tokenizer), preserving each segment's run style.
- **Position**: `bounds` live in the natural image's point space
  with a top-left origin (`px * 72/ocrDpi` from the page render;
  see `OcrService`), while the content stream grows up from the
  bottom-left, so downward offsets subtract from the drawn top:
  `paraTopY = drawnTopY - bounds.y * scaleY` and
  `x = drawnX + bounds.x * scaleX` (paragraph alignment is
  ignored in the overlay; left-aligned at the bounds x).
  Baseline approximation (documented in code): line `i`'s baseline
  is `paraTopY - (i+1) * lineHeightPt * scaleY + 0.2 * fontSize`,
  where the font size is the line's max run size (effective size)
  scaled by `scaleY`, falling back to
  `lineHeightPt * scaleY * 0.8`, then to `11 * scaleY`. Each
  segment is drawn at its own run size × `scaleY`. MuPDF/text
  extraction does not depend on the exact baseline, and
  invisibility makes precision matter only for extraction
  bounding-box sanity, hence the simple approximation.
- **Invisibility**: the overlay paragraph emits `3 Tr` before its
  lines and `0 Tr` after; additionally `drawSegment` gained an
  optional `renderMode` parameter (default 0, so normal text
  paths are untouched) that emits `3 Tr` inside every overlay
  chunk's `BT..ET`, and the first normal chunk after an overlay
  re-emits `0 Tr` once (tracked by `invisibleTextActive_`, reset
  by `newPage()` since each page is a fresh content stream), so
  mode 3 cannot leak into following visible text on the page
  regardless of how a reader treats `Tr` across text objects.
  Underline/strikethrough rectangles (painting ops outside the
  text object, which would remain visible under `Tr 3`) are
  suppressed for overlay segments.

### Consumption rule

In the body block loop (now index-based), an image triggers the
overlay only when **all** hold: `searchableTextLayer` is on, the
image has positive `widthPt`/`heightPt`, and the immediately
following blocks form a contiguous group of `Paragraph`s with
`source == TextSource::OCR` **and** `ocrBounds.has_value()`. The
group is consumed (the block iterator advances past it, and the
progress counter counts the consumed blocks) after a successful
overlay draw. Any precondition failure — layer off, no such
group, bounds-less OCR paragraphs, non-positive natural size, or
an undecodable image (no drawn rect) — leaves the existing flow
untouched: the image draws as today and the OCR paragraphs flow
as normal visible paragraphs. Cancellation/progress checks are
unchanged (checked per block and between overlay paragraphs).

### Files changed

- `src/renderers/PdfRenderer.cpp` — `ImageDrawnRect`;
  index-based block loop with the overlay consumption rule;
  `renderImage` returns the drawn rect;
  `renderOcrOverlayParagraph` (scale/baseline/line split);
  optional `renderMode` on `drawSegment`/`drawLine` with `Tr 3`
  emission, one-shot `Tr 0` restore, and decor suppression under
  mode 3; `invisibleTextActive_` reset in `newPage()`
- `tests/pdf_smoke.cpp` — Phase 3E2 block (+25 checks, guarded by
  `FC_HAVE_OCR_TESSERACT && FC_HAVE_PDF_PARSER &&
  FC_HAVE_IMAGE_RENDERER`), reusing the 3E1b scanned setup
- `docs/phase3-report.md` — this section; 3E1b limitation notes
  amended (overlay supersedes "following text page")

### Tests (Phase 3E2 additions)

The block builds the 3E1b scanned document (text-page PNG via
`ImageWriter(Png)` @200 dpi -> image-only PDF via `PdfRenderer`
-> `PdfParser` with an OCR ctx @200 dpi) and checks the parsed
document as a precondition (`ImageBlock` present, >= 1 OCR
paragraph, bounds present with `w,h > 0`, OCR text found).
Measured bounds printed: `x=0 y=0 w=595.44 h=842.04` (the whole
page — see Limitations). Then:

- **searchable=true** render of the parsed doc: ok; MuPDF reports
  **1 page** and extracts `OCR Round Trip 12345` from the
  invisible layer (printed).
- **searchable=false** render of the same doc: ok; MuPDF reports
  **2 pages** (printed) — the OCR paragraph flows after the
  full-page image.
- **bounds-less variant** (parsed doc copied, `ocrBounds` cleared
  on the OCR paragraphs, searchable=true): ok; MuPDF reports
  **2 pages** (printed) — fallback to flowing.
- All `fc_3e2*` temp files removed (verified: none left in
  `%TEMP%`).

### Verification (Phase 3E2)

Preset `msvc-static-release`, all `FC_WITH_*=ON`,
`FC_BUILD_TESTS=ON` (`FC_HAVE_*=ON` in the status line);
`VCPKG_ROOT` set per shell block (the in-repo `.vcpkg`):

- build: clean, no warnings shown (FileConverter, core_smoke,
  pdf_smoke)
- `core_smoke`: **562 checks, 0 failures PASS** (unchanged)
- `pdf_smoke`: **219/219 PASS** (was 194; +25). Printed 3E2
  outcomes: searchable **1 page** with extracted text containing
  `OCR` and `12345`; flows **2 pages**; no-bounds **2 pages**
- GUI smoke: `FileConverter.exe` started, alive + responding
  after 3 s (title "File Converter"), closed cleanly via
  `CloseMainWindow` (exit code 0)
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32,
  GDI32, WS2_32, XmlLite, bcrypt, CRYPT32, Secur32, IPHLPAPI,
  KERNEL32, WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32,
  MSIMG32, gdiplus, WSOCK32) — no new dependencies
- Sizes: `FileConverter.exe` 63.94 MiB (67 045 888 bytes; was
  67 039 744 in 3B5), `pdf_smoke.exe` 59.51 MiB (62 397 440
  bytes; was 62 383 104), `core_smoke.exe` 3.39 MiB (3 557 376
  bytes; unchanged)

### Limitations (Phase 3E2)

- **Bounds-less OCR flows normally**: OCR paragraphs without
  `ocrBounds` (or following a non-positive-size/undecodable
  image) are not overlaid even with the layer on; they render as
  following visible text, as before. Only a contiguous OCR group
  immediately after its image is consumed — an intervening
  native block breaks the group.
- **Bounds precision is approximate**: positions derive from the
  recorded union bounds and the simple baseline approximation
  above, so extraction bounding boxes are sane but not
  glyph-tight. In the smoke setup the upstream Tesseract line
  boxes are whole-page fallback boxes (measured bounds
  `0,0,595.44x842.04` for the single-line paragraph), so with
  `lineHeightPt = bounds.h / lineCount` the baselines spread over
  the bounds height rather than sitting on the recognized glyphs;
  the text remains invisible and extractable in reading order,
  but its extraction bbox does not hug the ink. Fixing upstream
  line boxes is out of this phase's scope (PdfRenderer only).
- **Mixed native+scan pages unaffected**: pages with a native
  text layer never OCR upstream, and native paragraphs are never
  consumed by the overlay (only `source == OCR` paragraphs with
  bounds immediately after an image are). Overlay text ignores
  paragraph alignment, space before/after, and list prefixes.
- **ImageParser -> Pdf**: the same overlay applies to any
  ImageBlock+OCR-bounds pairing reaching PdfRenderer (e.g.
  ImageParser output with `searchableTextLayer` on, which gates
  the OCR), subject to the same consumption rule.

## Phase 3E3 — Windows OCR (WinRT Windows.Media.Ocr) + Auto fallback: GO

**Outcome: GO.** The C++/WinRT projection generation and the
Windows OCR engine build and run green within the fix budget
(2 configure iterations + 1 build iteration + 1 warning cleanup;
details below). Windows OCR really recognized the smoke fixture
on this machine (OS language pack present), Auto succeeds via
Windows first, and Tesseract remains the fallback. No revert.

### Probe results (Step 0, before any code)

- `cppwinrt.exe` (x64): present at
  `C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\cppwinrt.exe`
  (alongside arm/arm64/chpe/x86). Reports C++/WinRT v2.0.220110.5.
  `-help` confirms `-input`, `-include <prefix>`, `-name` (names
  component files), `-output`.
- SDK metadata dir `...\Windows Kits\10\UnionMetadata\10.0.22621.0\`
  contains exactly `Windows.winmd` and `Facade\windows.winmd`
  (no per-namespace winmd files there). Per-contract winmds live
  under `...\References\10.0.22621.0\<Contract>\<ver>\<Contract>.winmd`.
  The SDK also ships pre-generated headers under
  `Include\10.0.22621.0\cppwinrt\winrt\`, but this phase uses
  CMake-time generation as specified (nothing checked in).
- Flag deviation (probe-verified): repeating `-name` is rejected
  verbatim with `cppwinrt : error Option 'name' accepts at most
  1 value(s)`, and `-name` names component output files rather
  than filtering namespaces. `-include` IS valid per `-help` and
  is used instead. Selective contract-winmd inputs were also
  probed and rejected (`Type 'Windows.Foundation.Size' could not
  be found` when feeding the UniversalApiContract winmd alone).
- API check against the generated headers: `IOcrWord` exposes
  only `BoundingRect()` + `Text()` (plus `IOcrLine.Words/Text`,
  `IOcrResult.Lines/TextAngle/Text`) — **no confidence anywhere**.
- Full-generation probe: `-input Windows.winmd` produces 1386
  header files in ~1.2 s and **zero `.cpp` files** (headers-only
  projection). The `-include` prefixes do not shrink the union
  winmd output; only the headers the engine includes are compiled.

### Generation (CMake, configure-time)

- `option(FC_WITH_WINDOWS_OCR ... ON)` (default ON). Discovery:
  glob `<Kits>/bin/*/x64/cppwinrt.exe`, preferring the version in
  `CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION` when set (here
  10.0.22621.0); the winmd is `UnionMetadata/<same version>/Windows.winmd`
  (glob-newest fallback). The Kits root is the literal standard
  `C:/Program Files (x86)` — CMake rejects the
  `ProgramFiles(x86)` env-var name (parentheses) in both
  `if(DEFINED ENV{...})` and `$ENV{...}` (the two configure
  iterations; "Invalid character ('(') in a variable name").
- Generation runs via `execute_process` at **configure time**
  into `${CMAKE_CURRENT_BINARY_DIR}/winrt_gen` (headers-only
  consumption is why configure-time is sound here), guarded by a
  stamp file (`.fc_cppwinrt_stamp` recording the exact
  cppwinrt|winmd pair): it reruns only when the stamp is
  missing/stale or `winrt/Windows.Media.Ocr.h` is gone. If the
  tool or winmd is not found, or generation fails, the feature
  degrades gracefully (`FC_HAVE_WINDOWS_OCR` stays OFF, STATUS /
  WARNING message) — verified with an `FC_WITH_WINDOWS_OCR=OFF`
  configure (clean, `FC_HAVE_WINDOWS_OCR=OFF`) and back ON.
- On success: `WindowsOcrEngine.cpp` + `FC_HAVE_WINDOWS_OCR=1` +
  the `winrt_gen` include dir + `WindowsApp` link go to
  FileConverter (generation block, after the MuPDF block) and
  pdf_smoke (its own block, mirroring the Tesseract wiring).
  core_smoke gets none of it, as with Tesseract.

### WindowsOcrEngine (src/ocr/WindowsOcrEngine.{hpp,cpp})

- `name() == "Windows OCR"`. WinRT apartment: `thread_local`
  once-per-thread `init_apartment(multi_threaded)`; an
  `RPC_E_CHANGED_MODE` (0x80010106) result means the thread
  already has an apartment and recognition proceeds on it; other
  failures are errors. Initialization happens only inside
  `recognize()` on the calling (worker) thread — never at GUI
  startup (GUI smoke below).
- Language mapping: contains `-` -> pass through; empty -> `eng`;
  eng->en-US, deu->de-DE, fra->fr-FR, spa->es-ES, ita->it-IT,
  por->pt-BR, jpn->ja-JP, kor->ko-KR, zho/chi->zh-CN, rus->ru-RU,
  ara->ar-SA, hin->hi-IN, nld->nl-NL, swe->sv-SE, pol->pl-PL,
  tur->tr-TR, vie->vi-VN, tha->th-TH, ukr->uk-UA; anything else ->
  `Unsupported Windows OCR language '<lang>'`.
- Pipeline: bytes -> `InMemoryRandomAccessStream` via `DataWriter`
  (`WriteBytes`/`StoreAsync().get()`/`DetachStream`, `Seek(0)`) ->
  `BitmapDecoder::CreateAsync(stream).get()` ->
  `GetSoftwareBitmapAsync().get()` (decode-stage failures report
  exactly `Windows OCR: could not decode image`) -> dimension
  guard vs `OcrEngine::MaxImageDimension()` ->
  `OcrEngine::TryCreateFromLanguage(Language(tag))`; a null engine
  reports `Windows OCR language pack for '<tag>' is not installed`
  (contains the required `language pack` substring) ->
  `RecognizeAsync(bitmap).get()`. Word/line confidence is 0.0
  (the API exposes none); line boxes are word-rect unions;
  `imageWidthPx/HeightPx` from the bitmap. `opts.preprocess/dpi/
  preserveLayout` are ignored (Windows OCR preprocesses itself).
  Cancellation is checked between stages only.

### Auto composite (OcrService)

- `makeOcrEngine(Windows)` returns `WindowsOcrEngine` under
  `FC_HAVE_WINDOWS_OCR`, else nullptr (as before). `Auto` returns
  a small internal composite (`AutoOcrEngine`, name
  `Auto (Windows OCR -> Tesseract)`) that tries Windows first and
  falls back to Tesseract on **any** Windows failure — missing
  language pack included — returning the Tesseract result; the
  Windows error surfaces only when no Tesseract is compiled in.
  Without `FC_HAVE_WINDOWS_OCR`, Auto is plain Tesseract exactly
  as in 3E1a (and nullptr when neither is compiled in).

### Build-fix tally (within budget, no revert needed)

1. Configure x1: `if(DEFINED ENV{ProgramFiles(x86)})` parse error.
2. Configure x2: `$ENV{ProgramFiles(x86)}` invalid-character error.
   -> literal Kits root (above).
3. Build x1: `Language(std::string)` (no such hstring ctor;
   widen the ASCII tag), `OcrEngine` with no default ctor
   (`{nullptr}`), range-for over `IVectorView` without
   `<winrt/Windows.Foundation.Collections.h>`.
4. Warning cleanup: C4267 on the `WriteBytes` size argument
   (explicit `uint32_t` cast). Final build: clean, no warnings.

### Tests (pdf_smoke, Phase 3E3 additions, +15 checks)

Guarded by `FC_HAVE_WINDOWS_OCR` (and `FC_HAVE_IMAGE_RENDERER`).
The 3E1a factory expectations flip under the same guard
(Windows non-null; Auto name). The new block re-runs the 3E1a
200 dpi `OCR Round Trip 12345` PNG pattern, then:

- Direct Windows engine (`makeOcrEngine(Windows)`, name checked):
  **on this machine the pack-present branch was taken** — printed
  `Windows OCR direct recognized text: [OCR Round Trip 12345]
  lines=1 imagePx=1654x2339`; checks: lines >= 1, text contains
  `OCR` and `12345`, image size > 0, at least one word box with
  `wPx > 0 && hPx > 0`. (The other passing branch — error
  contains `language pack` + a printed `SKIP-RECOGNIZE` line —
  did not occur here.)
- Auto engine: printed `Auto OCR recognized text: [OCR Round
  Trip 12345]`; checks ok + contains `OCR`. Tesseract-explicit
  coverage is unchanged (3E1a/3E1b blocks).

### Verification (Phase 3E3)

Preset `msvc-static-release`, all `FC_WITH_*=ON` (plus
`FC_WITH_WINDOWS_OCR=ON`), `FC_BUILD_TESTS=ON` (`VCPKG_ROOT` set
per shell block to the in-repo `.vcpkg`); status line shows
`FC_HAVE_WINDOWS_OCR=ON`:

- build: clean, no warnings (FileConverter, core_smoke, pdf_smoke)
- `core_smoke`: **562 checks, 0 failures PASS** (unchanged)
- `pdf_smoke`: **234/234 PASS** (was 219; +15). Windows-direct
  branch taken: pack-present recognition (text above); Auto ok
- GUI smoke: `FileConverter.exe` started, alive + responding
  after 3 s (title "File Converter"), closed cleanly via
  `CloseMainWindow` (exit code 0) — WinRT is initialized only
  inside `recognize()` on the calling thread, never at startup
- `tools/verify-standalone.ps1`: **PASS** (exit 0). `WindowsApp`
  is linked, but dumpbin lists **no** `WindowsApp.dll` dependent
  (WinRT activation rides the already-present combase api-set
  DLLs); either way WindowsApp.dll is an OS component, and it is
  not in the script's forbidden patterns
- Sizes: `FileConverter.exe` 63.98 MiB (67 090 944 bytes; was
  67 045 888 in 3E2), `pdf_smoke.exe` 59.56 MiB (62 449 152 bytes;
  was 62 397 440), `core_smoke.exe` 3.39 MiB (3 557 376 bytes;
  unchanged)

### Limitations (Phase 3E3)

- **Language packs are per-language OS components**: a language
  whose OCR pack is not installed (Windows Settings > Time &
  language) fails Windows recognition with the `language pack`
  error; Auto then falls back to Tesseract (eng data embedded;
  other Tesseract languages need their traineddata on disk).
- **Generated headers live only in the build dir**
  (`build/winrt_gen`, 1386 files from the union winmd; only the
  included namespaces compile). Nothing generated is checked in.
  Fresh build dirs regenerate at configure time (~1.2 s).
- **SDK version dependency**: discovery assumes the standard
  `C:/Program Files (x86)/Windows Kits/10` layout and pairs
  cppwinrt.exe with the same-version `UnionMetadata` winmd;
  nonstandard SDK installs (custom Kits location) will simply
  leave `FC_HAVE_WINDOWS_OCR` OFF, and an SDK upgrade invalidates
  the stamp and regenerates.
- **Confidence is always 0.0** from this engine (the WinRT API
  exposes none), so `ocrConfidence` on Windows-recognized
  paragraphs is 0 — same documented shape as a missing score,
  not a measured 0%.
- **Preprocessing options ignored** (`preprocess`, `dpi`,
  `preserveLayout`); Windows OCR does its own binarization and
  layout analysis, and oversized images fail with the maximum
  dimension error (Auto falls back to Tesseract).
- **Threading**: the apartment is per-thread and reused; a
  thread already carrying the other apartment model proceeds on
  it via the RPC_E_CHANGED_MODE path. Cancellation cannot
  interrupt an in-flight `.get()`.

## Phase 3E4 — encrypted-PDF password plumbing + GUI prompt

Encrypted PDFs no longer dead-end at "password prompt not yet
supported". A runtime-only password flows
`ConversionJob -> ConvertService enriched context -> PdfParser
authenticate`, and the GUI prompts once per file on a
password-protected failure and re-queues that file with the entered
password. No new dependencies, no settings persistence.

### Plumbing

```
MainFrame retry job (password=pwd)          test/direct callers
  ConversionJob{password}   ────────────────┐
                                            v
ConvertService::convertFile                  (job.options/outputFormat
  enriched = ctx; enriched.options = &job.options;
  enriched.outputFormat = job.outputFormat;
  enriched.password     = job.password;      // runtime-only
                                            v
PdfParser::parse(ctx)
  fz_needs_password?
    candidates: ctx.password (if non-empty), then ""
    success := fz_authenticate_password(...) != 0   // return code!
    all fail -> "PDF is password-protected (incorrect or missing
                password): <path>"                   // substring kept
```

- `src/core/Job.hpp` — `ConversionJob::password` and
  `ConversionContext::password` (both appended at the end of their
  structs so existing aggregate initializations are unaffected;
  comments state runtime-only / never persisted).
- `src/core/ConvertService.cpp` — `enriched.password = job.password`
  next to the existing options/outputFormat enrichment. Hand-built
  contexts default to empty, preserving prior behaviour.
- `src/parsers/PdfParser.cpp` — candidate loop above. **Key
  finding**: the `fz_authenticate_password` *return code* is
  authoritative (0 = failure; bit 1 = user, bit 2 = owner — see
  `fitz/document.h:635-651`). For AES-256 files
  `fz_needs_password` still returns true after a *successful*
  authentication (probe in pdf_smoke: `auth("secret123") == 2` yet
  `needs == 1`; owner password returns 4). The pre-3E4 code
  re-checked `fz_needs_password` after trying `""`, which would
  wrongly reject correct AES-256 passwords, so 3E4 keys success
  off the return value. Error text is now
  `PDF is password-protected (incorrect or missing password): <path>`
  (the `password-protected` substring is retained — the GUI keys
  its prompt on it).

### GUI prompt (MainFrame, surgical)

- `FileEntry` gains `passwordRetried = false` plus the
  `outputFormat`/`outputPath` actually used at enqueue time
  (stored in `OnConvert` on successful enqueue), so a retry
  re-queues the *same* conversion even if the output choice has
  since changed. `passwordRetried` is reset in `AddPaths` (fresh
  entries) and in `OnConvert` (fresh batch).
- `OnJobUpdate`: after the existing terminal-state logging, a
  `Failed` job whose `errorMessage` contains `password-protected`,
  with `!passwordRetried && !m_shuttingDown`, prompts once per
  file per batch (`wxPasswordEntryDialog`, caption
  "Password required", message "Enter the password for <file>;
  set `passwordRetried = true` *before* showing it, so cancelling
  also counts as the one shot). There is no
  `<wx/passwordentrydialog.h>` in wx 3.3.3: the class lives in
  `wx/generic/textdlgg.h`, included via `<wx/textdlg.h>` (verified
  in the installed headers); the entered value is taken as UTF-8.
- On OK with a non-empty password: panel options are re-applied
  (`m_panel->applyTo(m_settings.defaults)`, as `OnConvert` does),
  a retry `ConversionJob` is built from the entry's stored
  input/output format+path with `password = pwd`, enqueued, and
  on success the entry is repointed (`jobId`, `lastStatus =
  Queued`, row map updated, row shows `Queued`/`0%`), the batch
  denominator is recomputed as the number of entries carrying a
  job (`m_batchTotal`), Convert is disabled again, and
  `Re-queued <file> with password entered.` is logged. This all
  happens *before* `UpdateOverall()`, so the entry is not counted
  terminal for the failed attempt and the retried job's terminal
  state completes the batch through the existing path. An empty
  password or Cancel leaves the file `Failed` (no re-prompt this
  batch); a later explicit Convert click resets the flag.

### Encrypted fixture (pdf_smoke, guarded `FC_HAVE_PDF_PARSER`)

Header search of the installed MuPDF headers
(`build\vcpkg_installed\x64-windows-static\include\mupdf\`) found
the creation APIs immediately, so the fixture branch was taken
(not deferred): `pdf_write_options` (`pdf/document.h:767-792`,
fields `do_encrypt`, `permissions`, `opwd_utf8[128]`,
`upwd_utf8[128]`), `pdf_default_write_options`,
`pdf_save_document` (`document.h:826`), and the algorithm enum
`PDF_ENCRYPT_AES_256` (`pdf/crypt.h:29-38`). The `pdf_*` headers
are **not** self-wrapping `extern "C"` — including
`<mupdf/pdf/document.h>` directly gives C++-mangled declarations
(link errors); the `<mupdf/pdf.h>` umbrella (which wraps them in
`extern "C"`) is required.

Fixture: render a one-paragraph `SecretText 777` PDF with
`PdfRenderer`, reopen with `pdf_open_document`, re-save with
`pdf_write_options` copied from `pdf_default_write_options`,
`do_encrypt = PDF_ENCRYPT_AES_256`, user password `secret123`,
owner password `owner123`, via `pdf_save_document`. Reopening
verifies `fz_needs_password` is true and `secret123`
authenticates. Checks (+15): secret render ok + exists; fixture
needs/authenticates; direct parse with no password fails with
`password-protected`; wrong password (`wrong`) fails likewise;
correct password parses with `SecretText` in `plainText()`;
registry Pdf->Text without a job password fails with
`password-protected` in `job.errorMessage`; with
`job.password = "secret123"` it succeeds and the `.txt` contains
`SecretText 777`. All 3E4 temp files are removed afterwards
(plain + encrypted + both txt outputs; verified absent).

### Verification (Phase 3E4)

Preset `msvc-static-release`, all `FC_WITH_*=ON` (+
`FC_WITH_WINDOWS_OCR=ON`), `FC_BUILD_TESTS=ON` (`VCPKG_ROOT` set
per shell block to the in-repo `.vcpkg`); build clean, no warnings:

- `core_smoke`: **562 checks, 0 failures PASS** (unchanged — the
  appended `password` fields keep every existing aggregate
  initialization compiling)
- `pdf_smoke`: **249/249 PASS** (was 234; +15, fixture created via
  AES-256 `pdf_save_document` as above). Wrong-password and
  no-password errors both read `PDF is password-protected
  (incorrect or missing password): .../fc_3e4_secret_enc.pdf`
- GUI smoke: `FileConverter.exe` started, alive + responding
  after 3 s (title "File Converter"), closed cleanly via
  `CloseMainWindow` (exit code 0). The interactive prompt itself
  is not scripted (bonus-only UIA test not done); startup and
  the prompt code path compile/link, and the underlying
  job->context->parser password path is covered by pdf_smoke
- `tools/verify-standalone.ps1`: **PASS** (exit 0)
- Sizes: `FileConverter.exe` 67 098 624 bytes (63.99 MiB; was
  67 090 944), `pdf_smoke.exe` 62 554 112 bytes (59.66 MiB; was
  62 449 152), `core_smoke.exe` 3 557 888 bytes (3.39 MiB; was
  3 557 376)

### Limitations (Phase 3E4)

- **Passwords are runtime-only**: they live in the in-memory
  retry `ConversionJob`/`ConversionContext` only — never written
  to settings (`Settings.hpp/.cpp` contain no password field;
  `SaveSettings()` persists panel defaults etc., not job
  passwords). Closing the app mid-batch loses them.
- **Per-file, once-per-batch prompt**: each encrypted file
  prompts separately (no "apply to all" option, and no caching
  of a successfully entered password for a *different* file with
  the same password). Cancelling or entering an empty password
  leaves that file `Failed` until the user clicks Convert again
  (which resets the one-shot flag).
- **User-password opening only**: authentication goes through
  MuPDF `fz_authenticate_password` (user or owner password both
  accepted). Document permission restrictions (copy/print/edit
  bits) are not surfaced or enforced beyond what MuPDF itself
  does during extraction; certificate-encrypted files are not
  handled.
- **Prompt timing**: the dialog is shown modally from
  `OnJobUpdate` on the GUI thread while other queued jobs keep
  running on the worker; several encrypted files in one batch
  prompt one after another as each fails.
- **GUI prompt untested interactively**: covered by compile +
  startup smoke only (see Verification); the scripted UIA
  encrypted-file GUI test was bonus-only and not done.
