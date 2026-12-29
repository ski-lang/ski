# 破坏性变更迁移指南

## 语言改名为 Ski

命令、扩展名和 Phase 2 的包管理 / 环境变量已经迁移：

| 旧名 | 新名 |
| --- | --- |
| `skein` | `ski` |
| `skein.mod` / `skein.sum` | `ski.mod` / `ski.sum` |
| `SKEINMODCACHE` | `SKIMODCACHE` |
| `SKEIN_*` 运行时 / 测试环境变量 | `SKI_*` |

迁移项目：

```text
mv skein.mod ski.mod
mv skein.sum ski.sum
```

### Phase 3：C ABI、C++ 与构建

Phase 3 已把内部前缀统一为 `ski` / `SKI`：

| 旧名 | 新名 |
| --- | --- |
| `skein_module.h` / `skein_engine.h` | `ski_module.h` / `ski_engine.h` |
| `skein_module` / `skein_engine` / `skein_value` | `ski_module` / `ski_engine` / `ski_value` |
| `skein_module_descriptor` | `ski_module_descriptor` |
| `skein_api` / `skein_context` / `skein_status` | `ski_api` / `ski_context` / `ski_status` |
| `skein_tensor_plugin` / `skein_tensor_api` | `ski_tensor_plugin` / `ski_tensor_api` |
| `SKEIN_MODULE_ABI_VERSION` / `SKEIN_OK` / `SKEIN_ERROR` | `SKI_MODULE_ABI_VERSION` / `SKI_OK` / `SKI_ERROR` |
| C++ namespace `skein` | C++ namespace `ski` |
| CMake 库 / 变量 `skein_*` / `SKEIN_*` | `ski_*` / `SKI_*` |

原生模块需要按新头文件和新 ABI 名称重新编译。

## `std.net` 句柄类型与 API 命名

本次重构不考虑向后兼容：旧名全部删除，不保留别名。

## 异步接口统一为 `*_async`

`*_task` 名称全部删除，异步接口改名为 `*_async`，并且是**普通函数**：返回同步版本
的值类型，而不是 `task[...]`。必须通过 `launch` / `await` 调用；当前不在 fiber 内
时抛 `async.requires_fiber`。

| 旧名 | 新名 | 返回值 |
| --- | --- | --- |
| `std.io.read_task` / `write_task` / `read_text_task` / `write_text_task` 等 | `std.io.read_async` / `write_async` / `read_text_async` / `write_text_async` 等 | 同步版本的值 |
| `std.fs.read_text_task` / `write_text_task` / `stat_task` 等 | `std.fs.read_text_async` / `write_text_async` / `stat_async` 等 | 同步版本的值 |
| `std.net.tcp_connect_task` / `tcp_recv_task` / `resolve_task` 等 | `std.net.tcp_connect_async` / `tcp_recv_async` / `resolve_async` 等 | 同步版本的值 |
| `std.http.get_task` / `post_task` / `request_many_task` 等 | `std.http.get_async` / `post_async` / `request_many_async` 等 | 响应 dict / 列表 |
| `std.websocket.connect_task` / `send_task` / `receive_task` | `std.websocket.connect_async` / `send_async` / `receive_async` | `ws` / `bool` / 消息 dict |
| `std.ffi.call_task` | `std.ffi.call_async` | C 调用返回值 |
| `std.config.load_task` / `save_task` / `Watcher.events_task` | `std.config.load_async` / `save_async` / `Watcher.events_async` | `dict` / `int` / 事件列表 |
| `std.kv.Store.*_task` | `std.kv.Store.*_async` | 同步方法的值 |

旧代码：

```text
let n = std.io.write_text_task(stream, "hello").wait();
let data = std.http.get_task(url).wait();
let t = std.net.tcp_connect_task(host, port);
let tcp = t.wait();
```

新代码：

```text
let n = await std.io.write_text_async(stream, "hello");
let data = await std.http.get_async(url);
let tcp = await std.net.tcp_connect_async(host, port);
```

