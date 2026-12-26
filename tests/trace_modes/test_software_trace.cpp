#include "tests/runtime/trace_scene_oracle.h"
#include "dsl/arguments/software_clipmap.h"
#include "dsl/arguments/software_dynamic.h"
#include "generator/slang/software_trace_config.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <variant>

using namespace ocarina;
using test::require;

namespace {
using Clock = std::chrono::steady_clock;

// Exercise Auto without a process override or a particular installed driver.
void check_selection() {
    TargetCapabilities caps{};
    auto select = [&] { return select_trace_mode(TraceMode::Auto, trace_capabilities(caps), true, true); };
    require(select().error == TraceModeSelectionError::NoSupportedPath, "missing software features accepted");
    caps.bufferDeviceAddress = caps.shaderInt64 = true;
    require(select().execution_mode == ShaderExecutionMode::ComputeSoftwareTrace &&
                detail::software_clipmap_enabled() && detail::software_sdf_resolution() == 128,
            "a device without ray tracing must default to the global SDF");
    caps.accelerationStructure = caps.rayTracingPipeline = true;
    require(select().execution_mode == ShaderExecutionMode::RayTracingPipeline,
            "driver ray tracing pipeline should precede software");
    caps.rayQuery = true;
    require(select().execution_mode == ShaderExecutionMode::ComputeRayQuery,
            "ray query should precede pipeline and software");
}

struct Results {
    std::vector<TriangleHit> hits;
    std::vector<float> distances;
    std::vector<uint> occluded;
    double closest_ms{}, occlusion_ms{};
};

// Keep the ray inputs, outputs and timestamp boundaries identical for both
// hardware paths and the software backends. Never accept a silent fallback.
struct TraceDispatch {
    std::variant<ComputePipeline<>, RayTracePipeline<>> pipeline;
    TraceDispatch(const auto &shader, TraceMode mode) {
        const auto expected = mode == TraceMode::RayTracingPipeline ? ShaderExecutionMode::RayTracingPipeline :
                              mode == TraceMode::RayQuery ? ShaderExecutionMode::ComputeRayQuery :
                              ShaderExecutionMode::ComputeSoftwareTrace;
        require(shader.execution_mode() == expected, "unexpected traversal mode");
        if (mode == TraceMode::RayTracingPipeline)
            pipeline.emplace<1>(shader.variant().rays);
        else
            pipeline.emplace<0>(shader.variant().compute);
    }
    void enqueue(HardwareExecutor &gpu, const DispatchArguments &args) const {
        std::visit([&](const auto &p) {
            for (const auto &part : args.parts)
                gpu << p.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                  args.arguments, args.address_offset, args.pointers);
        }, pipeline);
    }
};

