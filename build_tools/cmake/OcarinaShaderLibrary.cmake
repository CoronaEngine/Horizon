include_guard(GLOBAL)

# ocarina_shader_library(<target> [BASE_DIR <directory>] [ALIAS <symbol>]
#                        [STAGE <stage> [ENTRY <entry>]] FILES <file>...)
# OCARINA_SHADER(<path relative to BASE_DIR>) includes the generated function
# proxy or, for a complete shader stage, its SPIR-V word array.
# A single-file invocation can override the default C++ symbol, e.g. lighting_hlsl.
function(ocarina_shader_library target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "BASE_DIR;ALIAS;STAGE;ENTRY" "FILES")
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "ocarina_shader_library: unknown target '${target}'")
    endif()
    if(arg_UNPARSED_ARGUMENTS OR arg_KEYWORDS_MISSING_VALUES OR NOT arg_FILES)
        message(FATAL_ERROR
            "Expected ocarina_shader_library(<target> [BASE_DIR <directory>] [ALIAS <symbol>] [STAGE <stage> [ENTRY <entry>]] FILES <file>...)")
    endif()
    if(DEFINED arg_STAGE AND NOT arg_STAGE MATCHES "^(compute|vertex|fragment)$")
        message(FATAL_ERROR "ocarina_shader_library: STAGE must be compute, vertex or fragment")
    endif()
    if(DEFINED arg_ENTRY AND (NOT DEFINED arg_STAGE OR NOT arg_ENTRY MATCHES "^[A-Za-z_][A-Za-z0-9_]*$"))
        message(FATAL_ERROR "ocarina_shader_library: ENTRY requires STAGE and an entry point identifier")
    endif()
    if(DEFINED arg_STAGE)
        # A stage can be included without linking the C++20 EDSL runtime.
        target_compile_features("${target}" PRIVATE cxx_std_17)
    endif()
    if(DEFINED arg_ALIAS)
        list(LENGTH arg_FILES _count)
        if(NOT _count EQUAL 1 OR NOT arg_ALIAS MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
            message(FATAL_ERROR "ocarina_shader_library: ALIAS requires an identifier and exactly one file")
        endif()
    endif()
    if(NOT arg_BASE_DIR)
        set(arg_BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    cmake_path(ABSOLUTE_PATH arg_BASE_DIR NORMALIZE OUTPUT_VARIABLE _base)

    # Isolate multiple targets and simultaneous builds of different configurations.
    set(_root "${CMAKE_CURRENT_BINARY_DIR}/ocarina_shader_library/${target}/$<CONFIG>")
    # Consumers export this directory as an imported include path. CMake rejects
    # imported include directories that do not exist at generate time, even
    # though the actual headers are produced later by the custom commands below.
    if(CMAKE_CONFIGURATION_TYPES)
        foreach(_corona_config IN LISTS CMAKE_CONFIGURATION_TYPES)
            file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ocarina_shader_library/${target}/${_corona_config}")
        endforeach()
    else()
        set(_corona_config "${CMAKE_BUILD_TYPE}")
        if(_corona_config STREQUAL "")
            set(_corona_config "Release")
        endif()
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ocarina_shader_library/${target}/${_corona_config}")
    endif()
    get_property(_symbols TARGET "${target}" PROPERTY OCARINA_SHADER_LIBRARY_SYMBOLS)
    get_property(_headers TARGET "${target}" PROPERTY OCARINA_SHADER_LIBRARY_HEADERS)
    foreach(_file IN LISTS arg_FILES)
        cmake_path(ABSOLUTE_PATH _file BASE_DIRECTORY "${_base}" NORMALIZE OUTPUT_VARIABLE _input)
        cmake_path(IS_PREFIX _base "${_input}" _inside)
        if(NOT _inside OR NOT EXISTS "${_input}" OR IS_DIRECTORY "${_input}")
            message(FATAL_ERROR "ocarina_shader_library: expected a file under '${_base}', got '${_file}'")
        endif()
        cmake_path(RELATIVE_PATH _input BASE_DIRECTORY "${_base}" OUTPUT_VARIABLE _relative)
        set(_header "${_root}/${_relative}.hpp")
        set(_outputs "${_header}")
        if(DEFINED arg_STAGE)
            set(_mode_args --stage "${arg_STAGE}")
            if(DEFINED arg_ENTRY)
                list(APPEND _mode_args --entry "${arg_ENTRY}")
            endif()
        else()
            list(APPEND _outputs "${_root}/${_relative}.cpp")
            set(_mode_args --source "${_root}/${_relative}.cpp")
        endif()
        set(_depfile "${_root}/${_relative}.d")
        if(_header IN_LIST _headers)
            message(FATAL_ERROR "ocarina_shader_library: duplicate include path '${_relative}' in ${target}")
        endif()
        cmake_path(GET _input FILENAME _name)
        string(MAKE_C_IDENTIFIER "${_name}" _symbol)
        if(DEFINED arg_ALIAS)
            set(_symbol "${arg_ALIAS}")
            set(_alias_args --alias "${_symbol}")
        endif()
        if(_symbol IN_LIST _symbols)
            message(FATAL_ERROR
                "ocarina_shader_library: '${_symbol}' already exists in ${target}. "
                "Call ocarina_shader_library separately with ALIAS for '${_relative}'.")
        endif()

        cmake_path(GET _header PARENT_PATH _directory)
        add_custom_command(
            OUTPUT ${_outputs}
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_directory}"
            COMMAND "$<TARGET_FILE:Horizon::ocarina_shader_header>"
                --input "${_input}" --output "${_header}" ${_mode_args}
                --include-name "${_relative}" --depfile "${_depfile}" ${_alias_args}
            DEPENDS "${_input}" "$<TARGET_FILE:Horizon::ocarina_shader_header>"
            DEPFILE "${_depfile}"
            DEPENDS_EXPLICIT_ONLY
            COMMENT "Generating Ocarina shader ${_relative} for ${target}"
            VERBATIM)
        target_sources("${target}" PRIVATE ${_outputs})
        list(APPEND _symbols "${_symbol}")
        list(APPEND _headers "${_header}")
    endforeach()
    target_include_directories("${target}" BEFORE PRIVATE "${_root}")
    set_target_properties("${target}" PROPERTIES
        OCARINA_SHADER_LIBRARY_SYMBOLS "${_symbols}"
        OCARINA_SHADER_LIBRARY_HEADERS "${_headers}"
        OCARINA_SHADER_LIBRARY_INCLUDE_DIR "${_root}")
endfunction()
