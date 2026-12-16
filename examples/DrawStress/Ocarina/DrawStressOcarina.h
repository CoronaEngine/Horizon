#pragma once

#include "../../ExampleBase.h"
#include "Horizon.h"
#include "dsl/compiler/compute.h"
#include "dsl/arguments/software_scene.h"
#include <variant>

#include <cstdint>
#include <vector>

class DrawStressOcarina final : public ExampleBase {
public:
    explicit DrawStressOcarina(void* native_window);
    ~DrawStressOcarina() override = default;
    void run(float seconds) override;

private:
    static constexpr int width = 800, height = 600;
    static constexpr int dim = 40;
    HardwareDisplayer display;
    HardwareImage frame{width, height, HardwareImage::Format::RGBA8_UNORM};
    HardwareExecutor gpu;
    RayTracePipeline<>::AccelerationStructure tlas;
    std::vector<RayTracePipeline<>::Instance> instances;
    std::vector<ocarina::SoftwareInstance> software_instances;
    std::array<ocarina::SoftwareMeshData, 1> software_mesh;
    std::array<HardwareBuffer, 1> mesh_buffer;
    bool built{};
    ocarina::Float3 eye_uniform;
    ocarina::KernelProgram<void(ocarina::Accel, ocarina::Buffer<uint32_t>)> shader;
    std::variant<ComputePipeline<>, RayTracePipeline<>> pipeline;
    HardwareBuffer output_buffer = HardwareBuffer::deviceLocal(width * height, sizeof(uint32_t),
                                                              HardwareBuffer::Usage::StorageBuffer);
};
