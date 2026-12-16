cmake_minimum_required(VERSION 3.24)
project(FileConverter LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(wxWidgets REQUIRED COMPONENTS core base)

add_executable(FileConverter WIN32 src/main.cpp)

# wx-free core layer (Phase 1A). Options/Job/IConverter are header-only.
set(FC_CORE_SOURCES
    src/core/DocumentModel.cpp
    src/core/Formats.cpp
    src/core/ConverterRegistry.cpp
    src/core/RegisterConverters.cpp
    src/core/Settings.cpp
    src/core/ConvertService.cpp
    src/core/JobQueue.cpp
    # Phase 3E1a OCR service (factory + image bytes -> paragraphs).
    # Compiled into every target; references TesseractEngine only
    # under FC_HAVE_OCR_TESSERACT (see the Tesseract block below).
    src/ocr/OcrService.cpp
    # Phase 3B2: ZIP writer util (like ZipReader.cpp below it needs
    # ZLIB::ZLIB; linked explicitly to every target compiling it --
    # see the Phase 3B2 block at the find_package(ZLIB) call below).
    # Unconditional: zlib is an explicit vcpkg dependency.
    src/util/ZipWriter.cpp
    # Phase 4A1: OLE/CFB read-only parser util. Pure stdlib, so it
    # joins this unconditional list (no new dependencies).
    src/util/OleCompoundFile.cpp)
target_sources(FileConverter PRIVATE ${FC_CORE_SOURCES})
target_sources(FileConverter PRIVATE src/app/App.cpp src/gui/MainFrame.cpp src/gui/SettingsPanel.cpp)
# Application icon (FileConverter only; core_smoke/pdf_smoke deliberately get none).
target_sources(FileConverter PRIVATE assets/app.rc)

# Phase 2A parsers (Text/Markdown -> fc::Document). TextDecode.hpp is a
# header-only internal helper shared by both parsers. Not yet registered
# with ConverterRegistry in the GUI (later phase).
# Phase 4A2: DocParser (legacy Word .doc) is pure stdlib +
# OleCompoundFile + TextDecode, so it joins this unconditional base
# list like the other parsers (no new dependencies, no guard).
set(FC_PARSER_SOURCES
    src/parsers/TextDecode.hpp
    src/parsers/TextParser.cpp
    src/parsers/MarkdownParser.cpp
    src/parsers/CsvParser.cpp
    src/parsers/DocParser.cpp
    # Phase 4B: XlsParser (legacy Excel .xls, BIFF8) is pure stdlib +
    # OleCompoundFile + TextDecode + ExcelNumberFormat, so both it and
    # ExcelNumberFormat.cpp join this unconditional base list (the latter
    # was previously compiled only with the pugixml-gated XlsxParser).
    src/parsers/ExcelNumberFormat.cpp
    src/parsers/XlsParser.cpp)
target_sources(FileConverter PRIVATE ${FC_PARSER_SOURCES})

# Phase 2B PDF renderer (Document -> PDF). Added to FileConverter below,
# only when HarfBuzz (and Leptonica, via Tesseract) are available.
set(FC_RENDERER_SOURCES
    src/renderers/PdfRenderer.cpp)

# Phase 3B1 pure-stdlib renderers (Document -> Text/Markdown/Csv),
# plus Phase 3B2 DocxWriter (Document -> .docx) and Phase 3B3
# XlsxWriter (Document -> .xlsx). Both writers need only ZipWriter
# (FC_CORE_SOURCES above, unconditional) and manual XML
# string building -- no pugixml -- so they join this unconditional list
# rather than the FC_HAVE_DOCX_PARSER guard used by the parser (see
# the Phase 3B2 ZLIB link block below). Added to FileConverter here,
# to core_smoke in the FC_BUILD_TESTS block below, and to pdf_smoke
# in its own block further down.
set(FC_RENDERER_SOURCES_BASE
    src/renderers/TextWriter.cpp
    src/renderers/MarkdownWriter.cpp
    src/renderers/CsvWriter.cpp
    src/renderers/DocxWriter.cpp
    src/renderers/XlsxWriter.cpp)
target_sources(FileConverter PRIVATE ${FC_RENDERER_SOURCES_BASE})
set(FC_HAVE_PDF_RENDERER OFF)

# Phase 3A PDF parser (PDF -> Document, PDFium text extraction since
# migration Phase 5). Kept out of FC_PARSER_SOURCES so core_smoke does
# not pull it in: the source and the FC_HAVE_PDF_PARSER compile
# definition go only to FileConverter and pdf_smoke, and only when
# the pdfium target exists (see the FC_WITH_PDFIUM block and the
# pdf_smoke block below).
set(FC_PARSER_SOURCES_PDF
    src/parsers/PdfParser.cpp)
set(FC_HAVE_PDF_PARSER OFF)
set(FC_HAVE_SVG_PARSER OFF)

# Phase 3B5 SvgImageParser (SVG -> PNG ImageBlock via resvg
# rasterization + Leptonica PNG encode). Like PdfParser above, the
# source and the FC_HAVE_SVG_PARSER compile definition go only to
# FileConverter and pdf_smoke, and only when the resvg::resvg target
# exists (see the FC_WITH_RESVG block and the pdf_smoke block below).
# Transitional note (migration Phase 4): SvgImageParser now requires
# resvg instead of MuPDF (PdfParser moved to PDFium in Phase 5). It
# also needs Leptonica (plain `leptonica`
# target from the Tesseract block) for the PNG encode, so the
# FileConverter addition is additionally guarded on that target;
# pdf_smoke is already leptonica-gated by its outer condition.
# core_smoke gets neither source nor define.
set(FC_PARSER_SOURCES_RESVG
    src/parsers/SvgImageParser.cpp)

# Phase 3B4 ImageWriter (Document -> PNG/JPEG via PdfRenderer + PDFium
# rasterization + Leptonica encode). Like PdfParser above, the
# source and the FC_HAVE_IMAGE_RENDERER compile definition go only
# to FileConverter and pdf_smoke, and only when the pdfium target
# exists (see the FC_WITH_PDFIUM block and the pdf_smoke block
# below). Transitional note (migration phases 3-5): ImageWriter and
# PdfParser (above) now require PDFium and SvgImageParser (above)
# requires resvg instead of MuPDF. ImageWriter
# also needs Leptonica (plain `leptonica` target from the Tesseract
# block, which runs before the PDFium block), so its addition is
# additionally guarded on that target; pdf_smoke is already
# leptonica-gated by its outer condition. core_smoke gets neither
# source nor define.
set(FC_RENDERER_SOURCES_PDFIUM
    src/renderers/ImageWriter.cpp
    src/renderers/DirectImageWriter.cpp)
set(FC_HAVE_IMAGE_RENDERER OFF)

# Phase 3E1a Tesseract OCR engine (image bytes -> OCR lines). Like
# PdfParser/ImageWriter above, the source and the
# FC_HAVE_OCR_TESSERACT compile definition go only to FileConverter
# and pdf_smoke, and only when the Tesseract::libtesseract target
# exists (see the FC_WITH_TESSERACT block and the pdf_smoke block
# below). OcrService.cpp is in FC_CORE_SOURCES (above) and stubs to
# a null factory without the definition (core_smoke). The embedded
# eng.traineddata resource (assets/tessdata.rc, RT_RCDATA id 1001)
# joins the same two targets, guarded on the data file existing at
# configure time so a missing download falls back to the engine's
# filesystem search instead of failing the resource compile.
set(FC_OCR_SOURCES_TESSERACT
    src/ocr/TesseractEngine.cpp)
set(FC_HAVE_OCR_TESSERACT OFF)

# Phase 3E3 Windows OCR engine (WinRT Windows.Media.Ocr). Like
# TesseractEngine above, the source and the FC_HAVE_WINDOWS_OCR
# compile definition go only to FileConverter and pdf_smoke, and
# only when the configure-time cppwinrt projection generation
# succeeds (see the FC_WITH_WINDOWS_OCR generation block below;
# the generated headers live in ${CMAKE_CURRENT_BINARY_DIR}/winrt_gen
# and are never checked in). OcrService.cpp is in FC_CORE_SOURCES
# and stubs the Windows engine / Auto fallback to nullptr /
# plain Tesseract without the definition (core_smoke).
set(FC_OCR_SOURCES_WINDOWS
    src/ocr/WindowsOcrEngine.cpp)
set(FC_HAVE_WINDOWS_OCR OFF)
set(FC_WINRT_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/winrt_gen")

option(FC_BUILD_TESTS "Build core_smoke test" OFF)
if(FC_BUILD_TESTS)
    add_executable(core_smoke tests/core_smoke.cpp ${FC_CORE_SOURCES})
    target_sources(core_smoke PRIVATE ${FC_PARSER_SOURCES})
    target_sources(core_smoke PRIVATE ${FC_RENDERER_SOURCES_BASE})
    target_include_directories(core_smoke PRIVATE src)
endif()

if(wxWidgets_USE_FILE AND EXISTS "${wxWidgets_USE_FILE}")
    include(${wxWidgets_USE_FILE})
endif()

target_include_directories(FileConverter PRIVATE src ${wxWidgets_INCLUDE_DIRS})
target_link_directories(FileConverter PRIVATE ${wxWidgets_LIBRARY_DIRS})
target_compile_definitions(FileConverter PRIVATE ${wxWidgets_DEFINITIONS})

if(TARGET wx::core)
    target_link_libraries(FileConverter PRIVATE wx::core wx::base)
else()
    target_link_libraries(FileConverter PRIVATE ${wxWidgets_LIBRARIES})
endif()

# Optional libraries (Phase 0 probes; disabled by default).
option(FC_WITH_HARFBUZZ "Enable HarfBuzz probe" OFF)
option(FC_WITH_FRIBIDI "Enable FriBidi probe" OFF)
option(FC_WITH_TIFF "Enable TIFF probe" OFF)
option(FC_WITH_TESSERACT "Enable Tesseract probe" OFF)
option(FC_WITH_PDFIUM "Enable PDFium probe" OFF)
option(FC_WITH_RESVG "Enable resvg probe" OFF)
# Phase 3E3: default ON, but generation is gracefully skipped
# (FC_HAVE_WINDOWS_OCR stays OFF) when cppwinrt.exe / the SDK
# winmd cannot be found -- see the generation block below.
option(FC_WITH_WINDOWS_OCR "Enable Windows OCR (WinRT) via configure-time cppwinrt generation" ON)

set(FC_HAVE_HARFBUZZ OFF)
set(FC_HAVE_FRIBIDI OFF)
set(FC_HAVE_TIFF OFF)
set(FC_HAVE_TESSERACT OFF)
set(FC_HAVE_PDFIUM OFF)
set(FC_HAVE_RESVG OFF)
set(FC_HAVE_IMAGE_PARSER OFF)
set(FC_HAVE_DOCX_PARSER OFF)
set(FC_HAVE_XLSX_PARSER OFF)

if(FC_WITH_HARFBUZZ)
    # Actual vcpkg config is share/harfbuzz/harfbuzzConfig.cmake (lowercase),
    # providing targets harfbuzz::harfbuzz (alias) and plain harfbuzz.
    find_package(harfbuzz QUIET)
    if(NOT harfbuzz_FOUND)
        find_package(HarfBuzz QUIET)
    endif()
    if(harfbuzz_FOUND OR HarfBuzz_FOUND OR TARGET harfbuzz::harfbuzz OR TARGET harfbuzz)
        if(TARGET harfbuzz::harfbuzz)
            target_link_libraries(FileConverter PRIVATE harfbuzz::harfbuzz)
        elseif(TARGET HarfBuzz::harfbuzz)
            target_link_libraries(FileConverter PRIVATE HarfBuzz::harfbuzz)
        elseif(TARGET harfbuzz)
            target_link_libraries(FileConverter PRIVATE harfbuzz)
        endif()
        target_compile_definitions(FileConverter PRIVATE FC_HAVE_HARFBUZZ=1)
        set(FC_HAVE_HARFBUZZ ON)
    else()
        message(WARNING "FC_WITH_HARFBUZZ is ON but HarfBuzz was not found; FC_HAVE_HARFBUZZ remains OFF.")
    endif()
endif()

if(FC_WITH_FRIBIDI)
    find_package(Fribidi QUIET)
    if(NOT Fribidi_FOUND)
        find_package(FriBidi QUIET)
    endif()
    # Actual vcpkg fribidi port ships NO CMake config (share/fribidi/ has no
    # *Config*.cmake / *-targets.cmake; only pkg-config module "fribidi" and
    # lib/fribidi.lib, headers under include/fribidi/). Create an imported
    # target from find_path/find_library so the chain below can link it.
    if(NOT TARGET Fribidi::fribidi AND NOT TARGET FriBidi::fribidi AND NOT TARGET fribidi)
        find_path(FRIBIDI_INCLUDE_DIR NAMES fribidi.h PATH_SUFFIXES fribidi)
        if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
            find_library(FRIBIDI_LIBRARY_RELEASE NAMES fribidi
                PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}" PATH_SUFFIXES lib NO_DEFAULT_PATH)
            find_library(FRIBIDI_LIBRARY_DEBUG NAMES fribidi
                PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug" PATH_SUFFIXES lib NO_DEFAULT_PATH)
        endif()
        if(NOT FRIBIDI_LIBRARY_RELEASE)
            find_library(FRIBIDI_LIBRARY_RELEASE NAMES fribidi)
        endif()
        if(FRIBIDI_INCLUDE_DIR AND FRIBIDI_LIBRARY_RELEASE)
            add_library(Fribidi::fribidi UNKNOWN IMPORTED)
            if(FRIBIDI_LIBRARY_DEBUG)
                set_target_properties(Fribidi::fribidi PROPERTIES
                    INTERFACE_INCLUDE_DIRECTORIES "${FRIBIDI_INCLUDE_DIR}"
                    IMPORTED_CONFIGURATIONS "DEBUG;RELEASE"
                    IMPORTED_LOCATION_RELEASE "${FRIBIDI_LIBRARY_RELEASE}"
                    IMPORTED_LOCATION_DEBUG "${FRIBIDI_LIBRARY_DEBUG}"
                    INTERFACE_COMPILE_DEFINITIONS FRIBIDI_LIB_STATIC)
            else()
                set_target_properties(Fribidi::fribidi PROPERTIES
                    INTERFACE_INCLUDE_DIRECTORIES "${FRIBIDI_INCLUDE_DIR}"
                    IMPORTED_CONFIGURATIONS "RELEASE"
                    IMPORTED_LOCATION_RELEASE "${FRIBIDI_LIBRARY_RELEASE}"
                    INTERFACE_COMPILE_DEFINITIONS FRIBIDI_LIB_STATIC)
            endif()
        endif()
    endif()
    if(Fribidi_FOUND OR FriBidi_FOUND OR TARGET Fribidi::fribidi OR TARGET FriBidi::fribidi OR TARGET fribidi)
        if(TARGET Fribidi::fribidi)
            target_link_libraries(FileConverter PRIVATE Fribidi::fribidi)
        elseif(TARGET FriBidi::fribidi)
            target_link_libraries(FileConverter PRIVATE FriBidi::fribidi)
        elseif(TARGET fribidi)
            target_link_libraries(FileConverter PRIVATE fribidi)
        endif()
        target_compile_definitions(FileConverter PRIVATE FC_HAVE_FRIBIDI=1)
        set(FC_HAVE_FRIBIDI ON)
    else()
        message(WARNING "FC_WITH_FRIBIDI is ON but FriBidi was not found; FC_HAVE_FRIBIDI remains OFF.")
    endif()
endif()

if(FC_WITH_TIFF)
    # Actual vcpkg tiff port: no *Config*.cmake under share/tiff/, only a
    # vcpkg-cmake-wrapper that forwards to CMake's built-in FindTIFF module,
    # which provides TIFF::TIFF (plus TIFF_INCLUDE_DIR/TIFF_LIBRARIES).
    find_package(TIFF QUIET)
    if(TIFF_FOUND)
        if(TARGET TIFF::TIFF)
            target_link_libraries(FileConverter PRIVATE TIFF::TIFF)
        elseif(TARGET TIFF::tiff)
            target_link_libraries(FileConverter PRIVATE TIFF::tiff)
        elseif(TIFF_LIBRARIES)
            target_link_libraries(FileConverter PRIVATE ${TIFF_LIBRARIES})
            target_include_directories(FileConverter PRIVATE ${TIFF_INCLUDE_DIRS})
        endif()
        target_compile_definitions(FileConverter PRIVATE FC_HAVE_TIFF=1)
        set(FC_HAVE_TIFF ON)
    else()
        message(WARNING "FC_WITH_TIFF is ON but TIFF was not found; FC_HAVE_TIFF remains OFF.")
    endif()
endif()

if(FC_WITH_TESSERACT)
    # Actual vcpkg config is share/tesseract/TesseractConfig.cmake providing
    # Tesseract::libtesseract (STATIC IMPORTED, tesseract55.lib). Its
    # INTERFACE_LINK_LIBRARIES already carries Ws2_32, LibArchive::LibArchive,
    # CURL::libcurl_static and plain `leptonica` (TesseractConfig.cmake does
    # find_dependency(Leptonica), which creates plain target `leptonica` from
    # share/leptonica/LeptonicaTargets.cmake; there is no Leptonica::leptonica
    # target). Link plain `leptonica` explicitly anyway because src/main.cpp
    # calls getLeptonicaVersion() directly.
    find_package(Tesseract QUIET)
    if(Tesseract_FOUND OR TARGET Tesseract::libtesseract OR TARGET Tesseract::tesseract OR TARGET tesseract)
        if(TARGET Tesseract::libtesseract)
            target_link_libraries(FileConverter PRIVATE Tesseract::libtesseract)
        elseif(TARGET Tesseract::tesseract)
            target_link_libraries(FileConverter PRIVATE Tesseract::tesseract)
        elseif(TARGET tesseract)
            target_link_libraries(FileConverter PRIVATE tesseract)
        endif()
        if(NOT TARGET leptonica AND NOT TARGET Leptonica::leptonica)
            find_package(Leptonica QUIET)
        endif()
        if(TARGET leptonica)
            target_link_libraries(FileConverter PRIVATE leptonica)
        elseif(TARGET Leptonica::leptonica)
            target_link_libraries(FileConverter PRIVATE Leptonica::leptonica)
        endif()
        # CMake's FindLibArchive (via the vcpkg wrapper) caches
        # debug/lib/archive.lib as LibArchive_LIBRARY even for Release,
        # which emits /DEFAULTLIB:LIBCMTD and LNK4098 in a Release build.
        # Give LibArchive::LibArchive explicit per-config locations instead.
        if(TARGET LibArchive::LibArchive AND DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
            set(_fc_libarchive_release "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib/archive.lib")
            set(_fc_libarchive_debug "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/lib/archive.lib")
            if(EXISTS "${_fc_libarchive_release}" AND EXISTS "${_fc_libarchive_debug}")
                set_target_properties(LibArchive::LibArchive PROPERTIES
                    IMPORTED_CONFIGURATIONS "DEBUG;RELEASE"
                    IMPORTED_LOCATION_RELEASE "${_fc_libarchive_release}"
                    IMPORTED_LOCATION_DEBUG "${_fc_libarchive_debug}")
            endif()
            unset(_fc_libarchive_release)
            unset(_fc_libarchive_debug)
        endif()
        target_compile_definitions(FileConverter PRIVATE FC_HAVE_TESSERACT=1)
        set(FC_HAVE_TESSERACT ON)
        # Phase 3E1a: TesseractEngine + embedded eng.traineddata
        # resource join FileConverter here (OcrService.cpp is already
        # in FC_CORE_SOURCES above and picks the engine up under
        # FC_HAVE_OCR_TESSERACT). pdf_smoke gets the same in its own
        # block below; core_smoke deliberately gets neither.
        if(TARGET Tesseract::libtesseract)
            target_sources(FileConverter PRIVATE ${FC_OCR_SOURCES_TESSERACT})
            target_compile_definitions(FileConverter PRIVATE FC_HAVE_OCR_TESSERACT=1)
            set(FC_HAVE_OCR_TESSERACT ON)
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/tessdata/eng.traineddata"
               AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/tessdata.rc")
                target_sources(FileConverter PRIVATE assets/tessdata.rc)
            else()
                message(WARNING "Embedded OCR language data (assets/tessdata/eng.traineddata) not found; TesseractEngine will use its filesystem fallback search.")
            endif()
        endif()
    else()
        message(WARNING "FC_WITH_TESSERACT is ON but Tesseract was not found; FC_HAVE_TESSERACT remains OFF.")
    endif()
endif()

if(FC_WITH_PDFIUM)
    # Actual vcpkg overlay config is share/pdfium/pdfium-config.cmake
    # (overlay port pdfium, PDFium 149.0.7809.0 static), providing STATIC
    # IMPORTED target pdfium (lib/pdfium.lib).
    find_package(pdfium QUIET)
    if(TARGET pdfium)
        target_link_libraries(FileConverter PRIVATE pdfium)
        target_compile_definitions(FileConverter PRIVATE FC_HAVE_PDFIUM=1)
        set(FC_HAVE_PDFIUM ON)
        # Phase 3B4 (migration Phase 3): ImageWriter joins FileConverter
        # here now (PDFium rasterization; Leptonica for the encode path,
        # linked above via the Tesseract block which runs before this
        # block). Guarded on the leptonica target actually existing.
        if(TARGET leptonica)
            target_sources(FileConverter PRIVATE ${FC_RENDERER_SOURCES_PDFIUM})
            target_compile_definitions(FileConverter PRIVATE FC_HAVE_IMAGE_RENDERER=1)
            set(FC_HAVE_IMAGE_RENDERER ON)
            # Phase 3A (migration Phase 5): PdfParser joins here too
            # (PDFium text extraction; Leptonica for the PNG encode
            # paths -- scanned page renders and embedded images).
            # core_smoke deliberately gets neither the source nor
            # FC_HAVE_PDF_PARSER; RegisterConverters.cpp, compiled
            # into core_smoke via FC_CORE_SOURCES, excludes PdfParser
            # under the missing define.
            target_sources(FileConverter PRIVATE ${FC_PARSER_SOURCES_PDF})
            target_compile_definitions(FileConverter PRIVATE FC_HAVE_PDF_PARSER=1)
            set(FC_HAVE_PDF_PARSER ON)
        endif()
        # Transitional (migration Phase 3, kept after Phase 6):
        # the prebuilt pdfium.lib bundles its own libjpeg-turbo.
        # dumpbin /symbols on pdfium.lib shows its jsimd.obj defining
        # jsimd_h2v1_downsample/_fancy_upsample/_merged_upsample/
        # _upsample, jsimd_h2v2_* and jsimd_idct_2x2/_4x4/_float/
        # _ifast/_islow, and jutils.obj defining jpeg_natural_order --
        # the same symbol names vcpkg's jpeg.lib (pulled in via
        # Leptonica/wxWidgets) defines, giving LNK2005 duplicates
        # once PDFium rendering is actually referenced. Those 14
        # symbols are the only duplicates (all other jpeg_* symbols
        # resolve to a single implementation's members), and they are
        # identical libjpeg-turbo kernels / a constant table in both
        # copies, so first-definition-wins /FORCE:MULTIPLE (link log:
        # LNK4006 "... already defined in pdfium.lib(...); second
        # definition ignored") is safe for them. Proper fix when a
        # suitable tool is available without a huge download:
        # reprefix the bundled jpeg symbols inside the pdfium overlay
        # port (llvm-objcopy --redefine-symbols; not present in this
        # VS install -- VC\Tools\Llvm is absent, only a machine-local
        # Strawberry-Perl GNU objcopy exists, which a portfile cannot
        # rely on) and drop this flag.
        if(MSVC)
            target_link_options(FileConverter PRIVATE /FORCE:MULTIPLE)
        endif()
    else()
        message(WARNING "FC_WITH_PDFIUM is ON but PDFium was not found; FC_HAVE_PDFIUM remains OFF.")
    endif()
endif()

if(FC_WITH_RESVG)
    # Actual vcpkg overlay config is share/resvg/resvg-config.cmake
    # (overlay port resvg, resvg 0.51.0 C API static), providing STATIC
    # IMPORTED target resvg::resvg (lib/resvg.lib).
    find_package(resvg QUIET)
    if(TARGET resvg::resvg)
        target_link_libraries(FileConverter PRIVATE resvg::resvg)
        target_compile_definitions(FileConverter PRIVATE FC_HAVE_RESVG=1)
        set(FC_HAVE_RESVG ON)
        # Phase 3B5 (migration Phase 4): SvgImageParser joins
        # FileConverter here now (resvg rasterization; Leptonica for
        # the PNG encode path, linked above via the Tesseract block).
        # Guarded on the leptonica target actually existing.
        if(TARGET leptonica)
            target_sources(FileConverter PRIVATE ${FC_PARSER_SOURCES_RESVG})
            target_compile_definitions(FileConverter PRIVATE FC_HAVE_SVG_PARSER=1)
            set(FC_HAVE_SVG_PARSER ON)
        endif()
    else()
        message(WARNING "FC_WITH_RESVG is ON but resvg was not found; FC_HAVE_RESVG remains OFF.")
    endif()
endif()

# Phase 3E3 Windows OCR: generate the C++/WinRT projection for
# Windows.Media.Ocr (plus its Imaging/Globalization/Foundation/
# Storage.Streams dependencies) at CONFIGURE time with the SDK's
# cppwinrt.exe, into ${FC_WINRT_GEN_DIR} (a build-dir path; the
# generated headers are never checked in). Generation, not a
# build-time custom command, is deliberate: cppwinrt emits a
# headers-only tree here (no .cpp files for these namespaces), so
# the output can be globbed/consumed immediately at configure time
# via target_include_directories. A stamp file records the exact
# cppwinrt.exe + winmd pair used; generation reruns only when the
# stamp is missing/stale or the Ocr header is gone (idempotent).
#
# Tool/metadata discovery: cppwinrt.exe (x64) under
# "<Kits>/bin/<sdkver>/x64/" and Windows.winmd under
# "<Kits>/UnionMetadata/<sdkver>/". The SDK version is taken from
# the chosen cppwinrt.exe path (preferring
# CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION when CMake knows it,
# else the newest bin/ version found), so the tool and metadata
# come from the same SDK. If either is missing the feature stays
# OFF with a STATUS message (graceful degradation).
#
# Flags note (probe-verified on cppwinrt 2.0.220110.5): repeating
# `-name` is rejected ("Option 'name' accepts at most 1 value(s)")
# and `-name` names component files rather than filtering
# namespaces; `-include <prefix>` IS a valid flag (see
# `cppwinrt -help`) and is used below. For the single-file union
# Windows.winmd the -include prefixes do not shrink the output
# (full projection, ~1.2 s, headers only); only the headers the
# engine includes are compiled. Independently of Tesseract above:
# this engine compiles/runs with or without it, and the Auto
# composite in OcrService.cpp supplies the Tesseract fallback
# when both are compiled in.
if(FC_WITH_WINDOWS_OCR AND WIN32)
    # The SDK lives under the standard 32-bit Program Files root
    # on x64 Windows. CMake cannot reference that env var by name
    # ("ProgramFiles(x86)" contains parentheses, which CMake
    # rejects in $ENV{...}), so the literal standard path is used.
    set(_fc_kits_roots "C:/Program Files (x86)")
    set(_fc_cppwinrt_candidates "")
    foreach(_fc_kits_root IN LISTS _fc_kits_roots)
        file(GLOB _fc_found LIST_DIRECTORIES FALSE
            "${_fc_kits_root}/Windows Kits/10/bin/*/x64/cppwinrt.exe")
        list(APPEND _fc_cppwinrt_candidates ${_fc_found})
    endforeach()
    set(_fc_cppwinrt_exe "")
    if(_fc_cppwinrt_candidates)
        list(SORT _fc_cppwinrt_candidates)
        list(GET _fc_cppwinrt_candidates -1 _fc_cppwinrt_exe)
        if(DEFINED CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION
           AND CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
            foreach(_fc_candidate IN LISTS _fc_cppwinrt_candidates)
                if(_fc_candidate MATCHES "/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64/cppwinrt\\.exe$")
                    set(_fc_cppwinrt_exe "${_fc_candidate}")
                endif()
            endforeach()
        endif()
    endif()
    set(_fc_winmd "")
    if(_fc_cppwinrt_exe AND _fc_cppwinrt_exe MATCHES "/bin/([^/]+)/x64/cppwinrt\\.exe$")
        set(_fc_sdk_version "${CMAKE_MATCH_1}")
        foreach(_fc_kits_root IN LISTS _fc_kits_roots)
            set(_fc_winmd_candidate "${_fc_kits_root}/Windows Kits/10/UnionMetadata/${_fc_sdk_version}/Windows.winmd")
            if(EXISTS "${_fc_winmd_candidate}")
                set(_fc_winmd "${_fc_winmd_candidate}")
                break()
            endif()
        endforeach()
        if(NOT _fc_winmd)
            set(_fc_winmd_candidates "")
            foreach(_fc_kits_root IN LISTS _fc_kits_roots)
                file(GLOB _fc_found LIST_DIRECTORIES FALSE
                    "${_fc_kits_root}/Windows Kits/10/UnionMetadata/*/Windows.winmd")
                list(APPEND _fc_winmd_candidates ${_fc_found})
            endforeach()
            if(_fc_winmd_candidates)
                list(SORT _fc_winmd_candidates)
                list(GET _fc_winmd_candidates -1 _fc_winmd)
            endif()
        endif()
    endif()
    if(_fc_cppwinrt_exe AND _fc_winmd)
        set(_fc_winrt_stamp "${FC_WINRT_GEN_DIR}/.fc_cppwinrt_stamp")
        set(_fc_winrt_expect "${_fc_cppwinrt_exe}|${_fc_winmd}")
        set(_fc_winrt_ready OFF)
        if(EXISTS "${_fc_winrt_stamp}"
           AND EXISTS "${FC_WINRT_GEN_DIR}/winrt/Windows.Media.Ocr.h")
            file(READ "${_fc_winrt_stamp}" _fc_winrt_have)
            if(_fc_winrt_have STREQUAL _fc_winrt_expect)
                set(_fc_winrt_ready ON)
            endif()
        endif()
        if(NOT _fc_winrt_ready)
            execute_process(
                COMMAND "${_fc_cppwinrt_exe}"
                        -input "${_fc_winmd}"
                        -output "${FC_WINRT_GEN_DIR}"
                        -include Windows.Media.Ocr
                        -include Windows.Graphics.Imaging
                        -include Windows.Globalization
                        -include Windows.Foundation
                        -include Windows.Storage.Streams
                        -include Windows.Storage
                RESULT_VARIABLE _fc_winrt_rc
                OUTPUT_VARIABLE _fc_winrt_out
                ERROR_VARIABLE _fc_winrt_err)
            if(_fc_winrt_rc EQUAL 0
               AND EXISTS "${FC_WINRT_GEN_DIR}/winrt/Windows.Media.Ocr.h")
                file(WRITE "${_fc_winrt_stamp}" "${_fc_winrt_expect}")
                set(_fc_winrt_ready ON)
            else()
                message(WARNING "Windows OCR projection generation failed (cppwinrt rc=${_fc_winrt_rc}); FC_HAVE_WINDOWS_OCR remains OFF. ${_fc_winrt_out} ${_fc_winrt_err}")
            endif()
        endif()
        if(_fc_winrt_ready)
            target_sources(FileConverter PRIVATE ${FC_OCR_SOURCES_WINDOWS})
            target_include_directories(FileConverter PRIVATE "${FC_WINRT_GEN_DIR}")
            target_compile_definitions(FileConverter PRIVATE FC_HAVE_WINDOWS_OCR=1)
            # WindowsApp.lib is the import library for the OS-provided
            # WindowsApp.dll (a Windows system component, like
            # kernel32); linking it adds no third-party dependency.
            target_link_libraries(FileConverter PRIVATE WindowsApp)
            set(FC_HAVE_WINDOWS_OCR ON)
            message(STATUS "Windows OCR: generated C++/WinRT projection in ${FC_WINRT_GEN_DIR} (cppwinrt: ${_fc_cppwinrt_exe}; winmd: ${_fc_winmd}).")
        endif()
    else()
        message(STATUS "FC_WITH_WINDOWS_OCR is ON but cppwinrt.exe (x64) or the SDK Windows.winmd was not found; FC_HAVE_WINDOWS_OCR remains OFF.")
    endif()
    unset(_fc_kits_roots)
    unset(_fc_cppwinrt_candidates)
    unset(_fc_cppwinrt_exe)
    unset(_fc_winmd)
    unset(_fc_sdk_version)
    unset(_fc_winrt_stamp)
    unset(_fc_winrt_expect)
    unset(_fc_winrt_ready)
    unset(_fc_winrt_rc)
endif()

# Phase 2C1 ImageParser: requires Leptonica (plain `leptonica` target,
# created by the Tesseract find_package above) and TIFF::TIFF.
# FC_PARSER_SOURCES is consumed above (target_sources for FileConverter
# near the top, and for core_smoke in the FC_BUILD_TESTS block) BEFORE
# those find_package blocks run, so ImageParser.cpp cannot be listed
# there unconditionally: with FC_WITH_TESSERACT/FC_WITH_TIFF OFF it
# would fail to compile and link. It is therefore appended to
# FC_PARSER_SOURCES here and added explicitly to both targets, only
# when both library targets exist. core_smoke also gets
# FC_HAVE_IMAGE_PARSER=1 so its Phase 2C1 tests (which include the
# leptonica/tiff headers) compile only in that configuration.
if(TARGET leptonica AND TARGET TIFF::TIFF)
    list(APPEND FC_PARSER_SOURCES src/parsers/ImageParser.cpp)
    target_sources(FileConverter PRIVATE src/parsers/ImageParser.cpp)
    target_link_libraries(FileConverter PRIVATE leptonica TIFF::TIFF)
    # Phase 2C2: FileConverter gets the compile definition too (only
    # core_smoke had it before) so RegisterConverters.cpp, shared via
    # FC_CORE_SOURCES, registers the image parsers in the GUI.
    target_compile_definitions(FileConverter PRIVATE FC_HAVE_IMAGE_PARSER=1)
    set(FC_HAVE_IMAGE_PARSER ON)
    if(TARGET core_smoke)
        target_sources(core_smoke PRIVATE src/parsers/ImageParser.cpp)
        target_link_libraries(core_smoke PRIVATE leptonica TIFF::TIFF)
        target_compile_definitions(core_smoke PRIVATE FC_HAVE_IMAGE_PARSER=1)
    endif()
else()
    message(WARNING "ImageParser (Phase 2C1) not built: requires leptonica (FC_WITH_TESSERACT=ON) and TIFF::TIFF (FC_WITH_TIFF=ON).")
endif()

# Phase 2D DocxParser: requires pugixml (pugixml::pugixml, verified in
# share/pugixml/pugixml-config.cmake) and ZLIB::ZLIB (raw inflate in
# ZipReader.cpp). Like ImageParser above, the sources are appended and
# added explicitly to the targets only when both library targets
# exist (FC_PARSER_SOURCES was already consumed near the top of file).
find_package(pugixml QUIET)
find_package(ZLIB QUIET)
# Phase 3B2 ZipWriter (in FC_CORE_SOURCES, compiled into every target)
# needs ZLIB::ZLIB on FileConverter/core_smoke explicitly; pdf_smoke
# links ZLIB::ZLIB in its own block below. zlib is an explicit vcpkg
# dependency (vcpkg.json), so the target exists in the preset build.
if(TARGET ZLIB::ZLIB)
    target_link_libraries(FileConverter PRIVATE ZLIB::ZLIB)
    if(TARGET core_smoke)
        target_link_libraries(core_smoke PRIVATE ZLIB::ZLIB)
    endif()
else()
    message(WARNING "ZipWriter (Phase 3B2) will not link: ZLIB::ZLIB target not found (zlib is an explicit vcpkg dependency).")
endif()
if(TARGET pugixml::pugixml AND TARGET ZLIB::ZLIB)
    list(APPEND FC_PARSER_SOURCES src/util/ZipReader.cpp src/parsers/DocxParser.cpp src/parsers/XlsxParser.cpp)
    target_sources(FileConverter PRIVATE src/util/ZipReader.cpp src/parsers/DocxParser.cpp src/parsers/XlsxParser.cpp)
    target_link_libraries(FileConverter PRIVATE pugixml::pugixml ZLIB::ZLIB)
    target_compile_definitions(FileConverter PRIVATE FC_HAVE_DOCX_PARSER=1 FC_HAVE_XLSX_PARSER=1)
    set(FC_HAVE_DOCX_PARSER ON)
    set(FC_HAVE_XLSX_PARSER ON)
    if(TARGET core_smoke)
        target_sources(core_smoke PRIVATE src/util/ZipReader.cpp src/parsers/DocxParser.cpp src/parsers/XlsxParser.cpp)
        target_link_libraries(core_smoke PRIVATE pugixml::pugixml ZLIB::ZLIB)
        target_compile_definitions(core_smoke PRIVATE FC_HAVE_DOCX_PARSER=1 FC_HAVE_XLSX_PARSER=1)
    endif()
else()
    message(WARNING "DocxParser (Phase 2D) not built: requires pugixml::pugixml and ZLIB::ZLIB targets.")
    message(WARNING "XlsxParser (Phase 2E) not built: requires pugixml::pugixml and ZLIB::ZLIB targets.")
endif()

# Phase 2B PdfRenderer: requires HarfBuzz (+FreeType backend) and
# Leptonica (image re-encode; the plain `leptonica` target comes from the
# Tesseract find_package above). Guarded by FC_WITH_HARFBUZZ availability.
if(FC_HAVE_HARFBUZZ)
    find_package(ZLIB REQUIRED)
    find_package(Freetype REQUIRED)
    if(TARGET leptonica)
        target_sources(FileConverter PRIVATE ${FC_RENDERER_SOURCES})
        target_compile_definitions(FileConverter PRIVATE FC_HAVE_LEPTONICA=1)
        # Phase 2C2: FC_HAVE_PDF_RENDERER was previously only a CMake
        # variable (status line below); add the compile definition so
        # RegisterConverters.cpp (in FC_CORE_SOURCES) can guard the
        # PdfRenderer registration with #ifdef FC_HAVE_PDF_RENDERER.
        target_compile_definitions(FileConverter PRIVATE FC_HAVE_PDF_RENDERER=1)
        target_link_libraries(FileConverter PRIVATE Freetype::Freetype ZLIB::ZLIB)
        set(FC_HAVE_PDF_RENDERER ON)
    else()
        message(WARNING "FC_WITH_HARFBUZZ is ON but Leptonica is unavailable; PdfRenderer not added to FileConverter.")
    endif()
endif()

# pdf_smoke (Phase 2B): renders with PdfRenderer and validates the output
# with PDFium. Needs Leptonica too (to synthesize the smoke JPEG), hence
# the FC_WITH_TESSERACT guard documented in the Phase 2 report.
if(FC_BUILD_TESTS AND FC_WITH_PDFIUM AND FC_WITH_HARFBUZZ AND FC_WITH_TESSERACT AND FC_HAVE_PDFIUM AND FC_HAVE_HARFBUZZ AND TARGET leptonica)
    if(NOT TARGET ZLIB::ZLIB)
        find_package(ZLIB REQUIRED)
    endif()
    if(NOT TARGET Freetype::Freetype)
        find_package(Freetype REQUIRED)
    endif()
    # Phase 2C2: FC_PARSER_SOURCES (Text/Markdown always; ImageParser.cpp
    # appended above only when leptonica+TIFF::TIFF exist) lets pdf_smoke
    # exercise registerAllConverters()+ConvertService end to end.
    add_executable(pdf_smoke tests/pdf_smoke.cpp ${FC_RENDERER_SOURCES} ${FC_CORE_SOURCES} ${FC_PARSER_SOURCES})
    target_sources(pdf_smoke PRIVATE ${FC_RENDERER_SOURCES_BASE})
    target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_HARFBUZZ=1 FC_HAVE_LEPTONICA=1 FC_HAVE_PDF_RENDERER=1)
    # Phase 3E4 encrypted-fixture source (checked-in AES-256 fixture,
    # copied to a temp path by makeEncryptedPdfFixture in the test).
    target_compile_definitions(pdf_smoke PRIVATE FC_ENCRYPTED_FIXTURE_PATH=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/encrypted_secret123.pdf\")
    # Phase 3A (migration Phase 5): PdfParser round-trip tests live
    # here (PDFium is already linked below for validation). Guarded on
    # the pdfium target, matching the FileConverter side; leptonica
    # is required by the outer guard / pdfium target linkage below.
    if(TARGET pdfium)
        target_sources(pdf_smoke PRIVATE ${FC_PARSER_SOURCES_PDF})
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_PDF_PARSER=1)
        set(FC_HAVE_PDF_PARSER ON)
    endif()
    # Phase 3B5 (migration Phase 4): SvgImageParser (resvg rasterize +
    # Leptonica PNG encode; leptonica is required by the outer guard
    # and resvg::resvg is linked to pdf_smoke below).
    if(TARGET resvg::resvg)
        target_sources(pdf_smoke PRIVATE ${FC_PARSER_SOURCES_RESVG})
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_SVG_PARSER=1)
        set(FC_HAVE_SVG_PARSER ON)
    endif()
    # Phase 3B4 (migration Phase 3): ImageWriter (PDFium rasterize +
    # Leptonica encode; leptonica is required by the outer guard and
    # pdfium is linked to pdf_smoke below).
    if(TARGET pdfium)
        target_sources(pdf_smoke PRIVATE ${FC_RENDERER_SOURCES_PDFIUM})
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_IMAGE_RENDERER=1)
        set(FC_HAVE_IMAGE_RENDERER ON)
        # Same transitional pdfium/libjpeg-turbo vs vcpkg jpeg.lib
        # duplicate-symbol workaround as FileConverter (see the
        # FC_WITH_PDFIUM block above).
        if(MSVC)
            target_link_options(pdf_smoke PRIVATE /FORCE:MULTIPLE)
        endif()
    endif()
    # Phase 3E1a: TesseractEngine + embedded eng.traineddata resource
    # (same wiring as FileConverter in the FC_WITH_TESSERACT block
    # above). pdf_smoke previously linked only plain leptonica.
    if(TARGET Tesseract::libtesseract)
        target_sources(pdf_smoke PRIVATE ${FC_OCR_SOURCES_TESSERACT})
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_OCR_TESSERACT=1)
        target_link_libraries(pdf_smoke PRIVATE Tesseract::libtesseract)
        set(FC_HAVE_OCR_TESSERACT ON)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/tessdata/eng.traineddata"
           AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/tessdata.rc")
            target_sources(pdf_smoke PRIVATE assets/tessdata.rc)
        endif()
    endif()
    # Phase 3E3: Windows OCR engine + generated projection headers
    # (same wiring as FileConverter in the generation block above).
    if(FC_HAVE_WINDOWS_OCR)
        target_sources(pdf_smoke PRIVATE ${FC_OCR_SOURCES_WINDOWS})
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_WINDOWS_OCR=1)
        target_include_directories(pdf_smoke PRIVATE "${FC_WINRT_GEN_DIR}")
        target_link_libraries(pdf_smoke PRIVATE WindowsApp)
    endif()
    # PDFium/resvg probes (same TARGET guards as FileConverter above).
    if(TARGET pdfium)
        target_link_libraries(pdf_smoke PRIVATE pdfium)
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_PDFIUM=1)
    endif()
    if(TARGET resvg::resvg)
        target_link_libraries(pdf_smoke PRIVATE resvg::resvg)
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_RESVG=1)
    endif()
    target_include_directories(pdf_smoke PRIVATE src)
    target_link_libraries(pdf_smoke PRIVATE harfbuzz::harfbuzz Freetype::Freetype ZLIB::ZLIB leptonica)
    if(TARGET TIFF::TIFF)
        target_link_libraries(pdf_smoke PRIVATE TIFF::TIFF)
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_IMAGE_PARSER=1)
    endif()
    # Phase 2D/2E: same guard as core_smoke/FileConverter --
    # FC_PARSER_SOURCES (with ZipReader.cpp + DocxParser.cpp +
    # XlsxParser.cpp appended above when pugixml and ZLIB targets
    # exist; ExcelNumberFormat.cpp + XlsParser.cpp are in the
    # unconditional base list since Phase 4B) compiles into pdf_smoke, so
    # RegisterConverters there registers the Docx/Xlsx parsers too.
    if(FC_HAVE_DOCX_PARSER)
        target_link_libraries(pdf_smoke PRIVATE pugixml::pugixml ZLIB::ZLIB)
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_DOCX_PARSER=1)
    endif()
    if(FC_HAVE_XLSX_PARSER)
        target_link_libraries(pdf_smoke PRIVATE pugixml::pugixml ZLIB::ZLIB)
        target_compile_definitions(pdf_smoke PRIVATE FC_HAVE_XLSX_PARSER=1)
    endif()
    if(MSVC)
        target_compile_options(pdf_smoke PRIVATE /W4)
    endif()
