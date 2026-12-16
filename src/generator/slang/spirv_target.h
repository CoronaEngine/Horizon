#pragma once

#include <Horizon.h>
#include "core/type.h"
#include "core/util/util.h"

namespace ocarina::spirv {

// Slang attributes for the runtime shader ABI. The same preamble is part of
// the cache key for compute, raster and branch-pruned modules.
inline string binding(uint32_t set, uint32_t slot) {
    return ocarina::format("[[vk::binding({}, {})]]", slot, set);
}

inline string uniform_binding() {
    return binding(RuntimeShaderLayout::parameterSet, RuntimeShaderLayout::uniformBinding);
}

inline string resource_preamble() {
    using Layout = RuntimeShaderLayout;
    return ocarina::format(
        "#define OC_SAMPLED_IMAGES {}\n"
        "#define OC_STORAGE_BUFFERS {}\n"
        "#define OC_STORAGE_IMAGES {}\n"
        "#define OC_STORAGE_FORMAT [vk::image_format(\"unknown\")]\n"
        "#define OC_DESCRIPTOR_MASK {}u\n"
        "#define OC_DESCRIPTOR_BITS {}u\n"
        "#define OC_TEXTURE_WRITE_LOCK_MASK {}u\n",
        binding(Layout::sampledImageSet, Layout::tableBinding),
        binding(Layout::storageBufferSet, Layout::tableBinding),
        binding(Layout::storageImageSet, Layout::tableBinding),
        Layout::indexMask, Layout::indexBits, TextureDesc::write_lock_count - 1u);
}

inline string member_offset(size_t offset) {
    return ocarina::format("[[vk::offset({})]] ", offset);
}
inline constexpr const char *push_constant = "[[vk::push_constant]] ";
}// namespace ocarina::spirv
