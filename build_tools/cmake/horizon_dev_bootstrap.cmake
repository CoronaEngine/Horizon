# horizon_probe_python(<exe> <out_version> <out_ok>)
# Reports "major.minor" and whether it satisfies the >=3.11 floor and runs at all.
function(horizon_probe_python PYTHON OUT_VERSION OUT_OK)
    set(${OUT_VERSION} "" PARENT_SCOPE)
    set(${OUT_OK} FALSE PARENT_SCOPE)
    if(NOT EXISTS "${PYTHON}")
        return()
    endif()
    # TIMEOUT matters: the Microsoft Store "python3" alias is a stub that pops a
    # dialog instead of running, and configure must not hang on it.
    execute_process(
        COMMAND "${PYTHON}" -c "import sys; print('%d.%d' % sys.version_info[:2])"
        OUTPUT_VARIABLE _version
        RESULT_VARIABLE _result
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
        TIMEOUT 20
    )
    if(NOT _result EQUAL 0)
        return()
    endif()
    set(${OUT_VERSION} "${_version}" PARENT_SCOPE)
    if(NOT _version VERSION_LESS "3.11")
        set(${OUT_OK} TRUE PARENT_SCOPE)
    endif()
endfunction()

# horizon_find_base_python(<out_var>)
# Finds the interpreter a new virtual environment is created from.
function(horizon_find_base_python OUT_VAR)
    if(DEFINED HORIZON_PYTHON AND NOT "${HORIZON_PYTHON}" STREQUAL "")
        set(_candidates "${HORIZON_PYTHON}")
    else()
        set(_candidates)
        if(WIN32)
            # Prefer the platform launcher, which knows where each version lives.
            find_program(_horizon_py_launcher NAMES py NO_CACHE)
            if(_horizon_py_launcher)
                foreach(_minor IN ITEMS 13 12 11)
                    execute_process(
                        COMMAND "${_horizon_py_launcher}" "-3.${_minor}"
                                -c "import sys; print(sys.executable)"
                        OUTPUT_VARIABLE _resolved
                        RESULT_VARIABLE _result
                        ERROR_QUIET
                        OUTPUT_STRIP_TRAILING_WHITESPACE
                        TIMEOUT 20
                    )
                    if(_result EQUAL 0 AND EXISTS "${_resolved}")
                        list(APPEND _candidates "${_resolved}")
                    endif()
                endforeach()
            endif()
        endif()
        list(APPEND _candidates "python3.13" "python3.12" "python3.11" "python3" "python")
    endif()

    set(_tried)
    foreach(_candidate IN LISTS _candidates)
        set(_executable "")
        if(IS_ABSOLUTE "${_candidate}")
            if(EXISTS "${_candidate}")
                set(_executable "${_candidate}")
            endif()
        else()
            find_program(_found_python NAMES "${_candidate}" NO_CACHE)
            if(_found_python)
                set(_executable "${_found_python}")
            endif()
        endif()
        if(_executable STREQUAL "")
            continue()
        endif()

        horizon_probe_python("${_executable}" _version _ok)
        list(APPEND _tried "${_executable} (${_version})")
        if(_ok)
            set(${OUT_VAR} "${_executable}" PARENT_SCOPE)
            return()
        endif()
    endforeach()

    message(FATAL_ERROR
        "No CPython 3.11 or newer interpreter was found for the Horizon development environment.\n"
        "  Candidates tried: ${_tried}\n"
        "  Install Python 3.11+ and put it on PATH, or configure with "
        "-DHORIZON_PYTHON=<path to python>.")
endfunction()

