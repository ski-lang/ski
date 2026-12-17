# 复数 tensor / Vector / Matrix 重构计划

目标：让 `ComplexVector` / `ComplexMatrix` 与实数 `Vector` / `Matrix` 具有一致的
下标、切片 view、左值写回、协议和标量运算语义；底层从“实部 + 虚部两个实数
wrapper”迁移到单个 complex tensor，避免同一套索引/view 规则维护两份存储。

## 1. 现状基线

已完成：

- `Complex` 与实数的目标驱动隐式转换：目标类型为 `Complex` 时，
  `number -> Complex(re, 0.0)`；
- 复数标量与复容器的算术：`+`、`-`、`*`、`/` 的右标量形式，以及
  `2.0 * z`、`2.0 + z`、`2.0 - z`、`2.0 / z` 和对应的容器形式；
- `ComplexVector.new(re, im = null)` / `ComplexMatrix.new(re, im = null)`：
  只给一侧时另一侧补同 shape/dtype 的零值；
- 明确禁止实 `Vector` / `Matrix` 与 `ComplexVector` / `ComplexMatrix`
  之间的隐式混合转换。

未完成：

- ~~`ComplexVector` / `ComplexMatrix` 内部仍是 `_re` / `_im` 两个实数 wrapper~~（C2 已完成迁移到 `_t` complex tensor）；
- 没有下标协议（`Indexable` / `MutableIndexable`）、切片 view、切片赋值、
  row/column view、形状变换、原地操作和 `shape` / `strides` 等接口；
- `real()` / `imag()` 每次返回 dense 副本，`to_tensors()` 与单 complex tensor
  的关系尚未定义。

## 2. C0：冻结契约（本阶段）

本节的决定作为后续 C1–C5 的验收依据。

### 2.1 表示与 dtype

复数 wrapper 使用单个 complex tensor：

```ski
struct ComplexVector {
  _t: tensor;          // complex64 / complex128, rank 1
}

struct ComplexMatrix {
  _t: tensor;          // complex64 / complex128, rank 2
  _slice_axis: int = 0;
}
```

dtype 映射：

| 实部/虚部 dtype | 复数存储 |
|---|---|
| `f32` | `complex64` |
| `f64` | `complex128` |
| 其他实数 dtype（`i8`…`i64`、`f16`、`bf16`） | 先 `astype` 到 `f64`，再得到 `complex128` |

理由：complex 没有整数 dtype；旧封装允许任意“两侧相同”的实数 dtype，但整数
复数运算会被截断。统一提升到 `f64` 既保持旧调用可用，又给出正确的复数算术。

- `ComplexVector.new(re, im)` / `ComplexMatrix.new(re, im)` 中 `re` / `im`
  的 dtype 必须一致（不一致报 `tensor.dtype_mismatch`），映射后得到同一种
  complex dtype；
- `_slice_axis` 与 `Matrix` 完全同义：
  - `0`：完整矩阵，下一次下标作用第 0 轴；
  - `1`：做过一次下标切片，下一次下标作用第 1 轴；
  - `-1`：row view，元素下标取标量；
  - `2`：两轴都已消费，继续下标报错。

### 2.2 构造与转换 API

保留：

```text
ComplexVector.new(re: Vector?, im: Vector? = null) -> ComplexVector
ComplexMatrix.new(re: Matrix?, im: Matrix? = null) -> ComplexMatrix
linalg.complex_vector(real_values, imag_values[, dtype])
linalg.complex_matrix(real_rows, imag_rows[, dtype])
linalg.complex_zeros(rows, cols[, dtype])
linalg.complex_identity(n[, dtype])
```

新增（包级函数，因为 `impl` 方法不能按参数类型重载）：

```text
linalg.complex_vector_from_tensor(t: tensor) -> ComplexVector
linalg.complex_matrix_from_tensor(t: tensor) -> ComplexMatrix
```

- 输入必须是 rank 1 / rank 2 的 complex tensor，rank 不符报 `tensor.rank`，
  非 complex dtype 报 `tensor.dtype_mismatch`；
