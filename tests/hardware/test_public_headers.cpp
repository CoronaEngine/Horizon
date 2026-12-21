// Include the public header twice to check its include guard.
#include "Horizon.h"
#include "Horizon.h"

#include <array>
#include <bit>
#include <type_traits>

static_assert(requires(const HardwareExecutor::DeviceMemoryStats& stats) {
    { HardwareExecutor::deviceMemoryStats() } -> std::same_as<HardwareExecutor::DeviceMemoryStats>;
    { stats.unusedBytes() } -> std::same_as<uint64_t>;
    { stats.driver.has_value() } -> std::same_as<bool>;
    { stats.driver->usageBytes } -> std::same_as<const uint64_t&>;
    { stats.driver->budgetBytes } -> std::same_as<const uint64_t&>;
    { HardwareBuffer::deviceLocal(1, 4, HardwareBuffer::Usage::StorageBuffer) } -> std::same_as<HardwareBuffer>;
});

static_assert(requires(const HardwareBuffer& buffer, const HardwareImage& image, const HardwareDisplayer& display) {
    { buffer.copyTo(buffer) } -> std::same_as<HardwareExecutor::Command>;
    { buffer.copyTo(image) } -> std::same_as<HardwareExecutor::Command>;
    { image.copyTo(image) } -> std::same_as<HardwareExecutor::Command>;
    { image.copyTo(buffer) } -> std::same_as<HardwareExecutor::Command>;
    { image.copyFrom(nullptr) } -> std::same_as<HardwareExecutor::Command>;
    { display(image) } -> std::same_as<HardwareExecutor::Command>;
});

template<class T>
concept ExposesResourceID = requires(const T& value) { value.getBufferID(); } ||
                           requires(const T& value) { value.getImageID(); } ||
                           requires(const T& value) { value.getExecutorID(); } ||
                           requires(const T& value) { value.getDisplayerID(); };
static_assert(!ExposesResourceID<HardwareBuffer> && !ExposesResourceID<HardwareImage> &&
              !ExposesResourceID<HardwareExecutor> && !ExposesResourceID<HardwareDisplayer>);
static_assert(std::copyable<HardwareBuffer> && std::is_nothrow_move_constructible_v<HardwareBuffer> &&
              std::is_nothrow_move_assignable_v<HardwareBuffer>);
using Descriptor = HardwareExecutor::Descriptor;
static_assert(std::copyable<Descriptor> && !std::default_initializable<Descriptor> &&
              std::is_nothrow_move_constructible_v<Descriptor> && !std::convertible_to<Descriptor, uint32_t>);
using DescriptorUse = Descriptor::Use;
static_assert(std::same_as<std::underlying_type_t<DescriptorUse>, uint8_t>);
static_assert(DescriptorUse::Read != DescriptorUse::Write && DescriptorUse::Read != DescriptorUse::ReadWrite &&
              DescriptorUse::Read != DescriptorUse::Sampled && DescriptorUse::Write != DescriptorUse::ReadWrite &&
              DescriptorUse::Write != DescriptorUse::Sampled && DescriptorUse::ReadWrite != DescriptorUse::Sampled);
static_assert(requires(const HardwareBuffer& buffer, const HardwareImage& image) {
    { buffer.storeReadDescriptor() } -> std::same_as<Descriptor>;
    { buffer.storeWriteDescriptor() } -> std::same_as<Descriptor>;
    { buffer.storeReadWriteDescriptor() } -> std::same_as<Descriptor>;
    { image.storeSampledDescriptor() } -> std::same_as<Descriptor>;
    { image.storeReadDescriptor() } -> std::same_as<Descriptor>;
    { image.storeWriteDescriptor() } -> std::same_as<Descriptor>;
    { image.storeReadWriteDescriptor() } -> std::same_as<Descriptor>;
});
template<class T>
concept ExposesExternalMemory = requires { typename T::ExternalHandle; } ||
                                requires { typename T::VulkanImportInfo; } ||
                                requires(T& buffer) { buffer.exportBufferMemory(); } ||
                                requires(T& buffer) { buffer.acquireFromExternal(); } ||
                                requires(T& buffer) { buffer.releaseToExternal(); };
static_assert(!ExposesExternalMemory<HardwareBuffer>);
static_assert(std::is_constructible_v<HardwareBuffer, const uint16_t(&)[3], HardwareBuffer::Usage>);
static_assert(!std::is_constructible_v<HardwareBuffer, std::vector<bool>, HardwareBuffer::Usage>);
static_assert(!std::is_constructible_v<HardwareBuffer, std::vector<std::string>, HardwareBuffer::Usage>);
static_assert(std::copyable<HardwareImage> && std::is_nothrow_move_constructible_v<HardwareImage> &&
              std::is_nothrow_move_assignable_v<HardwareImage>);
