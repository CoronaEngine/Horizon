#include "tests/runtime/trace_scene_oracle.h"
#include "dsl/arguments/software_clipmap.h"
#include "dsl/arguments/software_dynamic.h"
#include "dsl/arguments/alpha_coverage.h"
#include "generator/slang/software_trace_config.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <utility>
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

    void read(const std::vector<Ray> &rays, const HardwareBuffer &hit_buffer,
              const HardwareBuffer &distance_buffer, const HardwareBuffer &shadow_buffer) {
        hits.resize(rays.size());
        distances.resize(rays.size());
        occluded.resize(rays.size());
        require(hit_buffer.copyToData(hits) && distance_buffer.copyToData(distances) &&
                shadow_buffer.copyToData(occluded), "trace readback failed");
        for (size_t i = 0; i < rays.size(); ++i) {
            const auto &hit = hits[i];
            const auto t = distances[i];
            require(occluded[i] == uint(!hit.is_miss()), "occlusion differs from closest");
            if (hit.is_miss()) require(test::has_miss_payload(hit) && t == 0.f, "invalid miss");
            else require(t >= rays[i].t_min() && t <= rays[i].t_max() && hit.bary.x >= -1e-5f &&
                         hit.bary.y >= -1e-5f && hit.bary.x + hit.bary.y <= 1.00001f, "invalid hit");
        }
    }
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
    result.read(rays, hits, distances, occluded);
    return result;
}

// Keep one shader while changing the captured mask between dispatches.
auto coverage_probe(const Accel &scene, detail::AlphaCoverage &coverage, TraceMode mode = TraceMode::Auto) {
    auto binding = detail::resource_block(uint64_t{}, [scene, &coverage](auto &p, auto target, uint32_t at, Usage usage) {
        coverage.bind(scene.memory_block(), p, target, at, usage);
    });
    Kernel probe = [&](BufferVar<Ray> in, BufferVar<TriangleHit> out, BufferVar<float> t, BufferVar<uint> shadow) {
        const auto *expr = Function::current()->get_captured_resource(Type::of<Accel>(), Variable::Tag::ACCEL,
                                                                     binding).expression();
        auto as = make_expr<Accel>(expr);
        Uint i = dispatch_id();
        Float d = 0.f;
        out.write(i, as.trace_closest(in.read(i), d));
        t.write(i, d);
        shadow.write(i, cast<uint>(as.trace_occlusion(in.read(i))));
    };
    auto shader = compile_kernel(probe, ComputePipeline<>::capabilities(), "coverage", {mode});
    TraceDispatch pipeline(shader, mode);
    return [shader = std::move(shader), pipeline = std::move(pipeline)](const std::vector<Ray> &rays) {
        const auto n = detail::checked_dimension(rays.size());
        HardwareExecutor gpu;
        HardwareBuffer input(rays, test::storage), hits(n, sizeof(TriangleHit), test::storage),
            distances(n, sizeof(float), test::storage), occluded(n, sizeof(uint), test::storage);
        pipeline.enqueue(gpu, shader.encode(n, input, hits, distances, occluded));
        gpu.commit().wait();
        Results result;
        result.read(rays, hits, distances, occluded);
        return result;
    };
}

