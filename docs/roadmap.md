# Ski 总路线图

> 更新：2026-12-24。本文是 Ski 当前**唯一的状态源**：只维护主线状态、按需路线、明确不做事项与已确认决策。
> 专项设计、阶段执行记录和历史 benchmark 见各设计文档与 [`roadmap-history.md`](roadmap-history.md)，不在本文重复维护。

## 状态口径

- **已完成**：已落地并有测试覆盖，不再作为主线计划。
- **维护模式**：核心已完成，只在明确需求或缺陷出现时修改。
- **进行中**：当前正在推进。
- **按需**：设计边界已明确，达到触发条件才排期。
- **暂缓 / 不做**：当前不进入计划，或明确排除在范围外。

---

## 1. 当前状态

### 1.1 主线概览（2026-12-24）

| 领域 | 状态 | 说明 |
| --- | --- | --- |
| 语言与类型系统 | 已完成 | 宏 v1、泛型、`proto` / `ref` / `weak`、运算符重载、枚举与静态类型检查已落地；见 [`architecture.md`](architecture.md) 与语言计划 |
| 运行时 / VM / JIT / GC | 已完成（维护模式） | 静态快路径、JIT、GC safepoint / 线程 GC 可靠性已收尾；AOT / 字节码缓存已启用：A0 / A1 已完成，standalone 有 `bytecode` 与 `native` 两级；JIT / GC 后续优化冻结（仅允许三后端共同优化计划内的受限标量快路径）；AOT 性能优化列为下一阶段方向 |
| AOT / 自举 | 标量优化已完成；自举待立项 | native AOT 已落地并覆盖全部编译器生成 opcode；[`backend-optimization-plan.md`](backend-optimization-plan.md) U0–U8 已完成并通过 DoD 签核：共享 `ScalarPlan`、标量契约、AOT / JIT / VM 标量快路径、未装箱调用 / direct tail、默认启用、开关矩阵、基线门禁与 sanitizer / soak 复核全部收尾；自举性能前置基础可用，运行时保持 C++ 的前端 / 中端自举按独立 roadmap 条件推进 |
| `std` 基础库 | 已完成（维护模式） | 文件、流、console、config、cache、kv、db、编码、线程、测试框架等主线已落地；旧 API 名已清理并统一到 `std.*` |
| 网络与服务端 | 已完成 | `std.net` / `std.http` / `std.server` 分层、HTTP/1、HTTP/2、TLS、IPC / RPC、通用 server host N0–N6 已落地 |
| Tensor / 线性代数 | 已完成（维护模式） | Tensor P1、`std.linalg`、QR / SVD / Eigh / eig / Cholesky / lstsq、复数 tensor 与复数矩阵封装已落地；T0–T5 通用接口及 T1/T2/T3 SIMD 已完成 |
| 设备与可选后端 | G0/G0.5 完成；G1+ 按需 | 设备/provider 查询、device 作用域 override、`backends/common` C ABI 已落地；`backends/cuda` 为独立骨架，G1 起实现设备数据面与 kernel；T6 等待 G1/G6 |
| ML 推理 | 已完成（维护模式） | `std.nn` forward-only 层与 `examples/llm` 参考运行时已落地；不做完整训练平台 |
| 包管理 / 配置 / 嵌入 | 部分完成、其余按需 | 本地/私有包流程、`std.config` JSON 与 TOML 只读子集、E0 helper、E1 `ski_engine` C API 已落地；公共生态、E2、K0–K3 按需 |
| 工具链 / 发布 / CI | 已完成 | `ski test`、LSP / formatter / lint、安装包与 `v*` release workflow、Linux / macOS / Windows CI 已落地 |
| 平台范围 | 已固定 | 仅 64 位 CPU；Windows x64 使用 MSYS2 UCRT64 GCC，发布矩阵为 Linux x86-64 / macOS arm64 / Windows x86-64 |

### 1.2 当前活跃任务与下一步

当前进入维护与按需演进模式；已确认下一阶段方向为 **native AOT 运行效率优化**，以及在此基础上推进的 **前端 / 中端自举**，均未设固定发布日期：

1. **Native AOT 性能**：先建立编译器类负载与 C / Rust 对照基准，再按数据优化未装箱标量 / 槽位、string / bytes 与容器快路径、直接调用 / 内联、分配与引用计数开销；不重写 C++ 运行时。第二阶段计划见 [`frontend-performance-plan.md`](frontend-performance-plan.md)。
2. **前端 / 中端自举**：在 `ski_native_runtime`、运行时与 builtins 保持 C++ 的前提下，把 lexer / parser / typechecker / 字节码与 BytecodeIr 构造逐步迁到 Ski；先打通 stage0 → stage1 → stage2 与镜像闭环；直接脚本 / REPL 需在前端性能达标后再替换 C++ 前端（实现路线与嵌入式 / AOT 交付边界见 [`bootstrap-plan.md`](bootstrap-plan.md)）。

