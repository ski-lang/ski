# 网络库解构调整计划

状态：**N0、N1、N2a、N2b1、N2b2a、N2b2b1、N2b2b2a、N2b2b2b1、N2b2b2b2a、N2b2b2b2b1、N2b2b2b2b2a、N3、N5、N6 已完成**。N2c（fiber loop 迁移）与 N7（adapter 收敛）按条件触发；N4 已完成：`std.route` / `std.web` 已迁至 `extras/web`。

> 本文是 2026-12 已完成解构计划的执行记录；当前主线状态以 [`roadmap.md`](roadmap.md) 为准。

## 1. 现状

```text
std.io          stream / bytes / async I/O
std.net         TCP / UDP / DNS / socket 能力类型
std.tls         TLS 流（可选）
std.http        HTTP client + HTTP/1.1 + HTTP/2 + 低层 server + 统一 server 运行时
std.websocket   WebSocket 协议
std.route       路由匹配 / middleware 链
std.web         CORS / security headers / log / metrics / health / rate limit
std.ipc         process_io transport / framing
std.rpc         构建在 std.ipc 上的 RPC
```

依赖方向：

```text
std.web       -> std.route -> std.http / std.websocket
std.rpc       -> std.ipc
std.http      -> std.tls / std.net / std.io
std.websocket -> std.http / std.tls / std.io
std.tls       -> std.net / std.io
```

## 2. 目标分层

```text
L0  std.io
L1  std.net / std.tls / std.ipc
L2  std.http / std.websocket
L3  std.server
L4  std.route
L5  std.web
L6  用户应用 / 框架
```

目标模块边界：

| 模块 | 职责 | 明确不做 |
| --- | --- | --- |
| `std.io` | 流、缓冲、异步读写 | 协议、路由 |
| `std.net` | TCP / UDP / DNS / socket | HTTP / TLS 语义 |
| `std.tls` | TLS 流和 TLS 选项 | HTTP / WebSocket |
| `std.http` | HTTP client、HTTP/1.1、HTTP/2、低层 server | worker pool / 部署模型 |
| `std.websocket` | WebSocket 握手、帧、消息 | HTTP server 运行时 |
| `std.server` | fiber / threads / processes、dispatch / reuse_port、limits、caps、graceful shutdown | HTTP 解析、TLS 握手 |
| `std.route` | 路由、参数、middleware 链 | 监听、TLS、协议 |
| `std.web` | CORS、安全头、日志、metrics、health、rate limit | 传输、HTTP 解析 |
| `std.ipc` | 进程 pipe、frame、二进制 body | RPC 方法、pool |
| `std.rpc` | 请求 id、handler、pool、错误 envelope | 传输 / 分帧 |

## 3. 关键判断

### 3.1 保留 `std.http` 的低层 server

`std.http.listen` / `accept` / `respond` / `upgrade` / `read_body` 是协议层
原语，WebSocket 和自定义协议都依赖它们，不应移出 `std.http`。

### 3.2 抽出 `std.server`

以下属于部署/运行时，不属于 HTTP 协议：

```text
model: fiber / threads / processes
strategy: auto / dispatch / reuse_port
workers / worker_vm / shared_state_path
limits / max_requests / keepalive 生命周期
capabilities / stats
start / serve / join / stop / shutdown
TLS server options 的运行时组合
```

这些移入 `std.server`。

### 3.3 不拆 `std.net` / `std.tls` / `std.websocket` / `std.route`

这四层目前边界清楚，不需要为了“模块更小”继续拆。

### 3.4 `std.web` 暂不拆

`std.web` 约 900 行，混合 CORS、安全头、访问日志、调试、metrics、health、
rate limit。先保持单模块，等实际增长或复用压力出现再拆。

### 3.5 `std.rpc` 归类为 IPC

`std.rpc` 不是网络协议；文档分类应从“网络与服务”移到“进程 IPC / 服务
调用”，与 `std.ipc` 放在一起。

## 4. 实施阶段

### N0：盘点与兼容冻结（已完成）

产出：

- 冻结当前公开 API、错误 kind、能力矩阵和异步命名。
- 标记 `std.http.server` 为兼容入口。
- 收集 `std.http` 中 server runtime 的 builtin 和内部 helper 清单。
- 建立网络层 conformance 测试基线。

验收：

```text
现有 ctest 全绿
docs sync / boundary check 通过
不新增行为差异
```

### N1：`std.server` 门面（已完成）

先不移动 native 实现，只加脚本/门面层：

```ski
import std.server;

let srv = std.server.new({
  "model": std.server.Model.Fiber,
  "protocol": "http1",
  "listen": {"host": "127.0.0.1", "port": 8080},
  "handler": func(req) { return {"status": 200, "body": "ok"}; }
});
srv.start();
```

兼容：

```text
std.http.server(config)  -> std.server.new(config)
```

产出：

- `lib/std/server.ski` 或 native `_server` 门面。
- `std.http.server` 保留为长期兼容入口，文档优先 `std.server`。
- 文档和示例优先使用 `std.server`。
- 增加门面等价性测试。

