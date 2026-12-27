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
// 64 surface records followed by 64 packed seed bytes. Propagated R8
// distances alone cannot distinguish a narrow-band seed from its neighbour.
constexpr uint32_t page_stride = 64 * (3 * sizeof(uint32_t) + 1);
constexpr uint32_t level_count = 3, backdrop_field = 1, sparse_field = 2;
// Four float4s per affine distance record, baked by slang_clip_update.
constexpr uint32_t patch_stride = 64;

// Keep the sampled field and the logical-to-physical mapping together.
// The encoder snapshots this table for each dispatch, just like the TLAS.
struct LevelHeader {
    float lower[3], cell;
    uint32_t cells, texture, exterior, reserved;
    uint32_t ring[3], pad;
    uint64_t pages, surfaces;
};
static_assert(sizeof(LevelHeader) == 64 && offsetof(LevelHeader, texture) == 20 &&
              offsetof(LevelHeader, pages) == 48);

struct Level {
    LevelHeader header{};
    ClipResidency resident;
    HardwareImage field;
    HardwareBuffer pages, surfaces;
    uint32_t capacity{};
};

Compute::RuntimeShader update_shader(bool propagate) {
    const auto directory = ShaderFiles::instance().runtime_directory() / "slang";
    const auto cache = ShaderFiles::instance().cache_directory();
    static const auto seed = compile_grid_kernel(directory, "slang_clip_update.slang", cache);
    static const auto edt = compile_grid_kernel(directory, "slang_clip_propagate.slang", cache);
    return {propagate ? edt : seed, "main", sizeof(ClipPush)};
}

struct Clipmap {
    std::mutex mutex;
    const uint32_t cells = software_sdf_resolution();
    std::shared_ptr<const ClipWorld> grid;
    uint32_t triangles_offset;
    HardwareBuffer source, world;
    // Shared by all views of the same static scene and populated on demand.
    Level backdrop;
    HardwareBuffer patches;
    std::shared_ptr<Compute> seed = std::make_shared<Compute>(update_shader(false));
    std::shared_ptr<Compute> propagate = std::make_shared<Compute>(update_shader(true));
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
        : grid(std::make_shared<ClipWorld>(layout.bytes, layout.index_offset)), triangles_offset(layout.index_offset) {
        // A caller can enqueue a device-local scene upload and its first trace
        // in the same batch. Lazy initialization during encode happens before
        // that batch runs, so stage from the immutable CPU layout in this case.
        source = scene.getMappedData() ? scene :
                 HardwareBuffer::upload(checked_dimension(layout.bytes.size()), layout.bytes.data());
        seed->prepare();
        propagate->prepare();
    }

