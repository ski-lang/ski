# Ski 总路线图

本文是 Ski 当前**唯一的状态源**：只维护主线状态、已确认决策、按需触发条件和明确不做事项。专项设计细节、阶段执行记录和历史 benchmark 已拆到各设计文档或 [`roadmap-history.md`](roadmap-history.md)，不再在主路线图中重复维护。

## 状态说明

- **已完成**：已经落地并有测试覆盖，不再作为主线计划。
- **进行中**：当前正在推进。
- **待实现**：设计已明确，可以排期。
- **待决策**：需要产品/架构选择后才能排期。
- **按需**：方向明确，但没有实际需求前不排期。
- **暂缓**：明确不作为近期目标。

---

## 1. 当前状态

### 1.1 主线概览（2026-12-21）

| 主线 | 状态 | 下一步 |
| --- | --- | --- |
| JSON API 生产化（M6，P1） | 基础完成 | 完整 stack 捕获与请求级 debug 已落地；账户锁定、本地 DAP debugger、OpenTelemetry exporter 按部署需求推进 |
| 包管理安全与运维（M1） | 核心完成 | macOS `flock` 验证暂缓；交叉编译按需 |
| 包生态与信任（M3） | 按需 | 公共生态暂缓，先支持私有/本地生态；SumDB / proxy / 私有认证按私有需求推进 |
| JIT / VM 与 GC（M4） | 维护中（JIT 静态快路径已完成，后续优化冻结；AOT / 字节码缓存已启用） | JIT 已覆盖全部可执行 opcode；静态快路径 P1–P3 与 A1/A2 已完成（见 [`static-fast-path-plan.md`](static-fast-path-plan.md)），后续优化冻结。moving GC 不做；AOT / 字节码缓存已启用：A0 / A1 已完成，standalone 只有 proto 与 native-aot 两级（见 [`aot-plan.md`](aot-plan.md)）；GC safepoint、环来源预算、weak handle capability 与线程环 collector 删除已落地，见 [`gc-optimization-plan.md`](gc-optimization-plan.md) |
| 文件 / stream / console / kv / watch API 归一化（P0–P3） | 已完成 | `std.fs` 路径与错误归一化、文件型配置字段统一为 `*_path`、标准流异步能力补齐、控制台辅助迁至 `std.console`、`std.kv` 协议与 task 补齐、`std.fs.watch` OS 原生监听；`std.config.watch` 已基于它提供配置自动重载，JSON 与 TOML 只读已内置 |
| 长尾能力与体验（M5） | 按需 | 旧编码、HTTP/2 CONNECT、QUIC / HTTP3（按需实现）、REPL / LSP 体验、LevelDB / RocksDB |
| 对象抽象 / `proto` / `ref` / Channel 模型（M8） | 已完成 | Channel 端点对、结构化 `proto`、struct 内联方法、`_` 包私有成员，以及 `ref` / `weak` / GC / channel payload 拒绝已落地；Windows x64 MinGW-w64/GCC CI 已通过并纳入发布门槛 |
| 用户自定义泛型（M9） | 已完成 | 泛型 struct/enum/函数/proto、显式实例化、约束、默认类型参数、裸 `Box` 补全、递归、VM/JIT 擦除、`std.meta` 泛型入口和 JSON envelope 已完成；通用二进制值格式不在当前范围 |
| 断言与内置语法宏（M10） | 已完成 | `std.assert`、`std.log.enabled`、assert / 日志 / `capture!` 内置 AST 宏已落地；`list!` / `dict!` / `try!` 已决定不实现；用户自定义宏不属于 M10 |
| 用户自定义宏与保留字清理（M11：P1–P5.5 / G1–G6） | 已完成 | AST 级静态模板、受限片段、hygienic、跨包 `export macro` / `import {name!} from pkg;`，以及 `proto`、`fail!` / `recover!` / `pass!` / `wait!`、`launch` / `wait` / `await`、`on` / `error`、`as` / `ref` / `weak` / `is` contextual 均已完成 |
| 操作符重载（O0–O4） | 已完成 | 自引用 proto 约束、`std.ops` 协议、算术/一元负号/相等/比较运算符重写及标准库算法接入 `Comparable`；`Neg` / `op_neg` 支持 `-value` |
| 数值幂 `**` / `**=` / `std.math.ipow` | 已完成 | 标量数值幂；`int, int` 非负指数返回 `int`，其它返回 `float`；显式 `int` 的 `**=` 禁止负指数；tensor / complex / 用户类型使用函数形式，不在此范围 |
| 标准库 API 清理（P0–P4 与旧入口移除） | 已完成 | `kv.StoreApi`、`std.ops` 组合协议、`kv` 的 dict 选项、`graph` 的 `result` envelope 与 `fsm.MachineApi` 已落地；旧名 `len` / `iter!` / `std.string.split_ws` / `fsm` 包级入口已移除，统一 `std.*` 规范路径 |
| `std` 异步 API 与 fiber 模型对齐 | 已完成 | 脚本可见异步 API 统一为 `*_async`；`*_async` 返回同步版本的值类型，仅能在 fiber 内调用，`await f()` 等价 `std.task.wait!(launch f())`；原生 ABI v5 将 `ski_api.call_task` 改名为 `call_async`，v1–v4 模块需重新编译；内部 `call_task_builtin` 等 helper 名保留 |
| `std.cache`（M7）/ `std.kv` | 已完成 | 维护中；Valkey 集成服务已在 `linux` CI job 中运行 |
| `std.config` 格式矩阵 | 部分完成 | JSON 已内置；TOML 只读务实子集已内置；TOML 写入、YAML / INI 未来按需求通过注册式 format handler 接入，YAML 仅支持受限子集；XML 单列独立计划，不进入默认格式矩阵 |
| FFI 平台 CI / fuzz | 按需 | 仅支持 64 位 CPU（x86-64 / ARM64），x86-32 与 arm32 明确不支持；Windows x64 仅 MinGW-w64/GCC CI 为发布门槛且已通过，不含 MSVC 适配；fuzzers job 构建并 smoke HTTP/1 parser、type-text parser 和 thread-transfer codec；FFI fuzz（manifest / bindgen 等输入）、seed corpus 与 nightly 长跑按需，见 [`architecture.md`](architecture.md) 和 [`ffi.md`](ffi.md) |
| 向量 / 矩阵 / 张量（P1 + 基础矩阵库 + 高级线代） | 已完成 | `tensor` / `std.tensor` / `std.linalg` 的核心 API、LU / `det` / `solve` / `inverse`、QR / SVD / Eigh / eig / eigvals、Cholesky、lstsq、`least_squares` / `pseudo_inverse`、rank / condition / norms，以及基于 complex tensor 的 `ComplexVector` / `ComplexMatrix` 和 `complex_solve` / `complex_inverse` / `complex_det` / `complex_eig` / `complex_eigvals`；上述实数与复数分解均自带 CPU fallback，OpenBLAS/LAPACK 参考插件只作为可选加速后端；G0/G0.5 统一 device/backend 查询接口已完成，CUDA device backend 骨架位于 `backends/cuda`，G1 起实现设备数据面与 kernel，见 [`gpu-backend-plan.md`](gpu-backend-plan.md)；ML 推理层见下一行 |
| ML 推理栈（std.nn / examples/llm） | 已完成（维护模式） | `std.nn` 提供 softmax / top-k / loss、`Linear` / `LayerNorm` / `MultiHeadAttention` / `TransformerBlock`、GQA / 批量 attention / CNN / 量化接口；`examples/llm` 承接采样与惩罚、beam search、KV cache、`Transformer` 与 `generate*`。只做 forward；autograd / optimizer / 训练、CUDA、模型格式与 tokenizer 由可选插件或用户层提供，边界见 [`ml-inference-plan.md`](ml-inference-plan.md) |
| 低精度张量 | 核心完成 | `i8` / `i16` / `f16` / `bf16` dtype；AVX2 int8 matmul（32 列并行）、f16 F16C+FMA、bf16 位拼接+FMA；连续逐元素/scale/归约 SIMD；C++ quantize/dequantize、fused `matmul_i8_scaled`、`unfold2d`；`nn.quantized_linear_packed` 与 int8 conv（含融合 `tensor.conv2d_i8_scaled` 与 depthwise 直算）已接入；`std.nn` 层保留 f16/bf16 dtype；KV cache 预分配已具备 |
| 线性代数 / ML 基础目标 | P5 完成 | 分层与 API 边界见 [`linalg-ml-target.md`](linalg-ml-target.md)；P1–P5 已完成：tensor core、linalg fallback、NN 原语、可选后端、文档 / 测试 / 推理基准；生成运行时已抽到 `examples/llm`；一致性与基准见 [`ml-conformance.md`](ml-conformance.md) |
| 统一模块导出机制 | 已完成 | `lib/std/modules.ski` 统一声明 native / script 模块；私有 native + 单一 resolver + 懒加载 script 模块，见 2.1 |
| 网络库分层与 server 运行时（N0–N6） | 已完成 | `std.server` 门面、`_server` native namespace、`http_server.cpp` runtime 拆分、IPC / RPC 文档分类、server conformance 与基准说明均已落地；N4 已把 `std.route` / `std.web` 迁到 `extras/web`，剩余 N2c / N7 为条件触发项，见 [`network-plan.md`](network-plan.md) |
| 通用 server host（G0–G6） | 已完成 | G1 host seam、G2 dict/Callable 协议接口、G3 HTTP adapter 路由、G4 Threads/Processes、G5 TLS ALPN/require/multiplexed run hook、G6 示例/一致性/基准收尾均已完成；见 [`generic-server-plan.md`](generic-server-plan.md) |
| `std.test` 与 `ski test` 测试框架 | 已完成 | `std.test` 库与 `ski test` runner（并行子进程、硬超时、TAP/JSON/JUnit、快照、fixture、matcher、`only`/`skip`）；内部套件已迁移；见 [`test-plan.md`](test-plan.md) |
| 嵌入式最小运行时分级（B0–B3、B6） | 已完成 | `SKI_PROFILE=embed/app/full` 预设、特性名与依赖校验、std 模块/内建条件化、compute/网络拆分与核心测试矩阵；tensor 值表示与 kernel 仍在 `src/runtime`；B4/B5 不排期；见 [`embedded-minimal-plan.md`](embedded-minimal-plan.md) |

