//
// Created by Z on 2026/4/13.
//

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

#include "core/dynamic_buffer/host_dynamic_buffer.h"
#include "core/type_system/precision_policy.h"
#include "dsl/dsl.h"
#include "math/real.h"
#include "dsl/compiler/compute.h"

using namespace ocarina;

struct DynamicLogicalLeaf {
    real roughness;
    Vector<real, 3> direction;
};

OC_STRUCT(, DynamicLogicalLeaf, roughness, direction) {
};

struct DynamicLogicalRecord {
    DynamicLogicalLeaf leaf;
    ocarina::array<real, 4> weights;
    Matrix<real, 2, 2> basis;
    float extra;
};

OC_STRUCT(, DynamicLogicalRecord, leaf, weights, basis, extra) {
};

struct DynamicKernelLogicalRecord {
    Vector<real, 4> lhs;
    Vector<real, 4> rhs;
};

OC_STRUCT(, DynamicKernelLogicalRecord, lhs, rhs) {
};

struct DynamicPaddedLogicalRecord {
    real narrow;
    float wide;
};

OC_STRUCT(, DynamicPaddedLogicalRecord, narrow, wide) {
};

using DynamicKernelRecordF16 = storage_t<DynamicKernelLogicalRecord, PrecisionPolicy::force_f16>;
using DynamicKernelRecordF32 = storage_t<DynamicKernelLogicalRecord, PrecisionPolicy::force_f32>;

OC_STRUCT(, DynamicKernelRecordF16, lhs, rhs) {
};

OC_STRUCT(, DynamicKernelRecordF32, lhs, rhs) {
};

struct DynamicResolvedRecord {
    float4 lhs{};
    float4 rhs{};

    DynamicResolvedRecord() = default;
    DynamicResolvedRecord(float4 lhs, float4 rhs) : lhs(lhs), rhs(rhs) {}
};

OC_STRUCT(, DynamicResolvedRecord, lhs, rhs) {
};

namespace {

constexpr auto storage_usage = HardwareBuffer::Usage::StorageBuffer;

[[nodiscard]] bool check_impl(bool condition, const char *expr) {
    if (!condition) {
        std::cerr << "FAILED: " << expr << std::endl;
    }
    return condition;
}

#define CHECK(...)                                  \
    do {                                            \
        if (!check_impl((__VA_ARGS__), #__VA_ARGS__)) { \
            return false;                           \
        }                                           \
    } while (false)

[[nodiscard]] StoragePrecisionPolicy make_policy(PrecisionPolicy policy) {
    return StoragePrecisionPolicy{.policy = policy, .allow_real_in_storage = true};
}

[[nodiscard]] DynamicLogicalRecord make_logical_record(float base) {
    return {
        .leaf = DynamicLogicalLeaf{
            .roughness = real{base + 0.25f},
            .direction = Vector<real, 3>{real{base + 1.0f}, real{base + 2.0f}, real{base + 3.0f}}},
        .weights = {real{base + 4.0f}, real{base + 5.0f}, real{base + 6.0f}, real{base + 7.0f}},
        .basis = Matrix<real, 2, 2>{Vector<real, 2>{real{base + 8.0f}, real{base + 9.0f}},
                                     Vector<real, 2>{real{base + 10.0f}, real{base + 11.0f}}},
        .extra = base + 12.0f};
}

[[nodiscard]] DynamicResolvedRecord make_resolved_record(uint index) {
    float base = static_cast<float>(index * 8u);
    return DynamicResolvedRecord{
        make_float4(base + 1.f, base + 2.f, base + 3.f, base + 4.f),
        make_float4(base + 5.f, base + 6.f, base + 7.f, base + 8.f)};
}

[[nodiscard]] DynamicResolvedRecord transform_resolved_record(DynamicResolvedRecord value) {
    value.lhs += make_float4(2.f, 4.f, 6.f, 8.f);
    value.rhs -= make_float4(1.f, 3.f, 5.f, 7.f);
    return value;
}

[[nodiscard]] DynamicKernelLogicalRecord make_kernel_logical_record(uint index) {
    float base = static_cast<float>(index * 8u);
    return {
        .lhs = Vector<real, 4>{real{base + 1.0f}, real{base + 2.0f}, real{base + 3.0f}, real{base + 4.0f}},
        .rhs = Vector<real, 4>{real{base + 5.0f}, real{base + 6.0f}, real{base + 7.0f}, real{base + 8.0f}}};
}

[[nodiscard]] DynamicKernelLogicalRecord transform_kernel_logical_record(DynamicKernelLogicalRecord value) {
    value.lhs[0] = real{static_cast<float>(value.lhs[0]) + 2.0f};
    value.lhs[1] = real{static_cast<float>(value.lhs[1]) + 4.0f};
    value.lhs[2] = real{static_cast<float>(value.lhs[2]) + 6.0f};
    value.lhs[3] = real{static_cast<float>(value.lhs[3]) + 8.0f};
    value.rhs[0] = real{static_cast<float>(value.rhs[0]) - 1.0f};
    value.rhs[1] = real{static_cast<float>(value.rhs[1]) - 3.0f};
    value.rhs[2] = real{static_cast<float>(value.rhs[2]) - 5.0f};
    value.rhs[3] = real{static_cast<float>(value.rhs[3]) - 7.0f};
    return value;
}

[[nodiscard]] DynamicPaddedLogicalRecord make_padded_logical_record(uint index) {
    float base = static_cast<float>(index * 3u);
    return DynamicPaddedLogicalRecord{.narrow = real{base + 0.5f}, .wide = base + 1.25f};
}

[[nodiscard]] bool equal_padded_logical_record(const DynamicPaddedLogicalRecord &lhs,
                                               const DynamicPaddedLogicalRecord &rhs,
                                               float eps = 1e-3f) {
    return std::abs(static_cast<float>(lhs.narrow) - static_cast<float>(rhs.narrow)) <= eps &&
           std::abs(lhs.wide - rhs.wide) <= eps;
}

[[nodiscard]] float precision_epsilon(PrecisionPolicy policy) {
    return policy == PrecisionPolicy::force_f16 ? 1e-2f : 1e-5f;
}

[[nodiscard]] const char *precision_suffix(PrecisionPolicy policy) {
    return policy == PrecisionPolicy::force_f16 ? "f16" : "f32";
}

template<PrecisionPolicy policy>
using kernel_record_t = storage_t<DynamicKernelLogicalRecord, policy>;

[[nodiscard]] bool equal_kernel_logical_record(const DynamicKernelLogicalRecord &lhs,
                                               const DynamicKernelLogicalRecord &rhs,
                                               float eps) {
    for (size_t index = 0; index < 4u; ++index) {
        CHECK(std::abs(static_cast<float>(lhs.lhs[index]) - static_cast<float>(rhs.lhs[index])) <= eps);
        CHECK(std::abs(static_cast<float>(lhs.rhs[index]) - static_cast<float>(rhs.rhs[index])) <= eps);
    }
    return true;
}

[[nodiscard]] bool close_float(float lhs, float rhs, float eps = 1e-5f) {
    return std::abs(lhs - rhs) <= eps;
}

[[nodiscard]] bool equal_float4(float4 lhs, float4 rhs, float eps = 1e-5f) {
    return close_float(lhs.x, rhs.x, eps) &&
           close_float(lhs.y, rhs.y, eps) &&
           close_float(lhs.z, rhs.z, eps) &&
           close_float(lhs.w, rhs.w, eps);
}

[[nodiscard]] bool equal_resolved_record(DynamicResolvedRecord lhs, DynamicResolvedRecord rhs) {
    return equal_float4(lhs.lhs, rhs.lhs) && equal_float4(lhs.rhs, rhs.rhs);
}

[[nodiscard]] bool equal_logical_record(const DynamicLogicalRecord &lhs,
                                        const DynamicLogicalRecord &rhs,
                                        float eps = 1e-2f) {
    CHECK(close_float(static_cast<float>(lhs.leaf.roughness), static_cast<float>(rhs.leaf.roughness), eps));
    for (size_t index = 0; index < 3u; ++index) {
        CHECK(close_float(static_cast<float>(lhs.leaf.direction[index]), static_cast<float>(rhs.leaf.direction[index]), eps));
    }
    for (size_t index = 0; index < 4u; ++index) {
        CHECK(close_float(static_cast<float>(lhs.weights[index]), static_cast<float>(rhs.weights[index]), eps));
    }
    for (size_t col = 0; col < 2u; ++col) {
        for (size_t row = 0; row < 2u; ++row) {
            CHECK(close_float(static_cast<float>(lhs.basis[col][row]), static_cast<float>(rhs.basis[col][row]), eps));
        }
    }
    CHECK(close_float(lhs.extra, rhs.extra, eps));
    return true;
}

[[nodiscard]] bool equal_bytes(span<const std::byte> lhs, span<const std::byte> rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index] != rhs[index]) {
            return false;
        }
    }
    return true;
}

