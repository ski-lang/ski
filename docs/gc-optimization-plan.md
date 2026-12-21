# GC 触发与环回收优化计划

状态：**已落地**（P0–P4、线程句柄能力/ID 模型与值域安全点；P5 类型抽象暂缓；后续按需扩展）。

本计划保留现有 GC 架构：普通值引用计数、作用域粒度的环回收、`ref` 专用
sweep、线程句柄专用 graph collector。**不做** moving / compacting GC、
全量 tracing GC、分代回收或 finalizer。

目标不是“换一套 GC”，而是修掉当前实现与长期运行服务之间的两个主要缺口：

1. 默认只在顶层语句边界收集，单条长语句内的闭包环 / `ref` 环会累积；
2. 只要还有 worker 线程活着，Message / Channel / Endpoint 环完全不回收。

相关背景见 [`architecture.md`](architecture.md)、[`roadmap-history.md`](roadmap-history.md)
和 `src/interpreter/gc.cpp`。本计划已落地并纳入 [`roadmap.md`](roadmap.md) 的 M4
维护项；M4 已确认的 moving GC / AOT / 字节码缓存不做决策保持不变。

## 1. 目标

- 长循环、长函数调用和 server 回调中产生的环可被周期性回收，内存不随迭代
  数线性增长。
- VM、AST、JIT 三个后端的 GC 触发行为一致，`SKI_GC_STRESS` 在三个后端都有效。
- 线程句柄环在 worker 退出后可回收；长期 worker 场景给出明确、可执行的回收
  路径。
- 根注册错误更容易被发现，而不是只靠人工 review。
- 增加 GC 观测能力，能用测试和基准锁定回归。
- 默认路径的吞吐和暂停时间不出现明显回归。

## 2. 非目标

```text
moving / compacting / generational GC
逐值 tracing GC
finalizer / weak callback
改变值语义、COW 或 ref / weak 语义
把 ref 或闭包改成跨线程共享
自动消除所有内存碎片
公开稳定的 GC 调优 API（只提供调试/观测入口）
```

## 3. 现状与问题

### 3.1 触发点

`maybe_collect_cycles()` 只在顶层语句执行前调用（`src/interpreter/parser.y`）。
默认触发条件：

- 每 64 个顶层语句；
- `all_scopes` 增长超过 1024；
- `ref` 分配超过 256。

单条语句内部的循环没有默认安全点。VM 仅在 `SKI_GC_STRESS=1` 时每 4096 条
指令收集一次；JIT 只在 prologue 的 `ski_jit_push_roots()` 中处理 stress；
AST 解释器没有 stress 安全点。

一个可复现的例子（50k 次函数调用，每次创建一个自引用闭包）：

| 配置 | 峰值 RSS |
|---|---:|
| VM 默认 | ~48 MB |
| VM + `SKI_GC_STRESS=1` | ~24 MB |
| AST 默认 | ~47 MB |
| AST + `SKI_GC_STRESS=1` | ~47 MB |

说明环本身可回收，问题是默认不触发；AST 的 stress 路径也没有覆盖。

### 3.2 线程句柄环

`collect_thread_cycles_entry()`（`src/builtins/thread_cycle.cpp`）在
`active_thread_runtimes != 0` 时直接返回。结果是：

- 短生命周期线程退出后，可以回收；
- 长驻线程池只要还有 worker，Message / Channel / Endpoint 环永远不回收；
- `std.thread.collect()` 也走同一个入口，因此在 worker 活着时同样无效。

### 3.3 根注册

`gc_root_scope` 依赖 builtin 作者手动注册 C++ 局部值。漏注册会在 stress
模式下暴露，但 AST 目前没有 stress，等于少一层保险。

### 3.4 作用域剪枝

`maybe_collect_cycles()` 每个顶层语句都调用 `prune_scopes()`，而
`prune_scopes()` 是 `std::erase_if` 全表扫描。长驻大量闭包时，语句频率高会
退化为每语句 O(live scopes)。

### 3.5 类型接入

