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

    // Build a value of a struct declared by the library: emits Name(field...)
    // with the field order of the shader declaration.
    template<typename S, typename... Args>
    [[nodiscard]] ::ocarina::Var<S> construct(string_view type_name, const Args &...args) const noexcept {
        ocarina::Function &current = *ocarina::Function::current();
        attach(current);
        ocarina::list<const Expression *> arguments{OC_EXPR(args)...};
        return eval<S>(current.call(Type::of<S>(), type_name, ocarina::move(arguments)));
    }

    // A global defined by the library, as a native Var: the node is a RefExpr
    // that emits only the name, so the stage never declares it. Outside a kernel
    // body the node belongs to the uniform context, exactly like a Var declared
    // outside a kernel, so a generated header can expose it as a static member.
    template<typename T>
    [[nodiscard]] T variable_of(string_view name) const noexcept {
        if (ocarina::Function::is_building_ast()) {
            return eval<T>(ocarina::Function::current()->external(
                Type::of<expr_value_t<T>>(), name, include_name_, source_));
        }
        ocarina::Function::push(ocarina::Function::uniform_context());
        ++ocarina::detail::outer_var_context_depth;
        const RefExpr *expression = ocarina::Function::current()->external(
            Type::of<expr_value_t<T>>(), name, include_name_, source_);
        T result{expression};
        ocarina::detail::release_outer_var_context();
        return result;
    }
    [[nodiscard]] string_view include_name() const noexcept { return include_name_; }
    [[nodiscard]] string_view source() const noexcept { return source_; }
    [[nodiscard]] bool embedded() const noexcept { return !source_.empty(); }
};

}// namespace ocarina