# Matrix view 类型化计划（方案 B）

目标：给 `Matrix` / `ComplexMatrix` 的下标链引入静态 view 类型，使
`m[i]`、`m[i][j]`、`m[a:b][j]` 的结果类型在编译期确定，不再依赖
`Matrix.at` 返回 `any`。

## 1. 背景

当前 `Matrix.at(self, i): any`，运行时结果取决于隐藏字段 `_slice_axis`：

| `_slice_axis` | `at(i)` 实际返回 |
|---|---|
| `0`（完整矩阵） | row view `Matrix [1, cols]` |
| `1`（切片后） | column view `Matrix [rows, 1]` |
| `-1`（row view） | `number` 标量 |
| `2` | 报 `matrix slice has no remaining dimension` |

返回类型与运行时的轴状态相关，静态系统无法表达，因此只能是 `any`，并在
赋值给 `Vector` / `ComplexVector` / `Complex` 时抑制误报。

方案 B 用**不同的结构体类型**表示不同的轴状态，把状态放进类型而不是字段。

## 2. 为什么不用泛型 phantom 类型

`MatrixView[Axis0]` 这类方案需要：

- `impl MatrixView[Axis0]` 特化；
- 或按类型参数分派的泛型方法。

当前语言明确不支持泛型方法和 `impl Box[int]` 特化（见 `SYNTAX.md` 泛型章节），
因此只能使用独立 struct 类型。

## 3. 类型设计

实数 4 个类型：

```text
Matrix          完整 rank-2 矩阵，下一次下标作用轴 0
MatrixSlice     下标切片后的矩阵，下一次下标作用轴 1
MatrixRow       row view，形状 [1, n]
MatrixColumn    column view，形状 [n, 1]
```

复数镜像 4 个：

```text
ComplexMatrix
ComplexMatrixSlice
ComplexMatrixRow
ComplexMatrixColumn
```

字段：

```ski
struct MatrixRow {
  _t: tensor;
}

struct MatrixColumn {
  _t: tensor;
}

struct MatrixSlice {
  _t: tensor;
  /* 已消费的轴数：1 = 下一次下标取列；2 = 没有剩余维度 */
  consumed: int;
}
```

`Matrix` 不再需要 `_slice_axis`；轴状态由静态类型和 `MatrixSlice.consumed`
共同表达。`consumed == 2` 仍需要运行时检查（类型无法区分 1 与 2），但
`at` 的返回类型不再含糊。

## 4. 下标状态机

```text
m: Matrix
m[i]              -> MatrixRow
m[a:b]            -> MatrixSlice(consumed = 1)

r: MatrixRow
r[j]              -> number
r[a:b]            -> MatrixRow          // 行内列区间
r.to_vector()     -> Vector             // [n] view
r.to_matrix()     -> Matrix             // [1, n] view，轴重置

s: MatrixSlice
s[j]              -> MatrixColumn       // consumed == 1；否则运行时错误
s[a:b]            -> MatrixSlice       // consumed += 1
s.to_matrix()     -> Matrix

c: MatrixColumn
c[i]              -> 静态错误（没有 at 方法）
c.get(i)          -> number
c.to_vector()     -> Vector
c.to_matrix()     -> Matrix
```

`m[i][a:b]` 得到 `MatrixRow`；`m[a:b][c:d]` 得到 `MatrixSlice`；
`m[a:b][j]` 得到 `MatrixColumn`；`m[i][j]` 得到 `number`。

复数类型的状态机完全相同。

## 5. 方法面

### 最小核心

| 类型 | 方法 |
|---|---|
| `MatrixRow` | `length` / `shape` / `strides` / `is_contiguous` / `to_tensor` / `get(j)` / `at(j): number` / `set_at(j, number): MatrixRow` / `slice(a, b): MatrixRow` / `to_vector` / `to_matrix` / `contiguous` |
| `MatrixColumn` | `length` / `shape` / `get(i)` / `to_tensor` / `to_vector` / `to_matrix` / `contiguous` |
| `MatrixSlice` | `rows` / `cols` / `shape` / `at(j): MatrixColumn` / `set_at(j, value): MatrixSlice` / `slice(a, b): MatrixSlice` / `set_slice_range(start, stop, values): MatrixSlice` / `to_matrix` / `to_tensor` / `contiguous` |

