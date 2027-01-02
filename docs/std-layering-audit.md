# 标准库 API 与包分层 P0 审计

| 项 | 内容 |
| --- | --- |
| 状态 | P0 已完成（2027-01-02） |
| 对应计划 | [`std-layering-plan.md`](std-layering-plan.md) |
| 范围 | 仅审计与冻结分类；未修改运行时、语法、诊断或公共 API |

本审计以当前 `lib/std/modules.ski`、`src/interpreter/std_layers.cpp`、
`src/interpreter/builtin_registry.cpp`、`lib/std/*.ski` 与
`tools/check_boundaries.py` / `tools/check_docs_sync.py` 为依据。

## 1. 基线事实

- 公开 `std` 模块共 **74** 个：`std_layers.cpp` 与 `modules.ski` 的 74 个公开模块集合一致；
- runtime 15 个、data 28 个、service 27 个、compute 4 个、application 0 个（`application`
  只用于 examples / 独立 package，不进入 `std` 注册表）；
- 公开脚本模块 23 个，公开 native 模块 51 个；共有 59 个 native private 模块描述
  （含无公开名的内部 `_script`）；
- `lib/std` 共有 465 个公开 `export` 声明，`docs_sync` 当前通过：公开 export、公开契约、
  模块列表和文档保持同步；
- `check_boundaries.py` 当前通过：C++ L0–L4 include / link 边界、脚本 base/application
  集合和脚本引用层级检查均通过；
- 脚本模块未发现 `std.*` 引用环；`compute -> service` 存在 3 条既有引用：
  `std.grad -> std.env`、`std.grad -> std.random`、`std.nn -> std.random`；
- 没有发现 `export func _*` 或 `export struct _*`；公共 struct 中存在 16 个带下划线私有
  字段的公开结构体。

## 2. 模块清单（P0 冻结分类）

列含义：

- `layer`：依赖方向层（runtime < data < service < compute）；
- `distribution`：`base` 或 `extension`；`application` 保留给 `extras` / 独立 package；
- `kind`：`native` 或 `script`；
- `feature`：`modules.ski` 条件与 `std_layers.cpp` 中应一致的 feature；
- `manifest condition`：当前 `lib/std/modules.ski` 条件。

