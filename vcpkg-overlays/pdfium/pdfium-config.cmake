# pdfium-config.cmake for the vcpkg overlay port "pdfium" (149.0.7809.0).
# Adapted from the kognitos/pdfium-static archive's PDFiumConfig.cmake:
# resolves headers and libs from the installed vcpkg layout (include/,
# lib/pdfium.lib, debug/lib/pdfium.lib) instead of the extracted archive.
# Static Release-only archive (see portfile.cmake); FPDF_STATIC selects the
# static import/export macros in the headers.

get_filename_component(_pdfium_import_prefix "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

if(NOT TARGET pdfium)
    add_library(pdfium STATIC IMPORTED)
    set_target_properties(pdfium PROPERTIES
        IMPORTED_CONFIGURATIONS "RELEASE;DEBUG"
        IMPORTED_LOCATION_RELEASE "${_pdfium_import_prefix}/lib/pdfium.lib"
        IMPORTED_LOCATION_DEBUG "${_pdfium_import_prefix}/debug/lib/pdfium.lib"
        IMPORTED_LINK_INTERFACE_LANGUAGES "CXX"
        INTERFACE_INCLUDE_DIRECTORIES "${_pdfium_import_prefix}/include;${_pdfium_import_prefix}/include/cpp"
        INTERFACE_COMPILE_DEFINITIONS "FPDF_STATIC"
        INTERFACE_LINK_LIBRARIES "gdi32;user32;advapi32;comdlg32;shell32"
    )
endif()

set(pdfium_FOUND TRUE)
set(PDFium_FOUND TRUE)
set(pdfium_VERSION "149.0.7809.0")
unset(_pdfium_import_prefix)
