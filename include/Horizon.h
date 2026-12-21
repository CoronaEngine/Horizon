#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef HORIZON_ENABLE_HELICON
#include <source_location>
#include "Codegen/ComputePipelineObject.h"
#include "Codegen/CustomLibrary.h"
#include "Codegen/RasterPipelineObject.h"
#include "Codegen/VariateProxy.h"
#include "Compiler/ShaderCodeCompiler.h"
#endif
#include <ktm/ktm.h>

struct HardwareBuffer;
struct HardwareImage;

// Descriptor layout shared by runtime SPIR-V compute, raster and ray shaders.
// Sets [0, tableCount) are arrays at tableBinding. The optional parameter set
// contains a uniform buffer and/or a scene. Slot zero is a valid array index.
struct RuntimeShaderLayout {
    static constexpr uint32_t sampledImageSet = 0;  // Combined image and sampler
    static constexpr uint32_t storageBufferSet = 1;
    static constexpr uint32_t storageImageSet = 2;
    static constexpr uint32_t tableBinding = 0;
    static constexpr uint32_t tableCount = 3;
    static constexpr uint32_t parameterSet = tableCount;
    static constexpr uint32_t uniformBinding = 0;
    static constexpr uint32_t sceneBinding = 1;

    // A narrow descriptor patch reserves the upper byte for client tags.
    // UINT32_MAX is never a valid patched value, even with all tag bits set.
    static constexpr uint32_t indexBits = 24;
    static constexpr uint32_t indexMask = (1u << indexBits) - 1u;
};

struct HardwareExecutor
{
public:
    // Main device, device-local heaps only (including shared memory on UMA).
    // Block and allocation counters cover all Horizon resources, including
    // cached and retiring allocations. Concurrent changes can skew a sample.
    struct DeviceMemoryStats {
        uint64_t heapBytes{};
        uint64_t blockBytes{}, allocationBytes{};
        uint64_t blockCount{}, allocationCount{};
        [[nodiscard]] uint64_t unusedBytes() const {
            return blockBytes > allocationBytes ? blockBytes - allocationBytes : 0;
        }

        // Optional driver estimates for the process. Includes allocations
        // outside Horizon and must not be added to the allocator counters.
        struct DriverBudget {
            uint64_t usageBytes{}, budgetBytes{};
        };
        std::optional<DriverBudget> driver;
    };
    [[nodiscard]] static DeviceMemoryStats deviceMemoryStats();

    class TimestampPool;

    // Copying a command retains its captured resources and parameters for later enqueue.
    class Command
    {
        friend struct HardwareExecutor;
        friend class TimestampPool;
        friend struct HardwareBuffer;
        friend struct HardwareImage;
        friend struct HardwareDisplayer;
        template<class> friend struct ComputePipeline;
        template<class, class> friend struct RasterPipeline;
#ifdef HORIZON_ENABLE_HELICON
        template<class, class> friend struct HeliconRasterPipeline;
#endif
        template<class...> friend struct RayTracePipeline;

        struct Impl;
        explicit Command(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
        std::shared_ptr<Impl> impl_;
    };

    // Main-device compute timestamps. Write each index once, starting at zero
    // (which resets the pool). Complete the submission before reading or reusing it.
    class TimestampPool
    {
    public:
        explicit TimestampPool(uint32_t capacity);
        [[nodiscard]] bool supported() const { return bool(state_); }
        [[nodiscard]] Command write(uint32_t index) const;
        // Nonblocking read of the first ticks.size() timestamps. Elapsed nanoseconds
        // are ((end - begin) & validMask()) * periodNs().
        [[nodiscard]] bool read(std::span<uint64_t> ticks) const;
        [[nodiscard]] double periodNs() const;
        [[nodiscard]] uint64_t validMask() const;

    private:
        struct State;
        struct Marker;
        std::shared_ptr<State> state_;
    };

