# Ocarina Compile Benchmark

这个示例用来量化 Ocarina DSL 分支裁剪（host-condition `$if`）对 shader 编译速度的影响，并模拟“打开新场景时只有材质逻辑改变、算法逻辑不变”的情况。它只做 Ocarina/Slang 的 CPU 侧编译和变体链接，不创建设备、管线或 GPU 资源。

它主要回答：

1. 和每个算法/材质组合单独全量编译相比，分支裁剪能快多少？
2. pruned stage 的模块 IR 缓存能省下多少 stage 编译时间？
3. 批量准备多个 host 分支组合时，并行 link 能把逐变体 SPIR-V 生成缩短多少？

## 运行

```powershell
cmake --preset examples-release
cmake --build --preset examples-release --target OcarinaCompileBenchmark
cd build\examples\release\bin\Release
.\OcarinaCompileBenchmark.exe --help
.\OcarinaCompileBenchmark.exe --algorithms 4 --materials 4 --revisions 3 --repeats 3
.\OcarinaCompileBenchmark.exe --algorithms 4 --materials 4 --revisions 3 --repeats 3 --link-workers 1
```

也可以通过开发脚本构建（目标已登记到 examples target family）：

```powershell
.venv\Scripts\python build_tools\dev.py build OcarinaCompileBenchmark --configuration Release
```

常用参数：

| 参数 | 含义 |
| --- | --- |
| `--algorithms N` | 每个场景的算法变体数 `A`，默认 4 |
| `--materials N` | 每个场景的材质变体数 `M`，默认 4 |
| `--revisions N` | 模拟的材质版本/场景打开次数 `R`，默认 3 |
| `--repeats N` | 每种策略重复测量次数，默认 1 |
| `--strategy all` | `all`、`monolithic`、`local`、`shared`、`pruned`（`local + shared`） |
| `--link-workers N` | 每个 pruned 批量 link 的线程上限，默认 `0`（自动选择）；`1` 为串行批量路径 |
| `--keep-cache` | 保留本次运行生成的私有 cache，供检查 |

## 模拟的工作负载

一个场景有 `A` 个算法变体和 `M` 个材质变体，每个“算法 × 材质”组合对应一个最终 shader 变体，共 `A * M` 个 SPIR-V 程序。一次材质版本（`revision`）改变所有材质分支的代码；算法分支代码在该版本序列中保持不变。算法和材质分支都使用宿主循环生成，因此在运行时可以调整 `A`、`M`，无需改源码。

三种获取方式：

| 策略 | 每次材质版本实际编译的内容 | 运行时链接的内容 |
| --- | --- | --- |
| `monolithic` | `A * M` 个完整的、没有 host branch 的 kernel | 无 |
| `pruned-local` | 每个算法各一个 pruned stage，共 `A` 个 stage；每个 stage 含固定算法核心和 `M` 个材质分支 | 每个 stage 批量链接 `M` 个材质变体，共 `A * M` 个 |
| `pruned-shared` | 一个 pruned stage，含 `A` 个算法分支和 `M` 个材质分支 | 批量链接 `A * M` 个算法/材质组合 |

`pruned-local` 最接近“渲染器为每个算法维护独立 shader/pipeline，只把材质做成该 shader 的分支”的结构。`pruned-shared` 把算法也作为同一 stage 的分支模块，让同一份算法模块服务所有材质组合。

## 测量口径

- 进程先执行一次不计时的 warmup，覆盖所选策略的编译/链接路径。
- 使用固定的合成 GPU 能力（`synthetic-desktop-vulkan`），不调用 `ComputePipeline<>::capabilities()`，不要求实际 GPU。算法和材质主体只使用普通浮点运算与 buffer 读写，不走 ray tracing 或可选 float control 扩展。
- 每次计时都使用唯一的 description，并使用本次进程独占的临时 cache 目录。这里测到的 **SPIR-V cache 是冷的**：不会命中已有 SPIR-V cache，但仍包含 cache 文件的写入。
- pruned stage 的 **module IR cache 在进程内是热的**：首次编译写出的 checked module IR 会在后续 revision、repeat 和另一个 stage 的同内容模块中复用。该 cache 在磁盘上持久化，跨进程复用已经过独立测试验证，但本基准每次进程使用新的私有 cache 目录，因此不把跨进程命中当作 benchmark 结果。
- `build` 是宿主侧创建 Ocarina AST/Kernel 的时间；`stage` 是 `compile_kernel` 编译 pruned stage 的时间；`link` 是批量准备所有组合并生成最终 SPIR-V 的墙钟时间；`total = build + stage + link`（`monolithic` 没有单独的链接步骤）。
- `link` 现在通过 `KernelProgram::prepare_variants()` 批量执行：host condition 采样在调用线程依次完成，前端 composite/link 仍在 compiler 锁内串行，多个已链接组件的 `getEntryPointCode()` 并行。`--link-workers 1` 也走这条路径，只是单线程执行；它用于和并行 worker 数做对照，并不等同于旧版的逐次 `variant()` API。
- `link` 包含批量条件采样、串行前端 composite/link、并行 SPIR-V codegen 以及 cache 写入。`variant()` 仅用于批量之后的正确性检查和变体数校验，不再计入 link 时间。
- 每个 pruned 变体会检查 `program.static_variant() == nullptr`（确认 host branch 没有被静态消解）、SPIR-V 非空，以及同一 stage 内所有组合的 variant key 互不相同。
- 汇总取“总耗时中位数对应的那次重复运行”；偶数次重复时取中间两次的平均。分项来自同一次（或同两次）运行，因此分项与 total 可相加。

