// Build a typed Ocarina function library or embed a complete SPIR-V shader stage.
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
    string include_name, alias, stage, entry;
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
        else if (arg == "--stage")
        {
            if (value != "compute" && value != "vertex" && value != "fragment")
                throw std::runtime_error("unsupported shader stage " + value);
            opt.stage = value;
        }
        else if (arg == "--entry")
            opt.entry = ocarina::shader_library::checked_identifier(value);
        else
            throw std::runtime_error("unknown option " + arg);
    }
    if (opt.input.empty() || opt.header.empty() || opt.depfile.empty() || opt.include_name.empty() ||
        opt.stage.empty() == opt.source.empty() || (opt.stage.empty() && !opt.entry.empty()))
        throw std::runtime_error(
            "usage: ocarina_shader_header --input <shader> --output <header.hpp> "
            "--include-name <relative shader path> --depfile <file> [--alias <identifier>] "
            "(--source <source.cpp> | --stage <compute|vertex|fragment> [--entry <name>])");
    if (opt.entry.empty())
        opt.entry = "main";
    if (fs::path(opt.include_name).is_absolute())
        throw std::runtime_error("--include-name must be relative");
    opt.input = fs::absolute(opt.input).lexically_normal();
    const string ext = opt.input.extension().string();
    if (ext != ".slang" && ext != ".hlsl" && ext != ".hlsli" && ext != ".glsl")
        throw std::runtime_error("unsupported shader extension " + ext);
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
    if (!opt.stage.empty())
    {
        const auto shader = compile_stage(opt.input, opt.stage, opt.entry);
        write_file(opt.header, generate_stage_header(opt.alias, shader.words));
        write_file(opt.depfile, depfile(opt.header, shader.dependencies));
        return 0;
    }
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