# horizon_find_slang_sdk(<out_var>)
# Finds an already downloaded Slang SDK before Conan is asked to build the
# slang package. This keeps an offline/reconfigured build from re-downloading
# the SDK just because Conan created a new recipe revision.
function(horizon_find_slang_sdk OUT_VAR)
    set(${OUT_VAR} "" PARENT_SCOPE)

    set(_roots)
    if(DEFINED ENV{HORIZON_SLANG_SDK_DIR} AND NOT "$ENV{HORIZON_SLANG_SDK_DIR}" STREQUAL "")
        list(APPEND _roots "$ENV{HORIZON_SLANG_SDK_DIR}")
    endif()
    if(DEFINED ENV{HORIZON_SLANG_CACHE_DIR} AND NOT "$ENV{HORIZON_SLANG_CACHE_DIR}" STREQUAL "")
        set(_cache_root "$ENV{HORIZON_SLANG_CACHE_DIR}")
    elseif(WIN32)
        if(DEFINED ENV{LOCALAPPDATA})
            set(_cache_root "$ENV{LOCALAPPDATA}/horizon/slang")
        endif()
    else()
        if(DEFINED ENV{XDG_CACHE_HOME})
            set(_cache_root "$ENV{XDG_CACHE_HOME}/horizon/slang")
        elseif(DEFINED ENV{HOME})
            set(_cache_root "$ENV{HOME}/.cache/horizon/slang")
        endif()
    endif()
    if(DEFINED _cache_root AND NOT _cache_root STREQUAL "")
        list(APPEND _roots "${_cache_root}")
    endif()

    foreach(_root IN LISTS _roots)
        if(EXISTS "${_root}")
            file(GLOB _sdk_headers
                "${_root}/include/slang.h"
                "${_root}/sdk/include/slang.h"
                "${_root}/*/include/slang.h"
                "${_root}/*/sdk/include/slang.h")
            foreach(_header IN LISTS _sdk_headers)
                get_filename_component(_sdk "${_header}" DIRECTORY)
                get_filename_component(_sdk "${_sdk}" DIRECTORY)
                if(EXISTS "${_sdk}/include/slang.h"
                   AND IS_DIRECTORY "${_sdk}/lib"
                   AND IS_DIRECTORY "${_sdk}/bin")
                    set(${OUT_VAR} "${_sdk}" PARENT_SCOPE)
                    return()
                endif()
            endforeach()
        endif()
    endforeach()

    # A previous Conan package may be the only local copy of the SDK.
    if(DEFINED ENV{CONAN_HOME} AND NOT "$ENV{CONAN_HOME}" STREQUAL "")
        set(_conan_home "$ENV{CONAN_HOME}")
    elseif(WIN32)
        if(DEFINED ENV{USERPROFILE})
            set(_conan_home "$ENV{USERPROFILE}/.conan2")
        endif()
    elseif(DEFINED ENV{HOME})
        set(_conan_home "$ENV{HOME}/.conan2")
    endif()
    if(DEFINED _conan_home AND EXISTS "${_conan_home}")
        file(GLOB _sdk_headers
            "${_conan_home}/p/*/*/p/include/slang.h"
            "${_conan_home}/p/*/*/b/sdk/include/slang.h")
        foreach(_header IN LISTS _sdk_headers)
            get_filename_component(_sdk "${_header}" DIRECTORY)
            get_filename_component(_sdk "${_sdk}" DIRECTORY)
            if(EXISTS "${_sdk}/include/slang.h"
               AND IS_DIRECTORY "${_sdk}/lib"
               AND IS_DIRECTORY "${_sdk}/bin")
                set(${OUT_VAR} "${_sdk}" PARENT_SCOPE)
                return()
            endif()
        endforeach()
    endif()
endfunction()

