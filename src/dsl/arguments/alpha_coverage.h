#pragma once

#include "parameters.h"
#include <span>

namespace ocarina::detail {

// A private dispatch attachment. Indices are the *current* instance slots,
// after any static clipmap slot remapping. Each nonzero entry points to
// {indices, primitiveCount, uv, alpha8, width, height, cutoffBits, flags}.
// Offsets count uint32 words. UVs and indices do not change with a skin pose.
class AlphaCoverage {
    std::vector<uint32_t> words_;
    HardwareBuffer data_;
    uint32_t count_{};

public:
    void update(size_t instances, std::vector<uint32_t> words) {
        if (words.empty()) {
            if (data_) *this = {};
            return;
        }
        const auto count = checked_dimension(instances);
        if (words.size() < count) throw std::invalid_argument("Incomplete coverage directory");
        if (count_ == count && words_ == words) return;
        const auto bytes = checked_dimension(words.size() * sizeof(uint32_t));
        data_ = HardwareBuffer(bytes, HardwareBuffer::Usage::StorageBuffer, words.data());
        words_ = std::move(words);
        count_ = count;
    }

    void bind(const MemoryBlock &scene, Parameters &params, Target target,
              uint32_t offset, Usage usage) const {
        if (!data_) {
            scene.resource->bind(params, target, offset, usage);
            return;
        }
        // The plain Vulkan AS address and the SDF scene table are aligned.
        // Only a filtered binding uses bit 0. The normal snapshot machinery
        // patches both addresses and retains the resources for this dispatch.
        const auto table = params.allocate(1, 24u);
        params.pointers.push_back({target, offset, table + 1u});
        scene.resource->bind(params, Target::Arguments, table, usage);
        params.bindings.push_back({data_.storeReadDescriptor(), Target::Arguments, table + 8u});
        std::memcpy(params.arguments.data() + table + 16u, &count_, sizeof(count_));
    }
};

}// namespace ocarina::detail