    // Retains a bound resource and its intended use.
    class Descriptor
    {
    public:
        // Read, Write and ReadWrite use storage descriptors. Sampled reads an image through a sampler.
        enum class Use : uint8_t { Read, Write, ReadWrite, Sampled };

        // A host snapshot of address records for runtime shaders. The first
        // dispatch uploads the records. Each dispatch tracks all referenced
        // buffers with the access specified by their descriptors.
        struct BufferPatch;
        [[nodiscard]] static Descriptor bufferTable(std::vector<std::byte> records, std::vector<BufferPatch> patches);

    private:
        friend struct HardwareBuffer;
        friend struct HardwareImage;
        friend struct PipelineBinding;
        friend struct BindingSnapshot;

        struct Impl;
        explicit Descriptor(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}
        std::shared_ptr<const Impl> impl_;
    };

    HardwareExecutor();
    HardwareExecutor(HardwareExecutor&& other) noexcept;
    ~HardwareExecutor();

    HardwareExecutor& operator=(HardwareExecutor&& other) noexcept;

    HardwareExecutor& operator<<(Command command);
    HardwareExecutor& commit();

    // Null or self waits for this executor's submitted work. Queued commands stay queued.
    // Another executor's latest successful submission becomes a dependency of the next commit.
    HardwareExecutor& wait(HardwareExecutor* other = nullptr);

private:
    friend struct HardwareBackendAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct HardwareExecutor::Descriptor::BufferPatch
{
    Descriptor buffer;
    uint32_t offset; // Byte offset of the 64-bit address in the table.
};

// ================= 对外封装：HardwareBuffer =================
struct HardwareBuffer
{
public:
    // Allocated StorageBuffer resources also support vertex and index input,
    // and acceleration structure build input when the device supports it.
    enum class Usage : uint32_t {
        VertexBuffer = 1, IndexBuffer = 2, UniformBuffer = 4, StorageBuffer = 8, RasterIndirect = 16,
    };

    friend bool operator==(const HardwareBuffer&, const HardwareBuffer&) = default;
    // Unmapped storage. The allocator chooses between suballocation and dedicated memory.
    [[nodiscard]] static HardwareBuffer deviceLocal(uint32_t count, uint32_t stride, Usage usage);
    // Private, mapped transfer buffers. Upload snapshots data before returning.
    // Wait for the GPU copy before calling copyToData on a readback buffer.
    // Both require a nonzero byte count and cannot be bound to shaders.
    [[nodiscard]] static HardwareBuffer upload(uint32_t bytes, const void* data);
    [[nodiscard]] static HardwareBuffer readback(uint32_t bytes);
    HardwareBuffer() = default;
    HardwareBuffer(uint32_t bufferSize, uint32_t elementSize, Usage usage, const void* data = nullptr, bool useDedicated = true);

    HardwareBuffer(uint32_t size, Usage usage, const void* data = nullptr, bool useDedicated = true)
        : HardwareBuffer(1, size, usage, data, useDedicated)
    {
    }

    template <class R>
        requires std::ranges::contiguous_range<const R> && std::ranges::sized_range<const R> &&
                 std::is_trivially_copyable_v<std::ranges::range_value_t<const R>>
    HardwareBuffer(const R& input, Usage usage, bool useDedicated = true)
        : HardwareBuffer(std::ranges::size(input), sizeof(std::ranges::range_value_t<const R>),
                         usage, std::ranges::data(input), useDedicated)
    {
    }

    // Replace this buffer and return its upload command. The command retains the staged data and destination.
    [[nodiscard]] HardwareExecutor::Command createDeviceLocal(Usage usage, const void* data,
                                                              size_t elementCount, size_t elementSize);

    explicit operator bool() const;

    [[nodiscard]] HardwareExecutor::Descriptor storeReadDescriptor() const;
    [[nodiscard]] HardwareExecutor::Descriptor storeWriteDescriptor() const;
    [[nodiscard]] HardwareExecutor::Descriptor storeReadWriteDescriptor() const;

