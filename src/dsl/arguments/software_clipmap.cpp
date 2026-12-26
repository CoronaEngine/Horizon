#include "software_clipmap.h"
#include "software_dynamic.h"
#include "software_clip_world.h"
#include "dsl/compiler/shader_files.h"
#include "generator/slang/clip_update.h"
#include "generator/slang/software_trace_config.h"
#include <list>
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
    uint32_t cells, texture, exterior_enabled, reserved;
    uint32_t ring[3], pad;
    uint64_t pages, surfaces;
};
static_assert(sizeof(LevelHeader) == 64 && offsetof(LevelHeader, texture) == 20 &&
              offsetof(LevelHeader, pages) == 48);
struct Exterior {
    uint64_t grid, triangles;
};

struct Level {
    LevelHeader header{};
    ClipResidency resident;
    HardwareImage field;
    HardwareBuffer pages, surfaces;
    uint32_t capacity{};
};

Compute::RuntimeShader update_shader(bool propagate) {
    const auto directory = ShaderFiles::instance().runtime_directory() / "slang";
    static const auto seed = compile_grid_kernel(directory, "slang_clip_update.slang");
    static const auto edt = compile_grid_kernel(directory, "slang_clip_propagate.slang");
    return {propagate ? edt : seed, "main", sizeof(ClipPush)};
}

struct Clipmap {
    std::mutex mutex;
    const uint32_t cells = software_sdf_resolution();
    ClipWorld grid;
    uint32_t triangles_offset;
    HardwareBuffer source, world;
    Compute seed{update_shader(false)}, propagate{update_shader(true)};
    struct Window {
        uintptr_t view;
        std::array<Level, level_count> levels{};
    };
    // A scene can outlive a pipeline. Bound the number of retained windows,
    // while keeping the immutable world buffers and kernels shared.
    std::list<Window> windows;

    Window &select_window(uintptr_t view) {
        for (auto it = windows.begin(); it != windows.end(); ++it) {
            if (it->view != view) continue;
            windows.splice(windows.begin(), windows, it);
            return windows.front();
        }
        constexpr size_t max_windows = 4;
        if (windows.size() == max_windows) windows.pop_back();
        auto &window = windows.emplace_front();
        window.view = view;
        return window;
    }

    Clipmap(const SoftwareSceneData &layout, const HardwareBuffer &scene)
        : grid(layout.bytes, layout.index_offset), triangles_offset(layout.index_offset) {
        // A caller can enqueue a device-local scene upload and its first trace
        // in the same batch. Lazy initialization during encode happens before
        // that batch runs, so stage from the immutable CPU layout in this case.
        source = scene.getMappedData() ? scene :
                 HardwareBuffer::upload(checked_dimension(layout.bytes.size()), layout.bytes.data());
        seed.prepare();
        propagate.prepare();
    }

    ClipUpdate move(float3 eye, uintptr_t view = 0) {
        ClipUpdate result;
        auto &commands = result.commands;
        HardwareBuffer scratch;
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
        auto &levels = select_window(view).levels;
        for (uint32_t i = 0; i < level_count; ++i) {
            auto &level = levels[i];
            const float cell = float(16u << i) / float(cells);
            std::array<int32_t, 3> origin;
            for (int axis = 0; axis < 3; ++axis) {
                const float center = std::floor(eye[axis] / (4.f * cell) + .5f);
                origin[axis] = int32_t(center) - int32_t(n / 2);
            }
            std::vector<ClipSlab> slabs;
            const auto jobs = level.resident.move(grid, cells, cell, origin, &slabs);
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
                    header.exterior_enabled = 0;
                    for (int axis = 0; axis < 3; ++axis)
                        if (grid.minimum()[axis] < header.lower[axis] + 2.f * cell ||
                            grid.maximum()[axis] > header.lower[axis] + float(cells - 2) * cell)
                            header.exterior_enabled = 1;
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
                ClipPush push{};
                push.cells = cells;
                push.cell_size = cell;
                // Each disjoint incoming slab needs eight seed samples of
                // context on both sides, even outside the active window.
                // Scratch lives only until this batch retires and can be
                // reused across levels. Retained texels are never rewritten.
                for (const auto &slab : slabs) {
                    push.first = slab.first;
                    std::array<uint32_t, 3> extent{};
                    for (int axis = 0; axis < 3; ++axis) {
                        push.lower[axis] = slab.lower[axis];
                        push.bricks[axis] = slab.size[axis];
                        extent[axis] = 4 * slab.size[axis] + 16;
                    }
                    const auto size = extent[0] * extent[1] * extent[2];
                    if (!scratch || scratch.getElementCount() < size)
                        scratch = HardwareBuffer::deviceLocal(size, sizeof(uint32_t), storage);
                    const Compute::Binding seeds[] = {
                        {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, grid)},
                        {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, triangles), triangles_offset},
                        {tasks.storeReadDescriptor(), Target::Push, offsetof(ClipPush, jobs)},
                        {level.pages.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, pages)},
                        {level.surfaces.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, surfaces)},
                        {scratch.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, scratch)}};
                    const auto data = std::as_bytes(std::span{&push, 1});
                    commands.emplace_back(seed.dispatch(ktm::uvec3(extent[0] / 4, extent[1] / 4, extent[2] / 4),
                                                        data, seeds));
                    const Compute::Binding lines[] = {
                        {scratch.storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, scratch)},
                        {level.field.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, texture), 0, true}};
                    for (uint32_t axis = 0; axis < 3; ++axis) {
                        push.axis = axis;
                        // X then Y then Z. Shrink each completed dimension
                        // by the halo that is no longer needed.
                        const auto width = axis == 0 ? extent[1] : extent[0] - 16;
                        const auto height = axis == 2 ? extent[1] - 16 : extent[2];
                        commands.emplace_back(propagate.dispatch(ktm::uvec3(width, height, 1u), data, lines));
                    }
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
        const auto &levels = state->windows.front().levels;
        if (levels.back().header.exterior_enabled) {
            const auto exterior = address + levels_size;
            params.bindings.push_back({state->world.storeReadDescriptor(), Target::Arguments, exterior});
            params.bindings.push_back({state->world.storeReadDescriptor(), Target::Arguments,
                                       exterior + 8u, state->triangles_offset});
        }
        for (uint32_t i = 0; i < level_count; ++i) {
            const auto &level = levels[i];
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
    return update_clipmap_view(accel, eye, 0);
}

ClipUpdate update_clipmap_view(const Accel &accel, float3 eye, uintptr_t view) {
    const auto *slot = grid_background(accel).resource;
    const auto *binding = slot ? slot->bind.target<ClipBinding>() : nullptr;
    if (!binding) return {};
    std::lock_guard lock(binding->state->mutex);
    return binding->state->move(eye, view);
}

}// namespace ocarina::detail
