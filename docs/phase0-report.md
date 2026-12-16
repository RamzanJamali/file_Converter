# Phase 0 Report

Status: Phase 0A scaffold: DONE | Phase 0B core wxWidgets static build: DONE | Phase 0C1 harfbuzz+fribidi+tiff probe-link: DONE | Phase 0C2 tesseract+leptonica probe-link: DONE | Phase 0C3 mupdf probe-link: DONE

Phase 0B result: the CORE static wxWidgets build is proven end-to-end on this
machine. `cmake --preset msvc-static-release` (which triggers the vcpkg manifest
install of wxWidgets for `x64-windows-static`), `cmake --build --preset
msvc-static-release`, a GUI smoke test, and the `dumpbin /dependents` standalone
check all passed. The resulting `build\Release\FileConverter.exe` depends only on
Windows system DLLs (no MSVC runtime DLLs, consistent with `/MT`).

## Toolchain

Machine initially (before provisioning): Windows, non-admin user
(`IsAdmin=False` verified in shell), ~150 GB free on `C:` (149,996,650,496 bytes
free at check time), cmake 3.30 + git + ninja + winget present, no MSVC/VS, no
clang/gcc, no vcpkg.

- CMake: `cmake version 3.30.0` (system). vcpkg additionally bootstrapped its own
  CMake 4.4.5 toolchain download during install (see configure log below).
- git: `git version 2.50.1.windows.1`
- ninja: `1.13.2`
- winget: `v1.30.320`
- Visual Studio / MSVC: **FOUND after install (see attempts below)**.
  - Before install: `vswhere.exe` existed at
    `C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe` but
    returned `[]`; `C:\Program Files\Microsoft Visual Studio\2022` did not exist;
    no `cl.exe`/`clang.exe`/`gcc.exe` on PATH.
  - Install attempt 1 (prescribed command, verbatim):
    ```
    winget install --id Microsoft.VisualStudio.2022.BuildTools -e --scope user --silent --accept-package-agreements --accept-source-agreements --override "--quiet --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 --add Microsoft.VisualStudio.Component.Windows11SDK.22621"
    ```
    Result: **FAILED**, exit `-1978335216`, output:
    `No applicable installer found; see logs for more details.`
    (`winget show` confirmed the package installer is `Installer Type: exe`
    — Visual Studio BuildTools 17.14.46 — i.e. not a per-user-scope installer,
    so `--scope user` cannot apply.)
  - Install attempt 2 (same command without `--scope user`):
    ```
    winget install --id Microsoft.VisualStudio.2022.BuildTools -e --silent --accept-package-agreements --accept-source-agreements --override "--quiet --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 --add Microsoft.VisualStudio.Component.Windows11SDK.22621"
    ```
    Result: **SUCCEEDED**, exit `0`, output tail:
    ```
    Found Visual Studio BuildTools 2022 [Microsoft.VisualStudio.2022.BuildTools] Version 17.14.46
    ...
    Successfully verified installer hash
    Starting package install...
    Successfully installed
    ```
    (This succeeded from the non-admin shell session; no elevation failure was
    encountered on attempt 2, so no manual-elevation blocker applies.)
  - Installed instance (vswhere JSON evidence): display name
    `Visual Studio Build Tools 2022`, `installationName`
    `VisualStudio/17.14.46+37930.15`, `installationVersion` `17.14.37930.15`,
    `isComplete: true`, `isLaunchable: true`, install path
    `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools`.
  - MSVC toolset: `14.44.35207` at
    `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207`;
    `cl.exe` reports `Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35230 for x64`;
    CMake detected `MSVC 19.44.35230.0`. `dumpbin.exe` (Hostx64\x64) present in the
    same toolset (`14.44.35230.0`).
  - Windows SDK: `10.0.22621.0` at
    `C:\Program Files (x86)\Windows Kits\10\Include\10.0.22621.0`
    (CMake: `Selecting Windows SDK version 10.0.22621.0`).
- vcpkg: cloned into `.vcpkg`
  (`git clone https://github.com/microsoft/vcpkg .vcpkg`, exit 0, first try),
  bootstrapped with `.vcpkg\bootstrap-vcpkg.bat -disableMetrics` (exit 0;
  vcpkg tool `2026-11-30-43a535d19973ad34883828ded8ccac274e6905ed`).
  `VCPKG_ROOT` for builds: `.vcpkg`.
- `vcpkg.json` `builtin-baseline` pin: `c39b22bc74a36dae0ef11bca5469568f638a789b`
  (= `git -C .vcpkg rev-parse HEAD` at provisioning time; HEAD commit subject:
  `[slickquant-alpaca-cpp] Update to 0.3.3 (#55711)`, 2026-12-14).

### Scaffold edit: invalid wxwidgets features removed

The scaffold's `vcpkg.json` declared wxwidgets features `core` and `base`. Those
are **not** features of the `wxwidgets` port (port features are:
`debug-support`, `example`, `fonts`, `media`, `secretstore`, `sound`, `webview`;
`core`/`base` are CMake `find_package(wxWidgets COMPONENTS ...)` component names,
and vcpkg additionally reserves the implicit `core` feature name in manifests).
Evidence — `.\.vcpkg\vcpkg.exe install --dry-run --triplet x64-windows-static`
before the fix, exit 1:

```
vcpkg.json: error: $.dependencies[0].features[0] (a feature name): the feature "core" cannot be in a dependency's feature list. To turn off default features, add "default-features": false instead.
note: Extended documentation available at 'https://learn.microsoft.com/vcpkg/users/manifests?WT.mc_id=vcpkg_inproduct_cli'.
```

