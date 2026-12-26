# Ski AOT 计划

| 项 | 内容 |
| --- | --- |
| 状态 | 已启用：A0 字节码缓存起步 |
| 关联 | [`roadmap.md`](roadmap.md)、[`bytecode.md`](bytecode.md)、[`architecture.md`](architecture.md) |
| 定位 | roadmap 已决定启用 AOT / 字节码缓存。本文是执行方案与验收标准，按 P0 → P1 → P2 顺序推进 |

## 1. 目标与非目标

### 1.1 目标

- 缩短冷启动：跳过用户模块的 lex / parse / typecheck / 字节码编译。
- 支持离线分发：不携带源码、不依赖模块缓存，也能运行。
- 支持单文件部署：生成「不需要专门系统环境、装好即可运行」的可执行文件。
- 保持语义不变：VM 是参考执行器，AST / VM / 缓存路径的差分测试是验收门槛。

### 1.2 非目标

- 不冻结字节码 ABI；任何版本不匹配都直接失效重编。
- 初期不预编译 stdlib（roadmap 当前决策；见 11 节关于 ROI 的说明）。
- 不做 moving / compacting GC，不改变现有引用计数 + 环收集模型。
- 不重启 JIT 优化，不做 OSR / deopt。
- 不做跨架构**字节码缓存**共享；`.skim` 应用镜像本身是平台无关的（见 D7）。
- 不做自举前端。
- 不在没有数据支撑时推进原生机器码 AOT。

## 2. 分层：AOT 编译成什么

AOT 指「提前编译」，不是「编译成机器码」。按产物分级（A2 仅作为运行时内部优化）：

| 级别 | 产物 | 省掉什么 | 仍依赖 |
| --- | --- | --- | --- |
| A0 字节码缓存 | 版本化 BytecodeIr 字节流 | lex / parse / typecheck / 编译 | VM |
| A1 应用镜像 | 全部模块 BytecodeIr + 包表 + 源映射 | 模块发现、读取、编译 | VM |
| A2 原生代码缓存（仅运行时内部优化） | JIT 机器码 + 重定位表 | 需要原生能力时直接走 A3 | VM + runtime |
| A3 原生 AOT | 目标文件 / 可执行文件 | VM 分派 | runtime |

**推荐路线：A0 + A1，机器码继续交给运行时 JIT。** 理由：

1. 动态语言的优化依赖运行时类型反馈，离线编译拿不到这些信息；JIT 在热代码上有严格更好的信息。
2. JIT 生成代码已烘焙绝对地址（见 `src/jit/jit.cpp` 中的 `mov r11, imm(address)`），A2 需要先做 GOT / 位置无关重构；实测 JIT 编译占比低（`compile_ms` 指标），因此 A2 不推进，需要原生能力时直接走 A3。
3. BytecodeIr 缓存是任何后续原生 AOT 的输入基础，先做不会挡路；反过来则会被 JIT 现状拖住。
4. 无 JIT 平台（如未开 JIT 的构建）仍能靠 A0 缩短启动，靠 VM 保证正确性。

## 3. 现状约束

- 语义重心在运行时：值语义 + COW、引用计数 + 环收集器、`ref` / `weak`、upvalue cell、handler / defer、generator / fiber、渐进类型。任何 AOT 都不能绕过 `value_t` 运行时。
- `BytecodeIr` 不是纯数据：常量池含 `value_t`、`type_constraint`、`function_code`，还有可变的内联缓存（`name_ic` / `member_ic` / `index_read_ic` / `call_method_ic`），见 `src/interpreter/bytecode.h`。
- 已有 BytecodeIr 编解码：`src/interpreter/thread_transfer_serialize.cpp`（`write_proto` / `read_proto`），服务于线程入口传输与 `std.entry.encode`。它拒绝带嵌套 package 的 BytecodeIr，也不序列化可变 IC。
- 已有校验器：`bc::verify()`（`src/interpreter/verifier.cpp`）校验 opcode、跳转、栈深、各类索引与 BytecodeIr 图环。
- 已有产物校验先例：`src/interpreter/native_artifact.cpp` 用 `artifact.meta` 记录 source hash、编译器版本、构建命令 hash、产物 hash，并在加载时校验。
- 已有缓存与锁设施：`file_lock`、`modfile::cache_path`、`modfile::dirhash`、`modfile::native_build_dir`。
- JIT 无法直接复用为 AOT：生成代码烘焙绝对地址与进程内指针，asmjit 也不是目标文件生成器。
- 架构分层：内部 ABI 是 C++（`value_t*`、`std::vector`），与源码版本强绑定；外部 ABI 才是稳定 C handle（`docs/architecture.md` 第 3 节）。
- 架构支持：x86-64 与 AArch64 都是正式目标；JIT 代码生成两者都有（`jit.cpp` 的 AArch64 分支），CMake 对两者都允许 JIT。NEON 张量内核已存在（`tensor_simd.cpp`）。
- arm64 验证：macOS 默认 JIT 构建 CI（`macos-latest`，Apple Silicon）覆盖完整功能套件以及 AArch64 JIT smoke / differential 测试；但没有 Linux aarch64 任务（ELF、glibc/musl、libuv、打包路径都未被覆盖）。

## 4. 总体决策

