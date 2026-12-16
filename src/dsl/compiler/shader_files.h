#pragma once
#include "core/stl.h"
#include <mutex>
namespace ocarina {
class ShaderFiles {
    const fs::path runtime_;
    fs::path cache_;
    mutable std::mutex cache_mutex_;
    ShaderFiles();
public:
    static ShaderFiles &instance();
    [[nodiscard]] const fs::path &runtime_directory() const { return runtime_; }
    [[nodiscard]] fs::path cache_directory() const;
    fs::path set_cache_directory(const fs::path &path);
};
}// namespace ocarina
