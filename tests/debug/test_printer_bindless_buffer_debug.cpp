#include <cstdlib>
#include <iostream>
#include <Horizon.h>
#include <stdexcept>

#include "core/stl.h"
#include "math/base.h"
#include "dsl/compiler/compute.h"
#include "tests/debug/printer_logs.h"

using namespace ocarina;

namespace {

using test::CapturedLog;
constexpr auto storage_buffer = HardwareBuffer::Usage::StorageBuffer;

void dump_printer_raw(const char *label, span<const uint> words, uint max_words = 24u) {
    uint used_words = words.empty() ? 0u : words.back();
    uint dump_words = std::min<uint>(max_words, static_cast<uint>(words.size()));
    std::cout << "  RAW [" << label << "] used_words=" << used_words << " first_words=";
    for (uint index = 0; index < dump_words; ++index) {
        std::cout << words[index];
        if (index + 1u != dump_words) {
            std::cout << ',';
        }
    }
    std::cout << std::endl;
}

[[nodiscard]] bool expect_log(const vector<CapturedLog> &logs, string_view expected) {
    for (const auto &log : logs) {
        if (log.message == expected) {
            return true;
        }
    }
    std::cerr << "missing log: " << expected << std::endl;
    for (const auto &log : logs) {
        std::cerr << "  actual log: [" << log.level << "] " << log.message << std::endl;
    }
    return false;
}

[[nodiscard]] float4 make_input(uint index) {
    float value = static_cast<float>(index * 3u);
    return make_float4(value + 1.f, value + 2.f, value + 3.f, value + 4.f);
}

[[nodiscard]] float4 transform_input(float4 value) {
    return value + make_float4(10.f, 20.f, 30.f, 40.f);
}

[[nodiscard]] bool equal_float4(float4 lhs, float4 rhs, float eps = 1e-5f) {
    return std::abs(lhs.x - rhs.x) <= eps &&
           std::abs(lhs.y - rhs.y) <= eps &&
           std::abs(lhs.z - rhs.z) <= eps &&
           std::abs(lhs.w - rhs.w) <= eps;
}

[[nodiscard]] int run_bindless_typed_buffer_staged_printer(HardwareExecutor &gpu, HardwareBuffer &printer) {
    std::cout << "=== run_bindless_typed_buffer_staged_printer ===" << std::endl;
    constexpr uint count = 16u;
    HardwareBuffer dst(count, sizeof(float4), storage_buffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index);
    }
    HardwareBuffer src(host_src, storage_buffer);

    BindlessArray bindless;
    uint src_slot = bindless.emplace(src);
    uint dst_slot = bindless.emplace(dst);

    Kernel kernel = [&](Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float4 value = bindless.buffer_var<float4>(src_slot).read(index);
            bindless.buffer_var<float4>(dst_slot).write(index, value + make_float4(10.f, 20.f, 30.f, 40.f));
        };
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_typed_buffer_staged_write");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(count, count);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!dst.copyToData(host_dst))
        throw std::runtime_error("Failed to read back buffer contents");

    int failures = 0;
    for (uint index = 0; index < count; ++index) {
        if (!equal_float4(host_dst[index], transform_input(host_src[index]))) {
            std::cerr << "typed staged mismatch at " << index << std::endl;
            ++failures;
        }
    }

    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel print_kernel = [&](BufferVar<float4> input, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float4 value = input.read(index);
            Env::printer().info("typed_staged {} {} {} {} {}",
                                index,
                                value.x.cast<int>(),
                                value.y.cast<int>(),
                                value.z.cast<int>(),
                                value.w.cast<int>());
        };
    };
    auto print_shader = compile_kernel(print_kernel, ComputePipeline<>::capabilities(), "test_bindless_typed_buffer_staged_printer");
    const ComputePipeline<> print_pipeline{print_shader.variant().compute};
    const auto print_args = print_shader.encode(count, dst, count);
    for (const auto &part : print_args.parts)
        gpu << print_pipeline.dispatch(part.groups, part.push, print_args.bindings, print_args.uniform,
                                       print_args.arguments, print_args.address_offset, print_args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);
    failures += !expect_log(logs, "typed_staged 0 11 22 33 44");
    failures += !expect_log(logs, "typed_staged 15 56 67 78 89");
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