出现其他新需求时按以下优先级选择：

1. **有明确 GPU / device 工作负载**：从 [`gpu-backend-plan.md`](gpu-backend-plan.md) 的 G1 开始（设备分配、H2D/D2H、同步、stream）；G1 之前不启动 T6。
2. **有明确 Tensor 性能或功能需求**：以 benchmark / profile 为依据，优先扩展高频 dtype / shape 的 SIMD 或线程分块；不预先堆叠通用算法。
3. **有宿主嵌入或动态执行需求**：按第 2.2 节启动 E2 / K0–K3；否则保持不实现。
4. **其余 std 长尾能力**：按第 2.3 节的触发条件逐项决定，不设长期固定排期。

维护性工程项（低优先，不改变产品范围）：

- nightly 定时任务：接入 `SKI_ENABLE_NIGHTLY` soak / env-ffi 的定时调度与失败归档；
- 平台验证：按需扩大 Windows portable tests 与 benchmark 观察；
- 可选模块化收尾：仅在改动触及对应文件时继续拆分，不做大规模重构。

### 1.3 最近完成摘要

- Tensor 通用接口 T0–T5：裸 buffer、比较/逻辑/mask、数学扩展、索引/散射/查询、通用 layout、storage buffer 与跨插件 `ski_tensor_view` C ABI 已完成；T3 的 `any/all/count_nonzero` 及 T1/T2/T3 SIMD 已补充。
- Tensor 设备与引导接口：G0/G0.5 设备查询、显式传输接口、provider/backend 解析与 OpenBLAS 可选用 dtype 覆盖已完成；CUDA 后端停在 G0 骨架。
- 运行时与工具链：`std.test` / `ski test`、嵌入 C API E0/E1、LSP / 发布打包与 CI 分层持续完成。
- 近期完整完成记录已归档到 [`roadmap-history.md`](roadmap-history.md)。

---

## 2. 按需路线图

下列事项只有出现明确需求或触发条件时启动；编号用于跟踪，不代表当前排期。

### 2.1 Tensor / 线性代数 / 设备

| 事项 | 触发条件 | 形态与边界 | 文档 |
| --- | --- | --- | --- |
| GPU / device backend G1–G7 | 有明确 GPU 大规模矩阵 / ML / 媒体工作负载，且需要显式设备执行 | 按 G1 设备内存/显式传输/同步 → G2 逐元素 kernel → G3 cuBLAS matmul → G4 归约/NN → G5 attention → G6 fiber/流协同 → G7 内存池推进；默认构建不引入 CUDA 依赖，不支持时返回 `tensor.op_unsupported` | [`gpu-backend-plan.md`](gpu-backend-plan.md) |
| Tensor T6 异步 / stream 公开接口 | G1 设备数据面与 G6 fiber/event 语义已落地，且确有异步调用需求 | `*_async` 仅在 fiber 内调用并返回同步版本值类型；`launch` / `await` 与事件循环协同，kernel 元素循环内不 yield；不提前暴露 placeholder API 或 vendor 专用接口 | [`tensor-interface-plan.md`](tensor-interface-plan.md)、[`gpu-backend-plan.md`](gpu-backend-plan.md) |
| Tensor 通用接口后续扩展 | 出现新的媒体 / 图形 / mesh / GPU 共用低层原语需求，或现有 SIMD 路径有 profile 数据 | T0–T5 已完成；T2 的 `fmod/remainder` 暂保持标量，后续仅按性能证据补 SIMD；`searchsorted` / 大布局变换可按大输入基准考虑线程池；不把 resize / FFT / 颜色 / BVH 等业务算法放入核心 | [`tensor-interface-plan.md`](tensor-interface-plan.md) |
| Tensor CPU 并行后端 | 大矩阵或大逐元素运算需要多核加速，且现有 worker/thread pool 无法满足 | 优先复用现有 `tensor_parallel`；OpenMP 只作为可选动态后端，不作为默认模型；避免与 OpenBLAS / CUDA 线程池过度订阅 | [`gpu-backend-plan.md`](gpu-backend-plan.md) |
| Tensor 高级线性代数 / 新分解 | 需要现有实数/复数分解、谱分解或新后端之外的算法 | 默认核心保持 CPU fallback；新算法优先通过 `ski_tensor_plugin` op 注册，OpenBLAS/LAPACK 作为可选加速插件 | [`linalg-plan.md`](linalg-plan.md)、[`tensor-plugin-plan.md`](tensor-plugin-plan.md) |
| ML 低精度 / 融合 kernel 扩展 | 端到端推理需要 fused int8 conv、depthwise/grouped int8 或 KV cache 预分配之外的性能 | 在现有 `std.tensor` / `std.nn` 原语与量化接口上扩展；保持 forward-only 边界 | [`ml-inference-plan.md`](ml-inference-plan.md)、[`ml-conformance.md`](ml-conformance.md) |
| ML 运行时插件 | 需要 ONNX Runtime / llama.cpp / 指定模型格式 | 作为独立可选插件或用户包接入，不改变核心 tensor / linalg / nn 边界 | [`ml-inference-plan.md`](ml-inference-plan.md) |