    // Byte ranges. Omitting size uses the remaining source bytes. An explicit zero does nothing.
    [[nodiscard]] HardwareExecutor::Command fill(uint8_t value, uint64_t offset = 0, uint64_t size = UINT64_MAX) const;
    [[nodiscard]] HardwareExecutor::Command copyTo(const HardwareBuffer& dst, uint64_t srcOffset = 0,
                                                   uint64_t dstOffset = 0, uint64_t size = UINT64_MAX) const;
    [[nodiscard]] HardwareExecutor::Command copyTo(const HardwareImage& dst, uint64_t bufferOffset = 0,
                                                   uint32_t imageLayer = 0, uint32_t imageMip = 0) const;

    // CPU 映射内存操作（非 GPU 命令）
    bool copyFromData(const void* inputData, uint64_t size) const;
    bool copyToData(void* outputData, uint64_t size) const;

    template <std::ranges::contiguous_range R>
        requires std::ranges::sized_range<R> && std::ranges::borrowed_range<R> &&
                 std::is_trivially_copyable_v<std::ranges::range_value_t<R>> &&
                 std::same_as<std::ranges::range_reference_t<R>, std::ranges::range_value_t<R>&>
    bool copyToData(R&& output) const
    {
        const auto destination = std::span{output};
        return copyToData(destination.data(), destination.size_bytes());
    }

    [[nodiscard]] void* getMappedData() const;
    // Make CPU writes through getMappedData() visible to subsequent GPU work.
    void flushMapped() const;
    [[nodiscard]] uint64_t getElementSize() const;
    [[nodiscard]] uint64_t getElementCount() const;

private:
    static HardwareBuffer parameterUpload(uint32_t bytes);
    friend struct BindingSnapshot;
    struct Impl;
    std::shared_ptr<Impl> impl_;
    friend struct ResourceManager;
    friend class HardwareExecutor::Command;
};

// ================= 对外封装：HardwareImage =================
struct HardwareImage
{
public:
    enum class Format : uint32_t {
        RGBA8_UINT, RGBA8_SINT, RGBA8_SRGB,
        RGBA16_UINT, RGBA16_SINT, RGBA16_FLOAT,
        RGBA32_UINT, RGBA32_SINT, RGBA32_FLOAT, RG32_FLOAT,
        D16_UNORM, D32_FLOAT,
        BC1_RGB_UNORM, BC1_RGB_SRGB,
        BC2_RGBA_UNORM, BC2_RGBA_SRGB,
        BC3_RGBA_UNORM, BC3_RGBA_SRGB,
        BC4_R_UNORM, BC4_R_SNORM,
        BC5_RG_UNORM, BC5_RG_SNORM,
        ASTC_4x4_UNORM, ASTC_4x4_SRGB,
        RGBA8_UNORM, R32_FLOAT,
        BC7_UNORM, BC7_SRGB, BGRA8_SRGB,
        R8_UINT, RG8_UINT, R8_UNORM, RG8_UNORM, RGBA8_SNORM,
        R16_UINT, RG16_UINT, R16_UNORM, RG16_UNORM, RGBA16_UNORM,
        R32_UINT, RG32_UINT, R16_FLOAT, RG16_FLOAT, RGB10A2_UNORM, R11G11B10_FLOAT,
    };

    // Runtime shaders can bind multiple sampler choices to the same image view.
    enum class Sampler : uint32_t { ImageDefault, PointClamp, LinearClamp };

    // SampledImage and SampledStorageImage include color attachment usage
    // for uncompressed 2D color targets. Use DepthImage for depth attachments.
    enum class Usage : uint32_t {
        SampledImage = 1, StorageImage = 2, DepthImage = 3, SampledStorageImage = 4,
    };

    struct CreateInfo {
        uint32_t width{}, height{};
        Format format = Format::RGBA8_SRGB;
        Usage usage = Usage::SampledImage;
        int arrayLayers{1}, mipLevels{1};
        bool cube{}, linearFiltering{}; // Linear filtering covers min/mag/mip with supported anisotropy.
        uint32_t depth{}; // Zero selects 2D. Nonzero selects a 3D volume with a single array layer.
        bool mirroredRepeat{}; // Mirror U/V/W at texture boundaries, including filtered edge taps.
    };

