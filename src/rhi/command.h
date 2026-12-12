//
// Created by Zero on 06/07/2022.
//

#pragma once

#include "core/stl.h"
#include "resources/resource.h"
#include "core/concurrency/pool.h"
#include "core/image/image_base.h"
#include "native_interop.h"

namespace ocarina {

#define OC_RUNTIME_CMD            \
    BufferUploadCommand,          \
        BufferDownloadCommand,    \
        BufferByteSetCommand,     \
        BufferCopyCommand,        \
        BufferReallocateCommand,  \
        BufferToTexture3DCommand, \
        Texture3DUploadCommand,   \
        Texture3DDownloadCommand, \
        Texture3DCopyCommand,     \
        BufferToTexture2DCommand, \
        Texture2DUploadCommand,   \
        Texture2DDownloadCommand, \
        Texture2DCopyCommand,     \
        HostFunctionCommand,      \
        SynchronizeCommand,       \
        BLASBuildCommand,         \
        TLASBuildCommand,         \
        TLASUpdateCommand,        \
        ShaderDispatchCommand,    \
        RasterDrawCommand

/// forward declare
#define OC_MAKE_CMD_FWD_DECL(CMD) class CMD;
#define OC_CMD_FWD_DECL MAP(OC_MAKE_CMD_FWD_DECL, OC_RUNTIME_CMD)
OC_CMD_FWD_DECL
class NativeCallbackCommand;

/// declare command pool function
#define OC_COMMAND_POOL_FUNC(CMD) CMD##_pool()
#define OC_MAKE_COMMAND_POOL_FUNC_DECL(CMD) [[nodiscard]] OC_RHI_API Pool<CMD> &OC_COMMAND_POOL_FUNC(CMD) noexcept;
#define OC_MAKE_COMMAND_POOL_FUNCS_DECL MAP(OC_MAKE_COMMAND_POOL_FUNC_DECL, OC_RUNTIME_CMD)
OC_MAKE_COMMAND_POOL_FUNCS_DECL
OC_MAKE_COMMAND_POOL_FUNC_DECL(NativeCallbackCommand)

/// implement command pool function
#define OC_COMMAND_POOL_FUNCTION_IMPL(CMD)          \
    Pool<CMD> &OC_COMMAND_POOL_FUNC(CMD) noexcept { \
        static Pool<CMD> pool;                      \
        return pool;                                \
    }
#define OC_COMMAND_POOL_FUNCTIONS_IMPL MAP(OC_COMMAND_POOL_FUNCTION_IMPL, OC_RUNTIME_CMD)

#define OC_MAKE_CMD_VISITOR_ACCEPT(CMD) \
    void accept(CommandVisitor &visitor) const noexcept override { visitor.visit(this); }
#define OC_MAKE_RECYCLE_FUNC(CMD) \
    void recycle() noexcept override { OC_COMMAND_POOL_FUNC(CMD).recycle(this); }
#define OC_MAKE_CMD_CREATOR(CMD)                                      \
    template<typename... Args>                                        \
    static CMD *create(Args &&...args) noexcept {                     \
        return OC_COMMAND_POOL_FUNC(CMD).create(OC_FORWARD(args)...); \
    }
#define OC_MAKE_CMD_CLONE_FUNC(CMD) \
    CMD *clone() noexcept { return CMD::create(*this); }

#define OC_MAKE_CMD_COMMON_FUNC(CMD) \
    OC_MAKE_RECYCLE_FUNC(CMD)        \
    OC_MAKE_CMD_VISITOR_ACCEPT(CMD)  \
    OC_MAKE_CMD_CREATOR(CMD)         \
    OC_MAKE_CMD_CLONE_FUNC(CMD)

class OC_RHI_API CommandVisitor {
public:
#define OC_MAKE_COMMAND_VISIT(CMD) virtual void visit(const CMD *cmd) noexcept = 0;
    MAP(OC_MAKE_COMMAND_VISIT, OC_RUNTIME_CMD)
    // Optional native submission interop; unsupported backends fail explicitly.
    virtual void visit(const NativeCallbackCommand *cmd) noexcept;

