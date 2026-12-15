# Horizon 独立 CMake 包

从本版本起，Horizon 可以作为独立的 CMake 包安装并由任意父工程通过
`find_package(Horizon CONFIG REQUIRED)` 消费。父工程不再需要看到 `fmt::fmt`、
`quill::quill`、`ktm::ktm`、`slang::slang` 这类通用上游目标，也不需要把 Horizon 的
依赖源码目录加到自己的目标图里。

## 构建与安装

以 Windows + MSVC、`RelWithDebInfo` 为例：

```powershell
cmake --preset engine-relwithdebinfo `
  -DHORIZON_BUILD_TESTS=OFF `
  -DHORIZON_INSTALL_PACKAGE=ON
cmake --build --preset engine-relwithdebinfo --target Horizon
cmake --install build/engine/relwithdebinfo `
  --config RelWithDebInfo --prefix C:/deps/Horizon
```

`HORIZON_INSTALL_PACKAGE` 在 Horizon 作为顶层项目时默认开启，在作为子项目嵌入时默认关闭。
要生成 CoronaEngine 使用的完整包，请同时开启 `HORIZON_BUILD_OCARINA=ON` 和
`HORIZON_BUILD_TOOLS=ON`；`HorizonPackageArtifacts` 目标会一次构建全部导出产物
（`Horizon`、`Helicon`、`horizon-logging`、Ocarina 共享库/后端模块、hotfix 辅助库和
`ShaderCompileScripts`）。`examples-*` / `engine-*` 的完整安装也可以使用。

## 消费

```cmake
find_package(Horizon CONFIG REQUIRED)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE Horizon::Horizon)
horizon_copy_runtime_dependencies(my_app)
```

```cpp
#include <Horizon.h>
#include <horizon/core/logging.h>
```

`horizon_copy_runtime_dependencies(<target>)` 可在 Windows 下把包内 Slang DLL、可选的
`vulkan-1.dll`（如果随包安装）和共享版本的 `horizon-logging.dll` 复制到目标输出目录。
Vulkan 驱动/加载器仍由运行环境提供，和普通 Vulkan 程序一致。

## 导出目标

- `Horizon::Horizon`：主要公共目标，静态库，包含 Public headers 与链接依赖。
- `Horizon::Helicon`：`Horizon.h` 使用的 Helicon 公共头文件及库；一般应用只链接
  `Horizon::Horizon` 即可。
- `Horizon::logging`：`horizon/core/logging.h` 对应的日志库；由 `Horizon::Horizon`
  自动传播，通常不需要直接链接。
- 开启 Ocarina 时还会导出 `Horizon::ocarina`、`Horizon::ocarina-native`、
  `Horizon::ocarina-core` 等 Ocarina 组件，以及
  `Horizon::ocarina-backend-vulkan-compute` 后端模块。
- hotfix 辅助目标以 `Horizon::hotfix-*` 导出；包同时携带
  `share/horizon/hotfix` 下的 manifest 和构建热更新模块所需的实现源码，
  消费方无需读取 Horizon 源码目录。

内部第三方依赖只以 `Horizon::vendor::*` 命名空间存在，例如：

- `Horizon::vendor::ktm`、`Horizon::vendor::pfr`、`Horizon::vendor::quill`
- `Horizon::vendor::vulkan-headers`、`Horizon::vendor::vma`
- `Horizon::vendor::volk`、`Horizon::vendor::spirv-tools-link`
- `Horizon::vendor::slang`、`Horizon::vendor::slang-rt`、`Horizon::vendor::gfx`

这些目标由 `HorizonConfig.cmake` 在包内部创建，目标名带 Horizon 命名空间，不导出上游
`fmt::fmt`、`ktm::ktm`、`volk`、`slang::slang` 等全局目标。第三方头文件也放在安装前缀的
`include/horizon/vendor` 下，由导出的 Horizon 目标通过 install interface 携带。

## 包内容

安装前缀下主要包含：

- `include/Horizon.h`、`include/horizon/...`：Horizon 公共头文件
- `include/horizon/Codegen`、`Compiler`、`Helicon.h`：Helicon 公共头文件
- `include/horizon/vendor`：公共头文件需要的私有第三方头文件
- `lib/Horizon.lib`、`lib/Helicon.lib`、`lib/horizon-logging.lib`
- `lib/horizon/vendor`：私有第三方静态库（`volk`、`SPIRV-Tools-*`）
- `lib/horizon/slang`：固定的 Slang 二进制 SDK
- `lib/cmake/Horizon/HorizonConfig.cmake` 等 CMake 包文件

## 当前边界

这是方案三的第一阶段：

- `Horizon::Horizon`、`Horizon::Helicon`、`Horizon::logging` 以及 Ocarina / hotfix
  组件均已导出；工具目标 `ShaderCompileScripts` 在开启 `HORIZON_BUILD_TOOLS` 时安装，
  包配置会自动加载 `HeliconShaderCompile.cmake` 并提供 `helicon_compile_shaders`。
- 公共头文件目前仍包含 `ktm`、`pfr`、Slang、SPIRV-Tools 头文件，因此包仍携带这些头文件；
  若要在同一编译目标中同时使用另一个版本的 `ktm` 等，需要后续把第三方类型从公共 API
  中隐藏（PIMPL/不透明接口）或进一步重写 include 命名空间。
- 当前一次安装只包含构建时选择的配置（例如 `RelWithDebInfo`），消费方的构建配置需与其
  CRT/迭代器调试设置一致（`Release`/`RelWithDebInfo` 可共用 `/MD`，`Debug` 使用 `/MDd`）；
  需要多配置分发时请分别安装到独立前缀或后续扩展多配置安装。
- 开启 Ocarina 时 Windows 包会随附构建出的 `vulkan-1.dll`；仅 engine 的包使用系统
  Vulkan 运行时。运行时辅助函数会把包 `bin` 中的 DLL 复制到消费方可执行文件旁边。
- 第三方依赖在本包内编译为私有静态库/共享 SDK，不依赖父工程的 `third_party` 子模块或缓存。