需要 task 句柄时显式 `launch`：

```text
let t = launch std.http.get_async(url);
let r = await std.http.get_async(url);  // 等价：std.task.wait!(launch std.http.get_async(url))
```

原生模块 ABI 在 v5 将 `skein_api.call_task` 原地改名为
`skein_api.call_async`；`SKEIN_MODULE_ABI_VERSION` 升至 5，v1–v4 原生模块
需要重新编译。

### 类型

| 旧语义 | 新类型 | 说明 |
| --- | --- | --- |
| `socket` 表示 TCP 已连接 socket | `tcp_socket` | 具体类型，运行时 userdata 名同为 `tcp_socket` |
| `listener` 等价于 `tcp_listener` | `tcp_listener` | 具体类型；`listener` 改为能力类型 |
| UDP socket | `udp_socket` | 具体类型，属于 `socket` 能力但不属于 `stream` |
| WebSocket | `websocket` | 具体类型，不属于 `socket` 或 `stream` 能力 |

能力类型通过 `native_type` 上的能力表匹配：

- `socket`：`tcp_socket`、`tcp_listener`、`udp_socket`；
- `listener`：`tcp_listener`；
- `stream`：`tcp_socket` 及其他流式句柄，不包括 `udp_socket`。

具体类型可以赋给对应能力类型，反向不允许。例如：

```text
let tcp: tcp_socket = std.net.tcp_connect("127.0.0.1", 8080);
let handle: socket = tcp;          // OK
let again: tcp_socket = handle;    // 静态错误
```

### 函数

| 旧名 | 新名 |
| --- | --- |
| `accept` / `accept_task` | `tcp_accept` / `tcp_accept_async` |
| `send` / `send_task` | `tcp_send` / `tcp_send_async` |
| `recv` / `recv_task` | `tcp_recv` / `tcp_recv_async` |
| `shutdown` / `shutdown_task` | `tcp_shutdown` / `tcp_shutdown_async` |
| `peer_addr` | `tcp_peer_addr` |
| `sendto` / `sendto_task` | `udp_sendto` / `udp_sendto_async` |
| `recvfrom` / `recvfrom_task` | `udp_recvfrom` / `udp_recvfrom_async` |

`close`、`local_addr`、`resolve` 名字保持不变；`resolve_task` 改名为
`resolve_async`。`socket` 参数现在表示能力类型，而不是 TCP 已连接 socket。`local_addr` 不再需要
`socket | udp_socket` 联合类型。

### 迁移示例

旧代码：

```text
let s = std.net.tcp_connect("127.0.0.1", 8080);
let peer = std.net.peer_addr(s);
std.net.send(s, "hello");
let data = std.net.recv(s, 4096);
std.net.shutdown(s);
std.net.close(s);
```

新代码：

```text
let tcp = std.net.tcp_connect("127.0.0.1", 8080);
let peer = std.net.tcp_peer_addr(tcp);
std.net.tcp_send(tcp, "hello");
let data = std.net.tcp_recv(tcp, 4096);
std.net.tcp_shutdown(tcp);
std.net.close(tcp);
```

UDP 代码相应改为 `udp_sendto` / `udp_recvfrom` 及其 `*_async` 形式。

## HTTP 客户端统一入口

`std.http2.*` 已全部删除，不保留别名。HTTP/1.1 与 HTTP/2 客户端统一到
`std.http.*`，通过 `options.protocol` 选择协议。

| 旧名 | 新名 | 说明 |
| --- | --- | --- |
| `std.http2.request` | `std.http.request` | 增加 `options.protocol: "http2"` |
| `std.http2.get` | `std.http.get` | 增加 `options.protocol: "http2"` |
| `std.http2.post` | `std.http.post` | 增加 `options.protocol: "http2"` |
| `std.http2.request_task` | `std.http.request_async` | 增加 `options.protocol: "http2"` |
| `std.http2.get_task` | `std.http.get_async` | 增加 `options.protocol: "http2"` |
| `std.http2.post_task` | `std.http.post_async` | 增加 `options.protocol: "http2"` |
| `std.http2.request_many` | `std.http.request_many` | 增加 `options.protocol: "http2"` |
| `std.http2.request_many_task` | `std.http.request_many_async` | 增加 `options.protocol: "http2"` |
| `std.http2.close` | `std.http.close` | 语义不变 |

