# fsm example module

`extras/fsm` contains the `fsm` package that used to live in `std`.
It is intentionally outside the standard library for now, so it can evolve
independently and later be published as a standalone package.

Add `extras` to the module search path:

```bash
SKI_PACKAGE_PATH=extras ./build/ski app.ski
# or
./build/ski -I extras app.ski
```

Application import:

```ski
import fsm.fsm as fsm;
```

## API

`fsm` 提供状态机定义、运行、撤销/重做和快照能力，需要 `import fsm.fsm as fsm;`：

```text
import std;
import fsm.fsm as fsm;

let m = fsm.define(0, func(state, event) { return state + event; });
let ctx = m.start();
ctx = m.run(ctx, [1, 2, 3]);
std.console.write(ctx.state);          // 6
std.console.write(fsm.history(ctx));   // [0, 1, 3, 6]
ctx = fsm.undo(ctx);       // state 3
ctx = fsm.redo(ctx);       // state 6
```

API：包级 `define` / `session`；`Machine` 方法 `initial` / `start` / `step` / `run`；包级 `history` /
`undo` / `redo` / `snapshot` / `restore`。

`Session` 是可变的便捷包装（内部 ref 持有 Context），适合长期运行的状态机：

```ski
let s = fsm.session(m);
s.step(2);              // 原地推进
s.state();              // 当前状态
s.undo(); s.redo();
s.run([1, 2]);
s.history(); s.snapshot(); s.restore(snap);
```

`Context` 仍然是值类型，可快照、可跨线程（通过 snapshot）；`Session` 含 ref 状态，
只在当前线程使用。

`Machine` 的操作是满足 `fsm.MachineApi` 的方法：`initial` / `start` / `step` / `run`，
也是唯一入口；包级 `fsm.initial` / `fsm.start` / `fsm.step` / `fsm.run` 已移除。函数参数
可标注 `m: fsm.MachineApi` 做类型检查；原来的 callable 字段已改为包私有 `_` 字段。
`Context` 的 `history` / `undo` / `redo` / `snapshot` / `restore` 保持包级函数形式。

`define(initial, step[, on_transition])` 支持可选的转换回调；enum / struct 状态会校验 `step` 返回值仍是同一类型。历史表是值语义：首次写入可能复制一次 O(history)，之后唯一持有，单步均摊 O(1)；批量 `run` 在单次调用内完成，整体 O(events + history)。`undo` / `redo` 使用 deque 作为 redo 栈，均摊 O(1)；`history` / `snapshot` 为 O(history)。

`snapshot` 返回普通 dict，可 JSON 持久化；`restore` 重建历史并校验。枚举状态在 JSON 往返时通过 `std.enum.decode` 自动恢复：

```text
import std;
let json = std.json.stringify(fsm.snapshot(ctx));
ctx = fsm.restore(std.json.parse(json));
```

struct 状态可以传解码回调：

```text
import std;
ctx = fsm.restore(std.json.parse(json), func(v) {
  return std.struct.decode(v, "S");
});
```
