# 核心标准库 API 契约

本文件是 P3 引入的公开 API 契约登记表，覆盖以下核心模块：

```text
std.io / std.fs / std.process / std.ipc / std.net
std.task / std.thread / std.list / std.dict / std.string / std.bytes
```

## 全局契约

- `timeout_ms`：必须是整数且 `>= 0`；`0` 表示不设置超时/无限等待，正数表示本次调用的总超时；负数或非整数在参数校验阶段报错，保持各模块既有错误 kind 与文本。
- `options`：必须是 dict；模块实现自己的允许 key 校验；`std.fs` / `std.ipc` 等使用 `*.invalid_option` 拒绝未知 key，`std.io` 为兼容旧调用保留未知 key 忽略行为（在下方契约中记录）。
- 同步 API 失败抛错；`try_*` 返回 `result`；`*_async` 返回与同步版本相同值类型或 task 形式，按模块文档使用 `await` / `launch` / `wait`。
- 资源所有权：`open` / `spawn` 返回的资源由调用方 `close`；借用句柄不取得进程生命周期；`close` 幂等性按各契约类说明。
- 错误 kind 和消息文本是兼容性契约：只允许新增更具体的 kind，不得静默改变既有错误路径的恢复语义。

## 契约类

| 契约类 | 规则 |
| --- | --- |
| `data-pure` | pure value/COW API; validates receiver/argument types and indices; no timeout/handle ownership; failures throw runtime errors; methods return updated or new values |
| `fs-op` | path arguments are checked; options validate allowed keys and reject unknown keys with fs.invalid_option; async variants return the same value type; failures throw fs.*; open returns an owned file handle |
| `fs-read` | path must be string; options validate encoding/errors/timeout_ms and reject unknown keys with fs.invalid_option; sync and *_async return the same value; failures throw fs.* |
| `fs-write` | path/data types are checked; options validate encoding/errors/timeout_ms and reject unknown keys with fs.invalid_option; returns written byte count; failures throw fs.* |
| `io-read` | timeout_ms=0 blocks until data/EOF; negative/non-int timeout is rejected; options must be dict; EOF returns null; IO errors throw io.*; stream is borrowed, no close |
| `io-stream` | stream operations validate options; close is idempotent and returns bool; stdio streams reject close with io.not_closable; seek/tell require seekable stream; buffered/select follow stream ownership rules |
| `io-write` | timeout_ms=0 blocks; negative/non-int timeout is rejected; options must be dict; returns written byte count; write_all throws io.short_write; stream is borrowed |
| `ipc-channel` | send/receive/close/reconnect operate on Channel; close is idempotent and releases owned child process; connect closes its borrowed transport stream; receive timeout does not discard partial frame bytes |
| `ipc-lock` | lock returns a guard with held/release; timeout_ms=0 waits indefinitely; release is idempotent |
| `ipc-script` | script package APIs validate arguments and protocol names; frame limits and timeout_ms=0 semantics match stdlib; errors use ipc.* or documented runtime errors; Channel owns child process only when spawned |
| `ipc-shared-state` | slot names must be strings; store/fetch_add/compare_exchange use atomic cross-process operations; close is idempotent; closed handles reject operations |
| `ipc-shared-value` | shared value operations are lock-protected; get/lock/set preserve data-only values; close/release follow underlying lock and file ownership |
| `net-address` | resolve/local_addr/peer_addr return documented dict/list shapes; family conversion rejects invalid strings; timeout_ms=0 means no timeout |
| `net-close` | close accepts any socket capability handle and is idempotent; it returns null |
| `net-tcp` | host/port/family/timeout arguments are validated; timeout_ms=0 means no timeout; returns socket/bytes/int as documented; network errors throw runtime errors; close is separate |
| `net-udp` | address/family/timeout arguments are validated; timeout_ms=0 means no timeout; datagrams are dict<string, any> with data/address/port; errors throw |
| `process-query` | wait/kill/close/pid/query operations validate target/options; wait timeout throws without killing the process unless terminate_on_timeout is true; close does not kill the process |
| `process-spawn` | command/options are validated; spawn_command/spawn_pipe return process handles with documented stdin/stdout ownership; process_io borrows stdio and exposes only public write/flush/read_line/read_exact/close |
| `process-worker` | worker handles are owned by caller; timeouts follow timeout_ms=0 wait semantics; worker failures return structured errors |
| `task-control` | launch/sleep/yield/scope/detach/cancel/done/in_fiber operate on task handles; timeout_ms=0 means no timeout; wait/cancel/detach return documented values |
| `task-limit` | rate_limit/acquire/bounded_parallel_map validate numeric/int options and return documented limiter/result values; errors throw |
| `task-result` | wait/try_wait/catch/timeout/select follow task result rules; try_* return result; wait timeout does not cancel the task; select timeout returns {index:-1, timeout:true} |
| `thread-spawn` | thread/worker handles and messages are typed userdata; options are dicts; spawn/pool functions return handles; debug_counts returns a stats dict |
| `thread-sync` | Channel/Shared/Locked/Message operations validate receiver and message types; select timeout_ms=0 means no timeout; try_broadcast returns {sent, full, closed}; broadcast returns null |
| `type` | public exported script type; methods are documented under their owning module |

