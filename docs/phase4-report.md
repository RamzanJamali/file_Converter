# Phase 4 report — legacy formats

Phase 4 covers legacy (pre-OOXML) document formats. This file starts
with Phase 4A1, the OLE/CFB container parser that later legacy
parsers (starting with Doc in 4A2, not yet implemented) build on.

## Phase 4A1 — OleCompoundFile (CFB read-only parser)

Phase 4A1 adds `src/util/OleCompoundFile.{hpp,cpp}`: a read-only
parser for OLE Compound File Binary (CFB) containers in namespace
`fc`, pure stdlib (no new dependencies). It joins the unconditional
`FC_CORE_SOURCES` list in `CMakeLists.txt`, so it compiles into
`FileConverter`, `core_smoke` and `pdf_smoke`. No `DocParser`/BIFF
code exists yet, and no CFB writer is shipped — the only writer is
the test fixture inside `tests/core_smoke.cpp`.

### API

```cpp
class OleCompoundFile {
public:
    bool open(const std::vector<std::uint8_t>& bytes, std::string& error);
    bool openFile(const std::string& path, std::string& error);
    std::vector<std::string> streamNames() const;
    bool readStream(const std::string& name, std::vector<std::uint8_t>& out,
                    std::string& error) const;
    bool hasStream(const std::string& name) const;
};
```

- `streamNames()` returns all stream entries (storages and the root
  entry excluded) with nested paths joined by `'/'`
  (e.g. `"Storage/Stream"`); root-level streams are plain names.
- `readStream()`/`hasStream()` match case-insensitively (ASCII), as
  a `'/'`-separated path or — when the name contains no `'/'` — as a
  plain leaf stream name. Backslashes in the lookup name are treated
  as `/`. A literal control-character name such as
  `"\x05SummaryInformation"` (a `std::string` holding byte 0x05) is
  matched byte-for-byte, so the later DocParser can address the
  standard property-set streams directly.
- Missing streams fail with `Stream not found: <name>` and leave
  `out` empty. Zero-size streams read as empty even when their
  start sector is `ENDOFCHAIN`.

### CFB features supported

- **Header (512 B)** — signature `D0 CF 11 E0 A1 B1 1A E1`, else
  `Not an OLE compound file (bad signature)`; byte order must be the
  little-endian marker `0xFFFE` (big-endian files are rejected with
  an explicit message, see Limitations); major version 3 or 4;
  sector size `1 << sectorShift` (shift 9 accepted range 9–12, so
  512-byte v3 and 4096-byte v4 sectors both work); mini sector size
  `1 << miniSectorShift` (64 typical); mini-stream cutoff from the
  header (4096 typical); first/number directory, FAT, MiniFAT and
  DIFAT sectors.
- **Sector access** — sector *N* is at file offset
  `(N+1) * sectorSize` (the header occupies the first sector). Every
  offset is bounds-checked with overflow-safe arithmetic against
  the in-memory bytes; out-of-range sectors fail with a
  "Truncated OLE file: sector …" message naming the sector.
- **FAT / DIFAT** — DIFAT entries are collected from the 109-entry
  header array (skipping `FREESECT`), then by following the DIFAT
  sector chain (each DIFAT sector holds `sectorSize/4 − 1` entries
  plus a next-pointer in its last slot). The FAT is built from the
  listed FAT sectors as `u32` arrays. The header FAT/DIFAT counts
  are advisory — the DIFAT chain itself is followed to
  `ENDOFCHAIN` with cycle/step caps.
- **Directory** — entries are read by following the FAT chain from
  the first directory sector (128-byte entries): name length +
  UTF-16LE name decoded to UTF-8 (including surrogate pairs;
  unpaired surrogates become U+FFFD), type byte (0 unknown,
  1 storage, 2 stream, 5 root), left/right/child links
  (`NOSTREAM` = `0xFFFFFFFF`), start sector, and stream size
  (low 32 bits for v3, full 64 bits for v4).
- **Tree walk** — starting at the root entry's child, the
  left/right sibling BST is walked iteratively in-order (explicit
  stack, so a degenerate sibling chain cannot overflow the call
  stack) and storage children are descended recursively to build
  `'/'`-joined stream paths. A visited set rejects cycles.
- **Stream reads** — streams below the header cutoff are read
  through the MiniFAT: the mini stream is the root entry's stream
  read via its regular FAT chain, the MiniFAT is the FAT chain
  starting at the first MiniFAT sector (truncated to the header's
  MiniFAT sector count), and mini sector *i* sits at
  `i * miniSectorSize` inside the mini stream. Streams at or above
  the cutoff (and the root's mini-stream container itself) are read
  via regular FAT chains, truncated to the declared stream size.
- **Chain safety** — every FAT/MiniFAT/DIFAT chain walk uses a
  visited set plus a step cap (FAT length + 1 for FAT chains,
  MiniFAT length + 1 for mini chains, file sector count + 1 for
  the DIFAT chain), so cycles and over-long chains are errors, not
  hangs. A chain that ends before the declared stream size is a
  "Truncated OLE file" error mentioning the stream/sector.

### Limits

- **Read-only.** There is no shipped CFB writer (the writer below
  is test-only fixture code in `tests/core_smoke.cpp`).
- **Little-endian only.** Big-endian (`0xFEFF`) files are rejected.
- **File size cap 512 MiB**: inputs larger than that fail with
  `OLE file too large` (in both `open()` and `openFile()`), and a
  declared stream size over 512 MiB fails in `readStream()`.
- At most **10000 directory entries**, tree **depth 32**; anything
  beyond is a corrupt-file error.
- Case-insensitive matching folds **ASCII only**; non-ASCII
  (UTF-8) name bytes compare exactly.
- Parsing is whole-file/in-memory (the file bytes plus parsed
  FAT/MiniFAT/mini-stream tables are retained), consistent with
  the existing `ZipReader` util.

### Test fixture writer (`tests/core_smoke.cpp`, test-only)

`makeTestCfb(streams)` in the test's anonymous namespace builds a
minimal valid **CFB v3** file (512-byte sectors, 64-byte mini
sectors, 4096 cutoff) holding the given `(name, bytes)` streams in
order:

- Sector layout: `[mini stream container][MiniFAT sector(s)]
  [regular-stream sectors][FAT sector(s)][DIFAT sectors, only when
  more than 109 FAT sectors are needed][directory sector(s)]`,
  with the header counted as the preceding sector, so the file is
  `(totalSectors + 1) * 512` bytes, zero-filled to sector
  alignment. FAT/DIFAT sector counts are fixed-point iterated
  against the total sector count.
- Small streams (< 4096 bytes) are packed into the mini stream at
  64-byte mini-sector boundaries (zero-padded) with consecutive
  MiniFAT chains (`i -> i+1`, last entry `ENDOFCHAIN`; unused
  MiniFAT entries `FREESECT`). Large streams get consecutive
  regular FAT chains. FAT sectors self-mark `FATSECT`
  (`0xFFFFFFFD`) and DIFAT sectors `DIFSECT` (`0xFFFFFFFC`).
- Directory entry 0 is the root (`Root Entry`, type 5; its start
  sector/size describe the mini-stream container, or `ENDOFCHAIN`/0
  when there are no mini streams). Stream entries 1..N follow in
  the given order (type 2; empty streams get start `ENDOFCHAIN`
  with size 0), forming a degenerate sibling BST: `root.child` is
  entry 1 and each entry's right link points at the next entry
  (left = `NOSTREAM`) — readers must handle this shape.
- Header: signature, zero CLSID, minor `0x003E`, major 3, byte
  order `0xFFFE`, shifts 9/6, zero directory-sector count (v3),
  FAT/MiniFAT/DIFAT counts and first-sector fields, 4096 cutoff,
  and the first ≤109 FAT sector ids in the header DIFAT array
  (rest `FREESECT`, or chained DIFAT sectors when needed).

For the Phase 4A1 test streams the fixture is 8192 bytes
(15 sectors + header): sector 0 = mini-stream container
(128 bytes: the 17-byte summary stream in mini sector 0 and the
10-byte `Small` stream in mini sector 1), sector 1 = MiniFAT,
sectors 2–11 = the 5000-byte `WordDocument` regular chain,
sector 12 = FAT, sectors 13–14 = directory (5 entries).

### Tests (Phase 4A1 additions, +31 checks)

`tests/core_smoke.cpp` (unconditional, no guard) builds streams
`WordDocument` (5000 bytes, byte `i % 251` — regular FAT path),
`"\x05SummaryInformation"` (`"summary-props-123"` — mini path),
`Small` (`"hello mini"` — mini path) and `Empty` (0 bytes — empty
stream with `ENDOFCHAIN` start), writes the fixture to a temp
file, and checks:

- the fixture is non-empty and 512-aligned; `openFile()` succeeds;
  `streamNames()` contains all four names (including the
  `\x05`-prefixed one);
- `readStream()` round-trips all four streams byte-for-byte
  (regular, both mini streams, and the empty stream);
- case-insensitive lookup (`"worddocument"` reads,
  `hasStream("WORDDOCUMENT")` and `hasStream("\x05summaryinformation")`
  are true, `hasStream("NoSuchStream")` is false);
- a missing stream fails and the error contains the requested name;
- direct `open()` from memory bytes works (`hasStream("Small")`);
- corrupt variants fail: bad signature (error mentions
  "bad signature"), a fixture truncated to 1000 bytes (open or
  read fails), and an empty input.

The primary temp file is deleted afterwards; a copy is
**preserved** at `%TEMP%\fc_cfb_fixture.bin` (path printed by the
test) solely for the independent olefile validation below.

### Independent validation with olefile

The reader tests above are self-consistent (test writer + test
reader), so the fixture was additionally validated with the
independent Python `olefile` reader:

- `python --version` → **Python 3.11.9**;
  `python -m pip install --user olefile` → **olefile 0.47**
  installed successfully (one attempt).
- A throwaway script in the OS temp directory (not in the repo)
  opens `%TEMP%\fc_cfb_fixture.bin` with `olefile.OleFileIO`,
  lists the streams and reads each one back, asserting the exact
  expected bytes (5000-byte `i % 251` pattern, summary/Small
  contents, empty stream). Output:

  ```
  fixture: %USERPROFILE%\AppData\Local\Temp\fc_cfb_fixture.bin exists: True size: 8192
  listdir: [['\x05SummaryInformation'], ['Empty'], ['Small'], ['WordDocument']]
  stream: ['\x05SummaryInformation'] len: 17 head: b'summary-props-123'
  stream: ['Empty'] len: 0 head: b''
  stream: ['Small'] len: 10 head: b'hello mini'
  stream: ['WordDocument'] len: 5000 head: b'\x00\x01\x02\x03...'
  OLEFILE VALIDATION PASS
  ```

  So the test-side writer produces a spec-valid CFB file that an
  independent reader accepts, which also backs the reader tests
  (our reader is exercised against a fixture an independent
  implementation reads identically). Remaining risk, documented:
  no real-world `.doc`/`.xls` sample is parsed yet in 4A1 —
  real-file coverage starts with the DocParser in 4A2, and the
  v4 (4096-byte sector) / chained-DIFAT paths are implemented and
  bounds-checked but exercised only by construction, not by a
  fixture (the test writer emits v3 with header-only DIFAT).

### Verification (Phase 4A1)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(status line shows every `FC_HAVE_*=ON`):

- `core_smoke`: **476 checks, 0 failures PASS** (was 445; +31)
- `pdf_smoke`: **171/171 PASS** (unchanged)
- GUI smoke: `FileConverter.exe` started, alive + responding after
  3 s (`MainWindowTitle=File Converter`), closed cleanly via
  `CloseMainWindow` (exit code 0)
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32,
  GDI32, WS2_32, XmlLite, bcrypt, CRYPT32, Secur32, IPHLPAPI,
  KERNEL32, WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32,
  MSIMG32, gdiplus, WSOCK32) — static linking intact, no vcpkg DLLs
