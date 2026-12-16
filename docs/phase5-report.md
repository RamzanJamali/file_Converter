# MuPDF → PDFium + resvg migration (Phases 1–6) — summary

This report summarizes the migration that replaced MuPDF (AGPL) with
PDFium (BSD-3-Clause) for PDF and resvg (Apache-2.0/MIT) for SVG
rasterization. Test evidence throughout: `core_smoke` 562 checks and
`pdf_smoke` 249 checks passed at every phase boundary (the Phase 5
PdfParser rewrite initially failed exactly one check, `foundBold`;
see Phase 5 below). The spike tree that produced the evidence was
deleted at the end of Phase 6; its hashes and findings are
summarized here, and its golden corpus lives on in `tests/golden/`
(moved verbatim from `spike/golden/` plus `spike/phase5-fixtures/`;
`manifest.json` paths inside are descriptive only).

## Why / Route B rationale and pinning

- **Goal:** remove the AGPL MuPDF dependency from a statically
  linked single-exe distribution (source-disclosure obligations),
  replacing it with permissively licensed engines that still link
  fully static (`/MT`, no DLLs of their own — verified with
  `dumpbin /dependents` at every phase).
- **PDFium acquisition ("Route B"):** instead of building PDFium
  from Chromium source (GN/Ninja/depot_tools — disproportionate
  for this project), Phase 1/2 spikes proved the prebuilt static
  archive from `kognitos/pdfium-static` usable: dumpbin-clean
  (system DLLs only). Pinned artifact:
  `pdfium-win-x64-static.tgz` from release `chromium/7809`,
  PDFium **149.0.7809.0**, x64 Windows static, `pdf_is_complete_lib=true`,
  `pdf_enable_v8=false`, `pdf_enable_xfa=false`, `is_component_build=false`.
  SHA-256 (verified on the downloaded tarball):
  `5CA9A715255250A58EE569944ABDB6516C92317F1571E366321780A94E83B6D6`;
  SHA-512 pinned in `vcpkg-overlays/pdfium/portfile.cmake`:
  `314c15d850624f4d20d2bc71ee052d4ed0a76e944246736373647f600f59eb2e03cdbf6d564d00077aaba2256860b2fdd33f61049ef21fbf77ea4acaf254f5bc`.
  The overlay port installs the Release lib into both `lib/` and
  `debug/lib/` (there is no Debug-CRT build; harmless for this
  Release-`/MT`-only preset, documented in the portfile).
- **resvg build method:** pinned upstream tag `v0.51.0` of
  `linebender/resvg` (tarball SHA-512
  `7ce051a0458122ac5cefb6db55faf157f7a03ea47a75635570c3394bb2a9ca96a97976637dc74b7fa6a846f12769281db45ab63e639e0d5f238221066a16617f`),
  built in the overlay portfile with
  `cargo build --release --locked -p resvg-capi --target x86_64-pc-windows-msvc`
  and `RUSTFLAGS="-C target-feature=+crt-static -C panic=abort"`,
  so `resvg.lib` carries the static CRT. Requires a Rust stable
  MSVC toolchain ≥ 1.89 with cargo in `%USERPROFILE%\.cargo\bin`
  (the port locates it there even off `PATH`). The portfile's
  `PATH` handling uses
  `ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:..."` (CMake
  ≥ 4.4 as bundled by vcpkg; the originally attempted
  `path_prepend` op does not exist).

## Spike evidence (Phase 1, summarized)

- PDFium static probe and resvg static probe both dumped clean
  (system DLLs only) when linked `/MT`.
- MuPDF golden dumps (`tests/golden/dumps/*.json`, corpus PDFs/SVGs
  in `tests/golden/`) captured MuPDF char geometry/styles/images
  for: plain (2pp + metadata), multicolumn, rotated (45°/90°),
  embedded-image, scanned-image-only, CJK (ToUnicode-mapped),
  encrypted (user `secret123` / owner `owner123`), and SVG cases
  (text, gradient-mask, transparent, text.svgz).
- PDFium comparison: origins matched MuPDF to ≤0.0001pt, font
  sizes exactly, fill colors exactly, metadata byte-identical;
  tight char boxes differ from MuPDF cell quads (mean ~6pt) —
  loose boxes match cell semantics. Generated-character filtering,
  clockwise-positive char angle, and per-char `GetUnicode` (not
  `GetText`) were all spike-proven.
- resvg: px-unit sizes are dpi-independent; physical units convert
  at the options dpi (72 ⇒ 25.4mm/72pt/1in all measure 72);
  `load_system_fonts` ≈1.5 s (→ process-lifetime singleton);
  premultiplied RGBA8888 render buffer; `.svgz` works from data.

