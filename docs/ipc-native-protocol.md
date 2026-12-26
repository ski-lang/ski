# Ski 跨进程 IPC 原生协议设计

| 项 | 内容 |
| --- | --- |
| 状态 | 实施中（2026-12-25）：N0/N1/N2 核心已落地（manifest v4 元数据与 ProviderTypeRef 类型表、native-image 跨进程/线程入口、SKNP 流式 worker、多 provider、并发多路复用与协作取消、POSIX/Windows capability 句柄带外传递）；SKPR Bytecode Entry Transport 兼容路径与严格切换策略已落地 |
| 定位 | 替换跨进程 `std.entry.encode` / `std.process.*_entry` 中以 BytecodeIr 字节码作为 IPC 负载的方案，改为 Native AOT-first 的代码引用 + 数据/实例传输协议 |
| 关联 | [`thread-transfer.md`](thread-transfer.md)、[`aot-plan.md`](aot-plan.md)、[`building.md`](building.md)、[`architecture.md`](architecture.md)、[`backend-optimization-plan.md`](backend-optimization-plan.md) |

## 术语

跨进程入口传输包含两条明确的协议路径，文档与实现讨论统一使用以下名称：

| 名称 | 含义 | 状态 |
| --- | --- | --- |
| **SKNP Native Entry Protocol** | 带 native provider 的 native entry 传输：`SKNP` 帧、`EntryDescriptor`、`HELLO/HELLO_ACK/INVOKE/RESULT/ERROR`，按 `provider_index + code_id` 定位 native entry；不携带 BytecodeIr、字节码或源码 | 目标协议 |
| **SKPR Bytecode Entry Transport** | 无 native provider 的 bytecode 镜像、`ski_bytecode_runtime` 与默认开发 CLI 使用的 bytecode 传输路径：外层 `SKPR` 请求 + `STTH` thread-transfer BytecodeIr payload + `--run-entry` | 正式 bytecode 路径（长期支持） |
| **STTH** | `SKPR Bytecode Entry Transport` 内部承载 thread-transfer 数据的 BytecodeIr 编码（类型表、函数 BytecodeIr、captures/defaults/pattern、globals/modules） | 兼容格式 |

“兼容”只描述它与 SKNP 的分工，不表示废弃：`--level=bytecode` 镜像与 `ski_bytecode_runtime` 必须长期正常支持 SKPR Bytecode Entry Transport。旧文档中的 “source fallback”“legacy BytecodeIr IPC”统一对应 **SKPR Bytecode Entry Transport**；旧环境变量 `SKI_IPC_PROTO_FALLBACK` 保留为 `SKI_IPC_BYTECODE_FALLBACK` 的兼容别名。后续清理只允许移除重复的兼容胶水、旧命名和死代码，不得移除 bytecode 模式功能。

## 1. 现状与问题

当前跨进程入口传输的线路：

```text
父进程 function value
  → thread_transfer_function
  → std.entry.encode / thread_entry_encode
  → write_proto（BytecodeIr 字节码 + 默认参数 BytecodeIr + pattern BytecodeIr + 类型方法/默认函数 BytecodeIr）
  → SKPR request（entry_bytes + type_bytes + Message payload）
  → 子进程 thread_run_entry_request
  → read_proto / bc 校验 / make_transfer_code
  → VM / JIT / AOT 查找并执行
```

核心问题：

1. **代码与数据混在同一条 IPC 通道里**。函数体、默认参数、pattern matcher、类型方法和字段默认函数都以 `BytecodeIr` 形式发送；任何 `opcode` / `bytecode_ir_codec` / `BytecodeIr` 布局变化都会让线路格式失效。
2. **接收端被迫保留字节码前端/反序列化能力**。`ski_native_runtime` 虽然不链接 VM/JIT/frontend，但跨进程入口仍需要 BytecodeIr 解码、`function_code` 重建和类型元数据解码，无法做到真正的 "只有 native provider + 数据"。
3. **无法利用子进程已有的 native provider**。`native_provider::find()` 仍由 `proto_fingerprint(*ir)` 驱动；父进程必须先发送 BytecodeIr，子进程才能计算 fingerprint，再命中预编译入口。
4. **启动成本与负载膨胀**。闭包/默认参数/pattern/方法携带完整字节码，跨进程每调用一次都重复传输、解析和重建。
5. **安全边界混淆**。`entry` 字节等价于可执行代码；而 Message payload 是数据。统一协议应让线路上的代码身份与数据身份显式分离。
6. **`--run-entry` 早于镜像/provider 加载**。当前 `src/app/main.cpp` 在加载 `.skim`/native provider 之前处理 `--run-entry`；standalone runtime 也没有对应的 worker 入口。即使不发送字节码，子进程当前也没有统一方式先绑定父进程的 native code image。

## 2. 目标与非目标

### 2.1 目标

- 跨进程 IPC **不再传输 BytecodeIr、字节码、IR 或源码**。
- 代码通过 **providers + code_id** 在目标进程本地解析；子进程可以是 `ski_native_runtime`，不依赖 VM/JIT/BytecodeIr codec。
- 线路协议显式区分：
  - **Code plane**：不可变、内容寻址的 native provider image；只传引用/摘要。
  - **Instance plane**：每次调用携带的参数、闭包捕获、全局/模块数据、类型描述、句柄表。
- 保留现有语义：闭包与 upvalue、默认参数、pattern 参数、`inout`/方法调用元数据、类型方法与字段默认、全局/模块命名空间、错误诊断及源码位置、GC/所有权。
- 支持一次性的 `std.process.run_entry` / `spawn_entry` / `run_function` / `spawn_function`，并为长驻 worker、请求复用和句柄传递预留扩展。
- 协议可校验、可预算、可 fuzz；不匹配时明确失败，**不自动降级为字节码传输**。

### 2.2 非目标

- 不跨进程传输源码并动态编译。
- 不冻结 C++ `value_t` / `function_code` 内存布局为跨版本 ABI；线路格式独立于运行时结构。
- 不要求不同构建/不同架构共享 native provider；provider 必须是目标平台/ABI 匹配的产物。
- 不把任意动态 `eval` 得到的函数当作可传输函数；这类函数必须先获得可部署的 native code_id，或拒绝传输。
- 不把纯数据通道的 JSONL/Hybrid（`std.ipc` 的现有数据帧）强制废弃；新协议作为 `Native` 传输与 entry/function 传输的默认实现。

## 3. 核心模型

### 3.1 两层分离

