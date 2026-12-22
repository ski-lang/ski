# `&self` / inout 接收者支持计划

状态：**核心支持与 JIT 覆盖已完成；剩余限制见 §2；后续优化按需并保持冻结**。

本文记录 `&self` 接收者已落地的能力、剩余限制和后续支持计划。
当前实现以 [SYNTAX.md](../SYNTAX.md) 的“值语义与对象生命周期”章节和
[docs/tutorial.md](tutorial.md) 为准。

## 1. 现状

已实现：

- 普通 `self` 只读，`&self` 为 inout 接收者；
- `ref self` / `self: ref T` 已移除；
- 写回目标：变量、参数、全局、upvalue、name、字段、下标、ref 目标；
- AST、VM、JIT 三后端：
  - 简单名字使用 `STORE_BACK`；
  - 字段/下标使用 `STORE_BACK_PLACE`；
  - JIT 已支持两种 opcode；
- 动态类型未知时使用运行时条件写回；
- 协议分派（值 / ref 接收者）；
- 嵌套 `&self`、尾返回 frame、异常不写回；
- `&self` 方法不能是 generator；
- 方法值：普通值不能提取 `&self` 方法，`ref T` 可以；
- `self = v` 语义已文档化；
- `std.gc.stats()` 可观测 GC 状态。

验证：

- 全量测试通过（含既有 ctest）；
- ASan/LSan：`language_core_refs`、字段/下标/`any` 接收者脚本无泄漏；
- `jit_differential`：43 个用例（含 slot/param/upvalue/字段接收者），AST / VM / JIT 一致；
- lint/LSP 静态诊断：按基本块/分支路径追踪可能挂起且可能写回接收者的 `&self` 方法（直接或传递调用 `wait` / `await` / `*_async`，包含装饰器隐藏 body、`self` inout 方法调用、局部/立即 lambda 与回调参数）以及跨挂起点先使用后写入的 `ref` / `weak` 参数、局部别名、结构字段；task `.wait()` 由类型检查结果识别，纯只读或分支互斥路径不告警。`SKI_SUSPEND_LINT=0` 可关闭检查，`SKI_SUSPEND_LINT=error` 可将 warning 升级为 error，不改变运行时 last-write-wins 语义。

## 2. 剩余限制

| ID | 限制 | 现状 | 影响 | 优先级 |
|---|---|---|---|---|
| L1 | 装饰器方法丢失写回 | 已支持：wrapper 通过 out token 转发最终 self；链式字段/下标接收者已修复 | 正确性 | 已完成 |
| L2 | proto 不能声明 `&self` | 已支持；inout proto 要求 `&self` 实现，无类型 proto 接受两种实现 | 接口表达力 | P1 |
| L3 | `self` 非逃逸未强制 | 已采用方案 A：保留 copy 语义；闭包、容器、`ref(self)` 的后续修改不写回，已补测试/文档 | 语义清晰度 | P1 |
| L4 | 只读检查不是借用检查 | 已接受“规则集合式”检查：只覆盖明确的 self 写入/调用模式，不做别名与生命周期分析；文档已说明范围 | 安全性 | P1 |
| L5 | `self = ...` 语义不对称 | 已禁止；静态报错，`self.* = v` 用于 ref 目标 | 易误用 | P1 |
| L6 | 异步 `&self` 跨挂起 | 已有挂起后继续执行和并发修改的确定性测试：挂起期间其他 fiber 修改接收者，恢复后写回覆盖为“最后写入获胜” | 并发正确性 | P2 |
| L7 | ref 方法值语义 | 已有测试；文档明确方法值捕获 ref 句柄、修改持久化 | 文档 | P2 |
| L8 | JIT 覆盖 | 已完成：可执行 opcode 全覆盖；字段/下标写回、常量键 `STORE_BACK_PLACE` 与静态快路径已接入（见 `static-fast-path-plan.md` 第 10–58 节）；仅顶层 `DECLARE_*` 走 VM，后续优化按需冻结 | 性能 | 已完成 |
| L9 | `impl ref T` | 明确不做 | - | 非目标 |
| L10 | 协议参数静态检查后端不一致 | 已修复：AST 注册协议时也保留 `&self` 接收者模式，两个后端都报类型错误 | 一致性 | P2 |

## 3. 目标与非目标

目标：

- 三个后端在 `&self` 语义上保持一致；
- 每个限制要么修复，要么明确为文档化行为；
- 不引入通用 moving GC 或完整 Rust 式借用检查。

非目标：

- `impl ref T`；
- 通用借用检查器；
- 把 `ref T` 改成跨线程共享；
- `u64` tensor（独立事项）。

## 4. 分阶段计划

### 阶段 1：正确性（P0）

#### L1 装饰器方法写回（已支持）

装饰器 lowering 生成的 wrapper 通过 out token 把隐藏 body 的最终 self
转发回调用点；`inout_token` 自己拥有发布值，不再指向可能移动或重建的
VM 栈槽。

已验证：

- `@dec func bump(&self)` 在 AST 与 VM 下都能写回；
- 字段、下标、list 下标接收者；
- `any` 元素类型不再让编译器跳过条件 StoreBack。

destination slot 的后续性能优化按 L8 保持冻结。