template<typename Error, typename Fn>
bool rejects(Fn &&fn) {
    try {
        fn();
    } catch (const Error &) {
        return true;
    }
    return false;
}

[[nodiscard]] bool test_dynamic_buffer_bounds(HardwareExecutor &gpu) {
    const auto policy = make_policy(PrecisionPolicy::force_f32);
    const uint values[]{11, 22, 33, 44, 55, 66, 77, 88};
    HardwareBuffer storage(values, storage_usage);
    DynamicBuffer<uint> buffer{storage, policy, 8u};
    auto middle = buffer.view(2u, 2u);
    CHECK(rejects<std::out_of_range>([&] { (void)middle.view(2u, 1u); }));
    CHECK(rejects<std::out_of_range>([&] { (void)middle.view(SIZE_MAX); }));
    CHECK(rejects<std::out_of_range>([&] { (void)buffer.view(9u); }));
    CHECK(rejects<std::out_of_range>([&] { (void)buffer.byte_view().view(SIZE_MAX); }));
    CHECK(rejects<std::out_of_range>([&] { (void)DynamicBuffer<uint>{storage, policy, 9u}; }));
    CHECK(middle.layout() == DynamicBufferLayout::AOS);
    CHECK(middle.view(2u).size() == 0u);
    CHECK(middle.view(1u).typed().offset() == 3u);
    CHECK(rejects<std::invalid_argument>([&] {
        (void)DynamicBuffer<uint>{storage, policy, 8u, static_cast<DynamicBufferLayout>(2)};
    }));
    CHECK(rejects<std::invalid_argument>([&] { (void)middle.soa_view_var<uint>(); }));
    DynamicBuffer<uint> soa{storage, policy, 8u, DynamicBufferLayout::SOA};
    CHECK(rejects<std::invalid_argument>([&] { (void)soa.view(1u, 2u); }));
    CHECK(rejects<std::invalid_argument>([&] { (void)soa.typed(); }));
    CHECK(rejects<std::invalid_argument>([&] { (void)soa.aos_view_var<uint>(); }));

    uint result[4]{};
    HardwareBuffer bytes(result, storage_usage);
    const auto pair = buffer.byte_view().view(3u * sizeof(uint), 2u * sizeof(uint));
    const auto one = middle.view(1u);
    gpu << storage.copyTo(bytes, pair.offset(), sizeof(uint), pair.size())
        << storage.copyTo(bytes, one.offset_in_byte(), 0, one.size_in_byte());
    gpu.commit().wait();
    CHECK(bytes.copyToData(result));
    CHECK(result[0] == 44 && result[1] == 44 && result[2] == 55 && result[3] == 0);

    // The AST retains the original slice, including its typed offset, after
    // both the source allocation and its argument leave the caller's scope.
    auto captured = [&] {
        HardwareBuffer original(values, storage_usage);
        auto slice = DynamicBuffer<uint>{original, policy, 8u}.view(2u, 2u);
        Kernel copy = [&](BufferVar<uint> output) { output.write(0u, slice.read(0u)); };
        return compile_kernel(copy, ComputePipeline<>::capabilities(), "dynamic-buffer-captured-slice");
    }();
    const ComputePipeline<> pipeline(captured.variant().compute);
    for (const auto args = captured.encode(1u, bytes); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    CHECK(bytes.copyToData(result));
    CHECK(result[0] == 33u && result[1] == 44u && result[2] == 55u && result[3] == 0u);
    return true;
}

[[nodiscard]] bool test_dynamic_buffer_sync_guards(HardwareExecutor &gpu) {
    const auto policy = make_policy(PrecisionPolicy::force_f32);
    auto storage = HardwareBuffer::deviceLocal(8u, sizeof(uint), storage_usage);
    auto wrong = HostDynamicBuffer<uint4>::create(policy, 2u);
    const uint4 vectors[]{make_uint4(1u), make_uint4(2u)};
    wrong.write_all(span<const uint4>{vectors});
    CHECK(rejects<std::invalid_argument>([&] { (void)DynamicBuffer<uint>{storage, wrong.upload_view()}; }));
    CHECK(!wrong.dirty_segments().empty());
    auto malformed = wrong.upload_view();
    malformed.logical_type = Type::of<uint>();
    CHECK(rejects<std::invalid_argument>([&] { (void)DynamicBuffer<uint>{storage, malformed}; }));

    auto host = HostDynamicBuffer<uint>::create(policy, 8u);
    host.write(0u, 42u);
    host.clear_dirty();
    host.write(7u, 99u);
    host.resize(2u);
    auto short_view = host.upload_view();
    const ByteRegion bad_ranges[]{{0u, sizeof(uint)}, {sizeof(uint), 3u * sizeof(uint)}};
    short_view.dirty_segments = bad_ranges;
    CHECK(rejects<std::out_of_range>([&] { (void)DynamicBuffer<uint>{storage, short_view}; }));
    DynamicBuffer<uint> buffer{storage, host.upload_view()};
    CHECK(buffer.size() == 2u && host.dirty_range().end_byte == 2u * sizeof(uint));
    HardwareBuffer upload(host.bytes(), storage_usage);
    uint pair[2]{};
    HardwareBuffer readback(sizeof(pair), storage_usage);
    gpu << upload.copyTo(storage, 0u, 0u, buffer.size_in_byte())
        << storage.copyTo(readback, 0u, 0u, buffer.size_in_byte());
    gpu.commit().wait();
    CHECK(readback.copyToData(pair));
    CHECK(pair[0] == 42u);
    host.write(1u, 33u);
    host.write_all(span<const uint>{pair, 1u});
    CHECK(host.dirty_range().end_byte == sizeof(uint));
    host.write(0u, 11u);
    host.resize(0u);
    CHECK(host.dirty_segments().empty());
    return true;
}

[[nodiscard]] bool test_dynamic_buffer_matches_host_bytes(HardwareExecutor &gpu) {
    StoragePrecisionPolicy policy = make_policy(PrecisionPolicy::force_f16);
    auto host = HostDynamicBuffer<DynamicLogicalRecord>::create(policy);
    vector<DynamicLogicalRecord> records = {make_logical_record(0.f), make_logical_record(20.f), make_logical_record(40.f)};
    host.write_all(span<const DynamicLogicalRecord>(records.data(), records.size()));

    HardwareBuffer storage;
    gpu << storage.createDeviceLocal(storage_usage, host.bytes().data(), host.storage_size_bytes(), 1u);
    DynamicBuffer<DynamicLogicalRecord> buffer{storage, host.upload_view()};

    CHECK(buffer.logical_type() == Type::of<DynamicLogicalRecord>());
    CHECK(buffer.resolved_type() == host.layout_plan().resolved_type());
    CHECK(buffer.policy().policy == policy.policy);
    CHECK(buffer.policy().allow_real_in_storage == policy.allow_real_in_storage);
    CHECK(buffer.element_stride() == host.layout_plan().element_size_bytes());
    CHECK(buffer.element_alignment() == host.layout_plan().element_alignment());
    CHECK(buffer.size() == host.element_count());
    CHECK(buffer.size_in_byte() == host.storage_size_bytes());

    auto middle = buffer.view(1u, 1u);
    CHECK(middle.typed().offset() == 1u);
    CHECK(middle.size() == 1u);
    CHECK(middle.size_in_byte() == buffer.element_stride());
    CHECK(middle.offset_in_byte() == buffer.element_stride());

    HardwareBuffer readback(static_cast<uint>(buffer.size_in_byte()), storage_usage);
    gpu << storage.copyTo(readback);
    gpu.commit().wait();
    auto downloaded = HostDynamicBuffer<DynamicLogicalRecord>::create(policy, buffer.size());
    CHECK(readback.copyToData(downloaded.bytes()));
    CHECK(equal_bytes(host.bytes(), downloaded.bytes()));
    for (size_t i = 0; i < records.size(); ++i) {
        CHECK(equal_logical_record(records[i], downloaded.read(i)));
    }
    return true;
}

[[nodiscard]] bool test_typed_dynamic_buffer_view_aos_round_trip(HardwareExecutor &gpu) {
    StoragePrecisionPolicy policy = make_policy(PrecisionPolicy::force_f16);
    vector<DynamicLogicalRecord> initial = {
        make_logical_record(10.f), make_logical_record(30.f), make_logical_record(50.f),
        make_logical_record(70.f), make_logical_record(90.f), make_logical_record(110.f)};
    vector<DynamicLogicalRecord> patch = {make_logical_record(150.f), make_logical_record(170.f)};
    vector<DynamicLogicalRecord> expected = initial;
    expected[2] = patch[0];
    expected[3] = patch[1];
    auto host = HostDynamicBuffer<DynamicLogicalRecord>::create(policy);
    host.write_all(initial);
    HardwareBuffer storage;
    gpu << storage.createDeviceLocal(storage_usage, host.bytes().data(), host.storage_size_bytes(), 1u);
    DynamicBuffer<DynamicLogicalRecord> buffer{storage, policy, initial.size()};
    auto middle = buffer.view(2u, patch.size());
    CHECK(middle.size() == patch.size());

    auto patch_host = HostDynamicBuffer<DynamicLogicalRecord>::create(policy);
    patch_host.write_all(patch);
    CHECK(middle.size_in_byte() == patch_host.storage_size_bytes());
    HardwareBuffer patch_upload(patch_host.bytes(), storage_usage);
    HardwareBuffer full_readback(static_cast<uint>(buffer.size_in_byte()), storage_usage);
    HardwareBuffer slice_readback(static_cast<uint>(middle.size_in_byte()), storage_usage);
    gpu << patch_upload.copyTo(storage, 0u, middle.offset_in_byte(), middle.size_in_byte())
        << storage.copyTo(full_readback)
        << storage.copyTo(slice_readback, middle.offset_in_byte(), 0u, middle.size_in_byte());
    gpu.commit().wait();

    auto downloaded = HostDynamicBuffer<DynamicLogicalRecord>::create(policy, buffer.size());
    auto downloaded_patch = HostDynamicBuffer<DynamicLogicalRecord>::create(policy, middle.size());
    CHECK(full_readback.copyToData(downloaded.bytes()));
    CHECK(slice_readback.copyToData(downloaded_patch.bytes()));
    for (size_t i = 0; i < expected.size(); ++i) CHECK(equal_logical_record(downloaded.read(i), expected[i]));
    for (size_t i = 0; i < patch.size(); ++i) CHECK(equal_logical_record(downloaded_patch.read(i), patch[i]));
    return true;
}

[[nodiscard]] bool test_typed_dynamic_buffer_view_soa_round_trip(HardwareExecutor &gpu) {
    StoragePrecisionPolicy policy = make_policy(PrecisionPolicy::force_f32);
    vector<DynamicResolvedRecord> host_src(6u);
    vector<DynamicResolvedRecord> host_dst(host_src.size());
    for (uint index = 0u; index < host_src.size(); ++index) {
        host_src[index] = make_resolved_record(index + 40u);
    }

    using Codec = DynamicBufferLayoutCodec<DynamicResolvedRecord>;
    constexpr auto layout = DynamicBufferLayout::SOA;
    HostByteBuffer encoded;
    Codec::encode(host_src.data(), host_src.size(), encoded, policy, layout);
    HardwareBuffer storage;
    gpu << storage.createDeviceLocal(storage_usage, encoded.data(), encoded.size(), 1u);
    DynamicBuffer<DynamicResolvedRecord> buffer{storage, policy, host_src.size(), layout};
    CHECK(buffer.layout() == layout);
    CHECK(buffer.size() == host_src.size());
    CHECK(buffer.size_in_byte() == encoded.size());
    CHECK(buffer.policy().policy == policy.policy);
    CHECK(buffer.policy().allow_real_in_storage == policy.allow_real_in_storage);

    HardwareBuffer readback(static_cast<uint>(buffer.size_in_byte()), storage_usage);
    gpu << storage.copyTo(readback);
    gpu.commit().wait();
    HostByteBuffer bytes(buffer.size_in_byte());
    CHECK(readback.copyToData(bytes.bytes_span()));
    CHECK(equal_bytes(encoded.bytes_span(), bytes.bytes_span()));
    Codec::decode(bytes, host_dst.size(), host_dst.data(), policy, layout);
    for (size_t index = 0; index < host_src.size(); ++index) {
        CHECK(equal_resolved_record(host_dst[index], host_src[index]));
    }
    return true;
}

[[nodiscard]] bool test_typed_dynamic_buffer_soa_uses_physical_soa_bytes(HardwareExecutor &gpu) {
    StoragePrecisionPolicy policy = make_policy(PrecisionPolicy::force_f16);
    vector<DynamicPaddedLogicalRecord> host_src(5u);
    vector<DynamicPaddedLogicalRecord> host_dst(host_src.size());
    for (uint index = 0u; index < host_src.size(); ++index) {
        host_src[index] = make_padded_logical_record(index + 1u);
    }

    using Codec = DynamicBufferLayoutCodec<DynamicPaddedLogicalRecord>;
    constexpr auto layout = DynamicBufferLayout::SOA;
    HostByteBuffer encoded;
    Codec::encode(host_src.data(), host_src.size(), encoded, policy, layout);
    HardwareBuffer storage;
    gpu << storage.createDeviceLocal(storage_usage, encoded.data(), encoded.size(), 1u);
    DynamicBuffer<DynamicPaddedLogicalRecord> buffer{storage, policy, host_src.size(), layout};
    CHECK(buffer.layout() == layout);
    CHECK(buffer.size() == host_src.size());
    CHECK(buffer.size_in_byte() == encoded.size());
    CHECK(buffer.policy().policy == policy.policy);
    CHECK(buffer.policy().allow_real_in_storage == policy.allow_real_in_storage);
    CHECK(buffer.size_in_byte() == host_src.size() * (sizeof(uint16_t) + sizeof(float)));
    CHECK(buffer.size_in_byte() < Codec::storage_bytes(host_src.size(), policy, DynamicBufferLayout::AOS));

    HardwareBuffer readback(static_cast<uint>(buffer.size_in_byte()), storage_usage);
    gpu << storage.copyTo(readback);
    gpu.commit().wait();
    HostByteBuffer bytes(buffer.size_in_byte());
    CHECK(readback.copyToData(bytes.bytes_span()));
    CHECK(equal_bytes(encoded.bytes_span(), bytes.bytes_span()));
    Codec::decode(bytes, host_dst.size(), host_dst.data(), policy, layout);
    for (size_t index = 0; index < host_src.size(); ++index) {
        CHECK(equal_padded_logical_record(host_dst[index], host_src[index]));
    }
    return true;
}

using KernelCodec = DynamicBufferLayoutCodec<DynamicKernelLogicalRecord>;

[[nodiscard]] HostByteBuffer encode_kernel_records(uint count, uint first, StoragePrecisionPolicy policy,
                                                    DynamicBufferLayout layout) {
    vector<DynamicKernelLogicalRecord> values(count);
    for (uint i = 0; i < count; ++i) values[i] = make_kernel_logical_record(first + i);
    HostByteBuffer encoded;
    KernelCodec::encode(values.data(), count, encoded, policy, layout);
    return encoded;
}

[[nodiscard]] bool verify_kernel_records(const HostByteBuffer &bytes, uint count, uint first,
                                         StoragePrecisionPolicy policy, DynamicBufferLayout layout) {
    CHECK(bytes.size() == KernelCodec::storage_bytes(count, policy, layout));
    vector<DynamicKernelLogicalRecord> values(count);
    KernelCodec::decode(bytes, count, values.data(), policy, layout);
    for (uint i = 0; i < count; ++i) {
        CHECK(equal_kernel_logical_record(values[i], transform_kernel_logical_record(make_kernel_logical_record(first + i)),
                                          precision_epsilon(policy.policy)));
    }
    return true;
}

template<PrecisionPolicy precision>
[[nodiscard]] bool test_dynamic_buffer_bindless_aos_access(HardwareExecutor &gpu) {
    constexpr uint count = 12u;
    using ResolvedRecord = kernel_record_t<precision>;
    constexpr auto layout = DynamicBufferLayout::AOS;
    constexpr uint first = 0u;
    const auto policy = make_policy(precision);
    const auto input_bytes = encode_kernel_records(count, first, policy, layout);
    HostByteBuffer output_bytes(input_bytes.size());
    HardwareBuffer source(input_bytes.bytes_span(), storage_usage);
    HardwareBuffer destination(static_cast<uint>(output_bytes.size()), storage_usage);
    DynamicBuffer<DynamicKernelLogicalRecord> src{source, policy, count, layout};
    DynamicBuffer<DynamicKernelLogicalRecord> dst{destination, policy, count, layout};

    BindlessArray bindless;
    uint src_slot = bindless.emplace(src);
    uint dst_slot = bindless.emplace(dst);

    Kernel kernel = [&](Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            auto src_view = bindless.byte_buffer_var(src_slot).template aos_view_var<ResolvedRecord>();
            auto dst_view = bindless.byte_buffer_var(dst_slot).template aos_view_var<ResolvedRecord>();
            Var<ResolvedRecord> value = src_view.read(index);
            value.lhs += make_float4(2.f, 4.f, 6.f, 8.f);
            value.rhs -= make_float4(1.f, 3.f, 5.f, 7.f);
            dst_view.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 string{"test_dynamic_buffer_bindless_aos_access_"} + precision_suffix(precision));
    const ComputePipeline<> pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, count); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    CHECK(destination.copyToData(output_bytes.bytes_span()));
    return verify_kernel_records(output_bytes, count, first, policy, layout);
}

