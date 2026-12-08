include_guard(GLOBAL)

# ocarina_shader_library(<target>
#     [OUTPUT_DIR <dir>]
#     FILES <shader>...)
#
# Generates one typed C++ header per external shader file (GLSL, HLSL or Slang)
# with the ocarina_shader_header tool and adds the output directory to the
# target's include path. Every header is regenerated when its shader changes:
#
#     ocarina_shader_library(my_example
#         FILES shaders/lighting.hlsl shaders/face_tint.glsl)
#
#     #include "lighting_hlsl.hpp"
#     ocarina::shader_library::lighting_hlsl.shadeAlbedo(albedo, normal)
#
# The generated struct exposes every reflected function as a typed
# ExternalShader::Function and every global as an ExternalShader::Variable, so
# call sites are checked by the C++ compiler.
function(ocarina_shader_library TARGET)
    cmake_parse_arguments(_args "" "OUTPUT_DIR" "FILES" ${ARGN})

    if(NOT TARGET ocarina_shader_header)
        message(FATAL_ERROR
            "ocarina_shader_library requires the ocarina_shader_header target; "
            "build with HORIZON_BUILD_OCARINA=ON.")
    endif()
    if(NOT _args_FILES)
        message(FATAL_ERROR "ocarina_shader_library requires FILES")
    endif()
    if(NOT _args_OUTPUT_DIR)
        set(_args_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/ocarina_shader_library")
    endif()

    set(_generated_headers)
    foreach(_shader IN LISTS _args_FILES)
        if(NOT IS_ABSOLUTE "${_shader}")
            set(_shader "${CMAKE_CURRENT_SOURCE_DIR}/${_shader}")
        endif()
        if(NOT EXISTS "${_shader}")
            message(FATAL_ERROR "ocarina_shader_library: shader not found: ${_shader}")
        endif()
        get_filename_component(_extension "${_shader}" EXT)
        string(SUBSTRING "${_extension}" 1 -1 _extension)
        get_filename_component(_stem "${_shader}" NAME_WE)
        set(_header "${_args_OUTPUT_DIR}/${_stem}_${_extension}.hpp")

        add_custom_command(
            OUTPUT "${_header}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_args_OUTPUT_DIR}"
            COMMAND $<TARGET_FILE:ocarina_shader_header>
                    --input "${_shader}" --output "${_header}"
            DEPENDS "${_shader}" ocarina_shader_header
            COMMENT "Generating shader library header ${_stem}_${_extension}.hpp"
            VERBATIM)
        list(APPEND _generated_headers "${_header}")
    endforeach()

    target_sources(${TARGET} PRIVATE ${_generated_headers})
    target_include_directories(${TARGET} PRIVATE "${_args_OUTPUT_DIR}")
    set_property(TARGET ${TARGET} PROPERTY OCARINA_SHADER_LIBRARY_HEADERS ${_generated_headers})
endfunction()
