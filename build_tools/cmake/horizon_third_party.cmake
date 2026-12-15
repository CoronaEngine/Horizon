# ==============================================================================
# horizon_third_party.cmake
#
# Third-party libraries are Git submodules under third_party/. This module
# builds or exposes the targets Horizon links against; the Slang binary SDK is
# fetched as a pinned archive by build_tools/binary_dependencies.py.
# ==============================================================================

include_guard(GLOBAL)

# CoronaEngine embeds Horizon and supplies its own third_party targets.
if(DEFINED CORONA_THIRD_PARTY_DIR)
    return()
endif()

set(HORIZON_THIRD_PARTY_DIR "${PROJECT_SOURCE_DIR}/third_party")
set(HORIZON_THIRD_PARTY_PACKAGE_DIR "${HORIZON_BUILD_TOOLS_DIR}/cmake/third_party_packages")

function(horizon_third_party_require relative_path)
    if(NOT EXISTS "${HORIZON_THIRD_PARTY_DIR}/${relative_path}")
        message(FATAL_ERROR
            "[3rdparty] Missing dependency source '${relative_path}' under third_party/. "
            "Run 'git submodule update --init --recursive --depth 1' or "
            "'python build_tools/dev.py install'.")
    endif()
endfunction()

function(horizon_third_party_include_target target_name include_dir)
    if(NOT TARGET ${target_name})
        add_library(${target_name} INTERFACE IMPORTED GLOBAL)
    endif()
    target_include_directories(${target_name} INTERFACE "${include_dir}")
endfunction()

find_package(Threads REQUIRED)

# Always required: logging and formatting.
foreach(_dependency IN ITEMS fmt quill)
    horizon_third_party_require("${_dependency}/CMakeLists.txt")
endforeach()

set(FMT_DOC OFF CACHE BOOL "" FORCE)
set(FMT_TEST OFF CACHE BOOL "" FORCE)
set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
set(FMT_PEDANTIC OFF CACHE BOOL "" FORCE)
set(FMT_WERROR OFF CACHE BOOL "" FORCE)
add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/fmt"
    "${CMAKE_BINARY_DIR}/third_party/fmt" EXCLUDE_FROM_ALL)

set(QUILL_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QUILL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(QUILL_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(QUILL_DOCS_GEN OFF CACHE BOOL "" FORCE)
add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/quill"
    "${CMAKE_BINARY_DIR}/third_party/quill" EXCLUDE_FROM_ALL)

if(HORIZON_BUILD_OCARINA)
    foreach(_dependency IN ITEMS xxhash stb tinyexr tinybvh)
        horizon_third_party_require("${_dependency}")
    endforeach()
    horizon_third_party_require("tinyexr/deps/miniz/miniz.c")
    horizon_third_party_require("tinybvh/tiny_bvh.h")

    set(XXHASH_BUILD_XXHSUM OFF CACHE BOOL "" FORCE)
    set(XXHASH_BUNDLED_MODE ON CACHE BOOL "" FORCE)
    add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/xxhash/cmake_unofficial"
        "${CMAKE_BINARY_DIR}/third_party/xxhash" EXCLUDE_FROM_ALL)

    horizon_third_party_include_target(stb::stb "${HORIZON_THIRD_PARTY_DIR}/stb")
    horizon_third_party_include_target(tinybvh::tinybvh "${HORIZON_THIRD_PARTY_DIR}/tinybvh")
    add_library(horizon_miniz STATIC "${HORIZON_THIRD_PARTY_DIR}/tinyexr/deps/miniz/miniz.c")
    target_include_directories(horizon_miniz PUBLIC "${HORIZON_THIRD_PARTY_DIR}/tinyexr/deps/miniz")
    add_library(tinyexr::tinyexr INTERFACE IMPORTED GLOBAL)
    target_include_directories(tinyexr::tinyexr INTERFACE
        "${HORIZON_THIRD_PARTY_DIR}/tinyexr"
        "${HORIZON_THIRD_PARTY_DIR}/tinyexr/deps/miniz")
    target_link_libraries(tinyexr::tinyexr INTERFACE horizon_miniz)
endif()