新增原生类型如果内部持有 `value_t*`，必须实现 `native_type::for_each_child`；
如果还能形成 `shared_ptr` 环，还需要单独的 collector。当前没有统一的注册
点，长期容易漏。

## 4. 总体方案

核心是引入 **“环来源预算 + 安全点回收”**：

- 只统计会产生环的分配，而不是所有值分配：
  - scope 创建；
  - upvalue cell 创建；
  - `ref_object` 创建（已有计数）；
  - 线程句柄创建（用于观测，不直接触发跨线程收集）。
- 在 VM / AST / JIT 的安全点检查预算；超预算才真正调用
  `collect_cycles()`，未超预算时只做一次计数器判断。
- 保留顶层语句边界收集作为兜底和跨后端一致性保证。
- 线程环分两步：先做“最后一个 runtime 退出时收集”，再评估并发安全方案。
- 用 `SKI_GC_STATS` / 测试钩子验证回收是否真的发生。

选择“环来源预算”而不是“所有值分配预算”的原因：

- 普通 `list/dict/struct` 不能成环，refcount 会立即释放，不需要为它们触发
  环收集；
- 闭包环一定经过 scope / cell；`ref` 环经过 ref 对象；线程环经过线程句柄；
- 计数器少，热路径开销低，阈值也更容易解释。

## 5. 分阶段计划

### P0：基线与观测（最小版已完成）

- `SKI_GC_STATS=1` 已输出：`scopes/live/cleared/cells/live_cells/live_funcs/
  refs/budget/cell_budget/ms` 以及 mark 来源计数；
- `tests/gc_stress.py` 覆盖 VM / AST / JIT stress，并检查长循环后
  `live_cells` / `live_funcs` / live scopes / `live_refs` 不增长；
- `tests/worker_vm_stress.py` 覆盖常驻 pool 每 job 创建闭包环，检查
  worker 侧 `live_cells` / `live_funcs` 有界；
- `tests/http_stress.py` 覆盖 server worker 每请求创建闭包，检查 server 侧
  retained objects 有界。

验收：

- `SKI_GC_STATS=1` 在 VM / AST / JIT 可用；
- 回归测试进入 ctest；
- 基线数据记录在测试输出和 §10.6。

### P1：预算与安全点（3–4 天）

#### P1.1 计数器与预算语义

在 `gc.h` / `gc.cpp` 增加 thread-local 计数：

```text
pending_scopes
pending_cells
pending_refs
pending_thread_handles
gc_note_scope_created()
gc_note_cell_created()
gc_note_ref_allocation()      // 已有
gc_note_thread_handle_created()
gc_cycle_budget_exceeded()
gc_safepoint(scope_context&)
```

**计数器语义是“自上次收集以来新创建的数量”，不是“当前存活数量”。**

- 分配时递增；每次 `collect_cycles()` 完成后，无论是否真的回收了对象，都清零；
- `due` 只看 `pending >= budget`，绝不写成 `live >= budget`；
- 如果写成 `live >= budget`，一旦存活对象超过预算，每个安全点都会判定
  `due`，导致连续回收和抖动；本计划明确禁止这种实现；
- 另外保留一个 **live scope 增长触发**：从上次收集后的 live scope 估算增长
  超过 25% 且至少 1024 时收集，防止“分配很少但存活集缓慢膨胀”的场景。

基础阈值（可通过环境变量覆盖，最终值由 P0 基准校准）：

```text
cells   8192
refs    256
scopes  8192    // 粗粒度兜底；cells 计数器落地前先压低 scope 预算
```

`scope` 创建在普通函数调用中非常常见，大量短命 scope 并不代表有环。闭包环
优先由 `cells`、`refs` 和 live scope 增长捕获；`pending_scopes` 只作为粗粒度
兜底，避免把正常调用密集的程序打成高频 GC。

**防抖与自适应：**

- 每次收集后记录 `reclaimed`（清掉的 scope / cell / ref 数）和 live 估算；
- 若 `reclaimed < 10%` 且 live 较大，下一轮预算乘 2，上限为基础值的 8 倍；
  避免“几乎收不到东西但每次都触发”；
