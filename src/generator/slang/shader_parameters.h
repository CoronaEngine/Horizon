#pragma once

#include "ast/function.h"
#include "core/util/util.h"

namespace ocarina {

// Shared by the Slang source emitter and command packing. The trailing dispatch
// slot in a host invocation is not part of the arguments visible to the shader.
struct ShaderParameterLayout {
    static constexpr uint32_t params_offset = 0u;
    static constexpr uint32_t dim_offset = 8u;
    // Dispatches larger than a native group-count limit are tiled. The shader
    // sees the original group coordinates, including from nested callables.
    static constexpr uint32_t group_base_offset = 20u;
    static constexpr uint32_t inline_offset = 32u;
    static constexpr uint32_t max_push_bytes = 128u;

    size_t extent{};

    // Some logical resource types have no host value size. Their shader-side
    // records still have a fixed representation, including any ABI padding.
    static constexpr size_t size(Type::Tag tag) {
        using Tag = Type::Tag;
        switch (tag) {
            case Tag::BUFFER:         return sizeof(BufferDesc<>);
            case Tag::BYTE_BUFFER:    return sizeof(BufferDesc<>);
            case Tag::ACCEL:          return sizeof(uint64_t);
            case Tag::TEXTURE3D:      return sizeof(TextureDesc);
            case Tag::TEXTURE2D:      return sizeof(TextureDesc);
            case Tag::BINDLESS_ARRAY: return sizeof(BindlessArrayDesc);
            default:                  return 0;
        }
    }
    static constexpr size_t size(const Type *type) {
        auto ret = size(type->tag());
        return ret == 0 ? type->size() : ret;
    }
    static constexpr size_t alignment(Type::Tag tag) {
        using Tag = Type::Tag;
        switch (tag) {
            case Tag::BUFFER:         return alignof(BufferDesc<>);
            case Tag::BYTE_BUFFER:    return alignof(BufferDesc<>);
            case Tag::ACCEL:          return alignof(uint64_t);
            case Tag::TEXTURE3D:      return alignof(TextureDesc);
            case Tag::TEXTURE2D:      return alignof(TextureDesc);
            case Tag::BINDLESS_ARRAY: return alignof(BindlessArrayDesc);
            default:                  return 0;
        }
    }
    static constexpr size_t alignment(const Type *type) {
        auto ret = alignment(type->tag());
        return ret == 0 ? type->alignment() : ret;
    }

    explicit ShaderParameterLayout(const Function &function) noexcept {
        auto append = [&](const Variable &arg) {
            extent = mem_offset(extent, alignment(arg.type()));
            extent += size(arg.type());
        };
        for (const Variable &arg : function.arguments()) append(arg);
        function.for_each_captured_resource([&](const CapturedResource &resource) {
            append(resource.expression()->variable());
        });
    }

    [[nodiscard]] bool is_inline() const noexcept {
        return extent <= max_push_bytes - inline_offset;
    }
    [[nodiscard]] uint32_t inline_word_count() const noexcept {
        return is_inline() ? static_cast<uint32_t>((extent + 3u) / 4u) : 0u;
    }
    [[nodiscard]] uint32_t push_bytes() const noexcept {
        return inline_offset + inline_word_count() * 4u;
    }
};

}// namespace ocarina