```text
Code plane（构建期固定，不进入 IPC 数据帧）
  provider_id = SHA-256(manifest)
  manifest:
    provider ABI / platform / runtime profile / helper table version
    code_id → native entry 元数据（entry / scalar ABI / 参数/返回值/闭包布局/默认与 pattern 子 code_id）
  provider artifact: 嵌入镜像或可定位的 native object / shared library

Instance plane（每次 IPC 帧传输）
  ProviderRef[]       —— 指向本地已有 provider / 镜像 / 文件 / 继承 fd；不内嵌代码字节
  Value               —— 数据值或 Function(code_id, captures)
  TypeDesc/TypeRef    —— 类型形状 + 方法/默认 code_id 引用，不含函数体
  Global/Module binding、Handle table
```

**硬规则**：线路帧中任何 `Function` 都只包含 `provider_index + code_id + captures`；任何 `TypeDesc` 都只包含 `code_id` 引用，不包含函数体。若子进程不能解析 provider/code_id/类型方法，返回结构化错误并中止整个调用。

### 3.2 代码身份：`code_id` 与 `provider_id`

- `code_id`：128-bit（SHA-256 截断 16 字节），在镜像构建/lowering 阶段为每个可传输代码单元生成：
  - 普通函数/闭包体；
  - 嵌套闭包体；
  - 默认参数 thunk；
  - pattern matcher/thunk；
  - 类型方法体；
  - 字段/构造默认值 thunk。
- `code_id` 由版本化的规范化语义描述（`proto_semantic_descriptor`，`ski-code-v2` 域）计算。描述覆盖指令/常量/类型约束、参数与泛型布局、调用与构造描述符、显式闭包 upvalue 布局、参数默认 thunk `code_id`、参数 pattern ir/roots、pattern/match、slot/声明、struct/enum/protocol/impl 元数据、嵌套包与 defer 图、函数 code 的闭包/default/pattern 布局；同时排除源码行列、inline cache、`stack_depth`、派生优化标志和未实际使用的软 upvalue 名称，避免同一语义因运行时缓存或软名称集合变化而漂移。它**不是运行时从接收到的 BytecodeIr 计算**的：镜像构建时写入 provider manifest 和 `function_code` native 身份侧表。这样可以移除 `proto_fingerprint(*ir)` 对跨进程调用路径的依赖；`proto_fingerprint()` 保留为同一规范化描述的 64-bit 稳定指纹，用于 entry table 兼容查找。
- 同一函数体的 generic native entry 与 scalar ABI 共享同一个 `code_id`，manifest entry 同时记录 `entry` 与 `scalar_abi`（nullable）。
- `provider_id`：SHA-256 覆盖规范化 manifest（线路协议版本、目标平台/ABI、helper table 版本、按 `code_id` 排序的 entry 元数据与依赖信息），不覆盖重定位后的 ELF/PE/Mach-O 机器码字节，避免重定位/时间戳造成不稳定。文件完整性另由 `artifact_sha256` 校验。

### 3.3 Provider manifest（`SKAM` v4）与 `ski_aot_entry_table` v3

现有 `ski_aot_entry_table`（v2）只有 `proto_hash/name/entry/scalar_abi`，不足以在不发送 BytecodeIr 的情况下重建调用元数据。建议 v3 导出（append/新版本，不复用旧布局）：

> 实现中 `ski_aot_manifest.version` 是 C 结构版本（1），payload `SKAM` 版本为 4；实际二进制布局由 `aot_lower.cpp` 写出并由 `native_provider.cpp` 校验。

```text
ski_aot_provider_manifest (由镜像头或 provider 文件导出)
  u32 manifest_version = 4
  u8  protocol_major/minor
  u32 helper_table_version
  target: os / arch / abi / pointer_width / endianness / runtime_profile_hash
  provider_id[32]
  entries[count]:
    code_id[16]
    name: string
    kind: function | closure_body | default_thunk | pattern_matcher |
          type_method | field_default
    entry: void*          // boxed native ABI
    scalar_abi: void*     // 可空，内部未装箱 ABI
    signature: 返回/参数的标量 kind + type 约束引用
    closure_layout:
      capture_count
      capture_sources[]   // local/upvalue/self/global 等元数据
      has_patterns, has_defaults, variadic, method, inout_receiver,
      generator, checks_return_type 等调用元数据
    default_thunks[]      // 参数索引 → code_id
    pattern_thunks[]      // pattern 索引 → code_id + roots
  types[count]:
    type_id[16]           // canonical type shape + method/default code_id refs
    module_id / name / package / flags / 泛型参数与约束
    fields/variants 元数据（type constraints、default flags、default_code_id）
    method_code_refs[]    // name → code_id
    field_default_refs[]  // field/variant → code_id
  dependencies?（可由 code/type 元数据推导）
```

`ski_aot_entry_table` v3 仍是可直接在 native provider 中导出的只读表；`native_provider` 新增：

- `find_code(provider_id, code_id)` 直接返回 native entry 绑定，不要求 `BytecodeIr`。
- `install_function_identity(function_code&, provider_id, code_id, manifest_entry&)` 让 `function_def` 的调用路径直接走 `code_id`。

`function_code` / `function_def` 的 native 身份字段由镜像 manifest 记录在运行时侧表中，或作为 `function_code` 的只读关联记录；不需要保留 Bytecode 即可调用。带 active native provider 的路径上，`std.entry.encode`/`spawn_function` 输出 native `SKNP EntryDescriptor`（按 `code_id` 引用）；无 provider 的 bytecode 镜像、`ski_bytecode_runtime` 和默认开发 CLI 使用 **SKPR Bytecode Entry Transport** 兼容路径（承载 `STTH` BytecodeIr payload）。严格开关（`SKI_IPC_NATIVE_ONLY=1`、`SKI_IPC_STRICT_NATIVE=1`、`SKI_IPC_BYTECODE_FALLBACK=0`）以及 `ski_native_runtime` 始终拒绝该兼容分支并返回 `ipc.native_code_unavailable`。

## 4. 线路协议

### 4.1 帧格式

传输层可以是专用 pipe、Unix domain socket、Windows 命名管道或已有 `std.io` stream。所有整数小端；不使用 C++ 结构体直写。

```text
固定 32 字节 header:
  offset  size  field
  0       4     magic = "SKNP"         (Ski Native Protocol)
  4       2     major = 1
  6       2     minor = 0
  8       1     frame_type
  9       1     flags              // bit0: body checksum? 未定义位必须为 0
  10      2     header_size = 32
  12      4     request_id         // 0 用于握手/控制帧；调用帧唯一
  16      4     meta_len
  20      4     meta_crc32         // meta 段 CRC32；可选校验扩展见 flags
  24      8     body_len
  32            meta bytes         // 紧凑 TLV / value codec，含类型、引用、小值
  ...           body bytes         // 大 string/bytes/tensor 等 blob 的连续区
```

