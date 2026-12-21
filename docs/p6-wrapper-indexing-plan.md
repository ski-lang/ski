> 历史记录：本文件记录 P6 当时的设计。line 类型化（`MatrixLine`）等
> 后续变更见 [`matrix-view-types-plan.md`](matrix-view-types-plan.md)。

# P6 wrapper 下标计划

状态：**已实现**（历史执行记录；line 类型化交接见 [`matrix-view-types-plan.md`](matrix-view-types-plan.md)）。

目标：给 `Array` / `Vector` / `Matrix` 提供下标语法，语义是**降维**，底层复用
tensor 的共享 storage view；不给 tensor 增加下标语法。

## 1. 已确认的设计

### 1.1 方法集

协议拆分为读与写：

- `Indexable[K, V]`：`at(self, index: K): V` 读取一层下标，`length(self): int`
  返回当前第一维大小；
- `MutableIndexable[C, K, V]`：`set_at(self, index: K, value: V): C` 返回更新后
  的容器；
- 协议不用 `get` / `set` 作为方法名，因为 `Matrix` 已有
  `get(i, j)` / `set(i, j, v)`，方法表按名字存储、不支持按元数重载；
  `Array` / `Vector` 保留现有 `get` / `set` 并新增协议方法。

### 1.2 下标即降维

```text
Matrix (rank 2) --m[i]--> Matrix row view [1, cols] --[j]--> number
Array  (rank 1) --a[i]--> number
Vector (rank 1) --v[i]--> number
```

`length(m)` 是行数，`length(m[i])` 是列数。

### 1.3 来源决定类型家族，rank 只决定形状

- tensor 不提供下标语法，继续使用 `std.tensor.*` API；
- `Matrix` 来源按剩余 rank 得到 `Matrix`（rank 2）或 `Vector`（rank 1）；
- `Vector` / `Array` 来源得到标量；
- `dict` 等键查找容器不适用降维规则。

### 1.4 View 只是索引

- View 不是一等类型，也不进入类型系统；
- 作为右值时，索引结果物化为普通值；
- 绑定到新变量后是普通 COW 值：`let row = m[i]` 之后写 `row` 不修改 `m`；
- 只有左值链 `m[i][j] = v` 才写回基址。

### 1.5 Matrix view 接口与 tensor 对齐

| tensor 操作 | Matrix 对应 | 返回类型 |
|---|---|---|
| `slice(dim, start, stop)` | `m.slice(dim, start, stop)` | `Matrix` |
| `slice_multi(starts, stops)` | `m.slice_multi(starts, stops)` | `Matrix` |
| `transpose()` | `m.transpose()` | `Matrix` |
| `squeeze(dim)` | `m.squeeze(dim)` | `Vector` |
| `unsqueeze(dim)` | `m.unsqueeze(dim)` | `tensor` |
| `reshape(shape)` | `m.reshape(shape)` | `tensor` |
| `strides()` / `shape()` / `is_contiguous()` | 同名 | 元数据 |
| `contiguous()` | `m.contiguous()` | `Matrix`（已连续时共享，否则 dense 副本） |
| — | `m.row(i)` / `m.col(j)` | `Vector`（view） |

规则：rank 保持 → 原 wrapper；rank 静态减少 → 低 rank wrapper；rank 未知或
增加 → `tensor`。

## 2. 已定稿决策

完整规范见 [`wrapper-indexing.md`](wrapper-indexing.md)。要点：

1. 协议方法名使用 `at` / `set_at` / `length`；`Matrix` 已有
   `get(i, j)` / `set(i, j, v)`，方法表不支持重载，所以协议不用
   `get` / `set`。`Array` / `Vector` 保留 `get` / `set` 并新增协议方法。
2. `set_at(self, index, value): C`，值语义返回更新后的容器；左值写回由语法层
   负责。
3. `m[i][j] = v` 通过左值链脱糖为
   `m = m.set_at(i, m.at(i).set_at(j, v))`；允许优化为 `set_in_place`，
   但语义不变。