// Each face points at either the transparent or the opaque pixel of a 2x1 mask.
void mask_faces(detail::AlphaCoverage &coverage, uint instance, std::initializer_list<uint> pixels) {
    const uint count = instance + 1u, faces = uint(pixels.size());
    const uint indices = count + 8u, uv = indices + 3u * faces;
    std::vector<uint> words(count);
    words[instance] = count;
    words.insert(words.end(), {indices, faces, uv, uv + 4u, 2u, 1u, std::bit_cast<uint>(.5f), 1u});
    for (uint pixel : pixels) words.insert(words.end(), 3u, pixel);
    for (float value : {.25f, .5f, .75f, .5f}) words.push_back(std::bit_cast<uint>(value));
    words.push_back(0xff00u);
    coverage.update(count, std::move(words));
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

void check_local_ownership() {
    // Pad with rejected faces so this pose uses the noncompact walk.
    // The 32-wide grid and fixed pose bounds give a one-unit cell.
    constexpr uint count = 129;
    std::vector<Triangle> faces(count, Triangle{0, 0, 0});
    faces[0] = Triangle{0, 1, 2};
    faces[1] = Triangle{3, 4, 5};
    const HardwareBuffer indices(faces, test::storage);
    HardwareExecutor gpu;
    std::vector<HardwareExecutor::Command> jobs;
    auto build = [&](std::array<float3, 6> vertices, const detail::DynamicGrid *previous = nullptr) {
        const HardwareBuffer positions(vertices, test::storage);
        detail::DynamicGridSource src{positions, indices, 6u, count, sizeof(float3), 0, sizeof(Triangle)};
        detail::PoseGridUpdate update{true, {0.f, 0.f, 0.f}, {29.f, 29.f, 8.f}};
        const std::array<uint32_t, (count + 31) / 32> changed{2u};
        if (previous) {
            update.previous = previous;
            update.changed = changed;
        }
        jobs.clear();
        auto grid = detail::update_pose_grids(jobs, std::span{&src, 1}, std::span{&update, 1}).front();
        for (auto &job : jobs) gpu << std::move(job);
        gpu.commit().wait();
        return grid;
    };
    auto probe = [&](const detail::DynamicGrid &grid, const std::vector<Ray> &rays) {
        const detail::DynamicInstance object{grid, 11u, make_float4x4(1.f)};
        jobs.clear();
        auto scene = detail::combine_dynamic(Accel{}, std::span{&object, 1}, jobs);
        for (auto &job : jobs) gpu << std::move(job);
        gpu.commit().wait();
        return trace(scene, rays, false);
    };

    // Independent layers inside the ordinary 0.30-cell self guard must
    // remain visible even when they have the same winding. Move only the
    // upper sheet, then query both snapshots, including finite shadows.
    const auto up = make_float3(0.f, 0.f, 2.f);
    for (bool opposite : {true, false}) {
        auto layers = [&](float gap, const detail::DynamicGrid *previous) {
            auto a = make_float3(8.f, 2.f, 3.f + gap), b = make_float3(2.f, 8.f, 3.f + gap);
            if (opposite) std::swap(a, b);
            return build({make_float3(2.f, 2.f, 3.f), make_float3(8.f, 2.f, 3.f), make_float3(2.f, 8.f, 3.f),
                          make_float3(2.f, 2.f, 3.f + gap), a, b}, previous);
        };
        const auto first = layers(.125f, nullptr);
        const auto moved = layers(.25f, &first);
        for (const auto *pose : {&moved, &first}) {
            const float gap = pose == &first ? .125f : .25f;
            auto from_below = make_ray(make_float3(4.f, 4.f, 3.f), up);
            auto from_above = make_ray(make_float3(4.f, 4.f, 3.f + gap), -up);
            from_below.org_min.w = from_above.org_min.w = .0001f;
            auto short_ray = from_below;
            short_ray.dir_max.w = .375f * gap;
            const auto result = probe(*pose, {from_below, from_above, short_ray});
            require(result.hits[0].prim_id == 1 && result.hits[1].prim_id == 0 &&
                        std::abs(result.distances[0] - .5f * gap) < 1.e-5f &&
                        std::abs(result.distances[1] - .5f * gap) < 1.e-5f && result.hits[2].is_miss(),
                    "noncompact pose lost a close independent layer or a shadow endpoint");
        }
    }

    // Two charts meet at x=4. The center tie selects the left chart,
    // but a point on the right must not be clamped to its neighbor.
    auto joint = [&](float z, const detail::DynamicGrid *previous) {
        const auto bottom = make_float3(4.f, 2.f, 3.f), top = make_float3(4.f, 8.f, 3.f);
        return build({bottom, top, make_float3(2.f, 2.f, 3.f),
                      bottom, make_float3(6.f, 2.f, z), top}, previous);
    };
    const auto flat = joint(3.f, nullptr);
    const auto folded = joint(2.f, &flat);
    const auto seam = probe(flat, {make_ray(make_float3(3.9f, 4.f, 4.f), -up),
                                   make_ray(make_float3(4.1f, 4.f, 4.f), -up)});
    require(seam.hits[0].prim_id == 0 && seam.hits[1].prim_id == 1 &&
                std::abs(seam.hits[1].bary.y - .05f) < 1.e-5f,
            "noncompact chart clamping pinned a moving point to the wrong edge");
    // The right sheet slopes down after the pose change. Its extended
    // footprint passes just above the emitting point on the left sheet.
    auto outgoing = make_ray(make_float3(3.975f, 4.f, 3.f), up);
    outgoing.org_min.w = .0001f;
    outgoing.dir_max.w = .025f;
    require(probe(folded, {outgoing}).hits.front().is_miss(),
            "a folded neighbor cast a spurious contact shadow");
}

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
        require(work.commands.empty() && work.field_bytes == 128u * 128u * 128u &&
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
        make_ray(make_float3(1.02415f, .25f, 3.f), down),
        make_ray(make_float3(-215.f, -2.75f, 3.f), make_float3(25.25f, 3.f, -2.f)),
        make_ray(make_float3(-164.5f, 3.25f, 3.f), make_float3(-25.25f, -3.f, -2.f))};
    const auto c = trace(original, probes, false);
    require(c.hits[0].inst_id == 131 && c.hits[1].inst_id == 133,
            "coarse dynamic masks lost a boundary instance");
    require(c.hits[2].inst_id == 131 && c.hits[3].inst_id == 131 &&
                std::abs(c.distances[2] - 1.f) < 1.e-4f && std::abs(c.distances[3] - 1.f) < 1.e-4f,
            "segmented slab masks dropped a diagonal ray");

    // Exercise an in-flight camera and the exterior with a detached static
    // instance. Reordering alone must never invalidate a resident field.
    auto far_transform = identity;
    far_transform[3].x = 80.f;
    auto behind = identity;
    behind[3].z = -1.f;
    auto baked = upload(test::software_scene(meshes[0], std::array{identity, behind, far_transform}), meshes);
    roll(baked, make_float3(0.f), -1);
    // A new view on the same snapped origins must not rebuild a field.
    roll(baked, make_float3(0.f), 0, 2);
    roll(baked, make_float3(80.f, 0.f, 0.f), -1, 1);
    std::vector<HardwareExecutor::Command> jobs;
    auto detached = detail::detach_static_instances(baked, std::array{0u}, jobs);
    auto reordered = detail::combine_dynamic(detached, {}, jobs, std::array{InvalidUI32, 7u, 3u});
    HardwareExecutor gpu;
    for (auto &job : jobs) gpu << std::move(job);
    gpu.commit().wait();
    const std::vector<Ray> views{rays[0], make_ray(make_float3(80.25f, .25f, 3.f), down)};
    for (auto view : {0u, 1u}) {
        const auto origin = make_float3(80.f * float(view), 0.f, 0.f);
        roll(reordered, origin, 0, view);
        auto restored = trace(reordered, views, false);
        require(restored.hits[0].inst_id == 7 && restored.hits[1].inst_id == 3,
                "detached slot hid the next surface or remapped the exterior incorrectly");
        roll(baked, origin, 0, view);
        auto prior = trace(baked, views, false);
        require(prior.hits[0].inst_id == 0 && prior.hits[1].inst_id == 2,
                "a new background mutated a previously published scene");
    }

    // Both sides of a fork can scroll independently. Exercise a ring
    // wrap and a disjoint move before returning to the original views.
    for (auto x : {-5.f, 81.f, 0.f}) {
        roll(baked, make_float3(x, 0.f, 0.f), -1);
        roll(reordered, make_float3(-x, 0.f, 0.f), -1);
        require(trace(baked, views, false).hits[0].inst_id == 0 &&
                trace(reordered, views, false).hits[0].inst_id == 7,
                "independent clipmap rolls modified a shared snapshot");
    }

    for (auto alternate : {false, true}) {
        const auto &snapshot = alternate ? reordered : baked;
        roll(snapshot, make_float3(0.f), 0, 2);
        require(trace(snapshot, views, false).hits[0].inst_id == (alternate ? 7u : 0u),
                "scrolling one camera mutated another camera's pool");
        roll(snapshot, make_float3(80.f, 0.f, 0.f), 0, 2);
    }

    // Two independently indexed skinning outputs can share one local field.
    // Rebind the field with an odd number of background remap slots to
    // exercise unaligned ranges and renumbering without rebuilding a pose.
    test::Scene parts;
    const HardwareBuffer part_vertices(parts.vertices, test::storage);
    const HardwareBuffer first_ids(std::array{parts.triangles[0]}, test::storage);
    const HardwareBuffer last_ids(std::array{parts.triangles[1]}, test::storage);
    detail::DynamicGridSource source{part_vertices, first_ids, 6, 1, sizeof(float3), 0, sizeof(Triangle)};
    auto extra = source;
    extra.indices = last_ids;
    source.parts = std::span{&extra, 1};
    jobs.clear();
    auto pose = detail::build_dynamic_grids(jobs, std::span{&source, 1}).front();
    std::array ranges{detail::FieldRange{1, 12}, detail::FieldRange{2, 5}};
    const detail::DynamicInstance actor{pose, 12u, identity, ranges};
    auto grouped = detail::combine_dynamic(Accel{}, std::span{&actor, 1}, jobs, std::array{0u});
    ranges[0].instance = 25;
    ranges[1].instance = 31;
    auto renumbered = detail::combine_dynamic(Accel{}, std::span{&actor, 1}, jobs);
    for (auto &job : jobs) gpu << std::move(job);
    gpu.commit().wait();
    const std::vector<Ray> part_rays{rays[0], make_ray(make_float3(2.25f, .375f, 3.f), down)};
    auto joined = trace(grouped, part_rays, false);
    auto changed = trace(renumbered, part_rays, false);
    require(joined.hits[0].inst_id == 12 && joined.hits[1].inst_id == 5 &&
            changed.hits[0].inst_id == 25 && changed.hits[1].inst_id == 31 &&
            joined.hits[1].prim_id == 0 && std::abs(joined.hits[1].bary.x - .5f) < 1e-5f,
            "an assembled pose lost a part, a local face index or an immutable remap");

    // A voxel centered on the diagonal has a deterministic first owner.
    // Positions on either side must still resolve to different charts.
    const HardwareBuffer quad(std::array{make_float3(0.f), make_float3(1.f, 0.f, 0.f),
        make_float3(1.f, 1.f, 0.f), make_float3(0.f, 1.f, 0.f)}, test::storage);
    const HardwareBuffer split(std::array{Triangle{0, 1, 2}, Triangle{0, 2, 3}}, test::storage);
    jobs.clear();
    auto plane = detail::build_dynamic_grid(jobs, quad, split, 4, 2, sizeof(float3), 0, sizeof(Triangle));
    const detail::DynamicInstance panel{plane, 19u, identity};
    auto sheet = detail::combine_dynamic(Accel{}, std::span{&panel, 1}, jobs);
    for (auto &job : jobs) gpu << std::move(job);
    gpu.commit().wait();
    const auto seam = trace(sheet, {make_ray(make_float3(.51047619f, .53714286f, 1.f), down),
                                    make_ray(make_float3(.53714286f, .51047619f, 1.f), down),
                                    make_ray(make_float3(1.01f, .5f, 1.f), down)}, false);
    require(seam.hits[0].prim_id == 1 && seam.hits[1].prim_id == 0 && seam.hits[2].is_miss(),
            "local surface reconstruction cracked a seam or dilated an emitter");

    // A remote island coarsens the grid. The column through the first
    // emitter now has a single sample whose center falls outside the face.
    const HardwareBuffer islands(std::array{make_float3(-1.f, -1.f, 0.f), make_float3(1.f, -1.f, 0.f),
        make_float3(0.f, 1.f, 0.f), make_float3(35.f, 2.f, 0.f), make_float3(35.5f, 2.f, 0.f),
        make_float3(35.f, 2.5f, 0.f)}, test::storage);
    const HardwareBuffer island_ids(std::array{Triangle{0, 1, 2}, Triangle{3, 4, 5}}, test::storage);
    jobs.clear();
    auto islands_grid = detail::build_dynamic_grid(jobs, islands, island_ids, 6, 2, sizeof(float3), 0, sizeof(Triangle));
    const detail::DynamicInstance light{islands_grid, 21u, identity};
    auto lights = detail::combine_dynamic(Accel{}, std::span{&light, 1}, jobs);
    for (auto &job : jobs) gpu << std::move(job);
    gpu.commit().wait();
    const auto projected = trace(lights, {make_ray(make_float3(0.f, 0.f, 4.f), down),
                                         make_ray(make_float3(0.f, 0.f, -4.f), -down)}, false);
    for (auto i : {0u, 1u}) {
        const auto &hit = projected.hits[i];
        require(hit.inst_id == 21 && hit.prim_id == 0 && std::abs(projected.distances[i] - 2.f) < 1e-5f &&
                std::abs(hit.bary.x - .25f) < 1e-5f && std::abs(hit.bary.y - .25f) < 1e-5f,
                "a single-sample column lost a small emitter or displaced its projected point");
    }

    // Same-cell duplicates, different widths in a batch, a short final
    // workgroup, and wide splats. Ties must keep the smallest ID.
    std::vector<float3> points{make_float3(0.f), make_float3(.08f, 0.f, 0.f),
                               make_float3(0.f, .08f, 0.f), make_float3(40.f, 0.f, 0.f),
                               make_float3(0.f, 40.f, 0.f)};
    std::vector<Triangle> faces(513, Triangle{0, 1, 2});
    faces.emplace_back(0, 3, 4);
    const HardwareBuffer xyz(points, test::storage), ids(faces, test::storage);
    jobs.clear();
    std::vector<detail::DynamicGridSource> sources;
    for (auto count : {514u, 513u, 0u, 1u, 514u})
        sources.push_back({xyz, ids, 5, count, sizeof(float3), 0, sizeof(Triangle)});
    // Cross the 256-row split with a second command whose first job has a
    // different triangle count. Its argument table must restart at row zero.
    const auto tiny = sources[3];
    sources.insert(sources.end(), 256u, tiny);
    sources.back().triangle_count = 64u;
    // Parts of one actor can fall in different buckets and on opposite
    // sides of the batch split. They occupy disjoint ranges in one buffer.
    for (auto i : {0u, 1u, 3u, 5u, uint(sources.size() - 1u)}) sources[i].owner = &xyz;
    sources[4].owner = &ids;
    auto grids = detail::build_dynamic_grids(jobs, sources);
    require(grids.size() == sources.size() && !grids[2].data, "empty grid changed batch ordering");
    require(grids[0].data == grids.back().data && grids[1].data == grids[3].data &&
            grids[0].data != grids[4].data && grids.back().byte_offset > grids[3].byte_offset &&
            grids[3].byte_offset > grids[1].byte_offset && grids[1].byte_offset != 0,
            "actor-local grid packing or snapshot isolation failed");
    std::vector<detail::DynamicInstance> actors{{grids[0], 8u, identity}, {grids[4], 4u, identity},
                                                {grids[1], 6u, far_transform}, {grids[3], 9u, behind}};
    auto last = identity;
    last[3].x = 160.f;
    actors.push_back({grids.back(), 12u, last});
    for (uint j = 0; j < 5; ++j) actors.push_back({grids[5], 13u + j, behind});
    auto precise = detail::combine_dynamic(Accel{}, actors, jobs);
    for (auto &job : jobs) gpu << std::move(job);
    gpu.commit().wait();
    const auto dense = trace(precise, {make_ray(make_float3(.02f, .02f, 2.f), down),
                                       make_ray(make_float3(80.02f, .02f, 2.f), down),
                                       make_ray(make_float3(6.f, 8.f, 2.f), down),
                                       make_ray(make_float3(160.02f, .02f, 2.f), down)}, false);
    require(dense.hits[0].inst_id == 4 && dense.hits[0].prim_id == 0 &&
            dense.hits[1].inst_id == 6 && dense.hits[1].prim_id == 0 &&
            dense.hits[2].inst_id == 4 && dense.hits[2].prim_id == 513 &&
            dense.hits[3].inst_id == 12 && dense.hits[3].prim_id == 0,
            "a narrow or wide splat changed the winning surface");

    // A shifted surface exposes a stationary duplicate. Include an
    // unchanged wide splat, two input meshes and a word boundary in the
    // changed mask. Compare directory, all samples and all surface rows.
    auto build_pose = [&](float shift, const detail::DynamicGrid *previous, bool widespread) {
        std::vector<float3> positions;
        std::vector<Triangle> indices;
        for (uint i = 0; i < 513; ++i) {
            const auto p = i == 32 ? 0u : i;
            auto base = make_float3((float(p % 20u) - 10.f) / 14.f, (float(p / 20u) - 13.f) / 16.f, 0.f);
            if (i == 0 || i == 31 || i == 280 || (widespread && i != 32)) base.z += shift;
            if (i == 512) base = make_float3(-.9f, -.9f, -.02f);
            const auto edge = i == 512 ? 1.8f : .055f;
            positions.push_back(base);
            positions.push_back(base + make_float3(edge, 0.f, 0.f));
            positions.push_back(base + make_float3(0.f, edge, 0.f));
            indices.emplace_back(3*i, 3*i+1, 3*i+2);
        }
        const HardwareBuffer input(positions, test::storage);
        const HardwareBuffer head(std::span{indices}.first(257), test::storage);
        const HardwareBuffer tail(std::span{indices}.subspan(257), test::storage);
        auto src = detail::DynamicGridSource{input, head, 1539u, 257u, sizeof(float3), 0, sizeof(Triangle)};
        auto second = src;
        second.indices = tail;
        second.triangle_count = 256u;
        src.parts = std::span{&second, 1};
        detail::PoseGridUpdate update{true, {-1.f,-1.f,-1.f}, {1.f,1.f,1.f}};
        std::array<uint32_t, 17> mask{};
        if (previous) {
            if (widespread) mask.fill(~0u);
            else for (uint i : {0u, 31u, 280u}) mask[i >> 5u] |= 1u << (i & 31u);
            update.previous = previous;
            update.changed = mask;
        }
        jobs.clear();
        auto result = detail::update_pose_grids(jobs, std::span{&src, 1}, std::span{&update, 1}).front();
        for (auto &job : jobs) gpu << std::move(job);
        gpu.commit().wait();
        return result;
    };
    auto read_pose = [&](const detail::DynamicGrid &grid) {
        const auto bytes = grid.data.getElementCount();
        HardwareBuffer staging(bytes, 1, test::storage);
        gpu << grid.data.copyTo(staging);
        gpu.commit().wait();
        std::vector<uint32_t> words(bytes / 4);
        require(staging.copyToData(words), "local grid readback failed");
        return words;
    };
    // Four sheets, two complete groups and a one-face tail. The first
    // 128 faces cover more than 256 distinct cells, so the group table
    // must spill without losing the secondary sample. Split the exact
    // same ordered faces into short parts to force direct device writes.
    {
        constexpr uint count = 257u;
        std::vector<float3> vertices;
        std::vector<Triangle> indices;
        for (uint i = 0; i < count; ++i) {
            const uint p = i % 64u;
            auto base = make_float3(2.f + 3.f * (p % 8u), 2.f + 3.f * (p / 8u), 3.f + .125f * ((i / 64u) % 4u));
            // Exactly 96 and 105 candidate cells, with a one-unit lattice.
            if (i == 254u || i == 255u) base = make_float3(1.f, 1.f, 3.f);
            vertices.push_back(base);
            vertices.push_back(base + make_float3(i == 254u ? 1.f : i == 255u ? 2.f : .5f, 0.f, 0.f));
            vertices.push_back(base + make_float3(0.f, i == 254u ? 5.f : i == 255u ? 4.f : .5f, 0.f));
            indices.emplace_back(3u*i, 3u*i+1u, 3u*i+2u);
        }
        const HardwareBuffer input(vertices, test::storage);
        auto build = [&](uint chunk) {
            std::vector<detail::DynamicGridSource> pieces;
            for (uint i = 0; i < count; i += chunk) {
                const uint n = std::min(chunk, count - i);
                const HardwareBuffer ids(std::span{indices}.subspan(i, n), test::storage);
                pieces.push_back({input, ids, count * 3u, n, sizeof(float3), 0, sizeof(Triangle)});
            }
            pieces.front().parts = std::span{pieces}.subspan(1);
            const detail::PoseGridUpdate update{true, {0.f, 0.f, 0.f}, {29.f, 29.f, 8.f}};
            jobs.clear();
            auto grid = detail::update_pose_grids(jobs, std::span{pieces}.first(1), std::span{&update, 1}).front();
            for (auto &job : jobs) gpu << std::move(job);
            gpu.commit().wait();
            return read_pose(grid);
        };
        const auto grouped = build(count), direct = build(64u);
        const auto end = grouped[7] + 13u * count;
        require(grouped[14] == 1u && grouped[12] < grouped[7] && end <= grouped.size() && end <= direct.size() &&
                std::any_of(grouped.begin() + grouped[12], grouped.begin() + grouped[7], [](uint x) { return x != 0u; }) &&
                std::equal(grouped.begin(), grouped.begin() + end, direct.begin()),
                "grouped splats changed wide-face assignment or the two-layer grid");
    }
    auto still = build_pose(0.f, nullptr, false);
    auto original_pose = read_pose(still);
    for (bool widespread : {false, true}) {
        auto changed = build_pose(.45f, &still, widespread);
        const auto partial = read_pose(changed);
        const auto all = read_pose(build_pose(.45f, nullptr, widespread));
        require(partial[15] != 0u && partial[7] == all[7] && all[7] + 13u * 513u <= all.size(),
                "no dirty pages or invalid field layout");
        // Inspect the entire directory, all addressable pages (including
        // empty ones), the charts and the previous-pose ranges. The bitmap,
        // unused capacity after the fitted volume and wide queue are scratch.
        const uint flags = 16u + 32u * 32u * 32u / 64u;
        const uint start = flags + 16u;
        require(partial[13] == start && all[13] == start, "incorrect local page base");
        uint bricks = 1u;
        for (uint axis = 4u; axis <= 6u; ++axis) {
            require(all[axis] >= 3u && all[axis] <= 32u, "bad pose dimensions");
            bricks *= (all[axis] + 3u) / 4u;
        }
        const uint layers = start + 32u * 32u * 32u / 2u;
        require(partial[12] == layers && all[12] == layers && start + 64u * bricks <= layers &&
                layers + 16u * bricks <= all[7] && (partial[15] * 4u > bricks) == widespread,
                "incorrect partial / full update selection");
        for (uint i = 0u; i < flags - 16u; ++i)
            require(!partial[16u+i] || (i < bricks && (partial[16u+i] & 0x7fffffffu) == start + i * 64u),
                    "pose directory points outside the fitted field");
        require(std::equal(partial.begin(), partial.begin() + 14, all.begin()) &&
                std::equal(partial.begin() + 16, partial.begin() + flags, all.begin() + 16),
                "dirty page layout differs from a full pose build");
        require(std::equal(partial.begin() + start, partial.begin() + start + bricks * 64u, all.begin() + start),
                "dirty page samples differ from a full pose build");
        require(std::equal(partial.begin() + layers, partial.begin() + layers + bricks * 16u, all.begin() + layers),
                "dirty page secondary samples differ from a full pose build");
        require(std::equal(partial.begin() + all[7], partial.begin() + all[7] + 13u * 513u, all.begin() + all[7]),
                "dirty page charts or ranges differ from a full pose build");
        require(original_pose == read_pose(still), "a pose update mutated a published snapshot");
    }

    // The two sides of a moving shell share one pose, one voxel and two
    // material ranges. Stepping past either rejected hit must reveal the
    // other side even though the signed field is positive outside both.
    const HardwareBuffer shell_indices(std::array{Triangle{0, 2, 1}, Triangle{3, 4, 5}}, test::storage);
    auto build_shell = [&](float gap, const detail::DynamicGrid *previous) {
        const HardwareBuffer positions(std::array{
            make_float3(0.f), make_float3(.5f, 0.f, 0.f), make_float3(0.f, .5f, 0.f),
            make_float3(0.f, 0.f, gap), make_float3(.5f, 0.f, gap), make_float3(0.f, .5f, gap)}, test::storage);
        detail::DynamicGridSource src{positions, shell_indices, 6u, 2u, sizeof(float3), 0, sizeof(Triangle)};
        detail::PoseGridUpdate update{true, {0.f, 0.f, 0.f}, {1.f, 1.f, .25f}};
        const std::array<uint32_t, 1> changed_faces{2u};
        if (previous) {
            update.previous = previous;
            update.changed = changed_faces;
        }
        jobs.clear();
        auto grid = detail::update_pose_grids(jobs, std::span{&src, 1}, std::span{&update, 1}).front();
        for (auto &job : jobs) gpu << std::move(job);
        gpu.commit().wait();
        return grid;
    };
    auto check_shell = [&](const detail::DynamicGrid &grid, float gap) {
        const std::array sides{detail::FieldRange{1, 23}, detail::FieldRange{2, 31}};
        const detail::DynamicInstance shell{grid, 23u, identity, sides};
        jobs.clear();
        auto scene = detail::combine_dynamic(Accel{}, std::span{&shell, 1}, jobs);
        for (auto &job : jobs) gpu << std::move(job);
        gpu.commit().wait();
        std::vector<Ray> tests{make_ray(make_float3(.125f, .125f, 1.f), down),
                               make_ray(make_float3(.125f, .125f, -1.f), -down)};
        // Only the upper material range (31) has a cutout. The lower
        // range (23) must win even though both map to local primitive zero.
        detail::AlphaCoverage coverage;
        const auto probe = coverage_probe(scene, coverage);
        mask_faces(coverage, 31u, {0u});
        auto clipped = tests.front();
        clipped.dir_max.w = .5f - .25f * gap;
        const auto masked = probe({tests.front(), tests.back(), clipped});
        for (uint i = 0; i < 2u; ++i)
            require(masked.hits[i].inst_id == 23u && masked.hits[i].prim_id == 0u &&
                        std::abs(masked.distances[i] - .5f) < 1.e-5f,
                    "local cutout lost the unmasked material range");
        require(masked.hits[2].is_miss(), "local cutout crossed the visibility endpoint");
        for (uint pass = 0u; pass < 2u; ++pass) {
            const auto result = trace(scene, tests, false);
            for (uint i = 0u; i < tests.size(); ++i) {
                const bool upper = i == pass;
                const float expected = .5f + (upper ? (i ? .5f : -.5f) * gap : 0.f);
                require(result.hits[i].inst_id == (upper ? 31u : 23u) && result.hits[i].prim_id == 0u &&
                        std::abs(result.distances[i] - expected) < 1.e-5f,
                        "local shell lost a layer, distance or submesh on alpha retry");
                tests[i].org_min.w = std::nextafter(result.distances[i], ray_t_max);
            }
        }
        for (const auto &hit : trace(scene, tests, false).hits)
            require(hit.is_miss(), "local shell duplicated a rejected layer");
    };
    const auto thin = build_shell(.003125f, nullptr);
    const auto shifted = build_shell(.009375f, &thin);
    check_shell(shifted, .009375f);
    check_shell(thin, .003125f);
    check_local_ownership();
}

