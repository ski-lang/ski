# 嵌入式最小运行时规划

记录嵌入式档位的目标、编译分级开关与依赖裁剪决定。状态：**B0–B3、B6 已实现；B4/B5 不排期（`kernel` 为内部层，`embed` / `app` / `full` 为对外档位）**。

## 1. 定位

- `kernel` 是内部层级（`ski_kernel` / `ski_kernel_std`），用于约束依赖方向，
  **不作为对外发布的版本**；
- 对外档位只有 `embed` / `app` / `full`；
- 嵌入场景：配置脚本、规则引擎、插件脚本、长期驻留的宿主进程。

## 2. 编译分级

```text
SKI_PROFILE=embed|app|full
```

`SKI_PROFILE` 只提供默认值；每个 `SKI_ENABLE_*` 都可以显式覆盖，且不满足的
组合在配置阶段报 `FATAL_ERROR`。

| 特性 | embed | app | full |
| --- | :-: | :-: | :-: |
| 语言核心 / VM / 解析器 | ✓ | ✓ | ✓ |
| fibers / task / generator | ✓ | ✓ | ✓ |
| fs / io / regex | ✓ | ✓ | ✓ |
| net / http / server / websocket | – | ✓ | ✓ |
| threads / process / worker / IPC | – | ✓ | ✓ |
| std.db | – | ✓（仅 SQLite） | ✓ |
| std.cache | – | – | ✓ |
| std.kv | – | ✓（仅 SQLite） | ✓ |
| tensor / array / linalg / nn / grad | ✓（仅内置 SIMD 后端） | ✓ | ✓ |
| tensor backend plugin（动态加载） | – | ✓ | ✓ |
| FFI | – | – | ✓ |
| TLS（OpenSSL / HTTPS） | – | ✓ | ✓ |
| HTTP2 | – | 可选 | ✓ |
| JIT | 可选 | 可选 | ✓ |

## 3. app 档的存储后端

app 档保留 `std.db` 与 `std.kv`，但只提供 SQLite 后端：

```text
SKI_ENABLE_DB=ON
SKI_ENABLE_SQLITE=ON
SKI_ENABLE_POSTGRES=OFF
SKI_ENABLE_MYSQL=OFF
SKI_ENABLE_ROCKSDB=OFF
SKI_ENABLE_LEVELDB=OFF
```

结果：

- `std.db.open(path)` 使用 SQLite；`postgres://` / `mysql://` 报
  “driver is not enabled in this build”；
- `std.kv.open(path)` 使用 SQLite；`rocksdb://` / `leveldb://` 报
  `kv.backend_unavailable`；
- `std.kv.drivers()` 只返回 `["sqlite"]`，`std.kv.available(name)` 是判断
  后端的统一入口；
- `std.cache`（Redis / Valkey）不属于 `std.kv`，app 档裁掉。

`std.kv` 的源码仍然 import `std._kv_rocks` / `std._kv_leveldb` 两个 native
facade；后端库关闭时它们存在但 `available()` 为 false。若要连 facade 模块也
去掉，需要单一 native facade 或构建期生成 `kv.ski`，目前不做。

## 4. libuv 与事件循环

- `embed` 保留 fibers，因此保留事件循环和 timer。若只是裁掉网络，
  **libuv 不需要替换**：它继续负责 loop / timer / stdio / fs；
- `kernel` 是内部层，不为它单独做 fibers 可选化；去 libuv 只作为内部实验，
  不影响 embed / app / full 任何发布档；
- 没有线程时不再需要 `uv_async` 的跨线程唤醒；信号（Ctrl-C）中断仍需要
  self-pipe 或等价机制；
- 只有在“保留 fiber 又完全去掉 libuv”时才需要第二套单线程循环
  （timer 堆 + poll/select/epoll/kqueue/WSAPoll + 唤醒）。这是数周级工作，
  不排期。

## 5. 计算模块