`std.http.get(url)` 默认使用 `protocol: "auto"`：HTTPS 通过 ALPN 协商
`h2` / `http/1.1`，明文先按 HTTP/1.1 请求，失败后再探测 h2c 并以 HTTP/2 重试。
需要强制协议时显式传 `"http1"` 或 `"http2"`；使用 `body_stream` 的 h2c 请求必须
显式传 `"http2"`。所有响应都带 `protocol` 字段，HTTP/1.1 为
`"http/1.1"`，HTTP/2 为 `"h2"`。

旧代码：

```text
let a = std.http2.get("https://example.com/", {"decompress": true});
let b = std.http2.post(url, "payload");
```

新代码：

```text
let a = std.http.get("https://example.com/", {
  "protocol": std.http.Protocol.Http2,
  "decompress": true
});
let b = std.http.post(url, "payload", {"protocol": std.http.Protocol.Http2});
```

`http2` 下 `follow_redirects`、`max_redirects`、`upgrade` 会显式报错；
`http1` 下 `settings`、`max_connections` 会显式报错。`max_header_bytes`
在 HTTP/2 下映射为 `settings.max_header_list_size`。

## 文件型配置字段归一化

本地文件路径型配置 key 统一使用 `*_path` 命名，并按调用线程 cwd 解析；不保留旧名别名。URI、配置键路径和 HTTP request `path` 不在本次改名范围内。

| 旧名 | 新名 | 适用范围 |
| --- | --- | --- |
| `ca_file` | `ca_path` | `std.tls.client`、`std.http` 客户端 TLS、`std.cache.open` |
| `cert_file` | `cert_path` | mTLS 客户端选项、SNI `certs[]` 条目 |
| `key_file` | `key_path` | mTLS 客户端选项、SNI `certs[]` 条目 |
| `client_ca_file` | `client_ca_path` | `std.tls.server`、`std.http.listen_tls`、`std.server` |
| `cert` / `key` | `cert_path` / `key_path` | `std.server` 的顶层 `tls` 配置和 listener dict |

路径型 option 的错误统一为：非字符串 `fs.invalid_path`，文件不存在 `fs.not_found`，权限不足 `fs.permission`。本地路径相对调用线程 cwd 解析；`std.log.new` 的 `path` 与 `std.server` 的 `shared_state_path` 保留原 key，但也按同一 cwd 规则解析。PEM 内容错误仍报告 TLS 错误文本。

旧代码：

```text
let r = std.http.get("https://example.com/", {
  "tls": {"ca_file": "ca.pem", "cert_file": "client.pem",
          "key_file": "client-key.pem"}
});
```

新代码：

```text
let r = std.http.get("https://example.com/", {
  "tls": {"ca_path": "ca.pem", "cert_path": "client.pem",
          "key_path": "client-key.pem"}
});
```

## 控制台辅助 API 迁移

打印和输入辅助 API 从 `std.io` 迁到新增的 `std.console`，旧名全部删除，不保留兼容别名。

| 旧名 | 新名 | 说明 |
| --- | --- | --- |
| `std.io.print` | `std.console.print` | 格式化写 stdout，不追加换行 |
| `std.io.println` | `std.console.print_line` | 格式化写 stdout，追加换行 |
| `std.io.input` | `std.console.input` | 打印提示词后从 stdin 读一行 |
| `std.io.format` | `std.string.format` | 纯格式化助手，不再属于 `std.io` |

