set(SCRIPTS_SOURCE_FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp"
)

source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SCRIPTS_SOURCE_FILES})
add_executable(ShaderCompileScripts ${SCRIPTS_SOURCE_FILES})

target_include_directories(ShaderCompileScripts PUBLIC ${PROJECT_SOURCE_DIR})

set_target_properties(ShaderCompileScripts PROPERTIES
    VS_DEBUGGER_WORKING_DIRECTORY $<TARGET_FILE_DIR:ShaderCompileScripts>
)

target_link_libraries(ShaderCompileScripts PRIVATE Helicon)

helicon_install_runtime_deps(ShaderCompileScripts)

if(HORIZON_BUILD_OCARINA)
    # Build-time generator for Ocarina external shader libraries: reflects a
    # GLSL/HLSL/Slang file and writes typed C++ proxies next to the target.
    add_executable(ocarina_shader_header
        "${CMAKE_CURRENT_SOURCE_DIR}/ocarina_shader_header/main.cpp")
    target_link_libraries(ocarina_shader_header PRIVATE slang::slang)
    set_target_properties(ocarina_shader_header PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        FOLDER "tools")
    helicon_install_runtime_deps(ocarina_shader_header)
endif()