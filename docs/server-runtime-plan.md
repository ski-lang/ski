# server runtime 基础能力抽取计划

状态：**S1–S6 已完成**。

> 通用 server host 目标另见 [`generic-server-plan.md`](generic-server-plan.md)；
> S1–S6 是它的基础能力抽取阶段。

目标：让用户可以基于基础库实现自己的服务，而不依赖 `std.server`；同时保持
`std.server` 作为 HTTP 服务运行时。`std.server` 已有的服务编排能力不整体下沉，
只抽取可复用的协议/运行时原语。

## 1. 边界

### 抽到基础库

| 能力 | 当前实现 | 目标位置 | 优先级 |
| --- | --- | --- | --- |
| drain / shutdown 状态查询 | `src/platform/runtime_state.cpp` | `std.sys` | S1 |
| 跨进程共享计数与标志 | `http_shared_state` + POSIX mmap | `std.ipc.shared_state` | S2 |
| 连接跟踪 / 强制关闭 | `http_connection_registry` | 可选 `std.net` | S3 |
| HTTP/2 服务端会话 | `http2.cpp` + server runtime | `std.http` 低层 API | S4 |
| 通用 worker bootstrap | `http_server.cpp` | **不抽取** | - |
| model / strategy / limits / caps / stats | `std.server` | **保留** | - |
| listener / reuse_port | `std.net` | 已具备 | - |
| TLS server | `std.tls` | 已具备 | - |
| HTTP/1.1 低层 server | `std.http.listen/accept/respond` | 已具备 | - |

原则：

```text
基础库只提供协议原语、OS 原语和运行时状态；
model/strategy/worker 编排/limits 组合/caps/stats 留在 std.server。
```

### 不抽到基础库

```text
model: fiber / threads / processes
strategy: dispatch / reuse_port
handler dispatch 与 worker bootstrap
limits 组合
caps / require / on_unsupported
server stats
model 级 join / shutdown 策略
```

这些是应用层编排策略，不是协议原语。

## 2. S0：盘点与边界冻结

产出：

```text
本计划文档
现有 server runtime C++ 能力清单
基础库 / std.server 责任表
```

验收：

```text
docs sync 通过
boundary check 通过
不改公开 API
```

## 3. S1：`std.sys` drain 原语（已完成）

### 目标

让自定义 accept loop 能感知运行时 shutdown，实现有界优雅关闭。

### API

```text
std.sys.drain_requested() -> bool
std.sys.drain_remaining_ms() -> int
std.sys.drain_expired() -> bool
```

语义：

```text
drain_requested   收到 SIGTERM / 控制台关闭事件
drain_remaining_ms 剩余时间；无 deadline 返回 -1，已过期返回 0
drain_expired     剩余时间为 0
```

自定义服务器可以：

```ski
while (!std.sys.drain_requested()) {
  let conn = await std.net.tcp_accept_async(listener, 1000);
  ...
}
```

### 实现位置

```text
src/platform/runtime_state.cpp        已有状态
src/interpreter/std_namespace.cpp      注册 std._sys 入口
src/builtins/...                       builtin 薄封装
```

已实现：

```text
src/runtime/builtin_ids.h
src/interpreter/std_namespace.cpp
src/builtins/env_builtin.cpp
```

### 测试

```text
SIGTERM 后 drain_requested 变 true
deadline 剩余时间递减
过期后 drain_expired 为 true
现有 http_drain_test 不回归
```

风险：低。

## 4. S2：`std.ipc.shared_state`（POSIX-only，已完成）

### 目标

让自定义 `processes + reuse_port` 服务器拥有跨进程计数和停止标志。

### 结构

```text
lib/std/ipc.ski          Script 公共 API
src/builtins/ipc_shared.cpp 私有 native 实现
```

已实现：

```text
lib/std/ipc.ski
src/builtins/ipc_shared.cpp
src/builtins/ipc_shared.h
tests/ski/ipc_shared.ski
tests/cases/stdlib_builtins.py  双进程计数测试
```

### API

```text
ipc.shared_state(path[, options]) -> SharedState
shared.load(slot) -> int
shared.store(slot, value)
shared.fetch_add(slot, delta) -> int
shared.compare_exchange(slot, expected, desired) -> bool
shared.close()
```

`options`：

```text
create: bool
slots: list<string>
remove_on_close: bool
```

第一版只支持 `i64` slot；布尔标志用 `0/1`。

### 实现约束

```text
POSIX file-backed mmap
O_NOFOLLOW
chmod 0600
固定 size
64 位对齐
lock-free 原子操作
Windows 返回 ipc.unsupported_platform
```

### 错误 kind

```text
ipc.unsupported_platform
ipc.invalid_state
ipc.state_mismatch
ipc.invalid_value
```

### 测试

```text
单进程 create/open/close
两个子进程并发 fetch_add
stopping 标志跨进程可见
slot 列表不一致报错
magic/version 错误
Windows 跳过
```

风险：中。暂不用于替换 `std.server` 内部热路径。

