# std.grad 支持扩展计划（S 系列）

状态：**S1–S5 已实现**。

目标：补齐 `std.grad` 在 CNN / 归一化 / 保存恢复上的常见缺口。本文件先冻结
S0 契约，随后记录 S1、S2 的实现与验收。

## S0：契约

### 范围

| 阶段 | 内容 |
|---|---|
| S1 | `conv1d`、`avg_pool2d` |
| S2 | `batch_norm`、`group_norm`、`instance_norm` |
| S3 | `conv_transpose2d` |
| S4 | 优化器状态序列化 |
| S5 | 文档、基准、全量验证 |

### 语义

- `conv1d(x, weight, bias = null, stride = 1, padding = 0, dilation = 1,
  groups = 1)`：
  - `x` 为 `[N, C, L]`，`weight` 为 `[OC, C/groups, K]`；
  - 通过 `reshape` 提升为 2D 卷积（`[N, C, 1, L]`、`[OC, IC, 1, K]`），
    复用 `conv2d` 的 stride / padding / dilation / groups 语义；
  - 结果 reshape 回 `[N, OC, Lout]`。
- `avg_pool2d(x, kernel, stride = 1, padding = 0)`：
  - 与 `std.nn.avg_pool2d` 一致：只对窗口内有效的元素求平均，padding
    位置不计入分母；窗口内没有有效元素时为 `0`；
  - 反向把梯度均分到窗口内每个有效位置。
- `batch_norm(x, mean, variance, weight = null, bias = null, eps = 0.00001)`：
  - `x` 为 rank-2 `[N, C]` 或 rank-4 `[N, C, H, W]`；
  - `mean` / `variance` 是长度 `C` 的常量（不参与求导）；
  - 可选 `weight` / `bias` 是 `Var`，需要求导；
  - 与 `std.nn.batch_norm` 前向一致。
- `group_norm(x, num_groups, weight = null, bias = null, eps = 0.00001)`：
  - `x` 为 rank-4；
  - 对每个样本、每个 group（`C / groups` 个通道 × 空间）归一化；
  - 可选 `weight` / `bias` 按通道仿射。
- `instance_norm(x, weight = null, bias = null, eps = 0.00001)`：
  - 等价于 `group_norm(x, C, ...)`。

### 通用约束

- 只支持 `f32` / `f64` 实数 tensor；
- 同一运算的 `Var` 必须属于同一 tape；
- 前向与 `std.nn` 对应函数一致（在 `std.nn` 支持相同参数的范围内）；
- 每个新 op 都要有有限差分测试；
- AST / VM / JIT 行为一致。

### 错误

| 场景 | kind |
|---|---|
| rank 不匹配 | `tensor.rank` |
| shape / 统计量长度不匹配 | `tensor.shape_mismatch` |
| groups 不能整除 channels | `tensor.shape_mismatch` |
| 非 f32/f64 | `tensor.unsupported_dtype` |
| 跨 tape | `grad.tape_mismatch` |

### 非目标

- `f16` / `bf16` / 复数 / 量化 dtype 的求导；
- 分布式训练；
- dataloader / 训练框架；
- `conv_transpose2d` 以外的卷积变体。

## S1：conv1d + avg_pool2d（已完成）

- `conv1d` 通过可微 `reshape` 组合到 `conv2d`，自动继承 stride / padding /
  dilation / groups / bias 的反向能力；
- `avg_pool2d` 记录每个窗口的有效元素数，反向均分散射；
- 测试：与 `std.nn` 前向对照 + `dx` / `dw` 有限差分；
- `tests/ski/grad.ski` 用例通过（AST / VM / JIT）。

## S2：归一化求导（已完成）

- `batch_norm`：
  - 内部展平为 `[N, C, M]`，按通道归一化；
  - 反向 `dx = g·γ/denom`，`dγ = Σ g·xhat`，`dβ = Σ g`；
- `group_norm`：
  - 展平为 `[N, G, D]`，组内均值/方差；
  - 反向使用组内 `mean(dxhat)` 与 `mean(dxhat·xhat)` 修正项；
  - `dγ` / `dβ` 按通道汇总；
- `instance_norm` 复用 `group_norm(x, C, ...)`；
- 测试：与 `std.nn` 前向对照 + `dx` / `dγ` 有限差分；
- `tests/ski/grad.ski` 共 45 个用例通过（AST / VM / JIT）。

## S3：conv_transpose2d（已完成）

- `conv_transpose2d`：
  - 前向按 `oh = ih*stride + kh*dilation - padding` 散射；
  - `stride = 1` 使用 `_add_region` 切片累加；其他 stride 使用标量索引散射
    （正确但更慢）；
  - 反向 `stride = 1` 按 `(kh, kw)` 用批量矩阵乘计算 `dx` / `dw`；
    其他 stride 使用标量索引累加；
  - `groups > 1` 通过可微 `slice` / `concat` 组合；bias 通过 `add` /
    `broadcast_to` 组合，因此 bias 梯度自动可用；
  - 支持 `output_padding`（只影响输出 shape 与边界）。
- 测试：与 `std.nn.conv_transpose2d` 前向对照，`dx` / `dw` / `db` 有限差分，
  覆盖 stride 1、stride 2、groups 2；`tests/ski/grad.ski` 共 46 个用例。

## S4：优化器状态序列化（已完成）

- 新增 `sgd_state_dict` / `sgd_from_state_dict`、
  `adam_state_dict` / `adam_from_state_dict`；
- state dict 是普通 dict：`kind`、超参数、`parameters`、
  `velocity` / `first_moment` / `second_moment`、Adam 的 `steps`；
- 加载时校验 `kind`、必填字段、`steps` 为 int，以及状态 tensor 与参数
  的 shape 一致；
- 测试：Adam / SGD momentum 的保存-恢复后下一步结果一致；缺失字段和
  shape 不匹配报错；`tests/ski/grad.ski` 共 47 个用例。

## S5：最终验证（已完成）

- 修复 attention 反向的广播错误：`softmax` 修正项原先广播到输出梯度 `g`
  的 shape，而不是 `dp`（`[Lq, Lk]`）；当 key 数量与 value 维度不同时才会触发。
  新增非方阵 attention 回归测试；
- `tests/ski/grad.ski` 共 48 个用例，AST / VM / JIT 全部通过；
- ASan 下 `grad` 测试通过；
- TSan 套件 5/5 通过；
- 全量 `ctest` 通过；
- docs sync 通过；
- 基准（RelWithDebInfo，前向 + 反向）：

  | 场景 | 耗时 |
  |---|---:|
  | `conv2d` 4×8×16×16，stride 2，20 次 | 416 ms |
  | causal `attention` 16×32，30 次 | 10 ms |
  | `group_norm` 8×16×8×8，4 groups，30 次 | 29 ms |

