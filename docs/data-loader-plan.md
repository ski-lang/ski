# DataLoader 与训练编排计划

状态：**计划（未实现）**。本文件只冻结设计与阶段划分，不包含代码变更。

目标：为 `std.grad` 训练提供薄层的数据加载与训练编排，同时避免把框架逻辑塞进
`std.grad` 本身。

## 1. 范围

### 纳入

- 数据集协议与最常用的内存数据集；
- batch / shuffle / map / collate；
- 可迭代的 `DataLoader`（可选异步预取）；
- `train_epoch` / `evaluate` / checkpoint 辅助；
- 一个完整示例（MLP 或 CNN）。

### 非目标

- 复刻 PyTorch 的 `Dataset` / `DataLoader` 生态；
- 隐藏 tape 的“模型对象”或全局单例；
- 在框架层做原地参数更新；
- 内置线程池或默认并行加载；
- 特定数据集格式（COCO、HuggingFace 等）的绑定；
- 分布式训练。

## 2. 分层

```text
std.grad       autograd、优化器、checkpoint（保持现状）
std.train      数据集、DataLoader、训练编排（新，薄）
examples/      模型与数据集示例
```

模块名定为 `std.train`，避免 `std.data` 这类过于通用的名字；如果之后数据集
部分变大，可以像 `std.nn` 一样拆成 `lib/std/train/*.ski` 子文件，对外仍是
`std.train`。

## 3. API 草案

### 3.1 数据集协议

```ski
proto Dataset[T any] {
  func length(self): int;
  func get(self, index: int): T;
}
```

需要的实现：

```ski
struct TensorDataset {
  values: list;
}
```

- `values` 可以是 `list[tensor]`、`list[dict]` 或 `dict[string, tensor]`；
- `get(i)` 返回第 i 个样本（tensor / dict / list）。

### 3.2 组合函数

```text
train.batch(iterable, batch_size, drop_last = false) -> generator[list]
train.shuffle(iterable, seed = 0) -> generator
train.map(iterable, fn) -> generator
train.collate(samples) -> any        // 递归拼接 list/dict 中的 tensor
train.stack(tensors) -> tensor      // unsqueeze + concat
```

规则：

- `shuffle` 使用显式 seed 的 Fisher–Yates，保证可复现；
- `batch` 对 tensor 用 `unsqueeze` + `concat` 拼成 `[B, ...]`，不逐元素复制；
- `collate` 对 dict 按 key 递归，对 list 按位置递归；
- `drop_last`、空数据集、最后一个不完整 batch 要有明确规则。

### 3.3 DataLoader

```ski
struct DataLoader {
  dataset: any;
  batch_size: int = 32;
  shuffle: bool = true;
  seed: int = 0;
  drop_last: bool = false;
  collate: func = null;
}
```

迭代语义：

```ski
for (let batch in loader) { ... }
```

- 默认产出 `list[T]`；提供 `collate` 时产出其返回值；
- `shuffle` 每个 epoch 用 `seed + epoch` 重新排列；
- 不在 loader 内默认开线程。

## 4. 训练编排

### 4.1 训练循环

```text
train.epoch(loader, parameters, optimizer, loss_fn)
  -> [epoch_loss, optimizer]

train.evaluate(loader, parameters, loss_fn) -> dict
```

`loss_fn(parameters, batch) -> Var`（或 `[loss, metrics]`）负责：

1. 建 tape；
2. `bind` 参数；
3. 前向；
4. 损失。

`epoch` 只负责：

1. 遍历 batch；
2. 建 tape / bind；
3. forward + loss；
4. `backward`；
5. `clip_grad_norm`；
6. `*_step`；
7. 累积指标（可直接用 `std.metrics`）。

### 4.2 Checkpoint

统一为一个 dict：

```ski
{
  "parameters": std.nn.state_dict_tensors(model),
  "optimizer": grad.adam_state_dict(optimizer),
  "step": step,
  "metrics": { ... }
}
```

- tensor 值用 `std.tensor.to_bytes` 持久化；
- 元数据用 `std.json`；
- 加载时重建参数与优化器状态。

## 5. 数据预取与并行（D2 之后）

- I/O 预取：`std.fs` 异步接口 + fiber（`launch` / `await`）；
- 解码/增强并行：`std.thread` / `std.worker`，只传数据快照
  （tensor / bytes），不要传 `ref` 或 tape；
- 先用同步 loader，等真实管线出现瓶颈再加。

## 6. 阶段

### D1：数据集与 batch 组合（已完成）

- `Dataset` 协议、`TensorDataset`；
- `batch` / `shuffle` / `map` / `collate` / `stack`；
- 单元测试：空数据集、不完整 batch、dict/list 样本、seed 可复现。

验收：能把 `list[tensor]` 或 `list[dict]` 稳定地喂给训练循环。

D1 验收记录：

- 模块 `std.train`（compute 层，`lib/std/train.ski`）已注册；
- 实现 `Dataset` proto、`TensorDataset`（含 `iter`）、`batch`、`shuffle`
  （确定性 LCG + Fisher–Yates）、`map`、`stack`、`collate`；
