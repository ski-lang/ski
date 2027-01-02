# Ski 运行时与解释器边界

本文定义 Ski 的运行时、解释器、宿主模块之间的职责与依赖方向，作为后续嵌入和插件的架构基础；当前状态与优先级以 [`roadmap.md`](roadmap.md) 为准。JIT 已落地并默认启用；AOT 与磁盘字节码缓存待决策（见 roadmap）。

## 1. 目标与非目标

目标：

- 明确运行时（值、容器、核心 builtins）与解释器（parser/eval/package）的边界；
- 允许解释器和 JIT 生成代码共享同一套运行时；
- 允许可选原生模块（TLS/HTTP2/FFI/压缩等）按需链接或加载；
- 保持当前单文件 CLI 的默认体验不变。

非目标（当前阶段）：

- 当前阶段不实现 AOT 与磁盘字节码缓存（待决策，见 roadmap）；
- 不默认把 builtins 或运行时做成 `.so`；
- 不承诺外部 ABI 的长期二进制兼容；
- 不把全部 builtins 拆成独立插件。

## 2. 分层

```text
L4  host/CLI          src/app/main.cpp + src/app/tools/（子命令、LSP 入口、hook 装配）
      │
L3  builtins          src/builtins/：builtins.cpp + 宿主/可选模块
      │               （net/http/tls/ffi/...）
      │
L2  interpreter       src/interpreter/：lexer/parser/AST/eval/package/
      │               执行模型（fiber/task）
      │
L1  runtime           src/runtime/：值表示、容器、GC 生命周期、
      │               unicode/encoding、json/format、核心 builtins、模块注册表
      │
L0  platform          src/platform/：OS 原语（文件/时间/线程/进程/socket 抽象）
```

依赖规则：

- 只允许上层依赖下层，禁止反向依赖；
- `L1 runtime` 不得 include `eval.h` / `ast.h` / `parser.hpp` / `package.h` / `repl.h` / `builtins.h`；
- `L1 runtime` 的错误通过 `runtime_error.cpp` 的 `yyerror` hook 上报，不依赖 diagnostics/eval；
- `L1 runtime` 不得直接调用 `call_value_args` / `eval_ctx()`；
- `L2 interpreter` 通过 `ski_context` 的 hook 调用 builtins；
- `L3 builtins` 可以依赖 `L2`（错误上报、回调），并通过 hook 回调用户函数；
- 可选模块只能依赖 `L1`/`L2` 的公开内部接口，不得依赖 `L4`。

### 2.1 C++ 与 Ski 模块分层

C++ native 模块只承载基础能力：

```text
值类型 / 容器 / 存储 / GC 运行时
IO / fs / console / process / thread
net / tls / http / websocket 协议
tensor / linalg kernel
可选 db / ffi 驱动
```

Ski 基础脚本模块承载可复用的基础能力：

```text
path / dict_key / ops / traits / complex / linalg / config / ipc
```

Ski 应用 / 可选脚本模块承载应用与组合逻辑：

```text
server 门面 / metrics / cache / kv / rpc / nn
```

`graph` / `lru` / `fsm` / `auth` / `route` / `web` 已迁到 `extras`，不属于 `std`。

### 2.1.1 媒体扩展预留（未实现）

图像/音频能力按“tensor 之上的可选 compute 层”预留，不把媒体值类型或 codec 依赖放进核心：

```text
第三方 native plugin / 外部包     文件格式/容器/编解码（FFmpeg/libpng/libsndfile 等）
        ↓ raw pixels / PCM / frames
std.image / std.audio        未来 script 包装层 + 媒体元数据（只收基础算法）
std.tensor                   保持纯数值 COW 值类型
std._image / std._audio      可选 native 计算 kernel（按需 feature gate）
```

- `std.image` / `std.audio` 属于 compute/script 层，未来通过 `lib/std/image.ski` /
  `lib/std/audio.ski` 提供；**只收通用、可组合、语义稳定的基础算法**（布局/几何/插值/颜色/
  基础滤波/PCM/FFT/STFT/重采样等），不收模型/任务/业务专用流程；当前**未注册**，不在
  `lib/std/modules.ski` 中；