## 本机参考结果

环境：

- 12th Gen Intel Core i5-12400F（6 核 / 12 线程），32 GiB RAM
- Windows 11 Pro `10.0.26100`
- MSVC 19.42.34435，CMake 4.0.3，Release
- Slang SDK `2026.11`
- `ocarina_experiment` 分支，2027-01-02 实测
- 基线为优化前的 `56f04ab`；`ebbf5ff` 加入了 module IR cache；当前版本在上述基础上加入了批量并行 link

### 默认负载：`A=4, M=4, R=3, repeats=3`

共 16 个 shader 变体，连续打开 3 个材质版本；以下均为 summary median (by total) 值，单位 ms：

| 版本 | local stage | local link | local total | shared stage | shared link | shared total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `56f04ab` 基线 | 1924.822 | 1197.679 | 3127.723 | 598.357 | 1251.868 | 1851.968 |
| `ebbf5ff` module IR cache | 154.617 | 1206.957 | 1366.856 | 40.490 | 1237.634 | 1279.720 |
| 当前版本（module IR cache + 批量并行 link） | 147.777 | 400.640 | 553.366 | 38.467 | 236.997 | 277.071 |

相对优化前的默认负载：

- 只加 module IR cache：`shared` 总耗时 1851.968 → 1279.720 ms（1.45×），`local` 3127.723 → 1366.856 ms（2.29×）。
- 两项优化都启用后：`shared` 总耗时 1851.968 → 277.071 ms（6.68×），`local` 3127.723 → 553.366 ms（5.65×）；`link` 分别为 1251.868 → 236.997 ms（5.28×）和 1197.679 → 400.640 ms（2.99×）。
- 当前版本相对同一轮测量的 `monolithic`（总耗时 6436.091 ms）：`local` 11.63×，`shared` 23.23×。这个倍数包含进程内 module IR cache 的预热效果。
- 冷启动首次 repeat 的对照更能反映“新进程首次构建”：`local` 从 3252.800 → 985.192 ms（3.30×），`shared` 从 1851.968 → 688.713 ms（2.69×）。

在当前版本里，共享 stage 的默认负载 stage share 已降到约 14%，所以剩余成本重新集中到逐变体 codegen、最终 SPIR-V cache 的失效规则以及变体数量上。

### 并行 link 扩展性：`A=4, M=4, R=1, repeats=1`

`link` 时间（ms）；`local` 是 4 个 stage 的总和，每个 stage 只有 4 个材质变体；`shared` 一次批量处理 16 个变体：

| `link_workers` | local link | shared link |
| ---: | ---: | ---: |
| 1 | 355.498 | 371.903 |
| 2 | 207.774 | 193.381 |
| 4 | 143.430 | 119.040 |
| 6 | 130.791 | 101.025 |
| 8 | 130.095 | 80.886 |
| 12 | 132.896 | 79.987 |
| 0（自动，本机为 12） | 130.699 | 75.431 |

批量越大，并行越容易吃满线程；`shared` 的 16 变体批量在本机获得约 5× 的 link 加速，而 `local` 每个 stage 只有 4 个变体，加速约 2.7–3×。超过 6 个 worker 后收益明显减小。

### 规模对照：`R=1, repeats=3`

