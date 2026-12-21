include_guard(GLOBAL)

# Slang is distributed by upstream as a prebuilt SDK archive. The dependency
# bootstrap extracts it into .workspace/cache/dependencies/slang/<version>/<asset>.
if(WIN32)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64")
        set(_horizon_slang_asset "windows-aarch64")
    else()
        set(_horizon_slang_asset "windows-x86_64")
    endif()
elseif(APPLE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|ARM64|aarch64")
        set(_horizon_slang_asset "macos-aarch64")
    else()
        set(_horizon_slang_asset "macos-x86_64")
    endif()
else()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|ARM64|aarch64")
        set(_horizon_slang_asset "linux-aarch64")
    else()
        set(_horizon_slang_asset "linux-x86_64")
    endif()
endif()

set(_horizon_slang_root
    "${PROJECT_SOURCE_DIR}/.workspace/cache/dependencies/slang/2026.11/${_horizon_slang_asset}")
if(NOT EXISTS "${_horizon_slang_root}/include/slang.h")
    message(FATAL_ERROR
        "[3rdparty] Slang SDK is missing at ${_horizon_slang_root}. "
        "Run 'python build_tools/dev.py install' to fetch pinned binary dependencies.")
endif()

set(HORIZON_SLANG_VERSION "2026.11" CACHE STRING "Slang binary distribution version")
set(HORIZON_SLANG_ROOT "${_horizon_slang_root}")
set(HORIZON_SLANG_RUNTIME_FILES)
if(WIN32)
    file(GLOB _horizon_slang_dlls CONFIGURE_DEPENDS "${_horizon_slang_root}/bin/*.dll")
    list(APPEND HORIZON_SLANG_RUNTIME_FILES ${_horizon_slang_dlls})
    list(REMOVE_DUPLICATES HORIZON_SLANG_RUNTIME_FILES)
    if(NOT HORIZON_SLANG_RUNTIME_FILES)
        message(FATAL_ERROR "[3rdparty] Slang runtime DLLs were not found in ${_horizon_slang_root}/bin")
    endif()
endif()

if(NOT TARGET slang::slang)
    add_library(slang::slang SHARED IMPORTED GLOBAL)
    set_target_properties(slang::slang PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${_horizon_slang_root}/include"
        INTERFACE_COMPILE_DEFINITIONS "SLANG_DYNAMIC")
    if(WIN32)
        set_target_properties(slang::slang PROPERTIES
            IMPORTED_IMPLIB "${_horizon_slang_root}/lib/slang.lib"
            IMPORTED_LOCATION "${_horizon_slang_root}/bin/slang.dll")
    elseif(APPLE)
        set_target_properties(slang::slang PROPERTIES
            IMPORTED_LOCATION "${_horizon_slang_root}/lib/libslang.dylib")
    else()
        set_target_properties(slang::slang PROPERTIES
            IMPORTED_LOCATION "${_horizon_slang_root}/lib/libslang.so")
    endif()
endif()

unset(_horizon_slang_asset)
unset(_horizon_slang_root)
unset(_horizon_slang_dlls)