- 模型预处理/后处理、数据增强、检测/识别/分割管线、特效/滤镜链/预设、数据集与批量处理、
  设备播放/采集等具体处理由 `extras`、用户包、第三方包或 native plugin 提供，不进入 std；
- 视频/图像/音频文件格式、容器、demux/mux 与编解码**不放入解释器、核心 `std` 或本项目
  `backends/`**；由第三方库的 native plugin / 外部包通过既有原生模块/FFI/包机制实现，
  核心不定义 codec plugin ABI、不引入 codec 依赖；
- 解码后的裸像素/PCM/frame 交给 `std.tensor` 或媒体计算包装层处理，编码同理；
- 媒体专用热点（resize、color、FFT/STFT、媒体卷积）先用现有 tensor 运算实现参考，再按需
  下沉 native kernel；GPU 加速统一遵守 device backend 接口；
- 裸像素/PCM buffer 导入属于 tensor 通用能力（规划中的 `from_raw_bytes` / `to_raw_bytes`），
  与当前 `SKTN` 容器格式的 `from_bytes` / `to_bytes` 区分；
- 完整阶段、布局和验收边界见 [`media-plan.md`](media-plan.md)；当前不排期、不执行。
- 媒体所需的通用 tensor 接口（裸 buffer、比较/mask、数学取整、pad/flip 等）规划见
  [`tensor-interface-plan.md`](tensor-interface-plan.md)。

### 2.1.2 图形学基础算法预留（未实现）

`std.graphics` 未来仅提供通用图形学基础算法，与 `std.linalg` 同属 **compute / script** 层：

```text
std.graphics                  变换/几何/相交/曲线/空间结构/颜色等基础算法
        ↓
std.linalg / std.vector / std.matrix / std.tensor
        ↓ 可选
device backend（未来 GPU）     加速 kernel
```

- `std.graphics` 当前**未注册**，不在 `lib/std/modules.ski` 中，不新增 core 值类型；
- 只收基础、可组合、语义稳定的算法：向量/矩阵/四元数/变换、2D/3D 几何与相交、
  曲线/基础采样、空间加速结构、基础颜色转换和基础光栅原语；
- 窗口/输入/显示/交换链、OpenGL/Vulkan/Metal/D3D 绑定、shader 工具链、场景图、
  材质/灯光/阴影/渲染管线、网格/纹理/模型文件格式、物理引擎、完整渲染器均不进入 std，
  由外层包、用户包或第三方 native plugin 提供；
- 图像/模型/纹理文件格式仍遵守媒体边界：由第三方 native plugin / 外部包负责；
- 基础算法先用 CPU 参考实现；热点 native/device kernel 按需加入，API 不变；
- 完整候选算法、约定与分阶段计划见 [`graphics-plan.md`](graphics-plan.md)。

### 2.1.3 3D 网格处理预留：`std.mesh`（未实现）

3D 模型解码后的网格数据由未来 `std.mesh` 规划承载（`lib/std/mesh.ski`，当前未注册）：

```text
第三方 native plugin / 外部包     OBJ/glTF/STL/FBX 等文件格式与资产导入导出
        ↓ 属性/索引/bytes
std.mesh                          Mesh 包装、属性/索引、法线、拓扑、整理、查询、基础图元
        ↓
std.graphics / std.linalg / std.tensor
```

- `std.mesh` 只做 3D 网格数据模型与基础网格处理，不新增 core 值类型，底层使用 tensor；
- 只收通用基础算法（属性/索引/校验/变换/法线/焊接合并拆分/拓扑查询/图元等）；
- 模型文件格式（OBJ/glTF/STL/FBX/PLY 等）由第三方 native plugin / 外部包提供，不定义
  核心模型格式 ABI；
- 材质/纹理、渲染器、场景图、骨骼动画/蒙皮运行时、物理引擎、CAD 内核在外层包或第三方
  plugin，不进入 `std.mesh`；
- 与 `std.graphics` 的分工：`std.graphics` 提供几何/变换/相交/空间结构基础算法，
  `std.mesh` 提供网格数据模型与网格操作，`std.graphics` 不反向依赖 `std.mesh`；
- 完整数据模型、候选能力和阶段计划见 [`mesh-plan.md`](mesh-plan.md)。

