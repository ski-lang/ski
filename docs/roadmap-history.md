# Ski 路线图历史记录（截至 2026-11-30）

> 本文件是 2026-11-30 重组前的 `roadmap.md` 原文归档，包含当时的里程碑明细、
> 阶段执行记录、GC / 性能审计细节和 benchmark 基线。**它不再是状态源**；
> 当前状态、按需事项与决策口径以 [`roadmap.md`](roadmap.md) 为准。文中提到的已实现功能设计文档已删除，链接已改为纯文本。

本文是当时的总路线图。长期有效的技术设计见专项文档：

- [`package-manager.md`](package-manager.md)
- [`architecture.md`](architecture.md)
- [`bytecode.md`](bytecode.md)
- [`encoding.md`](encoding.md)
- [`unicode.md`](unicode.md)
- [`lsp.md`](lsp.md)
- [`key-semantics.md`](key-semantics.md)
- generics.md（历史设计文档已删除）
- network-api-refactor.md（历史设计文档已删除）
- http-client-unification.md（历史设计文档已删除）
- process-api-refactor.md（历史设计文档已删除）
- container-iter-api-plan.md（历史设计文档已删除）
- file-api-refactor.md（历史设计文档已删除）

已实现的专项计划（REPL、工具链、JIT、tuple 语义）中有长期价值的内容已合并到本文，其余实现细节不再单独维护，需要时可查 git 历史。

## 状态说明

- **已完成**：已经落地并有测试覆盖，不再作为主线计划。
- **进行中**：当前正在推进。
- **待实现**：设计已明确，可以排期。
- **待决策**：需要产品/架构选择后才能排期。
- **按需**：方向明确，但没有实际需求前不排期。
- **暂缓**：明确不作为近期目标。

---

## 1. 当前状态

### 1.1 主线概览（2026-11-30）

| 主线 | 状态 | 下一步 |
| --- | --- | --- |
| JSON API 生产化（M6，P1） | 基础完成 | 完整 stack 捕获已落地；账户锁定、OpenTelemetry exporter 按部署需求推进 |
| 包管理安全与运维（M1） | 核心完成 | macOS `flock` 验证暂缓；交叉编译按需 |
| 包生态与信任（M3） | 按需 | 公共生态暂缓，先支持私有/本地生态；SumDB / proxy / 私有认证按私有需求推进 |
| JIT / VM 与 GC（M4） | 优化冻结 | moving GC 与 AOT / 字节码缓存均已确认不做；已完成记录见第 3 节 |
| 文件 / stream / console / kv / watch API 归一化（P0–P2.5） | 已完成 | `std.fs` 路径与错误归一化、文件型配置字段统一为 `*_path`、标准流异步能力补齐、控制台辅助迁至 `std.console`、`std.kv` 协议与 task 补齐、`std.fs.watch` OS 原生监听；`std.config.watch` 已基于它提供配置自动重载，后续 P3 见 file-api-refactor.md（历史设计文档已删除） |
| 长尾能力与体验（M5） | 按需 | 旧编码、HTTP/2 CONNECT、QUIC / HTTP3（按需实现）、REPL / LSP 体验、LevelDB / RocksDB |
| 对象抽象 / `proto` / `ref` / Channel 模型（M8） | 功能已完成 | Channel 端点对、结构化 `proto`、struct 内联方法、`_` 包私有成员，以及 `ref` / `weak` / GC / channel payload 拒绝已落地；文档同步完成，仅剩 Windows x64 MinGW/MSVC CI 发布门槛 |
| 用户自定义泛型（M9） | 已完成 | 泛型 struct/enum/函数/proto、显式实例化、约束、默认类型参数、裸 `Box` 补全、递归、VM/JIT 擦除、`std.meta` 泛型入口和 JSON envelope 已完成；通用二进制值格式不在当前范围，按需再评估 |
| 断言与内置语法宏（M10） | 已完成 | 第一批已完成：`std.assert` / `std.log.enabled` 与 assert、日志、`capture!` 内置 AST 宏已落地并通过全量验证；`list!` / `dict!` / `try!` 已决定不实现；用户自定义宏不在 M10 |
| 用户自定义宏与保留字清理（M11，P1 / P2 / P3.1 / P4 含跨包 / P5.1–P5.5 / G1–G6 已完成） | 已完成 | AST 级静态模板、受限片段、hygienic、声明先于使用。`proto`、`import {name} from pkg`、`std` 默认根绑定与保留的裸构造器、`fail!` / `recover!` / `pass!` / `wait!` 宏、`launch` / `wait` / `await` 表达式起始 contextual、用户宏 v1 与跨包 `export macro` / `import {name!} from pkg;`，以及 `on` / `error` handler-scoped contextual、`as` / `ref` / `weak` / `is` contextual 均已落地；G1–G6 完成泛型实参 AST 化、受限 `type` 片段、占位符泛型实参、定义期边界强化、formatter / lint / LSP / VM-JIT 同步与核心约束验收；设计见 macros_user_defined.md（历史设计文档已删除） |
| 操作符重载（O0–O4） | O0–O4 已完成 | 自引用 proto 约束、`std.ops` 协议、算术/相等/比较运算符重写，以及标准库算法接入 `Comparable` 均已落地，见 2.9 |
| 标准库 API 清理（P0–P4 与旧入口移除） | 已完成 | `kv.StoreApi`、`std.ops` 组合协议、`kv` 的 dict 选项（原 `kv.OpenOptions` 已移除）、`graph` 的 `result` envelope 与 `fsm.MachineApi` 门面已落地；`std.string.split_ws`、`fsm` 包级旧入口、`len` / `iter!` 与多余 prelude 裸名已移除，统一使用 `std.*` 规范路径与 `length()` / `iter()` 方法 |
| `std.cache`（M7）/ `std.kv` | 已完成 | 维护；Valkey 独立 CI 服务可按需补 |
| `std.config` 格式矩阵 | 按需 | JSON 已内置；TOML / YAML / INI 未来按需求通过注册式 format handler 接入，YAML 仅支持受限子集；XML 单列独立计划，不进入默认格式矩阵 |
| FFI 平台 CI / fuzz | 按需 | 仅支持 64 位 CPU（x86-64 / ARM64），x86-32 / arm32 明确不支持；Windows x64（MinGW/MSVC）CI 为发布门槛；FFI fuzz（manifest/bindgen 等输入的模糊测试）按需，见 `architecture.md` |

最近完成：

- 文件 / stream / console / kv / watch API 归一化 P0–P2.5：`std.fs` 新路径与错误模型、文件型配置字段 `*_path`、标准流异步能力、控制台辅助迁至 `std.console`、`std.kv` 协议与 task 补齐、`std.fs.watch` OS 原生监听
- 服务 CI：PostgreSQL / MySQL / Valkey 集成服务与全量 ctest
- RBAC / 角色、权限 middleware、W3C trace context 与访问日志 trace 字段
- `std.cache` Redis / Valkey 客户端与共享 Session / 限流 store
- SQLite 单文件 `std.kv`
- 启动 profiling、AST arena、内存输入 fast path
- P1 / P2 / P3.1：`proto`、selective import、`std` 默认根绑定与 `list` / `dict` 构造器、`fail!` / `recover!` / `pass!` / `wait!` 宏，以及 `launch` / `wait` / `await` contextual keyword
- P4：用户自定义宏 v1（四种片段、hygiene、嵌套调用、递归禁止）与跨包
  `export macro` / `import {name!}`（parse-only 包读取、宏命名空间隔离、循环检测）
- P5.1：`on` / `error` handler-scoped contextual；`std.log.log!` / 用户宏走普通宏路径，`type error` / `.error` 不受影响
- P5.2：`as` contextual；cast、import 别名与模式绑定仍是分隔符，其他位置是普通标识符
- P5.3：`ref` contextual；`ref(x)`、`ref Point { ... }` 与 `ref T` 前缀保持，其他位置是普通标识符
- P5.4：`weak` contextual；只在 `weak T` 类型前缀位置作为关键字，其他位置是普通标识符
- P5.5：`is` contextual；只在 `expr is T` / `case is T` 类型测试位置作为运算符，其他位置是普通标识符
- G1–G6：泛型实参 AST 化、用户宏受限 `type` 片段、占位符泛型实参与定义期边界强化；
  formatter / lint / LSP 覆盖、调用点与定义点双位置诊断、VM/JIT differential 同步，
  以及核心约束验收
- 标准库 API 清理 P0–P4：文档对齐默认 import 语义、`kv.StoreApi` 门面、
  `std.ops` 组合约束、`kv` 的 dict 选项（原 `kv.OpenOptions` 具名选项已移除），以及
  `graph` 的内置泛型 `result` envelope 入口；随后移除 `std.string.split_ws`、`fsm` 包级旧入口和
  `len` / `iter!` 与多余 prelude 裸名绑定；保留 `std` 默认根绑定与少量便利裸值，
  其余调用统一到 `std.*` / `MachineApi`

### 1.2 推荐执行顺序

1. P1 JSON API 基础已完成；完整 stack 捕获已落地（`route` 错误边界 +
   `web.error_log` 的结构化 `stack` / `stack_text`，支持帧数上限、稳定采样与
   路径控制）。账户锁定和外部 OpenTelemetry exporter 按实际部署需求推进。
2. M1 只剩 macOS `flock` 验证（暂缓）和交叉编译（按需）。
3. 公共生态已确认暂缓；M3 先支持私有/本地生态，SumDB / proxy / 私有认证
   按私有需求推进。
4. M8 已确认只保留 `proto` 并直接删除 `trait`，且以 duplex 端点对作为
   唯一 Channel 模型并删除旧共享队列；阶段 1（端点对）、阶段 2（结构化
   proto）、阶段 3（`ref` / `weak` / GC / channel payload 拒绝）、struct
   内联方法与 `_` 包私有成员均已完成；文档同步完成，仅剩 Windows x64
   MinGW/MSVC CI 发布门槛。