    // Checks 2D format support including transfers, attachments and optional linear sampling.
    [[nodiscard]] static bool supportsFormat(Format format, Usage usage = Usage::SampledImage, bool linearFiltering = false);

    HardwareImage() = default;
    HardwareImage(uint32_t width, uint32_t height, Format format, Usage usage = Usage::SampledImage, int arrayLayers = 1);
    HardwareImage(const CreateInfo& createInfo);

    // image[layer][mip] for arrays, image[mip] for a single layer or 3D volume.
    HardwareImage operator[](const uint32_t index);
    // Effective properties of this view. A selected layer or mip has its own extent and range.
    [[nodiscard]] CreateInfo viewInfo() const;
    // Bytes copied for one layer of the given mip, including all depth slices of a volume.
    [[nodiscard]] uint32_t transferByteSize(uint32_t mip = 0) const;
    explicit operator bool() const;

    [[nodiscard]] HardwareExecutor::Descriptor storeReadDescriptor() const;
    [[nodiscard]] HardwareExecutor::Descriptor storeWriteDescriptor() const;
    [[nodiscard]] HardwareExecutor::Descriptor storeReadWriteDescriptor() const;
    [[nodiscard]] HardwareExecutor::Descriptor storeSampledDescriptor() const;

    /// Set the clear color used by the RasterPipeline render pass (LOAD_OP_CLEAR).
    /// Default is (0, 0, 0, 1).  For transparent render targets, use (0, 0, 0, 0).
    void setClearColor(float r, float g, float b, float a);

    // Bitwise copy between identical formats or uncompressed color formats of equal pixel size.
    [[nodiscard]] HardwareExecutor::Command copyTo(const HardwareImage& dst, uint32_t srcLayer = 0,
                                                   uint32_t dstLayer = 0, uint32_t srcMip = 0, uint32_t dstMip = 0) const;
    [[nodiscard]] HardwareExecutor::Command copyTo(const HardwareBuffer& dst, uint32_t imageLayer = 0,
                                                   uint32_t imageMip = 0, uint64_t bufferOffset = 0) const;
    [[nodiscard]] HardwareExecutor::Command copyFrom(const void* inputData, uint32_t imageLayer = 0,
                                                     uint32_t imageMip = 0) const;

private:
    friend struct ResourceManager;
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

struct HardwareDisplayer
{
public:
    // Prefer the render device when it can present to the surface.
    explicit HardwareDisplayer(void* surface = nullptr);
    // A count of zero selects the platform default. The surface may restrict
    // both the requested image count and the available presentation modes.
    HardwareDisplayer(void* surface, uint32_t imageCount, bool vsync);
    // Format of the swapchain on the selected presentation device.
    uint32_t vulkanSurfaceFormat() const;
    // True after an accepted present. A skipped attempt or preparing a new
    // swapchain clears this even when the extent and format stay the same.
    [[nodiscard]] bool hasPresentedFrame() const;
    HardwareDisplayer(HardwareDisplayer&&) noexcept = default;
    HardwareDisplayer& operator=(HardwareDisplayer&&) noexcept = default;

    // Each execution presents the current contents of the captured image. The native window must remain valid.
    [[nodiscard]] HardwareExecutor::Command operator()(const HardwareImage& image) const;

private:
    friend class HardwareExecutor::Command;
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

template<class CS = void>
struct ComputePipeline
{
    static_assert(std::same_as<CS, void>, "Use ComputePipeline<> with a runtime shader");

private:
#ifdef HORIZON_ENABLE_HELICON
    friend struct EmbeddedShader::BoundField<ComputePipeline>;
    using Descriptor = HardwareExecutor::Descriptor;
#endif
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    // Creates an empty handle for later assignment. Assign a pipeline before dispatching.
    ComputePipeline();
#ifdef HORIZON_ENABLE_HELICON
    ComputePipeline(EmbeddedShader::ComputeEntry shader, ktm::uvec3 numthreads = ktm::uvec3(1),
                    EmbeddedShader::CompilerOption options = {},
                    const std::source_location& location = std::source_location::current());
    [[nodiscard]] HardwareExecutor::Command operator()(uint16_t x, uint16_t y = 1, uint16_t z = 1);
#endif

