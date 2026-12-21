#pragma once

#include <map>
#include <string>
#include <vector>

namespace slang
{
struct IModule;
}

namespace ocarina::shader_library
{

// Keep reflected declarations independent of Slang session lifetimes.
struct Type
{
    std::string slang, proxy, value;
    bool structure = false;
};

struct Field
{
    Type type;
    std::string name;
};

struct Function
{
    std::string name;
    Type result;
    std::vector<Type> arguments;
    bool constant = false;
};

struct Library
{
    std::string module, alias;
    std::map<std::string, std::vector<Field>> structs;
    std::vector<Function> functions;
};

std::string checked_identifier(std::string name);
std::string default_proxy_alias(std::string file_name);
Library reflect(slang::IModule &module, const std::string &module_name, const std::string &alias);

}  // namespace ocarina::shader_library