验收：

```text
server 相关现有测试全部通过
std.http.server 与 std.server.new 行为一致
```

### N2：native namespace 迁移（N2a 已完成）

server runtime 入口已从 `_http` 命名空间迁到 `_server`：

```text
std._http.server -> std._server.new
```

当前状态：

```text
std._server.new        已注册，指向 server runtime builtin
std.server.new         已改为调用 std._server.new
std.http.server        保留兼容别名
std.http.ProcessServer / ThreadServer 类型保持不变
```

### N2b：C++ 入口拆分（N2b1 已完成）

已完成：

```text
src/builtins/http_server_internal.h
src/builtins/http_server.cpp
```

`http_server` 配置解析、`unified_read_*` 和统一入口构造函数已从
`http.cpp` 移到 `http_server.cpp`。协议实现和 runtime 状态仍由
`http.cpp` 提供，通过 `http_server_internal.h` 的 adapter 调用。

```text
http.cpp          HTTP 协议 / 低层 server / runtime 实现
http_server.cpp   std.server 配置解析与 HttpServer 构造入口
```

N2b2a 已完成：统一 server 对象的 describe / field / start / join / serve /
stop / shutdown / stats / capabilities 以及 `native_type` 用户数据实现已移到
`http_server.cpp`。

N2b2b1 已完成：ProcessServer 的状态、生命周期、child/pool 管理、stats、
native_type 和用户数据方法已移到 `http_server.cpp`。

N2b2b2a 已完成：ThreadServer 的状态、生命周期、stats、capabilities、
native_type 和用户数据方法已移到 `http_server.cpp`；`reuse_port_server_state`
类型同步进入内部头文件。

N2b2b2b1 已完成：worker bootstrap 生成/写盘和 `escape_ski_string` 已移到
`http_server.cpp`，通过 `http_server_make_worker_bootstrap` /
`http_server_write_worker_bootstrap` / `http_server_escape_ski_string`
adapter 使用。

N2b2b2b2a 已完成：`thread_dispatch` 已移到 `http_server.cpp`，并新增
`http_server_net_call` / `http_server_thread_response` /
`http_server_request_unsupported_feature` adapter。

N2b2b2b2b1 已完成：`http_serve_threads` 已移到 `http_server.cpp`，并通过
`http_server_parse_tls_certs` / `http_server_start_http_server` /
`http_server_read_protocol_option` / `http_server_platform_name` /
`http_server_create_reuse_port_server` adapter 调用协议层。

N2b2b2b2b2a 已完成：`http_serve_processes` 及 worker bootstrap 循环已移到
`http_server.cpp`，并通过 `http_server_body_value` 等 adapter 调用协议层。
`worker_bootstrap_file` 的临时文件清理也随之下移。

可选 N2c（fiber loop 迁移，暂不推进）：

```text
fiber server 的 handle_connection / start_http_server / http_serve
```

这些函数直接依赖 `make_http_protocol_config`、`http_protocol_config`、
连接跟踪与 TLS 握手。继续迁移需要先抽一层协议配置 adapter，收益低于
N5 / N6，因此暂缓。

触发条件：

```text
出现第二个 stream 协议需要复用 fiber server 运行时
或 fiber serve loop 需要独立测试 / 独立替换
```

目标文件布局：

```text
src/builtins/http.cpp            HTTP 协议 / 低层 server / fiber serve loop
src/builtins/http_client.cpp     已独立
src/builtins/http2.cpp           已独立
src/builtins/http_server.cpp     配置入口 + 统一 server 对象 + thread/process runtime
```

验收：

- 所有旧入口仍可用。
- `std.http.server` 与 `std.server.new` 行为一致。
- server runtime 与 HTTP 协议代码的 include 边界清晰。
- 新增 server 配置测试不依赖 `std.http` 内部布局。

### N3：TLS server options 归一化（已完成）

统一以下入口的 TLS 配置：

```text
std.tls.server
std.http.listen_tls
std.server config.tls
```

目标形状：

```text
{
  "cert_path": string,
  "key_path": string,
  "client_ca_path": string?,
  "client_auth": std.tls.ClientAuth,
  "alpn": list[string]?,
  "certs": list[dict]?
}
```

已完成：

```text
src/builtins/tls_server_options.h
```

共享解析覆盖：

```text
cert_path / key_path 成对校验
client_ca_path
client_auth = ClientAuth.None / Optional / Required
alpn 列表校验
certs SNI 条目、通配符、重复 server_name
路径解析与 fs.* 错误
```

`std.tls.server`、`std.http.listen_tls` 和 `std.server` 的 TLS 配置现在
共用同一套字段校验；OpenSSL 上下文构建仍由 `tls.cpp` 负责。

验收：

- 同一份 TLS 配置在各入口行为一致。
- mTLS / SNI / ALPN 测试覆盖。
- TLS off 构建通过。

### N4：`std.web` 拆分（已完成）

