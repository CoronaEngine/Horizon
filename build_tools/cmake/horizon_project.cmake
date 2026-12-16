# Included in the root source-directory scope.
include(horizon_msvc_build_environment)
horizon_msvc_build_environment()

include(horizon_options)
include(horizon_compile_config)
include(GNUInstallDirs)
include(horizon_third_party)
include(horizon_dependencies)

# IDEs may discover the OS Python before the bootstrapped developer Python.
if(HORIZON_DEV_PYTHON AND NOT DEFINED Python_EXECUTABLE)
    set(Python_EXECUTABLE "${HORIZON_DEV_PYTHON}")
endif()

include(horizon_core_dependencies)
include(horizon_image_dependencies)

if(HORIZON_BUILD_ENGINE)
    include(horizon_engine_dependencies)
    include(horizon_slang)
    include(horizon_runtime_deps)

    # ======================== Shader 自动编译模块 ========================
    include(HeliconShaderCompile)
include(OcarinaShaderLibrary)
endif()

add_subdirectory(src)
add_subdirectory(src/hotfix)

# Ocarina needs the shader-header generator even when the Helicon tools are off.
if(NOT TARGET shader_tools_added AND
   (HORIZON_BUILD_TOOLS OR HORIZON_BUILD_EXAMPLES OR HORIZON_BUILD_OCARINA OR
    (HORIZON_BUILD_ENGINE AND HORIZON_BUILD_TESTS)))
    set(shader_tools_added ON)
    add_subdirectory(tools)
endif()

if(HORIZON_BUILD_OCARINA_TESTS)
    enable_testing()
endif()

if(HORIZON_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    enable_testing()
    add_subdirectory(tests)
endif()

if(HORIZON_BUILD_EXAMPLES)
    include(horizon_tracy)
    include(horizon_example_dependencies)
    add_subdirectory(examples)
endif()

if (MSVC)
    add_compile_options(/Zi)
    add_link_options(/INCREMENTAL:NO)

    if(TARGET Helicon)
        target_compile_options(Helicon PUBLIC /utf-8)
    endif()
endif()

include(horizon_ocarina)

if(HORIZON_INSTALL_PACKAGE)
    include(horizon_package)
endif()
