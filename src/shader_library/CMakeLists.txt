# Standalone build tool. Only its generated sources use the Ocarina runtime.
add_executable(ocarina_shader_header
    main.cpp
    reflection.cpp reflection.h
    codegen.cpp codegen.h
    compiler.cpp compiler.h)
add_executable(Horizon::ocarina_shader_header ALIAS ocarina_shader_header)
target_link_libraries(ocarina_shader_header PRIVATE slang::slang)
set_target_properties(ocarina_shader_header PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    FOLDER "tools")

if(WIN32)
    # Both the build tool and Ocarina clients run from the same bin directory.
    add_custom_target(ocarina-slang-runtime
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:ocarina_shader_header>"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${HORIZON_SLANG_RUNTIME_FILES}
            "$<TARGET_FILE_DIR:ocarina_shader_header>" VERBATIM)
    add_dependencies(ocarina_shader_header ocarina-slang-runtime)
endif()