### 2.2 运行时 / 嵌入 / 工具链

| 事项 | 触发条件 | 形态与边界 | 文档 |
| --- | --- | --- | --- |
| E2 `std.eval` / `std.eval_file` | 出现“在当前 VM / 作用域内动态执行 Ski 源码”的真实需求 | 基于已完成 E0 `script_eval` helper 的薄封装；默认 isolated scope、允许 import、错误返回 `fail!` / `result`；不因此公开内部 helper；无需求可长期不实现 | [`embedding.md`](embedding.md) |
| K0–K3 极简嵌入内核 | 需要其他语言动态加载 shared library、裁剪运行时体积、宿主函数回调或 per-engine 限额 | K0 shared library + install → K1 最小 profile → K2 宿主函数/结构化错误/中断限额 → K3 能力边界与资源限制；不等同于不可信代码沙箱，当前仅规划 | [`embedded-minimal-plan.md`](embedded-minimal-plan.md) |
| AOT / 磁盘字节码缓存 A2–A3 | A0/A1 使用数据明确，且需要更高启动/加载性能 | A0 字节码缓存与 A1 应用镜像已落地；standalone 有 `bytecode` 与 `native` 两级（需要原生能力时直接编译本地代码，否则用字节码），A2 若实现只作为运行时内部优化、不单独设 level；A3 的 LLVM 为可选后端；前端裁剪已达 0 符号；不冻结字节码 ABI，不预编译 stdlib | [`aot-plan.md`](aot-plan.md) |
| Native AOT 性能优化 | 推进前端 / 中端自举前，先建立编译器工作负载的性能基线并达到最低可用效率；或生产 AOT 性能出现明确需求 | 按 [`backend-optimization-plan.md`](backend-optimization-plan.md) 建立 VM / JIT / AOT 共享的 `ScalarPlan` 与标量契约，AOT 先行做未装箱标量 / 槽位 / 参数 / 返回值与算术比较，再反哺 JIT 受限快路径与 VM 专用快路；第二阶段按 [`frontend-performance-plan.md`](frontend-performance-plan.md) 优化前端类混合负载；保持 C++ runtime、默认构建与字节码镜像不引入 LLVM 依赖、不改变语义和 `bytecode` / `native` 级别；以编译器类负载与 C / Rust 对照基准验收 | [`backend-optimization-plan.md`](backend-optimization-plan.md)、[`frontend-performance-plan.md`](frontend-performance-plan.md)、[`aot-plan.md`](aot-plan.md)、[`native-frame-plan.md`](native-frame-plan.md) |
| 前端 / 中端自举 | Native AOT 关键性能达到基线，且最小闭环能在 `ski_native_runtime` 中生成可运行的 native 镜像 | 编译器前端（lexer / parser / AST / typechecker）与中端（字节码 / BytecodeIr 构造）逐步用 Ski 实现；`ski_native_runtime`、值运行时、GC / fiber、builtins、镜像与对象加载器保持 C++；现有 C++ AOT lowering 可在过渡期作为 runtime / 后端库复用；先实现「Ski 编译器 → native 镜像 → stage1 自编译 → stage2」固定点，并以脚本冷启动 / REPL 前端性能不回退为门槛；未达标前直接脚本与 REPL 保留 C++ 前端；不重写 runtime | [`bootstrap-plan.md`](bootstrap-plan.md)、[`architecture.md`](architecture.md)、[`backend-optimization-plan.md`](backend-optimization-plan.md)、[`aot-plan.md`](aot-plan.md) |
| JSON API 部署增强 | 多进程部署需要账户锁定；需要本地 DAP debugger；需要 OTLP exporter | 在现有 JSON API 边界内追加，不改变 API 范围；不引入 SSR / 模板等 | [`architecture.md`](architecture.md) |
| 挂起分析缓存（第三方库） | 跨运行复用三方库 mutex / 挂起分析结果，且版本会变化 | 按“包路径 + 版本 + 依赖闭包 hash”缓存，hash 变化自动失效；内置函数继续走 `builtin_suspend.h` 元数据 | [`architecture.md`](architecture.md) |
| FFI fuzz 扩展 | 需要对 manifest / bindgen / 类型布局输入做持续健壮性验证 | 扩展 fuzz target 与 seed corpus，配合 sanitizers；按需不阻塞主线 | [`ffi.md`](ffi.md) |
| nightly / 平台验证 | 有长期稳定性观察或新调用路径需求 | 只补定时调度、归档和 portable tests 范围；不改变产品功能 | [`architecture.md`](architecture.md) |