### 1.2 最近完成

- Tensor 统一设备与后端接口（G0/G0.5）：新增 `std.tensor.device/devices/to_device/cpu/synchronize`、`backend_providers()/resolve_backend()`、device 作用域 backend override 与可选构造 `device` 参数；设备表示泛化为 provider + index；可选后端整理到 `backends/openblas`（host-op 插件）与 `backends/cuda`（独立 MSVC+CUDA 子项目），共用 `backends/common/include/ski_device_backend.h` 通用 device backend C ABI；CUDA 设备数据面待 G1；另记录 [`media-plan.md`](media-plan.md) 图像/音频规划（暂不执行）。
- Tensor 通用接口 T0-T5：新增 `from_raw_bytes` / `to_raw_bytes` 裸 buffer 接口，`eq/ne/lt/le/gt/ge`、`logical_and/or/not`、`isnan/isinf/isfinite`（返回 `u8` mask），`floor/ceil/round/trunc/sign`、`minimum/maximum`、`reciprocal/rsqrt/exp2/log2/log10`、`fmod/remainder`，`pad/flip/roll/tile/stack/unbind` 通用 layout，`nonzero/masked_select/scatter/scatter_add/index_put/unique/searchsorted` 与 `any/all/prod/count_nonzero`；T5 将 storage 数据改为 `tensor_buffer`（device/nbytes/owner/readonly，host-only 访问不隐式同步），新增 `backends/common/include/ski_tensor_view.h` 纯 C 视图描述并在 `ski_tensor_api` 追加兼容的 `view()`；T6 仍按 [`tensor-interface-plan.md`](tensor-interface-plan.md) 规划。
- Tensor T2 逐元素数学 SIMD：连续 `f32`/`f64` 的 `floor/ceil/round/trunc/sign`、`minimum/maximum`、`reciprocal/rsqrt/exp2/log2/log10` 接入 AVX2/NEON 向量内核并复用 `tensor_simd` wrapper 的线程分块，`fmod/remainder` 保持标量；保留标量参考与 `SKI_SIMD_LEVEL=scalar`/`SKI_SIMD=OFF` 回退。
- Tensor T1 比较/逻辑/mask SIMD：连续 `f32`/`f64` 的 `eq/ne/lt/le/gt/ge`、`logical_and/or/not`、`isnan/isinf/isfinite` 与连续 `u8` mask 的 `logical_and/or/not` 接入 AVX2/NEON 内核并复用线程分块，保留标量参考与 SIMD 关闭回退。
- Tensor T3 any/all/count_nonzero SIMD：连续 `f32`/`f64` 的全量归约与任意轴归约、连续 `u8` 的全量及末轴归约使用 AVX2/NEON 计数值内核，`any/all` 由非零计数派生；保留标量参考与 SIMD 关闭回退。
- LSP / 工具体验增强：check-only 分析结果附带函数完整签名（含推断参数/返回类型与 `T: Constraint` 泛型约束）以及 struct / enum / proto 声明成员；hover 与 completion 展示函数、方法、字段和类型签名，支持按接收者推断类型解析成员并修复未知标识符因 fallback 误显示为 keyword；新增 `textDocument/signatureHelp`（`(` / `,` 触发，方法跳过隐式 `self` 槽位），并在工作区索引中保存导出符号签名。
- 发布打包与用户安装：新增 `ski --version`（版本 / 平台架构 / JIT 状态）；CPack 包名统一为 `ski-<version>-<os>-<arch>` 并包含 `THIRD_PARTY_NOTICES.md`；Windows 以 NSIS `setup.exe` 为主安装包、ZIP 为便携包；Linux / macOS 提供 `tar.gz` + `tools/install.sh` 安装到 `~/.ski`；`v*` tag 触发 `.github/workflows/release.yml` 构建、smoke test、生成 `SHA256SUMS` 并发布 GitHub Release，详见 [`releasing.md`](releasing.md)。
- 延迟类型检查的 generator 摘要补齐：未注解顶层 generator、泛型 generator、方法、顶层装饰器函数及装饰器生成的 wrapper 的 yield 元素与 send 类型纳入依赖图/SCC 预推断并写入 `function_code` 摘要，前向调用、自递归 generator 与普通函数前置调用 lint/LSP 均得到精确类型；裸 `callable` 标注保留已推断函数签名，内联 `struct` 装饰器方法在 check-only 模式也完成类型登记；LSP hover / completion 展示推断后的 `generator[element, send]`；诊断抑制预推断仍发布安全摘要，实际声明按序复检。
- `&self` / `ref` 挂起风险静态诊断：lint/LSP 通过函数级 `may_suspend` / `may_write_receiver` 依赖固定点检查 `&self` 方法跨挂起点并传播装饰器隐藏 body、`self` 方法调用、局部/直接 lambda 与回调参数；识别 task 的 `.wait()`（`task_wait` 标记）避免自定义 `wait` 误报；`ref` / `weak` 参数、局部别名或结构字段按基本块/分支路径做读后写跨度分析，纯只读或互斥分支不误报；支持 `SKI_SUSPEND_LINT=0` 关闭与 `SKI_SUSPEND_LINT=error` 升级。
- 未注解推断值的动态修改策略一般化：下标 / 字段写入、容器修改方法（`append` / `insert` / `merge` / `add` / `push` 等）、对应内建函数及 `&self` 方法对未注解推断根绑定放宽类型实参并同步更新推断类型（如 `list[any]`）；显式注解与字段声明仍严格检查；LSP 的推断结果同步反映放宽后的类型。
- 变量与 struct/enum 字段统一默认初始化：支持 `name: T = expr;`、`name: T;`、`name = expr;`、`name;` 四种字段形式；类型标注作为写入约束，缺失类型为 `any`；默认值递归覆盖基础类型、容器、非空 union、pair/tuple、struct、enum 与泛型实例化；`tensor`、`std.array.Array`、`std.linalg.Vector`/`Matrix` 等无自然默认值类型及可空传播规则已落地；`std.meta`/`std.struct.decode`/跨线程类型元数据同步字段默认标记与隐式默认求值。
- `std.test` 测试框架与 `ski test` runner：P0–P4 已完成，测试库迁入 `lib/std/test.ski`，`extras/testing` 原型结束；支持并行子进程、超时、TAP / JSON / JUnit、快照、fixture、matcher 与 `only` / `skip`。
- 静态运行时快路径与 JIT P1–P3 / A1–A2：封闭精确类型变量存储、参数、返回值与字段/下标写入；字面量/pattern/tiny 调用、递归帧、槽位整数、全局/字段/下标缓存、`&self` 与常量键 `STORE_BACK_PLACE` 等优化；`SKI_STATIC_FASTPATH=0`、GC stress 差分与官方基准门限通过，详见 [`static-fast-path-plan.md`](static-fast-path-plan.md)。
- 泛型具体化与运行时类型保留：`type_instance` intern、兼容匹配 + COW、结构相等、帧级 `TypeEnv`、跨线程完整类型文本与运行时约束校验落地，见 [`generic-reification-plan.md`](generic-reification-plan.md) 与 [`generic-runtime-plan.md`](generic-runtime-plan.md)。
- 嵌入式最小运行时分级：`SKI_PROFILE=embed/app/full`、特性条件化与核心测试矩阵（B0–B3、B6）完成，见 [`embedded-minimal-plan.md`](embedded-minimal-plan.md)。
- vm Executor 拆分：`vm.cpp` 6,226 → 108 行；Executor 声明集中在 `vm_executor.h`，run 循环与指令域拆到 `vm_exec_{run,ops,jump,values,symbols,calls,stack,binary,params,slots,frames}.cpp`
- typecheck 拆分：`typecheck_checker.h` 只保留声明，Checker 方法按域拆到 `typecheck_{stmt,infer,decl,literal,expr_helpers,range,call,expr,env,generic_methods,pattern,func,ops,ns,types_methods,assign}.cpp`
- JIT `&self` 错误路径泄漏修复：拒绝不可写接收者时释放 receiver 与参数，`-L lsan` 恢复全绿
- tuple 完善：打印为 `(a, b)`；支持 `()` / `(1,)` 字面量、`tuple[]` / `tuple[int]` 类型与 `(a,)` / `()` 解构模式
- tuple 赋值：`let a, b = ...` / `const a, b = ...` 解构声明可省略 tuple 括号，单目标 `let x = 1, 2` 打包为 tuple；新增 Python 风格 `a, b = b, a` 同时赋值语句（等式右侧先整体求值，REPL 顶层可省分号）
- 新增 `std.ref.get` 显式解引用、`std.meta` 对 `ref` / `weak` 返回 `TypeKind.Ref` + `target`、`std.traits.Printable`、`std.list.insert` / `remove_at`
- Windows TLS 链接修复：`user_macros` 的共享 thread-local 状态改为单一定义，MinGW 不再报重复 TLS init function
- CI 分层：`linux` / `sanitizers` / `tsan` / `fuzzers` / `windows-mingw` / `macos` / `profiles` 全部通过；macOS 默认启用 JIT 并在完整非基准套件中覆盖 A64 JIT smoke / differential；Windows UCRT64 全量构建与 portable tests 通过，fuzzers smoke 通过
- fuzz corpus：三个 fuzz 目标带 seed corpus 在 CI smoke
- sanitizer 恢复：TypeNode intern 改为进程级并加锁，新增 `static_type_test`；ASan/UBSan 10 个 shard 通过；修复 `tensor.concat` 零长度 `memcpy` 的 UBSan 报告
- LSan 恢复：修复 root scope 清理、worker / script 线程 import seed、lexer lookahead、HTTP client / process I/O 临时值、process-server native join 参数 double-free 与主线程 int 缓存 teardown；`-L lsan` 5/5 通过（含 io_scripts）
- TSan 稳定化：修复 worker 启动阶段 `yyin` 无锁读取与 flex scanner reset 的竞争；恢复 `worker_vm_tsan_test` / `env_ffi_tsan_test`，全量 TSan 通过；libuv 等未插桩模块的报告用 `ignore_noninstrumented_modules` 隔离
- embedded package include：新增 `embedded_includes.*`，`std.nn` 已拆出 internal、layers、ops、attention、tensor_ops、rope、norm、losses、activations、init、conv、state、quant 十三个片段，`nn.ski` 3,917 → 732 行
- Windows PostgreSQL：libpq 增加链接探测，自动禁用与 MinGW 不兼容的 MSVC 构建库；Windows CI 显式关闭 PostgreSQL 驱动
- 文件 / stream / console / kv / watch / config.watch 归一化 P0–P3：新路径与错误模型、`*_path`、`std.console`、`std.kv` task 协议、`std.fs.watch` OS 原生监听、配置自动重载
- `std.config` JSON 子集：分层合并、环境变量、typed getters、`save` / `watch` 及完整错误语义
- 服务 CI：PostgreSQL / MySQL / Valkey 集成服务与全量 ctest
- RBAC / 角色、权限 middleware、W3C trace context、访问日志 trace 字段与请求级 debug middleware（授权 header、事件时间线、脱敏变量摘要）
- `std.cache` Redis / Valkey 客户端与共享 Session / 限流 store；SQLite 单文件 `std.kv`
- 启动 profiling、AST arena、内存输入 fast path；JIT 默认启用并保持开关 kill switch
- GC 可靠性：VM / AST / JIT / worker / server / native async / FFI 安全点，scope/cell/ref 预算与 `SKI_GC_STATS`，Message handle weak capability，线程环 graph collector 删除，VM/JIT closed upvalue cell root 泄漏修复；`std.gc.stats()` 诊断入口
- Ref 容器目标：`ref(expr)` 接受任意非 ref/weak/null 值；容器 ref 支持字段/下标读写、`ref.*` 快照与 `std.ref.set` 替换，GC / weak / 线程限制保持；原地 API 可在此之上实现
- `&self` inout 接收者：只读 `self`、值/ref/weak/动态接收者写回、字段/下标 `STORE_BACK_PLACE`、JIT 支持、协议分派、嵌套/尾返回/异常语义；剩余项见 [`inout-receiver-plan.md`](inout-receiver-plan.md)，ref / in-place 后续见 [`ref-inplace-plan.md`](ref-inplace-plan.md)
- 位运算：新增逻辑右移 `>>>` / `>>>=`；`>>` 保持算术右移，`>>>` 按 64 位无符号位模式右移，`x >>> 0` 保留原位模式
- `as ref T` 是静态断言：要求值已是 `ref T`，不会包装；包装用 `ref(value)`
- `is ref T`：运行时检查 ref 并在分支内收窄为 `ref T`
- Inout receiver：方法可声明 `&self`，修改成员并在正常返回后写回接收者；普通 `self` 只读；支持变量、参数、全局名和静态类型已知的字段/下标；`&self` 方法可实现 proto 方法，`impl ref T` 明确不做
- Tensor `u8` dtype：新增无符号 8 位存储（`std.tensor.DType.U8`，别名 `uint8`），值域 `0..255`，越界报 `tensor.overflow`；elementwise、归约、`astype`、`from_bytes` / `to_bytes`、`matmul`（u8 × u8 → i32）和 `std.array` 已支持
- Tensor `u16` / `u32` dtype：新增无符号 16 / 32 位存储（`U16` / `U32`，别名 `uint16` / `uint32`），脚本侧仍以非负 `int` 读写并做范围检查；`u64` 暂不提供
- 无符号整数 SIMD：u8 / u16 / u32 的 sum / min / max 归约与 u8 × u8 matmul 增加 AVX2 kernel，`SKI_SIMD_LEVEL=scalar` 时回退标量且结果一致
- Complex 连续 SIMD：`complex64` / `complex128` 的逐元素 add/sub/mul/div、scale、conj、`from_parts` / 分量读取和 matmul 增加 AVX2（matmul 需 FMA）/ NEON kernel，标量参考与 `SKI_SIMD_LEVEL=scalar` 保持一致
- M11：用户宏 v1、跨包宏、G1–G6 泛型实参 / `type` 片段 / formatter / lint / LSP / VM-JIT 同步
- 标准库 API 清理：旧名删除、`std.*` 规范路径、`length()` / `iter()` 方法化
- `std` 异步 API 与 fiber 模型对齐：`*_async` 普通值返回、fiber guard、`await` / `launch` 语义与 ABI 保留
- Tensor P1 / 基础矩阵库：`std.tensor` 的 COW 存储、视图、逐元素/归约、AVX2/标量 kernel、`matmul`，`std.linalg` 的 Vector / Matrix、`dot` / `matmul`、LU / `det` / `solve` / `inverse`、identity / diag、transpose / trace / norm、equal / all_close、运算符与 `op_neg`
- Tensor 扩展 op / backend：内部 registry、`std.tensor.call/has_op/ops`、独立 `ski_tensor_plugin` C ABI、加载器、bound op、严格 unload 计数；`set_backend` 支持 `matmul` / `solve` / `inverse` / `det` 的通用与 dtype 专用覆盖；OpenBLAS 参考插件覆盖 CBLAS matmul 与 LAPACK solve / inverse / det / QR / SVD / Eigh / eig / eigvals / Cholesky / lstsq
- `std.config` TOML 只读务实子集：table、dotted key、字符串、数字、bool、数组、inline table；`.toml` 路径与 `format = "toml"` 可加载
- ML 推理栈：`std.nn` 的 softmax / top-k / loss、Linear / LayerNorm / Embedding / MultiHeadAttention / Mlp、CNN 与量化层；`examples/llm` 的采样与惩罚、GQA/MQA、批量 attention、RoPE、KV cache/prefill/generate、TransformerBlock / Transformer、ALiBi
- 低精度张量：新增 `i8` dtype、`i8 @ i8 -> i32` matmul 与 AVX2 int8 kernel；新增 C++ `tensor.quantize_symmetric` / `quantize_symmetric_axis` / `dequantize_symmetric`、`tensor.unfold2d`、fused `tensor.matmul_i8_scaled`；`nn.quantize_linear_weight` + `quantized_linear_packed` 复用预量化权重，int8 linear/conv 改为 C++ 量化/反量化与 C++ im2col；新增 `f16` / `bf16` dtype，matmul、连续逐元素/scale 与 sum/min/max 归约走 AVX2（f16 用 F16C，bf16 用位拼接）；`std.nn` 层保留 f16/bf16 dtype，Transformer cache 自动匹配 embedding dtype
- 高级线性代数：QR / SVD / 对称 Eigh / 通用 eig / eigvals / Cholesky / lstsq / least_squares / pseudo_inverse / rank / condition_number / spectral_norm / nuclear_norm；f32 / f64 均由默认 CPU fallback 提供，插件注册同名 op 时优先
- Complex 矩阵封装：`ComplexVector` / `ComplexMatrix`、`complex_vector` / `complex_matrix` 构造、Hermitian `complex_dot`、复数矩阵乘、共轭 / 伴随和逐元素运算；Complex 包装底层使用交错 `complex64` / `complex128` tensor，并提供 `get_pair` / `set_pair` / `real` / `imag` / `conj` / `from_parts`；`complex_solve` / `complex_inverse` / `complex_det` / `complex_eig` / `complex_eigvals` 默认使用内建 CPU fallback，OpenBLAS 插件注册同名 op 时优先
- CI 稳定化：Linux thread benchmark 基线按 GitHub runner 重新校准，保留 60% regression 门槛
- 平台范围收敛：仅 64 位 CPU，x86-32 / arm32 明确不支持
- 网络库解构 N0–N6：`std.server` 门面与 `_server` native namespace、`http_server.cpp` 配置与 runtime 拆分、`std.ipc` / `std.rpc` 独立分层与文档分类、server conformance 测试和基准回归说明
- ML 运行时收口：生成逻辑抽到 `examples/llm`，`std.nn` 保留推理层；线代、张量与低精度核心能力均有 conformance / benchmark 基线
- 嵌入内核前置：内部 `script_eval` helper 与 `ski_engine` C API 完成，配套 `tests/test_engine_c_api.cpp`、`docs/embedding.md`；E2 `std.eval` 未公开，K0–K3 仅规划
- 标量数值幂：新增 `**`、`**=` 与 `std.math.ipow`；整数非负指数走精确整数幂，显式 `int` 的 `**=` 对负指数报错，推断绑定可转 `float`
- VM 方法派发修复：`new` 构造器不再被实例方法查找当作普通方法，AST / VM / JIT 行为对齐
- no-JIT generator 校验修复：generator body 在创建 generator 时编译，`goto in generator` 错误在调用点报告，与 JIT / Release 行为对齐
- Tensor `i16` dtype：新增 2 字节有符号整数存储、`int16` 别名、读写/astype/逐元素/归约/matmul/序列化/randint/take 支持，并补 tensor 测试
- `std.array`：新增基于 rank-1 tensor 的一维 typed array 薄封装；支持 i8/i16/i32/i64/f16/bf16/f32/f64、构造函数指定 dtype、get/set/slice/astype/COW 和 `iter()`
- 限定类型路径：类型注解、struct/enum 字面量、`Type.new(...)`、`is` / `as`、match pattern、`let` 解构和参数解构支持多级包路径（如 `aa.bb.T`、`std.linalg.Vector`），import 会注册完整可见路径别名并保留 namespace 的 logical package
- `std.bytes.ByteOrder`：新增 native enum，`to_int` / `from_int` 改为 enum-only 字节序参数，补 `byte_order(text)` 解析入口和 enum 静态检查
- `std.net.AddressFamily` / `MulticastAction`：TCP/UDP/resolve 的 family 和 membership mode 改为 enum，补 `address_family(text)` 解析入口与相关静态签名
- `std.tensor.DType`：新增 native enum，`tensor.dtype()` 返回 `DType`，新增 `dtype_name` / `dtype_from_string`，tensor/array/linalg/nn/llm 的 dtype 参数与返回链路统一为 enum
- `std.fs.OpenMode`：`fs.open` 的 mode 改为 enum，新增 `fs.open_mode(text)` 动态解析
- `std.io.SeekWhence` / `std.encoding.ErrorMode`：`io.seek` 的 `whence`、文本 I/O 与 `fs` 文本 API 的 `errors` 改为 enum，`encoding.decode` / `encode` 第三参数改为 `ErrorMode`，补 `seek_whence(text)` / `error_mode(text)` 解析入口和静态签名
- `std.log` 级别保持 `string`：宏 `level` 的 `ident[...]` 已在展开期校验闭集，级别来自 `--log-level` / 环境变量 / 配置文件等字符串边界且只作输出阈值，因此不引入 `std.log.Level`；新增 `std.log.levels()` 供配置校验。规则：闭集但纯配置阈值、不切换代码路径的参数不强制 enum
- `std.nn.Activation` / `std.nn.Reduction` / `std.nn.PaddingMode`：`activation_tensor` 的 activation、`cross_entropy` 的 reduction、`pad2d` 的 mode 改为 enum，Transformer 层的 `activation` 字段同步，新增 `activation(text)` / `reduction(text)` / `padding_mode(text)` 解析入口
- `std.path.Style` / `std.config.Format` / `std.config.MergeConflict` / `std.tls.ClientAuth`：路径风格、配置格式、合并冲突策略和 TLS 客户端认证改为 enum，补 `style(text)` / `format_from_string` / `merge_conflict_from_string` / `client_auth(text)` 等解析入口
- `std.ipc.Protocol` / `std.rpc.Protocol`：IPC/RPC 的 `protocol` 改为 enum-only，新增 `ipc.protocol` / `ipc.protocol_name`，`std.rpc` 与 `std.worker.pool` 复用同一 enum
- `web.StackPaths`：`web.error_log` 的 `stack_paths` 改为 enum，新增 `web.stack_paths` / `web.stack_paths_name`
- `std.server.Model` / `Strategy` / `UnsupportedPolicy`：server 的 `model`、`strategy`、`on_unsupported` 改为 enum-only；`protocol` 因 `register_protocol` 的自定义协议能力保持 string；补 `server.model` / `strategy` / `unsupported_policy` 及反向命名函数
- `std.log.Format` / `Output` / `TimeZone` / `OnError`：`log.new` 的 `format`、`output`、`time`、`on_error` 改为 enum；`level` 继续作为字符串阈值；补 `log.format` / `output` / `timezone` / `on_error` 解析入口
- `std.http.Protocol` / `SameSite`：HTTP 客户端与 `std.http.server` 共用 `protocol` enum，`std.server.new` 内置 HTTP 分支在边界内转换；`set_cookie` 的 `same_site` 改为 enum；补 `http.protocol` / `protocol_name` 和 `http.same_site` / `same_site_name`
- 输出闭集：`fs.stat` 的 `kind`、`fs.watch` / `config.watch` 的 `type`、`net.local_addr` / `tcp_peer_addr` / `udp_recvfrom` 的 `family`、WebSocket 消息 `type`、`meta.type_info` / `generic_info` 的 `kind`、server 访问器与 `stats()` / `capabilities()` 的 model/strategy、`tensor.backends()` 的 dtype 改为 enum；通用 backend override 的 dtype 返回 `null`
- 明确保留 string：`std.server.protocol`（自定义协议名开放集合）、`std.type.kind_of`（包含 `return` / `break` / `continue` / `class` / `unknown` 等内部 kind，且用于反射和错误消息拼接）、HTTP 响应 `protocol`（`http/1.1` / `h2` wire 标签）、日志 level 阈值、HTTP method、encoding 名、backend / plugin / op 名、URL scheme / driver 等开放集合