- **D1**：AOT 首先编译成 BytecodeIr，而不是机器码。
- **D2**：缓存永远是纯优化。未命中、损坏、版本不符都静默回退源码编译，不报错、不改变语义。
- **D3**：缓存 key 使用依赖闭包 hash，而不是单文件 hash。模块的编译结果受导入模块的导出类型影响。
- **D4**：`RuntimeProfile` 精确匹配（build id / ABI hash），不做跨版本兼容，不做 semver 范围。
- **D5**：运行时可以作为独立部署单元，但不是稳定 ABI 的共享库；优先自包含可执行文件。
- **D6**：「0 依赖」定义为不需要 Ski 专用环境（无运行时安装、无 stdlib 目录、无模块缓存、无环境变量）。libc 等系统基线允许；可选完全静态 musl。
- **D7**：`.skibc` 字节码缓存按平台（arch / OS / ABI / 编译器）隔离，不跨架构共享；`.skim` 应用镜像只校验可移植字段（格式、BytecodeIr ABI 版本、std 内容指纹），因此可在任意平台生成并运行。
- **D8**：JIT 是运行时的能力位，不是独立发布的依赖；A2 若实现只作为运行时内部优化，不增加打包级别；原生能力走 A3（仅 standalone）。
- **D9**：v1 standalone 携带完整前端；运行时裁剪（7.6）是后续目标，不阻塞 A0/A1。

## 5. A0：字节码缓存

### 5.1 产物位置

- 每模块一个文件：
  `~/.cache/ski/bc/<module path>/<version>/<key>.skibc`
- 复用 `modfile::cache_path` 的目录约定；`ski mod clean` 一并清理。
- 单文件脚本（无 path@version）不缓存。
- 写入使用 `temp + rename`，并复用 module lock 防止并发写坏。

### 5.2 文件格式

```text
magic        "SKIBC\0"
u16          format_version      // 布局变化即 +1，不存在向下兼容
u16          header_size
u32          flags               // 未知位必须拒绝
u32          runtime_abi_hash    // build id、指针宽度、字节序、value_t 布局版本
u32          bytecode_ir_codec_version
u32          typecheck_mode      // off / loose / warn / strict
u64          build_id
hash32       dep_closure_hash
hash32       std_hash
hash32       compiler_hash
string       platform_key        // 例如 linux-x86_64-gcc，参照 modfile.cpp
u32          section_count
[section table: id, offset, size]
sections:    strings / types / constants / irs / package table / source map
trailer      SHA-256(header..sections)
```

- 所有 count 与长度受限（沿用 `kMaxCount` / `kMaxString` 模式），section 边界校验。
- 文件被视为**不可信输入**：先校验、再反序列化、再跑 `bc::verify()`。
- 不写迁移逻辑；任何不匹配直接丢弃。

### 5.3 key 与失效条件

`key = SHA-256(format_version, build_id, runtime_abi_hash, bytecode_ir_codec_version, typecheck_mode, dep_closure_hash, std_hash, platform_key)`

任一变化即 miss：

- 运行时构建变化（含 feature profile：builtin 表、`value_t` 布局、`SKI_ENABLE_*` 特性位）；
- 依赖闭包变化（被导入模块的源码、导出声明）；
- 内嵌 std 指纹变化（`cmake/std_fingerprint.cmake` 对 `lib/std/**/*.ski` 内容求 SHA-256，
  不再依赖人工递增常量）；
- 类型检查模式变化；
- 架构 / OS / 编译器 ABI 变化；
- 模块自身源码变化。

依赖闭包 hash 可以先用项目级 hash（`ski.mod` + 全部源文件），再在需要时细化为模块级 import 图。

### 5.4 反序列化之后必须做的事

1. 跑 `bc::verify()`，失败即丢弃；
2. 清空并重建全部可变 IC 表；
3. 重建全局槽位、包 / 模块命名空间绑定、`function_code` 的模块归属；
4. 用同一张图表处理主 BytecodeIr、defer 子 BytecodeIr、默认参数、pattern 之间的共享与环；
5. 常量中的容器值按每次使用克隆（或只读 + COW），禁止跨执行共享可变 payload。

### 5.5 安全

- 缓存目录属于用户；可选检查文件属主与权限；
- 解析器做边界检查，反序列化后必须过校验器；
- 缓存中不包含可执行代码，不涉及 W^X；
- 损坏文件只会导致回退，不应崩溃；fuzz 覆盖解析路径。

### 5.6 集成点

- 模块加载：`src/interpreter/package.cpp` / `package_eval.cpp` 的「源码 → BytecodeIr」入口；
- 编译缓存：`src/interpreter/vm_bridge.cpp` 的 `execution_cache` / `default_cache`；
- 指标：`startup_profile.*`（`SKI_STARTUP_STATS=1`）增加 `bc_cache_hit/miss/bytes/load_ms/save_ms`；
- 开关：`SKI_BC_CACHE=off|read|readwrite`，默认 `off`，由数据决定是否改默认。

## 6. A1：应用镜像

在 A0 之上，把整个程序打成单个镜像：

```text
header (同 A0 的指纹)
入口表
模块表：path@version → ProtoPtr + 导出表
包表
源映射（或内嵌源文本）
静态资源
trailer SHA-256
```

