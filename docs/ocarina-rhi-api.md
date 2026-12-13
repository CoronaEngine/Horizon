# Ocarina RHI 对外接口文档

本文总结当前 Ocarina RHI 的消费端公开接口。范围包括：

- 设备与后端上下文；
- Buffer、Texture、BindlessArray、Accel、Mesh 等资源；
- Ocarina DSL 的 Kernel 编译；
- 计算 Shader 与 Vulkan RasterPipeline；
- Stream / Command 的录制与提交；
- Swapchain；
- uniform 与 captured resource 的 ABI 约定。

不展开后端 `Device::Impl`、Vulkan 内部分配器以及 RenderPass/DescriptorSet 等低层兼容接口。

相关文档：

- [uniform、输入输出与 ABI](ocarina-uniforms.md)
- [Ocarina DSL 生成流程](ocarina-dsl-example-flow.md)
- [光栅化示例](../examples/OcarinaRasterization/README.md)
- 公开头文件：`src/rhi/`、`src/dsl/`

---

## 1. 总体结构

Ocarina RHI 以 handle 为基础，C++ 包装类型负责 RAII：

```text
RHIContext
  └─ Device
      ├─ Stream ── CommandBatch / Command
      ├─ Buffer<T> / Texture2D / Texture3D
      ├─ BindlessArray / Accel / RHIMesh
      ├─ Shader<void(Args...)>          // compute / ray tracing
      └─ RasterPipeline                 // vertex + fragment
          └─ Swapchain                  // window presentation
```

- 所有资源包装都继承 `RHIResource`，不可拷贝、可以移动。
- 包装析构时销毁对应设备资源。
- 命令通过 `Stream` 入队，由命令池管理；调用方不应 `delete` 命令对象或长期跨帧保存。
- 后端由 `RHIContext` 加载。当前光栅化后端是 Vulkan；需要支持 graphics 的 Vulkan 队列和 `VK_KHR_swapchain`。

常用头文件：

| 接口 | 头文件 |
|---|---|
| 上下文/设备 | `rhi/context.h`、`rhi/device.h` |
| 计算 Shader | `rhi/resources/shader.h` |
| 光栅管线 | `rhi/raster_pipeline.h` |
| 命令 | `rhi/command.h`、`rhi/command_queue.h` |
| Stream | `rhi/resources/stream.h` |
| Buffer | `rhi/resources/buffer.h` |
| Texture | `rhi/resources/texture.h` |
| Bindless | `rhi/resources/bindless_array.h` |
| 加速结构 | `rhi/rtx/accel.h` |
| Mesh | `rhi/rtx/mesh.h` |
| 窗口呈现 | `rhi/swapchain.h` |
| DSL | `dsl/dsl.h` |

---

## 2. 初始化

```cpp
#include "rhi/context.h"
#include "rhi/resources/shader.h"
#include "rhi/raster_pipeline.h"
#include "rhi/swapchain.h"
#include "dsl/dsl.h"

using namespace ocarina;

RHIContext &context = RHIContext::instance();
Device device = context.create_device();
Stream stream = device.create_stream();
```

`RHIContext` 负责：

- 定位并加载后端模块；
- 管理 runtime/cache 目录；
- 创建 `Device`；
- 缓存编译产物（具体缓存策略由后端决定）。

`Device` 提供的能力查询：

```cpp
device.supports_ray_queries();
device.supports_raytracing();
device.trace_capabilities();
device.supports_bc7_textures();
device.supports_int64_atomics();
device.supports_native_float32_fma();
device.precision_caps();
```

---

## 3. Device 创建接口

### 3.1 Buffer

```cpp
auto buffer = device.create_buffer<float>(element_count, "name");
auto byte_buffer = device.create_byte_buffer(byte_count, "name");
auto dynamic = device.create_dynamic_buffer<float>(policy, count, "name");
auto exported = device.create_exported_buffer<float>(count, "name");
```

- `create_buffer<T>(count)` 按元素数量创建。
- `create_exported_buffer<T>` 创建可导出 OS handle 的外部内存 Buffer。
- `create_dynamic_buffer<T>` 用于需要动态扩容的 GPU 缓冲。
- `create_buffer<T>(size, stream)` 保留给带 stream 的低层创建路径。

