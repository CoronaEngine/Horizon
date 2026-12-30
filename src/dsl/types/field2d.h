#pragma once

#include "struct.h"
#include "../arguments/resources.h"
#include <array>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace ocarina {

enum class Storage { Buffer, Texture };

// Custom codecs define storage_type and two static DSL operations:
//   Var<storage_type> encode(const Var<T> &), Var<T> decode(const Var<storage_type> &).
// Layouts describe storage_type. Only identity storage exposes named reads.
template<class T>
struct FieldCodec {
    using storage_type = T;
    static constexpr bool identity = true;

    [[nodiscard]] static const Var<T> &encode(const Var<T> &value) noexcept { return value; }
    [[nodiscard]] static const Var<T> &decode(const Var<T> &value) noexcept { return value; }
};

namespace detail {

// Field indices refer to the original record. A group stores its words in
// declaration order in the callback, independent of their original offsets.
struct FieldGroup {
    Storage storage;
    std::vector<uint> words;
};

struct FieldLayout {
    std::vector<FieldGroup> groups;
};

struct FieldWord {
    FieldLayout *owner;
    uint word;
};

template<class T>
struct LayoutMembers {
    FieldLayout &layout;
    explicit LayoutMembers(FieldLayout &layout) : layout(layout) {}

    template<class M, size_t I>
    struct Member : FieldWord {
        explicit Member(LayoutMembers &p)
            : FieldWord{&p.layout, uint(struct_member_tuple<T>::offset_array[I] / 4)} {}
        FieldWord operator[](size_t i) const requires is_array_v<M> {
            if (i >= array_dimension_v<M>) throw std::out_of_range("Field2D array index");
            return {owner, word + uint(i)};
        }
    };
};

inline void add_field_group(Storage storage, std::initializer_list<FieldWord> fields) {
    auto *owner = fields.begin()->owner;
    FieldGroup group{storage, {}};
    for (auto f : fields) {
        if (f.owner != owner) throw std::invalid_argument("Field2D group mixes different records");
        group.words.push_back(f.word);
    }
    owner->groups.push_back(std::move(group));
}

template<class... Rest>
void texture(FieldWord first, Rest... rest) {
    add_field_group(Storage::Texture, {first, rest...});
}
template<class... Rest>
void buffer(FieldWord first, Rest... rest) {
    add_field_group(Storage::Buffer, {first, rest...});
}

// Only splitting a record needs reflected, tightly packed scalar words.
// Native buffers also accept vectors and structured elements with padding.
template<class T>
inline constexpr bool field_word_layout = [] {
    if constexpr (!requires { struct_member_tuple<T>::offset_array; }) return false;
    else return []<class... M>(tuple<M...> *) {
        return (sizeof(M) + ...) == sizeof(T) &&
               ((std::is_same_v<array_element_t<M>, uint> ||
                 std::is_same_v<array_element_t<M>, int> ||
                 std::is_same_v<array_element_t<M>, float>) && ...);
    }(static_cast<struct_member_tuple_t<T> *>(nullptr));
}();

template<class T>
inline constexpr bool field_uint_texel =
    std::is_same_v<T, uint> || std::is_same_v<T, uint2> || std::is_same_v<T, uint4>;

template<class T>
struct FieldStorage {
    static constexpr uint count = sizeof(T) / 4;
    using Bits = std::array<const Expression *, count>;
    struct Group {
        std::vector<uint> words;
        std::shared_ptr<ByteBuffer> bytes;
        std::shared_ptr<Texture2D> image;
    };
    uint2 extent;
    std::shared_ptr<Buffer<T>> native;
    std::shared_ptr<Texture2D> native_image;
    std::vector<Group> groups;
    struct Location {
        uint group, lane;
    };
    std::array<Location, count> locations{};

    static std::string name(uint word) {
        using R = struct_member_tuple<T>;
        size_t i = 0;
        while (i + 1 < R::offset_array.size() && R::offset_array[i + 1] <= word * 4) ++i;
        return std::string(R::struct_name) + "." + std::string(R::members[i]);
    }

