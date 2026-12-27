# 通用 server host 计划

状态：**G1–G6 已完成**。

目标：把 `std.server` 从 HTTP 专用运行时推进为协议无关的 service host；HTTP/1.1、
HTTP/2、TLS 继续作为内置 adapter，用户协议通过脚本接口接入。

## 1. 目标形态

```text
std.server            通用 service host
std.http.server       HTTP adapter / 兼容入口
std._server           C++ host 与 runtime 原语
用户协议 adapter      Ski script
```

职责：

### std.server host

```text
listener / accept / connection lifecycle
model: fiber / threads / processes
strategy: dispatch / reuse_port
limits / caps / stats / drain
protocol selection / adapter registry
```

### protocol adapter

```text
握手 / 帧解析 / 请求组装
响应序列化 / 协议错误映射
keep-alive / streaming / multiplexing 语义
```

### handler

保持统一 request / response envelope，便于线程/进程 worker 复用。

## 2. 协议接口草案

仅 Fiber 阶段先暴露脚本接口：

```text
proto ServerProtocol {
  func name(self): string;
  func capabilities(self): dict;
  func alpn(self): list[string];
  func open(self, connection: ServerConnection): ProtocolSession;
}

proto ProtocolSession {
  func next(self) -> result;      // request envelope / null(EOF)
  func respond(self, response) -> result;
  func close(self);
}
```

连接对象：

```text
connection.read([max_bytes[, timeout_ms]]) -> bytes | null
connection.write(bytes[, timeout_ms])
connection.write_all(bytes[, timeout_ms])
connection.close()
connection.peer() -> dict
connection.tls() -> bool
connection.alpn() -> string
```

通用 envelope：

```text
request = {
  "protocol": string,
  "id": any,
  "method": string?,
  "path": string?,
  "headers": dict?,
  "body": bytes,
  "metadata": dict?
}

response = {
  "status": int?,
  "headers": dict?,
  "body": bytes?,
  "metadata": dict?
}
```

HTTP adapter 可以把 envelope 映射到现有 HTTP request/response dict；用户协议可以
在 `metadata` 中携带协议私有字段。

## 3. 注册与配置

```ski
import std;
import std.server;

std.server.register_protocol("line", func(config) {
  return LineProtocol { ... };
});

let srv = std.server.new({
  "model": std.server.Model.Fiber,
  "protocol": "line",
  "listen": {"host": "127.0.0.1", "port": 9000},
  "handler": func(message) { ... }
});
```

内置协议继续使用：

```text
protocol: "auto" / "http1" / "http2"
```

`std.http.server(config)` 保留为 HTTP adapter 的兼容入口。

## 4. 运行模型

### G2：仅 Fiber

```text
脚本 adapter 在事件循环内运行
无需 worker 序列化
最低风险验证协议接口
```

### G4：Threads / Processes

需要通用 worker envelope：

```text
host 负责 accept
adapter + handler 在 worker 内运行
worker dispatch 使用 std.ipc / std.rpc envelope
reuse_port 使用 std.ipc.shared_state（POSIX）
```

### TLS / ALPN

```text
adapter 声明 alpn list
host 在 TLS 握手后按 ALPN 选择 adapter
明文协议按配置直接选择 adapter
```

## 5. 内置 HTTP 的性能边界

```text
HTTP/1、HTTP/2 继续走 native C++ adapter / session
不把内置 HTTP 强制改为脚本解析
用户 adapter 只保证功能可用，不承诺原生 HTTP 吞吐
```

## 6. 阶段

### G0：目标与兼容冻结

```text
本文档
std.server / std.http.server 角色定义
request/response envelope
非目标与风险
```

### G1：内部 host / adapter seam（已完成）

```text
C++ 内部抽象 connection handler
fiber HTTP 先接入 seam
公开 API 不变
现有 HTTP 测试全绿
```

已实现：

```text
server_host_config
start_server_host
server_connection_fn
```

`start_server_host` 负责 accept、TLS、连接限制、tracking、drain 和 fiber task；
HTTP adapter 通过 `start_http_server` 构造 connection handler 接入。

### G2：Fiber-only 用户协议（已完成）

```text
ProtocolAdapter / ProtocolSession（dict + Callable）
ServerConnection（struct）
register_protocol
line/echo 示例
不改变 HTTP adapter
```

已实现：

```text
lib/std/server.ski
  ProtocolAdapter / ProtocolSession（dict + Callable）
  ServerConnection（struct）
  register_protocol / unregister_protocol
  Fiber script host
examples/server/custom_line_protocol.ski
tests/cases/server_api.py custom line protocol smoke
```

限制：

```text
仅 model = "fiber"
仅 strategy = "dispatch"
仅明文 TCP
```

### G3：HTTP adapter 接入通用 host（已完成）

```text
std.http.server 成为 HTTP adapter
HTTP/1 / HTTP/2 / TLS / WebSocket 回归
```

已实现：

```text
std.server.new 的 auto / http1 / http2 分支
  委托 std.http.server(config)

std.http.server
  继续使用 native HTTP runtime / fast path

custom protocol
  使用 lib/std/server.ski 的 Fiber script host
```

不改变 HTTP 行为或公开配置。

### G4：Threads / Processes（已完成）

目标：

```text
通用 worker envelope
adapter + handler 在 worker 内
reuse_port + shared_state
```

已确认的约束：

```text
struct method adapter 不能通过 spawn_function 传输
standalone function payload 不能放入 Message
process worker 不能共享父进程 closure / struct
```

因此统一方案为：

