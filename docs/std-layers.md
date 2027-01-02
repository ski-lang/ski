# 标准库分层

`std` 公开模块按核心程度分为五层：

```text
runtime      语言运行时、错误、任务、类型、引用、模块加载
data         容器、字符串、字节、数学、编码、tensor
service      IO、文件、网络、存储、安全、协议
compute      可选算法与推理
application  examples / 独立 package
```

分层描述的唯一元数据源是：

```text
src/interpreter/std_layers.h
src/interpreter/std_layers.cpp
```

元数据表：

```text
std_layer_spec           module / layer / feature / distribution / kind / visibility
std_private_module_spec  private native module / public module（或 nullptr）
std_feature_dependency   feature / target / kind（hard 或 soft）
```

`std_feature_for_module` 从 private → public 映射和 `std_layer_spec` 派生 feature，
`check_boundaries.py` / `check_docs_sync.py` 读取同一份元数据并校验
`modules.ski`、`builtin_registry.cpp` 和本文档。

P0 审计与冻结结论见 [`std-layering-audit.md`](std-layering-audit.md)；
实施阶段见 [`std-layering-plan.md`](std-layering-plan.md)。

## 模块分布

当前公开 `std` 模块共 74 个：runtime 15、data 28、service 27、compute 4、
application 0。`application` 只用于 `extras` / 独立 package，不进入 `std`
注册表。

### runtime

```text
std.assert
std.entry
std.error
std.gc
std.generator
std.meta
std.module
std.native
std.ref
std.result
std.task
std.thread
std.type
std.utils
std.worker
```

### data

```text
std.array
std.bytes
std.complex
std.deque
std.dict
std.dict_key
std.enum
std.encoding
std.fn
std.heap
std.inplace
std.iter
std.json
std.list
std.math
std.matrix
std.ops
std.pair
std.path
std.regex
std.set
std.string
std.struct
std.tensor
std.traits
std.tuple
std.unicode
std.vector
```

### service

```text
std.cache
std.compress
std.config
std.console
std.crypto
std.db
std.env
std.ffi
std.fs
std.http
std.io
std.ipc
std.kv
std.log
std.metrics
std.net
std.password
std.process
std.random
std.rpc
std.server
std.sys
std.syntax
std.test
std.tls
std.time
std.websocket
```

### compute

```text
std.grad
std.linalg
std.nn
std.train
```

规划中（当前未注册）：`std.image`、`std.audio`、`std.graphics`、`std.mesh` 同属 `compute` 层。

### distribution 分类

`distribution` 与 `layer` 是两个正交维度：

```text
base        标准库基础模块（当前 66 个）
extension   标准库内的高层组合 / 可选门面模块（当前 8 个，仍留在 std）
application 不进入 std 注册表的 examples / 独立 package
```

当前 `extension` 模块（8 个，全部为 script 且 feature 非 `always`）：

```text
std.cache
std.grad
std.kv
std.metrics
std.nn
std.rpc
std.server
std.train
```

P4 收口规则：

- `extension` 必须是 script 模块且必须有可裁剪 feature，由
  `tools/check_boundaries.py` 强制检查；
- `application` 不进入 `std` 注册表，仅用于 `extras` / 独立 package；
- feature 被关闭时，`import std.<name>` 对 script / native 模块统一返回
  `package not found: std.<name>`，不会回退到源码目录解析；
- `base` 不能依赖 `extension` / `application`；`extension` 可以依赖 `base`
  或同层既有方向；
- 公开 `std.*` 路径和已有签名保持不变，分类调整只影响元数据、feature gate 与检查器。

## feature matrix

非 `always` feature 的模块如下（`std.compress` 模块始终存在；其 gzip / zlib /
brotli codec 受 `SKI_ENABLE_COMPRESSION` 与 ZLIB/BROTLI 探测影响）：