### 2.1.4 GPU/device backend 解释器插件边界

解释器核心保持通用、厂商中立，不内置 CUDA/Metal/HIP 逻辑；GPU 后端作为**可选的解释器/runtime
native plugin** 接入，这是为了与 tensor 高效配合而做的工程妥协，而不是语言或解释器的通用模型：

```text
解释器 / VM / AST / GC / std 公开 API      保持通用，不认识 CUDA/Metal/HIP
        ↓ 稳定 C ABI + 动态加载
runtime device backend plugin 接口        设备查询、alloc/free、copy、stream/event、
        ↓                                  kernel resolve/launch、同步
backends/cuda（MSVC+CUDA 子项目）          vendored/独立实现的 GPU 后端
backends/metal / hip / ...                 未来分别实现同一接口
```

边界规则：

- 设备仍是 tensor 值的通用属性（`provider + index`），公开 API 保持 `std.tensor.device/devices/
  to_device/cpu/synchronize`，不新增 vendor 专用语言接口；
- 因为 tensor storage、device buffer、stream/event 与 kernel 分派必须紧密协作，device backend
  允许通过独立 device backend C ABI 直接接入 runtime/storage 层，而不是强行走纯 op 插件 ABI；
- 该插件仍通过动态加载的 `backends/common/include/ski_device_backend.h` 边界通信，不向解释器
  核心引入 CUDA 头文件、MSVC ABI、异常或默认依赖；
- CPU 默认路径、CPU 参考实现和错误 kind 不因 GPU 插件改变；插件缺失/不可用时按普通可选能力
  降级或报错；
- 媒体文件格式/编解码不属于这一类解释器插件：它们是第三方 native plugin / 外部包能力，核心
  不定义媒体 codec ABI。

依赖方向：

```text
application -> base script / base native   允许
base script -> base script / base native   允许
base script -> application                 禁止
```

### 2.2 std 层与注册策略

公开 `std` 模块按核心程度标记为：

```text
runtime     错误、任务、类型、引用、模块加载
data        容器、字符串、字节、数学、编码、tensor
service     IO、文件、网络、存储、安全、协议
compute     可选算法与推理
application examples / 独立 package
```

`std.tensor` 属于 `data`：它是内建 COW 值类型并默认编译；`std.linalg` 与未来
`std.image` / `std.audio` / `std.graphics` / `std.mesh`、`std.nn` 同属 `compute`
层，OpenBLAS/LAPACK 只是可选后端。

层元数据维护在 `src/interpreter/std_layers.h/.cpp`：

```text
std_layer_spec           module / layer / feature / distribution / kind / visibility
std_private_module_spec  private native module / public module
std_feature_dependency   feature / target / hard|soft
```

`distribution` 区分 `base` 与 `extension`（`application` 不进入 std 注册表）；
`extension` 必须是 script 且 feature 非 `always`；`feature` 关闭时 script / native
模块导入统一报 `package not found: std.<name>`。

builtin 注册使用单一描述表：

```text
src/interpreter/builtin_registry.cpp
  builtin_module_spec  模块级：private 名、public 名
  builtin_spec         函数级：ID、模块、名字、简单签名
```

规则：

```text
runtime / data     始终注册，不允许 feature gate
service            允许 SKI_ENABLE_FFI / DB / TLS 等 feature
compute            可选模块或插件
application        不进入 std 注册表
```

`docs_sync` / `check_api_contracts.py` 校验每个 `std` 模块的 layer / feature /
distribution 与 manifest、文档、核心 API 契约登记表一致，并拒绝重复路径、冲突签名、
缺少模块描述的 `registry_module`、未声明的内部 API 泄漏和缺失静态签名的无理由例外。
完整模块分布和边界决定见 [std-layers.md](std-layers.md)，核心 API 契约见
[std-api-contracts.md](std-api-contracts.md)。


判据：

```text
新增模块默认 script；
只有需要系统 API、协议解析、性能 kernel、驱动或生命周期原语时才 native。
```

例外：

```text
std.server runtime（配置、模型/策略、worker 池、生命周期、drain）
视为基础运行时，允许 C++ 实现（http_server.cpp / http.cpp）；
lib/std/server.ski 保持脚本门面。
```

