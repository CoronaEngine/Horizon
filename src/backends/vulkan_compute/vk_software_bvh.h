#pragma once

#include <cstdint>

namespace ocarina {

// GPU layouts shared with slang_software_bvh.slang. The public Accel handle
// remains one uint64_t; it addresses this header on a software tracing device.
struct SoftwareMeshHeader {
    uint64_t nodes;
    uint64_t triangles;
};

struct SoftwareAccelHeader {
    uint64_t nodes;
    uint64_t indices;
    uint64_t instances;
    uint64_t padding{};
};

struct SoftwareInstance {
    uint64_t mesh;
    uint64_t padding{};
    float world_to_object[12];
};

inline constexpr uint32_t SoftwareBVHStackSize = 64;
static_assert(sizeof(SoftwareMeshHeader) == 16);
static_assert(sizeof(SoftwareAccelHeader) == 32);
static_assert(sizeof(SoftwareInstance) == 64);

}// namespace ocarina