- 若 `reclaimed > 50%`，恢复到基础预算；
- 记录最近一次收集耗时；若耗时明显偏高，提高下一轮预算，优先保证吞吐；
- 自适应只影响下一轮阈值，不改变正确性；`SKI_GC_STRESS` 始终忽略预算，
  每个安全点都收集。
- 基础预算可用 `SKI_GC_SCOPE_BUDGET` / `SKI_GC_CELL_BUDGET` 覆盖，便于
  benchmark 和 CI 调参；上限为各自基础值的 8 倍。

校准结果（1M 次函数调用、每次创建一个自引用闭包，VM/JIT 默认路径）：

| 预算 | 峰值 RSS | 耗时 |
|---:|---:|---:|
| 2048 | ~25 MB | ~0.37 s |
| 4096 | ~27 MB | ~0.36 s |
| 8192 | ~29 MB | ~0.36 s |
| 16384 | ~33 MB | ~0.35 s |
| 32768 | ~40 MB | ~0.36 s |

预算范围内耗时基本不变，内存随预算近似线性增长。默认保留
`8192 / 8192`：在大 live-set 场景下减少收集次数，同时峰值仍可控；需要更低
内存时可用环境变量下调。

线程句柄计数只用于观测和显式收集决策，不在任意 worker 线程里直接触发
跨线程 graph 收集。

#### P1.2 安全点

- VM：复用 `run()` 中每 1024 条指令的检查点，调用 `gc_safepoint()`。
  只在预算超限时真正收集；`SKI_GC_STRESS` 保留“每个安全点都收集”的语义。
- AST：在循环回边调用 `gc_safepoint()`：
  - `while`（`eval.cpp` 的 `'W'`）；
  - `for-in`（`'F'`）；
  - `do-while` / 其他回边；
  - 安全点放在条件求值前或迭代值释放后，确保没有未注册的 C++ 临时值。
- JIT：在向后跳转（backedge）生成轻量检查：
  - 先读 `thread_state` 上的预算计数；
  - 只有超预算才调用 `ski_jit_safepoint(ts)`；
  - 避免每条回边都进入 C++。
- 保留 `maybe_collect_cycles()` 的顶层语句兜底，防止安全点遗漏时长期不收集。

#### P1.3 防重入与 package loading

- 收集期间设置 `gc_in_progress`，安全点检测到后直接返回。
- package loading 期间沿用现有策略：JIT 侧不触发 stress；新安全点也应跳过，
  避免清掉尚未发布的 namespace scope。
- 新增环境变量用于关闭安全点收集（kill switch），便于回退。

#### P1.4 宿主循环安全点

`maybe_collect_cycles()` 只由 `parser.y` 的顶层语句驱动。常驻线程池的 worker
在 `worker_thread_main()` 里通过 `ski_call_function()` 直接执行 handler，
不是在执行顶层语句；`std.server` 的请求回调也可能在单个顶层语句内由原生
事件循环派发。因此必须给宿主循环补安全点：

- 线程池 worker 每完成一个 job（或每 N 个 job）调用一次 `gc_safepoint()`；
  job 边界没有未注册的脚本临时值，是天然安全点；
- server / event loop 每轮请求处理结束后调用一次；
- native async finish callback 结束后调用一次；
- 这些安全点与 P1.2 的 VM/AST/JIT 回边共用同一套预算和收集逻辑。

没有这一层时，常驻 pool 的普通闭包环 / `ref` 环在 job 之间也不会被
`maybe_collect_cycles()` 触发，只能等 worker 退出；这是当前实现的一个真实
缺口。

已落地：

- `worker_thread_main()` 每个 job 结束后调用 `gc_safepoint()` +
  `maybe_collect_cycles()`；
- VM 每 1024 条指令调用一次 `gc_safepoint()`；
- AST 的 `while`、range-fast `for`、普通 `for-in`、generator 循环和
  C-style `for` 回边调用 `gc_safepoint()`；
