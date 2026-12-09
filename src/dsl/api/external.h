//
// External shader libraries for the Ocarina DSL.
//
// A kernel may call functions and read variables that live in a separate
// shader file. The build reflects that file and generates a C++ header whose
// struct carries the shader source (compiled into the program) plus typed
// proxies:
//
//     #include "ocarina_shaders.hpp"
//     Kernel fragment = [&](Float2 uv) {
//         target() = make_float4(shader_library::lighting_hlsl.shadeAlbedo(...), 1.f);
//     };
//
// Because the source travels in the header, the emitted stage embeds it and the
// executable never reads shader files at run time.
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

// Resolves a shader that is read from disk at run time. Generated headers embed
// the source instead and do not use this path.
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

namespace detail {
}// namespace detail

// Include the header generated for an external shader library without spelling
// its generated name:
//
//     #include OCARINA_HLSL(OcarinaRasterization/shaders/lighting.hlsl)
//
// expands to  #include "OcarinaRasterization/shaders/lighting.hlsl.hpp", the
// path ocarina_shader_library() writes below its output directory. Prefer the
// generated "ocarina_shaders.hpp" umbrella in editors that cannot resolve a
// macro used in an include directive.
// One stringizing level only, exactly like the legacy Helicon macros: an IDE
// resolves '#include MACRO(path)' reliably when the macro stringizes directly,
// while a macro that forwards to another macro defeats its include resolver.
#define OCARINA_STRINGIZE_(X) #X
#define OCARINA_SHADER(path) OCARINA_STRINGIZE_(path.hpp)
#define OCARINA_GLSL(path) OCARINA_STRINGIZE_(path.hpp)
#define OCARINA_HLSL(path) OCARINA_STRINGIZE_(path.hpp)
#define OCARINA_SLANG(path) OCARINA_STRINGIZE_(path.hpp)

// One external shader library: either a file read from disk, or - the normal
// case for generated headers - a source text that the program already carries.
class OC_DSL_API ExternalShader {
private:
    string include_name_;  // owned: path on disk, or the generated include name
    string_view source_;   // embedded text; empty when the file is read at run time

    void _attach(ocarina::Function &current) const noexcept {
        if (source_.empty()) {
            current.add_header(include_name_);
        } else {
            current.add_embedded_source(include_name_, source_);
        }
    }

public:
    // A library whose source is compiled into the program. `include_name` keeps
    // the original extension for diagnostics, `source` must outlive the
    // library (generated headers use static storage).
    ExternalShader(string_view include_name, string_view source) noexcept
        : include_name_(include_name), source_(source) {}

    // A library read from disk when the shader is compiled.
    explicit ExternalShader(string_view path) noexcept
        : include_name_(detail::resolve_external_shader(path)) {}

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
        // The generated header spells the signature with DSL types, like the
        // legacy FunctionProxy: the return type is that type itself, never a
        // deduced alias, so an editor resolves a call without instantiating it.
        static_assert(std::is_void_v<Ret> || std::is_same_v<Ret, Var<expr_value_t<Ret>>>,
                      "an external shader signature must use DSL types such as Float3 or Uint2");

    public:
        Function() = default;
        Function(string_view include_name, string_view source, string_view name) noexcept
            : include_name_(include_name), source_(source), name_(name) {}

        // Emit a call to the external function. The library is compiled into the
        // stage the first time any of its symbols is used.
        Ret operator()(const Args &...args) const noexcept
        requires (!std::is_void_v<Ret>)
        {
            return eval<Ret>(_call(args...));
        }

        void operator()(const Args &...args) const noexcept
        requires (std::is_void_v<Ret>)
        {
            ocarina::Function::current()->expr_statement(_call(args...));
        }

        [[nodiscard]] string_view name() const noexcept { return name_; }

    private:
        const CallExpr *_call(const Args &...args) const noexcept {
            ocarina::Function &current = *ocarina::Function::current();
            if (source_.empty()) {
                current.add_header(include_name_);
            } else {
                current.add_embedded_source(include_name_, source_);
            }
            ocarina::list<const Expression *> arguments{OC_EXPR(args)...};
            return current.call(Type::of<expr_value_t<Ret>>(), name_, ocarina::move(arguments));
        }

        string include_name_;
        string_view source_;
        string name_;
    };

    // A variable declared by the library. `get()` materialises a reference to it
    // inside the current kernel; the stage never declares it (the library
    // provides it), so only the name is emitted.
    template<typename T>
    class Variable {
    public:
        Variable() = default;
        Variable(string_view include_name, string_view source, string_view name) noexcept
            : include_name_(include_name), source_(source), name_(name) {}

        [[nodiscard]] T get() const noexcept {
            static_assert(std::is_same_v<T, Var<expr_value_t<T>>>,
                          "an external shader variable must use a DSL type such as Float3");
            ocarina::Function &current = *ocarina::Function::current();
            if (source_.empty()) {
                current.add_header(include_name_);
            } else {
                current.add_embedded_source(include_name_, source_);
            }
            return eval<T>(current.external(Type::of<expr_value_t<T>>(), name_));
        }

        // Convenience so a variable reads like a value: `scale()`.
        [[nodiscard]] T operator()() const noexcept { return get(); }

        [[nodiscard]] string_view name() const noexcept { return name_; }

    private:
        string include_name_;
        string_view source_;
        string name_;
    };

    // Include the library without referring to a specific symbol, for files that
    // only define types or macros a kernel needs.
    void include() const noexcept {
        attach(*ocarina::Function::current());
    }

    // Attach this library to the stage currently being built.
    void attach(ocarina::Function &function) const noexcept { _attach(function); }

    // Generated headers use these instead of the templates below: the return
    // type is spelled out, so a call site has a concrete type and an editor
    // never has to instantiate a signature template.
    template<typename Ret, typename... Args>
    [[nodiscard]] Ret call(string_view name, const Args &...args) const noexcept {
        ocarina::Function &current = *ocarina::Function::current();
        attach(current);
        ocarina::list<const Expression *> arguments{OC_EXPR(args)...};
        return eval<Ret>(current.call(Type::of<expr_value_t<Ret>>(), name, ocarina::move(arguments)));
    }

    template<typename... Args>
    void call_statement(string_view name, const Args &...args) const noexcept {
        ocarina::Function &current = *ocarina::Function::current();
        attach(current);
        ocarina::list<const Expression *> arguments{OC_EXPR(args)...};
        current.expr_statement(current.call(Type::of<void>(), name, ocarina::move(arguments)));
    }

    template<typename T>
    [[nodiscard]] T variable_of(string_view name) const noexcept {
        ocarina::Function &current = *ocarina::Function::current();
        attach(current);
        return eval<T>(current.external(Type::of<expr_value_t<T>>(), name));
    }

    template<typename Signature>
    [[nodiscard]] Function<Signature> function(string_view name) const noexcept {
        return Function<Signature>(include_name_, source_, name);
    }

    template<typename T>
    [[nodiscard]] Variable<T> variable(string_view name) const noexcept {
        return Variable<T>(include_name_, source_, name);
    }

    [[nodiscard]] string_view include_name() const noexcept { return include_name_; }
    [[nodiscard]] string_view source() const noexcept { return source_; }
    [[nodiscard]] bool embedded() const noexcept { return !source_.empty(); }
};

}// namespace ocarina
