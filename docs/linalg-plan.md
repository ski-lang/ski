# 原生线性代数计划（det / solve / inverse / LU）

状态：**L0–L5 与基础矩阵库 B1–B7 已完成（见 §10、§12）；高级能力按需**。

长期分层与 API 边界见 [`linalg-ml-target.md`](linalg-ml-target.md)。本文件保留 LU / det / solve / inverse 及基础矩阵库收尾的历史契约。

本计划冻结 P2 的第一批原生线性代数能力。目标是在不引入 OpenBLAS、CUDA、
OpenMP 或异步 backend 的前提下，完成 LU、`det`、`solve` 和 `inverse`。

项目的整体目标定位是 **基础矩阵库**，不是完整的 dense 线性代数库；基础
矩阵库的后续 API 收尾见 §13。

对应路线图按需项见 [`roadmap.md`](roadmap.md)，tensor 基础见
[`tensor-plan.md`](tensor-plan.md)。

## 1. 范围

### 1.1 本阶段实现

```text
LU 分解（内部）
det(Matrix) -> number
solve(Matrix, Matrix) -> Matrix
solve_vector(Matrix, Vector) -> Vector
inverse(Matrix) -> Matrix
```

### 1.2 明确不做

```text
QR
SVD
solve 的迭代改进
复矩阵
整数矩阵直接求解
稀疏矩阵
OpenBLAS / LAPACK
CUDA / cuBLAS
OpenMP
tensor/linalg 异步接口
backend 插件 ABI
```

### 1.3 依赖

本阶段只依赖现有：

```text
std.tensor
std.linalg
std._linalg（新增内部 C++ 模块）
```

不引入外部数值库。

## 2. 公开 API

### 2.1 det

```ski
linalg.det(m: Matrix) -> number
```

- `m` 必须是方阵；
- 返回值是 `float`（Ski 的 float 即 C++ `double`）；
- 奇异矩阵返回 `0.0`；
- `0x0` 矩阵定义为 `det = 1.0`；
- 非方阵报 `linalg.not_square`。

### 2.2 solve

```ski
linalg.solve(a: Matrix, b: Matrix) -> Matrix
```

- `a` 是 `n x n` 方阵；
- `b` 是 `n x k` 矩阵；
- 返回 `n x k` 矩阵；
- `a` 与 `b` 必须 dtype 相同；
- `a`、`b` 的行数必须匹配；
- 非方阵报 `linalg.not_square`；
- 奇异矩阵报 `linalg.singular`；
- `a` 或 `b` 含非有限值报 `linalg.invalid_value`。

### 2.3 solve_vector

```ski
linalg.solve_vector(a: Matrix, b: Vector) -> Vector
```

- `a` 是 `n x n` 方阵；
- `b` 长度为 `n`；
- 返回长度为 `n` 的 Vector；
- 是 `solve(a, b.to_tensor() 作为 n x 1 矩阵)` 的便捷入口；
- 错误规则与 `solve` 相同。

### 2.4 inverse

```ski
linalg.inverse(a: Matrix) -> Matrix
```

- `a` 必须是方阵；
- 返回同 shape、同 dtype 的逆矩阵；
- 内部等价于 `solve(a, I)`；
- 奇异矩阵报 `linalg.singular`；
- `0x0` 矩阵返回 `0x0` 矩阵；
- 非方阵报 `linalg.not_square`。

### 2.5 暂不公开 LU

第一版不公开 `linalg.lu`。LU 是 `std._linalg` 的内部实现细节，避免过早冻结
置换矩阵、L/U 返回结构和打包格式。

## 3. dtype 规则

### 3.1 支持范围

```text
f32
f64
```

### 3.2 整数和 unsupported dtype

`det` / `solve` / `solve_vector` / `inverse` 不接受：

```text
i32
i64
bool
其他 dtype
```

整数矩阵报：

```text
tensor.unsupported_dtype
message: linalg requires f32 or f64; use astype("f64")
```

用户需要显式：

```ski
let a = std.tensor.astype(a, "f64");
```