- `tests/ski/train.ski` 6 个用例覆盖数据集越界、batch 保留/丢弃最后一批、
  seed 可复现、惰性 map、stack shape、dict/list 嵌套 collate；
- AST / VM / JIT 一致。

### D2：DataLoader（已完成，异步预取除外）

- `DataLoader` struct 与迭代器；
- `seed + epoch` 的 shuffle；
- `drop_last`；
- 可选异步预取（fiber 版本）。
- 测试：迭代顺序、可复现性、预取关闭/开启结果一致。

D2 验收记录：

- `DataLoader { dataset, batch_size = 32, shuffle = true, seed = 0,
  drop_last = false, collate = null, epoch = 0 }`；
- `iter()` 产出 batch，`shuffle` 使用 `seed + epoch`，`collate` 可选；
- `with_epoch(e)` / `next_epoch()` 返回新 loader（值语义）；
- `tests/ski/train.ski` 7 个用例：分批判、drop_last、seed 可复现、
  不同 epoch 不同序、全量覆盖、collate、空数据集、非法 batch_size；
- AST / VM / JIT 一致；
- 异步预取延后：需要 fiber + 队列的具体设计，等真实 I/O 管线出现瓶颈再做。

### D3：训练编排与 checkpoint（已完成）

- `train_epoch` / `evaluate`；
- checkpoint 保存/恢复（参数 + 优化器 + step）；
- 指标汇总。
- 测试：断点续训后参数与优化器状态一致。

D3 验收记录：

- `std.grad` 新增通用入口 `optimizer_parameters`、`optimizer_step`、
  `optimizer_state_dict`、`optimizer_from_state_dict`（按运行时类型分派
  `SGD` / `Adam`）；
- `std.train.epoch(loader, optimizer, loss_fn, max_norm = 0.0)` 返回
  `[mean_loss, optimizer]`；`loss_fn(tape, variables, batch)` 负责建图和损失；
- `std.train.evaluate(loader, optimizer, loss_fn)` 返回
  `{"loss", "batches"}`；
- `save_checkpoint` / `load_checkpoint` 保存参数、优化器状态、step、metrics；
- `tests/ski/train.ski` 8 个用例：MLP 训练 loss 下降、evaluate、checkpoint
  往返后参数/一阶矩/step 一致、通用 optimizer 访问器；
- AST / VM / JIT 一致。

### D4：示例（已完成）

- 一个 MLP 或小型 CNN；
- 使用 TensorDataset + DataLoader + Adam；
- 记录 loss/accuracy；
- 文档与基准。

D4 验收记录：

- 新增 `examples/train/`：
  - `mlp.ski`：dict 样本 + `collate` + 批次大小 2 + 每个 epoch
    `next_epoch()`；
  - 使用 Adam 训练 300 步，打印初始/周期 loss、最终 loss、evaluate 和
    checkpoint 恢复后的 `w2`；
  - `README.md` 说明运行命令（无外部依赖）。
- 输出在 AST / VM / JIT 下完全一致，loss 从约 5.9 降到 `1e-3` 以下。

已知问题：`examples/train/mlp.ski` 在 ASan + `SKI_GC_STRESS=1` 下会触发
cycle collector 的 heap-use-after-free（`gc.cpp` 的 `drain`）。已在
`std.grad` + MLP + `DataLoader` 的组合上复现，AST 与 VM 后端都出现；
普通运行和 `tests/ski/train.ski` 的 ASan 运行正常。该问题更像运行时的潜在
GC 缺陷，需要单独的排查任务，暂不阻塞本示例。

## 7. 测试矩阵

| 维度 | 用例 |
|---|---|
| 数据集 | 空、单样本、多样本、dict 样本 |
| batch | 整除、不整除、drop_last、batch_size > 长度 |
| shuffle | 相同 seed 可复现、不同 epoch 不同序 |
| collate | tensor、dict、list、混合 |
| loader | 迭代次数、最后一个 batch、预取开关一致 |
| 训练 | loss 下降、参数更新、梯度裁剪 |
| checkpoint | 保存-恢复后下一步一致 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、docs sync |

## 8. 风险与对策

| 风险 | 对策 |
|---|---|
| 框架过度设计 | 只做薄层，先 D1 |
| tensor 拼接复制过多 | 使用 view + concat，一次成批 |
| 线程与 ref/tape 冲突 | 只跨线程传数据快照 |
| shuffle 不可复现 | 显式 seed，测试固定 |
| checkpoint 格式漂移 | 带版本字段，复用 `state_dict` 约定 |
| 与 `std.grad` 耦合 | 训练编排只调用公开 grad API |

## 9. 验收标准

- `list[tensor]` / `list[dict]` 数据集可稳定分 batch；
- shuffle 可复现；
- `train.epoch` 能配合 `std.grad` 优化器完成训练；
- checkpoint 保存-恢复后训练可继续；
- AST / VM / JIT 一致；
- ASan/UBSan、docs sync 通过。

## 10. 优先级

```text
只喂数据       D1
大数据集/预取  D2
断点续训       D3
完整示例       D4
```

D1 是最高性价比：不需要新线程、不需要新格式，就能把现有 tensor 数据接进
`std.grad`。