### 2.3 标准库 / 数据 / 网络 / 生态

| 事项 | 触发条件 | 形态与边界 | 文档 |
| --- | --- | --- | --- |
| `std.config` 新格式 | 需要 TOML 写入或 YAML / INI 配置 | 通过注册式 format handler 接入；YAML 仅受限子集；不启用 `format = "auto"` 内容嗅探；XML 不进入默认格式矩阵 | [`stdlib.md`](stdlib.md) |
| XML 支持 | 有读取 XML 数据或 XML 配置的明确需求 | 单列 `std.xml` / 数据交换能力；默认禁用 DTD 与外部实体 | [`architecture.md`](architecture.md) |
| 旧编码后端 | 有 GB18030-2022 / Big5 / Shift_JIS / EUC-JP 等真实输入 | 作为 `std` 编码后端按模块接入，不污染核心字符串默认路径 | [`encoding.md`](encoding.md) |
| HTTP/2 extended CONNECT | 有代理 / 隧道场景 | 在现有 HTTP/2 栈内扩展，不新建并行 HTTP 栈 | [`network-plan.md`](network-plan.md) |
| QUIC / HTTP3 | 有移动网络切换、弱网队头阻塞或 1-RTT / 0-RTT 需求 | 独立可选模块（如 `std.http3` + CMake option），先 client 后 server；候选项 `ngtcp2` + `nghttp3`；不并入现有 TCP server 模式 | [`network-plan.md`](network-plan.md) |
| 网络 N2c / N7 与 server runtime 抽取 | 第二个 stream 协议要复用 fiber server，或用户需要自定义协议服务 | 按 [`network-plan.md`](network-plan.md) 与 [`server-runtime-plan.md`](server-runtime-plan.md) 先抽 adapter / `std.sys` drain / `std.ipc.shared_state` 等基础能力；model/strategy/worker 编排保留在 `std.server` | [`network-plan.md`](network-plan.md)、[`server-runtime-plan.md`](server-runtime-plan.md) |
| `std.kv` 目录后端 | 有高写入量或大数据量需求 | LevelDB / RocksDB 作为可选目录后端，不放入 `std.db` / `std.cache` | [`stdlib.md`](stdlib.md) |
| 私有包生态 / 交叉编译 | 有私有模块仓库、离线分发或特定平台交叉构建需求 | 公共生态暂缓；私有认证 / proxy / SumDB 按需求接入；vendor / workspace 暂不做 | [`package-manager.md`](package-manager.md) |

---

## 3. 明确不做 / 暂缓边界

### 3.1 语言与对象模型

- 不把默认 `struct` / `list` / `dict` 改成 GC 对象；引用必须显式写 `ref`。
- 不做地址运算、手工释放、裸指针暴露；`ref` 仅作类型化安全句柄。
- 不做 `trait` 继承、关联类型、泛型 trait、动态添加方法或 deprecated `trait` alias；`trait` 与 `impl Trait for Type` 已删除。
- 不做全值 tracing GC，也不做移动 / compacting GC；`ref` 对象只接入现有 collector。
- 不做跨线程共享 ref heap；channel payload 拒绝 `ref` / `weak`（含嵌套），跨线程用 `std.ref.snapshot()` 或 owner 线程消息协议。
- Channel 统一为端点对；不保留无方向共享队列 / `unbounded_channel` / `thread_channel` 旧类型或 `Queue` 兼容层。
- 不自动把回边降级为 `weak`；回边是否保活由字段类型显式表达。
- `_` 前缀成员仅做包私有访问控制，不做名称改写、跨包符号硬隔离或反射隐藏。
- 不做 `any` 动态重载、二元 `**` 自定义重载、链式比较；`**` / `**=` 仍只覆盖标量数值。

### 3.2 包管理与生态

- 公共包生态暂缓；不做面向公众的完整 proxy / SumDB / 模块发现。
- vendor / workspace 暂不做；保持单模块项目 + 全局缓存。
- 私有模块认证与 proxy 鉴权按私有需求逐步接入；不做“无实际用户前的一揽子认证/镜像平台”。

### 3.3 运行时与性能

