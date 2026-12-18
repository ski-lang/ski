# Wrapper 下标与 Indexable 语义

本文是 P6 的规范文档，定义 `Array` / `Vector` / `Matrix` 的下标语义、协议签名、
View 规则、脱糖方式和诊断信息。实现与测试以本文为准。

复数 wrapper（`ComplexVector` / `ComplexMatrix`）的对齐计划与契约见
[`complex-wrapper-plan.md`](complex-wrapper-plan.md)；把 `Matrix` 下标链的
静态 view 类型化（`MatrixRow` / `MatrixSlice` / `MatrixColumn`）的计划见
[`matrix-view-types-plan.md`](matrix-view-types-plan.md)。本文件只定义实数
`Array` / `Vector` / `Matrix` 的语义。

## 1. 范围与非目标

范围：

- `Array` / `Vector` / `Matrix` 的整数下标读写；
- 单维下标切片 `a[i:j]` / `v[i:j]` / `m[i:j]` 返回 view；
- 可选的 `Indexable` / `MutableIndexable` 协议；
- `Matrix` 与 tensor view 接口对齐。

非目标：

- 不给 `tensor` 增加 `t[i]` 下标语法（已确认决策）；
- 不引入公开的 `View` 一等值类型；
- 不支持逗号分隔的多维切片下标 `m[i, j]`、`m[i:j, k:l]`；整数下标支持负数
  （从对应轴末尾计数），`Matrix` 通过逐维下标链 `m[i:j][k:l]` 切子矩阵；
- wrapper 下标切片只支持 step 省略或为 `1`（不支持 strides 切片）；
- 切片赋值：wrapper view（`Array` / `Vector` / `Matrix`）支持写回；内置
  `list` / `bytes` 支持切片赋值（`string` 不可变，`dict` 无切片）；
- 不改变内置容器（`list` / `dict` / `string` / `bytes`）的整数下标行为。

## 2. 降维规则

矩阵整数下标返回 `MatrixLine` view，line 再索引才得到标量：

```text
Matrix (rank 2) --m[i]--> MatrixLine [1, cols]
MatrixLine --[j]--> number
Matrix (sliced) --m[a:b][j]--> MatrixLine [rows, 1]
MatrixLine --[i]--> number
Vector (rank 1) --v[i]--> number
Array  (rank 1) --a[i]--> number
```

- `length(m)` 是行数；`MatrixLine.length()` 是元素个数（行 line 即列数）；
- 下标越界一律报错；负整数下标从对应轴末尾计数；
- 完整 `Matrix`（`_slice_axis == 0`）上 `m[i]` 取第 `i` 行，返回
  `MatrixLine`（shape `[1, cols]`）；`m[i][j]` 对该 line 取元素，返回
  `number`，因此 `m[i][j] = v` 仍可写回矩阵；`m[i][a:b]` 对行 line 按列切片；
  列访问仍可用 `m.col(j)`（显式返回 `Vector` view）；
- `Matrix` view 记录下一次下标作用的轴：对 `m` 做下标切片 `m[a:b]` 后，下一次
  整数下标或切片沿下一轴（列）作用。整数下标在 sliced Matrix view 上返回
  `MatrixLine`：`m[0:][0]` 是第 0 列 line（shape `[rows, 1]`），
  `m[1:3][0]` 是行 `1..3` 内第 0 列 line，`m[1:3][1:4]` 是子矩阵块 view；
  两条轴都消费后，继续整数下标或切片报
  `matrix slice has no remaining dimension`。显式 `m.slice(dim, start, stop)`
  返回新的完整 `Matrix` view（轴计数从 0 重新开始）；
- `Matrix` 实现 `Indexable[int, MatrixLine]`，`MatrixLine` 实现
  `Indexable[int, number]`；line 本身不是 number，只有索引才得到 number；
- 链式等价式：`m[a:b][j][i] == m[a + i][j]`，`m[i][a:b][k] == m[i][a + k]`；
  注意 `m[a:b][j][i]` 不是 `m[a:b][i][j]`。

## 3. 结果类型规则

结果类型由**来源的静态类型**决定，rank 只决定形状：

| 来源静态类型 | `x[i]` 结果 | 说明 |
|---|---|---|
| `tensor` | 不支持下标语法 | 用 `std.tensor.*` API |
| `Matrix`（完整，轴 0 行下标） | `MatrixLine` | row view，shape `[1, cols]` |
| `MatrixLine` 元素下标 | `number` | `m[i][j]` 取标量 |
| `Matrix` sliced view（轴 1 列下标） | `MatrixLine` | 列 view，shape `[rows, 1]` |
| `Vector` | `number` | rank 1 → 0 |
| `Array` | `number` | rank 1 → 0 |
| 其他类型 | 保持现有规则 | 原生容器不经过协议 |