    explicit FieldStorage(uint2 size) : extent(size) {
        if (!size.x || !size.y || uint64_t(size.x) * size.y > std::numeric_limits<uint>::max())
            throw std::invalid_argument("Field2D extent out of range");
    }

    template<class ResourceFactory, class Layout>
    void create(const ResourceFactory &factory, Layout &&layout, size_t records, const string &label) {
        if constexpr (std::is_same_v<std::remove_cvref_t<Layout>, Storage>) {
            if (layout == Storage::Buffer) {
                auto b = factory.template create_buffer<T>(records, label);
                native = std::make_shared<decltype(b)>(std::move(b));
                return;
            }
            if (layout != Storage::Texture) throw std::invalid_argument("Invalid Field2D storage");
            if constexpr (field_uint_texel<T>) {
                constexpr auto format = count == 4 ? PixelStorage::UINT4 : count == 2 ? PixelStorage::UINT2 : PixelStorage::UINT1;
                auto image = factory.create_texture2d(extent, format, label);
                native_image = std::make_shared<decltype(image)>(std::move(image));
                return;
            }
        }
        if constexpr (field_word_layout<T>) create_groups(factory, std::forward<Layout>(layout), records, label);
        else throw std::invalid_argument("Field2D splitting requires tightly packed 32-bit scalar fields");
    }

    template<class ResourceFactory, class Layout>
    void create_groups(const ResourceFactory &factory, Layout &&layout, size_t records, const string &label) {
        FieldLayout plan;
        if constexpr (std::is_same_v<std::remove_cvref_t<Layout>, Storage>) {
            for (uint i = 0; i < count;) {
                const uint n = count - i >= 4 ? 4 : count - i >= 2 ? 2 : 1;
                auto &g = plan.groups.emplace_back(FieldGroup{Storage::Texture, {}});
                for (uint j = 0; j < n; ++j) g.words.push_back(i++);
            }
        } else {
            NamedMembers<T, LayoutMembers<T>> fields{plan};
            layout(fields);
        }

        std::array<bool, count> assigned{};
        for (uint i = 0; i < plan.groups.size(); ++i) {
            const auto &g = plan.groups[i];
            const size_t n = g.words.size();
            if (g.storage == Storage::Texture && n != 1 && n != 2 && n != 4)
                throw std::invalid_argument(name(g.words.front()) + " requires a 1, 2 or 4 channel texture group");
            if (g.storage == Storage::Buffer && records > std::numeric_limits<uint>::max() / (4 * n))
                throw std::invalid_argument(name(g.words.front()) + " exceeds 32-bit byte addressing");
            for (uint lane = 0; lane < n; ++lane) {
                uint word = g.words[lane];
                if (assigned.at(word)) throw std::invalid_argument("Duplicate Field2D field " + name(word));
                assigned[word] = true;
                locations[word] = {i, lane};
            }
        }
        for (uint i = 0; i < count; ++i)
            if (!assigned[i]) throw std::invalid_argument("Missing Field2D field " + name(i));

        for (auto &g : plan.groups) {
            auto &out = groups.emplace_back();
            out.words = std::move(g.words);
            const auto n = out.words.size();
            if (g.storage == Storage::Texture) {
                auto format = n == 4 ? PixelStorage::UINT4 : n == 2 ? PixelStorage::UINT2 : PixelStorage::UINT1;
                auto image = factory.create_texture2d(extent, format, label);
                out.image = std::make_shared<decltype(image)>(std::move(image));
            } else {
                auto bytes = factory.create_byte_buffer(records * n * 4, label);
                out.bytes = std::make_shared<decltype(bytes)>(std::move(bytes));
            }
        }
    }

    static const Expression *lane(const auto &v, uint i) {
        if (i == 0) return v.x.expression();
        if (i == 1) return v.y.expression();
        if constexpr (requires { v.z; }) if (i == 2) return v.z.expression();
        if constexpr (requires { v.w; }) return v.w.expression();
        throw std::logic_error("Invalid Field2D lane");
    }

