#include "dsl/compiler/compute.h"
#include <Horizon.h>

#include <chrono>
#include <iostream>
#include <cstdlib>
#include <string_view>

using namespace ocarina;

namespace {

using clock_type = std::chrono::steady_clock;

constexpr uint3 tiled_block = make_uint3(8u, 8u, 1u);

struct Options {
    bool ci{false};
    uint warmups() const { return ci ? 1u : 32u; }
    uint launches() const { return ci ? 4u : 2000u; }
    uint large_launches() const { return ci ? 2u : 128u; }
    uint2 large_dim() const { return ci ? make_uint2(64u, 32u) : make_uint2(1024u, 1024u); }
};

auto make_linear_write_kernel(uint width) {
    Kernel kernel = [width](BufferVar<uint> output) {
        const Uint linear_index = dispatch_idx().x + dispatch_idx().y * width;
        output.write(linear_index, dispatch_id());
    };
    return kernel;
}

void verify_output(const vector<uint> &host, uint written, const char *variant) {
    for (size_t i = 0; i < host.size(); ++i) {
        const uint expected = i < written ? uint(i) : 0xffffffffu;
        if (host[i] != expected) {
            std::cerr << "launch-latency verification failed: " << variant
                      << " index=" << i << " actual=" << host[i]
                      << " expected=" << expected << std::endl;
            std::exit(EXIT_FAILURE);
        }
    }
    std::cout << "LAUNCH_LATENCY_CHECK," << variant << ",PASS" << std::endl;
}

}// namespace

int main(int argc, char *argv[]) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--ci") options.ci = true;
        else {
            std::cerr << "Usage: test-runtime-launch-latency [--ci]\n";
            return EXIT_FAILURE;
        }
    }
    const uint2 large_dim = options.large_dim();
    HardwareExecutor gpu;
    const auto caps = ComputePipeline<>::capabilities();
    constexpr auto storage = HardwareBuffer::Usage::StorageBuffer;
    const uint count = large_dim.x * large_dim.y;
    vector<uint> host(count, 0xffffffffu);
    const HardwareBuffer initial(host, storage);
    const HardwareBuffer readback(count, sizeof(uint), storage);
    const auto output = HardwareBuffer::deviceLocal(count, sizeof(uint), storage);
    const Buffer<uint> destination{output};

    const auto compute_small = compile_kernel(make_linear_write_kernel(1u), caps, "launch-latency-compute-small");
    const ComputePipeline<> small_pipeline(compute_small.variant().compute);
    const auto compute_default_large = compile_kernel(make_linear_write_kernel(large_dim.x), caps,
                                                       "launch-latency-compute-default-large");
    const ComputePipeline<> large_pipeline(compute_default_large.variant().compute);

    auto compute_tiled_large_kernel = make_linear_write_kernel(large_dim.x);
    compute_tiled_large_kernel.function()->configure(
        make_uint3((large_dim.x + tiled_block.x - 1u) / tiled_block.x,
                   (large_dim.y + tiled_block.y - 1u) / tiled_block.y,
                   1u),
        tiled_block);
    const auto compute_tiled_large = compile_kernel(compute_tiled_large_kernel, caps, "launch-latency-compute-tiled-large");
    const ComputePipeline<> tiled(compute_tiled_large.variant().compute);

    enum class Boundary { submit, completion };
    const auto measure = [&](const auto &shader, const ComputePipeline<> &pipeline, uint2 dim,
                             uint iterations, Boundary boundary, const char *variant) {
        gpu << initial.copyTo(output);
        gpu.commit().wait();

        // Encoding and command construction are timed. Each iteration completes
        // before the next, even when the measurement ends at submission.
        const uint warmups = options.warmups();
        double total_us = 0.0;
        for (uint i = 0; i < warmups + iterations; ++i) {
            const auto begin = clock_type::now();
            {
                const auto args = shader.encode(dim, destination);
                for (const auto &part : args.parts)
                    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                             args.arguments, args.address_offset, args.pointers);
                gpu.commit();
            }
            if (boundary == Boundary::completion) gpu.wait();
            const auto end = clock_type::now();
            if (i >= warmups)
                total_us += std::chrono::duration<double, std::micro>(end - begin).count();
            if (boundary == Boundary::submit) gpu.wait();
        }

        gpu << output.copyTo(readback);
        gpu.commit().wait();
        if (!readback.copyToData(host)) {
            std::cerr << "launch-latency readback failed for " << variant << std::endl;
            std::exit(EXIT_FAILURE);
        }
        verify_output(host, dim.x * dim.y, variant);
        return total_us / static_cast<double>(iterations);
    };
    const auto compute_submit_us = measure(compute_small, small_pipeline, make_uint2(1u, 1u),
                                           options.launches(), Boundary::submit, "compute-small");
    const auto compute_default_total_us = measure(compute_default_large, large_pipeline, large_dim,
                                                  options.large_launches(), Boundary::completion, "compute-default-large");
    const auto compute_tiled_total_us = measure(compute_tiled_large, tiled, large_dim,
                                                options.large_launches(), Boundary::completion, "compute-tiled-large");

    cout << "launch-latency benchmark mode=" << (options.ci ? "ci" : "full") << endl;
    cout << "small dispatch dim=1" << endl;
    cout << "compute_submit_us=" << compute_submit_us << endl;
    cout << "large dispatch dim=" << large_dim.x << "x" << large_dim.y << endl;
    cout << "compute_default_total_us=" << compute_default_total_us << endl;
    cout << "compute_tiled_total_us=" << compute_tiled_total_us << endl;

    cout << "LAUNCH_LATENCY_VERIFIED,variants=3" << endl;
    return EXIT_SUCCESS;
}