- 限制在握手阶段确定并双方取最小值：`max_frame_bytes`、`max_meta_bytes`、`max_body_bytes`、`max_values`、`max_depth`、`max_types`、`max_handles`、`max_captures`、`max_providers`；对端超限直接 `ERROR` 并关闭连接。worker 在 `HELLO_ACK` 中与父端能力位取交集并宣告 `cancel` 能力；仅当子进程成功继承 capability 句柄侧通道时才同时宣告 `handle_pass`。
- 解析顺序：先校验 magic/版本/flags/长度边界 -> 校验 meta CRC -> 反序列化 meta -> 按 meta 中保存的 `(offset,length)` 检查 body 范围 -> 两阶段校验 -> 应用。任何长度溢出、尾随字节、越界切片、重复 index 都拒绝。
- 大 blob 不内联在 meta 中；meta 使用 `BLOB(offset,len)` 引用 body，避免多次复制。`body` 总长度和每个区间都必须先验证再分配。
- 若未来需要压缩，只在握手协商后作为 `flags` 扩展或 `BLOB` 的 per-section 压缩，不允许改变已有字段偏移；压缩率不是协议必需能力。

### 4.2 帧类型

| type | 名称 | 方向 | 说明 |
| --- | --- | --- | --- |
| 1 | `HELLO` | parent → child | 协议版本、能力位、限制、`ProviderRef[]`、模式（one-shot/worker） |
| 2 | `HELLO_ACK` | child → parent | 选定 minor、能力交集、provider 绑定结果、缺失列表、子进程 runtime profile |
| 3 | `INVOKE` | parent → child | `request_id`，入口 `CodeRef`，参数、类型/全局/模块数据、句柄引用 |
| 4 | `RESULT` | child → parent | `request_id`，成功值（按现有 `ok` envelope 编码） |
| 5 | `ERROR` | 双向 | `request_id`，协议/解析/provider/运行时错误 |
| 6 | `CANCEL` | parent → child | 请求取消（可选；cooperative） |
| 7 | `DRAIN` | parent → child | worker 模式：不再接受新请求，等待在途完成 |
| 8 | `SHUTDOWN` / `SHUTDOWN_ACK` | 双向 | 关闭 worker |
| 9 | `PING` / `PONG` | 双向 | 存活与 RTT/限额探测 |

一次性的 `std.process.run_entry` 仍可只发送一次 `HELLO` + `INVOKE`，收到 `RESULT`/`ERROR` 后关闭；长驻 worker 复用连接和 `request_id` 做多路请求。`request_id` 由父进程单调分配，子进程不得主动发起调用（首版仅 parent-initiated）。

### 4.3 握手与 provider 引用

`HELLO` 携带：

```text
protocol_major/minor
capabilities bitmask:
  native_only, handle_pass, crc32, body_slicing, cancel, worker_reuse
limits { ... }
providers[provider_count]:
  provider_id[32]
  kind:
    0 EmbeddedSelf       // 子进程自身已附加的镜像/provider；校验 provider_id
    1 File               // path + artifact_sha256 + format(skim/native_provider)
    2 InheritedFd        // 启动参数继承的只读 fd/handle（POSIX fd / Windows HANDLE）
    3 Preloaded          // 已预加载 worker 槽位 provider_id
  code_abi / platform / runtime_profile_hash  // 供快速拒绝
  features: scalar_abi, types, ...
```

约束：

- provider 解析在加载任何调用数据之前完成；缺失/哈希不符/平台不符/helper table 版本不符立即 `ERROR`，不执行入口，不修改类型表。
- **provider artifact 的定位信息不是字节码负载**：它是已部署 native 代码或镜像的本地引用。首版支持：
  - parent 为 packed standalone：`EmbeddedSelf`（父子同一可执行镜像）；或 `InheritedFd` 传只读镜像文件描述符；
  - parent 为 `ski image run app.skim`：`File`（同一 `.skim` 路径 + 摘要）或 `InheritedFd`（由启动参数/宿主策略允许）；
  - worker pool：`Preloaded`，按 `provider_id` 匹配。
- 子进程启动参数新增 `--ipc-native-worker`（或 `--run-entry-native`）以及 provider 定位参数；该路径必须**先加载镜像/provider**，再进入握手循环。`standalone_main` 同样支持该入口，且不走源码 fallback。
- 若父进程是无 native provider 的纯解释脚本运行，不允许把函数/闭包发给子进程；直接报错，不发送 BytecodeIr。需要跨进程调用时先构建 native 镜像，或改用数据-only IPC。

### 4.4 值编码（Instance plane）

复用/升级现有 `std.entry.encode_value` 的定长标量和容器编码思想，但统一到一个带版本的信封内。Tag 示例：

```text
0x00 null
0x01 false / 0x02 true（或 bool + u8）
0x03 int64 LE（固定 8 字节，便于 native/JIT 读取）
0x04 float64 IEEE-754 LE
0x05 char u32
0x06 byte u8
0x07 string(meta_len, BLOB)
0x08 bytes(BLOB)
0x10 list(count, Value...)
0x11 dict(count, (Value,Value)...)
0x12 set(count, Value...)
0x13 deque(count, Value...)
0x14 heap: less FunctionRef/Value + nodes(rank,left,right,Value)
0x20 struct: type_ref, field_count, Value...
0x21 enum: type_ref, variant_index, field_count, Value...
0x30 FunctionRef: provider_index, code_id[16], capture_count, Value...
0x31 Namespace/ModuleRef: module_ref + fields(name, Value)...
0x32 HandleRef: handle_index u16
```

- `FunctionRef` 不携带函数名、BytecodeIr、默认参数或 pattern 元数据；这些全部由 provider manifest 的 `code_id` 记录提供。接收端按 manifest 校验 `capture_count`、upvalue 布局、默认/pattern 是否存在，再创建 manifest-backed `function_def`/closure。
- **类型描述**分为两类：
  1. `ProviderTypeRef { provider_index, type_id }`：方法和字段默认全部从 provider manifest 解析，线路只传 id。`type_id` 由类型形状、字段默认/方法 `code_id` 规范化计算；manifest 已收录且方法/字段默认不含运行时捕获值的类型自动使用该形式，动态类型或带捕获默认函数的类型回退 `InlineTypeDesc`。
  2. `InlineTypeDesc`：形状（kind/name/package/module/generic params/fields/variants/field flags/type constraints）+ `method_code_refs` + `field_default_refs`（均为 `CodeRef`）。用于运行时动态构造但方法来自 provider 的类型；不包含任何函数体。
- 类型约束（type constraint）有独立稳定的递归 tag 集，禁止传输指向运行时 C++ 对象的指针。字段 `has_default` / `implicit_default` / `type_omitted` 用 flags 位保存。
- 全局与模块绑定：

