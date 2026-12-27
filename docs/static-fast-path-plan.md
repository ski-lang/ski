# 静态运行时检查快路径计划

状态：**已实现并收尾（F0；F1/F2 实测无收益已回退；封闭精确类型变量快路径、P1–P3 JIT 快路径与 A1/A2 已落地，见第 10–58 节；后续 JIT 优化冻结）**。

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
  `CallDesc` 已经在 BytecodeIr 中按调用点存储，并在线程传输中序列化；新增字段需要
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

### F2：函数参数（CallDesc 携带 per-arg 标记）

> 实验结果（已放弃）：F2a 已完整实现并验证可运行，但没有可测收益。
> 200k 次 proto union 调用（`--vm`，`SKI_JIT=0`）：
>
> | 配置 | 耗时 |
> |---|---:|
> | 快路径开 | 108–114 ms |
> | 快路径关 | 110–114 ms |
>
> 原因：
> - 协议一致性缓存与成员 kind 掩码已经把匹配成本压低；
> - 调用/建帧/符号绑定开销占主导；
> - 部分 fast-call 入口在掩码到达 Executor 之前就完成了调用。
>
> 相关代码已全部回退，不保留。下面保留原设计供以后参考。

目标：直接调用点上，静态已匹配的实参在参数绑定时跳过 union / intersection
的 detail matcher；`any` 来源、spread、超过 64 个实参不优化。

#### F2a：单一掩码（跳过 detail）

1. **AST**
   - `struct ufncall` 增加 `std::uint64_t static_args = 0;`
     （`newcall` 初始化为 0，POD，不涉及所有权）。
2. **类型检查**（`src/interpreter/typecheck_call.cpp`）
   - 在按位置检查实参的循环中，对第 i 个实参：
     - `actual = infer(arg, env)`；
     - 若 `actual` 不是 `any` / `TYPE_VAR` / `TYPE_INVALID`，不是 `as`
       断言，且 `match_type(actual, expected) == MatchResult::Ok`，
       则置位 `call->static_args` 的第 i 位；
   - **索引必须与 `invoke_function_body` 消费的 args 顺序一致**：方法调用时
     接收者在 args[0]，掩码第 0 位对应它；默认参数未提供时为 0；
   - 可变参数：rest 位置按 rest 类型逐个判断；
   - spread 调用：掩码为 0；
   - `SKI_STATIC_FASTPATH=0` 时不清零也不设置（运行时忽略）。
3. **字节码**
   - `struct CallDesc`（`bytecode.h`）增加
     ```cpp
     std::uint64_t static_args = 0;
     ```
   - 编译器 `add_call_desc(...)` 从 `call->static_args` 取值；
   - `write_proto_meta` / `read_proto_meta` 序列化该字段，
     `kPayloadVersion` 递增；
   - verifier 不检查该字段（只是优化位）。
4. **运行时链路**
   - `invoke_function_body(def, args, out_self, uint64_t static_args = 0)`
     （`eval_call.cpp:152`）：
     - 参数绑定循环第 i 个参数：
       ```cpp
       bool skip = i < 64 && ((static_args >> i) & 1) &&
                   static_fastpath_enabled();
       if (!type_constraint_matches_checked(sl->type, args[i], true, skip))
           ...
       ```
     - 仍先执行 `coerce_store_value`；
   - `invoke_value(callee, args, out_self, static_args = 0)`
     （`eval_call.cpp:474`）与 `call_value_args_impl`
     （`eval_call.cpp:707`）透传；
   - `ski_vm_call_value_args(callee, args)` 增加带掩码的变体
     （`vm_bridge.cpp:1352`）；AST 调用点传 `call->static_args`。
5. **VM 快速帧**
   - `Executor` 增加 `std::uint64_t static_args_ = 0;`；
   - `run_call_op`（`vm_exec_calls.cpp`）从 `CallDesc` 读取掩码，
     在新帧初始化时写入目标 Executor；
   - `check_direct_param`（`vm_slots.cpp`）与 `run_param_op`
     （`vm_executor.h:565`）按参数索引使用该掩码；
   - 嵌套调用各自持有自己的 `static_args_`，不使用全局状态。
6. **JIT**
   - F2a 不优化 JIT：`ski_jit_*` 调用路径忽略掩码，仍做完整检查；
   - 结果必须与 VM 一致（只是没有加速）。

验收：

- proto union 参数（20 万次空调用）从约 52 ms 降到 ≤ 35 ms；
- `int | string` 参数不回归；
- `any` 实参仍完整检查；
- spread、默认参数、方法接收者、>64 实参结果正确；
- `SKI_STATIC_FASTPATH=0` 与默认行为一致。

#### F2b：exact 掩码（可选）

如果 F2a 后仍有明显成本，再增加第二个掩码：

```text
arg_static 与 param_type 完全相同 -> 跳过 coerce + match，直接转移所有权
```

- 只在类型节点完全相等时置位；
- 需要确认 `coerce_store_value` 在相同类型下确实无副作用（ref 包装、
  byte 提升等不会发生）；
- 收益大于 F2a 的 detail 跳过，但风险也更高。

#### F2c：JIT 支持（可选）

- 把 `CallDesc.static_args` 传入 JIT 生成的调用 helper；
- `jit_differential` 覆盖开/关掩码。

#### 测试矩阵

| 维度 | 用例 |
|---|---|
| 接受 | `int \| string`、proto union、intersection 参数 |
| 拒绝 | `any` 来源错误值；静态不匹配仍在调用前报错 |
| 边界 | spread、默认参数、variadic、方法接收者、>64 实参 |
| 后端 | AST、VM；JIT 仅一致性 |
| 开关 | `SKI_STATIC_FASTPATH=0` 结果一致 |
| 传输 | 含 `CallDesc.static_args` 的 BytecodeIr 跨线程往返 |
| 工具 | ASan/UBSan、TSan、docs sync |

#### 风险

| 风险 | 对策 |
|---|---|
| 掩码索引与参数顺序错位 | 用接收者/默认参数/variadic 用例覆盖；掩码位越界一律忽略 |
| 静态结论不可信 | 排除 `any`、类型变量、`as`；运行时仍做外层检查 |
| 快速帧与 AST 回退不一致 | 两条路径共用 `type_constraint_matches_checked` |
| 嵌套调用串位 | 掩码保存在各自的 Executor / 调用参数中 |
| payload 兼容 | 版本递增并测线程传输 |
| 收益不足 | F2a 后基准决定是否继续 F2b/F2c |

#### 工作量

```text
F2a  2–3 天
F2b  0.5–1 天（可选）
F2c  1 天（可选）
测试/文档  1 天
```

### F3：返回值与字段（已完成：见第 10、58 节）

- `Return` 指令；
- struct 字段写入（`set_field` / 构造器）。

验收：行为与 F1/F2 一致。

### F4：下标写入与 ref 目标（已完成：见第 11、58 节；ref 目标保留保守路径）

- `IndexDesc` / ref target 的存储路径；
- 若描述符没有保留字段，评估是否值得增加。

验收：写回路径的跳过与拒绝行为正确。

### F5：文档、基准与全量验证（已完成：见第 58 节与 roadmap）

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

## 10. 已实现：封闭精确类型变量快路径

旧的 F1/F2 只跳过 union detail matcher，实测没有收益。新的方向针对
**显式声明为封闭精确运行时类型的变量引用**，在类型不变的写入边界直接跳过
冗余的 `coerce_store_value` 与 `type_constraint_matches`：

- **可信类型**：仅限无 nullable、无类型实参的封闭精确类型：`int`/`float`/
  `bool`/`string`/`char`/`byte`/`bytes`/`tensor`/`error`/`null`、裸内置容器
  (`list`/`dict`/`set`/`deque`/`heap`)，以及解析为非协议、非泛型具体
  struct/enum 的具名类型。明确排除 `number`、`any`、union/intersection、协议、
  泛型/类型实参、类型变量以及 `ref`/`weak`（包括对 ref/weak 目标类型的猜测）。
- **可信来源**：右侧必须是对显式标注了同一封闭精确类型的变量的直接引用。
  `VarInfo::exact_declared_type` 记录显式声明类型（`let`/`const` 与带注解参数）；
  到达存储边界的只有字面量或表达式时仍走完整运行时检查。
- **覆盖站点**：
  - 变量声明 `let x: T = y`、`const x: T = y`：AST 节点标记，VM
    `DefineSlot`/`DefineName` 的 `kInstrFlagStoreExact` 位，JIT 对应 exact helper；
  - 普通变量赋值 `x = y`（包括参数与 upvalue 槽）：AST `symasgn` 标记，
    VM `StoreSlot`/`StoreParam`/`StoreName`/`StoreGlobal`/`StoreUpvalue` 标志位，
    JIT 对应 exact helper；
  - 直接函数调用的实参：`ufncall.static_args` / `CallDesc.static_args` 位掩码，
    AST、VM 快速帧、JIT 直接调用与 JIT 入口参数匹配统一跳过对应参数检查。
- **保留语义**：exact store 仍调用 `coerce_store_exact` 恢复可变存储视图
  (`value_thaw_for_store`)，保持 `const` 值拷贝的 COW 与只读视图语义；const
  目标赋值、控制流值、未初始化变量和符号重复等错误仍由原有检查处理。
  动态边界、非 exact 参数、spread/默认参数/rest 及方法调用等未证明的路径仍执行
  完整检查。
- **开关**：`SKI_STATIC_FASTPATH=0`（或 `false`/`off`/`no`）关闭标记设置，
  行为回到完整运行时检查；`CallDesc.static_args` 序列化字段使线程传输
  payload 版本递增到 `19`。
- **测试**：`tests/cases/typecheck.py` 覆盖 AST/VM/JIT、开关与动态来源错误；
  `tests/ski/runtime_misc.ski` 覆盖 exact 声明下的 const COW 语义；
  `jit_smoke` 与 `jit_differential` 验证 JIT 与 VM 一致。

## 11. 已实现：无约束存储与运行时强制精确槽位

- **无约束（`any`）目标存储快路径**：`coerce_store_unconstrained()` 在目标
  约束为 `any` 时只保留必需的当前 ref 包装规则、`std.linalg` 视图转换与
  `value_thaw_for_store()`，跳过对 `any` 必然成立的
  `validate_type_constraint`/`coerce_store_value`/`type_constraint_matches`
  检查。该优化不假设变量类型稳定，因此 `let a = 0; a = "s";` 等类型随赋值
  变化的程序语义不变；AST、VM、JIT 与各 helper 共用同一语义实现。
- **编译器运行时强制的精确槽位类型**：对未标注声明
  `let/const x = P { ... }` 或 `x = P.new(...)`，编译器会为槽位生成运行时
  类型约束（`compiler_analysis::runtime_enforced_slot_type`）。当该类型满足
  `type_is_exact_closed()` 时，`VarInfo::enforced_exact_type` 记录它作为
  VM/JIT 的额外可信来源；该信任是运行时槽位不变式，不是变量静态流类型。
- **后端隔离**：AST 求值器并不强制上述编译器推断槽位类型，因此
  `symdef.static_enforced_exact`、`symasgn.static_enforced_exact` 与
  `ufncall.static_enforced_args` 只由编译器并入字节码/`CallDesc` 标记，
  AST 求值器仍只看显式声明产生的 `static_exact`/`static_args` 并执行完整检查。
  `SKI_STATIC_FASTPATH=0` 关闭所有静态 exact 标记生成；无约束 `any` 存储
  快路径是死约束消除，不依赖该开关。
- **融合存储与自增自减**：无约束 `any` 目标的复合赋值、自增自减以及融合二元
  存储（`CompoundSlot`/`IncDecSlot`/`BinarySlots`/`BinarySlotConst` 及 name/
  global/upvalue/param 对应路径）同样跳过死约束检查，并保留 ref 包装、
  `std.linalg` 视图转换与 COW 语义。`int`/`byte`/`float` 精确标量槽位的自增
  自减由运行时槽位不变式保证结果类型，直接跳过重复约束校验。
- **标量转换与返回值快路径**：`coerce_store_value` 对目标与当前值同为
  `int`/`float`/`byte`/`char`/`bool`/`string`/`bytes`/`tensor`/`null` 且不需要
  当前 ref 包装的场景直接跳过转换分支；新增 `coerce_return_value` 统一返回值
  ref 解包与标量转换，在 AST、VM、VM-JIT 桥与 JIT epilogue 共享，相同标量
  返回类型直接返回结果。
- **单步字段/下标写入快路径**：新增 `assign_single_index_symbol`、
  `compound_single_index_symbol`、`increment_single_index_symbol`，VM/JIT/AST
  对单步字段写入、复合赋值和自增自减直接操作 struct 字段，避免临时索引/
  `path_payloads` 向量、链式路径遍历及多余的容器准备；单步非字段 dict 写入复用
  `assign_dict_index_fast`。多步链、slice、ref/userdata/可索引 struct 协议和
  payload 赋值仍走完整通用路径。
- **字段读取缓存与标量字段检查**：将 `read_field_cached` 的 struct/enum 成员
  缓存逻辑提取为共享 `read_member_cached`，JIT `GetFieldName` 也携带
  `MemberCacheEntry` 指针并复用同一缓存（在编译期按 `consts` 大小预留
  `member_ic`，线程传输克隆仍清空缓存）。struct 字段写入和自增自减在运行时
  目标/结果已是匹配的标量类型时跳过 `type_constraint_matches`。
- **值接收者 `&self` 方法调用 token 复用**：JIT 方法调用快速路径不再每次都
  克隆缓存 `function_def`，而是把 caller-owned 写回 token 压入
  `thread_state::pending_out_tokens` 栈；JIT Return 辅助函数优先使用
  `def->out_token`，否则使用栈顶 token。嵌套调用、ref 接收者、wrapper 自带
  token 和 VM 回退路径保持原有行为。
- **测试**：`tests/cases/typecheck.py` 增加未标注变量改类型、分支/循环改类型、
  推导精确 struct 存储及动态错误值拒绝用例。

## 12. 已实现：只读 `&self` 方法跳过接收者写回 token

- **字节码静态分析**：`finalize_proto` 计算 `BytecodeIr::inout_self_unchanged`。
  仅当方法是普通 `&self` 主体、参数直达帧、且不含闭包/defer/handler 时，扫描
  最终字节码确认没有写入参数 0 或 `self`：包括 `Store/Compound/IncDecParam 0`、
  以参数 0 或 `self` 为根的 `Assign/Compound/IncDecIndex`、
  `StoreBack/StoreResultBack`（含 place 形式），以及同名 name/global 写入。
  闭包/defer/handler、装饰器 wrapper、非直达参数帧一律保守留在原路径。
  该标志随 BytecodeIr 序列化，线程传输 payload 版本由 `19` 递增到 `20`。
- **VM/JIT 调用点**：值接收者 `&self` 方法的分析结果为真时，不再克隆
  `function_def`、也不分配 `inout_token`。JIT 仍向
  `thread_state::pending_out_tokens` 压入一个空 sentinel，保证嵌套调用的 Return
  不会误消费外层调用的 token，并保持栈平衡。ref 接收者、wrapper 自带 token、
  装饰器 hidden body 的多次调用/延迟调用检查和只读接收者诊断都不变。
- **调用缓存**：`MethodCallCacheEntry` 缓存编译后的 JIT entry 与
  `&self` 分析结果，命中时跳过重复的 proto/cache 查找；VM 的
  `MemberCacheEntry` 同样缓存该方法分析结果。VM `CallMethod` 的实参数组
  （`self` + 参数）使用栈上 `std::array`，仅在超过容量或 AST fallback 时才
  分配 `std::vector`。
- **基准**（200 万次调用，本地 WSL CPU-time 中位数）：
  `method_inout_read.ski` JIT `815 -> ~417 ms`、VM `1738 -> ~1119 ms`；
  `method_nop.ski` JIT `698 -> ~314 ms`、VM `1545 -> ~918 ms`；
  普通 `method_read.ski` 与 `fn_nop.ski` 保持一致，无回退。
- **测试**：`tests/cases/language_core.py` 增加“变更外层 `&self` 内嵌套调用只读
  `&self` 方法”和“只读装饰器 hidden body 被调用两次仍报错”的回归用例。

## 13. 已实现：JIT 帧开销与 `&self` 写回路径优化

- **按帧能力裁剪 prologue/epilogue**：只有包含闭包或 `defer` 的 ir 才调用
  `ski_jit_push_cell_mark`/`ski_jit_close_cells`；只有 `uses_handlers` 才调用
  handler mark/discard；只有 `uses_defers` 才调用 `ski_jit_run_frame_defers`。
  不影响无这些能力的普通函数帧，同时保留嵌套调用/异常路径的清理语义。
- **精确 scratch 槽位**：JIT 帧不再固定预留 16 个 `StoreBack` 临时槽，而是按
  `StoreBackPlace`/`StoreResultBackPlace` 的实际字段深度计算
  `store_back_scratch`。普通函数帧的初始化、清理循环和栈帧大小都随之缩小。
- **调用入口小优化**：`ski_jit_enter` 的参数解冻改为按值类型内联处理，避免为
  `int`/`bool`/`null` 等不可只读值调用外部 helper；`call_save` 仅在
  package/source 实际变化时复制恢复字符串。`function_vm_cache` 缓存
  `jit_has_tail_call`，直接 JIT 调用不再每次扫描 ir 查找 `TailCall`。
- **`&self` token 复用与移动**：`scope_context` 增加已消费 token 的空闲列表，
  `inout_token_make` 复用已结束的 call-site token；fiber teardown/adopt 时清空。
  无闭包/defer/handler 的简单 `&self` 帧在 Return 时把 receiver 值直接移入
  token（`inout_token_store_owned`），避免 `dupval` 一次并由 epilogue cleanup
  跳过该槽位。