    virtual ~CommandVisitor() = default;
};

class OC_RHI_API Command {
private:
    bool async_{};

public:
    explicit Command(bool async = true) : async_(async) {}
    virtual ~Command() noexcept = default;
    virtual void accept(CommandVisitor &visitor) const noexcept = 0;
    virtual void recycle() noexcept = 0;
    [[nodiscard]] bool async() const noexcept { return async_; }
};

class OC_RHI_API BufferCommand : public Command {
protected:
    handle_ty device_handle_{};
    size_t size_in_bytes_{};

public:
    BufferCommand(handle_ty dp, size_t size, bool async = true)
        : Command(async), device_handle_(dp), size_in_bytes_(size) {}
    [[nodiscard]] size_t size_in_bytes() const noexcept { return size_in_bytes_; }
    [[nodiscard]] handle_ty device_handle() const noexcept { return device_handle_; }
};

class OC_RHI_API DataCopyCommand : public Command {
protected:
    handle_ty src_{};
    handle_ty dst_{};

public:
    DataCopyCommand(handle_ty src, handle_ty dst, bool async)
        : Command(async), src_(src), dst_(dst) {}
    template<typename T = handle_ty>
    [[nodiscard]] T src() const noexcept {
        if constexpr (std::is_same_v<std::remove_cvref_t<T>, handle_ty>) {
            return src_;
        } else {
            return reinterpret_cast<T>(src_);
        }
    }
    template<typename T = handle_ty>
    [[nodiscard]] T dst() const noexcept {
        if constexpr (std::is_same_v<std::remove_cvref_t<T>, handle_ty>) {
            return dst_;
        } else {
            return reinterpret_cast<T>(dst_);
        }
    }
};

class OC_RHI_API BufferCopyCommand : public DataCopyCommand {
private:
    size_t src_offset_;
    size_t dst_offset_;
    size_t size_;

public:
    BufferCopyCommand(uint64_t src, uint64_t dst, size_t src_offset, size_t dst_offset, size_t size, bool async) noexcept
        : DataCopyCommand{src, dst, async},
          src_offset_{src_offset}, dst_offset_{dst_offset}, size_{size} {}
    [[nodiscard]] size_t src_offset() const noexcept { return src_offset_; }
    [[nodiscard]] size_t dst_offset() const noexcept { return dst_offset_; }
    [[nodiscard]] size_t size() const noexcept { return size_; }
    OC_MAKE_CMD_COMMON_FUNC(BufferCopyCommand)
};

class OC_RHI_API Texture3DCopyCommand : public DataCopyCommand {
private:
    PixelStorage storage_;
    uint3 res_;
    uint src_level_;
    uint dst_level_;

public:
    Texture3DCopyCommand(uint64_t src, uint64_t dst, uint3 res, PixelStorage pixel_storage,
                         uint src_level, uint dst_level, bool async) noexcept
        : DataCopyCommand{src, dst, async},
          res_(res), src_level_(src_level),
          dst_level_(dst_level),
          storage_(pixel_storage) {}

    [[nodiscard]] uint src_level() const noexcept { return src_level_; }
    [[nodiscard]] uint dst_level() const noexcept { return dst_level_; }
    [[nodiscard]] PixelStorage pixel_storage() const noexcept { return storage_; }
    [[nodiscard]] uint3 resolution() const noexcept { return res_; }
    OC_MAKE_CMD_COMMON_FUNC(Texture3DCopyCommand)
};

class OC_RHI_API Texture2DCopyCommand : public DataCopyCommand {
private:
    PixelStorage storage_;
    uint3 res_;
    uint src_level_;
    uint dst_level_;

public:
    Texture2DCopyCommand(uint64_t src, uint64_t dst, uint3 res, PixelStorage pixel_storage,
                         uint src_level, uint dst_level, bool async) noexcept
        : DataCopyCommand{src, dst, async},
          res_(res), src_level_(src_level),
          dst_level_(dst_level),
          storage_(pixel_storage) {}