```text
GlobalBinding { module_scope: string, symbol: string, Value }
ModuleBinding {
  module_key: string, path: string, base: string,
  exports: dict<string, Value> // 导出值；其中的函数是 FunctionRef
}
```

  provider manifest 可声明静态依赖集合；接收端在绑定前检查入口闭包需要的模块/全局是否完整，拒绝覆盖未声明符号（或按兼容性策略忽略额外项）。首版保持现有快照语义：传输模块命名空间的导出值，不在子进程重新执行模块初始化。所有函数值在 `exports` 中仍只以 `FunctionRef` 表示。

- **Capability / handle 表**：
  - `InvokeMessage.handles` 保存 `HandleKind` 列表，`handle_names` 保存与 `Message.handles` 字典键一一对应的绑定名；帧内仍不出现任何裸指针或 fd 数字。`WireValue::Handle` 仅作为保留的 payload 引用 tag。
  - 实际 OS handle 由独立侧通道带外传递，主 SKNP 帧仍走 stdin/stdout：
    - POSIX：父进程创建 `socketpair(AF_UNIX, SOCK_STREAM)`，通过 `UV_INHERIT_FD` 把子端映射到 fd 3（环境变量 `SKI_IPC_HANDLE_FD=3`）。发送端写完 `INVOKE` 后用 `sendmsg` 发送 8 字节批次头（`u32 request_id`、`u32 count`）与 `SCM_RIGHTS` 控制数据；接收端 `recvmsg` 校验 request_id/数量并使用 `MSG_CMSG_CLOEXEC`/`FD_CLOEXEC`。
    - Windows：父进程创建唯一命名管道（`\\.\pipe\ski-ipc-...`），通过环境变量 `SKI_IPC_HANDLE_PIPE` 让子进程连接；父端 `ConnectNamedPipe` 后以 `OpenProcess(PROCESS_DUP_HANDLE)` 打开子进程。发送端用 `DuplicateHandle` 把每个句柄复制到子进程，再通过命名管道发送 8 字节批次头与子进程内的句柄值（只走带外通道，不进入 SKNP meta）；接收端校验并包装为 `capability`。发送失败时会通过 `DUPLICATE_CLOSE_SOURCE` 清理已复制到子进程的句柄。
    - 两种平台每批最多 64 个句柄；未协商 `handle_pass` 时拒绝带句柄的 `INVOKE`。
  - 句柄种类显式枚举：`stream`、`file`、`pipe`、`process`、`channel`、`mutex`、`shared_state`；当前可传递 `file`（`std.fs.open`）与 `pipe`（`std.process.spawn_command` 返回的 process pipe），以及转发已接收的 capability。POSIX 接收端按 kind 做 `fstat` 校验（`file` 要求普通文件，`pipe` 要求 FIFO/socket）；Windows 用 `GetHandleInformation` + `GetFileType` 校验（`file` 要求 `FILE_TYPE_DISK`，`pipe` 要求 `FILE_TYPE_PIPE`）。标准流与进程内 thread endpoint/mutex 句柄不能跨进程，返回 `handle_unsupported`。

### 4.5 调用与错误语义

`INVOKE` meta 大致：

```text
INVOKE {
  entry: CodeRef { provider_index, code_id[16] }
  argc: u32
  args: [Value...]
  type_table: [TypeDesc...]       // 仅本请求使用，索引从 0 开始
  globals: [GlobalBinding...]
  modules: [ModuleBinding...]
  handles: HandleKind[...]        // 实际句柄在传输层侧通道
  handle_names: string[...]       // 对应 Message.handles 的键名，与 handles 等长
  options: { timeout_ms?, budget_ms? }
}
```

`handle_names` 仅在 `handles` 非空时编码；空句柄表的编码保持零句柄形态。接收端把收到的 fd 包装成 `capability` userdata：支持 `std.io.read/write/read_all/write_all/close/eof/seek/tell` 流接口，只读字段 `kind`（kind 名）和 `closed`（bool），并在 GC/`freeval` 时关闭描述符；不允许脚本读取裸 fd 整数。

- 两阶段处理：
  1. 解析 + 校验 provider/code_id/闭包布局/类型/全局/模块/句柄；
  2. 在临时作用域注册类型（可回滚）并绑定模块/全局，创建函数对象，调用 native entry（boxed 或 scalar ABI）；
  3. 序列化返回值 / `ok` envelope 为 `RESULT`。
- 脚本运行时错误仍转换为现有 `ok` / `error` envelope 语义；协议解析错误、provider 缺失、类型冲突、预算超限为独立 `ERROR` 帧，带 `Diagnostic`：
  - 稳定错误码枚举（`native_code_missing`、`provider_mismatch`、`provider_platform_mismatch`、`invalid_frame`、`budget_exceeded`、`type_conflict`、`handle_unsupported`、`runtime_error`、`canceled` 等）；
  - `message`、源文件/行列（若 provider manifest 带 sources/line map）、调用栈函数名列表；
  - 不返回可反序列化的错误字节码。
- 取消/预算：`CANCEL` 按 `request_id` 设定该请求独立的协作取消 token（不污染其他在途请求或进程级中断）；VM 每 1024 条指令、AST 循环、JIT poll、AOT 循环回边 `gc_safepoint` 以及阻塞 I/O/sleep 都检查该 token 并沿现有错误/清理路径展开，取消请求返回 `ERROR` 且错误码为 `canceled`。长驻 worker 为每个 `INVOKE` 启动独立执行线程，主循环继续处理 `PING`、`CANCEL`、后续 `INVOKE` 与 `DRAIN`；响应通过互斥协议流写回，父端按 `request_id` 多路复用并缓存乱序结果。

## 5. 与运行时/AOT 的集成

### 5.1 构建期（`ski image build --level=native` / provider 生成）

1. 在 lowering 完成/定稿后为所有可调用代码单元分配 `code_id`，收集其默认/pattern/类型方法/字段默认的依赖，写入 provider manifest。
2. 生成 native provider entry table v3，导出 code_id → entry / scalar_abi / 调用元数据，以及 type_id → 类型/方法/默认 code refs。
3. 在镜像头增加 `native_manifest` section（摘要/版本/provider_id/元数据），与现有 `native_provider` 一起加载；`application_image` 只保留 manifest 供 IPC 解析，不要求 IPC 解析器访问 BytecodeIr。
4. 发布 `provider_id` 与 `artifact_sha256`；镜像格式版本递增并更新 `bytecode_ir_codec`/image fingerprint 规则。
5. 构建期校验：镜像中任何可能被 `entry.encode`/`spawn_function` 引用的函数、默认参数、pattern、方法都必须有 `code_id`；不允许 lowering 失败的函数进入可传输集合。

