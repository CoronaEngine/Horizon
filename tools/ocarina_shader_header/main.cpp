//
// ocarina_shader_header
//
// Build-time generator for Ocarina external shader libraries. It reflects a
// GLSL/HLSL/Slang file with Slang and writes a C++ header whose struct exposes
// the file's functions and globals as typed proxies, so kernels call them
// without declaring anything by hand:
//
//     #include "lighting_hlsl.hpp"
//     ocarina::shader_library::lighting_hlsl.shadeAlbedo(albedo, normal)
//     ocarina::shader_library::lighting_hlsl.gAmbient.get()
//
// Usage: ocarina_shader_header --input <shader> --output <header.hpp> [--namespace <ns>]
//

#include <slang.h>
#include <slang-com-ptr.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct ParameterInfo {
    std::string type;
    std::string name;
};

struct FunctionInfo {
    std::string name;
    std::string return_type;
    std::vector<ParameterInfo> parameters;
};

struct VariableInfo {
    std::string name;
    std::string type;
};

struct StructFieldInfo {
    std::string type;
    std::string name;
};

struct StructInfo {
    std::string name;
    std::vector<StructFieldInfo> fields;
};

[[noreturn]] void fail(const std::string &message) {
    std::cerr << "ocarina_shader_header: " << message << '\n';
    std::exit(EXIT_FAILURE);
}

std::string read_file(const fs::path &path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) fail("cannot read " + path.string());
    std::ostringstream content;
    content << file.rdbuf();
    return content.str();
}

std::string sanitize_identifier(std::string text) {
    for (char &character : text) {
        const bool valid = std::isalnum(static_cast<unsigned char>(character)) || character == '_';
        if (!valid) character = '_';
    }
    if (!text.empty() && std::isdigit(static_cast<unsigned char>(text.front()))) {
        text.insert(text.begin(), '_');
    }
    return text;
}

// `lighting.hlsl` -> `lighting_hlsl`.
std::string library_name(const fs::path &path) {
    std::string name = path.stem().string() + "_" + path.extension().string().substr(1);
    return sanitize_identifier(name);
}

std::string escape_string(const std::string &text) {
    std::string escaped;
    escaped.reserve(text.size());
    for (char character : text) {
        if (character == '\\' || character == '"') escaped.push_back('\\');
        escaped.push_back(character);
    }
    return escaped;
}

// Maps a Slang type onto the DSL type name. Returns an empty string for types
// the DSL has no proxy for (arrays, structures, resource handles, ...).
std::string map_type(slang::TypeReflection *type) {
    if (type == nullptr) return {};
    using Kind = slang::TypeReflection::Kind;
    switch (type->getKind()) {
        case Kind::Scalar: {
            // DSL proxy aliases (Var<T>), which accept both DSL values and raw
            // scalars, so the generated signature type-checks at the call site.
            switch (type->getScalarType()) {
                case SLANG_SCALAR_TYPE_VOID: return "void";
                case SLANG_SCALAR_TYPE_FLOAT32: return "Float";
                case SLANG_SCALAR_TYPE_FLOAT16: return "Half";
                case SLANG_SCALAR_TYPE_INT32: return "Int";
                case SLANG_SCALAR_TYPE_UINT32: return "Uint";
                case SLANG_SCALAR_TYPE_BOOL: return "Bool";
                default: return {};
            }
        }
        case Kind::Vector: {
            const std::string element = map_type(type->getElementType());
            const unsigned count = type->getElementCount();
            if (element.empty() || count < 2u || count > 4u) return {};
            return element + std::to_string(count);
        }
        case Kind::Matrix: {
            const std::string element = map_type(type->getElementType());
            const unsigned rows = type->getRowCount();
            const unsigned columns = type->getColumnCount();
            if (element != "Float" || rows < 2u || rows > 4u || columns < 2u || columns > 4u) return {};
            return "Float" + std::to_string(rows) + "x" + std::to_string(columns);
        }
        default: return {};
    }
}

// Raw value spelling of a DSL proxy type (Float3 -> float3). Reflected struct
// fields use it so the generated C++ struct is a plain aggregate of value types.
std::string map_value_type(slang::TypeReflection *type) {
    std::string proxy = map_type(type);
    if (proxy.empty() || proxy == "void") return {};
    if (std::isupper(static_cast<unsigned char>(proxy.front()))) {
        proxy.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(proxy.front())));
    }
    return proxy;
}

