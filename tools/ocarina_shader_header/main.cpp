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
    bool is_struct{false};
};

struct FunctionInfo {
    std::string name;
    std::string return_type;
    bool return_is_struct{false};
    std::vector<ParameterInfo> parameters;
};

struct VariableInfo {
    std::string name;
    std::string type;
};

struct StructFieldInfo {
    std::string type;        // value type of the aggregate: float3
    std::string proxy_type;  // DSL type used by the factory: Float3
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

// Prefix used to keep the mirrored structs of different libraries apart.
std::string g_struct_prefix;

[[nodiscard]] std::string struct_cpp_name(const std::string &name);

// Maps a Slang type onto the DSL type name. Returns an empty string for types
// the DSL has no proxy for. A reflected struct maps onto its mirrored C++ name.
std::string map_type(slang::TypeReflection *type, bool *is_struct = nullptr) {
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
        case Kind::Struct: {
            const char *name = type->getName();
            if (name == nullptr || name[0] == '\0') return {};
            if (is_struct != nullptr) *is_struct = true;
            // The shader's short name; emission qualifies it per context.
            return sanitize_identifier(name);
        }
        default: return {};
    }
}

// Raw value spelling of a DSL proxy type (Float3 -> float3). Reflected struct
// fields use it so the generated C++ struct is a plain aggregate of value types.
std::string map_value_type(slang::TypeReflection *type) {
    // A struct field of struct type is not supported by the mirror yet.
    if (type != nullptr && type->getKind() == slang::TypeReflection::Kind::Struct) return {};
    std::string proxy = map_type(type);
    if (proxy.empty() || proxy == "void") return {};
    if (std::isupper(static_cast<unsigned char>(proxy.front()))) {
        proxy.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(proxy.front())));
    }
    return proxy;
}

// Mirrored structs live in a namespace of their library and keep the shader's
// own name: the stage prints the short name, so it must stay `Material`.
[[nodiscard]] std::string struct_namespace() { return g_struct_prefix + "_shader"; }

[[nodiscard]] std::string struct_cpp_name(const std::string &name) {
    return struct_namespace() + "::" + sanitize_identifier(name);
}

// Value type -> DSL proxy type (float3 -> Float3) for factory parameters.
[[nodiscard]] std::string to_proxy_type(std::string value_type) {
    if (!value_type.empty() && std::islower(static_cast<unsigned char>(value_type.front()))) {
        value_type.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(value_type.front())));
    }
    return value_type;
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
                field_info.proxy_type = to_proxy_type(field_info.type);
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
            info.return_type = map_type(function->getReturnType(), &info.return_is_struct);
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
                parameter_info.type = map_type(parameter->getType(), &parameter_info.is_struct);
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

