#include "software_dynamic.h"
#include "software_clipmap.h"
#include "dsl/compiler/shader_files.h"
#include "generator/slang/clip_update.h"
#include "generator/slang/software_trace_config.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <mutex>

namespace ocarina::detail {
namespace {

// The private argument layout is shared with slang_dynamic_grid.slang.
struct SceneTable {
    uint64_t background, coarse;
    uint32_t count, slot_offset, slot_count, pad;
};
struct Instance {
    uint64_t grid;
    uint32_t instance, byte_offset;
    float rows[12];
};
static_assert(sizeof(SceneTable) == 32 && sizeof(Instance) == 64);

struct GridPush {
    uint64_t vertices, indices, grid;
    uint32_t vertex_count, triangle_count, vertex_stride, index_stride;
    uint32_t side, triangles, pass, first;
    uint64_t previous;
    uint32_t total, changed;
    std::array<float, 3> lower, upper;
};
static_assert(sizeof(GridPush) == 96);

std::shared_ptr<Compute> grid_builder() {
    // Cache the code across devices, but release Vulkan objects with the last
    // live grid instead of keeping a pipeline alive past device shutdown.
    static const auto code = compile_grid_kernel(ShaderFiles::instance().runtime_directory() / "slang",
                                                "slang_build_grid.slang", ShaderFiles::instance().cache_directory());
    static std::mutex mutex;
    static std::weak_ptr<Compute> cached;
    std::lock_guard lock(mutex);
    auto result = cached.lock();
    if (!result) {
        result = std::make_shared<Compute>(Compute::RuntimeShader{code, "main", sizeof(GridPush)});
        cached = result;
    }
    return result;
}

}// namespace

DynamicGrid build_dynamic_grid(std::vector<HardwareExecutor::Command> &commands,
    const HardwareBuffer &vertices, const HardwareBuffer &indices, uint32_t vertex_count,
    uint32_t triangle_count, uint32_t vertex_stride, uint32_t position_offset, uint32_t triangle_stride) {
    const DynamicGridSource source{vertices, indices, vertex_count, triangle_count, vertex_stride,
                                   position_offset, triangle_stride};
    return build_dynamic_grids(commands, std::span{&source, 1}).front();
}

std::vector<DynamicGrid> build_dynamic_grids(std::vector<HardwareExecutor::Command> &commands,
                                             std::span<const DynamicGridSource> sources) {
    return update_pose_grids(commands, sources, {});
}

std::vector<DynamicGrid> update_pose_grids(std::vector<HardwareExecutor::Command> &commands,
                                            std::span<const DynamicGridSource> sources,
                                            std::span<const PoseGridUpdate> updates) {
    if (!updates.empty() && updates.size() != sources.size())
        throw std::invalid_argument("Missing local SDF update records");
    const PoseGridUpdate unknown{};
    auto hint = [&](size_t i) -> const PoseGridUpdate & { return updates.empty() ? unknown : updates[i]; };
    std::vector<DynamicGrid> results(sources.size());
    if (sources.empty()) return results;
    auto validate = [](const HardwareBuffer &buffer, uint32_t count, uint32_t stride, uint32_t start) {
        if (!buffer || !count || stride < 12 || start > stride - 12 || (stride | start) % 4 ||
            uint64_t(stride) * (count - 1) + start + 12 >
                uint64_t(buffer.getElementCount()) * buffer.getElementSize())
            throw std::invalid_argument("Invalid dynamic triangle buffer layout");
        checked_dimension(size_t(stride) * count);
    };
    // Each dispatch row builds one immutable, object-space field. Bucket by
    // face count so an accessory does not dispatch the same work as a body.
    struct Allocation {
        uint32_t bytes{};
        HardwareBuffer storage;
    };
    struct Layout {
        uint32_t side, sample_base, triangles, bytes, faces;
        Allocation *allocation{};
    };
    std::map<const void *, Allocation> owners;
    std::vector<Layout> layouts(sources.size());
    // 0 reads arbitrary GPU vertices, 1 uses completed pose bounds, 2
    // also reuses unchanged pages of the last immutable pose.
    std::map<std::pair<unsigned, unsigned>, std::vector<size_t>> buckets;
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto &src = sources[i];
        if (!src.triangle_count) continue;
        uint32_t n = 0;
        const auto include = [&](const DynamicGridSource &part) {
            validate(part.vertices, part.vertex_count, part.vertex_stride, part.position_offset);
            validate(part.indices, part.triangle_count, part.triangle_stride, 0);
            if (part.triangle_count > 0x1000000u - n)
                throw std::length_error("Local SDF exceeds the surface index range");
            n += part.triangle_count;
        };
        include(src);
        for (const auto &part : src.parts) include(part);
        // The GPU fits an isotropic cuboid to the current pose. Reserve
        // less than the bounding cube, adjusting the voxel size on the GPU
        // for box-shaped poses without a readback or a second allocation.
        const uint32_t side = n <= 128 ? 24 : n <= 1024 ? 32 : n <= 4096 ? 48 : 80;
        const uint32_t volume = side * side * side;
        const uint32_t capacity = volume / (side >= 64 ? 4u : 2u);
        const auto &pose = hint(i);
        if (pose.bounded) {
            for (unsigned axis = 0; axis < 3; ++axis)
                if (!(pose.lower[axis] <= pose.upper[axis]) || !std::isfinite(pose.upper[axis] - pose.lower[axis]))
                    throw std::invalid_argument("Invalid local SDF pose bounds");
        }
        if (pose.previous && (!pose.bounded || !pose.previous->data || pose.previous->face_count != n ||
                              pose.changed.size() != (n + 31u) / 32u))
            throw std::invalid_argument("Incompatible local SDF pose snapshot");
        const unsigned mode = pose.previous ? 2u : unsigned(pose.bounded);
        // At most a kilobyte of page flags in a posed grid. Generic
        // vertex writers retain the old layout and need no metadata.
        const uint32_t flags = pose.bounded ? ((volume / 64 + 127u) / 128u) * 4u : 0u;
        // Every 4^3 page has 64 primary samples and a 16-word sparse
        // second layer. Keep the primary volume budget and lattice intact.
        const uint32_t sample_base = 16 + volume / 64 + flags;
        const uint32_t triangles = (sample_base + capacity + capacity / 4u + 3) & ~3u;
        // Surface gradients (12 words) double as the build snapshot. An
        // extra word per face bounds the queue for parallel wide splats.
        // A posed grid also retains the narrow-band page range per face.
        const auto stride = pose.bounded ? 14u : 13u;
        const auto bytes = checked_dimension(((size_t(triangles) + size_t(n) * stride + 3) & ~size_t(3)) * 4);
        auto &layout = layouts[i];
        layout = {side, sample_base, triangles, bytes, n};
        if (src.owner) {
            // Every range is 16-byte aligned. Keep exceptional large parts
            // independent to bound storage retained by a paused accessory.
            auto &pack = owners[src.owner];
            if (uint64_t(pack.bytes) + bytes <= 16u * 1024u * 1024u) {
                layout.allocation = &pack;
                results[i].byte_offset = pack.bytes;
                pack.bytes += bytes;
            }
        }
        buckets[{mode, std::bit_width((n - 1u) / 128u)}].push_back(i);
    }
    if (buckets.empty()) return results;
    const auto builder = grid_builder();
    constexpr size_t batch_size = 256;
    for (const auto &[bucket, indices] : buckets) {
        const auto mode = bucket.first;
        for (size_t first = 0; first < indices.size(); first += batch_size) {
            const auto count = std::min(batch_size, indices.size() - first);
            std::vector<GridPush> jobs, snapshots;
            std::vector<Compute::Binding> bindings, inputs;
            std::vector<uint32_t> masks;
            jobs.reserve(count);
            snapshots.reserve(count);
            bindings.reserve(count);
            inputs.reserve(3 * count);
            const bool batch_clear = mode != 0u || count >= 4;
            uint32_t width = 0, source_width = 0, splats = 0, clear_width = 0, transfer_width = 0;
            for (size_t j = first; j < first + count; ++j) {
                const auto i = indices[j];
                const auto &src = sources[i];
                const auto [side, sample_base, triangles, bytes, n, pack] = layouts[i];
                auto &grid = results[i];
                grid.face_count = n;
                auto &storage = pack ? pack->storage : grid.data;
                if (!storage) storage = HardwareBuffer::deviceLocal(pack ? pack->bytes : bytes, 1,
                                                                     HardwareBuffer::Usage::StorageBuffer);
                if (pack) grid.data = storage;
                grid.builder = builder;
                // Incremental builds only clear the directory and dirty mask.
                // transferPose initializes every fitted sample, even if a
                // lattice change or too many dirty pages force a full reseed.
                const auto clear_words = mode == 2u ? sample_base : triangles;
                if (mode == 2u) {
                    // One lane copies four primary samples plus the matching
                    // folded layer, and one uint4 of chart/range data.
                    const auto samples = (triangles - sample_base) / 5u;
                    const auto rows = (13u * n + 3u) / 4u;
                    transfer_width = std::max(transfer_width, std::max(samples, rows));
                }
                if (!batch_clear) commands.emplace_back(grid.data.fill(0, grid.byte_offset, clear_words * 4u));
                const auto record = uint32_t(jobs.size() * sizeof(GridPush));
                bindings.push_back({grid.data.storeReadWriteDescriptor(), Target::Arguments,
                                    record + uint32_t(offsetof(GridPush, grid)), grid.byte_offset});
                jobs.push_back({0, 0, 0, src.vertex_count, n, src.vertex_stride / 4,
                                src.triangle_stride / 4, side, triangles});
                const auto &pose = hint(i);
                auto &job = jobs.back();
                job.pass = mode;
                job.total = n;
                job.lower = pose.lower;
                job.upper = pose.upper;
                if (pose.previous) {
                    job.changed = checked_dimension(masks.size());
                    masks.insert(masks.end(), pose.changed.begin(), pose.changed.end());
                    bindings.push_back({pose.previous->data.storeReadDescriptor(), Target::Arguments,
                                        record + uint32_t(offsetof(GridPush, previous)), pose.previous->byte_offset});
                }
                // Each part snapshots its own buffers to a disjoint range
                // and reduces into a single set of pose bounds.
                uint32_t start = 0;
                const auto snapshot = [&](const DynamicGridSource &part) {
                    const auto at = checked_dimension(snapshots.size() * sizeof(GridPush));
                    inputs.push_back({storage.storeReadWriteDescriptor(), Target::Arguments,
                                      at + uint32_t(offsetof(GridPush, grid)), grid.byte_offset});
                    inputs.push_back({part.vertices.storeReadDescriptor(), Target::Arguments,
                                      at + uint32_t(offsetof(GridPush, vertices)), part.position_offset});
                    inputs.push_back({part.indices.storeReadDescriptor(), Target::Arguments,
                                      at + uint32_t(offsetof(GridPush, indices))});
                    if (pose.previous)
                        inputs.push_back({pose.previous->data.storeReadDescriptor(), Target::Arguments,
                                          at + uint32_t(offsetof(GridPush, previous)), pose.previous->byte_offset});
                    auto part_job = job;
                    part_job.vertex_count = part.vertex_count;
                    part_job.triangle_count = part.triangle_count;
                    part_job.vertex_stride = part.vertex_stride / 4;
                    part_job.index_stride = part.triangle_stride / 4;
                    part_job.first = start;
                    snapshots.push_back(part_job);
                    start += part.triangle_count;
                    source_width = std::max(source_width, (part.triangle_count + 127u) / 128u);
                };
                snapshot(src);
                for (const auto &part : src.parts) snapshot(part);
                width = std::max(width, (n + 127u) / 128u);
                splats = std::max(splats, std::min(n, 128u));
                clear_width = std::max(clear_width, clear_words);
            }
            if (snapshots.size() > 65535u) throw std::length_error("Too many parts in local field batch");
            auto source_rows = std::as_bytes(std::span{snapshots});
            std::vector<std::byte> partial;
            if (!masks.empty()) {
                for (auto &row : snapshots) row.changed += checked_dimension(source_rows.size_bytes() / 4u);
                const auto bits = std::as_bytes(std::span{masks});
                partial.reserve(source_rows.size_bytes() + bits.size_bytes());
                partial.insert(partial.end(), source_rows.begin(), source_rows.end());
                partial.insert(partial.end(), bits.begin(), bits.end());
                source_rows = std::span<const std::byte>{partial};
            }
            GridPush push{};
            if (batch_clear) {
                // Clear fixed page slots by bucket. This replaces per-page
                // allocation and the separate reservation dispatch.
                push.pass = 6;
                const auto groups = std::min(128u, (clear_width + 511u) / 512u);
                commands.emplace_back(builder->dispatch(ktm::uvec3(groups, uint32_t(count), 1u),
                    std::as_bytes(std::span{&push, 1}), bindings, {},
                    std::as_bytes(std::span{jobs}), offsetof(GridPush, vertices)));
            }
            auto dispatch = [&](unsigned pass, uint32_t groups, bool parts) {
                push.pass = pass;
                const auto &resources = parts ? inputs : bindings;
                const auto rows = parts ? source_rows : std::as_bytes(std::span{jobs});
                const auto height = uint32_t(parts ? snapshots.size() : jobs.size());
                for (uint32_t base = 0; base < groups; base += 65535u) {
                    push.first = base * 128u;
                    const ktm::uvec3 size(std::min(65535u, groups - base), height, 1u);
                    commands.emplace_back(builder->dispatch(size, std::as_bytes(std::span{&push, 1}),
                        resources, {}, rows, offsetof(GridPush, vertices)));
                }
            };
            if (mode == 0u) {
                dispatch(0u, source_width, true);
            } else if (mode == 2u) {
                // Mark both old and new coverage, then copy untouched
                // sparse pages. No readback or in-place mutation.
                dispatch(4u, source_width, true);
                // The shader loops at 128 groups x 128 lanes only when a
                // single dispatch cannot cover the complete allocation.
                dispatch(7u, std::min(128u, (transfer_width + 127u) / 128u), false);
            }
            dispatch(1u, mode ? source_width : width, mode != 0u);
            dispatch(2u, splats, false);
        }
    }
    return results;
}