    // Only the requested address is recorded. For a tiled buffer and a 2D
    // texture these can be different even for the same logical pixel.
    template<class Address>
    Bits load(const Address &address) const {
        Bits bits{};
        std::optional<Uint2> texel;
        std::optional<Uint> index;
        for (const auto &g : groups) {
            const uint n = uint(g.words.size());
            auto scatter = [&](const auto &v, uint first, uint size) {
                for (uint j = 0; j < size; ++j) bits[g.words[first + j]] = lane(v, j);
            };
            if (g.image) {
                if (!texel) texel.emplace(address.texel());
                scatter(g.image->template read<uint4>(*texel), 0, n);
            } else {
                if (!index) index.emplace(address.index());
                const Uint base = *index * (4u * n);
                auto b = g.bytes->expr();
                for (uint j = 0; j < n; j += 4) {
                    const Uint offset = base + j * 4u;
                    switch (n - j) {
                        case 1: bits[g.words[j]] = b.load(offset, false).expression(); break;
                        case 2: scatter(b.template load<2>(offset, false), j, 2); break;
                        case 3: scatter(b.template load<3>(offset, false), j, 3); break;
                        default: scatter(b.template load<4>(offset, false), j, 4); break;
                    }
                }
            }
        }
        return bits;
    }

    template<class Address>
    void store(const Address &address, const Bits &bits) const {
        std::optional<Uint2> texel;
        std::optional<Uint> index;
        for (const auto &g : groups) {
            auto word = [&](uint i) { return Uint{bits[g.words[i]]}; };
            const uint n = uint(g.words.size());
            if (g.image) {
                if (!texel) texel.emplace(address.texel());
                if (n == 1) g.image->write(*texel, word(0));
                else if (n == 2) g.image->write(*texel, make_uint2(word(0), word(1)));
                else g.image->write(*texel, make_uint4(word(0), word(1), word(2), word(3)));
            } else {
                if (!index) index.emplace(address.index());
                const Uint base = *index * (4u * n);
                auto b = g.bytes->expr();
                for (uint j = 0; j < n; j += 4) {
                    const Uint offset = base + j * 4u;
                    switch (n - j) {
                        case 1: b.store(offset, word(j), false); break;
                        case 2: b.store(offset, make_uint2(word(j), word(j+1)), false); break;
                        case 3: b.store(offset, make_uint3(word(j), word(j+1), word(j+2)), false); break;
                        default: b.store(offset, make_uint4(word(j), word(j+1), word(j+2), word(j+3)), false); break;
                    }
                }
            }
        }
    }
};

struct LinearAddress {
    const Uint2 &pixel;
    uint width;
    [[nodiscard]] auto index() const { return pixel.y * width + pixel.x; }
    [[nodiscard]] const Uint2 &texel() const { return pixel; }
};

template<class T>
struct FieldAccess {
    using State = FieldStorage<T>;
    std::shared_ptr<const State> state;
    explicit FieldAccess(std::shared_ptr<const State> s) : state(std::move(s)) {}

    template<class M, size_t I>
    struct Member {
        std::shared_ptr<const State> state;
        explicit Member(const FieldAccess &p) : state(p.state) {}

        [[nodiscard]] Var<M> read(const Uint2 &pixel) const requires (!is_array_v<M>) {
            return read_at(LinearAddress{pixel, state->extent.x});
        }