    ~ComputePipeline();
    ComputePipeline(ComputePipeline&&) noexcept;
    ComputePipeline& operator=(ComputePipeline&&) noexcept;

    // Runtime-compiled SPIR-V uses Horizon's three descriptor tables and optional set-3 UBO.
    struct RuntimeShader {
        std::vector<uint32_t> spirv;
        std::string entryPoint{"main"};
        uint32_t pushBytes{}, uniformBytes{};
    };
    explicit ComputePipeline(RuntimeShader shader);

    // Prepare an immutable runtime shader without recording a dispatch. Concurrent
    // preparation and first use share a single Vulkan pipeline.
    void prepare() const;

    struct Capabilities {
        ktm::uvec3 maxGroupCount{}, maxGroupSize{};
        uint32_t maxGroupInvocations{}, maxPushBytes{}, maxUniformBytes{}, subgroupSize{};
        bool subgroupBasic{}, subgroupArithmetic{}, subgroupBallot{};
        bool bufferDeviceAddress{}, scalarBlockLayout{}, shaderInt64{}, shaderFloat64{};
        bool shaderFloat16{}, shaderInt16{}, shaderInt8{}, storageBuffer8BitAccess{}, storageBuffer16BitAccess{};
        bool shaderBufferInt64Atomics{}, shaderSharedInt64Atomics{};
        bool shaderFmaFloat32{}, denormPreserveFloat32{};
        bool signedZeroInfNanPreserveFloat16{}, signedZeroInfNanPreserveFloat32{}, signedZeroInfNanPreserveFloat64{};
        bool roundingModeRTEFloat16{}, roundingModeRTEFloat32{}, roundingModeRTEFloat64{};
        bool independentFloat32Rounding{};
        bool accelerationStructure{}, rayQuery{}, rayTracingPipeline{};
        uint32_t maxRayDispatchInvocationCount{};
        ktm::uvec3 maxRayDimensions{};
        bool accelerationStructureCompaction{};
        bool drawIndirectFirstInstance{}; // Otherwise all indirect packets must use firstInstance == 0.
        bool shaderDrawParameters{}; // Required by vertex kernels that read draw_id().
        uint64_t deviceLocalMemoryBytes{}; // Sum of device-local heaps, including shared memory on UMA.
        std::array<uint32_t, RuntimeShaderLayout::tableCount> bindlessCapacity{}; // Indexed by the set constants.
        uint32_t maxColorAttachments{}; // Effective limit for simultaneous fragment color outputs.

        // Same validation as RayTracePipeline::dispatch. A zero axis skips the dispatch.
        void validateRayDispatch(ktm::uvec3 dimensions) const;
    };
    [[nodiscard]] static Capabilities capabilities();

    enum class Target { Push, Uniform, Arguments, KeepAlive };
    // By default a patch writes the device address at bufferOffset or a zero-extended
    // image table index. narrowIndex writes a 32-bit table index for either resource.
    // KeepAlive only records the access.
    struct Binding {
        HardwareExecutor::Descriptor descriptor;
        Target target{Target::Push};
        uint32_t offset{};
        uint64_t bufferOffset{};
        bool narrowIndex{};
        uint32_t indexMask{}; // Tag bits outside RuntimeShaderLayout::indexMask, narrow indices only.
        HardwareImage::Sampler sampler{HardwareImage::Sampler::ImageDefault}; // Sampled descriptors only.
    };
    struct ArgumentPointer {
        Target target;
        uint32_t offset;
        uint32_t argumentOffset;
    };

