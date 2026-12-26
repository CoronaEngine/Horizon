#include "software_clipmap.h"
#include "software_clip_world.h"
#include "dsl/compiler/shader_files.h"
#include "generator/slang/clip_update.h"
#include "generator/slang/software_trace_config.h"
#include <mutex>

namespace ocarina::detail {
namespace {

constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
constexpr uint32_t page_stride = 64 * 3 * sizeof(uint32_t);
constexpr uint32_t level_count = 3;

// Keep the three descriptors and the logical-to-physical mapping together.
// The encoder snapshots this table for each dispatch, just like the TLAS.
struct LevelHeader {
    float lower[3], cell;
    uint32_t cells, texture, exterior_nodes, reserved;
    uint32_t ring[3], pad;
    uint64_t pages, surfaces;
};
static_assert(sizeof(LevelHeader) == 64 && offsetof(LevelHeader, texture) == 20 &&
              offsetof(LevelHeader, pages) == 48);
struct Exterior {
    uint64_t nodes, triangles;
};

struct Level {
    LevelHeader header{};
    ClipResidency resident;
    HardwareImage field;
    HardwareBuffer pages, surfaces;
    uint32_t capacity{};
};

Compute::RuntimeShader update_shader() {
    static const auto code = compile_clip_update(ShaderFiles::instance().runtime_directory() / "slang");
    return {code, "main", sizeof(ClipPush)};
}

struct Clipmap {
    std::mutex mutex;
    const uint32_t cells = software_sdf_resolution();
    Bytes nodes;
    HardwareBuffer source, world;
    Compute pipeline{update_shader()};
    std::array<Level, level_count> levels{};

    Clipmap(const SoftwareSceneData &layout, const HardwareBuffer &scene) {
        if (!layout.index_offset || layout.index_offset >= layout.bytes.size() ||
            layout.index_offset % sizeof(ClipNode) || (layout.bytes.size() - layout.index_offset) % 48)
            throw std::invalid_argument("Invalid clipmap world data");
        const auto count = layout.index_offset / sizeof(ClipNode);
        const auto triangles = (layout.bytes.size() - layout.index_offset) / 48;
        if (count != 2 * triangles - 1)
            throw std::invalid_argument("Invalid clipmap tree size");
        nodes.assign(layout.bytes.begin(), layout.bytes.begin() + layout.index_offset);
        for (uint32_t i = 0; i < count; ++i) {
            ClipNode node;
            std::memcpy(&node, nodes.data() + i * sizeof(node), sizeof(node));
            if (node.escape <= i || node.escape > count ||
                (node.triangle != UINT32_MAX && node.triangle >= triangles))
                throw std::invalid_argument("Invalid clipmap tree link");
        }
        // A caller can enqueue a device-local scene upload and its first trace
        // in the same batch. Lazy initialization during encode happens before
        // that batch runs, so stage from the immutable CPU layout in this case.
        source = scene.getMappedData() ? scene :
                 HardwareBuffer::upload(checked_dimension(layout.bytes.size()), layout.bytes.data());
        pipeline.prepare();
    }