`tensor / array / linalg / complex / nn / grad / train` 在 embed / app / full 档默认开启；embed 档只使用内置 SIMD 后端，动态 tensor backend plugin 在 embed 档关闭（`SKI_ENABLE_TENSOR_PLUGIN=OFF`），`plugin_load` / `plugin_unload` 报明确错误，`plugin_list` 返回空列表：

```text
SKI_ENABLE_TENSOR=ON          (embed 默认，仅 SIMD 后端)
SKI_ENABLE_TENSOR_PLUGIN=OFF  (embed 默认)
SKI_ENABLE_TENSOR_PLUGIN=ON   (app / full)
```

核心 std（string/list/dict/math/error/assert/type/result/ops/traits）不依赖
tensor/array，裁剪风险低。

## 6. 依赖盘点（M0）

Release 对象大小，仅作量级参考：

```text
http / websocket   2.0 MB
tensor             ~0.9 MB（builtins + runtime）
ffi                0.8 MB
thread / worker    0.8 MB
net                0.4 MB
fs                 0.3 MB
process            0.2 MB
tls / crypto       0.2 MB
```

- `libuv`：net、process、io、filetype、os_info、event_loop、task、
  async_support、fiber、watch 使用；裁网络不会去掉 libuv；
- `Boost.Context`：仅 `fiber.cpp`；
- `OpenSSL`：仅 `tls.cpp`；`nghttp2`：仅 `http2*.cpp`；
- `PCRE2`：仅 `regex_builtin.cpp`；`libffi`：仅 `ffi/*`；
- 当前 stripped `ski.exe` 约 9.4 MB，ZIP 约 9.4 MB，NSIS 安装包约 7.4 MB；
  裁剪后的尺寸目标在 B1 实测后再定。

## 7. 实施阶段

```text
B0  特性名 + profile 预设 + 依赖校验（已完成：只生成 compile definitions）
B1  std manifest / std_namespace / builtins 条件化；embed 档可构建（已完成）
B2  compute 特性拆分（tensor/array/linalg/nn/grad/train）（已完成：builtins 与内嵌脚本；tensor 值表示与 kernel 仍在 runtime）
B3  网络与服务目标拆分（net / http / server / websocket）（已完成）
B4  （不排期）fibers 可选化；kernel 是内部层，收益有限
B5  （不排期）libuv 可选化；依赖 B4
B6  CI 矩阵：embed / app / app+tensor / full 四档构建 + 核心语义测试（tools/run_core_tests.py）（已完成）
```

B1 现状：

- `lib/std/modules.ski` 按能力条件加载模块；
- `std_layers` 的特性表同时驱动 native 模块内容和脚本包查找；
- 被裁模块的 import 报 `package not found: std.<name>`；
- builtin 的 C++ 目标已按能力拆分：网络（net/http/websocket）与 compute（tensor/linalg 及其 std 脚本）在 embed 下不编译、不链接；tensor 值表示与 kernel 仍在 `src/runtime`，留作后续。

## 8. 验收标准

- 三档都能构建；`embed` 不链接 OpenSSL / nghttp2 / tensor / FFI；
- 同一套语言核心测试在 embed 与 full 下语义一致；
- 被裁模块的 import / 调用给出明确错误，而不是链接失败或运行时崩溃；
- profile 只影响能力，不改变语言语义。

## 9. 已决事项

- `kernel` 保留 libuv（仅内部层，不是发布档位）；B4/B5（fibers / libuv 可选化）不排期。
- `regex`（PCRE2）归入 fs / io 能力，保留在 embed。
- embed 不包含 threads / process / worker / IPC，仅保留 fibers / task / generator。
- embed 保留 tensor / array / linalg / nn / grad，但只保留内置 SIMD 后端；动态 tensor backend plugin 只在 app / full 档提供。
- embed 没有网络，因此也不需要 OpenSSL（TLS 关闭时 OpenSSL 不查找、不链接）。