### 1.3 维护性工程项

当前产品主线没有待排期项；以下是按风险排序的维护性工程，不改变产品范围。实现细节仍以 [`architecture.md`](architecture.md)、[`thread-type-safety.md`](thread-type-safety.md) 等专项文档为准。

1. **nightly 定时任务（低）**  
   `SKI_ENABLE_NIGHTLY` 的 soak / env-ffi 已就绪，缺定时调度与失败日志归档。
2. **平台验证范围（低）**  
   Windows 已通过 MinGW 构建与 9 个 portable tests；后续按需扩大语言测试子集。benchmark spawn 仍保留重试，持续观察抖动。
3. **可选模块化收尾（低）**  
   `http2.cpp` 969 行、`user_macros.cpp` 560 行、`nn` 各片段都在可接受范围；`vm_executor.h` 只剩声明。后续改动触及对应文件时再按需继续拆。

---

## 2. 按需触发条件

2.1 已完成，2.2 是兼容入口决策，2.3 是运行时脚本执行 / 嵌入内核的按需方案；当前没有排期中的主线任务。下列事项只有出现明确需求时才启动。

### 2.1 统一模块导出机制（已完成）

目标：所有 module 的公共导出面由 `lib/std/modules.ski` 声明；builtin 实现继续保留在 C++ 私有模块中。