- Sizes: `FileConverter.exe` 63.79 MB (66 893 312 bytes),
  `core_smoke.exe` 3.24 MB (3 395 584 bytes),
  `pdf_smoke.exe` 59.35 MB (62 230 016 bytes)

### Files changed (Phase 4A1)

- `src/util/OleCompoundFile.hpp` (new), `src/util/OleCompoundFile.cpp` (new)
- `CMakeLists.txt` — `OleCompoundFile.cpp` joins the unconditional
  `FC_CORE_SOURCES` (pure stdlib, no new dependencies)
- `tests/core_smoke.cpp` — test-only `makeTestCfb` writer fixture +
  Phase 4A1 test block (+31 checks, unconditional)
- `docs/phase4-report.md` (this file, new)

No git commit was made (per task constraints).

## Phase 4A2 — DocParser (legacy Word .doc)

Phase 4A2 adds `src/parsers/DocParser.{hpp,cpp}` (`DocParser : IParser`,
`Format::Doc`, pure stdlib + `OleCompoundFile` + `TextDecode`), joins
the unconditional `FC_PARSER_SOURCES` list in `CMakeLists.txt`, and is
registered unconditionally in `RegisterConverters.cpp`. It extracts
text from the OLE container only: the FIB in the `WordDocument`
stream locates the CLX piece table, pieces decode to one CP-indexed
character story, and a small tokenizer builds paragraphs, basic
tables (from the `0x07` cell markers), page-break sections, the
section-0 odd header story (via `PlcfHdd`, when valid), and
SummaryInformation title/author.

**FKP character/paragraph formatting is explicitly deferred — no
FKP/CHPX/PAPX/SPRM/style code exists in `src/`** (verified by grep).
The researched outline for a follow-up phase is at the end of this
section.

### Spec verification (MS-DOC, fetched 2026-12-14)

