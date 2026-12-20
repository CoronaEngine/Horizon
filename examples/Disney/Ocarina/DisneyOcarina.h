#pragma once

#include "../../ExampleBase.h"
#include "../../RayExampleSupport.h"

class DisneyOcarina final : public ExampleBase {
public:
    explicit DisneyOcarina(void* native_window);
    ~DisneyOcarina() override = default;
    void run(float) override;

private:
    ocarina_example::Output frame;
    ocarina::float3 camera_position, light_direction;
    ocarina::Float3 eye_uniform, light_uniform;
    ocarina::KernelProgram<void(ocarina::Texture2D)> shader;
    ocarina_example::TracePipeline pipeline;
};
