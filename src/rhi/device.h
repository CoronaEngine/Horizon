//
// Created by Zero on 06/06/2022.
//

#pragma once

#include "core/header.h"
#include "core/stl.h"
#include "core/type_system/precision_policy.h"
#include "dsl/api/func.h"
#include "dsl/types/rtx.h"
#include "core/image/image_base.h"
#include "core/concepts.h"
#include "core/concurrency/thread_pool.h"
#include "params.h"
#include "graphics_descriptions.h"
#include "pipeline_state.h"
#include "shader_compile_options.h"

namespace ocarina {

class RHIContext;

template<typename T>
class Buffer;

class ByteBuffer;

namespace detail {
class RawDynamicBuffer;
}

template<typename T>
class DynamicBuffer;

template<typename T, AccessMode mode = AOS, typename TBuffer = ByteBuffer>
class CountedBuffer;

template<typename T, AccessMode mode = AOS>
class ManagedList;

template<typename T>
class Managed;

class BindlessArray;

template<typename T>
class Shader;

class Stream;
class Swapchain;
class RasterPipeline;

class Texture3D;

class RHIMesh;

class Accel;

class CommandVisitor;

class VertexBuffer;
class IndexBuffer;
class RHIRenderPass;
class DescriptorSet;
class DescriptorSetLayout;
struct RHIPipeline;
class Image;

// Vulkan opaque-memory imports must preserve the allocation type and the
// dedicated buffer's creation parameters. Empty metadata denotes another API.
struct BufferExportMetadata {
    uint32_t memory_type_index{~0u};
    uint32_t usage{};
    vector<uint32_t> queue_families;
    std::array<uint8_t, 16> device_uuid{}, driver_uuid{};
};

class OC_RHI_API Device : public concepts::Noncopyable {
public:
    class Impl : public concepts::Noncopyable {
    protected:
        RHIContext *context_{};
        friend class Device;

    private:
        vector<std::pair<const void *, std::function<void()>>> cleanup_callbacks_;