- JIT 后续优化冻结：per-pc liveness / OSR / deopt / 多级优化不因 GC 重启；GC 不引入 moving / compacting。唯一例外是三后端共同优化计划中共享 `ScalarPlan` 的受限标量快路径。
- 不冻结字节码 ABI，不预编译 stdlib；AOT 在现有 A0–A3 边界内继续优化运行性能与 lowering 覆盖，不因自举重写 C++ 运行时。
- 自举边界：只把编译器前端与中端逐步迁移到 Ski；`ski_native_runtime`、值运行时、GC / fiber、builtins、镜像与 native provider 加载器保持 C++；前端性能未达标前不替换直接脚本 / REPL 的 C++ 前端；lexer / parser 采用手写路线，嵌入式 / AOT / 共享库交付边界见 [`bootstrap-plan.md`](bootstrap-plan.md)。
- rope / 分块字符串表示不做；批量构建使用 `std.string.builder`。
- 冷启动优化以现有 profiling、AST arena、内存输入 fast path 等为界；不做延迟解析函数体、std 动态插件或跨进程 AST 缓存。
- 不在 kernel 元素循环中 yield；CPU 密集并行优先使用现有 worker / thread pool，避免 OpenBLAS / CUDA 过度订阅。

### 3.4 Web、数据、ML 与媒体

- JSON API 不包含 SSR、HTML 模板、静态文件服务器、WebSocket / SSE、multipart、GraphQL、完整 ORM、OAuth 第三方登录。
- `std.cache` 不做 Redis Cluster / Sentinel、pub/sub、Streams、任意命令透传、通用 Lua、RedisJSON / RediSearch、复制与故障转移编排；仓库不捆绑 Redis / Valkey 服务端。
- `std.kv` 在明确需求前不做 LevelDB / RocksDB 目录后端，也不承诺单文件之外的后端。
- ML 不做 autograd / optimizer / 训练循环、模型 zoo、默认 tokenizer / 模型格式运行时；不把 CUDA / GPU 后端引入默认构建；`std.nn` 保持 forward-only 参考层。
- 图像 / 音频 / 视频处理不进入核心 tensor 值域或默认依赖；`std.image` / `std.audio` 只规划基础算法，具体业务处理、文件格式与 codec 放 `extras`、用户包或第三方 native plugin。
- 图形学基础算法不进入核心 tensor：`std.graphics` 只规划通用变换/几何/相交/颜色等基础算法；渲染器、窗口/GPU 设备 API、shader、材质/灯光、模型格式在外层。
- 3D 网格数据模型由 `std.mesh` 规划承载；模型格式、材质、渲染、动画/蒙皮、物理、引擎在外层包或第三方插件。以上媒体 / 图形 / mesh 当前仅保留边界规划，暂不执行。

---

## 4. 已确认决策

以下决策已确认，不作为待讨论项；实现一致性以 [`docs/stdlib.md`](stdlib.md)、[`SYNTAX.md`](../SYNTAX.md) 与专项设计文档为准。

### 4.1 语言与运行时

- `std.task.wait!(e)` 等价 `e.wait()`，要求 `e: task[T]` 并返回 `T`；`launch` 直接作用于完整调用链，结构化并发边界用 `std.task.scope(fn)`。
- `on error` handler 可通过 `return` / `break` / `continue` / `goto` 退出；默认参数值和 `defer` 表达式中的 handler 仍只允许 `recover` / `pass` / `fail`。
- `goto` / label 只支持行首裸 `NAME:`；label 函数级命名，禁止跨函数、跳入内层/兄弟块、`switch`/`match` arm 或跨越 `let`/`const` 声明；含 `yield` 的函数禁止 `goto`。
- 对象抽象只保留结构化 `proto`；`impl Type` 是具体类型方法容器；`ref T` 是类型化、受 GC 管理的句柄，`weak T` 不保活并通过 generation 失效。
- 配置文件格式：JSON 为默认；TOML 只读务实子集已内置；TOML 写入、YAML / INI 通过注册式 format handler 按需接入；XML 单列独立能力，不进入 `std.config` 默认矩阵。
- 平台范围：仅支持 64 位 CPU（x86-64 / ARM64）；x86-32 / arm32 明确不支持；Windows x64 发布固定 MSYS2 UCRT64 GCC；预编译矩阵为 Linux x86-64 / macOS arm64 / Windows x86-64。
- 包生态：公共生态暂缓，先支持私有 / 本地生态；vendor / workspace、公共认证 / proxy 暂不做。

### 4.2 Tensor / 线性代数 / ML