`tools/check_boundaries.py` 会校验：

```text
extension 仍为 script 且 feature 非 always
base 不依赖 extension / application
模块 layer / distribution / feature / kind 与 std_layers.cpp 一致
脚本依赖方向、compute -> service allowlist、feature hard/soft 依赖与脚本环
native private 模块 feature 映射与 manifest / registry 一致
```

后续通用化目标见 [`generic-server-plan.md`](generic-server-plan.md)：`std.server` 成为
协议无关 host，`std.http.server` 作为 HTTP adapter；内置 HTTP 继续走 native
fast path。

## 3. 两层 ABI

| 边界 | 使用者 | 类型 | 稳定性 |
|---|---|---|---|
| 内部 ABI | interpreter、核心 builtins、静态模块 | C++（`value_t*`、`std::vector`） | 与源码版本强绑定 |
| 外部 ABI | 插件、嵌入、潜在 AOT | 纯 C、opaque handle、固定宽度整数 | v1 只追加字段，使用前检查 `size` |

内部 ABI 保留 `value_t*` 和 `dupval/freeval` 的性能；外部 ABI 使用 `ski_value*` 不透明句柄，不暴露 C++ 类型。

Tensor 插件（OpenBLAS/LAPACK host op）使用 `ski_tensor_plugin` C ABI；CUDA/Metal/HIP 等 device backend 作为可选的解释器/runtime native plugin 使用独立子项目与 `backends/common/include/ski_device_backend.h` 的通用纯 C ABI，只传 opaque handle/固定宽度整数，不跨 DLL 传 C++ 类型或异常。device backend 允许直接接入 tensor storage/stream 是出于高效协作的工程妥协，不改变解释器核心的厂商中立性。

## 4. 文件归属

| 层 | 目录 | 内容 |
|---|---|---|
| L1 runtime | `src/runtime/` | `valuetype.*`、`value_ops.*`、`dict.*`、`structtype.*`、`symbol.*`、`cycle.*`、`serialization.*`、`typeinfo.*`、`json.*`、`format.*`、`encoding.*`、`unicode.*`、`unicode_ident.*`、`stdio_stream.*`、`runtime_context.*`、`runtime_error.*`、`tensor.*`、`tensor_backend.*`、`tensor_kernels.*`、`tensor_ops.*`、`tensor_simd.*`、`tensor_linalg.*`、`ski_module.h`、`binding_registry.*`、`builtin_ids.h` |
| L1 生成数据 | `src/runtime/data/` | `encoding_gb18030_data.inc`、`encoding_gbk_validity.inc`、`unicode_ident_data.inc`、`unicode_quickcheck.inc`、`unicode_case_data.inc` |
| L2 interpreter | `src/interpreter/` | `tokens.l`、`parser.y`、`ast.*`、`ast_analysis.*`、`decorators.*`、`diagnostics.*`、`error_report.*`、`eval.*`、`eval_control.*`、`eval_call.*`、`eval_assign.*`、`eval_context.*`、`eval_helpers.h`、`value_runtime.*`、`bytecode.*`、`compiler.*`、`compiler_analysis.*`、`compiler_optimize.*`、`typecheck.*`、`typecheck_builtins*.*`、`typecheck_types.*`、`typecheck_type_match.*`、`typecheck_protocol.*`、`typecheck_key_contract.*`、`typecheck_generic.*`、`typecheck_mode.*`、`typecheck_narrow.*`、`typecheck_facts.*`、`typecheck_compound.*`、`typecheck_fields.*`、`typecheck_state.*`、`defer_validation.*`、`label_analysis.*`、`label_validation.*`、`vm.*`、`vm_state.h`、`vm_frame.*`、`vm_gc_roots.*`、`vm_slots.*`、`vm_bridge.*`、`vm_eval.h`、`gc.*`、`gc_roots.*`、`package.*`、`package_eval.*`、`package_external.*`、`package_impl.h`、`embedded_includes.*`、`std_namespace.*`、`pattern.*`、`scopestack.*`、`structeval.*`、`fiber.*`、`generator.*`、`iter.*`、`async_support.*`、`task.*`、`event_loop.*`、`file_lock.*`、`native_artifact.*`、`completion_index.*`、`repl.*`、`repl_ui.*`、`source_encoding.*`、`analysis_mode.*`、`diag_collect.*`、`formatter.*`、`tool_analysis` 使用的 check-only 入口 |
| L3 builtins | `src/builtins/` | `builtins.cpp`、`builtins_*.cpp`（math/meta/list/dict/string/convert/file/text/bytes/deque/heap/set）、`builtins_support.h`、`compress_builtin.*`、`compression.*`、`cookie.*`、`crypto_builtin.*`、`env_builtin.*`、`error.*`、`log.*`、`filetype.*`、`fs_extra.*`、`http.*`、`http1_*`、`http2.*`、`http_server.*`、`http_server_threads.*`、`http_server_processes.*`、`http_server_unified.*`、`io.*`、`net.*`、`process_builtin.*`、`process_spawn.*`、`random_builtin.*`、`regex_builtin.*`、`result.*`、`thread_channel.*`、`thread_cycle.*`、`thread_endpoint.*`、`thread_message.*`、`thread_pool.*`、`thread_spawn.*`、`time_builtin.*`、`websocket.*`、`worker_pool.*`、`tls.*` |
| L3 可选 FFI | `src/builtins/ffi/` | `ffi.cpp`、`ffi_types.*`、`ffi_value.*`、`ffi_marshal.*`、`ffi_callbacks.*`、`ffi_manifest.*`、`ffi_check.*`、`ffi_bindgen.*` |
| L0 platform | `src/platform/` | `platform.h`、`platform_posix.cpp`、`platform_win.cpp`、`dynamic_library.*`、`runtime_state.*` |
| 宿主 API | `src/engine/` | `ski_engine.h/.cpp`：嵌入 C API，组合 L2/L3 |
| L4 CLI | `src/app/` | `main.cpp`、`tools/`（`lint_tool.*`、`format_tool.*`、`lsp_tool.*`、`lsp/` 传输与服务器、`tool_analysis.*`） |