```text
协议接口统一为 dict[string, Callable]
  adapter: name / capabilities / open
  session: next / respond / close

Fiber
  inline dict adapter

Threads
  inline dict adapter
  spawn_function 捕获 adapter + handler
  reuse_port 每 worker 独立 listener

Processes
  entry.script worker
  worker 脚本内部使用同一套 dict adapter
  reuse_port + std.ipc.shared_state（POSIX）
```

这样：

```text
协议接口统一
Fiber / Threads 不需要 worker 文件
Processes 保留进程隔离
```

G4 实现顺序：

```text
1. fiber 协议 adapter 改为 dict + Callable（已完成）
2. threads inline worker + spawn_function（已完成）
3. processes worker-script + reuse_port（已完成）
```

Threads 已实现：

```text
lib/std/server.ski
  model = "threads"
  strategy = "reuse_port"
  workers + listen.port
  std.ipc.shared_state 共享 stopping / served（POSIX）
  每 worker 独立 tcp_listen(reuse_port) + accept
examples/server/custom_line_protocol_threads.ski
tests/cases/server_api.py threads smoke
```

支撑修复：

```text
spawn_function 现在携带嵌套闭包所需 upvalue
spawn_function 现在收集并应用 proto 中引用的 struct/enum 类型
跨 source 的 struct 类型通过 import 解析
```

Threads 限制：

```text
必须显式 listen.port
仅 POSIX（shared_state）
仅明文 TCP
仅 strategy = "reuse_port"
```

Processes 已实现：

```text
lib/std/server.ski
  model = "processes"
  strategy = "reuse_port"
  entry.script + workers
  server.process_worker(...)
  父进程 spawn_command + 等待 ready
  worker 内复用同一套 dict adapter + ServerConnection
  std.ipc.shared_state 共享 stopping / served（POSIX）
examples/server/custom_line_protocol_processes.ski
examples/server/custom_line_protocol_processes_worker.ski
tests/cases/server_api.py processes smoke
```

Processes 限制：

```text
必须显式 listen.port
必须提供 entry.script
仅 POSIX（shared_state）
仅明文 TCP
仅 strategy = "reuse_port"
```


### G5：TLS ALPN 与多流（已完成）

```text
按 ALPN 选择 adapter
multiplexed protocol 支持
caps / require / limits 组合
```

已实现：

```text
lib/std/server.ski
  tls.cert_path / tls.key_path / tls.alpn
  alpn 映射：协商 ALPN -> 协议名
  ServerConnection.tls() / alpn()
  require + on_unsupported(error/warn)
  capabilities: tls / alpn / alpn_protocols / multiplexed
  ProtocolSession.run(handler) 多流 hook
examples/server/custom_line_protocol_tls.ski
examples/server/custom_line_protocol_processes_tls.ski
tests/cases/server_api.py TLS / ALPN / require / multiplexed smoke
```

范围：

```text
内置 HTTP/2 继续使用 native multiplexed fast path
用户协议可通过 session.run(handler) 自行调度多流
fiber / threads / processes 均支持 TLS 与 ALPN
```

限制：

```text
TLS 需要构建包含 std.tls
线程/进程模型仍要求显式 listen.port 与 reuse_port
```

### G6：文档、示例、基准（已完成）

```text
custom protocol examples
conformance
performance baseline
命名与兼容收尾
```

已实现：

```text
examples/server
  custom_line_protocol.ski
  custom_line_protocol_threads.ski
  custom_line_protocol_processes.ski
  custom_line_protocol_processes_worker.ski
  custom_line_protocol_tls.ski
  custom_line_protocol_processes_tls.ski
  custom_line_protocol_multiplexed.ski

tests/cases/server_api.py
  fiber / threads / processes smoke
  TLS + ALPN（fiber / threads / processes）
  require 缺失 capability
  ProtocolSession.run(handler)
  未知协议 / 缺少 handler / 无效 adapter
  threads 显式 port / processes entry.script 错误

tools/bench_server_protocol.py
benchmarks/bench_server_protocol_baseline.json
ctest server_protocol_bench_test
```

兼容收尾：

```text
std.server / std.http.server 名称和默认 HTTP 行为不变
用户协议接口稳定为 dict + Callable
caps / require / limits / stats / drain 语义一致
```

基准：

```text
python tools/bench_server_protocol.py --bin ./build/ski --mode all
python tools/bench_server_protocol.py --bin ./build/ski --mode fiber --check-rate 200
```

## 7. 非目标

```text
不改名 std.server / std.http.server
不引入用户 C++ protocol ABI
不把内置 HTTP 改为脚本解析
不在 Windows 提供 std.ipc.shared_state
不暴露裸指针 / 任意 offset
```

## 8. 风险

| 风险 | 缓解 |
| --- | --- |
| 抽象泄漏 HTTP 语义 | 先用 line/echo 等非 HTTP 协议验证 |
| 内置 HTTP 性能回退 | native adapter 保留，抽象在连接级 |
| worker 模型复杂 | G2 先 Fiber，G4 再扩 |
| API 冻结过早 | G6 已稳定 dict + Callable 协议接口 |
| 兼容性破坏 | std.server.new 保持默认 HTTP 行为 |

## 9. 验收

```text
现有 std.server / std.http.server API 不变
自定义协议示例（fiber / threads / processes / TLS / multiplexed）通过
HTTP/1、HTTP/2、TLS、WebSocket 回归通过
caps / require / stats / drain 行为一致
custom protocol benchmark 可运行
ctest / docs sync / boundary check 通过
```
