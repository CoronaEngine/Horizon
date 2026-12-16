#pragma once

#include "dsl/compiler/shader_files.h"
#include "core/util/util.h"
#include <fstream>
#include <chrono>

namespace ocarina::test {

// Each diagnostic test compiles one kernel. An isolated directory selects the
// exact source produced by this compilation, including its capability profile.
class SlangDiagnosticSource {
    fs::path directory_;
public:
    explicit SlangDiagnosticSource(string_view test_name) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        directory_ = ShaderFiles::instance().set_cache_directory(ocarina::format(".cache-{}-{}", test_name, stamp));
    }
    ~SlangDiagnosticSource() { fs::remove_all(directory_); }

    [[nodiscard]] string compute_main() const {
        string result;
        for (const auto &file : fs::directory_iterator(directory_ / "slang_cache")) {
            const auto name = file.path().filename().string();
            if (name.find("_compute_") != string::npos && name.ends_with("_compute_main.slang")) {
                if (!result.empty()) return {};
                std::ifstream input(file.path(), std::ios::binary);
                if (!input) throw std::runtime_error("Cannot read shader " + file.path().string());
                result.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
            }
        }
        return result;
    }
};

}// namespace ocarina::test