4. tensor 不加下标语法；rank 0 结果统一是标量，不存在 0 维 tensor 下标结果。
5. 协议拆分为 `Indexable[K, V]` 与 `MutableIndexable[C, K, V]`，定义在
   `std.ops`；只读容器只实现读侧。
6. `Array` / `Vector` / `Matrix` 增加 `length` 方法（保留 `len`）；`Matrix`
   `length` 是行数。

## 3. 开发阶段

### P6.0 语义定稿（已完成）

- 决策已写入 [`wrapper-indexing.md`](wrapper-indexing.md)；
- 测试矩阵与错误信息已确定。

验收：文档中的协议、类型规则、错误信息全部确定。

### P6.1 只读下标（已完成）

- 在 `std.ops` 定义 `Indexable[K, V]` / `MutableIndexable[C, K, V]`；
- 为 `Array` / `Vector` 增加 `at` / `set_at` / `length` 方法
  （`get` / `set` / `len` 保留）；
- 读路径在 `read_member_value` 中按非字符串下标调用 struct/enum 的 `at`
  方法，覆盖 AST / VM / JIT；
- typecheck 的 `'G'` 分支对 `TYPE_NAMED` 从 `at` 方法推断结果类型；
- 测试覆盖 `Array` / `Vector` 下标、越界、泛型 `Indexable` 约束。

验收：`a[i]`、`v[i]` 在 AST / VM / JIT 下一致；没有写回。

### P6.2 Matrix 两层只读（已完成）

- `Matrix` 增加 `at(i)`（返回 `row(i)` 的 view-backed `Vector`）、`set_at(i, row)`、
  `length()`；
- `m[i][j]` 读取标量；`Matrix` view 接口与 tensor 对齐（`shape` / `strides` /
  `is_contiguous` / `slice` / `slice_multi` / `squeeze` / `unsqueeze` /
  `reshape` / `contiguous` / `transpose` / `row` / `col`）；
- 别名测试：`let row = m[i]` 后写 row（`set_in_place` / `set_at`）不修改 `m`。

顺带修复：

- `tensor.set_slice_assign` 的 writable 判断补充 `data.use_count() == 1`，
  避免对共享 storage 的 view 原地写入穿透到父 tensor；
- 泛型协议约束匹配对绑定类型改用双向 `match_type`，使命名类型（如
  `Indexable[int, Matrix]`）正确比较；
- 编译器对静态类型为 `any` 的局部变量保留条件 StoreBack，使闭包内经下标
  得到的 wrapper 调用 `&self` 方法正常写回。

验收：`m[i]` 为 O(1) 读，不复制整行；AST / VM / JIT 一致。

### P6.3 左值写回（已完成）

- `value_runtime.cpp` 新增 `assign_chain_in_place`：沿赋值路径原地更新容器，
  遇到实现 `set_at` 的 struct wrapper 时调用协议方法，再把返回值的 payload
  换入原 struct 值，保证变量、字段、下标和 ref target 都能观察到更新；
- `m[i][j] = v` 递归按 `at` → 子赋值 → `set_at` 语义执行；
- 中间层 list / dict / struct 字段保持原有 COW 分离；
- ref 到 wrapper struct 的下标读写通过合成 struct 视图 + `ref_replace_target`
  支持；
- 覆盖变量、字段、列表下标、ref target 作为基址；
- 测试与错误：`tests/cases/runtime.py` 增加非位置接收者诊断，`linalg.ski`
  增加越界及别名/Cow 检查。

验收：写回后基址更新；`let row = m[i]` 不写回；非 place 有稳定诊断。

### P6.4 文档与验收（已完成）

- 更新 `docs/stdlib.md`、`SYNTAX.md`、`docs/wrapper-indexing.md`；
- 全矩阵：ctest、JIT、ASan/UBSan、TSan；
- 基准（RelWithDebInfo，Linux x86-64；2000 行矩阵，200000 次行访问）：

| 操作 | cols=16 | cols=512 |
|---|---:|---:|
| `m[i]` 读 | 1177.5 ms | 1193.4 ms |
| 整行复制（`std.tensor.astype(..., F64)`） | 1242.6 ms | 2727.7 ms |