说明：

- `repl.*`/`source_encoding.*` 暂时归入 L2，因为 lexer 的交互式读取直接依赖 REPL；后续可拆为独立的 input provider。`repl_ui.*` 只负责词法高亮和补全上下文，不依赖运行时，可独立单元测试。
- `file_lock.*` 同时供 app 工具和运行时模块加载使用；运行时缓存锁是进程级共享锁，用来阻止 `mod clean` 删除正在读取的缓存。
- `std.set` / `deque` / `heap` 的值类型在 L1，`std.path` 等 `lib/std/*.ski` 包由 L2 的 package loader 加载；`graph` / `lru` / `fsm` / `auth` 与 `route` / `web` 已迁入 `extras` module，由扩展层加载。
- 静态 native module 示例位于 `tests/native/example_binding.*`，仅在 `BUILD_TESTING` 下编译进测试用 `ski`，不计入生产 builtins 源码。
- `lib/std/internal/container_adapter.ski` 是私有嵌入源，只由 `src/interpreter/std_namespace.cpp` 解析，不进入公开 package 列表。
- `lib/std/nn/*.ski` 是 `std.nn` 的 embedded include 片段，由 `embedded_includes.*` 注册并在 `nn.ski` 内拼接，不进入公开 package 列表。片段可以声明私有 helper、纯函数以及 `export struct` / `enum`：include 的声明属于包含它的 package，类型注册带片段 source，但同 package 的查找（如外层 `impl`）通过 package 逻辑名回退解析。
- `std.regex` 依赖 PCRE2、`std.compress` 依赖 zlib/brotli、`std.net` 依赖 libuv、`std.tls` 依赖 OpenSSL、`std.http` 的 HTTP/2 后端依赖 nghttp2、`std.ffi` 依赖 libffi：都属于 L3 可选模块。
- `std.db` 的 SQLite / PostgreSQL / MySQL / MariaDB 驱动分别依赖 sqlite3 / libpq / MariaDB Connector/C（或 libmysqlclient）；驱动通过 `db_internal.h` 的 C++ 接口静态链接，不跨越 native module ABI。
- `std.cache` 是 `lib/std/cache.ski` 内嵌包，基于 `std.net` / `std.tls` 实现 RESP2，不引入额外 native 依赖。
- `std.kv` 是 `lib/std/kv.ski` 内嵌包，默认复用 `std.db` 的 SQLite 后端；LevelDB / RocksDB 目录后端仅保留为未来能力。
- `backends/openblas/` 是可选 host-op 插件（同主工具链构建）；`backends/cuda/` 是独立 MSVC+CUDA 子项目，通过 `backends/common/include/ski_device_backend.h` 的纯 C ABI 动态加载。
- 媒体文件格式/编解码不属于解释器或本项目的 native plugin；由第三方库的 native plugin / 外部包实现。本项目只规划 `lib/std/image.ski`、`lib/std/audio.ski` 的计算包装层（当前未注册、不进入默认构建），边界见 [`media-plan.md`](media-plan.md)。
- 图形学基础算法未来由 `lib/std/graphics.ski` 的 compute/script 层承载（当前未注册、不进入默认构建）；仅收基础算法，渲染器/引擎/资产格式/设备与 shader 工具链由外层包或第三方插件提供，边界见 [`graphics-plan.md`](graphics-plan.md)。

