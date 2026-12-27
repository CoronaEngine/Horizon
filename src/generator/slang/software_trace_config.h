#pragma once

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace ocarina::detail {

// The mesh format and the compiled traversal must agree for the process lifetime.
inline bool software_clipmap_enabled() {
    static const bool enabled = [] {
        const auto *backend = std::getenv("OC_SOFTWARE_BACKEND");
        if (!backend || !*backend || std::string_view(backend) == "clipmap") return true;
        if (std::string_view(backend) == "sdf") return false;
        throw std::invalid_argument("OC_SOFTWARE_BACKEND must be clipmap or sdf");
    }();
    return enabled;
}

// A process-wide traversal variant. The define is part of the Slang source
// and cache key. It never changes the layout of an existing scene.
inline bool software_sdf_fast() {
    static const bool enabled = [] {
        const auto *value = std::getenv("OC_SDF_FAST");
        if (!value || !*value || std::string_view(value) == "0") return false;
        if (std::string_view(value) == "1") return true;
        throw std::invalid_argument("OC_SDF_FAST must be 0 or 1");
    }();
    return enabled;
}

inline uint32_t software_sdf_resolution() {
    static const uint32_t resolution = []() -> uint32_t {
        const bool clip = software_clipmap_enabled();
        const auto *value = std::getenv("OC_SDF_RESOLUTION");
        if (!value || !*value) return clip ? 128 : 64;
        const auto *end = value + std::string_view(value).size();
        uint32_t cells{};
        const auto parsed = std::from_chars(value, end, cells);
        if (parsed.ec != std::errc{} || parsed.ptr != end || cells < 16 || cells > 256)
            throw std::invalid_argument("OC_SDF_RESOLUTION must be an integer in [16, 256]");
        if (clip && (cells < 32 || cells > 192 || cells % 8))
            throw std::invalid_argument("Clipmap resolution must be a multiple of 8 in [32, 192]");
        return cells;
    }();
    return resolution;
}

}// namespace ocarina::detail
