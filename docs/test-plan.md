# Ski 测试框架计划

| 项 | 内容 |
| --- | --- |
| 状态 | **已实现**（P0–P4：`std.test` 库、`ski test` runner、fixture / matcher / 快照与并行子进程，见 §10）；旧 `test!` 宏已移除 |
| 关联 | [`stdlib.md`](stdlib.md)、[`thread-transfer.md`](thread-transfer.md)、[`aot-plan.md`](aot-plan.md) |

## 1. 目标

- 给用户模块一个统一的测试入口：注册用例、断言、分组、fixture、过滤、报告。
- 与 Ski 的错误模型一致（`result`、`fail` / `recover`、`on error`），不依赖异常。
- 提供进程隔离的 runner，保证崩溃、死循环、`std.sys.exit` 不会拖垮整次回归。
- 语言自身的测试套件成为第一个用户。

## 2. 非目标

- mocking / stub 库；
- 覆盖率统计；
- property-based testing；
- IDE / LSP 集成；
- 替代 `std.assert.that!` / `std.assert.schema!`（它们继续作为通用断言）。

## 3. 现状

- 内部测试框架：测试文件直接 `import std.test as check;`（`check` 避免与局部变量 `t` 冲突），旧的 `_support.ski` 适配层已删除。
- 外层隔离与 golden：`tests/harness.py` 和 `tests/cases/*.py`。
- 语言已有 `std.assert.that!` / `std.assert.schema!`。
- 旧 `test!` / `std.test!` / `std.test.equal!` 宏已移除；`std.test` 模块与 `ski test` 子命令已实现（P0–P4，见 §10）。

## 4. 分层

| 层 | 归属 | 职责 |
| --- | --- | --- |
| `std.test` | 库（脚本层） | 注册、分组、断言、matcher、fixture、skip / only、错误捕获、结果输出 |
| `ski test` | CLI 工具 | 发现、过滤、每文件子进程、超时、并行、报告格式、快照更新、退出码 |

库保持小、无副作用、可在同进程运行；runner 负责所有进程与环境管理。

## 5. API 草案

```ski
import std.test as t;

t.group("list") {
  t.before_each(func() { /* fixture */ });

  t.test("append", func() {
    t.expect(std.list.append([1], 2)).to_equal([1, 2]);
    t.expect([1, 2]).to_have_length(2);
    t.expect(1).to_be(1);              // 类型敏感：int 不是 float
    t.expect(1.0).to_close(1.001, 0.01);
    t.expect(func() { std.list.sort([1, "x"]); }).to_error("sort");
  });

  t.skip("platform-specific", func() { /* ... */ });
}
```

Matcher 初版：

```text
to_equal(value)           ==
to_be(value)              类型 + ==
to_be_true() / to_be_false() / to_be_null()
to_contain(item)
to_have_length(n)
to_close(value, epsilon)
to_error(message_fragment)
```

行为：

- `t.test(name, body)` 捕获 body 的意外错误（`std.result.capture`），记录失败后继续运行其他用例；
- `t.group(name, body)` 支持嵌套与 group 级 fixture；
- `t.skip` / `t.only` 与现有内部框架的语义一致；
- `t.finish()` 输出摘要并返回退出码；runner 通过环境变量选择 TAP / JSON；
- 失败信息带 `file:line:column` 和错误帧。

### 5.1 宏的保留范围

移除 `test!` 后，唯一值得保留的宏是「直接调用」形式，因为它需要调用点的左值语义：

```ski
t.call!(c.add, [2]).to_equal(3);   // 展开成 t.expect_direct(c.add(2)).to_equal(3)
```

`&self` 接收者写回和 `ref` 参数共享只有文本展开才能保留。普通表达式一律用 `t.expect(...)`，不再需要通用 `test!` 宏。

宏目前不能把任意 `expr` 字符串化，因此失败信息先依赖诊断位置；若以后扩展宏片段，再考虑把表达式源码写进报告。

## 6. runner

```text
ski test [paths...]
  --filter PATTERN
  --jobs N                 // 默认 min(cpu_budget, 文件数)
  --timeout MS             // 默认 60000，超时杀进程树
  --format tap|json|junit  // 默认 tap
  --update-snapshots
  --list
```

- 发现规则：显式路径优先；否则 `tests/**/*_test.ski`、`test_*.ski`。
- 每个测试文件一个子进程（`ski <file>`），父进程收集输出并以退出码判定结果。
- 子进程崩溃、超时、非零退出都记为失败，不影响其他文件。
- `--timeout` 是硬超时：到期后终止整个进程组 / Job Object，并强制收尾继承的管道。
- `--jobs N` 在同一个事件循环上并发运行最多 N 个子进程（默认 1）；每个文件仍是独立进程。
- 汇总后输出总报告，退出码：0 全过，1 有失败，2 runner 内部错误。
- 快照：默认与测试文件同目录，`SKI_SNAPSHOT_DIR` 可集中存放；`--update-snapshots` 显式更新。

## 7. 放在 std 还是 extras

已迁入 `std.test`（`lib/std/test.ski`）：

- `ski test` 已是正式 CLI 命令，测试 API 与它配套进入标准库；
- `extras/testing` 的验证阶段结束，extras 中不再保留副本；
- `std` 的兼容承诺从现在开始适用于该 API，后续修改需要按标准库规则处理。

## 8. 实施阶段

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P0 | 把 `_support.ski` 提炼成 `extras/testing` 原型 | 内部测试可用新 API |
| P1 | `ski test` MVP：发现、子进程、超时、TAP、退出码 | 示例模块一键回归 |
| P2 | 迁移 `tests/ski` 到新框架 | 内部套件全过 |
| P3 | matcher、fixture、分组、skip / only、快照 | 覆盖计划中的 API |
| P4 | 文档与 CI | `docs/stdlib.md` 或 `docs/tutorial.md` 有用户指南 |

## 9. 验收

- 内部测试套件通过 `std.test` 运行；
- runner 能隔离崩溃、超时和死循环；
- AST / VM 两种后端输出一致；
- Linux x86-64 与 macOS arm64 CI 通过；Linux aarch64 交叉 + QEMU；
- 文档示例可执行。

## 10. 当前状态

- P0–P3 已完成：`std.test` 库、`ski test` runner、内部套件适配层、延迟执行、fixture、分组、skip / only、快照、正则 matcher。
- P4 文档已完成：教程已加入测试章节；CI 通过现有 `ctest` 覆盖。
- `--jobs` 多进程并行已实现，旧 `ts_*` 调用点已迁移到 `std.test`。
- `std.test` 已迁入标准库（`lib/std/test.ski`）；`extras/testing` 协议原型结束，见 §7。

## 11. 已决事项

- `std.test` 已进入标准库，不再长期留在 extras。
- 默认报告格式为 TAP，同时支持 JSON / JUnit；runner 按文件并行，默认 `--jobs` 为 `min(CPU 预算, 文件数)`。
- 快照默认放在测试文件同目录，可用 `SKI_SNAPSHOT_DIR` 集中存放；`t.call!` 保留用于直接调用左值 / `&self` 写回测试。
- 单用例超时使用 `--timeout` 硬超时，并可复用 `SKI_EXEC_BUDGET_MS` 作为执行预算。