| 模块 | layer | distribution | kind | feature | manifest condition |
| --- | --- | --- | --- | --- | --- |
| `std.assert` | runtime | base | native | `always` | `always` |
| `std.entry` | runtime | base | native | `always` | `always` |
| `std.error` | runtime | base | native | `always` | `always` |
| `std.gc` | runtime | base | native | `always` | `always` |
| `std.generator` | runtime | base | native | `always` | `always` |
| `std.meta` | runtime | base | native | `always` | `always` |
| `std.module` | runtime | base | native | `always` | `always` |
| `std.native` | runtime | base | native | `always` | `always` |
| `std.ref` | runtime | base | native | `always` | `always` |
| `std.result` | runtime | base | native | `always` | `always` |
| `std.task` | runtime | base | native | `always` | `always` |
| `std.thread` | runtime | base | native | `threads` | `SKI_ENABLE_THREADS` |
| `std.type` | runtime | base | native | `always` | `always` |
| `std.utils` | runtime | base | native | `always` | `always` |
| `std.worker` | runtime | base | native | `threads` | `SKI_ENABLE_THREADS` |
| `std.array` | data | base | script | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.bytes` | data | base | native | `always` | `always` |
| `std.complex` | data | base | script | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.deque` | data | base | native | `always` | `always` |
| `std.dict` | data | base | native | `always` | `always` |
| `std.dict_key` | data | base | script | `always` | `always` |
| `std.encoding` | data | base | native | `always` | `always` |
| `std.enum` | data | base | native | `always` | `always` |
| `std.fn` | data | base | native | `always` | `always` |
| `std.heap` | data | base | native | `always` | `always` |
| `std.inplace` | data | base | script | `always` | `always` |
| `std.iter` | data | base | native | `always` | `always` |
| `std.json` | data | base | native | `always` | `always` |
| `std.list` | data | base | native | `always` | `always` |
| `std.math` | data | base | native | `always` | `always` |
| `std.matrix` | data | base | script | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.ops` | data | base | script | `always` | `always` |
| `std.pair` | data | base | native | `always` | `always` |
| `std.path` | data | base | script | `always` | `always` |
| `std.regex` | data | base | native | `always` | `always` |
| `std.set` | data | base | native | `always` | `always` |
| `std.string` | data | base | native | `always` | `always` |
| `std.struct` | data | base | native | `always` | `always` |
| `std.tensor` | data | base | native | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.traits` | data | base | script | `always` | `always` |
| `std.tuple` | data | base | native | `always` | `always` |
| `std.unicode` | data | base | native | `always` | `always` |
| `std.vector` | data | base | script | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.cache` | service | extension | script | `cache` | `SKI_ENABLE_CACHE` |
| `std.compress` | service | base | native | `always` | `always` |
| `std.config` | service | base | script | `always` | `always` |
| `std.console` | service | base | native | `always` | `always` |
| `std.crypto` | service | base | native | `always` | `always` |
| `std.db` | service | base | native | `db` | `SKI_ENABLE_DB` |
| `std.env` | service | base | native | `always` | `always` |
| `std.ffi` | service | base | native | `ffi` | `SKI_ENABLE_FFI` |
| `std.fs` | service | base | native | `always` | `always` |
| `std.http` | service | base | native | `http` | `SKI_ENABLE_HTTP` |
| `std.io` | service | base | native | `always` | `always` |
| `std.ipc` | service | base | script | `process` | `SKI_ENABLE_PROCESS` |
| `std.kv` | service | extension | script | `kv` | `SKI_ENABLE_KV` |
| `std.log` | service | base | native | `always` | `always` |
| `std.metrics` | service | extension | script | `http_server` | `SKI_ENABLE_HTTP_SERVER` |
| `std.net` | service | base | native | `net` | `SKI_ENABLE_NET` |
| `std.password` | service | base | native | `always` | `always` |
| `std.process` | service | base | native | `process` | `SKI_ENABLE_PROCESS` |
| `std.random` | service | base | native | `always` | `always` |
| `std.rpc` | service | extension | script | `process` | `SKI_ENABLE_PROCESS` |
| `std.server` | service | extension | script | `http_server` | `SKI_ENABLE_HTTP_SERVER` |
| `std.syntax` | service | base | script | `always` | `always` |
| `std.sys` | service | base | native | `always` | `always` |
| `std.test` | service | base | script | `always` | `always` |
| `std.time` | service | base | native | `always` | `always` |
| `std.tls` | service | base | native | `tls` | `SKI_ENABLE_TLS` |
| `std.websocket` | service | base | native | `websocket` | `SKI_ENABLE_WEBSOCKET` |
| `std.grad` | compute | extension | script | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.linalg` | compute | base | script | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.nn` | compute | extension | script | `tensor` | `SKI_ENABLE_TENSOR` |
| `std.train` | compute | extension | script | `tensor` | `SKI_ENABLE_TENSOR` |

### 2.1 distribution 冻结结果

- `base`：其余 66 个公开模块；
- `extension`（8 个，仍留在 `std`，不迁移）：
  `std.cache`、`std.grad`、`std.kv`、`std.metrics`、`std.nn`、`std.rpc`、
  `std.server`、`std.train`；
- `application`：不注册进 `std`；当前/后续 examples 如 `web`、`auth`、`graph`、
  `lru`、`fsm`、`llm`、`mysql` 保持在 `extras` 或独立 package；
- 之前 `check_boundaries.py` 的 `APP_SCRIPT_MODULES` 在 P1 重命名为
  `EXTENSION_SCRIPT_MODULES`，不再和 `std_layer::application` 混用。

### 2.2 内部 / 私有模块

- `lib/std/internal/container_adapter.ski`：私有嵌入源，不属于公开 `std` 模块；
- native private 模块使用 `_name`，由 `builtin_module_spec` 映射到公开模块；
- 私有 `_kv_rocks` / `_kv_leveldb` 在 P0 时未映射到 `std_feature::kv`，而是落到
  默认 `always`；P1 已改为由 `std_private_module_spec` → public module →
  `std_layer_spec` 派生 feature；
- `_script` 为内部脚本模块描述，无公开 `public_name`，保持 internal。

## 3. 发现与迁移清单

### F1 文档模块表漂移（P1 修复）

`docs/std-layers.md` 与 `std_layers.cpp` 当前不一致：

- runtime 缺 `std.gc`；
- data 缺 `std.inplace`、`std.matrix`、`std.vector`；
- service 缺 `std.syntax`、`std.test`；
- compute 缺 `std.grad`、`std.train`；
- compute 的“规划中”列表包含未注册的 `std.image` / `std.audio` /
  `std.graphics` / `std.mesh`，应和已注册模块分开显示。

本 P0 已把 `docs/std-layers.md` 更新为完整清单；P1 增加自动一致性检查，避免再次漂移。

### F2 层与分发类别混用（已冻结，P1 落地）

- `layer` 与 `distribution` 分离；`std_layer::application` 只表示不进入 std 的
  application 层；
- 现有 8 个高层面门模块归入 `extension`，层仍按实际依赖归为 service / compute；
- P1 修改 `check_boundaries.py` 读取同一份元数据，删除重复集合。

### F3 层方向与 compute -> service 例外（已冻结，P1 落地）

- 层序保持 `runtime < data < service < compute`；
- compute 默认只依赖 runtime / data / compute；
- 允许的 compute -> service 例外冻结为：
  - `std.grad -> std.env`（`SKI_GRAD_CHECK` 检查模式）
  - `std.grad -> std.random`（dropout 采样）
  - `std.nn -> std.random`（随机初始化 / dropout）
- 这些例外应进入显式 allowlist 与注释；新增 compute -> service 依赖必须评审，
  不能仅靠 layer rank 自动通过。

### F4 Feature 依赖与私有模块映射（P1/P4 修复）

当前 feature gate 依赖分为两类：

- **hard（CMake 强制）**：`HTTP -> NET`、`HTTP_SERVER -> HTTP`、`WEBSOCKET -> HTTP`、
  `TLS -> NET`、`HTTP2 -> HTTP`；
- **soft（脚本按需引用/运行时检查）**：
  - `std.server`（`http_server`）引用 `std.net`、`std.process`、`std.thread`、
    `std.http`、`std.tls`；
  - `std.cache`（`cache`）引用 `std.net`、`std.tls`；
  - `std.kv`（`kv`）引用 `std.db` 与私有 `_kv_rocks` / `_kv_leveldb`；
  - `std.compress` 模块始终存在，但 `gzip` / `zlib` / `brotli` codec 受
    `SKI_ENABLE_COMPRESSION`、ZLIB/BROTLI 探测影响；
- `std_feature_for_module` 的 private 映射缺 `_kv_rocks` / `_kv_leveldb`；
- P1 元数据增加 `requires` / `optional_requires`（或等价字段）与 feature closure
  检查；soft 依赖在 feature 关闭时保持现有运行时行为/错误，不新增编译期拒绝。

### F5 内部钩子泄漏（P2 已清理）

审计结果（P0 基线）：

- 公共脚本 export 中没有 `_` 开头的 export；
- 公共 struct 的下划线字段（package 私有存储）当前 16 个结构体名：
  `Array`、`Client`、`Watcher`、`SharedValue`、`Channel`、`Store`、`Vector`、
  `Matrix`、`ComplexVector`、`ComplexMatrix`、`Registry`、`Connection`、
  `Job`、`Pool`、`PoolJob`、`Server`（按文件计共 16 个结构体名，含 `Channel.io`
  之外的私有可调用字段）；
- 公共表面通过 native 方法暴露的内部钩子：`process_io` 的
  `_fill`、`_peek_line`、`_peek_exact`、`_consume`、`_consume_line`、
  `_pending_size`；当前仅 `lib/std/ipc.ski` 使用；
- `Channel.io` 是当前唯一的非下划线跨模块内部访问字段（select 实现需要）；
- 已存在的显式 internal 通道：`std._raw.*`、`std._ipc_shared`、`_kv_*` 等
  private native 模块、`lib/std/internal/container_adapter.ski`。

P2 迁移结果：

- `process_io` 的 6 个内部缓冲方法已迁出 userdata，改由私有 native 模块
  `std._process_io` 提供；`process_io` 公开方法仅保留
  `write` / `flush` / `read_line` / `read_exact` / `close`；
- `Channel.io` 公共字段已收回为包内私有 `_io`，`ipc.select` 通过同包私有
  辅助函数读取 transport；
- `check_docs_sync.py` 的 native 下划线方法 allowlist 已清空，公共下划线
  export / native 方法泄漏会被自动检查拒绝。

P2 迁移目标（保留作记录）：

| 项 | 文件 | 风险 | 公共 API 影响 | 阶段 |
| --- | --- | --- | --- | --- |
| `process_io` 帧级缓冲钩子 | `src/builtins/process_io.cpp`、`lib/std/ipc.ski` | 中：IPC 部分帧/取消回归 | 无（仅 internal） | P2 |
| `Channel.io` 公共字段 | `lib/std/ipc.ski` | 中：select / RPC 关闭所有权 | 无（改为 internal 通道） | P2 |
| 公开 struct 私有字段 | `lib/std/*.ski` | 低：保持 package 私有 | 无 | P2 文档/检查 |
| private `_kv_*` feature 映射 | `src/interpreter/std_layers.cpp` / `builtin_registry.cpp` | 低 | 无 | P1 |

### F6 API 契约与静态签名（P3 已落地）

- `docs_sync` 当前强制 30 个核心入口的静态签名与文档返回类型一致；
- 465 个公开脚本 export 均已进入文档同步检查；
- P3 已建立 `docs/std-api-contracts.md` 契约登记表与
  `tools/check_api_contracts.py` 检查器：登记 268 个核心 API，native 静态签名
  覆盖率 97.1%，其余 7 个入口均有显式 `any:` 例外说明；回归位于
  `tests/cases/api_contracts.py`。

P3 使用的契约模板：

```text
API:
layer / distribution / feature:
signature(args, options) -> return:
timeout_ms = 0:
errors (kind + trigger):
ownership / close:
sync / try_* / *_async:
docs + tests:
```

### F7 文档与 feature matrix（P0 已更新草案）

`docs/std-layers.md` 已补充完整模块列表、extension 分类、feature matrix
和 hard/soft feature 依赖；P1 再把它变成自动检查。

## 4. P0 验收

- [x] 74 个公开模块均有 layer / distribution / feature / kind 记录；
- [x] 明确 `runtime < data < service < compute` 与 compute -> service 例外；
- [x] 明确 base / extension / application 边界；
- [x] 明确 public / internal 命名与内部钩子清单；
- [x] 明确 hard / soft feature 依赖和发现的私有 feature 映射缺口；
- [x] `docs/std-layers.md` 更新为完整 P0 草案；
- [x] 未修改语法、运行时语义、诊断与回退语义；
- [x] `tools/check_docs_sync.py` 与 `tools/check_boundaries.py` 通过。