function(horizon_dev_bootstrap)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${HORIZON_BUILD_TOOLS_DIR}/git_submodules.py"
        "${HORIZON_BUILD_TOOLS_DIR}/binary_dependencies.py"
        "${HORIZON_BUILD_TOOLS_DIR}/build_environment.py"
        "${HORIZON_BUILD_TOOLS_DIR}/cmake/horizon_third_party.cmake"
        "${HORIZON_BUILD_TOOLS_DIR}/cmake/horizon_slang.cmake"
        "${HORIZON_BUILD_TOOLS_DIR}/cmake/horizon_vulkan.cmake"
        "${HORIZON_BUILD_TOOLS_DIR}/git_tool.py"
        "${HORIZON_BUILD_TOOLS_DIR}/ninja_tool.py"
        "${HORIZON_BUILD_TOOLS_DIR}/file_lock.py"
        "${HORIZON_BUILD_TOOLS_DIR}/requirements-build.txt")
    if(NOT DEFINED HORIZON_DEV_CONFIGURATION OR HORIZON_DEV_CONFIGURATION STREQUAL "")
        set(HORIZON_DEV_CONFIGURATION "RelWithDebInfo" CACHE STRING "Horizon developer configuration")
    endif()
    if(NOT DEFINED HORIZON_DEV_TARGET_FAMILY OR HORIZON_DEV_TARGET_FAMILY STREQUAL "")
        set(HORIZON_DEV_TARGET_FAMILY "examples" CACHE STRING "Horizon developer target family")
    endif()

    set_property(CACHE HORIZON_DEV_CONFIGURATION PROPERTY STRINGS
        Debug Release RelWithDebInfo MinSizeRel)
    set(_horizon_configurations Debug Release RelWithDebInfo MinSizeRel)
    list(FIND _horizon_configurations "${HORIZON_DEV_CONFIGURATION}" _horizon_configuration_index)
    if(_horizon_configuration_index EQUAL -1)
        message(FATAL_ERROR
            "Unsupported HORIZON_DEV_CONFIGURATION='${HORIZON_DEV_CONFIGURATION}'. "
            "Expected one of: ${_horizon_configurations}")
    endif()

    set_property(CACHE HORIZON_DEV_TARGET_FAMILY PROPERTY STRINGS
        core engine tools examples ocarina ocarina-tests)
    set(_horizon_target_families core engine tools examples ocarina ocarina-tests)
    list(FIND _horizon_target_families "${HORIZON_DEV_TARGET_FAMILY}" _horizon_target_family_index)
    if(_horizon_target_family_index EQUAL -1)
        message(FATAL_ERROR
            "Unsupported HORIZON_DEV_TARGET_FAMILY='${HORIZON_DEV_TARGET_FAMILY}'. "
            "Expected one of: ${_horizon_target_families}")
    endif()

    # Apply the same feature policy the old Conan package options carried.
    # Variables supplied by a preset or -D win over the family defaults.
    set(_horizon_defaults_ENGINE ON)
    set(_horizon_defaults_TESTS OFF)
    set(_horizon_defaults_TOOLS OFF)
    set(_horizon_defaults_EXAMPLES OFF)
    set(_horizon_defaults_OCARINA OFF)
    set(_horizon_defaults_OCARINA_TESTS OFF)
    if(HORIZON_DEV_TARGET_FAMILY STREQUAL "core")
        set(_horizon_defaults_ENGINE OFF)
        set(_horizon_defaults_TESTS ON)
    elseif(HORIZON_DEV_TARGET_FAMILY STREQUAL "engine")
        set(_horizon_defaults_TESTS ON)
    elseif(HORIZON_DEV_TARGET_FAMILY STREQUAL "tools")
        set(_horizon_defaults_TOOLS ON)
    elseif(HORIZON_DEV_TARGET_FAMILY STREQUAL "examples")
        set(_horizon_defaults_TESTS ON)
        set(_horizon_defaults_EXAMPLES ON)
        set(_horizon_defaults_OCARINA ON)
    elseif(HORIZON_DEV_TARGET_FAMILY STREQUAL "ocarina-tests")
        set(_horizon_defaults_OCARINA ON)
        set(_horizon_defaults_OCARINA_TESTS ON)
    else()
        set(_horizon_defaults_OCARINA ON)
    endif()
    foreach(_feature IN ITEMS ENGINE TESTS TOOLS EXAMPLES OCARINA OCARINA_TESTS)
        if(NOT DEFINED HORIZON_BUILD_${_feature} OR HORIZON_BUILD_${_feature} STREQUAL "")
            set(HORIZON_BUILD_${_feature} ${_horizon_defaults_${_feature}} CACHE BOOL
                "Horizon ${_feature} feature for ${HORIZON_DEV_TARGET_FAMILY}" FORCE)
        endif()
    endforeach()
    unset(_horizon_defaults_ENGINE)
    unset(_horizon_defaults_TESTS)
    unset(_horizon_defaults_TOOLS)
    unset(_horizon_defaults_EXAMPLES)
    unset(_horizon_defaults_OCARINA)
    unset(_horizon_defaults_OCARINA_TESTS)
    unset(_feature)

    string(TOLOWER "${HORIZON_DEV_CONFIGURATION}" _horizon_configuration_slug)
    set(_horizon_build_environment
        "${CMAKE_CURRENT_SOURCE_DIR}/build/${HORIZON_DEV_TARGET_FAMILY}/${_horizon_configuration_slug}/generators/dev_build_environment.cmake")
    # An IDE preset can enable additional features without changing its family
    # or build directory. Preserve them on every reload.
    set(_horizon_bootstrap_options)
    if(HORIZON_BUILD_OCARINA)
        list(APPEND _horizon_bootstrap_options --with-ocarina)
    endif()
    if(HORIZON_BUILD_OCARINA_TESTS)
        list(APPEND _horizon_bootstrap_options --with-ocarina-tests)
    endif()
    if(HORIZON_BUILD_TESTS)
        list(APPEND _horizon_bootstrap_options --with-tests)
    endif()

    set(_horizon_bootstrap_env)
    horizon_find_slang_sdk(_horizon_slang_sdk)
    if(NOT _horizon_slang_sdk STREQUAL "")
        message(STATUS "[Horizon] Reusing cached Slang SDK: ${_horizon_slang_sdk}")
        list(APPEND _horizon_bootstrap_env "HORIZON_SLANG_SDK_DIR=${_horizon_slang_sdk}")
    endif()

    # The toolchain lives in a project virtual environment. HORIZON_VENV moves it
    # out of the checkout for hosts that confine executables to the directory they
    # start from: such a Python could not write pip's caches. The
    # environment variable is read so an IDE or shell can point at it without
    # editing tracked files; -D still wins.
    if((NOT DEFINED HORIZON_VENV OR HORIZON_VENV STREQUAL "")
       AND DEFINED ENV{HORIZON_VENV} AND NOT "$ENV{HORIZON_VENV}" STREQUAL "")
        set(HORIZON_VENV "$ENV{HORIZON_VENV}" CACHE PATH "Horizon virtual environment")
    endif()
    if(NOT DEFINED HORIZON_VENV OR HORIZON_VENV STREQUAL "")
        set(HORIZON_VENV "${CMAKE_CURRENT_SOURCE_DIR}/.venv" CACHE PATH "Horizon virtual environment")
    endif()
    get_filename_component(_horizon_venv "${HORIZON_VENV}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

    if(WIN32)
        set(_horizon_python "${_horizon_venv}/Scripts/python.exe")
        set(_horizon_scripts "${_horizon_venv}/Scripts")
        set(_horizon_exe ".exe")
    else()
        set(_horizon_python "${_horizon_venv}/bin/python")
        set(_horizon_scripts "${_horizon_venv}/bin")
        set(_horizon_exe "")
    endif()

    if(NOT DEFINED ENV{HORIZON_DEV_BOOTSTRAP_ACTIVE})
        if(EXISTS "${_horizon_venv}/pyvenv.cfg")
            horizon_probe_python("${_horizon_python}" _horizon_python_version _horizon_python_ok)
            if(NOT _horizon_python_ok)
                message(FATAL_ERROR
                    "[Horizon] ${_horizon_python} reports '${_horizon_python_version}' but Python 3.11+ is required.\n"
                    "  Delete ${_horizon_venv} and re-run the configure step.")
            endif()
        else()
            horizon_find_base_python(_horizon_base_python)
            message(STATUS "[Horizon] Creating virtual environment at ${_horizon_venv}")
            execute_process(
                COMMAND "${_horizon_base_python}" -m venv "${_horizon_venv}"
                RESULT_VARIABLE _horizon_create_result
                ERROR_VARIABLE _horizon_create_error
            )
            if(NOT _horizon_create_result EQUAL 0)
                message(FATAL_ERROR
                    "[Horizon] Failed to create ${_horizon_venv} (exit ${_horizon_create_result}):\n"
                    "${_horizon_create_error}")
            endif()
            horizon_probe_python("${_horizon_python}" _horizon_python_version _horizon_python_ok)
            if(NOT _horizon_python_ok)
                message(FATAL_ERROR
                    "[Horizon] ${_horizon_python} reports '${_horizon_python_version}' but Python 3.11+ is required.")
            endif()
        endif()

        # Skip pip entirely when the environment already has Ninja: that keeps
        # an offline reconfigure working and keeps every IDE reload fast.
        set(_horizon_need_pip FALSE)
        if(NOT EXISTS "${_horizon_scripts}/ninja${_horizon_exe}")
            set(_horizon_need_pip TRUE)
        endif()

        if(_horizon_need_pip)
            message(STATUS "[Horizon] Installing build requirements into ${_horizon_venv}")
            execute_process(
                COMMAND "${_horizon_python}" -m pip install
                        --disable-pip-version-check --no-input
                        -r "${HORIZON_BUILD_TOOLS_DIR}/requirements-build.txt"
                RESULT_VARIABLE _horizon_pip_result
                ECHO_OUTPUT_VARIABLE
                ECHO_ERROR_VARIABLE
            )
            if(NOT _horizon_pip_result EQUAL 0)
                message(FATAL_ERROR
                    "[Horizon] pip install failed (exit ${_horizon_pip_result}).\n"
                    "  Requirements: ${HORIZON_BUILD_TOOLS_DIR}/requirements-build.txt")
            endif()
        endif()

        message(STATUS "Running Horizon dependency bootstrap with the project environment")
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -E env
                    --modify "PATH=path_list_prepend:${_horizon_scripts}"
                    ${_horizon_bootstrap_env}
                    "${_horizon_python}" "${HORIZON_BUILD_TOOLS_DIR}/dev.py" _bootstrap
                    --configuration "${HORIZON_DEV_CONFIGURATION}"
                    --target-family "${HORIZON_DEV_TARGET_FAMILY}"
                    ${_horizon_bootstrap_options}
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            RESULT_VARIABLE _horizon_bootstrap_result
            COMMAND_ECHO STDOUT
        )
        if(NOT _horizon_bootstrap_result EQUAL 0)
            message(FATAL_ERROR
                "Horizon dependency bootstrap failed (exit code ${_horizon_bootstrap_result}).")
        endif()
    endif()

    if(NOT EXISTS "${_horizon_build_environment}")
        message(FATAL_ERROR "Horizon build environment was not generated: ${_horizon_build_environment}")
    endif()
    include("${_horizon_build_environment}")
    include(horizon_ninja)
    horizon_configure_ninja()
    set(HORIZON_DEV_BUILD_ENVIRONMENT "${_horizon_build_environment}" PARENT_SCOPE)
    set(HORIZON_DEV_PYTHON "${HORIZON_DEV_PYTHON}" PARENT_SCOPE)

    # Ninja Multi-Config otherwise defaults CMAKE_CONFIGURATION_TYPES to
    # "Debug;Release;RelWithDebInfo" and builds the first entry when no --config
    # is given, which is how IDE-driven builds (VS Code CMake Tools synthesizes a
    # build preset without --config) silently ended up compiling Debug against
    # RelWithDebInfo-only dependencies.
    #
    # Pin the directory to its provisioned configuration so a bare
    # `cmake --build <dir>` is correct and a mismatched --config fails loudly.
    if(CMAKE_GENERATOR MATCHES "Multi-Config|Visual Studio|Xcode")
        set(CMAKE_CONFIGURATION_TYPES "${HORIZON_DEV_CONFIGURATION}" CACHE STRING
            "Horizon configuration provisioned for this build directory" FORCE)
        set(CMAKE_DEFAULT_BUILD_TYPE "${HORIZON_DEV_CONFIGURATION}" CACHE STRING
            "Configuration built when --config is omitted" FORCE)
    else()
        set(CMAKE_BUILD_TYPE "${HORIZON_DEV_CONFIGURATION}" CACHE STRING
            "Horizon build type provisioned for this build directory" FORCE)
    endif()
    set(CMAKE_TRY_COMPILE_CONFIGURATION "${HORIZON_DEV_CONFIGURATION}" CACHE STRING
        "Configuration used for try_compile checks" FORCE)
endfunction()
