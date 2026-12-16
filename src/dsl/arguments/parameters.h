#pragma once

#include <Horizon.h>
#include "ast/variable.h"
#include <functional>
#include <cstring>
#include <stdexcept>

namespace ocarina::detail {

using Compute = ::ComputePipeline<>;
using Target = Compute::Target;
using Bytes = std::vector<std::byte>;

inline uint32_t checked_dimension(size_t value) {
    if (value > UINT32_MAX) throw std::length_error("Parameter exceeds the 32-bit range");
    return static_cast<uint32_t>(value);
}

inline void check_slice(size_t bound, size_t offset, size_t length) {
    if (offset > bound || length > bound - offset)
        throw std::out_of_range("Range exceeds the argument");
}

// Host data only. The native command takes its own snapshot of these inputs.
struct ArgumentData {
    Bytes uniform, arguments;
    std::vector<Compute::Binding> bindings;
    std::vector<Compute::ArgumentPointer> pointers;
    uint32_t address_offset = UINT32_MAX;
};

struct DrawArguments : ArgumentData {
    Bytes push;
};

// Serialization state is scoped to encode() or parameters(). Only the data
// consumed by the caller's native command leaves the encoder.
struct Parameters : DrawArguments {
    const HardwareBuffer &texture_locks;
    bool software_trace;
    explicit Parameters(const HardwareBuffer &locks, bool software = false)
        : texture_locks(locks), software_trace(software) {}

    uint32_t allocate(size_t count, size_t stride) {
        const size_t offset = (arguments.size() + 15u) & ~size_t(15);
        if (!stride || offset > UINT32_MAX || count > (UINT32_MAX - offset) / stride)
            throw std::length_error("Argument table exceeds the public buffer size limit");
        arguments.resize(offset + count * stride);
        return static_cast<uint32_t>(offset);
    }

    std::byte *record(Target target, uint32_t offset, size_t bytes) {
        auto &data = target == Target::Push ? push : target == Target::Uniform ? uniform : arguments;
        check_slice(data.size(), offset, bytes);
        return data.data() + offset;
    }

    void capture(const Type *type, Target target, uint32_t offset, Usage usage, const MemoryBlock &block);
};

using ResourceBinding = std::function<void(Parameters &, Target, uint32_t, Usage)>;

struct ResourceEncoder {
    ResourceBinding bind;
    size_t element_stride{};
};

// A slot's address identifies this logical view across nested callables. The
// record contains no host pointers, registry keys or physical device addresses.
template<typename Desc>
MemoryBlock resource_block(Desc desc, ResourceBinding bind, size_t element_stride = 0u) {
    static_assert(std::is_trivially_copyable_v<Desc>);
    struct Slot {
        Desc data;
        ResourceEncoder encoder;
    };
    auto slot = std::make_shared<Slot>(Slot{std::move(desc), {std::move(bind), element_stride}});
    MemoryBlock block{&slot->data, sizeof(Desc), alignof(Desc), sizeof(handle_ty)};
    block.resource = &slot->encoder;
    block.owner = std::move(slot);
    return block;
}

}// namespace ocarina::detail
