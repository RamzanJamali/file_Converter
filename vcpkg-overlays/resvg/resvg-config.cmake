# resvg-config.cmake for the vcpkg overlay port "resvg" (0.51.0).
# Static imported target resvg::resvg pointing at the Release-only static
# archive installed under lib/ (release) and debug/lib/ (same Release lib).
# INTERFACE_LINK_LIBRARIES carries the Windows system libraries required by
# the Rust std static-CRT build: Ws2_32, Userenv, ntdll, advapi32 and
# Synchronization (WaitOnAddress/WakeByAddress*).

get_filename_component(_resvg_import_prefix "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

if(NOT TARGET resvg::resvg)
    add_library(resvg::resvg STATIC IMPORTED)
    set_target_properties(resvg::resvg PROPERTIES
        IMPORTED_CONFIGURATIONS "RELEASE;DEBUG"
        IMPORTED_LOCATION_RELEASE "${_resvg_import_prefix}/lib/resvg.lib"
        IMPORTED_LOCATION_DEBUG "${_resvg_import_prefix}/debug/lib/resvg.lib"
        IMPORTED_LINK_INTERFACE_LANGUAGES "CXX"
        INTERFACE_INCLUDE_DIRECTORIES "${_resvg_import_prefix}/include"
        INTERFACE_LINK_LIBRARIES "Ws2_32;Userenv;ntdll;advapi32;Synchronization"
    )
endif()

set(resvg_FOUND TRUE)
set(resvg_VERSION "0.51.0")
unset(_resvg_import_prefix)