## API 登记表

| API | 契约 | 静态签名 | 说明 |
| --- | --- | --- | --- |
| `std.bytes.builder` | `data-pure` | any: opaque mutable builder handle; method surface is runtime checked | opaque mutable builder handle; method surface is runtime checked |
| `std.bytes.byte_order` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.concat` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.find` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_bf16` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_byte` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_char` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_f16` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_f32` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_f64` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_hex` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_i32` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_int` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.from_string` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.get` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.hex` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.length` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.slice` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.to_char` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.to_int` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.to_string` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.bytes.view` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.delete` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.get` | `data-pure` | any: returns V, null, or the caller fallback; fallback type is dynamic | returns V, null, or the caller fallback; fallback type is dynamic |
| `std.dict.has` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.index_by` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.items` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.iter` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.iter_items` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.iter_keys` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.iter_values` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.keys` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.length` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.merge` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.new` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.dict.values` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.fs.append_bytes` | `fs-write` | static | typecheck_builtin_types / builtin spec |
| `std.fs.append_bytes_async` | `fs-write` | static | typecheck_builtin_types / builtin spec |
| `std.fs.append_text` | `fs-write` | static | typecheck_builtin_types / builtin spec |
| `std.fs.append_text_async` | `fs-write` | static | typecheck_builtin_types / builtin spec |
| `std.fs.chdir` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.copy` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.copy_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.cwd` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.exists` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.exists_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.glob` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.glob_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.listdir` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.listdir_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.mkdir` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.mkdir_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.mkdtemp` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.mkdtemp_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.open` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.open_mode` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.read_bytes` | `fs-read` | static | typecheck_builtin_types / builtin spec |
| `std.fs.read_bytes_async` | `fs-read` | static | typecheck_builtin_types / builtin spec |
| `std.fs.read_text` | `fs-read` | static | typecheck_builtin_types / builtin spec |
| `std.fs.read_text_async` | `fs-read` | static | typecheck_builtin_types / builtin spec |
| `std.fs.remove` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.remove_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.rename` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.rename_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.stat` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.stat_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.watch` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.which` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.which_async` | `fs-op` | static | typecheck_builtin_types / builtin spec |
| `std.fs.write_bytes` | `fs-write` | static | typecheck_builtin_types / builtin spec |
| `std.fs.write_bytes_async` | `fs-write` | static | typecheck_builtin_types / builtin spec |
| `std.fs.write_text` | `fs-write` | static | typecheck_builtin_types / builtin spec |
| `std.fs.write_text_async` | `fs-write` | static | typecheck_builtin_types / builtin spec |
| `std.io.buffered` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.close` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.close_async` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.copy` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.copy_async` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.eof` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.flush` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.flush_async` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.read` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_all` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_all_async` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_async` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_exact` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_exact_async` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_line` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_line_async` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_line_text` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_line_text_async` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_text` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.read_text_async` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.readable` | `io-read` | static | typecheck_builtin_types / builtin spec |
| `std.io.seek` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.seekable` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.select` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.tell` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.writable` | `io-stream` | static | typecheck_builtin_types / builtin spec |
| `std.io.write` | `io-write` | static | typecheck_builtin_types / builtin spec |
| `std.io.write_all` | `io-write` | static | typecheck_builtin_types / builtin spec |
| `std.io.write_all_async` | `io-write` | static | typecheck_builtin_types / builtin spec |
| `std.io.write_async` | `io-write` | static | typecheck_builtin_types / builtin spec |
| `std.io.write_text` | `io-write` | static | typecheck_builtin_types / builtin spec |
| `std.io.write_text_async` | `io-write` | static | typecheck_builtin_types / builtin spec |
| `std.ipc.Channel` | `ipc-channel` | inferred | script package inference / runtime validated |
| `std.ipc.Channel.close` | `ipc-channel` | inferred | script package inference / runtime validated |
| `std.ipc.Channel.pid` | `ipc-channel` | inferred | script package inference / runtime validated |
| `std.ipc.Channel.receive` | `ipc-channel` | inferred | script package inference / runtime validated |
| `std.ipc.Channel.reconnect` | `ipc-channel` | inferred | script package inference / runtime validated |
| `std.ipc.Channel.send` | `ipc-channel` | inferred | script package inference / runtime validated |
| `std.ipc.Channel.stats` | `ipc-channel` | inferred | script package inference / runtime validated |
| `std.ipc.Lock.release` | `ipc-lock` | inferred | script package inference / runtime validated |
| `std.ipc.SharedState.close` | `ipc-shared-state` | inferred | script package inference / runtime validated |
| `std.ipc.SharedState.compare_exchange` | `ipc-shared-state` | inferred | script package inference / runtime validated |
| `std.ipc.SharedState.fetch_add` | `ipc-shared-state` | inferred | script package inference / runtime validated |
| `std.ipc.SharedState.load` | `ipc-shared-state` | inferred | script package inference / runtime validated |
| `std.ipc.SharedState.slots` | `ipc-shared-state` | inferred | script package inference / runtime validated |
| `std.ipc.SharedState.store` | `ipc-shared-state` | inferred | script package inference / runtime validated |
| `std.ipc.SharedValue` | `ipc-shared-value` | inferred | script package inference / runtime validated |
| `std.ipc.SharedValue.get` | `ipc-shared-value` | inferred | script package inference / runtime validated |
| `std.ipc.SharedValue.lock` | `ipc-shared-value` | inferred | script package inference / runtime validated |
| `std.ipc.SharedValue.set` | `ipc-shared-value` | inferred | script package inference / runtime validated |
| `std.ipc.connect` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.decode_frame` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.encode_frame` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.lock` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.protocol` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.protocol_name` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.read_frame` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.select` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.shared_state` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.shared_value` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.spawn` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.ipc.write_frame` | `ipc-script` | inferred | script package inference / runtime validated |
| `std.list.append` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.binary_search` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.builder` | `data-pure` | any: opaque mutable builder handle; method surface is runtime checked | opaque mutable builder handle; method surface is runtime checked |
| `std.list.chunk` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.contains` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.filter` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.group_by` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.index` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.is_sorted` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.iter` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.length` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.map` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.new` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.reduce` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.reverse` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.slice` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.sort` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.sort_by` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.sort_desc` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.top_k` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.unique` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.unique_by` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.window` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.list.zip` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.net.address_family` | `net-address` | static | typecheck_builtin_types / builtin spec |
| `std.net.close` | `net-close` | static | typecheck_builtin_types / builtin spec |
| `std.net.connection_registry` | `net-address` | any: returns an internal native registry userdata without a public named type | returns an internal native registry userdata without a public named type |
| `std.net.local_addr` | `net-address` | static | typecheck_builtin_types / builtin spec |
| `std.net.resolve` | `net-address` | static | typecheck_builtin_types / builtin spec |
| `std.net.resolve_async` | `net-address` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_accept` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_accept_async` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_connect` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_connect_async` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_listen` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_listen_async` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_peer_addr` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_recv` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_recv_async` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_send` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_send_async` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_shutdown` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.tcp_shutdown_async` | `net-tcp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_bind` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_bind_async` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_open` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_recvfrom` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_recvfrom_async` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_sendto` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_sendto_async` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_set_broadcast` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_set_membership` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_set_multicast_loop` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_set_multicast_ttl` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.net.udp_set_ttl` | `net-udp` | static | typecheck_builtin_types / builtin spec |
| `std.process.children` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.close` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.command` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.command_status` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.io` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.kill` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.pid` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.result` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.rss` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.run_command` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.run_entry` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.run_function` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.spawn_command` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.spawn_entry` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.spawn_function` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.spawn_pipe` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.spawn_worker` | `process-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.process.stderr_mode` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.tree_rss` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.wait` | `process-query` | static | typecheck_builtin_types / builtin spec |
| `std.process.worker_call` | `process-worker` | static | typecheck_builtin_types / builtin spec |
| `std.process.worker_cancel` | `process-worker` | static | typecheck_builtin_types / builtin spec |
| `std.process.worker_drain` | `process-worker` | static | typecheck_builtin_types / builtin spec |
| `std.process.worker_ping` | `process-worker` | static | typecheck_builtin_types / builtin spec |
| `std.process.worker_result` | `process-worker` | static | typecheck_builtin_types / builtin spec |
| `std.process.worker_shutdown` | `process-worker` | static | typecheck_builtin_types / builtin spec |
| `std.process.worker_submit` | `process-worker` | static | typecheck_builtin_types / builtin spec |
| `std.string.as_bytes` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.builder` | `data-pure` | any: opaque mutable builder handle; method surface is runtime checked | opaque mutable builder handle; method surface is runtime checked |
| `std.string.contains` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.ends_with` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.find` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.format` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.join` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.length` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.repeat` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.replace` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.split` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.starts_with` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.substr` | `data-pure` | any: gradual union inference compatibility with existing seed frontend scripts | gradual union inference compatibility with existing seed frontend scripts |
| `std.string.to_lower` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.to_upper` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.trim` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.trim_end` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.string.trim_start` | `data-pure` | static | typecheck_builtin_types / builtin spec |
| `std.task.acquire` | `task-limit` | static | typecheck_builtin_types / builtin spec |
| `std.task.bounded_parallel_map` | `task-limit` | static | typecheck_builtin_types / builtin spec |
| `std.task.cancel` | `task-control` | static | typecheck_builtin_types / builtin spec |
| `std.task.catch` | `task-result` | static | typecheck_builtin_types / builtin spec |
| `std.task.detach` | `task-control` | static | typecheck_builtin_types / builtin spec |
| `std.task.done` | `task-control` | static | typecheck_builtin_types / builtin spec |
| `std.task.in_fiber` | `task-control` | static | typecheck_builtin_types / builtin spec |
| `std.task.launch` | `task-control` | static | typecheck_builtin_types / builtin spec |
| `std.task.rate_limit` | `task-limit` | static | typecheck_builtin_types / builtin spec |
| `std.task.retry` | `task-result` | static | typecheck_builtin_types / builtin spec |
| `std.task.scope` | `task-control` | any: callback callability diagnostic is intentionally runtime-validated for compatibility | callback callability diagnostic is intentionally runtime-validated for compatibility |
| `std.task.select` | `task-result` | static | typecheck_builtin_types / builtin spec |
| `std.task.sleep` | `task-control` | static | typecheck_builtin_types / builtin spec |
| `std.task.timeout` | `task-result` | static | typecheck_builtin_types / builtin spec |
| `std.task.try_wait` | `task-result` | static | typecheck_builtin_types / builtin spec |
| `std.task.try_wait_all` | `task-result` | static | typecheck_builtin_types / builtin spec |
| `std.task.wait` | `task-result` | static | typecheck_builtin_types / builtin spec |
| `std.task.wait_all` | `task-result` | static | typecheck_builtin_types / builtin spec |
| `std.task.yield` | `task-control` | static | typecheck_builtin_types / builtin spec |
| `std.thread.Channel` | `thread-sync` | static | typecheck_builtin_types / builtin spec |
| `std.thread.Channel.unbounded` | `thread-sync` | static | typecheck_builtin_types / builtin spec |
| `std.thread.Locked` | `thread-sync` | static | typecheck_builtin_types / builtin spec |
| `std.thread.Message.from` | `thread-sync` | static | typecheck_builtin_types / builtin spec |
| `std.thread.Shared` | `thread-sync` | static | typecheck_builtin_types / builtin spec |
| `std.thread.broadcast` | `thread-sync` | static | typecheck_builtin_types / builtin spec |
| `std.thread.debug_counts` | `thread-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.thread.pool` | `thread-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.thread.select` | `thread-sync` | static | typecheck_builtin_types / builtin spec |
| `std.thread.spawn_entry` | `thread-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.thread.spawn_function` | `thread-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.thread.spawn_script` | `thread-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.thread.spawn_source` | `thread-spawn` | static | typecheck_builtin_types / builtin spec |
| `std.thread.try_broadcast` | `thread-sync` | static | typecheck_builtin_types / builtin spec |

## 回归测试

契约回归位于 `tests/cases/api_contracts.py`，覆盖：

- `timeout_ms` 负数/类型错误与 `0` 语义；
- options 类型错误、未知 key 拒绝与兼容忽略路径；
- `close` 幂等性、标准流不可关闭、`ipc.connect` 借用流关闭语义；
- `try_*` / `*_async` / `result` 返回约定和 handle 所有权路径。

运行：

```text
python3 tools/check_api_contracts.py
```
