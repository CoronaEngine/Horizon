add_executable(HorizonExamples
    main.cpp
    ExampleOutput.cpp
    Baseline/tiny_obj_loader.cpp
    Baseline/Ocarina/example_baseline_ocarina.cpp
    Baseline/Raster/example_baseline_raster.cpp
    Disney/Ocarina/example_disney_ocarina.cpp
    Disney/Raster/example_disney_raster.cpp
    DrawStress/Ocarina/example_drawstress_ocarina.cpp
    DrawStress/Raster/example_drawstress_raster.cpp
)
target_include_directories(HorizonExamples PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(HorizonExamples PRIVATE
    Horizon ocarina-native horizon::ktm horizon::sdl horizon::stb horizon::tinyobjloader)
ocarina_shader_library(HorizonExamples FILES
    Baseline/Slang/shaders/baseline.slang
    Disney/Slang/shaders/disney.slang
    DrawStress/Slang/shaders/drawstress.slang)

# The interactive example and readback benchmark share the same Ocarina kernels.
add_library(OcarinaRasterScene OBJECT
    ExampleOutput.cpp
    OcarinaRasterization/example_ocarina_rasterization.cpp)
target_include_directories(OcarinaRasterScene PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(OcarinaRasterScene PUBLIC Horizon ocarina-native horizon::sdl)
ocarina_shader_library(OcarinaRasterScene
    BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/OcarinaRasterization"
    FILES shaders/face_tint.glsl shaders/lighting.hlsl shaders/pattern.slang)
add_executable(OcarinaRasterizationExample OcarinaRasterization/main.cpp)
add_executable(OcarinaRasterReadbackBenchmark OcarinaRasterization/benchmark_raster_readback.cpp)
target_link_libraries(OcarinaRasterizationExample PRIVATE OcarinaRasterScene)
target_link_libraries(OcarinaRasterReadbackBenchmark PRIVATE OcarinaRasterScene)

# Compile-only experiment for material/algorithm module separation through Ocarina branch pruning.
add_executable(OcarinaCompileBenchmark CompileBenchmark/compile_benchmark.cpp)
target_include_directories(OcarinaCompileBenchmark PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(OcarinaCompileBenchmark PRIVATE ocarina-native)

foreach(target IN ITEMS HorizonExamples OcarinaRasterizationExample OcarinaRasterReadbackBenchmark
                     OcarinaCompileBenchmark)
    set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endforeach()

if(TARGET horizon-tests)
    add_dependencies(horizon-tests HorizonExamples)
    foreach(scene IN ITEMS baseline disney drawstress)
        foreach(variant IN ITEMS edsl slang raytrace)
            set(mode "${scene}_${variant}")
            add_test(NAME horizon.examples.${mode} COMMAND HorizonExamples "${mode}")
            set_tests_properties(horizon.examples.${mode} PROPERTIES
                LABELS "horizon;examples;gpu" RUN_SERIAL TRUE TIMEOUT 120
                ENVIRONMENT "OCARINA_SNAPSHOT=${CMAKE_CURRENT_BINARY_DIR}/${mode}-$<CONFIG>.png")
            if(variant STREQUAL "raytrace")
                set_tests_properties(horizon.examples.${mode} PROPERTIES
                    ENVIRONMENT_MODIFICATION "OC_SOFTWARE_TRACE=unset:"
                    FAIL_REGULAR_EXPRESSION "trace_mode=Compute"
                    SKIP_REGULAR_EXPRESSION "RayTracingPipeline unavailable without VK_KHR_")
            elseif(NOT scene STREQUAL "baseline")
                set_tests_properties(horizon.examples.${mode} PROPERTIES
                    SKIP_REGULAR_EXPRESSION "draw_id\\(\\) requires shader draw parameters")
            endif()
        endforeach()
    endforeach()
endif()
