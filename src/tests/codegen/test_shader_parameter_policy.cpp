#include "tests/backend_test.h"
#include <cmath>
#include <iostream>

#include "core/type_system/precision_policy.h"
#include "math/real.h"

using namespace ocarina;

struct ShaderParamLeaf {
    real roughness;
    Vector<real, 2> uv;
};

OC_STRUCT(, ShaderParamLeaf, roughness, uv) {
};

struct ShaderParamRecord {
    ShaderParamLeaf leaf;
    ocarina::array<real, 2> weights;
    float extra;
};

OC_STRUCT(, ShaderParamRecord, leaf, weights, extra) {
};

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

[[nodiscard]] StoragePrecisionPolicy make_policy(PrecisionPolicy policy) {
    return StoragePrecisionPolicy{.policy = policy, .allow_real_in_storage = false};
}

[[nodiscard]] float precision_epsilon(PrecisionPolicy policy) {
    return policy == PrecisionPolicy::force_f16 ? 2e-2f : 1e-5f;
}

[[nodiscard]] const char *precision_suffix(PrecisionPolicy policy) {
    return policy == PrecisionPolicy::force_f16 ? "f16" : "f32";
}

[[nodiscard]] ShaderParamRecord make_param_record(float base) {
    return ShaderParamRecord{
        .leaf = ShaderParamLeaf{
            .roughness = real{base + 0.1875f},
            .uv = Vector<real, 2>{real{base + 1.3125f}, real{base + 2.4375f}}},
        .weights = {real{base + 3.5625f}, real{base + 4.6875f}},
        .extra = base + 5.8125f};
}

[[nodiscard]] bool close_float(float lhs, float rhs, float eps) {
    return std::abs(lhs - rhs) <= eps;
}

[[nodiscard]] bool equal_float4(float4 lhs, float4 rhs, float eps) {
    return close_float(lhs.x, rhs.x, eps) &&
           close_float(lhs.y, rhs.y, eps) &&
           close_float(lhs.z, rhs.z, eps) &&
           close_float(lhs.w, rhs.w, eps);
}

[[nodiscard]] float4 expected_output(real bias, const ShaderParamRecord &param) {
    return make_float4(static_cast<float>(bias) + static_cast<float>(param.leaf.roughness),
                       static_cast<float>(param.leaf.uv.x) + static_cast<float>(param.weights[0]),
                       static_cast<float>(param.leaf.uv.y) + static_cast<float>(param.weights[1]),
                       param.extra);
}

[[nodiscard]] bool test_shader_parameter_policy(PrecisionPolicy precision) {
    StoragePrecisionPolicy policy = make_policy(precision);
    string suffix = precision_suffix(precision);
    HardwareBuffer output(1u, sizeof(float4), HardwareBuffer::Usage::StorageBuffer);
    vector<float4> host_output(1u, make_float4(0.f));
    real bias{3.28125f};
    ShaderParamRecord param = make_param_record(7.125f);

    StoragePrecisionPolicy previous_policy = global_storage_policy();
    set_global_storage_policy(policy);

    Callable callable = [](Var<real> bias_value, Var<ShaderParamRecord> param_value) {
        return make_float4(cast<float>(bias_value + param_value.leaf.roughness),
                           cast<float>(param_value.leaf.uv.x + param_value.weights[0]),
                           cast<float>(param_value.leaf.uv.y + param_value.weights[1]),
                           param_value.extra);
    };

    Kernel kernel = [&](Var<real> bias_value, Var<ShaderParamRecord> param_value, BufferVar<float4> output_buffer) {
        Uint index = dispatch_id();
        $if(index == 0u) {
            Float4 value = callable(bias_value, param_value);
            output_buffer.write(0u, value);
        };
    };
    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(), "test_shader_parameter_policy_" + suffix);
    const ComputePipeline<> shader_pipeline(shader.variant().compute);

    set_global_storage_policy(previous_policy);
    // The compiled ABI must survive subsequent edits to the source function.
    kernel.function()->set_storage_policy(make_policy(precision == PrecisionPolicy::force_f16
                                                         ? PrecisionPolicy::force_f32
                                                         : PrecisionPolicy::force_f16));

    HardwareExecutor stream;
    for (const auto args = shader.encode(1u, bias, param, output); const auto &part : args.parts) {
        stream << shader_pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                           args.arguments, args.address_offset, args.pointers);
    }
    stream.commit().wait();
    if (!output.copyToData(host_output)) throw std::runtime_error("Failed to read output");

    CHECK(equal_float4(host_output[0], expected_output(bias, param), precision_epsilon(precision)));
    return true;
}

}// namespace

int main() {
    bool passed = true;
    passed = test_shader_parameter_policy(PrecisionPolicy::force_f16) && passed;
    passed = test_shader_parameter_policy(PrecisionPolicy::force_f32) && passed;
    if (!passed) {
        return 1;
    }
    std::cout << "shader parameter policy test passed" << std::endl;
    return 0;
}