    [[nodiscard]] uint src_level() const noexcept { return src_level_; }
    [[nodiscard]] uint dst_level() const noexcept { return dst_level_; }
    [[nodiscard]] PixelStorage pixel_storage() const noexcept { return storage_; }
    [[nodiscard]] uint3 resolution() const noexcept { return res_; }
    OC_MAKE_CMD_COMMON_FUNC(Texture2DCopyCommand)
};

class OC_RHI_API DataOpCommand : public Command {
protected:
    handle_ty host_ptr_{};
    handle_ty device_handle_{};
    size_t device_offset_{};

protected:
    DataOpCommand(handle_ty hp, handle_ty dp, size_t d_offset, bool async)
        : Command(async), host_ptr_(hp), device_offset_(d_offset), device_handle_(dp) {}

public:
    template<typename T = handle_ty>
    [[nodiscard]] T host_ptr() const noexcept { return reinterpret_cast<T>(host_ptr_); }
    [[nodiscard]] handle_ty host_ptr() const noexcept { return host_ptr_; }
    template<typename T>
    [[nodiscard]] T device_handle() const noexcept { return reinterpret_cast<T>(device_handle_); }
    [[nodiscard]] handle_ty device_handle() const noexcept { return device_handle_; }
    OC_MAKE_MEMBER_GETTER(device_offset, )
};

class OC_RHI_API BufferOpCommand : public DataOpCommand {
private:
    size_t size_in_bytes_{};

protected:
    BufferOpCommand(handle_ty hp, handle_ty dp, size_t offset, size_t size, bool async)
        : DataOpCommand(hp, dp, offset, async), size_in_bytes_(size) {}

public:
    [[nodiscard]] size_t size_in_bytes() const noexcept { return size_in_bytes_; }
};

class RHIResource;

class OC_RHI_API BufferReallocateCommand : public Command {
private:
    RHIResource *rhi_resource_{};
    size_t new_size_;

public:
    BufferReallocateCommand(RHIResource *rhi_resource, size_t new_size, bool async = true);
    [[nodiscard]] RHIResource *rhi_resource() const noexcept { return rhi_resource_; }
    [[nodiscard]] size_t new_size() const noexcept { return new_size_; }
    OC_MAKE_CMD_COMMON_FUNC(BufferReallocateCommand)
};

class OC_RHI_API BufferByteSetCommand final : public BufferCommand {
private:
    uchar val_{};

public:
    BufferByteSetCommand(handle_ty dp, size_t size, uchar val = 0, bool async = true)
        : BufferCommand(dp, size, async), val_(val) {}
    [[nodiscard]] uchar value() const noexcept { return val_; }
    OC_MAKE_CMD_COMMON_FUNC(BufferByteSetCommand)
};

class OC_RHI_API BufferUploadCommand final : public BufferOpCommand {
public:
    BufferUploadCommand(const void *hp, handle_ty dp, size_t d_offset, size_t size, bool async)
        : BufferOpCommand(reinterpret_cast<handle_ty>(hp), dp, d_offset, size, async) {}
    OC_MAKE_CMD_COMMON_FUNC(BufferUploadCommand)
};

class BufferToTextureCommand : public DataCopyCommand {
protected:
    PixelStorage storage_;
    size_t buffer_offset_;
    uint3 res_;
    uint level_;

public:
    BufferToTextureCommand(handle_ty src, size_t buffer_offset,
                           handle_ty dst, PixelStorage ps,
                           uint3 res, size_t level, bool async)
        : DataCopyCommand(src, dst, async), storage_(ps), res_(res),
          buffer_offset_(buffer_offset), level_(level) {}
    [[nodiscard]] PixelStorage pixel_storage() const noexcept { return storage_; }
    [[nodiscard]] size_t buffer_offset() const noexcept { return buffer_offset_; }
    [[nodiscard]] size_t width() const noexcept { return res_.x; }
    [[nodiscard]] size_t height() const noexcept { return res_.y; }
    [[nodiscard]] size_t depth() const noexcept { return res_.z; }
    [[nodiscard]] size_t width_in_bytes() const noexcept { return texture_row_bytes(storage_, width()); }
    [[nodiscard]] size_t size_in_bytes() const noexcept { return texture_size_bytes(storage_, width(), height()); }
    [[nodiscard]] uint level() const noexcept { return level_; }
    [[nodiscard]] uint3 resolution() const noexcept { return res_; }
};

class OC_RHI_API BufferToTexture3DCommand final : public BufferToTextureCommand {
public:
    using BufferToTextureCommand::BufferToTextureCommand;
    OC_MAKE_CMD_COMMON_FUNC(BufferToTexture3DCommand)
};

class OC_RHI_API BufferToTexture2DCommand final : public BufferToTextureCommand {
public:
    using BufferToTextureCommand::BufferToTextureCommand;
    OC_MAKE_CMD_COMMON_FUNC(BufferToTexture2DCommand)
};

class OC_RHI_API BufferDownloadCommand final : public BufferOpCommand {
public:
    BufferDownloadCommand(void *hp, handle_ty dp, size_t d_offset, size_t size, bool async)
        : BufferOpCommand(reinterpret_cast<handle_ty>(hp), dp, d_offset, size, async) {}
    OC_MAKE_CMD_COMMON_FUNC(BufferDownloadCommand)
};

class OC_RHI_API TextureOpCommand : public DataOpCommand {
private:
    PixelStorage pixel_storage_{};
    uint3 resolution_{};

protected:
    TextureOpCommand(handle_ty data, handle_ty device_handle, uint2 resolution, PixelStorage storage, bool async)
        : DataOpCommand(data, device_handle, 0, async),
          pixel_storage_(storage), resolution_(resolution.x, resolution.y, 1) {}
    TextureOpCommand(handle_ty data, handle_ty device_handle, uint3 resolution, PixelStorage storage, bool async)
        : DataOpCommand(data, device_handle, 0, async),
          pixel_storage_(storage), resolution_(resolution) {}

public:
    [[nodiscard]] PixelStorage pixel_storage() const noexcept { return pixel_storage_; }
    [[nodiscard]] size_t width() const noexcept { return resolution_.x; }
    [[nodiscard]] size_t height() const noexcept { return resolution_.y; }
    [[nodiscard]] size_t depth() const noexcept { return resolution_.z; }
    [[nodiscard]] size_t width_in_bytes() const noexcept { return texture_row_bytes(pixel_storage_, width()); }
    [[nodiscard]] size_t size_in_bytes() const noexcept { return texture_size_bytes(pixel_storage_, width(), height()); }
    [[nodiscard]] uint3 resolution() const noexcept { return resolution_; }
};

class OC_RHI_API Texture3DUploadCommand final : public TextureOpCommand {
public:
    Texture3DUploadCommand(const void *data, handle_ty device_handle, uint3 resolution, PixelStorage storage, bool async)
        : TextureOpCommand(reinterpret_cast<handle_ty>(data), device_handle, resolution, storage, async) {}
    OC_MAKE_CMD_COMMON_FUNC(Texture3DUploadCommand)
};

class OC_RHI_API Texture2DUploadCommand final : public TextureOpCommand {
public:
    Texture2DUploadCommand(const void *data, handle_ty device_handle, uint3 resolution, PixelStorage storage, bool async)
        : TextureOpCommand(reinterpret_cast<handle_ty>(data), device_handle, resolution, storage, async) {}
    OC_MAKE_CMD_COMMON_FUNC(Texture2DUploadCommand)
};

class OC_RHI_API Texture3DDownloadCommand final : public TextureOpCommand {
public:
    Texture3DDownloadCommand(void *data, handle_ty device_handle, uint3 resolution, PixelStorage storage, bool async)
        : TextureOpCommand(reinterpret_cast<handle_ty>(data), device_handle, resolution, storage, async) {}
    OC_MAKE_CMD_COMMON_FUNC(Texture3DDownloadCommand)
};

class OC_RHI_API Texture2DDownloadCommand final : public TextureOpCommand {
public:
    Texture2DDownloadCommand(void *data, handle_ty device_handle, uint3 resolution, PixelStorage storage, bool async)
        : TextureOpCommand(reinterpret_cast<handle_ty>(data), device_handle, resolution, storage, async) {}
    OC_MAKE_CMD_COMMON_FUNC(Texture2DDownloadCommand)
};

class OC_RHI_API SynchronizeCommand final : public Command {
public:
    OC_MAKE_CMD_COMMON_FUNC(SynchronizeCommand)
};

[[nodiscard]] inline SynchronizeCommand *synchronize() noexcept {
    return SynchronizeCommand::create();
}

class OC_RHI_API BLASBuildCommand final : public Command {
private:
    handle_ty mesh_{};

public:
    explicit BLASBuildCommand(handle_ty mesh) : mesh_(mesh) {}
    template<typename T>
    [[nodiscard]] T *mesh() const { return reinterpret_cast<T *>(mesh_); }
    OC_MAKE_CMD_COMMON_FUNC(BLASBuildCommand)
};

class OC_RHI_API TLASBuildCommand final : public Command {
private:
    handle_ty accel_{};

public:
    explicit TLASBuildCommand(handle_ty accel) : accel_(accel) {}
    template<typename T>
    [[nodiscard]] T *accel() const { return reinterpret_cast<T *>(accel_); }
    OC_MAKE_CMD_COMMON_FUNC(TLASBuildCommand)
};

class OC_RHI_API TLASUpdateCommand final : public Command {
private:
    handle_ty accel_{};

public:
    explicit TLASUpdateCommand(handle_ty accel) : accel_(accel) {}
    template<typename T>
    [[nodiscard]] T *accel() const { return reinterpret_cast<T *>(accel_); }
    OC_MAKE_CMD_COMMON_FUNC(TLASUpdateCommand)
};

class Function;
class ShaderArgumentPack;
class OC_RHI_API ShaderDispatchCommand final : public Command {
private:
    SP<ShaderArgumentPack> argument_list_;
    ocarina::vector<void *> args_;
    ocarina::vector<std::byte> patched_argument_data_;
    // Values of the uniforms the kernel captured from outside, packed like the
    // shader's OcarinaUniforms block. Empty when the kernel has none.
    ocarina::vector<std::byte> uniforms_;
    uint3 dispatch_dim_;
    handle_ty entry_{};

public:
    ShaderDispatchCommand(handle_ty entry, SP<ShaderArgumentPack> argument_list, uint3 dim,
                          ocarina::vector<std::byte> uniforms = {});
    [[nodiscard]] span<void *> args() noexcept;
    [[nodiscard]] span<const std::byte> argument_data() noexcept;
    [[nodiscard]] span<const std::byte> uniforms() const noexcept { return uniforms_; }
    [[nodiscard]] size_t params_size() noexcept;
    [[nodiscard]] uint3 dispatch_dim() const noexcept { return dispatch_dim_; }