- 不提供单参数 `ComplexVector.new(t)` 的重载；`new` 的单参数形式仍表示
  “实部，虚部补零”。

显式交叉转换：

```text
ComplexVector.new(v) / ComplexMatrix.new(m)   // 实数 -> 复数，虚部为 0
cv.real() / cv.imag()                         // 复数 -> 实数分量
```

实 `Vector` / `Matrix` 与 `ComplexVector` / `ComplexMatrix` 之间**没有隐式转换**。

### 2.3 分量与 tensor 导出

```text
cv.to_tensor()  -> tensor    // 底层 complex tensor
cv.to_tensors() -> [Vector, Vector]  // 兼容接口，等价 [cv.real(), cv.imag()]
cv.real() / cv.imag() -> Vector
cm.to_tensor() / to_tensors() / real() / imag()
```

- `real()` / `imag()` 返回**值副本**（dense，同 shape）：`complex64` 返回
  `f32`，`complex128` 返回 `f64`；写入返回值不会写回复数容器；
- `to_tensors()` 是兼容便利接口，返回两个副本；新代码优先使用
  `to_tensor()` / `real()` / `imag()`；
- `contiguous()` 返回底层 tensor 连续的 wrapper。

### 2.4 下标协议与 view 规则

`ComplexVector`：

- 实现 `Indexable[int, Complex]` 与 `MutableIndexable[ComplexVector, int, Complex]`；
- `at(i)` 返回 `Complex`，越界报 `tensor.index`（`complex vector index out of range`）；
- `set_at(i, z)` 返回更新后的 `ComplexVector`；
- `length()` 返回长度，保留 `len()`；
- 支持 `cv[i]`、`cv[i] = z`、`cv[a:b]`、`cv[a:b] = w`。

`ComplexMatrix`：

- 实现 `Indexable[int, ComplexMatrix]` 与
  `MutableIndexable[ComplexMatrix, int, any]`；
- `length()` 返回行数；row view 的 `length()` 返回列数；
- `cm[i]` 返回 row view（`ComplexMatrix`，shape `[1, cols]`，`_slice_axis = -1`）；
- row view 的元素下标 `cm[i][j]` 返回 `Complex` 标量；
- `cm[a:b]` 返回第 0 轴切片 view（`_slice_axis = 1`）；
- `cm[a:b][j]` 返回第 j 列 view（`ComplexMatrix`，shape `[rows, 1]`，
  `_slice_axis = 2`）；
- `cm[1:3][1:4]` 得到子矩阵块 view；
- 两轴消费完后继续整数下标或切片报
  `matrix slice has no remaining dimension`；
- `to_vector()` 把 shape `[1, n]` / `[n, 1]` 的退化 view 转为
  `ComplexVector`（共享底层 view）；非退化报 `tensor.shape`；
- 目标类型为 `ComplexVector` 时（声明、赋值、参数、字段、切片赋值），退化
  `ComplexMatrix` view 自动转成 `ComplexVector`；未标注目标时保持
  `ComplexMatrix`；
- 切片赋值与实数一致：`cm[a:b] = block`、`cm[a:b][c:d] = block`、
  `cm[a:b][j] = cv`；退化 `[1, n]` / `[n, 1]` 目标接受 `ComplexVector`。

`at` 的运行时返回类型是多态的（row view 的元素下标返回 `Complex`，列下标返回
`ComplexMatrix`），因此 `at` 声明为 `any`；协议匹配把 `any` 视为满足协议声明的
返回类型（与 `Matrix` 现有规则一致）。

### 2.5 运算符表

`Complex`：

| 表达式 | 规则 |
|---|---|
| `z + w`、`z - w`、`z * w`、`z / w` | 复数运算 |
| `z + 2.0`、`z * 2.0`、`z / 2.0` | 实数隐式转 `Complex(re, 0)` |
| `2.0 + z`、`2.0 * z` | 交换律重写 |
| `2.0 - z`、`2.0 / z` | 通过 `op_rsub` / `op_rdiv` |
| `-z` | 一元负号 |
| `z == w` | 分量精确相等 |