struct GridBinding {
    MemoryBlock background;
    std::vector<Instance> records;
    std::vector<HardwareExecutor::Descriptor> buffers;
    HardwareBuffer coarse;
    std::vector<uint32_t> slots;
    std::shared_ptr<Compute> builder;
    std::vector<FieldRange> ranges;
    std::vector<uint32_t> range_offsets;

    void operator()(Parameters &params, Target target, uint32_t offset, Usage usage) const {
        if (!params.software_trace) throw std::invalid_argument("Hardware tracing requires a native TLAS");
        const auto bytes = checked_dimension(sizeof(SceneTable) + sizeof(Instance) * records.size());
        const auto parts = checked_dimension(bytes + sizeof(uint32_t) * slots.size());
        const auto table = params.allocate(1, checked_dimension(parts + sizeof(FieldRange) * ranges.size()));
        const SceneTable header{0, 0, checked_dimension(records.size()), bytes, checked_dimension(slots.size())};
        std::memcpy(params.arguments.data() + table, &header, sizeof(header));
        if (!slots.empty())
            std::memcpy(params.arguments.data() + table + bytes, slots.data(), sizeof(uint32_t) * slots.size());
        if (!ranges.empty())
            std::memcpy(params.arguments.data() + table + parts, ranges.data(), sizeof(FieldRange) * ranges.size());
        params.pointers.push_back({target, offset, table});
        if (coarse)
            params.bindings.push_back({coarse.storeReadDescriptor(), Target::Arguments,
                                       table + uint32_t(offsetof(SceneTable, coarse))});
        if (!records.empty()) {
            const uint32_t first = table + sizeof(SceneTable);
            std::memcpy(params.arguments.data() + first, records.data(), records.size() * sizeof(Instance));
            for (uint32_t i = 0; i < records.size(); ++i) {
                const auto at = first + i * uint32_t(sizeof(Instance));
                params.bindings.push_back({buffers[i], Target::Arguments, at, records[i].byte_offset});
                // Traversal sees the relative range-table offset in place
                // of the host's storage-buffer binding offset.
                const uint32_t ranges_at = range_offsets[i] == UINT32_MAX ? 0u :
                    parts + range_offsets[i] * uint32_t(sizeof(FieldRange));
                std::memcpy(params.arguments.data() + at + offsetof(Instance, byte_offset), &ranges_at, sizeof(uint32_t));
            }
        }
        if (background.resource)
            background.resource->bind(params, Target::Arguments, table, usage);
    }