5. M4 的 GC root 审计、热点 opcode / frame 分配、字符串拼接、
   启动解析优化和 JIT 默认启用已完成；moving GC 与 AOT / 字节码缓存均已
   确认不做；per-pc liveness / OSR / deopt 保持不做。
6. 测试稳定性已完成：服务端测试改为子进程内绑定端口 0 并回读实际端口；
   `thread_bench` 门槛使用多次重复中的最好成绩。
7. M11 的 P1 / P2 / P3.1 / P4（含跨包 P4.3）与 P5.1–P5.5 已完成；M11 用户宏与
   contextual keyword 阶段全部落地。
8. 长尾能力按实际需求触发。

---

## 2. 主线与里程碑

### 2.1 JSON API 生产化（M6，P1；基础完成）

目标：只做 JSON API 后端，不做 SSR、静态文件、WebSocket / SSE、multipart
和模板引擎。

已确认决策：

- 认证同时支持 Cookie Session 与 Bearer Token；
- 密码哈希使用 Argon2id，vendor `libargon2`，新增 `std.password`；
- 多 worker 的 session / 限流首版使用内存 store，并保留可插拔存储接口；
  生产多进程部署使用 `std.cache` 共享 store；
- 数据库支持 SQLite、PostgreSQL、MySQL 和 MariaDB；四个驱动都通过
  `std.db` 统一 API，MySQL / MariaDB 共用一个后端实现；
- MySQL / MariaDB 优先使用 MariaDB Connector/C，兼容 libmysqlclient；
  `examples/mysql` 只保留为 native module ABI 示例；
- Metrics 先输出 Prometheus 文本格式，OpenTelemetry 后续评估。

当前状态：P1-0、认证 / 会话基础、限流 / 安全、可观测性基础与 P1-D 数据库
（SQLite / PostgreSQL / MySQL / MariaDB、migration、连接池）已完成。
`std.cache` 已提供 Redis / Valkey 客户端并接入共享 Session / 限流 store；
单进程和多进程生产部署路径均已具备。

范围与状态：

1. P1-0 API 基础设施（已完成）
   - `query` / `cookies` / 多值 header / `request_id` / `client_ip`
     （HTTP/1.1 + HTTP/2 + thread/process worker 传递）
   - 统一 `json_response` / `json_error`
   - `route.use_after` 响应后处理与 JSON 错误边界
   - 请求级超时（task handler 超时；同步 CPU-bound handler 无法安全抢占，
     文档标注限制）
2. P1-A 认证与会话（基础完成）
   - Cookie 构造、内存 Session store、CSRF、HMAC token
   - Argon2id 密码哈希（vendor `libargon2` + `std.password`）
   - Cookie Session 与 Bearer Token 共用用户和权限模型
   - 标准 HS256 JWT、`require_bearer`、`authenticate` 与 401/403 helper
   - 多 worker 共享 Session store（通过 `std.cache`）
   - 完整权限/角色 middleware（`auth.require_roles` /
     `auth.require_permissions`）
3. P1-B 限流与安全（基础完成）
   - CORS before/after middleware、安全响应头、可信代理客户端 IP
   - IP / token / 用户 / 路由维度固定窗口限流
   - 登录失败保护可用限流组合实现；账户级锁定策略按需
   - 请求大小与超时限制
   - 多 worker 共享限流 store（通过 `std.cache`）
4. P1-C 可观测性（基础完成）
   - 结构化访问日志、JSON 错误边界与 request id 关联
   - `std.metrics`、Prometheus `/metrics`
   - `/healthz`、`/readyz`
   - W3C trace context、`X-Trace-Id`、`web.error_log`
   - 完整 stack 捕获：`route` 错误边界 + 结构化 `stack` / `stack_text`
   - 外部 OpenTelemetry exporter 按需
5. P1-D 数据库（已完成）
   - SQLite 驱动、参数化查询、事务（`std.db` 可选构建）
   - PostgreSQL 驱动：URI、`$n` 参数、基础类型映射、事务
   - MySQL / MariaDB 驱动：
     - `mysql://` / `mariadb://` URI，共用 `db_internal` 后端接口
     - prepared statement 参数绑定、`?` 参数占位
     - `changes` 来自 affected rows，`last_insert_rowid` 来自
       `mysql_insert_id`
     - integer / float / blob / null / text 显式映射；decimal / date /
       time / json 按 string 返回
   - migration：版本表、forward migration、事务回滚、幂等执行
   - 连接池：`std.db.pool`、acquire/release、max、stats、close
   - 暂不做完整 ORM

验收：

- 所有响应带 request id；handler 错误统一返回 JSON（已满足）
- 登录、登出、token 过期、CSRF、密码哈希可验证（已满足）
- 限流返回 429 与 `Retry-After`，伪造代理头不能绕过（已满足）
- 每个请求有一条结构化日志，`/metrics` 可被 Prometheus 抓取（已满足）
- SQLite、PostgreSQL、MySQL / MariaDB 的基础查询、事务、类型映射、
  migration 和连接池测试已通过

不包含：SSR、HTML 模板、静态文件服务器、WebSocket / SSE、multipart、
GraphQL、完整 ORM、OAuth 第三方登录。

### 2.2 包生态与信任（M3；按需）

前提：公共生态已确认暂缓，先支持私有/本地生态；公共 proxy、公共 SumDB
和公共模块发现暂不启动。

范围按私有/本地需求推进：

1. SumDB / 首次下载信任
2. Go 风格 proxy
3. `direct` / `off` 回退
4. （暂不做）私有模块认证
5. `mod graph` / `mod why`
6. JSON 输出
7. `retract` / `exclude`

验收：

- 首次下载不只信任镜像
- 代理不可信时仍可验证
- CI 可输出机器可读依赖报告
- 可追踪模块被引入的原因

### 2.3 包管理安全与运维（M1；核心完成）

目标：让包管理在长期运行服务、并发 CI 和 native 缓存场景下安全可运维。

范围与状态：

1. 运行时模块加载持有缓存共享锁（已完成）
2. `mod clean` 与运行中脚本协调（已完成）
3. Native 产物完整性（已完成）：
   - 构建时写入 source/artifact hash、编译器、编译器版本
   - 写入构建 flags 和规范化构建命令 hash
   - 加载前校验 source/artifact hash
   - 编译器可用时检测版本变化
   - GCC/Clang 路径映射、MinGW deterministic PE、MSVC `/Brepro`
   - 相同输入连续构建产物字节一致
4. `mod prune` 安全语义（已完成）：
   - 默认只列出未引用版本
   - 显式 `--all` 才删除
   - 同步清理 native `.build` 产物
5. 锁超时与等待诊断（已完成）：
   - `SKI_LOCK_TIMEOUT_MS`
   - 等待提示和超时错误
6. Linux/macOS `flock` 并发测试（Linux 通过 WSL 全量 35/35；macOS 暂缓）

验收：

- 运行中的服务不会被 `mod clean` 删除依赖
- native 缓存被篡改或编译器升级后不会静默加载旧产物
- `mod prune` 有明确安全边界
- 多进程 `get` / `build` / `clean` 压力测试通过

### 2.4 JIT / VM 性能与 GC（M4；优化冻结）

前提：moving / compacting GC、AOT 与字节码序列化均已确认不做。

当前状态：

- JIT 运行时默认启用；`SKI_JIT=0` 可完全关闭
- 测试基线：Windows JIT 35/35、Windows 非 JIT 33/33、WSL 35/35，0 警告
- JIT 覆盖率与性能工作自 2026-11-20 起冻结，遇到具体场景再重启
- 已完成：帧分配 / 热点 opcode、GC root 审计、字符串增量拼接、
  启动解析优化（详见第 3 节）

明确保留 VM、不再主动实现：

- 顶层 `DECLARE_PACKAGE` / `DECLARE_STRUCT` / `DECLARE_ENUM`
- 顶层 handler / defer，以及 handler + defer 组合
- variadic / generator 等边缘函数
- OSR / deopt、per-pc liveness

理由：声明与顶层 handler/defer 都是一次性元数据 / 初始化操作，没有热路径；
JIT 编译成本高于执行收益，且顶层 `global scope` 与 handler 记账更容易引入
语义回归。

moving / compacting GC 不引入：

- 只做 GC root 边界审计（已完成）
- 继续优化 frame 分配与热点 opcode（已完成）
- per-pc liveness / OSR / deopt 不因 GC 启动

重启条件（满足其一）：

- 真实负载的 p50/p95 明确退化，且 profiling 指向 JIT 覆盖或生成代码；
- 具体程序的热点落在只有 OSR 才能覆盖的 VM 帧；
- 内存 / 延迟成为明确需求；
- 决定引入类型特化，需要 per-pc liveness / deopt。

重启时先量化再写代码：

```bash
SKI_VM_STATS=1 SKI_JIT_DEBUG=1 ./build/ski <script>
```

关注 `[vm-stats] jit compiled/declined`、`jit declines` 原因、
`[jit] unsupported op` / `reject` 与 `statements compiled`，再对照第 3.5 节
的 JIT 覆盖与缺口决定是否值得投入。

重启时评估：

- per-pc liveness、safepoint 表
- frame reuse / 零帧分配
- OSR / deopt（Handler JIT 已完成）
- 类型特化 / unboxed int / 单态字段与调用缓存内联
- 如仍有收益，再评估 tracing
- asmjit `x86::Compiler` 的 prologue / regalloc 能力

验收：

- `SKI_GC_STRESS` 下无漏根
- JIT/VM 差分测试稳定
- 有明确性能回归门槛

### 2.5 长尾能力与体验（M5；按需）

能力：

- GB18030-2022
- Big5 / Shift_JIS / EUC-JP 等旧编码后端
- Unicode 完整大小写映射与 case folding（已完成）/ grapheme cluster
- HTTP/2 extended CONNECT
- QUIC / HTTP3（按需实现，不排期）：没有明确的移动端/弱网/低握手延迟
  需求前不启动。实现时作为独立可选模块（如 `std.http3` + CMake option），
  不改造现有 TCP 五种运行模式；候选栈为 `ngtcp2` + `nghttp3`，libuv UDP
  只够基础收发，仍需平台 UDP 适配层（pktinfo/ECN/GSO；Windows 用
  `WSARecvMsg` / `WSASendMsg`）。MSYS2 ucrt64 已有对应包，Windows 可行性
  已确认；触发条件和边界见 4.2。
