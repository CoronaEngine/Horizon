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
    // invalidate bits 0..2 are refresh, outliers only and fine normals.
    // Bits 3..31 hold the number of additional uint4s per physical page.
    uint32_t texture, axis, invalidate;
    int32_t retained_lo[3];
    uint32_t removed_first;
    int32_t retained_hi[3];
    uint32_t removed_count;
};
static_assert(sizeof(ClipPush) == 128);

[[nodiscard]] std::vector<uint32_t> compile_grid_kernel(const std::filesystem::path &builtin_directory,
                                                         const char *file_name);
[[nodiscard]] std::vector<uint32_t> compile_grid_kernel(const std::filesystem::path &builtin_directory,
                                                         const char *file_name,
                                                         const std::filesystem::path &cache_directory);

}// namespace ocarina::detail