- `m[i][j]`：第一层是 `MatrixLine`，第二层是 `number`；
  sliced view 的 `m[a:b][j]` 也是 `MatrixLine`（列方向）；
- rank 0 结果统一是标量，不是 rank-0 tensor；
- Matrix 的 view 方向由 tensor shape（`[1, n]` 或 `[n, 1]`）决定，
  `MatrixLine.to_vector()` 去掉长度为 1 的轴。

## 4. View 规则

`MatrixLine` 是唯一进入类型系统的 view 类型（作为内部 line 类型）；矩阵切片
状态仍只是索引的内部表示：

- 读路径可以复用 tensor 的共享 storage view（带 `offset` / `strides`），
  `m[i]` 的读取是 O(1)，不复制整行；
- 任何非左值用法（绑定变量、传参、返回、闭包捕获）都把索引结果**物化为
  普通 COW 值**：

```text
let row = m[0];   // row 是 MatrixLine [1, cols]
row[1] = 9;       // 修改 row 自身，不修改 m
```

- 只有左值链 `m[i][j] = v` / `m[i] = row` / `m[a:b][j] = v` 等才写回基址；
- 写回后基址更新，`m[i] = row` 等价于 `m = m.set_row(i, row)`（row 可以是
  `Vector`、`MatrixLine` 或 `[1, cols]` Matrix view）；`m[i][j]` 的写回仍作用于矩阵；
- Matrix view 的隐式 `Vector` 转换是**目标驱动**的：只有目标是 `Vector`
  （`let v: Vector = m[0:][j]`、`v = m[0:][j]`、`m[i]` 赋给 `Vector` 目标、
  `Vector` 参数/字段或 `Vector` 切片赋值）才把 shape 为 `[1, n]` / `[n, 1]`
  的 Matrix view 转成 `Vector` view；未标注目标（`let x = m[i]` /
  `let x = m[0:][j]`）保持 `Matrix` view，显式转换用 `m.to_vector()`；
- 下标切片左值也写回基址：`v[a:b] = w`、`m[a:b] = block`、
  `m[a:b][c:d] = block`、`m[a:b][j] = vector`。实现上先把 slice 读成 view、
  递归更新该 view，再通过 `set_slice_range(start, stop, step, updated)` 写回父容器；
  右值先物化，基址与别名保持 COW 隔离。

## 5. 协议定义

协议放在 `std.ops`（与运算符协议同一模块），读与写分开：

```text
proto Indexable[K any, V any] {
  func at(self, index: K): V;
  func length(self): int;
}

proto MutableIndexable[C any, K any, V any] {
  func set_at(self, index: K, value: V): C;
}
```

- 协议方法名使用 `at` / `set_at` 而不是 `get` / `set`：`Matrix` 已有
  `get(self, i, j)` / `set(self, i, j, value)`，语言方法表按名字存储、不支持
  按元数重载，`get` / `set` 无法同时满足单下标和双下标。
- 切片协议 `std.ops.Sliceable[S]` / `MutableSliceable[C, R]` 使用
  `slice_range(start: int?, stop: int?, step: int?)` /
  `set_slice_range(start: int?, stop: int?, step: int?, value)`，并要求
  `Sliceable` 实现方提供 `length()` 供边界归一化；wrapper 与用户
  类型都按此签名实现。step 为正时返回 strided view；step 为负时返回反转的
  稠密副本；切片赋值只支持 step 1。
- `Array` / `Vector` 保留现有 `get` / `set` 值方法（`set` 返回新容器），并新增
  `at` / `set_at` 作为协议实现；`Matrix` 保留 `get(i, j)` / `set(i, j, v)`，
  新增 `at(i): MatrixLine` / `set_at(i, value)`；`MatrixLine` 的
  `at(k): number` / `set_at(k, value): MatrixLine`。`Matrix` 的双下标
  `get` / `set` 继续可用。
- `set_at` 是值语义：`set_at(self, index, value) -> C`，返回更新后的容器；
  左值赋值的写回由语法层负责。
- 包装类型同时满足两个协议；只读类型只满足 `Indexable`。

三个包装类型的协议实例化：

| 类型 | `Indexable` | `MutableIndexable` | `length` |
|---|---|---|---|
| `Array` | `Indexable[int, number]` | `MutableIndexable[Array, int, number]` | 元素个数 |
| `Vector` | `Indexable[int, number]` | `MutableIndexable[Vector, int, number]` | 元素个数 |
| `Matrix` | `Indexable[int, MatrixLine]` | `MutableIndexable[Matrix, int, Vector]` | 行数 |
| `MatrixLine` | `Indexable[int, number]` | `MutableIndexable[MatrixLine, int, number]` | 元素个数 |