`std.route` / `std.web` 已迁出标准库，现位于 `extras/web`：

```text
web.route   路由、参数、middleware、schema
web.web     body parser、上传、CORS、安全头、日志、debug、
            metrics、health、rate limit
```

导入方式：

```ski
import web;
import web.route;
import web.web;
```

模块在 `extras` 中独立演进；本标准库不再包含 `std.route` / `std.web`。

### N5：RPC / IPC 分类收尾（已完成）

- 文档把 `std.ipc` / `std.rpc` 从网络章节移到进程 IPC 章节。
- 明确：

```text
std.ipc   transport / framing
std.rpc   request/response semantics
```

- 补充 `std.ipc` 的 buffer/frame 限制、owner 和 close 规则。
- 不把 RPC 塞回 `std.http` 或 `std.net`。

已完成：

```text
docs/stdlib.md 新增“6. 进程 IPC 与 RPC”章节
std.worker RPC prelude / std.ipc / std.rpc 从“网络与服务”移出
网络章节只保留 std.net / HTTP / std.server / TLS / 配置服务
补充 owner / close / framing / body_len / timeout 规则
```

验收：

```text
目录与章节标题一致
std.ipc / std.rpc 不再出现在网络章节
owner / close / framing 规则完整
```

### N6：测试、基准、文档（已完成）

覆盖矩阵：

```text
net conformance        tests/cases/net.py
http conformance       tests/cases/http_api.py
server conformance     tests/cases/server_api.py
tls conformance        tests/cases/net.py / http_api.py
web conformance        tests/cases/web.py
route conformance      tests/cases/route.py
ipc/rpc conformance    tests/ski/ipc.ski / stdlib_builtins.py
```

`tests/cases/server_api.py` 覆盖：

```text
std.server 门面 capability 矩阵
fiber / threads / processes 三种模型
dispatch；reuse_port 在支持的平台追加
真实请求、join 返回的 served 计数、stats 的 model / strategy / protocol
```

基准：

```text
benchmarks/bench_http_baseline.json
benchmarks/bench_threads_baseline.json
benchmarks/route_bench.ski
tools/bench_http.py
tools/bench_threads.py
```

基准说明与回归门槛记录在
`docs/bench-http-threads-vs-processes.md`；只做 smoke 与相对基线回归，
不在 CI 中设置机器相关硬阈值。

### N7：内部 adapter 收敛（可选）

目标：把 `http.cpp` 与 `http_server.cpp` 之间的双向转发收敛成单向协议
服务接口。

当前问题：

```text
http.cpp         dispatch 调用 http_server_serve_processes
http_server.cpp  serve loop 通过 http_server_* adapter 回调 http.cpp
```

收敛方式：

```text
统一 http_server_protocol_* 命名
删除只为转发存在的 wrapper
协议层只暴露一组稳定的 service 函数
```

触发条件：

```text
新增 server 模型
新增 stream 协议入口
adapter 数量继续增长
```

公开 API 不变。

## 5. API 迁移表

| 旧入口 | 新入口 | 兼容策略 |
| --- | --- | --- |
| `std.http.server(config)` | `std.server.new(config)` | 长期兼容入口；文档优先 `std.server`；移除需 deprecation 机制与迁移周期 |
| `HttpServer.start/serve/join/stop/shutdown` | 同名方法 | 类型不变 |
| `std.http.listen_tls(...)` | 不变 | 低层协议入口 |
| `std.http.listen/accept/respond/upgrade` | 不变 | 协议原语 |
| `std.websocket.*` | 不变 | 独立协议 |
| `std.route.*` | 不变 | 路由层 |
| `std.web.*` | 不变 | 中间件层 |
| `std.ipc.*` | 不变 | transport / framing |
| `std.rpc.*` | 不变 | 构建在 IPC 上 |

## 6. 风险

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| server runtime 与 HTTP 解析强耦合 | C++ 拆分成本高 | 先做 namespace/API 拆分，再做文件拆分 |
| 兼容入口长期存在 | API 双轨 | 文档优先 `std.server`；移除需 deprecation 机制与迁移周期 |
| TLS 配置字段漂移 | 行为不一致 | N3 先冻结共享 schema |
| `std.web` 过早拆分 | 模块碎片化 | 设触发条件，不提前拆 |
| 进程/线程 server 行为差异 | 测试矩阵膨胀 | 用 capabilities + conformance 固定 |

## 7. 建议顺序

```text
N0  盘点与兼容冻结                 已完成
N1  std.server 门面                已完成
N2  native namespace 迁移          已完成
N2b C++ http_server 拆分           已完成（N2c fiber loop 可选，暂缓）
N3  TLS options 归一化             已完成
N5  RPC/IPC 文档分类               已完成
N6  测试 / 基准补齐                已完成
N7  内部 adapter 收敛              可选
N4  std.web 拆分                   已完成（迁至 extras/web）
```

完成 N1–N3、N5、N6 后，网络库的边界、文档分类与测试基线已经收敛；
N2c / N7 按实际维护压力与复用需求推进。
