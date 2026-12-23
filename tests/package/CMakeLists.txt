cmake_minimum_required(VERSION 4.0)
project(HorizonPackageConsumer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Simulate a parent project that already owns the generic upstream target names
# (fmt::fmt, quill::quill, slang::slang, Vulkan::Loader, ...). Horizon's package
# must not redefine or depend on any of these parent-owned targets.
foreach(_horizon_conflict IN ITEMS
        fmt::fmt
        quill::quill
        ktm::ktm
        slang::slang
        Vulkan::Headers
        Vulkan::Loader
        volk::volk
        Tracy::TracyClient
        GPUOpen::VulkanMemoryAllocator)
    add_library(${_horizon_conflict} INTERFACE IMPORTED GLOBAL)
endforeach()
add_executable(ocarina_shader_header IMPORTED GLOBAL)
set_property(TARGET ocarina_shader_header PROPERTY IMPORTED_LOCATION "${CMAKE_COMMAND}")

find_package(Horizon CONFIG REQUIRED)
enable_testing()
option(HORIZON_REQUIRE_OCARINA "Require the installed Ocarina EDSL consumer test" OFF)
if(HORIZON_REQUIRE_OCARINA AND NOT TARGET Horizon::ocarina-native)
    message(FATAL_ERROR "Expected the installed Horizon::ocarina-native target")
endif()

# The installed EDSL can include the public API without access to backend
# sources or bundled Vulkan SDK headers. System SDKs are outside this check.
foreach(_private IN ITEMS
        src/HardwareWrapper src/rhi src/backends src/shader_library
        src/dsl/execute src/dsl/resources src/dsl/tensor src/tests/gpu_test.h
        src/dsl/data/encodable.h src/dsl/data/registrable.h src/dsl/types/polymorphic.h
        vendor/vulkan vendor/vk_video vendor/volk.h vendor/vk_mem_alloc.h)
    if(EXISTS "${Horizon_OCARINA_SOURCE_DIR}/../${_private}")
        message(FATAL_ERROR "Package exposes obsolete or private files under horizon/${_private}")
    endif()
endforeach()
foreach(_forbidden IN ITEMS Horizon::ocarina-rhi Horizon::ocarina-backend
        Horizon::vendor::vulkan-headers Horizon::vendor::vma)
    if(TARGET ${_forbidden})
        message(FATAL_ERROR "Package exports backend target ${_forbidden}")
    endif()
endforeach()
foreach(_target IN ITEMS Horizon::Horizon Horizon::logging)
    get_target_property(_headers ${_target} INTERFACE_INCLUDE_DIRECTORIES)
    if(Horizon_OCARINA_SOURCE_DIR IN_LIST _headers)
        message(FATAL_ERROR "${_target} exposes the Ocarina source directory")
    endif()
endforeach()

add_executable(horizon_package_consumer main.cpp)
target_link_libraries(horizon_package_consumer PRIVATE Horizon::Horizon)
horizon_install_runtime_deps(horizon_package_consumer)
add_test(NAME horizon.package.consumer COMMAND horizon_package_consumer)

if(TARGET Horizon::ocarina-native)
    if(NOT TARGET Horizon::ocarina_shader_header OR NOT COMMAND ocarina_shader_library)
        message(FATAL_ERROR "Expected the installed Ocarina shader library generator and CMake helper")
    endif()
    add_executable(horizon_package_edsl edsl.cpp)
    target_link_libraries(horizon_package_edsl PRIVATE Horizon::ocarina-native)
    ocarina_shader_library(horizon_package_edsl ALIAS package_math FILES shaders/scale.slang)
    ocarina_shader_library(horizon_package_edsl STAGE compute ENTRY packageProbe
        ALIAS package_stage FILES shaders/stage.slang)
    horizon_install_runtime_deps(horizon_package_edsl)
    add_test(NAME horizon.package.edsl COMMAND horizon_package_edsl)
elseif(TARGET Horizon::vendor::slang OR TARGET Horizon::ocarina_shader_header OR COMMAND ocarina_shader_library)
    message(FATAL_ERROR "Hardware-only packages should not depend on Slang or export the Ocarina generator")
endif()
