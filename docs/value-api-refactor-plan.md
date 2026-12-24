# 值 / ref / inout / in-place API 重构计划

状态：**P0–P6 已完成；后续 JIT 优化冻结（本轮静态快路径已落地并收尾）**。

目标：把 `&self` 写回、`ref` 方法分派和 `_in_place` API 收敛成一套可解释、
可测试的机制，并统一 std 的命名与返回值约定。

## 1. 现状

已落地：

- COW 值类型；`ref T` 显式共享；`weak T` 只读观察；
- `self` 只读，`&self` inout 写回；
- AST / VM / JIT 三后端；
- `STORE_BACK`、`STORE_BACK_PLACE`、`STORE_RESULT_BACK`、
  `STORE_RESULT_BACK_PLACE`；
- ref 方法分派表：只读 / 替换目标；
- `std.inplace`、容器 / wrapper / tensor 方法层 `_in_place`、tensor 自由 kernel `_assign`；
- JIT 可执行 opcode 全覆盖；静态快路径已完成，后续优化冻结。

主要问题：

1. 写回有两条并行路径：
   - token 负责所有权诊断；
   - inout 栈负责值运输，token 的 slot 仍为空。
2. `_in_place` 与 `_assign` 两套命名（已解决：方法层统一 `_in_place`，tensor 自由 kernel 保留 `_assign`）。
3. `_in_place` 的返回值不统一（容器 / null / 更新后的接收者）。
4. 容器方法表仍是手写大表，容易漏。
5. 文档分散在 `SYNTAX.md`、`docs/stdlib.md`、多个 plan 文档中。
6. tensor 不加下标是已确认决策，但 wrapper 是否加下标仍未定。

## 2. 目标架构

### 2.1 值类别

```text
value       COW 值语义
in_place    更新接收者
ref         显式共享身份
weak        非拥有观察
native      资源句柄
builder     累积后建造
```

### 2.2 单一写回协议

```text
out_token { value_t **slot; bool alive; int fills; }
```

- 调用点创建 token，slot 指向本 frame 的隐藏槽；
- callee Return 写入 token；
- StoreBack 消费 token；
- token 随 callable/frame 保存，挂起安全；
- 删除 legacy inout 运输路径（或仅保留 ref 接收者的兼容层）。

### 2.3 方法表自动化

- 从 `builtin_registry` 的模块 / 函数元数据生成方法表；
- 第一个参数是容器类型 → 自动成为方法；
- `_in_place` 变体显式标注 effect；
- 删除手写 mutator 名单。

### 2.4 命名与返回值

- 接收者更新命名已定：
  - 方法层（容器、wrapper、tensor 方法）统一使用 `_in_place`；
  - tensor kernel 自由函数使用 `_assign`，不属于方法层。
- 返回约定：
  - `in_place` 返回更新后的接收者；
  - `pop/take` 返回 `{ok, value}`；
  - builder 返回自身或 null；
  - value API 返回新值。

## 3. 非目标

- 完整借用检查；
- `impl ref T`；
- moving / tracing GC；
- tensor `u64`；
- tensor 下标语法（已确认不做）；
- 后续 JIT 优化（本轮静态快路径已落地并冻结）。

## 4. 阶段

### P0：规范与基线（1–2 天）

- 写一份 API taxonomy 规范；
- 盘点所有公开 `_in_place` / `_assign` / `std.inplace`；
- 标注每个操作的类别与返回值；
- 记录现有测试与基准基线。

验收：

- 规范进入 `docs/`；
- 不存在未分类的公开可变 API。

### P1：写回核心收敛（3–5 天）

- 让 token 的 `slot` 成为唯一写回目标；
- 移除 `inout_take_top` 的 legacy 回退；
- ref 接收者不再创建写回 entry；
- 统一 AST / VM / JIT 的 Return 与 StoreBack；
- 补挂起、嵌套、异常、多次调用、延迟调用测试。

验收：

- 不再需要“token + inout 栈”双机制；
- 全部 inout 测试通过；
- sanitizer 无泄漏。

### P2：方法表自动化（2–3 天）

- 生成方法表；
- `insert` / `remove_at` 这类“只有函数没有方法”的缺口消失；
- ref 分派表复用同一元数据；
- 文档从同一表生成或校验。

