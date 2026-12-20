#pragma once

#include "../../ExampleBase.h"
#include "../../RayExampleSupport.h"

class BaselineOcarina final : public ExampleBase {
public:
    explicit BaselineOcarina(void* native_window);
    ~BaselineOcarina() override = default;
    void run(float seconds) override;

private:
    ocarina_example::Output frame;
    ocarina::Float3 eye_uniform;
    ocarina::KernelProgram<void(ocarina::Texture2D)> shader;
    ocarina_example::TracePipeline pipeline;
};
