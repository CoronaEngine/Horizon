#include "clip_update.h"
#include "spirv_target.h"
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <slang.h>
#include <slang-com-ptr.h>

namespace ocarina::detail {

std::vector<uint32_t> compile_grid_kernel(const std::filesystem::path &builtin_directory, const char *file_name) {
    const auto path = builtin_directory / file_name;
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot open " + path.string());
    auto source = spirv::resource_preamble();
    source.append(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());

    Slang::ComPtr<slang::IGlobalSession> global;
    if (SLANG_FAILED(slang::createGlobalSession(global.writeRef())))
        throw std::runtime_error("Cannot create Slang global session");
    slang::TargetDesc target{};
    target.format = SLANG_SPIRV;
    target.profile = global->findProfile("spirv_1_5");
    slang::SessionDesc desc{};
    desc.targets = &target;
    desc.targetCount = 1;
    Slang::ComPtr<slang::ISession> session;
    if (SLANG_FAILED(global->createSession(desc, session.writeRef())))
        throw std::runtime_error("Cannot create Slang grid session");

    Slang::ComPtr<slang::IBlob> diagnostics, code;
    auto check = [&](bool ok) {
        if (ok) return;
        const auto *message = diagnostics ? static_cast<const char *>(diagnostics->getBufferPointer()) : nullptr;
        throw std::runtime_error("Cannot compile " + path.string() + "\n" + (message ? message : "No diagnostics"));
    };
    auto *module = session->loadModuleFromSourceString("grid_kernel", path.string().c_str(), source.c_str(),
                                                       diagnostics.writeRef());
    check(module != nullptr);
    Slang::ComPtr<slang::IEntryPoint> entry;
    check(SLANG_SUCCEEDED(module->findEntryPointByName("main", entry.writeRef())));
    slang::IComponentType *stages[] = {module, entry.get()};
    Slang::ComPtr<slang::IComponentType> program;
    check(SLANG_SUCCEEDED(session->createCompositeComponentType(stages, 2, program.writeRef(), diagnostics.writeRef())));
    check(SLANG_SUCCEEDED(program->getEntryPointCode(0, 0, code.writeRef(), diagnostics.writeRef())));
    const auto *words = static_cast<const uint32_t *>(code->getBufferPointer());
    return {words, words + code->getBufferSize() / sizeof(uint32_t)};
}

}// namespace ocarina::detail