| 模块 | feature | 说明 |
| --- | --- | --- |
| `std.thread` | `threads` | `SKI_ENABLE_THREADS` |
| `std.worker` | `threads` | `SKI_ENABLE_THREADS` |
| `std.process` | `process` | `SKI_ENABLE_PROCESS` |
| `std.ipc` | `process` | `SKI_ENABLE_PROCESS` |
| `std.rpc` | `process` | `SKI_ENABLE_PROCESS` |
| `std.net` | `net` | `SKI_ENABLE_NET` |
| `std.http` | `http` | `SKI_ENABLE_HTTP` |
| `std.http` 的 `h2_session` | `http2` | `SKI_ENABLE_HTTP2`（函数级能力） |
| `std.websocket` | `websocket` | `SKI_ENABLE_WEBSOCKET` |
| `std.server` | `http_server` | `SKI_ENABLE_HTTP_SERVER` |
| `std.metrics` | `http_server` | `SKI_ENABLE_HTTP_SERVER` |
| `std.tensor` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.complex` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.array` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.matrix` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.vector` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.linalg` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.grad` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.nn` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.train` | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.ffi` | `ffi` | `SKI_ENABLE_FFI` |
| `std.db` | `db` | `SKI_ENABLE_DB` |
| `std.tls` | `tls` | `SKI_ENABLE_TLS` |
| `std.cache` | `cache` | `SKI_ENABLE_CACHE` |
| `std.kv` | `kv` | `SKI_ENABLE_KV` |

构建配置中的 hard feature 依赖：

```text
SKI_ENABLE_HTTP          需要 SKI_ENABLE_NET
SKI_ENABLE_HTTP_SERVER   需要 SKI_ENABLE_HTTP
SKI_ENABLE_WEBSOCKET     需要 SKI_ENABLE_HTTP
SKI_ENABLE_TLS           需要 SKI_ENABLE_NET
SKI_ENABLE_HTTP2         需要 SKI_ENABLE_HTTP
```

脚本层的 soft feature 引用（feature 关闭时保持既有运行时分支/诊断，不新增拒绝）：

```text
std.server (http_server) -> std.net / std.process / std.thread / std.http / std.tls
std.cache  (cache)       -> std.net / std.tls
std.kv     (kv)          -> std.db / 私有 _kv_rocks / _kv_leveldb
```

`std.crypto` / `std.password` / `std.compress` 当前属于 service，但默认随构建启用；
如果未来需要单独裁剪，应增加独立 feature，而不是直接移出 `std`。

## 边界决定

### 依赖方向

```text
runtime -> runtime
data    -> runtime / data
service -> runtime / data / service
compute -> runtime / data / compute
```

`compute -> service` 默认禁止；冻结的显式例外仅：

```text
std.grad -> std.env / std.random
std.nn   -> std.random
```

新增 `compute -> service` 依赖必须修改 allowlist 并经过评审，不能仅依赖 layer rank。

`base` 不能依赖 `extension` / `application`；`extension` 可以依赖 `base`
（以及同层 extension 的既有方向）；`application` 不进入 `std` 注册表。

### tensor

```text
std.tensor -> data
```

`tensor` 是内建 COW 值类型，默认编译；构造、索引、切片、reshape、元素运算和
基础归约属于核心数据能力。

### linalg / media / graphics / mesh / nn / grad / train

```text
std.linalg  -> compute
std.grad    -> compute
std.nn      -> compute
std.train   -> compute
std.image   -> compute（规划中，当前未注册）
std.audio   -> compute（规划中，当前未注册）
std.graphics -> compute（规划中，当前未注册）
std.mesh    -> compute（规划中，当前未注册）
```

`std.linalg` 是脚本算法层；`std.image` / `std.audio` / `std.graphics` / `std.mesh`
规划为同层的媒体与图形基础算法包；`std.nn` / `std.grad` / `std.train` 是可选
计算与推理层。媒体文件格式/编解码由第三方 native plugin / 外部包提供；
OpenGL / Vulkan / Metal 等设备与渲染接口不属于这些 std 包；
OpenBLAS / LAPACK、GPU 或 ONNX 后端属于 `compute` 的实现后端，不是新的核心模块。

### cache / kv / rpc / db / server / metrics

```text
std.cache   -> service + extension
std.kv      -> service + extension
std.rpc     -> service + extension
std.db      -> service
std.server  -> service + extension
std.metrics -> service + extension
```

这些模块暂时保留在 `std`。它们需要网络、存储或驱动依赖，不属于核心 runtime/data；
在标准库边界进一步收缩前，不迁移到 examples 或独立仓库。

### application

```text
web / auth / graph / lru / fsm / llm / mysql
```

继续留在 `examples` / `extras` 或独立 package，不进入 `std` 注册表。

## 内部 / 私有接口规则

- 公开 `std` 用户 API 不以下划线开头，并必须进入文档同步检查；
- 导出 struct 中以下划线开头的字段为包内私有实现存储，不属于公共 API；
- 跨模块内部 helper 优先放在 `lib/std/internal/`、`std._raw.*` 或 private native
  模块，不通过公共可发现字段传递；
- P2 已将 `process_io` 的帧级缓冲操作迁到私有 `std._process_io` 模块
  （`fill` / `peek_line` / `peek_exact` / `consume` / `consume_line` /
  `pending_size`），`process_io` 值本身只保留公开方法；`Channel` 的底层
  transport 通过包内私有 `_io` 字段访问，不再暴露公共 `io` 字段；
- `lib/std/internal/container_adapter.ski`、`std._script` 和 private native 模块
  （如 `std._ipc_shared`、`std._kv_rocks`、`std._kv_leveldb`）保持内部可见性。

## 注册策略

顶层 builtin 模块统一通过：

```text
src/interpreter/builtin_registry.cpp
```

注册：

```text
builtin_module_spec  模块级描述：private 名、public 名
builtin_spec         函数级描述：ID、模块、名字、简单签名、feature
```

规则：

```text
runtime / data  始终注册，不允许 feature gate
service         允许模块级或函数级 feature
compute         可选模块或插件
application     不进入 std
```

脚本模块的层信息同样记录在 `std_layers.cpp` 中；`check_boundaries.py` 会拒绝
低层脚本依赖高层模块。P1 将把这里的模块 / feature / distribution 表改为单一
元数据源并自动校验文档一致性。

## 新增模块检查清单

新增或调整 `std.*` 模块必须按以下顺序完成，缺一不可：

1. 选择 `layer` / `distribution` / `feature` / `visibility`（公开模块通常为 `public_api`）；
   新增模块默认 script；`extension` 必须 script 且 feature 非 `always`；
   `application` 不进入 std 注册表。
2. 更新单一元数据源 `src/interpreter/std_layers.cpp`（`std_layer_spec`，必要时
   `std_private_module_spec` / `std_feature_dependency`）、
   `src/interpreter/builtin_registry.cpp` 的 private/public 模块描述和
   `lib/std/modules.ski`；同步 `std_layers.h` feature 枚举与
   `package_std.cpp` 的 `std_feature_known` / `std_feature_enabled`。
3. 实现脚本 `lib/std/<name>.ski` 或 native builtin；公共入口补齐
   `typecheck_builtin_types.cpp` 静态签名；无法静态签名的入口必须在
   `docs/std-api-contracts.md` 写明 `any:` 原因并登记到
   `tools/check_api_contracts.py` 的例外表；禁止未登记的公共下划线 API 或内部钩子泄漏。
4. 更新 `docs/std-layers.md` 模块表 / feature matrix、`docs/stdlib.md`、
   `SYNTAX.md` 与 `docs/std-api-contracts.md`；补充错误路径测试和 feature 关闭
   导入测试（统一诊断为 `package not found: std.<name>`）。
5. 本地运行 `boundary_check`（含 `--self-test`）、`docs_sync`（含 `--self-test`）、
   `check_api_contracts`、typecheck 定向测试和完整 core 回归：
   `ctest --test-dir build -L core --output-on-failure`。

以上检查对应的 CTest 项均标记 `core;docs`：`docs_sync_test`、
`boundary_check_test`、`stdlib_layering_policy_test`、
`stdlib_docs_layering_policy_test`、`stdlib_api_contracts_test`，失败即阻止合并。

## 后续可选

- 由 `src/interpreter/std_layers.cpp` 生成 `docs/std-layers.md` 的模块 / feature 表格；
- 按 layer 生成 API 契约覆盖率与静态签名覆盖报告；
- 为 extension / application 包提供独立测试矩阵（feature off 组合、embed/app/full
  profile 组合）；
- 将内部 helper 的跨包访问进一步收紧为编译期 / 运行时强制的 private 模块边界。
