# 静态运行时检查快路径计划

状态：**F0 已做；F1 实测无收益并回退；F2 待定**。

目标：当静态检查已经证明右值类型满足目标注解时，跳过运行时 union / intersection
的成员匹配，同时保留廉价的外层检查。

## 1. 现状与收益

已完成的运行时优化：

- matcher 无逐成员堆分配（`633a0adf`）；
- 按线程缓存的协议一致性（`5cd74f9f`）；
- union 成员 kind 掩码：`member_mask`（可能匹配）与 `exact_mask`
  （确定匹配）（`8a63a787`）。

效果（20 万次空调用）：

| 场景 | 基线 | 现状 |
|---|---:|---:|
| `int` 参数 | 26–27 ms | 26–27 ms |
| `int \| string` 参数 | 30 ms | 28 ms |
| proto union 参数 | 88–91 ms | 52 ms |
| `any` 参数 | 29–30 ms | 29–30 ms |

剩余主要成本在 named / proto 成员的完整匹配：类型名解析、互斥锁、约束构造。
静态快路径的目标是把已证明匹配的调用点降到接近 `any` 基线（约 30 ms）。

## 2. 语义与可靠性

### 只跳过成员匹配，不跳过外层检查

对注解 `T`：

- 可空性、`null` 规则、外层 named / ref / 容器 kind 仍由运行时检查；
- 只有 union / intersection 的 `detail` matcher 可以被跳过；
- 这样即使 `as` 断言错误，运行时仍能拦住大多数错误。

### 允许快速路径的条件

同时满足：

1. 目标约束是 `TYPE_UNION` 或 `TYPE_INTERSECTION`，且有 `detail`；
2. 静态检查的 `actual` 不是 `any` / `TYPE_VAR` / `TYPE_INVALID`；
3. `match_type(actual, expected) == MatchResult::Ok`；
4. 该位置确实发生运行时检查（声明、赋值、参数、返回、字段等）。

`as` 是显式静态断言，因此通过 `as` 得到的静态类型也可以参与快速路径；
文档需重申 `as` 不改变运行时值。

### 可关闭

增加环境开关（例如 `SKI_STATIC_FASTPATH=0`）以便：

- 对照测试；
- 出现回归时快速回退；
- 基准对比。

## 3. 方案对比

| 方案 | 说明 | 结论 |
|---|---|---|
| A. 按站点标记 | 类型检查在表达式节点上记录“静态已匹配”，编译器编码到指令/描述符 | **推荐** |
| B. 按 slot 标记 | 在 `SlotDesc.type` 上标记 | 拒绝：同一 slot 的后续赋值共享描述符，无法区分站点 |
| C. 新 opcode | `StoreSlotStatic` 等 | 拒绝：verifier、VM、JIT、序列化都要同步 |
| D. 每个站点专用约束 | 复制并特化 `type_constraint` | 拒绝：约束到处共享/复制，生命周期不可控 |

## 4. 设计（方案 A）

### 4.1 AST 标记

在相关节点上增加编译期字段（不进入运行时值）：

```cpp
struct symasgn {
    ...
    uint32_t static_checked : 1;
};

struct symdef {
    ...
    uint32_t static_checked : 1;
};

struct ufncall {
    ...
    /* 前 64 个实参的静态匹配位；其余实参不优化。 */
    std::uint64_t static_args;
};
```

- 类型检查在 `check_store_expr` / `check_direct_argument` / `check_return_expr`
  等位置设置；
- AST 节点的内存由 `ast_node_alloc` 管理，新增字段不涉及运行时所有权；
- `treefree` 不需要释放 POD 字段。

### 4.2 字节码编码

- **存储类指令**：在 `Instr.flags` 中占用一个专用 bit，或使用已保留的字段。
  落地前需逐个审计 `StoreSlot` / `StoreParam` / `StoreName` / `DefineSlot` /
  `DefineName` 对 flags 的现有用法。
- **调用**：`CallDesc` 增加
  ```cpp
  std::uint64_t static_args = 0;   // bit i: 第 i 个实参静态已匹配
  ```
  `CallDesc` 已经在 Proto 中按调用点存储，并在线程传输中序列化；新增字段需要
  payload 版本递增。
- **返回**：`Return` 指令的 flags bit。
- **字段 / 下标写入**：优先复用 `IndexDesc` / `ConstructDesc` 的保留字段；
  若没有，则先不做（见阶段划分）。

### 4.3 运行时入口

新增一个带“跳过 detail”参数的内部入口：

```cpp
bool type_constraint_matches_checked(
    const struct type_constraint *type, const struct value_t *value,
    bool deref_ref, bool detail_static_ok);
```

- `detail_static_ok == true` 时，`TYPE_UNION` / `TYPE_INTERSECTION` 分支跳过
  matcher，但仍执行 null / 可空性与掩码检查；
- 现有 `type_constraint_matches` 等价于 `detail_static_ok == false`；
- `coerce_store_value` 增加同样的可选参数，或在调用点先 coerce 再选择入口。

### 4.4 各执行路径

