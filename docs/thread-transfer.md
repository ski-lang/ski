# Ski 跨线程 / 进程值传输

| 项 | 内容 |
| --- | --- |
| 状态 | 已实现（类型表、预算与校验）；source 校验未实现 |
| 关联 | [`stdlib.md`](stdlib.md)、[`bytecode.md`](bytecode.md)、[`aot-plan.md`](aot-plan.md)、[`architecture.md`](architecture.md) |

本文描述 `Message` / Channel / entry 在运行时之间传输值的实现约束。跨进程 entry 在本文件描述的 `STTH` payload 外层使用 **SKPR Bytecode Entry Transport**（bytecode 镜像与 `ski_bytecode_runtime` 的长期支持路径）；带 native provider 的路径使用 **SKNP Native Entry Protocol**（`code_id` + manifest），两者不混用。AOT 与部署形态见 [`aot-plan.md`](aot-plan.md)。

## 1. 信任模型

- **entry 字节等价于代码**。`std.entry.encode`、`std.process.run_entry` / `spawn_entry`、`std.thread.spawn_entry` 会在目标进程或线程里执行其中的函数和依赖图。
- **Message payload 是数据**。只允许 data-only 值，但解码端仍按不可信输入处理：长度、计数、深度、类型都存在校验。
- **语言层不是沙箱**。不可信代码的隔离必须来自操作系统（降权、namespace、seccomp、容器等）；Ski 只提供资源预算与能力裁剪。

## 1.1 边界与快照

- `Message.from(payload, handles)` 在构造时把 payload 序列化成不可变字节快照；Channel 队列只
  保存该快照与线程中立的句柄描述符，每个接收方在自己的线程解码出独立的值图。发送方/接收方
  后续修改互不可见，不需要跨线程可变 COW 或容器缓存标记。
- handles 中 Channel/Endpoint 仍按弱能力 id 解析，原 endpoint 销毁后可报 `thread.handle_stale`；
  `Shared[T]` / `Locked[T]` 描述符持有强引用，可独立于发送方存活。
- `Shared[T].get()` / `load()` 从不可变快照解码新的私有副本，无锁；`Locked[T]` 保存 data-only
  共享值并提供显式锁、guard、条件等待与 `Lockable`/`lock!` 语义。
- heap 比较器以编译 BytecodeIr 随 payload 快照传输，解码端重建为接收线程私有函数值，避免共享
  发送线程的作用域。比较器必须是自包含函数：不能捕获闭包、嵌套函数、非 `std.*`
  全局或 import；引用外部全局/模块在 `Message.from` / `Shared` / `Locked` 构造时直接拒绝。
- `Shared` / `Locked` / Channel / Endpoint 等能力句柄只能通过 `Message.from(..., handles)` 传递，
  不能作为函数 upvalue / entry global 直接捕获；直接捕获会给出指向 `Message.handles` 的诊断。
- 线程入口继承创建线程的 native provider 与活动应用镜像（`SKI_NATIVE_AOT_RUNTIME` / `.skim`），
  因而 native standalone 中的 `spawn_function` / `spawn_entry` 以及子线程内 `std.*` 模块可用。

## 2. 可传输的值

支持：

- 标量：`null`、`bool`、`int`、`float`、`char`、`byte`、`string`、`bytes`；
- `tensor`、`error`、`result`；
- `list`、`dict`、`set`、`deque`、`heap`；
- `struct` / `enum`，前提是所有字段本身也是 data-only。

拒绝：

- `ref` / `weak`（需要跨线程时用 `std.ref.snapshot()` 或 owner 线程协议）；
- 闭包 / 裸函数值；
- native handle / userdata。`Message.from(payload, handles)` 的 handles 单独传递
  `std.thread.Shared`、`std.thread.Locked`、Channel、Endpoint 等能力句柄；`Shared` / `Locked`
  句柄在进程内强引用存活，Endpoint 保持弱引用失效语义，当前不跨进程传递。

容器出现环时拒绝传输。

现有边界：codec 深度 `kMaxDepth = 64`、单字符串 `kMaxString = 64 MiB`、计数上限 `kMaxCount`；IPC frame 另有单行 16 MiB / body 64 MiB 限制；类型表有累计条目预算。

## 3. 线路格式

### 3.1 Entry blob

由 `src/interpreter/thread_transfer_serialize.cpp` 定义：

```text
magic "STTH" / payload version / 字节序标记
类型元数据（source、package、module、name、泛型、字段、变体、方法索引）
函数 BytecodeIr 表
每个函数的 captures / defaults / pattern BytecodeIr
入口函数索引
globals 表
modules 表（key、path、base、值）
```

