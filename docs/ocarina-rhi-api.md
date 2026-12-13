# Ocarina DSL 接口与资源绑定

本文只说明如何用 C++ DSL 编写 shader，以及从 host 侧上传资源、绑定资源和调用 shader。设备创建和底层命令类型只作为最小使用流程出现；Swapchain 不在本文范围。

相关文档：

- [uniform 与 ABI](ocarina-uniforms.md)
- [DSL 生成流程](ocarina-dsl-example-flow.md)
- [光栅化完整示例](../examples/OcarinaRasterization/README.md)

---

## 1. 最小流程

```cpp
#include "rhi/context.h"
#include "rhi/raster_pipeline.h"
#include "rhi/resources/shader.h"
#include "dsl/dsl.h"

using namespace ocarina;

RHIContext &context = RHIContext::instance();
Device device = context.create_device();
Stream stream = device.create_stream();
```

一次典型的 DSL 任务：

1. 创建 Buffer/Texture，并把 host 数据 upload 到 GPU；
2. 在 Kernel 外部声明值 uniform；
3. 用 `Kernel` lambda 写 shader body；
4. 用 `device.compile` 或 `device.compile_raster` 生成 shader/pipeline；
5. 用 `set` 绑定 uniform，传入资源并 dispatch/draw；
6. `commit()` 提交，必要时 `wait()`。

---

## 2. Kernel

DSL 只有一种入口类型：

```cpp
Kernel<Ret(Args...)>
```

- Kernel 参数是 shader 输入；
- 非 void 返回值是输出；
- 具体生成 compute、vertex 还是 fragment，由编译入口决定。

### 2.1 Compute Kernel

```cpp
Float4 tint; // 在 Kernel 外部声明：自动成为 uniform

Kernel kernel = [&](BufferVar<uint32_t> output) {
    Uint i = dispatch_id();
    output.write(i, cast<uint32_t>(tint.x * 255.f));
};
```

Compute Kernel 返回 `void`，结果写入 Buffer 或 Texture。

### 2.2 Raster Kernel

光栅使用两个 Kernel：

```cpp
Kernel vertex = [&](Float3 position, Float2 uv) -> Float2 {
    position() = make_float4(position, 1.f); // SV_Position
    return uv;                               // TEXCOORD0 varying
};

Kernel fragment = [&](Float2 uv) {
    target() = make_float4(uv.x, uv.y, 1.f, 1.f); // SV_Target0
};
```

规则：

- `position()` 写 `SV_Position`；
- `target()` 默认写 `SV_Target0`；
- `target(index)` 写 `SV_Target<index>`，用于 MRT 代码生成；
- Vertex 的非 void 返回值是 varying；
- Fragment 的第一个参数接收该 varying。

当前高层 `RasterPipeline::draw` 只接收一个 color target，MRT 还只到代码生成层。

### 2.3 常用内置量

| 表达式 | 含义 |
|---|---|
| `dispatch_idx()` | 当前 dispatch 的像素/线程索引 |
| `dispatch_dim()` | dispatch 维度 |
| `dispatch_id()` | dispatch 的线性 ID |
| `position()` | vertex 的 SV_Position 输出 |
| `target(index)` | fragment 的 SV_Target 输出 |

---

## 3. 资源上传

### 3.1 Buffer

```cpp
auto buffer = device.create_buffer<uint32_t>(count, "values");

stream << buffer.upload(host_values.data())
       << ocarina::commit();
```

常用接口：

| API | 作用 |
|---|---|
| `upload(data, async = true)` | 上传整个 Buffer |
| `upload_sync(data)` | 同步上传 |
| `download(data, async = true)` | 下载整个 Buffer |
| `download_sync(data)` | 同步下载 |
| `byte_set(value, async = true)` | 按字节填充 |
| `reset(async = true)` | 清零 |
| `copy_from(src)` / `copy_to(dst)` | Buffer 之间复制 |
| `reallocate(size)` | 重新分配 |
| `view(offset, size)` | 创建 `BufferView<T>` 子视图 |

```cpp
auto view = buffer.view(offset, count);
stream << view.upload(data) << commit();
```

### 3.2 Texture

```cpp
Texture2D texture = device.create_texture2d(
    {width, height}, PixelStorage::BYTE4, "albedo");

stream << texture.upload(texels.data())
       << ocarina::commit();
```

下载：

```cpp
stream << texture.download(host.data()) << commit();
stream.wait();
```

作为光栅 render target：

```cpp
Texture2D color = device.create_render_target(
    {width, height}, PixelStorage::BYTE4,
    TextureUsageFlags::RenderTarget, "color");

Texture2D depth = device.create_render_target(
    {width, height}, PixelStorage::D32F,
    TextureUsageFlags::DepthStencil, "depth");
```

