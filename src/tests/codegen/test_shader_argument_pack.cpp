//
// Created by GitHub Copilot on 2026/4/14.
//

#include <cstring>
#include <chrono>
#include <cstdlib>
#include <iostream>

#include "ast/function.h"
#include "dsl/dsl.h"
#include "rhi/resources/shader.h"

using namespace ocarina;

struct PackMetadataLeaf { float4 value; uint tag; };
OC_STRUCT(, PackMetadataLeaf, value, tag) {};
struct PackMetadataRecord { PackMetadataLeaf leaf; std::array<float2, 2u> coordinates; };
OC_STRUCT(, PackMetadataRecord, leaf, coordinates) {};

namespace {

[[nodiscard]] bool check_impl(bool condition, const char *expr) {
    if (!condition) {
        std::cerr << "FAILED: " << expr << std::endl;
    }
    return condition;
}

#define CHECK(...)                            \
    do {                                      \
        if (!check_impl((__VA_ARGS__), #__VA_ARGS__)) { \
            return false;                     \
        }                                     \
    } while (false)

template<typename T>
[[nodiscard]] T load_value(span<const std::byte> bytes, size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

[[nodiscard]] bool equal_float4(float4 lhs, float4 rhs) {
    return lhs.x == rhs.x && lhs.y == rhs.y && lhs.z == rhs.z && lhs.w == rhs.w;
}

[[nodiscard]] bool equal_uint2(uint2 lhs, uint2 rhs) {
    return lhs.x == rhs.x && lhs.y == rhs.y;
}

[[nodiscard]] bool test_exact_boundary() {
    Function function(Function::Tag::KERNEL);
    ShaderArgumentPack pack(&function);

    for (uint index = 0u; index < 16u; ++index) {
        pack << make_float4(static_cast<float>(index),
                            static_cast<float>(index) + 1.f,
                            static_cast<float>(index) + 2.f,
                            static_cast<float>(index) + 3.f);
    }

    CHECK(pack.blocks().size() == 16u);
    pack.move_argument_data();

    auto bytes = pack.argument_data();
    size_t payload_size = structure_size(pack.blocks());
    size_t expected_size = mem_offset(payload_size, alignof(uint3)) + sizeof(uint3);
    CHECK(bytes.size() == expected_size);
    CHECK(equal_float4(load_value<float4>(bytes, 0u), make_float4(0.f, 1.f, 2.f, 3.f)));
    CHECK(equal_float4(load_value<float4>(bytes, 15u * sizeof(float4)),
                       make_float4(15.f, 16.f, 17.f, 18.f)));
    CHECK(pack.ptr().size() == pack.blocks().size());
    return true;
}

[[nodiscard]] bool test_dynamic_overflow_storage() {
    Function function(Function::Tag::KERNEL);
    ShaderArgumentPack pack(&function);

    for (uint index = 0u; index < 17u; ++index) {
        pack << make_float4(static_cast<float>(index) + 0.25f,
                            static_cast<float>(index) + 1.25f,
                            static_cast<float>(index) + 2.25f,
                            static_cast<float>(index) + 3.25f);
    }

    CHECK(pack.blocks().size() == 17u);
    pack.move_argument_data();

    auto bytes = pack.argument_data();
    size_t payload_size = structure_size(pack.blocks());
    size_t expected_size = mem_offset(payload_size, alignof(uint3)) + sizeof(uint3);
    CHECK(bytes.size() == expected_size);
    CHECK(equal_float4(load_value<float4>(bytes, 0u), make_float4(0.25f, 1.25f, 2.25f, 3.25f)));
    CHECK(equal_float4(load_value<float4>(bytes, 16u * sizeof(float4)),
                       make_float4(16.25f, 17.25f, 18.25f, 19.25f)));
    CHECK(pack.ptr().size() == pack.blocks().size());
    return true;
}

// Match REBLUR's 832-byte constants, 28 flattened image descriptors and
// remaining POD/buffer arguments without loading an engine or GPU module.
void append_mixed_arguments(ShaderArgumentPack &pack) {
    std::array<uint4, 52u> constants;
    constants.fill(make_uint4(23u));
    pack << constants;
    for (uint image = 0u; image < 28u; ++image)
        pack << uint64_t(image + 1u) << uint64_t(image + 2u) << make_uint2(1920u, 1080u);
    static const BufferDesc<> descriptor{};
    for (uint buffer = 0u; buffer < 15u; ++buffer) pack << descriptor;
    pack << make_uint2(1920u, 1080u) << 3u << 1u << 0u;
    pack << make_float4x4(1.f) << make_float4x4(1.f);
    pack << std::array<float, 3u>{1.f, 2.f, 3.f} << std::array<float, 3u>{4.f, 5.f, 6.f};
    for (uint scalar = 0u; scalar < 17u; ++scalar) pack << float(scalar);
    pack << 1u << make_float4(2.f);
    for (uint flag = 0u; flag < 5u; ++flag) pack << flag;
}

[[nodiscard]] bool test_mixed_arguments_and_large_overflow() {
    Function function(Function::Tag::KERNEL);
    ShaderArgumentPack mixed(&function);
    append_mixed_arguments(mixed);
    CHECK(mixed.blocks().size() == 132u);
    mixed.move_argument_data();
    CHECK(load_value<uint4>(mixed.argument_data(), 0u).x == 23u);
    CHECK(mixed.ptr().size() == 132u);
    CHECK(mixed.argument_data().size() ==
          mem_offset(structure_size(mixed.blocks()), alignof(uint3)) + sizeof(uint3));
    for (size_t i = 0u, offset = 0u; i < mixed.blocks().size(); ++i) {
        const auto &block = mixed.blocks()[i];
        offset = mem_offset(offset, block.alignment);
        CHECK(std::memcmp(mixed.argument_data().data() + offset, block.address, block.size) == 0);
        offset += block.size;
    }
    ShaderArgumentPack overflow(&function);
    for (uint i = 0u; i < 257u; ++i) overflow << make_float4(float(i));
    overflow.move_argument_data();
    CHECK(load_value<float4>(overflow.argument_data(), 0u).x == 0.f);
    CHECK(load_value<float4>(overflow.argument_data(), 256u * sizeof(float4)).x == 256.f);
    return true;
}

[[nodiscard]] bool test_warm_metadata_then_new_kernel() {
    Function warm_function(Function::Tag::KERNEL);
    PackMetadataRecord value{};
    for (uint i = 0u; i < 2u; ++i) {
        ShaderArgumentPack pack(&warm_function);
        pack << value;
        pack.move_argument_data();
    }
    Kernel kernel = [](Var<PackMetadataRecord> record) {
        Var<PackMetadataLeaf> leaf = record.leaf;
        Float sum = leaf.value.x + record.coordinates[0u].x;
        sum = sum + leaf.tag.cast<float>();
    };
    const Type *leaf = Type::of<PackMetadataLeaf>(), *record = Type::of<PackMetadataRecord>();
    bool found_leaf = false, found_record = false;
    kernel.function()->for_each_structure([&](const Type *type) {
        found_leaf |= type == leaf;
        found_record |= type == record;
    });
    CHECK(found_leaf && found_record);
    CHECK(leaf->members().size() == 2u && record->members().size() == 2u);
    CHECK(leaf->members()[0u] == Type::of<float4>() && leaf->members()[1u] == Type::of<uint>());
    CHECK(record->members()[0u] == leaf && record->members()[1u] == Type::of<std::array<float2, 2u>>());
    return true;
}

template<PrecisionPolicy Policy>
[[nodiscard]] bool test_real_storage_policy() {
    Function function(Function::Tag::KERNEL);
    function.set_storage_policy({.policy = Policy, .allow_real_in_storage = false});
    ShaderArgumentPack pack(&function);
    real scalar{1.5f};
    Vector<real, 2u> vector{real{2.25f}, real{3.5f}};
    pack << scalar << vector;
    pack.move_argument_data();
    const auto expected_scalar = to_storage_value<Policy>(scalar);
    const auto expected_vector = to_storage_value<Policy>(vector);
    CHECK(pack.blocks().size() == 2u);
    CHECK(pack.blocks()[0u].size == sizeof(expected_scalar) && pack.blocks()[1u].size == sizeof(expected_vector));
    CHECK(std::memcmp(pack.argument_data().data(), &expected_scalar, sizeof(expected_scalar)) == 0);
    const size_t vector_offset = mem_offset(sizeof(expected_scalar), alignof(decltype(expected_vector)));
    CHECK(std::memcmp(pack.argument_data().data() + vector_offset, &expected_vector, sizeof(expected_vector)) == 0);
    return true;
}

void benchmark_argument_pack() {
    Function function(Function::Tag::KERNEL);
    static const BufferDesc<> descriptor{};
    auto measure = [&](const char *name, auto encode) {
        uint64_t checksum = 0u;
        for (uint warmup = 0u; warmup < 64u; ++warmup) {
            auto pack = make_shared<ShaderArgumentPack>(&function);
            encode(*pack); pack->move_argument_data();
        }
        const auto start = std::chrono::steady_clock::now();
        for (uint iteration = 0u; iteration < 10000u; ++iteration) {
            auto pack = make_shared<ShaderArgumentPack>(&function);
            encode(*pack); pack->move_argument_data();
            checksum += load_value<uint>(pack->argument_data(), 0u) + pack->argument_data().size();
        }
        const double milliseconds = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        std::cout << "argument_pack_cpu case=" << name << " packs=10000 object_bytes="
                  << sizeof(ShaderArgumentPack) << " elapsed_ms=" << milliseconds
                  << " ns_per_pack=" << milliseconds * 100.f << " checksum=" << checksum << '\n';
    };
    measure("mixed_reblur_shape", append_mixed_arguments);
    // Equal block count; direct buffer descriptors never use POD overflow storage.
    measure("buffer_only_negative", [&](ShaderArgumentPack &pack) {
        for (uint i = 0u; i < 132u; ++i) pack << descriptor;
    });
}

}// namespace

int main() {
    bool passed = true;
    passed = test_exact_boundary() && passed;
    passed = test_dynamic_overflow_storage() && passed;
    passed = test_mixed_arguments_and_large_overflow() && passed;
    passed = test_warm_metadata_then_new_kernel() && passed;
    passed = test_real_storage_policy<PrecisionPolicy::force_f16>() && passed;
    passed = test_real_storage_policy<PrecisionPolicy::force_f32>() && passed;
    passed = test_real_storage_policy<PrecisionPolicy::force_f16>() && passed;
    passed = test_real_storage_policy<PrecisionPolicy::force_f32>() && passed;
    if (!passed) {
        return 1;
    }
    std::cout << "shader argument pack test passed" << std::endl;
    if (std::getenv("OC_SHADER_ARGUMENT_PACK_BENCHMARK")) benchmark_argument_pack();
    return 0;
}