根作用域 `print` / `println` / `input` 保留，分别等价于
`std.console.print` / `print_line` / `input`。
`std.console.write` / `write_line` 是原始输出入口：只接受单个值，不做格式串
插值；`std.console.read_line()` 不打印提示词。
`std.io` 此后只提供 stream 抽象与 `stdin` / `stdout` / `stderr` 句柄。
builtin ID（`B_print` / `B_println` / `B_format` / `B_input`）不重编号，诊断文案
保持原有 case；本次只改注册名。

旧代码：

```text
std.io.print("name=");
std.io.println(std.io.input("Name: "));
let s = std.io.format("{} + {}", 1, 2);
```

新代码：

```text
std.console.write("name=");
std.console.write_line(std.console.input("Name: "));
let s = std.string.format("{} + {}", 1, 2);
```

## `std.kv` 写操作返回语义

写操作统一返回影响行数（`int`），不再混用 `bool`：

| 方法 | 旧返回 | 新返回 |
| --- | --- | --- |
| `store.put` | `bool`（恒 `true`） | `int`（恒 `1`） |
| `store.delete` | `bool` | `int`（`0` / `1`） |
| `store.clear` | `int` | `int`（不变） |

`std.kv` 自身的错误 `kind` 统一到 `kv.*`；底层 `std.db` 错误会包装成
`kv.backend_error`。原先直接看到的 `fail` / `db.*` kind 不再从这里暴露。
`StoreApi` 补齐了同步方法与 `*_async` 变体的签名，并新增 `put_async` /
`get_async` / `delete_async` / `has_async` / `scan_async` / `count_async` /
`clear_async` / `close_async`；调用写法和其他方法语义不变，也不新增模块函数式包装。

## 进程 / 线程 API 清理

旧名全部删除，不保留别名；已删除名字的 builtin ID 和诊断 case 继续保留，不重编号。

### 函数与返回形状

| 旧名 / 旧形状 | 新名 / 新形状 | 说明 |
| --- | --- | --- |
| `std.process.status` | `std.process.command_status` | 冗余别名删除 |
| `std.process.spawn_pipe(...)` 返回 `process_io` | 返回 `{"process": <spawn dict>, "io": <process_io>}` | 生命周期只由 `process` 字段控制 |
| `process_io.wait()` / `kill()` / `pid()` / `process` | 改用返回的 `process` 字段 | `process_io` 只做字节 I/O，不属于 `stream` |
| `std.process.wait(p, timeout_ms)` 超时 SIGTERM | 超时只报错，默认不杀进程 | 需要旧行为时传第三个 options：`{"terminate_on_timeout": true}`；也可显式 `kill` 后 `wait` |
| `std.thread.capabilities()` | `std.sys.capabilities()` | 返回字段不变；只追加 key，不重命名、不删除 |
| `std.thread.spawn_script_with_channel(script, msg, capacity[, options])` | `std.thread.spawn_script(script, msg, {"channel": capacity[, "entry": ...]})` | 子端仍注入 `ctx.handles["channel"]`，父端仍是 `thread.channel` |
| `std.thread.mutex(value)` | `std.thread.Locked(value)` | 显式锁保护的 data-only 共享单元；`get/set/lock/lock_timeout/acquire/wait/notify/notify_all`、guard 与 `lock!` / `Lockable` 语义保留，构造和写回校验 data-only；handles 为强引用 |
| —（新增） | `std.thread.Shared(value)` | 不可变共享快照能力；`get()` / `load()` 每次返回独立私有副本，无锁；handles 为强引用 |
| `std.thread.Channel.unbounded()` | 同名保留 | 现在是注册式静态成员，等价于 `Channel(-1)` |

### 静态类型

- `process` / `process_io` / `process_pipe` 是具体类型，`process_handle` 是能力类型；
- `process` 可赋给 `process_handle`，反向不允许；
- `process_pipe` 属于 `stream`，`process_io` 不属于 `stream`；
- `thread_endpoint` 属于 `endpoint`；`thread_future` / `worker_job` 属于 `job`；
- `Shared[T]` / `Locked[T]` 是显式跨线程共享能力类型；`Locked[T]` 运行时满足 `Lockable`，`Shared[T].get()` / `load()` 返回 `T` 的独立副本。