## Per-file changes

- **Phase 2 (wiring):** `vcpkg-overlays/pdfium/` and
  `vcpkg-overlays/resvg/` overlay ports (targets `pdfium` and
  `resvg::resvg`); `CMakePresets.json` gained
  `VCPKG_OVERLAY_PORTS`; `vcpkg.json` gained `pdfium`+`resvg`;
  `CMakeLists.txt` gained `FC_WITH_PDFIUM`/`FC_WITH_RESVG` blocks
  (`FC_HAVE_PDFIUM`/`FC_HAVE_RESVG`) linking FileConverter and
  pdf_smoke. In Phases 3–5 the blocks also gained, respectively,
  ImageWriter, SvgImageParser, and PdfParser sources.
- **Phase 3 (ImageWriter):** `src/renderers/ImageWriter.cpp`
  rewritten MuPDF→PDFium (white-filled BGRA bitmap → Leptonica Pix
  → PNG/JPEG); new shared `src/util/PdfiumInit.hpp`
  (`fc::ensurePdfiumInitialized()`, `std::call_once`); header
  comment updated; CMake gating moved MuPDF→PDFium
  (`FC_RENDERER_SOURCES_MUPDF`→`FC_RENDERER_SOURCES_PDFIUM`).
- **Phase 4 (SvgImageParser):** `src/parsers/SvgImageParser.cpp`
  rewritten MuPDF→resvg (parse from bytes, shared options with
  dpi 72 + system fonts loaded once, premultiplied RGBA flattened
  over white to match previous opaque output); header comment
  updated; CMake: `FC_PARSER_SOURCES_MUPDF`→`FC_PARSER_SOURCES_PDF`
  (PdfParser only) + new `FC_PARSER_SOURCES_RESVG`, gated on
  `TARGET resvg::resvg` (+ leptonica for FileConverter).
- **Phase 5 (PdfParser front-end):** `src/parsers/PdfParser.cpp`
  MuPDF(stext) front-end rewritten onto PDFium text/page APIs
  (generated-char filtering, y-flip coordinate conversion, loose
  char boxes with baseline-frame degenerate expansion, synthesized
  fragments/blocks, recursive page-object image walk with composed
  form matrices and rendered-bitmap preference, scanned-page
  render, `FPDF_GetMetaText` metadata, empty-then-supplied
  password flow preserving the password-protected message).
  Downstream heuristics untouched. One evidence-driven addition:
  bold/italic/family detection also reads the embedded font
  program's OS/2 table (`usWeightClass`, `fsSelection`) via
  `FPDFFont_GetFontData`, because PdfRenderer writes every font as
  `/BaseFont /Font` with `/Flags 4` — PDFium then reports no style
  signals in dictionaries (probed: weight 400 for both faces,
  program weight 700 vs 400). Header comment updated; CMake gating
  moved MuPDF→PDFium.
- **Phase 6 (removal):** `src/gui/MainFrame.cpp` MuPDF
  version-label block replaced by a plain
  `PDFium: static (FC_HAVE_PDFIUM)` log line;
  `tests/pdf_smoke.cpp` migrated (`extractTextWithPdfium`
  validation helper; encrypted fixture now copied from the
  checked-in `tests/fixtures/encrypted_secret123.pdf` —
  SHA-256 `0D8ABE51D74B91240F380A63A71E002BB88F9775021693F79388E105F1676339`,
  563,502 bytes, AES-256 user `secret123`/owner `owner123`,
  content "SecretText 777" — via the pdf_smoke-only
  `FC_ENCRYPTED_FIXTURE_PATH` compile definition);
  `FC_WITH_MUPDF` option/block/var/status deleted from
  `CMakeLists.txt`; `libmupdf` removed from `vcpkg.json`;
  `tools/verify-standalone.ps1` forbidden list gained
  `pdfium`/`resvg` (mupdf kept as a harmless guard);
  repo-root `LICENSES` generated by the new
  `tools/make-licenses.ps1` (27 components); `README.md` updated
  (build command, Rust prerequisite, licenses, limitations);
  `spike/` deleted after moving goldens to `tests/golden/`
  (29 files, 227,395 bytes).

## /FORCE:MULTIPLE status