template<PrecisionPolicy precision>
[[nodiscard]] bool test_dynamic_buffer_bindless_soa_access(HardwareExecutor &gpu) {
    constexpr uint count = 12u;
    using ResolvedRecord = kernel_record_t<precision>;
    constexpr auto layout = DynamicBufferLayout::SOA;
    constexpr uint first = 20u;
    const auto policy = make_policy(precision);
    const auto input_bytes = encode_kernel_records(count, first, policy, layout);
    HostByteBuffer output_bytes(input_bytes.size());
    HardwareBuffer source(input_bytes.bytes_span(), storage_usage);
    HardwareBuffer destination(static_cast<uint>(output_bytes.size()), storage_usage);
    DynamicBuffer<DynamicKernelLogicalRecord> src{source, policy, count, layout};
    DynamicBuffer<DynamicKernelLogicalRecord> dst{destination, policy, count, layout};

    BindlessArray bindless;
    uint src_slot = bindless.emplace(src);
    uint dst_slot = bindless.emplace(dst);

    Kernel kernel = [&](Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            auto src_view = bindless.byte_buffer_var(src_slot).template soa_view_var<ResolvedRecord>();
            auto dst_view = bindless.byte_buffer_var(dst_slot).template soa_view_var<ResolvedRecord>();
            Var<ResolvedRecord> value = src_view.read(index);
            value.lhs += make_float4(2.f, 4.f, 6.f, 8.f);
            value.rhs -= make_float4(1.f, 3.f, 5.f, 7.f);
            dst_view.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 string{"test_dynamic_buffer_bindless_soa_access_"} + precision_suffix(precision));
    const ComputePipeline<> pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, count); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    CHECK(destination.copyToData(output_bytes.bytes_span()));
    return verify_kernel_records(output_bytes, count, first, policy, layout);
}

