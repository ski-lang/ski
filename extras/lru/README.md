# lru example module

`extras/lru` contains the `lru` package that used to live in `std`.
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
import lru.lru as lru;
```

## API

`lru` 是可变 LRU 缓存，需要 `import lru.lru as lru;`：

```text
import std;
import lru.lru as lru;

let cache = lru.new(2);
cache.put("a", 1);
cache.put("b", 2);
cache.get("a");          // a 变成最近使用
cache.put("c", 3);       // 淘汰 b，返回 {key: b, value: 2}
cache.keys();            // 从最久未使用到最近使用
```

方法：`get` / `peek` / `put` / `delete` / `has` / `keys` / `values` /
`size` / `length` / `capacity` / `clear` / `snapshot`。另有
`lru.from_snapshot(s)` 恢复。

key 必须是合法 dict key（包括由合法 key 元素组成的 tuple/pair，以及字段递归
可哈希或实现 `std.dict_key.DictHashable` 的 struct/enum）。

## 结构与语义

- 内部是双向链表：`next` 为强 `ref`，`prev` 为 `weak`，没有引用环，不依赖 GC 环回收；
- key -> node 的映射放在闭包里，更新时不复制整张 dict；
- `get` / `put` / `delete` 为 O(1)，`keys` / `values` / `snapshot` 为 O(n)；
- `Cache` 含 `ref` 状态，**不能跨线程发送**；需要传递时用 `snapshot()` 得到普通值，
  在对端用 `from_snapshot()` 恢复；
- `snapshot()` 返回 `{"capacity": n, "entries": [[key, value], ...]}`，
  条目从最旧到最新，是普通值，后续缓存更新不会修改它。