`ComplexVector` / `ComplexMatrix`：

| 表达式 | 规则 |
|---|---|
| `a + b`、`a - b`（同类型） | 逐元素，要求 shape/dtype 一致 |
| `a + s`、`a - s`、`s + a`、`s - a` | `s` 为 `Complex` 或实 `number` |
| `a * s`、`s * a`、`a / s`、`s / a` | 标量按 `Complex` 处理，逐元素复数乘/除 |
| `a * b`（两个容器） | 不支持；逐元素乘法用 `hadamard` |
| `-a` | 逐元素取负 |
| `cv.dot(w)` | Hermitian 内积，返回 `Complex` |
| `cm.matmul(n)` / `linalg.complex_matmul` | 复数矩阵乘 |
| `a + rv`、`a / rv`（右侧实容器） | 报类型错误，不做隐式转换 |

“以右侧类型为准”：`z / cv` 走 `ComplexVector.op_rdiv`；`z / rv` 报
`expected Complex, got Vector`。

### 2.6 错误 kind 与消息

| 场景 | kind / 消息 |
|---|---|
| 复数向量下标越界 | `tensor.index` + `complex vector index out of range` |
| 复数矩阵行越界 | `tensor.index` + `complex matrix row index out of range` |
| 复数矩阵列越界 | `tensor.index` + `complex matrix column index out of range` |
| 两轴消费完 | `tensor.index` + `matrix slice has no remaining dimension` |
| 实/虚部 shape 不一致 | `tensor.shape_mismatch` + `complex vector real and imaginary lengths differ` / `complex matrix real and imaginary shapes differ` |
| 实/虚部 dtype 不一致 | `tensor.dtype_mismatch` + `complex vector real and imaginary dtypes differ` / `complex matrix real and imaginary dtypes differ` |
| 切片值 shape 不匹配 | `tensor.shape_mismatch` + `set_slice values shape must match the slice` |
| 通过 `tensor.get` / `set` 访问 complex 标量 | `tensor.unsupported_dtype`（wrapper 内部使用 `get_pair` / `set_pair`） |
| 实/复容器混用 | 类型错误：`expected ComplexVector, got Vector` 等 |
| 非 1 维 Matrix 调 `to_vector()` | `tensor.shape` + `matrix must have shape [1, n] or [n, 1] to convert to Vector` |

### 2.7 后端范围

- `complex_solve` / `complex_solve_vector` / `complex_inverse` /
  `complex_det` / `complex_eig` / `complex_eigvals` 继续要求插件注册对应
  op，没有插件报 `linalg.unsupported`；本次重构不新增复数高级分解的 CPU
  fallback；
- `ComplexMatrix.matmul` 可以用 complex tensor matmul，或按实部/虚部组合四次
  实数 matmul；结果语义不变，属于实现细节；
- AST / VM / JIT 必须输出一致。

## 3. 后续阶段

> 进展：C1–C5 已完成（见本节末尾的验收记录）。

### C1：tensor core 的 complex dtype 支持

- 元素访问：`get_pair` / `set_pair`；明确 `get` / `set` 对 complex 报
  `tensor.unsupported_dtype`；
- view 与存储：`slice` / `slice_multi` / `reshape` / `squeeze` / `unsqueeze` /
  `transpose` / `contiguous` 在 complex dtype 上可用；
- 批量写入：`set_slice` / `set_many` / `set_many_at` / `set_slice_assign`
  的 complex 版本（或明确只支持 `set_pair` 并据此实现 wrapper 写回）；
- 运算：`add` / `sub` / `mul` / `div` / `scale` / `neg` / `conj`、`equal` /
  `all_close`；
- 归约 / norm / dot / matmul 需要的最小 complex kernel 集；
- 精度规则：`complex64` 全程按 f32 分量计算，不静默提升到 f64。

验收：独立 tensor 测试覆盖上述操作、view/COW、别名和越界。

C1 验收记录：