if(HORIZON_BUILD_ENGINE)
    foreach(_dependency IN ITEMS ktm pfr spirv-tools spirv-headers vulkan-headers
            vulkan-loader vulkan-memory-allocator volk tracy)
        horizon_third_party_require("${_dependency}")
    endforeach()
    horizon_third_party_require("vulkan-headers/CMakeLists.txt")
    horizon_third_party_require("spirv-tools/CMakeLists.txt")

    horizon_third_party_include_target(ktm::ktm "${HORIZON_THIRD_PARTY_DIR}/ktm")
    target_compile_features(ktm::ktm INTERFACE cxx_std_17)
    horizon_third_party_include_target(pfr::pfr "${HORIZON_THIRD_PARTY_DIR}/pfr/include")

    set(VULKAN_HEADERS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(VULKAN_HEADERS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(VULKAN_HEADERS_ENABLE_MODULE OFF CACHE BOOL "" FORCE)
    add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/vulkan-headers"
        "${CMAKE_BINARY_DIR}/third_party/vulkan-headers" EXCLUDE_FROM_ALL)
    if(NOT TARGET vulkan-headers::vulkan-headers)
        add_library(vulkan-headers::vulkan-headers ALIAS Vulkan-Headers)
    endif()
    horizon_third_party_include_target(GPUOpen::VulkanMemoryAllocator
        "${HORIZON_THIRD_PARTY_DIR}/vulkan-memory-allocator/include")
    target_link_libraries(GPUOpen::VulkanMemoryAllocator INTERFACE Vulkan::Headers)
    add_library(vulkan-memory-allocator::vulkan-memory-allocator INTERFACE IMPORTED GLOBAL)
    target_link_libraries(vulkan-memory-allocator::vulkan-memory-allocator INTERFACE
        GPUOpen::VulkanMemoryAllocator Vulkan::Headers)

    set(VOLK_PULL_IN_VULKAN OFF CACHE BOOL "" FORCE)
    set(VOLK_INSTALL OFF CACHE BOOL "" FORCE)
    set(VOLK_HEADERS_ONLY OFF CACHE BOOL "" FORCE)
    add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/volk"
        "${CMAKE_BINARY_DIR}/third_party/volk" EXCLUDE_FROM_ALL)
    target_link_libraries(volk PUBLIC Vulkan::Headers)

    set(VulkanHeaders_DIR "${HORIZON_THIRD_PARTY_PACKAGE_DIR}/VulkanHeaders" CACHE PATH "" FORCE)
    set(BUILD_WERROR OFF CACHE BOOL "" FORCE)
    set(BUILD_WSI_XCB_SUPPORT OFF CACHE BOOL "" FORCE)
    set(BUILD_WSI_XLIB_SUPPORT OFF CACHE BOOL "" FORCE)
    set(BUILD_WSI_XLIB_XRANDR_SUPPORT OFF CACHE BOOL "" FORCE)
    set(BUILD_WSI_WAYLAND_SUPPORT OFF CACHE BOOL "" FORCE)
    set(BUILD_WSI_DIRECTFB_SUPPORT OFF CACHE BOOL "" FORCE)
    add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/vulkan-loader"
        "${CMAKE_BINARY_DIR}/third_party/vulkan-loader" EXCLUDE_FROM_ALL)

    set(SPIRV-Headers_SOURCE_DIR "${HORIZON_THIRD_PARTY_DIR}/spirv-headers")
    set(SPIRV_SKIP_TESTS ON CACHE BOOL "" FORCE)
    set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL "" FORCE)
    set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
    set(SKIP_SPIRV_TOOLS_INSTALL ON CACHE BOOL "" FORCE)
    set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL "" FORCE)
    add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/spirv-tools"
        "${CMAKE_BINARY_DIR}/third_party/spirv-tools" EXCLUDE_FROM_ALL)

    if(NOT TARGET Tracy::TracyClient)
        add_library(horizon_tracy_client STATIC
            "${HORIZON_THIRD_PARTY_DIR}/tracy/public/TracyClient.cpp")
        target_include_directories(horizon_tracy_client PUBLIC
            "${HORIZON_THIRD_PARTY_DIR}/tracy/public")
        target_compile_features(horizon_tracy_client PUBLIC cxx_std_11)
        target_compile_definitions(horizon_tracy_client PUBLIC TRACY_ENABLE TRACY_ON_DEMAND)
        target_link_libraries(horizon_tracy_client PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
        if(WIN32)
            target_link_libraries(horizon_tracy_client PUBLIC ws2_32 dbghelp)
        endif()
        add_library(Tracy::TracyClient ALIAS horizon_tracy_client)
    endif()
endif()

if(HORIZON_BUILD_EXAMPLES)
    foreach(_dependency IN ITEMS glfw glm tinyobjloader sdl)
        horizon_third_party_require("${_dependency}")
    endforeach()
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/sdl"
        "${CMAKE_BINARY_DIR}/third_party/sdl" EXCLUDE_FROM_ALL)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${HORIZON_THIRD_PARTY_DIR}/glfw"
        "${CMAKE_BINARY_DIR}/third_party/glfw" EXCLUDE_FROM_ALL)
    if(NOT TARGET glfw3::glfw)
        add_library(glfw3::glfw ALIAS glfw)
    endif()
    horizon_third_party_include_target(glm::glm "${HORIZON_THIRD_PARTY_DIR}/glm")
    horizon_third_party_include_target(tinyobjloader::tinyobjloader
        "${HORIZON_THIRD_PARTY_DIR}/tinyobjloader")
endif()