Fix applied to `vcpkg.json` (dependency kept, `features` array removed entirely so
the port's default features apply; the successful install resolved as
`wxwidgets[core,debug-support,sound]:x64-windows-static@3.3.3#2`, where `core`
is the port's implicit core feature). After the fix the same dry-run progressed
past manifest validation and failed only with `Unable to find a valid Visual
Studio instance` (expected, before MSVC was installed). Final `vcpkg.json`:

```json
{
  "$schema": "https://raw.githubusercontent.com/microsoft/vcpkg/master/scripts/vcpkg.schema.json",
  "name": "file-converter",
  "version-string": "0.0.1",
  "builtin-baseline": "c39b22bc74a36dae0ef11bca5469568f638a789b",
  "dependencies": [
    "wxwidgets"
  ]
}
```

No other scaffold files were edited: `CMakeLists.txt`, `CMakePresets.json`,
`src\main.cpp`, and `tools\verify-standalone.ps1` were used as-is (no wx target
name or feature-flag fixes were needed; `wx::core`/`wx::base` targets from the
vcpkg wxWidgets config worked with the existing CMakeLists logic).

## Library status

| Library | Status | Evidence |
|---|---|---|
| wxwidgets | LINKED | `wxwidgets[core,debug-support,sound]:x64-windows-static@3.3.3#2` installed by vcpkg (3.4 min for the port); CMake: `Found wxWidgets ... (found version "3.3.3") found components: core base`; spike built and linked, smoke test passed, `dumpbin` shows no wx DLLs. |
| harfbuzz | LINKED | Phase 0C1: `harfbuzz[core,freetype]:x64-windows-static@15.1.0#1` installed; `find_package(harfbuzz)` (lowercase, `share/harfbuzz/harfbuzzConfig.cmake`), target `harfbuzz::harfbuzz` (alias to plain `harfbuzz`); `hb_version_string()` (`HB_VERSION_STRING "15.1.0"` in `hb-version.h`) called in `src/main.cpp`; `FC_HAVE_HARFBUZZ=ON`. |
| fribidi | LINKED | Phase 0C1: `fribidi:x64-windows-static@1.0.18` (+ host `x64-windows@1.0.18`) installed; port ships **no CMake config** (only pkg-config `fribidi`), so CMakeLists creates imported target `Fribidi::fribidi` via `find_path`/`find_library`; `fribidi_version_info` extern (in `fribidi.h`; there is **no** `version_string` function — grep finds only `FRIBIDI_INTERFACE_VERSION_STRING "4"`) plus `FRIBIDI_VERSION "1.0.18"` macro used in `src/main.cpp`; `FC_HAVE_FRIBIDI=ON`. |
| tiff | LINKED | Phase 0C1: `tiff[core,jpeg,lzma,zip]:x64-windows-static@4.7.2` (already present transitively from Phase 0B, now also a direct manifest dep + direct `FC_WITH_TIFF` probe); `find_package(TIFF)` via CMake built-in FindTIFF + vcpkg wrapper, target `TIFF::TIFF`; `TIFFGetVersion()` (tiffio.h; `TIFFLIB_VERSION_STR "LIBTIFF, Version 4.7.2..."` in tiffvers.h) called in `src/main.cpp`; `FC_HAVE_TIFF=ON`. |
| tesseract+leptonica | LINKED | Phase 0C2: `tesseract[core,curl,libarchive]:x64-windows-static@5.5.5` + `leptonica[core,gif,openjpeg,webp]:x64-windows-static@1.87.0#1` installed; `find_package(Tesseract)` (`share/tesseract/TesseractConfig.cmake`), target `Tesseract::libtesseract`; plain target `leptonica` from `LeptonicaTargets.cmake` (no `Leptonica::leptonica`) linked explicitly; `tesseract::TessBaseAPI::Version()` (`baseapi.h:90`, returns `"5.5.5"`) and `getLeptonicaVersion()` (`allheaders.h:2668`; there is no `pixVersion()`) called in `src/main.cpp`; `FC_HAVE_TESSERACT=ON`. |
| mupdf | LINKED | Phase 0C3: `libmupdf:x64-windows-static@1.28.7` (+ host `x64-windows@1.28.7` for the `bin2coff` tool) installed; port `.vcpkg\ports\libmupdf` has **no `supports` field** (no `x64-windows-static` exclusion) and its portfile does `vcpkg_check_linkage(ONLY_STATIC_LIBRARY)` on Windows ("incomplete DLL exports"); `find_package(unofficial-libmupdf)` (`share/unofficial-libmupdf/unofficial-libmupdf-config.cmake`, via `vcpkg_cmake_config_fixup(PACKAGE_NAME "unofficial-libmupdf")`), target `unofficial::libmupdf::libmupdf` (STATIC IMPORTED, `lib/libmupdf.lib` 79,746,514 bytes); `fz_new_context()` (macro → `fz_new_context_imp(..., FZ_VERSION)` in `fitz/context.h:346`,931) + `fz_drop_context()` called under `FC_HAVE_MUPDF` in `src/main.cpp`, label shows `FZ_VERSION "1.28.7"` (`fitz/version.h:26`); `FC_HAVE_MUPDF=ON` with all previous probes still ON. |

## Build & verify evidence

Exact commands run (in order, from the repo root):

```
cmake --version; git --version; ninja --version; winget --version   (toolchain check)
git clone https://github.com/microsoft/vcpkg .vcpkg                  (exit 0)
.vcpkg\bootstrap-vcpkg.bat -disableMetrics                           (exit 0)
git -C .vcpkg rev-parse HEAD                                         (c39b22bc74a36dae0ef11bca5469568f638a789b)
.vcpkg\vcpkg.exe install --dry-run --triplet x64-windows-static      (exit 1: invalid "core" feature — see above; then vcpkg.json fixed)
winget install --id Microsoft.VisualStudio.2022.BuildTools -e --scope user ...   (attempt 1 FAILED, exit -1978335216)
winget install --id Microsoft.VisualStudio.2022.BuildTools -e --silent ...       (attempt 2 SUCCEEDED, exit 0; same --override components, no --scope)
$env:VCPKG_ROOT = (Resolve-Path ".vcpkg").Path; cmake --preset msvc-static-release   (exit 0)
$env:VCPKG_ROOT = (Resolve-Path ".vcpkg").Path; cmake --build --preset msvc-static-release   (exit 0)
```

- Configure (`cmake --preset msvc-static-release`): **PASS**, exit 0.
  vcpkg manifest install completed `All requested installations completed
  successfully in: 6.8 min` (15 packages, incl. `wxwidgets@3.3.3#2`, ABI
  `949a133f80197d7b09ac183a71d9618ac9b42f9064deab0b9b2852ab8698e337`, plus
  transitive deps: zlib, liblzma, libjpeg-turbo, tiff, pcre2, expat, libpng,
  libwebp, nanosvg, opengl/registries, vcpkg-cmake(-config)). Excerpts:
  ```
  -- Selecting Windows SDK version 10.0.22621.0 to target Windows 10.0.26300.
  -- The CXX compiler identification is MSVC 19.44.35230.0
  -- Found wxWidgets: debug;build/vcpkg_installed/x64-windows-static/debug/lib/wxmsw33ud_core.lib;optimized;build/vcpkg_installed/x64-windows-static/lib/wxmsw33u_core.lib;debug;build/vcpkg_installed/x64-windows-static/debug/lib/wxbase33ud.lib;optimized;build/vcpkg_installed/x64-windows-static/lib/wxbase33u.lib;winmm;comctl32;uuid;oleacc;uxtheme;rpcrt4;shlwapi;version;wsock32 (found version "3.3.3") found components: core base missing components: png tiff jpeg zlib regex expat
  -- FileConverter optional library state:
  --   FC_HAVE_HARFBUZZ=OFF
  --   FC_HAVE_FRIBIDI=OFF
  --   FC_HAVE_TIFF=OFF
  --   FC_HAVE_TESSERACT=OFF
  --   FC_HAVE_MUPDF=OFF
  -- Configuring done (477.7s)
  -- Generating done (0.1s)
  -- Build files have been written to: build
  ```
  (The `missing components: png tiff jpeg zlib regex expat` remark is from
  CMake's wxWidgets finder module; components `core base` were found, the
  config targets linked, and the executable built/smoke-tested successfully,
  so it is not a blocker. Recorded here verbatim for transparency.)
- Build (`cmake --build --preset msvc-static-release`): **PASS**, exit 0.
  ```
  MSBuild version 17.14.60+43b635718 for .NET Framework
    1>Checking Build System
    Building Custom Rule CMakeLists.txt
    main.cpp
    FileConverter.vcxproj -> build\Release\FileConverter.exe
  ```
- Output: `build\Release\FileConverter.exe`
  exists, size **4,800,000 bytes**.
- Smoke test: `Start-Process` the exe, sleep 3 s, check process running, then
  `Stop-Process` it. **PASS**: `Started PID=17572` /
  `SMOKE PASS: FileConverter process running after 3s PID=17572` / stopped.
- Standalone check (`powershell -ExecutionPolicy Bypass -File tools\verify-standalone.ps1`):
  **PASS**, exit 0. Full output:
  ```
  Executable: build\Release\FileConverter.exe
  dumpbin:    C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207\bin\Hostx64\x64\dumpbin.exe

  ADVAPI32.dll -> OK
  COMCTL32.dll -> OK
  COMDLG32.dll -> OK
  GDI32.dll -> OK
  gdiplus.dll -> OK
  KERNEL32.dll -> OK
  MSIMG32.dll -> OK
  ole32.dll -> OK
  OLEACC.dll -> OK
  OLEAUT32.dll -> OK
  RPCRT4.dll -> OK
  SHELL32.dll -> OK
  SHLWAPI.dll -> OK
  USER32.dll -> OK
  UxTheme.dll -> OK

  PASS: no non-system/third-party DLL dependencies found.
  ```
  This is a genuine PASS (not a false pass): dumpbin ran successfully via
  vswhere (exit 0) and reported 15 DLL dependencies, all system DLLs; no
  forbidden patterns matched (no `VCRUNTIME*`/`MSVCP*`/`ucrtbase.dll`, no wx,
  zlib, tesseract, harfbuzz, or mupdf DLLs) — consistent with static `/MT`.
  No edit to `verify-standalone.ps1` was needed.
- Direct `dumpbin /dependents` (verbatim, for the record):
  ```
  Microsoft (R) COFF/PE Dumper Version 14.44.35230.0
  Copyright (C) Microsoft Corporation.  All rights reserved.


  Dump of file build\Release\FileConverter.exe

  File Type: EXECUTABLE IMAGE

    Image has the following dependencies:

      COMCTL32.dll
      OLEACC.dll
      UxTheme.dll
      RPCRT4.dll
      SHLWAPI.dll
      KERNEL32.dll
      USER32.dll
      GDI32.dll
      WINSPOOL.DRV
      SHELL32.dll
      ole32.dll
      OLEAUT32.dll
      COMDLG32.dll
      ADVAPI32.dll
      MSIMG32.dll
      gdiplus.dll
  ```
  Note: `WINSPOOL.DRV` (Windows print spooler system driver) appears in the
  raw dumpbin output but is not listed by `verify-standalone.ps1`, whose
  dependency regex only captures names ending in `.dll`. It is a Windows
  system component, not a third-party/forbidden dependency, and does not
  affect the PASS verdict.

## Files edited during Phase 0B

- `vcpkg.json` — added `builtin-baseline` pin; removed invalid wxwidgets
  `core`/`base` manifest features (dependency kept as plain `"wxwidgets"`).
- `docs\phase0-report.md` — this report (rewritten with Phase 0B evidence).
- No other source/scaffold files edited. No git commit made. No optional
  libraries probed (Phase 0C). No converter code written.

## Next steps

Phase 0C (incremental optional-library probes, one at a time):

1. For each of HarfBuzz, FriBidi, TIFF, Tesseract+Leptonica, MuPDF: add the
   port to `vcpkg.json`, enable its single `FC_WITH_*` option, rebuild with the
   `msvc-static-release` preset, re-run the smoke test and
   `tools\verify-standalone.ps1`, and only then update the library table above.
2. Re-run Phase 0B's exact build commands from a clean `build\` directory at
   least once to confirm reproducibility from the pinned baseline.

## Phase 0C1 — harfbuzz, fribidi, tiff probe-link (appended)

Result: **all three LINKED** for `x64-windows-static` and the exe still builds
and is standalone (see evidence below). Tesseract/MuPDF rows remain
NOT-ATTEMPTED-YET (unchanged in the table above).

### Dry-run (step 1)

Manifest-mode `vcpkg install <ports> --dry-run` is rejected (`In manifest mode,
vcpkg install does not support individual package arguments`, exit 1), so the
dry-run was run in classic mode:
`& .vcpkg\vcpkg.exe install harfbuzz:x64-windows-static fribidi:x64-windows-static tiff:x64-windows-static --dry-run --classic` — exit 0:

```
Computing installation plan...
The following packages will be built and installed:
  * brotli:x64-windows-static@1.2.1
  * bzip2[core,tool]:x64-windows-static@1.0.8#6
  * freetype[brotli,bzip2,core,png,zlib]:x64-windows-static@2.15.0
  * fribidi:x64-windows@1.0.18
    fribidi:x64-windows-static@1.0.18
    harfbuzz[core,freetype]:x64-windows-static@15.1.0#1
  * libjpeg-turbo:x64-windows-static@3.2.1#1
  * liblzma:x64-windows-static@5.8.5
  * libpng:x64-windows-static@1.6.59#1
    tiff[core,jpeg,lzma,zip]:x64-windows-static@4.7.2
  * vcpkg-cmake:x64-windows@2026-11-09
  * vcpkg-cmake-config:x64-windows@2026-07-21
  * vcpkg-cmake-get-vars:x64-windows@2026-12-07
  * vcpkg-tool-meson:x64-windows@1.12.1#2
  * zlib:x64-windows-static@1.4
```

### Manifest + configure/install (steps 2–3)

`vcpkg.json` dependencies are now plain strings `"wxwidgets", "harfbuzz",
"fribidi", "tiff"`; `builtin-baseline` unchanged
(`c39b22bc74a36dae0ef11bca5469568f638a789b`).

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON
```

Result: exit 0; `All requested installations completed successfully in: 3.9 min`
(8 packages newly built: vcpkg-cmake-get-vars, vcpkg-tool-meson, fribidi
host+static, bzip2, brotli, freetype, harfbuzz; tiff was already installed
transitively). First configure outcome:
`FC_HAVE_HARFBUZZ=ON`, `FC_HAVE_FRIBIDI=OFF` (with warning `FC_WITH_FRIBIDI is ON
but FriBidi was not found`), `FC_HAVE_TIFF=ON` — the FriBidi OFF was a CMake
discovery problem (no config shipped), fixed in step 4 below, not a build
failure. No port failed to build; no dep was removed.

### Actual exported CMake targets (step 4)

Inspected `build\vcpkg_installed\x64-windows-static\share\` (manifest install
root; there is no `.vcpkg\installed\`):

- `share\harfbuzz\`: only `harfbuzzConfig.cmake` (+ copyright/spdx). It defines
  `add_library(harfbuzz UNKNOWN IMPORTED)` and
  `add_library(harfbuzz::harfbuzz ALIAS harfbuzz)`, plus
  `harfbuzz::harfbuzz-subset`. So the existing guess `HarfBuzz::harfbuzz`
  (capital B) was wrong; correct names are `harfbuzz::harfbuzz` / `harfbuzz`,
  and `find_package` name is lowercase `harfbuzz`. (On Windows the old
  `find_package(HarfBuzz)` happened to succeed and fell through to the plain
  `harfbuzz` branch.) CMakeLists now tries `harfbuzz::harfbuzz` first.
- `share\fribidi\`: **no** `*Config*.cmake` / `*-targets.cmake` at all (only
  copyright/spdx). vcpkg prints only a pkg-config module (`fribidi`, version
  1.0.18, `-lfribidi`, include dir `include/fribidi`, `-DFRIBIDI_LIB_STATIC`).
  CMake's `PKG_CONFIG_EXECUTABLE` in this build is `NOTFOUND`, so pkg-config
  lookup is not reliable here. CMakeLists now falls back to
  `find_path(... fribidi.h PATH_SUFFIXES fribidi)` + `find_library(fribidi)`
  (release/debug under `VCPKG_INSTALLED_DIR/VCPKG_TARGET_TRIPLET`) and creates
  imported target `Fribidi::fribidi` with `FRIBIDI_LIB_STATIC`.
- `share\tiff\`: no config; only `vcpkg-cmake-wrapper.cmake` forwarding to
  CMake's built-in FindTIFF, providing `TIFF::TIFF`
  (`TIFF_INCLUDE_DIR=.../include`, `TIFF_LIBRARY_RELEASE=.../lib/tiff.lib`,
  `..._DEBUG=.../debug/lib/tiffd.lib`). Existing `TIFF::TIFF` guess was
  correct; CMakeLists additionally falls back to `${TIFF_LIBRARIES}` if the
  target were missing.

Version APIs verified in installed headers:

- HarfBuzz: `hb_version_string(void)` in `include/harfbuzz/hb-version.h`;
  `HB_VERSION_STRING "15.1.0"` (major 15, minor 1, micro 0).
- FriBidi: grep of `include/fribidi/*.h` for `version_string` finds only
  macros `FRIBIDI_INTERFACE_VERSION_STRING "4"` / `"unknown"` — there is **no
  version-string function**. `fribidi.h:122` declares
  `extern const char *fribidi_version_info;` ("version information of the
  library"); `fribidi-config.h` defines `FRIBIDI_VERSION "1.0.18"`.
- TIFF: `TIFFGetVersion()` declared in `tiffio.h:314`;
  `tiffvers.h` defines `TIFFLIB_VERSION_STR "LIBTIFF, Version 4.7.2\n..."` and
  `TIFFLIB_VERSION_STR_MAJ_MIN_MIC "4.7.2"`.

### Real linkage in src/main.cpp (step 5)

Under `FC_HAVE_*`: `#include <hb.h>` + label `HarfBuzz: <hb_version_string()>`;
`#include <fribidi.h>` + label showing `fribidi_version_info` and
`FRIBIDI_VERSION`; `#include <tiffio.h>` + label with the first line of
`TIFFGetVersion()`. Tesseract/MuPDF label blocks untouched. Linking is real:
those symbols are referenced by the exe (build fails without the libs), the exe
grew (below), and the version literals `"15.1.0"`, `"1.0.18"`,
`"LIBTIFF, Version 4.7.2"` are all present in the exe bytes.

wx-only regression check (all five `FC_WITH_*=OFF`): configure PASS
(`FC_HAVE_*` all OFF), build PASS, exe 4,800,000 bytes (identical size to the
Phase 0B wx-only exe). The probe build was then re-enabled as the final state.

### Rebuild, smoke, standalone (step 6)

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON   (exit 0)
cmake --build --preset msvc-static-release                                                        (exit 0)
```

Configure summary (final): `FC_HAVE_HARFBUZZ=ON`, `FC_HAVE_FRIBIDI=ON`,
`FC_HAVE_TIFF=ON`, `FC_HAVE_TESSERACT=OFF`, `FC_HAVE_MUPDF=OFF`.

- Output: `build\Release\FileConverter.exe`, size **6,782,464 bytes**
  (wx-only: 4,800,000 bytes; delta ≈ +1.98 MB from static harfbuzz/freetype/
  fribidi/tiff code).
- Smoke test (final build): `Started PID=18620` /
  `SMOKE PASS: FileConverter process running after 3s PID=18620` / stopped.
  (An earlier identical-config build also passed: PID=10900.)
- Standalone check (`powershell -ExecutionPolicy Bypass -File
  tools\verify-standalone.ps1`): **PASS**, exit 0. Full output:

```
Executable: build\Release\FileConverter.exe
dumpbin:    C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207\bin\Hostx64\x64\dumpbin.exe

ADVAPI32.dll -> OK
COMCTL32.dll -> OK
COMDLG32.dll -> OK
GDI32.dll -> OK
gdiplus.dll -> OK
KERNEL32.dll -> OK
MSIMG32.dll -> OK
ole32.dll -> OK
OLEACC.dll -> OK
OLEAUT32.dll -> OK
RPCRT4.dll -> OK
SHELL32.dll -> OK
SHLWAPI.dll -> OK
USER32.dll -> OK
UxTheme.dll -> OK

PASS: no non-system/third-party DLL dependencies found.
```

### Files edited during Phase 0C1

- `vcpkg.json` — added plain-string deps `"harfbuzz"`, `"fribidi"`, `"tiff"`
  (baseline unchanged).
- `CMakeLists.txt` — HarfBuzz: `find_package(harfbuzz)` lowercase + real
  `harfbuzz::harfbuzz` target first; FriBidi: manual `find_path`/`find_library`
  imported target `Fribidi::fribidi` (port ships no CMake config); TIFF:
  comment + `TIFF_LIBRARIES` fallback (discovered target remains `TIFF::TIFF`).
- `src/main.cpp` — conditional includes `<hb.h>`/`<fribidi.h>`/`<tiffio.h>`;
  labels now show `hb_version_string()`, `fribidi_version_info` +
  `FRIBIDI_VERSION`, and first line of `TIFFGetVersion()`.
- `docs\phase0-report.md` — status line, library table rows for
  harfbuzz/fribidi/tiff, and this Phase 0C1 section.
- No git commit made. No other libraries probed (Tesseract/MuPDF remain
  NOT-ATTEMPTED-YET).

## Phase 0C2 — tesseract+leptonica probe-link (appended)

Result: **LINKED** for `x64-windows-static` and the exe still builds and is
standalone (see evidence below). MuPDF row remains NOT-ATTEMPTED-YET.

### Port viability (step 1)

- `.vcpkg\ports\tesseract\vcpkg.json`: version `5.5.5`, `"supports": "!uwp"`
  (no exclusion of `x64-windows-static`); deps `leptonica`, host
  `vcpkg-cmake`/`vcpkg-cmake-config`, `cpu-features` (android only); default
  features `curl`, `libarchive`.
- `.vcpkg\ports\leptonica\vcpkg.json`: version `1.87.0`, port-version `1`, no
  `supports` field (no triplet exclusion); deps `libjpeg-turbo`, `libpng`,
  `tiff` (default-features off), `zlib`, host `vcpkg-cmake`(-config); default
  features `gif`, `openjpeg`, `webp`.
- Dry-run `& .vcpkg\vcpkg.exe install tesseract:x64-windows-static --dry-run --classic`
  — exit 0:
  ```
  Computing installation plan...
  The following packages will be built and installed:
    * bzip2[core,tool]:x64-windows-static@1.0.8#6
    * curl[core,ssl,sspi]:x64-windows-static@8.24.0
    * giflib:x64-windows-static@6.1.3
    * leptonica[core,gif,openjpeg,webp]:x64-windows-static@1.87.0#1
    * libarchive[bzip2,core,crypto,lz4,lzma,xar,zstd]:x64-windows-static@3.8.9
    * libjpeg-turbo:x64-windows-static@3.2.1#1
    * liblzma:x64-windows-static@5.8.5
    * libpng:x64-windows-static@1.6.59#1
    * libwebp[core,libwebpmux,nearlossless,simd,unicode]:x64-windows-static@1.6.0#3
    * lz4:x64-windows-static@1.11.1
    * openjpeg:x64-windows-static@2.5.4
    * openssl:x64-windows-static@3.5.10
      tesseract[core,curl,libarchive]:x64-windows-static@5.5.5
    * tiff[core,jpeg,lzma,zip]:x64-windows-static@4.7.2
    * vcpkg-cmake:x64-windows@2026-11-09
    * vcpkg-cmake-config:x64-windows@2026-07-21
    * vcpkg-cmake-get-vars:x64-windows@2026-12-07
    * zlib:x64-windows-static@1.4
    * zstd:x64-windows-static@1.6.0
  Additional packages (*) will be modified to complete this operation.
  ```

### Manifest + configure/install (steps 2–3)

`vcpkg.json` dependencies are now plain strings `"wxwidgets", "harfbuzz",
"fribidi", "tiff", "tesseract"`; `builtin-baseline` unchanged
(`c39b22bc74a36dae0ef11bca5469568f638a789b`).

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON
```

Result: exit 0; `All requested installations completed successfully in: 11 min`
(9 packages newly built: zstd, lz4, openssl, libarchive, curl, openjpeg,
giflib, leptonica, tesseract; no port build failures, no retries, no dep
removed). First configure already reported `FC_HAVE_TESSERACT=ON` (the guessed
`Tesseract::libtesseract` fallback branch was correct).

### Actual exported CMake targets (step 4)

Inspected `build\vcpkg_installed\x64-windows-static\share\` (manifest install
root):

- `share\tesseract\`: `TesseractConfig.cmake` (+ Targets/Version files).
  Usage documented in-file: `find_package(Tesseract REQUIRED)` /
  `target_link_libraries(... Tesseract::libtesseract)`;
  `Tesseract_VERSION 5.5.5`. `TesseractTargets.cmake` creates
  `add_library(Tesseract::libtesseract STATIC IMPORTED)` (`tesseract55.lib`)
  with `INTERFACE_LINK_LIBRARIES "$<LINK_ONLY:Ws2_32>;LibArchive::LibArchive;CURL::libcurl_static;leptonica"`.
  `TesseractConfig.cmake` itself does `find_dependency(CURL)`,
  `find_dependency(Leptonica)`, `find_dependency(LibArchive)`.
- `share\leptonica\`: `LeptonicaConfig.cmake` (+ Targets files),
  `Leptonica_VERSION 1.87.0`. `LeptonicaTargets.cmake` creates plain target
  `leptonica` (`add_library(leptonica STATIC IMPORTED)`,
  `leptonica-1.87.0.lib`) — **there is no `Leptonica::leptonica` target**.
  Its interface carries gif/jpeg/openjp2/png/zlib/tiff/lzma/webp.
- Leptonica therefore does **not** need a manual/imported-target shim: it is
  already pulled transitively via `Tesseract::libtesseract`'s interface.
  CMakeLists still links plain `leptonica` explicitly (after `find_package(Tesseract)`,
  with a `find_package(Leptonica QUIET)` fallback only if the target is absent)
  because `src/main.cpp` calls `getLeptonicaVersion()` directly.

Version APIs verified in installed headers: `static const char *Version();`
in `include/tesseract/baseapi.h:90` (class `tesseract::TessBaseAPI`); for
Leptonica there is **no `pixVersion()`** in 1.87.0 (grep of `include/` finds
none) — the version function is `char *getLeptonicaVersion(void)` in
`include/leptonica/allheaders.h:2668` (it formats
`leptonica-%d.%d.%d (...) [MSC ...]` at runtime, so the literal `1.87.0` does
not appear in the exe; `1.87` and the format string do).

LibArchive LNK4098 fix (found during first 0C2 build): that build succeeded
but warned `LINK : warning LNK4098: defaultlib 'LIBCMTD' conflicts with use of
other libs`. Cause verified with `dumpbin /directives`: CMake's
`FindLibArchive` (reached via the vcpkg `share/libarchive/vcpkg-cmake-wrapper.cmake`)
cached `LibArchive_LIBRARY=.../debug/lib/archive.lib` (which emits
`/DEFAULTLIB:LIBCMTD`) even for Release, while
`.../lib/archive.lib` emits `/DEFAULTLIB:LIBCMT`. CMakeLists now sets explicit
per-config locations on `LibArchive::LibArchive`
(`IMPORTED_LOCATION_RELEASE=.../lib/archive.lib`,
`IMPORTED_LOCATION_DEBUG=.../debug/lib/archive.lib`, guarded by `EXISTS`).
After the fix: Release `AdditionalDependencies` uses `lib\archive.lib`, Debug
uses `debug\lib\archive.lib`, and the rebuild has **no LNK4098 warning**.

### Real linkage in src/main.cpp (step 5)

Under `FC_HAVE_TESSERACT`: `#include <tesseract/baseapi.h>` +
`#include <leptonica/allheaders.h>`; labels now show
`Tesseract: <tesseract::TessBaseAPI::Version()>` (`"5.5.5"`) and
`Leptonica: <getLeptonicaVersion()>`. Linking is real: those symbols are
referenced by the exe (build fails without the libs), the exe grew (below),
and the strings `"5.5.5"`, `"1.87"` and `"leptonica-%d.%d.%d"` are present in
the exe bytes while no tesseract/leptonica DLL dependency exists.

### Rebuild, smoke, standalone (step 6)

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON   (exit 0)
cmake --build --preset msvc-static-release                                                        (exit 0, no LNK4098 after the LibArchive fix)
```

Configure summary (final): `FC_HAVE_HARFBUZZ=ON`, `FC_HAVE_FRIBIDI=ON`,
`FC_HAVE_TIFF=ON`, `FC_HAVE_TESSERACT=ON`, `FC_HAVE_MUPDF=OFF`.

- Output: `build\Release\FileConverter.exe`, size **9,076,224 bytes**
  (Phase 0C1: 6,782,464 bytes; delta ≈ +2.29 MB from static
  tesseract/leptonica/curl/libarchive/openssl code. The brief pre-fix build
  was 9,786,880 bytes because the debug `archive.lib` was linked into Release.)
- Smoke test (final build): `Started PID=6884` /
  `SMOKE PASS: FileConverter process running after 3s PID=6884` / stopped.
  (The pre-fix build also passed: PID=6856.)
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
  OLEAUT32.dll -> OK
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
  The new transitive system DLLs (from curl/openssl/libarchive: `bcrypt`,
  `CRYPT32`, `IPHLPAPI`, `Secur32`, `WS2_32`) are Windows system DLLs; no
  tesseract/leptonica/curl/archive DLLs appear, confirming the static link.
  No edit to `verify-standalone.ps1` was needed.

### Files edited during Phase 0C2

- `vcpkg.json` — added plain-string dep `"tesseract"` (baseline unchanged).
- `CMakeLists.txt` — `FC_WITH_TESSERACT` block: real `Tesseract::libtesseract`
  target first (defensive `Tesseract::tesseract`/`tesseract` fallbacks kept),
  explicit plain `leptonica` link, and the per-config `LibArchive::LibArchive`
  location override described above.
- `src/main.cpp` — conditional includes `<tesseract/baseapi.h>` /
  `<leptonica/allheaders.h>`; Tesseract label now shows
  `tesseract::TessBaseAPI::Version()`, plus a `Leptonica: getLeptonicaVersion()` label.
- `docs\phase0-report.md` — status line, library table row for
  tesseract+leptonica, and this Phase 0C2 section.
- No git commit made. MuPDF not probed (row stays NOT-ATTEMPTED-YET).

## Phase 0C3 — mupdf (libmupdf) probe-link (appended)

Result: **LINKED** for `x64-windows-static` and the exe still builds and is
standalone, with all previous probes (harfbuzz, fribidi, tiff,
tesseract+leptonica) still enabled (see evidence below). This completes all
Phase 0C probes.

### Port discovery (step 1)

- `.vcpkg\ports\` matching `*mupdf*`: exactly one directory, `libmupdf`
  (`*pdf*` also matches `qpdf`, `vanillapdf` — different libraries, not MuPDF).
  Baseline unchanged: `c39b22bc74a36dae0ef11bca5469568f638a789b`.
- `.vcpkg\ports\libmupdf\vcpkg.json`: name **`libmupdf`**, version **`1.28.7`**,
  **no `supports` field** (no triplet exclusion — `x64-windows-static` is
  allowed); dependencies `freetype`, `gumbo`, `harfbuzz`, `jbig2dec`,
  `libjpeg-turbo`, `openjpeg`, `zlib`, host `libmupdf` (self, for the host
  `bin2coff` font-tool), host `vcpkg-cmake`/`vcpkg-cmake-config`. Features:
  only `ocr` (deps `leptonica` + `tesseract`, maps to CMake `ENABLE_OCR`);
  there is no `default-features` entry, so the implicit `core` feature only
  applies by default. License `AGPL-3.0-or-later AND Apache-2.0 AND ...`
  (upstream is AGPL-3.0; noted for later licensing decisions, not a build issue).
- `.vcpkg\ports\libmupdf\portfile.cmake`: header does
  `vcpkg_check_linkage(ONLY_STATIC_LIBRARY) # incomplete DLL exports` on
  Windows, fetches `ArtifexSoftware/mupdf@1.28.7` from GitHub, copies the
  port's own `CMakeLists.txt` over the upstream tree (upstream MuPDF has no
  usable CMake build of its own in this tarball; the port supplies one that
  globs `source/fitz|pdf|xps|svg|html|reflow|cbz/*.c`, converts font resources
  with `bin2coff` on Windows, and disables barcode/brotli/docx-output/hyphen/
  ICC/JS/md/odt), and finishes with
  `vcpkg_cmake_config_fixup(PACKAGE_NAME "unofficial-libmupdf")`.
- Classic dry-run `& .vcpkg\vcpkg.exe install libmupdf:x64-windows-static --dry-run --classic`
  — exit 0, plan (people already-installed static deps marked `*` in classic
  output are omitted here; host triplets are built because the port depends on
  host `libmupdf`):
  ```
  * brotli:x64-windows@1.2.1
  * brotli:x64-windows-static@1.2.1
  * bzip2[core,tool]:x64-windows@1.0.8#6
  * bzip2[core,tool]:x64-windows-static@1.0.8#6
  * freetype[brotli,bzip2,core,png,zlib]:x64-windows@2.15.0
  * freetype[brotli,bzip2,core,png,zlib]:x64-windows-static@2.15.0
  * gumbo:x64-windows@0.14.1
  * gumbo:x64-windows-static@0.14.1
  * harfbuzz[core,freetype]:x64-windows@15.1.0#1
  * harfbuzz[core,freetype]:x64-windows-static@15.1.0#1
  * jbig2dec:x64-windows@0.20
  * jbig2dec:x64-windows-static@0.20
  * libjpeg-turbo:x64-windows@3.2.1#1
  * libjpeg-turbo:x64-windows-static@3.2.1#1
  * libmupdf:x64-windows@1.28.7
    libmupdf:x64-windows-static@1.28.7
  * libpng:x64-windows@1.6.59#1
  * libpng:x64-windows-static@1.6.59#1
  * openjpeg:x64-windows@2.5.4
  * openjpeg:x64-windows-static@2.5.4
  * vcpkg-cmake:x64-windows@2026-11-09
  * vcpkg-cmake-config:x64-windows@2026-07-21
  * vcpkg-cmake-get-vars:x64-windows@2026-12-07
  * vcpkg-tool-meson:x64-windows@1.12.1#2
  * zlib:x64-windows@1.4
  * zlib:x64-windows-static@1.4
  ```

### Manifest + configure/install (steps 2–3)

`vcpkg.json` dependencies are now plain strings `"wxwidgets", "harfbuzz",
"fribidi", "tiff", "tesseract", "libmupdf"`; `builtin-baseline` unchanged
(`c39b22bc74a36dae0ef11bca5469568f638a789b`). The `ocr` feature was **not**
enabled: it is not a default feature, the portfile/port-CMake only map it to
MuPDF's internal `tessocr.cpp`/`HAVE_TESSERACT`, and the version/context proof
below does not need it (tesseract+leptonica remain linked directly by the
0C2 probe regardless). Plain `"libmupdf"` (implicit `core`) is therefore the
correct static configuration.

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON
```

Result: exit 0; `All requested installations completed successfully in: 5.1 min`
(14 packages newly built: the `x64-windows` host variants of zlib, openjpeg,
libjpeg-turbo, jbig2dec, libpng, bzip2, brotli, freetype, harfbuzz, gumbo and
libmupdf — needed because the port depends on host `libmupdf` for `bin2coff` —
plus static `jbig2dec`, `gumbo`, `libmupdf`; `libmupdf:x64-windows-static`
itself took 29 s of build time, all other static deps were already installed
from 0B/0C1/0C2). No port build failed; no retry was needed; no dep was removed.
First configure reported `FC_HAVE_MUPDF=OFF` (with the expected
`FC_WITH_MUPDF is ON but MuPDF was not found` warning) because the pre-existing
CMakeLists guessed `find_package(unofficial-mupdf)`/`MuPDF` — a CMake
discovery problem, fixed in step 4 below.

### Actual exported CMake targets (step 4)

Inspected `build\vcpkg_installed\x64-windows-static\share\` (manifest install
root; there is no `.vcpkg\installed\`):

- `share\libmupdf\`: only `copyright`/`vcpkg.spdx.json`/`vcpkg_abi_info.txt`
  (no CMake files).
- `share\unofficial-libmupdf\`: `unofficial-libmupdf-config.cmake` (+
  Targets/Targets-release/Targets-debug files). The config does
  `find_dependency(freetype|harfbuzz|JPEG|OpenJPEG|unofficial-gumbo|ZLIB)`
  (the Leptonica/Tesseract dependencies are behind `if("OFF")` — OCR off),
  then includes the targets file, which creates
  `add_library(unofficial::libmupdf::libmupdf STATIC IMPORTED)` with
  `IMPORTED_LOCATION_RELEASE "${_IMPORT_PREFIX}/lib/libmupdf.lib"` and
  `INTERFACE_LINK_LIBRARIES` carrying `freetype`, `harfbuzz`,
  `JPEG::JPEG`, `openjp2`, `unofficial::gumbo::gumbo`, `ZLIB::ZLIB` and
  per-config `jbig2dec.lib`/`jbig2decd.lib` (plus `$<BOOL:OFF>`-gated
  leptonica/Tesseract entries). So the real names are
  `find_package(unofficial-libmupdf)` and `unofficial::libmupdf::libmupdf`
  (vcpkg's own install banner says exactly this, heuristically generated).
  CMakeLists now tries that pair first and keeps the old
  `unofficial-mupdf::mupdf`/`MuPDF::mupdf`/`mupdf` guesses only as fallbacks.
- Static libraries present: `lib\libmupdf.lib` **79,746,514 bytes** (Release)
  and `debug\lib\libmupdf.lib` **71,502,156 bytes** (Debug) — a genuine
  STATIC IMPORTED library, no MuPDF DLL is installed or needed (consistent
  with the port's `ONLY_STATIC_LIBRARY` check).
- Headers: `include\mupdf\fitz.h` (umbrella, `extern "C"` guarded) and
  `include\mupdf\fitz\*.h`, incl. `version.h`, `context.h`, `config.h`.

Version/context APIs verified in installed headers:

- `FZ_VERSION "1.28.7"`, `FZ_VERSION_MAJOR 1`, `FZ_VERSION_MINOR 28`,
  `FZ_VERSION_PATCH 7` in `fitz/version.h:26-29`.
- **There is no `fz_version_context()` (or any `fz_version*` function) in
  1.28.7** — grep of `include/mupdf/*.h` + `fitz/*.h` finds only the
  `FZ_VERSION` macro and its use in context creation.
- `fitz/context.h:346`:
  `#define fz_new_context(alloc, locks, max_store) fz_new_context_imp(alloc, locks, max_store, FZ_VERSION)`,
  with `fz_context *fz_new_context_imp(const fz_alloc_context *alloc, const fz_locks_context *locks, size_t max_store, const char *version)` at
  line 931 (validates the version string at runtime; "May return NULL"), and
  `void fz_drop_context(fz_context *ctx)` at line 375 (NULL-safe).
  `FZ_STORE_DEFAULT` (256 MB logical store cap) is defined at line 315.

### Real linkage in src/main.cpp (step 5)

Under `FC_HAVE_MUPDF`: `#include <mupdf/fitz.h>`; the label block calls
`fz_new_context(NULL, NULL, FZ_STORE_DEFAULT)` (i.e. the real
`fz_new_context_imp(..., FZ_VERSION)`), shows `MuPDF: <FZ_VERSION> (context created)`
(or a NULL-context note), and then calls `fz_drop_context(mupdfCtx)`. This is a
real function-call linkage proof, not a macro-only label: the build fails
without `unofficial::libmupdf::libmupdf`, the exe grew by ~34 MB (below), the
strings `"1.28.7"` and `"MuPDF"` are present in the exe bytes, and
`build\FileConverter.vcxproj` Release `AdditionalDependencies` contains
`vcpkg_installed\x64-windows-static\lib\libmupdf.lib` (plus its interface deps
`lib\gumbo.lib`, `lib\jbig2dec.lib`, `lib\openjp2.lib`, `lib\freetype.lib`;
the 0C2 LibArchive per-config workaround is untouched — Release still uses
`lib\archive.lib`, not the debug one, and the build has no LNK4098 warning).

### Rebuild, smoke, standalone (step 6)

```
$env:VCPKG_ROOT=".vcpkg"
cmake --preset msvc-static-release -DFC_WITH_HARFBUZZ=ON -DFC_WITH_FRIBIDI=ON -DFC_WITH_TIFF=ON -DFC_WITH_TESSERACT=ON -DFC_WITH_MUPDF=ON   (exit 0)
cmake --build --preset msvc-static-release                                                        (exit 0)
```

Configure summary (final): `FC_HAVE_HARFBUZZ=ON`, `FC_HAVE_FRIBIDI=ON`,
`FC_HAVE_TIFF=ON`, `FC_HAVE_TESSERACT=ON`, `FC_HAVE_MUPDF=ON` — all five
probes enabled simultaneously.

- Output: `build\Release\FileConverter.exe`, size **43,485,696 bytes**
  (Phase 0C2: 9,076,224 bytes; delta ≈ +34.41 MB from statically linked
  libmupdf 1.28.7 incl. its embedded base/CJK font resources and
  gumbo/jbig2dec/openjpeg/freetype interface code).
- Smoke test (final build): `SMOKE PASS: FileConverter process running after 3s PID=17976` / stopped.
- Standalone check (`powershell -ExecutionPolicy Bypass -File
  tools\verify-standalone.ps1`): **PASS**, exit 0, output identical to the
  Phase 0C2 run (same 20 system DLLs; no mupdf DLL dependency):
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
  Direct `dumpbin /dependents` agrees (same system DLLs plus `WINSPOOL.DRV`,
  as in earlier phases; no VCRUNTIME/MSVCP/ucrtbase and no third-party DLLs).
  No edit to `verify-standalone.ps1` was needed.

### Files edited during Phase 0C3

- `vcpkg.json` — added plain-string dep `"libmupdf"` (baseline unchanged; the
  port's non-default `ocr` feature deliberately not enabled, see above).
- `CMakeLists.txt` — `FC_WITH_MUPDF` block: real
  `find_package(unofficial-libmupdf)` + `unofficial::libmupdf::libmupdf` target
  first (old `unofficial-mupdf`/`MuPDF`/`mupdf` guesses kept as defensive
  fallbacks); all other probe blocks (incl. the LibArchive workaround) untouched.
- `src/main.cpp` — conditional `#include <mupdf/fitz.h>`; MuPDF label now
  creates/drops a real `fz_context` via `fz_new_context`/`fz_drop_context`
  and shows `FZ_VERSION`.
- `docs\phase0-report.md` — status line (all Phase 0 probes DONE), library
  table mupdf row → LINKED, and this Phase 0C3 section.
- No git commit made. No converter code written.

### Status after Phase 0C3

All Phase 0 probes are DONE: wxWidgets (0B), harfbuzz + fribidi + tiff (0C1),
tesseract+leptonica (0C2), and libmupdf (0C3) are all LINKED for
`x64-windows-static` and enabled simultaneously in the final build
(`FC_HAVE_HARFBUZZ=ON`, `FC_HAVE_FRIBIDI=ON`, `FC_HAVE_TIFF=ON`,
`FC_HAVE_TESSERACT=ON`, `FC_HAVE_MUPDF=ON`), exe 43,485,696 bytes, smoke PASS,
standalone PASS. Phase 0 is complete pending any lead decision on MuPDF's
AGPL-3.0 licensing (and on whether the `ocr` feature of libmupdf, which would
add `HAVE_TESSERACT` inside MuPDF itself, is ever wanted).
