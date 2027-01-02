# Horizon

Ocarina 的 C++ EDSL 构建着色器 AST，生成 Slang 并编译为 SPIR-V。
主机端只通过 [Horizon.h](include/Horizon.h) 的公开接口访问 HardwareWrapper，
由 Horizon 创建资源、查询能力并提交计算、光栅和光追命令。

### 从 Kernel 到 GPU

应用直接使用 [Horizon.h](include/Horizon.h) 创建资源、管线和执行器。Ocarina 提供着色器编译结果、参数布局及每次调用的数据。当前着色器以 Vulkan 为目标，Slang 中的 `vk::` 标注规定资源绑定和数据布局。

完整的最小示例见 [EDSL 安装包测试](tests/package/edsl.cpp)。下面的片段假定 `kernel` 向缓冲区写入给定整数加一的结果，`out` 是一个可存储至少一个 `uint` 的 `HardwareBuffer`。

```cpp
using namespace ocarina;
auto code = compile_kernel(kernel, ComputePipeline<>::capabilities(), "increment");
ComputePipeline<> pipeline{code.variant().compute};
HardwareExecutor gpu;
const auto args = code.encode(1u, out, 41u);
for (const auto &part : args.parts) {
    gpu << pipeline.dispatch(part.groups, part.push, args.bindings, args.uniform,
                             args.arguments, args.address_offset, args.pointers);
}
gpu.commit().wait();
```

- **分支与参数**　每次调用先用 `variant()` 求值主机分支，按当前程序的变体选择或复用原生管线。再用 `encode()` 打包本次参数。遍历全部 `parts` 可处理超过单次工作组数量限制的网格。
- **批量变体准备**　已知需要哪些 host 分支组合时，可以先用 `program.prepare_variants(count, setup, workers)` 在调用线程按顺序设置条件，再并行链接缺失的变体；完成后仍用 `variant()` 取当前变体。`setup` 执行期间及函数返回前不要修改 host 条件；`workers=0` 自动选择线程数。`RasterProgram` 提供相同接口。
- **缓冲区**　用 `HardwareBuffer::deviceLocal` 分配设备存储。参数可直接传原生缓冲区。用 `Buffer<T>::view()` 按元素切片，用 `ByteBuffer::view()` 按字节切片。`DynamicBuffer<T>` 描述精度和 AOS 或 SOA 布局，主机编解码交给 `HostDynamicBuffer<T>`。用 `StoragePrecisionPolicy` 指定存储精度，`ComputePipeline<>::capabilities().shaderFloat16` 表示原生半精度能力。
- **计数与绑定表**　`CountedBuffer` 使用载荷末尾的 4 字节对齐计数器，首次追加前由应用清零。已满时 `push_back` 返回 `UINT32_MAX`。绑定表删槽会压紧索引。再次编码前须恢复捕获时的槽位数量或重新构建 Kernel。
- **设备能力**　`ComputePipeline<>::capabilities()` 返回设备本地堆总字节数 `deviceLocalMemoryBytes` 和各表实际容量 `bindlessCapacity`。用 `RuntimeShaderLayout` 的集合编号索引容量，2D 和 3D 纹理共用采样表。用 `HardwareImage::supportsFormat(format, usage, linearFiltering)` 查询二维格式支持。
- **图像**　默认使用最近点采样和重复寻址。需要线性过滤和镜像重复时，请在 `CreateInfo` 中设置 `linearFiltering` 和 `mirroredRepeat`。用 `HardwareImage::Usage` 指定访问用途，通过 `viewInfo()` 和 `transferByteSize()` 查询当前视图。`sample()` 要求图像支持采样。
- **纹理绑定**　`encode()` 要求实际访问的纹理参数具有对应的视图，未使用的普通纹理参数可以留空。Bindless 表在插入或替换纹理时要求有效的采样视图。着色器直接访问纹理，应用应在调用前处理可选资源，或绑定有效的占位图像。
- **二维纹理采样**　`texture.sample(uv, TextureSampler::PointClamp)` 和 `texture.sample(uv, TextureSampler::LinearClamp)` 使用归一化坐标，分别在第 0 级做最近点和双线性采样，返回 `float4`。可在同一内核中混用，两者均将越界坐标限制到图像边缘。`texture.sample(4u, uv)` 继续使用图像的默认采样器。
- **二维纹理 Gather**　`texture.gather<2>(uv)` 取双线性覆盖的四个纹素的蓝色通道，按左下、右下、右上、左上返回，越界时取边缘值。通道编号为 0 到 3，默认为 0。对浮点或归一化纹理使用默认返回类型 `float4`，对无符号整数纹理使用 `texture.gather<0, uint4>(uv)` 保留整数精度。
- **纹素读写**　`read<T>(pixel)` 和 `write(pixel, value)` 使用图像范围内的整数坐标，也可写成 `read<T>(x, y)`、`write(x, y, value)`，三维纹理增加 `z` 坐标。每次访问一个纹素，写入会覆盖整个纹素，未提供的通道填零。只读时优先使用采样视图直接加载，只有存储视图时可直接读取。同一参数既读又写时使用存储视图。按字节寻址请使用 `ByteBuffer`。
- **只读纹理输入**　当计算内核的输入纹理都能采样时，可设置 `ShaderCompileOptions::sampled_texture_inputs`，省去每次读取时选择视图的分支。此时只读纹理必须有采样视图，绑定时会检查。内核中存在同时读写的纹理时，整个内核自动沿用通用读取路径。
- **传输与同步**　将 `buffer.fill(byte, offset, size)`、`copyTo` 和着色器命令排入同一个 `HardwareExecutor`。缓冲区填充和复制省略长度时处理剩余字节，显式长度为零时不执行。不同格式的非压缩颜色图像仅在单像素字节数相同时支持按位复制。需要在 CPU 读取结果时，先提交并等待完成，再调用映射缓冲区的 `copyToData`。主机任务和异常由应用调度，跨执行器依赖使用 `wait(&producer)`。
- **光追**　未指定实例 ID 时使用输入序号，显式零仍为零。索引三元组之间有填充时，设置 `TriangleRange::triangleStride` 为记录的字节步幅。设备支持 `accelerationStructureCompaction` 时，可在静态构建时启用 `allowCompaction`，该构建命令只可入队一次。执行 `gpu.commit().wait()` 后再排入 `gpu << scene.compact()`。更新或压缩后已有绑定保留原场景，使用新版本时需重新绑定。
- **光栅与显示**　`compile_raster` 提供顶点和片元着色器。图形状态、`RasterPipeline<>` 和 `HardwareDisplayer` 由应用创建。参见[光栅示例](examples/OcarinaRasterization/README.md)。

旧的设备、队列和资源工厂接口已移除。已有代码请将 `subview()` 改为 `view()`，将 `load2/3/4` 改为 `load<N>`，将 `List` 和 `create_list` 改为直接构造 `CountedBuffer`。升级时请使用干净的安装目录，重新编译调用方。

