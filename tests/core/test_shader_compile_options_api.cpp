#include "dsl/compiler/compute.h"

#include <concepts>
#include <type_traits>
#include <utility>

namespace {

using namespace ocarina;
using TestKernel = Kernel<void()>;
using TestShader = KernelProgram<void()>;

static_assert(requires(const TargetCapabilities &caps, const TestKernel &kernel, const string &desc, ShaderCompileOptions options) {
    { compile_kernel(kernel, caps) } -> std::same_as<TestShader>;
    { compile_kernel(kernel, caps, desc) } -> std::same_as<TestShader>;
    { compile_kernel(kernel, caps, {}) } -> std::same_as<TestShader>;
    { compile_kernel(kernel, caps, desc, options) } -> std::same_as<TestShader>;
    { trace_capabilities(caps) } -> std::same_as<TraceCapabilities>;
});

static_assert(requires(const TargetCapabilities &caps, TestKernel &&kernel, const string &desc, ShaderCompileOptions options) {
    async_compile_kernel(std::move(kernel), caps);
    async_compile_kernel(std::move(kernel), caps, desc);
    async_compile_kernel(std::move(kernel), caps, {});
    { async_compile_kernel(std::move(kernel), caps, desc, options) }
        -> std::same_as<decltype(async_compile_kernel(std::move(kernel), caps))>;
});

static_assert(requires(const TestShader &shader) {
    { shader.requested_options() } -> std::same_as<ShaderCompileOptions>;
    { shader.execution_mode() } -> std::same_as<ShaderExecutionMode>;
    { shader.variant() } -> std::same_as<const KernelVariant &>;
    { shader.encode(1u) } -> std::same_as<DispatchArguments>;
});
static_assert(std::is_constructible_v<::ComputePipeline<>, ::ComputePipeline<>::RuntimeShader>);

}// namespace
