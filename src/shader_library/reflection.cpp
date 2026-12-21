#include "reflection.h"

#include <slang.h>

#include <algorithm>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ocarina::shader_library
{
namespace
{

using std::string;
using std::string_view;

bool identifier_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

}  // namespace

string checked_identifier(string name)
{
    static const std::set<string_view> keywords{
        "alignas",     "alignof",   "and",        "and_eq",    "asm",      "auto",         "bitand",
        "bitor",       "bool",      "break",      "case",      "catch",    "char",         "char8_t",
        "char16_t",    "char32_t",  "class",      "compl",     "concept",  "const",        "consteval",
        "constexpr",   "constinit", "const_cast", "continue",  "co_await", "co_return",    "co_yield",
        "decltype",    "default",   "delete",     "do",        "double",   "dynamic_cast", "else",
        "enum",        "explicit",  "export",     "extern",    "false",    "float",        "for",
        "friend",      "goto",      "if",         "inline",    "int",      "long",         "mutable",
        "namespace",   "new",       "noexcept",   "not",       "not_eq",   "nullptr",      "operator",
        "or",          "or_eq",     "private",    "protected", "public",   "register",     "reinterpret_cast",
        "requires",    "return",    "short",      "signed",    "sizeof",   "static",       "static_assert",
        "static_cast", "struct",    "switch",     "template",  "this",     "thread_local", "throw",
        "true",        "try",       "typedef",    "typeid",    "typename", "union",        "unsigned",
        "using",       "virtual",   "void",       "volatile",  "wchar_t",  "while",        "xor",
        "xor_eq"};
    if (name.empty() || (name.front() >= '0' && name.front() <= '9') ||
        !std::all_of(name.begin(), name.end(), identifier_char) || keywords.contains(name))
        throw std::runtime_error("invalid C++ identifier '" + name + "'");
    return name;
}

namespace
{

Type reflect_type(slang::TypeReflection *type, const string &where, bool allow_struct = true)
{
    using Kind = slang::TypeReflection::Kind;
    if (type)
        switch (type->getKind())
        {
            case Kind::Scalar:
                switch (type->getScalarType())
                {
                    case SLANG_SCALAR_TYPE_VOID:
                        return {"void", "void", "void"};
                    case SLANG_SCALAR_TYPE_BOOL:
                        return {"bool", "Bool", "bool"};
                    case SLANG_SCALAR_TYPE_FLOAT16:
                        return {"float16_t", "Half", "half"};
                    case SLANG_SCALAR_TYPE_FLOAT32:
                        return {"float", "Float", "float"};
                    case SLANG_SCALAR_TYPE_INT32:
                        return {"int", "Int", "int"};
                    case SLANG_SCALAR_TYPE_UINT32:
                        return {"uint", "Uint", "uint"};
                    default:
                        break;
                }
                break;
            case Kind::Vector:
            {
                const auto n = type->getElementCount();
                if (n < 2 || n > 4)
                    break;
                const auto element = reflect_type(type->getElementType(), where, false);
                const auto dim = std::to_string(n);
                return {"vector<" + element.slang + "," + dim + ">", element.proxy + dim, element.value + dim};
            }
            case Kind::Matrix:
            {
                const auto rows = type->getRowCount(), columns = type->getColumnCount();
                if (rows < 2 || rows > 4 || columns < 2 || columns > 4 ||
                    type->getElementType()->getScalarType() != slang::TypeReflection::Float32)
                    break;
                // Ocarina emits each column as a Slang row.
                const auto r = std::to_string(rows), c = std::to_string(columns);
                return {"float" + r + "x" + c, "Float" + c + "x" + r, "float" + c + "x" + r};
            }
            case Kind::Struct:
                if (!allow_struct)
                    throw std::runtime_error(where + ": nested structures are not supported");
                if (type->getName())
                {
                    auto name = checked_identifier(type->getName());
                    return {name, name, name, true};
                }
                break;
            default:
                break;
        }
    throw std::runtime_error(where + ": unsupported type (expected scalar, vector, float matrix or flat struct)");
}

}  // namespace

string default_proxy_alias(string file_name)
{
    if (file_name.empty())
        throw std::runtime_error("missing shader library filename");
    for (char &c : file_name)
        if (!identifier_char(c))
            c = '_';
    if (file_name.front() >= '0' && file_name.front() <= '9')
        file_name.insert(0, "_");
    return file_name;
}

Library reflect(slang::IModule &module, const string &module_name, const string &alias)
{
    using Kind = slang::DeclReflection::Kind;
    auto *root = module.getModuleReflection();
    if (!root)
        throw std::runtime_error("missing Slang module reflection");
    Library lib;
    lib.module = module_name;
    lib.alias = alias;
    std::set<std::vector<string>> signatures;
    for (auto *decl : root->getChildren())
    {
        if (decl->getKind() == Kind::Unsupported)
            continue;
        if (!decl->getName())
            throw std::runtime_error("anonymous declarations cannot be exported");
        const auto name = checked_identifier(decl->getName());
        if (name == alias || name == "oc_library")
            throw std::runtime_error("reserved proxy name '" + name + "'; choose another --alias or symbol");
        if (decl->findModifier(slang::Modifier::Extern))
            throw std::runtime_error(name + ": extern declarations are not supported");
        if (decl->getKind() == Kind::Struct)
        {
            auto &fields = lib.structs[name];
            // TypeReflection omits static fields and methods. Inspect all
            // declarations, ignoring the initializer synthesized by Slang.
            for (auto *child : decl->getChildren())
            {
                if (child->getKind() == Kind::Func && child->getName() && string_view(child->getName()) == "$init")
                    continue;
                if (child->getKind() != Kind::Variable || child->asVariable()->findModifier(slang::Modifier::Static))
                    throw std::runtime_error(name +
                                             ": only non-static data fields are supported in library structures");
                auto *field = child->asVariable();
                const auto member = checked_identifier(field->getName());
                fields.push_back({reflect_type(field->getType(), name + "." + member, false), member});
            }
            if (fields.empty())
                throw std::runtime_error(name + ": empty structures cannot be exported");
        }
        else if (decl->getKind() == Kind::Variable)
        {
            auto *variable = decl->asVariable();
            if (!variable->findModifier(slang::Modifier::Static) || !variable->findModifier(slang::Modifier::Const))
                throw std::runtime_error(name + ": only static const globals are supported");
            lib.functions.push_back({name, reflect_type(variable->getType(), name), {}, true});
        }
        else if (decl->getKind() == Kind::Func)
        {
            if (name == "main")
                throw std::runtime_error("main is not allowed in a function library");
            auto *fn = decl->asFunction();
            Function function{name, reflect_type(fn->getReturnType(), name + " return"), {}};
            std::vector<string> signature{name};
            for (unsigned i = 0; i < fn->getParameterCount(); ++i)
            {
                auto *param = fn->getParameterByIndex(i);
                const auto where = name + " parameter " + std::to_string(i + 1);
                if (param->findModifier(slang::Modifier::Out) || param->findModifier(slang::Modifier::InOut))
                    throw std::runtime_error(where + ": out/inout arguments are not supported");
                function.arguments.push_back(reflect_type(param->getType(), where));
                signature.push_back(function.arguments.back().slang);
            }
            // A forward declaration and its definition share one proxy.
            if (signatures.insert(std::move(signature)).second)
                lib.functions.push_back(std::move(function));
        }
        else
        {
            throw std::runtime_error(name +
                                     ": only top-level functions, static constants and flat structures are supported");
        }
    }
    if (lib.functions.empty())
        throw std::runtime_error("the library exposes no functions or constants");
    return lib;
}

}  // namespace ocarina::shader_library