    // Capture all inputs by value. Offsets are in bytes. Nonempty arguments use a private
    // read-only buffer. Its address goes in push unless argumentAddressOffset is UINT32_MAX.
    // Additional pointers may reference subranges in that same allocation.
    [[nodiscard]] HardwareExecutor::Command dispatch(
        ktm::uvec3 groups, std::span<const std::byte> push, std::span<const Binding> bindings = {},
        std::span<const std::byte> uniform = {}, std::span<const std::byte> arguments = {},
        uint32_t argumentAddressOffset = 0, std::span<const ArgumentPointer> pointers = {}) const;
};

extern template struct ComputePipeline<void>;

template<class VS = void, class FS = void>
struct RasterPipeline
{
    static_assert(std::same_as<VS, void> && std::same_as<FS, void>,
                  "Use RasterPipeline<> with runtime shaders");

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    enum class Compare { Less, LessEqual, Equal, Always, Greater, GreaterEqual, NotEqual, Never };
    enum class Blend { Alpha, Opaque, Additive };
    enum class Topology { TriangleList, TriangleStrip, PointList, LineList, LineStrip };

    struct State {
        bool depthWrite{true};
        Compare compare{Compare::Less};
        Blend blend{Blend::Alpha};
        Topology topology{Topology::TriangleList};
        bool depthTest{true};
        bool operator==(const State&) const = default;
    };

    struct Pass {
        bool loadColor{}, loadDepth{};
        bool operator==(const Pass&) const = default;
    };

    struct ScissorRect {
        int32_t x{}, y{};
        uint32_t width{}, height{};
    };

    // Runtime stages use ordinary vertex inputs, ordered color outputs and optional depth.
    enum class VertexFormat { Float, Float2, Float3, Float4, UInt, UInt2, UInt3, UInt4 };
    struct VertexAttribute {
        uint32_t location{}, offset{};
        VertexFormat format{VertexFormat::Float3};
    };
    struct RuntimeShader {
        std::vector<uint32_t> vertex, fragment;
        std::string vertexEntry{"main"}, fragmentEntry{"main"};
        uint32_t pushBytes{}, uniformBytes{}, vertexStride{};
        std::vector<VertexAttribute> vertexAttributes;
        // A vertex stage using DrawIndex reads a backend-supplied batch base
        // immediately after the caller's pushBytes.
        bool usesDrawIndex{};
        uint32_t colorTargetCount{1};
    };
    explicit RasterPipeline(RuntimeShader shader, State state = {});

    struct ColorAttachment {
        HardwareImage image;
        std::array<float, 4> clearColor{0.f, 0.f, 0.f, 1.f};
    };
    struct DrawInfo {
        HardwareImage color, depth;
        HardwareBuffer vertices, indices;
        uint32_t indexCount{};
        bool index32{true}, clear{true};
        std::array<float, 4> clearColor{0.f, 0.f, 0.f, 1.f};
        float clearDepth{1.f};
        uint32_t firstIndex{};
        int32_t vertexOffset{};
        std::optional<ScissorRect> scissor;
        // Bind target(i) to colors[i]. When empty, use color and clearColor for target(0).
        std::vector<ColorAttachment> colors;
    };
    [[nodiscard]] HardwareExecutor::Command drawIndexed(
        const DrawInfo& info, std::span<const std::byte> push = {},
        std::span<const ComputePipeline<>::Binding> bindings = {}, std::span<const std::byte> uniform = {},
        std::span<const std::byte> arguments = {}, uint32_t argumentAddressOffset = UINT32_MAX,
        std::span<const ComputePipeline<>::ArgumentPointer> pointers = {}) const;