- **StoreBack 消费式写入**：JIT `StoreBack` 对 slot/param 写入使用
  `ski_jit_store_slot_consumed`/`ski_jit_store_param_consumed`，写入后不再为了
  丢弃而复制一份结果值；普通 `StoreSlot`/`StoreParam` 仍保持返回复制值的栈语义。
- **基准**（本机 WSL CPU-time 中位数，200 万次循环调用；对比本次改动前）：
  `fn_nop.ski` JIT `283 -> 238 ms`；`ret_annot.ski`（500 万次调用）
  JIT `737 -> 636 ms`；`method_read.ski` JIT `381 -> 330 ms`；
  `method_inout_read.ski` JIT `475 -> 357 ms`；
  `field_self_inc.ski` JIT `971 -> 876 ms`。

## 14. 已实现：JIT 槽位整数运算与读写快路径

- **融合槽位运算内联整数路径**：x86-64 与 AArch64 JIT 同步对
  `BinarySlotConst`、`BinarySlots`、`CompoundSlot`、`IncDecSlot` 在目标槽位为
  非 `const` 且类型为 `any`/非 nullable `int` 时，直接检查操作数是否为 `T_int`、
  内联 `+`/`-` 与 `++`/`--` 计算；溢出、非整数或类型不匹配仍回退到原 helper，
  保持错误、诊断、COW 与值语义一致。postfix `IncDecSlot` 在快路径中把旧整数
  对象所有权移交给栈结果，避免额外复制。
- **槽位读写与整数常量**：两种后端均对 `StoreSlot` 的整数源/目标内联消费式
  写入与结果复制；`LoadSlot` 对 `T_int` 走直接整数复制路径（`interned` 小整数
  直接共享）；`LoadParam` 对 interned 整数直接共享；JIT `LoadConst` 对非共享
  整数常量直接调用 `ski_jit_int`，不再经过通用 `dupval`；`Add`/`Sub` 与
  `CmpJump` 对两个 `T_int` 操作数内联计算/比较，溢出或非整数回退 helper。
- **基准**（本机 WSL CPU-time 中位数，200 万次循环）：
  `loop_empty.ski` JIT `99 -> ~61 ms`；`ret_annot.ski`（500 万次调用）
  JIT `648 -> ~477 ms`；`loop_store_x` `82 -> ~58 ms`；
  `loop_inc_a` `79 -> ~62 ms`；`loop_compound_a` `92 -> ~72 ms`；
  `loop_binary_ab` `96 -> ~73 ms`；`fn_nop.ski` JIT `237 -> ~194 ms`。

## 15. 已实现：JIT 条件比较融合与赋值结果丢弃

- **条件比较融合**：x86-64 与 AArch64 JIT 识别
  `LoadSlot|LoadParam|LoadConst, LoadSlot|LoadParam|LoadConst, CmpJump`
  组成的循环/条件序列，在操作数均为整数或整数立即数时直接读取槽位/参数载荷
  做有符号比较并跳转，不再为两个临时栈值分配、复制和释放整数对象。常量组合
  及左右顺序均支持；跳转目标落在融合指令中间、栈深度不匹配或操作数不是整数时
  不融合，非整数路径仍按原顺序加载值并调用通用比较 helper，保持错误定位、
  类型错误与桥接对象语义一致。AArch64 后端同步实现相同策略。
- **赋值结果丢弃**：对随后紧跟 `Pop`（允许跨过无副作用的 `PushScope`/`PopScope`）
  的 `StoreSlot`、`BinarySlotConst`、`BinarySlots`、`CompoundSlot`、`IncDecSlot`，
  JIT 直接完成槽位写入并跳过 `Pop`，快路径不再为已丢弃的表达式结果分配第二份
  整数副本；慢路径仍调用原 helper，并在释放其返回的重复结果后清空栈槽。
  `Pop` 本身对空指针和 `interned` 小整数跳过 `ski_jit_free` 调用。两种后端均
  覆盖前/后缀 `IncDecSlot`，并保持溢出、异常、GC 根与 ref/COW 语义一致。
- **基准**（本机 WSL CPU-time 中位数，200 万次循环；对比 `3e87972c`）：
  `loop_empty.ski` JIT `59.1 -> 30.5 ms`；`loop_store_x` `59.2 -> 28.0 ms`；
  `loop_inc_a` `65.1 -> 37.4 ms`；`loop_compound_a` `73.3 -> 36.6 ms`；
  `loop_binary_ab` `72.9 -> 35.8 ms`；`ret_annot.ski`（500 万次调用）
  JIT `485.2 -> 397.6 ms`；`fn_nop.ski` `190.4 -> 155.7 ms`；
  `field_self_inc.ski` `893.6 -> 816.6 ms`；`method_read.ski`
  `301.6 -> 252.3 ms`；`method_inout_read.ski` `323.3 -> 275.7 ms`。

## 16. 已实现：P0 轮询降频、调用缓存与更多结果丢弃

- **循环轮询合并与降频**：`thread_state::poll_countdown` 初始为 32，JIT 回边
  循环头只在计数归零时调用合并 helper `ski_jit_poll`（依次检查中断/执行预算，
  未中止时执行 GC safepoint），其余回边仅做一次递减和分支。直接 JIT 调用后的
  中断与控制展开检查合并为 `ski_jit_post_call`；`Call`/`CallMethod` 末尾重复的
  `control_needs_unwind` 检查已删除。两种后端同步实现。SIGINT 响应仍由
  `jit_smoke` 的中断用例覆盖（最多延迟 32 次回边）。
- **直接调用 callsite 缓存**：`BytecodeIr::call_ic` 为每个 `CALL` 保存
  `DirectCallCacheEntry`，用 `function_code` 的共享所有权保持目标代码存活，
  命中时校验代码身份与参数（全 `any` 参数函数跳过逐参数约束遍历），并继续用
  当前 callee 的 `function_def` 传入帧以保留闭包环境；线程转移与 BytecodeIr 复制路径
  清空该缓存。
- **更多赋值结果丢弃**：丢弃检测扩展至 `StoreParam`/`CompoundParam`/`IncDecParam`、
  `StoreGlobal`/`CompoundGlobal`/`IncDecGlobal`、`StoreName`/`CompoundName`/
  `IncDecName` 以及 `AssignIndex`/`CompoundIndex`/`IncDecIndex`。参数、全局和名字
  写入新增 consumed helper 变体，丢弃路径不复制返回值；索引写入在 helper 返回后
  释放结果并清空栈槽。前缀/后缀 `IncDec`、`exact` 写入和错误清理保持原语义。
- **truthy 条件融合与内联**：`JumpIfFalse`/`JumpIfTrue` 对 `T_int`、`T_bool`、
  `T_null` 内联真值判断，仅在需要释放非 interned 整数或复杂类型时调用 helper；
  `LoadSlot|LoadParam` 后接 `JumpIfFalse|JumpIfTrue` 进一步融合，直接读取槽位/
  参数做条件跳转，跳过临时值分配与释放。非整数/错误路径仍按原顺序加载并调用
  `ski_jit_truthy`，保持诊断位置一致。
- **基准**（本机 WSL CPU-time 中位数，200 万次循环；对比 `d012bd45`）：
  `loop_empty.ski` JIT `28.5 -> 13.1 ms`；`loop_store_x` `29.7 -> 13.8 ms`；
  `loop_inc_a` `37.9 -> 20.7 ms`；`loop_compound_a` `39.0 -> 22.4 ms`；
  `loop_binary_ab` `37.9 -> 22.2 ms`；`ret_annot.ski`（500 万次调用）
  JIT `424.5 -> 374.5 ms`；`fn_nop.ski` `166.3 -> 136.5 ms`；
  `field_self_inc.ski` `863.6 -> 808.4 ms`；`method_read.ski`
  `251.6 -> 232.7 ms`；`method_inout_read.ski` `275.1 -> 255.7 ms`。

## 17. 已实现：P1 字段/下标缓存、常量键写入融合与轻量帧

- **字段读取基址融合与缓存**：编译器对 `base.field`（`base` 为直接
  slot/param/global，字段名为字面量）发射 `GetIndexBaseCached`，并把字段名
  作为 `IndexDesc::const_key`。共享 `IndexReadCacheEntry` 扩展了 struct/enum
  字段缓存（owner、variant、field、key 身份）；VM 与 JIT 直接借用基址读取
  字段，不再复制/释放临时容器包装，也不再每次执行字段名哈希查找。方法值、
  私有访问、非字段容器和错误路径仍回退到共享 `read_member_value`，保持只读
  传播、enum variant 以及诊断一致。`structtype_field_index`/variant 查询改用
  `std::string_view` 透明哈希表，JIT 字段 helper 保留本地命中快路。
- **常量键写入融合**：编译器对单步 `place[key] = value` 与 `obj.field = value`
  （`base` 为 slot/param/global 且下标表达式可常量折叠）设置
  `IndexDesc::const_key` 并省略栈上下标加载；verifier 相应调整栈效果并校验
  常量与单步约束。JIT 新增 `ski_jit_assign_index_const` 及 consumed 变体，
  VM `run_index_write_op` 同样直接传入只读常量键；新增共享
  `assign_index_const_symbol` 与 `IndexWriteCacheEntry`（struct/enum 字段
  owner/key/field 缓存，dict size/index 校验），避免每次写入为常量键分配
  字符串包装并跳过重复字段/字典查找。
- **写入快速路径语义**：单步 struct 字段写入使用缓存字段索引，直接完成
  `coerce_store_value`、标量匹配/约束检查、`ensure_unique_struct` COW 分离与
  等值写回；dict 写入在键允许、非只读、无环风险时使用借用常量键与逻辑位置
  缓存，否则回退完整路径；list 写入处理负下标与 `ensure_unique_list`。只读
  容器、const 目标、enum/frozen 拒绝、私有字段、类型不匹配、字段缺失、slice、
  ref/userdata、递归容器与多步链均保留原有检查、错误信息和写回语义；丢弃
  结果时仍不复制返回值。
- **下标读取与写入补充快路**：JIT `read_index_borrowed` 在 `T_list` 且下标为
  `T_int` 时直接做边界检查、只读传播与 `dupval`；dict 读取缓存命中先于
  `dict_key_allowed`。VM `read_index_cached` 与 JIT 一致支持字段缓存，并仅在
  常量键时启用基于对象身份的字段缓存，避免动态键地址复用导致误命中。
- **方法调用缓存快速路径**：`MethodCallCacheEntry` 缓存全 `any` 参数标记
  `args_any` 和调用点行列；缓存命中时跳过逐参数 `jit_args_match` 与重复
  code/eligibility 校验，私有检查仅在 `_` 前缀时执行。JIT 方法调用 helper
  在非 `&self` 缓存命中时直接分发到已缓存入口，并在入口返回后统一检查中断与
  fail/recover 控制，快路径省去额外的 `ski_jit_control_needs_unwind` 调用
  （慢路径保留），同时修正调用点行列以保持错误调用栈一致；`&self` 的
  receiver 移动写回避免一次共享指针复制。`read_member_cached` 与 JIT 字段
  读 helper 的私有检查同样受 `_` 前缀门控。
- **轻量叶子帧 prologue/epilogue**：x86-64 与 AArch64 同步对
  `simple_prologue`/`simple_epilogue` 帧（无 pattern frame、类型环境、闭包、
  name 槽、handler、defer）使用组合 helper `ski_jit_enter_frame` 与
  `ski_jit_finish_frame`，在一次调用内完成进入、GC 根压栈/弹出、GC 压力
  收集和值清理，省去独立的 root mark push/pop 与 cleanup 调用；
  `thread_state::frame_root_mark` 保存帧根标记，AArch64 后端保持相同策略。
- **缓存生命周期**：`BytecodeIr` 复制、线程转移与克隆路径清空新增的
  `index_write_ic`（与既有 inline cache 一致），JIT 编译按需要分配缓存数组；
  序列化格式未新增字段，既有 `IndexDesc::const_key` 字段在读取/写入两端继续
  保留，线程转移仍会重建可变缓存。
- **常量目标写入诊断一致**：JIT 索引写 helper 通过 packed location 高位携带直接 slot/param 的 `is_const` 标记（不改变 C helper ABI 与序列化格式），并在 `AssignIndex`（含常量键）、`CompoundIndex`/`IncDecIndex` 与 `StoreBackPlace`/`StoreResultBackPlace` 路径传入；Upvalue 基址从 cell 读取 `is_const`。VM/JIT 对 const 局部 struct/dict/list 字段与下标写入现统一报告 `cannot assign to constant <name>`，非 const 只读视图仍保留原有 `cannot modify a read-only ...` 错误。
- **测试与验证**：新增/执行针对字段 COW、常量键 dict/list/global 写入、ref
  目标、容器回退、私有/只读/越界/字段缺失错误的 VM/JIT 差分与
  `SKI_GC_STRESS=1` 检查；`verify_final8.sh` 全量测试、`jit_smoke`、
  `jit_differential`（43 例）、C++ 目标、`run_lint_modified.py`、
  `check_docs_sync.py`、`run_typecheck_both.sh` 和 `bench_jit.py --check` 通过。
  `SKI_STATIC_FASTPATH=0` 语义保持，既有优化开关不变。
- **基准**（本机 WSL CPU-time 中位数；P0 `4b9b5da1` 对 P1 当前树）：
  `field_self_inc.ski` JIT `772.9 -> 620.2 ms`；`method_read.ski`
  `232.2 -> 196.2 ms`；`method_inout_read.ski` `254.5 -> 216.9 ms`；
  `loop_empty.ski` `13.3 -> 12.2 ms`；`loop_store_x.ski` `11.1 -> 11.0 ms`；
  `loop_inc_a.ski` `21.5 -> 20.2 ms`；`loop_compound_a.ski` `20.4 -> 21.2 ms`；
  `loop_binary_ab.ski` `21.6 -> 21.1 ms`；`ret_annot.ski` `338.1 -> 342.2 ms`；
  `fn_nop.ski` `134.1 -> 133.1 ms`。官方基准 JIT 对 P0：`field_bench`
  `0.135 -> 0.072 s`（约 1.9x）、`index_bench` `0.074 -> 0.067 s`、
  `index_write_bench` `0.087 -> 0.063 s`（约 1.4x）；其余基准通过
  `bench_jit.py --check` 门限。

## 18. 已实现：调用/叶子帧合并、模式帧特化与生成代码字段缓存命中

- **直接调用与叶子帧开销**：生成代码的普通 `Call` 快路径改为单次
  `ski_jit_direct_call` helper，把目标解析、原生 entry 调用、callee 释放和
  调用后中断/预算/控制检查合并；未命中时返回 marker 并走原有慢路径。
  `thread_state` 构造时预留保存/句柄/延迟/迭代相关向量容量，`call_save` 不再
  内嵌包名/源文件名 `std::string`，仅在真正跨包/跨文件调用时压入独立的恢复栈；
  `enter_impl` 的源文件 intern 改为在需要压诊断帧时才调用，并使用按当前源名
  缓存的 `diag_current_interned_source()`（源名变化时失效）。两种后端同步。
- **`&self` 写回 token 快路**：对 JIT 调用点 token，返回值发布时通过
  `inout_token_publish_move` 从 `thread_state::pending_out_tokens` 直接移动到
  结果栈，避免一次 shared_ptr 原子增删；新增 pending token 的
  `inout_token_store(_owned)_pending` 变体。普通 slot/param/global/name
  `StoreBack` 合并为 token 取出 + consumed 写入 helper（
  `ski_jit_store_back_slot/param/global/name`），成功路径不再额外复制并释放结果
  值；upvalue 与 `StoreResultBack` 保留原路径。
- **模式调用帧特化**：`ski_vm_bind_pattern_frame` 对“全部参数均为模式、槽位
  直接绑定且无需名称/闭包/defer/handler 作用域”的帧增加无作用域快路径：直接
  使用缓存的 `ParamPatternPlan` 校验并绑定槽位，不再每次 `push_closure_scope`、
  构造 `function_def` 临时 shared_ptr 或重走 `prepare_function_body`；复杂模式
  仍走原慢路径。dict 模式计划改为单次查找并记录下标后复制绑定值，避免重复
  `dict_find_index`。模式帧可使用组合 `ski_jit_enter_frame` prologue（先压
  GC 根再绑定参数，慢绑定仍保留作用域 push），AArch64 后端同步对应生成代码。
- **生成代码字段缓存命中**：`struct_value_t`/`enum_value_t` 增加
  `payload_raw` 镜像，`struct_payload` 增加全局唯一递增 `id`（按线程分段计数，
  防地址复用 ABA）。`IndexReadCacheEntry` 缓存 `field_payload`、
  `field_payload_id` 与字段槽指针 `field_slot`，在 VM/JIT 字段缓存填充或命中
  时更新。x86-64 与 AArch64 的 `GetIndexBaseCached` 字段读取生成代码先校验容器
  类型、`readonly`、类型的 `def`、当前 `payload_raw`/`id` 与缓存槽指针；命中
  且字段值为 `int`/`bool`/`null` 时直接内联复制（interned 小整数零开销），否则
  回退原 helper 或调用 `ski_jit_dup`，只读容器、容器值字段和错误路径仍走完整
  语义。索引 helper 还缓存直接 global 基址解析结果（校验 global owner 与
  generation），降低全局字典读/写解析成本；dict/list 写路径的 COW、只读与
  错误检查保持不变。