### 3.3 内部精度

- `f64` 输入：内部使用 `f64` 计算；
- `f32` 输入：内部使用 `f64` 计算，结果写回 `f32`；
- `det` 始终返回 `float`，内部 `f64` 计算；
- 归约、主元、行列式乘积都使用 `f64`。

### 3.4 dtype 一致性

`solve` / `solve_vector`：

- `a.dtype == b.dtype`；
- 不一致报 `tensor.dtype_mismatch`；
- 输出 dtype 与 `a` 相同。

`inverse`：

- 输出 dtype 与输入相同。

## 4. Shape 与布局

### 4.1 方阵要求

`det` / `inverse` / `solve` 的 `a` 必须是 rank 2 且：

```text
shape[0] == shape[1]
```

否则：

```text
linalg.not_square
```

### 4.2 solve 的 B

`solve`：

```text
a.shape = [n, n]
b.shape = [n, k]
result  = [n, k]
```

`b.shape[0] != n` 报：

```text
tensor.shape_mismatch
```

`solve_vector`：

```text
b.shape = [n]
```

长度不匹配报 `tensor.shape_mismatch`。

### 4.3 空矩阵

冻结以下行为：

```text
det([0, 0])                = 1.0
inverse([0, 0])            = [0, 0]
solve([0, 0], [0, k])      = [0, k]
solve_vector([0, 0], [])   = []
```

空矩阵不报奇异；这是空矩阵乘法的单位行为。

### 4.4 非连续输入

所有入口在进入 LU 前显式 `contiguous()`：

- 不修改输入；
- 结果始终是 dense tensor；
- 不隐式写回父矩阵；
- 非连续不会改变 shape 或 dtype 规则。

## 5. LU 算法契约

### 5.1 形式

```text
P * A = L * U
```

- `L`：单位下三角；
- `U`：上三角；
- `P`：行置换；
- 使用部分主元选择。

### 5.2 工作缓冲区

内部使用：

```text
f64 matrix buffer
f64 vector workspace
整数置换数组
```

不把 L/U/P 保存为公开 tensor。

### 5.3 奇异判定

使用相对主元阈值：

```text
eps = f32 ? 1.1920929e-7 : 2.220446049250313e-16
scale = max(1.0, max(abs(a)))
tol = scale * max(n, 1) * eps * 16
```

当某个主元满足：

```text
abs(pivot) <= tol
```

则：

- `det` 返回 `0.0`；
- `solve` / `inverse` 报 `linalg.singular`。

### 5.4 非有限输入

如果 `a` 或 `b` 中存在：

```text
NaN
+Inf
-Inf
```

报：

```text
linalg.invalid_value
```

### 5.5 复杂度

```text
LU      O(n^3)
solve   O(n^3 + n^2 k)
inverse O(n^3)
det     O(n^3)
```

第一版不做 SIMD、多线程或分块优化。

## 6. 错误 kind

| kind | 触发条件 |
| --- | --- |
| `linalg.not_square` | `a` 不是方阵 |
| `linalg.singular` | `solve` / `inverse` 检测到奇异或近奇异矩阵 |
| `linalg.invalid_value` | 输入含 NaN / Inf |
| `tensor.shape_mismatch` | `solve` 的 B 行数或 `solve_vector` 长度不匹配 |
| `tensor.dtype_mismatch` | `a` 与 `b` dtype 不一致 |
| `tensor.unsupported_dtype` | 输入不是 `f32` / `f64` |

`linalg.convergence` 只保留给后续 QR / SVD，本阶段不使用。

## 7. 内部模块边界

建议新增 C++ 内建模块：

```text
std._linalg
```

内部函数可以是：

```text
_lu_factor(tensor) -> internal handle
_lu_det(tensor) -> number
_lu_solve(tensor, tensor) -> tensor
_lu_inverse(tensor) -> tensor
```

但第一版不需要把 LU 句柄暴露给脚本。更简单的内部入口是：

```text
std._linalg.det(tensor) -> number
std._linalg.solve(a, b) -> tensor
std._linalg.inverse(a) -> tensor
```

