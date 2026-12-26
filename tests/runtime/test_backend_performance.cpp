#include "tests/backend_test.h"
#include "core/util/logging.h"
#include "math/geometry.h"
#include "dsl/compiler/compute.h"
#include "trace_fixture.h"
#include <Horizon.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string_view>
#include <vector>

using namespace ocarina;

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
constexpr uint block_size = 64u;
constexpr uint batch_size = 64u;
constexpr uint arithmetic_steps = 64u;

struct Options {
    bool quick{false};
    bool ci{false};
    bool raytracing{true};
    uint rounds() const { return ci ? 2u : quick ? 5u : 7u; }
    uint warmups() const { return ci ? 1u : quick ? 8u : 32u; }
    uint memory_elements() const { return ci ? 1u << 10u : quick ? 1u << 20u : 1u << 22u; }
    uint ray_elements() const { return ci ? 256u : quick ? 1u << 16u : 1u << 18u; }
    uint iterations(uint quick_count, uint full_count) const {
        return ci ? 1u : quick ? quick_count : full_count;
    }
};

struct Samples {
    std::vector<double> us_per_dispatch;
    uint iterations;
    uint batch;
    uint elements;
};

struct PhaseSamples {
    Samples total;
    Samples enqueue;
    Samples submit;
    Samples wait;
};

void write_record(const std::string &record) {
    // Format before acquiring stdout's FILE lock. One fwrite keeps a complete
    // CSV record together when backend logging occurs on another thread.
    std::fwrite(record.data(), 1, record.size(), stdout);
    std::fflush(stdout);
}

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "backend-performance verification failed: " << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

template<typename Signature>
void configure(Kernel<Signature> &kernel, uint elements) {
    kernel.function()->configure(make_uint3((elements + block_size - 1u) / block_size, 1u, 1u),
                                 make_uint3(block_size, 1u, 1u));
}

// Each operation includes host command construction, submission and completion.
// A batch has one completion boundary after all its dispatches. Samples are
// round means, so their p95 is NOT a per-dispatch tail latency measurement.
template<typename Pipeline, typename Encode>
Samples measure(HardwareExecutor &gpu, const Options &options, uint iterations, uint batch,
                uint elements, const Pipeline &pipeline, Encode &&encode) {
    Samples samples{{}, iterations, batch, elements};
    samples.us_per_dispatch.reserve(options.rounds());
    // Round zero warms up the same dispatch path and contributes no samples.
    for (uint round = 0; round <= options.rounds(); ++round) {
        const uint repeats = round == 0 ? options.warmups() : iterations;
        const auto begin = Clock::now();
        for (uint i = 0; i < repeats; ++i) {
            for (uint slot = 0; slot < batch; ++slot) {
                const auto args = encode(slot);
                for (const auto &part : args.parts)
                    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                             args.arguments, args.address_offset, args.pointers);
            }
            gpu.commit().wait();
        }
        const auto end = Clock::now();
        if (round == 0) continue;
        const auto elapsed = std::chrono::duration<double, std::micro>(end - begin).count();
        samples.us_per_dispatch.push_back(elapsed / (double(iterations) * double(batch)));
    }
    return samples;
}

// Separate host-side intervals while retaining the same completed-work boundary.
// GPU execution can overlap commit(), so wait is neither pure GPU time nor pure
// synchronization overhead. Batching amortizes completion latency without
// requiring backend-specific timing APIs or changing either backend's kernels.
template<typename Pipeline, typename Encode>
PhaseSamples measure_phases(HardwareExecutor &gpu, const Options &options, uint iterations, uint batch,
                           uint elements, const Pipeline &pipeline, Encode &&encode) {
    const Samples empty{{}, iterations, batch, elements};
    PhaseSamples samples{empty, empty, empty, empty};
    for (uint round = 0; round <= options.rounds(); ++round) {
        const uint repeats = round == 0 ? options.warmups() : iterations;
        double enqueue_us = 0.0;
        double submit_us = 0.0;
        double wait_us = 0.0;
        for (uint i = 0; i < repeats; ++i) {
            const auto begin = Clock::now();
            for (uint slot = 0; slot < batch; ++slot) {
                const auto args = encode(slot);
                for (const auto &part : args.parts)
                    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                             args.arguments, args.address_offset, args.pointers);
            }
            const auto queued = Clock::now();
            gpu.commit();
            const auto submitted = Clock::now();
            gpu.wait();
            const auto completed = Clock::now();
            enqueue_us += std::chrono::duration<double, std::micro>(queued - begin).count();
            submit_us += std::chrono::duration<double, std::micro>(submitted - queued).count();
            wait_us += std::chrono::duration<double, std::micro>(completed - submitted).count();
        }
        if (round == 0) continue;
        const double dispatches = double(iterations) * double(batch);
        samples.total.us_per_dispatch.push_back((enqueue_us + submit_us + wait_us) / dispatches);
        samples.enqueue.us_per_dispatch.push_back(enqueue_us / dispatches);
        samples.submit.us_per_dispatch.push_back(submit_us / dispatches);
        samples.wait.us_per_dispatch.push_back(wait_us / dispatches);
    }
    return samples;
}