    public:
        explicit Impl(RHIContext *ctx) : context_(ctx) {}
        explicit Impl(RHIContext *ctx, const InstanceCreation &instance_creation) : context_(ctx) {}
        // Global diagnostics can own resources beyond the Device wrapper's scope.
        // Release them while the backend and its allocator are still alive.
        void register_cleanup_callback(const void *owner, std::function<void()> callback) {
            for (auto &item : cleanup_callbacks_) {
                if (item.first == owner) {
                    item.second = std::move(callback);
                    return;
                }
            }
            cleanup_callbacks_.emplace_back(owner, std::move(callback));
        }
        void run_cleanup_callbacks() noexcept {
            auto callbacks = std::move(cleanup_callbacks_);
            cleanup_callbacks_.clear();
            for (auto &item : callbacks) item.second();
        }
        [[nodiscard]] virtual bool supports_ray_queries() const noexcept { return false; }
        [[nodiscard]] virtual bool supports_buffer_export() const noexcept { return false; }
        [[nodiscard]] virtual bool supports_bc7_textures() const noexcept { return false; }
        [[nodiscard]] virtual bool supports_raytracing() const noexcept { return false; }
        [[nodiscard]] virtual TraceCapabilities trace_capabilities() const noexcept {
            // The legacy capability flag represented inline ray queries.
            return {supports_raytracing(), false};
        }
        [[nodiscard]] virtual bool supports_int64_atomics() const noexcept { return false; }
        [[nodiscard]] virtual bool supports_native_float32_fma() const noexcept { return false; }
        [[nodiscard]] virtual BufferExportMetadata buffer_export_metadata(handle_ty) const { return {}; }
        // Caller has completed all accesses in the previous owner before this
        // synchronous ownership transfer. Non-Vulkan backends need no barrier.
        virtual void set_buffer_external_ownership(handle_ty, bool) {}
        [[nodiscard]] virtual handle_ty create_buffer(size_t size, const string &desc, bool exported = false) noexcept = 0;
        virtual void destroy_buffer(handle_ty handle) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_texture3d(uint3 res, PixelStorage pixel_storage,
                                                         uint level_num, const string &desc) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_texture2d(uint2 res, PixelStorage pixel_storage,
                                                         uint level_num, const string &desc) noexcept = 0;
        // Render-target creation keeps the storage format but adds the backend
        // usage flags the attachment needs (colour or depth/stencil).
        [[nodiscard]] virtual handle_ty create_texture2d(uint2 res, PixelStorage pixel_storage,
                                                         uint level_num, const string &desc,
                                                         TextureUsageFlags usage) noexcept {
            (void)usage;
            return create_texture2d(res, pixel_storage, level_num, desc);
        }
        [[nodiscard]] virtual handle_ty create_texture2d_from_external(uint handle, const string &desc) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_texture3d(Image *image, const TextureViewCreation &texture_view) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_texture2d(Image *image, const TextureViewCreation &texture_view) noexcept = 0;
        virtual void destroy_texture3d(handle_ty handle) noexcept = 0;
        virtual void destroy_texture2d(handle_ty handle) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_shader(const Function &function) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_shader(const Function &function, ShaderCompileOptions options) noexcept {
            OC_ERROR_IF(options.trace_mode != TraceMode::Auto,
                        "This device backend does not support explicit shader trace modes");
            OC_ERROR_IF(options.float32_fma_mode != Float32FmaMode::Auto &&
                            options.float32_fma_mode != Float32FmaMode::Software,
                        "This device backend supports only the software FP32 FMA mode");
            return create_shader(function);
        }
        [[nodiscard]] virtual handle_ty create_shader(
            const Function &function, ShaderCompileOptions options, const string &) noexcept {
            return create_shader(function, options);
        }
        [[nodiscard]] virtual handle_ty create_shader_from_file(const std::string &file_name, ShaderType shader_type, const std::set<string> &options) noexcept = 0;
        virtual void destroy_shader(handle_ty handle) noexcept = 0;
        // Raster pipeline: one vertex and one fragment entry point. Backends
        // that cannot rasterize report that through this default.
        [[nodiscard]] virtual handle_ty create_raster_pipeline(const Function &vertex, const Function &fragment,
                                                               const RasterPipelineDesc &desc,
                                                               const string &description) noexcept {
            (void)vertex; (void)fragment; (void)desc; (void)description;
            OC_NOT_IMPLEMENT_ERROR(create_raster_pipeline);
            return InvalidUI64;
        }
        virtual void destroy_raster_pipeline(handle_ty) noexcept {}
        // Present surface for windowed raster output.
        [[nodiscard]] virtual handle_ty create_swapchain(const SwapchainDesc &desc) noexcept {
            (void)desc;
            OC_NOT_IMPLEMENT_ERROR(create_swapchain);
            return InvalidUI64;
        }
        virtual void destroy_swapchain(handle_ty) noexcept {}
        [[nodiscard]] virtual handle_ty create_accel(AccelUsageTag usage_tag) noexcept = 0;
        virtual void destroy_accel(handle_ty handle) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_stream() noexcept = 0;
        virtual void destroy_stream(handle_ty handle) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_mesh(const MeshParams &params) noexcept = 0;
        virtual void destroy_mesh(handle_ty handle) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_bindless_array() noexcept = 0;
        virtual void destroy_bindless_array(handle_ty handle) noexcept = 0;
        [[nodiscard]] virtual handle_ty create_texture_from_external(uint tex_handle) noexcept { OC_NOT_IMPLEMENT_ERROR(create_texture_from_external); }
        [[nodiscard]] virtual handle_ty create_buffer_from_external(uint tex_handle) noexcept { OC_NOT_IMPLEMENT_ERROR(create_buffer_from_external); }
        [[nodiscard]] RHIContext *context() noexcept { return context_; }
        virtual void init_rtx() noexcept = 0;
        [[nodiscard]] virtual CommandVisitor *command_visitor() noexcept = 0;
        virtual void submit_frame() noexcept = 0;
        virtual VertexBuffer *create_vertex_buffer() noexcept = 0;
        virtual IndexBuffer *create_index_buffer(const void *initial_data, uint32_t indices_count, bool bit16) noexcept = 0;
        virtual void begin_frame() noexcept = 0;
        virtual void end_frame() noexcept = 0;
        virtual RHIRenderPass *create_render_pass(const RenderPassCreation &render_pass_creation) noexcept = 0;
        virtual void destroy_render_pass(RHIRenderPass *render_pass) noexcept = 0;
        virtual std::array<DescriptorSetLayout *, max_descriptor_sets_per_shader> create_descriptor_set_layout(void **shaders, uint32_t shaders_count) noexcept = 0;
        virtual void bind_pipeline(const handle_ty pipeline) noexcept = 0;
        virtual RHIPipeline *get_pipeline(const PipelineState &pipeline_state, RHIRenderPass *render_pass) noexcept = 0;
        virtual DescriptorSet *get_global_descriptor_set(const string &name) noexcept = 0;
        virtual void bind_descriptor_sets(DescriptorSet **descriptor_set, uint32_t descriptor_sets_num, RHIPipeline *pipeline) noexcept = 0;

