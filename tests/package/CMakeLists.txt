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
        pfr::pfr
        slang::slang
        slang::slang-rt
        slang::gfx
        Vulkan::Headers
        Vulkan::Loader
        volk::volk
        SPIRV-Tools-link
        Tracy::TracyClient
        GPUOpen::VulkanMemoryAllocator)
    add_library(${_horizon_conflict} INTERFACE IMPORTED GLOBAL)
endforeach()

find_package(Horizon CONFIG REQUIRED)

add_executable(horizon_package_consumer main.cpp)
target_link_libraries(horizon_package_consumer PRIVATE Horizon::Horizon)
horizon_copy_runtime_dependencies(horizon_package_consumer)