验收：

- 删除手写表；
- 新增 builtin 不需要改分发。

### P3：命名与返回值统一（2–3 天）

- 决定 `_in_place` vs `_assign`（方法层统一 `_in_place`，tensor 自由函数保留 `_assign`）；
- 统一返回值；
- 删除旧方法名，不保留兼容别名；
- 更新 `docs/stdlib.md` 与 `SYNTAX.md`。

验收：

- 同一操作只有一种可变写法；
- 所有 `_in_place` 返回类型一致；
- 文档分类表与实现一致。

### P4：std 迁移（3–5 天）

- `std.array`
- `std.linalg` Vector / Matrix
- `std.bytes` / `std.string`
- `std.tensor` 高价值 kernel

规则：

- 不改变值 API；
- 新原地 API 必须有基准或明确语义；
- 持久化容器保持写回。

验收：

- std 中不存在未分类的 mutator；
- 每个新增 API 有测试；
- 基准记录在 plan 文档。

### P5：文档、弃用与测试（2 天）

- 一个总表：value / in_place / ref / weak / builder；
- 错误信息统一建议：
  - `_in_place`
  - `ref(value)`
  - `std.inplace`
- 旧方法名直接删除（破坏性更新，不保留兼容别名）；
- AST / VM / JIT / sanitizer 全矩阵。

验收：

- 文档与实现一致；
- docs sync 通过；
- 全量 ctest 通过。

### P6：可选 wrapper 下标（已完成）

- 只在 `Array` / `Vector` / `Matrix` 上通过 `Indexable` 协议提供；
- 不给 tensor 加下标；
- 语义文档见 [`wrapper-indexing.md`](wrapper-indexing.md)，执行计划与验收见
  [`p6-wrapper-indexing-plan.md`](p6-wrapper-indexing-plan.md)。

设计已定稿：完整规范见 [`wrapper-indexing.md`](wrapper-indexing.md)。

- 协议拆分为 `Indexable[K, V]`（`at`、`length`）与
  `MutableIndexable[C, K, V]`（`set_at`），定义在 `std.ops`；
  不使用 `get` / `set` 作为协议名，避免与 `Matrix.get(i, j)` /
  `set(i, j, v)` 同名冲突；
- 下标语义是降维：每个整数下标去掉一个轴，`length` 取当前第一维；
- 结果类型由来源决定，rank 只决定形状：`Matrix` 得到 `Vector`，
  `Vector` / `Array` 得到标量；tensor 不提供下标语法；
- View 只是索引的内部表示：非左值用法物化为普通 COW 值，只有左值链
  `m[i][j] = v` 写回基址；
- `Matrix` view 接口与 tensor 对齐：rank 保持 → `Matrix`，rank 静态减少 →
  `Vector`，rank 未知或增加 → `tensor`；
- 只读容器只实现读侧；`Array` / `Vector` / `Matrix` 增加 `length` 方法。

## 5. 风险与回退

| 风险 | 缓解 |
|---|---|
| 写回协议改动引入 UAF | 先 AST 原型，再 VM，再 JIT；sanitizer |
| 方法表自动生成漏掉特例 | 保留显式 override 列表 |
| 命名迁移破坏用户代码 | 作为破坏性更新写入文档与迁移说明，不保留兼容别名 |
| std 迁移改变行为 | 只新增，不改值 API |
| 基准显示无收益 | 缩减 API，而不是继续扩张 |

回退：

- 旧方法名随版本删除，需要时通过版本控制恢复；
- token 化可以按后端逐步启用；
- 每个阶段独立提交，可单独 revert。

## 6. 验收标准

- 一个写回协议，无并行运输机制；
- 方法表由元数据生成；
- 命名与返回值统一；
- std 迁移完成且有基准；
- 文档单 source of truth；
- 全量 ctest、sanitizer、docs sync 通过；
- 不回归现有值语义。


## 8. P0 盘点（已完成）

### 8.1 分类

| 类别 | 含义 |
|---|---|
| true in-place | 唯一时直接修改 payload |
| snapshot replace | 先算快照，再替换 payload |
| write-back | 计算新容器后写回接收者 |
| wrapper update | 更新 wrapper 字段（底层可能再分配） |
| target helper | `std.inplace` 通过 ref 更新目标 |