double quantile(std::vector<double> values, double percentile) {
    std::sort(values.begin(), values.end());
    const double position = percentile * double(values.size() - 1u);
    const auto lower = static_cast<size_t>(std::floor(position));
    const auto upper = static_cast<size_t>(std::ceil(position));
    return values[lower] + (values[upper] - values[lower]) * (position - double(lower));
}

void report(const char *backend, const char *codegen, const char *workload,
            const char *unit, const Samples &samples, double numerator = 0.0) {
    auto values = samples.us_per_dispatch;
    if (numerator != 0.0)
        for (auto &value : values) value = numerator / value;
    std::ostringstream summary;
    summary << std::fixed << std::setprecision(6)
            << "PERF_SUMMARY," << backend << ',' << codegen << ',' << workload << ',' << unit
            << ',' << quantile(values, 0.5) << ',' << quantile(values, 0.95)
            << ',' << values.size() << ',' << samples.iterations << ',' << samples.batch
            << ',' << samples.elements << '\n';
    write_record(summary.str());
    for (size_t round = 0; round < values.size(); ++round) {
        std::ostringstream line;
        line << std::fixed << std::setprecision(6)
             << "PERF_ROUND," << backend << ',' << codegen << ',' << workload << ',' << unit
             << ',' << round << ',' << values[round] << '\n';
        write_record(line.str());
    }
}

void report_phases(const char *backend, const char *codegen, const char *workload,
                   const PhaseSamples &samples) {
    report(backend, codegen, workload, "us_per_dispatch", samples.total);
    report(backend, codegen, workload, "cpu_enqueue_us_per_dispatch", samples.enqueue);
    report(backend, codegen, workload, "cpu_submit_us_per_dispatch", samples.submit);
    report(backend, codegen, workload, "completion_wait_us_per_dispatch", samples.wait);
}

void benchmark_launch(HardwareExecutor &gpu, const Options &options,
                      const char *backend, const char *codegen) {
    const auto output = HardwareBuffer::deviceLocal(batch_size, sizeof(uint), storage);
    const HardwareBuffer readback(batch_size, sizeof(uint), storage);
    const Buffer<uint> destination{output};
    Kernel kernel = [](BufferVar<uint> out, Uint slot, Uint value) { out.write(slot, value); };
    configure(kernel, 1u);
    const auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "backend-performance-launch");
    const ComputePipeline<> pipeline(shader.variant().compute);
    const auto single_args = [&](uint) { return shader.encode(1u, destination, 0u, 37u); };
    const auto batch_args = [&](uint i) { return shader.encode(1u, destination, i, 101u + i); };
    for (const auto args = single_args(0u); const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    uint first = 0u;
    gpu << output.copyTo(readback, 0u, 0u, sizeof(first));
    gpu.commit().wait();
    require(readback.copyToData(&first, sizeof(first)) && first == 37u, "single dispatch output");
    auto single_samples = measure(gpu, options, options.iterations(32u, 128u), 1u, 1u, pipeline, single_args);
    gpu << output.copyTo(readback, 0u, 0u, sizeof(first));
    gpu.commit().wait();
    require(readback.copyToData(&first, sizeof(first)), "single dispatch readback");
    require(first == 37u, "single dispatch output after measurement");
    report(backend, codegen, "dispatch_single", "us_per_dispatch", single_samples);

    auto batch_samples = measure(gpu, options, options.iterations(4u, 16u),
                                 batch_size, 1u, pipeline, batch_args);
    std::vector<uint> host(batch_size);
    gpu << output.copyTo(readback);
    gpu.commit().wait();
    require(readback.copyToData(host), "dispatch result readback");
    for (uint i = 0; i < batch_size; ++i)
        require(host[i] == 101u + i, "batched dispatch argument lifetime or ordering");
    report(backend, codegen, "dispatch_batch64", "us_per_dispatch", batch_samples);

    auto single_phases = measure_phases(gpu, options, options.iterations(32u, 128u), 1u, 1u, pipeline, single_args);
    gpu << output.copyTo(readback, 0u, 0u, sizeof(first));
    gpu.commit().wait();
    require(readback.copyToData(&first, sizeof(first)), "single phase-measurement readback");
    require(first == 37u, "single phase-measurement dispatch output");
    report_phases(backend, codegen, "dispatch_single_phases", single_phases);
    auto batch_phases = measure_phases(gpu, options, options.iterations(4u, 16u),
                                       batch_size, 1u, pipeline, batch_args);
    gpu << output.copyTo(readback);
    gpu.commit().wait();
    require(readback.copyToData(host), "dispatch result readback");
    for (uint i = 0; i < batch_size; ++i)
        require(host[i] == 101u + i, "batched phase-measurement dispatch output");
    report_phases(backend, codegen, "dispatch_batch64_phases", batch_phases);
}