- JIT 在循环 header 的 poll 点调用 `ski_jit_gc_safepoint()`；
- 当前预算：`scopes=8192 / cells=8192 / refs=256`。

本地基准（50k 次函数调用、每次创建一个自引用闭包）：

| 配置 | 修改前 | 现在 |
|---|---:|---:|
| 默认 JIT | ~48 MB | ~29 MB |
| VM（`SKI_JIT=0`） | ~48 MB | ~27 MB |
| AST（`--no-vm`） | ~47 MB | ~26 MB |

无环 workload 和现有 benchmark 没有可观测回归。已补 server HTTP/1 和 HTTP/2
connection loop、native async post/task、FFI callback drain 边界。

验收：

- 常驻 pool 连续处理 100k 个创建闭包环的 job，峰值 RSS 有界；
- 常驻 pool 连续处理创建 `ref` 环的 job，峰值 RSS 有界；
- 不创建环的 job 不产生额外收集；
- 1M 次闭包环循环，VM / AST / JIT 峰值 RSS 不超过空循环基线的 2 倍；
- 1M 次 `ref` 环循环同样有界；
- 普通容器长循环不产生额外收集；
- `SKI_GC_STRESS=1` 在 VM / AST / JIT 都能触发；
- 现有 `gc_stress_test`、`jit_differential_test`、`thread_stress_test` 通过；
- fib / container 基准回归不超过 5%。

### P2：线程句柄环（2–5 天）

> 注：capability / `handle_id` 方案落地后，本节 P2.1 / P2.2 不再执行；线程环
> collector 与 `std.thread.collect()` 均已删除。以下保留为历史方案记录。

分两步，避免一次性引入高风险 stop-the-world。

#### P2.1 最后 runtime 退出时收集（先落地）

**边界说明：P2.1 不解决长期 worker 的回收问题。** 长驻线程池在
`close()` / `join()` 之前，`active_thread_runtimes` 始终大于 0，因此
`thread_runtime_leave()` 永远等不到 1 → 0 的转换。P2.1 只覆盖：

- `spawn` / `join` 的短生命周期线程；
- 线程池关闭、所有 worker 退出后的收尾；
- context teardown。

如果长期 worker 的线程 handle 环是必须支持的场景，P2.1 只能作为廉价兜底，
不能作为完整方案；必须继续做 P2.2，或明确文档化“worker 存活期间不回收”。

- `thread_runtime_leave()` 在 `active_thread_runtimes` 从 1 降到 0 时调用
  `collect_thread_cycles()`。
- context teardown 也调用一次。
- `std.thread.debug_counts()` 增加 `collected` 之外的 `last_collect_reason` /
  `skipped_active_runtimes`，便于测试确认。

验收：

- spawn / join 短线程后，Message / Channel 环被回收；
- `debug_counts.collected` 增长、live messages/channels 回到基线；
- 现有 `thread_leak.py`、`worker_vm_stress.py` 通过。

#### P2.2 长期 worker 方案（条件触发）

先做一个可复现的长期 worker 泄漏基准，再在以下方案中选择：

1. **协作式静默点（推荐优先评估）**：collector 设置全局
   `thread_gc_requested`，各 runtime 在安全点应答；所有活跃 runtime 应答后
   执行 graph collector，超时则放弃本轮。
2. **结构调整**：分析 Message → handles → Endpoint → pair → Channel →
   Message 的所有权，选一条边改为 `weak_ptr`，让 refcount 自然释放。需要
   证明不会提前释放仍在使用的句柄。
3. **显式静默契约**：只提供 `std.thread.collect(wait=true)`，要求调用方保证
   worker 空闲；文档明确风险和适用场景。

默认推荐顺序：先做 1，2 作为结构性优化候选，3 作为最小回退。

验收（若实现 1 或 2）：

- 长驻 pool + 反复创建/丢弃 Message/Channel 环，内存不随轮次线性增长；
- 收集请求在 50 ms 内完成或安全放弃；
- TSan / ASan 无数据竞争和 UAF；
- 没有 worker 时行为与 P2.1 一致。

