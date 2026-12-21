#pragma once

#include "../../RayExampleSupport.h"

class DisneyOcarina final {
public:
    explicit DisneyOcarina(void* native_window, ocarina::TraceMode mode = ocarina::TraceMode::Auto);
    void run(float seconds);

private:
    ocarina_example::Output frame;
    ocarina::float3 camera_position, light_direction;
    ocarina::Float3 eye_uniform, light_uniform;
    ocarina::KernelProgram<void(ocarina::Texture2D)> shader;
    ocarina_example::TracePipeline pipeline;
};