`m[i]` 读数与行宽无关（O(1) 视图物化）；整行复制随列数增长。注意
`std.tensor.contiguous` 对已连续输入共享存储，不强制复制。

验收：文档与实现一致；docs sync 通过；全量测试通过。

### 补充：单维下标切片 view

- `a[i:j]` / `v[i:j]` / `m[i:j]` 经 parser 已有的 `B_slice` lowering，对 struct
  调用 `slice_range(start, stop)`；边界按 Python 切片归一化，step 仅支持 1；
- 返回同类型 view：`m[i:j]` 等价 `m.slice(0, i, j)`；`Matrix` 内部记录下一个
  切片维度（`_slice_axis`），所以 `m[1:3][1:4]` 直接得到子矩阵块 view；
  也可显式 `.slice(dim, start, stop)` 逐维切；
- 不支持逗号多维切片 `m[i:j, k:l]`、负 step / 非单位 step、负整数下标；
  两条轴消费完后再次下标（整数或切片）报
  `matrix slice has no remaining dimension`；
- `Matrix` 实现 `Indexable[int, Matrix]`：完整 `m[i]` 返回 row Matrix view
  （shape `[1, cols]`），`m[i][j]` 在 row view 上取标量；整数下标也遵循
  `_slice_axis`：`m[0:][j]` / `m[1:3][j]` 默认返回第 `j` 列 Matrix view
  （shape `[rows, 1]`），不再隐式转成 `Vector`；`m[i:j][k] = vec` 写回矩阵列；
- Matrix view→Vector 显式转换 API 为 `m.to_vector()`（shape `[1, n]` 或
  `[n, 1]`，共享底层 view）；隐式转换只在目标类型是 `Vector` 时发生
  （声明/赋值/参数/字段/Vector 切片），未标注目标保持 Matrix view；
- wrapper view 支持切片左值赋值：`v[a:b] = w` / `a[a:b] = arr` /
  `m[a:b] = block` / `m[a:b][c:d] = block`；通过 `set_slice_range` 写回并保持
  COW 值语义；
- 退化 1 维矩阵 slice（目标 shape `[1, n]` 或 `[n, 1]`）接受 `Vector` 右值并
  自动 reshape；非退化 2D 目标仍需 `Matrix` 或显式转换；读取 `m[i:j]` 仍返回
  `Matrix` view 并保留 shape。

总工作量估计：4–7 天。

## 4. 测试矩阵

| 维度 | 用例 |
|---|---|
| 来源 | Matrix、Vector、Array、tensor（拒绝下标）、dict（保持原行为） |
| rank | 2 → 1、1 → 0 |
| 读写 | 读、`a[i] = v`、`a[i][j] = v`、`v[a:b] = w`、`m[a:b][j] = vec`、`m[a:b] = block` |
| 位置 | 变量、参数、字段、下标、ref target |
| 别名 | `let row = m[i]` 后写 row、两个变量共享 tensor |
| 错误 | 越界、非 place、只读、不可变 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、TSan |

## 5. 风险

| 风险 | 缓解 |
|---|---|
| 运行时 rank → 类型的动态返回 | 只允许静态确定的返回类型；未知 rank 返回 tensor |
| `m[i][j] = v` 写回复杂 | 脱糖为左值链，优化时用现有 `set_at` / `set_in_place` |
| 协议方法名冲突 | 协议使用 `at` / `set_at`；wrapper 保留 `get` / `set` 值方法 |
| View 逃逸产生隐藏别名 | View 只存在于索引内部；绑定即物化 |
| JIT 覆盖不足 | 沿用 `STORE_BACK` 回退策略，统计回退 |

## 6. 验收标准

- `a[i]` 每层下降一个维度，类型符合来源规则；
- `m[i]` 读取不复制整行（storage view）；
- `m[i][j] = v` 写回 `m`，`let row = m[i]` 不写回；
- 不给 tensor 增加下标语法；
- AST / VM / JIT 输出一致；
- docs sync、全量 ctest、sanitizer 通过。