### 3.3 上传注意事项

- `upload`/`download` 都是命令，按 Stream 顺序执行；需要在 CPU 读取前调用 `wait()`。
- 异步 upload 会在提交阶段拷贝 host 数据，host 指针在 `commit()` 完成前必须保持有效。
- download 的 host 目标内存要一直有效到 `stream.wait()` 完成。
- 不要把栈上的临时数组传给异步 upload：
  ```cpp
  stream << buffer.upload(local_array); // local_array 必须在 commit 前存活
  ```
- 大纹理或频繁更新时，优先复用已有 Buffer/Texture，而不是每次重新创建。

---

## 4. 资源绑定

Ocarina DSL 不需要手动创建 descriptor set。绑定分为以下几类：

| 来源 | 绑定方式 |
|---|---|
| Kernel 外部声明的 `Var` | 值 uniform，通过 `set` 绑定 |
| Kernel 捕获的 Buffer/Texture/Accel/BindlessArray | 自动生成 captured resource |
| Kernel 显式参数 | 调用时作为 argument 传入 |
| 光栅顶点/索引 Buffer | `RasterPipeline::draw` 参数 |

### 4.1 自动捕获资源

把资源声明在 Kernel 外部，并在 lambda 中引用：

```cpp
Buffer<float4> palette = device.create_buffer<float4>(1u, "palette");
Texture2D albedo = device.create_texture2d(
    {width, height}, PixelStorage::BYTE4, "albedo");
Float4 tint; // uniform

Kernel kernel = [&](BufferVar<uint32_t> output) {
    Uint2 idx = dispatch_idx().xy();
    Uint2 dim = dispatch_dim().xy();

    Float4 color = albedo.sample(4, make_float2(0.5f)).as_vec4() * tint;
    color = color * palette.read(0);

    output.write(idx.y * dim.x + idx.x, cast<uint32_t>(color.x * 255.f));
};
```

- `palette` / `albedo` 被捕获后自动进入 captured resources；
- 不需要 `bind`，也不需要为每次 dispatch/draw 重建描述符；
- 资源本身必须存活到 GPU 工作完成。

支持的 captured resource 包括：

- `Buffer<T>` / `Texture2D` / `Texture3D`；
- `BindlessArray`；
- `Accel`。

### 4.2 显式 Kernel 参数

也可以把 Buffer 作为 Kernel 参数，在调用时传入：

```cpp
Kernel kernel = [&](BufferVar<uint32_t> output) {
    output.write(dispatch_id(), 0xff000000u);
};

auto output = device.create_buffer<uint32_t>(count);
auto shader = device.compile(kernel, "write_pixels");
stream << shader(output).dispatch(width, height) << commit();
```

- `BufferVar<T>` 对应 host 侧的 `Buffer<T>`；
- 调用 `shader(output, ...)` 时传入资源；
- 显式参数会进入 argument blob，captured resource 会自动追加。

### 4.3 值 uniform

在 Kernel 外部声明 `Var`，在 `set` 中传入 host 值：

```cpp
Float4 tint;

Kernel kernel = [&](BufferVar<uint32_t> output) {
    output.write(dispatch_id(), cast<uint32_t>(tint.x * 255.f));
};

auto shader = device.compile(kernel, "tint_kernel");
float4 tint_value = {1.f, 0.f, 0.f, 1.f};
shader.set(tint, tint_value);
```

- `set` 按 `Var` 绑定，和参数顺序无关；
- 值类型必须和 shader 字段匹配；
- uniform 必须实际被 shader 使用，否则报错；
- 绑定值在创建 dispatch/draw 命令时快照，之后再 `set` 只影响后续命令；
- 值 uniform 名称默认是 `uniformN`，可在编译前调用 `tint.set_symbol("tint")` 覆盖。

### 4.4 光栅资源

光栅顶点/索引 Buffer 通过 `draw` 传入：

```cpp
stream << pipeline.draw(color, depth, vertices, indices, index_count)
       << commit();
```

Fragment 捕获的 Texture、Buffer 会自动进入 pipeline 的资源块，不需要额外 bind。

---

## 5. Compute Shader 调用

```cpp
const uint32_t width = 256;
const uint32_t height = 256;

auto output = device.create_buffer<uint32_t>(width * height, "output");
Float4 tint;

Kernel kernel = [&](BufferVar<uint32_t> output) {
    Uint2 idx = dispatch_idx().xy();
    Uint2 dim = dispatch_dim().xy();
    Uint pixel = idx.y * dim.x + idx.x;

    Float4 color = tint;
    output.write(pixel, cast<uint32_t>(color.x * 255.f));
};

auto shader = device.compile(kernel, "compute_tint");

float4 tint_value = {1.f, 0.5f, 0.f, 1.f};
shader.set(tint, tint_value);

stream << shader(output).dispatch(width, height)
       << ocarina::commit();
stream.wait();
```