    template<typename T>
    [[nodiscard]] auto entry() const noexcept { return reinterpret_cast<T>(entry_); }
    OC_MAKE_CMD_COMMON_FUNC(ShaderDispatchCommand)
};

// One indexed raster draw into a colour target (and optional depth target).
// Handles are RHI implementation handles: the pipeline is a RasterPipeline
// handle, the targets are Texture2D handles, and the geometry buffers are their
// device addresses (Buffer::handle()).
// One indexed draw of a raster pipeline. The command snapshots the pipeline's
// bound value uniforms and captured-resource descriptors, the clear values and
// the index range, so recording several draws with different state in between is
// safe.
class OC_RHI_API RasterDrawCommand final : public Command {
private:
    handle_ty pipeline_{};
    handle_ty color_{};
    handle_ty depth_{};
    handle_ty vertices_{};
    handle_ty indices_{};
    uint32_t index_count_{};
    bool index_32bit_{};
    bool clear_{};
    float4 clear_color_{};
    float clear_depth_{};
    ocarina::vector<uint8_t> uniforms_;
    ocarina::vector<uint8_t> resources_;
    uint32_t first_index_{0};
    int32_t vertex_offset_{0};

public:
    RasterDrawCommand(handle_ty pipeline, handle_ty color, handle_ty depth,
                      handle_ty vertices, handle_ty indices, uint32_t index_count,
                      bool index_32bit, bool clear,
                      float4 clear_color = {0.f, 0.f, 0.f, 1.f}, float clear_depth = 1.f,
                      ocarina::vector<uint8_t> uniforms = {},
                      ocarina::vector<uint8_t> resources = {},
                      uint32_t first_index = 0, int32_t vertex_offset = 0, bool async = true)
        : Command(async),
          pipeline_(pipeline), color_(color), depth_(depth),
          vertices_(vertices), indices_(indices),
          index_count_(index_count), index_32bit_(index_32bit), clear_(clear),
          clear_color_(clear_color), clear_depth_(clear_depth),
          uniforms_(ocarina::move(uniforms)), resources_(ocarina::move(resources)),
          first_index_(first_index), vertex_offset_(vertex_offset) {}