- tensor core 已支持 complex 的视图操作（`slice` / `reshape` / `squeeze` /
  `unsqueeze` / `transpose` / `contiguous`）、算术（`add` / `sub` / `mul` /
  `div` / `scale` / `neg` / `conj`）、`matmul`、`equal` / `all_close` 及
  `_assign` 原地变体；
- `set_slice` / `set_slice_assign` / `set_many` / `set_many_at` 对 complex 目标
  接受 complex tensor 或数字/`Complex` list；实数目标仍拒绝 complex 值；
- `tests/ski/tensor.ski` 增加 complex 视图、算术、批量写入、COW 与原地更新
  用例；AST / VM / JIT 与 ASan 通过。

### C2：迁移 wrapper 存储（已完成）

- `_re/_im` 改为 `_t`；
- `new(re, im)` 通过 `from_parts` 构造；单侧参数补零；
- `real()` / `imag()` / `to_tensors()` / `to_tensor()` 按 2.3 实现；
- 更新所有包内 `._re` / `._im` 访问、构造器和插件边界转换；
- 保留旧构造签名与 `to_tensors()` 兼容。

C2 验收记录：

- `ComplexVector` 字段为 `_t: tensor`，`ComplexMatrix` 为
  `_t: tensor` + `_slice_axis`；
- `new(re, im = null)` 通过 `from_parts` 构造，单侧缺省补零；`f32` 保持
  `complex64`，其他实数 dtype 提升到 `complex128`；
- `real()` / `imag()` / `to_tensors()` / `to_tensor()` 按契约实现；
- 全部包内实现已改为 complex tensor 运算（`add` / `sub` / `mul` / `div` /
  `matmul` / `conj` / `transpose` 等），不再访问 `_re` / `_im`；
- `linalg.ski`、`complex.ski`、`ml_conformance.ski`、`nn.ski` 在 AST / VM /
  JIT 下通过。

### C3：对齐 wrapper API（已完成）

- `ComplexVector`：`length`、`at` / `set_at`、`slice_range` /
  `set_slice_range`、`shape` / `strides` / `is_contiguous`、
  `set_in_place` / `add_in_place` / `sub_in_place` / `scale_in_place`、
  `to_column_matrix` / `to_row_matrix`、协议实现；
- `ComplexMatrix`：`length`、`at` / `set_at`、row/column view、
  `slice_range` / `set_slice_range` / `slice` / `slice_multi`、`squeeze` /
  `unsqueeze` / `reshape`、`shape` / `strides` / `is_contiguous`、
  `set_many`、`to_vector`、原地操作、协议实现；
- 尽量抽取实数 wrapper 的切片/写回公共逻辑，避免复数版本产生第二套行为。

C3 验收记录：

- `ComplexVector` 增加 `shape` / `strides` / `is_contiguous`、
  `set_in_place` / `add_in_place` / `sub_in_place` / `scale_in_place`、
  `to_column_matrix` / `to_row_matrix`；
- `ComplexMatrix` 增加 `_slice_axis` 语义：`at` / `set_at`、row/column view、
  `slice` / `slice_range` / `set_slice_range` / `slice_multi`、`squeeze` /
  `unsqueeze` / `reshape`、`shape` / `strides` / `is_contiguous`、
  `to_vector`、原地更新方法；
- `coerce_store_value` 增加 `ComplexMatrix` 退化 view 到
  `ComplexVector` 的目标驱动转换；
- `linalg.ski` 与 `generic_protocols.ski` 覆盖下标读写、切片赋值、行列 view、
  `to_vector`、协议泛型（`Indexable[int, Complex]` /
  `Indexable[int, ComplexMatrix]` / `MutableIndexable`）与别名隔离；
  AST / VM / JIT 通过。

### C4：类型检查与运算符统一（已完成）

- 统一“左实/复标量 + 右复容器”的重写规则；
- 保持实/复容器无隐式转换；
- 更新 `Indexable` / `MutableIndexable` 泛型约束；
- 补充协议泛型测试。

C4 验收记录：

