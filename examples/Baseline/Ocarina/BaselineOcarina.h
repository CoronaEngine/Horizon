#pragma once

#include "../../ExampleBase.h"
#include "Horizon.h"
#include "dsl/compiler/compute.h"
#include <variant>

#include <cstdint>
#include <vector>

class BaselineOcarina final : public ExampleBase {
public:
    explicit BaselineOcarina(void* native_window);
    ~BaselineOcarina() override = default;
    void run(float seconds) override;

private:
    static constexpr int width = 800, height = 600;
    HardwareDisplayer display;
    HardwareImage frame{width, height, HardwareImage::Format::RGBA8_SRGB};
    HardwareExecutor gpu;
    ocarina::Float3 eye_uniform;
    ocarina::KernelProgram<void(ocarina::Buffer<uint32_t>)> shader;
    std::variant<ComputePipeline<>, RayTracePipeline<>> pipeline;
    HardwareBuffer output_buffer = HardwareBuffer::deviceLocal(width * height, sizeof(uint32_t),
                                                              HardwareBuffer::Usage::StorageBuffer);
};
