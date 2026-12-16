#include "DrawStressOcarina.h"

#include "dsl/dsl.h"
#include "math/ktm_bridge.h"
#include "dsl/arguments/software_scene.h"

#include <ktm/ktm.h>
#include <array>
#include <cstdint>

DrawStressOcarina::DrawStressOcarina(void* native_window)
    : ExampleBase(native_window), display(native_window)
{
    const auto caps = ComputePipeline<>::capabilities();
    constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
    using ocarina::Float3, ocarina::make_float3;
    using ocarina::cast;

    const std::array<ocarina::Triangle, 12> triangles = {{
        {0, 1, 2}, {1, 3, 2},
        {4, 6, 5}, {5, 6, 7},
        {0, 2, 4}, {4, 2, 6},
        {1, 5, 3}, {5, 7, 3},
        {0, 4, 1}, {4, 5, 1},
        {2, 3, 6}, {6, 3, 7},
    }};
    std::array<ocarina::float3, 8> corners;
    for (uint32_t i = 0; i < corners.size(); ++i)
        corners[i] = make_float3((i & 1) ? 1.f : -1.f, (i & 2) ? -1.f : 1.f, (i & 4) ? -1.f : 1.f);
    HardwareBuffer vertex_buffer, index_buffer;
    gpu << vertex_buffer.createDeviceLocal(storage, corners.data(), corners.size(), sizeof(ocarina::float3))
        << index_buffer.createDeviceLocal(storage, triangles.data(), triangles.size(), sizeof(ocarina::Triangle));
    const ocarina::Buffer<ocarina::float3> vertices{vertex_buffer};
    const ocarina::Buffer<ocarina::Triangle> indices{index_buffer};
    if (ocarina::trace_capabilities(caps).software) {
        software_mesh[0] = ocarina::build_software_mesh(corners, triangles);
        const auto &bytes = software_mesh[0].bytes;
        gpu << mesh_buffer[0].createDeviceLocal(storage, bytes.data(), bytes.size(), 1);
        software_instances.resize(dim * dim * dim);
    } else {
        using Trace = RayTracePipeline<>;
        Trace::AccelerationStructure mesh;
        const Trace::AccelerationStructure::TriangleRange range{0, 0, sizeof(ocarina::float3),
            uint32_t(corners.size()), uint32_t(triangles.size() * 3)};
        gpu << mesh.build(vertex_buffer, index_buffer, range);
        instances.resize(dim * dim * dim);
        for (uint32_t i = 0; i < instances.size(); ++i) {
            instances[i].geometry = mesh;
            instances[i].id = i;
        }
    }

    ocarina::Kernel trace = [&](ocarina::Var<ocarina::Accel> grid, ocarina::BufferVar<uint32_t> output) {
        ocarina::Uint2 xy = ocarina::dispatch_idx().xy();
        ocarina::Uint2 extent = ocarina::dispatch_dim().xy();
        auto pixel = xy.y * extent.x + xy.x;
        ocarina::Float screen_x = (cast<float>(xy.x) + .5f) / ocarina::cast<float>(extent.x) * 2.f - 1.f;
        ocarina::Float screen_y = 1.f - (cast<float>(xy.y) + .5f) / ocarina::cast<float>(extent.y) * 2.f;
        ocarina::Float aspect = ocarina::cast<float>(extent.x) / ocarina::cast<float>(extent.y);
        constexpr float half_fov = .57735027f; // tan(60 degrees / 2)
        auto ray = ocarina::make_ray(eye_uniform, ocarina::normalize(
            make_float3(half_fov * (screen_x * aspect), half_fov * screen_y, 1.f)));
        auto hit = grid.trace_closest(ray);
        Float3 color = make_float3(.19f);
        $if (hit->is_hit()) {
            auto tri = indices.read(hit->prim_id);
            Float3 local = hit->triangle_lerp(vertices.read(tri.i), vertices.read(tri.j), vertices.read(tri.k));
            color = local * make_float3(.5f, -.5f, -.5f) + .5f;
        };
        Float3 bytes = ocarina::clamp(color, 0.f, 1.f) * 255.f + .5f;
        output.write(pixel, cast<uint32_t>(bytes.x) | (cast<uint32_t>(bytes.y) << 8u) |
                            (cast<uint32_t>(bytes.z) << 16u) | 0xff000000u);
    };
    shader = ocarina::compile_kernel(trace, caps, "drawstress_ocarina");
    const auto &variant = shader.variant();
    if (shader.execution_mode() == ocarina::ShaderExecutionMode::RayTracingPipeline)
        pipeline.emplace<RayTracePipeline<>>(variant.rays);
    else
        pipeline.emplace<ComputePipeline<>>(variant.compute);
    gpu.commit();
}

void DrawStressOcarina::run(float seconds)
{
    const auto scale = ktm::scale3d(ktm::fvec3(0.25f));
    for (int z = 0; z < dim; ++z) {
        const auto rotate_z = ktm::rotate3d_z(seconds + z * .13f);
        for (int y = 0; y < dim; ++y) {
            const auto rotate_y = ktm::rotate3d_y(seconds + y * .37f);
            for (int x = 0; x < dim; ++x) {
                const uint32_t instance = (z * dim + y) * dim + x;
                const ktm::fvec3 centre{.6f * (x - .5f * dim), .6f * (y - .5f * dim), -15.f + .6f * z};
                const auto transform = ktm::translate3d(centre) * rotate_z * rotate_y
                                     * ktm::rotate3d_x(seconds + x * .21f) * scale;
                if (instances.empty()) software_instances[instance].transform = ocarina::bridge::from_ktm(transform);
                else instances[instance].transform = transform;
            }
        }
    }
    ocarina::Accel grid;
    if (instances.empty()) {
        const auto data = ocarina::build_software_scene(software_mesh, software_instances);
        HardwareBuffer scene_buffer;
        gpu << scene_buffer.createDeviceLocal(HardwareBuffer::Usage::StorageBuffer, data.bytes.data(), data.bytes.size(), 1);
        grid = ocarina::Accel{data, scene_buffer, mesh_buffer};
    } else {
        if (built) gpu << tlas.update(instances, tlas);
        else gpu << tlas.build(instances, true);
        built = true;
        grid = ocarina::Accel{tlas};
    }
    const auto eye = ocarina::make_float3(0.f, 0.f, -35.f);
    shader.set(eye_uniform, eye);
    const auto args = shader.encode(ocarina::make_uint2(width, height), grid, output_buffer);
    std::visit([&](const auto &active) {
        for (const auto &part : args.parts)
            gpu << active.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                   args.arguments, args.address_offset, args.pointers);
    }, pipeline);
    gpu << output_buffer.copyTo(frame) << display(frame);
    gpu.commit();
}
