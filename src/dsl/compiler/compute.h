#pragma once

#include "dsl/dsl.h"
#include "dsl/arguments/resources.h"
#include "dsl/arguments/dynamic_buffer.h"
#include "dsl/arguments/counted_buffer.h"
#include "dsl/arguments/scene.h"
#include "shader_files.h"
#include "ast/shader_compile_options.h"
#include "generator/slang/slang_compiler.h"
#include "generator/uniforms.h"
#include <functional>
#include <future>
#include <memory>
#include <span>

namespace ocarina {

using TargetCapabilities = ::ComputePipeline<>::Capabilities;
[[nodiscard]] TraceCapabilities trace_capabilities(const TargetCapabilities &caps);
[[nodiscard]] ShaderExecutionMode select_mode(const Function &function, ShaderCompileOptions options,
                                              const TargetCapabilities &caps, const string &name = {});

class ShaderArgumentPack {
    PrecisionPolicy precision_;
    vector<std::byte> argument_data_;
    std::vector<std::pair<size_t, MemoryBlock>> resources_;

    template<typename T>
    void _append_pod_bytes(const T &arg) {
        static_assert(std::is_standard_layout_v<T> && std::is_trivially_destructible_v<T>);
        push_memory_block({std::addressof(arg), sizeof(T), alignof(T), Type::of<T>()->max_member_size()});
    }

    template<typename T>
    requires std::is_standard_layout_v<std::remove_cvref_t<T>> &&
             std::is_trivially_destructible_v<std::remove_cvref_t<T>>
    void _encode_pod_type(T &&arg) {
        if constexpr (is_dynamic_size_v<T>) {
            switch (precision_) {
                case PrecisionPolicy::force_f16: {
                    auto param = resolved_storage<T, PrecisionPolicy::force_f16>::encode(OC_FORWARD(arg));
                    _append_pod_bytes(param);
                    return;
                }
                case PrecisionPolicy::force_f32: {
                    auto param = resolved_storage<T, PrecisionPolicy::force_f32>::encode(OC_FORWARD(arg));
                    _append_pod_bytes(param);
                    return;
                }
                default:
                    return;
            }
        }
        _append_pod_bytes(arg);
    }

public:
    explicit ShaderArgumentPack(PrecisionPolicy precision) : precision_(precision) {}

    // Copy each argument while its source is alive. Resource owners stay with
    // the invocation. Dispatch dimensions are supplied separately to Horizon.
    void push_memory_block(const MemoryBlock &block) {
        if (!block.size) return;
        if (!block.address || !block.alignment) throw std::invalid_argument("Invalid shader argument");
        const size_t offset = mem_offset(argument_data_.size(), block.alignment);
        if (offset > UINT32_MAX || block.size > UINT32_MAX - offset)
            throw std::length_error("Shader argument block exceeds the public buffer size limit");
        argument_data_.resize(offset + block.size);
        oc_memcpy(argument_data_.data() + offset, block.address, block.size);
        if (block.resource) resources_.emplace_back(offset, block);
    }

    [[nodiscard]] const auto &resources() const noexcept { return resources_; }
    [[nodiscard]] span<const std::byte> argument_data() const noexcept { return argument_data_; }

    template<typename T>
    ShaderArgumentPack &operator<<(T &&arg) {
        if constexpr (is_param_struct_v<T>) {
            using arg_type = std::remove_cvref_t<T>;
            using Tuple = ocarina::struct_member_tuple_t<arg_type>;
            const std::byte *head = reinterpret_cast<const std::byte *>(addressof(arg));
            traverse_tuple(Tuple{}, [&]<typename Elm>(const Elm &_, uint index) {
                constexpr auto offset_array = ocarina::struct_member_tuple<arg_type>::offset_array;
                uint offset = offset_array[index];
                const std::byte *addr = head + offset;
                const Elm &elm = reinterpret_cast<const Elm &>(*addr);
                *this << elm;
            });
        } else if constexpr (requires { arg.memory_block(); }) {
            push_memory_block(arg.memory_block());
        } else {
            _encode_pod_type(OC_FORWARD(arg));
        }
        return *this;
    }
};

// Compiled code and immutable metadata. Pipeline ownership stays with the caller.
struct KernelVariant {
    string key;
    ::ComputePipeline<>::RuntimeShader compute;
    ::RayTracePipeline<>::RuntimeShader rays;
};

struct DispatchArguments : detail::ArgumentData {
    struct Part {
        ktm::uvec3 groups;
        detail::Bytes push;
    };
    std::vector<Part> parts;
};

namespace detail {
struct KernelCode;
std::shared_ptr<SlangShaderCompiler> shader_compiler(const TargetCapabilities &caps);
std::shared_ptr<KernelCode> compile_code(shared_ptr<Function> fn, const TargetCapabilities &caps,
                                         ShaderCompileOptions options, const string &name);
const KernelVariant &select_variant(KernelCode &code);
const KernelVariant *static_variant(const KernelCode &code) noexcept;
ShaderExecutionMode execution_mode(const KernelCode &code);
const UniformLayout &kernel_uniforms(const KernelCode &code);
DispatchArguments encode_dispatches(const KernelCode &code, ShaderArgumentPack &pack, uint3 dim,
                                    const std::vector<std::byte> &uniforms);

template<class Formal, class Actual>
void encode_argument(ShaderArgumentPack &pack, const Actual &value) {
    using T = std::remove_cvref_t<Formal>;
    if constexpr (std::is_same_v<T, Actual>) {
        pack << value;
    } else if constexpr (requires { value.typed(); }) {
        static_assert(std::same_as<T, std::remove_cvref_t<decltype(value.typed())>>);
        pack << value.typed();
    } else {
        // The signature determines the interpretation of native buffers and images.
        pack << static_cast<T>(value);
    }
}
}// namespace detail

template<class Signature>
class KernelProgram;

template<class T>
[[nodiscard]] KernelProgram<T> compile_kernel(const Kernel<T> &kernel, const TargetCapabilities &caps,
                                             const string &name = {}, ShaderCompileOptions options = {});

template<class... Args>
class KernelProgram<void(Args...)> {
    std::shared_ptr<detail::KernelCode> code_;
    ShaderCompileOptions options_{};
    PrecisionPolicy precision_{};
    std::vector<std::byte> uniforms_;

