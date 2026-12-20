file(GLOB_RECURSE sources CONFIGURE_DEPENDS "*.cpp" "*.h")
add_library(ocarina-dsl STATIC ${sources})
set_target_properties(ocarina-dsl PROPERTIES FOLDER "ocarina" POSITION_INDEPENDENT_CODE ON)
target_include_directories(ocarina-dsl PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/src/dsl")
target_link_libraries(ocarina-dsl PUBLIC ocarina-generator Horizon)
target_link_libraries(ocarina-dsl PRIVATE tinybvh::tinybvh)