- （暂不做）vendor / workspace
- （暂不做）AOT / 字节码序列化、预编译 stdlib、字节码 ABI 冻结
- `std.kv`：SQLite 单文件默认后端已完成；LevelDB / RocksDB 仅作为可选
  目录后端，暂不实施，不放进 `std.db` 或 `std.cache`

REPL / 工具链体验：

- 可配置缩进宽度
- 同一行连续多个闭合符逐级回退
- 语义高亮：类型、函数、builtin
- 括号匹配
- 签名提示 / hover
- Ctrl-R 历史搜索
- 模糊补全排序
- 多行历史条目

### 2.6 对象抽象、`proto` 与引用模型（M8；阶段 3 已完成）

状态：结构化 `proto`、直接删除 `trait`、struct 内联 `func` 方法、`_`
前缀包私有成员，以及 `ref` / `weak` / GC 接入与 channel payload 拒绝均已
实现；顶层 `impl Type` 保留为补充方法容器。文档同步已完成，剩余工作仅为
Windows x64 MinGW/MSVC CI 发布门槛。

背景与问题：

- 未标注调用按运行时能力工作；原 `trait` 名义式契约设计已移除，当前只保留
  结构化 `proto`，文档已同步修正“动态类型”与鸭子类型的混淆；
- 可选自引用字段可以表达形状，例如 `next: Node?`，但 `struct` 是 COW
  值类型，`a.next = b; b.next = a;` 仍会报
  `recursive value would create a cycle`；
- 普通值互递归 struct 字段仍不支持（`struct A { b: B? }` 会报未知类型名并提示改用
  `ref B?` / `weak B?`）；`ref` / `weak` 字段支持前向互引用；
- `SYNTAX.md` 对 proto 默认方法的描述已统一：支持默认方法和冲突规则；此前
  trait 默认方法的前后矛盾已随 trait 删除一并修正。

产品方向：

- 已确认只保留结构化 `proto`，移除用户层 `trait` / `impl Trait for
  Type`；`impl Type` 保留为具体类型写方法的机制；
- 不把现有 `trait` 直接改成结构化语义，否则会破坏显式契约和已有诊断；
- 不提供 deprecated alias；`trait` 与 `impl Trait for Type` 直接删除，一次性迁移；
- `struct` 体内可直接写 `func` 方法，语法与 `impl Type` 内的方法一致；解析后
  等价于紧随 struct 的隐式 `impl Type`，因此后续顶层 `impl Type` 可以添加
  方法但不能覆盖同名方法，重名仍报 `method repeated <name>`。

`proto` 语义（已实现）：

```ski
import std;
proto Drawable {
  func draw(self);
  func describe(self) { std.console.write("drawable"); }
}

struct Point {}

impl Point {
  func draw(self) { std.console.write("point"); }
}

func render(x: Drawable) { x.draw(); }

render(Point {});   // 有匹配的 draw(self)，自动满足
```

规则：

- 结构化匹配方法名、参数数量、参数类型、`self` 和返回类型；
- 不需要 `impl Drawable for Point`；
- 默认方法保留，具体类型写了同名方法则覆盖；
- 多个 proto 提供同名默认方法且具体类型未覆盖时报错，要求显式写方法；
- `is Proto` 做结构化运行时检查；
- `std.meta.protocols(type)` / `std.meta.implements(type, name)` 同步改为
  结构化语义；
- 如果 `T` 满足 proto，则 `ref T` 也自动满足。

`ref` / `weak` 语义（已实现）：

```ski
import std;
struct Node {
  value: int;
  next: ref Node? = null;   // 强引用，拥有后继
  prev: weak Node? = null;  // 弱引用，只观察前驱
}

let a = ref Node { value: 1 };
let b = ref Node { value: 2 };

a.next = b;       // 强边：a -> b
b.prev = a;       // 弱边：b -> a，不构成所有权环
b.value = 9;
std.console.write(a.next.value);  // 9，引用不是值快照
```

规则：

- `ref T` 是类型化、受 GC 管理的安全指针 / 对象句柄；不做地址运算、
  手工释放或裸指针暴露；
- `T { ... }` 仍是普通值；只有 `ref T { ... }` 创建 GC 管理的引用对象；
- 复制 `ref` 只复制句柄，别名看到同一对象；`let c = a` 不会复制目标；
- `a = b` 是局部变量重新绑定；替换整个目标内容用 `a.* = ...` 或
  `std.ref.set(a, ...)`；
- 通过 `ref` 调用方法时 `self` 绑定为引用，方法内修改持久化；普通值接收者
  仍保持“接收者副本”语义；
- `weak T` 不保活；读取用 `std.ref.upgrade(w)` 得到 `ref T?`，并同期提供
  通用 `?.` 可选链，可写 `b.prev?.value`；
- 弱引用保存 `{id, generation}`，目标释放后 generation 失效，不会误指向
  新对象；
- 跨线程或序列化边界使用 `std.ref.snapshot(r)` 显式得到普通值快照；
- 两个不同类型互引用时用 `ref T?` / `weak T?`，普通值字段必须是已声明类型；
- `_` 前缀字段/方法是包私有成员，定义所在包内的函数和方法可直接访问。

GC 接入（已实现）：

- 现有 `collect_cycles()` 已具备 tracing 骨架：`gc_roots` / thread root
  visitor、`for_each_value_child()` 递归 mark、upvalue cell 的 epoch sweep、
  thread 模块的 userdata 图 collector；不另起一套全值 GC；
- 新增 `ref_object` 注册表，作为现有 collector 的一类新 sweep 目标；
- GC mark 沿强 `ref` 边走，不沿 `weak` 边走；
- `value_reaches_any()` 的值环检查在 `T_ref` 边界停止：普通 `struct` /
  `list` / `dict` 值环仍拒绝，强引用对象环交给 GC；
- `freeval(ref)` 只释放句柄包装，不直接释放目标对象；
- sweep 未标记 `ref_object` 时先断开其普通值字段，再 `freeval()`，最后递增
  generation 使弱引用失效；
- 触发条件在现有语句数 / scope 增长阈值之外增加 ref 分配计数；
  `SKI_GC_STRESS` 覆盖该路径；
- 已确认 `ref` / `weak` 不可跨线程发送：ref heap 严格线程本地，不做共享
  ref heap、跨线程 GC root、锁或 generation 迁移；
- 跨线程唯一入口是 channel；在 `thread_channel.cpp` 的
  `validate_data_value()` 中拒绝 `T_ref` / weak payload，递归容器中的 ref
  一并拒绝，错误提示引导使用 `std.ref.snapshot()` 或 `std.arena` id；
- `std.arena` store 是值语义，发送 `(store, id)` 得到接收线程自己的快照，
  不表示共享可变状态；需要共享状态时使用 owner 线程 + 消息协议；
- `ref` 对象析构发生在 GC safepoint，不作为立即释放语义承诺。

阶段与验收：

1. ~~修 `SYNTAX.md` / `docs/tutorial.md` 的 trait 默认方法矛盾，并补
   “动态调用看运行时能力，接口看显式/结构化契约”的说明~~（已完成）；
2. ~~新增 `protocol`，一次性迁移测试、stdlib、LSP 和文档，并删除 `trait` /
   `impl Trait for Type`~~（已完成）；
3. ~~允许 `struct` 体内直接定义 `func` 方法；顶层 `impl Type` 仍可继续添加
   方法，二者共用方法命名空间且重名报错~~（已完成）；
4. ~~实现 `ref` / `weak` 内部值、`std.ref` API、通用 `?.` 可选链、GC sweep
   与 channel payload 拒绝~~（已完成）；
5. 验收：强引用环可被回收，weak 在目标释放后升级为 `null`，普通值环仍
   被拒绝，channel 发送 `ref` / weak（含嵌套）报错且 snapshot 可发送，
   `SKI_GC_STRESS` 无漏根，JIT/VM 差分与语言核心测试稳定。

阶段 2 验收已通过：结构化签名匹配、默认方法覆盖与冲突、`is Proto`、
`std.meta.protocols` / `implements`，以及 AST/VM/JIT 与线程 transfer 差分均稳定。

阶段 3 验收已通过：`ref` 别名与替换、ref 方法、proto 转发、`?.`、
强环 sweep / weak 失效、普通值环拒绝、channel 嵌套拒绝与 snapshot 发送，
在 AST / VM / JIT 与 `SKI_GC_STRESS` 下一致。

### 2.7 Channel 模型调整（M8；阶段 1 已完成）

状态：已确认以 duplex 端点对为唯一 Channel 模型；删除旧共享队列，不做兼容别名。阶段 1（端点对迁移）已实现。

背景与问题：

- 原 `std.thread.Channel` 是无方向共享队列，`std.thread.duplex` 是有方向
  端点对；两者是两个独立 userdata 类型；
- 现有跨线程用法主要是请求 / 响应、signal / reply，本身就带方向；共享队列
  的方向完全靠约定，容易误用；
- `broadcast` 的“多消费者共享队列”语义没有实际用户场景，测试中只有一处；
- 之前确定的“跨线程只能通过 channel + owner 线程消息协议”更贴近端点对模型。

新模型：

```ski
import std;
let ends = std.thread.Channel(2);
let parent = ends[0];
let child = ends[1];

parent.send(req);        // parent -> child
let res = parent.recv(); // parent <- child

child.send(evt);         // child -> parent
let got = parent.recv();
```

规则：

- `std.thread.Channel(n)` 返回一对有方向端点（`parent` / `child`）；
- 单向通信只使用其中一个方向，不再需要单独的共享队列类型；
- 每条 lane 对应一个 `channel_state`；`capacity == 0` rendezvous 与
  `-1` unbounded 对每条 lane 生效，放开原 duplex 的 `>= 1` 限制；