    // Native command layouts. Commands can be uploaded or written by a compute dispatch.
    struct IndirectPacket {
        uint32_t vertexCount{}, instanceCount{1}, firstVertex{}, firstInstance{};
    };
    struct IndexedIndirectPacket {
        uint32_t indexCount{}, instanceCount{1}, firstIndex{};
        int32_t vertexOffset{};
        uint32_t firstInstance{};
    };
    struct IndirectDrawInfo {
        DrawInfo draw; // Counts and offsets come from the packets.
        HardwareBuffer commands; // Usage::RasterIndirect
        uint32_t count{};
        uint64_t offset{}; // Byte offset of the first packet.
        uint32_t stride{}; // Bytes between packets, zero for tightly packed records.
    };
    [[nodiscard]] HardwareExecutor::Command drawIndirect(
        const IndirectDrawInfo& info, std::span<const std::byte> push = {},
        std::span<const ComputePipeline<>::Binding> bindings = {}, std::span<const std::byte> uniform = {},
        std::span<const std::byte> arguments = {}, uint32_t argumentAddressOffset = UINT32_MAX,
        std::span<const ComputePipeline<>::ArgumentPointer> pointers = {}) const;

    [[nodiscard]] HardwareExecutor::Command drawIndexedIndirect(
        const IndirectDrawInfo& info, std::span<const std::byte> push = {},
        std::span<const ComputePipeline<>::Binding> bindings = {}, std::span<const std::byte> uniform = {},
        std::span<const std::byte> arguments = {}, uint32_t argumentAddressOffset = UINT32_MAX,
        std::span<const ComputePipeline<>::ArgumentPointer> pointers = {}) const;

    // Creates an empty handle for later assignment. Assign a pipeline before drawing.
    RasterPipeline();

    ~RasterPipeline();
    RasterPipeline(RasterPipeline&&) noexcept;
    RasterPipeline& operator=(RasterPipeline&&) noexcept;
};

extern template struct RasterPipeline<void, void>;

#ifdef HORIZON_ENABLE_HELICON
// Generated shaders pull geometry from device addresses. Their 32-byte packets
// must not be interpreted as native Vulkan indirect commands.
template<class VS = void, class FS = void>
struct HeliconRasterPipeline
{
private:
    friend struct EmbeddedShader::BoundField<HeliconRasterPipeline>;
    using Descriptor = HardwareExecutor::Descriptor;
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    using State = RasterPipeline<>::State;
    using Blend = RasterPipeline<>::Blend;
    using Compare = RasterPipeline<>::Compare;
    using Topology = RasterPipeline<>::Topology;
    using Pass = RasterPipeline<>::Pass;
    using ScissorRect = RasterPipeline<>::ScissorRect;
    // The first four words are the indirect draw arguments. The vertex shader reads the remaining words.
    struct IndirectPacket {
        uint32_t vertexCount{}, instanceCount{}, firstVertex{}, firstInstance{};
        uint32_t geometryIndex{}, firstIndex{};
        int32_t baseVertex{};
        uint32_t parameterWord{};
    };

    // Creates an empty handle for later assignment. Assign a pipeline before drawing.
    HeliconRasterPipeline();

    HeliconRasterPipeline(EmbeddedShader::VertexEntry vertex, EmbeddedShader::FragmentEntry fragment,
                   State state = {}, EmbeddedShader::CompilerOption options = {}, uint32_t views = 1,
                   std::source_location location = std::source_location::current());

    template<class V, class F> requires EmbeddedShader::RasterStagePairMismatch<V, F>
    HeliconRasterPipeline(V&&, F&&, State = {}, EmbeddedShader::CompilerOption = {}, uint32_t = 1,
                   std::source_location = {}) = delete;

    ~HeliconRasterPipeline();
    HeliconRasterPipeline(HeliconRasterPipeline&&) noexcept;
    HeliconRasterPipeline& operator=(HeliconRasterPipeline&&) noexcept;

