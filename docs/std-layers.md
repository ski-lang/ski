# 标准库分层

`std` 公开模块按核心程度分为五层：

```text
runtime      语言运行时、错误、任务、类型、引用、模块加载
data         容器、字符串、字节、数学、编码、tensor
service      IO、文件、网络、存储、安全、协议
compute      可选算法与推理
application  examples / 独立 package
```

分层描述维护在：

```text
src/interpreter/std_layers.h
src/interpreter/std_layers.cpp
```

## 模块分布

### runtime

```text
std.assert
std.entry
std.error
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
std.iter
std.json
std.list
std.math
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
std.tls
std.time
std.websocket
```

### compute

```text
std.linalg
std.nn
```

规划中（当前未注册）：`std.image`、`std.audio`、`std.graphics`、`std.mesh` 同属 `compute` 层。

## feature matrix

| 模块 | feature | 默认 |
| --- | --- | --- |
| `std.ffi` | `SKI_ENABLE_FFI` | 可选 |
| `std.db` | `SKI_ENABLE_DB` | 可选 |
| `std.tls` | `SKI_ENABLE_TLS` | 可选 |
| `std.http` | `SKI_ENABLE_HTTP2` 仅影响 `h2_session` | 模块始终存在 |

`std.crypto` / `std.password` / `std.compress` 当前属于 service，但默认随构建启用；
如果未来需要单独裁剪，应增加独立 feature，而不是直接移出 `std`。

## 边界决定

### tensor

```text
std.tensor -> data
```

`tensor` 是内建 COW 值类型，默认编译；构造、索引、切片、reshape、元素运算和
基础归约属于核心数据能力。

### linalg / media / graphics / mesh / nn

```text
std.linalg  -> compute
std.image   -> compute（规划中，当前未注册）
std.audio   -> compute（规划中，当前未注册）
std.graphics -> compute（规划中，当前未注册）
std.mesh     -> compute（规划中，当前未注册）
std.nn       -> compute
```

`std.linalg` 是脚本算法层；`std.image` / `std.audio` / `std.graphics` / `std.mesh`
规划为同层的媒体与图形基础算法包；`std.nn` 是可选推理层。媒体文件格式/编解码由第三方
native plugin / 外部包提供，OpenGL / Vulkan / Metal 等设备与渲染接口不属于这些 std 包；
OpenBLAS / LAPACK、GPU 或 ONNX 后端属于 `compute` 的实现后端，不是新的核心模块。

### cache / kv / rpc / db

```text
std.cache -> service
std.kv    -> service
std.rpc   -> service
std.db    -> service
```

这些模块暂时保留在 `std`。它们需要网络、存储或驱动依赖，不属于核心层；
在标准库边界进一步收缩前，不迁移到 examples 或独立仓库。

### application

```text
web / auth / graph / lru / fsm / llm / mysql
```

继续留在 `examples` 或独立 package，不进入 `std` 注册表。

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
低层脚本依赖高层模块。
