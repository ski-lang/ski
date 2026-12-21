# Matrix line 类型化计划

状态：**已实现（B0–B5，见 §9）**。

目标：让 `Matrix` / `ComplexMatrix` 的下标链返回静态确定的 line view，而不是
`Matrix.at: any`。

核心规则：

- `Matrix` 的下标永远返回 view（`MatrixLine`）；
- line 再索引得到的是 1×1 结果，因此静态类型就是 `number` / `Complex`；
- 一个 shape 为 `[1, 1]` 的 line 作为右值赋给 number/Complex 目标时也会解包；
- 未标注的 `let x = ...` 按右值推导：`m[i]` 是 line，`m[i][j]` 是 number。

## 1. 背景

当前 `Matrix.at(self, i): any`，运行时结果取决于隐藏字段 `_slice_axis`：

| `_slice_axis` | `at(i)` 实际返回 |
|---|---|
| `0`（完整矩阵） | row view `Matrix [1, cols]` |
| `1`（切片后） | column view `Matrix [rows, 1]` |
| `-1`（row view） | `number` 标量 |
| `2` | 报 `matrix slice has no remaining dimension` |

返回类型与运行时轴状态相关，静态系统无法表达，因此只能是 `any`。

## 2. 设计

### 2.1 一个 line 类型

```ski
struct MatrixLine {
  _t: tensor;   // shape [1, n] 或 [n, 1]，共享 storage view
}

struct ComplexMatrixLine {
  _t: tensor;   // complex64 / complex128
}
```

- `MatrixLine` 保留二维 shape：行是 `[1, n]`，列是 `[n, 1]`；
- 不引入 `MatrixRow` / `MatrixColumn` / `MatrixSlice`；
- `Matrix` 继续持有 `_slice_axis`（`0` / `1` / `2`），删除 `-1`（row view）
  状态；
- line 是**内部 view 类型**：为类型检查和协议而导出，但不是日常 API；
  对外出口是 `item()` / `to_vector()` / `to_matrix()`。

### 2.2 为什么需要类型

shape 是运行时元数据。如果 `at` 仍返回 `Matrix`，同一个方法在完整矩阵上要返回
line、在 line 上要返回下一层，返回类型只能又是 `any`。单独记录行/列标志位或
检测方法只能帮助运行时分支，类型检查器看不到，因此无法消除 `any`。

### 2.3 为什么 line 不是 `Vector`

`Vector` 是 rank-1 `[n]`。如果 `m[i]` 直接返回 `Vector`，会丢失
`[1, n]` / `[n, 1]` 的二维 shape，也改变 `Indexable[int, Matrix]` 的既有决定。
`MatrixLine` 保留 orientation，只有显式转换才变成 `Vector`。

## 3. 下标状态机

```text
m: Matrix
m[i]              -> MatrixLine          // 行 [1, cols]
m[a:b]            -> Matrix            // 切片，_slice_axis = 1
m[a:b][j]         -> MatrixLine          // 列 [rows, 1]
m[a:b][c:d]       -> Matrix            // _slice_axis = 2
m[a:b][c:d][e]    -> 运行时错误          // no remaining dimension

line: MatrixLine
line[k]           -> number             // 索引结果必为 1×1，直接解包
line[a:b]         -> MatrixLine          // 沿长轴切片
line.item()       -> number             // 要求恰好一个元素
line.to_vector()  -> Vector
line.to_matrix()  -> Matrix
```

- `line[k]` 的静态类型是 `number`：对 line 的任何合法整数索引都只得到 1×1
  结果，没有继续索引的余地；
- 越界报 `tensor.index`；

链式下标的等价式（必须写进用户文档）：

```text
m[a:b][j][i]  ==  m[a + i][j]      0 <= i < b-a, 0 <= j < cols
m[i][a:b][k]  ==  m[i][a + k]      0 <= k < b-a
```

- `m[a:b][j]` 是列 line view，shape `[b-a, 1]`；对它取 `[i]` 就是取该列第
  `i` 个元素；
- 注意 `m[a:b][j][i]` **不是** `m[a:b][i][j]`；
- `m[a:b][c:d][e]` 在两条切片轴都消费后继续下标，运行时错误
  （`matrix slice has no remaining dimension`）；