### 3.2 Texture

```cpp
Texture2D color = device.create_render_target(
    {800, 600}, PixelStorage::BYTE4, TextureUsageFlags::RenderTarget, "color");

Texture2D depth = device.create_render_target(
    {800, 600}, PixelStorage::D32F, TextureUsageFlags::DepthStencil, "depth");

Texture2D texture = device.create_texture2d(
    {1024, 1024}, PixelStorage::BYTE4, "albedo");
```

- `create_texture2d`/`create_texture3d` 创建普通纹理。
- `create_render_target` 是带 `TextureUsageFlags` 的便捷入口。
- `create_texture2d_from_external` 包装外部图像。
- `create_swapchain` 创建可呈现的交换链。

### 3.3 Stream / Bindless / Accel / Mesh

```cpp
Stream stream = device.create_stream();
BindlessArray bindless = device.create_bindless_array();
Accel scene = device.create_accel(AccelUsageTag::FAST_TRACE);
RHIMesh mesh = device.create_mesh(vertices, indices);
```

### 3.4 Shader 编译

```cpp
auto shader = device.compile(kernel, "my_shader");
RasterPipeline pipeline = device.compile_raster(vertex, fragment, {}, "my_raster");
```

对应异步版本：

```cpp
auto shader_task = device.async_compile(std::move(kernel), "my_shader");
auto raster_task = device.async_compile_raster(std::move(vertex), std::move(fragment), {}, "my_raster");
```

异步编译返回值由设备后端的任务类型承载；提交/等待方式与普通 compute 任务一致。

`compile` 的 `ShaderTag` 默认是 `CS`；公开枚举包括 `CS`、`VS`、`FS`、`GS`、`TS`。通过 DSL 生成光栅管线时应使用 `compile_raster`，由它同时生成 VS/FS。`ShaderCompileOptions` 可配置：

- `trace_mode`：`Auto` / `RayQuery` / `RayTracingPipeline`；
- `float32_fma_mode`：`Software` / `Native` / `Auto`。

---

## 4. Buffer

`Buffer<T>` 是设备 buffer 的 RAII 包装。

### 4.1 创建与上传

```cpp
auto buffer = device.create_buffer<uint32_t>(count, "values");

stream << buffer.upload(host_values.data())
       << ocarina::commit();
```

常用命令：

| API | 作用 |
|---|---|
| `upload(data, async = true)` | 从 host 内存上传整个 Buffer |
| `upload_sync(data)` | 同步上传 |
| `download(data, async = true)` | 下载整个 Buffer |
| `download_sync(data)` | 同步下载 |
| `byte_set(value, async = true)` | 按字节填充 |
| `reset(async = true)` | 清零 |
| `copy_from(src)` / `copy_to(dst)` | Buffer 之间复制 |
| `reallocate(size)` | 重新分配并保留资源包装 |
| `view(offset, size)` | 创建 `BufferView<T>` 子视图 |

`BufferView<T>` 用于共享同一个 buffer 的区间：

```cpp
auto view = buffer.view(offset, count);
stream << view.upload(data) << commit();
```

### 4.2 在 Shader 中使用

Buffer 可以作为 Kernel 参数，也可以被 Kernel 捕获：

```cpp
Kernel kernel = [&](BufferVar<uint32_t> output) {
    Uint i = dispatch_id();
    output.write(i, i * 2u);
};
```

捕获的 Buffer 会作为 captured resource 自动生成描述符，不需要手动绑定。

---

## 5. Texture

### 5.1 上传与下载

```cpp
Texture2D texture = device.create_texture2d(
    {width, height}, PixelStorage::BYTE4, "texture");

stream << texture.upload(texels.data());
stream << texture.download(host.data());
```

`upload`/`download` 返回 Texture 命令；`*_sync` 为同步版本。

### 5.2 Render Target

```cpp
Texture2D color = device.create_render_target(
    {width, height}, PixelStorage::BYTE4,
    TextureUsageFlags::RenderTarget, "color");

Texture2D depth = device.create_render_target(
    {width, height}, PixelStorage::D32F,
    TextureUsageFlags::DepthStencil, "depth");
```

