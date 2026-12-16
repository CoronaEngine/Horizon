//
// Created by Zero on 21/04/2022.
//

#pragma once

#include <source_location>
#include <utility>
#include "core/stl.h"
#include "core/util/hash.h"
#include "core/type.h"

namespace ocarina {

enum struct Usage : uint32_t {
    NONE = 0u,
    READ = 1 << 0,
    WRITE = 1 << 1,
    READ_WRITE = READ | WRITE,
    // Keep the read/write bits when combining texture operations across calls.
    SAMPLED = READ | (1 << 2),
    READ_TEXEL = READ | (1 << 3),
    WRITE_UINT = WRITE | (1 << 4),
    WRITE_UINT2 = WRITE | (1 << 5)
};

// The storage/role of a variable in the shader interface.  Tag describes the
// underlying data kind (local, texture, buffer, builtin); VarClass describes
// how the value enters or leaves the entry point.  Keeping them separate lets
// compute shaders keep using LOCAL for ordinary kernel arguments while raster
// kernels mark parameters as INPUT and the returned value as OUTPUT.
enum struct VarClass : uint8_t {
    LOCAL,
    UNIFORM,
    INPUT,
    OUTPUT,
};

[[nodiscard]] inline bool has_usage(Usage usage, Usage required) {
    return (to_underlying(usage) & to_underlying(required)) == to_underlying(required);
}

[[nodiscard]] inline bool is_write(Usage usage) {
    return has_usage(usage, Usage::WRITE);
}

class Function;

class OC_AST_API Variable : public Hashable {
public:
    enum struct Tag : uint32_t {
        // data
        LOCAL,
        SHARED,
        MEMBER,
        UNIFORM,

        // reference
        REFERENCE,

        // resources
        BUFFER,
        BYTE_BUFFER,
        TEXTURE3D,
        TEXTURE2D,
        BINDLESS_ARRAY,
        ACCEL,

        // builtins
        THREAD_IDX,
        BLOCK_IDX,
        THREAD_ID,
        DISPATCH_IDX,
        DISPATCH_ID,
        DISPATCH_DIM,

        // raster SV outputs
        RASTER_POSITION,
        RASTER_TARGET,

        // A symbol defined by an external shader library: the emitter prints the
        // name only, and the kernel imports it from the context that created it.
        EXTERNAL
    };

    struct Data {
    private:
        Usage usage;
        Variable::Tag tag{};
        VarClass var_class{VarClass::LOCAL};
        uint32_t output_index{0u};
        string name{};
        string suffix{};
        bool used{false};
        explicit Data(Usage u,
                      Variable::Tag t = Variable::Tag::LOCAL,
                      VarClass c = VarClass::LOCAL)
            : usage(u), tag(t), var_class(c) {}

        friend class Function;
        friend class Variable;
    };

private:
    const Type *type_{};
    const Function *context_{nullptr};
    uint32_t uid_{};
    std::source_location src_location_{};

    [[nodiscard]] uint64_t compute_hash() const noexcept override;
    friend class Function;
    Variable(const Function *context,
             const Type *type, Tag tag, uint uid,
             string name = "",
             string suffix = "",
             VarClass var_class = VarClass::LOCAL) noexcept;

private:
    [[nodiscard]] string name() const noexcept;
    [[nodiscard]] string suffix() const noexcept;
    void set_tag(Tag tag) noexcept;

public:
    Variable() noexcept = default;
    OC_MAKE_MEMBER_GETTER_SETTER(src_location, &)
    [[nodiscard]] constexpr const Type *type() const noexcept { return type_; }
    [[nodiscard]] Tag tag() const noexcept;
    [[nodiscard]] VarClass var_class() const noexcept;
    void set_var_class(VarClass var_class) noexcept;
    [[nodiscard]] uint32_t output_index() const noexcept;
    void set_output_index(uint32_t index) noexcept;
    [[nodiscard]] constexpr uint uid() const noexcept { return uid_; }
    // The function that owns this variable's data. A variable created outside a
    // kernel belongs to the uniform context.
    [[nodiscard]] constexpr const Function *context() const noexcept { return context_; }
    [[nodiscard]] constexpr bool operator==(const Variable &rhs) const noexcept { return uid_ == rhs.uid_; }
    [[nodiscard]] string final_name() const noexcept;
    [[nodiscard]] Usage usage() const noexcept;
    void set_name(string name) noexcept;
    void set_suffix(string suffix) noexcept;
    void mark_usage(Usage usage) const noexcept;
    void mark_used(bool uesd = true) const noexcept;
    [[nodiscard]] bool used() const noexcept;
};

}// namespace ocarina