void check_split_shell(float cell) {
    // The two outward extremes have the same orientation. The ordinary
    // pair therefore cannot grant a short guard on its own. The octant
    // supplies the reversed middle sheet, close only to the small top.
    const auto p = cell * make_float3(-7.5f, -7.5f, .0625f);
    std::vector<float3> points{
        p + cell * make_float3(-.25f, -.25f, 0.f),
        p + cell * make_float3(1.25f, -.25f, 0.f),
        p + cell * make_float3(-.25f, 1.25f, 0.f)};
    for (float z : {0.f, -.5f * cell}) {
        points.push_back(make_float3(-3.f, -3.f, z));
        points.push_back(make_float3(3.f, -3.f, z));
        points.push_back(make_float3(-3.f, 3.f, z));
    }
    const std::array faces{Triangle{0, 1, 2}, Triangle{3, 5, 4}, Triangle{6, 7, 8}};
    const std::vector<SoftwareMeshData> meshes{build_software_mesh(points, faces)};
    const auto scene = upload(test::software_scene(meshes[0], std::array{make_float4x4(1.f)}), meshes);
    roll(scene, make_float3(0.f), -1);
    auto cast = [&](float z, float dir, float end, float x = -7.4375f) {
        return make_ray(cell * make_float3(x, -7.4375f, z), make_float3(0.f, 0.f, dir), cell * end);
    };
    const std::vector<Ray> rays{
        cast(.109375f, -1.f, .1171875f), cast(-.046875f, 1.f, .1171875f),
        cast(-.5625f, 1.f, .1171875f), cast(-.6875f, 1.f, .25f),
        cast(.5f, -1.f, .46875f, -7.96875f), cast(.5f, -1.f, .46875f),
        cast(.109375f, -1.f, .03125f)};
    const auto result = trace(scene, rays, false);
    auto expect = [&](const Results &r, uint i, uint face, float t) {
        require(r.hits[i].inst_id == 0u && r.hits[i].prim_id == face &&
                    std::abs(r.distances[i] - t * cell) < .002f * cell,
                "split shell changed owner or crossing distance");
    };
    expect(result, 0, 0, .046875f);
    expect(result, 1, 1, .046875f);
    require(result.hits[2].is_miss(), "short shell guard leaked to the unpaired bottom");
    expect(result, 3, 2, .1875f);
    // The bottom chart's interior proof must not cover a point just
    // outside the top patch. Results::read checks opaque visibility too.
    require(result.hits[4].is_miss(), "a secondary proof escaped its footprint");
    expect(result, 5, 0, .4375f);
    require(result.hits[6].is_miss(), "split shell exceeded the shadow endpoint");

    detail::AlphaCoverage coverage;
    const auto masked = coverage_probe(scene, coverage);
    mask_faces(coverage, 0u, {0u, 1u, 1u});
    const auto through_top = masked(rays);
    expect(through_top, 0, 1, .109375f);
    require(through_top.hits[5].is_miss(), "alpha retry passed a clipped split shell");
    mask_faces(coverage, 0u, {1u, 0u, 1u});
    expect(masked(rays), 1, 0, .109375f);
}

