# test example module

`extras/testing` contains a small test framework prototype: case registration,
expectation matchers and a summary with an exit code.

Add `extras` to the module search path:

```bash
SKI_PACKAGE_PATH=extras ./build/ski app.ski
# or
./build/ski -I extras app.ski
```

Application import:

```ski
import testing.test as t;

t.test("append", func() {
  t.expect(std.list.append([1], 2)).to_equal([1, 2]);
});

t.test("errors", func() {
  t.expect(func() { std.list.sort([1, "x"]); }).to_error("sort");
});

t.skip("platform specific", func() { });

std.sys.exit(t.finish());
```

## API

```text
t.test(name, body)
t.only(name, body)
t.skip(name[, body])
t.group(name, body)
t.before_each(hook)
t.after_each(hook)
t.before_all(hook)
t.after_all(hook)

t.expect(value).to_equal(expected)
t.expect(value).to_be(expected)       // 类型 + 相等
t.expect(value).to_be_true()
t.expect(value).to_be_false()
t.expect(value).to_be_null()
t.expect(value).to_contain(item)      // string / list / dict key / 可迭代值
t.expect(result).to_be_ok()
t.expect(result).to_be_err()
t.expect(value).to_match(pattern)
t.expect(value).to_have_length(n)
t.expect(value).to_close(expected[, epsilon])
t.expect(thunk).to_error([fragment])

t.fail(message)
t.snapshot(name, value)
t.equal(got, want)
t.same(got, want)
t.is_true(value)
t.is_false(value)
t.contains(text, fragment)
t.error(thunk[, fragment])

t.finish(): int                      // 输出摘要并返回退出码
```

过滤沿用 `SKI_TEST_CASE`、`SKI_TEST_SKIP`、`SKI_TEST_SKIP_PREFIX`。

## runner

```bash
ski test [path ...]
  --filter PATTERN
  --timeout MS
  --format text|tap|json|junit
  --update-snapshots
  --list
```

快照默认写在测试脚本旁边（`<script>.<name>.snap`）；设置 `SKI_SNAPSHOT_DIR`
可集中存放。`--update-snapshots` 让子进程重写快照。

每个测试文件在独立子进程中运行；`--timeout` 是硬超时，超时直接终止子进程。
`--jobs` 目前只接受 1，进程池尚未实现。快照与并行见 `docs/test-plan.md`。
