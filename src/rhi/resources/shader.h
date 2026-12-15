//
// Created by Zero on 09/07/2022.
//

#pragma once

#include "rhi/device.h"
#include "buffer.h"
#include "generator/uniforms.h"
#include "rhi/rtx/accel.h"
#include "rhi/resources/bindless_array.h"
#include "stream.h"
#include "rhi/command.h"
#include "core/concepts.h"
#include "core/util/util.h"

namespace ocarina {

namespace detail {
template<typename T>
class shader_buffer_argument {
private:
    BufferDesc<T> descriptor_{};

public:
    shader_buffer_argument() = default;

    shader_buffer_argument(const Buffer<T> &buffer) noexcept
        : descriptor_(buffer.descriptor()) {}

    shader_buffer_argument(const BufferView<T> &buffer) noexcept
        : descriptor_(buffer.descriptor()) {}

    template<typename U>
    shader_buffer_argument(const DynamicBuffer<U> &buffer) noexcept {
        OC_ASSERT(buffer.layout() == DynamicBufferLayout::AOS);
        const bool logical_match = buffer.logical_type() == Type::of<T>();
        const bool storage_match = buffer.element_stride() == sizeof(T) &&
                                   buffer.element_alignment() == alignof(T);
        OC_ASSERT(logical_match || storage_match);
        descriptor_.handle = reinterpret_cast<T *>(buffer.handle());
        descriptor_.offset = 0u;
        descriptor_.size = buffer.size();
    }

    [[nodiscard]] MemoryBlock memory_block() const noexcept {
        return {&descriptor_, sizeof(descriptor_), alignof(decltype(descriptor_)), sizeof(handle_ty)};
    }
};

template<typename T>
struct is_shader_buffer_argument : std::false_type {};

template<typename T>
struct is_shader_buffer_argument<shader_buffer_argument<T>> : std::true_type {};

template<typename T>
constexpr bool is_shader_buffer_argument_v = is_shader_buffer_argument<std::remove_cvref_t<T>>::value;

template<typename T>
struct prototype_to_shader_invocation {
    using type = const T &;
};

template<typename T>
struct prototype_to_shader_invocation<Buffer<T>> {
    using type = shader_buffer_argument<T>;
};

template<>
struct prototype_to_shader_invocation<Texture3D> {
    using type = const Texture3D &;
};

template<>
struct prototype_to_shader_invocation<BindlessArray> {
    using type = const BindlessArray &;
};

}// namespace detail

template<typename T>
using prototype_to_shader_invocation_t = typename detail::prototype_to_shader_invocation<T>::type;

class OC_RHI_API ShaderArgumentPack {
private:
    static constexpr auto Size = 256;
    ocarina::vector<void *> args_;
    ocarina::array<std::byte, Size> pod_data_{};
    ocarina::list<ocarina::vector<std::byte>> dynamic_pod_data_;
    const Function *function_{};
    size_t cursor_{};
    ocarina::vector<MemoryBlock> blocks_;
    ocarina::vector<std::byte> argument_data_;
    struct AccelArgument {
        size_t block_index;
        size_t offset{};
    };
    ocarina::vector<AccelArgument> accel_arguments_;

private:
    template<typename T>
    void _append_pod_bytes(const T &arg) noexcept {
        using raw_t = std::remove_cvref_t<T>;
        static_assert(std::is_standard_layout_v<raw_t>);
        static_assert(std::is_trivially_destructible_v<raw_t>);

        auto aligned_cursor = mem_offset(cursor_, alignof(raw_t));
        auto end_cursor = aligned_cursor + sizeof(raw_t);
        const std::byte *dst_ptr = nullptr;
        if (end_cursor <= Size) {
            dst_ptr = pod_data_.data() + aligned_cursor;
            cursor_ = end_cursor;
            oc_memcpy(const_cast<std::byte *>(dst_ptr), addressof(arg), sizeof(raw_t));
        } else {
            auto &storage = dynamic_pod_data_.emplace_back();
            storage.resize(sizeof(raw_t));
            oc_memcpy(storage.data(), addressof(arg), sizeof(raw_t));
            dst_ptr = storage.data();
        }
        push_memory_block({dst_ptr, sizeof(raw_t), alignof(raw_t), Type::of<raw_t>()->max_member_size()});
    }

