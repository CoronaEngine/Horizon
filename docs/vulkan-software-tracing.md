# Vulkan 软件求交 fallback

Ocarina Vulkan compute 后端在 `TraceMode::Auto` 下按以下顺序选择求交实现：

1. 原生 Vulkan RayQuery；
2. 原生 RayTracingPipeline（保持原来的 shader 兼容性检查）；
3. 两种原生能力都不可用时，使用 TinyBVH 软件遍历。

调用方继续使用 `Device::create_mesh`、`create_accel`、`build_bvh`、`update_bvh`、
`trace_closest` 和 `trace_occlusion`。支持光追的设备默认行为不变。
显式要求 `RayQuery` 或 `RayTracingPipeline` 时，缺少该能力仍然报错。

`Device::supports_raytracing()` 包含软件能力；`trace_capabilities().software` 表示设备
正在使用软件加速结构。`supports_ray_queries()` 和另外两个 capability 字段仍只表示
原生能力。软件 trace shader 的 `execution_mode()` 是 `ComputeSoftwareTrace`。

TinyBVH 1.9.2（MIT，固定提交 `58439efd892f6738f7ffc4e7fcf3cd50ecb9a3b2`）在 CPU
构建 CWBVH BLAS 和二叉 TLAS，再上传到普通 Vulkan buffer；求交在 GPU compute shader
中执行。遍历改编自 TinyBVH 提供的 Slang CWBVH 和 OpenCL TLAS 实现，保留源码许可。
软件路径不创建 `VkAccelerationStructureKHR`，生成的 SPIR-V 不依赖光追扩展。

网格构建会同步并读回当前 GPU 顶点/索引，支持 buffer view 的偏移与步长；GPU 变形后必须
按原接口重建 BLAS、更新 TLAS。刚体变换更新只重建较小的 CPU TLAS，不读回网格。
这版优先兼容和静态场景；频繁变形网格会承担 CPU 构建和读回成本，`FAST_BUILD`、
`FAST_TRACE` 在软件 BLAS 中暂用同一构建器。`FAST_UPDATE` 的实例更新保留 RHI 的
UPDATE 语义，但实际重建 TLAS。构建时检查遍历栈深度，超出 64 层会明确报错。

软件 fallback 只取消光追扩展要求。设备仍须满足现有 Vulkan compute 后端要求，包括
buffer device address、descriptor indexing、scalar block layout、timeline semaphore，
以及既有的 50,000 纹理容量所需描述符上限。不能据此宣称所有旧核显均可运行。

## 构建与验证

独立 Horizon 构建使用 `third_party/tinybvh` 子模块并通过 in-tree 目标提供 `tinybvh::tinybvh`，无需手动放置头文件。
将 Horizon 嵌入其他工程时，消费方需要在 CMake 中提供同名目标，或直接包含本仓库的
`build_tools/cmake/horizon_third_party.cmake`。

```powershell
cmake --preset ocarina-tests-local-release
cmake --build --preset ocarina-tests-local-release --target horizon-tests ocarina-tests ocarina-trace-mode-tests
ctest --preset ocarina-tests-local-release --output-on-failure
```

诊断时，在创建设备前设置 `OC_VULKAN_SOFTWARE_TRACE=1`，可在支持光追的显卡上禁用
光追加速结构、RayQuery、RT pipeline 及 deferred host operations 扩展，强制经过同一
自动 fallback 分支。取消变量即可恢复硬件路径。

`horizon.trace_mode.software.*` 覆盖变换、范围、空场景、重建、同批次提交、多流及缓存。
`large` 用 12,288 个三角形、4 个共享网格实例和 131,072 条射线检查解析答案，包含
GPU 顶点变形后重建。`software.cache` 检查冷/热缓存及 SPIR-V 中没有光追指令/能力。

性能入口为运行目录下的 `test-trace-modes.exe large-performance` 和
`large-performance-shuffled`。设置 `REBLUR_GPU_PROFILE` 为新的 CSV 路径，采集
一次预热和 32 次测量；报告 closest-hit、occlusion 的 GPU 时间，以及同步构建、
变换更新、GPU 变形加重建的 CPU 墙钟耗时。以同样输入分别运行硬件和软件路径。

## 2026-12-12 验证记录

RTX 3070 Ti 8GB / 驱动 610.88 / Windows Release，完整 CTest 143 通过、2 个预期跳过、
0 失败。软件路径通过禁用原生扩展测试，尚未在实际无 RT 低端卡或其他厂商设备上验证。
上述网格微基准每批 131,072 条射线，3 轮各 32 次，下面取每轮 GPU 均值的中位数：

| 顺序与查询 | 原生 RayQuery ms | 软件 ms |
| --- | ---: | ---: |
| 有序 closest-hit | 0.02557 | 0.06626 |
| 有序 occlusion | 0.02440 | 0.05600 |
| 乱序 closest-hit | 0.02666 | 0.10621 |
| 乱序 occlusion | 0.02558 | 0.09256 |

同步初次构建中位数：原生 3.055 ms、软件 6.962 ms；仅实例变换更新 0.155 / 0.138 ms；
GPU 变形加 BLAS 重建和 TLAS 更新 1.543 / 6.169 ms。此简单分层网格缓存条件有利，
不包含着色与完整路径追踪，不能直接推算实际应用 FPS。平行轴精确空间边缘的漏交已用
失败用例修复；软件 BLAS 重建会等待其他流的已提交查询再释放旧存储。

验证层 1.3.280.0 对既有 `VK_KHR_shader_fma` 的新结构报未识别，原生和软件路径均有
该诊断；因此未宣称验证层零诊断。独立 Horizon 构建和测试已验证，嵌入消费方
需要按上文提供 `tinybvh::tinybvh` 目标并重新配置。