    void bake_patches(std::vector<HardwareExecutor::Command> &commands) {
        const auto count = grid->grid().triangles;
        patches = HardwareBuffer::deviceLocal(count, patch_stride, storage);
        const Compute::Binding bindings[] = {
            {world.storeReadDescriptor(), Target::Push, offsetof(ClipPush, triangles), triangles_offset},
            {patches.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, surfaces)}};
        ClipPush push{};
        push.axis = 3;
        push.cells = count;
        for (uint32_t offset = 0; offset < count; offset += 64u * 65535u) {
            push.first = offset;
            const auto groups = std::min(65535u, (count - offset + 63u) / 64u);
            commands.emplace_back(seed->dispatch(ktm::uvec3(groups, 1u, 1u),
                                                  std::as_bytes(std::span{&push, 1}), bindings));
        }
    }

    void enqueue(const Level &level, const std::vector<ClipJob> &jobs, const std::vector<ClipSlab> &slabs,
                 HardwareBuffer &scratch, std::vector<HardwareExecutor::Command> &commands,
                 const std::array<int32_t, 3> *previous, std::span<const uint32_t> removed = {}) {
        const auto cell = level.header.cell;
        // Slab coordinates are implicit on the GPU. Append the sorted slots
        // to the page list so a fork only re-seeds bricks that lost a winner.
        std::vector<uint32_t> pages;
        pages.reserve(jobs.size() + removed.size());
        for (const auto &job : jobs) pages.push_back(job.page);
        pages.insert(pages.end(), removed.begin(), removed.end());
        HardwareBuffer tasks;
        commands.emplace_back(tasks.createDeviceLocal(storage, pages.data(), checked_dimension(pages.size()), sizeof(uint32_t)));
        ClipPush push{};
        push.cells = cells;
        push.cell_size = cell;
        push.removed_first = checked_dimension(jobs.size());
        push.removed_count = uint32_t(removed.size());
        if (previous) {
            // Only slots in the old/new intersection still have valid seeds.
            // Never reuse another incoming slab's unwritten or recycled page.
            const auto origin = level.resident.origin();
            for (int k = 0; k < 3; ++k) {
                push.retained_lo[k] = std::max((*previous)[k], origin[k]);
                push.retained_hi[k] = std::min((*previous)[k], origin[k]) + int32_t(cells / 4);
            }
        }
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
                {level.pages.storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, pages)},
                {level.surfaces.storeReadWriteDescriptor(), Target::Push, offsetof(ClipPush, surfaces)},
                {scratch.storeWriteDescriptor(), Target::Push, offsetof(ClipPush, scratch)}};
            const auto data = std::as_bytes(std::span{&push, 1});
            commands.emplace_back(seed->dispatch(ktm::uvec3(extent[0] / 4, extent[1] / 4, extent[2] / 4),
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
                commands.emplace_back(propagate->dispatch(ktm::uvec3(width, height, 1u), data, lines));
            }
        }
    }

    // Fork on the first move/removal of a baked instance, never on a pose
    // tick. A previously encoded trace may still reference every old buffer.
    // Keep the CSR index and original page assignment conservative. Replacing
    // the removed faces with degenerate triangles prevents future seed and
    // distance patch generation, including after a camera roll.
    Clipmap(const Clipmap &old, std::span<const uint32_t> removed,
            std::vector<HardwareExecutor::Command> &commands)
        : cells(old.cells), grid(old.grid), triangles_offset(old.triangles_offset), backdrop(old.backdrop),
          seed(old.seed), propagate(old.propagate), windows(old.windows) {
        const auto &src = old.world ? old.world : old.source;
        world = HardwareBuffer::deviceLocal(checked_dimension(src.getElementCount()),
                                            checked_dimension(src.getElementSize()), storage);
        commands.emplace_back(src.copyTo(world));
        if (old.patches) {
            patches = HardwareBuffer::deviceLocal(grid->grid().triangles, patch_stride, storage);
            commands.emplace_back(old.patches.copyTo(patches));
        }
        std::array<float, 3> lo = grid->maximum(), hi = grid->minimum();
        bool changed = false;
        for (const auto &range : grid->ranges()) {
            if (!std::binary_search(removed.begin(), removed.end(), range.instance)) continue;
            commands.emplace_back(world.fill(0, triangles_offset + range.first * sizeof(ClipTriangle),
                                             range.count * sizeof(ClipTriangle)));
            if (patches)
                commands.emplace_back(patches.fill(0, uint64_t(range.first) * patch_stride,
                                                   uint64_t(range.count) * patch_stride));
            for (int k = 0; k < 3; ++k) {
                lo[k] = std::min(lo[k], range.lo[k]);
                hi[k] = std::max(hi[k], range.hi[k]);
            }
            changed = true;
        }
        HardwareBuffer scratch;
        auto fork = [&](Level &level) {
            if (!level.field) return;
            HardwareImage field(level.field.viewInfo());
            auto pages = HardwareBuffer::deviceLocal(cells * cells * cells / 64u, sizeof(uint32_t), storage);
            auto surfaces = HardwareBuffer::deviceLocal(level.capacity, page_stride, storage);
            commands.emplace_back(level.field.copyTo(field));
            commands.emplace_back(level.pages.copyTo(pages));
            commands.emplace_back(level.surfaces.copyTo(surfaces));
            level.field = std::move(field);
            level.pages = std::move(pages);
            level.surfaces = std::move(surfaces);
            if (!changed) return;
            std::vector<ClipSlab> slabs;
            const auto jobs = level.resident.refresh(cells, level.header.cell, lo, hi, slabs);
            const auto origin = level.resident.origin();
            if (!jobs.empty()) enqueue(level, jobs, slabs, scratch, commands, &origin, removed);
        };
        for (auto &window : windows)
            for (auto &level : window.levels) fork(level);
        fork(backdrop);
    }

    ClipUpdate move(float3 eye, uintptr_t view = 0) {
        ClipUpdate result;
        auto &commands = result.commands;
        HardwareBuffer scratch;
        const uint32_t n = cells / 4;
        const uint32_t volume = cells * cells * cells;
        // Beyond this range float32 cannot preserve a half-cell offset.
        // Retain the last valid window (or use the origin on first bind).
        // The scene-wide field still covers geometry outside that window.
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
        auto update = [&](Level &level, float cell, std::array<int32_t, 3> origin) {
            std::vector<ClipSlab> slabs;
            const bool initialized = bool(level.field);
            const auto previous = level.resident.origin();
            const auto jobs = level.resident.move(*grid, cells, cell, origin, &slabs);
            if (!jobs.empty()) {
                auto &header = level.header;
                header.cells = cells;
                header.cell = cell;
                for (int axis = 0; axis < 3; ++axis) {
                    header.lower[axis] = float(origin[axis] * 4) * cell;
                    header.ring[axis] = 4u * uint32_t((origin[axis] % int(n) + int(n)) % int(n));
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
                enqueue(level, jobs, slabs, scratch, commands, initialized ? &previous : nullptr);
            }
            result.field_bytes += volume;
            result.page_bytes += volume / 64 * sizeof(uint32_t);
            result.surface_bytes += level.capacity * page_stride;
            return checked_dimension(jobs.size());
        };
        for (uint32_t i = 0; i < level_count; ++i) {
            const float cell = float(16u << i) / float(cells);
            std::array<int32_t, 3> origin;
            for (int axis = 0; axis < 3; ++axis) {
                const float center = std::floor(eye[axis] / (4.f * cell) + .5f);
                origin[axis] = int32_t(center) - int32_t(n / 2);
            }
            result.bricks[i] = update(levels[i], cell, origin);
        }
        auto &outer = levels.back().header;
        outer.exterior = 0;
        const auto &bins = grid->grid();
        for (int k = 0; k < 3; ++k) {
            const auto lo = outer.lower[k] + 2.f * outer.cell;
            const auto hi = outer.lower[k] + float(cells - 2) * outer.cell;
            if (grid->minimum()[k] < lo || grid->maximum()[k] > hi)
                outer.exterior = backdrop_field;
        }
        if (outer.exterior) {
            const auto fit = grid->backdrop(cells);
            // Very sparse worlds can contain several surfaces inside one
            // texel. Preserve sub-voxel coverage with multiple implicit
            // distance records per occupied bin. A giant ground plane alone
            // need not send an otherwise compact room down this path.
            for (int k = 0; k < 3; ++k) {
                if (bins.hi[k] - bins.lo[k] > float(cells - 4) * outer.cell)
                    outer.exterior = sparse_field;
            }
            if (outer.exterior == sparse_field) {
                if (!patches) bake_patches(commands);
                result.surface_bytes += uint64_t(bins.triangles) * patch_stride;
            } else {
                update(backdrop, fit.cell, fit.origin);
            }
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
        if (state->windows.empty()) {
            auto initial = state->move(make_float3(0.f));
            HardwareExecutor gpu;
            for (auto &command : initial.commands) gpu << std::move(command);
            gpu.commit().wait();
        }
        constexpr uint32_t levels_size = level_count * sizeof(LevelHeader);
        const auto &levels = state->windows.front().levels;
        const auto mode = levels.back().header.exterior;
        const auto address = params.allocate(1, levels_size + (mode ? sizeof(LevelHeader) : 0));
        params.pointers.push_back({target, offset, address});
        if (mode == sparse_field) {
            const auto exterior = address + levels_size;
            params.bindings.push_back({state->world.storeReadDescriptor(), Target::Arguments, exterior});
            params.bindings.push_back({state->patches.storeReadDescriptor(), Target::Arguments, exterior + 8u});
        }
        for (uint32_t i = 0; i < level_count + uint32_t(mode == backdrop_field); ++i) {
            const auto &level = i == level_count ? state->backdrop : levels[i];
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

MemoryBlock detach_clip_instances(const MemoryBlock &block, std::span<const uint32_t> removed,
                                  std::vector<HardwareExecutor::Command> &commands) {
    const auto *binding = block.resource ? block.resource->bind.target<ClipBinding>() : nullptr;
    if (!binding || removed.empty()) return block;
    if (!std::is_sorted(removed.begin(), removed.end()))
        throw std::invalid_argument("Expected sorted clipmap instance indices");
    std::lock_guard lock(binding->state->mutex);
    auto next = std::make_shared<Clipmap>(*binding->state, removed, commands);
    return resource_block(uint64_t{}, ClipBinding{std::move(next)});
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