## 5. 关键接口

### 5.1 运行时上下文

```cpp
struct ski_context {
    value_t *(*call)(value_t *callee, std::vector<value_t *> args);
    value_t *(*call_builtin)(int functype,
                             const std::vector<value_t *> &args);
    value_t *(*call_builtin_raw)(int functype,
                                 const std::vector<value_t *> &args);
};

ski_context *ski_context_current();
void ski_context_set(ski_context *ctx);
```

- `call`：调用用户函数/闭包；由 interpreter 或潜在 AOT dispatcher 提供。
- `call_builtin`：按 builtin id 调用 builtins；由 L3 提供，负责公开异步 API 的 fiber guard 与 await。
- `call_builtin_raw`：仅供编译器识别的直接 `std.*_async` fast path 使用，直接返回底层 task，
  不额外创建 outer fiber；脚本层不可见。
- context 每线程一个；L1 不持有可变的进程全局状态。

### 5.2 错误

- `runtime_error.cpp` 提供 `yyerror`：格式化后转发到 `ski_context::error`；
- interpreter 安装 `runtime_error_report`，负责源码位置、捕获错误和 diagnostics；
- L1 不再依赖 diagnostics/eval；
- 外部 ABI 使用 `ski_status` + `ski_engine_last_error_kind/message`；
- 宿主嵌入 API 位于 `src/engine/`，见 [`embedding.md`](embedding.md)；
- 不允许 C++ 异常跨外部 ABI。

### 5.3 模块注册（当前 ABI v5）

> `ski_module` 当前 ABI 为 v5；权威定义见 `ski_module.h`，支持范围、生命周期和
> 兼容策略见 [`docs/ffi.md`](ffi.md)。下面是早期设计草案，字段以头文件为准。

```c
typedef struct {
    const char *name;
    uint32_t abi_version;
    ski_status (*init)(ski_context *ctx);
    const ski_builtin *builtins;
    size_t builtin_count;
} ski_module;
```

- 核心 builtins 可以先使用内部 enum/表；
- 可选模块通过描述符注册；
- 动态加载器（`dlopen`/`LoadLibrary`）当前不实现。

### 5.4 值所有权

- 内部：`value_t*` 由 `dupval/freeval` 管理；
- 外部：`ski_value*` 为 opaque handle，runtime 拥有；参数借用、返回值 owned；
- 禁止跨外部 ABI 直接 `delete` 或修改 `value_t`。

## 6. 当前迁移状态

已完成：

