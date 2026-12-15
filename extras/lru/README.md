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

`lru` 是值语义 LRU 容器，需要 `import lru.lru as lru;`：

```text
import std;
import lru.lru as lru;

let l = lru.new(2);
let r = lru.put(l, "a", 1);
l = r["lru"];
r = lru.put(l, "b", 2);
l = r["lru"];
r = lru.get(l, "a");       // a 变成最近使用
l = r["lru"];
r = lru.put(l, "c", 3);    // 淘汰 b
r["evicted"]               // {key: b, value: 2}
```

API：`new` / `get` / `peek` / `put` / `delete` / `has` / `keys` / `values` / `length` / `size` / `capacity` / `clear`。key 必须是合法 dict key（包括由合法 key 元素组成的 tuple/pair，以及字段递归可哈希或实现 `std.dict_key.DictHashable` 的 struct/enum）；`keys` / `values` 从最久未使用到最近使用排列。

`Lru` 是普通 struct（字段 `cap` / `map` / `order`），保持值语义：每次更新返回新值，旧值不变。因为不再是原生不透明类型，`kind_of` 返回 `"struct"`，JSON 会编码内部字段；跨线程传输按普通 struct 处理，函数 / heap 等特殊值不能嵌套在 LRU 字段中传输。单次更新 O(n)。