`RasterPipeline::draw` 接收 `Texture2D` color 和 depth；颜色格式由 color texture 决定。depth 可以传入一张不带深度附件的默认 `Texture2D`。当前基础使用模式为单 color attachment。

### 5.3 在 Kernel 中采样/读写

被捕获的 `Texture2D`/`Texture3D` 在 DSL 中可直接使用：

```cpp
Texture2D albedo;
Kernel fragment = [&](Float2 uv) {
    Float4 color = albedo.sample(4, uv);
    target() = color;
};
```

- 采样/读写的资源绑定由 captured resource 自动完成。
- 纹理与 Buffer 一样，不需要为每次 draw 手动创建 descriptor set。

---

## 6. Bindless、Accel 与 Mesh（高级）

### 6.1 BindlessArray

```cpp
BindlessArray bindless = device.create_bindless_array();
size_t texture_slot = bindless.emplace(texture);
size_t buffer_slot = bindless.emplace(buffer);

stream << bindless.upload_handles() << commit();
```

Kernel 中可以通过 slot 取纹理/Buffer 视图：

```cpp
Kernel kernel = [&](Uint index) {
    auto tex = bindless.tex2d_var(index);
    // ...
};
```

`BindlessArray` 是全局 set 0 的一部分；最多槽位由 `BindlessArray::max_slot_num()` 决定。

### 6.2 Accel / RHIMesh

```cpp
RHIMesh mesh = device.create_mesh(vertices, indices);
Accel scene = device.create_accel();
scene.add_instance(std::move(mesh), transform);

stream << scene.build_bvh() << synchronize() << commit();
```

Kernel 中可捕获 `Accel` 并调用 `trace_closest`/`trace_occlusion`：

```cpp
Kernel kernel = [&](BufferVar<uint32_t> output) {
    Ray ray = make_ray(origin, direction);
    auto hit = scene.trace_closest(ray);
    // ...
};
```

能力检查：

```cpp
if (!device.supports_ray_queries()) {
    // 不支持 inline ray query
}
```

---

## 7. Ocarina DSL Kernel

当前只有一个统一的入口类型：

```cpp
Kernel<Ret(Args...)>
```

它描述一个 shader body：

- 参数是入口输入；
- 非 void 返回值是入口输出；
- 具体变成 compute、ray tracing、vertex 还是 fragment，由编译入口决定；
- `position()`、`target()`、`shared()` 等语义节点在构建 AST 时直接生成。

### 7.1 Compute Kernel

```cpp
Float4 tint; // lambda 外部定义，自动成为 uniform

Kernel kernel = [&](BufferVar<uint32_t> output) {
    Uint2 idx = dispatch_idx().xy();
    Uint2 dim = dispatch_dim().xy();
    Uint pixel = idx.y * dim.x + idx.x;

    Float3 color = make_float3(0.5f) * tint.xyz();
    output.write(pixel, cast<uint32_t>(color.x * 255.f));
};
```

`Device::compile` 返回：

```cpp
Shader<void(Buffer<uint32_t>)> shader = device.compile(kernel, "compute");
```

要求 compute Kernel 返回 `void`；结果通过 Buffer/Texture 写入。

### 7.2 Raster Kernel

Raster 使用两个 `Kernel`：

```cpp
Kernel vertex = [&](Float3 position, Float2 uv) -> Float2 {
    position() = make_float4(position, 1.f);
    return uv; // 非 SV 输出：传给 fragment 的 varying
};

Kernel fragment = [&](Float2 uv) {
    target() = make_float4(uv.x, uv.y, 1.f, 1.f);
};
```

`Device::compile_raster` 生成匹配的 vertex/fragment Slang，并创建 `RasterPipeline`：

```cpp
RasterPipeline pipeline = device.compile_raster(
    vertex, fragment, {}, "my_raster");
```

### 7.3 `position()`、`target()` 与 MRT