- `m[i][j][k]` 中 `m[i][j]` 已是 `number`，继续下标是静态错误；
- 一个运行时 shape 为 `[1, 1]` 的 line（例如单列矩阵的 `m[i]`）本身仍是
  `MatrixLine`；只有赋给 `number` / `Complex` 目标时才按 shape 解包；
- 复数类型相同，`line[k]` / `item()` 返回 `Complex`。

## 4. 方法面

### `MatrixLine`

```text
length / shape / strides / is_contiguous / to_tensor
at(k)              -> number
set_at(k, value)   -> MatrixLine
get(k)             -> number
item()             -> number
slice(a, b)        -> MatrixLine
to_vector()        -> Vector
to_matrix()        -> Matrix
contiguous()       -> MatrixLine
equal(other) / all_close(other) -> bool
```

- `get(k)` / `at(k)` 读元素；`item()` 只在 numel == 1 时返回值；
- `at` / `set_at` 是协议方法；`set_at` 接受 `number` 或 `[1,1]` line；
- 长轴由 shape 决定：`shape[0] == 1` 时沿维度 1 切片，否则沿维度 0；
- 算术方法返回 `MatrixLine`（逐元素），不自动降成 number。

### `Matrix`

```text
m.at(i)            -> MatrixLine        // 原 any
m.set_at(i, value) -> Matrix            // value: MatrixLine / Vector / Matrix
```

其余方法保持不变。

### `ComplexMatrixLine`

镜像，元素使用 `std.complex.Complex`：

```text
at(k) -> Complex
get(k) / item() -> Complex
set_at(k, z) -> ComplexMatrixLine
to_vector() -> ComplexVector
to_matrix() -> ComplexMatrix
```

## 5. 协议

```text
Matrix:                Indexable[int, MatrixLine]
                       MutableIndexable[Matrix, int, any]
MatrixLine:            Indexable[int, number]
                       MutableIndexable[MatrixLine, int, number]

ComplexMatrix:         Indexable[int, ComplexMatrixLine]
                       MutableIndexable[ComplexMatrix, int, any]
ComplexMatrixLine:     Indexable[int, Complex]
                       MutableIndexable[ComplexMatrixLine, int, Complex]
```

## 6. 赋值与解包

| 目标类型 | 右值 `MatrixLine` |
|---|---|
| `number` | numel == 1 → 标量；否则运行时 shape 错误 |
| `Complex` | 同上，取复数 |
| `Vector` / `ComplexVector` | `[1, n]` / `[n, 1]` → squeeze 为 rank-1 view |
| `Matrix` / `ComplexMatrix` | 保持 view |
| 未标注 `let x = ...` | 按右值推导 |

推导示例：

```ski
let row = m[i];        // MatrixLine
let s = row[j];        // number（line 索引必为 1×1）
let point = m[i];      // 若 m 只有一列，运行时是 [1,1] line
let p: number = point; // 目标类型为 number 时按 shape 解包
let p2 = point.item(); // 显式解包
```

## 7. 写回路径

必须保持并可扩展：

```text
m[i] = row
m[i][j] = value
m[a:b] = block
m[a:b][j] = vec
m[a:b][j][i] = value
m[i][a:b] = vec
```

需要：

- `resolve_lvalue` 对 `'G'` 的命名类型使用 `at` / `set_at` 签名，而不是退化
  为 `any`；
- `assign_chain_in_place` 每层调用正确的 `set_at`：`MatrixLine.set_at`
  返回更新后的 line，`Matrix.set_at` 把 line 写回矩阵；
- 最后一层是切片时，通过基址的 `set_slice_range` 写回；
- COW 别名隔离与保存值校验保持通过。

## 8. 兼容与迁移

### 隐式转换

在 `coerce_store_value` 增加：

| 源 | 目标 | 规则 |
|---|---|---|
| `MatrixLine` | `Matrix` | 直接取底层 view |
| `MatrixLine` | `Vector` | `[1, n]` / `[n, 1]` 时 squeeze |
| `MatrixLine` | `number` | numel == 1 时取值 |
| `ComplexMatrixLine` | `ComplexMatrix` / `ComplexVector` / `Complex` | 同上 |

### 破坏性变化