- 命令形态：`ski image build app.ski -o app.skim`、`ski image run app.skim`、`ski image inspect`。
- 不需要源码树、`ski.mod`、模块缓存即可运行。
- 动态 import / eval：镜像内模块优先从镜像解析；镜像外仍走现有文件系统回退，无源码树时按正常的“package not found”失败。v1 不提供 `--no-source-fallback`。
- 诊断：默认内嵌入口源文本；`--strip-source` 可移除入口源文本，BytecodeIr 指令位置与入口行数即行表，`file:line:column` 保持不变。`module.ski` 清单仍需源码。
- 不冻结镜像 ABI；按 `RuntimeProfile` 整体失效。

## 7. 运行时 profile 与 0 依赖打包

### 7.1 RuntimeProfile

运行时是一个可配置的 profile，而不是一个巨大的 `Runtime` 类：

```text
build_id / runtime_abi_hash
opcode_set_version / bytecode_ir_codec_version
value_layout_version / pointer width / endianness
jit: on | off
vm_only: true | false
std_hash
feature bits             // net/http/threads/tensor/db/ffi...
platform_key             // os-arch-compiler
```

写入产物头部，加载时校验；不匹配即拒绝。

### 7.2 组件边界

- `ProtoStore`：磁盘缓存（header、校验、锁、原子写），属于模块加载侧，不是运行时状态。
- `JitCodeCache`：进程内、地址空间绑定，留在 VM bridge（`vm_bridge.cpp` 的 per-function 缓存）。
- 组合根：现有 `ski_engine` / 线程上下文持有引用，不合并语义。
- 不新增名为 `Runtime` 的聚合对象；现有 `src/runtime/`、`runtime_context.h`、`runtime_state.h` 已占用该词。

### 7.3 0 依赖可执行文件

验收标准：

> 没有安装 Ski、没有 `lib/std`、没有 `ski.mod`、没有环境变量的干净机器上，复制文件即可运行。

实现：

- 镜像作为链接节嵌入（`.incbin` 或生成的 C 数组），入口为生成的 `main`，调用 `ski_run_image(memory, size)`；
- Ski 运行时与非系统第三方库静态链接（libuv、Boost.Context、PCRE2、OpenSSL、zlib/brotli/nghttp2、SQLite/libpq/MariaDB、libffi）；
- 0 依赖 profile 关闭动态 native module / tensor plugin 加载，或改为静态注册；
- `std` 已内嵌；用户模块进镜像；
- JIT 仍是能力位：完整 CLI 与 `ski_bytecode_runtime`（bytecode/.skim）构建遵循 `SKI_ENABLE_JIT`；`ski_native_runtime` 始终不链接 JIT，即使全局开启；
- CMake 默认在同一构建产出并安装两个 CLI-free runtime target：`ski_bytecode_runtime`（字节码版）与 `ski_native_runtime`（native 版），完整 `ski` CLI 仍保留完整前端（见 7.6）。

### 7.4 glibc / libc 策略

- 默认：旧基线系统构建（或 manylinux 容器），其余库静态链接。CI 用 `readelf --version-info` 卡 glibc 上限，并在旧镜像里实际运行。
- 可选：`--static`，musl 全静态，一个文件跨发行版运行。需要验证 DNS / NSS、locale、线程、TLS。
- 不打包 glibc（AppImage / conda 方案不考虑）。
- 平台差异：macOS 只能依赖 libSystem / 系统框架；Windows 用 `-static-libgcc -static-libstdc++` 或 MSVC `/MT`。

### 7.5 arm64

- `.skibc` 缓存路径带平台信息，不跨架构共享；`.skim` 镜像可跨平台运行，指针宽度 / 字节序 / 编译器不参与兼容判断。
- 发布矩阵按目标拆分：当前仅 `linux-x86_64`、`macos-arm64`、`windows-x64`
  （UCRT64 GCC）；`linux-aarch64` 与 `windows-arm64` 暂不支持预编译发布。
- 已有覆盖：macOS arm64 默认构建 CI 在完整功能套件中验证 A64 代码生成与 64 位假设；Linux x86-64 CI 验证 x86-64 JIT。
- 缺口：Linux aarch64 需要交叉构建 + QEMU 测试（或原生 runner），它验证的是 ELF、libc、libuv、静态链接与打包，这些是 macOS 覆盖不到的。
- A3 原生代码按架构分区；NEON 内核随 profile 生效。

### 7.6 运行时裁剪：frontend vs exec host（后续目标，v1 不裁剪）

**当前状态：frontend 已从两个 CLI-free runtime 裁剪，native runtime 已无 VM/JIT。** 默认构建与安装都会产出 `ski`、`ski_bytecode_runtime`（字节码版）与 `ski_native_runtime`（native 版）；两个 runtime 都以 `SKI_NO_SOURCE_FALLBACK=1` 编译 exec host，不包含 parser、AST 求值器、编译器/优化器、宏与 formatter；运行期类型内核（`typecheck_types` / `typecheck_type_match` / `typecheck_protocol` / `typecheck_key_contract`）已划归 `ski_exec_host`，不再从 `ski_frontend` 拉入。两个 runtime 也不再嵌入 `lib/std` 源码字符串，只保留 `std_modules_source.inc` 模块名清单与空的 `std.adapter` 占位，std 脚本模块从镜像中的预编译字节码加载。`ski_native_runtime` 不链接 `ski_vm`（VM interpreter/Executor），只链接 `ski_vm_support`（host/config/stats/helpers）与 builtins；VM 执行路径在 `SKI_NATIVE_AOT_RUNTIME` 下编译期改为报错，pattern BytecodeIr 匹配抽到 `pattern_proto.cpp` 并在 `literal_expr` 上调用 native entry。镜像必须携带预编译模块/BytecodeIr，源码 include、宏导入和动态 source fallback 会明确失败。

