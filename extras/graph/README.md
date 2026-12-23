# graph example module

`extras/graph` contains the `graph` package that used to live in `std`.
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
import graph.graph as graph;
```

## API

`graph` 提供有向图和常用算法：

```text
import std;
import graph.graph as graph;

let g = graph.new();
let r = graph.add_node(g, "a");
g = r["graph"];
let a = r["id"];

r = graph.add_node(g, "b");
g = r["graph"];
let b = r["id"];

r = graph.add_edge(g, a, b, "next", 1);
g = r["graph"];

graph.bfs(g, a)               // [1, 2]
graph.topo_sort(g)            // {ok: true, order: [1, 2]}
graph.has_cycle(g)            // false
graph.path(g, a, b)           // {ok: true, path: [1, 2]}
graph.shortest_path(g, a, b)  // {ok: true, path: [1, 2], cost: 1}
graph.components(g)           // [[1, 2]]
graph.reverse(g)              // 反向图
graph.subgraph(g, [a])        // 指定节点子图
graph.to_dot(g)               // Graphviz 文本
```

API：`new` / `add_node` / `add_nodes` / `remove_node` / `has_node` / `get_node` / `set_node` / `node_count` / `edge_count` / `node_ids` / `nodes` / `add_edge` / `add_edges` / `from_edges` / `remove_edge` / `edges` / `neighbors` / `bfs` / `dfs` / `topo_sort` / `topo_sort_result` / `has_cycle` / `path` / `path_result` / `shortest_path` / `shortest_path_result` / `components` / `reverse` / `subgraph` / `to_dot` / `in_degree` / `out_degree` / `degree` / `is_bipartite` / `strongly_connected_components` / `to_dict` / `from_dict`。

图值是包内导出的 `graph.Graph` struct，边记录是 `graph.Edge`（`from` / `to` / `tag` / `weight`）；两者都按值语义返回，`graph.new()` 构造空图。

`add_nodes(g, values)` 返回 `{graph, ids}`；`add_edges(g, edges)` 批量添加 `[from, to[, tag[, weight]]]`；`from_edges(count, edges)` 直接构造 1..count 节点的图。批量入口只触发一次 COW，O(V+E)。

`add_node` / `add_edge` 返回 `{graph, id}`；`add_edge(g, from, to, tag = "", weight = 1)`，`weight` 必须非负；删除节点会级联删除相关边；边标签字段是 `tag`。`shortest_path(g, from, to, weight_fn = null)` 默认用边权重，也可传 `func(edge) -> number`。

`topo_sort` / `path` / `shortest_path` 的旧 dict envelope 形式保持不变。另提供返回内置泛型
`result[T, error]` 的入口：`topo_sort_result(g)` 与 `path_result(g, from, to)` 返回
`result[list[int], error]`，`shortest_path_result(g, from, to[, weight_fn])` 返回
`result[PathResult, error]`（`PathResult { path: list[int], cost: number }`）。用
`std.result.is_ok` / `std.result.value` / `std.result.error` 访问；只在内嵌包里增加包装，不改变
运行时 ABI。

性能提示：`add_node` / `add_edge` 每次为值语义复制对应 dict（O(V) / O(E)/次），大图请用 `add_nodes` / `add_edges` / `from_edges` 批量构造；`remove_node` 现在是单次重建边表 O(E)；`bfs` / `dfs` / `topo_sort` / `path` / `components` 会先构建一次邻接表，遍历为 O(V+E)，`shortest_path` 使用最小堆，O((V+E) log V)，单次 `neighbors` 仍扫描全部边 O(E)。

## Builder（大图可变构建）

```ski
let b = graph.builder();
let a = b.add_node("a");
let c = b.add_node("c");
b.add_edge(a, c);
b.adjacency();      // 带缓存，变更后自动失效
let g = b.build();  // 普通、可跨线程的 Graph 快照
b.remove_node(a);   // 不影响已 build 的图
```

`Builder` 内部用 ref 状态与闭包持有 nodes / edges，单次更新 O(1)，不会像值语义入口那样整表复制。邻接表按需构建并缓存。`build()` 返回普通 `Graph`，可继续使用全部值语义算法。

API：`builder` / `add_node` / `add_edge` / `remove_node` / `build` / `adjacency` / `node_count` / `edge_count`。

## Named types

```text
Neighbor          id, tag, weight
TraversalOptions  tag
PathOptions       weight_fn
GraphVisitor      proto { func visit(self, id: int, value: any); }

neighbor_entries(g, id[, options]) -> list[Neighbor]
walk(g, start, visitor[, order])   -> int   // visitor: callable 或 GraphVisitor
shortest_path_options(g, from, to[, options]) -> dict
```

`neighbors()` keeps returning bare ids.

