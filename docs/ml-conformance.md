# 线性代数 / ML 一致性与基准

状态：P5 文档、算子级测试、dtype / stride / error 矩阵和推理基准已接入；ML 推理栈进入维护模式，后续扩展按需触发。

## 1. 分层文档入口

```text
L0 Runtime           docs/stdlib.md
L1 Tensor Core       docs/stdlib.md#stdtensor, docs/tensor-interface-plan.md
L2 Linalg Foundation docs/stdlib.md#stdlinalg, docs/linalg-plan.md
L3 NN Primitives     docs/stdlib.md#stdnn, docs/ml-inference-plan.md
L4 Inference Runtime [examples/llm](../examples/llm/README.md)（解码、cache、generate）
L5 User / Models     用户包；核心不提供模型运行时
可选后端             docs/backends.md, docs/tensor-plugin-plan.md
长期边界             docs/linalg-ml-target.md
```

推荐使用顺序：

```text
基础数值逻辑：std.tensor
矩阵算法：std.linalg（默认原生 CPU fallback）
参考网络层：std.nn（forward-only）
模型 / 权重加载 / tokenizer / 服务：用户层
```

## 2. 算子级测试

测试入口：

```text
tests/ski/tensor.ski        tensor core、布局、逐元素、排序、序列化
tests/ski/linalg.ski        LU / QR / SVD / Cholesky / lstsq / 复数封装
tests/ski/nn.ski            NN 原语、参考层、量化、state_dict
examples/llm/llm_test.ski     examples/llm 解码、KV cache、beam search、Transformer 运行时
tests/ski/ml_conformance.ski dtype / stride / error / 后端默认语义矩阵
tests/ski/tensor_plugin.ski 插件 ABI、bound op、backend 列表
tests/ski/openblas_plugin.ski OpenBLAS/LAPACK 后端选择
```

运行：

```text
python tests/test_ski.py build/ski.exe
python tests/test_ski.py build/ski.exe  # SKI_TEST_ONLY_MODULES=tensor
```

## 3. dtype 矩阵

核心 dtype：

```text
f64 f32 f16 bf16
i8 i16 i32 i64
complex64 complex128
```

| 能力 | f64 | f32 | f16 | bf16 | i8 | i16 | i32 | i64 | complex |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 逐元素 add/sub/mul | 是 | 是 | 是 | 是 | 是 | 是 | 是 | 是 | 是 |
| 逐元素 div | 是 | 是 | 是 | 是 | 否 | 否 | 否 | 否 | 是 |
| abs | 是 | 是 | 是 | 是 | 是 | 是 | 是 | 是 | 幅值 f64 |
| sqrt/exp/log/pow | 是 | 是 | 是 | 是 | 否 | 否 | 否 | 否 | pow 暂不支持 |
| sum/mean/min/max | 是 | 是 | 是 | 是 | 是 | 是 | 是 | 是 | 需 real/imag |
| matmul | 是 | 是 | 是 | 是 | i8→i32 | 是 | 是 | 是 | 是 |
| QR/SVD/Cholesky/lstsq | 是 | 是 | 否 | 否 | 否 | 否 | 否 | 否 | 插件 |
| Linear/LayerNorm | 是 | 是 | 是 | 是 | 否 | 否 | 否 | 否 | 否 |
| Conv2d / pooling | 是 | 是 | 是 | 是 | 量化专用 | 否 | 否 | 否 | 否 |
| 量化 Linear | 输出 f64 | 是 | 边界保持 | 边界保持 | 输入 i8 | 否 | 否 | 否 | 否 |

规则：

- 二元逐元素运算要求 dtype 一致；不做隐式 promotion。
- linalg 核心算法只接受 f32 / f64；整数矩阵需显式 `astype("f64")`。
- NN 层保持输入 dtype；混合 dtype 需显式转换。
- 量化层内部使用 f32/f64 累加，边界按输入低精度 dtype 转回。
- `mean` 对整数输入返回浮点；`mean_axis` 对整数输入输出 f64。

## 4. stride / view 矩阵