### 5.2 运行期

- `native_provider` 增加 v4 manifest 加载、`find_code(provider_id, code_id)`、`find_type(type_id)` / `find_type_at(provider_index, type_id)` 与 type/method manifest 注册；加载时校验 type_id、重复类型以及方法/字段默认 `code_id` 的 metadata 与 entry。`try_native_call` / `execute_native_proto` 对 manifest-backed 函数直接按 `code_id` 绑定，不再先 `ski_vm_cached_function_body` 取 BytecodeIr。
- `function_def` / `function_code` 增加 native 身份（provider_id + code_id + manifest entry）：
  - 从 manifest 创建的函数拥有参数/默认/pattern/闭包布局元数据，但不拥有字节码；
  - 调用、默认参数、pattern matcher、类型方法、`inout`、错误位置全部走 native 入口与共享 helper；
  - 完整 `ski` 中若函数来自未编译源码，可继续使用现有本地 VM/JIT 路径；但一旦要跨进程编码，必须已有 native 身份，否则报错。
- 子进程 bootstrap：
  1. 解析 `--ipc-native-worker`/`--run-entry-native` 和 provider locator；
  2. 加载并验证 provider/image、安装 provider、注册 builtin/std；
  3. 进入 `HELLO/HELLO_ACK`；
  4. 对每个 `INVOKE` 走两阶段校验与调用；
  5. 退出时按现有 ownership/GC/fiber/task shutdown 顺序清理。
- `ski_native_runtime` 不应再链接跨进程 BytecodeIr 序列化/反序列化实现。建议拆分 `thread_transfer_serialize.cpp`：
  - 数据值 codec 抽为共享 `ipc_value_codec`；
  - 跨进程协议由新 `ipc_native_protocol` 实现；
  - `write_proto/read_proto` 仅保留给内部线程/工具/迁移兼容，不参与新协议，并从 native runtime 的链接闭包移除（以 `nm`/符号审计验证）。
- `std.ipc`：为长驻流增加 `Protocol.Native`（或 `native` body 封装）；`Jsonl`/`Hybrid` 继续服务纯数据/HTTP 风格 RPC。native provider 路径下 `std.process.run_entry/spawn_entry/run_function/spawn_function` 使用 SKNP Native Entry Protocol；`std.entry.encode` 生成 native entry descriptor（无字节码）。无 native provider 时使用 SKPR Bytecode Entry Transport；其 v1/v2 请求不会混入 SKNP 帧流。
- 迁移策略与兼容性：
  - `SKNP` major=1 是唯一跨进程入口格式；不做自动降到字节码协议；如果两端版本/能力不匹配，报错并要求同时升级运行时/镜像。
  - `std.entry.encode`/`--run-entry` 是 SKPR Bytecode Entry Transport 的正式 bytecode 入口，必须在 `--level=bytecode` 镜像、`ski_bytecode_runtime` 与默认开发 CLI 中长期可用；它不参与 `ski_native_runtime`。后续只清理过渡期重复胶水和旧命名，不删除 bytecode 功能。
  - 纯解释脚本开发场景的跨进程函数调用改为：`ski image build --level=native` 后运行/传递镜像，或使用数据-only IPC；不再暗中传 BytecodeIr。
  - 版本递增点：`image` 格式、`kSkiAotEntryTableVersion`、`kSkiAotHelpersVersion`（若新增 helper）、`ipc` 协议版本、`thread-transfer` 相关 codec 版本；任何布局变更必须覆盖对应 round-trip/fuzz/镜像测试。

## 6. 安全与预算

- **代码信任边界**：线路只带 provider 引用和 code_id；加载 provider 前必须验证 `provider_id`、目标平台/ABI、`artifact_sha256`（若为文件/fd）。是否允许加载外部路径 provider 由宿主策略决定（默认仅允许 `EmbeddedSelf`、同一镜像 fd 或已预加载 provider；文件路径需 opt-in）。
- **解析安全**：所有长度/计数先于分配校验；溢出检查；递归深度、值数量、闭包捕获、类型/字段/变体、模块/全局、provider 数分别限额；拒绝循环引用/非法的引用索引；CRC/摘要校验失败直接断开。
- **执行安全**：native entry 只按 manifest code_id 绑定，拒绝任意 symbol 名/地址；函数签名、闭包捕获数量、类型兼容性在调用前检查；类型注册采用临时作用域回滚，失败不污染全局类型表。
- **能力句柄**：句柄传递必须经 OS 机制并校验 kind；没有 capability 支持时拒绝，不退化为裸指针/整数 fd。
- **资源**：沿用 `SKI_EXEC_BUDGET_MS` / 中断检查 / fiber 栈 / GC stress 等机制；协议层单帧受 `Limits` 的 meta/body/values/handles/types/globals/modules/captures 上限约束。worker 进程另支持累计预算环境变量：`SKI_IPC_WORKER_MAX_REQUESTS`、`SKI_IPC_WORKER_MAX_INPUT_BYTES`、`SKI_IPC_WORKER_MAX_OUTPUT_BYTES`、`SKI_IPC_WORKER_MAX_HANDLES`（正整数值，未设置或 0 表示不限制）。累计请求数/输入帧字节/接收句柄数在调度前检查，结果帧输出字节在写出前检查；超限返回 `ERROR(BudgetExceeded)`，父端脚本侧映射为 `{ok:false, error: budget_exceeded}`。

## 7. 验收与测试计划

1. **协议编解码单测/fuzz**：magic/版本/flags、截断、超限、尾随字节、CRC 错误、恶意 count/offset、嵌套深度、无效 code_id/type/handle；已新增 `fuzz/fuzz_sknp.cpp`（编译目标 `fuzz_sknp`，启用 `SKI_BUILD_FUZZERS` 时构建），覆盖 SKNP 帧及 HELLO/HELLO_ACK/INVOKE/RESULT/ERROR/EntryDescriptor 解码器；`fuzz/fuzz_thread_transfer.cpp` 继续覆盖 STTH/Message 旧路径。
2. **Native AOT 跨进程烟测**：`ski image build --level=native` 构建含闭包、默认参数、pattern、类型方法和字段默认、全局/模块依赖的程序；`std.process.run_entry` / `spawn_entry` / `run_function` / `spawn_function` 在 `ski_native_runtime` 子进程通过；断言子进程 `PROTO`/字节码解码符号未命中，且不存在 VM fallback。
3. **拒绝路径**：父进程无 provider、子进程缺对应 code_id、`provider_id`/`artifact_sha256`/平台/helper version 不匹配、类型方法缺失、捕获布局不匹配、handle 不支持——全部稳定报错且不执行任何代码。
4. **语义差分**：VM/JIT/AOT 在测试矩阵中比较输出、错误类型/行列/调用栈、闭包捕获、默认参数求值顺序、pattern 失败诊断、类型方法/默认值、模块/全局快照、GC 压力、overflows/NaN/byte/char/float 边界。
5. **线路审计**：抓取成功的 `SKNP` 帧，验证其中不含 `STTH`/BytecodeIr/`SKPR` 字节码段（这些属于 SKPR Bytecode Entry Transport）；`nm`/CI 检查 `ski_native_runtime` 不包含新协议不需要的 BytecodeIr 序列化路径。
6. **性能/体积门禁**：记录 `entry` 帧大小、子进程首次调用/重复调用延迟、RSS；与当前 v2 对比（目标：小闭包帧显著缩小，子进程不再产生 BytecodeIr 反序列化/编译开销；无 provider 时早失败）。
7. **多请求与句柄**（如有）：长驻 worker 的 `request_id` 复用、`CANCEL`/`DRAIN`/`SHUTDOWN`、POSIX fd 传递、Windows handle 传递负向用例。