最终接口只有三种形式：

```text
module <name> = native;                 // std.<name> -> 私有 std._<name>
module <name> = native if <define>;     // 条件 native 模块
module <name> = script;                 // 加载 lib/std/<name>.ski
```

`package.cpp` 的 resolver 负责：

```text
1. native 模块：把私有 _<name> 导出挂到公共 std.<name>
2. script 模块：首次访问时加载 lib/std/<name>.ski
3. 所有路径共用同一份 namespace payload
```

script 模块只在真正需要脚本逻辑时保留（`complex` / `linalg` / `nn` / `path` / `fsm` 等）；`set` / `deque` / `heap` 直接走 native 模块。

剩余是可选增强：复杂模块的显式签名、更多 LSP 的 script 模块索引、最终文档收尾。

### 2.2 兼容入口：`std.http.server`（保留）

`std.http.server(config)` 与 `std.server.new(config)` 行为一致，作为长期兼容入口保留。

当前决定：

```text
不设按日期的移除窗口
文档与示例优先使用 std.server
代码库尚未引入运行时 deprecated 警告机制
```

移除条件：

```text
先引入可观测的 deprecation 机制
并完成至少一个发布周期的迁移提示
再单独决策
```

### 2.3 运行时脚本执行与嵌入内核（按需）

状态：**E0 / E1 已完成；E2 按需；K0–K3 仅规划，暂不执行**。当前不排期公开 `std.eval`。

结论：

```text
std.eval 不是核心必需能力
内部 script_eval 是嵌入内核的前置组件
ski_engine C API 是宿主嵌入的真正交付物
```

目标路径：

```text
E0  内部 script_eval helper（已完成）
E1  ski_engine C API（已完成）
E2  std.eval / std.eval_file 薄封装（可选）
K0–K3 极简嵌入内核（规划，暂不执行）
```

E0：`src/interpreter/script_eval.*`，复用
`parse_package_source` / `parse_worker_source_impl` 的 parser gate、
scanner checkpoint、diag source 保存恢复和 isolated scope。

已实现：

```text
src/interpreter/script_eval.h/.cpp
  parser gate / scanner checkpoint / diag 恢复
  isolated scope
  import / base_dir
  最后表达式结果捕获
  嵌套 eval
私有 std._script.eval 仅供内部测试，不进入公开 stdlib 文档
tests/cases/script_eval.py
```

E0 是 E1 和 E2 的共同基础，不单独对外暴露。

E1：宿主 C API：

```text
src/engine/ski_engine.h/.cpp      CMake 目标 ski_engine
ski_engine_config_init / new / free
ski_engine_run_file（文件 + 固定入口函数）
ski_host_function / ski_engine_native / ski_engine_host_context
ski_engine_set_global / ski_engine_set_error
ski_engine_task_new / task_post / post / cancel_post / run_pending
ski_value opaque handle
ski_status + last_error_kind / last_error_message
value 构造 / 读取 / list / dict
tests/test_engine_c_api.cpp
docs/embedding.md
```

v1 约束：

```text
单线程同时一个 engine
engine 只能在创建线程使用
不做沙箱
不承诺跨版本二进制 ABI；config 用 size 版本化
```

E2：可选脚本层 eval：

```text
std.eval(source[, options])      -> any
std.eval_file(path[, options])   -> any
std.try_eval(...)                -> result
std.eval_module(path)            -> namespace
```