    // Capture the current bindings for an indirect draw of the first count packets.
    // Supplying a depth attachment enables depth testing with the pipeline's compare and write settings.
    // An explicit pass starts a new drawIndex sequence and applies its attachment load/clear operations,
    // even with zero draws. Adjacent draws on the same attachments and extent otherwise continue the pass.
    [[nodiscard]] HardwareExecutor::Command operator()(
        const HardwareBuffer& vertices, const HardwareBuffer& indices, const HardwareBuffer& packets, uint32_t count,
        const HardwareBuffer& parameters = {}, const HardwareImage& depth = {},
        std::optional<ScissorRect> scissor = {}, std::optional<Pass> pass = {},
        std::optional<ktm::uvec2> extent = {});
};

extern template struct HeliconRasterPipeline<void, void>;
#endif

template<class... Stages>
struct RayTracePipeline
{
    static_assert(sizeof...(Stages) == 0, "Use RayTracePipeline<> with runtime shaders");

    struct Instance;

    struct AccelerationStructure {
        struct TriangleRange {
            // Byte offsets to the first float3 position and to the first triangle index.
            uint64_t vertexOffset{}, indexOffset{};
            uint32_t vertexStride{}, vertexCount{}, indexCount{}, indexBytes{4};
            bool preferFastBuild{}, opaque{true}, noDuplicateAnyHit{}, allowCompaction{};
            uint32_t triangleStride{}; // Bytes between index triples, zero for tightly packed indices.
        };
        // Replace this handle and capture inputs for a triangle BLAS or an instance TLAS.
        [[nodiscard]] HardwareExecutor::Command build(const HardwareBuffer& vertices, const HardwareBuffer& indices,
                                                      uint32_t positionOffset = 0);
        [[nodiscard]] HardwareExecutor::Command build(std::span<const Instance> instances, bool allowUpdate = false,
                                                      bool preferFastBuild = false, bool allowCompaction = false);
        // Static builds with allowCompaction are single-use. After commit().wait(), queue a smaller copy.
        // Existing handles and TLAS references keep the original. Zero savings returns a no-op.
        [[nodiscard]] HardwareExecutor::Command compact(uint64_t* savedBytes = nullptr);
        // Refit from a retained, update-enabled TLAS into a new allocation.
        [[nodiscard]] HardwareExecutor::Command update(std::span<const Instance> instances, const AccelerationStructure& source);
        [[nodiscard]] HardwareExecutor::Command build(const HardwareBuffer& vertices, const HardwareBuffer& indices,
                                                      TriangleRange range);
        // Runtime compute/trace shaders receive a retained TLAS address. An empty scene writes zero.
        [[nodiscard]] HardwareExecutor::Descriptor storeReadDescriptor() const;

    private:
        friend struct RayTracePipeline;
        friend class HardwareExecutor::Command;
        friend struct BindingSnapshot;
        HardwareExecutor::Command buildInstances(std::span<const Instance> instances, bool allowUpdate,
                                                bool preferFastBuild, bool allowCompaction, const AccelerationStructure* source);
        struct Impl;
        std::shared_ptr<Impl> impl_;
    };

    struct Instance {
        AccelerationStructure geometry;
        ktm::fmat4x4 transform = ktm::fmat4x4::from_eye();
        uint32_t id = UINT32_MAX; // Default to the instance's position in the input span.
        uint8_t mask = 0xff;
        bool disableFaceCulling{};
    };

    struct RuntimeShader {
        std::vector<uint32_t> raygen, miss, closestHit;
        std::string raygenEntry{"main"}, missEntry{"ocMiss"}, closestHitEntry{"ocClosestHit"};
        uint32_t pushBytes{}, uniformBytes{};
    };
    explicit RayTracePipeline(RuntimeShader shader);
    [[nodiscard]] HardwareExecutor::Command dispatch(
        ktm::uvec3 dimensions, std::span<const std::byte> push, std::span<const ComputePipeline<>::Binding> bindings = {},
        std::span<const std::byte> uniform = {}, std::span<const std::byte> arguments = {},
        uint32_t argumentAddressOffset = 0, std::span<const ComputePipeline<>::ArgumentPointer> pointers = {}) const;

    ~RayTracePipeline();
    RayTracePipeline(RayTracePipeline&&) noexcept;
    RayTracePipeline& operator=(RayTracePipeline&&) noexcept;

private:
    friend class HardwareExecutor::Command;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

extern template struct RayTracePipeline<>;