- 左标量/右复数族的 `+`、`-`、`*`、`/` 重写统一到
  `Checker::rewrite_scalar_left_operator`：`+` / `*` 用 `op_add` / `op_mul`，
  `-` 用 `op_rsub`，`/` 用 `op_rdiv`；
- 规则覆盖左操作数为实 `number` 或 `Complex`，右操作数为 `Complex` /
  `ComplexVector` / `ComplexMatrix` 的情况（如 `z + cv`、`z * cm`、
  `2.0 / z`、`z / cv`）；
- 实/复容器之间仍无隐式转换；
- 协议泛型测试覆盖 `Indexable[int, Complex]`、`Indexable[int, ComplexMatrix]`
  与 `MutableIndexable`。

### C5：测试、文档与迁移收尾（已完成）

- tensor / linalg / 运算符矩阵测试；
- AST / VM / JIT、ASan/UBSan、TSan、全量 ctest、docs sync；
- 性能验证：`cm[i]`、`cm[a:b]` 为 O(1) view，不复制整个矩阵；
- 更新 `docs/stdlib.md`、`SYNTAX.md`、`docs/wrapper-indexing.md`、
  `docs/linalg-plan.md` 的复数说明。

C5 验收记录：

- 测试覆盖：
  - `tests/ski/tensor.ski`：complex 视图、算术、批量写入、COW、原地更新；
  - `tests/ski/linalg.ski`：复数下标/切片/切片赋值/行列 view/`to_vector`/
    目标驱动转换/别名隔离/标量与容器运算；
  - `tests/ski/generic_protocols.ski`：`Indexable[int, Complex]`、
    `Indexable[int, ComplexMatrix]`、`MutableIndexable`；
  - `tests/cases/typecheck.py` 与 `tests/cases/runtime.py`：实/复容器混用
    必须显式转换；
- 性能（RelWithDebInfo，2000 行矩阵，200000 次访问）：

  | 操作 | cols=16 | cols=512 |
  |---|---:|---:|
  | `cm[i]` row view | 1.58 s | 1.55 s |
  | `cm[0:1]` slice view | 1.72 s | 1.69 s |

  与列数基本无关，说明下标/切片只创建 O(1) view，不复制整个矩阵；
- 后端与工具：AST / VM / JIT 定向测试一致；ASan/UBSan 定向测试通过；
  TSan 套件通过；全量 `ctest` 通过；docs sync 通过。

## 4. 测试矩阵

| 维度 | 用例 |
|---|---|
| 构造 | `new(re)`、`new(null, im)`、`new(re, im)`、`from_tensor`、dtype 映射、shape/dtype 错误 |
| 下标读 | `cv[i]`、`cm[i]`、`cm[i][j]`、`cm[a:b][j]`、越界、维度用完 |
| 下标写 | `cv[i] = z`、`cm[i][j] = z`、`cm[i] = cv`、`cm[a:b][j] = cv`、字段 / 列表 / ref 基址 |
| 切片 | `cv[a:b]`、`cm[a:b]`、`cm[a:b][c:d]`、边界归一化、step 非 1 拒绝 |
| 切片赋值 | `cv[a:b] = w`、`cm[a:b] = block`、退化 view 接受 `ComplexVector`、shape 不匹配 |
| 转换 | `cm.to_vector()`、`let v: ComplexVector = cm[0:2]`、未标注目标保持 `ComplexMatrix` |
| 别名 / COW | 绑定 view 后写不修改来源；两侧共享 storage 的分离 |
| 运算符 | 标量/容器组合表、左标量、右标量、反向 `-` / `/`、不支持组合的报错 |
| 协议 | `Indexable[int, Complex]`、`Indexable[int, ComplexMatrix]` 泛型调用 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、TSan |

## 5. 验收标准

- `ComplexMatrix` / `ComplexVector` 的索引、slice view、写回、COW 和协议行为与
  实数 wrapper 同规则；
- complex tensor 的核心操作有独立测试；
- 实数容器与复数容器之间没有隐式转换；
- `number` / `Complex` 标量与复容器运算表完整、错误路径清晰；
- AST / VM / JIT、ASan/UBSan、TSan、docs sync 全部通过。