- `send` / `try_send` 沿 out 方向，`recv` / `try_recv` 沿 in 方向；
  `close_send` / `close_recv` 保留，`close()` 关闭该端点的两个方向；
- `select` 接受 endpoint，使用 in 方向；`broadcast` 重定义为“向一组
  endpoint 的 out 方向各发一份”，不再表示多消费者共享队列；
- `Message.handles` 携带 endpoint；`spawn_script` 的 `options.channel` 创建
  端点对，子端注入 `ctx.handles["channel"]`，父端通过 `thread.channel` 访问；
  旧 `spawn_script_with_channel` / `spawn_script_with_duplex` 已删除；
- `std.thread.pool` 与 process result channel 内部改用端点对，脚本侧
  `pool.submit` / `join` 不变；
- 删除旧 `thread_channel` 共享队列 userdata、旧 `unbounded_channel` 等兼容
  名，以及 `thread_duplex` 独立类型名；脚本可见类型统一为一种 endpoint；
- `proto` 落地后可定义通用 `Endpoint` 协议（`send` / `recv` / `try_*`），
  但不是合并类型的必经步骤；
- 与 `ref` 边界一致：`validate_data_value()` 继续拒绝 `ref` / weak payload
  （含嵌套），channel / endpoint 句柄只放在 `handles`。

阶段与验收（阶段 1 已完成）：

1. 实现统一 endpoint 内部表示（in / out lane + peer），底层复用
   `channel_state` 作为每条 lane 的队列；
2. 一次性迁移 spawn helpers、select / broadcast、pool、文档、测试与 LSP，
   删除旧共享队列 API 和两个 userdata meta 名；
3. 验收：请求 / 响应双向通路、半关闭、rendezvous / unbounded、`select`
   和重定义后的 `broadcast`、channel 发送 `ref` / weak 报错均通过。

### 2.8 用户自定义宏与保留字清理（M11，P1 / P2 / P3.1 / P4 / P5.1–P5.5 已完成）

方向：宏继续是 AST 级、受限、hygienic、在 typecheck 前展开的静态模板；不引入
文本宏、编译期任意执行、类型内省、一等宏值或泛型语法生成。低风险 contextual
keyword（`in` / `export` / `import` / `package` / `include`）已完成。其余按
“文档一致性 → 内置值 / 内置宏默认化 → 任务语法 → 用户宏 → 高风险 contextual”
的顺序推进，详见 macros_user_defined.md（历史设计文档已删除） 第 10 节。

阶段：

1. **P1.1（已完成）** 协议声明关键字 `protocol` 重命名为 `proto`，作为全局保留字；
   泛型约束列表里的 `proto` / `type` 保持 contextual 标记，反射 kind 字符串同步改为
   `"proto"`；不保留 `"protocol"` 别名。
2. **P1.2（已完成）** 值/类型的 selective import：`import {name} from pkg;`，
   `from` 为 contextual keyword；formatter / lint / LSP、文档与测试已同步，
   check-only 工具不执行被导入的包。
3. **P2.1（已完成，后续清理）** `std` 成为语言级默认根绑定，默认裸值只保留
   `list` / `dict` / `input` / `print` / `println`；`len` / `iter!` 已移除，
   `range` → `std.utils.range`，类型内省 → `std.type.*`；lexer 不再发
   `SKI_TOK_BUILTIN`；解析优先级为局部绑定 > 显式 import > 默认根绑定。
4. **P2.2（已完成）** 内置宏改为 parser 侧默认宏绑定，保留的裸名映射到
   `std.result.capture!` / `std.error.*!` / `std.task.wait!` 等规范路径；
   `fail` / `recover` / `pass` / `wait` 的规范形式改为宏，旧关键字形式与 `iter!`
   已移除，迭代统一用 `x.iter()`；
   追加 `name!` 与 `name! x` 两种宏简写；用户宏可遮蔽裸名。
5. **P2.3（已完成，后续恢复）** `list` / `dict` 是默认根绑定，规范路径为
   `std.list.new` / `std.dict.new`；`list(x)` / `dict(x)` 解析为对应构造器，
   值作用域可遮蔽且类型命名空间保持独立；不做 `list!` / `dict!` / `try!`。
6. **P3.1（已完成）** `wait` 退出保留字，`launch` / `await` 改为表达式
    起始 contextual keyword，`wait` 只作普通标识符，
   `await f()` 等价 `std.task.wait!(launch f())`，要求后面是调用表达式，保留 `on error`
   语义；postfix 优先级高于前缀，`.` 后仍是普通名字。
7. **P4（已完成）** 用户宏 v1 一次落地：`macro` 声明、`expr` / `ident` / 尾部
   `expr...` / 尾部 `block`、同文件声明先于使用、hygiene、嵌套调用和递归禁止。
8. **P4.3（已完成）** `export macro` 与 `import {name!} from pkg;`（含 alias）落地；
   宏与值/类型命名空间隔离、定义点宏表快照、跨包 hygiene、循环检测、parse-only
   包读取与测试矩阵均已完成；引号形式的外部 module 宏导入暂不支持。
9. **P5.1（已完成）** `on` / `error` 改为 handler-scoped contextual，保留 `%prec ON`；
   `std.log.log!` / 用户宏走普通 `NAME MACRO_BANG` 路径，`type error` 走类型命名空间。
10. **P5.2（已完成）** `as` contextual：cast、import 别名与模式绑定位置为分隔符，其他位置仍是普通标识符。
11. **P5.3（已完成）** `ref` contextual：`ref(x)`、`ref Point { ... }` 与 `ref T` 前缀保持，其他位置仍是普通标识符。
12. **P5.4（已完成）** `weak` contextual：只在 `weak T` 类型前缀位置作为关键字，其他位置仍是普通标识符。
13. **P5.5（已完成）** `is` contextual：只在 `expr is T` / `case is T` 类型测试位置作为运算符，其他位置仍是普通标识符。

验收：每阶段保持第一批宏与全量测试全绿；`tools/check_docs_sync.py` 通过；
遮蔽规则统一为“局部绑定 / 同文件用户宏 > 显式 import > 默认 import”，类型命名
空间保持独立。
设计细节见 macros_user_defined.md（历史设计文档已删除）。

#### 后续计划：宏与泛型结合（G1–G6 已完成）

M11 继续保持“宏不替代泛型声明”的边界。当前可用组合是：模板里可以写字面显式泛型
应用（`Box[int] { ... }` / `f[int](...)`），parser 在宏定义点捕获实参；宏也可以用
`type` 片段填充这些实参（`Box[#T]` / `f[#T](...)` / `Box[list[#T]]`），展开时把
调用点已有类型名替换进捕获的 AST。宏仍不得生成类型参数、类型约束或泛型声明，
也不做类型计算或类型内省。G1–G6 按以下顺序推进：

1. **G1 AST 化泛型实参（已完成）**：parser 一次解析显式类型实参并存入 AST；
   typechecker 不再从原始源码文本恢复 `Box[int]` / `f[int](...)` / `let g = f[int]`
   的实参。AST 节点同时保存源码位置和解析错误，用户宏 clone 会复制这些信息。
2. **G2 受限 `type` 片段（已完成）**：在现有 `expr` / `ident` / `expr...` / `block` 之外
   增加只出现在类型位置的 `T: type`；片段按类型命名空间解析并参与 hygiene：
   调用点传入的名字保留调用点拼写与 import 别名，模板内字面类型名按定义点解析。
   `proto` 名称（`Drawable`、`pkg.Keyed`）作为类型命名空间实体一并支持：可用于
    类型标注与 `is #T`；`[V proto Drawable]` 在普通源码继续可用。G2 自身不引入
    泛型实参片段，`Box[#P]` / `f[#T](...)` 在 G6 中按类型位置替换规则放开。
    `Hashable` / `Iterable` 等 proto 约束仍需专用约束片段，不混入 `type` 片段。
     复合类型实参用显式 `type(...)` 包装（`type(list[int])`、`type((int) -> int)`）；
     它只切换 parser 到类型语法，不扩展为表达式包装或编译期执行。
3. **G3 宏类型参数边界（已完成）**：在定义期固化“宏不替代泛型声明”的边界，不新增
   语法。模板体不得生成 `struct` / `enum` / `proto` / `impl` 或具名 `func` 声明
   （`macro template cannot generate declarations`）。字面显式泛型应用
   （`f[int](...)` / `let g = f[int]` / `Box[int] { ... }`）允许，实参由 parser 在
   定义点捕获并通过 AST clone 复制。此时 `type` 片段放进泛型实参仍被拒绝，
   该限制由 G6 放开。
   `impl Box[int]` 本身在 parser 阶段就是语法错误。类型片段不能进入反射 builtin
   （`std.type.kind_of(#T)` 等报
   `type fragment cannot be used as a value or name`），不做类型计算或类型内省。
   限制只针对模板体：调用点已有的泛型值仍可经 `expr` 片段传入，匿名函数表达式
   仍可作为普通表达式出现在模板里。
4. **G4 工具链与双后端同步（已完成）**：formatter 覆盖 `T: type`、类型位置 `#T`
   的 nullable / `ref` / `weak` / `as` / `is` / 函数签名形态并保持幂等；LSP 格式化
   校验与 `ski fmt` 一样只做语法检查。lint 对未使用片段给出定义点 warning，
   非法片段位置仍为定义点 error。宏展开诊断同时携带调用点（主位置）与模板定义点
   （related information），lint JSON 与 LSP `relatedInformation` 均输出。LSP 支持
   本地宏名补全、签名 hover、调用点到声明的跳转，以及 selective import 宏别名的
   补全与 hover。新增运行时测试覆盖 `#T?` / `ref #T` / `weak #T` / 函数参数与返回
   类型，并补齐三条 VM/JIT differential case。
