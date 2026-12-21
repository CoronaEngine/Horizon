// Build a self-contained Slang function library and its typed Ocarina proxies.
#include <slang.h>
#include <slang-com-ptr.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Slang::ComPtr;
using std::string;
using std::string_view;

[[noreturn]] void fail(const string &message) {
    throw std::runtime_error(message);
}

struct Options {
    fs::path input, header, source, depfile;
    string include_name, alias, module;
};

bool identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

string identifier(string name) {
    static const std::set<string_view> keywords{
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break",
        "case", "catch", "char", "char8_t", "char16_t", "char32_t", "class", "compl", "concept",
        "const", "consteval", "constexpr", "constinit", "const_cast", "continue", "co_await",
        "co_return", "co_yield", "decltype", "default", "delete", "do", "double", "dynamic_cast",
        "else", "enum", "explicit", "export", "extern", "false", "float", "for", "friend", "goto",
        "if", "inline", "int", "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq",
        "nullptr", "operator", "or", "or_eq", "private", "protected", "public", "register",
        "reinterpret_cast", "requires", "return", "short", "signed", "sizeof", "static", "static_assert",
        "static_cast", "struct", "switch", "template", "this", "thread_local", "throw", "true", "try",
        "typedef", "typeid", "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
        "wchar_t", "while", "xor", "xor_eq"};
    if (name.empty() || (name.front() >= '0' && name.front() <= '9') ||
        !std::all_of(name.begin(), name.end(), identifier_char) || keywords.contains(name))
        fail("invalid C++ identifier '" + name + "'");
    return name;
}

Options parse_options(int argc, char **argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const string arg = argv[i];
        if (++i == argc) fail("missing value for " + arg);
        const string value = argv[i];
        if (arg == "--input") opt.input = value;
        else if (arg == "--output") opt.header = value;
        else if (arg == "--source") opt.source = value;
        else if (arg == "--depfile") opt.depfile = value;
        else if (arg == "--include-name") opt.include_name = value;
        else if (arg == "--alias") opt.alias = identifier(value);
        else fail("unknown option " + arg);
    }
    if (opt.input.empty() || opt.header.empty() || opt.source.empty() || opt.depfile.empty() || opt.include_name.empty())
        fail("usage: ocarina_shader_header --input <shader> --output <header.hpp> --source <source.cpp> "
             "--include-name <relative shader path> --depfile <file> [--alias <identifier>]");
    opt.input = fs::absolute(opt.input).lexically_normal();
    const string ext = opt.input.extension().string();
    if (ext != ".slang" && ext != ".hlsl" && ext != ".hlsli" && ext != ".glsl")
        fail("unsupported function library extension " + ext);
    if (opt.alias.empty()) {
        opt.alias = opt.input.stem().string() + '_' + ext.substr(1);
        for (char &c : opt.alias) if (!identifier_char(c)) c = '_';
        if (opt.alias.front() >= '0' && opt.alias.front() <= '9') opt.alias.insert(0, "_");
    }
    if (opt.alias == "oc_library") fail("reserved proxy name 'oc_library'");
    // Stable across checkouts. Use the logical path, including directories, to
    // isolate same-named files, and allow different aliases for the same path.
    const auto logical = fs::path(opt.include_name).lexically_normal();
    if (logical.is_absolute()) fail("--include-name must be relative");
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : logical.generic_string() + ':' + opt.alias)
        hash = (hash ^ c) * 1099511628211ull;
    std::ostringstream id;
    id << "oc_lib_" << std::hex << std::setw(16) << std::setfill('0') << hash;
    opt.module = id.str();
    return opt;
}

