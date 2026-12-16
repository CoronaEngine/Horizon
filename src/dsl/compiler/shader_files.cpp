#include "shader_files.h"
#include "core/util/logging.h"
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace ocarina {
namespace {
fs::path executable_directory() {
    std::error_code error;
#if defined(_WIN32)
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    OC_ERROR_IF(size == 0 || size == path.size(), "GetModuleFileNameW failed to return the executable path");
    path.resize(size);
    const auto directory = fs::canonical(fs::path{path}.parent_path(), error);
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    OC_ERROR_IF(_NSGetExecutablePath(path.data(), &size) != 0, "Failed to get the executable path");
    const auto directory = fs::canonical(path.c_str(), error).parent_path();
#elif defined(__linux__)
    const auto directory = fs::read_symlink("/proc/self/exe", error).parent_path();
#else
#error Unsupported platform for executable directory lookup
#endif
    OC_ERROR_IF(error.value() != 0, "Failed to locate the executable directory: ", error.message());
    return directory;
}
}// namespace


ShaderFiles::ShaderFiles() : runtime_(executable_directory()), cache_(runtime_ / ".cache-horizon-edsl") {}
ShaderFiles &ShaderFiles::instance() {
    static ShaderFiles files;
    return files;
}
fs::path ShaderFiles::cache_directory() const {
    std::lock_guard lock(cache_mutex_);
    return cache_;
}
fs::path ShaderFiles::set_cache_directory(const fs::path &path) {
    auto directory = runtime_ / path;
    fs::create_directories(directory);
    std::lock_guard lock(cache_mutex_);
    cache_ = directory;
    return directory;
}
}// namespace ocarina
