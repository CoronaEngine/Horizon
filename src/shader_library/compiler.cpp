#include "compiler.h"
#include "codegen.h"

#include <slang-com-ptr.h>
#include <slang.h>

#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>

namespace ocarina::shader_library
{
namespace
{

namespace fs = std::filesystem;
using Slang::ComPtr;
using std::string;

string module_name(const string &include_name, const string &alias)
{
    // Stable across checkouts. Use the logical path, including directories, to
    // isolate same-named files, and allow different aliases for the same path.
    const auto logical = fs::path(include_name).lexically_normal();
    if (logical.is_absolute())
        throw std::runtime_error("--include-name must be relative");
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : logical.generic_string() + ':' + alias)
        hash = (hash ^ c) * 1099511628211ull;
    std::ostringstream id;
    id << "oc_lib_" << std::hex << std::setw(16) << std::setfill('0') << hash;
    return id.str();
}

string read_source(const fs::path &path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

void diagnose(slang::IBlob *blob)
{
    if (blob && blob->getBufferSize())
        std::cerr.write(static_cast<const char *>(blob->getBufferPointer()), blob->getBufferSize());
}

ComPtr<slang::ISession> create_session(slang::IGlobalSession &global)
{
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
    if (SLANG_FAILED(global.createSession(desc, session.writeRef())))
        throw std::runtime_error("cannot create Slang session");
    return session;
}

// One fresh session per pass. Native import dependencies would require shipping
// more modules to the runtime. Textual #includes become part of the serialized IR.
slang::IModule *load_library(slang::ISession &session, const string &name, const fs::path &path, const string &source)
{
    ComPtr<slang::IBlob> diagnostics;
    auto *module = session.loadModuleFromSourceString(name.c_str(), path.generic_string().c_str(), source.c_str(),
                                                      diagnostics.writeRef());
    diagnose(diagnostics);
    if (!module)
        throw std::runtime_error("Slang failed to compile " + path.string());
    if (module->getDefinedEntryPointCount())
        throw std::runtime_error("shader stage entry points are not allowed in function libraries");
    for (SlangInt i = 0; i < session.getLoadedModuleCount(); ++i)
    {
        auto *dependency = session.getLoadedModule(i);
        if (dependency != module)
            throw std::runtime_error("cannot embed Slang import '" + string(dependency->getName()) +
                                     "'; use #include for library dependencies");
    }
    auto *layout = module->getLayout(0, diagnostics.writeRef());
    diagnose(diagnostics);
    if (!layout)
        throw std::runtime_error("cannot reflect function library layout");
    if (layout->getParameterCount())
        throw std::runtime_error("global shader parameters and resources are not allowed in function libraries");
    return module;
}

}  // namespace

CompiledLibrary compile_library(const fs::path &input, const string &include_name, const string &alias)
{
    const auto module_id = module_name(include_name, alias);
    SlangGlobalSessionDesc desc{};
    desc.enableGLSL = true;
    ComPtr<slang::IGlobalSession> global;
    if (SLANG_FAILED(slang::createGlobalSession(&desc, global.writeRef())))
        throw std::runtime_error("cannot initialize Slang");

    // Copy declarations and include paths while the discovery session owns the module.
    CompiledLibrary result;
    result.build_tag = global->getBuildTagString();
    {
        auto discovery = create_session(*global.get());
        auto *root = load_library(*discovery.get(), module_id + "_root", input, read_source(input));
        result.declarations = reflect(*root, module_id, alias);
        result.dependencies.insert(input);
        for (SlangInt32 i = 0; i < root->getDependencyFileCount(); ++i)
            result.dependencies.insert(fs::absolute(root->getDependencyFilePath(i)).lexically_normal());
    }

    // Resolve the wrapper's #include relative to the original file.
    auto packaging = create_session(*global.get());
    const auto path = input.parent_path() / (module_id + ".slang");
    const auto wrapper = generate_wrapper(result.declarations, input.filename().generic_string());
    auto *module = load_library(*packaging.get(), module_id, path, wrapper);
    ComPtr<slang::IBlob> ir;
    if (SLANG_FAILED(module->serialize(ir.writeRef())) || !ir || !ir->getBufferSize())
        throw std::runtime_error("cannot serialize Slang module " + module_id);
    const auto *bytes = static_cast<const unsigned char *>(ir->getBufferPointer());
    result.ir.assign(bytes, bytes + ir->getBufferSize());
    return result;
}

}  // namespace ocarina::shader_library