### 迁移示例

旧代码：

```text
let piped = std.process.spawn_pipe("/bin/cat");
piped.write("hello");
piped.wait();
let caps = std.thread.capabilities();
let t = std.thread.spawn_script_with_channel("worker.ski", msg, 1);
let m = std.thread.mutex(0);
let v = m.lock(func(old) { return old + 1; });
```

新代码：

```text
let piped = std.process.spawn_pipe("/bin/cat");
piped["io"].write("hello");
std.process.wait(piped["process"]);
let caps = std.sys.capabilities();
let t = std.thread.spawn_script("worker.ski", msg, {"channel": 1});
let reply = t.channel.recv(1000);
let m: Locked[int] = std.thread.Locked(0);
let v = m.lock(func(old) { return old + 1; });
let snap = std.thread.Shared({"items": [1, 2]});
let copy = snap.get();
```

`Locked` 继续沿用 `thread.mutex_reentrant` / `thread.mutex_timeout` / `thread.mutex_wait` 错误
kind，避免破坏现有错误处理代码。

## GC 触发与线程 handle 语义

- 长循环、worker job、server connection、native async / FFI callback 现在都有
  GC 安全点；闭包环和 `ref` 环不再等到整条顶层语句结束才回收。
- 默认预算为 `scopes=8192`、`cells=8192`、`refs=256`；可用
  `SKI_GC_SCOPE_BUDGET` / `SKI_GC_CELL_BUDGET` 调整，
  `SKI_GC_STATS=1` 输出诊断计数。
- Message 的 handles 使用线程中立能力描述符：Endpoint 仍是弱 capability，不再由 Message
  保活，失效后访问返回 `thread.handle_stale`；`Shared` / `Locked` handle 持有强引用，
  独立于发送方存活。
- Message payload 在 `Message.from` 时形成不可变快照，接收方每次解码独立值图；
  `Shared` / `Locked` 内部同样使用不可变 payload 快照进行 copy-out。
- `std.thread.collect()` 已删除；`std.thread.debug_counts()` 不再返回
  `collected` 字段。

## struct / enum 不再支持字符串下标字段访问

`x["field"]` 不再读写 struct / enum 字段，`x[k]` 只走下标的 `at` / `set_at`
协议（`Indexable` / `MutableIndexable`）：

```text
struct Point { x: int; }
let p = Point { x: 1 };
p["x"]        // 错误：type Point is not indexable
p.x           // 正确
```

需要动态字段访问时使用反射 API，而不是下标语法。`dict` 的字符串 key、
package namespace 访问不受影响。

## 切片协议与 list / bytes 切片赋值

`std.ops` 新增 `Sliceable[S]` / `MutableSliceable[C, R]`，方法签名为
`slice_range(start: int?, stop: int?, step: int?)` /
`set_slice_range(start: int?, stop: int?, step: int?, value)`。用户类型实现后
即可被切片和切片赋值；wrapper 与内置切片路径也统一传递 `step`（wrapper
view 仍只支持 step 1）。旧的 `slice_range(start, stop)` /
`set_slice_range(start, stop, values)` 不再匹配协议签名。

`list` / `bytes` 现在支持切片赋值（`string` 仍不可变）：

```text
let xs = [0, 1, 2, 3];
xs[1:3] = [9, 8, 7];   // step 1 可改变长度
xs[::2] = [1, 2, 3];   // step != 1 要求等长
```

## 负整数下标

`list` / `string` / `bytes` 以及 `Array` / `Vector` / `Matrix` / `MatrixLine` /
`Complex*` wrapper 现在接受负整数下标，从末尾计数：

