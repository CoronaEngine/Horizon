file(GLOB_RECURSE SOURCE_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.hpp"
)

if(NOT HORIZON_ENABLE_HARDCODE_SHADERS)
    list(FILTER SOURCE_FILES EXCLUDE REGEX [[.*[/\\]Compiler[/\\]HardcodeShaders[/\\]HardcodeShaders[^/\\]*\.(cpp|h)$]])
endif()

source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SOURCE_FILES})
add_library(Helicon STATIC ${SOURCE_FILES})
target_compile_features(Helicon PUBLIC cxx_std_20)
set_target_properties(Helicon PROPERTIES EXPORT_NAME Helicon)

target_compile_definitions(Helicon PUBLIC
    $<BUILD_INTERFACE:HELICON_ROOT_PATH="${PROJECT_SOURCE_DIR}">
    $<INSTALL_INTERFACE:HELICON_ROOT_PATH="$<INSTALL_PREFIX>">
)

if(HORIZON_ENABLE_HARDCODE_SHADERS)
    target_compile_definitions(Helicon PUBLIC HELICON_ENABLE_HARDCODE_SHADERS)
endif()

target_include_directories(Helicon PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/horizon>
)

target_link_libraries(Helicon PUBLIC
    $<BUILD_INTERFACE:horizon::ktm>
    $<BUILD_INTERFACE:horizon::pfr>
    $<BUILD_INTERFACE:horizon::slang>
    $<BUILD_INTERFACE:horizon::slang_rt>
    $<BUILD_INTERFACE:horizon::gfx>
    $<BUILD_INTERFACE:horizon::spirv_tools_link>
    $<INSTALL_INTERFACE:Horizon::vendor::ktm>
    $<INSTALL_INTERFACE:Horizon::vendor::pfr>
    $<INSTALL_INTERFACE:Horizon::vendor::slang>
    $<INSTALL_INTERFACE:Horizon::vendor::slang-rt>
    $<INSTALL_INTERFACE:Horizon::vendor::gfx>
    $<INSTALL_INTERFACE:Horizon::vendor::spirv-tools-link>
)

# Expose the collected Slang files to parent-project runtime/test helpers.
set_property(TARGET Helicon PROPERTY
    INTERFACE_HELICON_RUNTIME_DEPS "${HORIZON_SLANG_RUNTIME_FILES}")