- **测试与验证**：完整通过 `verify_final8.sh` 全量测试（AST/VM/typecheck 等）、
  `jit_smoke`、`jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`check_docs_sync.py`、针对性模式/字段
  COW/ref/const 错误差分的 `SKI_GC_STRESS=1` 用例及 `bench_jit.py --check`；
  继续覆盖 `&self` 装饰器、嵌套 `&self` 写回、模式失败和结构体别名修改。
- **基准**（本机 WSL，JIT；对比 P1 基线/近似同机测量）：
  `field_bench` `0.072 -> 0.043 s`；`pattern_bench` `0.228 -> 0.147 s`；
  `call_bench` `0.153 -> 0.137 s`；`method_bench` `0.059 -> 0.047 s`；
  `index_write_bench` `0.064 -> 0.061 s`；typed_bench 中
  `field_self_inc` 相对 P0 `837.1 -> 599.4 ms`、`method_read`
  `232.0 -> 157.1 ms`、`method_inout_read` `256.0 -> 183.1 ms`、
  `ret_annot` `340.1 -> 307.8 ms`、`fn_nop` `133.0 -> 120.2 ms`。
## 19. 已实现：轻量字段载荷、模式/字段写入快路与微小调用特化

- **直接调用微小叶子体**：`DirectCallCacheEntry` 增加微小体元数据，
  `analyze_tiny_direct_call` 识别 `LoadParam+Return`、标量
  `LoadConst+Return`、两个 `LoadParam` + `Add`/`Sub`/`Mul` + `Return`。
  `ski_jit_direct_call` 在缓存命中且原参数匹配已通过（或参数全为 `any`）后，
  直接移动返回参数、复制标量常量或计算整数结果并释放 callee 与其余参数，
  不再进入 callee 帧。仅在非方法/非变参/非生成器/无闭包/defer/handler/names/
  type-env/upvalue/模式参数、返回标注为精确标量且实际类型匹配、整数运算不
  溢出、非 tail/trampoline 且当前递归深度低于 `max_depth` 时启用；参数约束与
  coercion、返回转换、溢出、非标量、控制/预算中断仍保持原入口语义，未处理时
  callee 与 args 原样保留以便完整回退。
- **微小方法体**：`MethodCallCacheEntry` 缓存方法字段/参数/操作元数据；
  `analyze_tiny_method_call` 按方法实际字节码形状识别
  `GetIndexBaseCached+Return`（读取 `self.field` 返回标量）和
  `GetIndexBaseCached+LoadParam+Add+Return`（`self.field + param` 整数加法），
  要求字段基址为 receiver param 0、常量字段名可解析且非私有。两类缓存命中
  路径在 receiver 为同一定义的 struct、非私有字段、返回类型精确匹配（或无法
  转换时回退）、整数不溢出、非 `&self`/tail 且深度受限时直接读取
  `payload->fields` 返回结果并释放 receiver 与参数，省去方法帧、token 与
  epilogue；`inout_receiver`、生成器、变参、默认参数、模式参数、闭包、defer、
  handler、names、泛型参数、upvalue 或字段/参数/返回不匹配时回退原 JIT/VM
  路径。所有方法 ir 都会设置 `may_need_type_env`，但这类简单字段/加法体
  不查询 type env，因此该标记不阻止微小方法快路。私有字段、只读、COW 和
  `&self` 写回语义保持原样。
- **字段载荷内联存储**：`struct_field_list` 为 `struct_payload::fields` 提供
  内联容量 2 的轻量数组，复制/move 保持原有指针浅拷贝语义并正确管理超过
  2 个字段时的堆缓冲；常见 1-2 字段 struct/enum 字面量构造、COW payload
  复制和字段快照不再为字段向量单独分配堆内存。dict 嵌套键检查与 GC 字段遍历
  等调用点适配 `begin/end` 与指针迭代。
- **模式 dict 查键与字面量容器预留**：模式参数计划在 dict 无 lazy member 且
  条目数小于 16 时直接线性比较 `dict_key_equals`（保持首次匹配语义），lazy
  或较大 dict 仍调用 `dict_find_index` 使用索引/lazy 逻辑；JIT
  `ski_jit_new_list`/`ski_jit_new_dict` 在填充前按元素数 `reserve` payload
  容量，减少列表/字典及模式实参构造中的扩容复制。
- **字段写入标量转换快路**：`assign_index_const_symbol` 的单字段写入在字段类型
  与标量值类型精确匹配时跳过 `coerce_store_value` 与重复类型匹配；bytes/tensor
  仍通过 `value_thaw_for_store` 清除只读位。当前字段值为 ref、需要数字/char/
  byte 转换、类型不匹配、非标量字段、切片、私有字段、只读容器或复杂链时保留
  原 coercion、类型错误、COW 与写回语义。
- **两槽线程局部缓存**：`cache_for` 增加第二组
  `(function_code*, function_vm_cache*)` thread-local 快槽；命中第二槽时交换
  到首槽，减少交替调用（如模式辅助、直接/方法调用）反复查找 `vm_caches`；
  `release_vm_cache` 同步失效两个快槽，线程转移/BytecodeIr 克隆仍清空可变 inline
  cache。
- **测试与验证**：通过 `verify_final8.sh` 全量测试、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`run_typecheck_both.sh`（AST/VM）、
  `check_docs_sync.py`、`check_a64_syntax.sh`、针对性 fusion/discard/p0/const
  debt 用例，以及微小函数/方法、模式、结构体 COW 与递归深度限制用例（其中
  `SKI_GC_STRESS=1` 覆盖微小调用、模式与结构体 COW 组合）；`bench_jit.py --check`
  通过。微小方法修正为匹配真实
  `GetIndexBaseCached` 单指令开头（方法体的 `GetIndexBaseCached` 自带基址，
  不会额外发射 `LoadParam`）后，`method_read` 快路由死代码变为生效。
- **基准**（本机 WSL，JIT；对比本轮前记录/同机近似测量）：
  官方 `bench_jit.py` 中 `method_bench` `0.048 -> 0.026 s`（约 1.85x）、
  `call_bench` `0.075 -> 0.073 s`、`field_bench` `0.043 -> 0.042 s`、
  `pattern_bench` `0.143 -> 0.142 s`、`fib_bench` `0.150 s`，其余基准保持
  原速并通过 `--check` 门限；typed_bench 中 `method_read`
  `162.0 -> 90.3 ms`、`ret_annot` `174.4 -> 153.3 ms`、`fn_nop`
  `72.0 -> 63.8 ms`，`method_inout_read` 保持 `~188 ms`（`&self` 仍走完整
  写回路径），`field_self_inc` 约 `600-620 ms` 处于同机波动范围。
## 20. 已实现：`&self` 不变体微小方法快路与 `DefineSlot`/`ClearSlot` 快路

- **`&self` 不变体的微小方法快路**：`analyze_tiny_method_call` 不再一律排除
  `inout_receiver`，而是仅在 `inout_self_unchanged` 为真且无
  `suppress_inout_capture` 时允许 `GetIndexBaseCached+Return` /
  `GetIndexBaseCached+LoadParam+Add+Return` 进入微小方法路径。调用方原有的
  `store_back_expected` 检查、只读 receiver 拒绝和写回目标校验仍完整执行；
  `try_tiny_method_call` 额外校验 `self_is_inout` 对应的
  `self_unchanged`、无 `method->out_token`、写回目标存在且 receiver 非只读。
  由于不变体不发布写回 token，微小路径直接返回标量结果并释放 receiver/参数，
  后续 `StoreBack` 保持原有的无 token no-op 语义；有 `&self` 写入、装饰器
  wrapper、`out_token`、只读/临时 receiver、溢出或返回类型需转换时仍回退原
  JIT/VM 路径。递归深度、tail 和中断/控制检查保持与普通微小方法一致。
- **`DefineSlot` 整数快路与结果丢弃融合**：`jit_collect_discard_results` 将
  `DefineSlot` 与其后的 `Pop` 配对（`DefineSlot` 返回 `null` 单例），JIT
  x86-64 与 AArch64 均在丢弃路径省略结果存储、`Pop` 及额外空值复制/释放；
  非精确 `DefineSlot` 在目标 slot 为空、slot 接受整数快路且源值为 `T_int`
  时直接内联写入 slot 指针并清空源栈槽，不再调用 `ski_jit_define_slot` 的
  校验/转换 helper。非 `int`、非空旧值、const、exact 标志、类型约束不匹配
  或需 `coerce_store_unconstrained` 的 ref/容器转换仍回退原 helper，保持错误、
  只读和 GC 语义；两种后端同步实现。
- **`ClearSlot` 无捕获快路**：对不含闭包、defer 及 handler 的 ir，局部 slot
  不可能被 upvalue cell 捕获；x86-64 与 AArch64 的 `ClearSlot` 改为直接清除
  slot 指针并调用 `ski_jit_free`，对 interned 整数跳过释放调用，不再每次调用
  `ski_jit_clear_slot` 并扫描 `open_cells`。含闭包/defer/handler 的帧保留原
  helper 路径，确保 open upvalue 关闭与 GC 根行为不变。
- **测试与验证**：通过 `verify_final8.sh`、`jit_smoke`、`jit_differential`
  （默认与 `SKI_STATIC_FASTPATH=0`）、`run_cpp.sh`、`run_lint_modified.py`、
  `run_typecheck_both.sh`、`check_docs_sync.py`、`check_a64_syntax.sh`、
  针对性 fusion/discard/p0/const debt 测试、`SKI_GC_STRESS=1` 定向用例和
  `bench_jit.py --check`；新增验证覆盖 `&self` 不变体读取/加法、只读 receiver
  与临时 receiver 的错误差分，以及块级 `DefineSlot`/`ClearSlot` 循环。
- **基准**（本机 WSL，JIT；对比第 19 节基线）：
  `method_inout_read.ski` `188.2 -> 108.7 ms`（`&self` 不变体不再进入方法
  帧/token）；`scope_bench` `0.050 -> 0.029 s`（`5.62x -> 9.76x`），
  `DefineSlot`/`ClearSlot` 循环开销明显下降；`method_read` `91.5 ms`、
  `method_bench` `0.027 s`、`field_self_inc` `598.1 ms` 等保持，其余官方基准
  通过 `bench_jit.py --check` 门限。
## 21. 已实现：生成代码 struct 字段写入缓存快路

- **字段写缓存元数据**：`IndexWriteCacheEntry` 增加缓存字段 payload 指针/
  payload id/字段槽指针以及 `field_fast`（仅精确 `int` 字段置位）；通用
  `assign_index_const_symbol` 在字段解析与成功写入后刷新这些信息，且
  `field_fast` 随字段类型变化失效。缓存生命周期与原有 `index_write_ic`
  一致，仍在线程转移、BytecodeIr 克隆与释放时清空。
- **生成代码内联校验 + 专用写回 helper**：x86-64 与 AArch64 的
  `AssignIndex` 常量键字段写入在调用通用 helper 前走生成代码快路：校验
  直接 slot/param 基址非空、容器为 struct、容器非只读、定义匹配
  `field_owner`、字段 variant/index 有效、`field_fast`、源值类型为
  `T_int`、当前 `payload_raw`/id 与缓存一致、旧字段槽值为空或 `T_int`。
  全部命中时只调用专用 `ski_jit_assign_struct_field_cached(_consumed)`：
  完成 `ensure_unique_struct` COW 分离、替换字段、刷新缓存 payload/slot
  并返回丢弃路径的 `null` 或表达式路径的 `dupval`；其余场景（私有字段、
  const 基址、非 int 字段、类型转换、可空值、枚举、容器、缺失/错误路径、
  payload 变更等）完整回退通用 `ski_jit_assign_index_const` helper。
- **正确性约束**：快路保留只读容器拒绝、const 目标诊断、COW 别名隔离、
  字段引用/只读语义与表达式结果复制；旧值释放与新值所有权转移与通用路径
  一致，错误路径仍经 abort 清理。两种后端同步实现并通过 AArch64 语法检查。
- **测试与验证**：通过 `verify_final8.sh`、`jit_smoke`、`jit_differential`
  （默认与 `SKI_STATIC_FASTPATH=0`）、`run_cpp.sh`、
  `run_lint_modified.py`、`run_typecheck_both.sh`、`check_a64_syntax.sh`、
  针对性 fusion/discard/p0/const debt 测试、`SKI_GC_STRESS=1` 定向用例、
  字段写入 COW/表达式结果/私有字段/错误差分验证以及 `bench_jit.py --check`。
- **基准**（本机 WSL，JIT；对比第 20 节）：typed_bench 中
  `field_add.ski` `73.4 -> 41.7 ms`、`field_copy.ski`
  `59.3 -> 27.6 ms`、`field_self_inc.ski` `598.1 -> 581.2 ms`（其余成本主要
  在 `&self` token/COW 分离）；`field_compound.ski`/`field_inc.ski` 仍走
  通用复合/自增字段路径，约 `187-202 ms` / `120-126 ms` 保持同机波动；其余
  官方基准（含 `field_bench 0.042 s`、`scope_bench 0.029 s`、
  `method_bench 0.026 s`）通过 `bench_jit.py --check` 门限。
## 22. 已实现：`&self` 微小修改方法与写回 token 直接发布

- **微小修改体识别**：`MethodCallCacheEntry` 增加 `tiny_const`，微小方法
  扩展识别三类 `&self` 修改体：
  - kind 3：`self.field = self.field + int_const`；
  - kind 4：`self.field = param`；
  - kind 5：`self.field = self.field + param`。
  要求方法是 `&self`（`inout_receiver` 且非 `inout_self_unchanged`、非
  `suppress_inout_capture`）、无返回类型标注，字段为 `TYPE_INT`、读写描述
  符均指向同一 receiver param 0 的非私有常量字段，字节码完整匹配
  `GetIndexBaseCached/Add/AssignIndex/LoadNull/Return` 或
  `LoadParam/AssignIndex/LoadNull/Return` 形态，且无闭包/defer/handler/
  names/泛型/upvalue/模式参数。
- **helper 内完成修改与 token 发布**：`try_tiny_method_call` 在既有的
  writable target、`store_back_expected`、只读 receiver 和 `out_token`
  检查后直接校验字段旧值、参数类型与整数溢出，执行 `ensure_unique_struct`
  COW 分离并替换字段；随后用 `inout_token_make(true)` +
  `inout_token_store_owned_pending` 将更新后的 receiver 直接发布到
  call-site 的 `inout_results`，跳过 callee 帧、pending token 栈和
  Return helper。后续 `StoreBack` 仍按原协议消费 token，丢弃/表达式结果与
  错误清理语义不变；只读/临时目标、装饰器 wrapper、`out_token`、非 int
  字段、类型不匹配、溢出、返回标注或复杂控制流全部回退原 JIT/VM 路径。
- **测试与验证**：通过 `verify_final8.sh`、`jit_smoke`、`jit_differential`
  （默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、`run_cpp.sh`、
  `run_lint_modified.py`、`run_typecheck_both.sh`、`check_a64_syntax.sh`、
  针对性 fusion/discard/p0/const debt 测试、`SKI_GC_STRESS=1` 存取组合用例、
  修改体/溢出/只读 receiver 的 JIT/VM 差分验证以及
  `bench_jit.py --check`。
- **基准**（本机 WSL，JIT；对比第 21 节）：`field_self_inc.ski`
  `581.2 -> 401.1 ms`（约 1.45x，`&self` 修改方法跳过帧与通用字段 helper）；
  `method_inout_read.ski` 约 `109.8 ms`、`method_read.ski` `91.6 ms`、
  `field_add.ski` `41.4 ms` 保持；官方基准通过 `bench_jit.py --check` 门限。
## 23. 已实现：字典常量键读/写生成代码内联缓存与容器结构版本

- **字典结构版本与 payload 身份**：`dict_payload::items` 改为
  `versioned_item_list`，公开单调 `version`：`reserve`/扩容/`push_back`/
  `erase`/`insert`/`clear`/`resize`/迭代器重排等结构操作递增版本；通过
  `operator[]` 仅更新 value 不递增版本，因此字典值原地替换后读/写缓存仍可
  命中。`dict_payload` 增加全局唯一 `id`，`dict_value_t` 增加 `payload_raw`
  镜像并在创建、复制、COW 分离处同步；缓存同时校验 payload 指针、id、版本
  和缓存值槽指针，防止析构/地址复用误命中。
- **全局基址内联校验**：`scope_context` 增加 `global_scope_raw` 镜像，在
  `initscope`/`donescope`/`adopt_scopes`/fiber 初始化时同步。生成代码对
  `Global` 基址校验 `global_scope_raw`/`global_generation`、缓存符号
  `symbol->val`、初始化/const 状态；槽位/参数/全局三类直接基址均可在生成
  代码中解析容器，未命中时回退原 helper 并刷新缓存。
- **生成代码字典常量键快路**：x86-64 与 AArch64 在
  `GetIndexBaseCached`（dict 读）及 `AssignIndex` 常量键（dict 写）上校验
  容器类型、payload 指针/id、结构版本、缓存值槽；读路径仅对 `T_int` 值
  内联（interned 直接共享，非 interned 调 `ski_jit_dup`），写路径对
  discard 的 `T_int` 值直接释放旧值（interned 跳过）并写入新值，不进入
  `ski_jit_get_index_base_cached`/`ski_jit_assign_index_const` 完整 helper。
  只读/const 目标、非 int 值、类型转换、非 list/struct 容器、缺失键、错误
  诊断和缓存未命中完整回退原路径；helper 同时刷新 payload/id/version/槽位
  信息，且仅常量键描述符省略 key 比较，动态键读继续校验 key。AArch64 后端
  同步实现并通过语法编译。
- **测试与验证**：通过 `verify_final8.sh`、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`run_typecheck_both.sh`、
  `check_a64_syntax.sh`、针对性 fusion/discard/p0/const debt 测试、
  `SKI_GC_STRESS=1` 定向用例、字典结构变更/值替换/const 目标差分验证以及
  `bench_jit.py --check`。
- **基准**（本机 WSL，JIT；对比第 22 节）：`index_bench` `0.070 -> 0.029 s`
  （`5.33x -> ~12.8x` speedup vs VM），`index_write_bench`
  `0.062 -> 0.016 s`（`3.16x -> ~11.5x`）；其余官方基准保持并通过
  `bench_jit.py --check` 门限。
## 24. 已实现：list 常量下标读/写生成代码内联缓存与结构版本

- **list 结构版本与 payload 身份**：`list_payload` 增加全局唯一 `id`，
  `items` 改为 `versioned_item_list<value_t *>`：结构变更与迭代器重排递增
  `version`，`operator[]` 仅替换元素不递增版本，因此元素值更新后读/写缓存
  仍可命中。`list_value_t` 增加 `payload_raw` 镜像，在 `newlistval`、`dupval`、
  `ensure_unique_list`、`list_grow_*`、`builtins_list` 的 COW 分离路径同步更新；
  `versioned_item_list` 补齐 const vector 转换与 vector 赋值重载，保持列表
  builtins 的现有用法并在整体赋值时递增版本。
- **helper 缓存填充**：`IndexReadCacheEntry`/`IndexWriteCacheEntry` 增加 list
  payload 指针、payload id、结构版本和缓存槽指针；`read_index_borrowed`
  对常量整数下标优先校验缓存直接取槽，未命中时计算/边界检查后刷新缓存；
  `assign_index_const_symbol` 在 `ensure_unique_list` COW 分离后写入缓存。
  动态下标、越界与错误诊断继续走原校验路径。
- **生成代码内联快路**：x86-64 与 AArch64 的 `GetIndexBaseCached` 对常量整数
  下标在容器为 `T_list` 时校验 `payload_raw`/id/version/缓存槽；读路径仅内联
  `T_int`（interned 直接共享，非 interned 调 `ski_jit_dup`）；`AssignIndex`
  丢弃结果路径对 `T_int` 值校验容器只读、payload 冻结、payload/id/version/
  缓存槽，直接释放旧值（interned 跳过）并写入新值。整数常量键同时可能指向
  字典，生成代码先按容器类型派发 list，未命中 list 时保留字典内联快路，
  不改变整数键字典行为。非 int 值/下标、负下标缓存未命中、非 list/dict、
  frozen tuple、const/只读目标、越界与诊断错误均完整回退通用 helper；
  AArch64 后端同步实现并通过语法编译。
- **测试与验证**：通过 `verify_final8.sh`、`jit_smoke`、`jit_differential`
  （默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、`run_cpp.sh`、
  `run_lint_modified.py`、`run_typecheck_both.sh`、`check_docs_sync.py`、
  `check_a64_syntax.sh`、针对性 fusion/discard/p0/const debt 测试以及
  `bench_jit.py --check`；新增 list 常量下标读/写、负下标、全局/局部列表、
  COW 别名隔离、结构变更/排序/反转、frozen tuple 与 const 目标错误的
  VM/JIT 差分及 `SKI_GC_STRESS=1` 验证。
- **基准**（本机 WSL，JIT）：官方基准中 `index_bench` `0.031 s`、
  `index_write_bench` `0.016 s` 及 `pattern_bench` 等其余基准通过
  `bench_jit.py --check` 门限；定向 list 读写下标微基准（150 万次读 + 75 万次写）
  JIT 约 `54 ms`，VM 约 `504 ms`（约 9.3x，未纳入官方门限）。
## 25. 已实现：P1 模式参数与 list/dict 字面量分配优化

- **list/dict 条目小容量内联**：`versioned_item_list<T, InlineCapacity>` 改为
  自定义小容量序列（内联容量 4），常见短 list/dict 字面量直接在
  `list_payload`/`dict_payload` 对象内保存条目，不再为 vector 缓冲单独分配
  堆内存；扩容仍保持原有指针迭代器、`reserve`/`data`/`erase`/`insert`/
  `resize`/`assign`/`swap` 等接口语义，并保留结构版本递增规则（`operator[]`
  不递增，结构/重排递增）。列表 builtins 与 schema 校验等原先依赖 vector
  引用的调用点已适配。
- **模式参数绑定零复制转移**：`bind_param_pattern_plan` 在 list/dict 模式
  校验通过且实参 payload 唯一拥有（`use_count() == 1`，即临时字面量）时，
  直接把条目指针移入目标参数槽位并将原槽置空，避免逐项 `dupval` 分配；
  共享/别名 payload（如传入已有变量）仍走复制路径保持调用后原值不变，
  dict 模式键重复位置或任一键缺失时在转移前回退/走原慢路径。
- **value 包装对象线程局部回收池**：`string_value_t`、`list_value_t`、
  `dict_value_t` 复用线程局部空闲链表（容量上限 4096，析构释放内部
  `shared_ptr` 后再回收，线程收尾通过 `value_runtime_thread_shutdown` 释放
  剩余对象），减少字面量字符串键、list/dict 容器包装在热点循环中的新建/
  删除开销；语义与所有权/GC 根行为不变。
- **测试与验证**：通过 `verify_final8.sh` 全量测试、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`run_typecheck_both.sh`、
  `check_docs_sync.py`、`check_a64_syntax.sh`、针对性 fusion/discard/p0/
  const debt 测试，以及新增 list/dict 字面量超过内联容量后的扩容/反转/
  删除、共享模式实参隔离、frozen/const 与模式差异的 VM/JIT 差分和
  `SKI_GC_STRESS=1` 验证。
- **基准**（本机 WSL，JIT；对比第 24 节）：官方 `pattern_bench`
  `0.141 -> 0.124 s`（VM/JIT speedup `4.51x -> ~4.94x`），其余基准
  （`index_bench 0.029 s`、`index_write_bench 0.016 s` 等）保持并通过
  `bench_jit.py --check` 门限；定向统计中 `pattern_profile.ski` 的
  list/dict 字面量循环分别约 `28 -> 23 ms`、`47 -> 43 ms`（300k 次）。
## 26. 已实现：P2-1 全局变量读写内联缓存

- **每个全局访问点的符号缓存**：`BytecodeIr` 增加 `global_ic`，按字节码 PC 保存
  `GlobalAccessCacheEntry`（`symbol`、`scope_context::global_scope_raw` 和
  `global_generation`）；线程转移/BytecodeIr 克隆/跨线程 VM 缓存路径清空该缓存，
  JIT 编译时为每个 BytecodeIr 按代码长度扩容。缓存仍通过现有全局 owner 与
  generation 校验失效，既覆盖新全局绑定，也覆盖 fiber/task 的隔离全局作用域。
- **cached helper**：新增 `ski_jit_load_global_cached`、
  `ski_jit_store_global_{exact,consumed,exact_consumed}_cached`，在慢路径
  解析符号时刷新缓存，同时保留原有非缓存 helper 供 `StoreBack` 等旧路径使用，
  不改变外部 helper ABI 语义。
- **x86-64/AArch64 生成代码快路**：
  - `LoadGlobal` 校验全局 owner/generation、缓存符号非空且未初始化标志为假、
    `symbol->val` 非空；`T_int` 值 interned 时直接共享，非 interned 调用
    `ski_jit_dup`；其他类型值在缓存校验后调用 `ski_jit_dup`。失败或诊断路径
    回退 cached helper。
  - 丢弃结果且源值为 `T_int` 的 `StoreGlobal` 校验缓存符号非 const、目标类型
    为 `TYPE_ANY`/`TYPE_INT`、旧值为空/同一指针/`T_int`，直接释放非 interned
    旧值并写入，跳过后续 `Pop`；非 int 值、非丢弃结果、const 目标、其他类型
    约束、ref/字符串/容器和错误路径回退 cached helper，保持转换/类型检查与
    诊断一致。
- **测试与验证**：通过 `verify_final8.sh` 全量测试、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`run_typecheck_both.sh`、
  `check_docs_sync.py`、`check_a64_syntax.sh`、针对性 fusion/discard/p0/
  const debt 测试；新增全局缓存用例覆盖 int/any/float/string 全局、全局函数
  调用、丢弃与非丢弃赋值表达式、嵌套全局 dict 下标、const 目标错误及
  `SKI_GC_STRESS=1` 验证。
- **基准**（本机 WSL，JIT；对比第 25 节）：`global_bench`
  `0.054 -> 0.030 s`（VM/JIT speedup `~6.0x -> ~11.0x`），`call_bench`
  `0.082 -> 0.066 s`（`~11.0x -> ~13.7x`），`fib_bench`
  `0.153 -> 0.139 s`；其余官方基准保持并通过 `bench_jit.py --check` 门限。
## 27. 已实现：P2-3 字段复合赋值与自增自减内联快路

- **常量键融合扩展到复合/自增写**：编译器对单步、直接 slot/param/global 基址且
  下标可常量折叠的 `CompoundIndex` 与 `IncDecIndex` 同样设置
  `IndexDesc::const_key` 并省略下标加载；verifier 对三类写的常量键栈效果、单步
  与无 slice 约束保持一致，JIT `can_compile`/discard 深度分析及 VM
  `run_index_write_op` 同步支持。
- **借用常量键的 helper 与结构体 int 字段快路**：`value_runtime` 新增
  `compound_index_const_symbol` / `increment_index_const_symbol`，不释放借用
  的常量键，支持 consumed/duplicate 结果；当目标为 `TYPE_INT` 结构体字段且旧值
  为 int 时在 COW 分离后直接计算并写回，刷新 `IndexWriteCacheEntry` 的 owner、
  field/fast/payload/id/slot 缓存；非结构体、非 int 字段、类型不匹配、溢出或
  错误路径回退原通用实现，保持转换/诊断语义。
- **x86-64/AArch64 生成代码缓存快路**：对直接 slot/param 结构体字段，生成代码
  校验容器非只读、`field_owner`/variant/field/`field_fast`、`payload_raw`/id
  与字段槽旧值为 int；复合赋值另行校验 RHS 为 int，命中后调用专用
  `ski_jit_compound_struct_field_cached` / `ski_jit_incdec_struct_field_cached`
  完成溢出检查、COW 分离、写入与缓存刷新；常量键的通用慢路径调用带缓存的
  `*_index_const_cached` helper。丢弃结果不复制返回值，前缀/后缀及表达式结果
  保留 old/new 复制规则；const/只读、私有或其他字段类型、全局/upvalue/复杂
  下标、溢出与错误诊断均回退完整路径。AArch64 后端同步实现并通过语法检查。
- **测试与验证**：通过 `verify_final8.sh` 全量测试、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`run_typecheck_both.sh`、
  `check_docs_sync.py`、`check_a64_syntax.sh`、针对性 fusion/discard/p0/
  const debt 测试；新增字段复合/自增用例覆盖前缀/后缀与非丢弃表达式、COW
  别名、string 字段回退、全局结构体字段、list/dict 常量键复合/自增、溢出、
  类型错误、const 目标及 `SKI_GC_STRESS=1` 验证。
- **基准**（本机 WSL，JIT CPU-time 中位数；对比 P2 前的 typed 记录）：
  `field_compound.ski` `174.0 -> 44.3 ms`（约 3.9x），
  `field_inc.ski` `107.2 -> 35.6 ms`（约 3.0x），已接近
  `field_add.ski` `42.4 ms`；`field_copy.ski` 保持 `27.9 ms`，官方基准
  `global_bench 0.030 s`、`call_bench 0.066 s`、`pattern_bench 0.120 s`
  等通过 `bench_jit.py --check` 门限。
## 28. 已实现：P2-2 tiny `&self` 修改方法与 struct payload 回收

- **struct/enum 包装与 payload 回收池**：`struct_value_t` / `enum_value_t` 使用
  线程局部小对象回收池（容量 4096，复用前调用析构释放 `shared_ptr`，线程退出
  统一清理）；`newstructval`、`newenumval`、`dupval`、`freeval` 全部接入。
  `struct_payload` 新增 `make_struct_payload()`，通过自定义 `PooledSharedAllocator`
  对 `allocate_shared` 的控制块按 16 字节对齐/512 字节以内尺寸类做线程局部
  回收（`struct_value_pools_shutdown` 同步清空），并替换全部
  `std::make_shared<struct_payload>()` 热/冷路径；`ensure_unique_struct_for_field`
  在 tiny 修改方法写单字段时跳过待覆盖字段的 `dupval` 复制。
- **tiny `&self` 修改方法直通交接**：`scope_context` 新增
  `pending_tiny_self`；非装饰器、无 `out_token` 的 tiny 修改方法不再申请
  `inout_token`/写回 `inout_results` 向量，直接将更新后的 receiver 所有权交给
  紧随的 `StoreBack`，由 `inout_take_for_store_back` 优先消费；作用域销毁/
  迁移路径释放残留值，已有 pending 时回退通用路径。JIT 方法调用 helper 在
  入口处先尝试已缓存的 tiny `&self` 快速分支，命中后跳过后续方法解析与
  `diag_set_location`，未命中保持原路径。
- **命名类型匹配与 StoreBack 快路**：`resolve_named` 增加 16 项线程局部指针/
  内容快速缓存（无字符串分配命中）并按 registry epoch 失效；
  `named_type_visible` 优先查缓存后回退原映射；`named_type_matches` 在加锁/
  解析前直接比较 struct/enum value def 的 source/name；`store_slot_impl` 对
  目标为无泛型 detail 的 `TYPE_NAMED` 且值 def 匹配、旧值非 ref 的 struct/enum
  跳过重复 `validate_type_constraint`/`coerce_store_value`/`type_constraint_matches`，
  保留非匹配类型与原转换/诊断路径。
- **测试与验证**：通过 `verify_final8.sh` 全量测试、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`run_typecheck_both.sh`、
  `check_docs_sync.py`、`check_a64_syntax.sh`、针对性 fusion/discard/p0/
  const debt 测试及 tiny `&self` 的 `SKI_GC_STRESS=1` VM/JIT 差分验证；原有
  `&self` 装饰器、out_token、临时/receiver、只读与嵌套写回用例保持通过。
- **基准**（本机 WSL，JIT CPU-time 中位数；对比第 27 节）：
  `field_self_inc.ski` `~402 -> 105.0 ms`（约 3.8x），
  `method_inout_read.ski` `~107 -> 81.5 ms`，`method_read.ski`
  `~87 -> 80.7 ms`，`ret_annot.ski` `~151 -> 136.2 ms`，`fn_nop.ski`
  `~64 -> 54.0 ms`；`field_add.ski` `40.6 ms`、`field_compound.ski`
  `42.5 ms`、`field_inc.ski` `34.2 ms` 保持，官方基准通过
  `bench_jit.py --check` 门限。
## 29. 已实现：P2-5 VM 字面量与模式临时分配

- **VM list/dict 字面量零临时列表**：`run_stack_op` 的 `NewList`/`NewDict`
  改为先校验操作数栈下界，再直接读取栈切片构造容器并按条目数 `reserve`，
  不再为每个字面量创建临时 `std::vector<value_t *>` 并逐项 pop/搬运；保持
  原有栈下溢清理、tuple 冻结、重复字典键后者覆盖、非法键诊断与错误释放顺序；
  元素指针仍逐个 `value_thaw_for_store`，所有权转移与 COW/版本语义不变。
- **struct/enum 字面量描述符零拷贝构造**：新增
  `build_struct_value_fields` / `build_enum_value_fields`，直接接收
  `ConstructDesc::fields` 名称表和原始值指针，省去每次构造复制
  `std::vector<std::pair<std::string, value_t *>>` 及字符串拷贝；
  `struct_init_entry::name` 改为借用 `const char *`，小型条目（<=8）使用栈上
  内联数组，`SmallBoolSet` 以 128 位内联位图替代 `filled`/`explicit_seen`
  的 `std::vector<bool>` 堆分配；包装函数继续保留原 pair 接口，字段默认值、
  spread、泛型类型参数、未知字段/重复/类型错误与 ref 构造语义保持一致。
  `vm_host` 增加对应服务入口，VM `NewStruct`/`NewEnum` 直接传递操作数栈切片，
  JIT `ski_vm_build_struct`/`ski_vm_build_enum` 同步接入。
- **模式绑定与匹配临时分配**：`pattern_binding::name` 改为非拥有
  `const char *`（指向活动 AST/BytecodeIr 字符串），`bind_pattern_value` 去除每次
  绑定的 `std::string` 构造/复制并在比较时先做指针/首字符快判；`Executor`
  增加 `pattern_bindings_scratch_`，`bind_param_patterns` 与 `MatchTest`/
  `MatchBind` 复用同一向量容量，所有退出路径释放值并清空，析构时按 host
  安装状态安全释放（纯 VM 链接测试不依赖解释器符号）；`SmallBoolSet` 同时替换
  VM 与 AST 模式路径中 struct/enum 字段重复检查和穷尽性检查的 `std::vector<bool>`。
- **简单解构参数直通绑定**：`try_bind_simple_param_pattern` 对直接槽位模式下
  的纯 list（元素全为 Binding）或纯 dict（字段全为 Binding、无 rest/私有前缀）
  模式，在实参 payload 唯一拥有（临时字面量）时校验名称/槽位/键唯一性后，把
  条目值直接移入目标绑定槽位，跳过通用匹配递归、临时 bindings 向量和逐项
  `dupval`；共享/别名 payload、ref、嵌套/rest/重复名称或键、非临时结构及类型
  不匹配均回退完整匹配路径，保持隔离、只读、诊断和符号绑定语义。
- **测试与验证**：通过 `verify_p22.sh` 全量测试、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`run_typecheck_both.sh`、
  `check_a64_syntax.sh`、`check_docs_sync.py`、针对性 fusion/discard/p0/const
  debt 用例、`SKI_GC_STRESS=1` 的 VM/JIT 差分验证（覆盖 list/dict 多元素、
  共享实参、struct/enum 构造、模式匹配与重载等），以及官方
  `bench_jit.py --check`。
- **基准**（本机 WSL CPU-time 中位数；`2ed68ad4` 基线与当前交替运行）：
  官方 `pattern_bench.ski` VM `625.8 -> 575.3 ms`（约 1.09x），JIT 约
  `125-127 ms` 为波动区间；定向 `lit_dict4.ski` VM `556.3 -> 544.0 ms`
  （约 1.02x），JIT 保持 `230.4 -> 229.9 ms`；`lit_list4.ski` VM/JIT
  `355.9 -> 355.5 ms` / `79.2 -> 80.6 ms` 基本持平；小型 struct 字面量
  `lit_struct2.ski` VM `675.1 -> 621.9 ms`（约 1.09x）、JIT
  `378.9 -> 321.5 ms`（约 1.18x）；`bench_jit.py --check` 门限通过。
## 30. 已实现：原子版本计数开销优化与同步上游 CI 修复

- **同步上游修复**：rebase 到 `origin/master` 后接入 `d433be17`（FFI 适配
  `versioned_item_list`：新增 `to_vector`、`unwrap_types` 改收 `const
  list_item_list &`）与 `9db4bb17`（`versioned_item_list::version` 改为
  `std::atomic<std::uint64_t>`，结构操作使用 `fetch_add(relaxed)`）。
  保持原子版本计数不降级，重写时继续避免跨线程数据竞争。
- **字面量批量提交版本**：`versioned_item_list` 新增
  `push_back_unversioned` / `emplace_back_unversioned` 供批量构建使用；
  VM `NewList`、JIT `ski_jit_new_list` 改用 `assign` 一次提交结构版本；
  `dict_append_item_unversioned` 支持 VM `NewDict`、JIT
  `ski_jit_new_dict` 构建时逐项追加不触发 `touch()`，完成后统一 bump 一次。
  `reserve` / `shrink_to_fit` 仅在实际扩容/收缩时 `touch()`，`resize` 同尺寸
  直接返回；COW 复制与 `list_grow` 批量修改也合并为一次版本更新。
- **读遍历不再驱动版本变化**：非 `const` `begin()` / `end()` /
  `rbegin()` / `rend()` 改为纯读取，不再 `touch()`；真正重排 payload
  的 `stable_sort` / `reverse_in_place` 等位置显式调用 `touch()`。结构插入、
  删除、扩容、清空等 mutator 继续单独 bump，保持索引缓存失效与 COW/GC 语义。
- **测试与验证**：上游 FFI 修复在 `SKI_ENABLE_FFI=ON` 独立构建通过；
  rebase 后通过 `verify_p22.sh` 全量测试、`jit_smoke`、`jit_differential`
  （默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、`run_cpp.sh`、
  `run_lint_modified.py`、`run_typecheck_both.sh`、`check_a64_syntax.sh`、
  `check_docs_sync.py`、`SKI_GC_STRESS=1` 定向 VM/JIT 差分及官方
  `bench_jit.py --check`。
- **基准**：官方 `pattern_bench.ski` VM 约 `0.57-0.58 -> 0.556 s`；
  定向 `lit_dict4.ski` JIT 约降低 `4%`，其余字面量基准在波动范围内；
  官方门限通过。
## 31. 已实现：P2-4 pattern 调用与 list/dict 字面量融合

- **pattern 微小直接调用**：`DirectCallCacheEntry` 增加 `tiny_kind == 4`
  的简单 list/dict 解构参数元数据：仅识别恰好两个纯 Binding 字段、无
  rest/嵌套/类型模式、直接槽位且函数体为 `LoadSlot + LoadSlot +
  Add/Sub/Mul + Return` 的叶子函数；`analyze_tiny_direct_pattern_call`
  校验槽位/键映射并记录操作数来源。`try_tiny_direct_call` 对独立容器
  实参直接读取 payload 中的 int 操作数、计算并释放容器/callee，跳过
  `enter_impl`、callee 帧、`bind_param_patterns` 和 `leave`；非 int、
  溢出、返回注解不匹配、缺键/重复键、ref/额外结构或复杂模式全部回退
  原完整调用路径。
- **`NewList`/`NewDict` + `Call` JIT 融合**：x86-64 与 AArch64 编译器识别
  紧邻的单参普通 `CALL`（无 flags、非分支目标、栈深度匹配），生成
  `ski_jit_literal_call` 快路并把 `pending_direct_cache` 指向该调用点缓存。
  helper 在缓存命中该 tiny pattern plan、字面量形态为 2 项 int（list）或
  两个明确匹配键的 int 字典项（dict）时，直接从操作数栈切片消费原始项并
  返回结果，完全跳过临时 list/dict 包装/payload 构造与释放；其他字面量
  形态、非 pattern/非 tiny 目标、键重复/顺序不匹配、非 int 值、动态容器
  或错误路径先按原 `ski_jit_new_list`/`ski_jit_new_dict` 构造再走
  `ski_jit_direct_call` → `ski_jit_invoke` 原路径，保持求值顺序、诊断、
  const/只读、COW、GC 根和控制流语义。
- **测试与验证**：通过 `verify_p22.sh` 全量测试、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0` 均 43 例）、
  `run_cpp.sh`、`run_lint_modified.py`、`run_typecheck_both.sh`、
  `check_a64_syntax.sh`、`check_docs_sync.py`；定向 VM/JIT 差分覆盖字面量
  list/dict pattern 调用、乱序/重复/额外键、变量容器、非 int/字符串/浮点
  回退、参数长度/缺键、非法键、溢出、别名共享及 `SKI_GC_STRESS=1`，输出与
  诊断完全一致；官方 `bench_jit.py --check` 通过。