## 8. 分阶段落地建议

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| **N0 契约与 manifest** | 定义 `code_id`、`provider_id`、manifest v1、entry table v3；AOT lowering/镜像生成 manifest；runtime 增加 native 身份侧表 | AOT 镜像包含 manifest；已有 VM/JIT/AOT 测试不回退 | **已完成基础**：entry table v3 携带 128-bit `code_id`，provider 导出并校验 `ski_aot_manifest`（`SKAM` v4），`provider_id` 由 manifest 计算，`native_provider` 提供 `manifest()` / `provider_id()` / `find_code()` / `find_metadata()` / `find_type()` / `find_type_at()`；manifest 内嵌 metadata-only BytecodeIr 图、defaults/pattern 布局、upvalue slot 与完整 type/method/default 类型表 |
| **N1 协议 codec** | `SKNP` 帧、值/类型/FunctionRef/CodeRef codec、限制与两阶段校验；不接入公开 API | 单测 + fuzz 通过；解码器不依赖 BytecodeIr | **已完成基础**：`ipc_native_protocol.{h,cpp}` 实现帧/CRC/预算、HELLO/INVOKE/RESULT/ERROR/ENTRY、WireValue（含 Error/Result）/TypeDesc/FunctionRef/ProviderRef，INVOKE 携带入口 closure 布局，RESULT 携带结果类型表，由 `ipc_native_protocol_test` 覆盖 |
| **N2 Native 子进程入口** | `--ipc-native-worker` 先加载 provider，再握手；`ski_native_runtime` 可处理 manifest-backed function | 子进程只靠 provider 执行简单入口/closures；无 BytecodeIr/VM fallback | **已完成基础**：native-image 跨进程使用 SKNP HELLO/HELLO_ACK/INVOKE/RESULT/ERROR 帧流，消息 payload 与结果 types 走 WireValue/TypeDesc；worker 循环支持多请求、PING/PONG、DRAIN、SHUTDOWN；`ski image run` 与 `ski_native_runtime` 宿主均可启动 `--ipc-native-worker` |
| **N3 跨进程 API 切换** | `std.process.*_entry`/`*_function`、`std.entry.encode`、`std.thread.spawn_entry` 默认走新协议；补齐默认/pattern/方法/类型/全局/模块 | 跨进程全套语义测试、native strict scan、旧协议拒绝测试通过 |
| **N4 清理与增强** | 从 native runtime 移除跨进程 BytecodeIr codec 依赖；`std.ipc Protocol.Native`、长驻 worker/多路复用、句柄带外传递、旧路径移除 | 符号/包体审计、文档更新、基准门禁通过 |

## 9. 实施进度