- `position() = clip_pos`：写 `SV_Position`。
- `target() = color`：写 `SV_Target0`。
- `target(index) = color`：写 `SV_Target<index>`，用于 MRT 代码生成。
- Vertex 的非 void 返回值是 `TEXCOORD0` varying；Fragment 的同类型参数接收该 varying。

说明：当前 DSL/Slang 生成层支持多个 `target(index)` 输出；高层 `RasterPipeline::draw` 目前仍只接收一个 color target，MRT 还没有暴露成高层多颜色附件接口。

---

## 8. Compute Shader 调用

### 8.1 参数与捕获资源

```cpp
auto buffer = device.create_buffer<uint32_t>(count);
Texture2D texture = device.create_texture2d(...);

Kernel kernel = [&](BufferVar<uint32_t> output, Uint value) {
    output.write(dispatch_id(), value);
    // texture 被捕获，自动加入 captured resources
    auto texel = texture.sample(4, make_float2(...));
};
```

支持的显式参数包括：

- `Buffer<T>` / `BufferView<T>` / dynamic buffer；
- `Texture2D` / `Texture3D`；
- `BindlessArray`；
- `Accel`；
- POD/结构体值。

`Shader::operator()` 会把显式参数编码为 argument blob，并把 Kernel 捕获的纹理、Buffer、Accel 追加到 captured resource 区域：

```cpp
auto shader = device.compile(kernel, "kernel");

auto output = device.create_buffer<uint32_t>(count);
stream << shader(output, 42u).dispatch(64, 64) << commit();
```

### 8.2 Uniform

```cpp
Float4 tint;

Kernel kernel = [&](BufferVar<uint32_t> output) {
    output.write(dispatch_id(), cast<uint32_t>(tint.x));
};

auto shader = device.compile(kernel, "kernel");
float4 tint_value = {1.f, 0.f, 0.f, 1.f};
shader.set(tint, tint_value);
```

- `set` 按 `Var` 绑定，不依赖参数顺序。
- 值类型必须与 shader uniform 字段完全匹配。
- 绑定值在 `operator()` 创建 dispatch 命令时快照。
- 绑定未被 shader 使用的 Var 会报错。

### 8.3 Dispatch

```cpp
stream << shader(output).dispatch(64, 64)
       << ocarina::commit();
```

`dispatch` 支持：

```cpp
dispatch(uint x, uint y = 1, uint z = 1);
dispatch(uint2 dim);
dispatch(uint3 dim);
```

---

## 9. RasterPipeline

### 9.1 编译

```cpp
RasterPipeline pipeline = device.compile_raster(
    vertex, fragment, {}, "raster");
```

### 9.2 Uniform

```cpp
Float4 tint;
float4 tint_value = {1.f, 1.f, 1.f, 1.f};
pipeline.set(tint, tint_value);
```

与 compute 相同：

- 按 `Var` 绑定；
- 类型必须匹配；
- `draw` 时快照 uniform 和 captured resource；
- `set` 之后只影响后续 draw。

### 9.3 `RasterPipelineDesc`

```cpp
RasterPipelineDesc desc;
desc.vertex_stride = 0;
desc.vertex_attributes = {};
desc.topology = PrimitiveType::TRIANGLES;
desc.depth_test = true;
desc.depth_write = true;
desc.depth_compare = SamplerCompareFunc::L;
desc.blend_enable = false;
```

| 字段 | 含义 |
|---|---|
| `vertex_stride` | 顶点字节跨度 |
| `vertex_attributes` | 属性 location/offset/format |
| `topology` | 图元拓扑 |
| `depth_test` / `depth_write` | 深度测试/写入 |
| `depth_compare` | 深度比较函数 |
| `blend_enable` | 是否启用颜色混合 |

如果 `vertex_attributes` 为空，`compile_raster` 会按 vertex Kernel 的参数顺序自动推导顶点 ABI：

- 每个参数对应一个 attribute；
- 按声明顺序紧排；
- `Float`/`Float2..4`、`Uint`/`Uint2..4` 映射到 `VertexFormat`；
- 也可显式填写 `vertex_attributes` 覆盖自动推导。

### 9.4 Draw