    Accel publish() && {
        Accel result;
        result.block_ = resource_block(uint64_t{}, std::move(*this));
        return result;
    }
};

MemoryBlock grid_scene_block(MemoryBlock background) {
    // Load the overlay kernel with the static scene. Otherwise moving the
    // first rigid object can incur a full Slang compile on the render thread.
    // The weak pipeline cache must still expire when this scene is retired.
    GridBinding table{std::move(background)};
    table.builder = grid_builder();
    table.builder->prepare();
    return resource_block(uint64_t{}, std::move(table));
}

const MemoryBlock &grid_background(const Accel &scene) {
    const auto &block = scene.memory_block();
    const auto *grid = block.resource ? block.resource->bind.target<GridBinding>() : nullptr;
    return grid ? grid->background : block;
}

Accel detach_static_instances(const Accel &background, std::span<const uint32_t> removed,
                              std::vector<HardwareExecutor::Command> &commands) {
    if (removed.empty()) return background;
    return GridBinding{detach_clip_instances(grid_background(background), removed, commands)}.publish();
}

Accel combine_dynamic(const Accel &background, std::span<const DynamicInstance> instances,
                      std::vector<HardwareExecutor::Command> &commands) {
    return combine_dynamic(background, instances, commands, {});
}

Accel combine_dynamic(const Accel &background, std::span<const DynamicInstance> instances,
                      std::vector<HardwareExecutor::Command> &commands, std::span<const uint32_t> background_slots) {
    if (instances.empty() && background_slots.empty()) return background;
    if (!software_clipmap_enabled()) throw std::invalid_argument("Dynamic grids require the clipmap backend");
    GridBinding table{grid_background(background)};
    table.slots.assign(background_slots.begin(), background_slots.end());
    table.records.reserve(instances.size());
    table.buffers.reserve(instances.size());
    std::vector<Instance> forward;
    if (instances.size() > 2) forward.reserve(instances.size());
    for (const auto &item : instances) {
        if (!item.grid.data || item.instance == UINT32_MAX)
            throw std::invalid_argument("Invalid dynamic grid instance");
        const auto inv = inverse(item.transform);
        Instance record{0, item.instance, item.grid.byte_offset};
        bool valid = true;
        for (unsigned r = 0; r < 3; ++r)
            for (unsigned c = 0; c < 4; ++c) {
                record.rows[4*r + c] = inv[c][r];
                valid &= std::isfinite(record.rows[4*r + c]);
            }
        if (!valid) continue;
        if (!item.ranges.empty()) {
            uint32_t end = 0;
            for (const auto &part : item.ranges) {
                if (part.instance == UINT32_MAX || part.end <= end)
                    throw std::invalid_argument("Invalid local SDF submesh range");
                end = part.end;
            }
            if (end != item.grid.face_count)
                throw std::invalid_argument("Incomplete local SDF submesh table");
        }
        table.range_offsets.push_back(item.ranges.empty() ? UINT32_MAX : checked_dimension(table.ranges.size()));
        table.ranges.insert(table.ranges.end(), item.ranges.begin(), item.ranges.end());
        table.records.emplace_back(record);
        table.buffers.emplace_back(item.grid.data.storeReadDescriptor());
        if (instances.size() > 2) {
            for (unsigned r = 0; r < 3; ++r)
                for (unsigned c = 0; c < 4; ++c) record.rows[4*r + c] = item.transform[c][r];
            forward.push_back(record);
        }
    }
    if (forward.size() > 2) {
        // One 32-bit instance mask per slab endpoint. Only the dynamic
        // instances participate, independently of the static world size.
        GridPush push{};
        push.pass = 5;
        push.triangle_count = checked_dimension(forward.size());
        const uint32_t groups = (push.triangle_count + 31u) / 32u;
        table.coarse = HardwareBuffer::deviceLocal(groups, 208u * 4u, HardwareBuffer::Usage::StorageBuffer);
        std::vector<Compute::Binding> bindings{{table.coarse.storeWriteDescriptor(), Target::Push,
                                               offsetof(GridPush, grid)}};
        for (uint32_t i = 0; i < forward.size(); ++i)
            bindings.push_back({table.buffers[i], Target::Arguments, checked_dimension(i * sizeof(Instance)),
                                forward[i].byte_offset});
        const auto builder = grid_builder();
        for (uint32_t base = 0; base < groups; base += 65535u) {
            push.first = base * 32u;
            commands.emplace_back(builder->dispatch(ktm::uvec3(std::min(groups - base, 65535u), 1u, 1u),
                std::as_bytes(std::span{&push, 1}), bindings, {}, std::as_bytes(std::span{forward}),
                offsetof(GridPush, vertices)));
        }
    }
    return std::move(table).publish();
}

}// namespace ocarina::detail
