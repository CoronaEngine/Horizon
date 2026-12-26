#include "dsl/compiler/compute.h"

#include <cstring>
#include <iostream>
#include <limits>

#include "ast/function.h"
#include "generator/ast_to_cpp_source.h"

using namespace ocarina;

namespace {

static_assert(!std::is_constructible_v<KernelProgram<void(uint64_t)>, std::shared_ptr<Function>,
                                       const TargetCapabilities &, const string &, ShaderCompileOptions>);
template<class T>
concept ExposesEncoderState = requires(T &args) { args.push; } ||
                              requires(T &args) { args.software_trace; } ||
                              requires(T &args) { args.allocate(1u, 4u); };
static_assert(!ExposesEncoderState<DispatchArguments>);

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

[[nodiscard]] bool test_exact_boundary() {
    ShaderArgumentPack pack(PrecisionPolicy::force_f32);

    for (uint index = 0u; index < 16u; ++index) {
        pack << make_float4(static_cast<float>(index),
                            static_cast<float>(index) + 1.f,
                            static_cast<float>(index) + 2.f,
                            static_cast<float>(index) + 3.f);
    }

    auto bytes = pack.argument_data();
    CHECK(bytes.size() == 16u * sizeof(float4));
    CHECK(equal_float4(load_value<float4>(bytes, 0u), make_float4(0.f, 1.f, 2.f, 3.f)));
    CHECK(equal_float4(load_value<float4>(bytes, 15u * sizeof(float4)),
                       make_float4(15.f, 16.f, 17.f, 18.f)));
    return true;
}

[[nodiscard]] bool test_dynamic_overflow_storage() {
    ShaderArgumentPack pack(PrecisionPolicy::force_f32);

    for (uint index = 0u; index < 17u; ++index) {
        pack << make_float4(static_cast<float>(index) + 0.25f,
                            static_cast<float>(index) + 1.25f,
                            static_cast<float>(index) + 2.25f,
                            static_cast<float>(index) + 3.25f);
    }

    auto bytes = pack.argument_data();
    CHECK(bytes.size() == 17u * sizeof(float4));
    CHECK(equal_float4(load_value<float4>(bytes, 0u), make_float4(0.25f, 1.25f, 2.25f, 3.25f)));
    CHECK(equal_float4(load_value<float4>(bytes, 16u * sizeof(float4)),
                       make_float4(16.25f, 17.25f, 18.25f, 19.25f)));
    return true;
}

[[nodiscard]] bool test_ulong_literal_source() {
    struct LiteralSource final : AstToCppSource {
        LiteralSource() : AstToCppSource(false) {}
        using AstToCppSource::visit;
    } source;

    const auto max_value = std::numeric_limits<ocarina::ulong>::max();
    LiteralExpr scalar(Type::of<ocarina::ulong>(), max_value);
    source.visit(&scalar);
    CHECK(source.scratch().view() == "18446744073709551615ull");

    source.scratch().clear();
    LiteralExpr vector(Type::of<ulong2>(), make_ulong2(ocarina::ulong{4294967296ull}, max_value));
    source.visit(&vector);
    CHECK(source.scratch().view() == "oc_ulong2(4294967296ull,18446744073709551615ull)");
    return true;
}

}// namespace

int main() {
    bool passed = true;
    passed = test_exact_boundary() && passed;
    passed = test_dynamic_overflow_storage() && passed;
    passed = test_ulong_literal_source() && passed;
    if (!passed) {
        return 1;
    }
    std::cout << "shader argument pack test passed" << std::endl;
    return 0;
}
