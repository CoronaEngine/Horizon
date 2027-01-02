# Ocarina Compile Benchmark

这个示例用来量化 Ocarina DSL 分支裁剪（host-condition `$if`）对 shader 编译速度的影响，并模拟“打开新场景时只有材质逻辑改变、算法逻辑不变”的情况。它只做 Ocarina/Slang 的 CPU 侧编译和变体链接，不创建设备、管线或 GPU 资源。

它回答两个问题：

1. 和每个算法/材质组合单独全量编译相比，分支裁剪能快多少？
2. 在分支裁剪已经生效后，如果只重编改变的材质模块，理论上还能再省多少？

## 运行

```powershell
cmake --preset examples-release
cmake --build --preset examples-release --target OcarinaCompileBenchmark
cd build\examples\release\bin\Release
.\OcarinaCompileBenchmark.exe --help
.\OcarinaCompileBenchmark.exe --algorithms 4 --materials 4 --revisions 3 --repeats 3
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
| `--keep-cache` | 保留本次运行生成的私有 SPIR-V cache，供检查 |

## 模拟的工作负载

一个场景有 `A` 个算法变体和 `M` 个材质变体，每个“算法 × 材质”组合对应一个最终 shader 变体，共 `A * M` 个 SPIR-V 程序。一次材质版本（`revision`）改变所有材质分支的代码；算法分支代码在该版本序列中保持不变。算法和材质分支都使用宿主循环生成，因此在运行时可以调整 `A`、`M`，无需改源码。

三种获取方式：

| 策略 | 每次材质版本实际编译的内容 | 运行时链接的内容 |
| --- | --- | --- |
| `monolithic` | `A * M` 个完整的、没有 host branch 的 kernel | 无 |
| `pruned-local` | 每个算法各一个 pruned stage，共 `A` 个 stage；每个 stage 含固定算法核心和 `M` 个材质分支 | 每个 stage 链接 `M` 个材质变体，共 `A * M` 个 |
| `pruned-shared` | 一个 pruned stage，含 `A` 个算法分支和 `M` 个材质分支 | 链接 `A * M` 个算法/材质组合 |

`pruned-local` 最接近“渲染器为每个算法维护独立 shader/pipeline，只把材质做成该 shader 的分支”的结构。`pruned-shared` 是更强的共享方案：把算法也作为同一 stage 的分支模块，让同一份算法模块服务所有材质组合。

每次 `revision` 都会为新材质重新编译：

- `monolithic`：重新编译全部 `A * M` 个完整 kernel。
- `pruned-local`：重新编译 `A` 个 pruned stage，然后重新链接全部组合。
- `pruned-shared`：重新编译一个 pruned stage，然后重新链接全部组合。

## 测量口径

- 进程先执行一次不计时的 warmup，覆盖所选策略的编译/链接路径。
- 每次计时都使用唯一的 description，并使用本次进程独占的临时 cache 目录。因此这里测到的是 **process-warm、SPIR-V cache-cold** 的耗时：不会命中已有 SPIR-V cache，但仍包含 cache 文件的写入。
- 使用固定的合成 GPU 能力（`synthetic-desktop-vulkan`），不调用 `ComputePipeline<>::capabilities()`，不要求实际 GPU。算法和材质主体只使用普通浮点运算与 buffer 读写，不走 ray tracing 或可选 float control 扩展。
- 单线程串行执行；没有把并行编译/链接的墙钟时间算进来。
- `build` 是宿主侧创建 Ocarina AST/Kernel 的时间；`stage` 是 `compile_kernel` 编译 pruned stage 的时间；`link` 是逐组合调用 `variant()` 并生成最终 SPIR-V 的时间；`total = build + stage + link`（`monolithic` 没有单独的链接步骤）。
- 每个 pruned 变体会检查 `program.static_variant() == nullptr`（确认 host branch 没有被静态消解）、SPIR-V 非空，以及同一 stage 内所有组合的 variant key 互不相同。
- 汇总取“总耗时中位数对应的那次重复运行”；偶数次重复时取中间两次的平均。分项来自同一次（或同两次）运行，因此分项与 total 可相加。

## 本机参考结果

环境：

- 12th Gen Intel Core i5-12400F（6 核 / 12 线程），32 GiB RAM
- Windows 11 Pro `10.0.26100`
- MSVC 19.42.34435，CMake 4.0.3，Release
- Slang SDK `2026.11`
- 基准基于 Horizon `4dfebcb` 的 `ocarina_experiment` 分支
- 2027-01-02 实测

### 默认负载：`A=4, M=4, R=3, repeats=3`

共 16 个 shader 变体，连续打开 3 个材质版本：

| 策略 | build (ms) | stage/compile (ms) | link (ms) | total (ms) | 相对 monolithic 总耗时 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `monolithic` | 10.828 | 5972.031 | — | 5982.859 | 1.000× |
| `pruned-local` | 5.011 | 1668.065 | 1053.415 | 2726.491 | 2.194× |
| `pruned-shared` | 1.989 | 505.355 | 1122.128 | 1629.471 | 3.672× |

对应的 `stage / (stage + link)`：

- `pruned-local`：61.3%
- `pruned-shared`：31.1%

也就是说，在 `pruned-shared` 已经达到 monolithic 3.67× 总加速的同时，链接/逐变体代码生成占了 compile+link 时间的约 69%。即使假设 stage 编译完全不花时间，也只可能把 compile+link 再缩短约 31%；而真正的“只重编材质”优化还必须重新编译变化了的材质模块，实际收益会低于这个上限。

### 规模对照：`R=1, repeats=3`

| A | M | 变体数 | monolithic total (ms) | local total (ms) | local 加速 | shared total (ms) | shared 加速 | local stage share | shared stage share |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | 1 | 4 | 496.544 | 547.038 | 0.908× | 231.217 | 2.148× | 84.7% | 62.1% |
| 4 | 4 | 16 | 1966.817 | 888.381 | 2.214× | 525.259 | 3.744× | 61.0% | 30.4% |
| 4 | 8 | 32 | 3945.852 | 1373.988 | 2.872× | 948.677 | 4.159× | 47.0% | 19.9% |
| 8 | 4 | 32 | 3911.116 | 1774.944 | 2.204× | 931.270 | 4.200× | 61.1% | 20.0% |

从这组数据可以看出：

- `M=1` 时 `pruned-local` 略微变慢（0.908×）：只有一个材质时，材质分支没有可摊薄的变体收益，额外的 stage 编译和链接是纯开销。`pruned-shared` 仍然更快，因为它复用了算法分支模块。
- 变体越多，`shared` 相对 monolithic 越快，但 `shared stage share` 越低（16 变体约 31%，32 变体约 20%）。stage 编译量大致随 `A+M` 增长，而链接量随 `A*M` 增长；最终每个变体的链接/代码生成成为主要成本。
- `pruned-local` 的 stage share 一直较高，是因为它把每个算法的核心代码各编译了一遍。这正是“每个算法一个独立 shader、只把材质分支化”的引擎结构下会出现的现象；要跨 shader 消除这份重复，需要本章节之后列出的跨 kernel 模块复用。

### 关于“只重编材质”的判断

把本次实验和当前 Ocarina 实现对照后，可以得到一个有边界的结论：

- 相比全量重编，分支裁剪确实能明显减少重复工作；把算法也纳入共享 stage 时收益更大。
- 但分支裁剪本身不是“材质模块增量编译”。每次构建 pruned stage 都会创建新的 Slang session，加载 header、core 以及每个 host branch 的 true/false 模块；材质改写会改变整个 stage 的 hash 和 cache prefix，算法模块也一起重编。真正需要增量复用算法模块的能力目前没有接入。
- 即使补上这部分能力，收益也被 stage share 限制：默认 `shared` 负载最多约 31%，32 变体时约 20%。如果团队当初预期“只重编材质”能接近消除大部分编译时间，这个上限可以解释为什么实测收益低于预期。
- 反过来，如果目标只是缩短场景打开的总时间，分支裁剪配合共享 stage 已经能带来明显收益；进一步优化应同时针对逐变体 link/codegen，而不只是材质模块的缓存。

## 当前实现里相关的代码位置

- [SlangPrunedStage::link](../../src/generator/slang/slang_compiler.cpp)：每个组合都会把 core、entry、header 和每个 branch 选中的一个模块放入 composite，再执行 Slang link 和 SPIR-V codegen；最终 SPIR-V 按 condition bits 缓存。
- `SlangShaderCompiler::compile_pruned_impl`：每次调用都创建新的 Slang session，并通过 `loadModuleFromSourceString` 加载 header、core 和全部 branch 模块。stage key 由 header、core、所有 branch source 以及 `context.description` 等信息计算。
- 现有分支裁剪测试：[test_branch_pruning.cpp](../../tests/runtime/test_branch_pruning.cpp) 和 [test_raster_branch_pruning.cpp](../../tests/runtime/test_raster_branch_pruning.cpp)。本示例专注编译耗时，不替代这些正确性测试。

## 优化方向清单（按建议优先级）

1. **做模块级内容缓存，而不是只缓存最终 SPIR-V。**
   现状：`compile_pruned_impl` 每次都重新创建 session 并加载 header、core 和全部 true/false branch 模块；只有最终按 condition bits 命名的 SPIR-V 文件被缓存。把 Slang 模块/IR 以“模块源码内容 + 编译器配置 + 目标能力”为 key 持久化，算法、header、core 等未变模块跨材质版本复用，材质变化时只加载/编译改变的材质模块。这是最直接对应“只重编材质”的方向，但收益受本示例测得的 stage share 限制（`shared` 默认负载约 31%，`local` 约 61%），且实际只会重编材质模块，低于“整段 stage 免费”的乐观上限。

2. **优先优化逐变体链接与 SPIR-V codegen。**
   在 `shared` 默认负载中，link 占 compile+link 的约 69%；32 变体时超过 80%。每个变体都会重新做 composite link 和 entry-point codegen，而且每个 branch 无论选中与否都会有一个模块进入 composite（包括空模块）。可以先把每个变体真正需要的分支模块收集完整，再按需链接；缓存可复用的 header/core composite；合并不互斥的 one-hot 选择，避免把大量空模块加入 composite；并评估重复变体去重。当 stage 共享后，这通常是剩余的最大成本。

3. **提供跨 kernel / 跨 shader 的模块库，让算法真正编译一次。**
   当前分支裁剪的模块共享只发生在同一个 kernel 的 stage 内。`pruned-local` 里每个算法 shader 都重新编译自己的算法核心，三个材质版本下 stage share 仍有约 61%。如果引擎结构是“每个算法一个 shader”，需要把算法函数/模块编译成可被多个 kernel、多个 pipeline 链接的库，再与材质模块组合。`pruned-shared` 的对照说明，一旦算法能跨材质共享，编译开销还能明显下降；当前示例只是把这种共享限制在单个 stage 内。

4. **把缓存身份和调试名称解耦。**
   当前 stage/SPIR-V key 会包含 `context.description`；如果引擎把场景名、材质实例名或临时路径放进 description，算法模块即使内容完全相同也会 miss。内容寻址的 key 应只由模块源码、编译选项、目标能力等决定；description 只用于日志、文件名前缀或诊断。

5. **评估并行化，同时先处理 session 与锁。**
   当前示例和编译路径是串行的，编译由 compiler 的 mutex 保护。可以为相互独立的 stage 编译、变体链接分别准备 session/global session（或进程级 worker），把多个材质变体的 link 并行化。仓库里已有 `ShaderCompilationBatch` 接口，但当前编译路径没有使用它；需要验证 Slang session 的线程安全、模块生命周期和目标能力组合，不能只加线程。

6. **减少变体数量与按需链接。**
   实测中 link 成本随 `A*M` 增长，stage 编译成本大致随 `A+M` 增长。引擎可以根据当前场景实际使用的材质/管线，只对需要的材质变体调用 `variant()`；对低差异的材质做 feature 分组/分桶；把材质依赖图记录下来，以便材质更新时只失效相关变体。对于不使用的变体做预链接通常只是浪费。

7. **治理 cache I/O 和诊断产物。**
   每个 cache miss 都会写 `.slang` 调试源码和 `.spv`；材质版本不断变化时会积累大量文件。可把 `.slang` 调试文件改为按需生成，使用 content-addressed store 去重，批量写入并清理旧版本。本示例的宿主 build 时间占比很低（默认负载中小于 0.2%），所以优先优化 Slang 模块加载、link 和 codegen，而不是 Ocarina AST 构建；但磁盘/cache 扫描在大量材质的真实工程里值得单独计时。

8. **补齐分阶段计时和性能回归基准。**
   本示例已经给出 build / stage / link 的粗粒度拆分。下一步应在真实引擎 shader graph 上分别计时：模块前端编译、session 创建、composite link、entry-point codegen、SPIR-V cache 写入，以及不同目标能力和 raster/compute 路径。把本示例的 `A/M/R` 扫描和真实场景的关键维度加入 CI 性能回归，避免把优化集中在错误阶段。

## 源码

- [compile_benchmark.cpp](compile_benchmark.cpp)：本示例的实现。
- [examples/CMakeLists.txt](../CMakeLists.txt)：`OcarinaCompileBenchmark` target。
- [build_tools/dev.py](../../build_tools/dev.py)：`OcarinaCompileBenchmark` 的 target-family 映射。