仅在出现“当前 VM、当前作用域内动态执行 Ski 源码”的真实需求时提供。
没有该需求时，E2 可以长期不实现。

E2 MVP 语义：

```text
默认 isolated scope
允许 import
返回最后表达式值
错误 fail!；try_eval 返回 result
单线程 / 当前 eval context
无沙箱
```

K：极简嵌入内核（规划，暂不执行）：

```text
目标：让其他语言通过 C ABI 嵌入裁剪后的 Ski 内核
当前：ski_engine 是薄 C API + 完整运行时，还未达到极简内核
```

分级开关与裁剪决定见 [`embedded-minimal-plan.md`](embedded-minimal-plan.md)（B0–B3、B6 已落地；B4/B5 不排期）。K0–K3 嵌入内核仍为按需规划。

当前缺口：

```text
只有静态库，没有 shared library / 导出宏 / install
没有宿主导入函数注册
没有结构化 diagnostics 和调用栈
没有 per-engine 中断、超时、指令预算、递归限制
Windows engine_new 会调用 platform_init，修改控制台编码和 stdin 模式
跨语言生命周期仍需手写 wrapper
```

目标拆分：

```text
ski_kernel
  platform / runtime / bytecode / value_runtime / vm
  interpreter + parser/compiler

ski_kernel_std
  string / list / dict / math / error / assert / type / result
  可选：fs / process / thread

ski_engine
  C ABI
  shared library
  宿主函数注册
  错误、中断、限制
```

最小 profile 默认排除：

```text
HTTP / HTTPS / HTTP2 / WebSocket
DB / SQLite / PostgreSQL / MySQL
Tensor / Linalg
Server / worker / process
TLS / 压缩
JIT（可选）
LSP / CLI / 工具链
```

阶段：

```text
K0  engine shared library + 导出 + install + Python ctypes 冒烟
K1  SKI_MINIMAL profile + ski_kernel / ski_kernel_std
K2  宿主函数注册 + 结构化错误 + per-engine 中断/限制
K3  能力边界和资源限制；不等同于安全沙箱
```

语言绑定注意：

```text
Python ctypes/cffi、Rust bindgen、C# P/Invoke、JVM JNA 可直接绑定 C ABI
Go cgo 需要 runtime.LockOSThread，engine 固定在一个 OS 线程
值由宿主显式释放；engine 释放后不得继续使用其值
```

启动条件：

```text
需要宿主语言嵌入完整运行时        -> E0 + E1
需要其他语言动态加载 shared 库    -> K0
需要小体积 / 可控能力边界         -> K1
需要宿主回调和执行限额            -> K2
需要不可信脚本隔离                -> K1 + K3，且不能只靠裁剪标准库
worker-script / 子进程已覆盖的场景不触发
```

不包含：

```text
热更新 / 模块替换
多实例隔离
不可信代码沙箱
AOT / 磁盘字节码
```

工作量参考：

```text
E0 script_eval helper      已完成
E1 ski_engine C API      已完成
E2 std.eval 薄封装         约 1 周，可选
K0 shared library          约 1–3 天
K1 最小构建 profile        约 1–2 周
K2 宿主回调和执行控制      约 1–2 周
K3 能力边界 / 资源限制     更长，且独立于 K1
```

下列为按需触发事项：

| 事项 | 触发条件 | 形态 |
| --- | --- | --- |
| JSON API 部署增强 | 多进程部署需要账户锁定；需要本地交互式 DAP debugger；需要对接 OTLP 而非 Prometheus 文本 | 在现有 JSON API 边界内追加，不改范围 |
| 包管理 M1 收尾 | 有 macOS 并发锁验证需求；有目标平台交叉编译需求 | macOS `flock` 验证、交叉编译矩阵 |
| 私有生态 M3 | 私有模块仓库 / 离线分发有明确需求 | SumDB / proxy / 私有认证按私有需求接入；公共生态仍暂缓 |
| `std.config` 新格式 | TOML 只读已内置；需要 TOML 写入或 YAML / INI | 注册式 format handler；YAML 仅受限子集；不启用 `format = "auto"` 内容嗅探 |
| XML 支持 | 需要读取 XML 数据或 XML 配置 | 单列 `std.xml` / 数据交换能力；默认禁用 DTD 与外部实体；不直接加入 `std.config` 默认格式矩阵 |
| Tensor 高级线性代数 | LU / `det` / `solve` / `inverse`、QR / SVD / Eigh / eig / eigvals、Cholesky、lstsq 已完成；需要新的分解或大规模后端时继续 | 默认核心覆盖实数与复数分解及谱分解 CPU fallback；OpenBLAS/LAPACK 插件可选加速并覆盖 `qr` / `svd` / `eigh` / `eig` / `eigvals` / `cholesky` / `lstsq` 及 f32 变体；契约见 [`linalg-plan.md`](linalg-plan.md)；SVD / QR 也可通过 `std.linalg` 组合出 `least_squares` / `pseudo_inverse` / `rank` / `condition_number` |
| Tensor 基础矩阵库收尾 | 已完成 B1–B7；后续仅在 Matrix / Vector API 需要扩展时继续 | B1 get/set、B2 运算符、B3 identity/diag、B4 transpose/trace/norm、B5 equal/all_close、B6 便捷构造、B7 文档测试已完成；QR / SVD 不属于基础范围 |
| Wrapper 切片 step / strided view（已完成） | 本轮下标 / 切片统一重构结束后 | `tensor.slice` 支持可选 step；正 step 为零拷贝 strided view，负 step 为反转稠密副本；`Array` / `Vector` / `Matrix` / line 类型 / 复数 wrapper 均已放开；切片赋值仍只支持 step 1 |
| 泛型具体化与容器元素类型（已完成） | 出现进一步类型具体化、元素级检查或跨线程场景时按边界扩展 | 已实现 [`generic-reification-plan.md`](generic-reification-plan.md)：值携带 `type_instance`、兼容匹配 + COW 隔离、实例 + 结构相等、元素类型跟随变量、跨线程发送完整类型文本并重新解析 |
| Complex 矩阵封装 | 基础封装、complex SIMD、tensor complex dtype 与内建 CPU 复数线代已完成；需要新的复数分解或插件加速时继续 | `ComplexVector` / `ComplexMatrix` 底层使用交错 `complex64` / `complex128` tensor；`complex_solve` / `complex_inverse` / `complex_det` / `complex_eig` / `complex_eigvals` 默认走内建 CPU fallback，OpenBLAS 插件通过交错 buffer 调用 LAPACK 并优先 |
| Tensor 扩展 op / backend / OpenBLAS | 已有独立 tensor plugin ABI、加载器、bound op、dtype-aware backend；新增算法或后端时继续 | 主程序保留 tensor core 和默认 kernel；算法/后端通过 `ski_tensor_plugin` 注册；`std.tensor.set_backend` / `clear_backend` 支持 `matmul` / `solve` / `inverse` / `det` 的通用与 dtype 专用覆盖；`std.linalg` 绑定抽象 op 名；OpenBLAS 作为可选参考插件，CBLAS matmul + LAPACK 分解；插件生命周期和 unload 契约见 [`tensor-plugin-plan.md`](tensor-plugin-plan.md) |
| Tensor CUDA / device backend | 已有 GPU 大规模矩阵或 ML 工作负载，且需要显式设备执行 | G0/G0.5 查询与选择接口已完成；`backends/cuda` 使用 MSVC + CUDA Toolkit 独立构建并导出通用 C ABI。按 [`gpu-backend-plan.md`](gpu-backend-plan.md) 从 G1 设备内存/显式传输开始，再接逐元素、cuBLAS matmul、reduction/nn、attention、异步与分配器；保持前端 row-major、COW、显式传输与错误 kind |
| Tensor CPU 并行后端 | 大矩阵运算需要多核加速，且 worker pool 不足 | 优先接入现有 worker/thread pool；OpenMP 仅作为可选动态后端，不作为默认并行模型，避免与 OpenBLAS / CUDA 线程池叠加 |
| ML 低精度扩展 | 需要 fully fused int8 conv、depthwise / grouped int8 或 KV cache 预分配以满足端到端性能目标 | 在现有量化接口与 KV cache 上继续优化；不改变 forward-only 边界 |
| ML 运行时插件 | 需要 ONNX Runtime / llama.cpp / 指定模型格式 | 作为独立可选插件或用户包接入；核心保留 `std.tensor` / `std.linalg` / `std.nn` / `examples/llm` 原语 |
| 挂起分析缓存（三方库） | 跨运行复用 mutex / 挂起分析结果，且三方库版本会更新 | 首次在三方库上做挂起分析时，沿调用链计算结果并按“包路径 + 版本 + 依赖闭包 hash”记录到模块缓存目录；库内容变化（hash 不同）时自动失效重算；读取缓存时仍做边界校验，损坏即忽略。内置函数使用 `builtin_suspend.h` 的元数据，不走该缓存 |
| Tensor / linalg 异步包装 | CPU/GPU 后端需要与 fiber 调度协作 | `*_async` 保持普通函数，返回同步值类型；`launch` 创建 task，`await` 等待；不在 kernel 元素循环中 yield |
| 旧编码后端 | 有 GB18030-2022 / Big5 / Shift_JIS / EUC-JP 等真实输入 | 作为 `std` 编码后端扩展，按编码模块接入 |
| HTTP/2 extended CONNECT | 有代理 / 隧道场景 | 在现有 HTTP/2 栈内扩展 |
| fiber serve loop 迁移（N2c） | 有第二个 stream 协议需要复用 fiber server 运行时，或需要独立替换 fiber serve loop | 先抽协议配置 adapter，再迁移 `handle_connection` / `start_http_server` / `http_serve` |
| server adapter 收敛（N7） | 新增 server 模型 / stream 协议入口，或 adapter 数量继续增长 | 把 `http.cpp` ↔ `http_server.cpp` 的双向 wrapper 收敛为单向协议服务接口 |
| server runtime 基础能力抽取 | 用户需要不依赖 `std.server` 实现自定义服务 | 按 [`server-runtime-plan.md`](server-runtime-plan.md) 分阶段抽取：`std.sys` drain、POSIX `std.ipc.shared_state`、连接跟踪、HTTP/2 低层会话；model/strategy/worker 编排保留在 `std.server` |
| web 框架迁移（N4） | 已完成 | `std.route` / `std.web` 已迁入 `extras/web`（`web.route` / `web.web`）；不再属于 std，作为独立模块演进 |
| QUIC / HTTP3 | 有移动网络切换、弱网抗队头阻塞或 1-RTT / 0-RTT 需求 | 独立可选模块（如 `std.http3` + CMake option），先 client 后 server；不并入现有五种 TCP server 模式 |
| `std.kv` 目录后端 | 有高写入量或大数据量需求 | LevelDB / RocksDB 作为可选目录后端，不放入 `std.db` / `std.cache` |
| 运行时脚本执行 / 嵌入内核 | 需要宿主嵌入或当前 VM 内动态脚本；worker-script / 子进程已覆盖的场景不触发 | E0 `script_eval` 与 E1 `ski_engine` C API 已完成；E2 `std.eval` 非必要，仅在明确动态执行需求时提供；见 2.3 |
| 极简嵌入内核（K0–K3） | 需要其他语言动态加载 shared library、裁剪运行时体积、宿主函数回调或 per-engine 执行限制 | 先 K0 shared library，再 K1 最小 profile；K2 宿主回调和限额；K3 能力边界。当前仅规划，暂不执行；见 2.3 |
| FFI fuzz | 需要对 manifest / bindgen 输入做持续健壮性验证 | fuzz 目标覆盖 manifest JSON、头文件解析、类型与布局校验；配合 sanitizers |
| AOT / 磁盘字节码缓存 | A0 / A1 已完成；standalone 两级；前端裁剪已达 0 符号 | A0 字节码缓存与 A1 应用镜像（build / inspect / run、压缩、strip-source、hermetic、std 按需）已落地；standalone 只有 `proto` 与 `native-aot` 两级（需要原生能力时直接编译本地代码，否则用 Proto），A2 若实现只作为运行时内部优化、不单独设 level；A3 的 LLVM 为可选后端；不冻结字节码 ABI，不预编译 stdlib。见 [`aot-plan.md`](aot-plan.md) |
| Windows x64 CI | 正式发布前 | 仅 MinGW-w64/GCC 构建与 CI 进入发布门槛，不含 MSVC |