- 原生 deque/heap/set；
- `dict` 读取快路径；
- graph 邻接表与批量构造；
- fsm 内部表示与批量 run；
- P5 易用性、P6 基准；
- 静态库拆分：`ski_platform` / `ski_runtime` / `ski_bytecode` / `ski_value_runtime` / `ski_vm` / `ski_interpreter` / `ski_builtins` / `ski_engine` / `ski`；
- 源码按层落到 `src/platform` / `src/runtime` / `src/interpreter` / `src/builtins` / `src/engine` / `src/app`，include 目录按层收敛；
- `builtins.cpp` 按内置域拆为 `builtins_*.cpp`，`eval.cpp` 拆出 `eval_control/ops/call/assign`；
- `ski_context` 的 `call` / `call_builtin` / `call_builtin_raw` / `error` hook；
- `builtin_ids.h`、`runtime_state.*`、`runtime_error.*`、`value_ops.*`；
- `ski_engine` 宿主嵌入 C API（`src/engine/`），见 `docs/embedding.md`；
- FFI Beta：类型/布局/marshal/回调/manifest/bindgen/原生模块，见 `docs/ffi.md`；
- `tools/check_boundaries.py` 与 CTest `boundary_check_test`；
- 字节码 VM：`src/interpreter/bytecode.*`、`compiler.*`、`vm.*`，
  默认启用，`--no-vm` / `SKI_VM=0` 可切回 AST；编译失败时整条语句或
  函数回退 AST，并由 CTest `ski_vm_tests` 做差分验证；
- 运行期执行状态与 AST 解耦：`function_code` 不持有 AST / VM 缓存，
  函数体、默认参数和参数 pattern AST 位于 L2 side table；
- `runtime_link_test` 只链接 `ski_runtime`，守住 L1 边界；
- `ski_bytecode` 只依赖 `ski_runtime`，`bytecode_verifier_test`
  只链接该 target；
- `ski_value_runtime` 承载 value/symbol/index helper、control
  原语、eval_context 与 scope/symbol 表，不依赖 AST/evaluator；
- `ski_vm` 只依赖 `ski_bytecode` / `ski_value_runtime`，执行器通过
  `vm_host.h` 注入 fiber/package/struct/pattern 与求值调用，编译和
  fallback 仍由 `vm_bridge.cpp` 负责；
- `vm.cpp` 不再 include `ast.h` / `compiler.h` / `eval.h` /
  `eval_internal.h`；`diagnostics.cpp` 位于 value runtime；
- Executor 类声明与内联 helper 在 `vm_executor.h`（`ski::vm_exec`），
  指令域实现拆到 `vm_exec_{run,ops,jump,values,symbols,calls,stack}.cpp`，
  `vm.cpp` 只保留入口与 `execute_ir`；
- typecheck 的 `Checker` 声明在 `typecheck_checker.h`（`ski::typecheck::detail`），
  实现按域拆到 `typecheck_{stmt,infer,decl,literal,expr_helpers,range,call,
  expr,env,generic_methods,pattern,func,ops,ns,types_methods,assign}.cpp`；
- `tools/check_all.sh` 统一覆盖 Debug/Release、sanitizer、VM-only 与
  runtime-only 链接检查；
- 关闭 TLS/HTTP2/FFI/压缩后核心仍可构建。

已确认决策：

- JIT 已落地并默认启用；AOT 与磁盘字节码缓存待决策，不冻结字节码 ABI；
- JIT 静态快路径本轮已完成并收尾，后续优化冻结：per-pc liveness / OSR / deopt 与 moving GC 均不排期。

已落地：

- GC root 表第一版：VM/JIT frame slots、operand stack、upvalue cell、
  defer/iterator 显式登记，cycle collector 纳入 frame roots。
- 值域 GC：普通值引用计数，scope / upvalue cell / `ref` 环由周期回收处理；
  VM 指令循环、AST 循环、JIT 循环 header、worker job、server connection
  循环、native async / FFI callback 都有 safepoint。预算按
  `SKI_GC_SCOPE_BUDGET` / `SKI_GC_CELL_BUDGET` 调整，可用
  `SKI_GC_STATS=1` 观测。
- 原生句柄域：线程 Message handles 使用 weak capability id，Endpoint 由
  用户值 / thread_state / pool job 强持有；线程句柄不进入 value GC 图，
  Message / Channel / Endpoint 的 `use_count` graph collector 已删除。

### GC 接入 checklist（新增 native / userdata 类型）

新增会接触脚本值的 native 类型时，按以下顺序检查：

1. **数据域**
   - 纯原生资源（文件、socket、DB 连接、数值 buffer）不持有 `value_t*`，
     不需要进入 value GC 图；
   - 混合类型（FFI callback、Message、server、pool 等）如果内部保存脚本值，
     必须接入 GC。