- 未标注的 `let row = m[i]` 现在是 `MatrixLine`；
- `m[i][j]` 仍是 `number`，但静态来源从 `any` 变成了 `MatrixLine.at` 的精确返回；
- `m[i].get(0, j)` 需要改成 `m[i].get(j)`；
- 需要更新 `std.linalg`、`std.nn`、`std.grad` 中的类型名判断：
  `_update_values`、`state_dict_tensors`、`grad._to_tensor`；
- 测试和文档中的 Matrix 用法需要迁移。

## 9. 阶段

### B0：契约（当前）

- 冻结类型、状态机、协议、写回、解包规则；
- 确认未标注赋值按右值推导（`m[i]` 为 view，`m[i][j]` 为 number）。

验收：文档规则完整。

### B1：新增 `MatrixLine`（不改变现有下标，已完成）

- 添加 `MatrixLine` 和内部构造；
- 实现最小核心方法；
- 旧 `m[i]` 行为不变。

验收：新 API 单元测试通过，现有测试零回归。

B1 验收记录：

- `MatrixLine`（`_t: tensor`）与 `Matrix.line(i)` 已加入 `std.linalg`；
- 方法：`length` / `shape` / `strides` / `is_contiguous` / `to_tensor` /
  `get` / `at` / `set_at` / `item` / `slice` / `to_vector` / `to_matrix` /
  `contiguous` / `equal` / `all_close`；
- 旧 `m[i]` 行为未变；`tests/ski/linalg.ski` 增加 line view 用例。

### B2：转换、协议与写回（已完成）

- `coerce_store_value` 解包规则；
- 协议实现；
- `resolve_lvalue` 使用 line 类型；
- 通过新 API 验证写回。

验收：协议泛型、COW/别名、AST / VM / JIT。

B2 验收记录：

- `coerce_store_value` 支持 `MatrixLine -> Matrix`（view）、
  `MatrixLine -> Vector`（squeeze）、`MatrixLine -> number/float`
  （要求一个元素）；
- `scalar_implicit_conversion` 同步允许上述静态转换；
- `resolve_lvalue` 对命名类型的下标使用 `at` 的返回类型；
- `MatrixLine` 满足 `Indexable[int, number]` /
  `MutableIndexable[MatrixLine, int, number]`；
- `line[k] = v` 写回通过，且不修改来源矩阵（COW）。

### B3：切换 Matrix 下标（破坏性，已完成）

- `Matrix.at(i)` → `MatrixLine`；
- 删除 `_slice_axis == -1`；
- 迁移 `std.linalg` / `std.nn` / `std.grad` / 测试 / 文档。

验收：全部语义测试通过；`m[i]` 静态类型为 `MatrixLine`。

B3 验收记录：

- `Matrix.at(i)` 对轴 0 和轴 1 都返回 `MatrixLine`；`MatrixLine.at(k)`
  返回 `number`；
- 删除 `_slice_axis == -1`（row view）状态；`Matrix.length` 恢复为行数；
- `MatrixLine` 增加 `slice_range` / `set_slice_range`，支持
  `m[i][a:b] = v`；
- `_matrix_slice_values` 接受 `MatrixLine`；
- 迁移 `std.linalg`、`std.grad`、`std.nn` 相关测试与文档；
- `Indexable[int, Matrix]` 改为 `Indexable[int, MatrixLine]`，`MatrixLine`
  实现 `Indexable[int, number]`；
- `linalg` 62、`generic_protocols` 12、`grad` 41、`nn` 33、
  `ml_conformance` 6、`std_ops` 11、`tensor` 51 用例通过；
  `ski_tests` 与 `ski_vm_tests` 全量通过。

### B4：ComplexMatrix 镜像（已完成）

- 添加 `ComplexMatrixLine`；
- 切换下标、协议、写回；
- 实/复容器显式转换规则不变。

验收：复数测试与实数对称。

B4 验收记录：

- `ComplexMatrixLine` 已加入 `std.linalg`，`ComplexMatrix.at(i)` 与
  `ComplexMatrix.line(i)` 返回它；删除 `_slice_axis == -1`；
- `ComplexMatrixLine.at(k)` / `item()` 返回 `Complex`；
  `to_vector()` 返回 `ComplexVector`，`to_matrix()` 返回 `ComplexMatrix`；