- **基准**（本机 WSL，交替运行 `0425cbbe` 基线与当前）：
  官方 `pattern_bench.ski` JIT `122.6 -> 40.8 ms`（约 3.0x），VM 保持
  `~560 ms`，VM/JIT speedup 从约 `4.3x` 提升到约 `15x`；其余官方及
  typed/字面量基准波动在 ±3% 以内，官方门限通过。
## 32. 已实现：P2-6 直接调用快路、全局调用融合与轻量帧开销

- **直接调用缓存元数据**：`DirectCallCacheEntry` 预计算 tiny 调用的返回校验模式
  （无标注/标量 → 任意标量、精确标量类型 → 记录 `val_type`）以及调用点参数类型
  种类表（`arg_simple_ok`/`arg_count`/`arg_kinds[8]`），识别 `LoadParam+Return`、
  `LoadConst+Return`、`int` 二元运算叶子、pattern 解构叶子；仅二元 int 运算要
  求返回标注精确为 `int`，其余标量标注按其实际类型校验。`try_tiny_direct_call`
  直接复用参数表、返回模式与 `tiny_return_ok`，不再每次读取 `ret_type`
  `shared_ptr` 或走完整类型约束匹配；对 `tiny_kind == 3` 在确认参数唯一且非
  interned 后复用其中一个 int 包装作为结果，避免一次分配与释放，并保留参数
  别名、溢出回退和 `release_callee`（借用的全局 callee 不释放）。