string read_source(const fs::path &path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) fail("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

void write_file(const fs::path &path, string_view contents) {
    if (path.has_parent_path()) fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file << contents;
    file.close();
    if (!file) fail("cannot write " + path.string());
}

void diagnose(slang::IBlob *blob) {
    if (blob && blob->getBufferSize())
        std::cerr.write(static_cast<const char *>(blob->getBufferPointer()), blob->getBufferSize());
}

ComPtr<slang::ISession> create_session(slang::IGlobalSession &global) {
    slang::TargetDesc target{};
    target.format = SLANG_SPIRV;
    target.profile = global.findProfile("spirv_1_5");
    target.floatingPointMode = SLANG_FLOATING_POINT_MODE_PRECISE;
    slang::SessionDesc desc{};
    desc.targets = &target;
    desc.targetCount = 1;
    desc.defaultMatrixLayoutMode = SLANG_MATRIX_LAYOUT_ROW_MAJOR;
    desc.allowGLSLSyntax = true;
    ComPtr<slang::ISession> session;
    if (SLANG_FAILED(global.createSession(desc, session.writeRef()))) fail("cannot create Slang session");
    return session;
}

// One fresh session per pass. Native import dependencies would require shipping
// more modules to the runtime. Textual #includes become part of the serialized IR.
slang::IModule *load_library(slang::ISession &session, const string &name, const fs::path &path,
                            const string &source) {
    ComPtr<slang::IBlob> diagnostics;
    auto *module = session.loadModuleFromSourceString(name.c_str(), path.generic_string().c_str(),
                                                      source.c_str(), diagnostics.writeRef());
    diagnose(diagnostics);
    if (!module) fail("Slang failed to compile " + path.string());
    if (module->getDefinedEntryPointCount()) fail("shader stage entry points are not allowed in function libraries");
    for (SlangInt i = 0; i < session.getLoadedModuleCount(); ++i) {
        auto *dependency = session.getLoadedModule(i);
        if (dependency != module)
            fail("cannot embed Slang import '" + string(dependency->getName()) + "'; use #include for library dependencies");
    }
    auto *layout = module->getLayout(0, diagnostics.writeRef());
    diagnose(diagnostics);
    if (!layout) fail("cannot reflect function library layout");
    if (layout->getParameterCount()) fail("global shader parameters and resources are not allowed in function libraries");
    return module;
}

struct Type {
    string slang, proxy, value;
    bool structure = false;
};

struct Field {
    Type type;
    string name;
};

struct Function {
    string name;
    Type result;
    std::vector<Type> arguments;
    bool constant = false;
};

struct Library {
    std::map<string, std::vector<Field>> structs;
    std::vector<Function> functions;
};

Type reflect_type(slang::TypeReflection *type, const string &where, bool allow_struct = true) {
    using Kind = slang::TypeReflection::Kind;
    if (type) switch (type->getKind()) {
        case Kind::Scalar:
            switch (type->getScalarType()) {
                case SLANG_SCALAR_TYPE_VOID: return {"void", "void", "void"};
                case SLANG_SCALAR_TYPE_BOOL: return {"bool", "Bool", "bool"};
                case SLANG_SCALAR_TYPE_FLOAT16: return {"float16_t", "Half", "half"};
                case SLANG_SCALAR_TYPE_FLOAT32: return {"float", "Float", "float"};
                case SLANG_SCALAR_TYPE_INT32: return {"int", "Int", "int"};
                case SLANG_SCALAR_TYPE_UINT32: return {"uint", "Uint", "uint"};
                default: break;
            }
            break;
        case Kind::Vector: {
            const auto n = type->getElementCount();
            if (n < 2 || n > 4) break;
            const auto element = reflect_type(type->getElementType(), where, false);
            const auto dim = std::to_string(n);
            return {"vector<" + element.slang + "," + dim + ">", element.proxy + dim, element.value + dim};
        }
        case Kind::Matrix: {
            const auto rows = type->getRowCount(), columns = type->getColumnCount();
            if (rows < 2 || rows > 4 || columns < 2 || columns > 4 ||
                type->getElementType()->getScalarType() != slang::TypeReflection::Float32) break;
            // Ocarina emits each column as a Slang row.
            const auto r = std::to_string(rows), c = std::to_string(columns);
            return {"float" + r + "x" + c, "Float" + c + "x" + r, "float" + c + "x" + r};
        }
        case Kind::Struct:
            if (!allow_struct) fail(where + ": nested structures are not supported");
            if (type->getName()) {
                auto name = identifier(type->getName());
                return {name, name, name, true};
            }
            break;
        default: break;
    }
    fail(where + ": unsupported type (expected scalar, vector, float matrix or flat struct)");
}

Library reflect(slang::IModule &module, const string &alias) {
    using Kind = slang::DeclReflection::Kind;
    auto *root = module.getModuleReflection();
    if (!root) fail("missing Slang module reflection");
    Library lib;
    std::set<std::vector<string>> signatures;
    for (auto *decl : root->getChildren()) {
        if (decl->getKind() == Kind::Unsupported) continue;
        if (!decl->getName()) fail("anonymous declarations cannot be exported");
        const auto name = identifier(decl->getName());
        if (name == alias || name == "oc_library") fail("reserved proxy name '" + name + "'; choose another --alias or symbol");
        if (decl->findModifier(slang::Modifier::Extern)) fail(name + ": extern declarations are not supported");
        if (decl->getKind() == Kind::Struct) {
            auto &fields = lib.structs[name];
            // TypeReflection omits static fields and methods. Inspect all
            // declarations, ignoring the initializer synthesized by Slang.
            for (auto *child : decl->getChildren()) {
                if (child->getKind() == Kind::Func && child->getName() && string_view(child->getName()) == "$init")
                    continue;
                if (child->getKind() != Kind::Variable || child->asVariable()->findModifier(slang::Modifier::Static))
                    fail(name + ": only non-static data fields are supported in library structures");
                auto *field = child->asVariable();
                const auto member = identifier(field->getName());
                fields.push_back({reflect_type(field->getType(), name + "." + member, false), member});
            }
            if (fields.empty()) fail(name + ": empty structures cannot be exported");
        } else if (decl->getKind() == Kind::Variable) {
            auto *variable = decl->asVariable();
            if (!variable->findModifier(slang::Modifier::Static) || !variable->findModifier(slang::Modifier::Const))
                fail(name + ": only static const globals are supported");
            lib.functions.push_back({name, reflect_type(variable->getType(), name), {}, true});
        } else if (decl->getKind() == Kind::Func) {
            if (name == "main") fail("main is not allowed in a function library");
            auto *fn = decl->asFunction();
            Function function{name, reflect_type(fn->getReturnType(), name + " return"), {}};
            std::vector<string> signature{name};
            for (unsigned i = 0; i < fn->getParameterCount(); ++i) {
                auto *param = fn->getParameterByIndex(i);
                const auto where = name + " parameter " + std::to_string(i + 1);
                if (param->findModifier(slang::Modifier::Out) || param->findModifier(slang::Modifier::InOut))
                    fail(where + ": out/inout arguments are not supported");
                function.arguments.push_back(reflect_type(param->getType(), where));
                signature.push_back(function.arguments.back().slang);
            }
            // A forward declaration and its definition share one proxy.
            if (signatures.insert(std::move(signature)).second) lib.functions.push_back(std::move(function));
        } else {
            fail(name + ": only top-level functions, static constants and flat structures are supported");
        }
    }
    if (lib.functions.empty()) fail("the library exposes no functions or constants");
    return lib;
}

template<typename Sequence, typename Emit>
void list(std::ostream &out, const Sequence &items, Emit emit) {
    for (size_t i = 0; i < items.size(); ++i) {
        if (i) out << ", ";
        emit(items[i], i);
    }
}

// Keep the original source private. Export only uniquely named value types and
// forwarding functions, so modules can be imported into the same kernel.
string wrapper(const Options &opt, const Library &lib) {
    std::ostringstream out;
    const string prefix = opt.module + "_";
    const string impl = prefix + "implementation";
    const auto type_name = [&](const Type &type) { return type.structure ? prefix + type.slang : type.slang; };
    out << "module " << opt.module << ";\nnamespace " << impl << " {\n#include \""
        << opt.input.filename().generic_string() << "\"\n}\n";
    for (const auto &[name, fields] : lib.structs) {
        out << "public struct " << prefix << name << " {\n";
        for (const auto &field : fields) out << "    public " << field.type.slang << ' ' << field.name << ";\n";
        out << "}\n";
    }
    for (const auto &fn : lib.functions) {
        // Slang checks the full call graph against the baseline profile. A
        // helper cannot silently add e.g. subgroup arithmetic to an EDSL kernel.
        out << "[require(spirv_1_5)]\npublic " << type_name(fn.result) << ' ' << prefix << fn.name << '(';
        list(out, fn.arguments, [&](const Type &arg, size_t i) { out << type_name(arg) << " a" << i; });
        out << ") {\n    ";
        if (fn.result.structure) out << "let result = ";
        else if (fn.result.slang != "void") out << "return ";
        out << impl << "::" << fn.name;
        if (!fn.constant) {
            out << '(';
            list(out, fn.arguments, [&](const Type &arg, size_t i) {
                if (!arg.structure) {
                    out << "a" << i;
                    return;
                }
                out << impl << "::" << arg.slang << '(';
                list(out, lib.structs.at(arg.slang), [&](const Field &field, size_t) { out << "a" << i << '.' << field.name; });
                out << ')';
            });
            out << ')';
        }
        out << ";\n";
        if (fn.result.structure) {
            out << "    return " << type_name(fn.result) << '(';
            list(out, lib.structs.at(fn.result.slang), [&](const Field &field, size_t) { out << "result." << field.name; });
            out << ");\n";
        }
        out << "}\n";
    }
    return out.str();
}

string generate_header(const Options &opt, const Library &lib) {
    std::ostringstream out;
    const string prefix = opt.module + "_";
    const string ns = "ocarina::shader_library::" + opt.alias + "_shader";
    out << "// Generated by ocarina_shader_header.\n#pragma once\n\n"
        << "#include \"dsl/api/external.h\"\n";
    // OC_BUILTIN_STRUCT uses the unqualified C++ type name in emitted Slang.
    if (!lib.structs.empty()) {
        out << "#include \"dsl/types/struct.h\"\n\nnamespace " << ns << " {\n";
        for (const auto &[name, fields] : lib.structs) {
            out << "struct " << prefix << name << " {\n";
            for (const auto &field : fields) out << "    " << field.type.value << ' ' << field.name << ";\n";
            out << "};\n";
        }
        out << "}\n";
        for (const auto &[name, fields] : lib.structs) {
            out << "OC_BUILTIN_STRUCT(" << ns << ", " << prefix << name;
            for (const auto &field : fields) out << ", " << field.name;
            out << ") {};\n";
        }
    }
    out << "\nnamespace ocarina::shader_library {\nstruct " << opt.alias << " {\n"
        << "private:\n    static const ::std::shared_ptr<const ::ocarina::ShaderLibrary> &oc_library();\npublic:\n";
    for (const auto &[name, fields] : lib.structs) {
        out << "    struct " << name << " {\n";
        for (const auto &field : fields) out << "        ::ocarina::" << field.type.proxy << ' ' << field.name << ";\n";
        out << "    };\n";
    }
    const auto type_name = [&](const Type &type) {
        if (type.structure) return "::ocarina::Var<::" + ns + "::" + prefix + type.value + ">";
        return type.value == "void" ? type.value : "::ocarina::" + type.proxy;
    };
    for (const auto &fn : lib.functions) {
        out << "    static auto " << fn.name << '(';
        list(out, fn.arguments, [&](const Type &arg, size_t i) {
            out << "const " << (arg.structure ? arg.proxy : type_name(arg)) << " &a" << i;
        });
        out << ") {\n        " << (fn.result.structure ? "auto result = " : "return ")
            << "::ocarina::detail::external_call<" << type_name(fn.result) << ">(oc_library(), \""
            << prefix << fn.name << '"';
        for (size_t i = 0; i < fn.arguments.size(); ++i) {
            const auto &arg = fn.arguments[i];
            if (!arg.structure) {
                out << ", a" << i;
                continue;
            }
            out << ", ::ocarina::detail::external_call<" << type_name(arg) << ">(oc_library(), \""
                << prefix << arg.value << '"';
            for (const auto &field : lib.structs.at(arg.value)) out << ", a" << i << '.' << field.name;
            out << ')';
        }
        out << ");\n";
        if (fn.result.structure) {
            out << "        return " << fn.result.proxy << '{';
            list(out, lib.structs.at(fn.result.value), [&](const Field &field, size_t) { out << "result." << field.name; });
            out << "};\n";
        }
        out << "    }\n";
    }
    out << "};\n} // namespace ocarina::shader_library\n";
    return out.str();
}

string generate_cpp(const Options &opt, const char *build_tag, slang::IBlob &ir) {
    std::ostringstream out;
    out << "// Generated by ocarina_shader_header.\n#include \""
        << opt.header.lexically_relative(opt.source.parent_path()).generic_string() << "\"\n\n"
        << "namespace ocarina::shader_library {\n"
        << "const ::std::shared_ptr<const ::ocarina::ShaderLibrary> &" << opt.alias << "::oc_library() {\n"
        << "    static constexpr unsigned char ir[] = {";
    const auto *bytes = static_cast<const unsigned char *>(ir.getBufferPointer());
    for (size_t i = 0; i < ir.getBufferSize(); ++i) {
        if (i % 24 == 0) out << "\n        ";
        out << unsigned(bytes[i]) << ',';
    }
    out << "\n    };\n    static const auto library = ::std::make_shared<const ::ocarina::ShaderLibrary>("
        << std::quoted(opt.module) << ", " << std::quoted(build_tag) << ", ir, sizeof(ir));\n"
        << "    return library;\n}\n} // namespace ocarina::shader_library\n";
    return out.str();
}

string escape_depfile(const fs::path &path) {
    string result;
    for (char c : path.generic_string()) {
        if (c == ' ' || c == '#' || c == '\t') result += '\\';
        if (c == '$') result += '$';
        result += c;
    }
    return result;
}

string depfile(const Options &opt, slang::IModule &root) {
    std::set<fs::path> paths{opt.input};
    for (SlangInt32 i = 0; i < root.getDependencyFileCount(); ++i)
        paths.insert(fs::absolute(root.getDependencyFilePath(i)).lexically_normal());
    string result = escape_depfile(opt.header) + ':';
    for (const auto &path : paths) result += ' ' + escape_depfile(path);
    return result + '\n';
}

} // namespace