- `coerce_store_value` 支持 `ComplexMatrixLine -> ComplexMatrix`、
  `-> ComplexVector`、`-> Complex`（要求一个元素）；
- `scalar_implicit_conversion` 同步允许这些静态转换；
- `_complex_values_tensor` 接受 `ComplexMatrixLine`；
- `linalg.ski` 的复数下标/转换/写回测试通过（62 个用例）。

### B5：清理与收尾（已完成）

- 删除不再需要的 `any` 抑制逻辑；
- 文档：`docs/wrapper-indexing.md`、`SYNTAX.md`、`docs/stdlib.md`、
  `docs/complex-wrapper-plan.md`；
- 性能：line 创建 O(1)，无 tensor 复制；
- 全量验证。

B5 验收记录：

- 文档已同步：`docs/wrapper-indexing.md`、`SYNTAX.md`、`docs/stdlib.md`、
  `docs/complex-wrapper-plan.md`；`docs/p6-wrapper-indexing-plan.md` 标记为
  历史记录；
- 仍保留 `any -> Vector / ComplexVector / Complex` 的警告抑制：`B_slice`
  的静态返回类型仍是 `any`，目标驱动转换依赖它；`MatrixLine` 已消除下标路径
  的 `any`；
- `MatrixLine` / `ComplexMatrixLine` 只包装已有 tensor view，创建是 O(1)，
  不复制数据；
- 验证：`linalg` 62、`generic_protocols` 12、`grad` 41、`nn` 33、
  `ml_conformance` 6、`std_ops` 11、`tensor` 51、`complex` 5 用例通过；
  AST / VM / JIT 一致；`ski_tests` / `ski_vm_tests`、ASan、全量 ctest、
  docs sync 通过。

## 10. 测试矩阵

| 维度 | 用例 |
|---|---|
| 类型 | `m[i]` / `m[i][j]` / `m[a:b][j]` / `m[a:b][c:d]` / `m[i][a:b]`；line 索引为 number |
| 解包 | number / Complex / Vector / Matrix 目标；未标注 `m[i]` 保持 view、`m[i][j]` 为 number |
| 错误 | `m[a:b][c:d][e]`、`m[i][j][k]`、非 1×1 解包成 number、line 索引越界 |
| 写回 | 变量、字段、列表下标、ref target；`m[a:b][j][i] = v` 等价于 `m[a+i][j] = v` |
| 别名 | 绑定 line 后写不修改来源；共享 storage |
| 协议 | `Indexable[int, MatrixLine]` 泛型调用 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、TSan、docs sync |

## 11. 风险与对策

| 风险 | 对策 |
|---|---|
| 标量代码变啰嗦 | 文档提供 `item()` 与目标类型解包两种写法；评估是否给 line 加算术 |
| 破坏性变化 | B1/B2 先并行提供新 API，B3 再切换 |
| 协议自引用 | `Indexable[int, MatrixLine]` 用显式签名，避免 `any` 返回 |
| `_slice_axis` 状态迁移 | 只删除 `-1`，保留 0/1/2 的运行时越界检查 |
| `resolve_lvalue` 退化 | B2 先补类型解析，再切换 |
| 性能 | line 只包装已有 tensor，不复制 |
| 文档漂移 | 每阶段同步 `docs/wrapper-indexing.md` 与 `SYNTAX.md` |

## 12. 验收标准

- `m[i]`、`m[a:b][j]` 的静态类型是 `MatrixLine`；
- `m[i][j]`、`m[a:b][j][i]` 的静态类型是 `number`；
- `Matrix.at: any` 被删除；
- 1×1 line 作为右值时，只有 number/Complex 目标或 `item()` 解包；
- 未标注 `let x = m[i]` 保持 view，`let x = m[i][j]` 推导为 number；
- 现有下标、切片、写回、COW、协议行为不回归；
- 复数镜像一致；
- AST / VM / JIT、ASan/UBSan、TSan、全量 ctest、docs sync 通过。

## 13. 工作量估算

- B0：0.5 天
- B1：1–2 天
- B2：1–2 天
- B3：2–3 天
- B4：1–2 天
- B5：1 天

总计约 1 周。