[[nodiscard]] int run_bindless_typed_buffer_in_kernel_printer(HardwareExecutor &gpu, HardwareBuffer &printer) {
    std::cout << "=== run_bindless_typed_buffer_in_kernel_printer ===" << std::endl;
    constexpr uint count = 16u;
    HardwareBuffer dst(count, sizeof(float4), storage_buffer);
    vector<float4> host_src(count);
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index);
    }
    HardwareBuffer src(host_src, storage_buffer);

    BindlessArray bindless;
    uint src_slot = bindless.emplace(src);
    uint dst_slot = bindless.emplace(dst);

    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel kernel = [&](Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float4 value = bindless.buffer_var<float4>(src_slot).read(index);
            Float4 transformed = value + make_float4(10.f, 20.f, 30.f, 40.f);
            bindless.buffer_var<float4>(dst_slot).write(index, transformed);
            $if(index == 0u || index + 1u == n) {
                Env::printer().info("typed_inline {} {} {} {} {}",
                                    index,
                                    transformed.x.cast<int>(),
                                    transformed.y.cast<int>(),
                                    transformed.z.cast<int>(),
                                    transformed.w.cast<int>());
            };
        };
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_typed_buffer_inline_printer");
    const ComputePipeline<> pipeline{shader.variant().compute};
    vector<float4> host_dst(count, make_float4(0.f));
    const auto args = shader.encode(count, count);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!dst.copyToData(host_dst) || !printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    dump_printer_raw("inline-before-decode", words);
    const auto logs = test::decode_logs(words);

    int failures = 0;
    for (uint index = 0; index < count; ++index) {
        if (!equal_float4(host_dst[index], transform_input(host_src[index]))) {
            std::cerr << "typed inline mismatch at " << index << std::endl;
            ++failures;
        }
    }
    failures += !expect_log(logs, "typed_inline 0 11 22 33 44");
    failures += !expect_log(logs, "typed_inline 15 56 67 78 89");
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

[[nodiscard]] int run_bindless_typed_buffer_inline_retrieve(HardwareExecutor &gpu, HardwareBuffer &printer) {
    std::cout << "=== run_bindless_typed_buffer_inline_retrieve ===" << std::endl;
    constexpr uint count = 16u;
    HardwareBuffer dst(count, sizeof(float4), storage_buffer);
    vector<float4> host_src(count);
    vector<float4> host_dst(count, make_float4(0.f));
    for (uint index = 0; index < count; ++index) {
        host_src[index] = make_input(index);
    }
    HardwareBuffer src(host_src, storage_buffer);

    BindlessArray bindless;
    uint src_slot = bindless.emplace(src);
    uint dst_slot = bindless.emplace(dst);

    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel kernel = [&](Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Float4 value = bindless.buffer_var<float4>(src_slot).read(index);
            Float4 transformed = value + make_float4(10.f, 20.f, 30.f, 40.f);
            bindless.buffer_var<float4>(dst_slot).write(index, transformed);
            $if(index == 0u || index + 1u == n) {
                Env::printer().info("typed_retrieve {} {} {} {} {}",
                                    index,
                                    transformed.x.cast<int>(),
                                    transformed.y.cast<int>(),
                                    transformed.z.cast<int>(),
                                    transformed.w.cast<int>());
            };
        };
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_bindless_typed_buffer_inline_retrieve");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(count, count);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!dst.copyToData(host_dst) || !printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);

    int failures = 0;
    for (uint index = 0; index < count; ++index) {
        if (!equal_float4(host_dst[index], transform_input(host_src[index]))) {
            std::cerr << "typed retrieve mismatch at " << index << std::endl;
            ++failures;
        }
    }
    failures += !expect_log(logs, "typed_retrieve 0 11 22 33 44");
    failures += !expect_log(logs, "typed_retrieve 15 56 67 78 89");
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

}// namespace

int main(int argc, char **argv) {
    HardwareExecutor gpu;
    HardwareBuffer printer(test::PrinterWords{}, storage_buffer);
    Env::printer().init(printer);

    string mode = argc > 1 ? argv[1] : "all";
    int failures = 0;
    if (mode == "staged" || mode == "all") {
        failures += run_bindless_typed_buffer_staged_printer(gpu, printer);
    }
    if (mode == "inline" || mode == "all") {
        failures += run_bindless_typed_buffer_in_kernel_printer(gpu, printer);
    }
    if (mode == "inline-retrieve" || mode == "all") {
        failures += run_bindless_typed_buffer_inline_retrieve(gpu, printer);
    }

    if (failures != 0) {
        std::cerr << "[test-printer-bindless-buffer-debug] failures=" << failures << std::endl;
        return EXIT_FAILURE;
    }
    std::cout << "[test-printer-bindless-buffer-debug] all checks passed" << std::endl;
    return EXIT_SUCCESS;
}
