add_executable(test-trace-modes test_trace_modes.cpp)
target_link_libraries(test-trace-modes PRIVATE ocarina-native)
add_executable(test-sdf-mesh test_sdf_mesh.cpp)
target_link_libraries(test-sdf-mesh PRIVATE ocarina-native)
add_executable(test-software-trace test_software_trace.cpp)
target_link_libraries(test-software-trace PRIVATE ocarina-native)
add_executable(test-clip-world test_clip_world.cpp)
target_link_libraries(test-clip-world PRIVATE ocarina-native)
add_custom_target(ocarina-trace-mode-tests DEPENDS test-trace-modes
    test-sdf-mesh test-software-trace test-clip-world
    test-runtime-backend-performance test-runtime-runtime-parity-extended test-runtime-slang-capabilities)
set_target_properties(test-trace-modes test-sdf-mesh test-software-trace test-clip-world PROPERTIES FOLDER "ocarina/test/trace_modes")

function(trace_mode_test case)
    set(name "horizon.trace_mode.${case}")
    add_test(NAME "${name}" COMMAND ${ARGN})
    set_tests_properties("${name}" PROPERTIES
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:test-trace-modes>"
        LABELS "trace-mode-local" RUN_SERIAL TRUE TIMEOUT 300 SKIP_RETURN_CODE 77
        SKIP_REGULAR_EXPRESSION "TRACE_MODE_UNAVAILABLE")
endfunction()

ocarina_add_test(test-callable-pipeline GPU LOCAL_TRACE CATEGORY runtime SOURCES ../runtime/test_callable_pipeline.cpp)
ocarina_add_test(test-render-parity GPU LOCAL_TRACE CATEGORY runtime SOURCES ../runtime/test_render_parity.cpp)
ocarina_add_test(test-accel-update GPU LOCAL_TRACE CATEGORY runtime SOURCES ../runtime/test_accel_update.cpp)
ocarina_add_test(test-backend-capability-probe GPU LOCAL_TRACE CATEGORY runtime
    SOURCES ../runtime/test_backend_capability_probe.cpp
    CASES empty-accel fast-build mesh-rebuild same-batch-accel multistream-ray-params)
trace_mode_test(slang-ray-query $<TARGET_FILE:test-runtime-slang-capabilities> --case ray-query)
trace_mode_test(runtime-parity $<TARGET_FILE:test-runtime-runtime-parity-extended> --case ray-tracing)
trace_mode_test(backend-performance $<TARGET_FILE:test-runtime-backend-performance> --ci --raytracing-only)
trace_mode_test(capability-audit "${Python_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../run_capability_audit.py"
    --runtime "$<TARGET_FILE_DIR:test-runtime-backend-capability-probe>"
    --output "${CMAKE_CURRENT_BINARY_DIR}/capability-audit/$<CONFIG>" --ray-tracing)
set_tests_properties(horizon.trace_mode.capability-audit PROPERTIES TIMEOUT 1200)

foreach(case compute auto query pipeline concurrent query-images pipeline-images)
    trace_mode_test("${case}" $<TARGET_FILE:test-trace-modes> "${case}")
endforeach()
trace_mode_test(software $<TARGET_FILE:test-trace-modes> software)
trace_mode_test(software.selection $<TARGET_FILE:test-software-trace> --check-selection)
set_tests_properties(horizon.trace_mode.software.selection PROPERTIES
    ENVIRONMENT "OC_SOFTWARE_TRACE=;OC_SOFTWARE_BACKEND=;OC_SDF_RESOLUTION=")
# Exercise the default fallback without inheriting a per-mesh SDF override.
set(software_env "OC_SOFTWARE_TRACE=1;OC_SOFTWARE_BACKEND=;OC_SDF_RESOLUTION=128")
trace_mode_test(software.dynamic-grid $<TARGET_FILE:test-software-trace> --check-grid)
trace_mode_test(software.alpha $<TARGET_FILE:test-software-trace> --check-alpha)
set_tests_properties(horizon.trace_mode.software.alpha PROPERTIES ENVIRONMENT "${software_env}")
trace_mode_test(query.alpha $<TARGET_FILE:test-software-trace> --alpha-query)
trace_mode_test(pipeline.alpha $<TARGET_FILE:test-software-trace> --alpha-pipeline)
set_tests_properties(horizon.trace_mode.software horizon.trace_mode.software.dynamic-grid PROPERTIES ENVIRONMENT "${software_env}")
# Non-power-of-two clipmap sizes exercise negative world-space ring indices.
foreach(resolution 80 128 192)
    trace_mode_test("software.surface-${resolution}" $<TARGET_FILE:test-software-trace> --check-surface)
    set_tests_properties("horizon.trace_mode.software.surface-${resolution}" PROPERTIES
        ENVIRONMENT "OC_SOFTWARE_TRACE=1;OC_SOFTWARE_BACKEND=clipmap;OC_SDF_RESOLUTION=${resolution};OC_SDF_FAST=0")