    template<typename T>
    requires std::is_standard_layout_v<std::remove_cvref_t<T>> &&
             std::is_trivially_destructible_v<std::remove_cvref_t<T>>
    void _encode_pod_type(T &&arg, const Type *type = nullptr) noexcept {
        if constexpr (is_dynamic_size_v<T>) {
            switch (function_->storage_policy().policy) {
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

    template<typename TBuffer>
    void _encode_buffer(const TBuffer &buffer) noexcept {
        push_memory_block(buffer.memory_block());
    }

    void _encode_texture3d(const Texture3D &texture) noexcept;
    void _encode_texture2d(const Texture2D &texture) noexcept;
    void _encode_bindless_array(const BindlessArray &bindless_array) noexcept;
    void _encode_accel(const Accel &accel) noexcept {
        push_memory_block(accel.memory_block(), true);
    }

public:
    explicit ShaderArgumentPack(const Function *f = nullptr) : function_(f) {}
    [[nodiscard]] span<void *> ptr() noexcept { return args_; }
    [[nodiscard]] bool has_accel_arguments() const noexcept { return !accel_arguments_.empty(); }
    [[nodiscard]] size_t num() const noexcept { return args_.size(); }
    void clear() noexcept {
        cursor_ = 0;
        args_.clear();
        blocks_.clear();
        accel_arguments_.clear();
        dynamic_pod_data_.clear();
    }

    [[nodiscard]] const Function &function() const noexcept {
        return *function_;
    }

    void push_memory_block(const MemoryBlock &block, bool accel = false) noexcept {
        if (accel) accel_arguments_.push_back({blocks_.size()});
        if (!function_->is_raytracing()) {
            args_.push_back(const_cast<void *>(block.address));
        }
        add_block(block);
    }

    void add_block(const MemoryBlock &block) noexcept {
        blocks_.push_back(block);
    }

    /// move exterior data of temporary variable to argument data
    void move_argument_data() noexcept {
        uint size = structure_size(blocks_);
        if (!function_->is_raytracing()) {
            size = mem_offset(size, alignof(uint3)) + sizeof(uint3);
        }
        argument_data_.resize(size);
        size_t offset = 0;
        size_t block_index = 0;
        size_t accel_index = 0;
        args_.clear();
        auto head = reinterpret_cast<std::byte *>(argument_data_.data());
        for (const MemoryBlock &block : blocks_) {
            offset = mem_offset(offset, block.alignment);
            if (accel_index < accel_arguments_.size() &&
                accel_arguments_[accel_index].block_index == block_index) {
                accel_arguments_[accel_index++].offset = offset;
            }

            oc_memcpy(head + offset,
                      block.address, block.size);
            if (!function_->is_raytracing()) {
                args_.push_back(reinterpret_cast<void *>(head + offset));
            }
            offset += block.size;
            ++block_index;
        }
    }

    // AS builds/rebuilds can replace their native handle earlier in this command
    // batch. Resolve only those handles into the command's private snapshot:
    // a reusable ShaderInvoke may be submitted on different host threads.
    // The shared snapshot remains immutable, including its ordinary arguments.
    // The caller keeps the referenced AS alive, as for other dispatch resources.
    void refresh_accel_arguments(span<std::byte> data) const noexcept {
        for (const auto &argument : accel_arguments_) {
            const auto &block = blocks_[argument.block_index];
            oc_memcpy(data.data() + argument.offset, block.address, block.size);
        }
    }

    [[nodiscard]] span<const std::byte> argument_data() const noexcept { return argument_data_; }

    [[nodiscard]] span<const MemoryBlock> blocks() noexcept { return blocks_; }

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
        } else if constexpr (is_buffer_v<T> || is_buffer_proxy_v<T> || detail::is_shader_buffer_argument_v<T>) {
            _encode_buffer(OC_FORWARD(arg));
        } else if constexpr (is_texture3d_v<T>) {
            _encode_texture3d(OC_FORWARD(arg));
        } else if constexpr (is_texture2d_v<T>) {
            _encode_texture2d(OC_FORWARD(arg));
        } else if constexpr (is_accel_v<T>) {
            _encode_accel(OC_FORWARD(arg));
        } else if constexpr (is_bindless_array_v<T>) {
            _encode_bindless_array(OC_FORWARD(arg));
        } else {
            _encode_pod_type(OC_FORWARD(arg));
        }
        return *this;
    }
};

using ArgumentList = ShaderArgumentPack;

class ShaderInvoke {
private:
    SP<ShaderArgumentPack> argument_list_;
    handle_ty shader_entry_;
    // Snapshot of the shader's bound uniform values: the dispatch command owns
    // them, so later set() calls only affect later invocations.
    ocarina::vector<std::byte> uniforms_;

public:
    ShaderInvoke(handle_ty entry, SP<ShaderArgumentPack> argument_list)
        : shader_entry_(entry),
          argument_list_(ocarina::move(argument_list)) {}