        virtual void memory_allocate(handle_ty *handle, size_t size, bool exported = true) {}
        virtual void memory_free(handle_ty *handle) {}

        [[nodiscard]] virtual DevicePrecisionCaps precision_caps() const noexcept { return {}; }

        virtual uint64_t get_aligned_memory_size(handle_ty handle) const { return 0; }

        virtual handle_ty import_handle(handle_ty handle, size_t size) { return 0; }
        virtual uint64_t export_handle(handle_ty handle_) { return 0; }
    };

    using Creator = Device::Impl *(RHIContext *);
    using Deleter = void(Device::Impl *);
    using Handle = ocarina::unique_ptr<Device::Impl, Device::Deleter *>;

private:
    Handle impl_;

public:
    explicit Device(Handle impl) : impl_(std::move(impl)) {}
    [[nodiscard]] RHIContext *context() const noexcept { return impl_->context_; }
    template<typename T, typename... Args>
    [[nodiscard]] auto create(Args &&...args) const noexcept {
        return T(this->impl_.get(), std::forward<Args>(args)...);
    }
    template<typename T = std::byte>
    [[nodiscard]] Buffer<T> create_buffer(size_t size, const string &name = "") const noexcept {
        return Buffer<T>(impl_.get(), size, name);
    }

    // Allocate a buffer whose device memory is exportable as an OS-level shareable
    // handle (Vulkan external-memory allocation). Required before
    // export_handle()/get_aligned_memory_size() will succeed on the result; a
    // normally-allocated buffer is NOT exportable. Used for Vulkan-to-Vulkan zero-copy.
    template<typename T = std::byte>
    [[nodiscard]] Buffer<T> create_exported_buffer(size_t size, const string &name = "") const noexcept {
        return Buffer<T>(impl_.get(), size, name, /*exported=*/true);
    }

    template<typename T = std::byte>
    [[nodiscard]] Buffer<T> create_buffer(size_t size, handle_ty handle) const noexcept {
        return Buffer<T>(impl_.get(), size, handle);
    }

    [[nodiscard]] ByteBuffer create_byte_buffer(size_t size, const string &name = "") const noexcept;

    template<typename T>
    [[nodiscard]] DynamicBuffer<T> create_dynamic_buffer(StoragePrecisionPolicy policy,
                                                         size_t element_count = 0u,
                                                         const string &name = "",
                                                         DynamicBufferLayout layout = DynamicBufferLayout::AOS) const noexcept {
        return DynamicBuffer<T>{create<detail::RawDynamicBuffer>(Type::of<T>(), policy, element_count, layout, name)};
    }

    template<typename T, AccessMode mode = AOS>
    [[nodiscard]] CountedBuffer<T, mode> create_list(size_t size, const string &name = "") const noexcept;// implement in byte_buffer.h

    template<typename T, AccessMode mode = AOS>
    [[nodiscard]] ManagedList<T, mode> create_managed_list(size_t size, const string &name = "") const noexcept {
        return ManagedList<T, mode>(create_list<T, mode>(size, name));
    }

    template<typename T = std::byte>
    [[nodiscard]] Buffer<T> create_buffer(size_t size, handle_ty stream) noexcept {
        return Buffer<T>(impl_.get(), size, stream);
    }

    void destroy_buffer(handle_ty handle) noexcept {
        impl_->destroy_buffer(handle);
    }

    [[nodiscard]] handle_ty import_handle(handle_ty handle, size_t size) noexcept {
        return impl_->import_handle(handle, size);
    }

    [[nodiscard]] uint64_t export_handle(handle_ty handle) noexcept {
        return impl_->export_handle(handle);
    }

    [[nodiscard]] uint64_t get_aligned_memory_size(handle_ty handle) const noexcept {
        return impl_->get_aligned_memory_size(handle);
    }

