include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/horizon_runtime_deps.cmake")

_horizon_require_target(Vulkan::Loader "in-tree third_party/vulkan-loader")

function(horizon_install_vulkan_runtime target_name)
    if(NOT WIN32 OR NOT TARGET Vulkan::Loader)
        return()
    endif()
    if(NOT TARGET ${target_name})
        message(FATAL_ERROR "horizon_install_vulkan_runtime: target '${target_name}' does not exist")
    endif()
    add_custom_command(
        TARGET ${target_name}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Vulkan::Loader>" "$<TARGET_FILE_DIR:${target_name}>"
        VERBATIM)
endfunction()