### 8.2 公开可变 API

| API | 类别 | 备注 |
|---|---|---|
| `list.reverse_in_place` | true in-place | |
| `list.append_in_place` | true in-place | 复用容量 |
| `list.sort_in_place` | true in-place（默认）/ snapshot（cmp） | |
| `list.unique_in_place` | true in-place（无 key）/ snapshot（key） | |
| `list.insert_in_place` | write-back | |
| `list.remove_at_in_place` | write-back | |
| `dict.delete_in_place` | true in-place | |
| `dict.merge_in_place` | write-back | |
| `set.*_in_place` | write-back | 持久化节点 |
| `heap.push_in_place` | write-back | |
| `deque.push_*_in_place` | write-back | |
| `bytes.extend_in_place` | true in-place | 唯一时复用 buffer |
| `tensor.fill_assign` / `add_assign` / `sub_assign` / `mul_assign` / `div_assign` / `scale_assign` / `abs_assign` / `clamp_assign` / `copy_assign` / `set_slice_assign`（自由函数） | true in-place | 保留为 `std.tensor` 自由函数 |
| tensor `abs_in_place`（方法） | 写回 / true in-place | 调用 `std.tensor.abs_assign` |
| tensor `add_in_place` / `sub_in_place` / `mul_in_place` / `div_in_place`（方法） | 写回 / true in-place | 调用对应 `*_assign` kernel |
| tensor `scale_in_place` / `fill_in_place`（方法） | 写回 / true in-place | 调用对应 `*_assign` kernel |
| tensor `clamp_in_place`（方法） | 写回 / true in-place（复制结果） | 调用 `std.tensor.clamp_assign` |
| `Array.*_in_place` | wrapper update | `_t` 字段写回 |
| `Vector/Matrix.*_in_place` | wrapper update | `_t` 字段写回 |
| `std.inplace.swap/set_*` | target helper | 通过下标 |
| `std.inplace.extend/clear_*` | target helper | 替换目标 |
| `std.inplace.pop_*` | target helper | 返回 `{ok, value}` |

### 8.3 发现

- F1：`_in_place` 与 `_assign` 两套后缀（已解决：方法层统一 `_in_place`（含 tensor 方法），tensor 自由 kernel 保留 `_assign`）。
- F2：tensor 的 `*_assign` 只有函数形式，没有方法形式（已解决：tensor 方法形式统一为 `*_in_place`，调用 `std.tensor.*_assign` 自由函数）。
- F3：`_in_place` 返回值不一致（已解决：统一返回更新后的接收者）。
- F4：`std.inplace` 与容器 `_in_place` 有重叠。
- F5：名字不能区分 true in-place / snapshot / write-back。
- F6：`bytes.extend_in_place` 缺少同名值方法（tensor 已统一为自由函数 `_assign`、方法 `_in_place`）。
- F7：`copy_from` 没有统一后缀（已解决：`copy_assign`）。
- F8：wrapper update 与 payload mutation 共用 `_in_place` 名字。

### 8.4 基线

- 全量 ctest：47/47；
- `tools/bench_containers.py` 已有 sort / unique in-place 用例：
  - `sort_in_place` 100k：约 36 ms；200k：约 71 ms；
  - `unique_in_place` 100k：约 36 ms；200k：约 68 ms；
  - 带 comparator / key 的路径约为 2× 规模 2.0–2.1×。

### 8.5 P0 验收

- 所有公开可变 API 已分类；
- 命名、返回值、重复实现的问题已列出；
- 后续 P3 以 F1–F8 为输入。

## 9. P1 写回核心收敛（已完成）

单一写回协议：

- 删除 `inout_stack` / `inout_entry` / `inout_fill` / `inout_take_top`
  以及 token 计数器等 legacy 运输路径；
- `inout_results` 改为持有 `shared_ptr<inout_token>` 的队列，token 拥有值，
  `StoreBack` 消费 token 并移交值所有权；
- token 分两类：
  - caller-owned：调用点创建，callee Return 写入并发布；
  - wrapper-owned：`_inout.token` 创建，`_inout.finish` 发布。
- `ref` 接收者不创建 token，仍直接修改共享目标。