        [[nodiscard]] Var<M> read_at(const auto &address) const requires (!is_array_v<M>) {
            if (state->native) {
                auto *fn = Function::current();
                auto *record = fn->subscript(Type::of<T>(), state->native->expression(), OC_EXPR(address.index()));
                record->mark(Usage::READ);
                return eval<M>(fn->member(Type::of<M>(), record, I));
            }
            constexpr uint word = uint(struct_member_tuple<T>::offset_array[I] / 4);
            const auto [group, component] = state->locations[word];
            const auto &g = state->groups[group];
            if (g.image) {
                auto value = g.image->template read<uint4>(address.texel());
                Uint bits{State::lane(value, component)};
                if constexpr (std::is_same_v<M, uint>) return bits;
                else return as<M>(bits);
            }
            const auto offset = address.index() * uint(g.words.size() * 4) + 4u * component;
            // The integral load<N> overload emits packed uints, even for N=1.
            const auto bytes = g.bytes->expr();
            return bytes.template load_as<M>(offset, false);
        }
    };
};

template<class T, class Codec>
inline constexpr bool identity_field_codec =
    std::is_same_v<Codec, FieldCodec<T>> && requires { requires Codec::identity; };

template<class T, class Codec>
using FieldBase = std::conditional_t<identity_field_codec<T, Codec> && field_word_layout<T>,
                                     NamedMembers<T, FieldAccess<T>>,
                                     FieldAccess<typename Codec::storage_type>>;
} // namespace detail

// Non-owning kernel view of an already bound parameter or an AOS/SOA column.
// Forward the original expression (including Eval and boundary checking) directly.
template<class View>
struct Field2DView {
    View &resource;

    [[nodiscard]] decltype(auto) at(auto &&index) const {
        return resource.at(OC_FORWARD(index));
    }
    [[nodiscard]] decltype(auto) read_at(auto &&index) const {
        return resource.read(OC_FORWARD(index));
    }
    void write_at(auto &&index, auto &&value) const {
        resource.write(OC_FORWARD(index), OC_FORWARD(value));
    }
    [[nodiscard]] decltype(auto) read(const Uint2 &pixel, const Uint2 &extent) const {
        return read_at(pixel.y * extent.x + pixel.x);
    }
    void write(const Uint2 &pixel, const Uint2 &extent, auto &&value) const {
        write_at(pixel.y * extent.x + pixel.x, OC_FORWARD(value));
    }
};

template<class View>
[[nodiscard]] Field2DView<View> field2d_view(View &resource) {
    return {resource};
}

// A bound storage image already has integer texel addressing. Keep the
// expression typed and forward it without a sampler or coordinate conversion.
template<class T>
struct TextureField2DView {
    const Texture2DVar &resource;
    [[nodiscard]] auto read(const auto &pixel) const {
        return resource.template read<T>(pixel);
    }
    void write(const auto &pixel, const Var<T> &value) const {
        resource.write(pixel, value);
    }
};

template<class T>
[[nodiscard]] TextureField2DView<T> field2d_view(Texture2DVar &resource) {
    return {resource};
}

// Layout and resource ownership live entirely on the host. Each access emits
// ordinary Buffer, ByteBuffer or Texture2D operations into the current Function.
template<class T, class Codec = FieldCodec<T>>
class Field2D : public detail::FieldBase<T, Codec> {
    using Stored = typename Codec::storage_type;
    using Base = detail::FieldBase<T, Codec>;
    using State = detail::FieldStorage<Stored>;
    using Members = NamedMembers<Stored, detail::FieldAccess<Stored>>;

    template<class V, class F>
    static void for_each_word(V &record, F &&visit) {
        Members::visit_members(record, [&](auto &member) {
            using M = expr_value_t<decltype(member)>;
            if constexpr (is_array_v<M>) {
                for (uint i = 0; i < array_dimension_v<M>; ++i) visit(member[i]);
            } else visit(member);
        });
    }

    explicit Field2D(std::shared_ptr<State> state) : Base(std::move(state)) {}

public:
    using value_type = T;
    using storage_type = Stored;

    Field2D() : Base(nullptr) {}

    [[nodiscard]] const Texture2D &texture() const requires detail::field_uint_texel<Stored> {
        if (!this->state || !this->state->native_image) throw std::logic_error("Field2D has no native texture");
        return *this->state->native_image;
    }

    [[nodiscard]] uint2 extent() const noexcept {
        return this->state ? this->state->extent : make_uint2(0u);
    }