| 操作 | 结果 | contiguous |
| --- | --- | --- |
| `transpose` | 共享视图 | 否（rank > 1） |
| `permute` | 共享视图 | 视情况 |
| `slice` / `slice_multi` | 共享视图 | 可能否 |
| `squeeze` / `unsqueeze` | 共享视图 | 通常保持 |
| `reshape` 连续输入 | 共享视图 | 是 |
| `reshape` 非连续输入 | 仅允许去掉 size-1 轴 | 是 |
| `contiguous` | 连续时返回自身，否则 dense 副本 | 是 |
| `take` / `gather` | 新 storage | 是 |
| `set` / `write` | dense 副本，不写回父值 | 是 |

dtype / layout 错误必须显式：

```text
tensor.rank
tensor.shape_mismatch
tensor.dtype_mismatch
tensor.index
tensor.overflow
tensor.not_contiguous
tensor.unsupported_dtype
```

## 5. error kind 矩阵

| kind | 典型触发 |
| --- | --- |
| `tensor.rank` | 对 rank-1 调用 matmul，或 linalg 入口要求矩阵 |
| `tensor.shape_mismatch` | add shape 不同、reshape 元素数不同、from_list 非矩形 |
| `tensor.dtype_mismatch` | f32 与 f64 相加、量化层 dtype 不兼容 |
| `tensor.index` | get/set 越界、slice 范围越界、permute 轴重复 |
| `tensor.overflow` | i8 写入 300、整数 matmul 溢出 |
| `tensor.not_contiguous` | 非连续 tensor 做普通 reshape |
| `tensor.unsupported_dtype` | 整数 sqrt、complex 标量 get |
| `tensor.invalid_value` | clamp 上下界倒置、from_bytes 格式错误 |
| `linalg.not_square` | det / cholesky 非方阵 |
| `linalg.not_positive_definite` | Cholesky 非正定 |
| `linalg.shape_mismatch` | least_squares rows < cols |
| `linalg.invalid_value` | linalg 输入含 NaN / Inf |
| `nn.rank` | 参考层输入 rank 不匹配 |
| `nn.shape_mismatch` | linear / conv / quantized 形状不匹配 |
| `nn.invalid_value` | activation 名称未知、量化 bits 越界 |
| `nn.index` | embedding / sampling 索引越界 |

## 6. 推理基准

脚本：

```text
tools/bench_ml.ski
```

运行：

```text
build/ski.exe tools/bench_ml.ski --iterations 5 --check
```

覆盖：

```text
matmul 64x128 * 128x128
linear 64x128 -> 128
layer_norm 64x128
attention_batch 4 x 32 x 32
conv2d 2x3x16x16, kernel 8x3x3x3
solve 32x32
svd 24x16
quantized_linear 64x64
TransformerBlock forward 8x128
```

输出为每项一行：

```text
matmul_ms=...
linear_ms=...
layer_norm_ms=...
attention_ms=...
conv2d_ms=...
solve_ms=...
svd_ms=...
quantized_linear_ms=...
transformer_block_ms=...
```

`--check` 验证输出 shape 与有限性；CI 中注册为 `ml_bench_test`，只做 smoke
执行，不设置机器相关的硬性时间阈值。性能回归应使用固定机器与基线文件单独比较。

## 7. 后端矩阵

| 能力 | 默认 | OpenBLAS/LAPACK 插件 |
| --- | --- | --- |
| matmul | 内置 CPU | 可选 backend override |
| solve/inverse/det | 内置 LU | 可选 backend override |
| QR | 内置 Householder | 可选 op / backend override |
| SVD | 内置 one-sided Jacobi | 可选 op / backend override |
| Cholesky | 内置 | 可选 op / backend override |
| lstsq | 内置 | 可选 op / backend override |
| Eigh/eig/eigvals | 内置 CPU fallback | 可选 op / backend override |
| complex solve/inverse/det/eig/eigvals | 内置 CPU fallback | 可选 op / backend override |
| CUDA | 不构建 | 后续独立插件 |

后端只改变实现选择，不改变 API、shape、dtype 或错误 kind。