### 兼容方法

现有代码把 `m[i]` 当 `Matrix` 用。为了减少破坏，view 类型应转发常用方法：

- 元数据：`shape` / `strides` / `is_contiguous` / `to_tensor` / `contiguous`；
- 读取：`get` / `equal` / `all_close`；
- 算术：`op_add` / `op_sub` / `op_mul` / `op_neg`（返回 `Matrix` 或 view）；
- 打印/格式化走现有 struct 字段规则。

不转发或明确不支持的：`row` / `col` / `set_row` / `set_col` / `trace` /
`norm` 等需要完整矩阵语义的方法；需要时先 `.to_matrix()`。

## 6. 协议

```text
Matrix:               Indexable[int, MatrixRow]
                      MutableIndexable[Matrix, int, any]
MatrixRow:            Indexable[int, number]
                      MutableIndexable[MatrixRow, int, number]
MatrixSlice:          Indexable[int, MatrixColumn]
                      MutableIndexable[MatrixSlice, int, any]
MatrixColumn:         不实现 at / set_at
```

复数镜像：

```text
ComplexMatrix:        Indexable[int, ComplexMatrixRow]
ComplexMatrixRow:     Indexable[int, Complex]
ComplexMatrixSlice:   Indexable[int, ComplexMatrixColumn]
ComplexMatrixColumn:  不实现 at / set_at
```

`Matrix.set_at` 的 `value` 保持 `any`，运行时接受 `MatrixRow` /
`Matrix` / `Vector`；`MatrixSlice.set_at` 接受 `MatrixColumn` / `Vector`。

## 7. 写回路径

必须保持现有语义：

```text
m[i] = row
m[i][j] = value
m[a:b] = block
m[a:b][j] = vec
```

需要：

- `resolve_lvalue` 对 `'G'` 的命名类型使用 `at` / `set_at` 签名，而不是退化
  为 `any`；
- `assign_chain_in_place` 的每一层按 view 类型调用正确的 `set_at`；
- 最后一层是切片时，通过基址的 `set_slice_range` 写回；
- COW 别名隔离与 `SKI_GRAD_CHECK` 风格的保存值校验保持通过。

## 8. 兼容与迁移

### 隐式转换

在 `coerce_store_value` 增加：

| 源 | 目标 | 规则 |
|---|---|---|
| `MatrixRow` / `MatrixColumn` / `MatrixSlice` | `Matrix` | 直接取底层 view |
| `MatrixRow` / `MatrixColumn` | `Vector` | 形状为 `[1, n]` / `[n, 1]` 时 reshape |
| `ComplexMatrixRow` / `Column` / `Slice` | `ComplexMatrix` | 同上 |
| `ComplexMatrixRow` / `Column` | `ComplexVector` | 同上 |

这样 `let row: Matrix = m[i]`、`func f(row: Matrix)`、`let v: Vector = m[i]`
继续工作。

### 破坏性变化

- 未标注的 `let row = m[i]` 现在是 `MatrixRow`，不是 `Matrix`；
- 依赖 `row.set_row(...)`、`row.transpose()` 等完整 Matrix 方法的代码需要
  `.to_matrix()`；
- 需要更新 `std.linalg`、`std.nn`、`std.grad` 中的类型名判断：
  `_update_values`、`state_dict_tensors`、`grad._to_tensor`；
- 测试和文档中的 `Matrix` 用法需要迁移。

## 9. 阶段

### B0：契约（当前）

- 冻结本文件的类型、状态机、协议、写回和兼容规则；
- 决定 view 类型的最小方法面；
- 确认不引入泛型特化。

验收：文档中的规则完整，无待定项。