- `Array` / `Vector` / `Matrix` 增加 `length(self): int` 方法，保留现有 `len`；
- `bytes` / `string` 是只读内置容器，不要求实现 `MutableIndexable`；
- 内置容器继续走原生下标路径，不强制经过协议。

## 6. 下标脱糖

读：

```text
a[i]  =>  a.at(i)
```

写（基址必须是可写位置：变量、参数、字段、下标或 ref target）：

```text
a[i] = v  =>  a = a.set_at(i, v)
m[i] = v  =>  m = m.set_at(i, v)
m[i][j] = v  =>  m = m.set_at(i, m.at(i).set_at(j, v))
```

- 静态类型已知且方法存在时，实现可以优化为 `a.set_in_place(...)` /
  `m.set_in_place(i, j, v)`，语义必须与上面的脱糖公式一致；
- 中间层 `m.at(i)` 不能物化成临时值后丢弃；必须参与左值链写回；
- 非位置接收者的写下标报 `cannot assign through this expression`；
- 读下标在类型不满足 `Indexable` 时按现有错误风格报 `cannot index <type>`。

### 6.1 单维下标切片

```text
a[i:j]  =>  a 在第 0 维的 view（Array）
v[i:j]  =>  v 在第 0 维的 view（Vector）
m[i:j]  =>  m 的行范围 view（Matrix，等价 m.slice(0, i, j)）
```

- 边界按 Python 切片规则归一化：省略边界取两端，负数从尾部计数，越界截断；
  `start >= stop` 得到空切片；
- step 省略或为 `1` 时返回共享 storage 的 view；正 step 返回 strided view
  （`stride *= step`）；负 step 返回反转后的稠密副本（tensor stride 是无符号的，
  不做带符号 stride）；`step = 0` 报 `slice step cannot be zero`；
- `m[i:j]` 先切第 0 维（行）返回 `Matrix` view；下一次下标切片自动切第 1 维（列）：
  `m[1:3][1:4]` 直接得到子矩阵块 view；也支持 `let rows = m[1:3]; rows[1:4]`；
  也可显式用 `.slice(dim, start, stop)` 逐维切；下一次整数下标也按同一轴推进，
  但默认仍返回 Matrix view：`m[0:][0]`、`m[1:3][0]` 得到 shape
  `[rows, 1]` 的列 view；两条轴都消费后继续整数下标或切片报
  `matrix slice has no remaining dimension`；完整 `m[i]` 的 row view（轴 0
  整数下标）再做整数下标 `m[i][j]` 取标量，以保持两层标量读写；
- `m[0:][j]` / `m[1:3][j]` 显式转 `Vector` 用 `.to_vector()`；作为值用于
  `Vector` 目标时自动转换（例如 `let v: Vector = m[0:][j]`）；
- `Vector` / `Array` 下标切片只切第 0 维（唯一维度），结果仍是同类型 view；
- wrapper 切片左值赋值支持（step 仍必须为 `1`，边界归一化规则同读取）：
  - `a[i:j] = arr` / `v[i:j] = vec` 更新第 0 维区间；
  - `m[i:j] = block` / `m[i:j][k:l] = block` 更新矩阵行/列或子矩阵块；
  - `m[i:j][k] = vec` 走向量协议，沿下一轴取列 `Vector` view 并写回；
  - `list` / `string` / `bytes` 切片赋值仍不支持；
- **1 维退化矩阵 view 的 Vector 赋值与转换**：读取 `m[i:j]` 仍返回 `Matrix`
  view 并保留 shape；`m[0:][j]` / `m[1:3][j]` 默认也是 Matrix 列 view；
  显式转 `Vector` 用 `m.to_vector()`（共享底层 storage view，非退化 2D 报
  `tensor.shape`）；作为右值赋给 `Vector` 目标（`let v: Vector = ...`、赋值、
  参数、字段或 `Vector` 切片）时，shape `[1, n]` / `[n, 1]` 的 Matrix view
  自动转成 `Vector` view；作为左值时，如果目标 slice 结果 shape 为
  `[1, n]` 或 `[n, 1]`，也允许长度为 `n` 的 `Vector` 右值按该 shape 写入
  （等价于显式 `.reshape` / squeeze），例如 `column_matrix[0:2] = vec`、
  `row_matrix[0:1][1:3] = vec`；非退化 2D 目标需要 `Matrix` 或显式转换，
  否则报 `tensor.shape_mismatch`；
