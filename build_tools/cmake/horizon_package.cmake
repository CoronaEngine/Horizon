# ==============================================================================
# horizon_package.cmake
#
# Installs Horizon as a standalone CMake package. The public package exports
# only namespaced Horizon targets. Third-party libraries, headers and the Slang
# SDK are bundled privately under the install prefix and re-created under
# Horizon::vendor::* by HorizonConfig.
# ==============================================================================

include_guard(GLOBAL)

if(NOT HORIZON_INSTALL_PACKAGE)
    return()
endif()

if(NOT PROJECT_IS_TOP_LEVEL)
    message(FATAL_ERROR
        "[Horizon] HORIZON_INSTALL_PACKAGE is only supported when Horizon is the top-level project.")
endif()

if(NOT TARGET Horizon OR NOT TARGET Helicon OR NOT TARGET horizon-logging)
    message(FATAL_ERROR
        "[Horizon] HORIZON_INSTALL_PACKAGE requires the engine targets. "
        "Configure with HORIZON_BUILD_ENGINE=ON.")
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(HORIZON_PACKAGE_INCLUDE_DIR "${CMAKE_INSTALL_INCLUDEDIR}")
set(HORIZON_PACKAGE_LIB_DIR "${CMAKE_INSTALL_LIBDIR}")
set(HORIZON_PACKAGE_BIN_DIR "${CMAKE_INSTALL_BINDIR}")
set(HORIZON_PACKAGE_VENDOR_INCLUDE_DIR "${CMAKE_INSTALL_INCLUDEDIR}/horizon/vendor")
set(HORIZON_PACKAGE_VENDOR_LIB_DIR "${CMAKE_INSTALL_LIBDIR}/horizon/vendor")
set(HORIZON_PACKAGE_SLANG_DIR "${CMAKE_INSTALL_LIBDIR}/horizon/slang")
set(HORIZON_PACKAGE_CMAKE_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/Horizon")
set(HORIZON_PACKAGE_SHARE_DIR "${CMAKE_INSTALL_DATADIR}")
set(HORIZON_PACKAGE_HAS_OCARINA FALSE)
set(HORIZON_PACKAGE_HAS_TOOLS FALSE)

# ------------------------------------------------------------------------------
# Horizon public headers, Helicon headers and Ocarina / hotfix headers
# ------------------------------------------------------------------------------
install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/"
    DESTINATION "${HORIZON_PACKAGE_INCLUDE_DIR}"
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")
install(DIRECTORY "${PROJECT_SOURCE_DIR}/src/Helicon/"
    DESTINATION "${HORIZON_PACKAGE_INCLUDE_DIR}/horizon"
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")
install(DIRECTORY "${PROJECT_SOURCE_DIR}/src/"
    DESTINATION "${HORIZON_PACKAGE_INCLUDE_DIR}/horizon/src"
    FILES_MATCHING
        PATTERN "*.h"
        PATTERN "*.hpp"
        PATTERN "*.inl"
    PATTERN "tests" EXCLUDE)

# ------------------------------------------------------------------------------
# Third-party headers required by Horizon / Ocarina public headers. They live
# in the package's private vendor include root and are never exported as
# generic upstream CMake targets (fmt::fmt, ktm::ktm, slang::slang, ...).
# ------------------------------------------------------------------------------
foreach(_relative IN ITEMS
        ktm/ktm
        pfr/include/boost
        quill/include/quill
        spirv-tools/include/spirv-tools
        spirv-headers/include/spirv
        vulkan-headers/include/vulkan
        vulkan-headers/include/vk_video)
    if(NOT EXISTS "${HORIZON_THIRD_PARTY_DIR}/${_relative}")
        message(FATAL_ERROR
            "[Horizon] Missing package header directory: ${HORIZON_THIRD_PARTY_DIR}/${_relative}")
    endif()
endforeach()

install(DIRECTORY "${HORIZON_THIRD_PARTY_DIR}/ktm/ktm"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
install(DIRECTORY "${HORIZON_THIRD_PARTY_DIR}/pfr/include/boost"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
install(DIRECTORY "${HORIZON_THIRD_PARTY_DIR}/quill/include/quill"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
install(DIRECTORY "${HORIZON_THIRD_PARTY_DIR}/spirv-tools/include/spirv-tools"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
install(DIRECTORY "${HORIZON_THIRD_PARTY_DIR}/spirv-headers/include/spirv"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
install(DIRECTORY "${HORIZON_THIRD_PARTY_DIR}/vulkan-headers/include/vulkan"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
install(DIRECTORY "${HORIZON_THIRD_PARTY_DIR}/vulkan-headers/include/vk_video"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
install(FILES "${HORIZON_THIRD_PARTY_DIR}/volk/volk.h"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
install(FILES "${HORIZON_THIRD_PARTY_DIR}/vulkan-memory-allocator/include/vk_mem_alloc.h"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
if(NOT EXISTS "${HORIZON_SLANG_ROOT}/include/slang.h")
    message(FATAL_ERROR "[Horizon] Slang SDK headers not found at ${HORIZON_SLANG_ROOT}/include")
endif()
install(DIRECTORY "${HORIZON_SLANG_ROOT}/include/"
    DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")

# ------------------------------------------------------------------------------
# Private third-party static libraries
# ------------------------------------------------------------------------------
foreach(_target IN ITEMS volk SPIRV-Tools-static SPIRV-Tools-opt SPIRV-Tools-link)
    if(NOT TARGET ${_target})
        message(FATAL_ERROR "[Horizon] Required bundled dependency target is missing: ${_target}")
    endif()
    install(FILES "$<TARGET_FILE:${_target}>"
        DESTINATION "${HORIZON_PACKAGE_VENDOR_LIB_DIR}"
        RENAME "${_target}${CMAKE_STATIC_LIBRARY_SUFFIX}")
endforeach()

if(HORIZON_BUILD_OCARINA)
    set(HORIZON_PACKAGE_HAS_OCARINA TRUE)
    foreach(_relative IN ITEMS fmt/include/fmt)
        if(NOT EXISTS "${HORIZON_THIRD_PARTY_DIR}/${_relative}")
            message(FATAL_ERROR
                "[Horizon] Missing package header directory: ${HORIZON_THIRD_PARTY_DIR}/${_relative}")
        endif()
    endforeach()
    install(DIRECTORY "${HORIZON_THIRD_PARTY_DIR}/fmt/include/fmt"
        DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
    install(FILES "${HORIZON_THIRD_PARTY_DIR}/xxhash/xxhash.h"
        DESTINATION "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")
    foreach(_target IN ITEMS fmt xxhash)
        if(NOT TARGET ${_target})
            message(FATAL_ERROR "[Horizon] Required Ocarina dependency target is missing: ${_target}")
        endif()
        install(FILES "$<TARGET_FILE:${_target}>"
            DESTINATION "${HORIZON_PACKAGE_VENDOR_LIB_DIR}"
            RENAME "${_target}${CMAKE_STATIC_LIBRARY_SUFFIX}")
    endforeach()
endif()

# Slang is a shared binary SDK: keep import libraries and runtime DLLs private.
install(DIRECTORY "${HORIZON_SLANG_ROOT}/lib/"
    DESTINATION "${HORIZON_PACKAGE_SLANG_DIR}/lib")
if(WIN32)
    # Windows executable search path: keep the runtime DLLs next to installed
    # tools/libraries so ShaderCompileScripts and consumers share one copy.
    install(DIRECTORY "${HORIZON_SLANG_ROOT}/bin/"
        DESTINATION "${HORIZON_PACKAGE_BIN_DIR}")
else()
    install(DIRECTORY "${HORIZON_SLANG_ROOT}/bin/"
        DESTINATION "${HORIZON_PACKAGE_SLANG_DIR}/bin")
endif()

# ------------------------------------------------------------------------------
# Ocarina shared libraries and Vulkan backend module
# ------------------------------------------------------------------------------
if(HORIZON_BUILD_OCARINA)
    foreach(_target IN ITEMS ocarina ocarina-core ocarina-math ocarina-ast
            ocarina-dsl ocarina-generator ocarina-rhi ocarina-backend-vulkan-compute)
        if(NOT TARGET ${_target})
            message(FATAL_ERROR "[Horizon] Required Ocarina target is missing: ${_target}")
        endif()
    endforeach()
    install(TARGETS
        ocarina
        ocarina-core
        ocarina-math
        ocarina-ast
        ocarina-dsl
        ocarina-generator
        ocarina-rhi
        ocarina-backend-vulkan-compute
        ARCHIVE DESTINATION "${HORIZON_PACKAGE_LIB_DIR}"
        LIBRARY DESTINATION "${HORIZON_PACKAGE_LIB_DIR}"
        RUNTIME DESTINATION "${HORIZON_PACKAGE_BIN_DIR}")
    # The Ocarina Vulkan backend loads these device-side Slang modules next to
    # its module; runtime helpers also deploy them beside an executable.
    install(DIRECTORY "${PROJECT_SOURCE_DIR}/src/backends/vulkan_compute/builtin/slang"
        DESTINATION "${HORIZON_PACKAGE_BIN_DIR}")
    install(DIRECTORY "${PROJECT_SOURCE_DIR}/src/backends/vulkan_compute/builtin/slang"
        DESTINATION "${HORIZON_PACKAGE_LIB_DIR}")
    if(WIN32 AND TARGET Vulkan::Loader)
        install(FILES "$<TARGET_FILE:Vulkan::Loader>"
            DESTINATION "${HORIZON_PACKAGE_BIN_DIR}")
    endif()
endif()

# ------------------------------------------------------------------------------
# Hotfix support: headers are already installed; ship the manifest and the
# implementation sources needed by consumers that own their hotfix runtime.
# ------------------------------------------------------------------------------
install(FILES "${CMAKE_CURRENT_LIST_DIR}/horizon_hotfix_manifest.cmake"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/horizon/hotfix/build_tools/cmake")
foreach(_source IN ITEMS build_system.cpp file_tool.cpp hotfix.cpp
        module_interface.cpp staged_module.cpp)
    install(FILES "${PROJECT_SOURCE_DIR}/src/hotfix/${_source}"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/horizon/hotfix/src/hotfix")
endforeach()
install(DIRECTORY "${PROJECT_SOURCE_DIR}/src/hotfix/"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/horizon/hotfix/src/hotfix"
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")
foreach(_target IN ITEMS horizon-hotfix-build-cmake)
    if(TARGET ${_target})
        install(TARGETS ${_target}
            ARCHIVE DESTINATION "${HORIZON_PACKAGE_VENDOR_LIB_DIR}")
    endif()
endforeach()
if(WIN32 AND TARGET horizon-hotfix-process-windows)
    install(TARGETS horizon-hotfix-process-windows
        ARCHIVE DESTINATION "${HORIZON_PACKAGE_VENDOR_LIB_DIR}")
elseif(UNIX AND TARGET horizon-hotfix-process-posix)
    install(TARGETS horizon-hotfix-process-posix
        ARCHIVE DESTINATION "${HORIZON_PACKAGE_VENDOR_LIB_DIR}")
endif()

# ------------------------------------------------------------------------------
# Helicon shader compiler tool (available when HORIZON_BUILD_TOOLS=ON)
# ------------------------------------------------------------------------------
if(TARGET ShaderCompileScripts)
    set(HORIZON_PACKAGE_HAS_TOOLS TRUE)
    install(TARGETS ShaderCompileScripts
        RUNTIME DESTINATION "${HORIZON_PACKAGE_BIN_DIR}")
    install(FILES "${CMAKE_CURRENT_LIST_DIR}/HeliconShaderCompile.cmake"
        DESTINATION "${HORIZON_PACKAGE_CMAKE_DIR}")
endif()

# ------------------------------------------------------------------------------
# Public engine targets and package configuration
# ------------------------------------------------------------------------------
install(TARGETS Horizon Helicon horizon-logging
    EXPORT HorizonTargets
    ARCHIVE DESTINATION "${HORIZON_PACKAGE_LIB_DIR}"
    LIBRARY DESTINATION "${HORIZON_PACKAGE_LIB_DIR}"
    RUNTIME DESTINATION "${HORIZON_PACKAGE_BIN_DIR}"
    INCLUDES DESTINATION "${HORIZON_PACKAGE_INCLUDE_DIR}"
        "${HORIZON_PACKAGE_INCLUDE_DIR}/horizon"
        "${HORIZON_PACKAGE_INCLUDE_DIR}/horizon/src"
        "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")

install(EXPORT HorizonTargets
    FILE HorizonTargets.cmake
    NAMESPACE Horizon::
    DESTINATION "${HORIZON_PACKAGE_CMAKE_DIR}")

# Aggregate build target for consumers that build Horizon as a sub-build.
set(_horizon_package_artifacts Horizon Helicon horizon-logging)
if(HORIZON_BUILD_OCARINA)
    list(APPEND _horizon_package_artifacts
        ocarina
        ocarina-core
        ocarina-math
        ocarina-ast
        ocarina-dsl
        ocarina-generator
        ocarina-rhi
        ocarina-backend-vulkan-compute)
    if(WIN32 AND TARGET Vulkan::Loader)
        list(APPEND _horizon_package_artifacts Vulkan::Loader)
    endif()
endif()
foreach(_hotfix_helper IN ITEMS horizon-hotfix-build-cmake
        horizon-hotfix-process-windows horizon-hotfix-process-posix)
    if(TARGET ${_hotfix_helper})
        list(APPEND _horizon_package_artifacts ${_hotfix_helper})
    endif()
endforeach()
if(TARGET ShaderCompileScripts)
    list(APPEND _horizon_package_artifacts ShaderCompileScripts)
endif()
add_custom_target(HorizonPackageArtifacts DEPENDS ${_horizon_package_artifacts})

configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/HorizonConfig.cmake.in"
    "${CMAKE_BINARY_DIR}/HorizonConfig.cmake"
    INSTALL_DESTINATION "${HORIZON_PACKAGE_CMAKE_DIR}")
write_basic_package_version_file(
    "${CMAKE_BINARY_DIR}/HorizonConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion)
install(FILES
    "${CMAKE_BINARY_DIR}/HorizonConfig.cmake"
    "${CMAKE_BINARY_DIR}/HorizonConfigVersion.cmake"
    DESTINATION "${HORIZON_PACKAGE_CMAKE_DIR}")