### P3：根注册与 stress 覆盖（已落地）

- `tests/gc_stress.py` 覆盖 VM / AST / JIT 三份运行，包含：
  - builtin 回调期间只在 C++ 局部持有的值；
  - list map / filter / reduce / sort / unique / group_by；
  - result capture、fn compose；
  - open / closed upvalue cell；
  - 挂起 fiber / generator / task 中的值。
- 根注册审计：会回调用户代码的 builtin 调用点逐一检查。跨回调累积脚本值的
  容器（list map/filter/sort/group_by、dict map、HTTP host/server 循环、
  thread pool）都使用 `gc_root_scope`；其余调用点的 callee 和中间结果在调用
  期间由当前 frame / 参数 scope 保活，不需要额外根。
- `SKI_GC_VERIFY_ROOTS=1`：收集 sweep 后检查
  - 当前 scope、global scope、restore stack 未被清除；
  - 重新从根标记，任何已清除的 scope 都不可再达。
  失败时打印 scope 并以非零状态 abort。`gc_stress.py` 的所有运行默认开启。
- `gc_stress_test` 属于 `core` 标签，已在 CI 快速循环中运行，AST stress 不再是仅本地覆盖。

验收：

- 三个后端的 stress 用例全部通过；
- ASan / LSan / TSan 通过；
- 新增长循环用例在无 stress 时也不漏。

### P4：剪枝与微优化（已落地）

- `maybe_collect_cycles()` 不再每个语句无条件 `prune_scopes()`：
  - 收集时必剪；
  - 平时依赖 `register_scope()` 的几何增长阈值摊销；
  - 已移除 `cycle_collector` 中未使用的 `seen_lists` / `seen_dicts`。
- `for_each_value_child_raw()`：GC mark 循环改用函数指针 + ctx，避免每个
  值构造 `std::function`；原 `for_each_value_child()` 保留为兼容包装。
- `seen_values` / `value_work` 按 live scope 数预留容量，减少 rehash。
- `seen_values` 的 epoch / bitmap 替代暂不做：当前没有统一的 per-value mark
  字段，8k cell 规模收集约 2–3 ms，尚无足够收益；后续有更大 live-set 基准
  再评估。

验收：

- 大量长驻闭包 + 高频语句场景的每语句开销回到近似常数；
- GC 暂停和吞吐不回归；
- 代码清理不改变测试结果。

### P5：类型接入抽象（暂缓）

当前 `native_type::for_each_child`、`gc_root_scope` 和 weak capability 已经
覆盖主要场景。完整 `GcTraits` 抽象暂缓，先使用
[`architecture.md`](architecture.md) 的“GC 接入 checklist”：

- 新 userdata 持有 `value_t*` → 必须实现 `for_each_child`；
- 能形成 `shared_ptr` 环 → 优先 weak edge / handle id / 显式 close；
- 只在 C++ 局部持有 → 必须使用 `gc_root_scope`；
- 跨线程 → 只传 data-only 值或 capability id。

只有出现第二种需要专用 ring collector 的类型、反复漏接入，或跨线程句柄
生命周期问题持续出现时，再引入 `GcTraits`。

验收：

- `docs/architecture.md` 的 checklist 作为新类型接入规范；
- 新增类型有对应 `SKI_GC_STRESS` / `SKI_GC_STATS` 测试。

## 6. 测试与 CI

新增/扩展测试：

| 测试 | 覆盖 |
|---|---|
| `tests/gc_stress.py` | VM / AST / JIT stress、builtin 根、upvalue、`SKI_GC_STATS`、长循环 cell/func/ref 保留检查 |
| `tests/worker_vm_stress.py` | worker VM stress、常驻 pool 闭包环回收 |
| `tests/http_stress.py` | server worker 每请求闭包环回收 |
| `tests/harness.py` | Message weak handle stale 语义（endpoint drop / thread exit） |
| 现有 benchmarks | fib / containers / threads 回归 |