| 路径 | 需要改动 |
|---|---|
| AST | `eval` 的 `'='` / `'D'` / `'C'` 分支读取节点标记；`invoke_function_body` 接收 `static_args` |
| VM | `run_slot_op` / `run_param_op` / `run_symbol_op` / `run_call_op` 读取指令或 `CallDesc` |
| JIT | `ski_jit_*` helper 透传同样的标志 |
| 线程传输 | `CallDesc` 新字段的写/读；payload 版本 +1 |

## 5. 阶段

### F0：契约与开关

- 冻结上述语义、标记条件和可关闭开关；
- 加入内部统计（被跳过的检查次数）用于验证。

验收：文档完成；开关默认关闭时行为完全不变。

### F1：声明与 slot 存储（VM + AST）

- `let x: T = expr`、`x = expr`（固定类型 slot）；
- AST `'D'` / `'='` 与 VM `DefineSlot` / `StoreSlot`；
- 只优化 union / intersection 的 detail。

验收：`let x: union[...] = <静态匹配值>` 不再调用 matcher；错误值仍被拒绝。

F1 实验结果（已回退）：

- 实现了 `static_checked` 标记、`DefineSlot` 的 flags 位、
  `type_constraint_matches_checked` 与 `SKI_STATIC_FASTPATH` 开关；
- 确认跳过确实发生（VM 中 `flags=3, skip=1`）；
- 但 200 万次声明循环（`--vm`，SKI_JIT=0）：

  | 场景 | 快路径开 | 快路径关 |
  |---|---:|---:|
  | `let x: FastDrawable | FastSized = widget` | 532–539 ms | 524–538 ms |
  | `let x: int | string = i` | 11–12 ms | 11–12 ms |

- 结论：声明路径没有可测收益，默认开启会略慢 1–2%，因此回退。
  原因：builtin union 已有 exact mask，proto 一致性也已缓存，跳过 matcher
  省下的时间抵不过额外分支。

### F2：函数参数（CallDesc）

- `CallDesc.static_args`；
- `invoke_function_body` 按位跳过参数 detail；
- AST 调用路径同样传入。
- 基准：proto union 调用从 52 ms 降到接近 30 ms。

验收：静态匹配参数跳过；`any` 实参仍完整检查；错误实参仍报错。

F2 评估：poc 需要把 per-arg 掩码从类型检查带到 AST 调用节点、`CallDesc`、
`invoke_value` / `invoke_function_body` 以及 VM 的新帧初始化。收益只在
named / proto 成员的 union 参数上（微基准 52 ms → 约 30 ms）。在真实负载
证明它是热点之前，不建议投入。

### F3：返回值与字段

- `Return` 指令；
- struct 字段写入（`set_field` / 构造器）。

验收：行为与 F1/F2 一致。

### F4：下标写入与 ref 目标

- `IndexDesc` / ref target 的存储路径；
- 若描述符没有保留字段，评估是否值得增加。

验收：写回路径的跳过与拒绝行为正确。

### F5：文档、基准与全量验证

- 更新 `SYNTAX.md`、`docs/stdlib.md`、`docs/architecture.md`；
- 基准：`int | string`、proto union、MLP 训练；
- 全量 ctest、ASan/UBSan、TSan、docs sync。

## 6. 测试矩阵

| 维度 | 用例 |
|---|---|
| 接受 | 静态匹配的 union / intersection 参数、赋值、返回、字段 |
| 拒绝 | 静态不匹配仍报错；`any` 来源仍走完整检查；`as` 错误断言由外层检查兜底 |
| 掩码 | exact hit、member miss、named 混合 union |
| 路径 | AST、VM、JIT |
| 开关 | `SKI_STATIC_FASTPATH=0` 与默认结果一致 |
| 传输 | 跨线程调用含 `static_args` 的 CallDesc |
| 工具 | ASan/UBSan、TSan、docs sync |

## 7. 风险与对策

| 风险 | 对策 |
|---|---|
| 标记错误导致漏检 | 只跳过 detail；保留外层检查；差分测试开关 |
| flags 与指令语义冲突 | 逐 op 审计；优先使用 `CallDesc` 等独立描述符 |
| AST 节点布局变化 | 只加 POD 字段；确认 `treefree` / 序列化不受影响 |
| JIT 与 VM 不一致 | 同一 helper 透传标志；jit_differential 覆盖 |
| payload 版本变化 | 递增版本并更新读写两端 |
| 收益不足 | F2 完成后用基准决定是否继续 F3/F4 |

## 8. 工作量估算

```text
F0  0.5 天
F1  1–2 天
F2  2–3 天
F3  1–2 天
F4  1–2 天
F5  1 天
```

总计约 1–2 周。F2 是收益最明确的一步；如果 F2 后 proto union 仍高于 35 ms，
再决定是否继续。

## 9. 验收标准

- 静态匹配的 union / intersection 检查不再调用 detail matcher；
- `any` 来源、错误值与 `as` 错误断言仍被正确处理；
- AST / VM / JIT 结果一致；
- `SKI_STATIC_FASTPATH=0` 与默认行为一致；
- 全量 ctest、ASan/UBSan、TSan、docs sync 通过。
