#pragma once

#include "dsl/compiler/compute.h"
#include <iostream>

inline const char *test_backend_name() noexcept {
    return "horizon";
}

inline bool skip_without_feature(bool supported, const char *feature) {
    if (supported) return false;
    std::cout << "SKIPPED (" << test_backend_name() << "): device does not support "
              << feature << std::endl;
    return true;
}

inline bool supports_warp32(const ComputePipeline<>::Capabilities &caps) {
    return caps.subgroupSize >= 32u && caps.subgroupSize <= 128u &&
           caps.subgroupSize % 32u == 0u && caps.subgroupBallot;
}