void benchmark_buffers(HardwareExecutor &gpu, const Options &options,
                       const char *backend, const char *codegen) {
    const uint count = options.memory_elements();
    std::vector<float> lhs(count), rhs(count), host(count);
    for (uint i = 0; i < count; ++i) {
        lhs[i] = float(i % 1024u) / 1024.f;
        rhs[i] = float(i % 257u) / 256.f;
    }
    const auto caps = ComputePipeline<>::capabilities();
    HardwareBuffer a, b;
    const auto output = HardwareBuffer::deviceLocal(count, sizeof(float), storage);
    const HardwareBuffer readback(count, sizeof(float), storage);
    gpu << a.createDeviceLocal(storage, lhs.data(), count, sizeof(float))
        << b.createDeviceLocal(storage, rhs.data(), count, sizeof(float));
    gpu.commit().wait();
    const Buffer<float> left{a}, right{b}, destination{output};
    Kernel memory_kernel = [](BufferVar<float> left, BufferVar<float> right, BufferVar<float> out) {
        Uint i = dispatch_id();
        out.write(i, left.read(i) * 1.75f + right.read(i) * 0.5f);
    };
    configure(memory_kernel, count);
    const auto memory_shader = compile_kernel(memory_kernel, caps, "backend-performance-buffer-triad");
    const ComputePipeline<> memory_pipeline(memory_shader.variant().compute);
    const auto memory_args = [&](uint) { return memory_shader.encode(count, left, right, destination); };
    auto memory_samples = measure(gpu, options, options.iterations(4u, 16u),
                                  1u, count, memory_pipeline, memory_args);
    gpu << output.copyTo(readback);
    gpu.commit().wait();
    require(readback.copyToData(host), "dispatch result readback");
    for (uint i = 0; i < count; ++i)
        require(host[i] == lhs[i] * 1.75f + rhs[i] * 0.5f, "buffer triad output");
    report(backend, codegen, "buffer_triad", "us_per_dispatch", memory_samples);
    // Logical traffic: two float reads plus one float write per element.
    // This is completed-work effective throughput, not a DRAM counter.
    report(backend, codegen, "buffer_triad", "GB_per_s", memory_samples, double(count) * 12.0 / 1000.0);

    auto memory_batch = measure_phases(gpu, options, options.iterations(2u, 4u),
                                       batch_size, count, memory_pipeline, memory_args);
    gpu << output.copyTo(readback);
    gpu.commit().wait();
    require(readback.copyToData(host), "dispatch result readback");
    for (uint i = 0; i < count; ++i)
        require(host[i] == lhs[i] * 1.75f + rhs[i] * 0.5f, "batched buffer triad output");
    report_phases(backend, codegen, "buffer_triad_batch64", memory_batch);
    report(backend, codegen, "buffer_triad_batch64", "GB_per_s", memory_batch.total,
           double(count) * 12.0 / 1000.0);

    const uint arithmetic_count = count / 4u;
    Kernel arithmetic_kernel = [](BufferVar<float> left, BufferVar<float> right, BufferVar<float> out) {
        Uint i = dispatch_id();
        Float value = left.read(i);
        Float increment = right.read(i) * (1.f / 1024.f);
        $for (Uint step = 0u; step < arithmetic_steps; step += 1u) {
            value = value * (1.f + 1.f / 1024.f) + increment;
        }
        out.write(i, value);
    };
    configure(arithmetic_kernel, arithmetic_count);
    const auto arithmetic_shader = compile_kernel(arithmetic_kernel, caps, "backend-performance-arithmetic");
    const ComputePipeline<> arithmetic_pipeline(arithmetic_shader.variant().compute);
    const auto arithmetic_args = [&](uint) {
        return arithmetic_shader.encode(arithmetic_count, left, right, destination);
    };
    auto arithmetic_samples = measure(gpu, options, options.iterations(4u, 16u),
                                      1u, arithmetic_count, arithmetic_pipeline, arithmetic_args);
    const auto arithmetic_bytes = arithmetic_count * sizeof(float);
    gpu << output.copyTo(readback, 0u, 0u, arithmetic_bytes);
    gpu.commit().wait();
    require(readback.copyToData(host.data(), arithmetic_bytes), "arithmetic readback");
    std::vector<float> arithmetic_expected(arithmetic_count);
    for (uint i = 0; i < arithmetic_count; ++i) {
        float expected = lhs[i];
        const float increment = rhs[i] / 1024.f;
        for (uint step = 0; step < arithmetic_steps; ++step)
            expected = expected * (1.f + 1.f / 1024.f) + increment;
        arithmetic_expected[i] = expected;
        require(std::isfinite(host[i]) && std::abs(host[i] - expected) <= 2e-4f,
                "arithmetic output");
    }
    report(backend, codegen, "arithmetic64", "us_per_dispatch", arithmetic_samples);
    // Nominal source-level operations; compiler instruction counts may differ.
    report(backend, codegen, "arithmetic64", "nominal_GFLOP_per_s", arithmetic_samples,
           double(arithmetic_count) * double(arithmetic_steps * 2u) / 1000.0);

    auto arithmetic_batch = measure_phases(gpu, options, options.iterations(2u, 4u),
                                           batch_size, arithmetic_count, arithmetic_pipeline, arithmetic_args);
    gpu << output.copyTo(readback, 0u, 0u, arithmetic_bytes);
    gpu.commit().wait();
    require(readback.copyToData(host.data(), arithmetic_bytes), "arithmetic readback");
    for (uint i = 0; i < arithmetic_count; ++i)
        require(std::isfinite(host[i]) && std::abs(host[i] - arithmetic_expected[i]) <= 2e-4f,
                "batched arithmetic output");
    report_phases(backend, codegen, "arithmetic64_batch64", arithmetic_batch);
    report(backend, codegen, "arithmetic64_batch64", "nominal_GFLOP_per_s", arithmetic_batch.total,
           double(arithmetic_count) * double(arithmetic_steps * 2u) / 1000.0);
}