裁剪现状（2026-12-24）：两个 runtime target 的链接中均无 `libski_frontend.a`，`yyparse`、`yylex`、`eval(ast*)`、compiler/optimizer、`user_macros`、formatter、`ski_compile_statement` 均为 0；剩余 `ski::typecheck::` 符号来自运行期类型关系/类型文本解析/类型匹配（已随 `typecheck_types.cpp` 等并入 `ski_exec_host`），属于运行时类型内核，不再视为编译器前端。

现状：**不会自动裁剪**。`ski` 可执行文件链接 `ski_builtins`，后者链接 `ski_interpreter`；`ski_interpreter` 现在是 INTERFACE target，展开为 `ski_frontend` + `ski_exec_host`（见下）。

`SKI_VM_ONLY` 不是裁剪：它只是 `add_compile_definitions(SKI_VM_ONLY=1)`（`CMakeLists.txt:178-180`），源码中只有 `main.cpp` 和 `vm_config.cpp` 使用；它关闭的是运行时选择 AST 后端的能力，前端源码仍然全部编译链接。

已具备的分离基础：

- `ski_bytecode` 明确不依赖 AST/evaluator，注释写明是为序列化和未来 AOT 工具准备（`CMakeLists.txt:447-449`）；
- `ski_vm` 只链接 `ski_bytecode` / `ski_value_runtime` / `ski_runtime`，fiber/package/struct/pattern 服务通过 `vm_host.h` 注入（`CMakeLists.txt:529-564`）；
- `ski_runtime`、`ski_value_runtime`、`ski_jit` 已是独立静态 target；
- `ski_frontend` / `ski_exec_host` 已按层拆分，`ski_interpreter` 保留为二者的接口，现有消费者（`ski`、`ski_builtins`、测试、fuzzer）无需改动。

拆分方案：

| target | 内容 |
| --- | --- |
| `ski_frontend` | parser、AST、宏、类型检查、字节码编译器、formatter、analysis、REPL / 补全 |
| `ski_exec_host` | `vm_bridge`、镜像 / 包加载、pattern 运行时、structeval、fiber / generator / task / event loop、error report、thread transfer codec、std namespace / registry、`type_text_parser` |

独立运行时目标链接 `ski_runtime` + `ski_value_runtime` + `ski_bytecode` + `ski_vm` + 可选 `ski_jit` + `ski_exec_host` + 拆分后的 builtins。工具链 `ski` 仍然链接全部。

- 必须保留：BytecodeIr / verifier、VM、JIT、值 / GC、builtins、镜像加载、pattern 运行时、structeval、fiber 等并发设施、错误报告与源映射、运行时类型文本解析。
- 可以裁剪：parser、AST 节点与 AST 求值器、宏、typechecker、编译器、formatter、REPL / 补全、lint / LSP 工具、watch。

约束：

- std 仍以内嵌源码形式加载。如果镜像不包含 std 的 BytecodeIr，就必须保留 parser / typechecker / compiler。彻底裁剪要求 std 也预编译进镜像，这会触碰 roadmap 的「不预编译 stdlib」决策。
- 动态 import 源码、`std.eval`、REPL、用户宏展开都会把 frontend 拉回来，必须由 profile 开关显式关闭（例如 `--no-source-fallback`）。
- 镜像构建时，任何模块回退 AST 都应直接失败，而不是留到运行时才发现。
- 用 target / source 选择裁剪，而不是在单体 target 里堆 `#ifdef`；`--gc-sections` 只能兜底，不能保证（包加载路径仍可能引用 parser）。
- standalone runtime targets 不给共享的 `ski_interpreter` 加 `SKI_NO_SOURCE_FALLBACK`：同一构建里的 `ski` CLI、测试和 fuzzer 都链接该库，共享定义会同时关闭它们的源码解析。裁剪必须通过独立 target 实现。
- 两个半库互相调用（parser 加载 package，package 加载又解析源码）：CMake >= 3.24 且非 Apple 平台用 `$<LINK_GROUP:RESCAN,...>` 包住两者；Apple 平台按 exec host → frontend 的顺序链接。
- **裁剪已落地（standalone）**：`ski_exec_host` 以 `SKI_NO_SOURCE_FALLBACK` 编译后不再引用任何 frontend 符号（`nm` 审计为 0）。默认构建为 `ski_bytecode_runtime_objects` 与 `ski_native_runtime_objects` 各编译一份 exec host OBJECT 库并直接链入对应 runtime；正常 `ski_exec_host` / `ski_frontend` 不受影响，同一构建里的 CLI 与测试保持完整源码能力。
  - 验证：`ski_bytecode_runtime` 不含 `yyparse` / `yylex` / `ski_compile_statement` / `user_macros` / `formatter` 等 frontend 符号；`ski` 仍包含它们。
  - Windows CLANG64 已构建并验证：镜像构建 → `ski pack`（默认选中同目录 `ski_bytecode_runtime.exe`）→ 运行打包产物成功；同时修复了 `platform_set_env` 在 Windows 上只更新 Win32 环境块、进程内 `getenv` 读不到值的问题（`_putenv_s` 同步 CRT 副本）。
  - 剩余：干净容器验收与启动时间基线对比。