payload 版本是格式的一部分，任何布局变化都会递增；不支持旧版本。当前实现拒绝带嵌套 package 的 BytecodeIr。

### 3.2 Message payload

`ski_vm_serialize_message_payload` 只写值本身，不写类型表。**SKPR Bytecode Entry Transport** 的进程入口请求格式（`src/builtins/process_spawn.cpp` 写、`src/builtins/thread_spawn.cpp` 读）为：

```text
magic "SKPR"
u32 版本（2；仍接受 1）
u32 entry 长度 + entry
u32 payload 类型表长度 + 类型表     // 版本 >= 2
u32 payload 长度 + payload
```

payload 类型表由父进程运行时从 payload 值收集，包含类型形状（字段、变体、泛型）、字段的 `has_default` / `implicit_default` / `type_omitted` 元数据以及显式字段默认函数；方法体属于 entry。接收方按类型元数据重建类型后，运行时为隐式字段默认值重新求值并在构造时使用。

## 4. 类型注册

- `read_type_metadata` 只解析；`register_thread_types` 才写入全局类型表。
- 同名类型必须与已有类型完全一致：package、module、exported、泛型参数/默认值/约束、字段名与顺序、字段类型、字段默认元数据（`has_default` / `implicit_default` / `type_omitted`）、enum 变体与字段。不一致直接拒绝，不静默复用。
- 冲突在发布任何新类型之前统一预检；声明中途失败会回滚本次已声明的类型。
- struct / enum 值的字段数量和泛型实参数量在解码时校验。
- 可变的内联缓存（name / member / index / method）不参与序列化，解码后重建。
- `ski_vm_collect_thread_types` 只解析，不在父进程产生注册副作用。
- **source 校验未实现**：类型段位于模块表之前，且模块表不包含入口脚本自身的 source。当前信任模型下 entry 本身即可执行代码，因此它不被视为安全边界。

## 5. 资源预算

- **执行时间**：`SKI_EXEC_BUDGET_MS` 设置 thread-local 墙钟预算，在 VM 每 1024 条指令、JIT 循环头、AST 循环处检查；超时报告 `execution budget exceeded` 并中止。新线程首次检查时各自从环境变量开始计时，不共享父线程剩余时间；长期复用的 worker 线程不适合依赖它做 per-job 限制；阻塞的 native 调用无法被中断。
- **CPU 预算**：`platform_cpu_budget()` 取 affinity 可见 CPU 与 cgroup v2/v1 CPU quota 的较小值；`std.sys.cpu_count()` 暴露该值；`std.thread.pool(script[, options])` 省略 size 时用它。
- 既有上限：VM / AST 调用深度、fiber 栈、GC scope / cell / ref 预算。
- **未实现**：内存上限、输出字节上限、OS rlimit / Job Object 集成、子进程/线程数量硬上限。

## 6. 已知限制

- 只出现在 payload 中的类型会注册形状和字段默认元数据；函数体属于对应 entry，不应期待纯值 payload 单独携带可执行方法。
- 全局类型表活到进程结束；长驻 worker 处理多个 entry 时应预加载类型模块，而不是反复依赖传输。
- 没有 source 来源校验。
- 并发注册同名类型在竞争窗口内可能报 `type repeated`；全局表有锁，不会破坏状态。
- 执行预算按线程生效，不共享剩余时间。
- 传输格式没有稳定 ABI：只保证同一构建内使用，版本不匹配即拒绝。
- `std.entry.encode_value` / `decode_value` 直接使用值 codec；接收方必须已经注册相关类型。

## 7. 验证

- `tests/harness.py`（`io_scripts` 模块）：跨进程 struct、payload-only struct、泛型 struct、struct 方法、enum、字段数不匹配负向用例；
- `tests/ski/thread_locked.ski`：线程间泛型 struct 传输；
- `tests/ski/thread_shared.ski` / `tests/ski/thread_message_snapshot.ski`：Shared/Locked 句柄与 Message/Channel 快照隔离；
- `fuzz/fuzz_thread_transfer.cpp`：同时覆盖 Message payload 与 entry blob 的反序列化；
- 完整 `ctest`（AST 与 VM 两套）。

未运行：TSan 并发运行、libFuzzer 语料实测。

## 8. 代码位置

- `src/interpreter/thread_transfer_serialize.cpp`：entry 编解码、类型表、BytecodeIr 序列化；
- `src/interpreter/thread_transfer_codec.cpp`：值编解码与边界检查；
- `src/builtins/thread_spawn.cpp`：entry 解码/执行、进程请求解析；
- `src/builtins/process_spawn.cpp`：进程请求生成；
- `src/builtins/thread_message.cpp`：data-only 校验；
- `src/runtime/structtype.cpp`：全局类型表与注册。
