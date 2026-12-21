// Build a self-contained Slang function library and its typed Ocarina proxies.
#include "codegen.h"
#include "compiler.h"
#include "reflection.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{

namespace fs = std::filesystem;
using std::string;
using std::string_view;

struct Options
{
    fs::path input, header, source, depfile;
    string include_name, alias;
};

Options parse_options(int argc, char **argv)
{
    Options opt;
    for (int i = 1; i < argc; ++i)
    {
        const string arg = argv[i];
        if (++i == argc)
            throw std::runtime_error("missing value for " + arg);
        const string value = argv[i];
        if (arg == "--input")
            opt.input = value;
        else if (arg == "--output")
            opt.header = value;
        else if (arg == "--source")
            opt.source = value;
        else if (arg == "--depfile")
            opt.depfile = value;
        else if (arg == "--include-name")
            opt.include_name = value;
        else if (arg == "--alias")
            opt.alias = ocarina::shader_library::checked_identifier(value);
        else
            throw std::runtime_error("unknown option " + arg);
    }
    if (opt.input.empty() || opt.header.empty() || opt.source.empty() || opt.depfile.empty() ||
        opt.include_name.empty())
        throw std::runtime_error(
            "usage: ocarina_shader_header --input <shader> --output <header.hpp> --source <source.cpp> "
            "--include-name <relative shader path> --depfile <file> [--alias <identifier>]");
    opt.input = fs::absolute(opt.input).lexically_normal();
    const string ext = opt.input.extension().string();
    if (ext != ".slang" && ext != ".hlsl" && ext != ".hlsli" && ext != ".glsl")
        throw std::runtime_error("unsupported function library extension " + ext);
    if (opt.alias.empty())
        opt.alias = ocarina::shader_library::default_proxy_alias(opt.input.filename().string());
    if (opt.alias == "oc_library")
        throw std::runtime_error("reserved proxy name 'oc_library'");
    return opt;
}

void write_file(const fs::path &path, string_view contents)
{
    if (path.has_parent_path())
        fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file << contents;
    file.close();
    if (!file)
        throw std::runtime_error("cannot write " + path.string());
}

string escape_depfile(const fs::path &path)
{
    string result;
    for (char c : path.generic_string())
    {
        if (c == ' ' || c == '#' || c == '\t')
            result += '\\';
        if (c == '$')
            result += '$';
        result += c;
    }
    return result;
}

string depfile(const fs::path &header, const std::set<fs::path> &dependencies)
{
    string result = escape_depfile(header) + ':';
    for (const auto &path : dependencies)
        result += ' ' + escape_depfile(path);
    return result + '\n';
}

}  // namespace

int main(int argc, char **argv)
try
{
    using namespace ocarina::shader_library;
    const auto opt = parse_options(argc, argv);
    const auto lib = compile_library(opt.input, opt.include_name, opt.alias);
    const auto header = opt.header.lexically_relative(opt.source.parent_path()).generic_string();
    write_file(opt.source, generate_cpp(lib.declarations, header, lib.build_tag, lib.ir));
    write_file(opt.header, generate_header(lib.declarations));
    write_file(opt.depfile, depfile(opt.header, lib.dependencies));
    return 0;
}
catch (const std::exception &e)
{
    std::cerr << "ocarina_shader_header: " << e.what() << '\n';
    return 1;
}