| A | M | 变体数 | monolithic total (ms) | local total (ms) | local 加速 | shared total (ms) | shared 加速 | local stage share | shared stage share |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | 1 | 4 | 472.042 | 111.017 | 4.25× | 41.696 | 11.32× | 28.9% | 24.1% |
| 4 | 4 | 16 | 2051.033 | 180.547 | 11.36× | 96.473 | 21.26× | 27.3% | 13.2% |
| 4 | 8 | 32 | 4153.484 | 251.685 | 16.50× | 157.999 | 26.29× | 22.0% | 11.3% |
| 8 | 4 | 32 | 4218.671 | 363.626 | 11.60× | 150.126 | 28.10× | 22.7% | 11.2% |

变体越多，`shared` 相对全量编译的优势越大；module IR cache 让 stage 编译不再随算法/材质数量线性膨胀，而并行 link 让每个 stage 的变体 codegen 能随批量变大摊薄墙钟时间。

## 当前实现

- **Module IR cache**：`SlangShaderCompiler::compile_pruned_impl` 为 `type_header`、每个 true/false branch 和 core 计算内容 key。key 包含生成源码、初始化/库配置、Slang build tag 与能力配置以及 `type_header` 依赖；不使用 `context.description`。模块命中时通过 `IModule::serialize()` / `loadModuleFromIRBlob()` 复用 checked IR，内存中按条目/字节上限缓存，磁盘写入 `slang_modules/`，损坏或无法加载时回退到源码编译。
- **批量并行 link**：`SlangPrunedStage::link_many()` 在调用线程按现有 compiler mutex 顺序执行前端 composite/link，然后让多个已链接组件在不同线程上并行执行 `getEntryPointCode()`、`finalize_spirv()` 和 `.spv` 写入。compute 和 raster 都通过 `prepare_variants()` 暴露：
  - `KernelProgram::prepare_variants(count, setup, workers)`
  - `RasterProgram::prepare_variants(count, setup, workers)`
- `setup(i)` 在调用线程按顺序执行，用来设置第 `i` 个 host condition 配置；函数先采样全部条件并去重，只链接缺失的变体。调用返回前不要修改 host 条件，返回后 host 条件停在最后一次配置；之后仍用 `variant()` 取变体。未调用批量接口的代码继续走原有 `variant()` 路径，因此并行 link 需要引擎显式接入批量接口才能受益。
- 当前最终 SPIR-V 的 key 仍包含 stage 的 `context.description`；module IR key 已与该描述解耦，但“按最终选中的模块集合复用最终 SPIR-V”仍是后续优化。

## 剩余优化方向

1. **最终 SPIR-V 按选定模块集合缓存**：把 stage/SPIR-V 的缓存身份从 description 和整份 stage source 中解耦，只由实际选中的模块集合及编译环境决定；description 仅用于日志和文件名。这样同一模块组合在不同场景名下也能复用最终 SPIR-V。
2. **并行独立 stage 编译**：当前只并行同一个 stage 的多个变体 link；`pruned-local` 的多个算法 stage 仍串行编译。可以在 session/global session 隔离和 module IR cache 的基础上并行 stage 构建。
3. **减少实际需要的变体数**：只准备当前场景真正使用的算法/材质组合，按 feature 分组或延迟初始化低差异变体；预链接未使用组合通常只是浪费。
4. **cache I/O 与诊断产物治理**：按需生成 `.slang` 调试源码、批量写入、清理旧版本，以及把 module store 做成可跨项目/跨版本共享的包。
5. **更细粒度的性能回归**：在真实引擎 shader graph 上分别计时模块前端编译、session 创建、composite/link、`getEntryPointCode`、最终 cache 写入，并把本示例的关键维度加入 CI 性能回归。

## 本次相关的代码位置

- [SlangPrunedStage::link_many](../../src/generator/slang/slang_compiler.cpp)：批量变体的条件校验、最终 SPIR-V cache 命中检查和并行 codegen。
- `SlangShaderCompiler::compile_pruned_impl`：模块内容 key、IR cache 读写以及按依赖顺序加载模块。
- [compute.h](../../src/dsl/compiler/compute.h) 中的 `KernelProgram::prepare_variants` 和 [raster.h](../../src/dsl/compiler/raster.h) 中的 `RasterProgram::prepare_variants`。
- 分支裁剪正确性测试：[test_branch_pruning.cpp](../../tests/runtime/test_branch_pruning.cpp) 和 [test_raster_branch_pruning.cpp](../../tests/runtime/test_raster_branch_pruning.cpp)；两者都覆盖了批量接口和重复配置复用。

## 源码

- [compile_benchmark.cpp](compile_benchmark.cpp)：本示例的实现。
- [examples/CMakeLists.txt](../CMakeLists.txt)：`OcarinaCompileBenchmark` target。
- [build_tools/dev.py](../../build_tools/dev.py)：`OcarinaCompileBenchmark` 的 target-family 映射。
