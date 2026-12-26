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

[[nodiscard]] bool expect_log(const vector<CapturedLog> &logs, string_view expected) {
    for (const auto &log : logs) {
        if (log.message == expected) {
            return true;
        }
    }
    std::cerr << "missing log: " << expected << std::endl;
    return false;
}

[[nodiscard]] int run_buffer_control(HardwareExecutor &gpu, HardwareBuffer &printer) {
    std::cout << "=== run_buffer_control ===" << std::endl;
    vector<float4> host = {
        make_float4(1.f, 2.f, 3.f, 4.f),
        make_float4(5.f, 6.f, 7.f, 8.f)};
    HardwareBuffer buffer(host, storage_buffer);

    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel kernel = [&](BufferVar<float4> input) {
        Uint index = dispatch_id();
        Float4 value = input.read(index);
        Env::printer().info("buffer {} {} {} {} {}",
                            index,
                            value.x.cast<int>(),
                            value.y.cast<int>(),
                            value.z.cast<int>(),
                            value.w.cast<int>());
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_printer_buffer_control");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(2u, buffer);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);

    int failures = 0;
    failures += !expect_log(logs, "buffer 0 1 2 3 4");
    failures += !expect_log(logs, "buffer 1 5 6 7 8");
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

[[nodiscard]] int run_byte_buffer_repro(HardwareExecutor &gpu, HardwareBuffer &printer) {
    std::cout << "=== run_byte_buffer_repro ===" << std::endl;
    vector<float4> host = {
        make_float4(11.f, 12.f, 13.f, 14.f),
        make_float4(21.f, 22.f, 23.f, 24.f)};
    HardwareBuffer buffer(host, storage_buffer);

    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel kernel = [&](ByteBufferVar input) {
        Uint index = dispatch_id();
        Uint offset = index * static_cast<uint>(sizeof(float4));
        Float4 value = input.load_as<float4>(offset);
        Env::printer().info("byte_buffer {} {} {} {} {}",
                            index,
                            value.x.cast<int>(),
                            value.y.cast<int>(),
                            value.z.cast<int>(),
                            value.w.cast<int>());
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_printer_byte_buffer_repro");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(2u, buffer);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);

    int failures = 0;
    failures += !expect_log(logs, "byte_buffer 0 11 12 13 14");
    failures += !expect_log(logs, "byte_buffer 1 21 22 23 24");
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

[[nodiscard]] int run_bindless_byte_buffer_then_printer_repro(HardwareExecutor &gpu, HardwareBuffer &printer) {
    std::cout << "=== run_bindless_byte_buffer_then_printer_repro ===" << std::endl;

    constexpr uint count = 2u;
    HardwareBuffer dst(count, sizeof(float4), storage_buffer);
    vector<float4> host_src = {
        make_float4(31.f, 32.f, 33.f, 34.f),
        make_float4(41.f, 42.f, 43.f, 44.f)};
    HardwareBuffer src(host_src, storage_buffer);

    BindlessArray bindless;
    uint src_slot = bindless.emplace(src);
    uint dst_slot = bindless.emplace(dst);

    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel write_kernel = [&](Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Uint offset = index * static_cast<uint>(sizeof(float4));
            Float4 value = bindless.byte_buffer_var(src_slot).load_as<float4>(offset);
            bindless.byte_buffer_var(dst_slot).store(offset, value + make_float4(1.f, 1.f, 1.f, 1.f));
        };
    };
    auto write_shader = compile_kernel(write_kernel, ComputePipeline<>::capabilities(), "test_bindless_then_printer_write");
    const ComputePipeline<> write_pipeline{write_shader.variant().compute};
    const auto write_args = write_shader.encode(count, count);
    for (const auto &part : write_args.parts)
        gpu << write_pipeline.dispatch(part.groups, part.push, write_args.bindings, write_args.uniform,
                                       write_args.arguments, write_args.address_offset, write_args.pointers);

    Kernel print_kernel = [&](ByteBufferVar input) {
        Uint index = dispatch_id();
        Uint offset = index * static_cast<uint>(sizeof(float4));
        Float4 value = input.load_as<float4>(offset);
        Env::printer().info("after_bindless {} {} {} {} {}",
                            index,
                            value.x.cast<int>(),
                            value.y.cast<int>(),
                            value.z.cast<int>(),
                            value.w.cast<int>());
    };
    auto print_shader = compile_kernel(print_kernel, ComputePipeline<>::capabilities(), "test_bindless_then_printer_readback");
    const ComputePipeline<> print_pipeline{print_shader.variant().compute};
    const auto print_args = print_shader.encode(count, dst);
    for (const auto &part : print_args.parts)
        gpu << print_pipeline.dispatch(part.groups, part.push, print_args.bindings, print_args.uniform,
                                       print_args.arguments, print_args.address_offset, print_args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);

    int failures = 0;
    failures += !expect_log(logs, "after_bindless 0 32 33 34 35");
    failures += !expect_log(logs, "after_bindless 1 42 43 44 45");
    if (failures == 0) {
        std::cout << "  PASSED" << std::endl;
    }
    return failures;
}

}// namespace

int main() {
    HardwareExecutor gpu;
    HardwareBuffer printer(test::PrinterWords{}, storage_buffer);
    Env::printer().init(printer);

    int failures = 0;
    failures += run_buffer_control(gpu, printer);
    failures += run_byte_buffer_repro(gpu, printer);
    failures += run_bindless_byte_buffer_then_printer_repro(gpu, printer);

    if (failures != 0) {
        std::cerr << "[test-printer-bytebuffer-debug] failures=" << failures << std::endl;
        return EXIT_FAILURE;
    }

    std::cout << "[test-printer-bytebuffer-debug] all checks passed" << std::endl;
    return EXIT_SUCCESS;
}
