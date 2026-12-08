//
// External shader libraries for the Ocarina DSL.
//
// A kernel may call functions and read variables that live in a separate
// shader file instead of being built from the DSL. The file is included by the
// generated stage, so the C++ side only names what it uses:
//
//     ExternalShader lighting{"shaders/lighting.hlsl"};
//     auto shade = lighting.function<Float3(Float3, Float3)>("shadeAlbedo");
//     auto ambient = lighting.variable<Float3>("gAmbient");
//
//     Kernel fragment = [&](Float2 uv) {
//         Float3 albedo = make_float3(uv, 1.f);
//         target() = make_float4(shade(albedo, make_float3(0.f, 0.f, 1.f)) + ambient.get(), 1.f);
//     };
//
// The language is chosen by the file extension (.slang, .hlsl or .glsl) and the
// signature you give on the C++ side must match the shader declaration; the
// shader compiler reports mismatches when the stage is compiled. Unlike the
// legacy Helicon API this needs no generated header and no extra build step.
//

#pragma once

#include <filesystem>
#include <type_traits>

#include "ast/function.h"
#include "core/ref_func.h"
#include "core/stl.h"
#include "core/type_trait.h"
#include "core/var.h"
#include "func.h"

namespace ocarina {

namespace detail {

// Validates the library path and returns the absolute, slash-separated form the
// generated '#include' uses. Resolving it here keeps the include independent of
// the process working directory and of how the caller spelled the path.
[[nodiscard]] inline string resolve_external_shader(string_view path) {
    OC_ERROR_IF(path.empty(), "ExternalShader requires a file path");
    const std::filesystem::path file{std::string(path)};
    OC_ERROR_IF(!std::filesystem::exists(file), "External shader library not found: ", path);
    OC_ERROR_IF(!std::filesystem::is_regular_file(file),
                "External shader library is not a file: ", path);
    // Slang picks the source language from the included file's extension.
    const string extension = file.extension().string();
    OC_ERROR_IF(extension != ".slang" && extension != ".hlsl" && extension != ".glsl" &&
                    extension != ".hlsli",
                "External shader library must be .slang, .hlsl or .glsl: ", path);
    return std::filesystem::absolute(file).generic_string();
}

}// namespace detail

// Include the header generated for an external shader library without spelling
// its generated name:
//
//     #include OCARINA_HLSL(OcarinaRasterization/shaders/lighting.hlsl)
//
// expands to  #include "OcarinaRasterization/shaders/lighting.hlsl.hpp", the
// path ocarina_shader_library() writes below its output directory. The
// per-language names are aliases: the language already follows the extension.
#define OCARINA_STRINGIZE_(text) #text
#define OCARINA_STRINGIZE(text) OCARINA_STRINGIZE_(text)
#define OCARINA_SHADER(path) OCARINA_STRINGIZE_(path.hpp)
#define OCARINA_GLSL(path) OCARINA_SHADER(path)
#define OCARINA_HLSL(path) OCARINA_SHADER(path)
#define OCARINA_SLANG(path) OCARINA_SHADER(path)
// One external shader file: functions and variables it defines become callable
// from any kernel that asks for them.
class OC_DSL_API ExternalShader {
public:
    // A function declared by the library. `Ret` and `Args` are DSL types such as
    // Float3, Uint2 or Buffer<...>.
    template<typename Signature>
    class Function {
        static_assert(always_false_v<Signature>,
                      "ExternalShader::Function requires a function signature, "
                      "for example function<Float3(Float3)>()");
    };

    template<typename Ret, typename... Args>
    class Function<Ret(Args...)> {
    public:
        Function() = default;
        Function(string path, string name) noexcept
            : path_(ocarina::move(path)), name_(ocarina::move(name)) {}

        // Emit a call to the external function. The library is included by the
        // stage the first time any of its symbols is used.
        decltype(auto) operator()(Args... args) const noexcept {
            ocarina::Function &current = *ocarina::Function::current();
            current.add_header(path_);
            ocarina::list<const Expression *> arguments{OC_EXPR(args)...};
            const CallExpr *call = current.call(Type::of<expr_value_t<Ret>>(), name_,
                                                ocarina::move(arguments));
            if constexpr (std::is_void_v<Ret>) {
                current.expr_statement(call);
            } else {
                return eval<Ret>(call);
            }
        }

        [[nodiscard]] string_view name() const noexcept { return name_; }

    private:
        string path_;
        string name_;
    };

    // A variable declared by the library. `get()` materialises a reference to it
    // inside the current kernel; the stage never declares it (the included file
    // does), so only the name is emitted.
    template<typename T>
    class Variable {
    public:
        Variable() = default;
        Variable(string path, string name) noexcept
            : path_(ocarina::move(path)), name_(ocarina::move(name)) {}

        [[nodiscard]] Var<expr_value_t<T>> get() const noexcept {
            ocarina::Function &current = *ocarina::Function::current();
            current.add_header(path_);
            return Var<expr_value_t<T>>(current.external(Type::of<expr_value_t<T>>(), name_));
        }

        // Convenience so a variable reads like a value: `scale()`.
        [[nodiscard]] Var<expr_value_t<T>> operator()() const noexcept { return get(); }

        [[nodiscard]] string_view name() const noexcept { return name_; }

    private:
        string path_;
        string name_;
    };

    explicit ExternalShader(string_view path) noexcept
        : path_(detail::resolve_external_shader(path)) {}

    // Include the library without referring to a specific symbol, for files that
    // only define types or macros a kernel needs.
    void include() const noexcept {
        ocarina::Function::current()->add_header(path_);
    }

    template<typename Signature>
    [[nodiscard]] Function<Signature> function(string_view name) const noexcept {
        return Function<Signature>(path_, string(name));
    }

    template<typename T>
    [[nodiscard]] Variable<T> variable(string_view name) const noexcept {
        return Variable<T>(path_, string(name));
    }

    [[nodiscard]] string_view path() const noexcept { return path_; }

private:
    string path_;
};

}// namespace ocarina
