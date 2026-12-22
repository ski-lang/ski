# 线性代数与 ML 目标状态

状态：P5 完成；线性代数 / ML 基础目标已收尾。

本文件定义 tensor / linalg / nn 的长期边界。目标是提供**足够完备的基础功能**，
让用户可以在上层实现自己的 layer、model、runtime 和训练系统；核心不追求成为
完整 ML 框架。

## 1. 分层

```text
L0 Runtime
L1 Tensor Core
L2 Linalg Foundation
L3 NN Primitives
L4 Inference Runtime
L5 User / Model Libraries
```

### L0 Runtime

现有值类型、GC、线程、错误、package 机制。不新增数值 API。

### L1 Tensor Core

`std.tensor` 是唯一的底层数值存储与算子层：

- shape / rank / dtype / strides / views；
- 逐元素、归约、matmul、broadcast、gather；
- dtype 转换；
- 序列化、随机初始化；
- backend / plugin 边界。

### L2 Linalg Foundation

`std.linalg` 提供薄包装和基础线性代数：

- `Vector` / `Matrix` 是 `tensor` 的薄包装；
- 默认 CPU 实现：LU / det / solve / inverse / QR / SVD / Cholesky / lstsq /
  eigh / eig / eigvals 以及复数 solve / inverse / det / eig / eigvals；
- 原生 SVD（one-sided Jacobi）作为 rank / condition / pseudo_inverse /
  spectral_norm / nuclear_norm 的默认后端；插件注册 `svd` op 时优先使用插件；
- 插件注册 eigh / eig / eigvals 或 complex_* op 时优先使用插件，缺失时使用
  内建 CPU fallback；
- norm / rank / condition number；
- 默认核心不依赖任何可选插件；插件只改变实现和性能，不改变能力集合或错误 kind。

### L3 NN Primitives

`std.nn` 分为两类：

```text
primitives        tensor 输入/输出：softmax、loss、activation、attention、conv、pool、norm
reference layers  forward-only 参考封装：Linear、LayerNorm、TransformerBlock 等
```

高层 layer 只做 forward，不提供训练状态、autograd 或 optimizer。
推理运行时、KV cache、采样策略、beam search 和 `Transformer.generate*`
位于 `examples/llm`，依赖方向为 `examples/llm -> std.nn`。

### L4 Inference Runtime

`examples/llm` 提供推理运行时、KV cache、采样策略和生成循环：

```text
KvCache / MultiLayerKvCache
sample / sample_top_k / sample_top_p / sample_min_p / sample_typical
penalties / no_repeat_ngram / logit_bias
beam_search
Transformer / prefill / forward_cached / generate*
```

依赖方向固定为 `examples/llm -> std.nn`；基础 NN 包不反向依赖运行时。

### L5 User / Model Libraries

用户或第三方实现：

```text
模型定义
权重加载与 state dict 序列化
tokenizer
推理服务
训练框架
ONNX / llama.cpp 适配
```

这些不进入 `std` 核心。

## 2. API 边界规则

### Tensor 优先

新增基础算子优先放在 `std.tensor`，并保持：

```text
tensor in -> tensor/number out
```

### Vector / Matrix 是薄包装

```text
Vector = rank-1 tensor 包装
Matrix = rank-2 tensor 包装
```

规则：

- 不引入第二套存储；
- 方法应委托 `std.tensor`；
- `to_tensor()` 是显式出口；
- 新算法入口优先接受 tensor；仅为了用户便利提供 `Vector` / `Matrix` 重载。

### NN 分层

- 数学原语接受 tensor，返回 tensor；
- 参考层可以接受 `Matrix` / `Vector`，但必须明确 `to_tensor` 边界；
- 不让参考层成为核心算法唯一入口。

## 3. dtype 规则

当前核心 dtype：

```text
f64 f32
i64 i32
f16 bf16 i8
complex64 complex128
```

约定：

- 二元逐元素运算要求 dtype 一致；
- 当前不做隐式 dtype promotion，使用 `astype` 显式转换；
- 整数写入越界报 `tensor.overflow`；
- linalg 核心算法只接受 `f32` / `f64`，整数矩阵需显式 `astype("f64")`；
- linalg 输出 dtype 与输入一致，`det` 返回 `float`；
- NN 层应保留输入 dtype；混合 dtype 必须显式转换。

## 4. shape / broadcast 规则

当前：

- `broadcast_to` 显式广播；
- `slice` 按单一维度视图；
- `reshape` 仅连续 tensor；
- 非连续输入在算法入口显式 `contiguous()`。

目标：

- 支持多维度 slice / index / take；
- 支持 `permute` / `squeeze` / `unsqueeze`；
- 为逐元素运算定义同 rank 的隐式广播规则；
- 所有 layout 变换保持 COW 与显式错误。

## 5. 错误 kind

核心错误按层分组：

