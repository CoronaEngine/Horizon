#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace ocarina::detail {

// Same byte layout as the push constants in slang_clip_update.slang.
struct ClipPush {
    uint64_t nodes, triangles, jobs, pages, surfaces;
    uint32_t texture, count, cells, first;
    float cell_size;
    uint32_t pad;
};
static_assert(sizeof(ClipPush) == 64);

[[nodiscard]] std::vector<uint32_t> compile_clip_update(const std::filesystem::path &builtin_directory);

}// namespace ocarina::detail
