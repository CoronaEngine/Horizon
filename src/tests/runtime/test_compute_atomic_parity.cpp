#include "tests/backend_test.h"
#include "dsl/dsl.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string_view>
#include <type_traits>

using namespace ocarina;

namespace {

template<typename T>
void check_value(T actual, T expected, const char *test, uint index) {
    if (actual != expected) {
        std::cerr << test << " index=" << index << " actual=" << actual
                  << " expected=" << expected << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

template<typename T>
T initial_value(uint i) {
    if constexpr (std::is_same_v<T, ulong>) return (ulong(1) << 40u) + ulong(i * 9u);
    else if constexpr (std::is_same_v<T, int>) return -200 + int(i * 9u);
    else if constexpr (std::is_same_v<T, float>) return -100.25f + float(i) * 0.5f;
    else return i == 3u ? T(~uint(0) - 1u) : T(100u + i * 9u);
}

// Each invocation owns one location: the exact return values can be checked
// without assuming which invocation wins a race. Both descriptor-based atomic
// methods and the free functions taking a resource reference are exercised.
template<typename T>
void test_atomic_views(HardwareExecutor &gpu, const char *type_name) {
    static constexpr uint count = 37u;
    constexpr uint padding = 2u;
    constexpr bool integral = !std::is_floating_point_v<T>;
    static constexpr uint rows = integral ? 8u : 6u;
    constexpr T sentinel = T(777);
    HardwareBuffer typed(count + 2u * padding, sizeof(T), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer bytes((count + 2u * padding) * sizeof(T), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer returns(count * rows * 2u, sizeof(T), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer observed(count * 2u, sizeof(T), HardwareBuffer::Usage::StorageBuffer);
    vector<T> initial(count + 2u * padding, sentinel);
    for (uint i = 0; i < count; ++i) initial[padding + i] = initial_value<T>(i);

    Kernel kernel = [](BufferVar<T> values, ByteBufferVar raw, BufferVar<T> out,
                       Var<T> add_delta, Var<T> sub_delta) {
        Uint i = dispatch_id();
        Uint byte_offset = i * uint(sizeof(T));
        Var<T> replacement = cast<T>(i) + T(1000);
        Uint row = i * (rows * 2u);
        out.write(row, values.atomic(i).fetch_add(T(3)));
        out.write(row + 1u, values.atomic(i).fetch_sub(T(1)));
        out.write(row + 2u, values.atomic(i).exchange(replacement));
        out.write(row + 3u, atomic_add(values.at(i), add_delta));
        out.write(row + 4u, atomic_sub(values.at(i), sub_delta));
        out.write(row + 5u, atomic_exch(values.at(i), replacement));
        if constexpr (integral) {
            out.write(row + 6u, atomic_CAS(values.at(i), replacement, replacement + T(7)));
            out.write(row + 7u, atomic_CAS(values.at(i), replacement, replacement + T(99)));
        }
        row += rows;
        out.write(row, raw.template atomic<T>(byte_offset).fetch_add(T(3)));
        out.write(row + 1u, raw.template atomic<T>(byte_offset).fetch_sub(T(1)));
        out.write(row + 2u, raw.template atomic<T>(byte_offset).exchange(replacement));
        out.write(row + 3u, atomic_add(raw.template load_as<T>(byte_offset), add_delta));
        out.write(row + 4u, atomic_sub(raw.template load_as<T>(byte_offset), sub_delta));
        out.write(row + 5u, atomic_exch(raw.template load_as<T>(byte_offset), replacement));
        if constexpr (integral) {
            out.write(row + 6u, atomic_CAS(raw.template load_as<T>(byte_offset), replacement, replacement + T(7)));
            out.write(row + 7u, atomic_CAS(raw.template load_as<T>(byte_offset), replacement, replacement + T(99)));
        }
    };
    Kernel observe = [](BufferVar<T> values, ByteBufferVar raw, BufferVar<T> out) {
        Uint i = dispatch_id();
        out.write(i * 2u, values.read(i));
        out.write(i * 2u + 1u, raw.template load_as<T>(i * uint(sizeof(T))));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 ocarina::format("compute-atomic-views-{}", type_name));
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    auto reader = compile_kernel(observe, ComputePipeline<>::capabilities(),
                                 ocarina::format("compute-atomic-observe-{}", type_name));
    const ComputePipeline<> reader_pipeline(reader.variant().compute);
    vector<T> actual_returns(count * rows * 2u), actual_observed(count * 2u);
    vector<T> actual_typed(initial.size()), actual_bytes(initial.size());
    Buffer<T> typed_view{typed, padding, count};
    ByteBuffer byte_view{bytes, padding * sizeof(T), count * sizeof(T)};
    // The second dispatch must observe the atomic writes before any host wait.
    if (!typed.copyFromData(initial.data(), std::span{initial}.size_bytes()))
        throw std::runtime_error("Failed to initialize typed");
    if (!bytes.copyFromData(initial.data(), std::span{initial}.size_bytes()))
        throw std::runtime_error("Failed to initialize bytes");
    for (const auto args = shader.encode(count, typed_view, byte_view, returns, T(4), T(2)); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    for (const auto args = reader.encode(count, typed_view, byte_view, observed); const auto &part : args.parts) {
        gpu << reader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!returns.copyToData(actual_returns)) throw std::runtime_error("Failed to read returns");
    if (!observed.copyToData(actual_observed)) throw std::runtime_error("Failed to read observed");
    if (!typed.copyToData(actual_typed)) throw std::runtime_error("Failed to read typed");
    if (!bytes.copyToData(actual_bytes)) throw std::runtime_error("Failed to read bytes");
    for (uint i = 0; i < count; ++i) {
        T start = initial[padding + i], replacement = T(i) + T(1000);
        T expected[]{start, T(start + T(3)), T(start + T(2)), replacement,
                     T(replacement + T(4)), T(replacement + T(2)), replacement, T(replacement + T(7))};
        for (uint resource = 0; resource < 2u; ++resource)
            for (uint row = 0; row < rows; ++row)
                check_value(actual_returns[i * rows * 2u + resource * rows + row], expected[row],
                            "atomic view return", i * rows * 2u + resource * rows + row);
        T final_value = integral ? T(replacement + T(7)) : replacement;
        check_value(actual_observed[i * 2u], final_value, "typed next dispatch", i);
        check_value(actual_observed[i * 2u + 1u], final_value, "byte next dispatch", i);
        initial[padding + i] = final_value;
    }
    for (uint i = 0; i < initial.size(); ++i) {
        check_value(actual_typed[i], initial[i], "typed contents and sentinels", i);
        check_value(actual_bytes[i], initial[i], "byte contents and sentinels", i);
    }
    std::cout << "atomic views / references / next dispatch: " << type_name << std::endl;
}

// All increments are exactly representable, including the floating-point case.
// Sorting old values checks atomicity without relying on invocation scheduling.
template<typename T>
void test_contended_add(HardwareExecutor &gpu, const char *type_name) {
    static constexpr uint count = 513u;
    T start = initial_value<T>(0u);
    T increment = std::is_floating_point_v<T> ? T(0.5f) : T(1);
    HardwareBuffer counter(3u, sizeof(T), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer bytes(3u * sizeof(T), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer returns(count * 2u, sizeof(T), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer observed(2u, sizeof(T), HardwareBuffer::Usage::StorageBuffer);
    array<T, 3> initial{T(123), start, T(456)};
    Kernel kernel = [](BufferVar<T> counter, ByteBufferVar raw, BufferVar<T> out, Var<T> delta) {
        Uint i = dispatch_id();
        out.write(i, counter.atomic(0u).fetch_add(delta));
        out.write(count + i, raw.template atomic<T>(0u).fetch_add(delta));
    };
    Kernel observe = [](BufferVar<T> counter, ByteBufferVar raw, BufferVar<T> out) {
        out.write(0u, counter.read(0u));
        out.write(1u, raw.template load_as<T>(0u));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 ocarina::format("compute-atomic-contention-{}", type_name));
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    auto reader = compile_kernel(observe, ComputePipeline<>::capabilities(),
                                 ocarina::format("compute-atomic-contention-read-{}", type_name));
    const ComputePipeline<> reader_pipeline(reader.variant().compute);
    vector<T> actual(count * 2u);
    array<T, 2> actual_observed{};
    array<T, 3> final_typed{}, final_bytes{};
    Buffer<T> view{counter, 1u, 1u};
    ByteBuffer raw_view{bytes, sizeof(T), sizeof(T)};
    if (!counter.copyFromData(initial.data(), std::span{initial}.size_bytes()))
        throw std::runtime_error("Failed to initialize counter");
    if (!bytes.copyFromData(initial.data(), std::span{initial}.size_bytes()))
        throw std::runtime_error("Failed to initialize bytes");
    for (const auto args = shader.encode(count, view, raw_view, returns, increment); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    for (const auto args = reader.encode(1u, view, raw_view, observed); const auto &part : args.parts) {
        gpu << reader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!returns.copyToData(actual)) throw std::runtime_error("Failed to read returns");
    if (!observed.copyToData(actual_observed)) throw std::runtime_error("Failed to read observed");
    if (!counter.copyToData(final_typed)) throw std::runtime_error("Failed to read counter");
    if (!bytes.copyToData(final_bytes)) throw std::runtime_error("Failed to read bytes");
    std::sort(actual.begin(), actual.begin() + count);
    std::sort(actual.begin() + count, actual.end());
    for (uint i = 0; i < count; ++i) {
        T expected = start + T(i) * increment;
        check_value(actual[i], expected, "typed contended old value", i);
        check_value(actual[count + i], expected, "byte contended old value", i);
    }
    initial[1] = start + T(count) * increment;
    check_value(actual_observed[0], initial[1], "typed contended next dispatch", 0u);
    check_value(actual_observed[1], initial[1], "byte contended next dispatch", 0u);
    for (uint i = 0; i < 3u; ++i) {
        check_value(final_typed[i], initial[i], "typed contended sentinels", i);
        check_value(final_bytes[i], initial[i], "byte contended sentinels", i);
    }
    std::cout << "contended add return permutation: " << type_name << std::endl;
}

template<typename T>
void test_contended_cas(HardwareExecutor &gpu, const char *type_name) {
    static constexpr uint count = 257u;
    HardwareBuffer counter(1u, sizeof(T), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer returns(count, sizeof(T), HardwareBuffer::Usage::StorageBuffer);
    Kernel kernel = [](BufferVar<T> counter, BufferVar<T> out, Var<T> compare) {
        Uint i = dispatch_id();
        out.write(i, atomic_CAS(counter.at(0u), compare, cast<T>(i + 1u)));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 ocarina::format("compute-atomic-cas-contention-{}", type_name));
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    T zero = T(0), winner = T(0);
    vector<T> actual(count);
    if (!counter.copyFromData(&zero, sizeof(zero))) throw std::runtime_error("Failed to initialize counter");
    for (const auto args = shader.encode(count, counter, returns, T(0)); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!counter.copyToData(&winner, sizeof(winner))) throw std::runtime_error("Failed to read counter");
    if (!returns.copyToData(actual)) throw std::runtime_error("Failed to read returns");
    if (winner < T(1) || winner > T(count)) {
        std::cerr << "CAS produced an invalid winner: " << winner << std::endl;
        std::exit(EXIT_FAILURE);
    }
    for (uint i = 0; i < count; ++i)
        check_value(actual[i], T(i + 1u) == winner ? T(0) : winner, "contended CAS old value", i);
    std::cout << "contended CAS unique winner: " << type_name << std::endl;
}

void test_bindless_byte_atomics(HardwareExecutor &gpu) {
    static constexpr uint count = 19u;
    constexpr uint view_prefix = 3u;
    static constexpr uint element_prefix = 2u;
    constexpr uint suffix = 4u;
    static constexpr uint total = view_prefix + element_prefix + count + suffix;
    constexpr uint sentinel = 0x13579bdfu;
    constexpr uint dummy_sentinel = 0x2468ace0u;
    HardwareBuffer dummy(total * sizeof(uint), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer storage(total * sizeof(uint), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer returns(count * 3u, sizeof(uint), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer observed(count, sizeof(uint), HardwareBuffer::Usage::StorageBuffer);
    BindlessArray bindless;
    auto dummy_slot = bindless.emplace(dummy);
    auto slot = bindless.emplace(ByteBuffer{storage, view_prefix * sizeof(uint),
                                             (element_prefix + count) * sizeof(uint)});
    check_value(uint(dummy_slot), 0u, "bindless dummy slot", 0u);
    check_value(uint(slot), 1u, "bindless atomic nonzero slot", 0u);
    vector<uint> initial(total, sentinel), dummy_initial(total, dummy_sentinel);
    for (uint i = 0; i < count; ++i) initial[view_prefix + element_prefix + i] = 100u + 7u * i;

    Kernel kernel = [&bindless](BufferVar<uint> out, Uint selected_slot) {
        Uint i = dispatch_id();
        Uint offset = (i + element_prefix) * uint(sizeof(uint));
        Uint compare = 100u + 7u * i;
        Uint replacement = 1000u + i;
        auto raw = bindless.byte_buffer_var(selected_slot);
        out.write(i * 3u, atomic_CAS(raw.load_as<uint>(offset), compare, replacement));
        out.write(i * 3u + 1u, atomic_CAS(raw.load_as<uint>(offset), compare, replacement + 99u));
        out.write(i * 3u + 2u, atomic_add(raw.load_as<uint>(offset), 5u));
    };
    Kernel observe = [&bindless](BufferVar<uint> out, Uint selected_slot) {
        Uint i = dispatch_id();
        Uint offset = (i + element_prefix) * uint(sizeof(uint));
        auto raw = bindless.byte_buffer_var(selected_slot);
        out.write(i, raw.load_as<uint>(offset));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "compute-atomic-bindless-byte");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    auto reader = compile_kernel(observe, ComputePipeline<>::capabilities(), "compute-atomic-bindless-byte-observe");
    const ComputePipeline<> reader_pipeline(reader.variant().compute);
    vector<uint> actual_returns(count * 3u), actual_observed(count), final_storage(total), final_dummy(total);
    if (!dummy.copyFromData(dummy_initial.data(), std::span{dummy_initial}.size_bytes()))
        throw std::runtime_error("Failed to initialize dummy");
    if (!storage.copyFromData(initial.data(), std::span{initial}.size_bytes()))
        throw std::runtime_error("Failed to initialize storage");
    for (const auto args = shader.encode(count, returns, uint(slot)); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    for (const auto args = reader.encode(count, observed, uint(slot)); const auto &part : args.parts) {
        gpu << reader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!returns.copyToData(actual_returns)) throw std::runtime_error("Failed to read returns");
    if (!observed.copyToData(actual_observed)) throw std::runtime_error("Failed to read observed");
    if (!storage.copyToData(final_storage)) throw std::runtime_error("Failed to read storage");
    if (!dummy.copyToData(final_dummy)) throw std::runtime_error("Failed to read dummy");
    for (uint i = 0; i < count; ++i) {
        uint replacement = 1000u + i;
        check_value(actual_returns[i * 3u], 100u + 7u * i, "bindless CAS success old value", i);
        check_value(actual_returns[i * 3u + 1u], replacement, "bindless CAS failure old value", i);
        check_value(actual_returns[i * 3u + 2u], replacement, "bindless add old value", i);
        check_value(actual_observed[i], replacement + 5u, "bindless next dispatch", i);
        initial[view_prefix + element_prefix + i] = replacement + 5u;
    }
    // The dummy slot plus both padding regions distinguish slot selection,
    // descriptor view offset, and byte offset within the selected view.
    for (uint i = 0; i < total; ++i) {
        check_value(final_storage[i], initial[i], "bindless view contents and sentinels", i);
        check_value(final_dummy[i], dummy_initial[i], "bindless unselected slot", i);
    }
    std::cout << "bindless byte atomics / offsets / next dispatch passed" << std::endl;
}

// A 64-bit literal must remain 64-bit before atomicSub negates it, including
// on Windows where unsigned long is only 32 bits.
void test_wide_literal_diagnostic(HardwareExecutor &gpu) {
    HardwareBuffer counter(1u, sizeof(ulong), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer bytes(sizeof(ulong), sizeof(std::byte), HardwareBuffer::Usage::StorageBuffer);
    HardwareBuffer returns(2u, sizeof(ulong), HardwareBuffer::Usage::StorageBuffer);
    Kernel kernel = [](BufferVar<ulong> counter, ByteBufferVar raw, BufferVar<ulong> out) {
        out.write(0u, atomic_sub(counter.at(0u), ulong(2)));
        out.write(1u, atomic_sub(raw.load_as<ulong>(0u), ulong(2)));
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "compute-atomic-wide-literal-diagnostic");
    const ComputePipeline<> shader_pipeline(shader.variant().compute);
    ulong initial = 1004u, final_typed = 0u, final_bytes = 0u;
    array<ulong, 2> old_values{};
    if (!counter.copyFromData(&initial, sizeof(initial))) throw std::runtime_error("Failed to initialize counter");
    if (!bytes.copyFromData(&initial, sizeof(initial))) throw std::runtime_error("Failed to initialize bytes");
    for (const auto args = shader.encode(1u, counter, bytes, returns); const auto &part : args.parts) {
        gpu << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                        args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    if (!returns.copyToData(old_values)) throw std::runtime_error("Failed to read returns");
    if (!counter.copyToData(&final_typed, sizeof(final_typed))) throw std::runtime_error("Failed to read counter");
    if (!bytes.copyToData(&final_bytes, sizeof(final_bytes))) throw std::runtime_error("Failed to read bytes");
    check_value(old_values[0], initial, "wide literal typed old value", 0u);
    check_value(old_values[1], initial, "wide literal byte old value", 0u);
    check_value(final_typed, initial - ulong(2), "wide literal typed subtraction", 0u);
    check_value(final_bytes, initial - ulong(2), "wide literal byte subtraction", 0u);
    std::cout << "wide literal subtraction diagnostic passed" << std::endl;
}

void test_compute_atomics(HardwareExecutor &gpu) {
    test_atomic_views<int>(gpu, "int");
    test_atomic_views<uint>(gpu, "uint");
    test_atomic_views<float>(gpu, "float");
    test_contended_add<uint>(gpu, "uint");
    test_contended_add<float>(gpu, "float");
    test_contended_cas<uint>(gpu, "uint");
    test_bindless_byte_atomics(gpu);
}

void test_int64_atomics(HardwareExecutor &gpu) {
    test_atomic_views<ulong>(gpu, "ulong");
    test_contended_add<ulong>(gpu, "ulong");
    test_contended_cas<ulong>(gpu, "ulong");
    test_wide_literal_diagnostic(gpu);
}

}// namespace

int main(int argc, char **argv) {
    const bool named_case = argc == 3 && std::string_view(argv[1]) == "--case";
    const std::string_view test_case = named_case ? argv[2] : "";
    if (argc != 1 && test_case != "compute" && test_case != "int64") {
        std::cerr << "usage: test-compute-atomic-parity [--case compute|int64]" << std::endl;
        return EXIT_FAILURE;
    }

    HardwareExecutor gpu;
    const auto caps = ComputePipeline<>::capabilities();
    const bool supports_int64 = caps.shaderInt64 && caps.shaderBufferInt64Atomics && caps.shaderSharedInt64Atomics;
    if (test_case == "int64") {
        if (skip_without_feature(supports_int64, "64-bit buffer atomics")) return 77;
        test_int64_atomics(gpu);
        std::cout << "64-bit buffer atomic parity checks passed" << std::endl;
        return EXIT_SUCCESS;
    }

    bool int64_atomics = false;
    if (!named_case) {
        int64_atomics = !skip_without_feature(supports_int64, "64-bit buffer atomics");
        const char *wide_literal = std::getenv("OCARINA_TEST_ATOMIC_WIDE_LITERAL");
        if (wide_literal && std::strcmp(wide_literal, "1") == 0) {
            if (int64_atomics) test_wide_literal_diagnostic(gpu);
            return EXIT_SUCCESS;
        }
    }
    test_compute_atomics(gpu);
    if (int64_atomics) test_int64_atomics(gpu);
    std::cout << "compute atomic parity checks passed" << std::endl;
}