endforeach()
trace_mode_test(software.surface-fast $<TARGET_FILE:test-software-trace> --check-surface)
set_tests_properties(horizon.trace_mode.software.surface-fast PROPERTIES ENVIRONMENT "${software_env};OC_SDF_FAST=1")
trace_mode_test(software.sdf-mesh $<TARGET_FILE:test-sdf-mesh>)
trace_mode_test(software.sdf $<TARGET_FILE:test-software-trace>)
trace_mode_test(software.sdf-alpha $<TARGET_FILE:test-software-trace> --check-alpha)
trace_mode_test(software.clip-world $<TARGET_FILE:test-clip-world>)
trace_mode_test(software.clipmap $<TARGET_FILE:test-software-trace>)
set_tests_properties(horizon.trace_mode.software.clip-world horizon.trace_mode.software.clipmap PROPERTIES
    ENVIRONMENT "OC_SOFTWARE_TRACE=1;OC_SOFTWARE_BACKEND=clipmap;OC_SDF_RESOLUTION=128")
set_tests_properties(horizon.trace_mode.software.sdf-mesh horizon.trace_mode.software.sdf
    horizon.trace_mode.software.sdf-alpha PROPERTIES
    ENVIRONMENT "OC_SOFTWARE_TRACE=1;OC_SOFTWARE_BACKEND=sdf;OC_SDF_RESOLUTION=64")
trace_mode_test(large $<TARGET_FILE:test-trace-modes> large)
trace_mode_test(software.large $<TARGET_FILE:test-trace-modes> large)
trace_mode_test(software.cache
    "${CMAKE_COMMAND}" "-DTEST=$<TARGET_FILE:test-trace-modes>" "-DMODE=software"
    "-DROOT=${CMAKE_CURRENT_BINARY_DIR}/cache-$<CONFIG>" "-DPYTHON=${Python_EXECUTABLE}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/check_trace_mode_cache.cmake")
set_tests_properties(horizon.trace_mode.software.large horizon.trace_mode.software.cache
    PROPERTIES ENVIRONMENT "${software_env}")
foreach(case empty-accel fast-build mesh-rebuild same-batch-accel multistream-ray-params)
    trace_mode_test("software.${case}" $<TARGET_FILE:test-runtime-backend-capability-probe> --case "${case}")
    set_tests_properties("horizon.trace_mode.software.${case}" PROPERTIES ENVIRONMENT "${software_env}")
endforeach()
trace_mode_test(software.accel-update $<TARGET_FILE:test-runtime-accel-update>)
trace_mode_test(software.render-parity $<TARGET_FILE:test-runtime-render-parity>)
set_tests_properties(horizon.trace_mode.software.accel-update horizon.trace_mode.software.render-parity
    PROPERTIES ENVIRONMENT "${software_env}")
foreach(mode query pipeline)
    foreach(case empty-accel fast-build mesh-rebuild same-batch-accel multistream-ray-params)
        trace_mode_test("${mode}.${case}" $<TARGET_FILE:test-runtime-backend-capability-probe> --case "${case}" "${mode}")
    endforeach()
    trace_mode_test("${mode}.cache"
        "${CMAKE_COMMAND}" "-DTEST=$<TARGET_FILE:test-trace-modes>" "-DMODE=${mode}"
        "-DROOT=${CMAKE_CURRENT_BINARY_DIR}/cache-$<CONFIG>" "-DPYTHON=${Python_EXECUTABLE}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_trace_mode_cache.cmake")
endforeach()
trace_mode_test(rejection-wrapper "${Python_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_trace_rejection_wrapper.py"
    "${CMAKE_COMMAND}")
foreach(reason workgroup warp limit-axis limit-product unavailable-query unavailable-pipeline)
    trace_mode_test("reject.${reason}"
        "${CMAKE_COMMAND}" "-DTEST=$<TARGET_FILE:test-trace-modes>" "-DREASON=${reason}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_trace_mode_rejections.cmake")
endforeach()
trace_mode_test(performance
    "${CMAKE_COMMAND}" "-DTEST=$<TARGET_FILE:test-trace-modes>" "-DROOT=${CMAKE_CURRENT_BINARY_DIR}/performance-$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/check_trace_mode_performance.cmake")
