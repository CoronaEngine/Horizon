#pragma once

#include "tests/runtime/trace_scene_oracle.h"
#include <chrono>
#include <fstream>
#include <numeric>
#include <random>

namespace ocarina::test {

// A layered grid gives an analytic oracle independent of either BVH traversal.
// Padded vertices/indices, nonzero views and four instances exercise the Mesh ABI.
inline int large_trace_scene(Device &device, bool benchmark, bool shuffled) {
    constexpr uint side = 64, cells = side * side, layers = 3, variants = 8;
    constexpr uint vertex_prefix = 5, index_prefix = 7, repeats = 32;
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
    auto vertices = device.create_buffer<float4>(positions.size());
    auto triangles = device.create_buffer<uint4>(indices.size());
    auto input = device.create_buffer<Ray>(rays.size());
    auto hits = device.create_buffer<TriangleHit>(rays.size());
    auto distances = device.create_buffer<float>(rays.size());
    auto occlusion = device.create_buffer<uint>(rays.size());
    auto stream = device.create_stream();
    stream << vertices.upload(positions.data()) << triangles.upload(indices.data()) << input.upload(rays.data())
           << synchronize() << commit();
    auto mesh = device.create_mesh(vertices.view(vertex_prefix, cells * layers * 3),
        triangles.view(index_prefix, cells * layers), FAST_TRACE, DISABLE_ANYHIT);
    const auto mesh_handle = mesh.handle();
    // Keep a build command while ownership transfers to Accel, as existing clients do.
    auto mesh_build = mesh.build_bvh();
    auto accel = device.create_accel(FAST_UPDATE);
    accel.add_instance(ocarina::move(mesh), transforms[0]);
    for (uint i = 1; i < transforms.size(); ++i) accel.add_instance(size_t(0), transforms[i]);
    auto start = Clock::now();
    stream << mesh_build << accel.build_bvh() << synchronize() << commit();
    const double build_ms = elapsed(start);
    Kernel closest = [&](BufferVar<Ray> in, BufferVar<TriangleHit> out, BufferVar<float> distance) {
        Uint i = dispatch_id();
        Float t = 0.f;
        out.write(i, accel.trace_closest(in.read(i), t));
        distance.write(i, t);
    };
    Kernel any = [&](BufferVar<Ray> in, BufferVar<uint> out) {
        Uint i = dispatch_id();
        out.write(i, cast<uint>(accel.trace_occlusion(in.read(i))));
    };
    auto closest_shader = device.compile(closest, "large-closest");
    auto any_shader = device.compile(any, "large-occlusion");
    auto closest_call = closest_shader(input, hits, distances);
    auto any_call = any_shader(input, occlusion);
    vector<TriangleHit> read_hits(rays.size());
    vector<float> read_distances(rays.size());
    vector<uint> read_occlusion(rays.size());
    auto verify = [&](float shift) {
        stream << closest_call.dispatch(uint(rays.size())) << any_call.dispatch(uint(rays.size()))
               << hits.download(read_hits.data()) << distances.download(read_distances.data())
               << occlusion.download(read_occlusion.data()) << synchronize() << commit();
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
    if (device.trace_capabilities().software && !benchmark) {
        // A different stream may rebuild an Accel-owned mesh while submitted
        // queries still read its old storage. Those reads must retire first.
        for (uint i = 0; i < repeats; ++i) stream << closest_call.dispatch(uint(rays.size()));
        stream << commit();
        auto rebuilder = device.create_stream();
        rebuilder << BLASBuildCommand::create(mesh_handle) << accel.update_bvh() << synchronize() << commit();
        verify(0.f);
    }
    if (benchmark) {
        require(std::getenv("REBLUR_GPU_PROFILE"), "large benchmark requires GPU timestamps");
        for (uint i = 0; i < repeats; ++i) stream << closest_call.dispatch(uint(rays.size()));
        stream << synchronize() << commit();
        for (uint i = 0; i < repeats; ++i) stream << any_call.dispatch(uint(rays.size()));
        stream << synchronize() << commit();
        std::ifstream timestamps(std::getenv("REBLUR_GPU_PROFILE"));
        array<vector<double>, 2> samples;
        for (std::string row; std::getline(timestamps, row);) for (uint k = 0; k < 2; ++k) {
            const char *name = k == 0 ? ",\"large-closest\"," : ",\"large-occlusion\",";
            if (row.find(name) != std::string::npos) samples[k].push_back(std::stod(row.substr(row.rfind(',') + 1)));
        }
        for (uint k = 0; k < 2; ++k) {
            require(samples[k].size() == repeats + 1, "missing large benchmark timestamp samples");
            const double mean = std::accumulate(samples[k].begin() + 1, samples[k].end(), 0.) / repeats;
            std::cout << "benchmark=" << (k == 0 ? "closest" : "occlusion") << " shuffled=" << shuffled << " triangles=" << cells * layers
                      << " instances=" << transforms.size() << " rays=" << rays.size() << " repeats=" << repeats
                      << " gpu_mean_ms=" << mean << " mrays_per_second=" << rays.size() / (mean * 1000.) << std::endl;
        }
    }
    start = Clock::now();
    transforms[0][3].x = -.1f;
    accel.set_transform(0, transforms[0]);
    stream << accel.update_bvh() << synchronize() << commit();
    const double update_ms = elapsed(start);
    transforms[0][3].x = 0.f;
    accel.set_transform(0, transforms[0]);
    stream << accel.update_bvh() << synchronize() << commit();
    // Geometry comes from the GPU. Rebuild in the same batch and reuse invocations.
    Kernel deform = [](BufferVar<float4> out) {
        Uint i = dispatch_id();
        auto v = out.read(i);
        v.z += 1.f;
        out.write(i, v);
    };
    auto deform_shader = device.compile(deform, "large-deform");
    start = Clock::now();
    stream << deform_shader(vertices.view(vertex_prefix, cells * layers * 3)).dispatch(cells * layers * 3)
           << BLASBuildCommand::create(mesh_handle) << accel.update_bvh() << synchronize() << commit();
    const double rebuild_ms = elapsed(start);
    verify(1.f);
    std::cout << "large scene passed rays=" << rays.size() << " build_ms=" << build_ms
              << " transform_update_ms=" << update_ms << " gpu_deform_rebuild_ms=" << rebuild_ms << std::endl;
    return 0;
}

}// namespace ocarina::test