Layouts were derived from the Microsoft Learn [MS-DOC] pages (section
names): **Fib**, **FibBase**, **FibRgLw97**, **FibRgFcLcb97**,
**1Table Stream or 0Table Stream**, **Clx**, **Prc**/**PrcData**,
**Pcdt**, **PLC**, **PlcPcd**, **Pcd**, **FcCompressed**,
**Retrieving Text**, **Main Document** (§2.3.1), **Footnotes**
(§2.3.2), **Headers** (§2.3.3), **Plcfhdd**; metadata from [MS-OLEPS]
**PropertySetStream** and **SummaryInformation** (§2.25.1). The
task's anchor hypotheses were checked against the spec *and* against
three real POI Word97 files (below); where they disagreed, the spec
(and the real files) won — deviations are listed after the table.

| Field | Verified offset | Source |
|---|---|---|
| `wIdent` (u16, `0xA5EC`) | `@0` | FibBase |
| `nFib` (u16) | `@2` | FibBase |
| `flags` (u16) | `@10` — bit2 `fComplex`, bit8 `fEncrypted`, bit9 `fWhichTblStm` | FibBase |
| `csw` (u16, `0x000E`) | `@32` | Fib |
| `fibRgW` (28 B) | `@34` | Fib |
| `cslw` (u16, `0x0016`) | `@62` | Fib |
| `fibRgLw97` (22×u32) | `@64`: `cbMac` idx0 `@64`, `ccpText` idx3 `@76`, `ccpFtn` idx4 `@80`, `ccpHdd` idx5 `@84`, `ccpAtn` idx7 `@92`, `ccpEdn` idx8 `@96` | FibRgLw97 |
| `cbRgFcLcb` (u16) | `@152` | Fib |
| `fibRgFcLcbBlob` | `@154`, u32 `fc`/`lcb` pairs | Fib |
| `fcPlcfHdd`/`lcbPlcfHdd` (pair idx22/23) | `@242`/`@246` | FibRgFcLcb97 |
| `fcClx`/`lcbClx` (pair idx66/67) | `@418`/`@422` | FibRgFcLcb97 |
| Table stream name | `fWhichTblStm=1` → `1Table`, else `0Table`; `fcClx` is an offset **in the Table stream** | 1Table/0Table Stream |

Superseded task anchors: "FibRgLw @60 / ccpText @72" omitted the
`csw`/`cslw` count fields (real files: `csw@32=0x0E`, `cslw@62=0x16`,
plausible `ccpText` only at `@76`; at `@72` the value is garbage,
e.g. 102606 with `ccpFtn` showing the true 138). "FibRgFcLcb @536 /
fcClx @1064" is likewise wrong: at `@418` the three real files give
sane `fcClx`/`lcbClx` (e.g. SampleDoc `fc=5214, lcb=21` with a valid
CLX there), at `@1064` garbage (`fc=333185024, lcb=0`).

Deviations from the task text, with evidence:

- **FIB offsets are the spec offsets above**, not the task anchors.
- **CLX lives in the Table stream** (per `fWhichTblStm`), not in
  `WordDocument`. The parser reads the selected table stream, falls
  back to the other table stream if the selected one is absent, and
  only then (documented leniency) to `WordDocument` at `fcClx`. The
  synthetic fixture therefore carries a `0Table` stream (CLX copy at
  1024 there too); real files require this.
- **`fComplex` is not gated on.** FibBase defines bit2 as "last save
  was an incremental save", and all three real POI files have
  `fComplex=0` *with* a valid CLX. A missing CLX (`lcbClx==0` or no
  `Pcdt`) is instead rejected with `Non-complex .doc layout not
  supported`. The synthetic fixture sets the bit anyway (`0x1004` =
  fComplex + fExtChar).
- **`nFib` support is widened** to the spec's Fib table
  (`0x00C1/0x00D9/0x0101/0x010C/0x0112`): `fcClx` is blob field idx66
  at the same offset for every listed version, so one code path
  serves all; other values get a clear error. `cbRgFcLcb` is only
  required to cover idx67 (≥68), not to equal the per-version table
  value — SampleDoc.doc has `nFib=0x00C1` but `cbRgFcLcb=0xB7`.
- **SummaryInformation follows [MS-OLEPS]**, not the task shorthand:
  the section list (`FMTID`+offset pairs) is in the 28-byte stream
  header area; each section starts with `Size`+`NumProperties`.
  `VT_LPWSTR` is **31** (`0x1F`), `VT_LPSTR` is **30**. A numeric
  type-2 value under pid 2/4 is also accepted leniently as
  length-prefixed UTF-16 (harmless: never legitimate there).

Encrypted documents (`fEncrypted`, flags bit8) are rejected with
`Encrypted .doc not supported`. Word95/Word6-era files (different
`nFib`/layout) are rejected by the `nFib` check.

### CLX / piece rules implemented

- **Clx** ([MS-DOC] Clx): zero or more `Prc` entries then one `Pcdt`.
  `Prc` = `0x01` + `cbGrpprl` u16 + that many bytes (skipped).
  Unknown entry types are an error. No `Pcdt` → error (above).
- **Pcdt**: `0x02` + `lcb` u32 + `PlcPcd`. **PLC** formula:
  `n = (lcb − 4) / 12` Pcds must be whole; `PlcPcd` =
  `aCP[n+1]` u32s followed by `aPcd[n]` 8-byte Pcds. `aCP` must start
  at 0 and strictly ascend (errors name the piece index).
- **Pcd** = flags u16 (ignored) + `fc` u32 + `prm` u16 (ignored in
  v1; it is part of the deferred FKP work). **FcCompressed**: bits
  0–29 are `fc`, bit30 `fCompressed`, bit31 `r1` (ignored).
  Uncompressed: text is UTF-16LE at byte offset `fc`, 2 bytes/CP.
  Compressed: text is 1 byte/CP at byte offset `fc/2` (`fc` must be
  even), decoded CP1252 via `TextDecode`'s
  `windows1252CodePoint` (note: the spec's FcCompressed special-byte
  table maps 0x82–0x9F mostly as CP1252 but omits e.g. 0x80; v1
  follows the task/helper choice of full CP1252). Encoding used by
  the fixture: `(byteOff << 1) | 0x40000000`.
- All piece ranges are bounds-checked against the smaller of the
  `WordDocument` stream size and `cbMac` (when `0 < cbMac < size`),
  with errors naming the piece. Uncompressed pieces store raw
  UTF-16 units (one `char32_t` per CP, surrogates unresolved);
  surrogate pairs are combined (unpaired → U+FFFD) in the
  tokenizer. Cancel is checked every 4096 CPs while decoding and
  tokenizing; progress is reported at completion.
- Story order ([MS-DOC] §2.3.1–2.3.3, PlcPcd `aCP` note): main
  (`ccpText` at CP 0), footnote (`ccpFtn`), header (`ccpHdd`),
  comment (`ccpAtn`), endnote (`ccpEdn`), textbox, header-textbox —
  plus one extra guard CP after the last story when any non-main
  story is present (hence PlcPcd's last CP = sum+1 in that case).
  The main story is truncated to `ccpText` CPs; a short story is
  tolerated unless `ccpText > 0` and nothing decoded (error).

### Tokenizer / table algorithm

One `char32_t` per CP over the main range. `0x0D` paragraph end,
`0x07` cell marker, `0x0C` page break, `0x0B` → `'\n'` in the
paragraph, `0x09` → `'\t'`, other C0/DEL dropped. Paragraphs are a
single default-styled run (font `""`, 11 pt, heading level 0);
empty paragraphs are preserved.

Table state machine (exactly the v1 rules): `cellParas` accumulates
`0x0D`-terminated segments inside a cell; `0x07` with pending
paragraph/cell text pushes a cell; `0x07` with nothing pending but
cells in the current row closes the row; a normal `0x0D` with
completed rows pending (and no cell pending) flushes the `Table`
block first; `0x0C` completes any pending cell/row, flushes the
table, then the pending paragraph, then starts a new section
cloning the current (default A4) page setup; at EOF completed rows
flush as a table and an unclosed row becomes a paragraph joined
with `" | "`. Known v1 limits of this lookahead-free machine: a
multi-paragraph *first* cell (`p1\rp2\x07` with nothing pending)
flushes `p1` as a normal paragraph, and an empty cell mid-row is
indistinguishable from a row end.

### Headers, footnotes, metadata

Headers are extracted only through a valid **PlcfHdd** (CP-only PLC
in the Table stream, pair idx22/23; CPs relative to the header
document): story 7 (after 6 separator stories, = section 0 odd
header per §2.3.3) is tokenized into `sections[0].header` with its
trailing guard paragraph mark dropped. Any doubt (no PlcfHdd,
`ccpHdd==0`, out-of-range CPs) skips headers entirely. Footnotes,
comments, endnotes, and textboxes are always skipped in v1.
Title/author come from `\x05SummaryInformation` pids 2/4
(`VT_LPSTR` CP1252 / `VT_LPWSTR` UTF-16LE); every failure degrades
to empty metadata, and an empty title falls back to the file stem
(same convention as DocxParser).

### FKP deferral — rationale and researched follow-up outline

Deferred because formatting needs a second, independent subsystem
(bin tables → 512-byte FKP pages → CHPX/PAPX property runs → style
hierarchy) on top of the piece table, with its own corrupt-input
surface (variable-length SPRM operands, FC↔CP conversion across
compressed/uncompressed pieces). Text/table/page-break extraction
is independently useful and testable now; FKP gets its own phase
with dedicated fixtures. Research summary (no code):

- **Bin tables**: `PlcBteChpx` (`fcPlcfBteChpx` pair idx24/25) and
  `PlcBtePapx` (idx26/27) in the Table stream map FC ranges to page
  numbers; FKP page *pn* lives at `pn*512` in the `WordDocument`
  stream ([MS-DOC] Direct Character Formatting steps 2–3, Direct
  Paragraph Formatting).
- **ChpxFkp**: 512 B, `crun` in the last byte (≤ `0x65`);
  `rgfc[crun+1]` FC boundaries, then `rgb[crun]` bytes whose
  ×2 values offset to `Chpx` records (0 = none). A `Chpx` is
  `cbGrpprl` u16 + `GrpPrl` (array of `Prl` = sprm u16 + operand).
- **PapxFkp**: 512 B, `cpara` in the last byte (≤ `0x1D`);
  `rgfc[cpara+1]`, then `rgbx` of 13-byte `BxPap` entries pointing
  to `PapxInFkp` (istd style index + grpprl sprms) per paragraph /
  table-row end.
- **Sprm codes** (sgc=2 character properties, verified): bold
  `sprmCFBold 0x0835`, italic `sprmCFItalic 0x0836`, strike
  `0x0837`, underline `sprmCKul 0x2A3E`, color `sprmCIco 0x2A42` /
  `sprmCCv 0x6870` (COLORREF), size `sprmCHps 0x4A43` (half-points),
  font `sprmCRgFtc0 0x4A4F` (index into the `SttbfFfn` font table),
  char style `sprmCIstd 0x4A30`. Paragraph sprms (in PAPX) carry
  alignment/spacing/list properties; the PAPX `istd` selects the
  paragraph style (→ heading levels). `Pcd.prm` overlays extra
  sprms (Direct Character Formatting step 6).
- Follow-up must also parse the style sheet (STSH/Stdf hierarchy)
  to resolve `istd` chains before direct formatting is applied
  ([MS-DOC] §2.4.6.6 Determining Formatting Properties).

### Limitations (v1)

No formatting runs or styles (single default run per paragraph);
default A4 page setup for every section (section properties in
`PlcfSed`/PAPX not read); footnotes/comments/endnotes/textboxes
dropped; headers only via PlcfHdd story 7 of section 0; non-complex
(CLX-less), encrypted, and Word95/Word6 layouts rejected; tables
are marker-reconstructed (no column widths, merges, or shading).

### Tests (Phase 4A2 additions, +34 checks)

Synthetic fixture (`tests/core_smoke.cpp`, reusing the Phase 4A1
`makeTestCfb` writer): 8192-byte `WordDocument` with FIB at the spec
offsets above (`wIdent`, `nFib 0xC1`, flags `0x1004`, `cbMac=8192`,
`ccpText`=main story length, `ccpHdd=9`, `fcClx=1024`,
`cbRgFcLcb=0x5D`), CLX at 1024 in `0Table` (one `RgPrc` skip entry,
then `Pcdt`), story `Hello Para\rWörld\rAlpha\x07"42"\x07\x07Beta\x07"7"\x07\x07AfterBreak\x0cTailPara\r`
(ö = U+00F6) split at the first `0x0D`: piece 1 uncompressed
UTF-16LE at 2048, piece 2 compressed CP1252 at 3072 (all ≤ 0xFF
checked), followed by the header story `HdrText\r\r` + trailing
guard CP so `aCP = {0, K, total}` with total = ccpText+ccpHdd+1.
`PlcfHdd` (14 CPs at table offset 512) makes story 7 the header.
`SummaryInformation` built per [MS-OLEPS] (header + FMTID pair +
section, pid2/pid4 `VT_LPWSTR` "Doc Title"/"Doc Author").
Checks: parse ok, `Format::Doc`, title/author match, "Hello Para"
paragraph exists, plainText contains `W`+UTF-8 `C3 B6`+`rld`,
Table block 2×2 (Alpha/42/Beta/7), ≥2 sections, "AfterBreak"
paragraph exists, "TailPara" in section 1, "HdrText" in
section 0 header, registry `canConvert(Doc, Text)`. Corrupt: CFB
without `WordDocument` → `!ok` with "Not a Word document" in the
error; garbage bytes → `!ok`.

**Real sample**: `tests/fixtures/real_sample.doc` is Apache POI's
`SampleDoc.doc`, unmodified, from
`https://raw.githubusercontent.com/apache/poi/trunk/test-data/document/SampleDoc.doc`
(Apache License 2.0, Apache POI `legal/LICENSE`), 27136 bytes,
SHA-256 `717585C0A88F20862C86220163DD03DA87CD743970354C6B29ADD32725F2E833`
(< 256 KB, so committed as a fixture). Two further candidates
(`simple.doc`, `simple-table.doc`, same repo/license) were
downloaded for the FIB verification above but not kept. The test
locates the fixture by walking up from the working directory; if
absent it prints SKIP and passes. On the real file: parse ok,
plainText > 100 chars (full text is 138 CPs), title "Test
Document" / author "Nick Burch" from its real SummaryInformation,
and the test prints:

```
real_sample.doc first160: I am a test document
This is page 1
I am Calibri (Body) in font size 11
This is page two
It’s Arial Black in 16 point
It’s also in blue
```

(the `\x0c` page break yields a second section whose leading
empty paragraph does not appear in plainText).

### Verification (Phase 4A2)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(status line shows every `FC_HAVE_*=ON`), clean build:

- `core_smoke`: **510 checks, 0 failures PASS** (was 476; +34),
  verified from both the source root and `build\` (fixture walk-up)
- `pdf_smoke`: **171/171 PASS** (unchanged)
- GUI smoke: `FileConverter.exe` started, alive + responding after
  3 s (`MainWindowTitle=File Converter`), closed cleanly via
  `CloseMainWindow` (exit code 0)
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32,
  GDI32, WS2_32, XmlLite, bcrypt, CRYPT32, Secur32, IPHLPAPI,
  KERNEL32, WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32,
  MSIMG32, gdiplus, WSOCK32) — static linking intact
- Sizes: `FileConverter.exe` 63.85 MB (66 951 168 bytes),
  `core_smoke.exe` 3.28 MB (3 441 664 bytes),
  `pdf_smoke.exe` 59.40 MB (62 287 872 bytes)

### Files changed (Phase 4A2)

- `src/parsers/DocParser.hpp` (new), `src/parsers/DocParser.cpp` (new)
- `CMakeLists.txt` — `DocParser.cpp` joins the unconditional
  `FC_PARSER_SOURCES` base list
- `src/core/RegisterConverters.cpp` — unconditional DocParser registration
- `tests/core_smoke.cpp` — synthetic .doc fixture + Phase 4A2 checks (+34)
- `tests/fixtures/real_sample.doc` (new, Apache POI SampleDoc.doc, Apache-2.0)
- `docs/phase4-report.md` (this section)

No git commit was made (per task constraints).

## Phase 4B — XlsParser (legacy Excel .xls, BIFF8)

Phase 4B adds `src/parsers/XlsParser.{hpp,cpp}` (`XlsParser : IParser`,
`Format::Xls`, pure stdlib + `OleCompoundFile` + `TextDecode` +
`ExcelNumberFormat`), joins the unconditional `FC_PARSER_SOURCES`
list in `CMakeLists.txt` (with `ExcelNumberFormat.cpp`, previously
compiled only alongside the pugixml-gated XlsxParser, moved into the
same unconditional base list so XlsParser links in minimal builds),
and is registered unconditionally in `RegisterConverters.cpp`. One
Section + one Table per worksheet in BoundSheet order, mirroring
XlsxParser's grid model (hidden rows/columns compressed out, merges
omit covered cells, `hasHeaderRow=false`, column widths via the
7px MDW formula `pt = (chars*7 + 5) * 0.75`). Cell text is the
formatted display text: numeric/RK/MULRK values go through
`formatExcelNumber(value, xf.numFmtId, customFormats, date1904)`,
booleans render `TRUE`/`FALSE`, formula errors use the standard
error-code table, and SST/RSTRING rich runs override the cell XF
font per run.

### Spec verification (MS-XLS, fetched 2026-12-14)

Layouts were derived from the Microsoft Learn [MS-XLS] pages **XF**,
**CellXF**, **StyleXF**, **Font**, **FontIndex**, **XFIndex**, **Icv**,
**SST**, **XLUnicodeRichExtendedString**, **Continue**, **RkNumber**,
**Row**, **ColInfo**, **BoundSheet8**, **BOF**, and cross-checked
against Apache POI's `SampleSS.xls` (below), xlrd 2.0.2's
`formatting.py`/`book.py`/`sheet.py`, xlwt's `BIFFRecords.py`, POI's
`PrintSetupRecord.java`, and LibreOffice's `xlpage.hxx`/`xepage.cxx`.
Where the task anchors disagreed with the spec and the real files,
the spec (and the real files) won:

| Item | Verified layout | Task anchor outcome |
|---|---|---|
| FONT (0x0031) | `dyHeight` u16 @0, grbit u16 @2, icv u16 @4, bls u16 @6, sss u16 @8, uls u8 @10, family u8 @11, charset u8 @12, unused u8 @13, name ShortXLUnicodeString @14 (`cch` u8, flags u8, chars; SampleSS: flag 1) | Offsets confirmed, incl. the @13 unused byte the anchor omitted. Bold is **not** a spec grbit bit (bit0 is `unused1`; bold = `bls` 700) — but POI/xlrd writers set bit0 for bold fonts (SampleSS fonts 5–8: grbit 1, bls 700), so bold = `bls>=700 \|\| grbit&1`; italic bit1, strike bit3 as anchored. Underline = `uls!=0 \|\| grbit&4` (xlrd's underlined bit; spec's `unused2` must be 1 when `uls>0`) |
| FontIndex | ifnt < 4: zero-based; ifnt > 4: one-based; **ifnt 4 does not exist** (MS-XLS FontIndex) | Not in the anchor. Implemented xlrd-style: a dummy font occupies slot 4 when the 5th FONT arrives, so ifnt indexes the fonts vector directly (guarded in `styleForFontIndex`) |
| XF (0x00E0, 20 B) | ifnt u16 @0, ifmt u16 @2, option word @4 (`fLocked` bit0, `fHidden` bit1, **`fStyle` bit2**, `f123Prefix` bit3, `ixfParent` bits4–15), `alc` = byte @6 bits0–2, then CellXF/StyleXF Data: u32 @14 (`fls` bits26–31), u16 @18 (`icvFore` bits0–6, `icvBack` bits7–13) | fStyle position confirmed. Fill fields are **bit-packed**, not two u16s as anchored. Style/cell XFs are collected separately, but see the next row |
| Cell ixfe | **Zero-based index into ALL XF records** (MS-XLS XFIndex: "index of a XF record in the collection"; first 16 are built-in styles/default, then user styles, then cell XFs) | **Anchor superseded.** SampleSS.xls has 64 XF records but only 3 cell XFs (indices 15, 62, 63), and its cells carry ixfe 15/62/63 — cell-list indexing would be out of range and lose the red/bold-blue styles (the real-sample test asserts both). Style-XF inheritance (`ixfParent`/`fAtr*`) is **not** resolved in v1: the cell XF's own fields are used directly (documented limitation) |
| SST string flags | XLUnicodeRichExtendedString: `cch` u16, flags u8 (**fHighByte bit0, fExtSt bit2, fRichSt bit3**), optional `cRun` u16, optional `cbExtRst` i32, chars, FormatRun[`cRun`] (**ich u16, ifnt u16** — no reserved/formatId), ExtRst[`cbExtRst`] | Anchor's bit3/bit4 assignment superseded by the spec page + xlrd (`options & 0x08` rich, `& 0x04` phonetic). Fixture rich string uses flags 0x09 |
| SST CONTINUE | State machine in `SegReader` (below) | Anchor's two rules confirmed and completed (see rules list) |
| RK (0x027E) | fX100 bit0, fInt bit1, `num` bits2–31: signed `>>2` when fInt, else top 30 bits of an IEEE754 double (`(rk & ~3) << 32`); fX100 divides by 100 (MS-XLS RkNumber) | Confirmed as anchored |
| ROW (0x0208) | rw u16 @0 … flags byte @12: `fDyZero` (hidden) = **bit5** (0x20), `fCollapsed` bit4, `fUnsynced` bit6, `fGhostDirty` bit7 | Anchor's bit5 guess confirmed |
| COLINFO (0x007D) | colFirst u16 @0, colLast u16 @2, width u16 @4 (1/256 char), ixfe u16 @6, flags u16 @8 (`fHidden` bit0, `fUserSet` bit1, `fBestFit` bit2, outline bits8+) | Confirmed; "custom width" = `fUserSet` bit |
| BOF (0x0809) | `vers` u16 @0 (0x0600 BIFF8), `dt` u16 @2 (0x0005 globals, 0x0010 worksheet), build/year u16s, flags u32, lowestVer u32 = **16 bytes** (SampleSS globals and sheets are 16) | Anchor's 20-byte payload with reserved4 superseded; parser accepts any length ≥ 2 for the version/type reads |
| BOUNDSHEET8 (0x0085) | `lbPlyPos` u32 @0, `hsState` u8 @4 (0 visible, 1 hidden, 2 very hidden), `dt` u8 @5 (0 worksheet, 1 macro, 2 chart), name ShortXLUnicodeString @6 | Confirmed. All sheets are parsed in order, hidden ones included (decision); chart/macro sheets simply yield empty sections |
| Icv colors | 0x0000–0x0007 built-in constants (black, white, red, green, blue, yellow, magenta, cyan); 0x0008–0x003F palette (`rgColor[icv-8]`, or the default palette); 0x40 default foreground (window text → black), 0x41 default background (→ white), 0x7FFF automatic (→ black) (MS-XLS Icv table, 64 values listed) | Anchor hedges resolved from the Icv page. The default BIFF palette coincides with ECMA indices 8–63 of XlsxParser's `kIndexedPalette` (e.g. icv 0x28 = (0,204,255) = ECMA[40]), so the same 64-entry array is copied with a keep-in-sync comment; values 0–7 also coincide. PALETTE (0x0092): `ccEntries` u16 @0, then (r,g,b,reserved) — entry *i* overrides icv 8+*i* (xlrd `handle_palette`); fonts are converted to styles only after the globals pass so a late PALETTE is honored |
| PAGESETUP (0x00A1) | 34 bytes `<8H2dH`: paperSize, scale, pageStart, fitWidth, fitHeight, **options u16 @10 (bit1 = portrait 0x0002, bit6 = no-orientation 0x0040)**, hres, vres, headerMargin, footerMargin (doubles), copies (POI PrintSetupRecord field order; LibreOffice `EXC_SETUP_PORTRAIT = 0x0002`; xlwt `SetupPageRecord`) | Anchor's "0 portrait, 1 landscape u16" superseded. Note POI's Java field is *named* `landscape` for 0x02, but LibreOffice, xlwt and the MS-XLS grbit order (`fPortrait` after `fLeftToRight`) all read bit1 as portrait; SampleSS sheet 1 (options 2, the default sheet) is portrait under this reading. Landscape = bit1 clear **and** bit6 clear; paper 1/5/8/9 mirror XlsxParser (Letter/Legal/A3/A4), 0/unknown keeps the A4 default |
| Margins | **Two** forms supported: Margin (0x00B6, doubles L/R/T/B at @0/@8/@16/@24, header/footer ignored) **and** the separate Left/Right/Top/BottomMargin records 0x0026–0x0029 (one double each) | SampleSS uses the separate records (left/right 0.7in, top/bottom 0.75in); LibreOffice and POI write those too, Excel writes 0x00B6. Both are read; inches → pt ×72 |
| DEFCOLWIDTH (0x0055) | u16 width in 1/256-char units (SampleSS: 0x0800 = 8 chars); fallback 10 chars when absent (anchor) | Used only for non-custom columns when some column is custom |
| Horizontal alignment | HorizAlign: 0 general, 1 left, 2 center, 3 right, 4 fill, 5 justify, 6 center-across, 7 distributed | Mapped 0/1/6 → Left (6 documented, mirrors XlsxParser's centerContinuous), 2 → Center, 3 → Right, 4/5/7 → Justify |
| Hyperlink (0x01B8) | CellRange prefix: rwFirst, rwLast, colFirst, colLast (u16s @0) | **Basic form implemented** (the anchor allowed either): covered cells get underline + color 0563C1 (same as XlsxParser); the target URL string/GUID tail is not parsed |
| FORMULA (0x0006) result | result8 @6; `result[6..7] == FF FF` marks non-numeric: type `result[0]` 0 = string (STRING 0x0207 follows), 1 = bool (`result[2]`), 2 = error code (`result[2]`, map anchored); otherwise the double itself | Confirmed; booleans/errors read `result[2]` = payload @8. Cached results only — formula tokens are never evaluated. A pending-string coord mechanism fills the cell when STRING arrives; STRING/LABEL/RSTRING also gather any following CONTINUE records |

Record-stream handling: the whole Workbook stream is split into
bounds-checked records first (`Corrupt .xls record at offset N` on
truncation, tolerating only all-zero trailing padding), then the
globals substream (up to the first EOF) and each sheet substream (at
its BoundSheet offset, which must land exactly on a BOF record) are
processed by index, which makes CONTINUE gathering exact. The stream
is "Workbook", else the BIFF5-era "Book" (attempted with BIFF8
layouts, see Limitations), else
`Not an Excel .xls (missing Workbook stream)`. BOF version 0x0600 is
expected; 0x0500 (BIFF5) is attempted with a note here; anything else
errors. A FILEPASS record (encrypted workbook) errors with
`Encrypted .xls not supported`.

### SST CONTINUE state machine

`SegReader` walks the SST payload plus its CONTINUE payloads as
segments, tracking the current string's remaining characters and
char size (1-byte compressed / 2-byte UTF-16), rich-run and
phonetic-byte counts:

- **Split mid-character** (one byte of a 2-byte char consumed): the
  next segment has **no** options byte — its first byte completes
  the character. (Legacy BIFF8 behavior; the fixture encodes exactly
  this and the LONG check below fails without it.)
- **Split at a character boundary inside char data** (including
  right after the string header): the next segment's first byte is a
  fresh options byte; bit0 sets the char size for the remainder
  (compressedness may change mid-string). MS-XLS
  XLUnicodeRichExtendedString requires this form and forbids
  mid-char breaks for `fHighByte` strings in current writers, so
  real Excel files take this path.
- **Splits in non-char data** (string header fields, formatting
  runs, phonetic bytes, or exactly between strings): the next
  segment continues **directly**, no extra byte (xlrd's run handling
  does the same). The header fields are also guaranteed same-record
  by the spec, so this path is mostly defensive.

1-byte chars decode CP1252 → UTF-8 via `TextDecode`'s
`windows1252CodePoint` (task-documented fallback for non-1200
codepages; a 1200-codepage file normally sets fHighByte anyway);
2-byte chars are raw UTF-16 units, surrogate-combined at the end.
FormatRun `ich` indexes characters (code units); the segmenter maps
unit indices to scalars so run boundaries stay correct around
surrogate pairs.

### Tests (Phase 4B additions, +48 checks)

Synthetic fixture (`tests/core_smoke.cpp`, reusing `makeTestCfb`):
a hand-built Workbook stream — BOF(0x0600, 16 B), CODEPAGE 1252,
DATE1904 0, FONT0 Calibri 220 twips weight 400, FONT1 Calibri bold
(weight 700, grbit bit0), FORMAT 164 ``0.0" kg"``, the six XFs
listed above (header: font1, fmt2, `fls`=1 solid, icvFore 40),
BoundSheets "Data"/"Empty" (offsets two-pass: build with dummy
offsets, measure, rebuild — fixed-size u32 keeps the length stable),
and the SST split mid-LONG-char as described (`longCharStart` is
tracked during entry assembly; split at charStart+3). Sheet "Data":
BOF(0x0010), DIMENSION, COLINFO A width 20 chars `fUserSet`,
PAGESETUP paper 9 options 0x0006 (portrait|valid), MARGIN 0.5in ×4,
five ROW records, then A1/B1 LABELSST (header xf), A2 LABELSST,
B2 NUMBER 1234.5 (fmt2 xf), C2 RK int 42, A3 LABELSST, B3 NUMBER
12.345 (fmt164 xf), C3 MULRK double 0.5 (fmt10 xf), D3 LABELSST
rich (`Rich` font0 + `Text` font1 runs), A4 FORMULA numeric 2469,
B4 FORMULA string-type + STRING "FormulaText", C4 BOOLERR true,
D4 BLANK (header xf), A5 LABELSST + MERGEDCELLS A5:B5, C5 LABELSST
LONG; sheet "Empty" is BOF + EOF only. Checks: parse ok,
`Format::Xls`, 2 sections; table 5 rows, row 1 has 4 cells; A1
"Name" with bold run and fill = icv40 palette color (0,204,255);
B2 "1234.50"; C2 "42"; A3 "Beta"; B3 "12.3 kg"; C3 "50.00%"; D3
runs contain plain "Rich" and bold "Text"; A4 "2469"; B4
"FormulaText"; C4 "TRUE"; D4 fill present, text empty; A5 colspan
2; C5 (next cell after the omitted covered B5) equals the full
44-char LONG string (continuation intact); columnWidthsPt[0] ≈
108.75pt (20 chars); top margin ≈ 36pt; A4 portrait page; section 1
has no blocks; registry `canConvert(Xls, Text)`. Corrupt: CFB with
only a "WordDocument" stream → `!ok` with "missing Workbook stream";
garbage bytes → `!ok`.

**Real sample**: `tests/fixtures/real_sample.xls` is Apache POI's
`SampleSS.xls`, unmodified, from
`https://raw.githubusercontent.com/apache/poi/trunk/test-data/spreadsheet/SampleSS.xls`
(Apache License 2.0, Apache POI `legal/LICENSE`), 17408 bytes,
SHA-256 `53C9BD7337AA79FEDF29CEF8D81EC47FFF39F80E25DA9D74BC354CFDF1C43B73`
(< 512 KB, so committed as a fixture). A second candidate
(`Simple.xls`, same repo/license, 13824 bytes) was also downloaded
and inspected but not kept. The test locates the fixture by walking
up from the working directory; if absent it prints SKIP and passes.
On the real file (3 sheets: "First Sheet", "Sheet Number 2",
"Sheet3"): parse ok, plainText > 100 chars, and the test prints:

```
real_sample.xls first160: Test spreadsheet
2nd row	2nd row 2nd column

This one is red
Start of 2nd sheet


Sheet 2 row 2


I'm in bold blue, on a yellow background


cb=1
```

(The print is truncated at 160 chars.) Beyond text, the test
asserts the global-XF-indexing proof on this file: sheet 1 row 4
"This one is red" (ixfe 62 → font icv 10) has run color exactly
(255,0,0), and sheet 2 row 4 "I'm in bold blue, on a yellow
background" (ixfe 63) has a solid fill and a bold run. `xlrd`
(formatting_info) independently reads the same sheets/values.

### Limitations (v1)

BIFF8 only in practice: the "Book" stream / BOF 0x0500 (BIFF5) path
is attempted with BIFF8 layouts — BIFF5 string lengths (no flags
byte), 16-byte XFs and 8-bit font names will garble text or error;
pre-BIFF5 versions are rejected by the version check. String
decoding of 1-byte (compressed) chars is CP1252 regardless of the
CODEPAGE record (1200 normally implies fHighByte). Row heights are
ignored (hidden rows are compressed out, per spec `fDyZero`).
Hidden columns are compressed out; hidden sheets are **included**
(all BoundSheets, in order). Style-XF inheritance
(`ixfParent`/`fAtr*`) is not resolved — cell XF fields are used
directly. Borders are not parsed (cells keep the table-default
border). Patterned (non-solid) fills are ignored; only `fls`=1
renders `icvFore`. Alignment maps fill/distributed → Justify and
center-across → Left. Hyperlinks are basic (range → underline +
0563C1; target URL not parsed). Charts, pivots, images and all
drawing records are skipped (a sheet yields at most its grid
Table). Print titles, headers/footers, fit-to-page and scale are
ignored (paper size + orientation + margins are honored).
DIMENSION is ignored (extent computed from cells and merges).
SummaryInformation metadata is not read (title = file stem).
Coordinates are clamped to the BIFF8 grid (rows ≤ 65535, cols ≤
255). Truncated inner cell strings (LABEL/RSTRING/STRING) degrade
to the text decoded so far; a truncated SST string is a hard
`Corrupt .xls SST …` error.

### Verification (Phase 4B)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(status line shows every `FC_HAVE_*=ON`), clean build, no warnings
under `/W4` for the new file:

- `core_smoke`: **558 checks, 0 failures PASS** (was 510; +48),
  verified from both the source root and `build\` (fixture walk-up)
- `pdf_smoke`: **171/171 PASS** (unchanged; XlsParser also compiles
  into pdf_smoke via the unconditional list)
- GUI smoke: `FileConverter.exe` started, alive + responding after
  3 s (`MainWindowTitle=File Converter`), closed cleanly via
  `CloseMainWindow` (exit code 0)
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32,
  GDI32, WS2_32, XmlLite, bcrypt, CRYPT32, Secur32, IPHLPAPI,
  KERNEL32, WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32,
  MSIMG32, gdiplus, WSOCK32) — static linking intact
- Sizes: `FileConverter.exe` 63.90 MB (67 008 512 bytes),
  `core_smoke.exe` 3.37 MB (3 529 216 bytes),
  `pdf_smoke.exe` 59.46 MB (62 345 728 bytes)

### Files changed (Phase 4B)

- `src/parsers/XlsParser.hpp` (new), `src/parsers/XlsParser.cpp` (new)
- `CMakeLists.txt` — `XlsParser.cpp` + `ExcelNumberFormat.cpp` join
  the unconditional `FC_PARSER_SOURCES` base list (the latter
  removed from the three pugixml-gated appends)
- `src/core/RegisterConverters.cpp` — unconditional XlsParser registration
- `tests/core_smoke.cpp` — synthetic .xls fixture + Phase 4B checks (+48)
- `tests/fixtures/real_sample.xls` (new, Apache POI SampleSS.xls, Apache-2.0)
- `docs/phase4-report.md` (this section)

No git commit was made (per task constraints).

## Phase 4A2b — DocParser FKP formatting (CHPX/PAPX)

Phase 4A2b adds FKP character formatting and paragraph style-index
support to `src/parsers/DocParser.cpp` only (no new files/deps). The
4A2 tokeniser now splits paragraphs (and table-cell paragraphs, via
the same segment logic) into runs at effective-format changes and
applies paragraph alignment / heading level / spacing; with no FKP
locators (the synthetic fixture) every paragraph keeps its single
default 11pt `""` run, so all 4A2 checks pass unchanged.

### Spec verification (MS-DOC, fetched 2026-12-14, + real-file dumps)

Pages consulted: **FibRgFcLcb97**, **PlcBteChpx**, **PlcBtePapx**,
**PnFkpChpx**, **PnFkpPapx**, **ChpxFkp**, **Chpx**, **PapxFkp**,
**BxPap**, **PapxInFkp**, **GrpPrlAndIstd**, **Prl**, **Sprm**,
**Character Properties** (§2.6.2), **Paragraph Properties** (§2.6.1),
**ToggleOperand**, **Kul**, **Ico**, **COLORREF**, **Retrieving
Text**, **Determining Paragraph Boundaries**, **Direct Character
Formatting**, **Direct Paragraph Formatting**, **Example of a
PlcBteChpx**, **Example of a PlcBtePapx**, **SttbfFfn**, **FFN**,
**STTB**, **STSH**, **LPStshi**, **LPStd**, **STD**, **Stdf**,
**StdfBase**, **Xstz**, **Xst**, **FcCompressed** (via 4A2), **Prm0/Prm1**
(for the limitation note). Every layout below was additionally
dumped from `tests/fixtures/real_sample.doc` with a throwaway
`olefile` script before coding (FIB pairs, both PlcBte tables, the
CHPX/PAPX pages, the font table, and the stylesheet all matched).

| Item | Verified layout | Source / evidence |
|---|---|---|
| `fcPlcfBteChpx`/`lcbPlcfBteChpx` | FibRgFcLcb97 pair idx24/25, blob offsets **250/254** | FibRgFcLcb97 field order (idx22 = `fcPlcfHdd`, consistent with 4A2); real file `fc=4841, lcb=12` in `1Table` |
| `fcPlcfBtePapx`/`lcbPlcfBtePapx` | pair idx26/27, offsets **258/262** | Same; real file `fc=4853, lcb=12` |
| `fcSttbfFfn`/`lcbSttbfFfn` | pair idx30/31, offsets **274/278** | Same; real file `fc=5305, lcb=368`, 6 fonts |
| `fcStshf`/`lcbStshf` | pair idx2/3, offsets **162/166** | Real file `fc=0, lcb=1426` (STSH at `1Table` offset 0 is valid) |
| Table stream | same `fWhichTblStm` selection (and fallbacks) as the CLX; locators are Table-stream offsets | FibRgFcLcb97 field descriptions |
| PlcBteChpx/Papx (PLC over FCs) | `aFC[n+1]` u32 + `aPn[n]` u32 (PnFkp*), `lcb = 8n+4`; PnFkp = `pn` low **22 bits** + 10 unused; FKP page at `pn*512` in the **WordDocument** stream | PlcBteChpx/Papx, PnFkpChpx/Papx; worked examples (fc 0x400→pn 3/4) |
| ChpxFkp | 512 B; `crun` = last byte (spec 1..0x65); `rgfc[crun+1]` u32 at page start; `rgb[crun]` bytes right after rgfc, Chpx offset = byte×2 (0 = none) | ChpxFkp; real page pn5 `crun=2, rgfc={2048,2122,2186}, rgb={252,233}` |
| Chpx | `cb` u8 + `cb` grpprl bytes at the rgb offset | Chpx; real run1 `cb=37` |
| PapxFkp | 512 B; `cpara` = last byte (spec 1..0x1D; **not** `0xFF−byte`); `rgfc[cpara+1]` at page start; `rgbx[cpara]` **13-byte BxPap** entries after rgfc | PapxFkp; real page pn6 `cpara=7` |
| BxPap | `bOffset` u8 + 12 reserved bytes; PapxInFkp at `bOffset×2` (0 = defaults) | BxPap; real entries all `bOffset=253` (shared default PapxInFkp at page offset 506) |
| PapxInFkp | `cb` u8: `cb!=0` → GrpPrlAndIstd is `2*cb−1` bytes; `cb==0` → next byte `cb'`, then `2*cb'` bytes. GrpPrlAndIstd = leader `istd` u16 + paragraph grpprl | PapxInFkp, GrpPrlAndIstd; real page uses the `cb=0, cb'=1` form (istd 0, empty grpprl) |
| Sprm word | u16: `ispmd` bits0–8, `fSpec` bit9, `sgc` bits10–12, `spra` bits13–15. Spra sizes: 0/1→1 B, 2/4/5→2 B, 3→4 B, 7→3 B, 6→variable (first byte = length of the rest) | Sprm; the task's "top 2 bits" shorthand is superseded by this 3-bit field (e.g. `0xA413` has spra 5 = 2 B) |
| FKP `rgfc`/PlcBte `aFC` values | **plain decoded WordDocument-stream byte offsets**, not FcCompressed words | Determining Paragraph Boundaries step 3 (divides the piece fc by 2 for compressed pieces *before* comparing to rgfc); PlcBteChpx example (`fc=0x400` for 8-bit text); real file (`rgfc=2048` = the compressed piece's decoded byte offset 4096/2) |

Deviations from the task anchors, with evidence:

- **FC↔CP conversion.** The task hypothesised FKP fc values carry the
  compressed convention (`(fc&0x3FFFFFFF)/2`). Spec + example + real
  file prove they are decoded stream offsets, so no masking/halving
  is applied to them: while decoding, each piece records
  `PieceInfo{cpStart, cpEnd, byteStart(decoded), compressed}` and
  `fcToCp` maps a stream offset inside a piece (or exactly at its
  end) by `cpStart + (fc−byteStart)` (compressed, 1 B/CP) or
  `cpStart + (fc−byteStart)/2` (uncompressed, 2 B/CP). Applying the
  hypothesised formula to the real file would halve 2048 to CP −1024
  and lose all formatting.
- **`CRgFtc0` is a font-table index, not a font category.** Per
  Character Properties it is "an index into the font table
  (SttbfFfn)". The real file proves it: `CRgFtc0=3` on the page-2 run
  and SttbfFfn[3] = "Arial Black" — exactly the text ("Arial Black in
  16 point"). The task's 1→Times/2→Arial/… mapping is therefore not
  used; when SttbfFfn is absent/unparseable the font simply stays
  unset. (The FFN `ffid` family byte is a different field and is not
  used either.)
- **No BnChpx/BnPapx, no 8-byte CHPX bx entries.** Current MS-DOC
  names the bin entries PnFkpChpx/PnFkpPapx (4 bytes, pn22) and the
  in-page run indexes are `rgb` bytes (CHPX) / 13-byte BxPap (PAPX)
  as tabled above; the 4A2 "researched outline" guesses from the
  task text are superseded by these pages.
- **`sprmCFStrike` is `0x0837`** (ispmd 0x37), not `0x083B`
  (`sprmCFCaps`). Implemented accordingly (caps ignored).

### Sprms implemented

Character grpprl subset (sgc=2, full-word match with ispmd fallback
for fSpec variants; all other sprms skipped by spra size):

| Sprm | Code | Operand → effect |
|---|---|---|
| sprmCFBold | `0x0835` | ToggleOperand → bold |
| sprmCFItalic | `0x0836` | ToggleOperand → italic |
| sprmCFStrike | `0x0837` | ToggleOperand → strikethrough |
| sprmCKul | `0x2A3E` | Kul byte != 0 (`kulNone`) → underline |
| sprmCIco | `0x2A42` | Ico palette index (17-entry MS-DOC table; 0 = auto/unset) → color |
| sprmCCv | `0x6870` | COLORREF bytes R,G,B,fAuto (`fAuto=0xFF` = cvAuto → unset) → color; later sprm wins (CIco then CCv in the real file) |
| sprmCHps | `0x4A43` | u16 half-points (validated 2..3276) → `sizePt = v/2` |
| sprmCRgFtc0 | `0x4A4F` | i16 index into SttbfFfn names → fontFamily |

ToggleOperand values 0/1 map directly; `0x80` (match style) is
treated as false and `0x81` (opposite of style) as true because
style definitions are not resolved this phase (documented below);
any other non-zero byte is on.

Paragraph grpprl subset (sgc=1; the PapxInFkp leader istd is the
baseline and `sprmPIstd` overrides it):

| Sprm | Code | Operand → effect |
|---|---|---|
| sprmPIstd | `0x4600` | u16 style index → heading level (below) |
| sprmPJc | `0x2461` | u8: 0 left, 1 center, 2 right, 3–5/7–9 justify, 6/other left → alignment |
| sprmPJc80 | `0x2403` | u8, same mapping (physical justification; example uses both) |
| sprmPOutLvl | `0x2640` | u8 outline level 0–8 → heading+1 (ignored for istd 1–9 per spec; 9 = body) |
| sprmPDyaBefore / sprmPDyaAfter | `0xA413`/`0xA414` | u16 twips (≤0x7BC0) → spaceBefore/AfterPt (÷20) |

Each CHPX run starts from the defaults and applies only its own
grpprl (Word's delta-to-style model, with style resolution itself
out of scope), then paints every CP of its (clamped) range. Ranges
are clamped to the main story `[0, ccpText)`.

### Style names and heading levels

Both tables were verified end-to-end on the real file and are
implemented best-effort:

- **Fonts (SttbfFfn, pair idx30/31):** non-extended STTB
  (`cData` u16, `cbExtra` u16, then `cchData` u8 + FFN bytes per
  entry); the font name is the NUL-terminated UTF-16LE string after
  the 39-byte FFN head. Real file: Times New Roman, Symbol, Arial,
  **Arial Black**, Calibri, Cambria Math.
- **Styles (STSH, pair idx2/3):** `LPStshi` (`cbStshi` u16) then
  `rglpstd` LPStd entries (`cbStd` i16 + STD, even-boundary padded).
  `cbSTDBaseInFile` (stshi offset 2; 18 in the real file) gives the
  STD prefix size, validated against fallbacks 18/10 via the Xstz
  terminator; `sti` = low 12 bits of the STD. Real file: istd0
  "Normal" (sti 0), istd10 "Default Paragraph Font" (sti 65),
  istd11 "Table Normal" (sti 105), istd12 "No List" (sti 107),
  fixed slots 1–9 empty.
- **headingLevel:** primary style name (before any `,` alias) matched
  case-insensitively: `title` → 1, `heading N`/`headingN` (N=1..9) →
  min(N,6); else built-in `sti` 1..9 → min(sti,6); else the spec
  fixed-index rule `istd` 1..9 → min(istd,6) (sprmPIstd: istd also
  specifies outline level istd−1); else 0. `sprmPOutLvl` applies
  only when that yields 0 and istd is outside 1..9. Paragraph-model
  heading levels clamp to the model's 1..6.

### Application / tokenizer changes

`charFmts` is a per-CP vector over the main story (defaults unset);
`paraFmts` is keyed by the CP of the paragraph/cell terminating mark
(PAPX range end CP − 1, requiring the range to end inside the main
story). The tokenizer accumulates styled runs
(`appendScalar` groups consecutive scalars whose effective
`RunStyle` — font from `CRgFtc0` else `""`, size from `CHps` else
11pt, bold/italic/underline/strike, color from `CIco`/`CCv` else
black — is equal; surrogate pairs take the first CP's format) and
resolves paragraph properties at each `0x0D`/`0x07`/`0x0C` segment
boundary (EOF segments get defaults). Table cells reuse the same
segments (a cell's terminating `0x07` keys its last paragraph).
Paragraph/table/section state-machine rules, empty-paragraph
handling, and the header-story path (no formatting maps) are
unchanged; with no FKP locators the output is the 4A2 output
(single default run per paragraph).

### Graceful-degradation guards (never fail the parse)

- A FIB pair is read only when `cbRgFcLcb` covers it; `lcb==0` (or a
  locator outside its declared length) skips that table.
- `parsePlcBte`: rejects `lcb<4`, `(lcb−4)%8!=0`, out-of-table
  ranges, `n==0`, and non-ascending/duplicate `aFC` → that bin table
  is skipped entirely.
- CHPX/PAPX pages: page outside the WordDocument stream, `crun`
  outside 1..0x65 / `cpara` outside 1..0x1D, rgfc/rgb(x) overrunning
  the 512-byte page, non-ascending rgfc, rgb/BxPap offsets outside
  the page, Chpx/PapxInFkp overrunning the page (incl. `cb'==0`) →
  stop applying *further* pages of that kind; already-applied ranges
  and all text stay.
- FC ranges that map to no piece (gaps/FKP pages in the stream) skip
  just that run; ranges are clamped to `[0, mainEnd)`.
- Grpprl decoding is bounds-checked per sprm (including the spra=6
  length byte); a malformed grpprl stops at the defect and keeps
  the properties parsed so far.
- SttbfFfn/STSH parsing stops at the first inconsistency and keeps
  the entries collected (STSH candidates are terminator-validated).
- `CHps` outside 2..3276, `CCv` with unspecified `fAuto`, `Ico>=17`,
  `PJc=6`/unknown, spacing above 0x7BC0 twips: that property is
  ignored.

### Real-sample formatted-run evidence

`core_smoke` now prints every distinct run style found in
`real_sample.doc`. Actual output (both from the source root and
from `build\`):

```
real_sample.doc run combo x3: font=<none> size=11.000000 bold=0 italic=0 underline=0 strike=0 color=(0,0,0)
real_sample.doc run combo x3: font=Arial Black size=16.000000 bold=0 italic=0 underline=0 strike=0 color=(84,141,212)
real_sample.doc fmt evidence: size16InArialBlackPara=1 blue=1 arialBlackFont=1 bold=0 nonDefault=1
```

This matches the independently dumped FKP content exactly: CHPX
page pn5 run0 (CPs 0–73, rsid-only grpprl → defaults) and run1
(CPs 74–137: rsids, `CIco=2`, `CHps=32` → 16pt, `CRgFtc0=3` →
Arial Black, `CRgFtc2=3`, `CHpsBi=32`, `CCv=54 8D D4 00` →
(84,141,212), blue-dominant and overriding the earlier CIco blue).
**There is no bold (or italic/underline/strike) sprm anywhere in
this file**, so per the task's evidence rule the would-be bold
check is replaced by the Arial Black font check; the printed
`bold=0` in the evidence line records that decision. PAPX page pn6
gives every paragraph the shared default PapxInFkp (istd 0, empty
grpprl), so all paragraphs correctly stay headingLevel 0 / left /
no spacing.

### Tests (Phase 4A2b additions, +4 checks)

The existing real-sample block in `tests/core_smoke.cpp` is extended
(placed after the `first160` print; SKIP guard unchanged when the
fixture is absent): it walks every paragraph (including table-cell
paragraphs), prints each distinct
`(family,size,bold,italic,underline,strike,color)` combo with its
run count plus a one-line evidence summary, and CHECKs: a ~16pt run
(±0.6) inside the paragraph containing "Arial Black"; a blue-
dominant run (`b > r+30 && b > 80`); a run whose fontFamily is
"Arial Black"; and a non-default run (size ≠ 11 or font set). The
synthetic .doc fixture has no FKP locators, so its checks are
unchanged and prove graceful degradation (all 4A2 assertions pass
byte-for-byte).

### Verification (Phase 4A2b)

Preset `msvc-static-release`, all `FC_WITH_*=ON`, `FC_BUILD_TESTS=ON`
(status line shows every `FC_HAVE_*=ON`), clean build:

- `core_smoke`: **562 checks, 0 failures PASS** (was 558; +4),
  verified from both the source root and `build\` (fixture walk-up)
- `pdf_smoke`: **171/171 PASS** (unchanged)
- GUI smoke: `FileConverter.exe` started, alive + responding after
  3 s (`MainWindowTitle=File Converter`), closed cleanly via
  `CloseMainWindow` (exit code 0)
- `dumpbin /dependents FileConverter.exe`: system DLLs only
  (COMCTL32, OLEACC, UxTheme, RPCRT4, SHLWAPI, ole32, USER32,
  GDI32, WS2_32, XmlLite, bcrypt, CRYPT32, Secur32, IPHLPAPI,
  KERNEL32, WINSPOOL, SHELL32, OLEAUT32, COMDLG32, ADVAPI32,
  MSIMG32, gdiplus, WSOCK32) — static linking intact, no vcpkg DLLs
- Sizes: `FileConverter.exe` 63.92 MB (67 027 968 bytes),
  `core_smoke.exe` 3.39 MB (3 557 376 bytes),
  `pdf_smoke.exe` 59.47 MB (62 364 672 bytes)

### Limitations (Phase 4A2b)

Style *definitions* are not resolved: character/paragraph
properties that come only from a style (including ToggleOperand
`0x80`/`0x81` "match/opposite of style") use document defaults, so
e.g. a Heading paragraph's bold/size from its style definition is
not applied — only the heading *level* from the style name/sti/istd
is. `Pcd.prm` overlays (Prm0 single-sprm and Prm1/RgPrc references,
Direct Character/Paragraph Formatting step 6) are not applied (the
real and synthetic fixtures both carry `prm=0`). Font slots beyond
`CRgFtc0` (eastAsia `CRgFtc1`, symbol/other `CRgFtc2`, complex-script
`CRgFtcBi`, and their `CHpsBi`/bold/italic variants) are skipped by
size. Paragraph sprms beyond istd/jc/outLvl/space-before/after
(indents, tabs, line spacing, borders, shading, lists, widow
control, `sprmPHugePapx`/`sprmPTableProps` PrcData chains) are
skipped by size. Table-row PAPX entries (sgc=5 table properties)
are ignored by the paragraph interpreter; a row mark's segment may
still pick up paragraph properties keyed to that CP. Character
properties beyond the table above (caps, vanish/hidden, outline/
shadow/emboss, super/subscript, highlighting/shading/borders,
char-scale, language ids, effects) are skipped by size. PAPX/CHPX
formatting is applied to the main story only (header-story runs
stay default). No FKP support was added to XlsParser (out of scope;
BIFF has no FKP concept).

### Files changed (Phase 4A2b)

- `src/parsers/DocParser.cpp` — FIB FKP locators, PieceInfo/FC↔CP,
  PlcBteChpx/Papx + ChpxFkp/PapxFkp parsing, sprm grpprl interpreter
  (char + paragraph subsets), SttbfFfn font names, STSH style
  names/sti, formatted-run tokenizer (paragraphs + table cells)
- `tests/core_smoke.cpp` — real_sample.doc FKP evidence print + 4 checks
- `docs/phase4-report.md` (this section)

No git commit was made (per task constraints).
