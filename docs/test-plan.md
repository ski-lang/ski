# Ski 测试框架计划

| 项 | 内容 |
| --- | --- |
| 状态 | 计划草案；`test!` / `std.test.equal!` 宏已移除，`std.test` 命名空间已空出 |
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

- 内部测试框架：`tests/ski/_support.ski`（`ts_test` / `ts_eq` / `ts_same` / `ts_true` / `ts_false` / `ts_contains` / `ts_error` / `ts_finish`，支持 `SKI_TEST_CASE` / `SKI_TEST_SKIP`）。
- 外层隔离与 golden：`tests/harness.py` 和 `tests/cases/*.py`。
- 语言已有 `std.assert.that!` / `std.assert.schema!`。
- `test!` / `std.test!` / `std.test.equal!` 宏已移除；目前没有 `std.test` 模块，也没有 `ski test` 子命令。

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
- `--jobs` 目前只接受 1；多进程并行尚未实现。
- 汇总后输出总报告，退出码：0 全过，1 有失败，2 runner 内部错误。
- 快照：默认与测试文件同目录，`SKI_SNAPSHOT_DIR` 可集中存放；`--update-snapshots` 显式更新。

## 7. 放在 std 还是 extras

建议先在 `extras/testing` 验证 API，再提升为 `std.test`：

- `std` 是内嵌源码，进入 std 意味着长期兼容承诺和文档维护；
- extras 已经在承载 `web`、`lru`、`fsm` 等试验性模块；
- runner 无论如何都在 CLI，不属于 std。

如果测试框架被证明是语言的基本能力，再迁移到 `lib/std/test.ski`，届时 `std.test` 这个名字已经空出。

## 8. 实施阶段

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P0 | 把 `_support.ski` 提炼成 `extras/testing` 原型 | 内部测试可用新 API |
| P1 | `ski test` MVP：发现、子进程、超时、TAP、退出码 | 示例模块一键回归 |
| P2 | 迁移 `tests/ski` 到新框架 | 内部套件全过 |
| P3 | matcher、fixture、分组、skip / only、快照 | 覆盖计划中的 API |
| P4 | 文档与 CI | `docs/stdlib.md` 或 `docs/tutorial.md` 有用户指南 |

## 9. 验收

- 内部测试套件通过 `std.test`（或 `extras/testing`）运行；
- runner 能隔离崩溃、超时和死循环；
- AST / VM 两种后端输出一致；
- Linux x86-64 与 macOS arm64 CI 通过；Linux aarch64 交叉 + QEMU；
- 文档示例可执行。

## 10. 当前状态

- P0–P3 已完成：`extras/testing` 库、`ski test` runner、内部套件适配层、延迟执行、fixture、分组、skip / only、快照、正则 matcher。
- P4 进行中：教程已加入测试章节；CI 通过现有 `ctest` 覆盖。
- 未做：`--jobs` 并行、旧 `ts_*` 调用点改名。
- `std.test` 提升暂缓，条件见第 7 节。

## 11. 开放问题

- 最终进入 `std` 还是长期留在 extras？
- 默认报告格式：TAP 还是 JSON？
- 快照文件命名与目录布局？
- 并行粒度：按文件，还是按 case？
- `t.call!` 是否值得保留，还是接受 `&self` 写回测试只能在内部套件做？
- 是否复用现有 `SKI_EXEC_BUDGET_MS` 作为单用例超时？