void check_surface() {
    const auto identity = make_float4x4(1.f);
    test::Scene fixture;
    // Opposite sides of a shared diagonal, entirely in negative world space.
    const auto corner = make_float3(-5.875f, -4.25f, -3.375f);
    const auto x = make_float3(2.f, 0.f, 0.f), y = make_float3(0.f, 2.f, 0.f);
    fixture.vertices = {corner, corner + x, corner + y, corner + x + y, corner + y, corner + x};
    std::vector<SoftwareMeshData> meshes{build_software_mesh(fixture.vertices, fixture.triangles)};
    auto behind = identity;
    behind[3].z = -.125f;
    auto scene = upload(test::software_scene(meshes[0], std::array{identity, behind}), meshes);
    roll(scene, make_float3(0.f), -1);
    const auto reuse = detail::update_clipmap_view(scene, make_float3(80.f, -40.f, 70.f), 12);
    const auto cells = detail::software_sdf_resolution();
    require(reuse.commands.empty() && reuse.field_bytes == cells * cells * cells,
            "a compact scene should use one persistent world-space field");
    const auto down = make_float3(0.f, 0.f, -2.f);
    const auto origin = corner + make_float3(.371f, .823f, 1.f);
    std::vector<Ray> rays{make_ray(origin, down), make_ray(origin + .001f * x, down),
                          make_ray(corner + make_float3(1.7f, 1.25f, 1.f), down),
                          make_ray(corner + make_float3(1.f, 1.f, 1.f), down),
                          make_ray(origin, down, .4999f), make_ray(origin, down, .5001f),
                          make_ray(origin + .5001f * down, down, .03f),
                          make_ray(origin + .4999f * down, x, .25f)};
    // A finite interval may lie entirely behind the origin. Its first
    // crossing and the next representable parameter are still ordered by t.
    auto backward = make_ray(origin + down, down, -.45f);
    backward.org_min.w = -.75f;
    rays.push_back(backward);
    auto first = trace(scene, rays, false);
    require(first.hits.back().inst_id == 0 && std::abs(first.distances.back() + .5f) < 5.e-5f,
            "negative ray interval was clipped at zero");
    rays.back().org_min.w = std::nextafter(first.distances.back(), ray_t_max);
    rays.back().dir_max.w = -.375f;
    for (uint i = 0; i < 4; ++i) {
        auto hit = first.hits[i];
        require(hit.inst_id == 0 && hit.prim_id <= 1 && std::abs(first.distances[i] - .5f) < 5.e-5f,
                "lost a surface or changed world t");
        auto v = fixture.vertices.data() + 3 * hit.prim_id;
        const auto p = v[0] * hit.bary.x + v[1] * hit.bary.y + v[2] * (1.f - hit.bary.x - hit.bary.y);
        require(length(p - rays[i].at(.5f)) < 1.e-4f, "material coordinates snapped to a voxel center");
        rays[i].org_min.w = std::nextafter(first.distances[i], ray_t_max);
    }
    require(first.hits[4].is_miss() && first.hits[5].inst_id == 0 &&
                first.hits[6].is_miss() && first.hits[7].is_miss(), "finite visibility or self-hit failure");
    auto second = trace(scene, rays, false);
    require(second.hits.back().inst_id == 1 && std::abs(second.distances.back() + .4375f) < 5.e-5f,
            "transparent retry failed on negative t");
    for (uint i = 0; i < 4; ++i)
        require(second.hits[i].inst_id == 1 && std::abs(second.distances[i] - .5625f) < 5.e-5f,
                "transparent retry did not reach the next sheet");

    // Three independent surfaces within one voxel. Vary the launch phase
    // and trace from both sides. Deleting the exposed surface should reveal
    // the middle one without changing a dispatch still using the old scene.
    const auto dx = make_float3(6.f, 0.f, 0.f), dy = make_float3(0.f, 6.f, 0.f);
    const auto minimum = make_float3(-3.f, -3.f, 0.f);
    fixture.vertices = {minimum, minimum + dx, minimum + dy, minimum + dx + dy, minimum + dy, minimum + dx};
    meshes[0] = build_software_mesh(fixture.vertices, fixture.triangles);
    const float voxel = 6.f / float(cells - 8u);
    auto front = identity, rear = identity;
    front[3].z = .3125f * voxel;
    rear[3].z = -.375f * voxel;
    auto stack = upload(test::software_scene(meshes[0], std::array{front, identity, rear}), meshes);
    roll(stack, make_float3(0.f), -1);
    std::vector<Ray> through;
    for (uint i = 0; i < 16; ++i) {
        float offset = voxel * (7.f + float(i) / 16.f);
        auto p = make_float3(-1.25f, -.63f, offset);
        through.push_back(make_ray(p, make_float3(.0625f, 0.f, -1.f)));
        p.z = -offset;
        through.push_back(make_ray(p, make_float3(0.f, .0625f, 1.f)));
    }
    std::vector<HardwareExecutor::Command> edits;
    auto hidden = detail::detach_static_instances(stack, std::array{0u}, edits);
    HardwareExecutor gpu;
    for (auto &edit : edits) gpu << std::move(edit);
    gpu.commit().wait();
    const auto uncovered = trace(hidden, through, false);
    const auto original = trace(stack, through, false);
    for (uint i = 0; i < through.size(); ++i) {
        const bool reverse = (i & 1u) != 0u;
        require(original.hits[i].inst_id == (reverse ? 2u : 0u), "lost exposed surface of a thin stack");
        require(uncovered.hits[i].inst_id == (reverse ? 2u : 1u), "removal did not expose hidden layer");
    }

    if (detail::software_clipmap_enabled()) {
        check_split_shell(voxel);
        // At x=.125 the four slanted charts cross z=-.1875, behind the
        // horizontal surface at z=-.0625 (all units in cells). Around
        // x=.5, z=.5 the slanted charts fill all four sample slots. The
        // earlier horizontal root only appears in the next brick, in the
        // overlap of two successive sampling intervals.
        auto horizontal = identity, slope = identity;
        horizontal[3].z = -.0625f * voxel;
        slope[0].x = 1.f / 3.f;
        slope[0].z = 2.f / 3.f;
        slope[3].z = -.4375f * voxel;
        const auto overlap = upload(test::software_scene(meshes[0],
            std::array{horizontal, slope, slope, slope, slope}), meshes);
        roll(overlap, make_float3(0.f), -1);
        std::vector<Ray> crossing;
        for (float z : {1.5f, 1.5625f}) {
            auto p = voxel * make_float3(.125f, -6.5f, z);
            crossing.push_back(make_ray(p, down, (z + .25f) * voxel * .5f));
            crossing.push_back(make_ray(p, down, (z + .125f) * voxel * .5f));
        }
        const auto ordered = trace(overlap, crossing, false);
        detail::AlphaCoverage cutout;
        const auto through_hole = coverage_probe(overlap, cutout);
        mask_faces(cutout, 0u, {0u, 0u});
        const auto filtered = through_hole(crossing);
        for (uint i = 0; i < crossing.size(); ++i) {
            const float z = crossing[i].org_min.z;
            require(ordered.hits[i].inst_id == 0u &&
                        std::abs(2.f * ordered.distances[i] - z - .0625f * voxel) < .002f * voxel,
                    "overlapping packets returned the later root first");
            if (i & 1u)
                require(filtered.hits[i].is_miss(), "filtered shadow passed a clipped endpoint");
            else
                require(filtered.hits[i].inst_id > 0u && filtered.hits[i].inst_id <= 4u &&
                            std::abs(2.f * filtered.distances[i] - z - .1875f * voxel) < .01f * voxel,
                        "alpha retry lost the overlapping packet's second surface");
        }

        // Four parallel sheets compete for the same narrow-band samples.
        // The exposed pair alone cannot answer either of these short rays.
        auto upper = identity, lower = identity;
        upper[3].z = .0625f * voxel;
        lower[3].z = -.0625f * voxel;
        const auto layers = upload(test::software_scene(meshes[0], std::array{front, upper, lower, rear}), meshes);
        roll(layers, make_float3(0.f), -1);
        std::vector<Ray> interior;
        for (uint i = 0; i < 16; ++i) {
            for (float side : {1.f, -1.f}) {
                const auto p = voxel * make_float3(float(i % 4u) - 7.5f, float(i / 4u) - 7.5f, .75f * side);
                auto ray = make_ray(p, make_float3(0.f, 0.f, -side), .75f * voxel);
                ray.org_min.w = .60f * voxel;
                interior.push_back(ray);
            }
        }
        std::vector<HardwareExecutor::Command> changes;
        const auto hollow = detail::detach_static_instances(layers, std::array{1u, 2u}, changes);
        for (auto &change : changes) gpu << std::move(change);
        gpu.commit().wait();
        for (const auto &hit : trace(hollow, interior, false).hits)
            require(hit.is_miss(), "detached interior sheet still occludes a short segment");
        const auto retained = trace(layers, interior, false);
        std::array<uint, 2> covered{};
        for (uint i = 0; i < interior.size(); ++i) {
            const auto hit = retained.hits[i];
            if (hit.is_miss()) continue;
            const uint side = i & 1u;
            require(hit.inst_id == 1u + side, "wrong interior sheet in the preserved snapshot");
            ++covered[side];
        }
        // Sparse pages can limit the number of cells with extra layers.
        require(covered[0] && covered[1], "lost both-sided access to the interior of a thin stack");

        // Four overlapping strips fill the candidate list at x=1.5 cells.
        // A fifth, narrow strip covers only the right half of that cell.
        // Its chart must reach the child from the neighboring sample, but
        // must not fill the gap or survive detachment in a cached child.
        auto strip = [&](float center, float width) {
            auto transform = identity;
            transform[0].x = width * voxel / 6.f;
            transform[1].y = 4.f * voxel / 6.f;
            transform[3].x = center * voxel;
            transform[3].y = -6.f * voxel;
            return transform;
        };
        auto anchor = identity;
        anchor[3].z = -2.f; // Keep the same world-space grid and cell width.
        auto cast_strip = [&](float x) {
            return make_ray(voxel * make_float3(x, -6.5f, 1.f), make_float3(0.f, 0.f, -1.f), 1.25f * voxel);
        };
        // Repeat at both X faces. At x=0, the chart must
        // also cross the wrap from the last ring slot to the first.
        for (const auto [edge, sign] : {std::pair{2.f, 1.f}, std::pair{0.f, 1.f}, std::pair{4.f, -1.f}}) {
            const auto left = strip(edge - sign * .75f, .75f), right = strip(edge + sign * .25f, .875f);
            const auto rods = upload(test::software_scene(meshes[0],
                std::array{anchor, left, left, left, left, right}), meshes);
            roll(rods, make_float3(0.f), -1);
            const std::vector<Ray> samples{cast_strip(edge - sign * .0625f), cast_strip(edge - sign * .28125f)};
            changes.clear();
            const auto removed = detail::detach_static_instances(rods, std::array{5u}, changes);
            for (auto &change : changes) gpu << std::move(change);
            gpu.commit().wait();
            const auto narrow = trace(rods, samples, false);
            require(narrow.hits[0].inst_id == 5u && narrow.hits[1].is_miss(),
                    "a subcell lost the thin strip or widened it into the gap");
            require(trace(removed, samples, false).hits[0].is_miss(),
                    "a detached strip still occludes a subcell");
        }

        // Opposite sides of one thin shell, split along a shared diagonal.
        // Both interfaces are inside the ordinary 1/8-cell self-hit guard.
        const auto half = make_float3(0.f, 0.f, voxel / 32.f);
        std::vector<float3> corners;
        for (auto z : {half, -half})
            for (auto point : {minimum, minimum + dx, minimum + dy, minimum + dx + dy})
                corners.push_back(point + z);
        const std::vector<Triangle> walls{{0u, 1u, 2u}, {3u, 2u, 1u}, {4u, 6u, 5u}, {7u, 5u, 6u}};
        meshes[0] = build_software_mesh(corners, walls);
        const auto shell = upload(test::software_scene(meshes[0], std::array{identity}), meshes);
        roll(shell, make_float3(0.f), -1);
        std::vector<Ray> near_rays, spawned;
        for (float u : {-1.f, -.008f * voxel, .008f * voxel, 1.f}) {
            for (float side : {1.f, -1.f}) {
                const auto p = make_float3(u, 0.f, 0.f);
                const auto dir = make_float3(.125f, -.125f, -2.f * side);
                near_rays.push_back(make_ray(p + half * (2.f * side), dir, voxel / 16.f));
                spawned.push_back(make_ray(p + half * side, dir, voxel / 16.f));
            }
        }
        // Mask the upper two charts. From above a short ray sees only
        // the hole, while a longer one must retain the lower wall's chart.
        detail::AlphaCoverage coverage;
        const auto probe = coverage_probe(shell, coverage);
        mask_faces(coverage, 0u, {0u, 0u, 1u, 1u});
        const auto masked = probe(near_rays);
        auto clipped = near_rays;
        for (auto &ray : clipped) ray.dir_max.w = voxel / 32.f;
        const auto short_hits = probe(clipped);
        for (uint i = 0; i < near_rays.size(); ++i) {
            const bool from_above = (i & 1u) == 0u;
            const float expected = (from_above ? 3.f : 1.f) * voxel / 64.f;
            require(masked.hits[i].inst_id == 0u && masked.hits[i].prim_id == (i < 4u ? 2u : 3u) &&
                        std::abs(masked.distances[i] - expected) < .001f * voxel &&
                        short_hits.hits[i].is_miss() == from_above,
                    "masked shell lost the lower chart or escaped the visibility endpoint");
        }
        for (uint pass = 0; pass < 2u; ++pass) {
            const auto result = trace(shell, near_rays, false);
            for (uint i = 0; i < near_rays.size(); ++i) {
                const uint wall = (i & 1u) ^ pass;
                const uint chart = i < 4u ? 0u : 1u;
                require(result.hits[i].inst_id == 0u && result.hits[i].prim_id == 2u * wall + chart &&
                            result.occluded[i] && std::abs(result.distances[i] - (1.f + 2.f * pass) * voxel / 64.f) < .001f * voxel,
                        "thin shell lost entry, exit or seam ownership");
                near_rays[i].org_min.w = std::nextafter(result.distances[i], ray_t_max);
            }
        }
        for (const auto &hit : trace(shell, near_rays, false).hits)
            require(hit.is_miss(), "thin shell repeated a rejected interface");
        const auto exits = trace(shell, spawned, false);
        for (uint i = 0; i < spawned.size(); ++i)
            require(exits.hits[i].inst_id == 0u && exits.hits[i].prim_id / 2u == 1u - (i & 1u) &&
                        std::abs(exits.distances[i] - voxel / 32.f) < .001f * voxel,
                    "a spawned ray should suppress its source wall but keep the exit");
    }

    // An overloaded bin is split between workgroups. The last
    // primitive owns the outer surface. The flanking patches set a six-unit span.
    if (cells == 128u) {
        std::vector<float3> points;
        std::vector<Triangle> faces;
        auto patch = [&](float x, float z, float width) {
            const auto first = uint(points.size());
            points.push_back(make_float3(x, 0.f, z));
            points.push_back(make_float3(x + width, 0.f, z));
            points.push_back(make_float3(x, width, z));
            faces.push_back({first, first + 1u, first + 2u});
        };
        for (uint i = 0; i < 1024u; ++i) {
            patch(-3.f, -.1f, .02f + float(i) * 1.e-6f);
            patch(2.96f, -.1f, .02f + float(i) * 1.e-6f);
        }
        for (uint i = 0; i < 8300u; ++i) patch(0.f, -.028f - float(i) * 1.e-6f, .065f);
        patch(0.f, .025f, .065f);
        meshes[0] = build_software_mesh(points, faces);
        const auto dense = upload(test::software_scene(meshes[0], std::array{identity}), meshes);
        roll(dense, make_float3(0.f), -1);
        const auto ray = make_ray(make_float3(.018f, .024f, 1.f), down);
        const auto result = trace(dense, std::vector{ray}, false);
        require(result.hits[0].inst_id == 0 && result.hits[0].prim_id == faces.size() - 1u &&
                    std::abs(result.distances[0] - .4875f) < 5.e-5f,
                "lost nearest sheet while merging a split bin");
    }

    // Consecutive bricks may sample the same tilted sheet at different
    // centers. Include the shared diagonal and both sides of brick edges.
    auto n = normalize(make_float3(.3711f, .3366f, .8634f));
    auto u = normalize(cross(make_float3(0.f, 1.f, 0.f), n)), v = cross(n, u);
    const auto center = make_float3(-.33f, .132f, -1.635f);
    const auto a = center - 2.25f * (u + v), b = center + 2.25f * (u - v);
    const auto c = center + 2.25f * (v - u), d = center + 2.25f * (u + v);
    fixture.vertices = {a, b, c, d, c, b};
    meshes[0] = build_software_mesh(fixture.vertices, fixture.triangles);
    auto offset = identity;
    offset[3] = make_float4(-.62f * n, 1.f);
    auto slanted = upload(test::software_scene(meshes[0], std::array{identity, offset}), meshes);
    roll(slanted, make_float3(0.f), -1);
    rays.clear();
    for (uint i = 0; i < 4096; ++i) {
        const float row = float(i >> 6) / 32.f - 1.f, column = float(i & 63u) / 32.f - 1.f;
        const auto point = center + row * u + column * v;
        const auto direction = column * .6f * u + row * .55f * v - (1.f + float(i % 19u) * .05f) * n;
        rays.push_back(make_ray(point - (.5f + float(i % 67u) * .032f) * direction, direction));
    }
    for (uint pass = 0u; pass < 2u; ++pass) {
        const auto result = trace(slanted, rays, false);
        for (uint i = 0; i < rays.size(); ++i) {
            const float t = result.distances[i];
            require(result.hits[i].inst_id == pass && result.occluded[i] == 1u && t >= rays[i].org_min.w,
                    "slanted sheet lost or rediscovered on alpha retry");
            rays[i].org_min.w = std::nextafter(t, ray_t_max);
        }
    }
    for (const auto &hit : trace(slanted, rays, false).hits)
        require(hit.is_miss(), "duplicate crossing of the last tilted sheet");
}