static_assert(std::is_aggregate_v<HardwareImage::CreateInfo>);
constexpr HardwareImage::CreateInfo imageDefaults{};
static_assert(imageDefaults.width == 0 && imageDefaults.height == 0 &&
              imageDefaults.format == HardwareImage::Format::RGBA8_SRGB && imageDefaults.usage == HardwareImage::Usage::SampledImage &&
              imageDefaults.arrayLayers == 1 && imageDefaults.mipLevels == 1 && !imageDefaults.cube && !imageDefaults.linearFiltering);

template<class T>
concept MoveOnlyHandle = std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T> &&
                         !std::is_copy_constructible_v<T> && !std::is_copy_assignable_v<T>;
static_assert(MoveOnlyHandle<HardwareExecutor> && MoveOnlyHandle<HardwareDisplayer>);
static_assert(std::copyable<HardwareExecutor::Command> && !std::default_initializable<HardwareExecutor::Command> &&
              !std::is_constructible_v<bool, HardwareExecutor::Command>);
static_assert(MoveOnlyHandle<ComputePipeline<>> && MoveOnlyHandle<RasterPipeline<>>);

template<class Shader>
concept RawPipelineInput = std::is_constructible_v<ComputePipeline<>, const Shader&> ||
                           std::is_constructible_v<RasterPipeline<>, const Shader&, const Shader&>;
static_assert(!RawPipelineInput<std::string>);
static_assert(!RawPipelineInput<std::vector<uint32_t>>);

template<class R>
concept CanReadBackInto = requires(const HardwareBuffer& buffer, R&& output) {
    { buffer.copyToData(std::forward<R>(output)) } -> std::same_as<bool>;
};
static_assert(CanReadBackInto<std::vector<uint16_t>&> && CanReadBackInto<std::span<std::byte>> &&
              CanReadBackInto<uint32_t(&)[4]>);
static_assert(!CanReadBackInto<std::span<const uint16_t>> && !CanReadBackInto<std::span<volatile uint16_t>> &&
              !CanReadBackInto<std::vector<std::string>&> && !CanReadBackInto<std::vector<bool>&> &&
              !CanReadBackInto<std::vector<uint16_t>>);

using Raster = RasterPipeline<>;

static_assert(std::bit_cast<std::array<uint32_t, 4>>(Raster::IndirectPacket{1, 2, 3, 4}) ==
              std::array<uint32_t, 4>{1, 2, 3, 4});
static_assert(std::bit_cast<std::array<uint32_t, 5>>(Raster::IndexedIndirectPacket{1, 2, 3, -4, 5}) ==
              std::array<uint32_t, 5>{1, 2, 3, uint32_t(-4), 5});
static_assert(requires(const Raster& pipeline, const Raster::IndirectDrawInfo& info) {
    { pipeline.drawIndexed(info.draw) } -> std::same_as<HardwareExecutor::Command>;
    { pipeline.drawIndirect(info) } -> std::same_as<HardwareExecutor::Command>;
    { pipeline.drawIndexedIndirect(info) } -> std::same_as<HardwareExecutor::Command>;
});
static_assert(std::constructible_from<ComputePipeline<>, ComputePipeline<>::RuntimeShader>);
static_assert(std::constructible_from<Raster, Raster::RuntimeShader>);
static_assert(std::constructible_from<RayTracePipeline<>, RayTracePipeline<>::RuntimeShader>);

template<class T>
concept CanEnqueue = requires(HardwareExecutor& executor, T&& value) { executor << std::forward<T>(value); };
static_assert(!CanEnqueue<Descriptor>);
static_assert(!CanEnqueue<HardwareExecutor&> && !CanEnqueue<ComputePipeline<>&> &&
              !CanEnqueue<RasterPipeline<>&> && !CanEnqueue<HardwareDisplayer&>);
static_assert(std::same_as<decltype(&HardwareExecutor::operator<<), HardwareExecutor& (HardwareExecutor::*)(HardwareExecutor::Command)>);
static_assert(std::same_as<decltype(&HardwareExecutor::wait), HardwareExecutor& (HardwareExecutor::*)(HardwareExecutor*)>);
static_assert(requires(HardwareExecutor& a, HardwareExecutor& b, const HardwareExecutor::Command& saved, ComputePipeline<>& pipeline) {
    { pipeline.dispatch(ktm::uvec3(1), {}) } -> std::same_as<HardwareExecutor::Command>;
    { a.commit().wait() } -> std::same_as<HardwareExecutor&>;
    { b.wait(&a) << saved << pipeline.dispatch(ktm::uvec3(1), {}) } -> std::same_as<HardwareExecutor&>;
});
