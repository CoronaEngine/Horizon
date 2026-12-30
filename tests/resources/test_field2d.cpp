#include <Horizon.h>
#include "dsl/compiler/compute.h"
#include "dsl/types/field2d.h"
#include "texture_formats.h"
#include <algorithm>
#include <array>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace ocarina;

namespace field_test {
struct Record {
    uint id;
    int delta;
    float value;
    uint tag;
    float weight;
};
struct Packed {
    ocarina::array<uint, 8> words;
};
struct Sample {
    float2 signal;
    uint count, age;
};
struct Encoded {
    uint x_bits, y_bits, counters;
};
}// namespace field_test
OC_STRUCT(field_test, Record, id, delta, value, tag, weight) {};
OC_STRUCT(field_test, Packed, words) {};
OC_STRUCT(field_test, Sample, signal, count, age) {};
OC_STRUCT(field_test, Encoded, x_bits, y_bits, counters) {};

namespace {
using namespace field_test;
constexpr uint2 extent = make_uint2(1920u, 1080u);
constexpr uint count = extent.x * extent.y;
constexpr auto usage = HardwareBuffer::Usage::StorageBuffer;
using Words = std::array<uint, 5>;
static_assert(sizeof(Record) == sizeof(Words));

void check(bool ok, const char *what) {
    if (!ok) throw std::runtime_error(what);
}

// Keep the native allocations so the tests can inspect physical storage
// independently of Field2D's read path.
struct TestDevice {
    mutable HardwareBuffer data;
    mutable vector<HardwareImage> images;