5. **G5 保持核心约束（已完成）**：继续 parse-before-typecheck、AST 级受限模板、
   hygienic、声明先于使用；不引入文本宏、编译期任意执行、反射/类型内省、一等宏值
   或宏递归。新增负例确认字符串/注释里的宏调用文本不会被替换、未调用模板既不会
   执行也不会触发类型检查、宏名不能作为一等值使用，并补齐 `enum` / `proto`
   声明、`type_name` 反射入口与片段位置误用；与已有的 hygiene、声明先于使用、
   递归禁止、模板声明与非法泛型语法禁止、类型片段非法位置测试一起构成 G5 验收矩阵。
6. **G6 `type` 片段进入泛型实参（已完成）**：宏模板可以把调用点已有的类型名放进
   显式泛型实参：`f[#T](...)` / `let g = f[#T]` / `Box[#T] { ... }` /
   `Option[#T].Some` / `let x: Box[#T]`，包括 `Box[list[#T]]` 这类嵌套组合。
   实参仍由 parser 在宏定义点捕获进 AST；展开时对捕获的类型图递归替换占位符，
   不回读源码，也不生成类型参数、约束、泛型声明或类型计算。宏生成的显式泛型应用
   仍走普通 typechecker 约束检查，不满足声明约束的实参照常报错；错误片段位置和非
   `type` 片段仍报 `macro fragment cannot be used here`。

### 2.9 操作符重载（O0–O4 已完成）

状态：**O0–O4 已完成**。当前语言已支持用户类型的算术、相等与比较运算符重载，
标准库默认排序与 `min` / `max` 也会使用 `Comparable.op_cmp`。本节记录已确认的
分阶段设计。

方向：先补 proto 约束基础设施和标准协议，再把运算符在 typecheck 期重写为普通方法
调用。保持 parser 的优先级/结合性不变，不新增 AST 节点或 opcode；AST eval、VM、JIT
复用现有 `CallMethod` 分派。

已确认决策：

- 从 proto 约束开始，不采用新语法或宏 `operator` 片段；
- 标准协议放在新包 `std.ops`，都是普通结构式 proto，不设置 `builtin_kind`；
- 方法名用 `op_add` / `op_sub` / … / `op_eq` / `op_cmp`，不复用 `key_eq`；
- `Comparable` 用单一 `func op_cmp(self, rhs: R): int`，不拆成四个比较方法；
- `std.ops.Equatable` 与算术协议同批定义，但相等/比较运算符晚于算术运算符接线；
  它与 `std.dict_key.KeyEquatable` 是不同协议；
- `KeyEquatable.key_eq` 继续只服务 dict/set，且不改变普通 `==`；
- `op_eq` 不自动作为 dict/set key 相等；需要复用时由用户显式让 `key_eq`
  委托 `op_eq`，并继续由 `dict_hash` 保证 hash 一致性；
- 标准库 `std.list.sort` / `std.list.sort_desc` 和 `std.math.min` / `std.math.max`
  在全部参数为 Comparable 用户值时使用 `op_cmp`；显式比较器仍然优先，内置数值、
  字符串与 NaN 语义不变；
- 不支持 `any` 动态重载、复合赋值、下标、`++` / `--`、链式比较或宏生成重载方法。

阶段：

1. **O0 自引用 proto 约束（已完成）**：`[T proto Add[T, T]]` / `[T proto Keyed[T]]` 已生效。
   parser 在解析泛型参数约束时把当前参数名识别为类型变量；typecheck 在函数调用、
   泛型实例化、显式类型实参和默认类型校验时用实际 bindings 替换约束里的类型变量。
   不改运算符语义，只补正例/负例测试。
2. **O1 标准 operator proto（已完成）**：新增 `std.ops`，定义
   `Add[R, O]` / `Sub[R, O]` / `Mul[R, O]` / `Div[R, O]` / `Mod[R, O]`，以及
   `Equatable[R]`（`std.ops.Equatable`）的 `op_eq` 与 `Comparable[R]` 的 `op_cmp`。
   协议通过显式 import 进入泛型约束；只定义协议和文档，不改任何表达式行为。
3. **O2 算术运算符接线（已完成）**：`+ - * / %` 在左操作数为已知 struct/enum 且
   有对应方法时，由 typecheck 重写成 `a.op_add(b)` 等调用；内置类型仍走原
   fast path。静态检查返回方法声明类型；AST / VM / JIT 复用现有 `CallMethod`
   分派，differential 验证三路一致。
4. **O3 相等与比较接线（已完成）**：`a == b` / `a != b` 走 `std.ops.Equatable.op_eq`
   （`!=` 取反），`< <= > >=` 由 `Comparable.op_cmp` 的符号推导；类型检查要求
   `op_eq` 返回 `bool`、`op_cmp` 返回 `int`。内置数值、字符串和 NaN 语义保持
   不变；`pattern`、`list.contains`、dict/set key 判定继续使用各自的既有相等逻辑。
5. **O4 标准库算法接线（已完成）**：`std.list.sort` / `std.list.sort_desc` 和
   `std.math.min` / `std.math.max` 在全部参数为 Comparable 用户值时调用
   `op_cmp`，运行时要求它返回 `int`；显式比较器优先。内置数值、字符串与 NaN
   语义保持不变，AST / VM / JIT 通过同一 builtin 路径保持一致。

验收：每阶段保持全量测试与 VM/JIT differential 全绿，`tools/check_docs_sync.py`
与 `git diff --check` 通过；新增文档需同步 `SYNTAX.md`、`docs/tutorial.md`、
`docs/stdlib.md`。

---

## 3. 已完成基线与技术记录

### 3.1 语言与运行时

- 词法、语法、类型检查、AST/VM 双后端
- `pair` / `tuple`：字面量要求 `(a, b)`，`(a, b)` 可用于 let/const、
  函数参数和 match；带注解的值在运行时校验不可变性与 arity
- `dict` / `set` 支持 float key：NaN 拒绝，`-0.0` 归一化，整数值 float
  与同值 int 等价
- 10 种复合赋值运算符；静态检查按运算符推导结果类型，JIT 覆盖
  param / index 目标
- 默认类型检查启用时，`for ... in std.utils.range(...)` 的参数是编译期整数常量表达式
  时走计数循环，不物化 list；`std.utils.range()` 在其他上下文仍返回 list
- task / generator、线程、Channel
- `std.task.wait!(e)` task 等待宏：等价于 `e.wait()`，支持 `std.task.wait!(launch f())`；
  `.` 后的关键字与内置名按普通成员名解析
- `launch` 遵循 `.` 的优先级，作用于完整调用链；`launch f().wait()` 解析为
  `launch (f().wait())`，不再隐式下钻到 `f()`
- HTTP/1.1、HTTP/2、WebSocket、TLS、FFI
- Unicode 标识符、NFC、归一化 quick-check、完整大小写映射与折叠、
  常见源文件编码
- GBK / GB18030-2005 编解码
- `error` 值保留抛出点位置与调用栈，支持 `std.error.location` /
  `trace` / `format_trace`
- `std.log` 结构化日志：级别过滤、text/JSON、stderr/stdout/file、
  自定义 writer
- `std.kv` 嵌入式 KV：SQLite 单文件默认后端，BLOB key/value、prefix scan、
  count / clear

### 3.2 工具链、REPL 与 LSP

工具链：

- `ski lint`、`ski fmt`、`ski lsp --stdio`
- VS Code / Vim / Neovim 接入
- diagnostics / completion / hover / definition / document symbol 基础能力
- GitHub Actions CI：Valkey / PostgreSQL / MySQL 集成服务与全量 ctest

REPL：

- 历史、行编辑、Windows 控制台编辑
- 词法高亮
- Tab 补全：关键字 / REPL 命令 / 全局符号 / `std.*`
- 自动缩进、闭合符回退

REPL / LSP 体验统一（M2，已完成）：

- 共享 `completion_index`
- REPL struct 字段补全
- REPL `:load` 路径补全
- 补全候选弹窗 / 分栏（方向键或 Ctrl-P/N 选择，Tab 接受，Esc/Ctrl-G 关闭）
- 长行水平滚动
- 运算符/逗号 continuation 缩进
- LSP incremental sync / debounce
- resolution-only import 校验（基于 `ski.mod` + 缓存 manifest）

### 3.3 包管理

- `ski.mod` / `ski.sum`
- `ski get` / `ski build`
- MVS、菱形依赖、`/vN`
- checksum 硬校验、`--force`
- 项目锁、缓存锁、模块锁
- `mod clean` / `mod verify` / `mod download` / `mod tidy`
- `get --offline`
- 原子写入 `ski.mod` / `ski.sum`
- 运行时模块加载持有缓存共享锁

### 3.4 数据库、缓存与 KV

- `std.db`：SQLite / PostgreSQL / MySQL / MariaDB、migration、连接池
- `std.cache`（M7，已完成）：
  - 独立 Redis / Valkey 客户端，不并入 `std.db`，避免与 SQL 事务、
    结果集、参数绑定模型混合
  - `cache.drivers()`、`cache.open("redis://...")` /
    `open("valkey://...")` / `rediss://` / `valkeys://`
  - `get` / `set` / `delete` / `exists` / `incr` / `expire` / `ttl` /
    `pttl` / `incr_window` / `ping` / `close`；`set` 支持 TTL、NX、XX
  - 值支持 string / bytes，保持二进制安全
  - AUTH、TLS、DB index、连接 / 读写超时；单句柄串行访问
  - 纯 Ski 内嵌包 `lib/std/cache.ski`，RESP2 基于 `std.net` /
    `std.tls`，不引入外部客户端库或额外 CMake 开关
  - Session store 与限流共享 store 已接入；默认仍是进程内 store
  - Redis 8.0 集成覆盖协议、二进制值、TTL、NX/XX、AUTH；Valkey 使用同一
    RESP2 协议，独立 CI 服务按需补
  - 默认测试在未设置 `SKI_TEST_REDIS_DSN` 时跳过外部服务，集成测试
    显式启用