Results trace(const Accel &scene, const std::vector<Ray> &rays, bool benchmark, TraceMode mode = TraceMode::Auto) {
    const auto n = detail::checked_dimension(rays.size());
    const auto caps = ComputePipeline<>::capabilities();
    HardwareExecutor gpu;
    HardwareBuffer input(rays, test::storage), hits(n, sizeof(TriangleHit), test::storage),
        distances(n, sizeof(float), test::storage), occluded(n, sizeof(uint), test::storage);
    Kernel closest = [](Var<Accel> as, BufferVar<Ray> in, BufferVar<TriangleHit> out, BufferVar<float> t) {
        Uint i = dispatch_id();
        Float d = 0.f;
        out.write(i, as.trace_closest(in.read(i), d));
        t.write(i, d);
    };
    Kernel any = [](Var<Accel> as, BufferVar<Ray> in, BufferVar<uint> out) {
        Uint i = dispatch_id();
        out.write(i, cast<uint>(as.trace_occlusion(in.read(i))));
    };
    auto run = [&](auto &kernel, const char *name, const auto &...outputs) {
        auto shader = compile_kernel(kernel, caps, name, {mode});
        TraceDispatch pipeline(shader, mode);
        const auto args = shader.encode(n, scene, input, outputs...);
        auto dispatch = [&] { pipeline.enqueue(gpu, args); };
        dispatch();
        gpu.commit().wait();
        if (!benchmark) return 0.;
        HardwareExecutor::TimestampPool pool(2);
        require(pool.supported(), "GPU timestamps unavailable");
        std::array<double, 5> samples;
        for (auto &ms : samples) {
            gpu << pool.write(0);
            dispatch();
            gpu << pool.write(1);
            gpu.commit().wait();
            std::array<uint64_t, 2> ticks;
            require(pool.read(ticks), "missing timestamp results");
            ms = double((ticks[1] - ticks[0]) & pool.validMask()) * pool.periodNs() * 1e-6;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        std::sort(samples.begin(), samples.end());
        return samples[samples.size() / 2];
    };
    Results result;
    result.closest_ms = run(closest, "software-closest", hits, distances);
    result.occlusion_ms = run(any, "software-occlusion", occluded);
    result.hits.resize(n);
    result.distances.resize(n);
    result.occluded.resize(n);
    require(hits.copyToData(result.hits) && distances.copyToData(result.distances) &&
            occluded.copyToData(result.occluded), "trace readback failed");
    for (uint i = 0; i < n; ++i) {
        const auto &hit = result.hits[i];
        const auto t = result.distances[i];
        require(result.occluded[i] == uint(!hit.is_miss()), "occlusion differs from closest");
        if (hit.is_miss()) require(test::has_miss_payload(hit) && t == 0.f, "invalid miss");
        else require(t >= rays[i].t_min() && t <= rays[i].t_max() && hit.bary.x >= -1e-5f &&
                     hit.bary.y >= -1e-5f && hit.bary.x + hit.bary.y <= 1.00001f, "invalid hit");
    }
    return result;
}

Accel upload(const SoftwareSceneData &layout, const std::vector<SoftwareMeshData> &meshes) {
    std::vector<HardwareBuffer> buffers(meshes.size());
    if (!detail::software_clipmap_enabled())
        for (size_t i = 0; i < meshes.size(); ++i) buffers[i] = HardwareBuffer(meshes[i].bytes, test::storage);
    return {layout, HardwareBuffer(layout.bytes, test::storage), buffers};
}

double elapsed(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

void roll(const Accel &scene, float3 eye, int frame, uintptr_t view = 0) {
    auto begin = Clock::now();
    auto update = view ? detail::update_clipmap_view(scene, eye, view) : detail::update_clipmap(scene, eye);
    const auto cpu = elapsed(begin);
    double gpu_ms = 0;
    if (!update.commands.empty()) {
        HardwareExecutor gpu;
        HardwareExecutor::TimestampPool pool(2);
        require(pool.supported(), "clipmap GPU timestamps unavailable");
        gpu << pool.write(0);
        for (auto &command : update.commands) gpu << std::move(command);
        gpu << pool.write(1);
        gpu.commit().wait();
        std::array<uint64_t, 2> ticks;
        require(pool.read(ticks), "clipmap timestamps missing");
        gpu_ms = double((ticks[1] - ticks[0]) & pool.validMask()) * pool.periodNs() * 1e-6;
    }
    auto [a, b, c] = update.bricks;
    require((a + b + c == 0) == update.commands.empty(), "unexpected clipmap work");
    if (frame == 0) require(!a && !b && !c, "stationary frame changed bricks");
    std::cout << "UPDATE frame=" << frame << " fine=" << a << " mid=" << b << " coarse=" << c
              << " cpu_ms=" << cpu << " gpu_ms=" << gpu_ms << " field_bytes=" << update.field_bytes
              << " pages_bytes=" << update.page_bytes << " surfaces_bytes=" << update.surface_bytes << std::endl;
}

#include "clip_flight.inl"

void check_dynamic() {
    test::Scene fixture;
    const auto identity = make_float4x4(1.f);
    std::vector<SoftwareMeshData> meshes{build_software_mesh(fixture.vertices, fixture.triangles)};
    const auto background = upload(test::software_scene(meshes[0], std::array{identity}), meshes);
    roll(background, make_float3(0.f), -1);
    const HardwareBuffer indices(fixture.triangles, test::storage);
    HardwareBuffer vertices(fixture.vertices, test::storage);
    auto build = [&] {
        std::vector<HardwareExecutor::Command> cmd;
        auto grid = detail::build_dynamic_grid(cmd, vertices, indices, 6, 2, sizeof(float3), 0, sizeof(Triangle));
        auto mirror = identity;
        mirror[0].x = -2.f;
        mirror[2].z = .5f;
        mirror[3].z = 2.f;
        auto front = identity;
        front[3].z = 1.f;
        std::vector<detail::DynamicInstance> items{{grid, 17, mirror}, {grid, 9, front}};
        // Exercise bit 31 and a partial second group. Its two members
        // span widely separated scales, with the smaller at the high end.
        for (uint i = 2; i <= 32; ++i) {
            auto distant = front;
            distant[3].x = i == 32 ? -100000.f : -500.f + 10.f * float(i);
            items.push_back({grid, 100 + i, distant});
        }
        auto narrow = front;
        narrow[0].x = .0006f;
        narrow[3].x = 1.024f;
        items.push_back({grid, 133, narrow});
        auto hybrid = detail::combine_dynamic(background, items, cmd);
        HardwareExecutor gpu;
        for (auto &command : cmd) gpu << std::move(command);
        gpu.commit().wait();
        const auto work = detail::update_clipmap(hybrid, make_float3(0.f));
        require(work.commands.empty() && work.field_bytes == 3u * 128u * 128u * 128u &&
                    work.bricks == std::array<uint32_t, 3>{}, "pose update discarded static residency");
        return hybrid;
    };
    auto original = build();
    for (auto &v : fixture.vertices) v.x += 4.f;
    require(vertices.copyFromData(fixture.vertices.data(), sizeof(fixture.vertices)), "pose write failed");
    auto moved = build();
    // Changing poses and alternating far-apart view streams must not
    // evict the other camera's static residency.
    roll(original, make_float3(100.f), -1, 1);
    roll(moved, make_float3(0.f), 0);
    roll(moved, make_float3(100.f), 0, 1);
    roll(original, make_float3(0.f), 0);
    const auto down = make_float3(0.f, 0.f, -2.f);
    std::vector<Ray> rays{
        make_ray(make_float3(.25f, .25f, 3.f), down),
        make_ray(make_float3(-4.5f, .375f, 3.f), down),
        make_ray(make_float3(4.25f, .25f, 3.f), down),
        make_ray(make_float3(.25f, .25f, 3.f), down, .9f),
        make_ray(make_float3(.25f, .25f, 3.f), down)};
    rays.back().org_min.w = std::nextafter(1.f, 2.f);
    const auto a = trace(original, rays, false);
    const auto b = trace(moved, rays, false);
    require(a.hits[0].inst_id == 9 && a.hits[0].prim_id == 0 && a.distances[0] == 1.f &&
            std::abs(a.hits[0].bary.x - .55f) < 1e-5f && std::abs(a.hits[0].bary.y - .2f) < 1e-5f,
            "lost dynamic pose or barycentrics");
    require(a.hits[1].inst_id == 17 && a.hits[1].prim_id == 1 && a.distances[1] == .5f,
            "mirrored grid instance changed ray parameter");
    require(a.hits[2].is_miss() && a.hits[3].is_miss() && a.hits[4].inst_id == 0,
            "dynamic grid failed clipping or alpha retry");
    require(b.hits[0].inst_id == 0 && b.hits[1].is_miss() && b.hits[2].inst_id == 9,
            "moving the grid did not uncover the static scene");
    const std::vector<Ray> probes{
        make_ray(make_float3(-189.75f, .25f, 3.f), down),
        make_ray(make_float3(1.02415f, .25f, 3.f), down)};
    const auto c = trace(original, probes, false);
    require(c.hits[0].inst_id == 131 && c.hits[1].inst_id == 133,
            "coarse dynamic masks lost a boundary instance");
}

void check_transforms() {
    test::Scene fixture;
    std::vector<SoftwareMeshData> meshes{build_software_mesh(fixture.vertices, fixture.triangles)};
    require(!meshes.front().triangle_offset, "expected SDF data");
    // Coplanar triangles in two differently scaled, mirrored instances.
    auto a = make_float4x4(1.f), b = a;
    a[0].x = -2.f;
    a[1].y = .5f;
    a[2].z = 3.f;
    b[3].z = 2.f;
    b[2].z = .25f;
    std::array transforms{a, b};
    const auto scene = upload(test::software_scene(meshes.front(), transforms), meshes);
    const auto down = make_float3(0.f, 0.f, -2.f);
    const bool clip = detail::software_clipmap_enabled();
    std::vector<Ray> rays{
        make_ray(make_float3(-.5f, .125f, 3.f), down),
        make_ray(make_float3(2.25f, .375f, 1.f), -down),
        make_ray(make_float3(-.5f, .125f, 3.f), down, 1.4f),
        make_ray(make_float3(2.25f, .375f, 1.f), make_float3(1.f, 0.f, 0.f)),
        make_ray(make_float3(2.25f, .375f, 1.f), -down, .2f)};
    if (clip) {
        // Use known voxel centers on the 128-cell grid. Test the stored
        // barycentrics independently of the error due to voxel snapping.
        rays[0] = make_ray(make_float3(-.5625f, .1875f, 3.f), down);
        rays[1] = make_ray(make_float3(2.3125f, .3125f, 1.f), -down);
    }
    auto result = trace(scene, rays, false);
    if (clip) {
        require(detail::update_clipmap(scene, make_float3(1.e10f)).commands.empty(),
                "unrepresentable eye should retain the existing field");
        roll(scene, make_float3(.01f), 0);
        roll(scene, make_float3(-1.1f, .51f, -.4f), 1);
        roll(scene, make_float3(80.f), 2);
        auto outside = trace(scene, rays, false);
        for (uint i = 0; i < 2; ++i)
            require(outside.hits[i].inst_id == i && std::abs(outside.distances[i] - (1.5f - i)) < .002f,
                    "exterior query missed a distant instance");
        auto translated = rays;
        for (auto &ray : translated) ray.org_min += make_float4(80.f, 80.f, 80.f, 0.f);
        for (auto hit : trace(scene, translated, false).hits) require(hit.is_miss(), "stale page after teleport");
        roll(scene, make_float3(1.f, -.5f, 0.f), 3);
        roll(scene, make_float3(0.f), 4);
        auto restored = trace(scene, rays, false);
        require(restored.distances == result.distances &&
                    !std::memcmp(restored.hits.data(), result.hits.data(), rays.size() * sizeof(TriangleHit)),
                "incremental clipmap differs from a fresh build");
    }
    for (uint i = 0; i < 2; ++i) {
        auto &hit = result.hits[i];
        require(hit.inst_id == i && hit.prim_id == i, "wrong source IDs");
        require(std::abs(result.distances[i] - (1.5f - i)) < .002f, "affine t was not preserved");
        float v = clip ? (i ? .3125f : .225f) : (i ? .25f : .2f);
        float w = clip ? (i ? .3125f / 1.5f : .375f) : .25f;
        require(std::abs(hit.bary.x - (1.f - w - v)) < (clip ? .00003f : .05f) &&
                    std::abs(hit.bary.y - v) < (clip ? .00003f : .03f),
                "incorrect barycentric convention");
        rays[i].org_min.w = std::nextafter(result.distances[i], ray_t_max);
    }
    for (size_t i = 2; i < rays.size(); ++i) require(result.hits[i].is_miss(), "expected miss");
    for (auto &hit : trace(scene, rays, false).hits) require(hit.is_miss(), "repeated hit after tmin advance");

    // Retry an oblique ray inside a single grid, with another surface behind
    // the first. The second query must advance without losing the next layer.
    for (size_t i = 0; i < 3; ++i)
        fixture.vertices[i + 3] = fixture.vertices[i] + make_float3(0.f, 0.f, 1.f);
    meshes.front() = build_software_mesh(fixture.vertices, fixture.triangles);
    const std::array identity{make_float4x4(1.f)};
    auto layers = upload(test::software_scene(meshes.front(), identity), meshes);
    rays = {make_ray(make_float3(.2f, .2f, 2.f), make_float3(.05f, 0.f, -1.f))};
    auto front = trace(layers, rays, false);
    require(front.hits[0].prim_id == 1u && std::abs(front.distances[0] - 1.f) < .01f, "wrong first layer");
    rays[0].org_min.w = std::nextafter(front.distances[0], ray_t_max);
    auto back = trace(layers, rays, false);
    require(back.hits[0].prim_id == 0u && std::abs(back.distances[0] - 2.f) < .01f, "wrong retry layer");
    require(trace(Accel{}, rays, false).hits.front().is_miss(), "empty scene must miss");
}

// Optional local benchmark. The fixture stores a mesh count, image dimensions,
// four camera float3s, then vertex/triangle counts, packed xyz, uint3 indices
// and two float3 colors per triangle. Rays are supplied independently.
void benchmark(const char *geometry, std::span<char *> batches, TraceMode mode, uint grids = 0) {
    static_assert(sizeof(Triangle) == 12 && sizeof(Ray) == 32 && sizeof(TriangleHit) == 16);
    std::ifstream file(geometry, std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    auto read_count = [&] {
        uint n;
        file.read(reinterpret_cast<char *>(&n), 4);
        require(n > 0 && n <= 10000000, "invalid fixture count");
        return n;
    };
    const uint count = read_count();
    file.ignore(8);
    float3 eye, forward;
    file.read(reinterpret_cast<char *>(&eye), 12);
    file.read(reinterpret_cast<char *>(&forward), 12);
    file.ignore(24);
    std::vector<SoftwareMeshData> meshes;
    std::vector<SoftwareInstance> instances;
    const bool native = mode != TraceMode::Auto;
    std::vector<test::NativeTrace::Instance> hardware;
    std::vector<detail::DynamicInstance> dynamic;
    Accel accel;
    HardwareExecutor builder;
    HardwareExecutor::TimestampPool build_pool(2);
    if (native) builder << build_pool.write(0);
    double build_ms = 0.;
    size_t bytes = 0;
    for (uint i = 0; i < count; ++i) {
        std::vector<float3> vertices(read_count());
        std::vector<Triangle> faces(read_count());
        for (auto &v : vertices) file.read(reinterpret_cast<char *>(&v), 12);
        file.read(reinterpret_cast<char *>(faces.data()), faces.size() * 12);
        file.ignore(faces.size() * 24);
        if (grids) {
            require(count == 1 && detail::software_clipmap_enabled(), "grid replay requires one clipmap mesh");
            const HardwareBuffer verts(vertices, test::storage), idx(faces, test::storage);
            std::vector<HardwareExecutor::Command> commands;
            for (uint j = 0; j < grids; ++j) {
                auto transform = make_float4x4(1.f);
                transform[3].x = 1.5f * float(j);
                auto grid = detail::build_dynamic_grid(commands, verts, idx, uint(vertices.size()), uint(faces.size()),
                                                       sizeof(float3), 0, sizeof(Triangle));
                bytes += grid.data.getElementCount() * grid.data.getElementSize();
                dynamic.push_back({std::move(grid), j, transform});
            }
            accel = detail::combine_dynamic(Accel{}, dynamic, commands);
            builder << build_pool.write(0);
            for (auto &cmd : commands) builder << std::move(cmd);
            builder << build_pool.write(1);
            builder.commit().wait();
            std::array<uint64_t, 2> ticks;
            require(build_pool.read(ticks), "missing dynamic grid timestamps");
            build_ms = double((ticks[1] - ticks[0]) & build_pool.validMask()) * build_pool.periodNs() * 1e-6;
            std::cout << "GRID instances=" << grids << " grid_bytes=" << bytes << " build_gpu_ms=" << build_ms << std::endl;
            continue;
        }
        if (native) {
            test::NativeAS blas;
            builder << blas.build(HardwareBuffer(vertices, test::storage), HardwareBuffer(faces, test::storage),
                                  test::triangle_range(vertices.size(), faces.size()));
            hardware.push_back({blas, ktm::fmat4x4::from_eye(), i});
            continue;
        }
        auto start = Clock::now();
        meshes.push_back(build_software_mesh(vertices, faces));
        build_ms += elapsed(start);
        bytes += meshes.back().bytes.size();
        instances.push_back({i, make_float4x4(1.f)});
    }
    SoftwareSceneData layout;
    if (native) {
        test::NativeAS tlas;
        builder << tlas.build(hardware, true) << build_pool.write(1);
        builder.commit().wait();
        std::array<uint64_t, 2> ticks;
        require(build_pool.read(ticks), "missing AS build timestamps");
        const auto ms = double((ticks[1] - ticks[0]) & build_pool.validMask()) * build_pool.periodNs() * 1e-6;
        std::cout << "NATIVE instances=" << count << " build_gpu_ms=" << ms << std::endl;
        accel = Accel{tlas};
    } else if (!grids) {
        auto start = Clock::now();
        layout = build_software_scene(meshes, instances);
        build_ms += elapsed(start);
        accel = upload(layout, meshes);
    }
    if (batches.size() == 3 && std::string_view(batches.front()) == "--flight") {
        flight(accel, batches[1], batches[2], mode);
        return;
    }
    const auto clip = !native && !grids && detail::software_clipmap_enabled();
    const auto endpoint = eye + 2.f * forward;
    const bool cold_end = !batches.empty() && std::string_view(batches.front()) == "--cold-end";
    if (cold_end) batches = batches.subspan(1);
    if (clip) {
        roll(accel, cold_end ? endpoint : eye, -1);
        roll(accel, cold_end ? endpoint : eye, 0);
    }
    auto batch = [&](const char *input, const char *output) {
        auto size = std::filesystem::file_size(input);
        require(size && size % sizeof(Ray) == 0, "invalid ray file");
        std::vector<Ray> rays(detail::checked_dimension(size / sizeof(Ray)));
        require(bool(std::ifstream(input, std::ios::binary).read(reinterpret_cast<char *>(rays.data()), size)),
                "failed to read rays");
        const auto result = trace(accel, rays, true, mode);
        std::ofstream out(output, std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        auto write = [&](const auto &data) {
            out.write(reinterpret_cast<const char *>(data.data()), sizeof(data[0]) * data.size());
        };
        write(result.hits);
        write(result.distances);
        write(result.occluded);
        out.close();
        std::cout << "RESULT rays=" << rays.size();
        if (!native)
            std::cout << " mesh_bytes=" << (clip ? 0 : bytes) << " tlas_bytes=" << layout.bytes.size()
                      << " build_ms=" << build_ms;
        std::cout << " closest_ms=" << result.closest_ms
                  << " occlusion_ms=" << result.occlusion_ms << std::endl;
    };
    while (!batches.empty()) {
        if (std::string_view(batches.front()) == "--move") {
            // Model 40 camera frames. Input ray files after this marker
            // must be generated at eye + 2 * forward for both backends.
            if (clip) for (int i = 1; i <= 40; ++i) roll(accel, eye + (float(i) / 20.f) * forward, i);
            batches = batches.subspan(1);
        } else {
            require(batches.size() >= 2, "missing output file");
            batch(batches[0], batches[1]);
            batches = batches.subspan(2);
        }
    }
}
}// namespace

int main(int argc, char **argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--check-selection") {
        check_selection();
        return 0;
    }
    const auto caps = trace_capabilities(ComputePipeline<>::capabilities());
    const std::string_view option = argc > 1 ? argv[1] : "";
    const auto mode = option == "--query" ? TraceMode::RayQuery :
                      option == "--pipeline" ? TraceMode::RayTracingPipeline : TraceMode::Auto;
    if (mode != TraceMode::Auto) {
        if (argc < 5) throw std::invalid_argument("expected a scene and ray files");
        ++argv;
        --argc;
    }
    if ((mode == TraceMode::Auto && !caps.software) ||
        (mode == TraceMode::RayQuery && !caps.ray_query) ||
        (mode == TraceMode::RayTracingPipeline && !caps.ray_tracing_pipeline)) return 77;
    std::cout << "TRACE mode=" << (mode == TraceMode::Auto ? "software" : option.substr(2))
              << " query=" << caps.ray_query << " pipeline=" << caps.ray_tracing_pipeline
              << " software=" << caps.software << std::endl;
    if (option == "--check-grid") check_dynamic();
    else if (option == "--grids" && argc >= 6) {
        const int count = std::stoi(argv[2]);
        require(count > 0 && count <= 256, "invalid replay grid count");
        benchmark(argv[3], {argv + 4, size_t(argc - 4)}, mode, uint(count));
    } else if (argc == 1) check_transforms();
    else if (argc >= 4) benchmark(argv[1], {argv + 2, size_t(argc - 2)}, mode);
    else throw std::invalid_argument("expected scene.bin input.rays output.hits");
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << std::endl;
    return 1;
}
