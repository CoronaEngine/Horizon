#pragma once

#include "../../RayExampleSupport.h"
#include "dsl/arguments/software_scene.h"

#include <array>
#include <vector>

class DrawStressOcarina final {
public:
    explicit DrawStressOcarina(void* native_window, ocarina::TraceMode mode = ocarina::TraceMode::Auto);
    void run(float seconds);

private:
    static constexpr int dim = 40;
    ocarina_example::Output frame;
    RayTracePipeline<>::AccelerationStructure tlas;
    std::vector<RayTracePipeline<>::Instance> instances;
    std::vector<ocarina::SoftwareInstance> software_instances;
    std::array<ocarina::SoftwareMeshData, 1> software_mesh;
    std::array<HardwareBuffer, 1> mesh_buffer;
    bool built{};
    ocarina::Float3 eye_uniform;
    ocarina::KernelProgram<void(ocarina::Accel, ocarina::Texture2D)> shader;
    ocarina_example::TracePipeline pipeline;
};
