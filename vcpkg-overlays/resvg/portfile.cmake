# Phase 2 overlay port: resvg 0.51.0 C API static library, built from the
# pinned upstream tag with Rust cargo (no cargo-c needed).
#
# Build once for Release: resvg.lib is compiled with the static MSVC CRT
# (RUSTFLAGS="-C target-feature=+crt-static -C panic=abort") so it links into
# /MT executables with no resvg.dll / vcruntime dependency. There is no Debug
# variant; the same Release lib is installed into lib/ and debug/lib/ (a
# Debug-CRT consumer would mismatch the static Release CRT inside resvg.lib).

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO linebender/resvg
    REF v0.51.0
    SHA512 7ce051a0458122ac5cefb6db55faf157f7a03ea47a75635570c3394bb2a9ca96a97976637dc74b7fa6a846f12769281db45ab63e639e0d5f238221066a16617f
    HEAD_REF main
)

# Locate cargo: prefer the rustup default location, then PATH.
find_program(CARGO cargo HINTS "$ENV{USERPROFILE}/.cargo/bin" NO_DEFAULT_PATH)
if(NOT CARGO)
    find_program(CARGO cargo)
endif()
if(NOT CARGO)
    message(FATAL_ERROR "resvg: Rust cargo not found. Install rustup stable x86_64-pc-windows-msvc so cargo is in %USERPROFILE%/.cargo/bin or on PATH.")
endif()
message(STATUS "resvg: using cargo ${CARGO}")
get_filename_component(_cargo_bin_dir "${CARGO}" DIRECTORY)

set(_resvg_target_triplet "x86_64-pc-windows-msvc")
set(_resvg_cargo_target_dir "${CURRENT_BUILDTREES_DIR}/cargo-target")

execute_process(
    COMMAND "${CARGO}" build --release --locked -p resvg-capi
            --target ${_resvg_target_triplet}
            --manifest-path "${SOURCE_PATH}/Cargo.toml"
    WORKING_DIRECTORY "${SOURCE_PATH}"
    ENVIRONMENT
        "RUSTFLAGS=-C target-feature=+crt-static -C panic=abort"
        "CARGO_TARGET_DIR=${_resvg_cargo_target_dir}"
    # Not ENVIRONMENT "PATH=...;...": CMake lists split on ';', corrupting
    # PATH on Windows. path_list_prepend joins with the platform path
    # separator. execute_process(ENVIRONMENT_MODIFICATION) needs CMake 4.4+,
    # which is what vcpkg downloads/uses to run portfiles (4.4.5 here).
    ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:${_cargo_bin_dir}"
    RESULT_VARIABLE _resvg_cargo_rc
    OUTPUT_VARIABLE _resvg_cargo_out
    ERROR_VARIABLE _resvg_cargo_err
)
if(NOT _resvg_cargo_rc EQUAL 0)
    message(FATAL_ERROR "resvg: cargo build failed (${_resvg_cargo_rc}):\n${_resvg_cargo_out}\n${_resvg_cargo_err}")
endif()

set(_resvg_lib "${_resvg_cargo_target_dir}/${_resvg_target_triplet}/release/resvg.lib")
if(NOT EXISTS "${_resvg_lib}")
    message(FATAL_ERROR "resvg: expected static library not found at ${_resvg_lib}\n${_resvg_cargo_out}\n${_resvg_cargo_err}")
endif()

# Release lib for both configs (see Release-only caveat at top of file).
file(INSTALL "${_resvg_lib}" DESTINATION "${CURRENT_PACKAGES_DIR}/lib")
file(INSTALL "${_resvg_lib}" DESTINATION "${CURRENT_PACKAGES_DIR}/debug/lib")

# C header for the resvg C API.
file(INSTALL "${SOURCE_PATH}/crates/c-api/resvg.h" DESTINATION "${CURRENT_PACKAGES_DIR}/include/resvg")

vcpkg_install_copyright(FILE_LIST
    "${SOURCE_PATH}/LICENSE-APACHE"
    "${SOURCE_PATH}/LICENSE-MIT"
)

# CMake package config; defines STATIC IMPORTED target resvg::resvg.
file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/resvg-config.cmake"
     DESTINATION "${CURRENT_PACKAGES_DIR}/share/resvg")