```text
let xs = [1, 2, 3];
xs[-1]        // 3
xs[-1] = 9;
let v = Vector.new(std.tensor.from_list([1.0, 2.0]));
v[-1]         // 2.0
m[-1][-1]     // 最后一行最后一列
```

越界仍报错，错误信息显示原始下标。切片边界的负数规则不变。

## `ref T` 读取规则

强 `ref T` 存入**显式具体类型 `T`** 的槽位（变量声明、赋值、参数、返回值、struct 字段）时自动解包为目标快照：

```text
let r = ref(Point { x: 1.0 });
let p: Point = r;       // 解包为目标快照（与 r.* 相同）
let kept = r;           // 无标注：保持 ref Point
```

反方向 `T` → `ref T` 仍可隐式包装（复制内容）。以下目标保持 ref，不解包：

- 协议槽位（按目标分派方法）；
- `ref U` / `weak U`；
- `union[T, ...]`（ref 是显式成员，需写 `union[ref T, ...]` 或先 `r.*`）；`T?` 例外：单一非 null 成员的可空目标会解包；
- `any` 目标。

`weak T` 不能直接解包为 `T`，需要先 `std.ref.upgrade`。

## `ref` 的相等性与 `Hashable`

强 `ref` 的 `==` 现在按目标值比较，而不是句柄身份：

```text
let a = ref(Point { x: 1 });
let b = ref(Point { x: 1 });
a == b          // true
a == Point { x: 1 }  // true
```

循环 ref 图用已访问句柄对比较；`weak` 句柄仍按身份比较，需要值比较时先 `std.ref.upgrade`。

`Hashable` 对强 ref 按目标判断（`r is Hashable` 表示目标可哈希）。强 ref 在 dict/set key 位置按目标值快照使用，`weak` 仍需先 `std.ref.upgrade`：

```text
let r = ref(Point { x: 1 });
let d: dict[ref Point, int] = {};
d[r] = 1;                        // 存的是 Point { x: 1 } 快照
d[Point { x: 1 }];               // 1
r.x = 2;                         // 目标修改后旧 key 不再匹配
```

## 泛型约束移除 `type` / `proto` 标记

泛型参数列表不再接受 `type` / `proto` 标记：约束直接写类型或协议名，由类型检查器解析每一项。

| 旧写法 | 新写法 |
| --- | --- |
| `[T type int \| string]` | `[T int \| string]` |
| `[V proto Drawable]` | `[V Drawable]` |
| `[T proto Hashable & Drawable]` | `[T Hashable & Drawable]` |
| `[T proto Add[T, T]]` | `[T Add[T, T]]` |

`&` 表示同时满足多个协议，优先级高于 `|`；`|` 分支可以混合具体类型和 `&` 协议组：

```text
[T Drawable & Keyed | int]   // 等价于 [T (Drawable & Keyed) | int]
```

具体类型不能出现在 `&` 组中，`any` 只能单独使用。旧标记会按普通名字解析并导致语法或类型错误，不保留兼容别名。

## 泛型尖括号语法 `<...>`

泛型声明、类型标注、显式泛型调用、泛型函数值、struct/enum 字面量和类型描述符字符串现在支持 C++ 风格 `<...>`：

```text
struct Box<T any> { value: T; }
func identity<T any>(x: T): T { return x; }

let a: Box<int> = Box<int> { value: 1 };
identity<int>(1);
std.meta.type_args("Box<int>");
```

旧的方括号写法（`struct Box[T any]`、`Box[int]`、`identity[int](1)` 等）仍然兼容，两种写法可以混用。类型描述符和反射输入同时接受两种写法；规范化显示字符串暂时仍输出 `Box[int]` 形式，因此不需要迁移现有代码或序列化数据。`ski fmt` 会把泛型角度括号格式化为紧凑形式（例如 `Box<int> = ...`）。

## std.raw

`std.raw` is no longer public. The container adapter uses private `std._raw`; scripts should use `std.list` / `std.dict` / `std.bytes` directly.
