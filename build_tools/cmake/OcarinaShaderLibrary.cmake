include_guard(GLOBAL)

# ocarina_shader_library(<target> [BASE_DIR <directory>] [ALIAS <symbol>] FILES <file>...)
# Include a generated proxy with #include OCARINA_SHADER(<path relative to BASE_DIR>).
# A single-file invocation can override the default C++ symbol, e.g. lighting_hlsl.
function(ocarina_shader_library target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "BASE_DIR;ALIAS" "FILES")
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "ocarina_shader_library: unknown target '${target}'")
    endif()
    if(arg_UNPARSED_ARGUMENTS OR arg_KEYWORDS_MISSING_VALUES OR NOT arg_FILES)
        message(FATAL_ERROR
            "Expected ocarina_shader_library(<target> [BASE_DIR <directory>] [ALIAS <symbol>] FILES <file>...)")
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
        set(_source "${_root}/${_relative}.cpp")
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
            OUTPUT "${_header}" "${_source}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_directory}"
            COMMAND "$<TARGET_FILE:Horizon::ocarina_shader_header>"
                --input "${_input}" --output "${_header}" --source "${_source}"
                --include-name "${_relative}" --depfile "${_depfile}" ${_alias_args}
            DEPENDS "${_input}" "$<TARGET_FILE:Horizon::ocarina_shader_header>"
            DEPFILE "${_depfile}"
            DEPENDS_EXPLICIT_ONLY
            COMMENT "Generating Ocarina function library ${_relative} for ${target}"
            VERBATIM)
        target_sources("${target}" PRIVATE "${_header}" "${_source}")
        list(APPEND _symbols "${_symbol}")
        list(APPEND _headers "${_header}")
    endforeach()
    target_include_directories("${target}" BEFORE PRIVATE "${_root}")
    set_target_properties("${target}" PROPERTIES
        OCARINA_SHADER_LIBRARY_SYMBOLS "${_symbols}"
        OCARINA_SHADER_LIBRARY_HEADERS "${_headers}"
        OCARINA_SHADER_LIBRARY_INCLUDE_DIR "${_root}")
endfunction()
