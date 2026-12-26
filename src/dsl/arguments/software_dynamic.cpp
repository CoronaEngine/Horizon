#include "software_dynamic.h"
#include "dsl/compiler/shader_files.h"
#include "generator/slang/clip_update.h"
#include "generator/slang/software_trace_config.h"
#include <algorithm>
#include <cmath>
#include <mutex>

namespace ocarina::detail {
namespace {

// The private argument layout is shared with slang_dynamic_grid.slang.
struct SceneTable {
    uint64_t background, coarse;
    uint32_t count, pad[3];
};
struct Instance {
    uint64_t grid;
    uint32_t instance, pad;
    float rows[12];
};
static_assert(sizeof(SceneTable) == 32 && sizeof(Instance) == 64);

struct GridPush {
    uint64_t vertices, indices, grid;
    uint32_t vertex_count, triangle_count, vertex_stride, index_stride;
    uint32_t side, triangles, pass, first;
};
static_assert(sizeof(GridPush) == 56);

std::shared_ptr<Compute> grid_builder() {
    // Cache the code across devices, but release Vulkan objects with the last
    // live grid instead of keeping a pipeline alive past device shutdown.
    static const auto code = compile_grid_kernel(ShaderFiles::instance().runtime_directory() / "slang",
                                                "slang_build_grid.slang");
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
    if (!triangle_count) return {};
    auto validate = [](const HardwareBuffer &buffer, uint32_t count, uint32_t stride, uint32_t start) {
        if (!buffer || !count || stride < 12 || start > stride - 12 || (stride | start) % 4 ||
            uint64_t(stride) * (count - 1) + start + 12 >
                uint64_t(buffer.getElementCount()) * buffer.getElementSize())
            throw std::invalid_argument("Invalid dynamic triangle buffer layout");
        checked_dimension(size_t(stride) * count);
    };
    validate(vertices, vertex_count, vertex_stride, position_offset);
    validate(indices, triangle_count, triangle_stride, 0);
    const uint32_t side = triangle_count < 128 ? 8 : triangle_count < 2048 ? 16 : 32;
    // 16 header words, one end offset per cell, overflow bin and sentinel.
    // The grid stores 12 words per triangle plus a bounded pool of 8 indices
    // per triangle on average. Oversize faces never consume more than one.
    const uint32_t triangles = (16 + side * side * side + 2 + 3) & ~3u;
    const auto bytes = checked_dimension((size_t(triangles) + size_t(triangle_count) * 20) * 4);
    DynamicGrid result{HardwareBuffer::deviceLocal(bytes, 1, HardwareBuffer::Usage::StorageBuffer), grid_builder()};
    commands.emplace_back(result.data.fill(0, 0, triangles * 4u));
    const Compute::Binding bindings[] = {
        {vertices.storeReadDescriptor(), Target::Push, offsetof(GridPush, vertices), position_offset},
        {indices.storeReadDescriptor(), Target::Push, offsetof(GridPush, indices)},
        {result.data.storeReadWriteDescriptor(), Target::Push, offsetof(GridPush, grid)}};
    GridPush push{0, 0, 0, vertex_count, triangle_count, vertex_stride / 4, triangle_stride / 4, side, triangles};
    // Snapshot and bounds, count, inclusive scan, decrementing scatter.
    // Separate dispatches use the runtime's storage read/write dependencies.
    for (push.pass = 0; push.pass < 4; ++push.pass) {
        const auto groups = push.pass == 2 ? 1u : (triangle_count + 127u) / 128u;
        for (uint32_t base = 0; base < groups; base += 65535u) {
            push.first = base * 128u;
            commands.emplace_back(result.builder->dispatch(ktm::uvec3(std::min(65535u, groups - base), 1u, 1u),
                std::as_bytes(std::span{&push, 1}), bindings));
        }
    }
    return result;
}

struct GridBinding {
    MemoryBlock background;
    std::vector<Instance> records;
    std::vector<HardwareExecutor::Descriptor> buffers;
    HardwareBuffer coarse;

    void operator()(Parameters &params, Target target, uint32_t offset, Usage usage) const {
        if (!params.software_trace) throw std::invalid_argument("Hardware tracing requires a native TLAS");
        const auto table = params.allocate(1, sizeof(SceneTable) + sizeof(Instance) * records.size());
        const SceneTable header{0, 0, checked_dimension(records.size())};
        std::memcpy(params.arguments.data() + table, &header, sizeof(header));
        params.pointers.push_back({target, offset, table});
        if (coarse)
            params.bindings.push_back({coarse.storeReadDescriptor(), Target::Arguments,
                                       table + uint32_t(offsetof(SceneTable, coarse))});
        if (!records.empty()) {
            const uint32_t first = table + sizeof(SceneTable);
            std::memcpy(params.arguments.data() + first, records.data(), records.size() * sizeof(Instance));
            for (uint32_t i = 0; i < records.size(); ++i)
                params.bindings.push_back({buffers[i], Target::Arguments, first + i * uint32_t(sizeof(Instance))});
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
    return resource_block(uint64_t{}, GridBinding{std::move(background)});
}

const MemoryBlock &grid_background(const Accel &scene) {
    const auto &block = scene.memory_block();
    const auto *grid = block.resource ? block.resource->bind.target<GridBinding>() : nullptr;
    return grid ? grid->background : block;
}

Accel combine_dynamic(const Accel &background, std::span<const DynamicInstance> instances,
                      std::vector<HardwareExecutor::Command> &commands) {
    if (instances.empty()) return background;
    if (!software_clipmap_enabled()) throw std::invalid_argument("Dynamic grids require the clipmap backend");
    GridBinding table{grid_background(background)};
    table.records.reserve(instances.size());
    table.buffers.reserve(instances.size());
    std::vector<Instance> forward;
    if (instances.size() > 8) forward.reserve(instances.size());
    for (const auto &item : instances) {
        if (!item.grid.data || item.instance == UINT32_MAX)
            throw std::invalid_argument("Invalid dynamic grid instance");
        const auto inv = inverse(item.transform);
        Instance record{0, item.instance};
        bool valid = true;
        for (unsigned r = 0; r < 3; ++r)
            for (unsigned c = 0; c < 4; ++c) {
                record.rows[4*r + c] = inv[c][r];
                valid &= std::isfinite(record.rows[4*r + c]);
            }
        if (!valid) continue;
        table.records.emplace_back(record);
        table.buffers.emplace_back(item.grid.data.storeReadDescriptor());
        if (instances.size() > 8) {
            for (unsigned r = 0; r < 3; ++r)
                for (unsigned c = 0; c < 4; ++c) record.rows[4*r + c] = item.transform[c][r];
            forward.push_back(record);
        }
    }
    if (forward.size() > 8) {
        // One 32-bit instance mask per slab endpoint. Only the dynamic
        // instances participate, independently of the static world size.
        GridPush push{};
        push.pass = 4;
        push.triangle_count = checked_dimension(forward.size());
        const uint32_t groups = (push.triangle_count + 31u) / 32u;
        table.coarse = HardwareBuffer::deviceLocal(groups, 208u * 4u, HardwareBuffer::Usage::StorageBuffer);
        std::vector<Compute::Binding> bindings{{table.coarse.storeWriteDescriptor(), Target::Push,
                                               offsetof(GridPush, grid)}};
        for (uint32_t i = 0; i < forward.size(); ++i)
            bindings.push_back({table.buffers[i], Target::Arguments, checked_dimension(i * sizeof(Instance))});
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
