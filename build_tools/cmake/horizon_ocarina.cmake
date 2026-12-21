include_guard(GLOBAL)

if(NOT HORIZON_BUILD_OCARINA)
    return()
endif()

include_directories(${PROJECT_SOURCE_DIR}/src)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/")

set(CMAKE_FIND_PACKAGE_SORT_ORDER NATURAL)
set(CMAKE_FIND_PACKAGE_SORT_DIRECTION DEC)

add_library(ocarina-include INTERFACE)
target_include_directories(ocarina-include INTERFACE ${PROJECT_SOURCE_DIR}/src)

add_subdirectory(src/core)
add_subdirectory(src/math)
add_subdirectory(src/ast)
add_subdirectory(src/generator)
add_subdirectory(src/dsl)

add_library(ocarina-native INTERFACE)
target_link_libraries(ocarina-native INTERFACE
        ocarina-math
        ocarina-dsl
        ocarina-ast
        ocarina-generator
        ocarina-core)

# Ocarina clients share one runtime directory. Stage the builtins and DLLs
# once, even when building a single test without the examples or ocarina.dll.
add_custom_target(ocarina-shader-assets
    COMMAND "${CMAKE_COMMAND}" -E copy_directory_if_different
        "${PROJECT_SOURCE_DIR}/src/generator/slang/builtin/slang"
        "$<TARGET_FILE_DIR:ocarina-core>/slang" VERBATIM)
if(WIN32)
    add_dependencies(ocarina-shader-assets ocarina-slang-runtime)
    add_custom_command(TARGET ocarina-shader-assets POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:Vulkan::Loader>" "$<TARGET_FILE_DIR:ocarina-core>" VERBATIM)
endif()
add_dependencies(ocarina-dsl ocarina-shader-assets)

add_library(ocarina SHARED src/main.cpp)
target_link_libraries(ocarina ocarina-native)

# ocarina tests are opt-in from the root Horizon project.
if(HORIZON_BUILD_OCARINA_TESTS)
    add_subdirectory(src/tests)
endif()

set_target_properties(ocarina PROPERTIES
        PUBLIC_HEADER "${HEADER_FILES}"
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_LIBRARY_OUTPUT_DIRECTORY}
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
        WINDOWS_EXPORT_ALL_SYMBOLS ON
        FOLDER "ocarina")