    // Export the native descriptor for fixed shader arguments, without capturing it.
    [[nodiscard]] const Buffer<Stored> &buffer() const {
        if (!this->state) {
            static const Buffer<Stored> empty{};
            return empty;
        }
        if (!this->state->native) throw std::logic_error("Field2D has no native buffer");
        return *this->state->native;
    }

    template<class ResourceFactory, class Layout>
    static Field2D create(const ResourceFactory &factory, uint2 size, Layout &&layout,
                          const string &label = {}, size_t records = 0) {
        auto state = std::make_shared<State>(size);
        const auto pixels = size_t(size.x) * size.y;
        if (records && (records < pixels || records > std::numeric_limits<uint>::max()))
            throw std::invalid_argument("Invalid Field2D buffer capacity");
        state->create(factory, std::forward<Layout>(layout), records ? records : pixels, label);
        return Field2D{std::move(state)};
    }

    template<class B>
    requires std::is_base_of_v<Buffer<Stored>, B>
    static Field2D from_buffer(uint2 size, B buffer) {
        auto state = std::make_shared<State>(size);
        if (buffer.size() < size_t(size.x) * size.y)
            throw std::invalid_argument("Field2D buffer view is too small");
        state->native = std::make_shared<B>(std::move(buffer));
        return Field2D{std::move(state)};
    }

    [[nodiscard]] Var<T> read(const Uint2 &pixel) const {
        return read_at(detail::LinearAddress{pixel, this->state->extent.x});
    }
    void write(const Uint2 &pixel, const Var<T> &value) const {
        write_at(detail::LinearAddress{pixel, this->state->extent.x}, value);
    }

    [[nodiscard]] auto read_at(const auto &address) const {
        if constexpr (detail::identity_field_codec<T, Codec>) {
            return load(address);
        } else {
            // Match decode(raw.read(pixel)). Moving an Eval into a Var keeps
            // its recorded local and constructs the same member expressions.
            return Codec::decode(Var<Stored>{load(address)});
        }
    }

    void write_at(const auto &address, const Var<T> &value) const {
        store(address, Codec::encode(value));
    }

private:
    [[nodiscard]] Eval<Stored> load(const auto &address) const {
        const auto &state = *this->state;
        if (state.native) {
            // Preserve the typed buffer's Eval and the original index expression
            // so existing kernels keep their AST and compiled program identity.
            const Uint index = address.index();
            return state.native->read(index, false);
        }
        if constexpr (detail::field_uint_texel<Stored>) return texture().template read<Stored>(address.texel());
        else if constexpr (detail::field_word_layout<Stored>) return load_groups(address);
        else throw std::logic_error("Field2D has no native buffer");
    }

    [[nodiscard]] Eval<Stored> load_groups(const auto &address) const {
        const auto bits = this->state->load(address);
        Var<Stored> result{Function::current()->local(Type::of<Stored>())};
        uint i = 0;
        for_each_word(result, [&](auto &member) {
            using M = expr_value_t<decltype(member)>;
            Uint word{bits[i++]};
            if constexpr (std::is_same_v<M, uint>) member = word;
            else member = as<M>(word);
        });
        return Eval<Stored>{result.expression(), false};
    }

    void store(const auto &address, const Var<Stored> &value) const {
        const auto &state = *this->state;
        if (state.native) {
            const Uint index = address.index();
            state.native->write(index, value, false);
            return;
        }
        if constexpr (detail::field_uint_texel<Stored>) texture().write(address.texel(), value);
        else if constexpr (detail::field_word_layout<Stored>) store_groups(address, value);
        else throw std::logic_error("Field2D has no native buffer");
    }

    void store_groups(const auto &address, const Var<Stored> &value) const {
        typename State::Bits bits{};
        uint i = 0;
        for_each_word(value, [&](const auto &member) {
            using M = expr_value_t<decltype(member)>;
            if constexpr (std::is_same_v<M, uint>) bits[i++] = member.expression();
            else bits[i++] = as<uint>(member).expression();
        });
        this->state->store(address, bits);
    }
};

} // namespace ocarina