CI 矩阵：

- Linux 默认 JIT；
- `SKI_JIT=0` VM；
- `--no-vm` AST；
- ASan / UBSan / LSan；
- TSan（线程环部分）；
- Windows MinGW-w64 至少跑 smoke + gc stress。

内存测试使用相对阈值，避免 CI runner 波动：

- 峰值 RSS ≤ 空循环基线 + 固定余量，或 ≤ 基线 2 倍；
- 不直接断言绝对 MB 数。
- 当前新增回归优先断言 `live_cells` / `live_funcs` / `live_refs` 上限，
  比 RSS 更稳定，保留在 ctest 快速循环；暂不新增 nightly-only 内存测试。

## 7. 风险与回退

| 风险 | 影响 | 缓解 |
|---|---|---|
| 安全点暴露漏根 | 误回收 / UAF | 先 stress + ASan；逐步启用；kill switch |
| 循环内收集导致暂停尖峰 | 延迟抖动 | 预算阈值、收集耗时上限、必要时跳过本轮 |
| JIT 回边检查影响吞吐 | 性能回归 | 内联计数检查，只有超预算才进 C++；基准门槛 |
| 线程静默点死锁 | 服务卡死 | 超时放弃、只收集一次、先做 P2.1 |
| 过早回收线程句柄 | 语义错误 | 先做结构性分析；P2.1 只在无 worker 时收集 |
| 内存阈值 CI 抖动 | 测试不稳定 | 相对阈值、固定 workload、重试一次 |
| 更早回收暴露 ref/weak 旧 bug | 行为变化 | 增加 ref/weak 回归；分阶段启用 |

回退策略：

- 环境变量关闭安全点收集，退回语句边界；
- 环境变量关闭线程环收集，退回“仅退出时收集”；
- 保留原 `maybe_collect_cycles()` 路径，不删除兜底逻辑。

## 8. 排期

| 阶段 | 内容 | 预计 |
|---|---|---:|
| P0 | 观测、基准、基线 | 0.5–1 天 |
| P1 | 预算、安全点、三后端 | 3–4 天 |
| P2 | 线程环：退出收集 + 长期 worker 方案 | 2–5 天 |
| P3 | 根注册审计、AST stress | 2–3 天 |
| P4 | 剪枝与微优化 | 1–2 天 |
| P5 | 类型接入抽象（可选） | 2–3 天 |

P1 完成即可显著缓解长循环问题；P2.1 完成即可覆盖短线程场景。P2.2 是否需要
取决于是否有长期 worker 的真实泄漏报告或基准结果。

## 9. 已确认的决策（2026-12-13）

以下方案已接受，作为长期目标；实现按 §10.3 迁移。

### 9.1 架构决策

1. **线程句柄长期模型**：采用 capability / `handle_id` 模型。Message 只存
   弱 handle id，不持有 Endpoint；线程句柄不再进入 value GC 图。
2. **Message 是唯一 handle 持有者时的语义**：允许 capability 失效，访问返回
   `thread.handle_stale`；发送方 / `thread_state` / pool job 负责在需要期间
   强持有 Endpoint。
3. **值 GC 默认预算**：采用 `cells=8192 / refs=256 / scopes=8192`，并开启
   “reclaimed 低则预算翻倍、上限 8 倍”的自适应防抖；由 P0 基准微调。
4. **线程环 collector 的去留**：图 collector 与 `std.thread.collect()` 均已删除；`std.thread.debug_counts()` 保留，但不再返回 `collected` 字段。

### 9.2 实现决策

5. **safepoint 上线顺序**：worker job 边界（已有最小版）→ server / event
   loop → native async / FFI callback → JIT backward jump。
6. **观测入口**：只提供 `SKI_GC_STATS` 环境变量；`std.gc.stats()` 暂不新增。
   `std.thread.collect()` 与 `debug_counts.collected` 已删除。
7. **handle registry 作用域**：进程级 registry + `runtime_id/generation` +
   weak entry；跨线程解析和失效规则。