### 阶段 2：语言完整性（P1）

#### L2 proto `&self`（已决定：支持）

已决定允许：

```ski
proto P { func bump(&self); }
```

需要改：

- protocol 签名保留 receiver 模式；
- proto 匹配区分值 / ref 接收者；
- typecheck、方法分派、文档同步。

验收：

- proto 声明、实现、调用三处一致；
- 普通值调用带写回，ref 调用持久化；
- 普通 `self` 实现不能冒充 `&self` 声明（反之亦然，除非显式规则允许）。

#### L3 self 非逃逸（已决定：方案 A）

保留 copy-in/copy-out：闭包捕获 self、存入容器、`ref(self)` 之后的修改不再写回。
文档已补充，测试覆盖：

- 闭包捕获；
- 容器保存；
- 返回 ref 副本。

若未来需要共享，显式使用 `ref`，而不是依赖 `&self` 的副本。

#### L4 只读检查

短期：

- 覆盖 `self.method()` 中方法为 `&self` 的情况（已做）；
- 覆盖 `self.field.mutating_method()` 等深层路径；
- 对 `self = ...` 给出一致诊断。

长期：不做完整借用检查，只做“直接写 self / 调用 self 方法”的规则集合。

验收：

- 所有已知误用都有稳定诊断；
- 不误报正常 `&self` 调用。

#### L5 `self = ...`（已决定：禁止，方案 B）

- 禁止在方法中直接赋值 `self`；
- 修改成员，或返回新值；
- ref 目标替换使用 `self.* = v` / `std.ref.set(self, v)`。

验收：

- 静态错误提示；
- 动态路径（`any`）也有运行时诊断；
- 现有文档与测试更新。

### 阶段 3：并发与性能（P2）

#### L6 异步 `&self`

- 增加跨 `await` / `sleep` 的测试；
- 明确挂起期间接收者被修改时的“最后写入获胜”语义；
- 必要时在挂起前后做版本检查。

#### L7 ref 方法值

- 文档说明 `let f = r.bump` 捕获的是 ref 句柄；
- 增加与直接调用对照的测试。

#### L8 JIT 覆盖

- 最重 `STORE_BACK` / `STORE_BACK_PLACE` 已完成 JIT 覆盖：可执行 opcode 全覆盖，常量键写回跳过隐藏索引槽位并复用写入缓存；后续优化按需冻结。

## 5. 测试矩阵

| 维度 | 用例 |
|---|---|
| 接收者 | 值、ref、weak、any、union、protocol |
| 位置 | slot、param、upvalue、global、name、字段、下标、ref 目标 |
| 声明 | inline、impl、泛型、装饰器、proto 默认方法 |
| 调用 | 直接、方法值、嵌套、尾调用、协议分派 |
| 错误 | 非 lvalue、只读 self、const、异常、generator |
| 后端 | AST、VM、JIT、VM-only |
| 工具 | ASan/LSan、TSan（并发部分） |

## 6. 验收标准

- 同一脚本在 AST / VM / JIT 下输出一致；
- 已知限制全部有测试或明确文档；
- ASan/LSan 无泄漏；
- docs sync、boundary check 通过；
- 不回归 `jit_smoke` / `jit_differential`。

## 7. 已确认决策

- proto 允许 `&self` 声明（已实现）；
- `self = ...` 禁止（方案 B，已实现）；
- `self` 逃逸采用方案 A：保留 copy 语义，方法返回后不再写回（已实现并测试）；
- 接受“规则集合式”只读检查，不实现通用借用检查。


## 8. 待决策

无。后续实现范围以上述决策为准。

## 9. std 库影响盘点

对 `lib/std` 与 `examples` 的扫描结果：

| 指标 | 数量 |
|---|---:|
| 普通 `self` 方法 | 415 |
| `&self` 方法 | 0 |
| 直接 `self.x = ...` 写入 | 0 |
| 经 ref 字段的嵌套写入 | 22（全部在 `server.ski` 的 `self.state.*`） |
| std 中的装饰器方法 | 0 |

结论：

- 现有 std 代码没有直接写 `self` 绑定，因此“普通 self 只读”不破坏它们；
- `server.ski` 的 `state: ref ServerState` 写入属于共享目标修改，不是对 self 绑定的重新赋值；
- `metrics` / `rpc` / `cache` / `kv` / `server` 等变更型门面通过闭包、原生句柄或 ref 状态完成修改，不需要 `&self` 写回；
- `array` / `linalg` / `complex` / tensor 包装是 COW 值 API，改成 `&self` 会改变“旧值不变”的语义，属于破坏性变更；
- `&self` 要求可写位置，现有链式/临时值调用（如 `server.new(...).start()`）在改成 `&self` 后会失效；
- proto 方法（如 `iter`）不应改成 `&self`，因为 `for x in [1, 2, 3]` 会在临时值上调用。

建议：

- 不迁移现有公开 std API 到 `&self`；
- 纯值方法、协议方法、通过 ref/闭包修改的门面保持普通 `self`；
- 只有新的内部可变 helper 或显式原地 API（如 `set_in_place`）才使用 `&self`；
- 需要对象身份时优先显式 `ref T`，而不是改现有签名。