---

## 3. 暂缓与不做

本节按领域汇总明确不做或暂缓的能力，仅用于归类，不是里程碑划分。

### 语言与对象模型

- 不把默认 `struct` / `list` / `dict` 改成 GC 对象；引用必须显式写 `ref`。
- 不做地址运算、手工释放或裸指针暴露；`ref` 只提供类型化安全句柄。
- 不做 `trait` deprecated alias；`trait` 与 `impl Trait for Type` 已直接删除。
- 不做全值 tracing GC，只把 `ref_object` 接入现有 collector。
- 不做跨线程共享 ref heap；channel payload 校验拒绝 `ref` / `weak`（含嵌套），跨线程用 `std.ref.snapshot()` 或 owner 线程消息协议。
- 不保留无方向共享队列 / `unbounded_channel` / `thread_channel` 旧类型；Channel 统一为端点对。
- 不做“多消费者共享一个 Channel”语义；一对多由用户建立多条端点链路。
- 不自动把回边降级为 `weak`；回边是否保活由字段类型显式表达。
- `_` 前缀成员只做包私有访问控制，不做名称改写、跨包符号硬隔离或反射隐藏。
- 不实现 `trait` 继承、关联类型、泛型 trait 和动态添加方法；O0–O4 已落地，仍不支持 `any` 动态重载、二元 `**` 的自定义重载、链式比较或宏生成重载方法；位运算 / 移位 / 幂的复合赋值与 `++` / `--` 在目标实现相应 `op_*` 时可用，下标协议已支持。

### 包管理与生态

- 公共生态暂缓；不做面向公众的完整 proxy / SumDB / 模块发现。
- vendor / workspace 暂不做；保持单模块项目 + 全局缓存。
- 私有模块认证与 proxy 鉴权暂不做；保持本地路径 / 全局缓存 / 离线模式。

### 性能与运行时

- moving / compacting GC 不引入；保持非移动引用计数 + scope / `ref` 对象 collector。
- AOT 与字节码磁盘缓存已启用（从 A0 起步，见 [`aot-plan.md`](aot-plan.md)）；不冻结字节码 ABI，不预编译 stdlib。
- 后续 JIT 优化冻结（本轮静态快路径 P1–P3 / A1–A2 已收尾）；per-pc liveness / OSR / deopt 不因 GC 重启。
- rope / 分块字符串表示不做；批量构建使用 `std.string.builder`。
- 冷启动优化以现有 profiling、内存扫描、内嵌 std 包类型检查跳过、入口目录规范化、AST arena 和内存输入 fast path 为界；不做延迟解析函数体、std 动态插件或跨进程 AST 缓存。

### Web 服务与数据层

- JSON API 不包含 SSR、HTML 模板、静态文件服务器、WebSocket / SSE、multipart、GraphQL、完整 ORM、OAuth 第三方登录。
- `std.cache` 不做 Redis Cluster / Sentinel、pub/sub、Streams、任意命令透传、通用 Lua、RedisJSON / RediSearch、复制与故障转移编排；仓库不捆绑 Redis / Valkey 服务端。
- 没有明确的高写入 / 大数据量需求前，`std.kv` 不实现 LevelDB / RocksDB 目录后端，也不承诺单文件之外的后端。

### 机器学习

- 不做 autograd / optimizer / 训练循环；训练交给 PyTorch / Python 等外部工具。
- 不做模型 zoo、tokenizer 或默认模型格式运行时；这些属于用户包或可选插件。
- 不在默认构建引入 CUDA / GPU 后端；保持 CPU fallback + 可选插件。
- `std.nn` 只做 forward-only 参考层，不内置参数初始化、反向传播或训练状态。
- 图像/音频/视频处理不进入核心 tensor 值域或默认依赖：`std.image` / `std.audio` 只规划基础算法（布局/几何/插值/颜色/基础滤波/PCM/FFT/STFT/重采样等），与 `std.linalg` / `std.graphics` / `std.mesh` 同属 compute 层；模型预处理/后处理、数据增强、检测/识别/分割/特效/滤镜链等具体处理放 `extras` / 用户包 / 第三方包；裸像素/PCM buffer 由 tensor 通用能力提供；视频/图像/音频文件格式与编解码由第三方库的 native plugin / 外部包提供，不放入解释器或核心 plugin ABI；当前只保留 [`media-plan.md`](media-plan.md) 的架构边界与阶段设计。
- 图形学基础算法不进入核心 tensor：未来 `std.graphics` 只规划通用变换/几何/相交/曲线/空间结构/颜色等基础算法；渲染器、引擎、窗口/GPU 设备 API、shader 工具链、材质/灯光/阴影管线和模型/纹理格式放外层包或第三方 native plugin；当前只保留 [`graphics-plan.md`](graphics-plan.md) 的架构边界与阶段设计。
- 3D 网格数据模型与基础处理未来由 `std.mesh` 规划承载（当前未注册，与 `std.graphics` / `std.linalg` 同属 compute 层）：只收解码后网格的属性/索引/校验/法线/拓扑/整理/查询/基础图元；OBJ/glTF/STL/FBX 等模型格式及材质、渲染、动画/蒙皮、物理、引擎在外层包或第三方 native plugin；见 [`mesh-plan.md`](mesh-plan.md)。

---

## 4. 决策记录

以下为已确认决策，不因文档整理重新讨论；历史执行细节见 [`roadmap-history.md`](roadmap-history.md)。