    // Only the typed factory can pair a kernel signature with a function.
    template<class T>
    friend KernelProgram<T> compile_kernel(const Kernel<T> &, const TargetCapabilities &,
                                           const string &, ShaderCompileOptions);
    KernelProgram(const Kernel<void(Args...)> &kernel, const TargetCapabilities &caps,
                  const string &name, ShaderCompileOptions options)
        : code_(detail::compile_code(kernel.function(), caps, options, name)), options_(options),
          precision_(kernel.function()->storage_policy().policy), uniforms_(detail::kernel_uniforms(*code_).value_size) {}

public:
    KernelProgram() = default;
    // Returns a borrowed variant only when compilation fully resolved it.
    // Never evaluate a host condition speculatively during preparation.
    [[nodiscard]] const KernelVariant *static_variant() const & noexcept {
        return code_ ? detail::static_variant(*code_) : nullptr;
    }
    const KernelVariant *static_variant() const && = delete;
    [[nodiscard]] ShaderCompileOptions requested_options() const noexcept { return options_; }
    [[nodiscard]] ShaderExecutionMode execution_mode() const {
        if (!code_) throw std::logic_error("Uninitialized kernel");
        return detail::execution_mode(*code_);
    }

    // Query once per invocation. This is the only operation that evaluates host branches.
    [[nodiscard]] KernelVariant variant() const && { return this->variant(); }
    [[nodiscard]] const KernelVariant &variant() const & {
        if (!code_) throw std::logic_error("Uninitialized kernel");
        return detail::select_variant(*code_);
    }

    template<class T>
    void set(const Var<T> &uniform, const T &value) {
        if (!code_) throw std::logic_error("Uninitialized kernel");
        detail::kernel_uniforms(*code_).set_value(uniforms_, uniform.expression(), &value, sizeof(T), "Kernel");
    }

    template<class... Values>
    [[nodiscard]] DispatchArguments encode(uint3 dim, const Values &...values) const {
        static_assert(sizeof...(Args) == sizeof...(Values), "Kernel argument count mismatch");
        if (!code_) throw std::logic_error("Uninitialized kernel");
        ShaderArgumentPack pack(precision_);
        (detail::encode_argument<Args>(pack, values), ...);
        return detail::encode_dispatches(*code_, pack, dim, uniforms_);
    }

    template<class... Values>
    [[nodiscard]] DispatchArguments encode(uint2 dim, const Values &...values) const {
        return encode(make_uint3(dim, 1u), values...);
    }
    template<class... Values>
    [[nodiscard]] DispatchArguments encode(uint dim, const Values &...values) const {
        return encode(make_uint3(dim, 1u, 1u), values...);
    }
};

template<class T>
[[nodiscard]] KernelProgram<T> compile_kernel(const Kernel<T> &kernel, const TargetCapabilities &caps,
                                             const string &name, ShaderCompileOptions options) {
    return KernelProgram<T>{kernel, caps, name, options};
}

// Supplied by the host. parallel invokes up to 'workers' consumers (including
// the caller), joins them and propagates failures. submit takes one owned task.
// Bind a static table before compilation and unbind after draining the host.
struct KernelExecutor {
    void (*parallel)(unsigned workers, const std::function<void()> &consume);
    bool (*submit)(std::function<void()> task);
};
void set_kernel_executor(const KernelExecutor *executor) noexcept;
namespace detail {
void schedule_kernel_compile(std::function<void()> task);
}

// Build the EDSL graphs on the owner thread first. Each task may compile an
// independent graph into a distinct destination. All jobs finish before return.
// The worker limit includes the caller. One worker preserves serial compilation.
void compile_independent_kernels(std::span<const std::function<void()>> jobs, unsigned workers);

template<class T>
[[nodiscard]] auto async_compile_kernel(Kernel<T> &&kernel, TargetCapabilities caps,
                                        string name = {}, ShaderCompileOptions options = {}) {
    auto task = std::make_shared<std::packaged_task<KernelProgram<T>()>>(
        [kernel = ocarina::move(kernel), caps, name = std::move(name), options] {
            return compile_kernel(kernel, caps, name, options);
        });
    auto result = task->get_future().share();
    detail::schedule_kernel_compile([task] { (*task)(); });
    return result;
}
}// namespace ocarina
