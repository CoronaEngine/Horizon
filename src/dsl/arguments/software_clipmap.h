#pragma once

#include "software_scene.h"
#include <array>

namespace ocarina::detail {

// Internal host bridge. Enqueue these commands on the view's stream before
// encoding its traces. A view within the same snapped bounds has no commands.
struct ClipUpdate {
    std::vector<HardwareExecutor::Command> commands;
    std::array<uint32_t, 3> bricks{};
    uint64_t field_bytes{}, page_bytes{}, surface_bytes{};
};

[[nodiscard]] MemoryBlock clipmap_block(const SoftwareSceneData &layout, const HardwareBuffer &scene);
[[nodiscard]] MemoryBlock detach_clip_instances(const MemoryBlock &block, std::span<const uint32_t> removed,
                                               std::vector<HardwareExecutor::Command> &commands);
[[nodiscard]] ClipUpdate update_clipmap(const Accel &accel, float3 eye);
// The owner selects its window before encoding that view's trace commands.
[[nodiscard]] ClipUpdate update_clipmap_view(const Accel &accel, float3 eye, uintptr_t view);

}// namespace ocarina::detail