- **直接调用 helper 快路**：`ski_jit_direct_call` 在调用点缓存命中且参数种类与
  `static_args` 校验通过时直接使用缓存的 `function_def`/native entry，跳过
  `ski::jit::direct()` resolver 与重复参数约束遍历；命中路径按需设置调用点
  诊断位置，出错/中断/预算/控制流路径仍保持原语义。执行预算检查改为通过
  `runtime_state` 暴露的线程局部 deadline/initialized 标志快速短路，无预算时
  不再进入跨翻译单元调用。
- **全局函数调用融合**：x86-64 与 AArch64 编译器识别 `LoadGlobal` + 纯参数加载
  （`LoadSlot`/`LoadParam`/`LoadConst`/`LoadNull`）+ `Call`（支持普通调用及
  `static_args` 描述符，拒绝分支目标、launch/await/显式类型参数等形态），生成
  `ski_jit_global_call`：先把全局符号值借用保存到帧头部的借用槽位，不再复制
  `func_value_t` 包装；参数加载无副作用，因此借用 callee 在求值期间保持有效。
  tiny 叶子调用直接消费参数并返回结果，完全省去全局函数包装的分配、共享指针
  引用计数增减与释放；非 tiny 的 JIT 直接入口在调用期间保留 `function_def` 的
  `shared_ptr` 后复用原入口；无法直接调用的目标由 helper 将 callee 复制回生成的
  callee 槽位并返回 marker，继续走原有 `ski_jit_invoke` 慢路径。慢路径、溢出、
  参数/类型错误、递归深度、const/只读、COW、GC 根与控制流语义保持一致，
  `SKI_STATIC_FASTPATH=0` 下回退路径同样通过差分验证。
- **轻量帧/杂项开销**：`enter_impl` 对非方法参数改用紧凑循环直接 `thaw` 参数，
  避免逐参数遍历 `symlist`；调用保存栈改为 `emplace_back` 直接写入并用引用恢复，
  去掉 56 字节 `call_save` 栈副本；JIT helper 内的位置设置改为内联写入线程局部
  变量；`dupval(T_func)` 在 `type_args` 为空时跳过 vector 赋值。测试同时覆盖
  typed int/float/string 返回、零参常量函数、递归、列表别名 COW、函数全局重绑定、
  溢出、参数类型错误与非可调用目标；`SKI_GC_STRESS=1`、全量测试、JIT 差分
  （默认与静态快路关闭）、C++ 测试、lint、双模式 typecheck、文档同步、AArch64
  语法检查与官方 `bench_jit.py --check` 通过。
- **基准**（本机 WSL CPU-time 中位数；对比 `a3803b5c` 交替运行）：
  `call_bench.ski` JIT `70.1 -> 45.3 ms`（约 -35%），
  `fib_bench.ski` JIT `139.0 -> 122.4 ms`（约 -12%），
  typed `fn_nop.ski` JIT `52.9 -> 29.1 ms`（约 -45%），
  `ret_annot.ski` JIT `135.8 -> 63.8 ms`（约 -53%）；VM 在噪声范围内波动，
  官方基准门限通过。
## 33. 已实现：整数包装复用与热路径包装分配/释放优化

- **整数 `freeval` 快路**：`freeval` 在进入递归深度守卫和类型分派前先处理
  `T_int`：interned 小整数直接返回，非 interned 整数直接回收到线程局部空闲链表，
  跳过 `free_depth` 线程局部读改写和 switch 分派；`newintval` 的慢分配路径显式
  设置 `interned = false`。该路径不改变任何容器/共享所有权的递归释放逻辑。
- **JIT 整数结果原地复用**：生成代码的 int 快路在计算结果无溢出后不再先释放旧
  包装再分配新包装，而是优先复用已消耗的非 interned 整数包装：
  - 通用 `Add`/`Sub` 栈运算通过 `ski_jit_binary_int_replace` 复用左/右操作数包装
    并释放另一个已消耗的非 interned 包装，两个都是 interned 时才分配新包装；
  - `BinarySlotConst`、`BinarySlots`、`CompoundSlot` 复用目标槽旧包装，
    `IncDecSlot` 的丢弃/前缀赋值路径复用槽包装；`store result` 非丢弃路径仍为
    栈结果复制独立包装，保持槽与表达式的所有权隔离；
  - 所有溢出检查（`jo`/`vS`）在修改旧包装前完成，溢出或非 `int` 操作数回退原
    慢路径；非 interned 整数包装仍遵循“单一所有者”约定，interned 单例从不被
    写回，因此 `let b = a`、函数参数/返回值、容器元素与别名 COW 语义保持不变。
- **方法微小调用缓存路径统一**：`ski_vm_jit_invoke_method_cached` 的微小方法快路
  不再要求 `self_is_inout`，值接收者（`self` 非 `&self`）也能在读取
  `diag_set_location` 或复制 `cache->method` 共享指针之前直接命中
  `try_tiny_method_call`；原非 `&self` 分支中重复的微小尝试移除，非微小方法仍走
  原 native `jit_entry` 并持有 `function_def` 存活副本，`&self` 写回和短路控制流
  语义不变。
- **测试与验证**：定向 VM/JIT 差分覆盖小整数边界（4096/4097/-512/-513）、大整数、
  长循环、前缀/后缀自增自减、复合赋值、局部别名隔离、typed slot、值接收者方法、
  全局变量读写与溢出错误；运行 `SKI_GC_STRESS=1`、默认与
  `SKI_STATIC_FASTPATH=0` 对照。全量测试、`jit_smoke`、`jit_differential`、C++
  测试、lint、双模式 typecheck、文档同步、AArch64 语法检查与官方
  `bench_jit.py --check` 通过。
- **基准**（本机 WSL CPU-time 中位数；对比 P2-6 `9745798d` 交替运行，均为 JIT）：
  `field_bench.ski` `43.9 -> 20.3 ms`（约 -54%），
  `global_bench.ski` `32.6 -> 19.8 ms`（约 -39%），
  `index_bench.ski` `32.1 -> 18.0 ms`（约 -44%），
  `scope_bench.ski` `30.6 -> 17.8 ms`（约 -42%），
  `pattern_bench.ski` `39.3 -> 31.4 ms`（约 -20%），
  `method_bench.ski` `26.4 -> 15.9 ms`（约 -40%），
  `call_bench.ski` `46.9 -> 37.7 ms`（约 -20%），
  `fib_bench.ski` `131.5 -> 127.3 ms`（约 -3%）；VM 保持原语义，
  官方基准门限通过。
## 34. 已实现：方法调用接收者借用融合与缓存快路细化

- **`LoadSlot receiver + 简单参数 + CallMethod` 融合**：x86-64 与 AArch64
  识别紧邻的本地槽位接收者调用形态（参数仅允许 `LoadSlot`/`LoadParam`/
  `LoadConst`/`LoadNull`，拒绝分支目标、复杂嵌套/副作用参数和 `&self`
  写回以外的不安全形态），生成代码把接收者指针暂存帧头借用槽位并跳过
  `LoadSlot` 的包装复制，参数加载后再调用
  `ski_jit_invoke_method_cached_borrowed`；空槽位仍走 `ski_jit_load_slot`
  报告原有错误。
- **借用 helper 与回退**：`ski_vm_jit_invoke_method_cached_borrowed` 对缓存
  已就绪的只读 tiny 方法（`tiny_kind` 1/2，允许值接收者以及未修改 self 的
  `&self` 读取方法）直接执行 `try_tiny_method_call`，用
  `release_receiver=false` 避免释放槽位拥有的接收者；其余方法（包括修改型
  `&self`、非 tiny、JIT 方法体、内建方法等）复制接收者到 receiver 栈槽位并
  回退原 `ski_vm_jit_invoke_method_cached` / `ski_jit_invoke_method` 路径，
  保持写回 token、COW、别名、私有访问、错误和短路控制流语义。首次缓存未命中
  仍通过原 helper 完成方法解析、编译和 `tiny_kind` 分析。
- **方法缓存元数据与代际快路**：`MethodCallCacheEntry` 增加预计算的
  `tiny_return_mode`/`tiny_return_val_type`，`try_tiny_method_call` 直接校验
  返回标量类型而不再每次读取 `method` 的 `ret_type` 共享指针；同时把
  `g_structtype_method_generation` 提到头文件内联访问，去掉方法热路径上的
  跨翻译单元代际读取调用。非 `&self` 方法原重复 tiny 尝试保持移除，值接收者
  与 `&self` 未修改读取方法均可命中同一快路。
- **测试与验证**：定向 VM/JIT 差分覆盖值接收者/`&self` 读取与修改方法、
  嵌套方法参数、参数接收者、结构体别名 COW 以及 `SKI_GC_STRESS=1`；通过全量
  测试、`jit_smoke`、`jit_differential`（默认与 `SKI_STATIC_FASTPATH=0`）、
  C++ 测试、lint、双模式 typecheck、文档同步、AArch64 语法检查与官方
  `bench_jit.py --check`。
- **基准**（本机 WSL CPU-time 中位数；对比 P2-7 `376855c4` 交替运行）：
  `method_bench.ski` JIT `17.8 -> 12.1 ms`（约 -32%），
  typed `method_read.ski` `54.2 -> 33.8 ms`（约 -38%），
  `method_inout_read.ski` `66.6 -> 44.9 ms`（约 -33%），
  `field_self_inc.ski` 约 `90-93 ms` 处于波动范围；其余官方基准在 ±2% 内
  波动，官方门限通过。
## 35. 已实现：`LoadGlobal` + pattern 字面量调用融合与借用字典键

- **全局 callee + 字面量调用融合**：x86-64 与 AArch64 编译器新增
  `LoadGlobal callee + <简单 item 加载> + NewList/NewDict + Call` 融合识别：
  生成代码把全局 callee 借用保存到帧头，item 加载写入原栈位置后跳过普通
  `NewList/NewDict` 构造，直接调用 `ski_jit_global_literal_call`；helper 将
  原 `ski_jit_literal_call` 的 tiny pattern 路径抽成
  `literal_call_tiny`/`literal_call_slow`，tiny 命中时消费 raw items 且不
  复制/释放全局函数包装，未命中时复制全局 callee 到 owned 包装并构造
  真实 list/dict 后走原 direct/generic call 路径，保持求值顺序、溢出、
  GC 根、frozen/const/COW 与错误诊断一致。