各后端：

- AST：VM 执行 body 时通过 caller-owned token 写回 out slot；没有调用者目标时
  丢弃结果，不再留下全局条目；
- VM：`CallMethod` 为值接收者的 `&self` 调用克隆 `function_def` 并携带 token；
- JIT：方法缓存快路径与慢路径同样携带 token；`StoreBack` 从统一队列取出；
- `_inout.finish` 只发布 token，不再搬运裸值。

验收：

- 全量 ctest：48/48；
- `tests/ski/language_core_refs.ski`：42 个用例在 VM 与 AST 下均通过；
- ASan/UBSan 分片：5/5 通过；
- 装饰器、嵌套、挂起、异常、重复调用路径均无回归。

后续输入：P2（方法表自动化）与 P3（命名 / 返回值统一）仍按 F1–F8 推进。

## 10. P2 方法表元数据化（已完成）

已完成：

- 新增 `src/runtime/builtin_methods.{h,cpp}`：一份方法元数据表，
  记录 module / name / receiver / 是否作为方法暴露 / ref 写回 effect；
- typecheck 的 `BuiltinMethod` 大表与 ref 的 `kRefMethods` 表都已删除，
  改为从同一份元数据 join `builtin_registry` 的 `builtin_spec` 生成；
- `builtin_method_spec` 携带 canonical std 路径、builtin id、callable 与
  effect，typecheck 与 ref 分派共用；
- 少数 canonical 与模块名不一致的条目（pair/tuple 的 `iter`）在元数据中
  显式覆盖；
- 新增 `builtin_registry_test`：校验 spec / 元数据路径 / 重复项，并检查
  ref-only 条目不会变成 typecheck 方法；
- `check_docs_sync.py` 从同一元数据校验：凡是暴露给 typecheck 或 ref 分派的
  方法名必须出现在 `docs/stdlib.md` 或 `SYNTAX.md`。

验收状态：

- 全量 ctest：49/49；
- ASan/UBSan：`language_core_refs` 与 `builtin_registry_test` 通过；
- 手写方法表已删除，新增方法只需一条元数据；
- P2 验收完成。运行时 `kBuiltinDispatch` 区间表仍由手写 C++ handler 组成，
  它决定“如何执行”，与方法是否可见是两层问题，不属于本阶段；
- 已知分类例外：`bytes.extend_in_place` 尚无对应值方法（F6），由 P3 命名
  统一时处理。

## 11. P3 命名与返回值统一（已完成）

已确认规则：

- 方法层（容器 / wrapper / tensor 方法）统一使用 `_in_place`；
- tensor kernel 自由函数统一使用 `_assign`；
- `std.inplace` 是 ref 目标辅助层，不引入第三套后缀；
- 同一操作只保留一个主名，旧方法名直接删除，不保留兼容别名。

返回值约定：

- `_in_place` 方法返回更新后的接收者；
- `_assign` kernel 返回更新后的 tensor；
- `std.inplace` 的 set / swap / extend / clear 返回更新后的目标，
  `pop_*` 返回 `{ok, value}`；
- builder 仍返回自身；value API 返回新值。

已落地：

- `Array.*_in_place`、`Vector/Matrix.set_in_place` 返回 `self`；
- `Vector/Matrix.add_assign` / `sub_assign` / `scale_assign` 已改名为
  `*_in_place`，旧别名已删除；
- tensor 方法由 `*_assign` 改名为 `*_in_place`（`abs_in_place` / `add_in_place` /
  `clamp_in_place` / `div_in_place` / `fill_in_place` / `mul_in_place` /
  `scale_in_place` / `sub_in_place`），方法实现直接分派到对应的
  `std.tensor.*_assign` 自由函数；旧方法名已删除；
- 方法元数据支持 canonical 路径覆盖，使 tensor `*_in_place` 方法解析到
  `std.tensor.*_assign` builtin；
- `std.inplace` 目标 helper 返回更新后的目标；
- `docs/stdlib.md` 与 `SYNTAX.md` 增加命名和返回值规范；
- 测试覆盖返回值（linalg、language_core 的 AST / VM）。

说明：

- tensor 自由函数名保持 `*_assign`（包括 `copy_assign` / `set_slice_assign` /
  `fill_assign` / `lerp_assign`），方法层改名不影响自由函数调用。