void benchmark_rays(HardwareExecutor &gpu, const Options &options,
                    const char *backend, const char *codegen) {
    const uint count = options.ray_elements();
    array<float3, 3> vertices{make_float3(-1.f, -1.f, 0.f), make_float3(1.f, -1.f, 0.f),
                              make_float3(0.f, 1.f, 0.f)};
    array<Triangle, 1> triangles{Triangle(0u, 1u, 2u)};
    const auto caps = ComputePipeline<>::capabilities();
    Accel accel;
    if (trace_capabilities(caps).software) {
        const std::array transforms{make_float4x4(1.f)};
        const auto geometry = build_software_mesh(vertices, triangles);
        const auto layout = test::software_scene(geometry, transforms);
        accel = Accel{layout, HardwareBuffer(layout.bytes, storage), std::array{HardwareBuffer(geometry.bytes, storage)}};
    } else {
        RayTracePipeline<>::AccelerationStructure mesh, tlas;
        const RayTracePipeline<>::AccelerationStructure::TriangleRange range{
            .vertexStride = sizeof(float3), .vertexCount = 3u, .indexCount = 3u};
        gpu << mesh.build(HardwareBuffer(vertices, storage), HardwareBuffer(triangles, storage), range);
        const std::array instances{RayTracePipeline<>::Instance{mesh}};
        gpu << tlas.build(instances);
        gpu.commit().wait();
        accel = Accel{tlas};
    }
    const auto output = HardwareBuffer::deviceLocal(count, sizeof(uint), storage);
    const HardwareBuffer readback(count, sizeof(uint), storage);
    const Buffer<uint> destination{output};
    Kernel kernel = [&accel](BufferVar<uint> out) {
        Uint i = dispatch_id();
        Float x = cast<float>(i % 128u) / 512.f - 0.125f + cast<float>(i % 2u) * 4.f;
        Float y = cast<float>((i / 128u) % 128u) / 512.f - 0.125f;
        TriangleHitVar hit = accel.trace_closest(make_ray(make_float3(x, y, 1.f), make_float3(0.f, 0.f, -1.f)));
        $if(hit->is_miss()) { out.write(i, 0u); }
        $else { out.write(i, 1u); }
    };
    configure(kernel, count);
    const auto shader = compile_kernel(kernel, caps, "backend-performance-rays");
    const auto &variant = shader.variant();
    auto run = [&](const auto &pipeline) {
        const auto ray_args = [&](uint) { return shader.encode(count, destination); };
        auto samples = measure(gpu, options, options.iterations(4u, 16u), 1u, count, pipeline, ray_args);
        std::vector<uint> host(count);
        gpu << output.copyTo(readback);
        gpu.commit().wait();
        require(readback.copyToData(host), "ray result readback");
        for (uint i = 0; i < count; ++i)
            require(host[i] == (i % 2u == 0u ? 1u : 0u), "ray hit/miss output");
        report(backend, codegen, "trace_closest_1triangle_half_hit", "us_per_dispatch", samples);
        report(backend, codegen, "trace_closest_1triangle_half_hit", "Mray_per_s", samples, double(count));

        auto batch = measure_phases(gpu, options, options.iterations(2u, 4u),
                                    batch_size, count, pipeline, ray_args);
        gpu << output.copyTo(readback);
        gpu.commit().wait();
        require(readback.copyToData(host), "ray result readback");
        for (uint i = 0; i < count; ++i)
            require(host[i] == (i % 2u == 0u ? 1u : 0u), "batched ray hit/miss output");
        report_phases(backend, codegen, "trace_closest_1triangle_half_hit_batch64", batch);
        report(backend, codegen, "trace_closest_1triangle_half_hit_batch64", "Mray_per_s", batch.total, double(count));
    };
    if (shader.execution_mode() == ShaderExecutionMode::RayTracingPipeline)
        run(RayTracePipeline<>(variant.rays));
    else
        run(ComputePipeline<>(variant.compute));
}

}// namespace