```cpp
stream << pipeline.draw(
    color, depth,
    vertex_buffer, index_buffer, index_count)
       << ocarina::commit();
```

完整签名：

```cpp
draw(const Texture2D &color, const Texture2D &depth,
     handle_ty vertex_buffer, handle_ty index_buffer,
     uint32_t index_count, bool index_32bit = true,
     bool clear = true, float4 clear_color = {0,0,0,1},
     float clear_depth = 1.f,
     uint32_t first_index = 0,
     int32_t vertex_offset = 0);
```

也支持直接传 `Buffer<TV>`/`Buffer<TI>` 的 typed overload。

行为：

- `depth` 可以是不带深度附件的默认 `Texture2D`。
- `index_32bit` 选择 16/32 位索引。
- `clear=true` 先清空目标；否则 load 原有内容。
- `first_index` 和 `vertex_offset` 支持共享 buffer 的多次 draw。
- `draw` 返回 `RasterDrawCommand`，命令会保存本次 draw 的 uniform/resource 快照。
- render pass、framebuffer 和 graphics pipeline 按 `(color, depth)` 附件组合惰性创建；同一 pipeline 可以绘制到不同尺寸/格式的兼容目标。

---

## 10. Stream、Command 与同步

### 10.1 入队

```cpp
Stream stream = device.create_stream();

stream << buffer.upload(data)
       << shader(output).dispatch(64, 64)
       << ocarina::commit();
```

`Stream::operator<<` 支持：

- `Command *`；
- `CommandBatch`；
- `Commit`；
- `std::function<void()>`（host callback）；
- 由上述对象组成的 `tuple`。

常用命令：

| 命令 | 创建方式 |
|---|---|
| Buffer 上传/下载/复制 | `buffer.upload(...)` 等 |
| Texture 上传/下载/复制 | `texture.upload(...)` 等 |
| Compute dispatch | `shader(args...).dispatch(...)` |
| Raster draw | `pipeline.draw(...)` |
| 同步 | `synchronize()` |
| Host callback | `HostFunctionCommand` |
| BLAS/TLAS | `mesh.build_bvh()`、`accel.build_bvh()` |

### 10.2 提交与等待

```cpp
stream << ocarina::commit();
stream.wait(); // 等待本 stream 已提交工作完成
```

- `commit()` 提交当前命令批次；可带完成回调（参数是后端队列句柄）：
  ```cpp
  stream << commit([](void *) { /* host callback */ });
  ```
- `synchronize()` 是一条显式同步命令，用于需要 GPU 屏障/顺序依赖的场景。
- `Stream::wait()` 阻塞到该 stream 的工作完成。

### 10.3 命令生命周期

- 命令对象来自内部 command pool，由 Stream/命令系统回收。
- 不要 `delete` 命令，也不要在提交后继续修改命令指向的数据。
- `draw`/`dispatch` 已经对 uniform、资源和 clear 状态做快照，因此可以安全地：
  ```cpp
  stream << pipeline.draw(targetA, ...);
  pipeline.set(tint, other);
  stream << pipeline.draw(targetB, ...);
  ```
- 资源包装仍需存活到相关 GPU 工作完成。

---

## 11. Swapchain 与呈现

```cpp
Swapchain swapchain = device.create_swapchain({
    .size = {800, 600},
    .window_handle = native_window,
    .image_count = 3,
    .vsync = true,
});

for (;;) {
    const Texture2D &frame = swapchain.begin_frame(stream);

    stream << pipeline.draw(frame, depth, vertex_buffer, index_buffer, index_count)
           << ocarina::commit();

    swapchain.end_frame(stream); // wait + present
}
```

接口：

| API | 说明 |
|---|---|
| `begin_frame(Stream&)` | 获取下一张可绘制图像 |
| `image()` | 当前 acquire 的图像 |
| `end_frame(Stream&)` | 等待命令完成并 present |
| `readback(void*)` | 在 present 前拷回当前图像 |
| `size()` | 交换链尺寸 |

`SwapchainDesc`：

```cpp
uint2 size = {800, 600};
uint64_t window_handle = 0;
uint32_t image_count = 3;
bool vsync = false;
```