- **借用常量字符串字典键**：检测器在所有字典键 item 均为 `LoadConst`
  字符串常量时设置 `borrow_dict_keys` 标志（编码于新增 helper 的
  `count_flags` 高位，不影响旧 `ski_jit_literal_call` ABI）；生成代码直接
  向 item 槽位写入常量字符串指针，跳过每次调用的 `LoadConst` 字符串包装
  `dupval/freeval` 与 shared_ptr 引用计数。tiny 快路只释放值 item，慢路
  在构造字典前将借用的键复制为 owned 包装后继续原路径。
- **tiny pattern 整数结果复用**：`literal_call_tiny` 在 pattern 操作数 item
  中存在唯一非 interned int 包装时原地写回计算结果作为返回值，并跳过该
  item 的 `freeval` 与新 `newintval` 分配；溢出、非 int 或返回类型不匹配
  仍回退原路径。
- **测试与验证**：定向 VM/JIT 差分覆盖常量/动态字典键、额外键、重复键、
  非 int 值回退、list/dict pattern、全局 callee 与 `SKI_GC_STRESS=1`；
  全量测试、`jit_smoke`、`jit_differential`（默认与
  `SKI_STATIC_FASTPATH=0`）、C++ 测试、lint、双模式 typecheck、文档同步、
  AArch64 语法检查与官方 `bench_jit.py --check` 通过。
- **基准**（本机 WSL CPU-time 中位数；对比 P2-7 `d4f2dcc2` 交替运行）：
  官方 `pattern_bench.ski` JIT `30.5 -> 23.3 ms`（约 -24%），
  定向 `lit_dict4.ski` / `lit_list4.ski` 约 `-1%~-3%`，其余基准在噪声范围内，
  官方门限通过。

## 36. 已实现：`x = x op ...` 融合写回与整数包装快路

- **局部槽位纯表达式融合**：编译器优化新增 `fuse_compound_assignments`，
  在无闭包/延迟/异常处理器的函数中识别
  `LoadSlot x + <纯 RHS 表达式> + 二元运算 + StoreSlot x`，改写为
  RHS 后接 `CompoundSlot`（保留二元赋值语义）；RHS 白名单包含常量/局部/参数/
  全局加载、常量键 `GetIndexBaseCached` 与算术一元/二元运算，并模拟栈高度、
  拒绝跳转目标、精确写入标志及非常规类型槽位。`CompoundSlot`/`CompoundGlobal`
  新增 `kInstrFlagBinaryAssign` 高位标记以区分 `x = x + rhs` 与 `x += rhs`：
  VM、JIT helper 与符号路径在该标记下使用 `apply_binary_value`，保持 byte
  左值不截断、用户 `op_add` 等运算符检查和原本求值/类型语义；未带标记的
  原 `+=` 路径继续使用 `apply_compound_value`。
- **全局变量复合赋值融合**：保守识别
  `LoadGlobal g + LoadConst/LoadNull + 二元运算 + StoreGlobal g`（同名同全局
  索引、无跳转目标、无存储精确标志），改写为 RHS 后接 `CompoundGlobal`，
  同样带二元赋值标记并保持错误/求值顺序。
- **`CompoundGlobal` JIT 整数快路与全局缓存**：x86-64/AArch64 新增加载
  `ir.global_ic[pc]` 校验全局 owner/generation、符号非 const/未初始化、
  类型为 `TYPE_ANY`/`TYPE_INT`、旧值为 int，再直接读写全局槽位内非 interned
  整数包装（复用旧包装或 RHS 包装，仅在两者均为 interned 时分配新包装）；
  溢出、非 int、其他类型约束、const 与未命中缓存回退新增的
  `ski_jit_compound_global[_consumed]_cached`（把 slot/op 打包进单参数以保持
  SysV 六参数 ABI），丢弃结果跳过重复复制，非丢弃按规则复制结果包装。
- **内联整数包装替换与加载快路**：x86-64/AArch64 的通用栈 `Add`/`Sub` 与
  `CompoundSlot` 整数快路内联原 `ski_jit_binary_int_replace` 的
  left/right 复用与清理逻辑，仅在右操作数也需回收时调用 `ski_jit_free`；
  `LoadGlobal`/`LoadParam` 的非 interned int 路径直接提取标量调用
  `ski_jit_int`，跳过 `ski_jit_dup`/`dupval` 的类型分派。
- **测试与验证**：新增 `p30` 定向 VM/JIT 差分及 `SKI_GC_STRESS=1`、
  `SKI_STATIC_FASTPATH=0` 对照，覆盖局部 dict/struct `at` 索引融合写回、
  非丢弃赋值结果、byte 左值类型保持、全局 int/float/string/struct 运算符、
   位移赋值、溢出与类型错误诊断；通过全量测试、`jit_smoke`、
  `jit_differential`（默认与 `SKI_STATIC_FASTPATH=0`）、C++ 测试、lint、
  双模式 typecheck、文档同步、AArch64 语法检查、FFI 构建与官方
  `bench_jit.py --check`。
- **基准**（本机 WSL CPU-time 中位数；对比上一提交 `b8cb7160` 交替运行，均为 JIT）：
  `global_bench.ski` `20.7 -> 7.4 ms`（约 -64%），
  `index_bench.ski` `18.5 -> 10.2 ms`（约 -45%），
  `scope_bench.ski` `19.5 -> 16.4 ms`（约 -16%），
  `field_bench.ski` 约 `-10%~-12%`，其余基准在波动范围内，官方门限通过。

## 37. 已实现：简单递归帧快路、诊断热态缓存与计算参数全局调用融合

- **简单帧递归进场快路**：`enter_impl<SimpleFrame>` 为 `ski_jit_enter_frame`
  生成独立模板实例（去掉 type_env 分支）；当调用方仍是同一 `function_code`
  与同一 `function_def` 的简单帧且状态不变量成立（无 tail_call/package/source
  切换/未恢复 handler/scope/type 环境变化，诊断栈未满）时，走递归快路：
  只保存 `saved_handler_depth` 并设置 `simple_recursive` 标志，跳过不变
  `ts` 字段与 `current_private_package` 的保存/恢复；仍执行参数 thaw、递归
  深度检查、诊断帧压入、`active_def`/`active_simple_code` 维护和 GC root
  注册。`ski_jit_leave` 对 `simple_recursive` 只恢复 `saved_handler_depth`
  并弹栈，其余不变量保持；普通/不同函数调用继续走完整保存恢复，保持嵌套
  调用、异常栈和 tail 状态语义。
- **诊断热态缓存与内联**：新增 `diag_runtime_state`（source/package 名称、
  interned source 指针、调用栈与最近 JIT `function_code` 指针缓存），
  `thread_state` 在构造时缓存其线程指针；JIT `jit_enter_diag_frame` 内联
  包/源指针快判、调用者源路径缓存与诊断帧压入，`leave` 内联弹帧，避免
  每次递归调用跨翻译单元调用与重复 TLS 初始化检查。`thread_state` 同时
  缓存 `g_error_line`/`g_error_column`/`current_private_package` 的 TLS
  存储地址及 `gc_stress` 开关，热路径直接通过指针读写；GC root 压入/弹出
  内联，`finish_frame` 对 LIFO 根帧走 `pop_back`，`free_frame_values`
  去掉退出帧时多余的槽位清零写。
- **计算参数全局调用融合**：扩展 `LoadGlobal + 参数表达式 + Call` 识别，
  除简单加载参数外允许由 `LoadParam/LoadSlot/LoadConst/LoadNull` 与
  `Add/Sub` 组成的纯参数表达式；仍借用全局函数包装。为保持借用安全，
  参数表达式中 `Add/Sub` 的慢路（非 int/溢出等，可能调用用户运算符或触发
  错误）在进入慢路前把借用的 callee `dupval` 到原 callee 槽位并置为 owned；
  `Call` 根据该槽位选择：未物化时调用 `ski_jit_global_call`，已物化时走
  普通 `ski_jit_direct_call`（失败回退 `ski_jit_invoke`）。因此参数求值若
  通过自定义 `op_sub` 等改写全局函数绑定，仍调用原 LoadGlobal 捕获的旧
  函数包装，所有路径保持参数求值顺序、错误位置、递归深度、GC 根与
  `SKI_STATIC_FASTPATH=0` 行为。另在 direct/global call 命中缓存且
  `all_args_any` 时跳过参数类型循环，`tiny_kind == 0` 时跳过 tiny 判定，
  当当前帧 `active_def == def` 时省略重复的 `function_def` shared_ptr
  引用计数拷贝。
- **测试与验证**：新增 `p31` 定向 VM/JIT 差分覆盖多计算参数表达式、
  参数 `op_sub` 改写全局 callee 后的旧/新函数调用、嵌套参数表达式、非函数
  callee 与整数溢出；非尾递归错误/溢出用例覆盖调用栈行号；均通过
  `SKI_GC_STRESS=1` 与 `SKI_STATIC_FASTPATH=0` 对照。全量测试、
  `jit_smoke`、`jit_differential`、C++ 测试、lint、双模式 typecheck、
  AArch64 语法检查、文档同步、FFI 构建及官方 `bench_jit.py --check` 通过。
- **基准**（本机 WSL CPU-time 中位数；对比上一提交 `d234c3ba` 交替运行，
  均为 JIT）：`fib_bench.ski` `128.8 -> 64.3 ms`（约 -50%），
  `call_bench.ski` `37.5 -> 32.4 ms`（约 -14%），`method_bench`
  `12.6 -> 11.6 ms`、`index_bench` `9.8 -> 8.7 ms`、`scope_bench`
  `17.3 -> 16.2 ms`；其余基准在波动范围内，官方门限通过。

## 38. 修复：线程池 worker 崩溃状态与提交/队列竞态

- **问题**：`worker_thread_main` 捕获 worker 异常后先推送 `thread.worker_crashed`
  回复，随后才在循环外把 slot 状态改为 `dead` 并应用 `restart_limit`。
  等待 crash 回复的主线程立即 `pool.submit` 时会看到 worker 仍为存活状态而
  成功入队任务；`restart_limit = 0` 时不触发 `thread.pool_failed`。此外
  `pool_submit_raw` 的可用性检查与入队不在同一临界区，worker 崩溃时并发
  submit 或已排队任务可能永远无人消费。
- **修复**：
  - 异常路径在 catch 内即通过 `publish_worker_exit` 原子更新 slot
    `dead`/`starting`、`ready`、`restarts` 和 `restart_limit` 判定，
    不再等到循环外；全部 worker 死亡且无重启时置池级 `unavailable`。
  - 仅在所有退出状态更新并完成替换 worker 启动尝试之后才发送
    `thread.worker_crashed` 回复；启动替换 worker 失败同样回退为 `dead`
    并更新 `unavailable`。
  - 池级不可用后通过 `channel_take_queued_value` 排空已入队消息，向对应
    future 回复 `thread.pool_failed`；`pool_submit_raw` 在检查阶段和成功
    入队后均校验 `unavailable`，入队后才发现失活则返回 `thread.pool_failed`，
    避免接受永远无 worker 处理的任务。
  - 清理本轮编辑过程中引入的源码 UTF-8 BOM，恢复纯 UTF-8 无 BOM 文件。
- **验证**：使用 FFI shim 对 `restart_limit = 0` 与 `restart_limit = 1`
  用例分别连续运行 100 次（JIT/VM）均稳定得到预期 stdout/stderr（含
  `thread.pool_failed`、`thread.worker_crashed`、重启统计）；排空队列用例
  50 次均得到崩溃 future 的 `thread.worker_crashed` 与排队 future 的
  `thread.pool_failed`；`verify_p22.sh` 全量验证、FFI 构建及文档同步通过。

## 39. 已实现：P1 本地复合赋值 RHS 白名单扩展

- **RHS 白名单扩展**：`op_rhs_stack_effect` 在既有局部 `x = x op RHS`
  融合基础上，新增允许 `Call`/`CallMethod`、`NewList`/`NewDict`、
  `NewStruct`/`NewEnum`、`GetIndex`/`GetField`/`GetIndexCached`/
  `GetFieldName`/`GetFieldOrEnum`（含非常量键 `GetIndexBaseCached`）、
  比较运算、`IsType`/`CheckType`、`Dup`/`Swap`；仍由扫描器模拟栈高度、
  拒绝分支目标、要求 `local_safe`（无闭包/defers/handlers）且目标槽位为
  非 const 的 `TYPE_ANY` 槽位，最终才改写为 RHS + 带
  `kInstrFlagBinaryAssign` 的 `CompoundSlot`。
- **错误路径所有权修复**：`CompoundSlot` 慢路径 helper 在返回错误前已经
  消费/释放栈上的 RHS 值，但生成代码原先在 `test/jz abort_label` 之后才
  `clear_slot`，错误退出时帧清理会再次释放同一封装。x86-64 与 AArch64
  的四条慢路径均在调用 helper 返回后立即 `clear_slot(value_depth)`，再
  检查 abort/写入结果；保持成功路径的栈布局与非丢弃结果复制语义，同时
  消除整数溢出/类型错误路径下的双重释放。
- **测试与验证**：新增 `p32` VM/JIT/SF0/GC-stress 差分覆盖方法调用 RHS
  （含 `&self` 修改方法）、list/dict 模式调用 RHS、嵌套 call/literal RHS、
  RHS 报错位置与整数溢出错误；通过 `verify_p22.sh` 全量测试、
  `jit_smoke`、`jit_differential`（默认与 `SKI_STATIC_FASTPATH=0`）、
  C++ 测试、lint、双模式 typecheck、AArch64 语法检查、文档同步及既有
  p26–p31 定向测试。
- **基准**（本机 WSL CPU-time 中位数；对比上一提交 `5ffcb6b9` 交替运行，
  均为 JIT）：`method_bench.ski` `11.5 -> 9.9 ms`（约 -14%），
  `pattern_bench.ski` `22.6 -> 18.5 ms`（约 -18%），`slot_bench` 约
  `-12%`，其余基准处于波动范围；官方基准门限通过。


## 40. 已实现：索引/字段读改写融合与字典/列表内联复合写

- **AST 融合**：编译普通赋值 `obj[key] = obj[key] op rhs` 时，若目标为
  单步非切片索引/字段、基址直接落到 Slot/Param/Global、键可常量折叠、
  RHS 左侧结构等于目标读取（键类型与 `value_equals` 等价），且右侧为可
  折叠常量或局部槽/参数读取，则直接生成带 `const_key` 的 `CompoundIndex`
  ，支持 `+ - * / % & | ^ s r z`；不满足条件时完整保留原始 RHS、目标读取
  与 `AssignIndex` 序列，避免非纯 RHS、动态键、多步/切片和别名求值顺序
  变化。
- **精确诊断位置**：`IndexDesc` 新增 `read_loc`/`has_read_loc`，融合描述
  携带原 RHS 读取位置，指令位置保持原赋值目标位置。VM 与 JIT helper 通过
  `index_diag_locs` 在读取/运算符阶段恢复 `read_loc`、在解析写入容器与写
  回阶段恢复赋值指令位置，从而保持缺失键、越界、常量目标、字段缺失、
  只读/类型错误和整数溢出的行列号与未融合字节码一致。
- **字典/列表复合快路**：`compound_index_const_symbol` 为字典与列表补充
  常量键快速路径，命中缓存时直接定位值槽、应用复合运算、按需 COW 后写回
  并刷新 `IndexWriteCacheEntry` 的 payload/id/version/slot 元数据；未命中
  或只读/冻结/越界等异常仍落到原有完整路径。
- **JIT 内联快速路径**：x86-64 与 AArch64 在 `CompoundIndex` 常量键且结果
  丢弃的 `+`/`-` 路径上，生成代码直接校验全局/槽基址缓存、容器类型、
  payload/id/version 与 `dict_slot`/`list_slot`，校验旧值为非 interned
  整数后原地更新 int 封装并释放非 interned RHS；溢出、类型不符、只读、
  缓存失效或列表键非整数时回退慢路径，保持整数溢出诊断与 GC/所有权语义。
- **测试与验证**：新增 `p33`–`p36` VM/JIT/SF0/GC-stress 差分覆盖基准等价
  读写、缺失键/溢出/常量目标/字段错误位置、字典与列表长循环（跨越
  interned 整数区间）、全局/参数/局部容器、COW 别名、负索引、列表追加后
  缓存失效、内联慢回退与溢出/类型错误；`verify_p22.sh` 全量测试、
  `jit_smoke`、`jit_differential`、C++/lint/AArch64 语法检查及官方基准门限
  全部通过。
- **基准**（本机 WSL CPU-time 中位数；对比基线 `5ffcb6b9` 交替运行，JIT）：
  `index_write_bench.ski` `12.5 -> 5.4 ms`（约 -54%），额外列表常量键复合写
  微基准 `12.9 -> 6.9 ms`（约 -46%）；官方 `bench_jit.py --check`：
  `index_write_bench` JIT `0.004s`（约 36.8x），其余基准保持通过。


## 41. 已实现：槽位整数运算内联复用旧 int 封装

- **内联 `ski_jit_int_replace`**：x86-64 与 AArch64 的 `BinarySlots` 与
  `IncDecSlot` 在整数快速路径中不再调用 `ski_jit_int_replace`，而是直接
  检查目标槽旧整数封装的 `interned` 位：非 interned 旧封装原地写入新整
  数值并复用为槽位结果，interned/空槽路径仍调用 `ski_jit_int` 分配。
  这样每轮 `total = total + i`、`i++` 等槽位热点避免一次跨 ABI helper
  调用。