    ShaderInvoke(handle_ty entry, SP<ShaderArgumentPack> argument_list,
                 ocarina::vector<std::byte> uniforms)
        : shader_entry_(entry),
          argument_list_(ocarina::move(argument_list)),
          uniforms_(ocarina::move(uniforms)) {}

    template<typename T>
    ShaderInvoke &operator<<(T &&arg) {
        *argument_list_ << OC_FORWARD(arg);
        return *this;
    }
    [[nodiscard]] const Function &function() const noexcept { return argument_list_->function(); }
    [[nodiscard]] ShaderDispatchCommand *dispatch(uint x, uint y = 1, uint z = 1) const noexcept {
        return ShaderDispatchCommand::create(shader_entry_, argument_list_, make_uint3(x, y, z), uniforms_);
    }
    [[nodiscard]] ShaderDispatchCommand *dispatch(uint2 dim) const noexcept { return dispatch(dim.x, dim.y, 1); }
    [[nodiscard]] ShaderDispatchCommand *dispatch(uint3 dim) const noexcept { return dispatch(dim.x, dim.y, dim.z); }
};

template<typename T = int>
class Shader {
    static_assert(std::is_same_v<T, int>);

public:
    class Impl {
    public:
        virtual ~Impl() = default;
        virtual void launch(handle_ty stream, ShaderDispatchCommand *cmd) noexcept = 0;
        virtual void compute_fit_size() noexcept {};
        [[nodiscard]] virtual ShaderExecutionMode execution_mode() const noexcept { return ShaderExecutionMode::Compute; }
        // The entry a dispatch should record. Branch pruning returns the shader
        // variant selected for the current host conditions; plain shaders return
        // themselves.
        [[nodiscard]] virtual handle_ty entry_handle() const noexcept {
            return reinterpret_cast<handle_ty>(const_cast<Impl *>(this));
        }
        virtual void destroy() noexcept { delete this; }
        uint8_t get_push_constant_size() const noexcept {
            return push_constant_size_;// Default implementation, can be overridden
        }

    protected:
        uint8_t push_constant_size_ = 0;// size in bytes
    };
};

class ShaderBase : public RHIResource {
public:
    using RHIResource::RHIResource;
};

template<typename... Args>
class Shader<void(Args...)> final : public ShaderBase {
public:
    using signature = canonical_signature_t<void(Args...)>;
    using Impl = typename Shader<>::Impl;

private:
    friend class Device;

    ShaderTag shader_tag_{};
    ocarina::shared_ptr<Function> function_{};
    ShaderCompileOptions requested_options_{};
    // Uniform block of the entry point: Vars the kernel captured from outside.
    UniformLayout uniform_layout_{};
    ocarina::vector<std::byte> uniform_bytes_{};

