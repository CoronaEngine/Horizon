#pragma once

#include "parameters.h"
#include "core/image/image_base.h"
#include "dsl/types/soa.h"
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace ocarina {

namespace detail {

// Keep the native handle until the AST determines the required descriptor access.
// Distinct slices have independent AST identities, even when they use the same allocation.
struct BufferRange {
    HardwareBuffer buffer;
    size_t offset{};
    size_t bytes{};
};

BufferRange buffer_range(const HardwareBuffer &buffer, size_t stride, size_t start, size_t count);
MemoryBlock buffer_block(const BufferRange &range, size_t stride);

template<typename T>
class BufferArgument {
    friend class ocarina::BindlessArray;
    template<typename> friend class ocarina::DynamicBuffer;
    friend class ocarina::ByteBuffer;
    BufferRange range_;
    MemoryBlock block_;

protected:
    size_t stride_;
    BufferArgument(BufferRange range, size_t stride)
        : range_(std::move(range)), block_(buffer_block(range_, stride)), stride_(stride) {}

    [[nodiscard]] BufferRange slice(size_t start, size_t count) const {
        if (count == std::dynamic_extent) {
            check_slice(size(), start, 0u);
            count = size() - start;
        }
        check_slice(size(), start, count);
        return {range_.buffer, range_.offset + start * stride_, count * stride_};
    }

public:
    [[nodiscard]] size_t size() const noexcept { return range_.bytes / stride_; }
    [[nodiscard]] size_t size_in_byte() const noexcept { return range_.bytes; }
    [[nodiscard]] size_t offset() const noexcept { return range_.offset / stride_; }
    [[nodiscard]] size_t offset_in_byte() const noexcept { return range_.offset; }
    [[nodiscard]] const MemoryBlock &memory_block() const noexcept { return block_; }
};

struct ImageBinding {
    std::optional<HardwareExecutor::Descriptor> sampled;
    HardwareImage storage;
    PixelStorage format{PixelStorage::UNKNOWN};
};

class ImageArgument {
    friend class ocarina::BindlessArray;
    ImageBinding binding_;
    MemoryBlock block_;

protected:
    ImageArgument(const HardwareImage &image, PixelStorage storage, bool volume);

public:
    [[nodiscard]] PixelStorage pixel_storage() const noexcept { return binding_.format; }
    [[nodiscard]] const MemoryBlock &memory_block() const noexcept { return block_; }
};
}// namespace detail

template<typename T>
class Buffer : public detail::BufferArgument<T> {
    using Base = detail::BufferArgument<T>;
    template<typename> friend class DynamicBuffer;
    Buffer(detail::BufferRange range, size_t stride) : Base(std::move(range), stride) {}

public:
    using element_type = T;
    using Base::memory_block;
    Buffer() : Buffer(HardwareBuffer{}) {}
    explicit Buffer(const HardwareBuffer &buffer, size_t offset = 0, size_t count = std::dynamic_extent)
        : Buffer(detail::buffer_range(buffer, sizeof(T), offset, count), sizeof(T)) {}

    [[nodiscard]] Buffer view(size_t offset = 0, size_t count = std::dynamic_extent) const {
        return Buffer(this->slice(offset, count), this->stride_);
    }

    [[nodiscard]] const Expression *expression() const noexcept {
        const CapturedResource &captured_resource = Function::current()->get_captured_resource(Type::of<decltype(*this)>(),
                                                                                               Variable::Tag::BUFFER,
                                                                                               memory_block());
        return captured_resource.expression();
    }

    template<typename Index>
    requires concepts::all_integral<expr_value_t<Index>>
    OC_NODISCARD auto at(Index &&index) const noexcept {
        const auto expr = make_expr<Buffer<T>>(expression());
        return expr.at(OC_FORWARD(index));
    }

    template<typename Index>
    requires concepts::all_integral<expr_value_t<Index>>
    OC_NODISCARD auto &at(Index &&index) noexcept {
        auto expr = make_expr<Buffer<T>>(expression());
        return expr.at(OC_FORWARD(index));
    }

    template<typename Index>
    requires concepts::all_integral<expr_value_t<Index>>
    OC_NODISCARD auto
    read(Index &&index, bool check_boundary = true) const {
        auto expr = make_expr<Buffer<T>>(expression());
        return expr.read(OC_FORWARD(index), check_boundary);
    }

    template<typename... Index>
    requires concepts::all_integral<expr_value_t<Index>...>
    OC_NODISCARD auto
    read_multi(Index &&...index) const {
        return make_expr<Buffer<T>>(expression()).read_multi(OC_FORWARD(index)...);
    }

    template<typename Index, typename Val>
    requires concepts::integral<expr_value_t<Index>> && concepts::static_convertible<element_type, expr_value_t<Val>>
    void write(Index &&index, Val &&elm, bool check_boundary = true) {
        auto expr = make_expr<Buffer<T>>(expression());
        expr.write(OC_FORWARD(index), OC_FORWARD(elm), check_boundary);
    }

    template<typename Index>
    requires concepts::integral<expr_value_t<Index>>
    [[nodiscard]] detail::AtomicRef<T> atomic(Index &&index) const noexcept {
        return make_expr<Buffer<T>>(expression()).atomic(OC_FORWARD(index));
    }
};

class ByteBuffer : public detail::BufferArgument<std::byte> {
    using Base = detail::BufferArgument<std::byte>;
    friend class BindlessArray;
    explicit ByteBuffer(detail::BufferRange range) : Base(std::move(range), 1u) {}

public:
    ByteBuffer() : ByteBuffer(HardwareBuffer{}) {}
    explicit ByteBuffer(const HardwareBuffer &buffer, size_t offset = 0, size_t count = std::dynamic_extent)
        : ByteBuffer(detail::buffer_range(buffer, 1u, offset, count)) {}
    template<typename T>
    explicit ByteBuffer(const Buffer<T> &buffer) : ByteBuffer(buffer.range_) {}

    [[nodiscard]] ByteBuffer view(size_t offset = 0, size_t count = std::dynamic_extent) const {
        return ByteBuffer(slice(offset, count));
    }

    [[nodiscard]] const Expression *expression() const noexcept {
        return Function::current()->get_captured_resource(Type::of<ByteBuffer>(), Variable::Tag::BYTE_BUFFER,
                                                           memory_block()).expression();
    }
    template<uint N = 1, typename Elm = uint, typename Offset>
    requires is_integral_expr_v<Offset>
    [[nodiscard]] auto load(Offset &&offset) const noexcept {
        auto expr = make_expr<ByteBuffer>(expression());
        return expr.template load<N, Elm>(OC_FORWARD(offset));
    }

    [[nodiscard]] Expr<ByteBuffer> expr() const noexcept {
        return make_expr<ByteBuffer>(expression());
    }

    template<typename Target, typename Offset>
    requires is_integral_expr_v<Offset>
    [[nodiscard]] Var<Target> load_as(Offset &&offset) const noexcept {
        return expr().template load_as<Target>(OC_FORWARD(offset));
    }

    template<typename Target, typename Offset>
    requires is_integral_expr_v<Offset>
    [[nodiscard]] Var<Target> &load_as(Offset &&offset) noexcept {
        return expr().template load_as<Target>(OC_FORWARD(offset));
    }

    template<typename Elm, typename Offset>
    requires is_integral_expr_v<Offset>
    void store(Offset &&offset, const Elm &val) noexcept {
        expr().store(OC_FORWARD(offset), val);
    }

    template<typename Elm, typename int_type = uint>
    [[nodiscard]] auto soa_view_var(const Var<int_type> &view_size = InvalidUI32) const noexcept {
        return expr().soa_view_var<Elm>(view_size);
    }

    template<typename Elm, typename int_type = uint>
    [[nodiscard]] auto aos_view_var(const Var<int_type> &view_size = InvalidUI32) const noexcept {
        return expr().aos_view_var<Elm>(view_size);
    }

    template<typename Target = uint, typename Index>
    requires concepts::integral<expr_value_t<Index>>
    [[nodiscard]] detail::AtomicRef<Target> atomic(Index &&index) const noexcept {
        return make_expr<ByteBuffer>(expression()).atomic<Target>(OC_FORWARD(index));
    }
};

class Texture2D : public detail::ImageArgument,
                  public detail::EnableTextureSample<Texture2D, 2>,
                  public detail::EnableTextureReadAndWrite<Texture2D, 2> {
public:
    Texture2D() : Texture2D(HardwareImage{}) {}
    explicit Texture2D(const HardwareImage &image, PixelStorage storage = PixelStorage::UNKNOWN)
        : ImageArgument(image, storage, false) {}
    [[nodiscard]] const Expression *expression() const noexcept {
        return Function::current()->get_captured_resource(Type::of<Texture2D>(), Variable::Tag::TEXTURE2D,
                                                           memory_block()).expression();
    }
};

class Texture3D : public detail::ImageArgument,
                  public detail::EnableTextureSample<Texture3D, 3>,
                  public detail::EnableTextureReadAndWrite<Texture3D, 3> {
public:
    Texture3D() : Texture3D(HardwareImage{}) {}
    explicit Texture3D(const HardwareImage &image, PixelStorage storage = PixelStorage::UNKNOWN)
        : ImageArgument(image, storage, true) {}
    [[nodiscard]] const Expression *expression() const noexcept {
        return Function::current()->get_captured_resource(Type::of<Texture3D>(), Variable::Tag::TEXTURE3D,
                                                           memory_block()).expression();
    }
};

class BindlessArray {
    // Validate storage usage at insertion. Dispatch copies the immutable handle,
    // so replacing a slot cannot change a command that was already encoded.
    struct BufferSlot {
        detail::BufferRange range;
        std::optional<HardwareExecutor::Descriptor> descriptor;
        explicit BufferSlot(const detail::BufferRange &value) : range(value) {
            if (range.buffer) descriptor = range.buffer.storeReadWriteDescriptor();
        }
    };
    struct Slots {
        BindlessArrayDesc record{};
        std::vector<BufferSlot> buffers;
        std::vector<detail::ImageBinding> images2d, images3d;
        mutable std::mutex tableMutex;
        mutable std::optional<HardwareExecutor::Descriptor> table;
        [[nodiscard]] HardwareExecutor::Descriptor buffer_table() const;
        void encode(detail::Parameters &params, detail::Target target, uint32_t offset) const;
    };
    std::shared_ptr<Slots> slots_ = std::make_shared<Slots>();
    static void check_capacity(size_t size);

public:
    [[nodiscard]] MemoryBlock memory_block() const;

    template<typename T>
    size_t emplace(const detail::BufferArgument<T> &buffer) {
        check_capacity(slots_->buffers.size());
        slots_->buffers.emplace_back(buffer.range_);
        slots_->table.reset();
        return slots_->buffers.size() - 1u;
    }
    size_t emplace(const HardwareBuffer &buffer) { return emplace(ByteBuffer{buffer}); }
    template<typename T>
    size_t emplace(const DynamicBuffer<T> &buffer) { return emplace(buffer.byte_view()); }
    template<typename T>
    void set_buffer(size_t index, const detail::BufferArgument<T> &buffer) {
        auto &slot = slots_->buffers.at(index);
        if (slot.range.buffer == buffer.range_.buffer && slot.range.offset == buffer.range_.offset &&
            slot.range.bytes == buffer.range_.bytes) return;
        slot = BufferSlot{buffer.range_};
        slots_->table.reset();
    }
    void set_buffer(size_t index, const HardwareBuffer &buffer) { set_buffer(index, ByteBuffer{buffer}); }
    template<typename T>
    void set_buffer(size_t index, const DynamicBuffer<T> &buffer) { set_buffer(index, buffer.byte_view()); }
    size_t emplace(const Texture2D &texture);
    size_t emplace(const Texture3D &texture);
    void set_texture2d(size_t index, const Texture2D &texture);
    void set_texture3d(size_t index, const Texture3D &texture);
    void remove_buffer(size_t index);
    void remove_texture2d(size_t index);
    void remove_texture3d(size_t index);
    [[nodiscard]] uint buffer_num() const noexcept { return static_cast<uint>(slots_->buffers.size()); }
    [[nodiscard]] uint texture2d_num() const noexcept { return static_cast<uint>(slots_->images2d.size()); }
    [[nodiscard]] uint texture3d_num() const noexcept { return static_cast<uint>(slots_->images3d.size()); }
    [[nodiscard]] ByteBuffer byte_buffer_view(uint index) const { return ByteBuffer(slots_->buffers.at(index).range); }

    [[nodiscard]] const Expression *expression() const noexcept {
        const CapturedResource &captured_resource = Function::current()->get_captured_resource(Type::of<decltype(*this)>(),
                                                                                               Variable::Tag::BINDLESS_ARRAY,
                                                                                               memory_block());
        return captured_resource.expression();
    }

    template<typename Index>
    requires is_integral_expr_v<Index>
    [[nodiscard]] BindlessArrayTexture<3> tex3d_var(Index &&index) const noexcept {
        return expr().tex3d_var(OC_FORWARD(index),
                                typeid(*this).name(),
                                texture3d_num());
    }

    template<typename Index>
    requires is_integral_expr_v<Index>
    [[nodiscard]] BindlessArrayTexture<2> tex2d_var(Index &&index) const noexcept {
        return expr().tex2d_var(OC_FORWARD(index),
                                typeid(*this).name(),
                                texture2d_num());
    }

    template<typename T, typename Index>
    requires is_integral_expr_v<Index>
    [[nodiscard]] BindlessArrayBuffer<T> buffer_var(Index &&index) const noexcept {
        return expr().buffer_var<T>(OC_FORWARD(index),
                                    typeid(*this).name(),
                                    buffer_num());
    }

    template<typename Index>
    requires is_integral_expr_v<Index>
    [[nodiscard]] BindlessArrayByteBuffer byte_buffer_var(Index &&index) const noexcept {
        return expr().byte_buffer_var(OC_FORWARD(index),
                                      typeid(*this).name(),
                                      buffer_num());
    }

    template<typename Elm, typename Index>
    requires concepts::integral<expr_value_t<Index>>
    [[nodiscard]] SOAViewVar<Elm, BindlessArrayByteBuffer> soa_view_var(Index &&index) noexcept {
        return byte_buffer_var(OC_FORWARD(index)).template soa_view_var<Elm>();
    }

    template<typename Elm, typename Index>
    requires concepts::integral<expr_value_t<Index>>
    [[nodiscard]] AOSViewVar<Elm, BindlessArrayByteBuffer> aos_view_var(Index &&index) noexcept {
        return byte_buffer_var(OC_FORWARD(index)).template aos_view_var<Elm>();
    }

    [[nodiscard]] Var<BindlessArray> var() const noexcept {
        return Var<BindlessArray>(expression());
    }

    [[nodiscard]] Expr<BindlessArray> expr() const noexcept {
        return make_expr<BindlessArray>(expression());
    }
};

}// namespace ocarina
