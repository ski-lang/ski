# llm 示例：参考推理运行时

`llm.ski` 是 `std` 之外的参考实现，演示如何组合
`std.tensor` / `std.linalg` / `std.nn` 完成 forward 推理：

- 采样策略与惩罚：`top_k` / `top_p` / `min_p` / `typical` / n-gram /
  repetition / presence / frequency；
- KV cache：单层与多层、append、cached attention；
- `Transformer` 参考接线：embedding / position embedding / blocks /
  final norm / lm_head；
- `prefill` / `forward_cached` / `generate` / `generate_batch` /
  `generate_beam`。

## 定位

这是 **reference runtime**，不是完整 LLM 框架：

- 只做 forward，不包含训练 / autograd / optimizer；
- 不负责模型文件格式、权重加载、tokenizer；
- 不集成 CUDA / ONNX Runtime / llama.cpp；这些由插件或用户代码负责。

真实模型通常需要替换 `Transformer` 接线，但采样与 KV cache 可以直接复用。

## 使用

在示例目录中运行，或把 `llm.ski` 复制到项目内作为普通源码包：

```ski
import std;
import {Matrix, Vector} from std.linalg;
import llm;
```

## 测试

```text
../../build-wsl-jit/ski llm_test.ski
```

`llm_test.ski` 覆盖采样、KV cache、beam search、cached decode、
生成和低精度传播。