平台差异：

- 当前 Vulkan 实现的 swapchain surface 只支持 Win32 `HWND`；
- 非 Windows 平台调用会明确报“Swapchain presentation is only implemented for Win32”。

无窗口验证可先渲染到 `create_render_target(...)`，再通过 `download`/`readback` 获取结果，不要求 swapchain。

---

## 12. Uniform / Resource ABI 摘要

详细规则见 [ocarina-uniforms.md](ocarina-uniforms.md)。

| 类别 | 声明方式 | ABI |
|---|---|---|
| uniform | Kernel 外部定义的 `Var` | Raster：push constants；Compute：set 2 动态 UBO |
| input | Kernel 参数 | Raster：vertex attribute / varying；Compute：argument blob |
| output | 返回值 / `position()` / `target()` | Raster：SV_Position/SV_Target；Compute：通过 Buffer/Texture 写入 |
| captured resource | Kernel 捕获的 Texture/Buffer/Accel/Bindless | 自动描述符，无需手动 bind |
| bindless | 设备全局 BindlessArray | set 0 |

约束：

- Raster 值 uniform 共享一个 push constant 块，当前上限为 **128 字节**；vertex 字段优先，fragment 追加。
- Compute/raytracing 值 uniform 使用 set 2 的动态 UBO。
- Raster captured resource 使用 set 1 的 `OcarinaResources`，每项 16 字节 slot。
- Compute/raytracing 的 captured resource 随 argument blob 提交，不需要手动 bind。
- `Shader::set` / `RasterPipeline::set` 只处理值 uniform；资源绑定通过捕获自动完成。
- uniform 名称由 DSL 自动生成（`uniformN`），可在编译前用 `Var::set_symbol("name")` 覆盖。

---

## 13. 使用检查清单

1. **设备能力**
   - 光栅化需要支持 graphics 的 Vulkan 队列；
   - 窗口呈现需要 `VK_KHR_swapchain` 和有效 native window；
   - 光追/ray query 先检查 `device.supports_*`。

2. **资源生命周期**
   - Buffer/Texture/Accel/Mesh/Stream 等包装保持存活到 GPU 工作完成；
   - 不要提前销毁命令仍在引用的资源。

3. **Shader 编译**
   - Compute Kernel 返回 `void`；
   - Raster 必须提供 vertex `position()` 和 fragment `target()`；
   - Vertex 的非 SV 返回值与 Fragment 的第一个参数类型一致；
   - vertex 参数顺序/类型要与顶点 buffer stride 对齐，或显式填写 `RasterPipelineDesc`。

4. **Uniform**
   - 外部 `Var` 才会成为 uniform；
   - `set` 的类型必须与 shader 字段完全一致；
   - uniform 必须实际被至少一个相关 stage 使用。

5. **同步**
   - 上传/下载、dispatch、draw 通过同一个 Stream 保序；
   - 跨 stream 或 CPU 读取前调用 `wait()` 或使用 `synchronize()`；
   - `swapchain.end_frame(stream)` 会等待并 present。

---

## 14. 参考入口

- 设备/资源：[`src/rhi/device.h`](../src/rhi/device.h)
- 计算 Shader：[`src/rhi/resources/shader.h`](../src/rhi/resources/shader.h)
- 光栅管线：[`src/rhi/raster_pipeline.h`](../src/rhi/raster_pipeline.h)
- 交换链：[`src/rhi/swapchain.h`](../src/rhi/swapchain.h)
- 命令：[`src/rhi/command.h`](../src/rhi/command.h)
- Stream：[`src/rhi/resources/stream.h`](../src/rhi/resources/stream.h)
- DSL：[`src/dsl/dsl.h`](../src/dsl/dsl.h)
- 光栅示例：[`examples/OcarinaRasterization/example_ocarina_rasterization.cpp`](../examples/OcarinaRasterization/example_ocarina_rasterization.cpp)
- uniform ABI：[`docs/ocarina-uniforms.md`](ocarina-uniforms.md)
- DSL 流程：[`docs/ocarina-dsl-example-flow.md`](ocarina-dsl-example-flow.md)