    [[nodiscard]] handle_ty pipeline() const noexcept { return pipeline_; }
    [[nodiscard]] handle_ty color() const noexcept { return color_; }
    [[nodiscard]] handle_ty depth() const noexcept { return depth_; }
    [[nodiscard]] handle_ty vertices() const noexcept { return vertices_; }
    [[nodiscard]] handle_ty indices() const noexcept { return indices_; }
    [[nodiscard]] uint32_t index_count() const noexcept { return index_count_; }
    [[nodiscard]] bool index_32bit() const noexcept { return index_32bit_; }
    // Clear the targets at the start of this draw, otherwise load their
    // current contents.
    [[nodiscard]] bool clear() const noexcept { return clear_; }
    // Values used by the clear; they belong to the draw, not to the pipeline,
    // because the same pipeline renders into targets with different values.
    [[nodiscard]] float4 clear_color() const noexcept { return clear_color_; }
    [[nodiscard]] float clear_depth() const noexcept { return clear_depth_; }
    // Packed value uniforms of the draw, laid out like OcarinaUniforms.
    [[nodiscard]] const ocarina::vector<uint8_t> &uniforms() const noexcept { return uniforms_; }
    // Captured resource descriptors, laid out like OcarinaResources (set 1 UBO).
    [[nodiscard]] const ocarina::vector<uint8_t> &resources() const noexcept { return resources_; }
    // Sub-range of the shared index/vertex buffers this draw covers.
    [[nodiscard]] uint32_t first_index() const noexcept { return first_index_; }
    [[nodiscard]] int32_t vertex_offset() const noexcept { return vertex_offset_; }
    OC_MAKE_CMD_COMMON_FUNC(RasterDrawCommand)
};

class OC_RHI_API HostFunctionCommand : public Command {private:
    std::function<void()> function_;
    bool lifetime_hold_{};

public:
    HostFunctionCommand(bool async, std::function<void()> f, bool lifetime_hold = false)
        : Command(async), function_(ocarina::move(f)), lifetime_hold_(lifetime_hold) {}
    [[nodiscard]] std::function<void()> function() const noexcept { return function_; }
    [[nodiscard]] bool lifetime_hold() const noexcept { return lifetime_hold_; }
    OC_MAKE_CMD_COMMON_FUNC(HostFunctionCommand)
};

// Runs after earlier GPU work is submitted, without waiting for completion.
// Captures remain alive through the native work and the next engine fence.
class OC_RHI_API NativeCallbackCommand final : public Command {
    NativeCallbackFunction function_;

public:
    explicit NativeCallbackCommand(NativeCallbackFunction function)
        : Command(true), function_(std::move(function)) {}
    [[nodiscard]] const NativeCallbackFunction &function() const noexcept { return function_; }
    OC_MAKE_CMD_COMMON_FUNC(NativeCallbackCommand)
};

[[nodiscard]] inline NativeCallbackCommand *native_callback(NativeCallbackFunction function) noexcept {
    return NativeCallbackCommand::create(std::move(function));
}

// Place after the last GPU use. Vulkan retains this no-op capture through its
// batch fence without a host dependency; other backends use their usual async
// host callback, preserving the existing keep_alive lifetime semantics.
template<typename... Args>
requires(sizeof...(Args) > 0u && (std::is_copy_constructible_v<std::remove_cvref_t<Args>> && ...))
[[nodiscard]] HostFunctionCommand *retain_until_complete(Args &&...args) noexcept {
    return HostFunctionCommand::create(true,
        [...objects = std::remove_cvref_t<Args>(OC_FORWARD(args))] {}, true);
}

/// Retain one or more copyable host-side objects until the command reaches execution.
template<typename... Args>
requires(sizeof...(Args) > 0u && (std::is_copy_constructible_v<std::remove_cvref_t<Args>> && ...))
[[nodiscard]] HostFunctionCommand *keep_alive(bool async, Args &&...args) noexcept {
    return HostFunctionCommand::create(async,
                                       [...objects = std::remove_cvref_t<Args>(OC_FORWARD(args))] {});
}

}// namespace ocarina