bool has_reference_modifier(slang::VariableReflection *parameter) {    return parameter->findModifier(slang::Modifier::Out) != nullptr ||
           parameter->findModifier(slang::Modifier::InOut) != nullptr;
}

// Reflects the module's global structs, functions and variables into metadata.
void reflect_module(slang::IModule *module, const std::string &source_name,
                    std::vector<StructInfo> &structs, std::vector<FunctionInfo> &functions,
                    std::vector<VariableInfo> &variables) {
    slang::DeclReflection *reflection = module->getModuleReflection();
    if (reflection == nullptr) fail("Slang returned no module reflection for " + source_name);
    using Kind = slang::DeclReflection::Kind;
    for (unsigned index = 0u; index < reflection->getChildrenCount(); ++index) {
        slang::DeclReflection *child = reflection->getChild(index);
        if (child == nullptr) continue;

        if (child->getKind() == Kind::Struct) {
            slang::TypeReflection *type = child->getType();
            if (type == nullptr) continue;

            StructInfo info;
            info.name = type->getName() != nullptr ? type->getName() : "";
            bool supported = !info.name.empty();
            for (unsigned field_index = 0u; supported && field_index < type->getFieldCount(); ++field_index) {
                slang::VariableReflection *field = type->getFieldByIndex(field_index);
                if (field == nullptr) {
                    supported = false;
                    break;
                }
                StructFieldInfo field_info;
                field_info.type = map_value_type(field->getType());
                field_info.name = field->getName() != nullptr ? field->getName() : "";
                if (field_info.type.empty() || field_info.name.empty()) {
                    supported = false;
                    break;
                }
                info.fields.push_back(std::move(field_info));
            }
            if (supported) {
                structs.push_back(std::move(info));
            } else {
                std::cerr << "ocarina_shader_header: skipping struct " << info.name
                          << " (unsupported field type)\n";
            }
            continue;
        }

        if (child->getKind() == Kind::Func) {
            slang::FunctionReflection *function = child->asFunction();
            if (function == nullptr) continue;
            FunctionInfo info;
            info.name = function->getName();
            info.return_type = map_type(function->getReturnType());
            if (info.return_type.empty()) {
                std::cerr << "ocarina_shader_header: skipping " << info.name << " (unsupported return type)\n";
                continue;
            }
            bool supported = true;
            for (unsigned parameter_index = 0u; parameter_index < function->getParameterCount(); ++parameter_index) {
                slang::VariableReflection *parameter = function->getParameterByIndex(parameter_index);
                if (parameter == nullptr || has_reference_modifier(parameter)) {
                    supported = false;
                    break;
                }
                ParameterInfo parameter_info;
                parameter_info.type = map_type(parameter->getType());
                parameter_info.name = parameter->getName() != nullptr ? parameter->getName() : "arg";
                if (parameter_info.type.empty()) {
                    supported = false;
                    break;
                }
                info.parameters.push_back(parameter_info);
            }
            if (!supported) {
                std::cerr << "ocarina_shader_header: skipping " << info.name
                          << " (unsupported parameter type or out/inout parameter)\n";
                continue;
            }
            functions.push_back(std::move(info));
            continue;
        }

        if (child->getKind() == Kind::Variable) {
            slang::VariableReflection *variable = child->asVariable();
            if (variable == nullptr) continue;
            VariableInfo info;
            info.name = variable->getName() != nullptr ? variable->getName() : "";
            info.type = map_type(variable->getType());
            if (info.name.empty() || info.type.empty()) {
                std::cerr << "ocarina_shader_header: skipping variable " << info.name
                          << " (unsupported type)\n";
                continue;
            }
            variables.push_back(std::move(info));
        }
    }
}

// Keeps a generated parameter name safe: `impl` would shadow the nested
// implementation struct the accessor body compiles against.
std::string parameter_name(const std::string &name, size_t index) {
    if (name.empty() || name == "impl") return "arg" + std::to_string(index);
    return name;
}