验收（v1，携带前端）：

- 干净容器（无 Ski 安装、无 `lib/std`、无 `ski.mod`、无环境变量）跑完整测试集；
- 记录二进制体积与启动基线，作为后续裁剪的对照；
- 工具链 `ski` 仍能编译、格式化、lint、跑 LSP。

验收（后续裁剪阶段）：

- `nm` / `size` 证明独立运行时不含 `yyparse`、AST / eval / typecheck 符号；
- 无源码条件下跑完整测试集；
- 记录裁剪前后的体积与启动对比。

## 8. 条件推进项

### 8.1 A2：本机动态 JIT 代码缓存（仅运行时内部优化）

实测 JIT 编译只占执行时间的几个百分点（`fib(25)` 约 1.7%，大型测试文件约 7.3%），且 JIT 只编译超过调用阈值的热函数，编译成本会被摊薄。因此不实现 `jit-cache` 中间级别：需要原生能力时直接做 A3，否则使用字节码 + 运行时 JIT。

即使将来实现 JIT 代码缓存，它也只在 runtime 内部生效（透明命中/回退），不新增 `--level` 选项，也不改变 `.skim` 或 standalone 的级别划分。

`jit compile_ms` 指标保留，未来若出现高占比负载可重新评估；届时仍需 GOT / 位置无关重构。

### 8.2 A3：原生 AOT（LLVM 可选后端）

定位：A3 在 `.skim` 镜像构建期把镜像内 BytecodeIr lowering 为 native provider 并嵌入镜像；只有显式 `--level=native` 才需要 LLVM 工具链，默认构建与字节码镜像不依赖 LLVM。当前覆盖编译器生成的全部字节码 opcode 与调用、索引、inout 写回形态；损坏或非法字节码在构建期直接报错。原生 provider 绑定目标平台 / ABI，因此带 provider 的 `.skim` 不再是跨平台产物。三种交付物的对照（`.skim` 应用镜像包、字节码版 standalone、native 版 standalone）见 [`building.md`](building.md)。

| 产物 | 生成 | 内容 | 失败策略 |
| --- | --- | --- | --- |
| `.skim` 应用镜像包 | `ski image build [--level=bytecode\|native]` | 入口 / 模块字节码 + 可选 native provider，不含 runtime | native 镜像要求全量原生 entry；缺 entry 直接报错 |
| 字节码版 standalone | `ski image pack ... --level=bytecode` | `ski_bytecode_runtime`（VM + 可选 JIT）+ 追加镜像 | 字节码镜像走 VM/JIT；native 镜像缺 native provider / entry 直接报错，不回退 VM |
| native 版 standalone | `ski image pack ... --level=native` | `ski_native_runtime`（无 VM / JIT / 前端）+ 追加镜像 | 无 VM 回退；缺 native provider / entry / body 直接报错 |

当前实现：原生 provider 从镜像内全部字节码 BytecodeIr 生成 LLVM IR，经 `opt`、`llc` 生成可重定位对象并嵌入 `.skim`；native 镜像文件名自动带 `<os>-<arch>` 平台标记（如 `app-linux-x86_64.skim`）。运行时由 `ski_native_runtime` / `ski_bytecode_runtime` 内置的 ELF 对象加载器映射并应用重定位，不调用 `ld.lld` 或系统链接器。`ski image pack` 接收源码或镜像：输入 `.ski` 且 `--level=native` 时内部完成 native 镜像构建；输出为目录 `<dir>-<os>-<arch>/<dir>` 可执行文件与同目录非系统共享库，输入 `.skim` 省略 `--level` 时按镜像头自动选择宿主。`ski_native_runtime` 只链接 `ski_vm_support` + builtins + 值 / 字节码运行时，不链接 `ski_vm` / JIT / 前端；`ski_bytecode_runtime` 带 VM（及按构建决定的 JIT），用于字节码镜像。native 镜像默认禁止 VM 回退；`SKI_AOT_STRICT=report` / `tools/native_strict_scan.py` 保留给严格语料扫描做诊断。JIT 代码缓存不是级别：若将来实现，只作为 runtime 内部优化。

初步数据（2026-12-23，Linux x64）：对 `work(300)`（while 循环、槽位、复合赋值）预热后各调用 300 次，VM/JIT 约 61.0 µs/call，原生 provider 约 28.7 µs/call（约 2.1×）。这是微基准，不代表所有负载，但说明朴素的 helper 式原生代码已能胜过 VM/JIT。

LLVM 是**可选的构建期依赖**：

- 默认构建与字节码 `.skim` 不要求 LLVM；执行 `ski image build --level=native` / `ski image pack --level=native` 时要求 `PATH` 中有 `opt`、`llc`，缺失时给出明确错误，不静默降级；不需要第三方链接器；
- 原生 provider 随 `.skim` 嵌入并由 `ski_bytecode_runtime` / `ski_native_runtime` 加载；provider 采用显式 helper 函数指针表调用动态操作，不依赖可执行文件导出的动态符号；
- 镜像构建期要求全部 BytecodeIr 可 lowering（编译器生成的字节码路径已全部覆盖），损坏或非法字节码直接报错；运行时缺 native entry 或 provider 加载失败时直接报错，不静默回退 VM。`SKI_AOT_STRICT=report` 仅供严格语料扫描工具显式开启诊断日志。