- `dispatch(x, y)` 或 `dispatch(uint2/uint3)`；
- 下载结果用 `output.download_sync(data)` 或 `download` + `wait()`。

---

## 6. RasterPipeline 调用

```cpp
Float4x4 view_projection;
float4x4 view_projection_value;
Float4 tint;
float4 tint_value = {1.f, 0.5f, 0.f, 1.f};
Texture2D albedo;

Kernel vertex = [&](Float3 position, Float2 uv) -> Float2 {
    position() = view_projection * make_float4(position, 1.f);
    return uv;
};

Kernel fragment = [&](Float2 uv) {
    Float4 texel = albedo.sample(4, uv).as_vec4();
    target() = texel * tint;
};

RasterPipeline pipeline = device.compile_raster(
    vertex, fragment, {}, "raster");

pipeline.set(view_projection, view_projection_value);
pipeline.set(tint, tint_value);

stream << pipeline.draw(color, depth, vertices, indices, index_count)
       << ocarina::commit();
```

### 6.1 `RasterPipelineDesc`

```cpp
RasterPipelineDesc desc;
desc.vertex_stride = 0;
desc.topology = PrimitiveType::TRIANGLES;
desc.depth_test = true;
desc.depth_write = true;
desc.depth_compare = SamplerCompareFunc::L;
desc.blend_enable = false;
```

`vertex_attributes` 为空时会按 vertex Kernel 的参数顺序自动推导：

```cpp
Kernel vertex = [&](Float3 position, Float2 uv) -> Float2 { ... };
```

会推导成：

- location 0：`FLOAT3`，offset 0；
- location 1：`FLOAT2`，offset 12；
- `vertex_stride = 20`。

需要自定义布局时，显式填写 `desc.vertex_attributes` 和 `desc.vertex_stride`。

### 6.2 Draw

```cpp
draw(color, depth,
     vertex_buffer, index_buffer,
     index_count,
     index_32bit = true,
     clear = true,
     clear_color = {0, 0, 0, 1},
     clear_depth = 1.f,
     first_index = 0,
     vertex_offset = 0);
```

- `depth` 可以传不带深度附件的默认 `Texture2D`；
- `clear=true` 先清空目标，`false` 表示 load；
- `first_index` / `vertex_offset` 用于共享 Buffer 的多段 draw；
- `draw` 会快照当前的 uniform 和 captured resource。

---

## 7. Uniform 与 ABI 摘要

详细规则见 [ocarina-uniforms.md](ocarina-uniforms.md)。

| 类别 | DSL 声明 | 绑定 |
|---|---|---|
| 值 uniform | Kernel 外部 `Var` | `shader.set` / `pipeline.set` |
| captured resource | Kernel 捕获的 Buffer/Texture/Accel | 自动 |
| 显式参数 | Kernel 参数 | `shader(args...)` |
| 光栅几何 | 顶点/索引 Buffer | `pipeline.draw` |

约束：

- Raster 值 uniform 使用 push constants，当前上限 **128 字节**；vertex 字段优先，fragment 追加。
- Compute/raytracing 值 uniform 使用 set 2 的动态 UBO。
- Raster captured resource 使用 set 1；compute/raytracing 随 argument blob 提交。
- 资源绑定和值 uniform 都不需要手写 descriptor set。

---

## 8. 提交与同步

```cpp
stream << buffer.upload(data)
       << shader(output).dispatch(64, 64)
       << buffer.download_sync(result.data())
       << ocarina::commit();

stream.wait();
```

- 同一个 Stream 中的 upload、dispatch、draw 按入队顺序执行；
- `commit()` 提交当前批次；
- `stream.wait()` 等待该 Stream 完成；
- 需要显式 GPU 顺序点时使用 `synchronize()`。

---

## 9. 检查清单

- Compute Kernel 返回 `void`，结果写入 Buffer/Texture。
- Raster 必须写 `position()`，fragment 必须写 `target()`。
- Vertex 的非 SV 返回值要与 Fragment 第一个参数类型一致。
- 在 Kernel 外部声明的 `Var` 才会成为 uniform，并且必须实际被使用。
- `set` 的 host 值类型必须与 uniform 字段匹配。
- upload 的 host 数据在 `commit()` 完成前保持有效。
- Buffer/Texture/Accel 等资源包装保持存活到 GPU 工作完成。
- 当前高层 raster draw 只支持一个 color target，MRT 只到代码生成层。