    Shader(Device::Impl *device, ocarina::shared_ptr<Function> function, ShaderTag tag,
           ShaderCompileOptions options, const string &shader_desc) noexcept
        : ShaderBase(device, SHADER, device->create_shader(*function, options, shader_desc)),
          shader_tag_(tag), function_(ocarina::move(function)), requested_options_(options) {
        init_uniforms();
    }

    // The kernel is corrected when its Kernel object is built, so the uniform
    // list and its layout are final before the shader exists.
    void init_uniforms() noexcept {
        if (function_ == nullptr) return;
        uniform_layout_ = ocarina::uniform_layout(*function_);
        uniform_bytes_.assign(uniform_layout_.value_size, std::byte{0});
    }

public:
    Shader() = default;
    using ShaderBase::ShaderBase;
    Shader(Device::Impl *device, ocarina::shared_ptr<Function> function, ShaderTag tag) noexcept
        : Shader(device, ocarina::move(function), tag, {}) {}
    Shader(Device::Impl *device, ocarina::shared_ptr<Function> function, ShaderTag tag,
           ShaderCompileOptions options) noexcept
        : ShaderBase(device, SHADER, device->create_shader(*function, options)),
          shader_tag_(tag), function_(ocarina::move(function)), requested_options_(options) {
        init_uniforms();
    }

    [[nodiscard]] const Impl *impl() const noexcept { return reinterpret_cast<const Impl *>(handle_); }
    [[nodiscard]] Impl *impl() noexcept { return reinterpret_cast<Impl *>(handle_); }
    [[nodiscard]] ShaderTag shader_tag() const noexcept { return shader_tag_; }
    [[nodiscard]] ShaderCompileOptions requested_options() const noexcept { return requested_options_; }
    [[nodiscard]] ShaderExecutionMode execution_mode() const noexcept {
        if (!valid() || handle_ == 0u || handle_ == InvalidUI64) return ShaderExecutionMode::Compute;
        return impl()->execution_mode();
    }
    void compute_fit_size() noexcept { impl()->compute_fit_size(); }
    [[nodiscard]] bool has_function() const noexcept { return function_ != nullptr; }

    // Bind a value uniform: one of the Vars the kernel captured from outside.
    // The value is packed like the generated OcarinaUniforms block and
    // snapshotted into every dispatch recorded afterwards, mirroring
    // RasterPipeline::set. Captured textures/buffers are bound by capturing the
    // resource and need no call here.
    template<typename T>
    void set(const Var<T> &uniform, const T &value) noexcept {
        const auto *reference = dynamic_cast<const VariableExpr *>(uniform.expression());
        OC_ERROR_IF(reference == nullptr, "A shader uniform must be a variable reference");
        const string name = reference->variable().final_name();
        for (const UniformField &field : uniform_layout_.fields) {
            if (field.resource || field.name != name) continue;
            OC_ERROR_IF(field.type->size() != sizeof(T),
                        "Shader uniform '", name, "' does not match the shader type");
            oc_memcpy(uniform_bytes_.data() + field.offset, &value, sizeof(T));
            return;
        }
        OC_ERROR("Shader uniform '", name, "' is not used by the shader");
    }

    [[nodiscard]] ShaderInvoke operator()(prototype_to_shader_invocation_t<Args> &&...args) const noexcept {
        auto argument_list = make_shared<ShaderArgumentPack>(function_.get());
        ((void)(*argument_list << OC_FORWARD(args)), ...);
        for (const auto &var : function_->captured_resources()) {
            argument_list->push_memory_block(var.block(), var.type()->is_accel());
        }
        argument_list->move_argument_data();
        handle_ty entry = handle();
        if (valid() && entry != 0u && entry != InvalidUI64) entry = impl()->entry_handle();
        return ShaderInvoke{entry, ocarina::move(argument_list), uniform_bytes_};
    }
};

}// namespace ocarina