Ocarina 的源码目录已合并到 `src/`。
共享日志由 `src/logging/` 提供，Ocarina 的结构体布局 tuple 位于 `src/core/tuple.h`。

### 在 Ocarina 中调用 HLSL、GLSL 和 Slang 函数

将函数库注册到编译 EDSL 的 C++ 目标。下面的例子使用[安装包测试](tests/package)里的
[`scale.slang`](tests/package/shaders/scale.slang)。安装包用户先调用
`find_package(Horizon CONFIG REQUIRED)` 并链接 `Horizon::ocarina-native`。

```cmake
ocarina_shader_library(my_renderer
    BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
    ALIAS package_math
    FILES shaders/scale.slang)
```

```cpp
#include "dsl/compiler/compute.h"
#include OCARINA_SHADER(shaders/scale.slang)

using namespace ocarina;
Kernel scale = [](BufferVar<uint> input, BufferVar<uint> output) {
    Uint i = dispatch_id();
    output.write(i, shader_library::package_math::scaleValue(input.read(i)));
};
```

- `FILES` 可列出多个文件。用相对 `BASE_DIR` 的路径包含生成的头文件。`OCARINA_HLSL`、`OCARINA_GLSL` 和 `OCARINA_SLANG` 也可用于包含。默认代理名取自文件名，如 `lighting.hlsl` 对应 `shader_library::lighting_hlsl`。同一程序内每个代理名只注册一次，多个目标最终链接到一起时也要保持唯一。同名文件可分开注册并用单文件 `ALIAS` 指定不同名称。
- 构建时工具反射函数签名，生成 C++ 代理并把预编译 Slang IR 编入目标。库内可用相对路径 `#include`，嵌套依赖改动会触发重新生成。运行时按阶段链接用到的库，无需部署用户 Shader 源文件。切换 Slang SDK 后请重新构建库。
- 函数库使用 Slang 能解析的 `.hlsl`、`.hlsli`、`.glsl` 或 `.slang` 语法。支持按值传递的标量、向量、浮点矩阵和扁平结构体。`static const` 常量通过同名无参函数读取。矩阵沿用 Ocarina 的列向量约定，HLSL `float2x3` 对应 DSL `Float3x2`。
- 入口和绑定由 Ocarina 生成。库函数应适用于 SPIR-V 1.5 基线，避免依赖特定阶段或额外的子组能力。由 Kernel 读写资源并传入数值。库中不能定义 `main` 或阶段入口，不能声明全局资源或通过 `DescriptorHandle` 引入隐式描述符堆。
- 库内应提供函数定义，结构体只包含非静态数据字段。当前不支持 `out`、`inout`、嵌套结构体、`extern` 和依赖其他用户模块的 Slang `import`。

