# Attention 融合计划（flash 式分块）

| 项 | 内容 |
| --- | --- |
| 状态 | 阶段 A：设计 |
| 关联 | [`tensor-interface-plan.md`](tensor-interface-plan.md)、[`ml-inference-plan.md`](ml-inference-plan.md)、[`stdlib.md`](stdlib.md) |
| 定位 | 用分块 + online softmax 消除 `S×S` 中间矩阵；v1 面向推理，反向设计记录在 7 节 |

## 1. 目标与非目标

目标：

- 峰值内存从 `O(H·S²)` 降到 `O(H·S·D + S·H)`；
- 长序列（`S >= 512`）减少内存往返与临时分配；
- 语义与现有脚本 attention 一致（容差内）。

非目标（v1）：

- 不做训练用的融合反向（见 7 节）；
- 不做 f16/bf16 的 flash 内核（先用 f32/f64，后续按需）；
- 不改 `std.nn.attention` 的公开签名。

## 2. 现有语义

`nn.attention_batch(query, key, value, causal = false, mask = null, causal_offset = 0)`：

```text
query [B, Sq, D], key [B, Sk, D], value [B, Sk, D]
scores = query @ keyᵀ / sqrt(D)
scores = scores + mask          // mask 为 Matrix [Sq, Sk]，加性
causal: scores[q, t] = -inf when t > q + causal_offset
probs = softmax(scores, last dim)
out = probs @ value             // [B, Sq, D]
```

`nn.multi_head_attention_batch` 在此基础上重复 head 的映射（含 GQA/MQA）。

## 3. 新 native API

```text
tensor.attention(query, key, value[, mask[, scale[, causal[, causal_offset]]]])
  -> tensor

query [B, Sq, D], key/value [B, Sk, D]   // B 可合并 batch*heads
mask:  null 或 [Sq, Sk] 加性 Matrix（广播到 B）
scale: null -> 1/sqrt(D)
causal: bool, causal_offset: int
```

约定：

- 输出 `[B, Sq, D]`，dtype 与输入一致；
- 非连续输入先连续化；
- 越界/形状错误使用 `tensor.shape_mismatch` / `tensor.rank`；
- GQA/MQA 留在脚本层（按 head 切片后调用），原生 op 只处理同 head 的 `B` 维。

## 4. 数值契约

- online softmax 为数值稳定算法，结果与两趟 softmax **在容差内一致**：
  - f32：相对误差 ≤ 1e-5；
  - f64：相对误差 ≤ 1e-12；
- 契约写入 `docs/stdlib.md`；
- 标量参考实现保留（`SKI_SIMD=OFF` 与单元测试使用）。

## 5. 分块算法（前向）

按 query 行分块（`Br`），对每个 query 块：

```text
m = -inf (Br), l = 0 (Br), O = 0 (Br × D)
for kv 块 [Bc]:
    S  = Q_block @ K_blockᵀ * scale          // Br × Bc
    S += mask 片段
    if causal: 越界元素置 -inf
    m_new = max(m, rowmax(S))
    p     = exp(S - m_new)
    alpha = exp(m - m_new)
    l     = l * alpha + rowsum(p)
    O     = O * alpha + p @ V_block
    m     = m_new
O /= l
```

- 工作集：`Br×Bc`（分数块）、`Br×D`（累加器）、`Bc×D`（K/V 块）；
- 分块参数建议 `Br = 64`、`Bc = 64`（按 D 调整），后续可按基准调优；
- 行块之间可并行（复用 `tensor_parallel`）；
- AVX2 内核先做 f32/f64，NEON 后续。

## 6. 掩码

- `mask` 为加性矩阵 `[Sq, Sk]`（与现有语义一致），可为 null；
- `causal` 在加 mask 之后应用（与现有实现顺序一致）；
- `causal_offset` 语义与 `nn.attention_batch` 相同；
- 块内掩码逐元素应用，不额外物化。

## 7. 反向传播（设计，不进入 v1 实现）

标准 flash 反向需要前向保存：