endif()

if(MSVC)
    target_compile_options(FileConverter PRIVATE /W4)
endif()

message(STATUS "FileConverter optional library state:")
message(STATUS "  FC_HAVE_HARFBUZZ=${FC_HAVE_HARFBUZZ}")
message(STATUS "  FC_HAVE_FRIBIDI=${FC_HAVE_FRIBIDI}")
message(STATUS "  FC_HAVE_TIFF=${FC_HAVE_TIFF}")
message(STATUS "  FC_HAVE_TESSERACT=${FC_HAVE_TESSERACT}")
message(STATUS "  FC_HAVE_PDFIUM=${FC_HAVE_PDFIUM}")
message(STATUS "  FC_HAVE_RESVG=${FC_HAVE_RESVG}")
message(STATUS "  FC_HAVE_PDF_RENDERER=${FC_HAVE_PDF_RENDERER}")
message(STATUS "  FC_HAVE_IMAGE_PARSER=${FC_HAVE_IMAGE_PARSER}")
message(STATUS "  FC_HAVE_DOCX_PARSER=${FC_HAVE_DOCX_PARSER}")
message(STATUS "  FC_HAVE_XLSX_PARSER=${FC_HAVE_XLSX_PARSER}")
message(STATUS "  FC_HAVE_PDF_PARSER=${FC_HAVE_PDF_PARSER}")
message(STATUS "  FC_HAVE_SVG_PARSER=${FC_HAVE_SVG_PARSER}")
message(STATUS "  FC_HAVE_IMAGE_RENDERER=${FC_HAVE_IMAGE_RENDERER}")
message(STATUS "  FC_HAVE_OCR_TESSERACT=${FC_HAVE_OCR_TESSERACT}")
message(STATUS "  FC_HAVE_WINDOWS_OCR=${FC_HAVE_WINDOWS_OCR}")