void write_header(const fs::path &output, const std::string &include_name, const std::string &display_path,
                  const std::string &name_space, const std::string &symbol, const std::string &source_text,
                  const std::vector<StructInfo> &structs, const std::vector<FunctionInfo> &functions,
                  const std::vector<VariableInfo> &variables, const std::vector<uint32_t> &spirv) {
    std::ostringstream header;
    header << "// Generated by ocarina_shader_header from " << display_path << ".\n"
           << "// Do not edit: rebuild the target to regenerate it.\n"
           << "#pragma once\n\n"
           << "#include \"dsl/api/external.h\"\n\n"
           << "namespace " << name_space << " {\n\n"
           << "struct " << symbol << " {\n"
           << "    // Generated implementation detail: the embedded source and the\n"
           << "    // library handle the accessors below compile against.\n"
           << "    struct impl {\n"
           << "        static const ::ocarina::string &source() noexcept {\n"
           << "            static const ::ocarina::string value = R\"OCARINA_SHADER("
           << source_text << ")OCARINA_SHADER\";\n"
           << "            return value;\n"
           << "        }\n"
           << "        static const ::ocarina::ExternalShader &library() noexcept {\n"
           << "            static const ::ocarina::ExternalShader value{\""
           << escape_string(include_name) << "\", source()};\n"
           << "            return value;\n"
           << "        }\n";
    if (!spirv.empty()) {
        header << "\n    // SPIR-V compiled from this file's entry points at build time.\n"
               << "    inline static const ::ocarina::vector<uint32_t> spirv = {";
        for (size_t index = 0u; index < spirv.size(); ++index) {
            if (index != 0u) header << ", ";
            header << spirv[index] << "u";
        }
        header << "};\n";
    }

    header << "    };\n";

    // Reflected shader structs become plain C++ aggregates of value types.
    if (!structs.empty()) header << '\n';
    for (const StructInfo &structure : structs) {
        header << "    // struct " << structure.name << "\n"
               << "    struct " << structure.name << " {\n";
        for (const StructFieldInfo &field : structure.fields) {
            // Inside namespace ocarina, so the value type needs no qualification.
            header << "        " << field.type << " " << field.name << ";\n";
        }
        header << "    };\n\n";
    }

    // Every reflected symbol is a static member: access is by class name, the
    // types are concrete, and no signature template is instantiated at a call
    // site, which is what the legacy generated headers did.
    if (!functions.empty()) header << '\n';
    for (const FunctionInfo &function : functions) {
        const bool is_void = function.return_type == "void";
        header << "    // " << function.return_type << " " << function.name << "(";
        for (size_t index = 0u; index < function.parameters.size(); ++index) {
            if (index != 0u) header << ", ";
            header << function.parameters[index].type << " " << function.parameters[index].name;
        }
        header << ")\n"
               << "    static " << (is_void ? "void" : "::ocarina::" + function.return_type) << " "
               << function.name << "(";
        for (size_t index = 0u; index < function.parameters.size(); ++index) {
            if (index != 0u) header << ", ";
            header << "const ::ocarina::" << function.parameters[index].type << " &"
                   << parameter_name(function.parameters[index].name, index);
        }
        header << ") noexcept {\n"
               << "        " << (is_void ? "" : "return ") << "impl::library()."
               << (is_void ? "call_statement" : "call<::ocarina::" + function.return_type + ">")
               << "(\"" << function.name << "\"";
        for (size_t index = 0u; index < function.parameters.size(); ++index) {
            header << ", " << parameter_name(function.parameters[index].name, index);
        }
        header << ");\n"
               << "    }\n\n";
    }

    // A variable is materialised inside a kernel, so it is a static accessor;
    // calling it yields the DSL value directly, with no get() suffix.
    if (!variables.empty()) header << '\n';
    for (const VariableInfo &variable : variables) {
        header << "    // " << variable.type << " " << variable.name << "\n"
               << "    static ::ocarina::" << variable.type << " " << variable.name << "() noexcept {\n"
               << "        return impl::library().variable_of<::ocarina::" << variable.type << ">(\""
               << variable.name << "\");\n"
               << "    }\n\n";
    }

    header << "};\n\n"
           << "}// namespace " << name_space << "\n";

    const fs::path directory = output.parent_path();
    if (!directory.empty()) fs::create_directories(directory);
    std::ofstream file{output, std::ios::binary};
    if (!file) fail("cannot write " + output.string());
    file << header.str();
    if (!file) fail("cannot write " + output.string());
}

}// namespace