### B1：新增 view 类型（不改变现有下标）

- 添加 `MatrixRow` / `MatrixColumn` / `MatrixSlice` 及构造方法：
  `m.row_view(i)`、`m.slice_view(a, b)`、`m.column_view(j)`；
- 实现最小核心方法；
- 旧 `m[i]` / `m[a:b]` 行为不变。

验收：新 API 的单元测试通过，现有测试零回归。

### B2：转换、协议与写回

- 增加 `coerce_store_value` 转换；
- view 类型实现 `Indexable` / `MutableIndexable`；
- `resolve_lvalue` 使用 view 类型；
- 通过新 API 验证 `m.row_view(i)[j] = v` 等写回。

验收：协议泛型测试、COW/别名测试、AST / VM / JIT 一致。

### B3：切换 Matrix 下标（破坏性）

- `Matrix.at(i)` → `MatrixRow`；
- `Matrix[a:b]` → `MatrixSlice`；
- 移除 `Matrix._slice_axis`；
- 迁移 `std.linalg` / `std.nn` / `std.grad` / 测试 / 文档。

验收：全部现有语义测试通过；`m[i]` 静态类型为 `MatrixRow`。

### B4：ComplexMatrix 镜像

- 添加四个 Complex view 类型；
- 切换下标、协议、写回；
- 实/复容器显式转换规则不变。

验收：复数测试与实数对称；`cm[i]` 静态类型为 `ComplexMatrixRow`。

### B5：清理与收尾

- 删除不再需要的 `any` 抑制逻辑；
- 文档：`docs/wrapper-indexing.md`、`SYNTAX.md`、`docs/stdlib.md`、
  `docs/complex-wrapper-plan.md`；
- 性能：确认 view 创建仍是 O(1)，无额外 tensor 复制；
- 全量验证。

## 10. 测试矩阵

| 维度 | 用例 |
|---|---|
| 类型 | `m[i]` / `m[i][j]` / `m[a:b]` / `m[a:b][j]` / `m[a:b][c:d]` / `m[i][a:b]` 的静态类型 |
| 错误 | `m[a:b][c:d][e]` 运行时错误；`MatrixColumn[i]` 静态错误 |
| 写回 | 变量、字段、列表下标、ref target 基址 |
| 别名 | 绑定 view 后写不修改来源；两侧共享 storage |
| 转换 | `MatrixRow -> Matrix`、`MatrixRow -> Vector`、`Complex` 镜像 |
| 协议 | `Indexable[int, MatrixRow]`、`Indexable[int, number]` 泛型调用 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、TSan、docs sync |

## 11. 风险与对策

| 风险 | 对策 |
|---|---|
| API 面膨胀 | 先做最小核心，其余按需转发 |
| 破坏性变化 | B1/B2 先并行提供新 API，B3 再切换 |
| 协议匹配 | view 类型方法签名显式，避免 `any` 返回 |
| `_slice_axis` 状态迁移 | `MatrixSlice.consumed` 保留运行时校验，类型只表达合法状态 |
| `resolve_lvalue` 退化 | 在 B2 中先补类型解析，再切换 |
| 性能 | view 只包装已有 tensor，不复制；基准验证 |
| 文档漂移 | 每阶段同步 `docs/wrapper-indexing.md` 与 `SYNTAX.md` |

## 12. 验收标准

- `m[i]`、`m[i][j]`、`m[a:b][j]` 的静态类型分别为 `MatrixRow`、
  `number`、`MatrixColumn`；
- 不再需要 `Matrix.at: any`；
- 现有下标、切片、写回、COW、协议行为不回归；
- 复数镜像与实数一致；
- AST / VM / JIT、ASan/UBSan、TSan、全量 ctest、docs sync 通过。

## 13. 工作量估算

- B0：0.5 天
- B1：2–3 天
- B2：2–3 天
- B3：3–5 天（迁移为主）
- B4：2–3 天
- B5：1–2 天

总计约 2 周，B3 的迁移是主要成本。
