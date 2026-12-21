#include "resources.h"

#include <cstring>
#include <stdexcept>

namespace ocarina {
namespace detail {

BufferRange buffer_range(const HardwareBuffer &buffer, size_t stride, size_t start, size_t count) {
    if (!stride) throw std::invalid_argument("A buffer argument requires a nonzero stride");
    const auto bytes = buffer ? buffer.getElementCount() * buffer.getElementSize() : 0u;
    const auto bound = bytes / stride;
    if (count == std::dynamic_extent) {
        if (bytes % stride) throw std::invalid_argument("Buffer contains a partial element");
        check_slice(bound, start, 0u);
        count = bound - start;
    }
    check_slice(bound, start, count);
    return {buffer, start * stride, count * stride};
}

MemoryBlock buffer_block(const BufferRange &range, size_t stride) {
    if (!stride || range.offset % stride || range.bytes % stride)
        throw std::invalid_argument("Buffer range does not contain whole shader elements");
    // The shader applies offset in units of its own element type.
    const ByteBufferDesc record{0, checked_dimension(range.offset / stride), range.bytes / stride};
    return resource_block(record, [buffer = range.buffer](Parameters &params, Target target,
                                                          uint32_t offset, Usage usage) {
        if (!buffer) return;
        // Preserve conservative access for writes, atomics and unclassified uses.
        auto descriptor = usage == Usage::READ ? buffer.storeReadDescriptor() : buffer.storeReadWriteDescriptor();
        params.bindings.push_back({std::move(descriptor), target, offset});
    }, stride);
}

namespace {
PixelStorage pixel_storage(HardwareImage::Format format, PixelStorage requested) {
    using F = HardwareImage::Format;
    using P = PixelStorage;
    switch (format) {
        // Byte and normalized inputs share the same physical representation.
        case F::R8_UNORM: return requested == P::BYTE1 ? P::BYTE1 : P::UNORM1;
        case F::RG8_UNORM: return requested == P::BYTE2 ? P::BYTE2 : P::UNORM2;
        case F::RGBA8_UNORM: return P::BYTE4;
        case F::RGBA8_SRGB: return P::BYTE4_SRGB;
        case F::R32_UINT: return P::UINT1;
        case F::RG32_UINT: return P::UINT2;
        case F::RGBA32_UINT: return P::UINT4;
        case F::R32_FLOAT: return P::FLOAT1;
        case F::RG32_FLOAT: return P::FLOAT2;
        case F::RGBA32_FLOAT: return P::FLOAT4;
        case F::R16_FLOAT: return P::HALF1;
        case F::RGBA16_FLOAT: return P::HALF4;
        case F::R16_UINT: return P::USHORT1;
        case F::RGB10A2_UNORM: return P::RGB10A2;
        case F::RGBA8_SNORM: return P::SNORM4;
        case F::BC7_UNORM: return P::BC7_UNORM;
        case F::BC7_SRGB: return P::BC7_SRGB;
        case F::D32_FLOAT: return P::D32F;
        default: throw std::invalid_argument("Unsupported shader image format");
    }
}

ImageBinding image_binding(const HardwareImage &image, PixelStorage requested, bool volume) {
    if (!image) return {};
    const auto info = image.viewInfo();
    const auto format = pixel_storage(info.format, requested);
    if (requested != PixelStorage::UNKNOWN && requested != format)
        throw std::invalid_argument("Logical pixel storage does not match the image");
    if (info.linearFiltering &&
        (format == PixelStorage::UINT1 || format == PixelStorage::UINT2 || format == PixelStorage::UINT4 ||
         format == PixelStorage::USHORT1 || format == PixelStorage::D32F))
        throw std::invalid_argument("Integer and depth textures require point filtering");
    // The shader samples a depth-one BC7 volume through a 2D descriptor.
    const bool physical_volume = volume && !is_block_compressed(format);
    if (info.arrayLayers != 1 || info.cube || physical_volume != (info.depth != 0))
        throw std::invalid_argument("Image dimension does not match the shader argument");
    ImageBinding binding;
    binding.format = format;
    using Usage = HardwareImage::Usage;
    if (info.usage == Usage::SampledImage || info.usage == Usage::SampledStorageImage)
        binding.sampled = image.storeSampledDescriptor();
    if (info.usage == Usage::StorageImage || info.usage == Usage::SampledStorageImage)
        binding.storage = image;
    return binding;
}
}// namespace

ImageArgument::ImageArgument(const HardwareImage &image, PixelStorage storage, bool volume)
    : binding_(image_binding(image, storage, volume)) {
    // Both descriptor tables can use slot zero. An absent view uses all ones.
    const TextureDesc record{.pixel_storage = binding_.format};
    block_ = resource_block(record, [binding = binding_](Parameters &params, Target target,
                                                         uint32_t offset, Usage usage) {
        const bool writes = is_write(usage);
        if (writes && !binding.storage)
            throw std::invalid_argument("Texture write requires a storage image");
        if (usage == Usage::NONE) return;

        // A read-only texel load can share the sampled view. When the shader
        // also writes this argument, read() uses the storage view for visibility.
        const bool surface = writes || (binding.storage && !binding.sampled);
        if (has_usage(usage, Usage::SAMPLED) || !surface) {
            if (!binding.sampled)
                throw std::invalid_argument("Texture access requires a sampled image");
            params.bindings.push_back({*binding.sampled, target, offset, 0u, true});
            using Sampler = HardwareImage::Sampler;
            if (has_usage(usage, Usage::POINT_CLAMP))
                params.bindings.push_back({*binding.sampled, target, offset + uint32_t(offsetof(TextureDesc, point_clamp)),
                                           0u, true, 0u, Sampler::PointClamp});
            if (has_usage(usage, Usage::LINEAR_CLAMP))
                params.bindings.push_back({*binding.sampled, target, offset + uint32_t(offsetof(TextureDesc, linear_clamp)),
                                           0u, true, 0u, Sampler::LinearClamp});
        }
        if (surface) {
            auto descriptor = writes ? binding.storage.storeReadWriteDescriptor()
                                     : binding.storage.storeReadDescriptor();
            constexpr uint32_t field = offsetof(TextureDesc, surface);
            params.bindings.push_back({std::move(descriptor), target, offset + field});
        }
    });
}
}// namespace detail

MemoryBlock BindlessArray::memory_block() const {
    // The AST refers to the table by identity. A later replacement may change
    // the descriptors, but the compiled indices still need the original extent.
    auto encoder = std::make_shared<detail::ResourceEncoder>();
    encoder->bind = [slots = slots_, buffers = buffer_num(), images2d = texture2d_num(),
                     images3d = texture3d_num()](detail::Parameters &params, detail::Target target,
                                               uint32_t offset, Usage) {
        if (slots->buffers.size() < buffers || slots->images2d.size() < images2d ||
            slots->images3d.size() < images3d)
            throw std::invalid_argument("Bindless table is smaller than its captured layout");
        slots->encode(params, target, offset);
    };
    MemoryBlock block{&slots_->record, sizeof(BindlessArrayDesc), alignof(BindlessArrayDesc), sizeof(handle_ty)};
    block.resource = encoder.get();
    block.owner = std::move(encoder);
    return block;
}

HardwareExecutor::Descriptor BindlessArray::Slots::buffer_table() const {
    // Concurrent dispatch encoders may share a stable slot version. Edits,
    // like vector mutations, require external synchronization.
    std::lock_guard lock(tableMutex);
    if (!table) {
        if (buffers.size() > UINT32_MAX / sizeof(ByteBufferDesc))
            throw std::length_error("Bindless buffer table exceeds the public buffer size limit");
        detail::Bytes records(buffers.size() * sizeof(ByteBufferDesc));
        std::vector<HardwareExecutor::Descriptor::BufferPatch> patches;
        patches.reserve(buffers.size());
        uint32_t offset = 0;
        for (const auto &entry : buffers) {
            if (entry.descriptor) {
                const ByteBufferDesc record{0, detail::checked_dimension(entry.range.offset), entry.range.bytes};
                std::memcpy(records.data() + offset, &record, sizeof(record));
                patches.push_back({*entry.descriptor, offset});
            }
            offset += sizeof(ByteBufferDesc);
        }
        table = HardwareExecutor::Descriptor::bufferTable(std::move(records), std::move(patches));
    }
    return *table;
}

// Capture slot versions when packing an invocation. Each descriptor retained by
// the resulting Horizon command remains valid if a later edit replaces the slot.
void BindlessArray::Slots::encode(detail::Parameters &params, detail::Target target, uint32_t offset) const {
    using detail::Target;
    static_assert(sizeof(ByteBufferDesc) == 24 && sizeof(TextureDesc) == 24 && sizeof(BindlessArrayDesc) == 24);
    // Keep small tables inline with the rest of the per-dispatch arguments.
    const bool share = buffers.size() >= 16;
    params.bindings.reserve(params.bindings.size() + (share ? 1 : buffers.size()) + images2d.size() + images3d.size());
    if (share) {
        params.bindings.push_back({buffer_table(), target, offset});
    } else if (!buffers.empty()) {
        auto start = params.allocate(buffers.size(), sizeof(ByteBufferDesc));
        params.pointers.push_back({target, offset, start});
        for (const auto &entry : buffers) {
            if (entry.descriptor) {
                const ByteBufferDesc record{0, detail::checked_dimension(entry.range.offset), entry.range.bytes};
                std::memcpy(params.arguments.data() + start, &record, sizeof(record));
                // Indirect slots may alias and can be reached through arbitrary indices.
                params.bindings.push_back({*entry.descriptor, Target::Arguments, start});
            }
            start += sizeof(ByteBufferDesc);
        }
    }
    static_assert(static_cast<uint32_t>(PixelStorage::BYTE4_SRGB) <=
                  (UINT32_MAX >> RuntimeShaderLayout::indexBits));
    const auto images = [&](const auto &entries, uint32_t field) {
        if (entries.empty()) return;
        auto start = params.allocate(entries.size(), sizeof(uint32_t));
        params.pointers.push_back({target, offset + field, start});
        for (const auto &entry : entries) {
            const auto tag = static_cast<uint32_t>(entry.format) << RuntimeShaderLayout::indexBits;
            params.bindings.push_back({*entry.sampled, Target::Arguments, start, 0u, true, tag});
            start += sizeof(uint32_t);
        }
    };
    images(images3d, offsetof(BindlessArrayDesc, tex3d_slot));
    images(images2d, offsetof(BindlessArrayDesc, tex2d_slot));
}

void BindlessArray::check_capacity(size_t size) {
    if (size >= UINT32_MAX) throw std::length_error("Bindless slot index exceeds 32 bits");
}

namespace {
// Validate once when the slot changes, outside the per-dispatch packing loop.
const detail::ImageBinding &sampled_slot(const detail::ImageBinding &binding) {
    if (!binding.sampled)
        throw std::invalid_argument("Bindless texture slots require sampled images");
    return binding;
}
}// namespace

size_t BindlessArray::emplace(const Texture2D &texture) {
    check_capacity(slots_->images2d.size());
    slots_->images2d.push_back(sampled_slot(texture.binding_));
    return slots_->images2d.size() - 1u;
}

size_t BindlessArray::emplace(const Texture3D &texture) {
    check_capacity(slots_->images3d.size());
    slots_->images3d.push_back(sampled_slot(texture.binding_));
    return slots_->images3d.size() - 1u;
}

void BindlessArray::set_texture2d(size_t index, const Texture2D &texture) {
    slots_->images2d.at(index) = sampled_slot(texture.binding_);
}

void BindlessArray::set_texture3d(size_t index, const Texture3D &texture) {
    slots_->images3d.at(index) = sampled_slot(texture.binding_);
}

namespace {
void erase_slot(auto &entries, size_t index) {
    if (index < entries.size()) entries.erase(entries.begin() + index);
}
}// namespace

void BindlessArray::remove_buffer(size_t index) {
    if (index < slots_->buffers.size()) {
        erase_slot(slots_->buffers, index);
        slots_->table.reset();
    }
}
void BindlessArray::remove_texture2d(size_t index) { erase_slot(slots_->images2d, index); }
void BindlessArray::remove_texture3d(size_t index) { erase_slot(slots_->images3d, index); }

}// namespace ocarina