- **已完成（2026-12-25）**
  - **Native-image 入口路径（N2/N3 部分）**：
    - `thread_transfer_serialize.cpp` 新增 `ski_vm_serialize_thread_payload_native` / `ski_vm_deserialize_thread_payload_native`：在 active native provider 存在时，`std.entry.encode` 输出 `SKNP EntryDescriptor`（FunctionRef + captures/globals/modules/TypeDesc，无 BytecodeIr）；接收端按 `provider_id` 加载/校验 File 或 EmbeddedSelf provider，直接从 provider manifest 的 metadata-only BytecodeIr/默认参数/pattern/upvalue 布局解析 `code_id`，不再解码本地镜像 BytecodeIr 来建立代码索引。
    - `aot_lower.cpp` 生成 `SKAM` v4 manifest：每个代码身份携带 metadata-only BytecodeIr 图（常量、调用/索引/模式/声明侧表等）、默认参数 code_id、pattern ir code_id/roots 与 upvalue slots，并新增 `types[type_id]` 表（struct/enum 完整形状、字段默认 code_id、方法 code_id）；`native_provider` 加载时校验 type_id 与所有默认/方法 code 引用，重建带 `native_code_id` 的元数据 BytecodeIr，AOT 调用/默认参数/pattern/嵌套闭包直接按 `code_id` 分派。
    - `thread_spawn.cpp` 自动识别 `SKNP` 入口 blob；`std.process.run_entry` / `spawn_entry` / `run_function` 及 `std.thread.spawn_entry` 在 native provider 镜像下走无字节码路径；worker 线程传播 active provider/image 环境。
    - `main.cpp` / `standalone_main.cpp` 记录 active image path；standalone native runtime 增加 `--run-entry` worker 分支，可处理 packed 镜像或按描述符加载 File provider。
    - 协议 `FunctionRef` 携带 upvalue 名称布局；接收端按本地镜像提供 defaults/pattern/method 元数据并用 wire upvalue 布局重建函数，AOT `LoadName`/`load_global` 支持 captured upvalue 回退；修复镜像模块私有 helper/变量跨进程快照、pattern 参数与 `&self` 方法传输。
    - `thread_spawn.cpp` 增加 `--ipc-native-worker` 循环；`process_spawn.cpp` 对 native entry 使用 HELLO/HELLO_ACK/INVOKE/RESULT/ERROR 纯 SKNP 帧流，消息与结果使用 `WireValue`/`TypeDesc`；`main.cpp` / `standalone_main.cpp` 支持 packed 与 File provider 两种 worker 启动。
    - **父端常驻 worker API**：`std.process.spawn_worker` 建立 HELLO 握手并保留连接；`worker_call` 复用同一 worker、递增 `request_id` 并读取 RESULT/ERROR；`worker_ping` 走 PING/PONG；`worker_shutdown` 走 SHUTDOWN/SHUTDOWN_ACK 并回收进程。
    - **Worker 协议通道隔离**：`--ipc-native-worker` 启动时复制原 stdin/stdout 作为私有协议流，再将 stdin 重定向到空设备、stdout 重定向到 stderr；脚本 `std.console`/标准输出不再污染 SKNP 协议帧。
    - **SKPR Bytecode Entry Transport 兼容模式**：`SKI_IPC_NATIVE_ONLY=1` / `SKI_IPC_STRICT_NATIVE=1` / `SKI_IPC_BYTECODE_FALLBACK=0` 禁用 SKPR 兼容路径，`std.entry.encode` 与 SKPR entry blob 返回 `ipc.native_code_unavailable`；`ski_native_runtime` / `SKI_NATIVE_AOT_RUNTIME` 始终禁用该路径。`ski_bytecode_runtime`（`SKI_NO_SOURCE_FALLBACK` 仅裁剪源码解析前端）重新编译并启用 SKPR 路径，使 `--level=bytecode` 镜像的 `run_entry` / `spawn_entry` / `run_function` / `spawn_function` / `thread.spawn_entry` 也能正常工作；默认 CLI 开发模式同样保留 SKPR 路径用于迁移测试。`tests/native_ipc.py` 增加 bytecode 镜像 + `ski_bytecode_runtime --image` 的兼容回归与严格模式拒绝用例。
    - **Provider 策略**：`ProviderRef` 增加 runtime ABI、helper table 版本与平台字段，父端自动填写 image 文件的 `artifact_sha256`；子端强制要求并校验哈希/profile。`SKI_IPC_ALLOW_FILE_PROVIDERS=0` 可禁用外部文件 provider，`SKI_IPC_ALLOWED_PROVIDER_PATHS` 提供路径白名单。
    - **多 provider bundle**：`native_provider` 支持有序组件集合，`NativeProviderSession` 按 HELLO/EntryDescriptor 的 provider 顺序加载多个 File/EmbeddedSelf provider；`CodeRef.provider_index` 严格绑定对应组件，代码/metadata 解析按 provider index 隔离；直接 worker 测试覆盖 provider_index=1 路径。
    - **多路复用与真实 CANCEL**：常驻 worker 每个 `INVOKE` 在独立线程执行，协议输出加锁；主循环在请求执行期间仍处理 `PING`、`CANCEL`、后续 `INVOKE` 与 `DRAIN`。每请求独立 `exec_cancel_token` 接入 VM/AST/JIT/AOT `gc_safepoint` 及阻塞 I/O/sleep 检查；取消返回 `ERROR(canceled)`，VM 侧同时映射为 `{ok:false,error:canceled}`。父端新增 `worker_submit` / `worker_result` / `worker_cancel` / `worker_drain`，`worker_call` 保持阻塞便捷语义；`worker_result` 按 `request_id` 取帧并缓存乱序响应。
    - **AOT safepoint helper 升级**：`gc_safepoint` 返回取消/预算状态，生成代码在循环回边分支到现有失败/清理路径；`kSkiAotHelpersVersion` 升至 68，随后 P1 raw-name helpers 升至 69（见 `frontend-performance-plan.md`）。
    - **Capability 句柄带外传递（POSIX + Windows）**：native worker 增加私有句柄侧通道（POSIX 为继承 fd 3 的 Unix socketpair，Windows 为命名管道 + `DuplicateHandle` 到子进程）；`INVOKE` 携带句柄 kind/绑定名，父端把 `std.fs.open` 文件与 `std.process.spawn_command` 管道描述符带外传给子进程，接收端构造 `capability` stream userdata，按 kind 校验并在关闭/释放时释放内核句柄。`HELLO_ACK` 仅在侧通道可用时协商 `handle_pass`；未协商或传输不支持时返回 `handle_unsupported`。`tests/native_ipc.py` 覆盖一次性 `run_entry` 与常驻 `worker_call` 文件句柄传递、`kind`/关闭语义、非 OS 句柄拒绝以及直连 worker 未协商拒绝。
    - **Worker 累计预算审计**：worker 增加请求数/输入字节/输出字节/句柄累计预算环境变量，超限返回 `BudgetExceeded`；父端把 `canceled` 与 `budget_exceeded` 协议错误映射为结构化结果，`tests/native_ipc.py` 直连 worker 回归覆盖请求数与输出字节预算。
    - **SKNP fuzz 入口**：新增 `fuzz/fuzz_sknp.cpp` 与 CMake 目标 `fuzz_sknp`，同一输入依次喂给 SKNP 帧与所有消息解码器。
    - **Native runtime 裁剪**：`SKI_NATIVE_AOT_RUNTIME` 构建中编译掉 SKPR/STTH bytecode entry 编解码与 statement cache BytecodeIr 写入，保留 native manifest/metadata 路径；SKPR/STTH serializer 不进入 native runtime。
    - `tests/native_ipc.py` 覆盖 `std.entry.encode` 字节格式（`SKNP`、frame type 12、无 `STTH`）、闭包/default/global/type-method/enum/pattern/`&self`/模块私有依赖/错误结果场景、`run_entry`/`spawn_entry`/`run_function`/`spawn_function`/`thread.spawn_entry`，以及 `ski image run` 与 `ski_native_runtime --image` 两条宿主路径。
  - `src/interpreter/ipc_native_protocol.{h,cpp}`：`SKNP` 帧头/CRC、限制预算、`HELLO/HELLO_ACK/INVOKE/RESULT/ERROR/ENTRY/Data`、`WireValue`（含 FunctionRef/Namespace/Handle/Struct/Enum/容器）、`TypeDesc`（含方法/字段默认代码引用）和条目描述符编解码。
  - **`std.ipc Protocol.Native`**：新增 `std.ipc.Protocol.Native`、`max_frame_bytes` 与 `_ipc_shared` 原生帧辅助入口；`write_frame/read_frame/Channel` 使用 SKNP `Data` 帧（32 字节头、CRC32、二进制 meta + 原始 body、无换行），同时保留 `Jsonl`/`Hybrid` 作为既有数据帧模式。
  - `src/interpreter/aot_provider.h` / `aot_lower.cpp` / `native_provider.{h,cpp}`：`ski_aot_entry_table` 升至 v3，每个 native entry 带 128-bit `code_id`；provider 导出 `ski_aot_manifest`（`SKAM` v4：额外包含 metadata-only BytecodeIr 元数据、function defaults/pattern/upvalue 布局、cached upvalue/global 使用表与 `types[]` 类型/方法/字段默认 code_id 表），`provider_id` 由规范化 manifest 计算并校验与 entry table 一致；`native_provider` 提供 `manifest()` / `provider_id()` / `find_code()` / `find_metadata()` / `find_type()` / `find_type_at()`。
  - **`code_id` 规范化语义描述增强与缓存**：新增 `proto_semantic_descriptor()` 版本化二进制描述与 `ProtoLayout`（upvalue slots、参数字段默认 thunk `code_id`、pattern ir/roots）；`code_id_from_proto(ir, layout)` 基于该描述生成 SHA-256 128-bit 身份，`proto_fingerprint()` 使用同一描述的 64-bit 稳定指纹。Function-code 拥有的 BytecodeIr 在 AOT builder、manifest metadata、类型默认/方法和运行时 `thread_transfer_function` 路径统一携带布局身份；嵌套闭包 body/layout、pattern literal 表达式、defer/package 图内容均递归纳入，源码位置/缓存/派生标志与未使用软 upvalue 不参与身份。已定稿 `BytecodeIr` 缓存 fingerprint/code_id（拷贝/移动自动清空），`function_code` 缓存 `ProtoLayout`/`code_id` 并在 default/pattern/VM cache 变化时失效；AOT builder 另维护 `function_code* -> ProtoLayout/CodeId` 表避免重复递归。SKNP `WireValue` 增加共享节点/反向引用编码，捕获和消息 DAG 在线路上保持线性规模。`aot_probe_test`、`native_ipc_test`（含同名同体仅默认参数不同的闭包回归）与 `ipc_native_protocol` 单测覆盖稳定性、布局敏感性、缓存与跨进程执行。
  - **ProviderTypeRef manifest 收尾**：新增 `type_id_from_desc()` 规范化类型身份（覆盖类型形状、方法/字段默认 code_id，不覆盖 provider index/captures）；native 编码在 manifest 命中且无捕获函数时输出 `ProviderTypeRef`，动态类型回退 `InlineTypeDesc`；接收端从 provider manifest 解析类型形状、方法/字段默认可执行函数并注册类型，缺失类型、type_id 冲突、provider 不匹配和 `ProviderTypeRef` 字段不一致返回明确错误。`tests/native_ipc.py` 断言 native entry 类型均以 `ProviderTypeRef` 传输，覆盖字段默认函数、类型方法、返回 struct 结果、多 provider 类型解析、缺失类型与 type 冲突拒绝；`tests/test_ipc_native_protocol.cpp` 覆盖 type_id 稳定性与敏感性。同时修复 worker 请求线程退出时释放 VM cache 以及 provider 元数据 BytecodeIr 跨线程保留，保证复用 worker 连续返回/构造带默认值类型的稳定性。
  - **镜像原生执行路径**：image 格式 v9 为 entry/internal module 保存 `native_code_id`；`SKI_NATIVE_AOT_RUNTIME` 的 `standalone_main` 与 `package_eval` 直接按 code_id 从 provider manifest 取 metadata BytecodeIr 并进入 native entry，不再解码镜像 BytecodeIr；`thread_transfer_serialize.cpp` 在 `SKI_NATIVE_AOT_RUNTIME` 下编译掉 legacy `write_proto/read_proto` 与 `ski_vm_decode_proto_payload`。
  - **Native IPC 性能 / 体积基线工具**：新增 `tools/bench_native_ipc.py`，构建小闭包 native 镜像并直连 `--ipc-native-worker` 采集 `entry_bytes`、`image_bytes`、`aot_build_ms`、`worker_start_ms`、`first_call_ms`、`repeat_p50_ms`、`repeat_p95_ms`、`worker_rss_mb`；校验 entry 为 SKNP EntryDescriptor 且不含 `STTH`/`SKPR` 字节码负载；支持 `--write-baseline` / `--baseline` / `--max-regression` 机器本地相对门禁，并注册 `native_ipc_bench_test`（label `bench`）。当前本机 Linux x86-64 Release 基线：`entry_bytes=298`、`image_bytes=71085`、`aot_build_ms≈135`、`worker_start_ms≈6.8`、`first_call_ms≈8.2`、`repeat_p50_ms≈0.82`、`repeat_p95_ms≈0.99`、`worker_rss_mb≈23.7`（`--samples 3 --iterations 30`；固定机器重新采集）。
  - `tests/test_ipc_native_protocol.cpp`、`tests/test_aot_probe.cpp`：协议 round-trip/预算/拒绝测试与 provider code id 校验；`aot_probe_test`、`bytecode_ir_codec_test`、`ipc_native_protocol_test`、`native_strict_scan_test` 通过。