剩余：

- `bytes.extend_in_place` 缺少对应值方法（F6），在 std 迁移时补 `extend`；
- 文档分类总表与基准记录（P4 / P5 输入）。

## 12. P4 std 迁移（当前 API 面完成）

已迁移：

- `std.array.set_in_place` / `fill_in_place` / `scale_in_place` /
  `abs_in_place` / `clamp_in_place` / `set_slice_in_place` 改用 tensor 的原地
  kernel（`set_slice_assign` / `fill_assign` / `scale_assign` /
  `abs_assign` / `clamp_assign`），不再先构造完整新 tensor；
- `Vector.set_in_place` 使用 `tensor.set_slice_assign`；
- `Matrix.set_in_place` 保留 `tensor.set`：`set_slice_assign` 以维度切片，
  单元素写入无法在不复制整行的情况下表达；
- tensor 的 `_assign` kernel 最初以 `*_assign` 方法形式暴露；P3 统一命名后方法
  形式改为 `t.add_in_place(x)`、`t.fill_in_place(v)` 等（内部调用对应的
  `std.tensor.*_assign` 自由函数），并新增 `check_tensor_builtins` 做参数类型检查；
  `_in_place` 方法触发接收者写回（F2 已解决）。

基准（`tools/bench_containers.py`，RelWithDebInfo，Linux x86-64）：

| 用例 | n1 | t1 | n2 | t2 | 增长 | 结论 |
|---|---:|---:|---:|---:|---|---|
| `array.scale_in_place` | 200k | 11.0 ms | 400k | 22.7 ms | 2.07× | linear，ok |
| `array.set_in_place` | 10k | 18.3 ms | 20k | 35.6 ms | 1.95× | linear，ok |
| `bytes.extend_in_place` | 100k | 24.8 ms | 200k | 49.0 ms | 1.97× | linear，ok |
| `vector.add_in_place` | 1M | 12.1 ms | 2M | 29.1 ms | 2.40× | linear，ok |

其他既有基线（P0）：`sort_in_place` 100k 约 36 ms，`unique_in_place`
100k 约 36 ms；本次未改动这些路径。

`_in_place` 语义分类表已补全为一行一个方法，并由 `check_docs_sync.py`
校验：元数据中每个 `_in_place` 方法都必须出现在分类表里。

剩余：

- `std.bytes` / `std.string`：`bytes.extend_in_place` 已由基准覆盖；string
  为不可变值，不新增原地 API，除非有明确语义；
- tensor 高价值 kernel：继续按需求迁移，每个新 API 必须有测试与基准；
- mutator 分类表随 P0 表更新；
- `builtin_registry_test` 现在检查每个 `_in_place` / `_assign` registry 条目都有
  值对应，当前例外为 `bytes.extend_in_place`、`tensor.fill_assign` 与
  `tensor.lerp_assign`（融合优化器更新 kernel）。

## 13. P5 文档、弃用与测试（已完成）

已完成：

- `SYNTAX.md` 12.1 增加总表：value / in_place / ref / weak / builder，并写明
  各层的命名与返回值；
- 可写接收者诊断统一：
  - `&self method X requires a writable variable, field or index; use
    ref(value) or std.inplace for shared targets`
  - `in-place method requires a writable variable, field or index`
- ref 方法错误补充建议：`std.inplace` helpers 或 `std.ref.snapshot(target)`。
- `Vector` / `Matrix` 的 `_assign` 兼容别名已删除；tensor 方法旧名 `*_assign`
  也已删除（`std.tensor.*_assign` 自由函数保留）；
- 文档同步：`docs_sync_test` 通过；
- 全矩阵：
  - ctest：49/49（AST 与 VM）；
  - JIT：`jit_smoke` / `jit_differential` 通过；
  - ASan/UBSan：`language_core`、`array_api`、`linalg`、`language_core_refs`；
  - TSan：5/5。

剩余（下一版本）：

- `P6` wrapper 下标为可选事项。

## 7. 建议顺序

1. P0 规范；
2. P1 写回核心；
3. P2 方法表；
4. P3 命名；
5. P4 std 迁移；
6. P5 文档收尾；
7. P6 可选。