[三语言光栅示例](examples/OcarinaRasterization/README.md#calling-glsl-hlsl-and-slang-functions) 展示了结构体返回、常量读取和调用组合。[GPU 测试](tests/runtime/test_shader_library.cpp) 覆盖计算、光栅、Callable 和主机分支裁剪。

### 编译完整的着色器入口

已有阶段入口时，给 `ocarina_shader_library` 指定 `STAGE compute`、`vertex` 或 `fragment`。构建时会把 SPIR-V 写入生成头文件中的 `std::array<uint32_t, N>`。`ENTRY` 默认为 `main`。下面用[安装包测试中的无资源计算着色器](tests/package/shaders/stage.slang) 演示如何指定其他入口名。

```cmake
ocarina_shader_library(my_renderer STAGE compute ENTRY packageProbe
    ALIAS package_stage FILES shaders/stage.slang)
```

```cpp
#include <Horizon.h>
#include "dsl/api/shader.h"
#include OCARINA_SHADER(shaders/stage.slang)

void run_probe(HardwareExecutor &gpu) {
    const auto &words = ocarina::shader_library::package_stage;
    ComputePipeline<> probe{{.spirv = {words.begin(), words.end()}, .entryPoint = "packageProbe"}};
    gpu << probe.dispatch(ktm::uvec3(1), {});
    gpu.commit().wait();
}
```

管线的入口名要与 `ENTRY` 一致。使用资源或推送常量时，着色器声明和主机端绑定须符合 [Horizon.h](include/Horizon.h) 中的 `RuntimeShaderLayout` 和管线参数布局。

## Windows 构建指南

这份指南适用于第一次接触 CMake 和 Git 子模块的 Windows 开发者。所有命令都在仓库根目录执行。

### 1. 准备工具

完整渲染器的本机验证以 **Windows x64** 为主；`core` 目标族另有 Windows、Linux 和 macOS CI。
Windows 推荐按下面顺序安装；安装后重新打开 PowerShell，使 `PATH` 生效。

- Git：首次获取源码可使用 Git 或下载源码压缩包；构建复用 PATH 中的 Git，缺失时给出安装指引而不是自动安装。
- [Python 3.11 或更高版本](https://www.python.org/downloads/)：首次 Configure 用它创建 `.venv`，并通过 pip 安装 Ninja（见 `build_tools/requirements-build.txt`）。
- CMake **4.0 或更高版本**：需预先安装并能在终端中运行。所有 preset 使用 Ninja；缺少 Ninja 时由 pip 装入项目环境。
- Visual Studio 或 Visual Studio Build Tools：安装“使用 C++ 的桌面开发”、MSVC x64/x86 生成工具和 Windows SDK。项目会自动识别本机已安装的 VS/MSVC，不限定某个 VS 年份。
- Vulkan 开发组件：Vulkan Headers、Loader、Volk 和 VMA 来自 `third_party/` 下的 Git submodule，无需单独安装 Vulkan SDK；Slang 使用按 SHA-256 固定的上游二进制 SDK，由构建脚本下载到 `.workspace/cache/dependencies/`。Windows 构建会部署 `vulkan-1.dll` 和 Slang 运行时；运行时仍需支持所需 Vulkan 功能的 GPU 驱动。Ocarina 通过 HardwareWrapper 管理设备与资源。
- VS Code 和 **CMake Tools** 扩展：仅在使用 VS Code 构建时需要。

先在 PowerShell 运行以下命令。它们都能显示版本号，就说明基础工具已准备好：

```powershell
python --version
cmake --version
```

如果提示“找不到命令”，请检查对应工具是否已安装并加入 `PATH`，然后重新打开终端。
通过根 CMake preset 配置时，会自动创建或复用仓库根目录的 `.venv`，安装
`build_tools/requirements-build.txt` 声明的 Ninja，并初始化 `third_party/` 下的子模块。
首次获取源码时也可以直接执行 `git clone --recurse-submodules --shallow-submodules <url>`。
如果直接运行 `build_tools/dev.py`，用该环境的解释器（无需激活）：

```powershell
.venv\Scripts\python -m pip install -r build_tools\requirements-build.txt
.venv\Scripts\python build_tools\dev.py build HorizonExamples --configuration Debug
```

首次配置包含 Ocarina 的目标时，构建脚本会下载并校验固定版本的 Slang SDK，缓存位于 `.workspace/cache/dependencies/slang/`。只构建 `engine` 时无需 Slang SDK。

Git 是系统前置要求：只复用 PATH 中可用的程序，缺失时给出安装指引，不会自动安装。
Ninja 优先复用构建目录缓存、PATH 或项目环境中的程序，缺失时执行 `python -m pip install ninja` 装入当前环境。
安装只更新当前进程和子进程的 PATH，不修改系统或用户环境变量。Ninja 在配置前准备好；
`status` 只自动准备 Git，`clean` 不安装工具。
安装使用环境内的 `horizon-tools.lock` 加进程锁，多个 preset 同时配置时互斥。
失效的 Ninja 缓存会在配置时替换；`build-fast` 会先刷新环境并重新配置，再启动构建。

项目 `.venv` 是唯一的开发环境：已存在时直接复用（版本低于 3.11 会报错并提示删除重建），
不存在时由 Configure 自动创建并安装依赖，无需激活环境，也不需要任何包管理器。
宿主机不允许仓库内的程序写仓库外缓存时（例如安全软件按程序所在目录限制），
把环境放到仓库外：`-DHORIZON_VENV=<路径>` 或环境变量 `HORIZON_VENV=<路径>`，该路径同样会被自动创建。

CLion 使用 Visual Studio 工具链时，可以直接加载项目的 CMake 配置；依赖准备会识别
项目 `.venv`。新增源码或修改 CMake 后执行 **Reload CMake Project**，再构建所需 target。
同时刷新多个配置时，Horizon 开发脚本会用文件锁串行化子模块更新、Slang SDK 准备和环境
生成；等待中的配置会打印提示，前一个依赖准备流程结束后自动继续。
Ninja + MSVC 构建会保存本次配置的 MSVC 环境，并在每次 C/C++ 编译、链接时加载，
避免 IDE 缓存的旧版 MSVC 头文件或库路径混入构建。编译输出中的头文件依赖提示会
统一为固定格式，保证终端与 CLion 使用不同输出编码时仍能正确触发头文件重编译。
已有构建目录更新到此配置后，先执行 **Reload CMake Project**；编译命令变化会触发重编译。

### 2. VS Code / CMake Tools 构建

安装 VS Code 的 **CMake Tools** 扩展后，建议启用 VS 开发环境，使 IDE 使用正确的工具链：

1. 打开设置，搜索 `CMake: Use VS Developer Environment`，选择 `always`。
2. 或打开“首选项：打开用户设置(JSON)”，加入：

   ```json
   "cmake.useVsDeveloperEnvironment": "always"
   ```

CMake Tools 会单独启动构建进程。项目已为 Ninja + MSVC 的 C/C++ 编译和链接恢复 Visual Studio 环境；
上面的设置仍能使 IDE 启动的其他开发工具获得一致的 MSVC 和 Windows SDK 环境。

接着打开仓库根目录，按 `Ctrl+Shift+P`：

1. 运行 **CMake: Select Configure Preset**，选择一个 `*-debug` preset。
2. 运行 **CMake: Configure**。
3. 在 CMake 的目标列表中选择需要的 target，再运行 **CMake: Build**。

| 使用场景 | 选择的 Debug preset | 构建目录 |
| --- | --- | --- |
| 共享日志、存储和 tuple 基础测试 | `core-debug` | `build/core/debug` |
| Horizon 硬件接口 | `engine-debug` | `build/engine/debug` |
| HorizonExamples | `examples-debug` | `build/examples/debug` |
| Ocarina | `ocarina-debug` | `build/ocarina/debug` |
| Ocarina 的 `test-*` 测试 | `ocarina-tests-debug` | `build/ocarina-tests/debug` |

使用完整的目标族 preset 名，例如 `examples-debug`。每个目标族使用独立目录，切换 preset 后请重新执行 Configure，不要把不同目标族混在同一个构建目录里。

### 3. 用脚本构建

脚本会自动更新 `third_party/` 子模块、准备 Slang SDK、加载 VS 环境并配置 CMake；适合不想操作 IDE 的情况。

```powershell
# 配置 Examples 的 Debug 构建
.venv\Scripts\python build_tools/dev.py configure --configuration Debug --target-family examples

# 配置并构建一个目标；脚本会从目标名自动判断目标族
.venv\Scripts\python build_tools/dev.py build HorizonExamples --configuration Debug

# 已配置过时，快速构建该目标族的全部 target
.venv\Scripts\python build_tools/dev.py build-fast all --configuration Debug --target-family examples
```

把 `examples` 换成 `core`、`engine`、`ocarina` 或 `ocarina-tests`，即可构建相应目标族。`Debug` 的大小写必须保持不变；还可使用 `Release`、`RelWithDebInfo` 和 `MinSizeRel`。

#### 第一次阅读渲染示例

运行 `HorizonExamples` 默认打开 `baseline_raster`。`--help` 列出三个场景的 15 个模式。所有模式均由 Ocarina Kernel 定义阶段入口和资源绑定，窗口入口见 [main.cpp](examples/main.cpp)。

```powershell
cmake --preset examples-release
cmake --build --preset examples-release --target HorizonExamples
$examples = Resolve-Path build/examples/release/bin/Release/HorizonExamples.exe
& $examples --help
& $examples baseline_edsl
& $examples disney_slang
& $examples drawstress_raytrace
```

| 模式 | 从入口阅读的内容 |
| --- | --- |
| `baseline_edsl`、`baseline_slang` | 一次上传 Viking Room 顶点和索引，每帧更新变换矩阵，提交一条索引间接命令。可对照 Ocarina 顶点变换与 [Slang 投影函数](examples/Baseline/Slang/shaders/baseline.slang)。 |
| `disney_edsl`、`disney_slang` | 110 个材质球共享一份网格，一批提交 110 条索引间接命令。片元 Kernel 采样环境贴图，直接光照可由 [Slang BRDF](examples/Disney/Slang/shaders/disney.slang) 计算。 |
| `drawstress_edsl`、`drawstress_slang` | 64,000 个立方体共享 8 个顶点和 36 个索引，按命令编号读取每帧上传的变换矩阵。[Slang 函数库](examples/DrawStress/Slang/shaders/drawstress.slang) 计算角点颜色和投影。 |
| `baseline_ocarina`、`baseline_raytrace` | 载入 Viking Room，为每个像素发出相机射线。命中后插值 UV 并采样模型纹理。[源码](examples/Baseline/Ocarina/example_baseline_ocarina.cpp) |
| `disney_ocarina`、`disney_raytrace` | 110 个实例共用一个球体，用命中的实例编号选择 Disney 材质，从两张 DDS 环境贴图采样漫反射和镜面光照。[源码](examples/Disney/Ocarina/example_disney_ocarina.cpp) |
| `drawstress_ocarina`、`drawstress_raytrace` | 默认 40³ 个立方体共用一份底层加速结构（BLAS）。每帧更新变换和顶层加速结构（TLAS）。[源码](examples/DrawStress/Ocarina/example_drawstress_ocarina.cpp) |
| `baseline_raster` | CPU 按动画时间变换 Viking Room 的顶点，片元 Kernel 根据 UV 采样模型纹理。[源码](examples/Baseline/Raster/example_baseline_raster.cpp) |
| `disney_raster` | 逐个绘制 110 个材质球，根据材质选择清漆变体，片元 Kernel 计算直接光照和环境光照。[源码](examples/Disney/Raster/example_disney_raster.cpp) |
| `drawstress_raster` | 每帧更新 40³ 个立方体的变换矩阵，共用一份 36 个索引的缓冲，提交 64,000 条索引间接绘制命令。[源码](examples/DrawStress/Raster/example_drawstress_raster.cpp) |

`_edsl` 使用 Ocarina 表达式。`_slang` 在同一绘制流程中通过 `#include OCARINA_SLANG(...)` 调用预编译函数库。Disney 和 DrawStress 的间接模式需要设备支持 `shaderDrawParameters`。顶点 Kernel 中的 `draw_id()` 从零开始计数，后端拆批时保持连续，在直接绘制中返回零。使用它会占用额外 4 字节推送常量。

`_ocarina` 自动优先选择 Ray Query，其次选择硬件光追管线，两者均不可用时可使用软件求交。`_raytrace` 显式选择原生 `RayTracingPipeline`，硬件不支持或设置了 `OC_SOFTWARE_TRACE=1` 时报告错误并退出。控制台的 `trace_mode` 显示实际执行路径。

这些模式和独立的 [OcarinaRasterizationExample](examples/OcarinaRasterization/README.md) 共用 [ExampleOutput.h](examples/ExampleOutput.h)。默认通过 `HardwareDisplayer` 在 800 × 600 的窗口中显示。光追示例用 `gpu.commit()` 异步提交，光栅示例用 `gpu.commit().wait()` 等待本帧完成。

将 `OCARINA_SNAPSHOT` 设为图片路径即可无窗截图。程序按动画时间 1 秒的姿态渲染一帧，保存后退出。若该变量未设置或为空，程序会读取旧变量 `OCARINA_RASTER_SNAPSHOT`。清空两者即可恢复窗口显示。

三个 Ocarina 光追场景的 Kernel 直接写入 `StorageImage`。Baseline 将线性颜色写入 `RGBA16_FLOAT`，截图时转回 sRGB。Disney 和 DrawStress 将颜色四舍五入到 8 位后写入 `RGBA8_UNORM`。

需要比较显示开销时，单独构建并运行 [OcarinaRasterReadbackBenchmark](examples/OcarinaRasterization/README.md#readback-benchmark)。它忽略两个截图变量，在相同的场景和显示配置下，依次测量直接显示和逐帧读回 CPU、重新上传再显示的耗时。

需要分析编译开销时，可单独构建并运行 [OcarinaCompileBenchmark](examples/CompileBenchmark/README.md)。它用“算法变体 × 材质变体”模拟场景打开，比较全量编译与 Ocarina 分支裁剪（按 shader 拆分阶段，或共享同一个阶段）的编译、链接耗时，并测量 module IR cache 和批量并行 link 的收益；只在 CPU 上编译，不创建 GPU 管线。本机实测数据、已落地优化和后续方向见该示例的 README。

窗口标题每半秒更新一次，显示模式、平均帧率和平均帧耗时，例如 `baseline_raster | 125.0 FPS | 8.00 ms`。Baseline 和 DrawStress 的动画从首帧零秒开始。将[主循环](examples/ExampleWindow.h)中的 `fixed_dt` 设为正数可指定动画每帧推进的秒数，帧率和耗时仍按实际时间计算。

构建实现位于 `build_tools/`：Python 入口、CMake 模块、子模块/二进制依赖准备脚本和构建工具测试均在这里。
根目录 `CMakeLists.txt`、`CMakePresets.json` 保留薄入口；构建输出写入根目录的 `build/<目标族>/<配置>/`。
第三方源码依赖由根目录 `.gitmodules` 固定在 `third_party/` 下（浅克隆）；`build_tools/binary_dependencies.py`
负责下载并校验 Slang 二进制 SDK。

Horizon 也可以安装为独立的 CMake 包，供其他工程通过 `find_package(Horizon CONFIG REQUIRED)`
链接 `Horizon::Horizon`；依赖会以私有 `Horizon::vendor::*` 目标封装，不向父工程泄漏通用上游目标。
最小消费示例见 [tests/package](tests/package/CMakeLists.txt)。验证包含 Ocarina 的安装包时，配置该示例请传入 `-DHORIZON_REQUIRE_OCARINA=ON`。构建后在示例构建目录运行 `ctest --output-on-failure`，可同时检查原生接口和 EDSL 的实际执行结果。

构建工具与源码检查可分别运行：

```powershell
python -B -m unittest discover -s build_tools/tests -p "test_*.py"
python src/core/generate_tuple.py --check
python -B -m unittest discover -s tests -p "test_*.py"
```

### 4. 新增 target 和依赖

先确定新 target 属于哪个现有目标族。修改后必须重新执行 Configure，CMake Tools 才会显示新 target。

- **只新增 target，或只使用项目内/已存在的依赖**：只修改对应的 `CMakeLists.txt`，添加 target 并链接已有库；不需要修改子模块配置。
- **新增第三方依赖**：把依赖源码仓库作为 shallow submodule 加入 `third_party/`，在 `build_tools/cmake/horizon_third_party.cmake` 中定义或引入 CMake target，再用 `target_link_libraries(...)` 链接。不要在 CMake 中用 `FetchContent` 下载第三方库；纯二进制 SDK 放入 `build_tools/binary_dependencies.py` 并固定 SHA-256。
- **希望用脚本直接构建新 target**：若它不符合现有名称规则，还要在 `build_tools/dev.py` 的 target 到目标族映射中登记；否则脚本可能选择错误的 preset。
- **新增一个完整的目标族**：除 CMake 外，还要新增 CMake preset、bootstrap 中的功能默认值、脚本的目标族选项和 target 映射，确保它使用独立的构建目录。

例如，新增一个不引入第三方库的 Ocarina 测试，只需在 `tests/ocarina.cmake` 增加：

```cmake
ocarina_add_test(test-my-check CATEGORY core SOURCES core/test_my_check.cpp)
```

重新配置 `ocarina-tests-debug` 后，`test-core-my-check` 会出现在 target 列表中；不需要修改依赖配置。

### Ocarina 运行时光追模式

`compile_kernel(kernel, target, name, options)` 和 `async_compile_kernel(ocarina::move(kernel), target, name, options)` 默认使用 `TraceMode::Auto`。没有求交调用的 Kernel 使用普通计算。含有直接或间接 `trace_closest`、`trace_occlusion` 调用时，自动模式优先选择 RayQuery，其次是兼容的原生光追管线。两种硬件路径均不可用时，可在具备缓冲区设备地址和 64 位整数支持的设备上使用[软件求交](#软件求交)。

```cpp
using namespace ocarina;
const auto target = ComputePipeline<>::capabilities();
const auto caps = trace_capabilities(target);
auto code = compile_kernel(kernel, target, "camera");
auto requested = code.requested_options().trace_mode;
auto actual = code.execution_mode();
if (actual == ShaderExecutionMode::RayTracingPipeline) {
    RayTracePipeline<> pipeline{code.variant().rays};
    // Pass the encoded arguments to pipeline.dispatch as in the compute example.
}
```

同一 Kernel 可以编译多次，每个程序的模式固定。第四个参数可传入 `ShaderCompileOptions{TraceMode::RayQuery}` 或 `ShaderCompileOptions{TraceMode::RayTracingPipeline}`。显式请求的模式不可用或 Kernel 与原生管线不兼容时，编译会报错。RayQuery 和软件求交都使用 `ComputePipeline<>`。硬件场景由应用构建和更新，场景更新后重新绑定 `Accel`。已经录制的命令保留原场景。

原生光追管线支持三角形最近命中、遮挡查询和一至三维 dispatch。任一维为零时跳过提交，超出设备每维或总调用数上限时拒绝。使用共享内存、工作组屏障、块或线程内建值、warp 或子组操作的 Kernel 需要计算路径。可用 `caps.ray_query` 查询硬件 RayQuery 能力。

修改 trace 选择、代码生成、缓存、AS 或提交逻辑时，提交前在实体 GPU 上运行本地对照。记录 GPU 型号、驱动及版本、启用的能力、请求和实际模式、命令、正确性和主机端耗时。只支持单一路径时，注明另一条路径未验证。测试开关默认关闭，独立目标使用 `trace-mode-local` 标签。

```sh
python build_tools/dev.py install --configuration Release --target-family ocarina-tests
cmake --preset ocarina-tests-release -DHORIZON_BUILD_TRACE_MODE_TESTS=ON
python build_tools/dev.py build-fast ocarina-trace-mode-tests --configuration Release --target-family ocarina-tests
ctest --test-dir build/ocarina-tests/release -C Release -L trace-mode-local --no-tests=error -V
```

`horizon.trace_mode.performance` 在同一设备上用相同的场景和射线验证 RayQuery 和 RayTracingPipeline 的输出。测试在主机端分别记录两条路径的 shader 创建耗时，以及预热后连续执行 16 次 dispatch 并等待读回完成的整批耗时。保留 CTest 的详细日志，记录因缺少设备能力而跳过的用例。

### 在 CLion 运行 All CTest

选择 `ocarina-tests-local-release` CMake preset，构建后运行 **All CTest**。这个配置会注册新版 Core、Python、Ocarina，以及本地光追和 warp32 测试。已有个人 profile 可以设置 `HORIZON_BUILD_TRACE_MODE_TESTS=ON` 和 `HORIZON_BUILD_WARP32_TESTS=ON`。命令行可以使用同一套配置：

```sh
cmake --preset ocarina-tests-local-release
cmake --build --preset ocarina-tests-local-release
ctest --preset ocarina-tests-local-release
```

修改光追或 warp32 相关代码时，在支持对应能力的实体 GPU 上运行专项测试。保留运行记录，并标明因缺少能力而跳过的用例。

```sh
ctest --preset ocarina-tests-local-release -L '^(trace-mode-local|warp32-local)$' -V
```

CI 的 Ocarina 配置默认关闭这两个开关。普通计算、编译检查和 CPU 侧的 trace 分析仍在 CI 中运行。64 位 buffer atomics 在 Linux 和 Windows CI 运行，macOS 托管 runner 的驱动缺少此能力。使用相同的本地 CTest 用例和参数复现 CI：

```sh
python build_tools/dev.py build ocarina-tests horizon-tests --configuration RelWithDebInfo --target-family ocarina-tests --with-tests
python tests/run_ci_suite.py --build-dir build/ocarina-tests/relwithdebinfo --configuration RelWithDebInfo --output build/verification/ocarina-ci
```

复现 macOS CI 时，给第二条命令加上 `--without-int64-atomics`。

### 常见问题

- **VS Code 中找不到标准头文件**：确认 `cmake.useVsDeveloperEnvironment` 已手动设置为 `always`，然后重新打开 VS Code 并重新 Configure。
- **Ocarina 配置找不到 VulkanLoader**：重新运行 `python build_tools/dev.py install` 初始化 `third_party/` 子模块；Headers 和 Loader 来自同一个 `third_party/` 目录。SDK 验证层与调试工具可按需安装。
- **第一次构建很慢**：CMake 正在配置并编译 `third_party/` 下的依赖；后续增量构建通常会快很多。

---

## Horizon 渲染接口的构建与验证

消费端在 CMake 中链接 `Horizon`，在 C++ 中包含 `Horizon.h` 即可使用渲染接口和拷贝命令。引擎与示例均使用
`src/HardwareWrapper`。

```powershell
cmake --preset examples-relwithdebinfo
cmake --build --preset examples-relwithdebinfo --target horizon-tests
ctest --preset examples-relwithdebinfo
```

`engine` 和 `examples` 预设均启用硬件接口测试。测试覆盖资源生命周期、队列依赖、拷贝、子视图和显存统计。GPU 测试在缺少 Vulkan 1.4 加载器或设备时会报告跳过。

### 多渲染目标（MRT）

片元 Kernel 通过 `target(i)` 写入第 `i` 个颜色附件。数量由构建 Kernel 时使用的输出槽位决定，从 0 连续编号，声明顺序不限。设备支持的最大数量可通过 `ComputePipeline<>::capabilities().maxColorAttachments` 查询。更改数量时重新编译 Kernel。同一条管线可以在绘制时更换附件。

下面的例子假定 `vertex` 返回 `Float2`，`images` 含有一张或多张等尺寸的浮点或归一化颜色图像，`draw` 已设置顶点和索引。

```cpp
using namespace ocarina;
using Raster = ::RasterPipeline<>;
const auto caps = ComputePipeline<>::capabilities();
if (images.empty() || images.size() > caps.maxColorAttachments)
    throw std::invalid_argument("Invalid color target count");
Kernel fragment = [count = images.size()](Float2 uv) {
    for (uint32_t i = 0; i < count; ++i)
        target(i) = make_float4(uv, float(i) / float(count), 1.f);
};
auto program = compile_raster(vertex, fragment, caps, "mrt");
Raster pipeline{program.variant(), {.blend = Raster::Blend::Opaque}};
for (const auto &image : images)
    draw.colors.push_back({image, {0.f, 0.f, 0.f, 1.f}});
const auto args = program.parameters();
gpu << pipeline.drawIndexed(draw, args.push, args.bindings, args.uniform,
                            args.arguments, args.address_offset, args.pointers);
gpu.commit().wait();
```

`draw.colors[i]` 包含图像和独立清除色，不能重复绑定同一个图像子资源。`draw.clear` 决定整组附件是清除还是加载已有内容。所有颜色附件共用混合状态，深度附件通过 `draw.depth` 单独绑定。单目标绘制仍可只设置 `draw.color` 和 `draw.clearColor`，此时将 `draw.colors` 留空。[GPU 回读测试](tests/runtime/test_raster_mrt.cpp) 覆盖索引绘制和两种间接绘制。

### 间接绘制

[DrawStress 光栅示例](examples/DrawStress/Raster/example_drawstress_raster.cpp) 用 `compile_raster` 构建 Ocarina 程序。每个立方体都有一条 `IndexedIndirectPacket`，通过 `vertexOffset` 选择顶点。命令缓冲区只需上传一次，每帧更新变换矩阵。下面的片段假定 `program`、顶点、索引和附件均已就绪。

```cpp
using Raster = RasterPipeline<>;
Raster pipeline{program.variant()};
const std::array packets{
    Raster::IndexedIndirectPacket{36, 1, 0, 0, 0},
    Raster::IndexedIndirectPacket{36, 1, 0, 8, 0},
};
HardwareBuffer commands{packets, HardwareBuffer::Usage::RasterIndirect};
Raster::DrawInfo draw{color, depth, vertices, indices};
const auto args = program.parameters();
gpu << pipeline.drawIndexedIndirect({draw, commands, 2},
    args.push, args.bindings, args.uniform, args.arguments, args.address_offset, args.pointers);
gpu.commit().wait();
```

| 接口 | 命令字段（按内存顺序） | 默认步长 |
| --- | --- | --- |
| `drawIndirect` | `vertexCount, instanceCount, firstVertex, firstInstance` | 16 字节 |
| `drawIndexedIndirect` | `indexCount, instanceCount, firstIndex, vertexOffset, firstInstance` | 20 字节 |

各字段为 32 位，只有 `vertexOffset` 有符号。若 `ComputePipeline<>::capabilities().drawIndirectFirstInstance` 为假，`firstInstance` 必须为零。`DrawInfo::index32` 为假时使用 16 位索引。原先在顶点阶段解码的扩展命令包需要改为上表布局，逐物体数据通过 Ocarina 参数或资源传入。直接索引绘制仍调用 `drawIndexed`。

`IndirectDrawInfo::offset` 和 `stride` 以字节计，均需 4 字节对齐。步长为零表示紧密排列，显式步长需覆盖完整命令。数量为零时不提交绘制。HardwareWrapper 检查命令缓冲区用途和范围，并按设备支持的数量分批绘制。调用方负责确保每条命令引用的顶点、索引和实例范围有效。

`RasterIndirect` 同时支持存储写入。可以在一个 `HardwareExecutor` 中先提交计算命令，再读取它生成的绘制命令。执行器会在计算写入与间接读取之间安排同步。完整的 GPU 生成、绘制和像素回读见[间接绘制测试](tests/runtime/test_indirect_draw.cpp)。

### 命令和资源

拷贝、绘制、计算和呈现都返回 `HardwareExecutor::Command`，可以直接用 `executor <<` 入队，也可以先保存，再按需要的顺序入队。同一条命令可以多次入队。调用计算管线时，命令会保存本次 dispatch 的工作组数量、着色器变体、参数，以及该变体使用的资源和图像视图。之后给管线重新赋值，可以为下一条命令选择其他资源。

呈现命令保存图像和显示器，重放时读取图像当时的内容。原生窗口由调用方保持有效。窗口最小化时跳过该帧的呈现，前后的 GPU 命令仍按入队顺序执行。

`RayTracePipeline<>::AccelerationStructure` 的两个 `build` 重载分别接收顶点和索引 buffer，或接收 `RayTracePipeline<>::Instance` 数组。顶点坐标为 `float3`，可传入顶点内的字节偏移。实例保存 BLAS、仿射变换、24 位 ID 和 8 位掩码。构建命令保留其输入，重新构建会替换目标句柄。已绑定或已捕获的场景继续引用原来的结构。

将命令排入对应的执行器。如果 `b` 的工作依赖 `a` 的提交，先调用 `a.commit()`，再用 `b.wait(&a)` 让 `b` 的下一次提交等待 `a` 最近一次成功提交。调用 `b.wait()`、`b.wait(nullptr)` 或 `b.wait(&b)` 会阻塞 CPU，直到 `b` 已提交的工作完成。排队中的命令留到下一次 `commit()` 提交。

Linux 窗口 surface 创建尚未实现。

## 软件求交

Ocarina 根据 Vulkan 驱动报告的能力自动选择追踪路径。支持加速结构时优先使用 Ray Query，其次是兼容的 Ray Tracing Pipeline。两种原生追踪能力都不可用时，具备缓冲区设备地址和 64 位整数能力的设备默认使用[全局距离场 Clipmap](src/dsl/arguments/software_clipmap.cpp)。可选的[网格距离场](src/dsl/arguments/software_sdf.inl)与 Clipmap 共用 `build_software_mesh`、`build_software_scene`、`Accel` 和 `TriangleHit`。

在启动进程前设置环境变量。硬件光追的自动选择规则保持不变。

| 变量 | 作用 |
| --- | --- |
| `OC_SOFTWARE_TRACE=1` | 强制使用软件路径，在支持原生光追的设备上进行对照时也应设置 |
| `OC_SOFTWARE_BACKEND=clipmap` | 默认值，三级全局距离场，硬件三线性采样和 GPU 脏砖更新 |
| `OC_SOFTWARE_BACKEND=sdf` | 网格距离场，刚体实例共享网格烘焙数据 |
| `OC_SDF_RESOLUTION` | 网格模式为最长轴体素数，默认 64，范围 16 到 256。Clipmap 模式为每级各轴体素数，默认 128，取 32 到 192 之间的 8 的倍数 |
| `OC_SDF_WAVEFRONT=0` | 关闭 Clipmap 的分阶段执行，保留同一套距离场和表面解析，方便单独对照调度成本 |
| `OC_SDF_DI=0` | 单独关闭直接光的分阶段遮挡，保留 GI 调度 |
| `OC_SDF_DI_SERIAL=1` | 用原先的三轮遮挡队列对照 DI 合批，仍保留分阶段执行 |
| `OC_SDF_SHORT_TAIL=1` | 实验选项，GI 最近命中队列较短时提前交回原循环完成所有剩余迭代 |
| `OC_SDF_REPORT=1` | 向标准错误流记录实际使用分阶段执行的调度、每像素临时字节数、每批行数和轮数 |

未设置或清空 `OC_SOFTWARE_BACKEND` 即可使用默认值。只接受表中两个后端名称。切换后端或分辨率需要重启进程并重建网格。着色器缓存按后端区分。距离场会影响进程中全部软件射线，包括主射线和遮挡查询。薄片、镂空结构、贴近起点的遮挡可能丢失或扩大。命中距离来自近似表面，重心坐标来自体素中心最近点，两者重建的位置可能不同。

两种软件后端都不构建或遍历 BVH。网格模式逐个筛选实例包围盒。Clipmap 模式把静态世界和动态几何分开，统一返回原始实例编号、三角形编号、重心坐标和射线参数。

[网格距离场](src/generator/slang/builtin/slang/slang_software_sdf.slang)用有符号 R8，每格单位为体素边长的 1/16。4×4×4 砖块用 64 位掩码和起始索引定位窄带内的表面记录，每条 8 字节，含原始三角形编号和两个 UNORM16 顶点权重。

### 全局距离场 Clipmap

- 常规场景使用三级环形 R8_UNORM 距离纹理，覆盖边长为 16、32、64 个世界单位的窗口。每一级按 4 个体素对齐，按相机位置滚动。紧凑场景能完整放入最细一级时，固定在世界空间并跨相机共享。[遍历](src/generator/slang/builtin/slang/slang_global_sdf.slang)在每段选用覆盖它的最细一级，使用硬件三线性采样。最外层之外用规则网格 DDA 筛选局部表面片，再按距离步进。
- [静态世界索引](src/dsl/arguments/software_clip_world.inl)为新进入的砖调度更新。离开窗口的页可回收，页池扩容时复制旧页。保留区域复用已烘焙的表面记录，通过实例槽映射适配场景布局变化。
- [GPU 更新](src/generator/slang/builtin/slang/slang_clip_update.slang)写入表面距离、梯度和图元标记。[三轴距离变换](src/generator/slang/builtin/slang/slang_clip_propagate.slang)将窄带距离传播到周边。普通砖可共用一对样本。复杂砖保留 4³ 个主记录，每砖最多细化 18 格。先按第三个候选到格心的距离分档，同档内优先细化法线或平面偏移不同的层，再按固定格序分配名额。各子格在半格宽的 2×2×2 格心重新排名，补充最多两个不同于主记录的表面。距离相对父格中心编码，查询只读取采样点所在子格，并按射线参数合并两对样本。
- 当边界格的四个候选槽已满时，在相邻砖的公共面上从只读构建网格补查最多两个候选，供该侧四个子格共享。每个探针检查至多 64 个常规引用及大面列表，不依赖邻砖是否驻留或写入次序。高密度网格会抽取部分常规引用，棱角对侧也不会递归搜索。
- 表面页按驻留砖分配，每页预留 64 个主记录和 18×8 个子格记录，每条 16 字节，共 3,328 字节。细化不会增加全局距离纹理分辨率。移除实例时也检查子格记录，旧分发保留原来的页。子格只能恢复邻域候选已覆盖的表面，跨砖缺失、页内名额用尽和初始候选截断仍可能造成错面。
- 编码样本前，利用原始梯度判断两面是否接近反向，比较两侧有符号距离之和，将薄壳标记写入第二个图元标记的空闲位。细化格还在子格采样点检查同一实例的主记录与补充表面是否配对，在子格记录中按候选分别标记。仅对已配对的样本缩小近端自命中过滤范围。斜射线可能离开采样点的重叠区，同向叠片、极薄表面和窗口外的片段仍可能缺层。
- 混合砖的页头用 32 位记录沿 X 相邻的体素对。仅当一对都没有候选、也没有潜在子格时，才允许跳过对应的表面读取。普通不透明遮挡若从零距离开始、没有实例槽重映射且首个根落在构建期确认的表面内部，可跳过表面归属计算。Alpha 过滤和最近命中仍解析真实的表面编号。
- 最近命中遇到薄壳、多根或细化格的靠后根时，检查后续采样区间内可能更近的根。按采样支持范围缩短搜索上界，保留同一表面和光滑接缝的首个代表，避免 Alpha 重试重复命中。这一顺序保证限于入选的候选及被检查的重叠区间。

### 分阶段 GPU 执行

[GI 生成器](src/generator/slang/sdf_wavefront.h)为符合结构检查的 `ReSTIR GI shared PT initial candidates` 生成 6 个内部入口，保留已有首命中、循环控制流和随机状态。前后两段着色分别将遮挡与最近命中射线压入紧凑队列。分支内在首次读取前已完整覆盖的临时量可以省去跨阶段保存。条件写入和可能被调用修改的参数保守保留。16 轮后，存活路径从原循环入口继续执行剩余迭代，再统一完成输出。循环上限仍由原程序控制。

GI 前段读取最近命中后，复用该列暂存跨遮挡查询的状态。后段在下一次最近命中查询之前读完这些状态。若开启短尾选项，存活路径数不超过条带像素数的 1/16 且不超过 4096 时，通过像素编号置换集中剩余工作。仍使用原像素编号访问状态、生成随机数并写回。

[直接光生成器](src/generator/slang/sdf_wavefront_di.h)为符合结构检查的 `ReSTIR DI visibility and spatiotemporal reuse` 保留第一轮遮挡调用。若后两个分支相互独立，将它们合并到第二轮，使用 6 个内部入口。每个像素最多发出两条射线，分别存储结果，在原分支结束后应用可见性权重。若无法证明独立性，则保留三轮串行遮挡或回退至同步入口。嵌套函数内的查询维持原位。启用 Alpha 覆盖时按需创建使用相同覆盖判定和重试逻辑的阶段管线。

每个 32 线程工作组按通道顺序预留一段队列空间，同时更新间接派发的组数。查询按有效数量在 GPU 上启动，着色仍按原像素索引执行。两个队列轮换计数和间接参数，上一批查询结束后才允许重置。空队列无需 CPU 回读。

[Vulkan 调度](src/HardwareWrapper/PipelineVulkan/ComputePipeline.cpp)按整行分批。每个管线的临时缓冲区上限取 256 MiB 与设备本地显存的 1/32 中的较小值。需要 32 通道子组、投票能力和 32×1×1 工作组。若内核结构不匹配、命令已分块、临时缓冲区正被使用或无法创建阶段管线，则使用同步入口。开启分阶段执行会增加编译、状态读写和屏障成本。可用 [GI 测试](tests/codegen/test_sdf_wavefront.cpp)和 [DI 测试](tests/codegen/test_sdf_wavefront_di.cpp)检查阶段切分和回退条件。

### Slang 乘加与精度

不支持原生严格 FP32 乘加的设备默认保留整数仿真。若设备满足 FP32 舍入和特殊值保留条件，[代码生成器](src/generator/slang/fma_squares.h)会识别标量平方累加。对于可证明非正的 `fma(x,x,-x)`，仅对同号和舍入一次。普通平方在乘积可精确表示且和落在安全范围时使用独立乘法和加法，否则回退至通用实现。可运行 [生成规则测试](tests/codegen/test_fma_squares.cpp)和 [GPU 数值对照](tests/runtime/test_storage_parity.cpp)。

`OC_ALLOW_UNFUSED_FMA=1` 是进程级实验选项，仅影响缺少原生严格 FP32 乘加的设备上处于 Auto 模式的普通计算程序。它允许 Slang 使用 `mad`，驱动可能分两步舍入。显式指定精度和追踪入口保持原先的乘加语义。该选项默认关闭，也会影响与 SDF 无关的计算程序。比较软硬路径时应使用相同设置并重启进程。

### 动态几何

[局部场构建](src/generator/slang/builtin/slang/slang_build_grid.slang)读取 GPU 上的变形顶点，以物体空间的有符号样本和局部梯度描述窄带。仅改变实例矩阵时可复用局部场。同一采样格上，脏砖比例不超过四分之一时可复用未变的页。全身运动导致大量脏砖时，重建受影响的局部场。骨骼变形无需每帧重建全局 Clipmap。

增量更新只预清页目录和脏标记，按实际分配量调度样本继承。新旧页范围一致的面只标脏一次。每行沿 X 连续的页合并为最多两个位掩码，原子置位时只统计首次标脏的页。以 128 个面为一组检查所有历史覆盖范围，包括上次没有赢得样本的静止面。对无需重投的面复用原表面记录，若这类面不超过组内的 1/16 且都局限在单页，可整组重投。完整工作组在共享内存的 256 个槽中归并每格前两个不同的候选，再写入两层样本。散列冲突、尾组和覆盖范围大的面直接写入全局原子归并路径。两条路径使用相同的排名和表面编号。

每个 4³ 砖为 64 个主样本另预留 16 个 32 位槽，样本区容量增加 25%。靠近表面的次样本按体素坐标散列到补槽，页标记和坐标标签决定是否读取。干净页连同次样本一起继承，脏页清空后重新竞争。斜面、密集共面图元和多层结构可能争用同一槽。

[动态查询](src/generator/slang/builtin/slang/slang_dynamic_grid.slang)将射线变换到物体空间，保留射线参数。局部场按固定半格相位步进。重叠样本分别插值零点、检查表面归属并选出区间内的最近命中，随后恢复原始实例号、图元号与重心坐标。Vision 对不超过 8 个实例且合计不超过 32 个三角形的小场景直接使用局部场。

对较大的局部场，若同侧的两个样本沿光线同向变化且可能在格内相接，两者沿用普通表面的自命中过滤范围。反向面和可确认分离的层保留短距离命中。重建时先检查法向残差。重心超出边界时，优先在同一采样距离上寻找覆盖该点的相邻表面，减少运动时被夹到错误边缘的情况。已确认遮挡的纯布尔查询无需重新选择归属。

### Alpha Test

[覆盖数据](src/dsl/arguments/alpha_coverage.h)在内部场景绑定中按当前实例槽索引，共享网格索引、UV 和八位透明度。普通计算管线默认关闭该分支。存在蒙版时，Vulkan 按需为同一模块创建带过滤的管线变体。Ray Query、光追管线与软件路径都在得到候选后按相同的规则采样，透明区域从下一浮点射线参数继续，保留原点、方向和上界。遮挡查询也遵循相同的判定。

此路径只负责二值裁剪。折射、介质吸收和半透明混合由上层材质与渲染路径决定。完全重合的表面可能在推进下界时一起被跳过。密集镂空表面会引起多次查询。

用 `test-software-trace --check-alpha` 验证软件裁剪，硬件对应 `--alpha-query` 和 `--alpha-pipeline`。`--check-grid` 和 `--check-surface` 覆盖局部场与全局场中的薄壳、短射线和遮挡重查。

### 测试与测量

打开 `HORIZON_BUILD_OCARINA_TESTS` 和 `HORIZON_BUILD_TRACE_MODE_TESTS` 后，构建 `test-trace-modes`、`test-sdf-mesh`、`test-clip-world` 和 `test-software-trace`。[光追模式测试](tests/trace_modes/CMakeLists.txt)中的 `software` 测试默认路径，`software.sdf-mesh` 和 `software.clip-world` 验证 CPU 数据，`software.sdf` 和 `software.clipmap` 验证 GPU 命中、遮挡、变换及推进射线下界后的再次查询。Clipmap 另测传送、回滚和范围外查询。

可用 `test-software-trace scene.bin input.rays output.hits` 对照相同射线。场景文件布局见[测试程序](tests/trace_modes/test_software_trace.cpp)的 `benchmark`。输入是连续的 `Ray`，输出依次为等长的 `TriangleHit`、`float` 距离、`uint32_t` 遮挡数组。程序分别计时最近命中与遮挡内核，预热一次后取五次 GPU 时间戳测量的中位数。

`software.dynamic-grid` 覆盖混合命中、姿态快照、分组边界和多视图驻留。用 `test-software-trace --grids N scene.bin input.rays output.hits` 对单网格场景重放 N 个独立网格，沿 X 轴间隔 1.5 单位，N 取 1 至 256。此模式的 `GRID build_gpu_ms` 为 GPU 建表时间，不包括蒙皮和 CPU 提交时间。

在同一张 RTX 卡上对照时，软件路径设置 `OC_SOFTWARE_TRACE=1`。测试硬件路径时取消该变量，在场景文件名前加 `--query` 或 `--pipeline`，分别强制 Ray Query 和 Ray Tracing Pipeline。两者共用原生三角形 BLAS 和实例 TLAS 的构建逻辑，单独报告首次构建的 GPU 时间。测试会检查实际编译模式，缺少所选功能时返回 77。两种模式支持相同的静态射线文件和移动测试。

用 `test-software-trace scene.bin --flight input.bin output.bin` 测量连续移动。每帧输入为三个 float 眼位分量、一个 uint32 射线数和对应数量的 Ray。每帧输出 TriangleHit 数组和 float 距离数组。首帧含初始化，统计移动时排除。后续逐帧在一次提交中分别计时更新与最近命中。静态对照也可在两组输入输出文件间加 `--move`，按场景相机前向移动 40 步，每步 0.05 单位。加 `--cold-end` 可直接从终点初始化并对照结果。

## tracy用法

1、cmake打开

option(HORIZON_ENABLE_TRACY "Enable Tracy profiler instrumentation" OFF)
->
option(HORIZON_ENABLE_TRACY "Enable Tracy profiler instrumentation" ON)

2、为需要分析的目标链接 `Tracy::TracyClient`，定义 `HORIZON_TRACY_ENABLED=1`，添加埋点后编译并启动该目标。

3、打开tracy-profiler.exe 点Connect

4、如果是一帧里调用多的看 火焰图

## 资源绑定

Ocarina 和 HardwareWrapper 共用 [RuntimeShaderLayout](include/Horizon.h) 的绑定布局。应用通过编译结果生成参数和资源绑定，提交命令时执行器捕获资源及其访问权限。

| Set | 用途 |
| --- | --- |
| set 0 | bindless 纹理表（combined image sampler） |
| set 1 | bindless storage buffer |
| set 2 | bindless storage image |
| set 3 | 参数 UBO 和可选的光追场景 |
