# Ski 示例

这个目录集中存放可运行的特性示例。每个子目录对应一个主题，包含简短说明和
可以直接执行的 `.ski` 文件。测试代码仍然放在 `tests/`，但测试可以引用这里的
示例，避免同一份用法在两处漂移。

## 当前示例

- [`mysql/`](mysql/README.md)：用真实 MySQL/MariaDB C client 验证 native
  module / plugin ABI，演示源码形式 module 的 `ski get` / `ski build`、
  ABI v2 异步 `query_async` 和 ABI v3 `new_string_len`；
- [`http/`](http/README.md)：`std.http` 服务端的最小可运行示例，演示线程池
  / 进程池两种模式和 Linux/BSD、Windows、macOS 的选择建议；
- [`server/`](server/README.md)：通用 server host 的自定义协议示例。
- [`llm/`](llm/README.md)：LLM 推理参考运行时，演示采样、KV cache、
  beam search 与 Transformer 接线（不是生产推理引擎）。
- [`train/`](train/README.md)：用 `std.train` 的 `TensorDataset` /
  `DataLoader` / `epoch` 配合 `std.grad` 的 Adam 训练一个小 MLP，含
  evaluate 与 checkpoint 往返。
- 可复用的库模块位于仓库根目录的 [`extras/`](../extras/README.md)：
  `web`、`graph`、`lru`、`fsm`、`auth`。

## 新增示例约定

- 目录名使用小写短名，例如 `mysql/`、`concurrency/`、`ffi/`；
- 每个示例至少包含 `README.md` 和一个可运行的 `.ski` 入口；
- README 写明运行命令、需要的外部依赖和相关环境变量；
- 需要数据库、网络服务或原生库的示例要说明如何在没有服务时跳过；
- 后续语言特性、标准库模块、并发、网络、FFI / native module 的用法都优先在
  这里补充示例，再由 `tests/` 中的回归测试引用或验证。