2. **隐藏子值**
   - 持有 `value_t*` 的 userdata 必须实现
     `native_type::for_each_child`，并覆盖所有可被脚本继续访问的值；
   - 不要只在字段读取时才把值“临时暴露”给 GC；
   - child 遍历必须能处理空值、COW payload 和用户提供的容器。

3. **C++ 局部根**
   - 在调用用户代码期间仍要访问的值，必须用 `gc_root_scope` 登记；
   - 跨回调累积的容器使用 `add_vector`，不要只拷贝一次；
   - root guard 必须在值释放前销毁或 `reset()`。

4. **方法/字段捕获**
   - native 方法捕获 owner state 时，使用 `get_field_with_self` 或
     `newnativeval` 的 owner 参数，确保调用期间 owner 存活；
   - 不要从裸指针重新构造一个没有 root 的 owner。

5. **环与所有权**
   - 普通 `list` / `dict` / `struct` 不允许形成值环；
   - `ref` 环走现有 `ref` mark/sweep；
   - 原生 `shared_ptr` 环优先通过 weak edge、handle id 或显式 close 消除；
   - 如果确实需要专用 collector，必须提供 quiescence/生命周期规则，不能只依赖
     `use_count`。

6. **跨线程**
   - 跨线程只传 data-only 值；`ref` / `weak` 不能发送；
   - 需要共享句柄时使用 capability id + registry，而不是共享可变图；
   - 队列中的值必须登记为 global/thread root，并在投递/取消时成对释放。

7. **析构与关闭**
   - userdata 析构负责释放自己拥有的脚本值；
   - 不要依赖 GC 来关闭文件/socket/线程/Channel；
   - 关闭后访问必须返回稳定错误，而不是悬空指针。

8. **测试**
   - `SKI_GC_STRESS=1` 下覆盖 VM / AST / JIT；
   - 长循环、worker job、server 请求和 native callback 至少各有一个用例；
   - 用 `SKI_GC_STATS` 检查 `live_cells` / `live_funcs` / `live_refs`
     不随迭代增长；
   - 需要时补 stale / closed 错误路径测试。

### 什么时候引入新的 GC 抽象

当前 `native_type::for_each_child` + `gc_root_scope` + capability id 已经覆盖
主要场景。只有出现以下情况才考虑 P5 的 `GcTraits`：

- 出现第二种需要专用环 collector 的 native 类型；
- 新类型反复漏实现 `for_each_child` 或根注册；
- 需要跨线程共享句柄生命周期；
- `native_type` 字段继续膨胀，影响可读性或测试覆盖。

在那之前，优先补 checklist、测试和文档，不引入新的抽象层。

平台矩阵：

- 仅支持 64 位 CPU（当前目标 x86-64 / ARM64）；x86-32 与 arm32 明确不支持；
- Windows x64 仅 MinGW-w64/GCC 进入正式发布门槛，不做 MSVC 适配；
- FFI fuzz（manifest/bindgen 等输入的模糊测试）按需求推进。

## 7. 验收标准

- `ski_runtime` 可单独链接（依赖 `ski_platform` / `utf8proc`），不依赖 `eval.o` / `parser.o` / `main.o`；
- `ski_bytecode` 只依赖 runtime，不依赖 interpreter/builtins；
- `ski_value_runtime` 只依赖 runtime，不依赖 AST/evaluator；
- `ski_vm` 只依赖 bytecode + value runtime，不依赖 interpreter/builtins；
- `vm_link_test` 只链接 VM 执行器依赖并执行最小 BytecodeIr；
- `ski_interpreter` 只依赖 runtime + bytecode + value runtime + platform + libuv/Boost；
- `ski_builtins` 依赖 interpreter，但 interpreter 不反向依赖 builtins；
- 关闭所有可选模块后，core + interpreter + CLI 仍可构建并通过核心测试；
- L1 源文件不 include `eval.h` / `eval_context.h` / `eval_helpers.h` / `ast.h` / `parser.hpp` / `package.h` / `repl.h` / `builtins.h` / `diagnostics.h`；
- 各 CMake target 的 include 目录限定为本层及以下层，反向引用在编译期失败；
- `tools/check_boundaries.py` 通过；
- `ctest` 全绿。
