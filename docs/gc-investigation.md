# GC heap-use-after-free 排查记录

状态：**未修复（open）**。本文记录复现方式、已确认事实和下一步，不包含运行时改动。

## 1. 复现

ASan 构建 + 强制 GC：

```bash
ASAN_OPTIONS=detect_leaks=0 SKI_GC_STRESS=1 \
  ./build-asan/ski examples/train/mlp.ski
```

更小的脚本（`std.train` + `std.grad`）：

```ski
// dict 样本 + collate + MLP + SGD/Adam，循环若干 epoch
```

- AST 与 VM 后端都会出现；
- 不开启 `SKI_GC_STRESS` 时，较早的复现脚本在约 50 个 epoch 后出现；
- `tests/ski/train.ski` 和 `tests/ski/grad.ski` 的 ASan 运行正常。

## 2. 已确认的事实

ASan 报告：

```text
heap-use-after-free
READ of size 4 in drain (src/interpreter/gc.cpp:174)   // switch (v->type)
freed by: freeval <- assign_symbol_direct <- run_param_op (StoreParam)
allocated by: dupval <- run_symbol_op (LoadName)
```

- 出错对象是 `value_work` 中的裸 `value_t *`；
- 它在 cycle collector 开始之前就已经被释放；
- 说明某个 GC root（scope symbol、upvalue cell、saved frame 等）里存在悬空指针。

## 3. 已缩小与已排除

能稳定触发（`SKI_GC_STRESS=1`）：

- `std.train.epoch` + `DataLoader(collate=dict 样本)` + MLP 损失（`relu`、两次
  `linear`、`mse_loss`）+ `SGD`/`Adam`。

以下单独运行均正常：

- 简单 ref 循环（`a.next = b; b.next = a`）；
- closure 捕获 ref 的循环；
- `collate` 单独循环；
- `DataLoader` + dict + collate 单独循环；
- 手动 `for` 循环 + dict batch + tape/backward/optimizer；
- `std.train.epoch` + dict batch + 单层 `linear`；
- 手动循环 + MLP + dict batch（不经 `epoch`/`DataLoader`）。

也就是说，触发条件比“某个单独操作”更复杂，至少需要
`epoch`/`DataLoader` 与更复杂的 MLP 图同时出现。

## 4. 相关代码线索

- `Executor::save_current_state` 把当前帧的 `open_upvalues`、`param_values`、
  `slot_values`、`param_symbols`、`slot_symbols` 等移动进 `SavedVmState`；
- 挂起帧被丢弃时，`SavedVmState` 的 vector 会被销毁；
- upvalue cell 既可能 `slot` 指向这些 vector 中的元素，也可能 `value` 持有值；
- `close_upvalue_cell` 会把 `*slot` 转移进 cell 并将 slot 置空；
- `Executor::~Executor` 会 `unwind_fast_frames()`，理论上应逐帧恢复并
  `close_upvalues()`；
- `assign_symbol_direct` 释放旧参数值，是 ASan 报告里的释放点。

## 5. 假设

最可能的方向：某个挂起帧/保存状态在被丢弃时，仍有 open upvalue cell 指向
已释放或将被释放的 slot 存储，或者某个 root 在值被替换后仍保留旧指针。
目前尚未证明是哪一条。

## 6. 下一步

1. 为 `SavedVmState` 的销毁增加断言/调试模式：销毁前检查
   `open_upvalues` 是否全部已 close；
2. 在 `mark_value` 中记录来源（scope / cell / container），定位悬空指针进入
   `value_work` 的路径；
3. 构造不依赖 fiber 栈切换的最小复现，避免 ASan 在 boost context 上的
   误报（当前另有一个 `sigaltstack` 相关的 stack-buffer-overflow 误报）；
4. 用 valgrind 或 GCC Debug 构建交叉验证。
