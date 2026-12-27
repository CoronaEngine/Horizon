#pragma once

#include "software_scene.h"
#include <array>

namespace ocarina::detail {

// A grid owns a snapshot of its geometry. Recorded traces keep the previous
// snapshot alive even if the next pose overwrites the input vertex buffer.
struct DynamicGrid {
    HardwareBuffer data;
    std::shared_ptr<Compute> builder;
    uint32_t byte_offset{};
    uint32_t face_count{};
};
// A local surface token is resolved against the current instance table.
// The last range ends at the total number of faces in the field.
struct FieldRange {
    uint32_t end, instance;
};
struct DynamicInstance {
    DynamicGrid grid;
    uint32_t instance;
    float4x4 transform;
    std::span<const FieldRange> ranges{};
};

struct DynamicGridSource {
    HardwareBuffer vertices, indices;
    uint32_t vertex_count, triangle_count, vertex_stride, position_offset, triangle_stride;
    // A non-null identity groups parts of one actor for allocation only.
    // Valid for the duration of build_dynamic_grids, never dereferenced.
    const void *owner{};
    // Non-owning for the duration of the build only. The caller has
    // verified that the parts share a local frame and visibility.
    std::span<const DynamicGridSource> parts{};
};
// Private hint from a completed skinning pass. A partial update is only
// legal on the previous field's lattice with identical ordered face ranges.
// The bit mask covers the concatenated faces including all extra parts.
struct PoseGridUpdate {
    bool bounded{};
    std::array<float, 3> lower{}, upper{};
    const DynamicGrid *previous{};
    std::span<const uint32_t> changed{};
};
[[nodiscard]] std::vector<DynamicGrid> update_pose_grids(std::vector<HardwareExecutor::Command> &commands,
                                                         std::span<const DynamicGridSource> sources,
                                                         std::span<const PoseGridUpdate> updates);
// One output per input, including empty meshes. Unrelated actors never
// share allocations: a paused actor cannot pin another actor's old pose.
[[nodiscard]] std::vector<DynamicGrid> build_dynamic_grids(std::vector<HardwareExecutor::Command> &commands,
                                                          std::span<const DynamicGridSource> sources);
[[nodiscard]] DynamicGrid build_dynamic_grid(std::vector<HardwareExecutor::Command> &commands,
    const HardwareBuffer &vertices, const HardwareBuffer &indices, uint32_t vertex_count,
    uint32_t triangle_count, uint32_t vertex_stride, uint32_t position_offset, uint32_t triangle_stride);
[[nodiscard]] Accel combine_dynamic(const Accel &background, std::span<const DynamicInstance> instances,
                                    std::vector<HardwareExecutor::Command> &commands);
[[nodiscard]] Accel combine_dynamic(const Accel &background, std::span<const DynamicInstance> instances,
                                    std::vector<HardwareExecutor::Command> &commands,
                                    std::span<const uint32_t> background_slots);
// The input is a baked background, without the overlay. Indices refer to
// the original bake, not the potentially reordered public instance table.
[[nodiscard]] Accel detach_static_instances(const Accel &background, std::span<const uint32_t> removed,
                                            std::vector<HardwareExecutor::Command> &commands);
[[nodiscard]] MemoryBlock grid_scene_block(MemoryBlock background);
[[nodiscard]] const MemoryBlock &grid_background(const Accel &scene);

}// namespace ocarina::detail