- 当右值是静态 `any`（切片或多态下标的结果）且目标静态类型是 `Vector` /
  `ComplexVector` / `Complex` 时，不产生 `implicit any` 警告，因为这些类型存在
  运行时目标驱动转换；目标类型没有对应转换（例如 `Matrix`）时仍会警告；
- 切片绑定到变量后仍是 COW 值：`let s = a[i:j]; s[k] = x` 不修改 `a`；
- 实现上 wrapper 提供 `slice_range(start, stop, step)` 与
  `set_slice_range(start, stop, step, values)` 方法（参数为可空 `int`）；
  `B_slice` 读路径和左值写回都通过它们分派。边界归一化使用
  `slice_axis_length()`（未提供时回退 `length()`）；`Vector` / `Array` 的
  `set_slice_range` 委托现有 `set_slice`。

## 7. Matrix view 接口

`Matrix` 的 view 接口与 tensor 对齐，返回类型只看是否静态保持 rank：

| tensor 操作 | Matrix 对应 | 返回类型 |
|---|---|---|
| `slice(dim, start, stop)` | `m.slice(dim, start, stop)` | `Matrix` |
| — | `m.to_vector()` | `Vector`（shape `[1, n]` / `[n, 1]`） |
| `slice_multi(starts, stops)` | `m.slice_multi(starts, stops)` | `Matrix` |
| `transpose()` | `m.transpose()` | `Matrix` |
| `squeeze(dim)` | `m.squeeze(dim)` | `Vector` |
| `unsqueeze(dim)` | `m.unsqueeze(dim)` | `tensor` |
| `reshape(shape)` | `m.reshape(shape)` | `tensor` |
| `strides()` / `shape()` / `is_contiguous()` | 同名 | `list[int]` / `list[int]` / `bool` |
| `contiguous()` | `m.contiguous()` | `Matrix`（已连续时共享，否则 dense 副本） |
| — | `m.row(i)` / `m.col(j)` | `Vector`（view 物化值） |

规则：rank 保持 → 原 wrapper；rank 静态减少 → 低 rank wrapper；rank 未知或
增加 → `tensor`。

## 8. 错误信息与错误 kind

| 场景 | 消息 / kind |
|---|---|
| 下标越界 | 沿用各自方法：`tensor.index` + `std.array index out of range` / `vector index out of range` / `matrix row index out of range` / `matrix column index out of range` |
| 行长度不匹配 | `tensor.shape_mismatch` + `row length does not match matrix columns` |
| 行 dtype 不匹配 | `tensor.dtype_mismatch` + `row dtype does not match matrix dtype` |
| 对不可下标类型读 | `cannot index <type>` |
| 对不可写位置写下标 | `cannot assign through this expression` |
| 对不可下标类型写 | `cannot index-assign into <type>` |
| wrapper 切片赋值 step 非 1 | `slice assignment with a step is not supported` |
| Matrix view 下标维度用完 | `matrix slice has no remaining dimension` |
| `m.to_vector()` 非 1 维 Matrix | `matrix must have shape [1, n] or [n, 1] to convert to Vector`（`tensor.shape`） |
| 非退化 Matrix slice 用 Vector 右值 | `set_slice values shape must match the slice`（`tensor.shape_mismatch`） |

## 9. 测试矩阵

| 维度 | 用例 |
|---|---|
| 来源 | `Array`、`Vector`、`Matrix`、`tensor`（应拒绝下标）、`list`/`dict`（保持原行为） |
| rank | 2 → 1、1 → 0 |
| 读写 | 读、`a[i] = v`、`m[i] = row`、`m[i][j] = v`、`v[a:b] = w`、`m[a:b][j] = vec`、`m[a:b] = block`；`m[i]` 默认 row Matrix view、`m[0:][j]` 默认列 Matrix view、`to_vector()` / 目标驱动隐式转换 |
| 切片 | `a[i:j]` / `v[i:j]` / `m[i:j]` view、边界归一化、`m[i:j].slice(1,k,l)`、正 step strided view、负 step 副本、逐维整数下标 `m[0:][j]` |
| 位置 | 变量、参数、字段、下标、ref target；非位置接收者报错 |
| 别名 | `let row = m[i]` 后写 `row` 不修改 `m`；两侧共享 tensor 的 COW 分离 |
| 协议 | `[T Indexable[int, number]]` 泛型调用；原型签名匹配；只读类型满足读侧 |
| 错误 | 越界、非 place、类型不匹配、只读容器 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、TSan |

## 10. 验收

- 下标每层降一维，类型符合来源规则；
- `m[i]` 读取不复制整行（storage view）；
- `m[i][j] = v` 写回 `m`，`let row = m[i]` 不写回；
- 不给 tensor 增加下标语法；
- AST / VM / JIT 输出一致；
- docs sync、全量 ctest、sanitizer 通过。