| kind | 含义 |
| --- | --- |
| `tensor.rank` | rank 不符合入口要求 |
| `tensor.shape_mismatch` | shape 不兼容 |
| `tensor.dtype_mismatch` | dtype 不一致 |
| `tensor.index` | 索引越界 |
| `tensor.overflow` | 整数写入溢出 |
| `tensor.not_contiguous` | 要求连续布局 |
| `tensor.unsupported_dtype` | dtype 不支持 |
| `tensor.invalid_value` | 非法数值输入 |
| `linalg.not_square` | 非方阵 |
| `linalg.singular` | 奇异或近奇异 |
| `linalg.invalid_value` | NaN / Inf |
| `linalg.unsupported` | 当前后端不支持 |
| `linalg.convergence` | 迭代未收敛 |

错误信息应包含操作名和具体 shape / dtype。

## 6. 实施阶段

### P0 边界与 API 整理（已完成）

- 本文档；
- tensor / linalg / nn 分层；
- Matrix/Vector 与 tensor 规则；
- dtype / shape / error 约定；
- roadmap 与现有计划文档互相链接。

### P1 Tensor Core 补全（已完成）

```text
axis 归约：sum_axis / mean_axis / min_axis / max_axis / argmax_axis / argmin_axis
flat arg 归约：argmax / argmin
形状：permute / squeeze / unsqueeze / slice_multi / at / take
逐元素：abs / sqrt / exp / log / pow / where / clamp
broadcast：保留显式 broadcast_to，逐元素广播仍留给后续
I/O：to_bytes / from_bytes
随机：rand / randn / randint / seed
排序：sort / argsort / top_k
```

axis 归约通过可选 `keepdim` 保留长度 1 的轴；`*_axis` 与 flat `arg*` 的
命名用于避免破坏既有 `sum(t) -> number` 的静态类型。元素逐元素广播仍要求
shape 一致，需要广播时先显式 `broadcast_to`。

### P2 Linalg 默认 fallback（已完成）

```text
QR：内建 Householder，f32 / f64
Cholesky：内建下三角分解，非正定报 linalg.not_positive_definite
SVD：内建 one-sided Jacobi，f32 / f64
lstsq：满秩走 QR / SVD，秩亏走 SVD 伪逆
eigh / eig / eigvals：内建 Jacobi / Hessenberg + QR，f32 / f64
complex_solve / inverse / det / eig / eigvals：内建复数 LU / Hessenberg + QR，f32 / f64
rank / condition / pseudo_inverse / spectral_norm / nuclear_norm：默认可用
```

插件注册对应 op 时优先使用插件；默认核心已覆盖实数与复数谱分解，OpenBLAS /
LAPACK 插件只作为可选加速实现。

### P3 NN 原语收口（已完成）

```text
tensor-first：linear_tensor / activation_tensor / *_loss_tensor
层入口：Linear / LayerNorm / Embedding / Mlp 的 forward_tensor
dtype：f16 / bf16 / f32 在层、mask、位置编码、量化层中保持
量化：QuantizedLinear / QuantizedTransformerBlock
参数：state_dict / load_state_dict / parameters / named_parameters
```

`state_dict_tensors` 现在可以直接接受带 `state_dict()` 的层 struct；
`parameters(state)` 与 `named_parameters(state)` 提供稳定的参数遍历。
量化层内部使用 f32/f64 累加，边界处按输入低精度 dtype 转回。

生成运行时、KV cache、采样策略和 beam search 已移到 `examples/llm`；
`std.nn` 只保留可组合原语和 forward-only 参考层。

### P4 可选后端（已完成）

```text
OpenBLAS / LAPACK：独立插件 target + backend override
CUDA / cuBLAS：后续独立插件，不进入默认构建
```

后端只改变实现选择，不改变 API、shape、dtype 或错误 kind。默认构建不加载
任何插件；详见 [`backends.md`](backends.md)。

### P5 文档、测试、基准（已完成）

```text
分层文档：docs/ml-conformance.md
算子级测试：tests/ski/ml_conformance.ski
dtype / stride / error 矩阵：docs/ml-conformance.md
推理 benchmark：tools/bench_ml.ski + ml_bench_test
```

详见 [`ml-conformance.md`](ml-conformance.md)。

## 7. 非目标

```text
NumPy / SciPy 全 API 兼容
完整 dense 线性代数库
autograd / optimizer / 训练循环
完整 Module/Parameter 框架
模型 zoo
ONNX / llama.cpp 运行时
GPU 默认后端
稀疏矩阵
```

这些能力由用户包、可选插件或独立项目实现。

## 8. 完成定义

基础功能“足够完备”的标准：

```text
用户只用 std.tensor 能实现自定义数值逻辑
用户只用 std.linalg 能完成基础矩阵运算、实数/复数分解和常用谱分解
用户只用 std.nn 能组合出小型 MLP / attention / CNN forward
用户可以在脚本层封装自己的 layer / model / state / runtime
默认构建不依赖可选数值库，核心能力边界完整
OpenBLAS / CUDA 等高性能后端以可选插件加速
```