- **下一步（尚未实现）**
  - N2 收尾：`ProviderTypeRef`、完整类型/方法 metadata 与 `code_id` 规范化语义描述（调用/闭包/default/pattern 布局）已完成；后续仅保留跨平台验证与性能门禁等非功能性收尾。
  - N3 收尾：保持 SKPR Bytecode Entry Transport 对 `--level=bytecode` 镜像与 `ski_bytecode_runtime` 长期可用；native provider 模式默认走 SKNP；严格开关只用于显式拒绝，不作为删除 bytecode 功能的前置步骤。
  - N4：native runtime 镜像 entry/module BytecodeIr 解码已切换为 manifest code_id metadata（跨进程 SKPR/STTH serializer 与 `ski_vm_decode_proto_payload` 已从 native runtime 符号中移除）；worker 私有协议通道已与脚本 stdio 分离；多 provider bundle、并发在途请求、`CANCEL` 执行语义、父端多路复用 API、POSIX/Windows capability 句柄带外传递与 ProviderTypeRef 类型 manifest 已落地；bytecode runtime 已恢复 SKPR Bytecode Entry Transport 并长期支持 bytecode 模式；已通过 `tools/bench_native_ipc.py` 建立 SKNP entry 大小 / worker 首调与重复调用延迟 / RSS 基线并接入 `native_ipc_bench_test`；固定机器 / Windows 实机复测与长期门禁继续跟踪，只清理重复兼容代码，不移除 bytecode 传输功能。

## 10. 关键决策摘要

- **线路只传数据与引用**：`CodeRef = provider_index + code_id[16]`；禁止 BytecodeIr/IR/源码出现在跨进程帧中。
- **AOT 构建期分配身份**：`code_id` 由构建期 manifest 提供，运行期不再依赖从 BytecodeIr 计算 `proto_fingerprint`。
- **Provider 本地解析**：子进程必须预先加载或通过受控 locator 加载匹配的 native provider；无法解析时立即失败，不降级到字节码/VM。
- **调用元数据在 manifest**：闭包布局、默认参数、pattern、类型方法、字段默认全部由 manifest 描述，线路只引用 code_id。
- **一次性和长驻统一**：同一 `SKNP` 帧与 `INVOKE/RESULT/ERROR` 语义，支持 `request_id` 和传输层句柄；`SKPR Bytecode Entry Transport` 与 SKNP 帧流不混用。