触发条件（任一）：

- 必须在不允许 JIT 的环境获得原生性能；
- 需要单文件原生部署；
- 动态语言的 VM 分派成为可证明的瓶颈。

交叉编译暂不推进；当前只要求本机构建可验证。

零 VM 回退所需的完整原生帧、共享帧服务与迁移阶段见 [`native-frame-plan.md`](native-frame-plan.md)。

## 9. 实施阶段

工作量是粗略量级，用于排序，不是承诺。

| 阶段 | 内容 | 依赖 | 量级 |
| --- | --- | --- | --- |
| P0 | 测量与基线 | 无 | 2–3 天 |
| P1 | 抽取 `bytecode_ir_codec` | P0 | 1 周 |
| P2 | 只读字节码缓存 | P1 | 1 周 |
| P3 | 写回、失效与并发 | P2 | 1 周 |
| P4 | 指标与默认值决策 | P3 | 2–3 天 |
| P5 | A1 镜像与加载器 | P4 | 2–3 周 |
| P6 | standalone runtime targets、运行时裁剪与 `ski pack` | P5 | 2–3 周 |
| P8 | A3 standalone 原生 AOT（条件，LLVM 可选） | P6 或明确需求 | 月级 |

### P0 测量与基线（已完成）

2026-12-21，Linux x64，本机构建，`SKI_STARTUP_STATS=1`，每项 3 次取最小值（ms）：

| 负载 | total | parse_eval | typecheck | source_load | max RSS |
| --- | ---: | ---: | ---: | ---: | ---: |
| hello | 0.83 | 0.06 | 0.03 | 0.01 | 25 MB |
| 大单文件（800 个函数） | 10.26 | 8.99 | 2.74 | 0.10 | 28 MB |
| `std.nn` 导入 | 9.71 | 8.20 | 0.004 | 0.02 | 30 MB |
| web 多模块 | 18.17 | 16.87 | 12.54 | 0.02 | 28 MB |
| 大型测试文件（含执行） | 26.29 | 24.90 | 4.21 | 0.06 | 31 MB |

结论：

- **web 多模块**：typecheck 占总时间 69%，加上解析，前端占绝对多数，A0 明确值得。
- **大单文件**：约 9 ms 前端工作，A0 值得。
- **`std.nn`**：9.4 ms 几乎全是解析内嵌 std 源码，typecheck 已跳过；std 不纳入缓存时 A0 收益很小。这与第 11 节的 ROI 风险一致，P4 需用命中率数据复议 std。
- **hello**：固定开销约 0.8 ms，是 A0 收益的下限参照。
- 二进制体积（本机构建，含调试信息）：约 188 MiB。
- **判定**：达到“用户模块前端工作占冷启动 ≥ 20–30%”的门槛，P2 继续；`SKI_BC_CACHE` 默认仍为 `off`。

### P1 抽取 `bytecode_ir_codec`

- 新建 `src/interpreter/bytecode_ir_codec.{h,cpp}`，把 `thread_transfer_serialize.cpp` 中的 BytecodeIr 编解码迁出；
- 线程传输作为第一个客户端，行为不变；
- 增加对象表以保持共享与环的确定性输出；
- 支持嵌套 package（`BytecodeIr::packages` / `PackageDesc::body`）；
- 验收：现有线程传输测试全过；encode → decode → disassemble 与原始一致；golden 文件稳定。

### P2 只读字节码缓存

- 新建 `src/interpreter/bytecode_ir_store.{h,cpp}`：header 解析、指纹校验、读取；
- 在模块加载入口接入 `SKI_BC_CACHE=read`；
- 验收：二跑输出与首跑完全一致；损坏 / 截断 / 版本错 / 依赖变更自动回退；关闭时无可测性能回归。

### P3 写回、失效与并发

- 原子写、module lock、目录创建；
- `SKI_BC_CACHE=readwrite`；
- 与 `ski mod clean` 集成；
- 验收：并发进程只产生一个有效文件；写入中断不留下半个文件；依赖变化必然失效。

### P4 指标与默认值

- `startup_profile` 增加缓存指标；
- 基准：启动时间、产物大小、命中率；
- 决策：是否默认开启；是否重新评估「不预编译 stdlib」（用数据说话）。

### P5 A1 镜像（主体已完成）

已完成：容器与指纹、可选压缩、`image build / inspect / run`、入口按记录 BytecodeIr 执行、
`--strip-source`、默认 hermetic（`--allow-source` 可关闭）、std 按需打包、
`module.ski` 清单物化、`.skim` 扩展名、`inspect --json` 与镜像解析 fuzz 目标。

- 镜像格式、构建、加载、inspect；
- 入口表、模块表、包表；
- 验收：没有源码树也能运行镜像；AST / VM / 镜像三方差分一致。

### P6 0 依赖打包

v1 携带完整前端（见 7.6），不做 `ski_interpreter` 拆分。

裁剪实测（2026-12-22）：

- 开启 `SKI_LINK_GC`（`-ffunction-sections -fdata-sections -Wl,--gc-sections`）后完整套件通过；
- 但 strip 后体积只从约 10.76 MB 降到约 10.60 MB（约 164 KB），因为 `main` 仍直接引用 parser / eval / typechecker；
- 未 strip 的二进制约 207 MB，strip 后约 10.6 MB：**调试信息才是当前体积的大头**，发布构建应先去掉调试信息；
- 真正的运行时裁剪需要独立的 standalone 入口（不引用 CLI / 源码回退），并让镜像覆盖启动所需的全部 std 模块，之后 GC 才能移除前端符号。