- **所有权与语义保持**：非丢弃结果仍为槽位另分配栈结果封装，避免槽位与
  栈共享可变非 interned 整数；整数溢出在 `add/sub` 的 `jo`/`VS` 检查处
  回退原有慢路径，保持诊断位置与错误处理不变；空目标槽、非 int 类型与
  截断/大整数仍走原 helper 慢路径，保留类型约束与 GC 语义。
- **测试与验证**：新增 `p42` VM/JIT/SF0/GC-stress 差分，覆盖槽位加减循环、
  丢弃与非丢弃结果、前后缀自增自减、跨 interned 区间、字符串慢路径以及
  槽位加减/自增溢出诊断；`verify_p22.sh` 全量测试、`jit_smoke`、
  `jit_differential`、C++/lint/AArch64 语法检查均通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `a0d26b2d` 交替运行，
  JIT）：`slot_bench.ski` `6.34 -> 5.67 ms`（约 -10.6%），
  `scope_bench.ski` `16.90 -> 15.53 ms`（约 -8.1%），其余基准处于波动
  范围；slot 采样中 `ski_jit_int_replace` 热区已消失。


## 42. 已实现：tiny 字面量模式调用键序缓存与内联

- **字典字面量键序缓存**：`DirectCallCacheEntry` 新增 `tiny_literal_order`，
  针对 `pair({x, y})` 这类 tiny pattern 直接调用：首次命中时用运行时键匹配
  确认调用点字面量键与模式字段的排列（同序/交换/重复），并将键序记录在
  当前调用点缓存中；后续调用直接按缓存键序取两个字面量值槽，不再对
  `std::string` 键重复做 `strcmp`。字面量键为借用常量，排列在单个 call
  site 内固定；缓存重新分析/函数代码变化时清零。
- **首调用键匹配与内联清理**：慢的首次键比较改为内联逐字符匹配，避免
  `strcmp` 调用及其提前退出开销；`literal_call_tiny` 标记为
  `SKI_JIT_ALWAYS_INLINE`，内联到 `ski_jit_literal_call` /
  `ski_jit_global_literal_call`。原始字面量项释放循环跳过 interned 整数
  常量，避免对 `1`/`2` 等常量重复调用 `freeval`。
- **测试与验证**：新增 `p43` VM/JIT/SF0/GC-stress 差分，覆盖同序/交换键
  字典模式、共享前缀长键、不同调用点独立键序、重复键与缺失键错误回退、
  非 int 值慢路径与长循环；`verify_p22.sh` 全量测试、`jit_smoke`、
  `jit_differential`、C++/lint/AArch64 语法检查及文档同步均通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `4e2e250c` 交替运行，
  JIT）：`pattern_bench.ski` `17.6 -> 13.4 ms`（约 -24%）；官方
  `bench_jit.py --check`：`pattern_bench` JIT `0.011s`（约 49.1x），其余
  基准保持通过。


## 43. 已实现：P1 收尾（全局/tiny 调用、tiny 方法调用、热 TLS 访问）

- **全局/tiny 直接调用快路**：把原 `ski_jit_global_call` 主体下沉为
  `global_call_slow`，新增轻量 `ski_jit_global_call` 快路：
  - 对缓存命中的 `tiny_kind == 3`（两参数整数 `+`/`-`/`*`）直接内联参数
    类型、范围检查与运算，复用非 interned 实参整数封装，跳过 interned
    实参的 `freeval`，只在溢出/类型不符/缓存未命中时回退慢路径；
  - 对非 tiny 的已缓存直接 JIT 递归调用，在 `active_def` 与目标一致时直接
    进入缓存入口，避免每次复制 `shared_ptr<function_def>` 和走慢 helper
    分支；中断、预算、控制流检查与原路径保持一致。
- **tiny 方法调用与借用方法入口**：
  - `try_tiny_method_call` 使用 always-inline 并跳过 interned 整数实参释放；
  - `ski_vm_jit_invoke_method_cached_borrowed` 增加 `tiny_kind == 2`
    （字段+参数加法）专用快速路径，直接在借用 helper 内完成 owner/
    generation/字段/参数校验与结果生成；
  - x86-64/AArch64 的融合 `CALL_METHOD` 生成代码在回调已安装时直接嵌入
    `ski_vm_jit_invoke_method_cached_borrowed` 地址，省去
    `ski_jit_invoke_method_cached_borrowed` 二次间接转发层。
- **热线程局部状态访问优化**：在 ELF 平台（GCC/Clang）为高频 JIT/运行时
  TLS 变量添加 `tls_model("initial-exec")`：执行预算状态、诊断错误行列与
  `diag_runtime_state`、整数/函数回收 free-list、payload 序列号、包加载
  计数与释放深度等，消除热路径上的动态 TLS 初始化/解析开销；非 ELF 及
  其他编译器保持原普通 `thread_local` 定义。
- **测试与验证**：新增 `p44`（全局/tiny 直接调用的多种运算符、typed/
  float/string 慢回退、整数溢出）与 `p45`（值/`&self` 方法、tiny_kind 1–5
  与计数长循环）VM/JIT/SF0/GC-stress 差分；既有 `p42`/`p43` 及全量
  `verify_p22.sh`、`jit_smoke`、`jit_differential`、C++/lint/AArch64 语法
  检查全部通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `7b7f34cb` 交替运行，
  JIT）：`method_bench` `11.0 -> 7.2 ms`（约 -35%），`call_bench`
  `32.9 -> 25.4 ms`（约 -23%），`slot_bench` 约 -17%，`scope_bench`
  约 -10%，`pattern_bench` 约 -11%，`fib_bench` 约 -3%（含首次热 TLS
  收益）；官方 `bench_jit.py --check`：`call_bench` `0.023s`（38.9x）、
  `method_bench` `0.005s`（61.6x）、`scope_bench` `0.013s`、
  `pattern_bench` `0.011s`，其余基准通过。


## 44. 已实现：P2 简单递归 JIT 帧进入/离开快路与诊断栈内联

- **诊断调用栈去 vector 热开销**：`diag_runtime_state`/`diag_state` 的
  `call_stack` 改为 `diag_call_stack`——128 帧固定内联数组加少量溢出
  vector，`push_back`/`pop_back` 使用 always-inline 快速路径；保持原有
  `diag_capture`/`diag_restore`、快照 trace 与调试输出行为。`fib` 递归中
  `std::vector<diag_call_frame>::push_back` 热区移出主路径。
- **递归帧状态简化**：简单帧快速递归不再每层推入完整 `call_save`，改用
  `thread_state::fast_recursion_depth` 计数（普通帧仍保存/恢复完整
  `call_save`）；`ski_jit_leave` 增加递归快帧的早退路径，直接处理边界
  scope 清理、深度回退、诊断帧出栈与计数递减，跳过普通帧保存恢复。
- **进入帧快路拆分**：`ski_jit_enter_frame` 保留轻量快速递归判定/登记，
  非快速情形下沉到 noinline 的 `ski_jit_enter_frame_slow`；参数解冻抽为
  `thaw_enter_args`（整数参数直接跳过），`count == 0` 的帧跳过 GC root
  数组推入；启用 `SKI_GC_STRESS=1` 时保持原周期回收检查。
- **测试与验证**：新增 `p46` VM/JIT/SF0/GC-stress 差分，覆盖深度递归、
  递归中的整数/列表混合参数、GC stress、尾部与错误路径、递归栈 trace
  与最大递归深度诊断；全量 `verify_p22.sh`、`jit_smoke`、
  `jit_differential`、C++/lint/AArch64 语法检查通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `b4c4bb6f`，JIT）：
  `fib_bench` `62.2 -> 58.5 ms`（约 -5.9%）；官方 `bench_jit.py --check`：
  `fib_bench` JIT `0.060 -> 0.057s`（约 15.6x），其余基准保持通过。


## 45. 已实现：P2 整数分配/回收集内联与 constinit TLS 快访问

- **整数 free-list 内联**：将非 interned 整数分配快路抽为
  `newintval_fast`（小整数走 `ski_small_int_value`，否则直接弹出
  thread-local free-list，空表再调用 `newintval`），并让
  `ski_jit_int` 使用该快路；`ski_jit_free` 对非 interned 整数直接内联
  free-list 回收入口，减少 `ski_jit_int`/`ski_jit_free` 到
  `newintval`/`freeval` 的跨 TU 调用。
- **constinit 消除 TLS 初始化 guard**：对热 JIT/诊断/运行时外部
  `thread_local` 变量（执行预算状态、扫描/错误/flow 行列、整数/函数
  free-list 指针与计数、payload 计数相关常量初始化项、包加载标志及
  private package 指针）同时使用 `constinit` 声明/定义，使 ELF 动态 TLS
  访问不再在每轮检查 `__tls_init` guard；仍保留 `initial-exec` 模型
  （仅 ELF GCC/Clang），非 ELF/其他编译器保持普通 thread_local 语义。
- **测试与验证**：全量 `verify_p22.sh`、既有 `p42`–`p46` 定向差分
  （slot/int 溢出、pattern 键序、tiny 调用、递归帧、GC stress）全部通过；
  `jit_smoke`、`jit_differential`、C++/lint/AArch64 语法检查与文档同步
  通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `db5309ae`，JIT）：
  `scope_bench` `15.77 -> 14.57 ms`（约 -7.6%），`pattern_bench`
  `13.59 -> 12.69 ms`（约 -6.6%），`call_bench` 约 -3.6%，
  `method_bench` 约 -2.2%，`fib_bench`/`slot_bench` 处于测量波动范围；
  官方 `bench_jit.py --check`：`scope_bench` `0.013 -> 0.012s`
  （约 23.3x），其余基准保持通过。

## 46. 已实现：P2 槽位整数复制消除与小整数表直接指针快路

- **局部槽位复制消除**：x86-64 与 AArch64 JIT 新增
  `JitSlotCopyElision` 检测，匹配相邻的
  `LoadSlot src; DefineSlot tmp; Pop; LoadSlot tmp` 形态（典型源码为
  `let a = i;` 后紧接从 `a` 开始的下一条表达式）。检测器仅在整个函数无
  闭包/defer/handler/迭代器/pattern/index/store-back 描述符、四指令内无
  分支目标、`tmp` 为无类型非 const 槽位、全函数只在定义处写入并在该处
  读取一次、无其他槽位操作引用 `tmp`，且中间栈高度与 `DefineSlot` 标志
  合法时启用；`DefineSlot` 的 exact 标志仍在慢路按原 helper 选择。
- **生成代码快路与所有权**：快速路径要求源槽位非空、`tmp` 当前为空且源值
  为 `T_int`：interned 整数直接复用进程级封装，非 interned 整数通过
  `ski_jit_int`/`newintval_fast` 取得新的包装并写入目标栈槽（保持槽位与
  栈各自所有权，不修改源槽位封装）；不触碰 `tmp`，因为它在该点后不再被
  读取。其余类型、空源、`tmp` 已有旧值（例如循环复用槽位）以及错误诊断
  完整走慢路，逐步调用原 `ski_jit_load_slot`/`ski_jit_define_slot(_exact)`/
  再加载 helper，保持只读/COW thaw、ref/weak 包装、const/类型约束、二次
  定义释放与精确行列号；`Pop` 原本仅释放 null 单例，慢路同样省略。
- **小整数表直接指针与整数回收复用**：`g_small_int_values` 改为
  `int_value_t *const`，直接指向 `small_ints().values`，初始化后不再在
  `ski_small_int_value` 每次调用写入全局指针；`newintval_fast` 的小整数
  快路直接索引该指针，避免函数局部静态表的 guard 检查；初始化前仍回退
  `ski_small_int_value` 并安全懒初始化表。所有 JIT 热整数结果 helper
  （`ski_jit_int_replace`、`ski_jit_binary_int_replace`、`ski_jit_bitnot`、
  tiny/全局调用与 `ski_jit_int`）统一使用 `newintval_fast`；将非 interned
  整数 free-list 回收抽为 always-inline `jit_release_int`，由 `ski_jit_free`
  与帧退出 `free_frame_values` 共用，保持满表转 `freeval`/delete 的原有行为。
- **测试与验证**：新增 `p47` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1` 差分，覆盖
  整数/大整数/字符串/浮点/布尔/null/list/dict 复制返回、循环内槽位复用、
  只读 list 复制后 COW 修改、exact typed 槽位、非 int 加法与整数溢出错误
  行列号、struct/ref/weak/字典循环 GC stress 以及跨小整数边界与 free-list
  的 JIT 帧退出/回收；全量 `verify_p22.sh`、`jit_smoke`、
  `jit_differential`、C++/lint、双模式 typecheck、AArch64 语法检查与文档
  同步全部通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `858d2d9f` 交替运行，
  JIT）：`fib_bench` `72.7 -> 57.8 ms`（约 -20.6%，小整数直接指针快路），
  `scope_bench` `13.6 -> 10.6 ms`（约 -22.1%，复制消除），
  `call_bench`/`pattern_bench` 约 -3%，`method_bench`/`slot_bench` 处于波动
  范围；官方 `bench_jit.py --check`：`fib_bench` `0.055s`（约 15.9x）、
  `scope_bench` `0.008s`（约 34.9x）、`index_write_bench` `0.003s`
  （约 49.3x），全部基准通过门限。

## 47. 已实现：P2 收尾整数复制/回收内联与 tiny 调用诊断写入延迟

- **整数复制快路**：`dupval` 的 `T_int` 分支改用 `newintval_fast`，避免跨 TU
  进入 `newintval`；JIT helper 新增 always-inline `jit_dup_int_or_value`，对
  `T_int` 直接 `newintval_fast`，其余类型沿用 `dupval`，并覆盖 `ski_jit_dup`
  及全部字段/下标读取、二元结果和调用结果复制路径，保持整数封装值语义不变。
- **整数回收与值释放内联**：`valuetype.h` 暴露 `freeintval_fast`，供 JIT
  helper 与 VM tiny 方法路径共用；`free_tiny_method_arg` 对非 interned int
  直接走 free-list，`newintval_fast` 覆盖 `vm_bridge` 的 tiny 方法 int 结果
  与字段写入，并将 `tiny_method_return_ok` 标记 always-inline。JIT helper 内
  统一通过 `jit_free_value` 释放，快路直接回收非 interned int 并跳过 bool/null
  单例，其余类型回退 `freeval`。
- **只读传播与诊断写入开销**：新增 `jit_propagate_readonly` 仅对带只读位的
  list/dict/struct/bytes/tensor/userdata 结果调用只读传播，标量字段读取跳过
  跨 TU 调用；tiny direct/global/literal 调用及全局调用快路不再在成功返回前
  写 `g_error_line`/`g_error_column`，仅在中断、预算超限或控制流失败分支写
  入调用点位置，保持错误诊断与调用栈一致。
- **测试与验证**：新增 `p48` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1` 差分，覆盖
  新建模字段整数/list/dict 读取与只读传播、tiny 方法和全局调用长循环跨小
  整数/大整数区间、字段回收与 free-list 复用，以及只读容器字段错误诊断；
  全量 `verify_p22.sh`、既有 `p42`–`p47`、`jit_smoke`、`jit_differential`、
  C++/lint、双模式 typecheck、AArch64 语法检查与文档同步全部通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `1cded963`，交替运行，
  JIT）：`global_bench` `8.85 -> 8.09 ms`（约 -8.6%），
  `scope_bench` `11.86 -> 10.78 ms`（约 -9.1%），`method_bench` 约 -1.2%，
  `field_bench`/`call_bench`/`pattern_bench` 处于测量波动范围；官方
  `bench_jit.py --check` 全部基准通过门限
  （`call_bench` `0.022s`、`method_bench` `0.006s`、`field_bench` `0.017s`、
  `pattern_bench` `0.010s`）。

## 48. 已实现：P3 首项 tiny 调用辅助与整数快路强制内联

- **整数快路强制内联**：`valuetype.h` 新增 `SKI_VALUE_ALWAYS_INLINE`
  （MSVC `__forceinline`、GCC/Clang `always_inline`），用于 `newintval_fast`
  与 `freeintval_fast`，确保 tiny 方法/调用和 JIT 值复制/释放路径不再产生
  跨翻译单元 `newintval_fast`/`freeintval_fast` 调用，同时保留小整数直接指针、
  free-list 和满表回退 `newintval`/`freeval` 的语义。
- **tiny 辅助内联**：JIT helper 的 `tiny_scalar_value`、`tiny_fast_arg_matches`、
  `tiny_return_ok`、`tiny_direct_binary_result` 改为 always-inline；
  `vm_bridge` 的 `tiny_scalar_value` 同样强制内联。使 pattern 字面量调用、
  tiny 直接/全局调用和 tiny 方法返回值校验在调用点完成，减少小函数调用与
  寄存器保存/恢复；溢出、错误类型、非 int 与慢路径回退行为不变。