    ClipUpdate move(float3 eye) {
        ClipUpdate result;
        auto &commands = result.commands;
        const uint32_t n = cells / 4;
        const uint32_t volume = cells * cells * cells;
        // Beyond this range float32 cannot preserve a half-cell offset.
        // Retain the last valid window (or use the origin on first bind).
        // The exterior walk still covers geometry outside that window.
        const float limit = float((1 << 21) - n);
        for (int axis = 0; axis < 3; ++axis) {
            const float center = std::floor(eye[axis] * float(cells) / 64.f + .5f);
            if (!std::isfinite(center) || std::abs(center) >= limit) return {};
        }
        if (!world) {
            // The public upload can be host-visible. Keep the spatial index
            // local to the GPU for the many reads in the distance kernel.
            world = HardwareBuffer::deviceLocal(checked_dimension(source.getElementCount()),
                                                checked_dimension(source.getElementSize()), storage);
            commands.emplace_back(source.copyTo(world));
            source = {};
        }
        for (uint32_t i = 0; i < level_count; ++i) {
            auto &level = levels[i];
            const float cell = float(16u << i) / float(cells);
            std::array<int32_t, 3> origin;
            for (int axis = 0; axis < 3; ++axis) {
                const float center = std::floor(eye[axis] / (4.f * cell) + .5f);
                origin[axis] = int32_t(center) - int32_t(n / 2);
            }
            const auto jobs = level.resident.move(nodes, cells, cell, origin);
            result.bricks[i] = checked_dimension(jobs.size());
            if (!jobs.empty()) {
                auto &header = level.header;
                header.cells = cells;
                header.cell = cell;
                for (int axis = 0; axis < 3; ++axis) {
                    header.lower[axis] = float(origin[axis] * 4) * cell;
                    header.ring[axis] = 4u * uint32_t((origin[axis] % int(n) + int(n)) % int(n));
                }
                if (i == level_count - 1) {
                    // Scenes contained in the outer box need no exterior walk.
                    ClipNode root;
                    std::memcpy(&root, nodes.data(), sizeof(root));
                    header.exterior_nodes = 0;
                    for (int axis = 0; axis < 3; ++axis)
                        if (root.lo[axis] < header.lower[axis] + 2.f * cell ||
                            root.hi[axis] > header.lower[axis] + float(cells - 2) * cell)
                            header.exterior_nodes = checked_dimension(nodes.size() / sizeof(ClipNode));
                }
                if (!level.field) {
                    level.field = HardwareImage(HardwareImage::CreateInfo{
                        .width = cells, .height = cells, .format = HardwareImage::Format::R8_UNORM,
                        .usage = HardwareImage::Usage::SampledStorageImage, .linearFiltering = true, .depth = cells});
                    level.pages = HardwareBuffer::deviceLocal(volume / 64, sizeof(uint32_t), storage);
                }
                const uint32_t needed = std::max(1u, level.resident.page_count());
                if (level.capacity < needed) {
                    // Leave room for changes in occupancy. Page numbers of
                    // retained bricks must survive a pool growth unchanged.
                    level.capacity = std::min(volume / 64, needed + needed / 4 + 8u);
                    auto pool = HardwareBuffer::deviceLocal(level.capacity, page_stride, storage);
                    if (level.surfaces) commands.emplace_back(level.surfaces.copyTo(pool));
                    level.surfaces = std::move(pool);
                }
                HardwareBuffer tasks;
                commands.emplace_back(tasks.createDeviceLocal(storage, jobs.data(), jobs.size(), sizeof(ClipJob)));
                const Compute::Binding bindings[] = {
                    {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, nodes)},
                    {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, triangles), nodes.size()},
                    {tasks.storeReadDescriptor(), Target::Push, offsetof(ClipPush, jobs)},
                    {level.pages.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, pages)},
                    {level.surfaces.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, surfaces)},
                    {level.field.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, texture), 0, true}};
                ClipPush push{};
                push.count = checked_dimension(nodes.size() / sizeof(ClipNode));
                push.cells = cells;
                push.cell_size = cell;
                // Bound even a cold build to modest individual dispatches.
                for (uint32_t first = 0; first < result.bricks[i];) {
                    const auto count = std::min(4096u, result.bricks[i] - first);
                    push.first = first;
                    commands.emplace_back(pipeline.dispatch(ktm::uvec3(count, 1u, 1u),
                        std::as_bytes(std::span{&push, 1}), bindings));
                    first += count;
                }
            }
            result.field_bytes += volume;
            result.page_bytes += volume / 64 * sizeof(uint32_t);
            result.surface_bytes += level.capacity * page_stride;
        }
        return result;
    }
};

// Standalone Accel users have no camera parameter. Initialize a stationary
// field on first use. A view can supply its eye before that first dispatch,
// avoiding a second full update and preserving the public argument ABI.
struct ClipBinding {
    std::shared_ptr<Clipmap> state;

    void operator()(Parameters &params, Target target, uint32_t offset, Usage) const {
        if (!params.software_trace) throw std::invalid_argument("Hardware tracing requires a native TLAS");
        std::lock_guard lock(state->mutex);
        if (!state->world) {
            auto initial = state->move(make_float3(0.f));
            HardwareExecutor gpu;
            for (auto &command : initial.commands) gpu << std::move(command);
            gpu.commit().wait();
        }
        constexpr uint32_t levels_size = level_count * sizeof(LevelHeader);
        const auto address = params.allocate(1, levels_size + sizeof(Exterior));
        params.pointers.push_back({target, offset, address});
        if (state->levels.back().header.exterior_nodes) {
            const auto exterior = address + levels_size;
            params.bindings.push_back({state->world.storeReadDescriptor(), Target::Arguments, exterior});
            params.bindings.push_back({state->world.storeReadDescriptor(), Target::Arguments,
                                       exterior + 8u, state->nodes.size()});
        }
        for (uint32_t i = 0; i < level_count; ++i) {
            const auto &level = state->levels[i];
            const uint32_t base = address + i * uint32_t(sizeof(LevelHeader));
            std::memcpy(params.arguments.data() + base, &level.header, sizeof(LevelHeader));
            params.bindings.push_back({level.field.storeSampledDescriptor(), Target::Arguments,
                                      base + uint32_t(offsetof(LevelHeader, texture)), 0, true});
            params.bindings.push_back({level.pages.storeReadDescriptor(), Target::Arguments,
                                      base + uint32_t(offsetof(LevelHeader, pages))});
            params.bindings.push_back({level.surfaces.storeReadDescriptor(), Target::Arguments,
                                      base + uint32_t(offsetof(LevelHeader, surfaces))});
        }
    }
};

}// namespace

MemoryBlock clipmap_block(const SoftwareSceneData &layout, const HardwareBuffer &scene) {
    return resource_block(uint64_t{}, ClipBinding{std::make_shared<Clipmap>(layout, scene)});
}

ClipUpdate update_clipmap(const Accel &accel, float3 eye) {
    const auto *slot = accel.memory_block().resource;
    const auto *binding = slot ? slot->bind.target<ClipBinding>() : nullptr;
    if (!binding) return {};
    std::lock_guard lock(binding->state->mutex);
    return binding->state->move(eye);
}

}// namespace ocarina::detail
