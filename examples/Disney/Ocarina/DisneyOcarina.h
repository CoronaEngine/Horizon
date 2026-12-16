#pragma once

#include "../../ExampleBase.h"
#include "Horizon.h"
#include "dsl/compiler/compute.h"
#include <variant>

#include <cstdint>
#include <vector>

class DisneyOcarina final : public ExampleBase {
public:
    explicit DisneyOcarina(void* native_window);
    ~DisneyOcarina() override = default;
    void run(float) override;

private:
    static constexpr int width = 800, height = 600;
    HardwareDisplayer display;
    HardwareImage frame{width, height, HardwareImage::Format::RGBA8_UNORM};
    HardwareExecutor gpu;
    ocarina::float3 camera_position, light_direction;
    ocarina::Float3 eye_uniform, light_uniform;
    ocarina::KernelProgram<void(ocarina::Buffer<uint32_t>)> shader;
    std::variant<ComputePipeline<>, RayTracePipeline<>> pipeline;
    HardwareBuffer output_buffer = HardwareBuffer::deviceLocal(width * height, sizeof(uint32_t),
                                                              HardwareBuffer::Usage::StorageBuffer);
};