## 5. S3：连接跟踪 / 强制关闭（已完成，最小实现）

### 目标

让自定义服务器也能实现 drain 超时后的连接强制关闭。

### API

```text
std.net.connection_registry() -> registry
registry.add(connection)
registry.remove(connection) -> bool
registry.contains(connection) -> bool
registry.size() -> int
registry.close_all() -> int
```

已实现：

```text
src/builtins/net_registry.cpp
src/builtins/net_registry.h
tests/ski/net_registry.ski
```

### 语义

- registry 持有连接引用，并作为 GC 子节点访问；
- `close_all()` 关闭所有跟踪连接并返回数量，registry 可继续使用；
- registry 销毁时关闭仍被跟踪的连接；
- `remove()` 只移除跟踪，不关闭连接；
- 连接身份按底层 native handle 判断。

风险：低。用户仍可选择自己维护连接列表。

## 6. S4：HTTP/2 低层 server 会话（已完成）

### 目标

让用户不依赖 `std.server` 也能实现 HTTP/2 服务端。

### 已实现 API

```text
std.http.h2_session(stream, handler[, options]) -> int
```

- `stream` 必须是已建立的 HTTP/2 字节流（TLS ALPN `h2` 或 h2c prior knowledge）；
- 函数接管并关闭 stream；
- handler 与统一 server 的 HTTP/2 handler 相同：`func(request) -> response`；
- 返回本次连接处理的请求数。

options：

```text
max_requests
max_per_connection
idle_timeout_ms
handler_timeout_ms
max_body_bytes
max_concurrent_streams
stream_request_body
on_request_body
```

实现复用：

```text
http2_serve_connection
h2_server_state
nghttp2 stream / flow control / GOAWAY
```

已实现：

```text
src/builtins/http2.cpp
  B_http2_h2_session
  http2_h2_session_builtin
tests/cases/net.py  原始 TCP + h2c 会话测试
```

### 测试

```text
h2c prior knowledge
TLS ALPN h2
多 stream 并发
GOAWAY / RST_STREAM
与 std.server fiber HTTP/2 行为一致
```

风险：中。复用现有 `http2_serve_connection`，不暴露内部 state。

## 7. S5：示例与测试（已完成）

示例：

```text
examples/server/custom_tcp_echo.ski
examples/server/custom_tls_echo.ski
examples/server/custom_http1.ski
examples/server/custom_h2.ski
examples/server/shared_counter.ski
examples/server/README.md
```

测试：

```text
tests/cases/server_api.py       custom_http1 / custom_tcp_echo smoke
tests/cases/net.py              raw h2c + h2_session
tests/ski/net_registry.ski  connection registry
tests/ski/ipc_shared.ski    POSIX shared_state
tests/cases/stdlib_builtins.py  双进程 shared counter
```

## 8. S6：回接 `std.server`（已完成）

目标：让 `std.server` 复用已抽取的基础原语，减少重复实现。

已完成：

```text
1. drain 状态复用
   drain_effective_timeout 移入 platform/runtime_state
   std.server 直接调用，不再经过 http_server_* 转发
   std.sys.drain_effective_timeout 暴露同一语义

2. HTTP/2 路径复用
   std.http.h2_session 与 std.server 共用 http2_serve_connection
   不重复实现 nghttp2 stream / flow control / GOAWAY

3. shared_state 评估后不回接
   std.server 的 http_shared_state 是 C++ 热路径原子结构；
   std.ipc.shared_state 是 POSIX-only 脚本对象，有独立生命周期和调用开销。
   两者保持独立，避免为了形式统一牺牲 server 热路径。
```

要求：

```text
行为不变
性能不明显回退
现有 ctest / http_drain_test 全绿
```

## 9. 非目标

```text
通用 protocol plugin 接口（已转入 G 阶段）
把 model/strategy/limits/caps/stats 下沉
Windows shared_state
裸指针 / 任意 offset 暴露
为了抽象牺牲 HTTP 热路径性能
```

## 10. 触发条件

```text
S1  任意自定义 server / accept loop 需要 graceful shutdown
S2  自定义 processes + reuse_port 服务需要共享计数
S3  自定义 server 需要 force-close drain
S4  用户需要不依赖 std.server 的 HTTP/2 server
S5  对应阶段完成后补示例
S6  基础原语稳定后再考虑回接
```

## 11. 验收

```text
std.server 公开 API 不变
基础库新增能力可独立使用
ctest 全绿
docs sync / boundary check 通过
base script 不依赖 application script
```

## 12. 风险

| 风险 | 缓解 |
| --- | --- |
| 基础 API 过早冻结 | 先 internal-first，再公开 |
| HTTP/2 抽象泄漏 | 单独设计 stream/flow control，不暴露内部 state |
| shared_state 跨平台复杂 | 明确 POSIX-only，Windows 报错 |
| 抽取后 std.server 回退 | 分阶段回接，保留现有测试 |
| 性能下降 | 基础原语只做连接/运行时粒度，不进入每帧热路径 |
