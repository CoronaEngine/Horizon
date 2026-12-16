#pragma once

#include "resources.h"
#include "core/dynamic_buffer/host_dynamic_buffer.h"

namespace ocarina {

// A logical range of an existing allocation. SoA column offsets depend on
// the active count, not on the number of bytes reserved by the caller.
template<typename T>
class DynamicBuffer {
    ByteBuffer bytes_;
    StoragePrecisionPolicy policy_;
    size_t count_;
    std::optional<Buffer<T>> typed_;

    static size_t byte_count(size_t count, StoragePrecisionPolicy policy, DynamicBufferLayout layout) {
        (void)detail::checked_dimension(count);
        if (layout != DynamicBufferLayout::AOS && layout != DynamicBufferLayout::SOA)
            throw std::invalid_argument("Invalid dynamic buffer layout");
        return DynamicBufferLayoutCodec<T>::storage_bytes(count, policy, layout);
    }

    DynamicBuffer(Buffer<T> typed, StoragePrecisionPolicy policy)
        : bytes_(typed), policy_(policy), count_(typed.size()), typed_(std::move(typed)) {}

public:
    DynamicBuffer(const HardwareBuffer &buffer, StoragePrecisionPolicy policy, size_t count,
                  DynamicBufferLayout layout = DynamicBufferLayout::AOS)
        : bytes_(buffer, 0u, byte_count(count, policy, layout)), policy_(policy), count_(count) {
        if (layout == DynamicBufferLayout::AOS)
            typed_ = Buffer<T>{bytes_.range_, element_stride()};
    }

    DynamicBuffer(const HardwareBuffer &buffer, const HostDynamicBufferUploadView &host)
        : DynamicBuffer(buffer, host.policy, host.element_count, host.layout) {
        if (host.logical_type != logical_type() || host.bytes.size() != size_in_byte())
            throw std::invalid_argument("Host data does not match the dynamic shader argument");
        for (const auto &segment : host.dirty_segments)
            detail::check_slice(host.bytes.size(), segment.begin_byte, segment.size());
    }

    [[nodiscard]] size_t size() const noexcept { return count_; }
    [[nodiscard]] size_t size_in_byte() const noexcept { return bytes_.size(); }
    [[nodiscard]] size_t offset_in_byte() const noexcept { return bytes_.offset(); }
    [[nodiscard]] size_t element_stride() const noexcept { return resolved_type()->size(); }
    [[nodiscard]] size_t element_alignment() const noexcept { return resolved_type()->alignment(); }
    [[nodiscard]] DynamicBufferLayout layout() const noexcept {
        return typed_ ? DynamicBufferLayout::AOS : DynamicBufferLayout::SOA;
    }
    [[nodiscard]] StoragePrecisionPolicy policy() const noexcept { return policy_; }
    [[nodiscard]] const Type *logical_type() const noexcept { return Type::of<T>(); }
    [[nodiscard]] const Type *resolved_type() const noexcept { return Type::resolve(logical_type(), policy_); }
    [[nodiscard]] const ByteBuffer &byte_view() const noexcept { return bytes_; }

    [[nodiscard]] const Buffer<T> &typed() const {
        if (!typed_) throw std::invalid_argument("A typed buffer argument requires AoS storage");
        return *typed_;
    }
    [[nodiscard]] const MemoryBlock &memory_block() const { return typed().memory_block(); }

    [[nodiscard]] DynamicBuffer view(size_t start, size_t count = std::dynamic_extent) const {
        return DynamicBuffer(typed().view(start, count), policy_);
    }

    template<typename Elm>
    [[nodiscard]] auto aos_view_var() const {
        (void)typed();
        return bytes_.template aos_view_var<Elm>();
    }
    template<typename Elm>
    [[nodiscard]] auto soa_view_var() const {
        if (layout() != DynamicBufferLayout::SOA)
            throw std::invalid_argument("A SoA view requires SoA storage");
        return bytes_.template soa_view_var<Elm>();
    }

    template<typename Index>
    [[nodiscard]] auto read(Index &&index) const {
        return typed().read(OC_FORWARD(index));
    }
    template<typename Index, typename Val>
    void write(Index &&index, Val &&value) {
        (void)typed();
        typed_->write(OC_FORWARD(index), OC_FORWARD(value));
    }
};

}// namespace ocarina