8. **迁移兼容**：旧 handle 表示保留一个迁移窗口；之后统一 stale / closed
   错误码和文档。
9. **CI 策略**：内存测试用相对阈值；stress 进快速循环，大内存基准进
   nightly。

## 10. 长期方案（目标架构）

短期修复（job 边界收集）只解决“值域”的常驻 pool 泄漏。长期方案需要把两个
域彻底分开，而不是继续给线程句柄补 GC：

```text
值域：value_t / list / dict / struct / closure / ref
      引用计数 + scope/ref 环回收 + 统一安全点

原生句柄域：file / socket / db / Message / Channel / Endpoint
      显式所有权 DAG，不允许成环，不进入 value GC 图
```

### 10.1 值域：统一 Runtime Safepoint

把 `gc_safepoint()` 提升为运行时级抽象，所有执行宿主都必须调用：

- VM 指令循环；
- AST 循环回边和函数入口；
- JIT backward jump；
- 线程池 worker 的 job 边界；
- server / event loop 的请求边界；
- native async / FFI callback 完成点；
- fiber resume / await 边界。

统一触发策略：

- 只统计环来源分配：scope、upvalue cell、`ref`；
- 预算为“自上次收集以来新分配”，收集后清零；
- live 集增长按比例触发；
- 低回收率自适应退避，避免存活集大时抖动；
- 所有安全点共用同一套 `gc_in_progress` 防重入和 package loading 保护。

长期还要把根注册从“人工记得加 `gc_root_scope`”升级为：

- builtin 入口统一 RAII guard；
- debug/testing 构建下校验 C++ 局部根；
- stress 覆盖 VM / AST / JIT / worker / server 全部宿主。

### 10.2 原生句柄域：能力/ID 模型

线程句柄的长期目标不是“更强的环回收器”，而是**从根上消除环**。推荐把
Message / Channel / Endpoint 改成能力模型：

```text
Endpoint 值  -> 强持有 connection/endpoint 对象
connection   -> 强持有 pair 和 channels
channel      -> 强持有 queue 中的 Message
Message      -> 强持有 payload，只持有 handle_id（不持有 Endpoint）
```

关键变化：

- Message 的 `handles` 不再存 `shared_ptr<thread_endpoint_state>`，而存稳定的
  `handle_id = {runtime_id, slot, generation}`；
- 进程/运行时维护 registry：`handle_id -> weak_ptr<endpoint>`，只用于解析，
  不负责保活；
- 发送端/线程状态负责在需要期间强持有 Endpoint；接收端解析 ID，过期则报
  `thread.handle_stale`；
- Endpoint 不再通过 Message 形成回边，所有权图天然无环，不需要
  `collect_thread_cycles()`；
- 线程/线程池退出时关闭 connection，registry 中的 ID 自动失效，接收端得到
  明确的 stale/closed 错误，而不是泄漏。

语义契约：

- 如果 Message 是某个 capability 的唯一持有者，该 capability 可以失效；
- 需要保证回复能力时，发送方或 thread_state 必须在消息生命周期内持有对应
  Endpoint；
- 这与“句柄是原生资源，不是可被 GC 任意延寿的对象”一致，也避免跨线程
  `use_count` 的竞争问题。

### 10.3 迁移阶段

1. **并行引入 ID registry（已落地第一版）**
   - `thread_endpoint_state` 增加稳定 `id`；
   - 进程级 registry 保存 `id -> weak_ptr<endpoint>`；
   - 保留 Endpoint userdata，同时支持 weak handle userdata。

2. **Message handles 切到 ID（已落地第一版）**
   - `make_message_owned` / `copy_handles_value` 把 Endpoint 转成 handle id；
   - Message 不再强持有 Endpoint；
   - 发送、接收、回复路径通过 registry 解析。

3. **所有权收口（进行中）**
   - pool 的 `future_state` 强持有 reply peer；
   - `spawn_script` 的 `thread_state` 强持有 injected channel peer；
   - 已补 stale 回归：Endpoint 释放后，Message 中遗留的 handle 访问返回
     `thread.handle_stale`；
   - 用户自行创建 Message handles 时，由用户值负责保活。