    template<class T>
    Buffer<T> create_buffer(size_t n, const string &) const {
        data = HardwareBuffer(uint(n), sizeof(T), usage);
        return Buffer<T>{data};
    }
    ByteBuffer create_byte_buffer(size_t bytes, const string &) const {
        data = HardwareBuffer(uint(bytes), usage);
        return ByteBuffer{data};
    }
    Texture2D create_texture2d(uint2 size, PixelStorage storage, const string &) const {
        auto info = test::texture_info(make_uint3(size.x, size.y, 1u), 2u, storage);
        return Texture2D{images.emplace_back(info), storage};
    }
};

void validate_layouts() {
    using Field = Field2D<Record>;
    TestDevice device;
    auto reject = [&](auto create, std::string_view reason) {
        try {
            create();
        } catch (const std::invalid_argument &e) {
            check(std::string_view(e.what()).find(reason) != std::string_view::npos, e.what());
            check(!device.data && device.images.empty(), "allocated before validating layout");
            return;
        }
        throw std::runtime_error("accepted invalid Field2D layout");
    };
    reject([&] { Field::create(device, extent, [](auto &r) { buffer(r.id, r.delta); }); }, "value");
    reject([&] { Field::create(device, extent, [](auto &r) { texture(r.id, r.id); }); }, "Duplicate");
    reject([&] { Field::create(device, extent, [](auto &r) { texture(r.value, r.tag, r.weight); }); }, "channel");
    reject([&] {
        Field::create(device, extent, [&](auto &r) {
            Field::create(device, extent, [&](auto &s) { buffer(r.id, s.tag); });
        });
    }, "different records");
    reject([&] { Field2D<float4>::create(device, extent, Storage::Texture); }, "splitting");
    reject([&] { Field::create(device, extent, Storage::Buffer, {}, count - 1u); }, "capacity");
    reject([&] { Field::create(device, make_uint2(0u), Storage::Texture); }, "extent");
    reject([&] { Field::from_buffer(extent, Buffer<Record>{}); }, "too small");
}

void execute(HardwareExecutor &gpu, const auto &shader, const auto &...bindings) {
    const ComputePipeline<> pipeline{shader.variant().compute};
    const auto args = shader.encode(extent, bindings...);
    for (const auto &part : args.parts)
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    gpu.commit().wait();
}

void dispatch(HardwareExecutor &gpu, const auto &kernel, const char *name) {
    execute(gpu, compile_kernel(kernel, ComputePipeline<>::capabilities(), name));
}

Words reference(uint i) {
    // Include -0, subnormals, infinities and a quiet NaN with a nonzero payload.
    constexpr uint special[] = {0u, 0x80000000u, 1u, 0x807fffffu, 0x7f800000u, 0xff800000u, 0x7fc01234u, 0x3f800001u};
    return {~i, 0x80000000u + i, special[i % 8], i * 2654435761u, special[(i + 3u) % 8]};
}

template<class Reference = decltype(&reference)>
void verify_plane(const HardwareBuffer &data, std::initializer_list<uint> lanes,
                  uint guard = 0, Reference expected_at = reference) {
    const auto size = (count + 2u * guard) * lanes.size();
    check(data.getElementSize() * data.getElementCount() == size * sizeof(uint), "unexpected storage stride");
    vector<uint> bits(size);
    check(data.copyToData(bits), "buffer readback failed");
    for (size_t i = 0; i < guard * lanes.size(); ++i)
        check(bits[i] == 0xa5a5a5a5u && bits[size - 1 - i] == 0xa5a5a5a5u, "borrowed view crossed a guard");
    size_t index = guard * lanes.size();
    for (uint i = 0; i < count; ++i) {
        const auto expected = expected_at(i);
        for (uint lane : lanes) {
            if (bits[index++] != expected[lane])
                throw std::runtime_error("bit mismatch at pixel " + std::to_string(i) + " field " + std::to_string(lane));
        }
    }
}

HardwareBuffer read_image(HardwareExecutor &gpu, const HardwareImage &image) {
    HardwareBuffer raw(image.transferByteSize(), usage);
    gpu << image.copyTo(raw);
    gpu.commit().wait();
    return raw;
}

void check_record(std::string_view mode) {
    using Field = Field2D<Record>;
    HardwareExecutor gpu;
    TestDevice device;
    const bool mixed = mode == "mixed", texture_only = mode == "texture", borrowed = mode == "borrowed";
    Field field;
    if (mixed) {
        field = Field::create(device, extent, [](auto &r) {
            texture(r.weight, r.id);
            buffer(r.tag, r.value, r.delta);
        });
    } else if (borrowed) {
        auto backing = device.create_buffer<Record>(count + 2, {});
        gpu << device.data.fill(0xa5);
        field = Field::from_buffer(extent, backing.view(1, count));
    } else {
        field = Field::create(device, extent, texture_only ? Storage::Texture : Storage::Buffer);
    }
    check(device.images.size() == (texture_only ? 2u : mixed ? 1u : 0u), "unexpected image count");
    check(bool(device.data) == !texture_only, "unexpected buffer allocation");

    vector<Words> input(count);
    for (uint i = 0; i < count; ++i) input[i] = reference(i);
    HardwareBuffer src(input, usage);
    Buffer<Record> source{src};
    Kernel store = [&] {
        const Uint2 p = dispatch_idx().xy();
        field.write(p, source.read(p.y * extent.x + p.x, false));
    };
    dispatch(gpu, store, "field2d_store");

    if (mixed) {
        verify_plane(read_image(gpu, device.images.at(0)), {4, 0});
        verify_plane(device.data, {3, 2, 1});
    } else if (texture_only) {
        verify_plane(read_image(gpu, device.images.at(0)), {0, 1, 2, 3});
        verify_plane(read_image(gpu, device.images.at(1)), {4});
    } else {
        verify_plane(device.data, {0, 1, 2, 3, 4}, borrowed ? 1u : 0u);
    }

    auto copy = field;
    field = {};
    HardwareBuffer dst(count, sizeof(Record), usage);
    Buffer<Record> output{dst};
    Kernel load = [&] {
        const Uint2 p = dispatch_idx().xy();
        output.write(p.y * extent.x + p.x, copy.read(p), false);
    };
    dispatch(gpu, load, "field2d_load");
    verify_plane(dst, {0, 1, 2, 3, 4});

    auto check_member = [&](const auto &member, uint lane, bool image) {
        HardwareBuffer raw(count, sizeof(uint), usage);
        Buffer<uint> result{raw};
        Kernel select = [&] {
            const Uint2 p = dispatch_idx().xy();
            result.write(p.y * extent.x + p.x, as<uint>(member.read(p)), false);
        };
        const auto &resources = select.function()->captured_resources();
        check(resources.size() == 2, "single field captured unused groups");
        check((resources[0].type()->is_texture() || resources[1].type()->is_texture()) == image,
              "single field captured wrong resource");
        dispatch(gpu, select, "field2d_member");
        verify_plane(raw, {lane});
    };
    check_member(copy.value, 2, texture_only);
    check_member(copy.weight, 4, texture_only || mixed);
    check_member(copy.delta, 1, texture_only);
}

void check_array() {
    HardwareExecutor gpu;
    TestDevice device;
    auto packed = Field2D<Packed>::create(device, extent, [](auto &r) {
        texture(r.words[7], r.words[6]);
        buffer(r.words[0], r.words[1], r.words[2], r.words[3], r.words[4], r.words[5]);
    });
    HardwareBuffer dst(count, sizeof(Packed), usage);
    Buffer<Packed> output{dst};
    Kernel store = [&] {
        const Uint2 p = dispatch_idx().xy();
        PackedVar record;
        for (uint j = 0; j < 8; ++j) record.words[j] = (p.y * extent.x + p.x) * 8u + j;
        packed.write(p, record);
    };
    Kernel load = [&] {
        const Uint2 p = dispatch_idx().xy();
        output.write(p.y * extent.x + p.x, packed.read(p), false);
    };
    dispatch(gpu, store, "field2d_packed_store");
    dispatch(gpu, load, "field2d_packed_load");
    vector<uint> result(count * 8);
    check(dst.copyToData(result), "array readback failed");
    for (uint i = 0; i < result.size(); ++i) check(result[i] == i, "packed array bit mismatch");
}

void check_bound_fields() {
    HardwareExecutor gpu;
    TestDevice src, dst;
    check(Field2D<float4>{}.buffer().size() == 0, "empty field descriptor");
    auto input = Field2D<float4>::create(src, extent, Storage::Buffer);
    auto output = Field2D<uint2>::create(dst, extent, Storage::Buffer);
    Kernel init = [&] {
        const Uint2 xy = dispatch_idx().xy();
        input.write(xy, make_float4(cast<float>(xy.x), cast<float>(xy.y), 0.f, 1.f));
    };
    dispatch(gpu, init, "field2d_float4");
    Kernel direct = [](BufferVar<float4> a, BufferVar<uint2> b, Uint2 size) {
        const Uint2 xy = dispatch_idx().xy();
        auto value = a.read(xy.y * size.x + xy.x);
        b.write(dispatch_id(), make_uint2(value.xy()));
    };
    Kernel wrapped = [](BufferVar<float4> a, BufferVar<uint2> b, Uint2 size) {
        const Uint2 xy = dispatch_idx().xy();
        auto value = field2d_view(a).read(xy, size);
        field2d_view(b).write_at(dispatch_id(), make_uint2(value.xy()));
    };
    check(wrapped.function()->captured_resources().empty(), "bound fields captured a resource");
    check(wrapped.function()->hash() == direct.function()->hash(), "bound fields changed the kernel");
    auto caps = ComputePipeline<>::capabilities();
    auto shader = compile_kernel(wrapped, caps, "field2d_bound");
    auto reference = compile_kernel(direct, caps, "field2d_direct");
    check(shader.variant().compute.spirv == reference.variant().compute.spirv, "bound field SPIR-V");
    execute(gpu, shader, input.buffer(), output.buffer(), extent);
    vector<uint2> pixels(count);
    check(dst.data.copyToData(pixels), "bound field readback");
    for (uint i = 0; i < count; ++i)
        check(pixels[i].x == i % extent.x && pixels[i].y == i / extent.x, "bound field coordinates");

    TestDevice images;
    auto image = Field2D<uint2>::create(images, extent, Storage::Texture);
    check(image.texture().pixel_storage() == PixelStorage::UINT2, "spatial field format");
    Kernel fill = [&] {
        image.write(dispatch_idx().xy(), make_uint2(~dispatch_id(), dispatch_id() | 0x80000000u));
    };
    dispatch(gpu, fill, "field2d_uint2_fill");
    Kernel load = [](Texture2DVar a, BufferVar<uint2> b) {
        b.write(dispatch_id(), field2d_view<uint2>(a).read(dispatch_idx().xy()));
    };
    Kernel hand = [](Texture2DVar a, BufferVar<uint2> b) {
        b.write(dispatch_id(), a.read<uint2>(dispatch_idx().xy()));
    };
    check(load.function()->hash() == hand.function()->hash(), "field texture changed the kernel");
    auto readback = compile_kernel(load, caps, "field2d_bound_texture");
    check(readback.variant().compute.spirv == compile_kernel(hand, caps, "field2d_texture_hand").variant().compute.spirv,
          "bound texture SPIR-V");
    execute(gpu, readback, image.texture(), output.buffer());
    check(dst.data.copyToData(pixels), "bound image readback");
    for (uint i = 0; i < count; ++i)
        check(pixels[i].x == ~i && pixels[i].y == (i | 0x80000000u), "bound image bits");
    Kernel store = [](Texture2DVar a) {
        field2d_view<uint2>(a).write(dispatch_idx().xy(), make_uint2(dispatch_id(), ~dispatch_id()));
    };
    execute(gpu, compile_kernel(store, caps, "field2d_bound_store"), image.texture());
    Kernel copy = [&] { output.write(dispatch_idx().xy(), image.read(dispatch_idx().xy())); };
    dispatch(gpu, copy, "field2d_uint2_copy");
    check(dst.data.copyToData(pixels), "bound image write");
    for (uint i = 0; i < count; ++i)
        check(pixels[i].x == i && pixels[i].y == ~i, "bound image stored bits");
}

struct SampleCodec {
    using storage_type = Encoded;
    static EncodedVar encode(const SampleVar &v) {
        EncodedVar out;
        out.x_bits = as<uint>(v.signal.x);
        out.y_bits = as<uint>(v.signal.y);
        out.counters = min(v.count, 255u) | (min(v.age, 255u) << 8u);
        return out;
    }
    static SampleVar decode(const EncodedVar &v) {
        SampleVar out;
        out.signal = make_float2(as<float>(v.x_bits), as<float>(v.y_bits));
        out.count = v.counters & 255u;
        out.age = v.counters >> 8u;
        return out;
    }
};

template<class F>
concept HasValueRead = requires(const F &f, const Uint2 &p) { f.value.read(p); };
template<class F>
concept HasCounterRead = requires(const F &f, const Uint2 &p) { f.counters.read(p); };
template<class F, class T>
concept CanBorrow = requires(Buffer<T> b) { F::from_buffer(extent, b); };

using CodedField = Field2D<Sample, SampleCodec>;
static_assert(sizeof(Sample) == 16 && sizeof(Encoded) == 12);
static_assert(std::is_same_v<Field2D<Record>, Field2D<Record, FieldCodec<Record>>>);
static_assert(HasValueRead<Field2D<Record>> && !HasCounterRead<CodedField>);
static_assert(CanBorrow<CodedField, Encoded> && !CanBorrow<CodedField, Sample>);
static_assert(std::is_same_v<decltype(std::declval<CodedField>().read(std::declval<Uint2>())), SampleVar>);

void check_codec(std::string_view mode) {
    HardwareExecutor gpu;
    TestDevice device, manual_device;
    const bool borrowed = mode == "codec-borrowed";
    auto create = [&]<class Field>(TestDevice &d) {
        if (borrowed) {
            auto buffer = d.create_buffer<Encoded>(count + 2, {});
            gpu << d.data.fill(0xa5);
            return Field::from_buffer(extent, buffer.view(1, count));
        }
        if (mode == "codec-mixed") {
            return Field::create(d, extent, [](auto &s) {
                texture(s.y_bits, s.x_bits);
                buffer(s.counters);
            });
        }
        return Field::create(d, extent, mode == "codec-buffer" ? Storage::Buffer : Storage::Texture);
    };
    auto field = create.template operator()<CodedField>(device);
    auto raw = create.template operator()<Field2D<Encoded>>(manual_device);

    // CPU oracle. Feed the full range on both sides of the saturation boundary.
    vector<std::array<uint, 4>> input(count);
    for (uint i = 0; i < count; ++i) {
        auto bits = reference(i);
        input[i] = {bits[2], bits[4], i & 511u, (i >> 9u) & 511u};
    }
    auto expected = [&](uint i) {
        const auto &v = input[i];
        const uint a = std::min(v[2], 255u), b = std::min(v[3], 255u);
        return Words{v[0], v[1], a | (b << 8u), a, b};
    };
    HardwareBuffer src(input, usage), dst(count, sizeof(Sample), usage);
    Buffer<Sample> in{src}, out{dst};
    Kernel store = [&] {
        const Uint2 p = dispatch_idx().xy();
        field.write(p, in.read(p.y * extent.x + p.x, false));
    };
    Kernel manual_store = [&] {
        const Uint2 p = dispatch_idx().xy();
        raw.write(p, SampleCodec::encode(in.read(p.y * extent.x + p.x, false)));
    };
    Kernel load = [&] {
        const Uint2 p = dispatch_idx().xy();
        out.write(p.y * extent.x + p.x, field.read(p), false);
    };
    Kernel manual_load = [&] {
        const Uint2 p = dispatch_idx().xy();
        out.write(p.y * extent.x + p.x, SampleCodec::decode(raw.read(p)), false);
    };
    // A codec must compile to the same program as one explicit conversion.
    auto compare_and_run = [&](const auto &kernel, const auto &manual, const char *name) {
        const auto &a = *kernel.function(), &b = *manual.function();
        check(a.captured_resources().size() == b.captured_resources().size(), "extra codec binding");
        check(a.hash() == b.hash(), "codec changed the hand-written kernel");
        const auto caps = ComputePipeline<>::capabilities();
        auto shader = compile_kernel(kernel, caps, name);
        // A distinct cache key keeps this comparison independent of the first compile.
        auto reference_shader = compile_kernel(manual, caps, string{name} + "_manual");
        check(shader.variant().compute.spirv == reference_shader.variant().compute.spirv,
              "codec changed the hand-written SPIR-V");
        execute(gpu, shader);
    };
    compare_and_run(store, manual_store, "field2d_codec_store");
    if (mode == "codec-mixed") {
        verify_plane(read_image(gpu, device.images.at(0)), {1, 0}, 0, expected);
        verify_plane(device.data, {2}, 0, expected);
    } else if (mode == "codec-texture") {
        verify_plane(read_image(gpu, device.images.at(0)), {0, 1}, 0, expected);
        verify_plane(read_image(gpu, device.images.at(1)), {2}, 0, expected);
    } else {
        verify_plane(device.data, {0, 1, 2}, borrowed ? 1u : 0u, expected);
    }
    compare_and_run(load, manual_load, "field2d_codec_load");
    verify_plane(dst, {0, 1, 3, 4}, 0, expected);
}

struct InvertId {
    using storage_type = Record;
    static RecordVar encode(const RecordVar &v) {
        RecordVar result = v;
        result.id = ~v.id;
        return result;
    }
    static RecordVar decode(const RecordVar &v) { return encode(v); }
};

void check_same_type_codec() {
    // A type-preserving transform still needs both conversion steps.
    using Field = Field2D<Record, InvertId>;
    static_assert(!HasValueRead<Field>);
    HardwareExecutor gpu;
    TestDevice device;
    auto field = Field::create(device, extent, Storage::Buffer);
    HardwareBuffer dst(count, sizeof(uint), usage);
    Buffer<uint> result{dst};
    Kernel store = [&] {
        RecordVar v;
        v.id = dispatch_id();
        field.write(dispatch_idx().xy(), v);
    };
    Kernel load = [&] {
        result.write(dispatch_id(), field.read(dispatch_idx().xy()).id, false);
    };
    dispatch(gpu, store, "field2d_same_store");
    dispatch(gpu, load, "field2d_same_load");
    vector<Words> bits(count);
    vector<uint> ids(count);
    check(device.data.copyToData(bits) && dst.copyToData(ids), "same-type readback failed");
    for (uint i = 0; i < count; ++i)
        check(bits[i][0] == ~i && ids[i] == i, "same-type codec was bypassed");
}
}// namespace

int main(int argc, char **argv) {
    try {
        check(argc == 3 && std::string_view(argv[1]) == "--case", "expected --case NAME");
        const std::string_view mode = argv[2];
        if (mode == "validation") validate_layouts();
        else if (mode == "bound") check_bound_fields();
        else if (mode == "array") check_array();
        else if (mode == "codec-same") check_same_type_codec();
        else if (mode == "codec-buffer" || mode == "codec-texture" || mode == "codec-mixed" ||
                 mode == "codec-borrowed") check_codec(mode);
        else if (mode == "buffer" || mode == "mixed" || mode == "texture" || mode == "borrowed") check_record(mode);
        else throw std::invalid_argument("unknown Field2D case");
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "[field2d] " << e.what() << '\n';
        return 1;
    }
}