- 默认构建同时产出 `ski`、`ski_bytecode_runtime` + `ski_native_runtime`（两个 CLI-free runtime target + link GC），并将三者一起安装；
- `ski image pack app.ski -o app --level=bytecode|native`，生成 `<app>-<os>-<arch>/app` 可执行文件与同目录共享库的分发目录；`ski image pack` 在未显式给 `--runtime` 时：按 level / 镜像头选择同名目录下的 `ski_native_runtime` 或 `ski_bytecode_runtime`；安装包包含两个 runtime，因此已安装环境正常可直接命中匹配宿主；
- CI `standalone` job：默认构建 `ski` + 两个 runtime，执行镜像构建 / 打包 / 运行 smoke test，打印二进制体积与 `SKI_STARTUP_STATS` 启动基线，并跑 modules 测试；
- 启动基线（2026-12-22，WSL2 Linux x64，Release，镜像与产物位于 `/tmp`，`SKI_STARTUP_STATS=1`，3 次取最小值）：

  | 负载 | total |
  | --- | ---: |
  | `ski image run` hello 镜像 | 0.81 ms |
  | packed standalone hello | 0.74 ms |

  两者都包含 std namespace 初始化（约 0.3 ms）与 adapter 解析（约 0.3 ms），是当前启动的主要成本；具体数值随机器变化，比较时以同一机器上的相对结果为准。

- 双 runtime / VM / JIT 裁剪实测（2026-12-24，Linux x64，默认构建 + `SKI_ENABLE_JIT=ON`，strip 后）：
  - 默认 Release：`ski_bytecode_runtime` 8,842,472 字节，`ski_native_runtime` 8,031,464 字节；相比裁剪前 fresh Release native runtime 的 8,551,656 字节，移除嵌入式 std 源码并加入内置对象加载器后减少 520,192 字节（约 6.1%）；
  - `-DSKI_STANDALONE_MIN_SIZE=ON`（`-Os` / `MinSizeRel`）：`ski_bytecode_runtime` 4,431,752 字节，`ski_native_runtime` 3,866,504 字节；native runtime 较裁剪前 Release 减少 54.8%；
  - `-DSKI_STANDALONE_MIN_SIZE=ON -DSKI_LTO=ON`：`ski_bytecode_runtime` 3,960,800 字节，`ski_native_runtime` 3,440,624 字节；native runtime 较裁剪前 Release 减少 59.8%；
  - `ski_native_runtime` 剩余 `kStd*Source` 仅 2,578 字节（`std_modules_source` 清单 + 空 `std.adapter` 占位），JIT/asmjit 符号 0，`ski_vm_execute_proto` / `ski_vm_match_pattern_proto` / `ski::vm_exec::Executor` 均为 0；
  - 两个运行时 `yyparse` / `yylex` / `user_macros` / `formatter` / `ski_compile_statement` 均为 0，运行期 `ski::typecheck::` 服务仍保留在 exec host 中；
  - `ski_native_runtime` 链接层只依赖 `ski_vm_support` + builtins + 值/字节码运行时，不依赖 `ski_vm`；
  - 全局 `SKI_ENABLE_JIT=OFF` 时两个 runtime 均无 JIT；native runtime 仍保持无 VM；
  - `-DSKI_STANDALONE_MIN_SIZE=ON` 会强制启用 `SKI_LINK_GC` 并默认选择 `MinSizeRel`，可叠加可选 `-DSKI_LTO=ON`；hello / complex / language_core_match native 镜像与 `modules` 测试均通过；
  - hello 启动基线无可测差异（约 1.05 ms 本机单次观测）；native 热路径不执行 JIT/VM。
- 静态链接第三方库；平台链接策略；
- 验收：干净容器（无 Ski 安装、无 `lib/std`、无 `ski.mod`、无环境变量）运行完整测试集；记录二进制体积与启动基线；glibc 符号版本在 CI 上限内；可选 `--static` musl 构建通过；aarch64 交叉构建 + QEMU 通过。
  - 现状：hello 级镜像已在 `env -i`、无源码树的目录中通过。使用 `std.test` 的较大测试脚本从镜像运行时仍会在 `PendingCase` cast 处报类型身份不一致（同名 struct 的两份实例），属于镜像 std 模块与运行时 std 的类型身份问题，待单独处理。
  - std 模块打包现状：镜像只能携带编译成 BytecodeIr 的 std 模块（envelope 记录在 package 语句上）。`std.nn` 已合并为单文件，`std.adapter` / `std.linalg` / `std.complex` / `std.test` / `std.nn` 等都会进入镜像；镜像模块现在保存编译时的 source 身份（`image_module.source_name`），执行其 BytecodeIr 时会恢复该身份，因此 import 别名和 struct 声明注册到同一模块。使用 `std.nn` / `std.tensor` / `std.json` / `std.math` / `std.linalg` 的脚本已验证可在 `env -i` 下由 CLI 镜像和 packed standalone 运行。
  - 已修复：类型编解码现在以结构化类型图保存每个节点的 kind/name/source（替换原来的 display 文本重建），解码后的 named type 与原始类型解析到同一 package；`PendingCase` cast 问题已消除（`kProtoAbiVersion` 与 thread payload 版本已递增）。