    [[nodiscard]] bool supports_ray_queries() const noexcept { return impl_->supports_ray_queries(); }
    [[nodiscard]] bool supports_buffer_export() const noexcept { return impl_->supports_buffer_export(); }
    [[nodiscard]] bool supports_bc7_textures() const noexcept { return impl_->supports_bc7_textures(); }
    [[nodiscard]] TraceCapabilities trace_capabilities() const noexcept { return impl_->trace_capabilities(); }
    [[nodiscard]] bool supports_raytracing() const noexcept {
        const auto capabilities = trace_capabilities();
        return capabilities.ray_query || capabilities.ray_tracing_pipeline || capabilities.software;
    }
    [[nodiscard]] bool supports_int64_atomics() const noexcept { return impl_->supports_int64_atomics(); }
    [[nodiscard]] bool supports_native_float32_fma() const noexcept { return impl_->supports_native_float32_fma(); }
    [[nodiscard]] BufferExportMetadata buffer_export_metadata(handle_ty handle) const {
        return impl_->buffer_export_metadata(handle);
    }
    void set_buffer_external_ownership(handle_ty handle, bool external) {
        impl_->set_buffer_external_ownership(handle, external);
    }
    [[nodiscard]] DevicePrecisionCaps precision_caps() const noexcept {
        return impl_->precision_caps();
    }

    template<typename T = std::byte>
    [[nodiscard]] Managed<T> create_managed(size_t size) noexcept {
        return Managed<T>(impl_.get(), size);
    }

    template<typename T = std::byte>
    [[nodiscard]] Managed<T> create_managed(size_t size, handle_ty stream) noexcept {
        return Managed<T>(impl_.get(), size, stream);
    }

    template<typename VBuffer, typename TBuffer>
    [[nodiscard]] RHIMesh create_mesh(const VBuffer &v_buffer,
                                      const TBuffer &t_buffer,
                                      AccelUsageTag usage_tag = AccelUsageTag::FAST_TRACE,
                                      AccelGeomTag geom_tag = AccelGeomTag::DISABLE_ANYHIT) const noexcept;// implement in mesh.h
    [[nodiscard]] Stream create_stream() noexcept;

    [[nodiscard]] Accel create_accel(AccelUsageTag usage_tag = AccelUsageTag::FAST_TRACE) const noexcept;
    [[nodiscard]] BindlessArray create_bindless_array() const noexcept;
    void init_rtx() noexcept { impl_->init_rtx(); }
    [[nodiscard]] Texture3D create_texture3d(uint3 res, PixelStorage storage, const string &desc = "") const noexcept;
    [[nodiscard]] Texture3D create_texture3d(uint2 res, PixelStorage storage, const string &desc = "") const noexcept;
    [[nodiscard]] Texture2D create_texture2d(uint2 res, PixelStorage storage, const string &desc = "") const noexcept;
    // Texture usable as a raster attachment. `usage` adds RenderTarget or
    // DepthStencil to the backend image usage flags.
    // Sugar for create_texture2d with an attachment usage: any texture whose
    // usage includes RenderTarget/DepthStencil can be drawn into.
    // Sugar for create_texture2d with an attachment usage; any texture whose usage
    // includes RenderTarget or DepthStencil can be drawn into.
    [[nodiscard]] Texture2D create_render_target(uint2 res, PixelStorage storage,
                                                 TextureUsageFlags usage,
                                                 const string &desc = "") const noexcept;
    // Texture usable as a raster attachment. `usage` adds RenderTarget or
    // DepthStencil to the backend image usage flags.
    [[nodiscard]] Texture2D create_texture2d(uint2 res, PixelStorage storage,
                                             TextureUsageFlags usage,
                                             const string &desc = "") const noexcept;
    // Windowed presentation surface for raster output.
    [[nodiscard]] Swapchain create_swapchain(const SwapchainDesc &desc) const noexcept;
    [[nodiscard]] Texture2D create_texture2d_from_external(uint external_handle, const string &desc = "") const noexcept;
    [[nodiscard]] Texture3D create_texture(Image *image_resource, const TextureViewCreation &texture_view) const noexcept;
    [[nodiscard]] Texture3D create_texture(Image *image_resource, const TextureViewCreation &texture_view, const string &desc = "") const noexcept;
    template<typename T>
    [[nodiscard]] auto compile(const Kernel<T> &kernel, const string &shader_desc = "", ShaderTag tag = CS) const noexcept {
        return compile(kernel, shader_desc, tag, {});
    }
    template<typename T>
    [[nodiscard]] auto compile(const Kernel<T> &kernel, const string &shader_desc, ShaderTag tag,
                               ShaderCompileOptions options) const noexcept {
        OC_DEBUG_FORMAT("prepare shader: {}", shader_desc.c_str());
        return create<Shader<T>>(kernel.function(), tag, options, shader_desc);
    }
    template<typename T>
    [[nodiscard]] auto async_compile(Kernel<T> &&kernel, const string &shader_desc = "", ShaderTag tag = CS) const noexcept {
        return async_compile(ocarina::move(kernel), shader_desc, tag, {});
    }
    template<typename T>
    [[nodiscard]] auto async_compile(Kernel<T> &&kernel, const string &shader_desc, ShaderTag tag,
                                     ShaderCompileOptions options) const noexcept {
        return async([this, kernel = ocarina::move(kernel), shader_desc, tag, options] {
            return compile(kernel, shader_desc, tag, options);
        });
    }