template<PrecisionPolicy precision>
[[nodiscard]] bool test_dynamic_buffer_capture_aos_access(HardwareExecutor &gpu) {
    constexpr uint count = 8u;
    using ResolvedRecord = kernel_record_t<precision>;
    constexpr auto layout = DynamicBufferLayout::AOS;
    constexpr uint first = 10u;
    const auto policy = make_policy(precision);
    const auto input_bytes = encode_kernel_records(count, first, policy, layout);
    HostByteBuffer output_bytes(input_bytes.size());
    HardwareBuffer source(input_bytes.bytes_span(), storage_usage);
    HardwareBuffer destination(static_cast<uint>(output_bytes.size()), storage_usage);
    DynamicBuffer<DynamicKernelLogicalRecord> src{source, policy, count, layout};
    DynamicBuffer<DynamicKernelLogicalRecord> dst{destination, policy, count, layout};

    Kernel kernel = [&]() {
        Uint index = dispatch_id();
        $if(index < count) {
            auto src_view = src.aos_view_var<ResolvedRecord>();
            auto dst_view = dst.aos_view_var<ResolvedRecord>();
            Var<ResolvedRecord> value = src_view.read(index);
            value.lhs += make_float4(2.f, 4.f, 6.f, 8.f);
            value.rhs -= make_float4(1.f, 3.f, 5.f, 7.f);
            dst_view.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 string{"test_dynamic_buffer_capture_aos_access_"} + precision_suffix(precision));
    const ComputePipeline<> pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    CHECK(destination.copyToData(output_bytes.bytes_span()));
    return verify_kernel_records(output_bytes, count, first, policy, layout);
}

[[nodiscard]] bool test_dynamic_buffer_capture_direct_resolved_access(HardwareExecutor &gpu) {
    constexpr uint count = 8u;
    StoragePrecisionPolicy policy = make_policy(PrecisionPolicy::force_f32);
    vector<DynamicResolvedRecord> host_src(count);
    vector<DynamicResolvedRecord> host_dst(count);
    for (uint index = 0u; index < count; ++index) {
        host_src[index] = make_resolved_record(index + 90u);
    }
    HardwareBuffer source(host_src, storage_usage);
    HardwareBuffer destination(count, sizeof(DynamicResolvedRecord), storage_usage);
    DynamicBuffer<DynamicResolvedRecord> src{source, policy, count};
    DynamicBuffer<DynamicResolvedRecord> dst{destination, policy, count};

    Kernel kernel = [&]() {
        Uint index = dispatch_id();
        $if(index < count) {
            Var<DynamicResolvedRecord> value = src.read(index);
            value.lhs += make_float4(2.f, 4.f, 6.f, 8.f);
            value.rhs -= make_float4(1.f, 3.f, 5.f, 7.f);
            dst.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 "test_dynamic_buffer_capture_direct_resolved_access");
    const ComputePipeline<> pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    CHECK(destination.copyToData(host_dst));

    for (uint index = 0u; index < count; ++index) {
        CHECK(equal_resolved_record(host_dst[index], transform_resolved_record(host_src[index])));
    }
    return true;
}

template<PrecisionPolicy precision>
[[nodiscard]] bool test_dynamic_buffer_capture_direct_logical_access(HardwareExecutor &gpu) {
    constexpr uint count = 8u;
    constexpr auto layout = DynamicBufferLayout::AOS;
    constexpr uint first = 120u;
    const auto policy = make_policy(precision);
    const auto input_bytes = encode_kernel_records(count, first, policy, layout);
    HostByteBuffer output_bytes(input_bytes.size());
    HardwareBuffer source(input_bytes.bytes_span(), storage_usage);
    HardwareBuffer destination(static_cast<uint>(output_bytes.size()), storage_usage);
    DynamicBuffer<DynamicKernelLogicalRecord> src{source, policy, count, layout};
    DynamicBuffer<DynamicKernelLogicalRecord> dst{destination, policy, count, layout};

    StoragePrecisionPolicy previous_policy = global_storage_policy();
    set_global_storage_policy(policy);

    Kernel kernel = [&]() {
        Uint index = dispatch_id();
        $if(index < count) {
            Var<DynamicKernelLogicalRecord> value = src.read(index);
            value.lhs[0] = value.lhs[0] + real{2.0f};
            value.lhs[1] = value.lhs[1] + real{4.0f};
            value.lhs[2] = value.lhs[2] + real{6.0f};
            value.lhs[3] = value.lhs[3] + real{8.0f};
            value.rhs[0] = value.rhs[0] - real{1.0f};
            value.rhs[1] = value.rhs[1] - real{3.0f};
            value.rhs[2] = value.rhs[2] - real{5.0f};
            value.rhs[3] = value.rhs[3] - real{7.0f};
            dst.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 string{"test_dynamic_buffer_capture_direct_logical_access_"} + precision_suffix(precision));
    const ComputePipeline<> pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    set_global_storage_policy(previous_policy);
    CHECK(destination.copyToData(output_bytes.bytes_span()));
    return verify_kernel_records(output_bytes, count, first, policy, layout);
}

template<PrecisionPolicy precision>
[[nodiscard]] bool test_dynamic_buffer_param_aos_access(HardwareExecutor &gpu) {
    constexpr uint count = 8u;
    using ResolvedRecord = kernel_record_t<precision>;
    constexpr auto layout = DynamicBufferLayout::AOS;
    constexpr uint first = 30u;
    const auto policy = make_policy(precision);
    const auto input_bytes = encode_kernel_records(count, first, policy, layout);
    HostByteBuffer output_bytes(input_bytes.size());
    HardwareBuffer source(input_bytes.bytes_span(), storage_usage);
    HardwareBuffer destination(static_cast<uint>(output_bytes.size()), storage_usage);
    CHECK(input_bytes.size() == count * sizeof(ResolvedRecord));

    Kernel kernel = [&](BufferVar<ResolvedRecord> input, BufferVar<ResolvedRecord> output, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Var<ResolvedRecord> value = input.read(index);
            value.lhs += make_float4(2.f, 4.f, 6.f, 8.f);
            value.rhs -= make_float4(1.f, 3.f, 5.f, 7.f);
            output.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 string{"test_dynamic_buffer_param_aos_access_"} + precision_suffix(precision));
    const ComputePipeline<> pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count, source, destination, count); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    CHECK(destination.copyToData(output_bytes.bytes_span()));
    return verify_kernel_records(output_bytes, count, first, policy, layout);
}

template<PrecisionPolicy precision>
[[nodiscard]] bool test_dynamic_buffer_param_aos_logical_access(HardwareExecutor &gpu) {
    constexpr uint count = 8u;
    constexpr auto layout = DynamicBufferLayout::AOS;
    constexpr uint first = 60u;
    const auto policy = make_policy(precision);
    const auto input_bytes = encode_kernel_records(count, first, policy, layout);
    HostByteBuffer output_bytes(input_bytes.size());
    HardwareBuffer source(input_bytes.bytes_span(), storage_usage);
    HardwareBuffer destination(static_cast<uint>(output_bytes.size()), storage_usage);
    DynamicBuffer<DynamicKernelLogicalRecord> src{source, policy, count, layout};
    DynamicBuffer<DynamicKernelLogicalRecord> dst{destination, policy, count, layout};

    StoragePrecisionPolicy previous_policy = global_storage_policy();
    set_global_storage_policy(policy);

    Kernel kernel = [&](BufferVar<DynamicKernelLogicalRecord> input, BufferVar<DynamicKernelLogicalRecord> output, Uint n) {
        Uint index = dispatch_id();
        $if(index < n) {
            Var<DynamicKernelLogicalRecord> value = input.read(index);
            value.lhs[0] = value.lhs[0] + real{2.0f};
            value.lhs[1] = value.lhs[1] + real{4.0f};
            value.lhs[2] = value.lhs[2] + real{6.0f};
            value.lhs[3] = value.lhs[3] + real{8.0f};
            value.rhs[0] = value.rhs[0] - real{1.0f};
            value.rhs[1] = value.rhs[1] - real{3.0f};
            value.rhs[2] = value.rhs[2] - real{5.0f};
            value.rhs[3] = value.rhs[3] - real{7.0f};
            output.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 string{"test_dynamic_buffer_param_aos_logical_access_"} + precision_suffix(precision));
    const ComputePipeline<> pipeline(shader.variant().compute);
    const auto other = make_policy(precision == PrecisionPolicy::force_f16
                                       ? PrecisionPolicy::force_f32
                                       : PrecisionPolicy::force_f16);
    HardwareBuffer other_storage(static_cast<uint>(KernelCodec::storage_bytes(count, other, layout)), storage_usage);
    DynamicBuffer<DynamicKernelLogicalRecord> mismatched{other_storage, other, count};
    const bool rejected = rejects<std::invalid_argument>([&] {
        (void)shader.encode(count, src, mismatched, count);
    });
    for (const auto args = shader.encode(count, src, dst, count); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    set_global_storage_policy(previous_policy);
    CHECK(rejected);
    CHECK(destination.copyToData(output_bytes.bytes_span()));
    return verify_kernel_records(output_bytes, count, first, policy, layout);
}

template<PrecisionPolicy precision>
[[nodiscard]] bool test_dynamic_buffer_capture_soa_access(HardwareExecutor &gpu) {
    constexpr uint count = 8u;
    using ResolvedRecord = kernel_record_t<precision>;
    constexpr auto layout = DynamicBufferLayout::SOA;
    constexpr uint first = 20u;
    const auto policy = make_policy(precision);
    const auto input_bytes = encode_kernel_records(count, first, policy, layout);
    HostByteBuffer output_bytes(input_bytes.size());
    // Capacity deliberately exceeds the active count. Column offsets use the latter.
    HardwareBuffer source(static_cast<uint>(KernelCodec::storage_bytes(count + 3u, policy, layout)), storage_usage);
    HardwareBuffer destination(static_cast<uint>(KernelCodec::storage_bytes(count + 5u, policy, layout)), storage_usage);
    CHECK(source.copyFromData(input_bytes.data(), input_bytes.size()));
    DynamicBuffer<DynamicKernelLogicalRecord> src{source, policy, count, layout};
    DynamicBuffer<DynamicKernelLogicalRecord> dst{destination, policy, count, layout};

    Kernel kernel = [&]() {
        Uint index = dispatch_id();
        $if(index < count) {
            auto src_view = src.soa_view_var<ResolvedRecord>();
            auto dst_view = dst.soa_view_var<ResolvedRecord>();
            Var<ResolvedRecord> value = src_view.read(index);
            value.lhs += make_float4(2.f, 4.f, 6.f, 8.f);
            value.rhs -= make_float4(1.f, 3.f, 5.f, 7.f);
            dst_view.write(index, value);
        };
    };

    auto shader = compile_kernel(kernel, ComputePipeline<>::capabilities(),
                                 string{"test_dynamic_buffer_capture_soa_access_"} + precision_suffix(precision));
    const ComputePipeline<> pipeline(shader.variant().compute);
    for (const auto args = shader.encode(count); const auto &part : args.parts) {
        gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                                 args.arguments, args.address_offset, args.pointers);
    }
    gpu.commit().wait();
    CHECK(destination.copyToData(output_bytes.bytes_span()));
    return verify_kernel_records(output_bytes, count, first, policy, layout);
}

[[nodiscard]] bool test_dynamic_buffer_async_upload_round_trip(HardwareExecutor &gpu) {
    constexpr uint count = 5u;
    StoragePrecisionPolicy policy = make_policy(PrecisionPolicy::force_f32);
    vector<DynamicResolvedRecord> host_src(count);
    vector<DynamicResolvedRecord> host_dst(count);
    for (uint index = 0u; index < count; ++index) {
        host_src[index] = make_resolved_record(index + 30u);
    }

    HardwareBuffer storage;
    gpu << storage.createDeviceLocal(storage_usage, host_src.data(), count, sizeof(DynamicResolvedRecord));
    DynamicBuffer<DynamicResolvedRecord> buffer{storage, policy, count};
    HardwareBuffer readback(count, sizeof(DynamicResolvedRecord), storage_usage);
    gpu << storage.copyTo(readback);
    gpu.commit().wait();
    CHECK(readback.copyToData(host_dst));

    CHECK(buffer.size() == count);
    CHECK(buffer.size_in_byte() == host_src.size() * sizeof(DynamicResolvedRecord));
    for (uint index = 0u; index < count; ++index) {
        CHECK(equal_resolved_record(host_dst[index], host_src[index]));
    }
    return true;
}

[[nodiscard]] bool test_dynamic_buffer_direct_host_sync(HardwareExecutor &gpu) {
    StoragePrecisionPolicy policy = make_policy(PrecisionPolicy::force_f16);
    auto host = HostDynamicBuffer<DynamicLogicalRecord>::create(policy, 3u);
    vector<DynamicLogicalRecord> records = {make_logical_record(5.f), make_logical_record(25.f), make_logical_record(45.f)};
    host.write_all(span<const DynamicLogicalRecord>(records.data(), records.size()));

    HardwareBuffer storage;
    gpu << storage.createDeviceLocal(storage_usage, host.bytes().data(), host.storage_size_bytes(), 1u);
    DynamicBuffer<DynamicLogicalRecord> buffer{storage, host.upload_view()};
    gpu.commit().wait();
    host.clear_dirty();

    auto roughness_path = make_typed_field_path<FieldMemberStep<0u>, FieldMemberStep<0u>>();
    auto extra_path = make_typed_field_path<FieldMemberStep<3u>>();
    host.patch(0u, roughness_path, real{13.5f});
    host.patch(2u, extra_path, 207.25f);
    const auto changed = host.upload_view();
    CHECK(changed.dirty_segments.size() == 2u);
    size_t dirty_bytes = 0u;
    for (const auto &segment : changed.dirty_segments) {
        HardwareBuffer patch(changed.bytes.subspan(segment.begin_byte, segment.size()), storage_usage);
        gpu << patch.copyTo(storage, 0u, segment.begin_byte, segment.size());
        dirty_bytes += segment.size();
    }
    CHECK(dirty_bytes < changed.bytes.size());
    gpu.commit().wait();
    host.clear_dirty();
    CHECK(host.dirty_segments().empty());
    CHECK(!host.dirty_range().dirty);

    vector<std::byte> downloaded(buffer.size_in_byte());
    HardwareBuffer readback(static_cast<uint>(buffer.size_in_byte()), storage_usage);
    gpu << storage.copyTo(readback);
    gpu.commit().wait();
    CHECK(readback.copyToData(downloaded));
    CHECK(equal_bytes(host.bytes(), downloaded));
    return true;
}

}// namespace

int main() {
    HardwareExecutor gpu;

    bool passed = true;
    passed = test_dynamic_buffer_bounds(gpu) && passed;
    passed = test_dynamic_buffer_sync_guards(gpu) && passed;
    passed = test_dynamic_buffer_matches_host_bytes(gpu) && passed;
    passed = test_typed_dynamic_buffer_view_aos_round_trip(gpu) && passed;
    passed = test_typed_dynamic_buffer_view_soa_round_trip(gpu) && passed;
    passed = test_typed_dynamic_buffer_soa_uses_physical_soa_bytes(gpu) && passed;
    passed = test_dynamic_buffer_capture_direct_resolved_access(gpu) && passed;
    const auto check_precision = [&]<PrecisionPolicy precision>() {
        passed = test_dynamic_buffer_param_aos_access<precision>(gpu) && passed;
        passed = test_dynamic_buffer_param_aos_logical_access<precision>(gpu) && passed;
        passed = test_dynamic_buffer_capture_aos_access<precision>(gpu) && passed;
        passed = test_dynamic_buffer_capture_direct_logical_access<precision>(gpu) && passed;
        passed = test_dynamic_buffer_capture_soa_access<precision>(gpu) && passed;
        passed = test_dynamic_buffer_bindless_aos_access<precision>(gpu) && passed;
        passed = test_dynamic_buffer_bindless_soa_access<precision>(gpu) && passed;
    };
    check_precision.operator()<PrecisionPolicy::force_f16>();
    check_precision.operator()<PrecisionPolicy::force_f32>();
    passed = test_dynamic_buffer_async_upload_round_trip(gpu) && passed;
    passed = test_dynamic_buffer_direct_host_sync(gpu) && passed;

    if (!passed) {
        std::cerr << "dynamic buffer test failed" << std::endl;
        return EXIT_FAILURE;
    }
    std::cout << "dynamic buffer test passed" << std::endl;
    return EXIT_SUCCESS;
}