- `std.kv`：SQLite 单文件、BLOB key/value、prefix scan、count / clear

### 3.5 JIT / VM / Native 基线

- baseline JIT、Win64 ABI、GC root map 第一版
- `SKI_GC_STRESS`、尾调用 trampoline
- benchmark 改为进程内稳态计时（`SKI_BENCH_MS`），排除启动和 JIT 编译
- 函数调用帧不再复制函数名/源路径（改为 intern 指针）
- JIT 在 Linux 与 Windows 上收益一致（fib 约 5x，overall 1.5–3.5x）
- `obj.method(args)` 使用 `CALL_METHOD` 快路径，VM 的 method 调用已快于 AST
- `std.list.builder` / `std.string.builder`，以及
  `xs = std.list.append(xs, v)` 的 COW 原地增长
- JIT 运行时默认启用；`SKI_JIT_TOP_LEVEL=0` 关闭顶层语句 JIT；
  `SKI_JIT_THRESHOLD` 默认 100 次调用
- 含回边（循环）的函数在首次调用即编译；`SKI_JIT_LOOPS=0` 可关闭
- JIT 支持闭包 / upvalue、名字模式局部变量、`for-in` 迭代器、enum、
  `fail`、`on error` handler、`defer`、常规顶层语句（`IMPORT` /
  `BIND_FUNC` / 循环 / 调用）、builtin 回调（map/filter/sort/reduce/
  compose/task）；顶层声明与 handler + defer 组合仍回退 VM
- `std.ffi`、plugin async ABI v2、source-native module MVP、
  `SKI_ALLOW_NATIVE`；check-only 模式下禁止加载/执行 native

### 3.6 热点 opcode / frame 分配（已完成）

VM fast frame 的每调用开销：

- `proto_can_frame` 从“每次调用扫描整段字节码”改为编译器写入的
  `fast_frame_blocked` 标志
- 纯 slot/param 帧不再分配函数级 scope；块作用域在没有名字、闭包、
  handler、defer、pattern、iterator 时也不物化（`PushScope`/`PopScope`
  成对跳过）
- `LoadGlobal` 的模块名回退改为从函数定义时的 closure 作用域解析，
  不再依赖动态调用链，从而允许更多帧省略 scope；全局/名字查找增加
  frame-local IC
- 只在 package/source 真正变化时保存/恢复诊断名字，避免每次调用复制
  两个 `std::string`
- `caller_source` 的 intern 查找移到确认进入 fast frame 之后

顺带修复：嵌套闭包内同名参数捕获错误。VM 的 `capture_upvalue` 优先返回
`def->upvalues` 中的继承 cell，导致同名参数被外层变量替换；现在参数、
本地 slot 与当前函数作用域内的符号优先于继承 cell。

实测（Windows，`bench_min` min-of-9，数值随机器状态有 ±5% 波动）：

```text
fib        约 1.16s → 约 0.75s
call       约 1.21s → 约 0.72s

bench_vm VM（改前 → 改后，约值）
slot 0.371→0.205   fib 1.149→0.78   call 1.180→0.74
field 0.569→0.42   method 0.420→0.30  global 0.389→0.26
index 0.537→0.40   index_write 0.421→0.32  scope 0.353→0.21
pattern 0.735→0.67
```

VM 现在在所有 `bench_vm` 用例上都快于 AST（VM/AST ratio 0.36–0.90）。

测试补充：`tests/cases/runtime.py` 增加循环块作用域遮蔽、`for` 循环变量
遮蔽、嵌套闭包参数按调用捕获。

已知（既有问题，不在测试矩阵内）：`SKI_VM_SLOT_POOL=0` 与嵌套闭包组合时
VM 会丢失全局定义；该开关仅用于对比调试，默认路径不受影响。

### 3.7 GC root 边界审计（已完成）

根来源清单：

- scope 树：`global_scope`、`current`、`restore_stack`、`scope->ret`
- `eval_context.control_value`
- VM frame：operand stack、param/slot 符号与直接值、open upvalue cell、
  `current_def` 的 upvalue、iterator、defer scope、快帧 `SavedVmState`
- JIT frame：整个 value slot 数组（`ski_jit_push_roots`）
- 挂起 fiber：scope 树、其 `gc_roots`、yield/final/error/resume 值
- task 注册表、struct 方法表、FFI callback / logger userdata
- userdata 的 `for_each_child`：原生 owner 长期持有的脚本值
- 全局 native queue visitor：posted callback、FFI 跨线程队列与 thread channel
  缓冲中的脚本值
- 显式 `gc_root_scope`（C++ 局部值的临时根）

审计修复：

- 新增 `gc_root_scope`：builtin 在回调期间只存在于 C++ 局部变量里的值必须
  显式登记，否则 cycle collector 会清掉其闭包 scope
- `call_value_args` 统一把 callee 与实参登记为根，覆盖 compose/pipe/partial、
  `std.result.capture`、log writer、heap comparator 等回调入口
- AST 直接调用路径（`callvalue`、`launch_value`、builtin/method 调用）也在
  实参求值期间登记 callee 与 growing arg vector，避免嵌套 VM/JIT 调用触发的
  cycle collection 清掉尚未传入的闭包实参
- JIT method helper 在嵌套调用返回前保留 receiver，避免已释放的 receiver
  仍留在被 GC 根化的 value slot 中
- `std.list.map/filter/reduce/unique_by/group_by/sort_by/top_k/sort` 的累加器
  与 key 缓存登记为根（`result` list、accumulator、keys、working copy）
- lazy iterator / generator 参数这类只存在于 C++ 捕获里的值通过
  `generator_attach_roots` 挂到 generator 值上（持有引用，generator 销毁时
  释放），覆盖 `std.iter.map/filter` 与生成器实参
- http / http2 serve 任务与 thread pool worker 在任务 / worker 生命周期内
  登记 handler 与 `on_request_body`
- JIT 尾调用 trampoline 在每次进入 callee 前登记 pending callee 与实参
- 长期持有脚本值的 userdata（`list_builder`、`db.pool`、`process_io`、
  `worker_pool` / `worker_job`、process/thread HTTP server）补上
  `for_each_child`；分离出去的 native method 通过 `get_field_with_self`
  拿到实际 receiver，再由 `native_add_child` 保持该 userdata 存活，避免
  “method 还在、owner 已不可见”以及临时 userdata 的悬空 back-reference
- `native_async.post_callback` 队列由全局 visitor 标记 callee 与实参；
  queued FFI callback 同时标记脚本函数与 `keepalive` 中的脚本值；队列项会被
  `dupval` 后 pin 到本次 collector，避免跨线程排空时读到已释放值
- `thread.Message` / Channel 缓冲由全局 visitor 暴露给主 collector，
  message userdata 本身也补上 `for_each_child`

验证：

- `tests/test_gc_roots.cpp`：guard 存在时闭包 scope 存活，guard 销毁后可回收
- `tests/gc_stress.py`：在 `SKI_GC_STRESS=1` 下覆盖 map/filter/reduce/
  unique_by/sort/top_k/group_by/compose/capture、lazy iterator 与 generator
  实参、`list_builder` / `db.pool` 的 C++ owner 与脱离 owner 的 native
  method，VM 与 JIT 各跑一遍
- native module 测试覆盖 `post_callback` 排队期间闭包捕获值的存活；
  `worker_vm_stress` 在 JIT + GC stress 下覆盖跨线程队列的 pin 快照

剩余边界（已知且明确）：

- 长期存活的 builtin 回调（http / http2 serve handler、thread pool worker）
  在任务 / worker 生命周期内由 `gc_root_scope` 登记，调用间隙也不会被清理
- JIT 尾调用 trampoline 在进入下一个 callee 前登记 pending callee 与实参
- FFI callback 在排队与执行期间由全局 visitor 标记脚本函数；脚本侧仍应保留
  callback userdata，否则队列排空后该回调不再可复用
- 新增“C++ 长期持有脚本值”的代码必须实现 userdata visitor 或注册全局
  queue visitor，不能依赖调用时临时根
- `thread.Message` / Channel endpoint 载荷仍不允许函数值；缓冲中的消息与
  userdata 子值只对主 collector 可见，handle 环仍由 thread collector 处理
- per-pc liveness / safepoint 表仍未做，属于 moving GC 前置工作

已知问题：在单条顶层语句内的长循环中创建闭包时，`scope ↔ closure` 环只能
等 cycle collector 在语句边界回收，循环期间 `all_scopes` 持续增长。
`register_scope` 原先固定在 4096 触发全量 prune，导致每次 push 都扫描整个
列表，表现为二次复杂度（40k 次闭包创建约 2.2s）。现已把 prune 触发阈值改为
几何增长（每次扫描后取 `max(4096, size * 2)`），40k 次闭包创建降到约 36ms，
10k/20k/40k 呈线性（VM 与 AST 相同）。残留：单条语句内的峰值内存仍随累计
闭包数线性增长，后续可在循环回边加入低频 cycle collection 来收敛。

### 3.8 字符串增量拼接（已完成）

目标：让 `s = s + expr` 在 VM/JIT 下变成 O(1) 摊销，语义保持不变。

原问题：

```cpp
struct string_value_t {
    char *value;                              // 指向 storage->c_str()
    std::shared_ptr<const std::string> storage;
};
```

原 `storage` 不可变且可共享；追加后 `c_str()` 可能重新分配，只更新栈上的
副本会让另一个变量持有悬空 `value` 指针。

实现（路线 1）：

- `storage` 改为可写 `shared_ptr<std::string>`，`value` 仍指向 `storage->data()`
- 新增 `STRING_APPEND_SELF`：目标是 string 且 buffer 无额外别名时原地
  `append`；有别名时先 COW 复制
- 赋值 helper（symbol / slot / param / upvalue）在释放旧值前同步旧值的
  `value` 缓存，避免重新分配后悬空
- AST 后端实现等价路径（只对 symbol 目标生效，COW 阈值相应收紧）
- JIT 通过 `ski_jit_string_append_self` helper 支持该指令

