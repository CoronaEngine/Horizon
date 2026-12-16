#pragma once

#include "resources.h"
#include "dsl/api/builtin.h"
#include "dsl/api/syntax.h"

namespace ocarina {

template<typename T, AccessMode mode = AOS, typename TBuffer = ByteBuffer>
class CountedBuffer {
public:
    using element_type = T;
    static constexpr bool is_host = std::is_same_v<TBuffer, ByteBuffer>;
    static constexpr AccessMode access_mode = mode;
    static constexpr uint stride = sizeof(T);
    static constexpr uint invalid_index = UINT32_MAX;
    static constexpr uint counter_size = sizeof(uint);

private:
    // BufferStorage only accepts device expressions. Defer its constraints on the host path.
    template<typename U>
    struct DeviceStorage {
        using type = BufferStorage<U>;
    };
    using Storage = std::conditional_t<is_host, std::type_identity<ByteBuffer>, DeviceStorage<TBuffer>>;
    typename Storage::type buffer_;

public:
    explicit CountedBuffer(const TBuffer &argument) : buffer_(argument) {
        if constexpr (is_host) {
            if (argument.size() < counter_size || argument.size() > UINT32_MAX ||
                (argument.size() - counter_size) % stride ||
                (argument.offset() + argument.size() - counter_size) % alignof(uint))
                throw std::invalid_argument("Invalid counted buffer payload or counter alignment");
        }
    }

    [[nodiscard]] auto &buffer() noexcept {
        if constexpr (is_host) {
            return buffer_;
        } else {
            return *buffer_.get();
        }
    }

    [[nodiscard]] const auto &buffer() const noexcept {
        if constexpr (is_host) {
            return buffer_;
        } else {
            return *buffer_.get();
        }
    }

    [[nodiscard]] auto view() noexcept {
        if constexpr (access_mode == AOS) {
            return buffer().template aos_view_var<element_type>(storage_size_in_byte());
        } else {
            return buffer().template soa_view_var<element_type>(storage_size_in_byte());
        }
    }

    [[nodiscard]] auto view() const noexcept {
        if constexpr (access_mode == AOS) {
            return buffer().template aos_view_var<element_type>(storage_size_in_byte());
        } else {
            return buffer().template soa_view_var<element_type>(storage_size_in_byte());
        }
    }

    [[nodiscard]] uint capacity() const noexcept {
        static_assert(is_host);
        return uint((buffer().size() - counter_size) / stride);
    }

    [[nodiscard]] Var<uint> size_in_byte() const noexcept {
        if constexpr (is_host) {
            return buffer().expr().size_in_byte();
        } else {
            return buffer().size_in_byte();
        }
    }

    // Reserve a slot without ever publishing a count beyond the payload.
    // A failed CAS returns the next candidate, so no separate load is needed.
    [[nodiscard]] Var<uint> advance_index() noexcept {
        Var<uint> result = invalid_index;
        Var<uint> bytes = size_in_byte();
        $if(bytes >= counter_size) {
            Var<uint> limit = (bytes - counter_size) / stride;
            Var<uint> candidate = 0u;
            $while(candidate < limit) {
                Var<uint> previous = atomic_CAS(count(), candidate, candidate + 1u);
                $if(previous == candidate) {
                    result = candidate;
                    $break;
                }
                candidate = previous;
            }
        }
        return result;
    }

    // A full buffer leaves both payload and count intact and returns invalid_index.
    template<typename Arg>
    requires std::is_same_v<T, remove_device_t<Arg>>
    Var<uint> push_back(const Arg &arg) noexcept {
        Var<uint> index = advance_index();
        $if(index != invalid_index) {
            write(index, arg);
        }
        return index;
    }

    [[nodiscard]] Var<uint> storage_size_in_byte() const noexcept {
        return size_in_byte() - counter_size;
    }

    [[nodiscard]] Var<uint> &count() noexcept {
        return buffer().template load_as<uint>(storage_size_in_byte());
    }

    template<typename Index, typename Arg>
    requires std::is_same_v<T, remove_device_t<Arg>> && is_integral_expr_v<Index>
    void write(const Index &index, const Arg &arg) noexcept {
        view().write(index, arg);
    }

    template<typename Index>
    requires is_integral_expr_v<Index>
    [[nodiscard]] Var<T> read(const Index &index) const noexcept {
        return view().read(index);
    }

    template<typename Index>
    requires is_integral_expr_v<Index>
    [[nodiscard]] Var<T> at(const Index &index) const noexcept {
        return read(index);
    }

    template<typename Index>
    requires is_integral_expr_v<Index>
    [[nodiscard]] Var<T> &at(const Index &index) noexcept {
        static_assert(access_mode == AOS, "must be AOS!");
        return view().at(index);
    }
};

}// namespace ocarina