int main(int argc, char **argv) try {
    const auto opt = parse_options(argc, argv);
    SlangGlobalSessionDesc desc{};
    desc.enableGLSL = true;
    ComPtr<slang::IGlobalSession> global;
    if (SLANG_FAILED(slang::createGlobalSession(&desc, global.writeRef()))) fail("cannot initialize Slang");
    auto discovery = create_session(*global.get());
    auto *root = load_library(*discovery.get(), opt.module + "_root", opt.input, read_source(opt.input));
    const auto lib = reflect(*root, opt.alias);

    auto packaging = create_session(*global.get());
    const auto path = opt.input.parent_path() / (opt.module + ".slang");
    auto *module = load_library(*packaging.get(), opt.module, path, wrapper(opt, lib));
    ComPtr<slang::IBlob> ir;
    if (SLANG_FAILED(module->serialize(ir.writeRef())) || !ir || !ir->getBufferSize())
        fail("cannot serialize Slang module " + opt.module);
    write_file(opt.source, generate_cpp(opt, global->getBuildTagString(), *ir.get()));
    write_file(opt.header, generate_header(opt, lib));
    write_file(opt.depfile, depfile(opt, *root));
    return 0;
} catch (const std::exception &e) {
    std::cerr << "ocarina_shader_header: " << e.what() << '\n';
    return 1;
}