实测（100k 次）：

```text
import std;
改前 s = s + "x"           680 ms
改后 VM / AST              20–26 ms
std.string.builder          29 ms
```

风险与约束：

- `value` 是缓存指针；任何原地修改都必须同步所有已知共享者
- 字符串会进入序列化、FFI 和跨线程边界，表示变更影响面大
- AST 的 COW 阈值与 VM 不同（无栈副本时只允许 1 个 owner）

### 3.9 启动解析优化（已完成）

已完成：`SKI_STARTUP_STATS` + `tools/startup_profile.py`、去掉
`tmpfile()`、跳过内嵌 std 包类型检查、避免入口目录的 eager
`weakly_canonical()`、AST arena 和内存输入 fast path。Windows
RelWithDebInfo 下空脚本 `main()` 约 0.4 ms，`import std` 约 0.85 ms，
`import std.web` 约 1.55 ms。

`import std.web` 的剩余成本大致为：解析 + 包求值约 0.78 ms、`std` 命名空间
约 0.09 ms、adapter 约 0.17 ms。**解析器优化只影响冷启动，不影响 HTTP
请求解析或请求处理热路径。**

1. **AST arena**
   - `ast.cpp` 的节点改由 size-class arena 分配；`treefree` 通过
     `ast_node_free()` 归还，节点不再逐次 `malloc` / `free`
   - 块来自进程级 64 KiB chunk，按线程 free list 复用；chunk 保持到进程
     退出，以支持跨线程释放且不需要每次加锁
   - `SKI_AST_ARENA=0` 可回退到逐节点 `malloc`，用于排查
   - 实测（Windows RelWithDebInfo，60 次中位数）：`parse std.web`
     0.83 → 0.80 ms，`parse std.auth` 0.94 → 0.89 ms，
     `parse std.cache` 0.92 → 0.86 ms；整体 `main()` 下降约 0.03–0.06 ms
   - 结论：分配不是主要瓶颈，收益低于原估计；保留该实现，但不再扩展
2. **内存输入 fast path**
   - 内存输入不再把每行复制到 `input_line`：`input_line` 直接引用源缓冲区，
     `YY_INPUT` 从视图读取
   - `diag_record_line` 接受 `string_view`，去掉中间 `std::string` 拷贝
   - scanner checkpoint 保存/恢复行视图，嵌套解析和 REPL 路径不变
   - 实测：`parse std.web` 0.80 → 0.78 ms，`std.auth` 0.89 → 0.87 ms，
     `std.cache` 0.86 → 0.84 ms；`main()` 再降约 0.02–0.03 ms
   - 结论：解析和诊断行存储仍是剩余成本；除非冷启动成为硬指标，否则
     不再继续拆分 `read_input_line` / `source_lines`

---

## 4. 决策记录

### 4.1 已决定

- `std.net` 句柄类型与 API 命名的破坏性重构已实施，方案与迁移表见
  network-api-refactor.md（历史设计文档已删除） 和
  [`migration.md`](migration.md)。
- `std` 文件操作 API 的系统性归一化：已按
  file-api-refactor.md（历史设计文档已删除） 的七个提交执行完成，方案与旧名迁移表见该文档。
  本次重构完成后，按该文档“本次重构完成后的后续计划”依次推进文件型配置字段归一化、
  标准流异步能力补齐、控制台辅助 API 归属、`std.kv` 协议补齐、文件监听 API 和
  `std.config` 独立库；六项均已完成，JSON 分层配置与基于 `std.fs.watch`
  的 `watch` 重载均已落地。格式扩展不在本轮范围：TOML / YAML / INI
  未来通过注册式 format handler 按需接入，XML 单列为独立计划。

- `SKI_JIT` 运行时默认开启（JIT 构建）；`SKI_JIT=0` 保留 kill switch。
- pair/tuple 字面量要求 `(a, b)`，可用于 let/const、函数参数和 match；
  运行时校验不可变性与 arity。`[a, b]` 保持宽松的依据是结构化读取：
  它只按位置读取元素并创建新绑定，不改写源 tuple；因此
  `let l: list[int] = (1, 2);` 仍被 checker 拒绝。
- `std.task.wait!(e)` 等待宏（2026-11-22 引入，后续移除裸 `wait` 关键字）：
  等价于 `e.wait()`，要求 `e: task[T]` 并返回 `T`；
  `std.task.wait!(launch f())` 合法。`.` 后的名字按普通成员解析，因此
  `t.wait()`、`std.task.wait`、`std.regex.match`、枚举变体和 import 路径均无需特判。
  非 task 操作数在类型检查阶段报 `wait expects a task, got <type>`；
  `any` / 泛型 / union 保持宽松。不做：超时版宏参数、`wait all` / `wait any`、
  `async` 关键字、取消或恢复函数染色；`await` 已作为表达式
  起始 contextual keyword 落地（见 P3.1）。
- `launch` 直接作用于完整调用链（2026-11-22），不再下钻到最内层 call。
  `launch make().get()` 启动整个 `make().get()`；`launch f().wait()` 解析为
  `launch (f().wait())`。需要“启动后等待”时统一写 `std.task.wait!(launch f())` 或
  `(launch f()).wait()`。已迁移相关测试和 `SYNTAX.md`。
- Redis / Valkey 作为独立的 `std.cache`（2026-11-23），不放入 `std.db`。
  采用纯 Ski 内嵌包，基于 `std.net` / `std.tls` 实现 RESP2，不依赖动态
  native plugin。Session 和限流共享 store 已接入；Valkey 独立 CI 服务
  按需补。
- MySQL / MariaDB 纳入 `std.db`（2026-11-22），共用一个 `db_internal` 后端，
  优先 MariaDB Connector/C，兼容 libmysqlclient；支持 `mysql://` /
  `mariadb://` URI、prepared statement、`?` 参数和基础类型映射。
  `examples/mysql` 保留为 native module ABI 示例。
- 嵌入式 KV（2026-11-23）：新增 `std.kv`，默认 SQLite 单文件后端；
  key/value 使用 BLOB，支持 prefix scan。LevelDB / RocksDB 只保留为未来
  可选目录后端。
- `std.task.wait!(t) on error(...)` / `std.task.wait!(launch f()) on error(...)` 与 `on error()`
  （2026-11-23）：`on error` 绑定高于前缀 `launch`，parser 通过
  AST 重排把 handler 移到等待宏外侧，使任务内错误能被捕获；错误
  绑定可省略。detached 诊断改为任务销毁时才上报。裸写
  `launch f() on error(...)` 仍可解析，但会给出 `launch` warning，提示
  handler 不能覆盖任务体。保留 `launch` 关键字：不改为 `task`、
  `spawn` 或 `job`。`launch` 是动作，结果是 `task[T]`；`job` 更像
  排队/后台作业，预留给未来的作业队列抽象。不新增 `std.task.call`。
  需要结构化并发边界时使用 `std.task.scope(fn)`：它在作用域结束时
  等待所有未 detach 的任务，并返回 `fn` 的结果。
- `on error` handler 控制流（2026-11-24）：handler 可以通过
  `return` / `break` / `continue` / `goto` 退出，原始错误视为已处理；
  handler 作用域 defer 正常执行，VM 使用 handler 清理指令支持中途退出。
  默认参数值和 `defer` 表达式中的 handler 仍只允许 `recover` / `pass` /
  `fail`，控制流退出会报错。
- goto / label（2026-11-24）：只支持裸 `NAME:` label，移除 `label`
  关键字，`label` 恢复为普通标识符；label 必须是行首（允许缩进）的第一个
  代码 token，且后必须跟可执行语句，不能用空语句，跳到函数末尾使用
  `return;`。label 是函数级命名空间，嵌套函数 /
  lambda 独立，同一函数内不允许重名；允许前向引用，未定义或重复 label
  是错误，未使用 label 报 warning。`break NAME;` / `continue NAME;` 只能
  解析到当前位置外层且接受该控制流的循环 / switch label，否则报错。goto 只能跳到同块或外层块，禁止跳入
  内层 / 兄弟块、`switch` / `match` arm 和跨函数；跳入 `on error`
  handler 由“不能跳入内层块”统一禁止。同块内前向和后向都不能跨越
  `let` / `const` 声明。跳出块时沿用块级 defer，像 `break` / `continue`
  一样执行被退出块的 defer 和循环 iterator 清理；goto 可以跳出
  `on error` handler，原始错误视为已处理。含 `yield` 的函数禁止 goto；
  含 `wait` / `launch` 的函数允许 goto，普通 `.wait()`、
  `std.task.wait(...)`、`std.task.scope(...)` 不受限制。实现时只在行首识别
  `NAME ':' non_empty_stmt`，按函数收集 label 并做两遍解析。当前已
  实现裸 `NAME:` + `goto NAME;`，支持跳到当前或外层块并在退出时执行
  defer / iterator / handler 清理（AST/VM）；已实现函数级 label 唯一性、
  重复 label 报错、未使用 label warning、生成器函数禁止 goto，以及同块内
  跨越 `let` / `const` 的检查。
- 对象抽象方向（2026-11-25 已确认，P1.1 后关键字重命名为 `proto`）：只保留结构化
  `proto`，移除用户层 `trait` / `impl Trait for Type`；`impl Type` 保留为具体类型
  方法容器。
- `trait` 过渡策略（2026-11-25，已确认）：不提供 deprecated alias，直接删除
  `trait` 与 `impl Trait for Type`，迁移一次性完成。
- `ref` 跨线程（2026-11-25，已确认）：不可跨线程发送；ref heap 严格线程
  本地。利用现有 channel payload 校验拒绝 `T_ref` / weak（含嵌套），不做
  共享 ref heap、跨线程 GC root、锁或 generation 迁移；跨线程用
  `std.ref.snapshot()` 或 `std.arena` id / owner 线程消息协议。
- Channel 模型（2026-11-25，已确认）：以 duplex 端点对为唯一 Channel，
  删除旧无方向共享队列，不做 `Queue` 兼容层；每条 lane 支持
  `capacity 0 / -1`，`broadcast` 改为向 endpoint 列表的 out 方向发送。