- 后续裁剪阶段（非 v1）：拆分 `ski_interpreter` 为 `ski_frontend` / `ski_exec_host`，并按 7.6 的裁剪验收执行。

### P8

只有触发条件满足时立项；先做原生 provider 与 LLVM lowering 的最小验证，不直接做产品化。

## 10. 测试矩阵

| 类别 | 内容 |
| --- | --- |
| 单元 | header 解析、key 计算、失效判定、codec 往返、常量克隆 |
| 集成 | 首跑 / 二跑 / 损坏 / 截断 / 版本错 / 依赖变更 / 并发写 |
| 差分 | AST vs VM vs 缓存 VM vs 镜像 VM |
| Sanitizer | ASan + UBSan、LSan、TSan（缓存并发路径） |
| Fuzz | `.skibc` / 镜像解析目标（接入 `fuzz/`） |
| 架构 | x86-64 原生；macOS arm64 已有 CI；Linux aarch64 交叉 + QEMU |
| 打包 | scratch / distroless 容器；`ldd` 期望符合策略（允许 libc 或完全静态） |
| 性能 | 启动基准、产物大小、无缓存时无可测回归 |

## 11. 风险与开放问题

- **ROI 风险**：启动优化已做过（内嵌 std 跳过类型检查、AST arena、内存输入 fast path 等）。如果 std 仍是冷启动大头，而 std 又被排除在缓存之外，A0 收益可能有限。P0 必须先量化。
- **std BytecodeIr 入镜像（已解决）**：默认参数现在以编译后的 BytecodeIr 传输，并在目标侧调用时求值；镜像构建可以选择性缓存应用实际使用的内嵌 std 模块。
- **常量可变性**：常量池中的容器若跨执行共享，会破坏值语义 / COW。必须固定克隆或只读策略并用差分测试覆盖。
- **依赖 hash 漏失效**：单文件 hash 会漏掉依赖变化，必须用闭包 hash。
- **BytecodeIr ABI 变动频繁**：不做兼容是唯一可持续策略；版本号 + 指纹必须完整。
- **裁剪与 std 的冲突**：std 仍以内嵌源码加载时无法真正移除前端；要么接受保留 parser，要么把 std 预编译进镜像（需要重新决策）。
- **Linux arm64 暂不发布**：macOS arm64 已覆盖 A64 代码路径；Linux arm64 当前不进入发布矩阵，若未来恢复需先补齐交叉构建与 QEMU 测试。
- **静态链接合规**：OpenSSL、libpq、MariaDB、libffi 等的静态链接许可与系统 CA 行为需要确认。
- **JIT 快照的安全与调试成本**：可执行缓存必须严格校验指纹，且只用于本机构建产物。
- **平台默认值已对齐**：`SKI_ENABLE_JIT` 在受支持的 64 位 x86-64 / AArch64 的 Linux、Windows、macOS 完整 `ski` 构建中默认开启；`ski_bytecode_runtime` 遵循该值，`ski_native_runtime` 始终关闭 JIT 且不链接 VM。macOS CI 直接验证默认 JIT 配置。Linux aarch64 仍缺少独立 CI。体积优先构建可用 `SKI_STANDALONE_MIN_SIZE=ON`（`-Os`）和可选的 `SKI_LTO=ON`，不需要改变默认 Release 构建。
- **开放问题**：
  - 后续是否把 stdlib 也纳入缓存（需要数据）？
  - 缓存粒度是项目级还是模块级？
  - 镜像是否需要支持 `--strip-source` 且仅保留行表？
  - Windows arm64 暂不支持预编译发布（Windows release 固定 x86_64 UCRT64 GCC）；
  - 镜像压缩当前是单 zlib 流整体压缩；后续可考虑分 chunk（按模块或固定块独立压缩），以便按需解压、降低峰值内存，代价是压缩率下降与镜像格式调整。

## 12. 明确不做

- 不冻结字节码 / 镜像 ABI；
- 初期不预编译 stdlib；
- 完整 `ski` CLI 仍携带编译器前端；两个 CLI-free runtime target（`ski_bytecode_runtime` / `ski_native_runtime`）不携带前端；
- 不在 A0/A1 之前做 A3；
- 不做跨架构**字节码缓存**共享（`.skim` 镜像除外，它是平台无关的）；JIT 代码缓存也不跨架构共享；
- 不随程序打包 glibc；
- 不做自举前端；
- 不改变 moving GC / JIT 优化的既有决策。

## 13. 参考

- [`roadmap.md`](roadmap.md)：AOT / 字节码缓存的待决策状态与触发条件
- [`bytecode.md`](bytecode.md)：BytecodeIr、指令集、VM 现状
- [`architecture.md`](architecture.md)：分层、内部 / 外部 ABI
- [`native-frame-plan.md`](native-frame-plan.md)：完整原生帧与零回退迁移计划
- `src/interpreter/thread_transfer_serialize.cpp`：现有 BytecodeIr 编解码
- `src/interpreter/native_artifact.cpp`：产物元数据与校验先例
- `src/interpreter/verifier.cpp`：字节码校验器
- `src/platform/startup_profile.h`：启动 profiling
- `src/jit/jit.cpp`：JIT 代码生成（绝对地址、架构分支）