```text
O   [S, D]        输出
L   [S]           logsumexp（每行）
```

以及输入 `Q, K, V` 和上游梯度 `dO`。每个块：

```text
D_i = rowsum(dO_i ∘ O_i)                // 每行一个标量
S   = Q Kᵀ * scale                     // 重算，不保存
P   = exp(S - L)                      // 重算
dV += Pᵀ dO
dP  = dO Vᵀ
dS  = P ∘ (dP - D_i)                  // 行广播
dQ += dS K
dK += dSᵀ Q
```

内存同为 `O(S·D)`（不保存 `P`，反向时重算）。

在本仓库的落地路线：

| 路线 | 做法 | 评价 |
| --- | --- | --- |
| A（v1 推荐） | 训练继续用脚本 attention，`std.grad` 自动求导；融合 op 仅用于推理 | 零额外工作，训练语义不变 |
| B | 在 `std.grad` 为 `tensor.attention` 注册自定义反向规则，调用原生 `tensor.attention_backward` | 需要 grad 的 native-op 反向扩展；建议在 v1 之后 |
| C | 训练也用融合前向 + 脚本反向 | 不推荐：前向融合的收益会被反向的物化抵消 |

v1 选择 A，并在文档中注明；B 的前置是给 `std.grad` 增加“native op 反向注册表”。

## 8. 阶段

| 阶段 | 内容 | 量级 |
| --- | --- | --- |
| A | 本设计文档 | 1–2 天 |
| B | 标量参考 `tensor.attention` + 差分测试 | 2–3 天 |
| C | AVX2 分块内核（f32/f64，causal/padding） | 3–5 天 |
| D | bias mask、行块并行、GQA 脚本层适配 | 2–3 天 |
| E | 基准与内存测量（S=512/1024/2048/4096） | 1–2 天 |
| F | NEON | 2–3 天 |
| G | 反向：原生 `tensor.attention_backward` 参考实现 + 有限差分测试；`std.grad` 的 native-op 注册表（`native_op` / `register_native_backward`）与 `grad.attention_native` 规则已落地 | 1 周 |

## 9. 测试矩阵

- 差分：与脚本 attention 对比（随机 Q/K/V、不同 `Sq/Sk/D/B`）；
- 掩码：无掩码、加性 mask、causal、causal + offset、两者组合；
- 边界：`S=0/1`、`D=1`、`Sk != Sq`；
- dtype：f32、f64、f16（走通用路径）；
- SIMD 级别：`scalar` vs `avx2` vs `SKI_SIMD=OFF`；
- 内存：峰值 RSS 对比（4096 长度时脚本实现不可行的证据）；
- 基准：S = 512 / 1024 / 2048 / 4096，D = 64 / 128，H = 8 / 32。

### 阶段 E 实测（2026-12-24，WSL，H=8，D=64，causal，f64）

耗时（`tensor.attention`）：

| S | 时间 |
| ---: | ---: |
| 512 | 7 ms |
| 1024 | 22 ms |
| 2048 | 75 ms |
| 4096 | 287 ms |

峰值 RSS：

| 负载 | 峰值内存 |
| --- | ---: |
| 原生，S=4096 | 78.7 MB |
| 脚本 `attention_batch`，S=512 | 513.9 MB |

结论：

- 原生版本在 8× 序列长度下只用 1/6.5 的内存；
- 脚本版本 S=4096 的理论分数矩阵为 `2 × 8 × 4096² × 8 B ≈ 2.1 GB`（再加 list 开销，按 S=512 实测比例约 15×，实际不可行）；
- 耗时随 `S²` 增长符合 attention 的计算量，但常数很小（4096 长度 < 0.3 s）。


## 10. 风险

- 掩码与 causal offset 的语义偏差 → 差分测试覆盖所有组合；
- online softmax 的重缩放引入容差差异 → 明确契约、不用逐位比较；
- 分块参数与缓存行为依赖机器 → 基准驱动调优，不做硬编码承诺；
- 反向若后续推进，需要先扩展 grad 的 native-op 反向机制。
