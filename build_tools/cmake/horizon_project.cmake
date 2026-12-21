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
endif()
if(HORIZON_BUILD_OCARINA)
    include(horizon_slang)
    add_subdirectory(src/shader_library)
    include(OcarinaShaderLibrary)
endif()

if(HORIZON_BUILD_TOOLS)
    _horizon_alias_target(horizon::pfr pfr::pfr)
    _horizon_alias_target(horizon::spirv_tools_link SPIRV-Tools-link)
    include(horizon_runtime_deps)
    include(HeliconShaderCompile)
endif()

add_subdirectory(src)
if(HORIZON_BUILD_TOOLS)
    add_subdirectory(tools)
endif()
add_subdirectory(src/hotfix)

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
endif()

include(horizon_ocarina)

if(HORIZON_INSTALL_PACKAGE)
    include(horizon_package)
endif()
