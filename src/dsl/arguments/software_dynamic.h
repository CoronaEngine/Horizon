#pragma once

#include "software_scene.h"

namespace ocarina::detail {

// A grid owns a snapshot of its geometry. Recorded traces keep the previous
// snapshot alive even if the next pose overwrites the input vertex buffer.
struct DynamicGrid {
    HardwareBuffer data;
    std::shared_ptr<Compute> builder;
};
struct DynamicInstance {
    DynamicGrid grid;
    uint32_t instance;
    float4x4 transform;
};

[[nodiscard]] DynamicGrid build_dynamic_grid(std::vector<HardwareExecutor::Command> &commands,
    const HardwareBuffer &vertices, const HardwareBuffer &indices, uint32_t vertex_count,
    uint32_t triangle_count, uint32_t vertex_stride, uint32_t position_offset, uint32_t triangle_stride);
[[nodiscard]] Accel combine_dynamic(const Accel &background, std::span<const DynamicInstance> instances,
                                    std::vector<HardwareExecutor::Command> &commands);
[[nodiscard]] MemoryBlock grid_scene_block(MemoryBlock background);
[[nodiscard]] const MemoryBlock &grid_background(const Accel &scene);

}// namespace ocarina::detail
