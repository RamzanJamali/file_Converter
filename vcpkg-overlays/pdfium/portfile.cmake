# Phase 2 overlay port: PDFium 149.0.7809.0 static prebuilt.
# Upstream binary: kognitos/pdfium-static, release chromium/7809 (asset
# pdfium-win-x64-static.tgz), built from PDFium branch chromium/7809 with
# pdf_is_complete_lib=true, pdf_enable_v8=false, pdf_enable_xfa=false,
# is_component_build=false (see args.gn inside the archive).
#
# This is a RELEASE-ONLY archive: the same Release lib is installed into
# lib/ and debug/lib/ so both CMake configurations resolve a target. There
# is no Debug-CRT binary; a Debug-CRT consumer (/MDd or /MTd) would mismatch
# the Release /MT runtime inside pdfium.lib. FileConverter builds /MT Release
# only, so both configs point at the same archive.

vcpkg_download_distfile(ARCHIVE
    URLS "https://github.com/kognitos/pdfium-static/releases/download/chromium/7809/pdfium-win-x64-static.tgz"
    FILENAME "pdfium-win-x64-static.tgz"
    SHA512 314c15d850624f4d20d2bc71ee052d4ed0a76e944246736373647f600f59eb2e03cdbf6d564d00077aaba2256860b2fdd33f61049ef21fbf77ea4acaf254f5bc
)

vcpkg_extract_source_archive(
    SOURCE_PATH
    ARCHIVE "${ARCHIVE}"
    NO_REMOVE_ONE_LEVEL
)

# Headers: fpdf*.h plus cpp/fpdf_deleters.h and cpp/fpdf_scopers.h -> include/.
file(INSTALL "${SOURCE_PATH}/include/" DESTINATION "${CURRENT_PACKAGES_DIR}/include")

# Release lib for both configs (see Release-only caveat at top of file).
file(INSTALL "${SOURCE_PATH}/lib/pdfium.lib" DESTINATION "${CURRENT_PACKAGES_DIR}/lib")
file(INSTALL "${SOURCE_PATH}/lib/pdfium.lib" DESTINATION "${CURRENT_PACKAGES_DIR}/debug/lib")

# Upstream licenses: packaging LICENSE (MIT, kognitos/pdfium-static, a fork of
# bblanchon/pdfium-binaries) plus every file in licenses/ (PDFium BSD-3-Clause
# and the bundled third-party licenses shipped in the archive).
vcpkg_install_copyright(FILE_LIST
    "${SOURCE_PATH}/LICENSE"
    "${SOURCE_PATH}/licenses/abseil.txt"
    "${SOURCE_PATH}/licenses/agg23.txt"
    "${SOURCE_PATH}/licenses/fast_float.txt"
    "${SOURCE_PATH}/licenses/freetype.txt"
    "${SOURCE_PATH}/licenses/icu.txt"
    "${SOURCE_PATH}/licenses/lcms.txt"
    "${SOURCE_PATH}/licenses/libjpeg_turbo.ijg"
    "${SOURCE_PATH}/licenses/libjpeg_turbo.md"
    "${SOURCE_PATH}/licenses/libopenjpeg.txt"
    "${SOURCE_PATH}/licenses/libpng.txt"
    "${SOURCE_PATH}/licenses/libtiff.txt"
    "${SOURCE_PATH}/licenses/llvm-libc.txt"
    "${SOURCE_PATH}/licenses/pdfium.txt"
    "${SOURCE_PATH}/licenses/simdutf.txt"
    "${SOURCE_PATH}/licenses/zlib.txt"
)

# CMake package config, adapted from the archive's PDFiumConfig.cmake for
# vcpkg's installed layout. Defines STATIC IMPORTED target `pdfium`.
file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/pdfium-config.cmake"
     DESTINATION "${CURRENT_PACKAGES_DIR}/share/pdfium")