int main(int argc, char *argv[]) {
    Options options;
    bool raytracing_only = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--quick") options.quick = true;
        else if (arg == "--ci") options.ci = true;
        else if (arg == "--no-raytracing") options.raytracing = false;
        else if (arg == "--raytracing-only") raytracing_only = true;
        else {
            std::cerr << "Usage: test-runtime-backend-performance [--quick] [--ci] "
                         "[--no-raytracing | --raytracing-only]\n";
            return EXIT_FAILURE;
        }
    }
    require(!raytracing_only || options.raytracing, "--no-raytracing and --raytracing-only are mutually exclusive");
    const char *backend = test_backend_name();
    constexpr const char *codegen = "ast";
    const auto trace = trace_capabilities(ComputePipeline<>::capabilities());
    if (options.raytracing && !trace.ray_query && !trace.ray_tracing_pipeline && !trace.software) {
        require(!options.ci || raytracing_only, "--ci requires ray tracing unless --no-raytracing was explicitly selected");
        std::cerr << "SKIPPED raytracing benchmark: device does not support ray tracing" << std::endl;
        if (raytracing_only) return 77;
        options.raytracing = false;
    }
    HardwareExecutor gpu;
    log_flush();
    std::ostringstream metadata;
    metadata << "PERF_METADATA,timer=steady_clock,boundary=enqueue_submit_completion,compile_and_upload=excluded"
             << ",statistic=round_mean,percentile=linear_interpolation,block_size=" << block_size
             << ",phase_wait=host_completion_wait_not_gpu_timestamp,batch_reuses_resident_buffers=1"
             << ",warmups=" << options.warmups() << ",quick=" << options.quick << ",ci=" << options.ci
             << ",raytracing=" << options.raytracing << '\n';
    write_record(metadata.str());
    write_record("PERF_HEADER,backend,codegen,workload,unit,median,p95,rounds,iterations,batch,elements\n");
    if (!raytracing_only) {
        benchmark_launch(gpu, options, backend, codegen);
        benchmark_buffers(gpu, options, backend, codegen);
    }
    if (options.raytracing) benchmark_rays(gpu, options, backend, codegen);
    std::ostringstream verified;
    verified << "PERF_VERIFIED," << backend << ',' << codegen << '\n';
    write_record(verified.str());
    return EXIT_SUCCESS;
}
