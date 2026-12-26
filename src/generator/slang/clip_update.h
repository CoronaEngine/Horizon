#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace ocarina::detail {

// Same byte layout as the push constants in both clipmap update kernels.
struct ClipPush {
    uint64_t grid, triangles, jobs, pages, surfaces, scratch;
    int32_t lower[3];
    uint32_t first;
    uint32_t bricks[3], cells;
    float cell_size;
    uint32_t texture, axis, pad;
};
static_assert(sizeof(ClipPush) == 96);

[[nodiscard]] std::vector<uint32_t> compile_grid_kernel(const std::filesystem::path &builtin_directory,
                                                         const char *file_name);

}// namespace ocarina::detail
