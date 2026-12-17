# std.train 示例

用 `std.train` 的 `TensorDataset` / `DataLoader` / `epoch` 配合 `std.grad` 的
Adam 优化器训练一个小 MLP。

## 运行

```bash
./build/ski examples/train/mlp.ski
```

不需要外部依赖或服务。

## 说明

- 样本是 dict（`{"x": ..., "y": ...}`），`DataLoader` 的 `collate` 会把它们
  拼成批次 tensor；
- 每个 epoch 通过 `loader.next_epoch()` 推进 shuffle 的 seed；
- 训练结束后演示 `evaluate`、`save_checkpoint` / `load_checkpoint`；
- 输出包含每 50 步的 loss、最终 loss、评估 loss 和恢复后的 `w2`。

预期：loss 从约 5.9 降到 1e-3 以下。