- `std.net` 句柄类型与 API 命名的破坏性重构已实施，迁移表见 [`migration.md`](migration.md)。
- `std` 文件操作 API 归一化已完成；后续六项（`*_path`、标准流异步、`std.console`、`std.kv`、`std.fs.watch`、`std.config`）均已完成。当前 JSON 内置，TOML 只读务实子集已内置；TOML 写入、YAML / INI 未来按需求接入，XML 单列为独立计划。
- `SKI_JIT` 在 JIT 构建中默认开启；`SKI_JIT=0` 保留 kill switch。
- pair/tuple 字面量要求 `(a, b)`，可用于 let/const、函数参数和 match；运行时校验不可变性与 arity。`[a, b]` 仍按结构化读取处理，`let l: list[int] = (1, 2);` 被 checker 拒绝。
- Tensor 是内建 COW 值类型（类似 `bytes`，不是 userdata 共享句柄），值语义、读取共享、写入分离；不做类型级 shape/rank、`t[i, j]` 或多维 slice。Vector/Matrix 是 Tensor 的 rank 1/2 包装类型；读取共享，写入按 COW 分离且不隐式写回父矩阵；`matrix.row(i)` / `matrix.col(j)` 返回 Vector，`col` 为 strided 包装，需要 SIMD 时显式 `contiguous()`；修改父矩阵用 `matrix.set_row` / `set_col`。
- Tensor API 是普通函数，写入是函数式：`t = tensor.set(t, i, x)`、`m = m.set_row(i, row)`；`row.set(...)` 单独成句不产生效果，文档不采用。模块为 `std.tensor`（C++ 内建，存储 / shape / dtype / 视图 / 逐元素 / 归约 / matmul）与 `std.linalg`（内嵌包，Vector / Matrix + 算法），不拆 `std.vector` / `std.matrix`；`std._linalg` 已用于 LU / `det` / `solve` / `inverse` / `identity` / `diag`，扩展分解通过 tensor plugin op 接入。计算统一走 `linalg.*`，Vector/Matrix 方法只做访问和委托。
- Tensor 视图：`slice` / `transpose` 返回共享视图；`reshape` 接受连续 tensor，或只去掉长度为 1 的轴（`Matrix.col` 需要）；其他非连续布局报 `tensor.not_contiguous`；`contiguous()` 已连续时返回自身；P1 不支持负 stride 和隐式 broadcast；允许 rank 0 与空维度，最大 rank 8，shape 乘积溢出检查。
- Tensor dtype 与后端：默认 `f64`，仅接受 `f32` / `f64` / `i32` / `i64` 和 `tensor.f32` 等常量；整数越界报 `tensor.overflow`，f32 写入就近偶数舍入；浮点归约默认 `f64` 累加、整数默认 `i64`；Tensor 不可哈希，不作 dict / set key，相等性用 `tensor.equal` / `tensor.all_close`。SIMD 采用标量 baseline + x86-64 AVX2 运行时检测；SSE2 不单独手写，AVX-512 后置，提供 `SKI_SIMD=OFF`；非连续默认标量，kernel 不自动连续化；浮点归约只保证同一构建内确定。错误 kind 为 `tensor.shape` / `tensor.shape_mismatch` / `tensor.dtype_mismatch` / `tensor.rank` / `tensor.index` / `tensor.overflow` / `tensor.not_contiguous` / `tensor.unsupported_dtype`，以及新增的 `linalg.not_square` / `linalg.singular` / `linalg.invalid_value`；FFI 只暴露 opaque handle，P1 不定义序列化格式。
- Tensor 设备与后端：设备（`cpu` / `<provider>:<index>`）是 tensor 值属性，只有显式 `to_device` / `cpu` 改变设备；运算默认不跨设备、不回退 CPU，不支持报 `tensor.op_unsupported`；OpenBLAS/LAPACK 等 host-op 插件使用 `ski_tensor_plugin`，CUDA/Metal/HIP 等 device backend 作为可选解释器/runtime native plugin 使用独立子项目与通用 `ski_device_backend` C ABI；device backend 允许直接接入 tensor storage/stream 是与 tensor 高效协作的工程妥协，解释器核心保持通用、厂商中立，tensor 公开 API 不暴露 vendor 专用接口；设备/后端查询、device 作用域 override 与 provider + index 表示已落地，详见 [`gpu-backend-plan.md`](gpu-backend-plan.md) 与 [`backends.md`](backends.md)。
- `std.task.wait!(e)` 等价于 `e.wait()`，要求 `e: task[T]` 并返回 `T`；`std.task.wait!(launch f())` 合法，`.` 后名字按普通成员解析。`launch` 直接作用于完整调用链；需要“启动后等待”时写 `std.task.wait!(launch f())` 或 `(launch f()).wait()`。`launch` 保留为动作关键字，不改为 `task` / `spawn` / `job`。
- `std.task.wait!(t) on error(...)` 与 `on error()` 的 handler 绑定高于前缀 `launch`；任务内错误可被捕获。裸写 `launch f() on error(...)` 会告警，因为 handler 不覆盖任务体。结构化并发边界使用 `std.task.scope(fn)`。
- `on error` handler 可通过 `return` / `break` / `continue` / `goto` 退出，原始错误视为已处理；默认参数值和 `defer` 表达式中的 handler 仍只允许 `recover` / `pass` / `fail`。
- goto / label 只支持行首裸 `NAME:` label；label 是函数级命名空间，函数内不允许重名，未使用报 warning。`break NAME;` / `continue NAME;` 只能解析到当前位置外层且接受该控制流的循环 / switch label；`goto` 只能跳到同块或外层块，禁止跳入内层 / 兄弟块、`switch` / `match` arm、跨函数和 `on error` handler；同块内不能跨越 `let` / `const` 声明。含 `yield` 的函数禁止 goto；含 `wait` / `launch` 的函数允许 goto。
- 对象抽象只保留结构化 `proto`；`impl Type` 保留为具体类型方法容器。`trait` 与 `impl Trait for Type` 已直接删除，不提供 deprecated alias。
- 标量数值幂：`**` / `**=` 只覆盖数值；`int, int` 非负指数走精确整数幂，其它走 IEEE float。显式 `int` 目标的 `**=` 对负指数报错，未标注推断绑定可变为 `float`；tensor / complex / 用户类型继续使用函数形式，不做运算符重载。
- `ref T` 是类型化、受 GC 管理的指针 / 句柄，进入 GC 图；`weak T` 不保活并通过 generation 失效；普通值继续引用计数，`T { ... }` 不隐式变成引用对象。
- `ref` 不可跨线程发送；不做共享 ref heap、跨线程 GC root、锁或 generation 迁移。跨线程用 `std.ref.snapshot()` 或 owner 线程消息协议。
- Channel 以 duplex 端点对为唯一模型，删除旧无方向共享队列，不做 `Queue` 兼容层；每条 lane 支持 `capacity 0 / -1`，`broadcast` 改为向 endpoint 列表的 out 方向发送。
- `?.` 可选链为通用版本，可用于 `ref` / `weak`，写法 `b.prev?.value`。
- Redis / Valkey 作为独立 `std.cache`，不放入 `std.db`；采用纯 Ski 内嵌包，基于 `std.net` / `std.tls` 实现 RESP2，不依赖 native plugin。
- MySQL / MariaDB 纳入 `std.db`，共用一个 `db_internal` 后端，优先 MariaDB Connector/C，兼容 libmysqlclient；支持 `mysql://` / `mariadb://` URI、prepared statement、`?` 参数和基础类型映射。`examples/mysql` 保留为 native module ABI 示例。
- 嵌入式 KV 默认 SQLite 单文件后端；key / value 使用 BLOB，支持 prefix scan。LevelDB / RocksDB 只保留为未来可选目录后端。
- 公共包生态暂缓，先支持私有 / 本地生态；vendor / workspace、私有模块认证与 proxy 鉴权均暂不做。
- 平台范围：仅支持 64 位 CPU（当前目标 x86-64 / ARM64），x86-32 与 arm32 明确不支持；Windows x64 发布固定 MSYS2 UCRT64 GCC（不切换 CLANG64，仍不含 MSVC 适配）；预编译发布矩阵为 Linux x86_64 / macOS arm64 / Windows x86_64，Linux ARM64 与 Windows ARM64 暂不支持预编译发布，需从源码构建；FFI fuzz 按需。
- 配置文件格式：JSON 为默认格式；TOML 只读务实子集已内置，TOML 写入与 YAML / INI 未来按需求通过注册式 format handler 接入，YAML 仅支持受限子集；XML 单列为独立 `std.xml` / 数据交换能力，不进入 `std.config` 默认格式矩阵。
- QUIC / HTTP3 按需实现，不排期；启动条件为移动网络切换、弱网抗队头阻塞或 1-RTT / 0-RTT 需求。若启动，作为独立可选模块（`std.http3` + CMake option），先 client 后 server，候选栈 `ngtcp2` + `nghttp3`，不并入现有五种 TCP server 模式。
- ML 收口为 **inference-first 维护模式**：推理数学、采样、loss、`std.nn` 轻量层与 `examples/llm` 运行时已完成；autograd / optimizer / 训练框架、CUDA/device、ONNX Runtime / llama.cpp / 模型格式作为按需独立阶段，不把完整训练平台作为近期目标，详见 [`ml-inference-plan.md`](ml-inference-plan.md)。
- `std.nn` 保持 forward-only 原语，但这些原语足以在上层实现训练库：autograd、optimizer、训练循环属于用户层或外部项目，本仓库不提供训练实现，也不为推理示例固化会阻碍上层的 API。
- `examples/llm` 是参考推理运行时示例，不是生产推理库：不承诺 API 稳定，模型格式、tokenizer、GPU 运行时由插件或用户层提供。
- C++ / Ski 分层原则：native 模块只承载基础运行时、协议解析、存储 / kernel 与驱动；应用和组合层保持 script。Ski script 内再分 base script 与 application script，base 不得依赖 application。`std.server` runtime 视为基础运行时例外，允许 C++ 实现，`std.server` 公开门面仍为脚本；边界说明见 [`architecture.md`](architecture.md)。
- 通用 server 目标：`std.server` 逐步成为协议无关 service host，`std.http.server` 保留为 HTTP adapter 入口；内置 HTTP/1、HTTP/2、TLS 继续走 native fast path，用户协议通过 Ski adapter 接入。不改名 `std.server`，不引入用户 C++ protocol ABI；阶段见 [`generic-server-plan.md`](generic-server-plan.md)。

---

## 5. 设计记录索引