// Reflected declaration of a struct, used to convert a C++ value into the
// shader's struct (and back) field by field.
const StructInfo *find_struct(const std::vector<StructInfo> &structs, const std::string &name) {
    for (const StructInfo &structure : structs) {
        if (structure.name == name) return &structure;
    }
    return nullptr;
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
           << "namespace " << name_space << " {\n\n";

    // Mirrored shader structs first, in a namespace of their own: the DSL keeps
    // the shader's short name (Material) while the C++ type stays unique.
    if (!structs.empty()) {
        header << "namespace " << struct_namespace() << " {\n\n";
        for (const StructInfo &structure : structs) {
            header << "// struct " << structure.name << "\n"
                   << "struct " << sanitize_identifier(structure.name) << " {\n";
            for (const StructFieldInfo &field : structure.fields) {
                // Inside namespace ocarina, so the value type needs no qualification.
                header << "    " << field.type << " " << field.name << ";\n";
            }
            header << "};\n\n";
        }
        header << "}// namespace " << struct_namespace() << "\n\n";
        header << "}// namespace " << name_space << "\n\n";
        // Register each struct before anything uses Var<Struct>: the macro
        // specializes the proxy, and the definition comes from the library.
        for (const StructInfo &structure : structs) {
            header << "OC_BUILTIN_STRUCT(" << name_space << "::" << struct_namespace() << ", "
                   << sanitize_identifier(structure.name);
            for (const StructFieldInfo &field : structure.fields) {
                header << ", " << field.name;
            }
            header << ") {};\n\n";
        }
        header << "namespace " << name_space << " {\n\n";
    }

    header << "struct " << symbol << " {\n"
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
        header << "\n        // SPIR-V compiled from this file's entry points at build time.\n"
               << "        inline static const ::ocarina::vector<uint32_t> spirv = {";
        for (size_t index = 0u; index < spirv.size(); ++index) {
            if (index != 0u) header << ", ";
            header << spirv[index] << "u";
        }
        header << "};\n";
    }
    header << "    };\n";

    // Shader structs as C++ values: the fields are DSL types, so a value can be
    // filled with constants or with kernel expressions and passed straight to
    // the library functions below.
    if (!structs.empty()) header << '\n';
    for (const StructInfo &structure : structs) {
        header << "    // struct " << structure.name << " (declared by the shader)\n"
               << "    struct " << sanitize_identifier(structure.name) << " {\n";
        for (const StructFieldInfo &field : structure.fields) {
            header << "        ::ocarina::" << field.proxy_type << " " << field.name << ";\n";
        }
        header << "    };\n\n";
    }

    // Every reflected symbol is a static member: access is by class name, the
    // types are concrete, and no signature template is instantiated at a call
    // site, which is what the legacy generated headers did.
    if (!functions.empty()) header << '\n';
    for (const FunctionInfo &function : functions) {
        const bool is_void = function.return_type == "void";
        const std::string return_type =
            is_void ? "void"
                    : (function.return_is_struct ? function.return_type
                                                 : "::ocarina::" + function.return_type);
        header << "    // " << function.return_type << " " << function.name << "(";
        for (size_t index = 0u; index < function.parameters.size(); ++index) {
            if (index != 0u) header << ", ";
            header << function.parameters[index].type << " " << function.parameters[index].name;
        }
        header << ")\n"
               << "    static " << return_type << " " << function.name << "(";
        for (size_t index = 0u; index < function.parameters.size(); ++index) {
            if (index != 0u) header << ", ";
            const ParameterInfo &parameter = function.parameters[index];
            header << "const "
                   << (parameter.is_struct ? sanitize_identifier(parameter.type)
                                           : "::ocarina::" + parameter.type)
                   << " &" << parameter_name(parameter.name, index);
        }
        header << ") noexcept {\n";

        const auto emit_argument = [&](size_t index) {
            const ParameterInfo &parameter = function.parameters[index];
            const std::string name = parameter_name(parameter.name, index);
            if (!parameter.is_struct) {
                header << name;
                return;
            }
            // Pass the C++ value as the shader struct: one field per member.
            const StructInfo *structure = find_struct(structs, parameter.type);
            header << "impl::library().construct<" << struct_namespace() << "::"
                   << sanitize_identifier(parameter.type) << ">(\"" << parameter.type << "\"";
            if (structure != nullptr) {
                for (const StructFieldInfo &field : structure->fields) {
                    header << ", " << name << "." << field.name;
                }
            }
            header << ")";
        };

        if (function.return_is_struct) {
            // Call, then turn the shader value back into the C++ struct.
            header << "        auto value = impl::library().call<::ocarina::Var<"
                   << struct_namespace() << "::" << sanitize_identifier(function.return_type) << ">>(\""
                   << function.name << "\"";
            for (size_t index = 0u; index < function.parameters.size(); ++index) {
                header << ", ";
                emit_argument(index);
            }
            header << ");\n"
                   << "        return " << sanitize_identifier(function.return_type) << "{";
            const StructInfo *structure = find_struct(structs, function.return_type);
            if (structure != nullptr) {
                for (size_t index = 0u; index < structure->fields.size(); ++index) {
                    if (index != 0u) header << ", ";
                    header << "value." << structure->fields[index].name;
                }
            }
            header << "};\n";
        } else {
            header << "        " << (is_void ? "" : "return ") << "impl::library()."
                   << (is_void ? "call_statement" : "call<" + return_type + ">")
                   << "(\"" << function.name << "\"";
            for (size_t index = 0u; index < function.parameters.size(); ++index) {
                header << ", ";
                emit_argument(index);
            }
            header << ");\n";
        }
        header << "    }\n\n";
    }

    // A variable is materialised inside a kernel, so it is a static accessor;
    // calling it yields the DSL value directly, with no get() suffix.
    if (!variables.empty()) header << '\n';
    for (const VariableInfo &variable : variables) {
        header << "    // " << variable.type << " " << variable.name << "\n"
               << "    inline static const ::ocarina::" << variable.type << " " << variable.name
               << "{impl::library().variable_of<::ocarina::" << variable.type << ">(\""
               << variable.name << "\")};\n\n";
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
    g_struct_prefix = symbol;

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