void check_coverage(TraceMode mode) {
    // A cutout in front of an opaque sheet. Both use the same material and
    // chart directory. Vary the ray extent so visibility cannot pass by
    // accepting the first geometric surface behind the hole.
    test::Scene fixture;
    for (size_t i = 0; i < 3; ++i)
        fixture.vertices[i + 3] = fixture.vertices[i] + make_float3(0.f, 0.f, 1.f);
    const HardwareBuffer vertices(fixture.vertices, test::storage), faces(fixture.triangles, test::storage);
    HardwareExecutor gpu;
    Accel scene;
    if (mode == TraceMode::Auto) {
        std::vector<SoftwareMeshData> meshes{build_software_mesh(fixture.vertices, fixture.triangles)};
        const std::array identity{make_float4x4(1.f)};
        scene = upload(test::software_scene(meshes.front(), identity), meshes);
    } else {
        test::NativeAS blas, tlas;
        gpu << blas.build(vertices, faces, test::triangle_range(6, 2));
        const std::vector<test::NativeTrace::Instance> instances{{blas, ktm::fmat4x4::from_eye(), 0u}};
        gpu << tlas.build(instances, true);
        gpu.commit().wait();
        scene = Accel{tlas};
    }

    detail::AlphaCoverage coverage;
    const auto probe = coverage_probe(scene, coverage, mode);
    const auto direction = make_float3(0.f, 0.f, -2.f);
    const auto left = make_float3(.25f, .125f, 2.f), right = make_float3(.875f, .125f, 2.f);
    const std::vector<Ray> rays{make_ray(left, direction), make_ray(left, direction, .75f),
                                make_ray(right, direction, .75f)};
    auto run = [&](bool masked) {
        const auto result = probe(rays);
        require(result.hits[0].prim_id == (masked ? 0u : 1u) &&
                std::abs(result.distances[0] - (masked ? 1.f : .5f)) < .01f &&
                result.hits[1].is_miss() == masked && result.hits[2].prim_id == 1u,
                "coverage retry lost a layer or escaped TMax");
    };
    auto bits = [](float v) { return std::bit_cast<uint32_t>(v); };
    // Alpha 0/255 across U. Rear UVs all sample the solid half.
    for (uint flags : {0u, 1u, 2u, 4u, 6u}) {
        coverage.update(1, {1, 9, 2, 15, 27, 2, 1, bits(.5f), flags, 0,1,2,3,4,5,
                            bits(.75f),bits(.5f),bits(.75f),bits(.5f),bits(.75f),bits(.5f),
                            0,bits(.5f),bits(1.f),bits(.5f),0,bits(.5f),0xff00u});
        run(true);
    }
    // A 1x1 white mask with black wrapping is opaque at both corners.
    // Even a fraction of a texel outside, no bilinear tap may bleed back in.
    const std::vector<Ray> short_ray{make_ray(make_float3(.3125f, .25f, 2.f), direction, .75f)};
    for (uint flags : {6u, 7u}) {
        for (float u : {0.f, 1.f, -.125f, 1.125f}) {
            const bool inside = u == 0.f || u == 1.f;
            const float cutoff = inside ? 128.f / 255.f : .25f;
            coverage.update(1, {1, 9, 2, 15, 17, 1, 1, bits(cutoff), flags, 0,0,0,0,0,0,
                                bits(u), bits(inside ? u : .5f), 255u});
            require(probe(short_ray).hits.front().is_miss() == !inside, "wrong black mask border");
        }
    }
    coverage.update(1, {});
    run(false);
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
            const std::vector<detail::DynamicGridSource> sources(grids,
                {verts, idx, uint(vertices.size()), uint(faces.size()), sizeof(float3), 0, sizeof(Triangle)});
            auto batch = detail::build_dynamic_grids(commands, sources);
            for (uint j = 0; j < grids; ++j) {
                auto transform = make_float4x4(1.f);
                transform[3].x = 1.5f * float(j);
                auto &grid = batch[j];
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
        if (std::string_view(batches.front()) == "--detach") {
            require(clip && batches.size() >= 2, "detach requires a clipmap and instance index");
            const auto id = uint(std::stoul(batches[1]));
            require(id < instances.size(), "detach index out of range");
            // Reproduce a first edit against the same immutable background.
            // Later ray batches see the last detached snapshot.
            HardwareExecutor gpu;
            HardwareExecutor::TimestampPool pool(2);
            require(pool.supported(), "detach GPU timestamps unavailable");
            for (uint i = 0; i < 5; ++i) {
                std::vector<HardwareExecutor::Command> commands;
                const auto start = Clock::now();
                auto edited = detail::detach_static_instances(accel, std::span{&id, 1}, commands);
                const auto cpu = elapsed(start);
                gpu << pool.write(0);
                for (auto &command : commands) gpu << std::move(command);
                gpu << pool.write(1);
                gpu.commit().wait();
                std::array<uint64_t, 2> ticks;
                require(pool.read(ticks), "missing detach timestamps");
                const auto ms = double((ticks[1] - ticks[0]) & pool.validMask()) * pool.periodNs() * 1e-6;
                std::cout << "DETACH frame=" << i << " instance=" << id << " cpu_ms=" << cpu
                          << " gpu_ms=" << ms << std::endl;
                if (i == 4) accel = std::move(edited);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            batches = batches.subspan(2);
        } else if (std::string_view(batches.front()) == "--move") {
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
    const auto mode = option == "--query" || option == "--alpha-query" ? TraceMode::RayQuery :
                      option == "--pipeline" || option == "--alpha-pipeline" ? TraceMode::RayTracingPipeline : TraceMode::Auto;
    const bool alpha = option == "--check-alpha" || option == "--alpha-query" || option == "--alpha-pipeline";
    if (mode != TraceMode::Auto && !alpha) {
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
    if (alpha) check_coverage(mode);
    else if (option == "--check-grid") check_dynamic();
    else if (option == "--check-surface") check_surface();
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
