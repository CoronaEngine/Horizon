#pragma once

#include "../../RayExampleSupport.h"

class BaselineOcarina final {
public:
    explicit BaselineOcarina(void* native_window, ocarina::TraceMode mode = ocarina::TraceMode::Auto);
    void run(float seconds);

private:
    ocarina_example::Output frame;
    ocarina::Float3 eye_uniform;
    ocarina::KernelProgram<void(ocarina::Texture2D)> shader;
    ocarina_example::TracePipeline pipeline;
};