| 文档 | 定位 |
| --- | --- |
| [`architecture.md`](architecture.md) | 运行时 / 解释器 / builtins 分层架构、平台矩阵、长期架构决策 |
| [`embedding.md`](embedding.md) | 宿主嵌入 C API：生命周期、求值、调用、值所有权和错误处理 |
| [`math-pow-plan.md`](math-pow-plan.md) | 标量 `**` / `**=` / `std.math.ipow` 的语义、错误分层和实现设计 |
| [`static-fast-path-plan.md`](static-fast-path-plan.md) | 静态运行时检查快路径：封闭精确类型、P1–P3 JIT 优化与 A1/A2 实施记录 |
| [`inout-receiver-plan.md`](inout-receiver-plan.md) | `&self` / inout 接收者能力、剩余限制与阶段记录 |
| [`ref-inplace-plan.md`](ref-inplace-plan.md) | `ref` / `&self` / in-place 剩余项与决策 |
| [`value-api-refactor-plan.md`](value-api-refactor-plan.md) | 值 / ref / inout / in-place API 收敛计划与 P0–P6 记录 |
| [`test-plan.md`](test-plan.md) | `std.test` 测试框架与 `ski test` runner 设计/实施记录 |
| [`type-inference-plan.md`](type-inference-plan.md) | 未标注参数/返回值推导规则与流敏收窄 |
| [`type-name-value-plan.md`](type-name-value-plan.md) | 类型名与值一致性规则（P1–P5） |
| [`any-elimination-plan.md`](any-elimination-plan.md) | 消除不必要 `any` 的度量与边界 |
| [`generic-reification-plan.md`](generic-reification-plan.md) | 泛型实参具体化与容器元素类型 |
| [`generic-runtime-plan.md`](generic-runtime-plan.md) | 泛型运行时类型信息保留与约束校验 |
| [`gc-optimization-plan.md`](gc-optimization-plan.md) | GC 触发预算、安全点与线程句柄能力模型 |
| [`embedded-minimal-plan.md`](embedded-minimal-plan.md) | 嵌入式最小运行时档位、编译分级与依赖裁剪 |
| [`aot-plan.md`](aot-plan.md) | AOT / 字节码缓存执行方案（已启用，A0 起步） |
| [`grad-plan.md`](grad-plan.md) | `std.grad` 反向模式自动微分设计 |
| [`grad-support-plan.md`](grad-support-plan.md) | `std.grad` CNN / 归一化 / 保存恢复扩展（S 系列） |
| [`complex-wrapper-plan.md`](complex-wrapper-plan.md) | 复数 tensor / Vector / Matrix 重构契约与验收 |
| [`complex-nn-plan.md`](complex-nn-plan.md) | 复数 NN 算子与协议约定（E3） |
| [`matrix-view-types-plan.md`](matrix-view-types-plan.md) | Matrix line 类型化与下标 view 契约（B1–B5） |
| [`p6-wrapper-indexing-plan.md`](p6-wrapper-indexing-plan.md) | P6 wrapper 下标历史设计 |
| [`wrapper-slice-step-plan.md`](wrapper-slice-step-plan.md) | Wrapper 切片 step / strided view 实现计划 |
| [`wrapper-indexing.md`](wrapper-indexing.md) | Wrapper 下标语义与协议规范 |
| [`data-loader-plan.md`](data-loader-plan.md) | DataLoader 与训练编排按需计划（未实现） |
| [`media-plan.md`](media-plan.md) | 图像/音频基础算法 std 层、裸 buffer、FFT/STFT 的按需计划；具体处理与文件格式/编解码归属外层包和第三方 native plugin（暂不执行） |
| [`graphics-plan.md`](graphics-plan.md) | 图形学基础算法 std.graphics：变换/几何/相交/曲线/空间结构/颜色规划（暂不执行） |
| [`mesh-plan.md`](mesh-plan.md) | 3D 网格数据模型与基础处理 `std.mesh`：属性/索引/法线/拓扑/查询规划（暂不执行） |
| [`tensor-plan.md`](tensor-plan.md) | Tensor / Vector / Matrix 的按需开发计划、里程碑与验收标准 |
| [`tensor-interface-plan.md`](tensor-interface-plan.md) | 媒体/图形学/mesh/GPU 共用 tensor 通用接口补全计划：裸 buffer、mask、数学、索引、layout 与 storage ABI（暂不执行） |
| [`linalg-plan.md`](linalg-plan.md) | 原生 LU、det、solve、inverse 的契约、dtype、错误 kind、测试矩阵，以及基础矩阵库 B1–B7 API 收尾 |
| [`tensor-plugin-plan.md`](tensor-plugin-plan.md) | Tensor 扩展 op、native 插件 ABI、backend override 和 unload 生命周期 |
| [`ml-inference-plan.md`](ml-inference-plan.md) | ML 推理数学、`std.nn` 轻量层、`examples/llm` 运行时及训练 / CUDA / 模型插件边界 |
| [`linalg-ml-target.md`](linalg-ml-target.md) | 线性代数 / ML 长期分层、P0–P5 目标和 API 边界 |
| [`backends.md`](backends.md) | 可选 OpenBLAS host-op 插件、CUDA/device backend 子项目、加载与 backend override |
| [`gpu-backend-plan.md`](gpu-backend-plan.md) | GPU/device backend 统一接口、设备/provider 查询、显式传输与 G0–G7 实施计划 |
| [`network-plan.md`](network-plan.md) | 网络库分层、std.http / std.server 解构顺序、兼容与测试计划 |
| [`server-runtime-plan.md`](server-runtime-plan.md) | server runtime 基础能力抽取：drain、shared_state、连接跟踪、HTTP/2 低层会话与阶段计划 |
| [`generic-server-plan.md`](generic-server-plan.md) | 通用 server host：协议无关运行时、Ski protocol adapter、阶段与兼容边界 |
| [`ml-conformance.md`](ml-conformance.md) | 分层文档、dtype / stride / error 矩阵、算子测试与推理基准 |
| [`bytecode.md`](bytecode.md) | 字节码与 VM 设计；“后续阶段”中的未完成项以本文为准 |
| [`ffi.md`](ffi.md) | FFI 契约、所有权、ABI 与已知限制 |
| [`stdlib.md`](stdlib.md) / [`SYNTAX.md`](../SYNTAX.md) | API 与语言语法权威规范 |
| [`migration.md`](migration.md) | 破坏性变更与旧名迁移出口 |
| [`package-manager.md`](package-manager.md) | 包管理设计、锁与信任模型（核心完成） |
| [`encoding.md`](encoding.md) / [`unicode.md`](unicode.md) / [`logging.md`](logging.md) / [`lsp.md`](lsp.md) / [`key-semantics.md`](key-semantics.md) | 参考类设计文档；后续项以第 2 节为准 |
| [`thread-type-safety.md`](thread-type-safety.md) / [`env-ffi-thread-safety.md`](env-ffi-thread-safety.md) | 线程安全审计记录 |

各设计文档只描述方案与最终契约，不再单独维护“当前状态”；若与本文冲突，以本文为准。

---

## 6. 性能回归

JIT 静态快路径收尾后，用以下命令做固定回归检查：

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

# Tensor M3 连续 / 非连续路径（单次，ms 粒度）
SKI_SIMD_LEVEL=scalar ./build/ski tools/bench_tensor.ski
SKI_SIMD_LEVEL=avx2 ./build/ski tools/bench_tensor.ski

# 低精度 matmul / conv / quantized linear（--check 同时校验数值）
./build/ski tools/bench_nn.ski --iterations 10 --check
SKI_SIMD_LEVEL=scalar ./build/ski tools/bench_nn.ski \
  --iterations 10 --check

# 冷启动各阶段（wall / main / import / span）
python3 tools/startup_profile.py --bin ./build/ski --runs 12
```

JIT 重启前先量化：

```bash
SKI_VM_STATS=1 SKI_JIT_DEBUG=1 ./build/ski <script>
```

Tensor M3 参考数据（Windows MinGW-w64，`RelWithDebInfo`，单次运行，ms 粒度）：

| 用例 | scalar | AVX2 |
| --- | ---: | ---: |
| `add f64` 1,048,576 元素 | 2 ms | 2 ms |
| `sum f64` 1,048,576 元素 | 1 ms | 0 ms |
| `add f64` strided 1024×1024 | 28 ms | 28 ms |

连续路径主要受内存带宽限制；非连续路径按设计走标量。测试环境改变了缓存与
CPU 频率时，以同一机器上的 scalar / AVX2 相对结果为准。

低精度 matmul 参考数据（Windows MinGW-w64，`RelWithDebInfo`，
`tools/bench_nn.ski --iterations 10`，ms 粒度）：

| 用例 | 时间 |
| --- | ---: |
| `matmul f64` 256×1024×256 | 4.7 ms |
| `matmul i8` 256×1024×256 | 2.1 ms |
| `matmul f16` 256×1024×256 | 3.4 ms |
| `matmul bf16` 256×1024×256 | 3.3 ms |
| `nn.linear` 128×512×256 | 1.2 ms |
| `nn.quantized_linear_packed` 128×512×256 | 0.9 ms |
| `nn.conv2d_gemm` 1×4×16×16 | 1.8 ms |
| `nn.quantized_conv2d_int8` 1×4×16×16 | 1.9 ms |

低精度路径的收益取决于 shape：大 `k` 的 matmul 更明显；`unfold2d` 在
`stride_w == 1` 时按行整段拷贝，`quantized_conv2d_int8` 已通过融合
`tensor.conv2d_i8_scaled` 在原生侧完成 patch / matmul / scale+bias，depthwise
（stride=1）走按输出行向量化的直算路径；1×1 的 `conv2d_gemm` 直接 reshape
跳过 unfold，其余 shape 按 group 合并 batch patch 后一次 matmul。

冻结基线：

- Windows JIT 35/35、Windows 非 JIT 33/33、WSL 35/35，0 警告；
- VM 在所有 `bench_vm` 用例上快于 AST（ratio 0.36–0.90）；
- `thread_bench` 使用多次重复中的最好成绩作为门槛。

历史 benchmark 数字、GC 审计细节与阶段记录见 [`roadmap-history.md`](roadmap-history.md)。