- Tensor 是内建 COW 值类型（类似 `bytes`，不是 userdata 共享句柄）：值语义、读取共享、写入分离；Vector / Matrix 是 rank 1 / 2 包装，读取共享、写入 COW 分离且不隐式写回父矩阵。
- Tensor API 是普通函数式接口：`t = tensor.set(t, i, x)`、`m = m.set_row(i, row)`；模块为 `std.tensor`（C++ 内建）与 `std.linalg`（内嵌包），不拆 `std.vector` / `std.matrix`。
- Tensor 视图：`slice` / `transpose` 返回共享视图；`reshape` 接受连续 tensor 或只去掉长度为 1 的轴；其他非连续布局报 `tensor.not_contiguous`；`contiguous()` 已连续时返回自身；允许 rank 0、空维度，最大 rank 8，shape 乘积溢出检查。
- Tensor dtype：默认 `f64`；支持 `f32` / `f64` / `i8` / `i16` / `i32` / `i64` / `u8` / `u16` / `u32` 与 `f16` / `bf16`，以及交错 `complex64` / `complex128`；整数越界报 `tensor.overflow`，f32 写入就近偶数舍入；浮点归约默认 `f64` 累加、整数默认 `i64`；Tensor 不可哈希。
- Tensor SIMD / 后端：标量 baseline + AVX2 / NEON 运行时选择；支持 `SKI_SIMD=OFF` 与 `SKI_SIMD_LEVEL=scalar|avx2`；非连续输入默认走标量，kernel 不自动连续化；浮点归约只保证同一构建内确定；错误 kind 以 `docs/stdlib.md` 表格为准。
- Tensor 设备与后端：设备（`cpu` / `<provider>:<index>`）是 tensor 值属性，只有显式 `to_device` / `cpu` 改变设备；运算默认不跨设备、不回退 CPU，不支持报 `tensor.op_unsupported`；OpenBLAS/LAPACK 是可选 host-op 插件，CUDA/Metal/HIP 是可选 device backend，公开 API 不暴露 vendor 专用接口。
- Tensor 通用接口：T0–T5 已实现，T6 异步/stream 随 G1/G6 按需；`ski_tensor_plugin` ABI 保持向后兼容，`ski_tensor_view` C ABI 与 `tensor_buffer` 是跨插件/设备边界，host 观察不静默同步设备内存。
- ML 收口为 **inference-first 维护模式**：推理数学、采样、loss、`std.nn` 轻量层与 `examples/llm` 参考运行时已完成；autograd / optimizer / 训练框架、CUDA/device、ONNX Runtime / llama.cpp / 模型格式作为按需独立阶段；`std.nn` 保持 forward-only，`examples/llm` 不承诺稳定 API。

### 4.3 std / 平台 / 发布

- 统一模块导出由 `lib/std/modules.ski` 声明，`package.cpp` resolver 负责 native / script 模块解析与 namespace 共享；新增 std 模块遵守 [`architecture.md`](architecture.md) 分层。
- 文件 API 归一化已完成：`*_path`、标准流异步、`std.console`、`std.kv` task 协议、`std.fs.watch` 与 `std.config.watch` 自动重载已落地；JSON / TOML 只读已内置。
- `std.net` 句柄类型与 API 的破坏性重构已完成并保留迁移表，见 [`migration.md`](migration.md)。
- Redis / Valkey 作为独立 `std.cache`（纯 Ski 包，基于 `std.net` / `std.tls` 的 RESP2），不放入 `std.db`；MySQL / MariaDB 纳入 `std.db`，与 SQLite 共用 `db_internal`；嵌入式 KV 默认 SQLite 单文件后端，目录后端按需。
- `std.server` 作为协议无关 service host，内置 HTTP/1、HTTP/2、TLS 走 native fast path，用户协议通过 Ski adapter 接入；`std.http.server` 保留为兼容入口，不设固定移除日期；不改名 `std.server`，不引入用户 C++ protocol ABI。
- C++ / Ski 分层：native 模块只承载基础运行时、协议解析、存储 / kernel 与驱动；应用和组合层保持脚本；`std.server` runtime 是基础运行时例外，公开门面仍为脚本。
- 发布与工具链：`SKI_JIT` 在 JIT 构建默认开启并保留 `SKI_JIT=0` kill switch；`ski --version`、CPack 命名、安装脚本与 `.github/workflows/release.yml` 是发布基准。
- 自举与 AOT 性能：下一代方向是 native AOT 性能优化与前端 / 中端自举，而非重写运行时；自举编译器仍需通过现有 C++ runtime / AOT 后端提供的低层服务工作，直接脚本与 REPL 的切换以性能门槛为准。

---

## 5. 设计文档索引

