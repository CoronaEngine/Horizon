# ==============================================================================
# horizon_package.cmake
#
# Installs Horizon as a standalone CMake package. The public package exports
# only namespaced Horizon targets (Horizon::Horizon and its companion targets).
# Third-party libraries, headers and the Slang SDK are bundled privately under
# the install prefix and re-created under Horizon::vendor::* by HorizonConfig.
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

# ------------------------------------------------------------------------------
# Horizon public headers and the Helicon headers included by Horizon.h
# ------------------------------------------------------------------------------
install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/"
    DESTINATION "${HORIZON_PACKAGE_INCLUDE_DIR}"
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")
install(DIRECTORY "${PROJECT_SOURCE_DIR}/src/Helicon/"
    DESTINATION "${HORIZON_PACKAGE_INCLUDE_DIR}/horizon"
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")

# ------------------------------------------------------------------------------
# Third-party headers required by Horizon's public headers. They are kept in
# the package's private vendor include root and are never exported as generic
# upstream CMake targets (fmt::fmt, ktm::ktm, slang::slang, ...).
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
# Private third-party static libraries (linked into Horizon's exported target
# through uniquely named Horizon::vendor::* imported targets).
# ------------------------------------------------------------------------------
foreach(_target IN ITEMS volk SPIRV-Tools-static SPIRV-Tools-opt SPIRV-Tools-link)
    if(NOT TARGET ${_target})
        message(FATAL_ERROR "[Horizon] Required bundled dependency target is missing: ${_target}")
    endif()
    install(FILES "$<TARGET_FILE:${_target}>"
        DESTINATION "${HORIZON_PACKAGE_VENDOR_LIB_DIR}"
        RENAME "${_target}${CMAKE_STATIC_LIBRARY_SUFFIX}")
endforeach()

# Slang is a shared binary SDK: keep its import libraries and runtime DLLs in
# a private location under the package prefix.
install(DIRECTORY "${HORIZON_SLANG_ROOT}/lib/"
    DESTINATION "${HORIZON_PACKAGE_SLANG_DIR}/lib")
install(DIRECTORY "${HORIZON_SLANG_ROOT}/bin/"
    DESTINATION "${HORIZON_PACKAGE_SLANG_DIR}/bin")

# ------------------------------------------------------------------------------
# Public targets and package configuration
# ------------------------------------------------------------------------------
install(TARGETS Horizon Helicon horizon-logging
    EXPORT HorizonTargets
    ARCHIVE DESTINATION "${HORIZON_PACKAGE_LIB_DIR}"
    LIBRARY DESTINATION "${HORIZON_PACKAGE_LIB_DIR}"
    RUNTIME DESTINATION "${HORIZON_PACKAGE_BIN_DIR}"
    INCLUDES DESTINATION "${HORIZON_PACKAGE_INCLUDE_DIR}"
        "${HORIZON_PACKAGE_INCLUDE_DIR}/horizon"
        "${HORIZON_PACKAGE_VENDOR_INCLUDE_DIR}")

install(EXPORT HorizonTargets
    FILE HorizonTargets.cmake
    NAMESPACE Horizon::
    DESTINATION "${HORIZON_PACKAGE_CMAKE_DIR}")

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
