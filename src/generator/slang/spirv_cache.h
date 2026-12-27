#pragma once

#include "core/util/util.h"
#include <atomic>
#include <fstream>
#include <random>

namespace ocarina::spirv {

inline vector<uint32_t> read_spirv(const fs::path &path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const auto size = file.tellg();
    if (size < 20 || size % 4 != 0) return {};
    vector<uint32_t> words(size_t(size) / sizeof(uint32_t));
    file.seekg(0);
    file.read(reinterpret_cast<char *>(words.data()), size);
    if (!file || words.front() != 0x07230203u) return {};
    return words;
}

// A cache reader must only see complete files, even with multiple compiler
// instances. Missing modules in an interrupted native build can be regenerated.
inline void write_cache_file(const fs::path &path, const void *data, size_t size) {
    static const auto process_nonce = std::random_device{}();
    static std::atomic<uint64_t> serial{};
    const auto temp = path.string() + ocarina::format(".{}.{}.tmp", process_nonce, serial.fetch_add(1));
    std::ofstream file(temp, std::ios::binary);
    file.write(static_cast<const char *>(data), std::streamsize(size));
    file.close();
    std::error_code error;
    if (file) fs::rename(temp, path, error);
    if (!file || error) {
        OC_WARNING_FORMAT("Could not publish Slang cache artifact {}", path.string());
        fs::remove(temp, error);
    }
}

}// namespace ocarina::spirv