Kept (Phase 3 finding, re-investigated in Phase 6). The prebuilt
`pdfium.lib` bundles libjpeg-turbo; `dumpbin /symbols` shows its
`jsimd.obj`/`jutils.obj` defining the same 13 `jsimd_*` kernels +
`jpeg_natural_order` as vcpkg `jpeg.lib` (via Leptonica/wx) —
the only duplicates (14 symbols, LNK4006 first-definition-wins;
identical kernels/table in both copies, safe to interpose; JPEG
encode/decode paths are covered by the test suites). No
`llvm-objcopy` is available without a large download in this
environment (absent from the VS2022 install; only a
machine-local Strawberry-Perl GNU objcopy exists, which a
portfile cannot rely on). **Recommendation:** when LLVM tools
become available (VS LLVM component or a vcpkg tool), reprefix
the bundled jpeg symbols in `vcpkg-overlays/pdfium/portfile.cmake`
via `llvm-objcopy --redefine-symbols` and drop
`/FORCE:MULTIPLE` from both targets. The CMake comments at both
flag sites document this in detail.

## Sizes (FileConverter.exe, Release)

- Before (with MuPDF): 70,968,832 bytes.
- After (Phase 6): 36,566,016 bytes (−48%).
- `pdf_smoke.exe`: 69,184,000 → 31,896,064 bytes.

## Phase B3 addendum: direct PDF → PNG/JPEG rendering

B3 (post-migration follow-up) made PDF → PNG/JPEG pixel-faithful:
`ConvertService` now prefers a type-erased registry hook
(`ConverterRegistry::directPdfImageFn`, set in
`RegisterConverters.cpp` under `FC_HAVE_IMAGE_RENDERER` to
`fc::renderPdfDirectToImages` in `ImageWriter.cpp`) for
Pdf→Png/Jpeg jobs and renders the *source* PDF pages directly
with PDFium, bypassing PdfParser→Document→PdfRenderer reflow.
The shared raster core (`rasterizePdfFile`) serves both the temp
PDF (Document path, unchanged) and the direct path; password
semantics mirror PdfParser exactly (`ctx.password` retry after
`FPDF_ERR_PASSWORD`, same "password-protected" error text the GUI
prompt keys on). Page rotation: `FPDF_GetPageWidthF/HeightF`
already return rotation-adjusted dimensions in this PDFium build
(verified on a synthesized /Rotate 90 fixture: width reports 792
for a 612×792 mediabox), so the core passes
`FPDFPage_GetRotation()` through to `FPDF_RenderPageBitmap`
without swapping dimensions — an initially implemented swap was
caught by that fixture and corrected. Verified: the user-reported PDF→PNG conversion is now pixel-identical to a direct PDFium render
(mean|Δ| 0.000, both pages; B2 model path was 22.7/14.9),
2 pages (was 3); encrypted fixture: no/wrong password → clean
password error, user/owner passwords succeed; model paths
(PDF→PDF/Word/Text, XLSX→PNG) unchanged.

## Known limitations (post-migration)

- PDF text underline/strikethrough are not recovered (no PDFium
  per-character equivalent); bold/italic come from font name,
  descriptor flags, and the embedded program's OS/2 weight/
  italic bits.
- Reading order: text blocks first, embedded images after (in
  page-object order) — mixed text+image interleave is approximated.
- XFA forms and JavaScript are unsupported by the parser (pinned
  PDFium built with `pdf_enable_xfa=false`, `pdf_enable_v8=false`).
- Debug configuration would link the Release-CRT overlay libs
  (see pinning note above); the supported preset is Release `/MT`.
- `/FORCE:MULTIPLE` workaround above.

## Open-source readiness (L2)

Pre-publication audit performed before the repo's first push
(user pushes himself; audit created the local `.git` with
`git init` only — no commit, no remote):

- **Secret scan:** gitleaks 8.30.1 (downloaded to Temp, 8.4 MB
  zip) over a publishable-only Temp copy (18.99 MB scanned):
  **no leaks found**. Manual grep sweep (13 patterns over all
  publishable text files): all high-signal patterns
  (private-key headers, `ghp_`, `github_pat_`, `AKIA…`, Bearer,
  Authorization, credential, smtp-mail-password, api-key,
  passwd) at **zero** hits. Remaining hits classified
  INTENTIONAL: `password=` assignments are code identifiers
  (`enriched.password`, `retryJob.password`, test ctx fields);
  all `secret` hits are the public test-fixture passwords
  (`secret123`/`owner123`), fixture identifiers, or a code sample
  inside a third-party license text; `token` hits are
  tokenizer/token variables and prose. No `.pem`/`.key`/`.p12`/
  `.pfx`/`.env` files exist in the publishable tree. **Real
  secrets: none.**
