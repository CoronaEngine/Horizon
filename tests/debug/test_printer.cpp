//
// Created by GitHub Copilot on 2026/04/08.
//
#include <Horizon.h>
#include <stdexcept>

#include "core/stl.h"
#include "dsl/compiler/compute.h"
#include "tests/debug/printer_logs.h"

using namespace ocarina;

namespace {

template<typename T>
concept HasShaderPrint = requires(const T &value) { print("{}", value); } ||
                         requires(const T &value) { prints("{}", value); };

static_assert(!HasShaderPrint<Var<uint>>, "Shader logging uses Env::printer()");

constexpr auto storage_buffer = HardwareBuffer::Usage::StorageBuffer;

[[nodiscard]] bool expect_true(bool condition, string message) {
    if (condition) {
        return true;
    }
    std::cerr << message << std::endl;
    return false;
}

[[nodiscard]] bool test_index_diagnostics(HardwareExecutor &gpu, HardwareBuffer &printer) {
    const bool previous = Env::valid_check();
    Env::set_valid_check(false);
    const bool skipped = ocarina::detail::index_traceback().empty();
    Env::set_valid_check(true);
    // Exercise the diagnostic without ever issuing an out-of-bounds resource read.
    Kernel kernel = [](Var<uint> index) {
        auto checked = ocarina::detail::correct_index(index, 4u, "test index",
                                                     ocarina::detail::index_traceback());
        Env::printer().info("checked {}", checked);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_index_diagnostics");
    Env::set_valid_check(previous);
    const ComputePipeline<> pipeline{shader.variant().compute};
    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    const auto args = shader.encode(1u, 5u);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);
    return expect_true(skipped, "Disabled index diagnostics should not capture a traceback") &&
           expect_true(logs.size() == 1 && logs.front().message.find("test index, index = 5, size = 4") != string::npos,
                       "Enabled index diagnostics must warn and terminate the invocation");
}

[[nodiscard]] bool test_scalar_and_vector_logging(HardwareExecutor &gpu, HardwareBuffer &printer) {
    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel kernel = [&](Var<uint> scalar, Var<uint3> vec) {
        Env::printer().info("printer basic {} {} {} {}", scalar, vec);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_printer_basic");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(1u, 7u, make_uint3(11u, 22u, 33u));
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);
    return expect_true(logs.size() == 1u,
                       ocarina::format("expected 1 log for scalar/vector test, got {}", logs.size())) &&
           expect_true(logs[0].message == "printer basic 7 11 22 33",
                       ocarina::format("unexpected scalar/vector log: {}", logs[0].message)) &&
           expect_true(logs[0].level == 2, "info callback level must remain 2");
}

[[nodiscard]] bool test_outlined_local_logging(HardwareExecutor &gpu, HardwareBuffer &printer) {
    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel kernel = [](Var<uint> seed) {
        Var<uint> local = seed + 6u;
        outline("printer capture", [&] { Env::printer().info("outlined local {}", local); });
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_printer_outlined_capture");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(1u, 7u);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);
    return expect_true(logs.size() == 1u, "outlined local must produce one log") &&
           expect_true(logs[0].message == "outlined local 13" && logs[0].level == 2,
                       "outlined log must contain the runtime shader value and info level");
}

[[nodiscard]] bool test_multiple_entries_preserve_order(HardwareExecutor &gpu, HardwareBuffer &printer) {
    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel kernel = [&](Var<int> first, Var<int> second) {
        Env::printer().warn("first {}", first);
        Env::printer().err("second {}", second);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_printer_order");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(1u, 3, 9);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);
    return expect_true(logs.size() == 2u,
                       ocarina::format("expected 2 logs for ordering test, got {}", logs.size())) &&
           expect_true(logs[0].message == "first 3",
                       ocarina::format("unexpected first log: {}", logs[0].message)) &&
           expect_true(logs[1].message == "second 9",
                       ocarina::format("unexpected second log: {}", logs[1].message)) &&
           expect_true(logs[0].level == 3 && logs[1].level == 4,
                       "warning/error callback levels must remain 3/4");
}

[[nodiscard]] bool test_ulong_round_trip(HardwareExecutor &gpu, HardwareBuffer &printer) {
    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    constexpr ulong expected = 0x123456789abcdef0ull;
    Kernel kernel = [&](Var<ulong> value) {
        Env::printer().info("ulong {}", value);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_printer_ulong");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(1u, expected);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);
    auto expected_message = ocarina::format("ulong {}", expected);
    return expect_true(logs.size() == 1u,
                       ocarina::format("expected 1 log for ulong test, got {}", logs.size())) &&
           expect_true(logs[0].message == expected_message,
                       ocarina::format("unexpected ulong log: {}", logs[0].message));
}

[[nodiscard]] bool test_disabled_printer_suppresses_output(HardwareExecutor &gpu, HardwareBuffer &printer) {
    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Env::printer().set_enabled(false);
    Kernel kernel = [&](Var<uint> value) {
        Env::printer().info("suppressed {}", value);
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_printer_disabled");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(1u, 42u);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    const auto logs = test::decode_logs(words);
    Env::printer().set_enabled(true);
    return expect_true(logs.empty(),
                       ocarina::format("expected no logs when printer is disabled, got {}", logs.size()));
}

}// namespace

int main() {
    const auto log_path = std::filesystem::current_path() / "test-printer-quill.log";
    horizon::core::LoggingOptions logging;
    logging.console = false;
    logging.file_path = log_path;
    horizon::core::initialize_logging(logging);
    HardwareExecutor gpu;
    HardwareBuffer printer(test::PrinterWords{}, storage_buffer);
    Env::printer().init(printer);

    bool passed = true;
    passed = test_index_diagnostics(gpu, printer) && passed;
    passed = test_scalar_and_vector_logging(gpu, printer) && passed;
    passed = test_outlined_local_logging(gpu, printer) && passed;
    passed = test_multiple_entries_preserve_order(gpu, printer) && passed;
    passed = test_ulong_round_trip(gpu, printer) && passed;
    passed = test_disabled_printer_suppresses_output(gpu, printer) && passed;
    test::PrinterWords words{};
    if (!printer.copyFromData(words.data(), sizeof(words)))
        throw std::runtime_error("Failed to clear the printer buffer");
    Kernel kernel = [](Var<uint> value) { Env::printer().info("printer default {}", value); };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_printer_quill");
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(1u, 17u);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
    if (!printer.copyToData(words))
        throw std::runtime_error("Failed to read back printer output");
    Env::printer().output_log(words);
    log_flush();
    passed = expect_true(text_file_contents(log_path).find("printer default 17") != string::npos,
                         "default GPU Printer output must reach the configured Quill file") && passed;
    return passed ? 0 : 1;
}
