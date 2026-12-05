//
// Raster-stage uniform variable proxy.
//
// A UniformVar is declared outside a kernel and captured by reference:
//
//     UniformVar<float4> exposure{"exposure"};
//     Kernel shader = [&](Float4 input) -> Float4 {
//         return input * exposure;
//     };
//
// The first use inside a kernel creates a Function-owned UNIFORM variable with
// this name. The AST and the Slang emitter see a normal RefExpr; the raster
// entry-point generator groups all UNIFORM variables into a UBO.
//

#pragma once

#include "core/stl.h"
#include "core/util/logging.h"
#include "../core/var.h"

namespace ocarina {

template<typename T>
class UniformVar {
public:
    using value_type = remove_device_t<T>;

private:
    string name_;
    // A uniform declaration is owned by each Function that uses it, so a
    // single host-side UniformVar can be shared by several kernels.
    mutable unordered_map<const Function *, Var<value_type>> vars_;

public:
    explicit UniformVar(string name) noexcept : name_(ocarina::move(name)) {}
    UniformVar(const UniformVar &) = delete;
    UniformVar &operator=(const UniformVar &) = delete;
    UniformVar(UniformVar &&) noexcept = default;
    UniformVar &operator=(UniformVar &&) noexcept = default;

    [[nodiscard]] const string &name() const noexcept { return name_; }

    [[nodiscard]] const Var<value_type> &get() const noexcept {
        Function *function = Function::current();
        OC_ERROR_IF(function == nullptr,
                    "UniformVar '", name_, "' can only be used inside an Ocarina kernel");
        OC_ERROR_IF(!function->is_raster(),
                    "UniformVar '", name_, "' is only supported by raster kernels");
        if (auto iter = vars_.find(function); iter != vars_.end()) {
            return iter->second;
        }
        Var<value_type> value{function->uniform(Type::of<value_type>(), name_)};
        auto [iter, inserted] = vars_.emplace(function, ocarina::move(value));
        static_cast<void>(inserted);
        return iter->second;
    }

    [[nodiscard]] const Var<value_type> &operator*() const noexcept { return get(); }

    // Hidden friends keep these operators out of ordinary lookup for unrelated
    // DSL expressions; they participate only when a UniformVar is an operand.
#define OC_RASTER_UNIFORM_BINARY(op)                                                   \
    template<typename U>                                                               \
    friend auto operator op(const UniformVar &lhs, const U &rhs) {                     \
        return lhs.get() op rhs;                                                       \
    }                                                                                  \
    template<typename U>                                                               \
    friend auto operator op(const U &lhs, const UniformVar &rhs) {                     \
        return lhs op rhs.get();                                                       \
    }                                                                                  \
    template<typename U>                                                               \
    friend auto operator op(const UniformVar &lhs, const UniformVar<U> &rhs) {         \
        return lhs.get() op rhs.get();                                                 \
    }

    OC_RASTER_UNIFORM_BINARY(+)
    OC_RASTER_UNIFORM_BINARY(-)
    OC_RASTER_UNIFORM_BINARY(*)
    OC_RASTER_UNIFORM_BINARY(/)
    OC_RASTER_UNIFORM_BINARY(%)
    OC_RASTER_UNIFORM_BINARY(&)
    OC_RASTER_UNIFORM_BINARY(|)
    OC_RASTER_UNIFORM_BINARY(^)
    OC_RASTER_UNIFORM_BINARY(<<)
    OC_RASTER_UNIFORM_BINARY(>>)
    OC_RASTER_UNIFORM_BINARY(==)
    OC_RASTER_UNIFORM_BINARY(!=)
    OC_RASTER_UNIFORM_BINARY(<)
    OC_RASTER_UNIFORM_BINARY(<=)
    OC_RASTER_UNIFORM_BINARY(>)
    OC_RASTER_UNIFORM_BINARY(>=)
    OC_RASTER_UNIFORM_BINARY(&&)
    OC_RASTER_UNIFORM_BINARY(||)

#undef OC_RASTER_UNIFORM_BINARY

    friend auto operator-(const UniformVar &value) { return -value.get(); }
    friend auto operator+(const UniformVar &value) { return +value.get(); }
    friend auto operator!(const UniformVar &value) { return !value.get(); }
};

}// namespace ocarina

// C++ has no way to derive a variable name from an ordinary declaration like
// `float4 uniform;`. This macro is the closest declarative spelling: it keeps
// the type and the shader-visible name in one place.
#define OC_UNIFORM(type, name) ::ocarina::UniformVar<type> name{#name}