`std.linalg` 只负责：

- `Matrix` / `Vector` 包装；
- rank 校验；
- 将参数转为 tensor；
- 调用 `std._linalg`；
- 将结果包装回 `Matrix` / `Vector`。

不把 LU 工作区、置换数组或 C++ buffer 暴露给 Ski。

## 8. 测试矩阵

### 8.1 det

- 1×1
- 2×2
- 3×3
- 4×4 含行交换
- 奇异矩阵返回 0
- `0x0` 返回 1.0
- f32
- f64
- 非方阵
- i32 / i64
- NaN / Inf
- 非连续输入

### 8.2 solve

- 单右端
- 多右端
- 行交换
- 非方阵
- 奇异矩阵
- B 行数错误
- A/B dtype 不同
- i32 / i64
- 空矩阵
- 非连续 A/B
- 残差检查 `A*X ≈ B`

### 8.3 inverse

- 2×2
- 3×3
- 行交换
- 奇异矩阵
- 非方阵
- 空矩阵
- f32 / f64
- 整数拒绝
- `A*inverse(A) ≈ I`

### 8.4 数值容差

- f64：相对误差约 `1e-12`
- f32：相对误差约 `1e-5`
- 使用矩阵残差而不只比较单个元素

### 8.5 后端矩阵

- AST
- VM
- JIT（启用时）
- `SKI_SIMD=OFF`
- ASan / UBSan
- Windows MinGW-w64
- Linux

## 9. 实施顺序

```text
L0  本文档冻结
L1  std._linalg 边界 + 内部 LU
L2  det
L3  solve / solve_vector
L4  inverse
L5  文档、静态签名、测试、sanitizer 收尾
```

每个阶段独立提交、独立测试。

## 10. 完成定义

- `det` / `solve` / `solve_vector` / `inverse` 行为与本文档一致；
- 错误 kind 与本文档一致；
- f32 / f64 结果通过已知矩阵和残差测试；
- 非方阵、奇异、空矩阵、非连续输入均有测试；
- AST / VM / JIT 行为一致；
- ASan / UBSan 通过；
- 无新增外部依赖；
- 不改变 tensor ABI；
- 文档、注册表和类型签名同步。

## 11. 后续

本阶段完成后再评估：

```text
QR
SVD
OpenBLAS / LAPACKE
CUDA
OpenMP
tensor/linalg 异步包装
```

这些能力不在本计划内，按需触发。QR / SVD / Cholesky / lstsq 已提供内建 CPU fallback；OpenBLAS/LAPACK 插件作为可选高性能后端；CUDA / OpenMP / 异步包装未实现。

## 12. 实施状态

L0–L5 已完成：

- LU 分解
- `det`
- `solve`
- `solve_vector`
- `inverse`
- 文档、静态签名、脚本测试和原生 LU 测试
- Windows 全量 ctest、AST / VM / JIT、ASan / UBSan 验证

QR / SVD / Cholesky / lstsq / Eigh / eig / eigvals 与复数线性代数已提供内建 f32 / f64 CPU fallback；OpenBLAS/LAPACK 插件作为可选高性能后端，插件同名 op 存在时优先。

## 13. 基础矩阵库目标与 B1–B7

### 13.1 目标定位

```text
基础矩阵库
  != 完整 dense 线性代数库
  != NumPy / SciPy 兼容层
```

基础矩阵库应能让用户自然地完成：

- 创建矩阵 / 向量
- 读取和修改元素
- 转置
- 加减、scalar 乘
- 矩阵乘 / 点积
- trace / norm
- det / solve / inverse
- 比较矩阵

当前已完成的部分：

```text
tensor 存储 / 视图 / dtype / COW
逐元素运算和归约
matmul / dot
Matrix / Vector 包装
LU / det / solve / solve_vector / inverse
```

当前仍偏底层 tensor 的部分：

```text
Matrix / Vector 元素访问
运算符
identity / diag
transpose 方法
trace / norm
equal / all_close 包装
便捷构造
```

