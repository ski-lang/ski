# ML 推理能力状态

长期分层与 API 边界见 [`linalg-ml-target.md`](linalg-ml-target.md)。本文件记录推理原语与参考层的现状；新的 NN 原语收口按目标文档 P3 执行。

状态：**推理数学、轻量层与 P3 原语收口完成，当前为维护模式**。训练、CUDA kernel、模型运行时属于按需独立阶段；tensor 侧通用 device/backend 查询接口已按 [`gpu-backend-plan.md`](gpu-backend-plan.md) 落地 G0/G0.5。

## 目标

当前阶段只覆盖 **inference-first** 所需的基础能力：

- tensor / linalg 数学原语
- 轻量推理层
- 可选 CPU 高性能后端
- 采样与 loss 辅助函数

不在本阶段承诺：

- autograd / 训练循环
- optimizer / 分布式训练
- CUDA kernel / stream 实现与模型运行时（通用 device/backend 接口规划见 [`gpu-backend-plan.md`](gpu-backend-plan.md)）
- ONNX Runtime / llama.cpp 集成
- 模型格式与加载
- 完整 Transformer / LLM runtime

## 已完成

### 数学与解码

这些数学原语和 forward-only 层位于 `std.nn`；解码策略与推理运行时位于
`examples/llm`（原 `std.linalg` 的 ML 部分已迁出）：

- `softmax` / `log_softmax`
- `argmax` / `argmin` / `top_k`
- `gumbel_softmax`
- `cross_entropy` / `mse_loss` / `binary_cross_entropy`

### 层与推理组合

- `linear` / `Linear` / `linear_batch`
- `layer_norm` / `rms_norm` / `LayerNorm` / `RMSNorm`
- `embedding_lookup` / `embedding_batch` / `Embedding`
- `attention` / `multi_head_attention` / `MultiHeadAttention`
- `multi_head_attention_batch`（含 GQA / MQA、causal offset）
- causal / sliding-window / padding mask
- `rope` / `rope_batch` / `sinusoidal_position_encoding` / `alibi_bias`
- `relu` / `gelu` / `silu` / `sigmoid` / `tanh` / `softplus` / `mish` /
  `hardswish` / `hardsigmoid` / `logsigmoid` / `prelu` / `selu` / `glu`
- `Mlp` / `SwiGlu` / `Sequential` / `TransformerBlock`
- `conv2d` / `conv2d_gemm` / `conv1d` / `conv_transpose2d`
- `max_pool2d` / `avg_pool2d` / `adaptive_*_pool2d` / `global_avg_pool2d`
- `batch_norm` / `group_norm` / `instance_norm` / `dropout`

### 推理运行时（examples/llm）

- `temperature_softmax` / `sample` / `sample_top_k` / `sample_top_p` /
  `sample_min_p` / `sample_typical`
- `no_repeat_ngram` / `logit_bias` / repetition / presence / frequency penalty
- `beam_search` / `beam_search_batch`
- `KvCache` / `MultiLayerKvCache` / prefill / cached decode
- `Transformer` / `generate` / `generate_batch` / `generate_beam` /
  `generate_beam_batch`
- `examples/llm` 依赖 `std.nn`；基础 NN 包不反向依赖生成运行时

### 低精度与 dtype

- `i8` / `i16` / `f16` / `bf16` tensor dtype
- `i8 @ i8 -> i32` matmul，AVX2 32 列并行
- `f16` matmul（AVX2 + F16C + FMA）、`bf16` matmul（AVX2 位拼接 + FMA）
- f16/bf16 连续逐元素、`scale`、`sum` / `min` / `max` SIMD
- C++ `tensor.quantize_symmetric*` / `dequantize_symmetric`
- fused `tensor.matmul_i8_scaled`（`i8` matmul + scale + bias）
- fused `tensor.conv2d_i8_scaled`（im2col + `i8` matmul + scale + bias + depthwise 直算）
- `tensor.unfold2d` / C++ im2col
- `nn.quantize_linear_weight` / `quantized_linear_packed` / `quantized_linear_int8`
- `nn.quantized_conv2d_int8`
- `std.nn` / `examples/llm` 各层保留输入 dtype，f16/bf16 模型可直接 forward/generate

### P3 原语收口

- tensor-first：`linear_tensor` / `activation_tensor` / `cross_entropy_tensor` /
  `mse_loss_tensor` / `mae_loss_tensor` / `binary_cross_entropy_tensor`
- 层入口：`Linear` / `LayerNorm` / `Embedding` / `Mlp` 提供 `forward_tensor`
- dtype：mask、sinusoidal / ALiBi 位置编码接受可选 dtype；量化层在边界
  保持输入 `f16` / `bf16` / `f32`
- 量化层：`QuantizedLinear`、`QuantizedTransformerBlock`（含 cached decode）
- 参数遍历：`state_dict_tensors` 支持层 struct；新增 `parameters` /
  `named_parameters` 与对应层方法

### 线性代数后端

- `std.linalg` 基于 `std.tensor`
- OpenBLAS/LAPACK 可选 tensor plugin
- `matmul` / `solve` / `inverse` / `det` backend override
- `qr` / `svd` / `cholesky` / `lstsq` / `eigh` / `eig` / `eigvals` backend override；`std.tensor.backends()` 列出当前覆盖
- QR / SVD / Eigh / eig / eigvals / Cholesky / lstsq 默认 CPU fallback，可选插件加速
- 复数 `solve` / `inverse` / `det` / `eig` / `eigvals` 默认 CPU fallback，可选插件加速
- f32 / f64 支持（由对应 op 决定）
- dtype-aware backend 选择

## 边界

- 训练交给 PyTorch/Python；Ski 当前专注推理和服务集成。
- OpenBLAS 是可选插件，不进入主程序默认依赖。
- CUDA 是后续可选后端，不是当前 ML 语义前提。
- 轻量层 struct 只做 forward，不包含参数初始化、反向传播或训练状态。

## 后续按需项

1. 推理运行时接口（ONNX Runtime / llama.cpp 等可选插件）
2. device / stream / allocator 抽象
3. CUDA / cuBLAS / cuDNN 可选后端
4. 如果需要训练：autograd / optimizer 独立项目
5. 模型格式与批处理运行时；tensor / linalg / nn benchmark 已接入 `tools/bench_ml.ski`
6. 低精度扩展：`QuantizedLinear` / `QuantizedTransformerBlock`、fully fused int8 conv（含 depthwise 直算）与 KV cache 预分配已完成；grouped 通用路径已融合，额外深度特化按需推进

## 验证

- Windows UCRT64 全量 ctest
- WSL Linux 全量 ctest
- OpenBLAS 插件测试
- docs sync / boundary check
- `ml_conformance.ski` / `ml_bench_test`