int main(int argc, char **argv) {
    fs::path input;
    fs::path output;
    std::string include_name;
    std::string name_space = "ocarina::shader_library";

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        const auto next = [&]() -> std::string {
            if (index + 1 >= argc) fail("missing value for " + argument);
            return argv[++index];
        };
        if (argument == "--input") {
            input = next();
        } else if (argument == "--output") {
            output = next();
        } else if (argument == "--include-name") {
            include_name = next();
        } else if (argument == "--namespace") {
            name_space = next();
        } else {
            fail("unknown argument: " + argument);
        }
    }
    if (input.empty() || output.empty()) {
        fail("usage: ocarina_shader_header --input <shader> --output <header.hpp> [--namespace <ns>]");
    }
    if (!fs::exists(input)) fail("shader not found: " + input.string());

    const std::string extension = input.extension().string();
    if (extension != ".slang" && extension != ".hlsl" && extension != ".glsl" && extension != ".hlsli") {
        fail("unsupported shader extension: " + input.string());
    }

    // Slang compiles the library with the front-end matching the extension.
    SlangGlobalSessionDesc global_desc;
    global_desc.enableGLSL = true;
    slang::IGlobalSession *global_session = nullptr;
    if (SLANG_FAILED(slang::createGlobalSession(&global_desc, &global_session)) || global_session == nullptr) {
        fail("cannot create the Slang global session");
    }

    slang::TargetDesc target{};
    target.format = SLANG_SPIRV;
    target.profile = global_session->findProfile("spirv_1_5");

    const std::string search_path = fs::absolute(input).parent_path().generic_string();
    const char *search_paths[] = {search_path.c_str()};

    slang::SessionDesc session_desc{};
    session_desc.targets = &target;
    session_desc.targetCount = 1;
    session_desc.searchPaths = search_paths;
    session_desc.searchPathCount = 1;
    session_desc.allowGLSLSyntax = true;
    session_desc.defaultMatrixLayoutMode = SLANG_MATRIX_LAYOUT_ROW_MAJOR;

    slang::ISession *session = nullptr;
    if (SLANG_FAILED(global_session->createSession(session_desc, &session)) || session == nullptr) {
        fail("cannot create the Slang session");
    }

    const std::string source = read_file(input);
    const std::string absolute_path = fs::absolute(input).generic_string();
    const std::string symbol = library_name(input);

    Slang::ComPtr<slang::IBlob> diagnostics;
    Slang::ComPtr<slang::IModule> module;
    module.attach(session->loadModuleFromSourceString(symbol.c_str(), absolute_path.c_str(),
                                                      source.c_str(), diagnostics.writeRef()));
    if (diagnostics && diagnostics->getBufferSize() != 0u) {
        std::cerr << static_cast<const char *>(diagnostics->getBufferPointer()) << '\n';
    }
    if (!module) fail("Slang could not compile " + input.string());

    std::vector<StructInfo> structs;
    std::vector<FunctionInfo> functions;
    std::vector<VariableInfo> variables;
    reflect_module(module.get(), input.string(), structs, functions, variables);

    // SPIR-V is only produced for files that declare entry points; a pure
    // library file is included as source by the stages that use it.
    std::vector<uint32_t> spirv;
    if (module->getDefinedEntryPointCount() > 0) {
        Slang::ComPtr<slang::IBlob> target_diagnostics;
        Slang::ComPtr<slang::IBlob> target_code;
        const SlangResult result = module->getTargetCode(0, target_code.writeRef(), target_diagnostics.writeRef());
        if (target_diagnostics && target_diagnostics->getBufferSize() != 0u) {
            std::cerr << static_cast<const char *>(target_diagnostics->getBufferPointer()) << '\n';
        }
        if (SLANG_SUCCEEDED(result) && target_code) {
            const auto *words = static_cast<const uint32_t *>(target_code->getBufferPointer());
            spirv.assign(words, words + target_code->getBufferSize() / sizeof(uint32_t));
        } else {
            std::cerr << "ocarina_shader_header: no SPIR-V produced for " << input.string() << '\n';
        }
    }

    if (include_name.empty()) include_name = input.generic_string();
    // Distinct namespace so the compiler can tell embedded libraries apart from
    // ordinary files when it resolves the include.
    include_name = "ocarina_embedded/" + include_name;
    write_header(output, include_name, input.generic_string(), name_space, symbol, source, structs,
                 functions, variables, spirv);
    std::cout << "ocarina_shader_header: " << input.string() << " -> " << output.string() << " ("
              << structs.size() << " structs, " << functions.size() << " functions, "
              << variables.size() << " variables, "
              << spirv.size() * 4u << " SPIR-V bytes)\n";
    // The tool exits right away; Slang's teardown order across the global
    // session, the session and the reflected module is not worth risking here.
    return EXIT_SUCCESS;
}