### 13.2 B1–B7 收尾清单

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| B1（已完成） | `Matrix.get(i, j)` / `Matrix.set(i, j, value)`；`Vector.get/set` | 2D 访问不要求手动 flat index |
| B2（已完成） | `Matrix + Matrix`、`-`、unary `-`（`op_neg`）、`neg()`、scalar `*`；`Vector` 同样支持 | shape / dtype 错误清晰；不引入 `*` 的 matmul 歧义 |
| B3（已完成） | `linalg.identity(n, dtype = "f64")`、`linalg.diag(v)` | identity 构造正确；空矩阵和 dtype 规则明确 |
| B4（已完成） | `m.transpose()`、`m.trace()`、`m.norm()`、`v.norm()` | 返回类型和 dtype 规则冻结；norm 为 Frobenius / 欧几里得范数 |
| B5（已完成） | `m.equal(other)`、`m.all_close(other)`；Vector 同样支持 | 复用 tensor 精确/容差规则 |
| B6（已完成） | `linalg.matrix(rows, dtype = "f64")`、`linalg.vector(values, dtype = "f64")` | 不改变现有底层 tensor API |
| B7（已完成） | 文档、静态签名、脚本 / 原生测试、sanitizer | docs sync、AST / VM / JIT、ASan / UBSan、全量 ctest 通过 |

### 13.3 基础矩阵库的非目标

以下能力不属于当前“基础矩阵库”目标：

```text
QR / least_squares
SVD / pseudo_inverse / rank / condition_number
Cholesky
eigen / Schur
复数矩阵
稀疏矩阵
GPU / OpenBLAS / LAPACK
tensor/linalg 异步包装
```

这些能力最初不属于“基础矩阵库”目标，但目前已由默认核心 CPU fallback 覆盖；OpenBLAS/LAPACK 插件仅作为可选高性能后端，不改变默认能力边界。

`std.linalg` 另提供 `ComplexVector` / `ComplexMatrix` 脚本封装，底层已迁移到单个交错的 `complex64` / `complex128` tensor；`real()` / `imag()` 返回分量值副本。补齐与实数 wrapper 一致的索引/view/协议语义的计划见 [`complex-wrapper-plan.md`](complex-wrapper-plan.md)。默认核心提供复数 `solve` / `inverse` / `det` / `eig` / `eigvals` fallback；OpenBLAS 插件通过 `complex_solve` / `complex_inverse` / `complex_det` / `complex_eig` / `complex_eigvals` op 在插件边界打包为交错复数 buffer 后调用 LAPACK，存在同名 op 时优先。

### 13.4 推荐顺序

```text
B1 get/set
B2 运算符
B3 identity / diag
B4 transpose / trace / norm
B5 equal / all_close
B6 便捷构造
B7 文档与测试
```

QR / SVD / Cholesky / lstsq / Eigh / eig / eigvals 与复数线性代数已提供内建 f32 / f64 CPU fallback；OpenBLAS/LAPACK 插件作为可选高性能后端，插件同名 op 存在时优先。

### 13.5 P2 原生 fallback

已实现：

```text
QR          Householder，f32 / f64，约化 Q(m,k) / R(k,n)
Cholesky    下三角分解，非正定报 linalg.not_positive_definite
SVD         one-sided Jacobi，f32 / f64，约化 U(m,k) / S(k) / Vt(k,n)
lstsq       m >= n；满秩与秩亏均可用，秩亏返回最小范数解
eigh        Jacobi 对称特征分解，f32 / f64，特征值升序
eig/eigvals Hessenberg + QR 迭代，f32 / f64，通用实矩阵
complex_solve / inverse / det / eig / eigvals
            复数 LU / Hessenberg + QR，f32 / f64
rank / condition / pseudo_inverse / spectral_norm / nuclear_norm
            通过默认 SVD 可用
```

插件注册对应 op 时优先使用插件；没有插件时 `qr` / `svd` / `cholesky` /
`lstsq` / `eigh` / `eig` / `eigvals` 与复数线代不再报 `linalg.unsupported`。