- **Personal-data scrub:** absolute `C:\Users\<user>\…\file_Converter\`
  (and forward-slash variants) prefixes in `docs/*.md` replaced
  with repo-relative paths, remaining `C:\Users\<user>\` with
  `%USERPROFILE%\`: 38 replacements total (phase0: 21, phase1: 9,
  phase2: 6, phase4: 1 path + phase5: 1 personal filename
  genericized). One prose username mention remains in
  `docs/phase0-report.md:14` (historical evidence sentence) —
  left for the maintainer's decision per audit instructions.
  `third_party/` appendix email-domain hits (37, upstream crate
  license texts) were out of scrub scope.
- **Cleanup:** deleted root-level harness build artifacts
  (38 `*.obj` + `vc140.pdb`, 71,549,834 bytes) and the stale
  root `vcpkg_installed/` (empty dirs only; CMakeCache points at
  `build\vcpkg_installed`). `build/` and `.vcpkg/` untouched
  (git-ignored). `.gitignore` gained `vcpkg_installed/`, `*.obj`,
  `*.pdb`, `*.log`, `*.dmp`, `__pycache__/`, `.DS_Store`,
  `Thumbs.db`, `dist/`, `.gitleaks-report.json`.
- **Git dry-run audit** (`git add -A -n`): **144 files** would be
  committed; largest are `assets/tessdata/eng.traineddata`
  (15,400,601 B), `LICENSES` (1,009,544 B),
  `third_party/resvg-cargo-licenses.txt` (711,722 B),
  `tests/fixtures/encrypted_secret123.pdf` (563,502 B), then
  sources/docs. Confirmed absent: `FileConverter.ini`,
  `FileConverter.exe`, `build/`, `.vcpkg/`, `vcpkg_installed/`,
  any `*.log`/`*.dmp`.
- **USER ACTION ITEMS (GitHub repo settings, maintainer to do):**
  enable secret scanning + push protection; enable Dependabot
  alerts and security updates; enable private vulnerability
  reporting (see `SECURITY.md`); add branch protection on
  `main` when ready. CodeQL/CI workflows are deferred — the
  build needs a heavy multi-toolchain setup (MSVC + vcpkg +
  Rust for the resvg port); treat as future work.

## Open-source readiness (L3+L4)

- **L3 icon:** original hand-authored SVG artwork
  (`assets/icon/file-converter.svg`: blue tile, document sheet
  with folded corner, conversion badge with two amber cycle
  arrows — computed tangent geometry, no markers/glyphs;
  `assets/icon/PROVENANCE.txt` states authorship and Apache-2.0
  licensing). `tools/make-icon.py` (stdlib-only; cairosvg →
  resvg-DLL ctypes → resvg-CLI backends; pure-Python PNG
  encoder; deterministic) rendered the 9-size ICO
  (`assets/fileconverter.ico`, backend used here: resvg DLL from
  the spike target tree) and `assets/icon/icon-256.png`. One
  legibility iteration enlarged the badge (r42→48, stroke
  14→17) after the 16px preview showed the arrows nearly
  vanishing. Embedded via `assets/app.rc` (FileConverter only);
  verified by extracting the associated icon from the built exe
  (32px extraction pixel counts identical to the authored
  preview; ICO 256 entry byte-identical to `icon-256.png`).
  The last prose username mention flagged in L2 was scrubbed
  from `docs/phase0-report.md`.
- **L4 release packaging:** `tools/make-release.ps1` builds
  `dist/FileConverter-<version>-win64.zip` (default 1.0.0)
  containing exactly `FileConverter.exe`, `LICENSE`, `LICENSES`,
  `NOTICE`, `README.md` (flat). Verified: zip 22,704,940 bytes;
  extracted exe SHA-256 matches the build output
  (`953D396E…EBCDDD`) — binary redistribution notices travel
  with the exe. README gained the icon header, Releases-zip
  download instructions, and completed license statements
  (LGPL static-link/source note, FTL/BSD elections,
  tessdata + icon provenance).
- **USER ACTION ITEMS (GitHub):** create the repository from
  this tree (`git add`/`commit`/`push` — `.git` is initialized
  locally with **no commits**; the maintainer performs the
  first push), enable secret scanning + push protection,
  Dependabot alerts + security updates, private vulnerability
  reporting (see `SECURITY.md`), branch protection on `main`
  when ready, create the first Release (suggested tag
  `v1.0.0`) attaching `dist/FileConverter-1.0.0-win64.zip`.
  CodeQL/CI workflows remain deferred future work (heavy
  MSVC+vcpkg+Rust toolchain).
