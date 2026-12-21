add_executable(horizon-test-hardware test_hardware.cpp test_public_headers.cpp)
# The white-box checks inspect native queue and barrier state.
target_link_libraries(horizon-test-hardware PRIVATE Horizon horizon::volk horizon::vma)
target_include_directories(horizon-test-hardware PRIVATE
    "${PROJECT_SOURCE_DIR}/tests"
    "${PROJECT_SOURCE_DIR}/src"
)
if(MSVC)
    target_compile_options(horizon-test-hardware PRIVATE /utf-8)
endif()

add_test(NAME horizon-test-hardware COMMAND horizon-test-hardware)
add_dependencies(horizon-tests horizon-test-hardware)
horizon_install_vulkan_runtime(horizon-test-hardware)
set_tests_properties(horizon-test-hardware PROPERTIES LABELS "hardware;cpu" TIMEOUT 30)
add_test(NAME horizon.hardware.gpu COMMAND horizon-test-hardware --gpu)
set_tests_properties(horizon.hardware.gpu PROPERTIES
    LABELS "hardware;gpu" TIMEOUT 90 SKIP_RETURN_CODE 77)