- `?.` 可选链（2026-11-25，已确认）：与 `ref` / `weak` 同期实现通用版本，
  可写 `b.prev?.value`；不只做 weak 专用糖。
- 公共包生态（2026-11-25，已确认）：暂缓，先支持私有/本地生态；公共 proxy、
  公共 SumDB 和公共模块发现暂不启动。
- moving / compacting GC（2026-11-25，已确认）：不引入；保持非移动引用计数
  + 现有 scope / `ref` 对象 collector；per-pc liveness / OSR / deopt 不因
  GC 启动。
- AOT / 字节码磁盘缓存（2026-11-25，已确认）：都不做；不冻结字节码 ABI，
  不预编译 stdlib，冷启动优化以现有解析 fast path 为止。
- 平台范围（2026-11-30，已确认）：仅支持 64 位 CPU（当前目标 x86-64 /
  ARM64），x86-32 与 arm32 明确不支持；Windows x64 进入发布矩阵，
  MinGW / MSVC 构建与 CI 视为发布门槛；FFI fuzz（manifest/bindgen 等
  输入的模糊测试）仍按需。
- 配置文件格式（2026-11-30，已确认）：JSON 为唯一默认格式；TOML / YAML /
  INI 未来按需求通过注册式 format handler 接入，YAML 仅支持受限子集；
  XML 单列为独立 `std.xml` / 数据交换能力，不进入 `std.config` 默认格式矩阵。
- vendor / workspace（2026-11-25，已确认）：暂不做；保持单模块项目 +
  全局缓存，不为本地目录集合引入新的依赖模型。
- 私有模块认证（2026-11-25，已确认）：暂不做；保持本地路径 / 全局缓存 /
  离线模式，不引入 token、login 流程或 proxy 鉴权。
- rope / 分块字符串表示（2026-11-25，已确认）：不做；保持现有字符串表示，
  透明 `s = s + x` 与 `std.string.builder` 已覆盖实际需求。
- `ref` / `weak` 语义（2026-11-25）：`ref T` 是类型化、受 GC 管理的指针/
  句柄，进入 GC 图；`weak T` 不保活并通过 generation 失效；普通值继续
  引用计数，`T { ... }` 不会隐式变成引用对象。
- `_` 前缀成员（2026-11-25，已决定）：字段/方法是包私有的，定义所在包内的
  函数和方法可直接访问，其他包直接访问报 `private member`；struct literal、
  `std.meta`、序列化和 `std.ref.snapshot()` 不变；不做名称改写、跨包符号硬
  隔离或反射隐藏。
- GC 接入（2026-11-25）：复用现有 `collect_cycles()` / `gc_roots` / epoch
  sweep，强 `ref` 参与 mark，`weak` 不参与；值环检查在 `ref` 边界停止，
  不把整个值系统改成 tracing GC。
- QUIC / HTTP3（2026-11-30，已确认）：按需实现，不排期。当前 HTTP 栈
  （libuv TCP + OpenSSL + 可选 nghttp2）和五种 server 模式都是 TCP 语义，
  QUIC 是 UDP 栈，不能复用 `UV_TCP_REUSEPORT`、`http_upgrade` 或
  `os_info()["reuse_port"]`。没有明确的移动网络切换、弱网抗队头阻塞或
  1-RTT / 0-RTT 需求前不启动。若启动，作为独立可选模块（如 `std.http3` +
  CMake option）实现，先 client 后 server；候选栈 `ngtcp2` + `nghttp3`，
  Windows 使用 MSYS2 ucrt64 包（ngtcp2 带 GnuTLS / OpenSSL crypto helper），
  并自写平台 UDP 适配层；不引入独立 UDP 库，也不把 QUIC 塞进现有五种模式。

---

## 5. 暂缓与不做

本节按领域汇总明确不做或暂缓的能力，仅用于归类，不是里程碑划分。

语言与对象模型：

- 不把默认 `struct` / `list` / `dict` 改成 GC 对象；引用必须显式写 `ref`；
- 不做地址运算、手工释放或裸指针暴露，`ref` 只提供类型化安全句柄；
- 不做 `trait` deprecated alias；`trait` 与 `impl Trait for Type` 直接删除；
- 不做全值 tracing GC，只把 `ref_object` 接入现有 collector；
- 不做跨线程共享 ref heap；channel payload 校验拒绝 `ref` / weak，跨线程用
  `std.ref.snapshot()` 或 `std.arena` id / owner 线程消息协议；
- 不保留无方向共享队列 / `unbounded_channel` / `thread_channel` 旧类型；
  Channel 统一为端点对，不做 `Queue` 兼容层；
- 不做“多消费者共享一个 Channel”语义；一对多由用户建立多条端点链路；
- 不自动把回边降级为 `weak`；回边是否保活由字段类型显式表达；
- `_` 前缀成员只做包私有访问控制，不做名称改写、跨包符号硬隔离或反射隐藏；
- 不实现 `trait` 继承、关联类型、泛型 trait 和动态添加方法；运算符重载 O0–O4
  已落地（见 2.9），仍不支持 `any` 动态重载、复合赋值、下标、`++` / `--`、
  链式比较或宏生成重载方法。

包管理与生态：

- 公共生态暂缓；不做面向公众的完整 proxy / SumDB / 模块发现。
- vendor / workspace 已确认暂不做；保持单模块项目 + 全局缓存。
- 私有模块认证与 proxy 鉴权已确认暂不做；保持本地路径 / 全局缓存 / 离线模式。
- 没有实际用户需求前，不扩展旧编码后端。
- SQLite 单文件 `std.kv` 已完成；没有明确的高写入/大数据量需求前，
  不实现 LevelDB / RocksDB 目录后端，也不承诺单文件。

性能与运行时：

- moving / compacting GC 已确认不引入；保持非移动引用计数 + scope / `ref`
  对象 collector。
- AOT 与字节码磁盘缓存已确认不做；不冻结字节码 ABI。
- JIT 优化已暂停；OSR/deopt、per-pc liveness 与顶层声明类 JIT 等明确
  场景再重启。
- rope / 分块字符串表示已确认不做；透明 `s = s + x` 已完成，批量构建仍
  推荐 `std.string.builder`。
- 冷启动已完成 profiling、内存扫描、内嵌 std 包类型检查跳过、入口目录
  规范化、AST arena 和内存输入 fast path；没有明确的冷启动目标前，不再
  继续拆分解析输入或诊断行存储，也不单独做跨进程 AST 缓存。
- 不做延迟解析函数体、把 std 包改成动态插件、为解析速度裁剪 `std.web`
  API；预编译 stdlib 已确认不做（见 M5 / AOT 决策）。

Web 服务与数据层（JSON API、`std.cache`）：

- JSON API 不包含 SSR、HTML 模板、静态文件服务器、WebSocket / SSE、
  multipart、GraphQL、完整 ORM、OAuth 第三方登录。
- QUIC / HTTP3 不属于“不做 / 暂缓”，已在 M5 记为按需实现，触发条件见
  2.5 与 4.2。
- `std.cache` 不做 Redis Cluster / Sentinel、pub/sub、Streams、任意命令
  透传、通用 Lua 暴露、RedisJSON / RediSearch、复制与故障转移编排；
  仓库不捆绑 Redis/Valkey 服务端。后续如需要 pub/sub，另立 `std.pubsub`
  或底层 `std.redis`。

---

## 6. 性能看板与回归

解释器/JIT 性能优化暂停后，用以下命令做固定回归检查：

```bash
# VM/AST 比值（所有用例 VM 应不慢于 AST）
./build/ski tools/bench_vm.ski --bin ./build/ski

# JIT 开关对比（JIT 构建）
SKI_JIT=0 ./build/ski benchmarks/fib_bench.ski
./build/ski benchmarks/fib_bench.ski

# 容器增长与线程吞吐
python tools/bench_containers.py --bin ./build/ski --check
python tools/bench_threads.py --bin ./build/ski --check

# 冷启动各阶段（wall / main / import / span）
python3 tools/startup_profile.py --bin ./build/ski --runs 12
```

JIT 重启前先量化：

```bash
SKI_VM_STATS=1 SKI_JIT_DEBUG=1 ./build/ski <script>
```

固定基线（JIT 冻结时）：

- Windows JIT 35/35、Windows 非 JIT 33/33、WSL 35/35，0 警告
- VM 在所有 `bench_vm` 用例上快于 AST（ratio 0.36–0.90）
- `thread_bench` 使用多次重复中的最好成绩作为门槛

---

## 2026-12-24 roadmap 精简归档

以下为 2026-12-24 精简前 `roadmap.md` 的近期完成列表与第 2 节按需路线详情，仅作历史记录；当前状态与优先级以 [`roadmap.md`](roadmap.md) 为准。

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
| AOT / 磁盘字节码缓存 | A0 / A1 已完成，A2 / A3 待定 | A0 字节码缓存与 A1 应用镜像（build / inspect / run、压缩、strip-source、hermetic、std 按需）已落地；A2 / A3 视数据与需求再定；不冻结字节码 ABI，不预编译 stdlib。见 [`aot-plan.md`](aot-plan.md) |
| Windows x64 CI | 正式发布前 | 仅 MinGW-w64/GCC 构建与 CI 进入发布门槛，不含 MSVC |

---

## 2026-12-24 `tensor-plan.md` 删除前补充记录

- 寄存器分块实验（2026-12-24）：实现了 4×4 f64 微内核 + 列/行宏分块，但**未打包**时更慢（1024³ 单线程 166 ms vs 行内核 109 ms；512³ 20.6 ms vs 13 ms）。原因是 A 块逐行跨步读取、微内核每个 p 的广播/加载开销高于顺序行内核，且精确性契约排除了 FMA。要兑现分块收益需要 A/B 面板打包 + Kc 分块 + 允许 FMA（需容差契约），属于独立的大工程，本次未继续。