    // Compile a raster pipeline, mirroring compile() for compute shaders. The
    // vertex ABI is derived from the vertex kernel unless desc spells it out.
    // Build a raster pipeline from a vertex and a fragment kernel, the raster
    // counterpart of compile(kernel). The vertex ABI is derived from the vertex
    // kernel's parameter list unless desc overrides it.
    // Build a raster pipeline from a vertex and a fragment kernel: the raster counterpart
    // of compile(kernel). The vertex ABI is derived from the vertex kernel's parameter
    // list unless desc overrides it.
    template<typename V, typename F>
    [[nodiscard]] RasterPipeline compile_raster(const Kernel<V> &vertex, const Kernel<F> &fragment,
                                                RasterPipelineDesc desc = {},
                                                const string &description = "") const noexcept;

    // Asynchronous compile_raster; the task produces the same pipeline.
    // Asynchronous compile_raster; the task yields the same pipeline.
    template<typename V, typename F>
    [[nodiscard]] auto async_compile_raster(Kernel<V> &&vertex, Kernel<F> &&fragment,
                                            RasterPipelineDesc desc = {},
                                            const string &description = "") const noexcept;

    [[nodiscard]] handle_ty create_shader_from_file(const std::string &file_name, ShaderType shader_type, std::set<std::string> &options) {
        return impl_->create_shader_from_file(file_name, shader_type, options);
    }

    [[nodiscard]] VertexBuffer *create_vertex_buffer() {
        return impl_->create_vertex_buffer();
    }

    [[nodiscard]] IndexBuffer *create_index_buffer(const void *initial_data, uint32_t indices_count, bool bit16 = true) {
        return impl_->create_index_buffer(initial_data, indices_count, bit16);
    }

    void begin_frame() {
        impl_->begin_frame();
    }

    void end_frame() {
        impl_->end_frame();
    }

    void submit_frame() {
        impl_->submit_frame();
    }

    [[nodiscard]] RHIRenderPass *create_render_pass(const RenderPassCreation &render_pass_creation) {
        return impl_->create_render_pass(render_pass_creation);
    }

    void destroy_render_pass(RHIRenderPass *render_pass) {
        impl_->destroy_render_pass(render_pass);
    }

    [[nodiscard]] std::array<DescriptorSetLayout *, max_descriptor_sets_per_shader> create_descriptor_set_layout(void **shaders, uint32_t shaders_count) {
        return impl_->create_descriptor_set_layout(shaders, shaders_count);
    }

    void bind_pipeline(const handle_ty pipeline) noexcept {
        impl_->bind_pipeline(pipeline);
    }

    RHIPipeline *get_pipeline(const PipelineState &pipeline_state, RHIRenderPass *render_pass) noexcept {
        return impl_->get_pipeline(pipeline_state, render_pass);
    }

    DescriptorSet *get_global_descriptor_set(const string &name) noexcept {
        return impl_->get_global_descriptor_set(name);
    }

    void bind_descriptor_sets(DescriptorSet **descriptor_sets, uint32_t descriptor_sets_num, RHIPipeline *pipeline) noexcept {
        impl_->bind_descriptor_sets(descriptor_sets, descriptor_sets_num, pipeline);
    }

    [[nodiscard]] static Device create_device();

private:
    [[nodiscard]] detail::RawDynamicBuffer create_raw_dynamic_buffer(const Type *logical_type,
                                                                     StoragePrecisionPolicy policy,
                                                                     size_t element_count = 0u,
                                                                     const string &name = "",
                                                                     DynamicBufferLayout layout = DynamicBufferLayout::AOS) const noexcept;

    [[nodiscard]] detail::RawDynamicBuffer create_raw_dynamic_buffer_resolved(const Type *resolved_type,
                                                                              size_t element_count = 0u,
                                                                              const string &name = "",
                                                                              DynamicBufferLayout layout = DynamicBufferLayout::AOS) const noexcept;
};

}// namespace ocarina