- **测试与验证**：新增 `p49` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1` 差分，覆盖
  值接收者/类型标注 tiny 方法、全局二元调用、list/dict pattern 调用及大整数
  运算跨区间循环、tiny 方法溢出错误诊断；全量 `verify_p22.sh`、既有
  `p42`–`p48`、`jit_smoke`、`jit_differential`、C++/lint、双模式 typecheck、
  AArch64 语法检查与文档同步通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `d2cd2d39`，交替运行，
  JIT）：`method_bench` `7.49 -> 6.75 ms`（约 -9.8%），`pattern_bench`
  `13.26 -> 12.62 ms`（约 -4.8%），`call_bench` 持平
  （`24.44 -> 24.54 ms`），其余基准在波动范围内；官方
  `bench_jit.py --check` 全部基准通过门限。

## 49. 已实现：P3 简单递归帧资格缓存快路

- **递归资格缓存**：`thread_state` 与 `call_save` 新增
  `simple_fast_eligible`。简单帧慢进路完成状态初始化后，一次性校验并缓存
  `entered`、`depth_counted`、`top_level`、诊断栈/源缓存、package/source
  切换标志、handler/scope/defer 标记与 debug 开关等递归快路不变量；
  `enter_impl`/`ski_jit_enter_frame` 的快速递归判定只需检查动态项
  （调用深度、尾调用、当前 active function、scope/defer 标记、诊断栈余量
  与 interned source 有效性），不再每次递归调用重复加载十余个稳定字段。
  普通帧进出通过 `call_save` 保存/恢复资格；递归 fast leave 保持资格，
  最外层慢 leave 清除或恢复，确保嵌套不同函数、诊断栈满、浅层 package/source
  切换和处理器/作用域变化均正确回退原路径。
- **测试与验证**：新增 `p50` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1` 差分，覆盖
  递归函数在叶子调用不同函数（验证嵌套 call_save 恢复资格）、深层递归返回
  与递归错误调用栈行号；全量 `verify_p22.sh`、既有 `p42`–`p49`、
  `jit_smoke`、`jit_differential`、C++/lint、双模式 typecheck、AArch64
  语法检查与文档同步通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `f317d86d`，交替运行，
  JIT）：`fib_bench` `57.63 -> 55.16 ms`（约 -4.3%），`call_bench`
  `25.65 -> 24.73 ms`（约 -3.6%），其余基准在波动范围内；官方
  `bench_jit.py --check` 全部基准通过门限。

## 50. 已实现：P3 方法代际热 TLS 去 guard

- **方法代际 TLS 去 guard**：`structtype.h` 新增 `SKI_STRUCT_TLS_MODEL`
  （ELF GCC/Clang 使用 `initial-exec`），并把
  `g_structtype_method_generation` 声明/定义为 `constinit thread_local`；
  方法调用缓存热路读取代际时不再检查动态 TLS 初始化 guard，仍保持每线程
  方法代际递增失效语义。
- **测试与验证**：通过全量 `verify_p22.sh`、既有 `p42`–`p50` 定向差分、
  `jit_smoke`、`jit_differential`、C++/lint、双模式 typecheck、AArch64
  语法检查与文档同步；其中 `p45`/`p49`/`p50` 覆盖值接收者/`&self` 方法、
  tiny 方法及递归调用，`p43` 覆盖 tiny pattern 与慢路回退。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `da4b3be0`，交替运行，
  JIT）：`method_bench` 约 `-7% ~ -11%`，其余基准在测量波动范围内；官方
  `bench_jit.py --check` 全部基准通过门限。

## 51. 已实现：P3 借用方法 tiny 快路慢路外提

- **慢路拆分**：`ski_vm_jit_invoke_method_cached_borrowed` 的通用
  tiny_kind 1/2 回退（枚举/私有检查、代际校验、参数匹配、
  `try_tiny_method_call`）以及 receiver 复制后调用
  `ski_vm_jit_invoke_method_cached` 的路径抽为 noinline
  `invoke_method_borrowed_slow`。热函数仅保留值接收者
  `tiny_kind == 2` 的整数加法快路和参数清理，减少热路径函数体、
  寄存器保存/栈帧开销；所有非快路情形仍完整回退原实现，保持写回 token、
  只读检查、枚举、私有方法、参数类型与非 tiny 方法语义不变。
- **测试与验证**：新增 `p51` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1` 差分，覆盖值
  接收者 tiny 方法、非 tiny 多语句方法、`&self` 修改方法与长循环大整数区间；
  全量 `verify_p22.sh`、既有 `p42`–`p50`、`jit_smoke`、`jit_differential`、
  C++/lint、双模式 typecheck、AArch64 语法检查与文档同步通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `9cee62d1`，交替运行，
  JIT）：`method_bench` `6.43 -> 5.75 ms`（约 -10.6%），`call_bench` 约
  -1.6%，`pattern_bench` 处于测量波动范围；官方 `bench_jit.py --check`
  全部基准通过门限。

## 52. 已实现：P3 全局调用非 tiny 直接快路外提

- **全局调用快路瘦身**：将 `ski_jit_global_call` 中 `tiny_kind == 0` 的
  直接 JIT 入口快路（同 `active_def` 参数匹配与 raw entry 调用）抽为
  noinline `global_call_direct_fast`，热函数仅保留 `tiny_kind == 3` 的
  整数二元运算内联快路并 tail-return 直接快路；减少全局调用包装函数体、
  寄存器保存与栈帧对 tiny 快路的影响，非 tiny 调用继续完整走原直接入口与
  `global_call_slow` 回退，保持诊断位置、执行预算、控制流与参数匹配语义。
- **测试与验证**：新增 `p52` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1` 差分，覆盖
  tiny 全局调用与非 tiny 递归全局调用（`fact`）混合长循环；全量
  `verify_p22.sh`、既有 `p42`–`p51`、`jit_smoke`、`jit_differential`、
  C++/lint、双模式 typecheck、AArch64 语法检查与文档同步通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `1910a418`，交替运行，
  JIT）：`call_bench` `25.37 -> 23.66 ms`（约 -6.7%），`fib_bench`
  `56.40 -> 55.55 ms`（约 -1.5%），`method_bench`/`global_bench` 处于测量
  波动范围；官方 `bench_jit.py --check` 全部基准通过门限。

## 53. 已实现：P3 pattern 字典键匹配外提与整数 free-list 存储去冗余

- **冷键匹配外提**：将 tiny pattern 字典字面量首次键序匹配（逐字符比较、
  记录 `tiny_literal_order`）抽为 noinline `match_tiny_dict_values`；热路径
  直接使用已缓存的键序读取两个值槽位，避免把冷匹配循环与 lambda 内联进
  `literal_call_tiny` 造成热函数栈帧与寄存器保存膨胀。
- **消除热点本地小数组**：list/dict tiny 分支用标量 `v0`/`v1`、`left`/`right`
  替代局部 `value_t *[2]` 数组，保持参数 `tiny_a`/`tiny_b` 映射与所有权/
  释放顺序不变；首次键序缓存、重复键/缺失键/借用键复制与非 int 慢路径语义
  保持一致。
- **整数 free-list 回收/复用去冗余存储**：`freeintval_fast` 回收到 free-list
  的整数包装保持 `type = T_int`、`interned = false` 不变，`newintval_fast`
  与 `newintval` 从 free-list 弹出时只写回 `value`，去掉每次分配的冗余
  `type`/`interned` 写入；满表释放与 `new int_value_t` 路径的字段初始化保持
  不变。
- **测试与验证**：通过全量 `verify_p22.sh`、既有 `p42`–`p52` 定向差分、
  `jit_smoke`、`jit_differential`、C++/lint、双模式 typecheck、AArch64
  语法检查与文档同步；`p43`/`p49` 覆盖 tiny 字典/列表 pattern 与慢路回退、
  长循环整数 free-list 边界，`p52` 覆盖全局调用快路。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `85a6a41c` 交替运行，
  JIT）：`pattern_bench` `12.46 -> 11.15 ms`（约 -10.5%），`field_bench`
  `18.99 -> 18.78 ms`（约 -1.1%），`method_bench` 在 `-12%` 至 `+2%`
  波动范围；官方 `bench_jit.py --check` 全部基准通过门限。

## 54. 已实现：P3 JIT 槽位整数分配/回收生成代码内联

- **线程态缓存 free-list 地址**：`thread_state` 新增
  `free_int_head_slot`/`free_int_count_slot` 指针并在构造时绑定当前线程
  `free_int_head`/`free_int_count` 地址，供生成代码直接访问线程局部整数
  free-list，避免跨翻译单元 helper 调用。
- **x86-64/AArch64 内联整数分配**：`LoadSlot` 非 interned 整数路径内联
  小整数表查表与 free-list 弹出（含计数递减、`value` 写回）；范围外或
  free-list 为空时回退 `ski_jit_int`，保持小整数单例共享与满表/空表行为。
- **x86-64/AArch64 内联整数回收**：`StoreSlot` 旧槽整数包装非 interned 时
  内联 free-list 压栈与计数递增；计数满或异常路径回退 `ski_jit_free`。
  AArch64 后端同步实现并通过语法编译；保持对象类型/`interned` 不变，
  与 `newintval_fast`/`freeintval_fast` 的单链表约定一致。
- **测试与验证**：新增 `p53` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1` 差分，覆盖
  槽位整数反复读写/覆盖、小整数表与 free-list 边界、负数/大整数及循环长跑；
  全量 `verify_p22.sh`、既有 `p42`–`p52`、`jit_smoke`、`jit_differential`、
  C++/lint、双模式 typecheck、AArch64 语法检查与文档同步通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `848aed72` 交替运行，
  JIT）：`field_bench` `18.19 -> 16.54 ms`（约 -9.1%），`scope_bench`
  约 -4.5%，`call_bench` 约 -4.3%，`pattern_bench` 约 -5.5%，
  `method_bench` 约 -2.4%，`global_bench` 约 -2.5%；官方
  `bench_jit.py --check` 全部基准通过门限。

## 55. 已实现：P3 简单递归快路不变量精简与 fast leave 作用域跳过

- **递归判定精简**：`simple_fast_eligible` 已在简单帧慢进路一次性校验
  scope/defer 标记等静态不变量，快速递归判定移除每轮重复的
  `restore_stack.size()`、`frame_scope_mark`、`frame_defer_mark` 比对，
  仅保留调用深度、尾调用、active function 与诊断栈/源有效性检查；嵌套
  非简单调用仍通过 `call_save` 保存/恢复资格与标记。
- **fast leave 跳过作用域回退**：`ski_jit_leave` 的 recursive fast path 在
  `simple_fast_eligible` 为真时跳过 `scopes.restore_stack` 循环弹出；简单
  帧不会压入作用域，非简单/异常慢路径仍完整执行 popscope，保持作用域栈、
  异常栈与诊断帧语义。
- **测试与验证**：新增 `p54` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1` 差分，覆盖
  含 while/块级临时槽的递归、互递归与跨深度调用；全量 `verify_p22.sh`、
  既有 `p42`–`p53`、`jit_smoke`、`jit_differential`、C++/lint、双模式
  typecheck、AArch64 语法检查与文档同步通过。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `6538b682` 交替运行，
  JIT）：`fib_bench` `54.15 -> 52.80 ms`（约 -2.5%），`call_bench` 持平，
  `method_bench` 约 -0.6%；官方 `bench_jit.py --check` 全部基准通过门限。

## 56. 已实现：P3 全局 tiny 整数调用清理/预算检查慢路外提

- **tiny global call 慢路拆分**：将 `ski_jit_global_call` 的整数结果分配
  `tiny_global_call_alloc`、非复用参数清理 `tiny_global_call_cleanup` 与
  中断/预算/控制流失败处理 `tiny_global_call_check` 拆为 noinline helper；
  热路径保留 tiny_kind 校验、参数/操作数检查、整数运算和复用非 interned
  参数包装后直接返回，其他参数清理、整数结果分配或检查失败时走慢 helper，
  保持字段溢出、错误类型/非 int 慢回退、预算超限位置与结果释放语义。
- **测试与验证**：通过全量 `verify_p22.sh`、既有 `p42`–`p55` 定向差分
  （`p44`/`p49`/`p52` 覆盖全局 tiny 调用、整数溢出、混合递归与长循环）、
  `jit_smoke`、`jit_differential`、C++/lint、双模式 typecheck、AArch64
  语法检查与文档同步。
- **基准**（本机 WSL CPU-time 中位数；对比父提交 `c12c06f7` 交替运行，
  JIT）：`call_bench` `22.59 -> 22.18 ms`（约 -1.8%），`fib_bench`
  `54.76 -> 53.58 ms`（约 -2.2%，含上一提交递归快路收益隔离），其余基准
  处于测量波动范围；官方 `bench_jit.py --check` 全部基准通过门限。

## 57. 已实现：P3 递归诊断栈 push/pop 无分支快路

- **诊断栈快追加/弹出**：`diag_call_stack` 新增 always-inline
  `push_back_inline` 与 `pop_back_inline`。简单递归帧进入/离开已经校验
  `call_stack.size() < 64` 且只使用 128 槽 inline 存储，因此跳过
  `push_back`/`pop_back` 的容量、空栈和 overflow 分支，直接写入/弹出
  inline 帧并更新计数；慢路径与溢出帧仍走原检查实现。
- **进入/离开所有调用点**：`jit_enter_diag_frame`、`enter_impl` 与
  `ski_jit_enter_frame` 的帧 push 使用无分支快追加；`ski_jit_leave`
  recursive fast path 在确认 `diag_pushed` 且非 tail_pending 后直接弹出，
  保持诊断调用栈深度、tail 延迟帧保留与错误 trace 语义不变。
- **测试与验证**：通过全量 `verify_p22.sh`、`p42`–`p56` 定向差分、
  `jit_smoke`、`jit_differential`、C++/lint、双模式 typecheck、AArch64
  语法检查与文档同步；`p46`/`p50`/`p54` 覆盖递归深度、错误栈行号与互递归。
- **基准**（本机 WSL CPU-time 中位数；对比 `6538b682` 基线隔离累计递归
  优化，JIT）：`fib_bench` 约 -4.4%，`call_bench` 约 -3.9%；官方
  `bench_jit.py --check` 全部基准通过门限。

## 58. 已实现：A1 静态精确返回值/字段下标写入与 A2 P3 残留收尾

- **A1 返回值快路**：类型检查器为 `fnret` 记录显式精确类型的返回变量
  （`static_exact`）及编译器强制精确槽位来源（`static_enforced_exact`），
  编译器发出 `Return` 的 `kInstrFlagReturnExact` 标志；`finalize_proto`
  与线程传输 `read_proto` 通过 `proto_returns_exact` 推导派生字段
  `BytecodeIr::returns_exact`（不改变 payload 版本），要求所有 `Return` 均带标志
  且无 `TailCall`。AST、VM 帧返回与 x86-64/AArch64 JIT epilogue 命中时跳过
  `coerce_return_value`，保留 `checks_return_type` 慢路径以及标量转换、
  ref 解包与未证明返回的完整检查；AST 求值器仍只消费 `static_exact`，
  不消费仅由 VM/JIT 槽位不变式提供的 `static_enforced_exact`。
- **A1 字段/下标写入**：`check_lvalue` 对非变量 lvalue 复用
  `exact_reference_trust` 标记 `symasgn` 的精确写入，编译器在
  `AssignIndex` 上发射 `kInstrFlagStoreExact`。`assign_single_index_symbol`、
  `assign_index_const_symbol` 与 `write_member_value` 增加 `exact` 参数，
  exact 路径调用 `coerce_store_exact`（保留 `value_thaw_for_store` 的 COW
  语义）并跳过字段类型转换/约束检查；同时安全地允许精确容器值进入 struct
  字段快路，普通未证明写入、readonly/frozen/private 检查与错误诊断保持原样。
  JIT x86-64/AArch64 为普通与常量键下标写入接入 exact helper 变体；AST
  `assign_index` 仅透传 `static_exact`。ref 目标写回保留保守路径，因为
  `ref_replace_target` 本身不做目标类型强制检查；非 tiny/typed/generic 方法
  调用同样保持保守完整路径。
- **A2 StoreBackPlace 常量键**：`compile_inout_place` 与
  `compile_inplace_place_call` 对单步可折叠常量字段/下标把键写入
  `IndexDesc::const_key`，跳过隐藏 `$inout_index` 槽位并用 `LoadConst` 读取；
  VM `run_store_back_place_op` 与 x86-64/AArch64 JIT `StoreBackPlace`/
  `StoreResultBackPlace` 新增内联常量键分支，直接调用
  `assign_index_const_symbol`/`ski_jit_assign_index_const_consumed` 并复用
  `index_write_ic` 缓存。多步链、动态键、非可折叠表达式仍走通用槽位路径，
  写回/表达式结果、诊断行列号与异常所有权保持一致。
- **A2 pattern 字面量与字典键比较**：借用字典键的 tiny 字面量调用清理改为
  直接清空键槽位并只释放值槽位，跳过 borrowed key 与 interned 结果；
  `key_equals_inner` 增加同指针快速路径（保留 float NaN 不等语义）及字符串
  `value`/`storage` 指针快速比较，`value_equals` 对 `T_string` 增加同指针
  短路；递归容器检查新增无堆分配的 `value_reaches_single` 快速访问集，
  用于字典常量键写入的循环检测，避免每次写入构造 `std::vector`/
  `std::unordered_set`。
- **测试与验证**：新增 `p55`/`p56` 定向 VM/JIT/SF0/`SKI_GC_STRESS=1`/
  AST 差分，覆盖精确返回的标量/具名/容器/union/any/转换边界、精确字段与
  下标写入的 COW/readonly/const/嵌套容器、常量键 `&self`/in-place 写回与
  动态键/多步回退、缺失键与只读诊断、借用键 pattern 清理、字符串/浮点/
  整数键与递归值检测；全量 `run_p47_verify.sh`（test_ski、jit_smoke、
  jit_differential、C++/lint、双模式 typecheck、AArch64 语法检查与
  GC stress）通过；`tools/bench_jit.py --check` 通过（JIT：`fib_bench`
  0.052s、`call_bench` 0.021s、`method_bench` 0.005s、`index_write_bench`
  0.004s、`pattern_bench` 0.009s），`tools/bench_inout.py --check` VM/JIT
  均通过（JIT `inout_index` 160 ns/op 约 2.91x plain，`plain` 55 ns/op）。
