#pragma once

#include "tests/runtime/trace_scene_oracle.h"
#include <algorithm>
#include <chrono>
#include <numeric>
#include <random>

namespace ocarina::test {

// A layered grid gives an analytic oracle independent of the traversal.
// Exercise padded source records, nonzero buffer offsets and four instances.
inline int large_trace_scene(bool shuffled) {
    constexpr uint side = 64, cells = side * side, layers = 3, variants = 8;
    constexpr uint vertex_prefix = 5, index_prefix = 7;
    using Clock = std::chrono::steady_clock;
    auto elapsed = [](Clock::time_point start) {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };
    vector<float4> positions(vertex_prefix + cells * layers * 3);
    vector<uint4> indices(index_prefix + cells * layers);
    for (uint layer = 0; layer < layers; ++layer) for (uint cell = 0; cell < cells; ++cell) {
        const uint triangle = layer * cells + cell, v = triangle * 3;
        const float x = float(cell % side), y = float(cell / side), z = float(layer * 2);
        positions[vertex_prefix + v] = make_float4(x, y, z, 99.f);
        positions[vertex_prefix + v + 1] = make_float4(x + .8f, y, z, 99.f);
        positions[vertex_prefix + v + 2] = make_float4(x, y + .8f, z, 99.f);
        indices[index_prefix + triangle] = make_uint4(v, v + 1, v + 2, ~0u);
    }
    array<float4x4, 4> transforms{
        float4x4(make_float4(1, 0, 0, 0), make_float4(0, 1, 0, 0), make_float4(0, 0, 1, 0), make_float4(0, 0, 0, 1)),
        float4x4(make_float4(.75f, 0, 0, 0), make_float4(0, 1.5f, 0, 0), make_float4(0, 0, 2, 0), make_float4(200, 0, 1, 1)),
        float4x4(make_float4(-1, 0, 0, 0), make_float4(0, 1, 0, 0), make_float4(0, 0, .5f, 0), make_float4(400, 0, -1, 1)),
        float4x4(make_float4(1, .25f, 0, 0), make_float4(.5f, 1, 0, 0), make_float4(.125f, 0, 1, 0), make_float4(600, 0, 0, 1))};
    const auto caps = trace_capabilities(::ComputePipeline<>::capabilities());
    if (!has_tracing(caps)) return 77;
    if (caps.software) {
        // This 600-unit scene exercises exact exterior tracing, including
        // edge hits and narrow t intervals. Keep all layers outside the
        // default clipmap and apply the same translation to the ray origins.
        for (auto &transform : transforms) transform[3].z += 64.f;
        std::cout << "large scene oracle=clipmap-exterior" << std::endl;
    }
    vector<Ray> rays(cells * variants * transforms.size());
    for (uint instance = 0; instance < transforms.size(); ++instance)
        for (uint variant = 0; variant < variants; ++variant) for (uint cell = 0; cell < cells; ++cell) {
            const bool reverse = variant == 7;
            const bool edge = variant == 6 && instance == 0;
            const float x = float(cell % side) + (variant == 4 ? .9f : edge ? 0.f : .2f);
            const float y = float(cell / side) + (variant == 4 ? .9f : .3f);
            const auto origin = (transforms[instance] * make_float4(x, y, reverse ? 7.f : -3.f, 1.f)).xyz();
            const auto direction = (transforms[instance] * make_float4(0, 0, reverse ? -2.f : 2.f, 0)).xyz();
            auto ray = make_ray(origin, direction, variant == 5 ? 1.25f : variant == 6 ? 1.6f : 10.f);
            ray.org_min.w = variant >= 1 && variant <= 3 ? float(variant) + .75f : .001f;
            if (variant == 0 && instance == 0 && cell % 8 == 0) {
                // Intersection rounding is implementation-dependent at an exact endpoint.
                ray.org_min.w = 1.499f;
                ray.dir_max.w = 1.501f;
            }
            rays[(instance * variants + variant) * cells + cell] = ray;
        }
    vector<uint> order(rays.size());
    std::iota(order.begin(), order.end(), 0u);
    if (shuffled) {
        std::mt19937 generator(42u);
        std::shuffle(order.begin(), order.end(), generator);
        const auto coherent = rays;
        for (uint i = 0; i < rays.size(); ++i) rays[i] = coherent[order[i]];
    }
    // Horizon's triangle range consumes tightly packed scalar indices.
    vector<Triangle> packed;
    for (auto t : indices) packed.emplace_back(t.x, t.y, t.z);
    HardwareBuffer vertices(positions, storage), triangles(packed, storage), input(rays, storage);
    HardwareBuffer hits(static_cast<uint>(rays.size()), sizeof(TriangleHit), storage);
    HardwareBuffer distances(static_cast<uint>(rays.size()), sizeof(float), storage);
    HardwareBuffer occlusion(static_cast<uint>(rays.size()), sizeof(uint), storage);
    HardwareExecutor gpu;
    NativeAS mesh, tlas;
    const NativeAS::TriangleRange range{vertex_prefix * sizeof(float4), index_prefix * sizeof(Triangle),
                                        sizeof(float4), cells * layers * 3, cells * layers * 3};
    SoftwareMeshData software_mesh;
    HardwareBuffer software_buffer;
    Accel accel;
    auto software_build = [&] {
        vector<float3> xyz;
        for (size_t i = vertex_prefix; i < positions.size(); ++i) xyz.push_back(positions[i].xyz());
        software_mesh = build_software_mesh(xyz, std::span{packed}.subspan(index_prefix));
        software_buffer = HardwareBuffer(software_mesh.bytes, storage);
        const auto layout = software_scene(software_mesh, transforms);
        accel = Accel{layout, HardwareBuffer(layout.bytes, storage), {&software_buffer, 1}};
    };
    auto start = Clock::now();
    if (caps.software) {
        software_build();
    } else {
        auto build = mesh.build(vertices, triangles, range);
        gpu << build << tlas.build(instances(mesh, transforms), true);
        gpu.commit().wait();
        accel = Accel{tlas};
    }
    const double build_ms = elapsed(start);
    Kernel closest = [](Var<Accel> scene, BufferVar<Ray> in, BufferVar<TriangleHit> out, BufferVar<float> distance) {
        Uint i = dispatch_id();
        Float t = 0.f;
        out.write(i, scene.trace_closest(in.read(i), t));
        distance.write(i, t);
    };
    Kernel any = [](Var<Accel> scene, BufferVar<Ray> in, BufferVar<uint> out) {
        Uint i = dispatch_id();
        out.write(i, cast<uint>(scene.trace_occlusion(in.read(i))));
    };
    auto closest_shader = compile_kernel(closest, ComputePipeline<>::capabilities(), "large-closest");
    auto any_shader = compile_kernel(any, ComputePipeline<>::capabilities(), "large-occlusion");
    vector<TriangleHit> read_hits(rays.size());
    vector<float> read_distances(rays.size());
    vector<uint> read_occlusion(rays.size());
    require(closest_shader.execution_mode() == any_shader.execution_mode(), "inconsistent trace modes");
    auto run = [&](const auto &closest_pipeline, const auto &any_pipeline) {
        auto verify = [&](float shift) {
            const auto closest_args = closest_shader.encode(uint(rays.size()), accel, input, hits, distances);
            for (const auto &part : closest_args.parts)
                gpu << closest_pipeline.dispatch(part.groups, part.push, closest_args.bindings, closest_args.uniform,
                                                 closest_args.arguments, closest_args.address_offset, closest_args.pointers);
            const auto any_args = any_shader.encode(uint(rays.size()), accel, input, occlusion);
            for (const auto &part : any_args.parts)
                gpu << any_pipeline.dispatch(part.groups, part.push, any_args.bindings, any_args.uniform,
                                             any_args.arguments, any_args.address_offset, any_args.pointers);
            gpu.commit().wait();
            require(hits.copyToData(read_hits), "failed to read hits");
            require(distances.copyToData(read_distances), "failed to read distances");
            require(occlusion.copyToData(read_occlusion), "failed to read occlusion");
            for (uint i = 0; i < rays.size(); ++i) {
                const uint id = order[i];
                const uint cell = id % cells, variant = (id / cells) % variants, instance = id / (cells * variants);
                const auto &ray = rays[i];
                float t = ray.t_max();
                uint primitive = ~0u;
                if (variant != 4) for (uint layer = 0; layer < layers; ++layer) {
                    const float candidate = variant == 7 ? (7.f - (2.f * layer + shift)) / 2.f
                                                         : (2.f * layer + shift + 3.f) / 2.f;
                    if (candidate >= ray.t_min() && candidate <= t) { t = candidate; primitive = layer * cells + cell; }
                }
                const auto &hit = read_hits[i];
                const bool miss = primitive == ~0u;
                const bool edge = variant == 6 && instance == 0;
                if (hit.prim_id != primitive || hit.inst_id != (miss ? ~0u : instance) ||
                    read_occlusion[i] != uint(!miss) || std::abs(read_distances[i] - (miss ? 0.f : t)) > 5e-4f ||
                    (miss ? !has_miss_payload(hit) :
                     std::abs(hit.bary.x - (edge ? .625f : .375f)) > 5e-4f ||
                     std::abs(hit.bary.y - (edge ? 0.f : .25f)) > 5e-4f)) {
                    std::cerr << "large scene ray=" << i << " variant=" << variant << " shift=" << shift
                              << " expected=" << instance << ":" << primitive << " actual=" << hit.inst_id << ":" << hit.prim_id
                              << " distance=" << read_distances[i] << " expected_t=" << t << std::endl;
                    require(false, "large scene differs from analytic oracle");
                }
            }
        };
        verify(0.f);
        if (caps.software) {
            // Replacing both buffers while a different executor is using them must
            // leave every saved command's address table intact.
            HardwareExecutor reader;
            HardwareBuffer previous(static_cast<uint>(rays.size()), sizeof(TriangleHit), storage);
            for (uint i = 0; i < 32; ++i) {
                const auto closest_args = closest_shader.encode(uint(rays.size()), accel, input, previous, distances);
                for (const auto &part : closest_args.parts)
                    reader << closest_pipeline.dispatch(part.groups, part.push, closest_args.bindings, closest_args.uniform,
                                                        closest_args.arguments, closest_args.address_offset, closest_args.pointers);
            }
            reader.commit();
            software_build();
            vector<TriangleHit> old_hits(rays.size());
            reader.wait();
            require(previous.copyToData(old_hits), "failed to read in-flight hits");
            for (size_t i = 0; i < rays.size(); ++i)
                require(old_hits[i].prim_id == read_hits[i].prim_id && old_hits[i].inst_id == read_hits[i].inst_id,
                        "replacing software geometry changed an in-flight trace");
            verify(0.f);
        }
        auto refit = [&] {
            if (caps.software) {
                const auto layout = software_scene(software_mesh, transforms);
                accel = Accel{layout, HardwareBuffer(layout.bytes, storage), {&software_buffer, 1}};
            } else {
                gpu << tlas.update(instances(mesh, transforms), tlas);
                gpu.commit().wait();
                accel = Accel{tlas};
            }
        };
        start = Clock::now();
        transforms[0][3].x = -.1f;
        refit();
        const double update_ms = elapsed(start);
        transforms[0][3].x = 0.f;
        refit();
        // GPU deformation and native rebuild share a submission. The host
        // scene builder consumes a completed readback of the deformed vertices.
        Kernel deform = [](BufferVar<float4> out) {
            Uint i = dispatch_id();
            auto v = out.read(i);
            v.z += 1.f;
            out.write(i, v);
        };
        auto deform_shader = compile_kernel(deform, ComputePipeline<>::capabilities(), "large-deform");
        ComputePipeline<> deform_pipeline(deform_shader.variant().compute);
        start = Clock::now();
        const auto deform_args = deform_shader.encode(cells * layers * 3, Buffer<float4>{vertices, vertex_prefix, cells * layers * 3});
        for (const auto &part : deform_args.parts)
            gpu << deform_pipeline.dispatch(part.groups, part.push, deform_args.bindings, deform_args.uniform,
                                            deform_args.arguments, deform_args.address_offset, deform_args.pointers);
        if (caps.software) {
            gpu.commit().wait();
            require(vertices.copyToData(positions), "failed to read vertices");
            software_build();
        } else {
            gpu << mesh.build(vertices, triangles, range) << tlas.build(instances(mesh, transforms), true);
            gpu.commit().wait();
            accel = Accel{tlas};
        }
        const double rebuild_ms = elapsed(start);
        verify(1.f);
        std::cout << "large scene passed rays=" << rays.size() << " shuffled=" << shuffled
                  << " build_ms=" << build_ms << " transform_update_ms=" << update_ms
                  << " deform_rebuild_wall_ms=" << rebuild_ms << std::endl;
    };
    const auto &closest_variant = closest_shader.variant();
    const auto &any_variant = any_shader.variant();
    if (closest_shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline)
        run(RayTracePipeline<>(closest_variant.rays), RayTracePipeline<>(any_variant.rays));
    else
        run(ComputePipeline<>(closest_variant.compute), ComputePipeline<>(any_variant.compute));
    return 0;
}

}// namespace ocarina::test