4. **删除线程环 collector（已落地）**
   - 值 GC 自动路径不再调用 `collect_thread_cycles()`；
   - 图 collector 与 `std.thread.collect()` 已删除；
   - `std.thread.debug_counts()` 保留，不再返回 `collected` 字段；

5. **值域安全点全面接入（部分完成）**
   - 已接入 VM 指令循环、AST 全部循环、JIT 循环 header、worker job 边界、
     server HTTP/1 / HTTP/2 connection loop、native async post/task 完成点、
     FFI callback drain 边界；
   - `cells` 预算已接入；`SKI_GC_STATS` 和基础自适应预算已接入。

### 10.4 验收标准

- 常驻 pool 连续处理 1M 个创建闭包环 / `ref` 环 / 带 handle 消息的 job，
  峰值 RSS 有界；
- 长驻 worker 反复创建和丢弃 Message / Channel / Endpoint，registry 中的
  live 数量不随轮次线性增长；
- 线程退出后，遗留 handle 的访问返回稳定的 stale/closed 错误，不崩溃；
- VM / AST / JIT / pool / server 的 GC 触发行为一致；
- 删除线程环 collector 后，TSan / ASan / LSan 全部通过；
- `std.thread.debug_counts()` 仍可用于诊断，但正常路径不再依赖它触发回收。

### 10.5 为什么不做“全量协作式 STW”

协作式静默点可以作为过渡，但不作为长期目标：

- `use_count` 会被 worker 本地 `shared_ptr` 干扰，需要额外的根报告；
- 阻塞在 channel / I/O 的 worker 无法及时应答；
- 全局暂停与 server 延迟目标冲突；
- 能力/ID 模型把所有这些问题变成所有权问题，而不是并发 GC 问题。

如果最终评估认为 capability 改造过大，第二选择才是“pool idle 静默收集”，
并明确它只覆盖可进入 idle barrier 的 pool，不覆盖任意 `spawn` 线程。

**历史说明**：`active_thread_runtimes` 与 quiescent 收集方案已随线程环 collector
删除而废弃。Message handle 现在使用 weak capability，正常路径不再需要
stop-the-world、主 runtime 计数或 `use_count` 图算法。

### 10.6 已修复：VM/JIT 循环内闭包 cell/scope 生命周期

`SKI_GC_STATS` 的 `live_cells` / `live_funcs` 暴露出问题：

- AST 后端正常；
- VM（含 JIT）在 for-in body 内反复 `let f = func() { return f; }` 时，
  `live_cells` / `live_funcs` 随迭代增长，循环结束后才一次性清理。

根因不是 GC 预算或 allocator，而是 **已关闭的 upvalue cell 仍留在
VM/JIT 的 open-cell 列表里，继续被当成 GC root**：

- VM `open_upvalues_`：`close_scope_upvalues` / `ClearSlot` 只关闭 cell，
  没有从列表移除；
- JIT `thread_state::open_cells`：`ski_jit_pop_scope` / `ski_jit_clear_slot`
  同样只关闭不移除。

修复：

- VM 新增 `close_upvalue_at()`，匹配后关闭并 `erase`；
  `close_scope_upvalues` 和 `ClearSlot` 全部改用它；
- JIT `ski_jit_pop_scope` / `ski_jit_clear_slot` 关闭 cell 后从
  `open_cells` 中 erase。

验证（100k 次 inline for-in）：

| 配置 | 修复前 | 修复后 |
|---|---:|---:|
| 默认 JIT | ~49 MB / ~10 s | ~36 MB / ~0.07 s |
| VM 无 JIT | ~58 MB / ~3.5 s | ~37 MB / ~0.10 s |
| AST | ~32 MB | ~32 MB |

`SKI_GC_STATS` 现在显示 `live_cells` / `live_funcs` 稳定，不再随循环增长。
