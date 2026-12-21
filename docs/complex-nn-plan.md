# 复数 NN 算子与协议计划（E3）

状态：**已实现**（实现记录见 §5）。

目标：在既有复数 autograd（D3）之上，补齐一组小而明确的复数 NN 算子，并冻结
复数容器的协议约定。

## 1. 范围

### 纳入

| 算子 | 说明 |
|---|---|
| `grad.linear` | 已支持复数（matmul + 复数 bias 广播），不新增别名 |
| `grad.mod_relu(x, bias = null)` | `relu(\|x\| + b) · x/\|x\|` |
| `grad.complex_layer_norm(x, weight = null, bias = null, eps = 1e-5)` | 按行归一化 |

### 协议

| 类型 | 协议 |
|---|---|
| `ComplexVector` | `Indexable[int, Complex]`、`MutableIndexable`、`Equatable`（`op_eq`）、`Iterable`（`iter`） |
| `ComplexMatrix` | `Indexable[int, ComplexMatrixLine]`、`MutableIndexable`、`Equatable` |
| `ComplexMatrixLine` | `Indexable[int, Complex]`、`MutableIndexable`、`Equatable` |
| `Complex` | 已有 `op_eq` 与算术方法 |

### 非目标

- 复数 `softmax` / `cross_entropy`：没有公认语义；
- 复数卷积 / pooling：先复用实数算子并显式拆分量；
- `Arithmetic` bundle：见第 4 节。

## 2. 语义

### mod_relu

```text
m = |x|
u = m + b            // b 是实常量（number 或实 tensor）
r = relu(u)
y = r · x / m       // x = 0 时定义 y = 0
```

反向（实梯度约定 `g = dL/da + i·dL/db`）：

```text
s = x / m
B = Re(conj(g) · s)
A = relu'(u) - r/m
g_x = g · (r/m) + A · B · s
```

- `b` 目前是常量，不参与求导；
- `x = 0` 处使用安全分母，梯度为 0。

### complex_layer_norm

对每行（特征轴）：

```text
μ = mean(x)                       // 复数
c = x - μ
var = mean(|c|²)                  // 实数
inv = 1 / sqrt(var + eps)
xhat = c · inv
y = xhat · γ + β                  // γ、β 可选复数仿射
```

反向使用复数的实梯度约定：

```text
g_xhat = g · conj(γ)
dγ = Σ_rows conj(xhat) · g
dβ = Σ_rows g
g_c = g_xhat · inv + (2/n) · c · g_var
g_var = (-0.5 · inv³) · Σ_cols Re(conj(g_xhat) · c)
g_x = g_c - (1/n) · Σ_cols g_c
```

- `mean` / `variance` 都按特征轴；
- `weight` / `bias` 是 `Var` 时参与求导；
- 非空输入要求。

## 3. 错误

| 场景 | kind |
|---|---|
| 非复数输入（mod_relu / complex_layer_norm） | `tensor.dtype_mismatch` |
| 非 rank-2 输入（complex_layer_norm） | `tensor.rank` |
| 空矩阵 | `tensor.shape` |
| 跨 tape | `grad.tape_mismatch` |

## 4. Arithmetic bundle 的决定

不采用 `std.ops.Arithmetic` 约束复数容器，原因：

- `Arithmetic[R, O]` 要求 `op_add` / `op_sub` / `op_mul` / `op_div` 都接受同一
  个 `R`；
- 容器当前的 `op_mul` 是“乘以复数标量”，逐元素容器乘法是 `hadamard`；
- 语言不支持按参数类型重载同名方法，无法同时保留两种 `op_mul`。

如果以后需要，应新增 `ScalarArithmetic[S, O]` 协议，并像 `Indexable` 一样让
协议匹配接受 `any` 参数；这属于独立设计，不在 E3。

## 5. 实现记录

- `grad.mod_relu`：实/虚部分解，内部 f64 计算，输出保持输入的 complex dtype；
- `grad.complex_layer_norm`：同上，支持可选复数 `weight` / `bias`；
- `ComplexVector.op_eq`、`ComplexMatrix.op_eq`、`ComplexMatrixLine.op_eq`；
- `ComplexVector.iter(): generator[Complex]`；
- 测试：
  - `mod_relu` 与 `complex_layer_norm`（对 x、γ、β）均通过实部/虚部有限差分；
  - 容器 `==` / `!=` 与 `for` 迭代；
  - `tests/ski/grad.ski` 57 个用例、`tests/ski/linalg.ski` 63 个用例；
  - AST / VM / JIT 一致。