| 文档 | 定位 |
| --- | --- |
| [`architecture.md`](architecture.md) | 运行时 / 解释器 / builtins 分层架构、平台矩阵、长期架构决策 |
| [`embedding.md`](embedding.md) | 宿主嵌入 C API：生命周期、求值、调用、值所有权和错误处理 |
| [`tensor-interface-plan.md`](tensor-interface-plan.md) | Tensor 通用接口补全：T0–T5 已实现，T6 随 GPU G1/G6 按需 |
| [`linalg-plan.md`](linalg-plan.md) | 原生 LU / det / solve / inverse 契约、dtype、错误 kind、测试与基础矩阵库收尾 |
| [`tensor-plugin-plan.md`](tensor-plugin-plan.md) | Tensor 扩展 op、native 插件 ABI、backend override 与 unload 生命周期 |
| [`linalg-ml-target.md`](linalg-ml-target.md) | 线性代数 / ML 长期分层、P0–P5 目标与 API 边界 |
| [`ml-inference-plan.md`](ml-inference-plan.md) | ML 推理数学、`std.nn` 轻量层、`examples/llm` 运行时及训练 / CUDA / 模型插件边界 |
| [`ml-conformance.md`](ml-conformance.md) | Tensor / NN dtype、stride、error 矩阵，算子测试与推理基准 |
| [`backends.md`](backends.md) | OpenBLAS host-op 插件、device backend 子项目、加载与 backend override |
| [`gpu-backend-plan.md`](gpu-backend-plan.md) | GPU/device backend G0–G7：设备查询、显式传输、设备 kernel 与流协同 |
| [`network-plan.md`](network-plan.md) | 网络库分层、`std.http` / `std.server` 解构顺序、兼容与测试 |
| [`server-runtime-plan.md`](server-runtime-plan.md) | server runtime 基础能力抽取：drain、shared_state、连接跟踪、HTTP/2 低层会话 |
| [`generic-server-plan.md`](generic-server-plan.md) | 通用 server host：协议无关运行时、Ski protocol adapter、阶段与兼容边界 |
| [`package-manager.md`](package-manager.md) | 包管理设计、锁与信任模型 |
| [`aot-plan.md`](aot-plan.md) | AOT / 字节码缓存执行方案（A0 起步，A2/A3 按需） |
| [`backend-optimization-plan.md`](backend-optimization-plan.md) | VM / JIT / Native AOT 共享静态元数据与标量快路径的三后端联合优化执行计划 |
| [`frontend-performance-plan.md`](frontend-performance-plan.md) | 前端 / 混合负载 AOT 性能优化第二阶段计划（编译器类基准、名称 / 调用 / 容器 / 结构体快路径、自举前端验证） |
| [`static-fast-path-plan.md`](static-fast-path-plan.md) | 静态运行时检查快路径：封闭精确类型、P1–P3 与 A1/A2（已收尾） |
| [`inout-receiver-plan.md`](inout-receiver-plan.md) | `&self` / inout 接收者能力、剩余限制与阶段记录 |
| [`ref-inplace-plan.md`](ref-inplace-plan.md) | `ref` / `&self` / in-place 剩余项与决策 |
| [`value-api-refactor-plan.md`](value-api-refactor-plan.md) | 值 / ref / inout / in-place API 收敛计划与 P0–P6 记录 |
| [`generic-reification-plan.md`](generic-reification-plan.md) | 泛型实参具体化与容器元素类型 |
| [`generic-runtime-plan.md`](generic-runtime-plan.md) | 泛型运行时类型信息保留与约束校验 |
| [`gc-optimization-plan.md`](gc-optimization-plan.md) | GC 触发预算、安全点与线程句柄能力模型 |
| [`embedded-minimal-plan.md`](embedded-minimal-plan.md) | 嵌入式最小运行时档位、编译分级与依赖裁剪 |
| [`embed-aot-plan.md`](embed-aot-plan.md) | `.skie` 嵌入式镜像、嵌入式 bytecode / native AOT 运行时、`ski embed` CLI 与宿主 SDK 实施计划 |
| [`embed-aot-spec.md`](embed-aot-spec.md) | 嵌入式镜像 / AOT / CLI 规格冻结（E0）：`.skie` 格式、C ABI、manifest 与兼容规则 |
| [`test-plan.md`](test-plan.md) | `std.test` 与 `ski test` runner 设计 / 实施记录 |
| [`type-inference-plan.md`](type-inference-plan.md) | 未标注参数 / 返回值推导规则与流敏收窄 |
| [`type-name-value-plan.md`](type-name-value-plan.md) | 类型名与值一致性规则（P1–P5） |
| [`any-elimination-plan.md`](any-elimination-plan.md) | 消除不必要 `any` 的度量与边界 |
| [`math-pow-plan.md`](math-pow-plan.md) | 标量 `**` / `**=` / `std.math.ipow` 的语义、错误分层与实现 |
| [`grad-plan.md`](grad-plan.md) | `std.grad` 反向模式自动微分设计（按需） |
| [`grad-support-plan.md`](grad-support-plan.md) | `std.grad` CNN / 归一化 / 保存恢复扩展（按需） |
| [`data-loader-plan.md`](data-loader-plan.md) | DataLoader 与训练编排（按需，未实现） |
| [`media-plan.md`](media-plan.md) | 图像 / 音频基础算法、裸 buffer、FFT/STFT 的按需边界（暂不执行） |
| [`graphics-plan.md`](graphics-plan.md) | 图形学基础算法：变换 / 几何 / 相交 / 颜色等（暂不执行） |
| [`mesh-plan.md`](mesh-plan.md) | 3D 网格模型与基础处理（暂不执行） |
| [`complex-wrapper-plan.md`](complex-wrapper-plan.md) | 复数 tensor / Vector / Matrix 重构契约与验收 |
| [`complex-nn-plan.md`](complex-nn-plan.md) | 复数 NN 算子与协议约定（E3） |
| [`matrix-view-types-plan.md`](matrix-view-types-plan.md) | Matrix line 类型化与下标 view 契约（B1–B5） |
| [`wrapper-indexing.md`](wrapper-indexing.md) | Wrapper 下标语义与协议规范 |
| [`p6-wrapper-indexing-plan.md`](p6-wrapper-indexing-plan.md) | P6 wrapper 下标历史设计 |
| [`wrapper-slice-step-plan.md`](wrapper-slice-step-plan.md) | Wrapper 切片 step / strided view 实现计划（已完成） |
| [`bytecode.md`](bytecode.md) | 字节码与 VM 设计；未完成后续以本文为准 |
| [`ffi.md`](ffi.md) | FFI 契约、所有权、ABI 与已知限制 |
| [`encoding.md`](encoding.md) / [`unicode.md`](unicode.md) / [`logging.md`](logging.md) / [`lsp.md`](lsp.md) / [`key-semantics.md`](key-semantics.md) | 参考类设计文档；后续项以本文为准 |
| [`thread-type-safety.md`](thread-type-safety.md) / [`env-ffi-thread-safety.md`](env-ffi-thread-safety.md) | 线程安全与 env-ffi 审计记录 |
| [`stdlib.md`](stdlib.md) / [`SYNTAX.md`](../SYNTAX.md) | API 与语言语法权威规范 |
| [`migration.md`](migration.md) | 破坏性变更与旧名迁移出口 |
| [`roadmap-history.md`](roadmap-history.md) | 历史路线、里程碑记录与 benchmark 归档 |

