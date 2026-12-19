# 嵌入式最小运行时规划

记录嵌入式档位的目标、编译分级开关与依赖裁剪决定。状态：**规划**。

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
| tensor / array / linalg / nn / grad | – | 可选 | ✓ |
| FFI | – | – | ✓ |
| TLS / HTTP2 | – | 可选 | ✓ |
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
- `kernel`（内部）若关闭 fibers，则不需要事件循环：同步 I/O 用平台层
  （`platform_file_*`、tty、单调时钟）替换 `uv_fs` / `uv_tty` / `uv_hrtime`，
  `uv_os_uname` 换成平台信息；
- 没有线程时不再需要 `uv_async` 的跨线程唤醒；信号（Ctrl-C）中断仍需要
  self-pipe 或等价机制；
- 只有在“保留 fiber 又完全去掉 libuv”时才需要第二套单线程循环
  （timer 堆 + poll/select/epoll/kqueue/WSAPoll + 唤醒）。这是数周级工作，
  embed 档不做。

## 5. 计算模块

`tensor / array / linalg / complex / nn / grad / train` 是独立能力，不属于
embed 的默认集；app 档默认关闭但可以显式打开，full 档默认打开：

```text
SKI_ENABLE_TENSOR=OFF   (embed 默认)
SKI_ENABLE_TENSOR=可选  (app)
SKI_ENABLE_TENSOR=ON    (full 或独立 compute 构建)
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
B0  特性名 + profile 预设 + 依赖校验（只生成 compile definitions）
B1  std manifest / std_namespace / builtins 条件化；embed 档可构建
B2  compute 特性拆分（tensor/array/linalg/nn/grad/train）
B3  网络与服务目标拆分（net / http / server / websocket）
B4  fibers 可选化（去掉 Boost.Context）
B5  libuv 可选化（需先处理 io/process/task 定时器）
B6  CI 矩阵：embed / app / app+tensor / full 四档构建 + 核心语义测试
```

## 8. 验收标准

- 三档都能构建；`embed` 不链接 OpenSSL / nghttp2 / tensor / FFI；
- 同一套语言核心测试在 embed 与 full 下语义一致；
- 被裁模块的 import / 调用给出明确错误，而不是链接失败或运行时崩溃；
- profile 只影响能力，不改变语言语义。

## 9. 待决问题

- `kernel` 是否必须去掉 libuv（需要先改 io / 事件循环），还是暂时保留；
- `regex`（PCRE2）属于 embed 还是可裁；
- `embed` 是否需要线程 / 进程（供宿主回调使用）；
- compute 是否再拆 tensor-only 与 nn。
