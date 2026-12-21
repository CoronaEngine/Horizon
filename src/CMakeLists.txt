add_subdirectory(logging)
add_subdirectory(hotfix/api)

if(HORIZON_BUILD_ENGINE)
    file(GLOB_RECURSE SOURCE_FILES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/HardwareWrapper/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/HardwareWrapper/*.h"
    )

    if(APPLE)
        enable_language(OBJCXX)
        set_source_files_properties(
            "${CMAKE_CURRENT_SOURCE_DIR}/HardwareWrapper/DisplayVulkan/DisplayManager.cpp"
            PROPERTIES LANGUAGE OBJCXX
        )
    endif()

    set(PUBLIC_HEADERS
        "${PROJECT_SOURCE_DIR}/include/Horizon.h"
        "${PROJECT_SOURCE_DIR}/include/corona/pal/cfw_platform.h"
    )

    if(NOT HORIZON_BUILD_TOOLS)
        list(FILTER SOURCE_FILES EXCLUDE REGEX "HeliconRasterPipeline[.]cpp$")
    endif()
    add_library(Horizon STATIC ${SOURCE_FILES} ${PUBLIC_HEADERS})
    if(HORIZON_BUILD_TOOLS)
        add_subdirectory(Helicon)
        target_compile_definitions(Helicon PUBLIC HORIZON_ENABLE_HELICON)
        target_link_libraries(Horizon PUBLIC $<BUILD_INTERFACE:Helicon> $<INSTALL_INTERFACE:Horizon::Helicon>)
        if(MSVC)
            target_compile_options(Helicon PUBLIC /utf-8)
        endif()
    endif()
    target_compile_features(Horizon PUBLIC cxx_std_20)
    if(MSVC)
        target_compile_options(Horizon PUBLIC /utf-8)
    endif()

    target_include_directories(Horizon
        PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    target_link_libraries(Horizon PUBLIC
        $<BUILD_INTERFACE:horizon-logging>
        $<BUILD_INTERFACE:horizon::ktm>
        $<BUILD_INTERFACE:quill::quill>
        $<INSTALL_INTERFACE:Horizon::logging>
        $<INSTALL_INTERFACE:Horizon::vendor::ktm>
        $<INSTALL_INTERFACE:Horizon::vendor::quill>
        PRIVATE
        # The static library needs volk at final link, but its consumers
        # compile against Horizon.h without Vulkan or allocator headers.
        $<BUILD_INTERFACE:horizon::volk>
        $<BUILD_INTERFACE:horizon::vulkan_headers>
        $<BUILD_INTERFACE:horizon::vma>
        $<INSTALL_INTERFACE:Horizon::vendor::volk>
    )
    set_target_properties(Horizon PROPERTIES EXPORT_NAME Horizon)

    # 忽略第三方库（VulkanMemoryAllocator）的 nullability 警告
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(Horizon PRIVATE
            -Wno-nullability-completeness
        )
    endif()

    # MacOS 依赖 Metal 系统库
    if(APPLE)
        target_link_libraries(Horizon PRIVATE
            "-framework AppKit"
            "-framework QuartzCore"
            "-framework Metal"
        )
        # volk 在 macOS 上通过 dlopen("libvulkan.1.dylib") 查找 loader，而由 sshd、
        # Finder 或 launchd 启动的进程拿不到 DYLD_LIBRARY_PATH，因此把固定版本 SDK 提供的
        # loader 直接链接进来，由 dyld 在进程启动时加载。
        if(TARGET Vulkan::Loader)
            target_link_libraries(Horizon PRIVATE Vulkan::Loader)
        endif()
    endif()
endif()
