#pragma once

#include "core/image/image_base.h"
#include <Horizon.h>
#include <stdexcept>

namespace ocarina::test {

// The two byte formats and the corresponding UNORM arguments intentionally
// share physical images. Keep the logical storage explicit in dispatches.
inline HardwareImage::CreateInfo texture_info(uint3 extent, uint dimension, PixelStorage storage) {
    using Format = HardwareImage::Format;
    using Storage = PixelStorage;
    HardwareImage::CreateInfo info{
        .width = extent.x, .height = extent.y, .usage = HardwareImage::Usage::SampledStorageImage,
        .depth = dimension == 3u ? extent.z : 0u, .mirroredRepeat = true};
    switch (storage) {
        case Storage::BYTE1: info.format = Format::R8_UNORM; break;
        case Storage::BYTE2: info.format = Format::RG8_UNORM; break;
        case Storage::BYTE4: info.format = Format::RGBA8_UNORM; break;
        case Storage::FLOAT1: info.format = Format::R32_FLOAT; break;
        case Storage::FLOAT2: info.format = Format::RG32_FLOAT; break;
        case Storage::FLOAT4: info.format = Format::RGBA32_FLOAT; break;
        case Storage::UINT1: info.format = Format::R32_UINT; return info;
        case Storage::UINT2: info.format = Format::RG32_UINT; return info;
        case Storage::UINT4: info.format = Format::RGBA32_UINT; return info;
        default: throw std::invalid_argument("Unsupported texture test format");
    }
    info.linearFiltering = true;
    return info;
}

}// namespace ocarina::test