各设计文档只描述方案与最终契约，不再单独维护“当前状态”；若与本文冲突，以本文为准。

---

## 6. 性能回归

固定回归命令：

```bash
# VM/AST 比值（所有用例 VM 应不慢于 AST）
./build/ski tools/bench_vm.ski --bin ./build/ski

# JIT 开关对比（JIT 构建）
SKI_JIT=0 ./build/ski benchmarks/fib_bench.ski
./build/ski benchmarks/fib_bench.ski

# 静态快路径 / inout 基准门限
python3 tools/bench_jit.py --bin ./build/ski --check
python3 tools/bench_inout.py --bin ./build/ski --check
python3 tools/bench_inout.py --bin ./build/ski --jit --check

# 容器增长与线程吞吐
python tools/bench_containers.py --bin ./build/ski --check
python tools/bench_threads.py --bin ./build/ski --check

# 自定义 server 协议吞吐（fiber / threads / processes）
python tools/bench_server_protocol.py --bin ./build/ski --mode all

# Tensor 连续 / 非连续路径（单次，ms 粒度）
SKI_SIMD_LEVEL=scalar ./build/ski tools/bench_tensor.ski
SKI_SIMD_LEVEL=avx2 ./build/ski tools/bench_tensor.ski

# 低精度 matmul / conv / quantized linear（--check 同时校验数值）
./build/ski tools/bench_nn.ski --iterations 10 --check
SKI_SIMD_LEVEL=scalar ./build/ski tools/bench_nn.ski --iterations 10 --check

# 冷启动各阶段（wall / main / import / span）
python3 tools/startup_profile.py --bin ./build/ski --runs 12
```

冻结基线：

- Windows JIT 35/35、Windows 非 JIT 33/33、WSL 35/35，0 警告；
- VM 在所有 `bench_vm` 用例上快于 AST（ratio 0.36–0.90）；
- `thread_bench` 使用多次重复中的最好成绩作为门槛；
- 历史 benchmark 数字、GC 审计细节与阶段记录见 [`roadmap-history.md`](roadmap-history.md)。
