# 嵌入式镜像与 AOT / CLI 实现计划

| 项目 | 内容 |
| --- | --- |
| 状态 | E0 规格冻结（[`embed-aot-spec.md`](embed-aot-spec.md)）、E1 `.skie` 格式与 `ski embed build/inspect`、E2 嵌入式 runtime / C ABI / Windows 静态链接、E3 AOT 编译抽取与静态 provider 注册、E4 `ski embed pack` standalone 库与 manifest、E5 `ski embed sdk` 宿主开发布局、E6 发布包私有 runtime 载荷 / CI 与 release smoke、E7 全面验证 / fuzz / 性能基线已完成 |
| 目标 | 落地 `.skie` 嵌入式镜像、嵌入式 bytecode / native 运行时、`ski embed` 系列 CLI、宿主 SDK 目录以及发布 / CI 产物 |
| 关联 | [`embed-aot-spec.md`](embed-aot-spec.md)、[`bootstrap-plan.md`](bootstrap-plan.md)、[`aot-plan.md`](aot-plan.md)、[`embedded-minimal-plan.md`](embedded-minimal-plan.md)、[`embedding.md`](embedding.md)、[`building.md`](building.md) |

## 1. 范围与固定约束

### 1.1 交付物

1. **`.skie` 嵌入式镜像**：bytecode-only、单文件、无 runtime、无平台后缀。
2. **嵌入式 standalone 共享库**：Linux `.so`、macOS `.dylib`、Windows `.dll`，
   自包含 runtime，支持 `bytecode` 与 `native` 两种级别；对外只导出
   `ski_engine_*` C ABI。
3. **宿主 SDK 目录**：`ski embed sdk` 生成带平台字符串的目录，包含
   `ski_engine.h`、最终共享库、第三方依赖、Windows 导入库、CMake / pkg-config
   描述和 manifest。
4. **CLI**：`ski embed build / pack / sdk / inspect` 及相关测试与发布产物。
5. **native AOT 打包链路**：把 `.skie` / 源码中的模块闭包 lower 为原生对象，
   直接链接进最终共享库，运行期不写临时 provider 文件。

### 1.2 固定约束

- 公开交付不提供静态库；`.a` / `.lib` 只作为 CLI / 发布流程内部私有中间产物，
  不进入 SDK，不供宿主编译器直接链接。
- 宿主边界仅暴露窄 C ABI 共享库；不要求宿主编译器与 Ski runtime 的 C++
  标准库 / ABI 匹配。
- `.skie` 固定为 `bytecode` 级别，单文件、跨平台可复用，不插入平台字符串；
  `native` 编译只用于 standalone 共享库 / 可执行文件交付。
- `native` shared library / standalone executable 名称插入 `-<os>-<arch>`；
  已带平台字符串时不重复追加。
- 需要多文件交付（第三方动态库、伴随 runtime 文件、native module 产物、SDK）
  时统一生成 `<name>-<os>-<arch>/` 目录；完全自包含且无外部依赖的 standalone
  可单文件交付。
- 单个最终库内只能有一套 runtime；不重复打包 `libski_engine.so/.dll/.dylib`，
  不留运行期临时 provider 文件。
- Windows 平台的嵌入式运行时自身必须静态链接：最终 `.dll` / 私有 runtime 载荷
  不得依赖 MinGW 运行时 DLL（`libgcc`、`libstdc++`、`libwinpthread`）或第三方
  动态库 DLL（libuv、PCRE2、OpenSSL、nghttp2、libffi、SQLite、Brotli、zlib 等），
  只允许 Windows 系统 DLL / UCRT；缺少匹配静态归档时构建或打包直接失败，不静默
  回退动态库。
- 镜像构建期与打包期可以依赖 `opt` / `llc` 等 LLVM 工具，但默认构建、安装和
  运行期不依赖 LLVM；缺失工具时显式报错，不静默降级。
- 保持现有值语义、COW、`ref` / `weak`、GC、fiber、thread 隔离与
  `ski_engine` 现有 C API 行为不变。

## 2. 当前基线

已有可复用基础：

- `.skim` 应用镜像：`src/interpreter/image_store.*`（magic `SKIIMG`、BytecodeIr 模块
  表、entry BytecodeIr、可选 native provider、压缩与 SHA-256 trailer）。
- 独立 runtime target：`ski_bytecode_runtime` 与 `ski_native_runtime`
  （`SKI_NO_SOURCE_FALLBACK=1`，native runtime 带 `SKI_NATIVE_AOT_RUNTIME=1`），
  已覆盖无源码树启动与 `--image` 路径。
- AOT lowering 原型：`src/app/tools/image_tool.cpp` 的
  `collect_native_provider()` 把镜像内 BytecodeIr lower 为 LLVM IR，经 `opt`、`llc`
  生成可重定位对象并嵌入镜像；`src/interpreter/native_provider.*` 负责加载
  helper table / manifest / entry table。
- 嵌入式引擎 C API：`src/engine/ski_engine.{h,cpp}`，以及 CMake
  `SKI_BUILD_SHARED_ENGINE=ON` 构建的单文件 `ski_engine` 共享库和发布包安装。
- 命名基础：`target_platform_tag()` 与 `native_image_path()` 已实现
  `-<os>-<arch>` 去重命名规则。

当前缺口：

- 没有 `.skie` 格式、解析器、`ski embed` CLI 或 SDK 目录生成。
- `ski_engine` 目前总是链接完整前端 + 解释链路，缺少无源码前端的嵌入式
  runtime 构建；C API 只有 `ski_engine_run_file`，没有“执行已嵌入镜像 entry”
  的接口。
- `collect_native_provider()` 位于 CLI 工具内部，不能作为库复用；输出的是嵌入
  镜像的 `.o` blob。`native_provider::load_from_bytes()` 在 Linux 映射 ELF
  对象，在 Windows / macOS 会写临时 `provider.dll` / `provider.dylib` /
  `provider.so` 再加载，不满足嵌入式 native 交付约束。
- 发布包目前只提供完整 profile 的公共 `ski_engine` 共享库，没有供 CLI 内部
  打包使用的匹配平台 / profile runtime 载荷与版本 / ABI 元数据。
- `ski image pack` 仍生成旧的目录 / 可执行文件命名，尚未落实新的统一命名与
  standalone native 可执行文件平台后缀规则。

## 3. 目标产物矩阵

| 产物 | 生成命令 | 级别 | 名称 / 布局 | 外部依赖 |
| --- | --- | --- | --- | --- |
| `.skie` 嵌入式镜像 | `ski embed build` | bytecode only | `<name>.skie` 单文件 | 无（仅运行时 bytecode 引擎） |
| bytecode standalone 库 | `ski embed pack --level=bytecode` | bytecode | 无第三方动态依赖：单文件；否则 `<name>-<os>-<arch>/` | 包内依赖目录或系统库 |
| native standalone 库 | `ski embed pack --level=native` | native AOT | `lib<name>-<os>-<arch>.so` / `.dylib` / `<name>-<os>-<arch>.dll`；有第三方动态依赖时为 `<name>-<os>-<arch>/` | 包内第三方库 + manifest |
| standalone 可执行文件（后续统一） | 现有 `ski image pack` 迁移 | bytecode / native | `<name>-<os>-<arch>/<name>-<os>-<arch>[.exe]` | 已有 runtime 打包逻辑 |
| 宿主 SDK 目录 | `ski embed sdk` 或 `ski embed pack --layout=sdk` | bytecode / native | `<name>-<os>-<arch>/` 多文件目录 | 目录内包含库、头文件、依赖、描述文件 |

`.skie` 的 bytecode 载荷可跨 OS / 架构迁移，但必须匹配 runtime 版本 / profile /
BytecodeIr ABI / std 指纹；最终共享库本身仍按目标平台生成。

## 4. CLI 设计

统一入口：

```text
ski embed build <entry.ski> -o <name>.skie
    [--entry <default-entry>] [--compress]
    [--typecheck=off|loose|warn|strict]
    [-I <dir> | --package-path <dir>] [--encoding <name>]

ski embed pack <entry.ski|image.skie> -o <name>
    [--entry <default-entry>]
    [--level=bytecode|native] [--profile=embed|app|full]
    [--target=host|<os>-<arch>] [--runtime <embed-runtime-payload>]
    [--layout=standalone|sdk] [--version <version>]

ski embed sdk <entry.ski|image.skie> -o <name>
    [--entry <default-entry>]
    [--level=bytecode|native] [--profile=embed|app|full]
    [--target=host|<os>-<arch>] [--runtime <embed-runtime-payload>]
    [--version <version>]

ski embed inspect <file.skie|library> [--json]
```

具体字段、上限、错误 kind 与 manifest schema 见
[`embed-aot-spec.md`](embed-aot-spec.md)。

规则：

- `ski embed build` 只接受源码，输出 `.skie`；输出扩展名缺省补 `.skie`；
  不接受 `.skim` 伪装，不复用 `.skim` magic。
- `ski embed pack` 输入为源码或 `.skie`：
  - `.skie` 输入时按镜像内 level / profile 兼容性校验；
  - 未显式 `--level` 时 bytecode 输入默认 `bytecode`；源码输入默认
    `bytecode`，显式 `--level=native` 触发 AOT 编译；
  - 输入 `.skie` 且声明 native 要求时直接报错（`.skie` 不携带 native provider）。
- `ski embed sdk` 等价于 `ski embed pack --layout=sdk`；不另写一套打包逻辑。
- `--runtime <dir>` 未指定时按“当前 CLI 可执行文件相对路径 → 安装前缀 →
  `SKI_EMBED_RUNTIME_PATH`”查找匹配的私有 runtime 载荷；找不到或元数据不匹配
  直接失败。
- `--target` 第一阶段只支持 host（Linux x86_64、macOS arm64、Windows x86_64），
  显式传入不支持的 target 报错，不静默按 host 编译。
- 输出名称由 `-o` 的 basename 决定；按统一规则追加 `-<os>-<arch>`，不重复。
- 退出码沿用现有 CLI 约定：`2` 参数错误，`1` 构建 / 打包 / 校验失败。

## 5. 技术设计

### 5.1 `.skie` 嵌入式镜像格式

新增 `src/interpreter/embed_image.{h,cpp}`（或 `embed_store.*`），与
`image_store` 共享底层 `transfer_codec`、BytecodeIr 编解码与 SHA-256，但使用独立
容器头和严格校验：

```text
file    = header || payload || sha256(header || payload)[32]
header:
  magic[6]          "SKIEMB"（独立于 .skim 的 "SKIIMG"）
  u16 format_version = 1（不兼容即拒绝，不做向下兼容）
  u32 header_size
  u32 flags         bit0 = compressed；未知位拒绝
  u32 runtime_abi_hash  仅诊断，不参与跨平台拒绝
  u32 bytecode_ir_codec_version
  u32 std_fingerprint
  u8  profile       0=embed / 1=app / 2=full
  u32 typecheck_mode
  u64 build_id
  string source_name
  string entry_name（可空；非空时为默认 entry）
  u32 line_count
  u32 entry_ir_count
  string entry_proto[entry_ir_count]
  u32 module_count
  module: path, version, key, source_name, u32 payload_size（>0，全为 BytecodeIr）
payload:
  按 module 表顺序拼接的 BytecodeIr payload；flags.bit0 时可整体 zlib 压缩
trailer:
  SHA-256(header || 存储态 payload)
```

格式约束：

- 只允许 bytecode / BytecodeIr 载荷；没有 native provider 字段、没有 ABI 绑定指针
  宽度的字段；不嵌入源码文本；`platform_key` 不参与跨平台兼容判断。
- 兼容判断只比较 `format_version`、`bytecode_ir_codec_version`、`std_fingerprint`
  与 `profile`；细节和上限见 [`embed-aot-spec.md`](embed-aot-spec.md)。
- 加载时校验：magic、格式版本、flags、长度上限、兼容指纹、BytecodeIr 解码、
  `bc::verify()`、SHA-256；损坏 / 截断 / 版本不符返回结构化错误。
- 入口执行强制 hermetic：只解析镜像内模块；用户模块、内嵌 std 模块、动态
  import 的静态闭包在构建期全部进入镜像；源码树回退必须被禁止。
- `.skie` 不携带源码文本，诊断依赖 BytecodeIr 位置表和 `line_count`。
- `.skie` 不执行 native provider；`ski_embed_build` 遇到需要 native module 的
  项目时明确报错并提示使用 `ski embed pack --level=native` / SDK。

### 5.2 嵌入式 runtime 构建与私有载荷

在现有 `ski_bytecode_runtime_objects` / `ski_native_runtime_objects` 基础上新增
嵌入式引擎目标（内部目标，不随便成为公共静态库）：

| 内部目标 | 内容 | 用途 |
| --- | --- | --- |
| `ski_embed_engine_bytecode_objects` | `ski_engine.cpp` + exec host（`SKI_NO_SOURCE_FALLBACK`）+ VM + 可选 JIT + builtins（按 profile） | bytecode `.skie` 引擎 |
| `ski_embed_engine_native_objects` | `ski_engine.cpp` + 原生 exec host（`SKI_NATIVE_AOT_RUNTIME`）+ builtins（按 profile），无 VM / JIT / 前端 | native AOT 引擎 |

要点：

- `embed` profile 优先实现并作为默认；`app` / `full` 通过同一套对象生成逻辑和
  feature 定义扩展，不为每个 profile 复制源码维护独立分支。
- 复用现有 `SKI_NO_SOURCE_FALLBACK` 与 runtime 裁剪结果，确保 bytecode 引擎也不
  携带 parser / frontend（因为 `.skie` 已含模块闭包）；native 引擎不携带 VM /
  JIT / frontend。
- 构建期生成的私有 runtime 载荷包含：对象文件 / 私有归档、profile / target /
  ABI / helper table / std 指纹元数据、依赖库清单。发布包中放在 CLI 私有目录
  （如 `lib/ski/private/embed/<os>-<arch>/<profile>/`），不进入 SDK 的公开
  `lib/`，不作为用户可链接静态库文档化。
- 宿主 SDK 只交付最终共享库，不交付这些对象 / 归档。

### 5.3 嵌入式引擎 C ABI

保留现有 `ski_engine_*` 生命周期、值、回调、异步和错误接口；为编译进库的镜像
增加窄入口 API（冻结声明以 [`embed-aot-spec.md`](embed-aot-spec.md) §3 为准）：

```c
/* 执行当前库内嵌镜像的 entry；entry 为 NULL 时使用 manifest 默认入口。 */
SKI_ENGINE_API ski_status ski_engine_run_entry(
    ski_engine *engine, const char *entry,
    const ski_host_function *functions, size_t function_count,
    ski_value **result);

/* 查询库内镜像的版本 / profile / 级别 / 默认入口元数据。 */
SKI_ENGINE_API int ski_engine_embed_info(
    const ski_engine *engine, ski_engine_image_info *out);
```

实现约束：

- 库内嵌镜像通过链接期生成的只读数据节 + 描述符传入 runtime；不依赖磁盘路径、
  不读取宿主源码树、不在运行期解析 `.skie` 文件。
- `ski_engine_new()` 初始化内嵌 runtime 和外层 C ABI；`run_entry` 在 owner
  thread 上按镜像 entry 执行；支持现有 host functions、task、fiber、GC 根和错误
  处理语义。
- bytecode 库：初始化内嵌 `.skie` 镜像后走 VM/JIT；native 库：只通过链接期
  静态 provider 执行，缺失 native entry / body 时返回明确错误，不回退 VM。
- 库卸载 / 销毁时释放 fiber、任务、GC 根和线程上下文，不遗留临时文件。
- Windows 引擎 / 最终库自身静态链接 MinGW compiler runtime 与全部启用的第三方
  库，只依赖 Windows 系统 DLL / UCRT；不要求部署目录携带 MinGW/第三方 DLL。
- 完整源码构建仍保留 `ski_engine_run_file` 与源码求值；嵌入式库不暴露动态
  `eval` / `run_file` 源码 fallback。

### 5.4 AOT provider 编译与静态注册

把 AOT 生成逻辑从 `src/app/tools/image_tool.cpp` 抽取到可复用模块
`src/interpreter/aot_compile.{h,cpp}`（或等价名称）：

1. 输入 `.skie` / 源码镜像、目标平台与 profile；校验所有 BytecodeIr 可 lower；
2. 复用 `native_module_builder` / `aot_scalar_lower` 生成 LLVM IR；
3. 通过受控工具链调用 `opt` / `llc` 生成 PIC 可重定位对象；
4. 生成独立的静态 provider 描述符对象：
   - entry table、manifest（ABI / helper version / table version / type / function
     metadata / code_id）、provider id；
   - 所有内部符号隐藏（Linux version script、macOS exported symbols、Windows
     `dllexport` 仅 C API）；不导出 provider 内部符号；
5. 输出对象列表 + 版本 / ABI / 目标三元组 / 源码 hash 元数据供链接阶段校验。

新增静态注册 seam（避免运行期 `dlopen` / 临时文件）：

- `native_provider` 增加 `attach_static(...)` / 静态描述符构造路径，与现有
  `load()` / `load_from_bytes()` 共用 entry 查询、manifest 解析、helper table
  初始化、metadata 查询逻辑。
- 嵌入式 native 库链接 `aot_compile` 生成的对象 + 静态描述符 + native runtime
  对象，初始化时直接把描述符挂到 provider；**不调用 `load_from_bytes()`**，因此
  Windows / macOS 也不写临时 `provider.*` 文件。
- 现有 `.skim` / JIT / 现有测试路径继续兼容；`load_from_bytes()` 仅保留给旧
  动态 provider / 兼容路径，不进入嵌入式 native 库。
- 目标平台参数校验：LLVM target triple / object 格式与目标 runtime 匹配；不支持
  的目标在 CLI 阶段失败。

### 5.5 打包与依赖布局

`ski embed pack` 统一流程：

1. 解析输入（源码或 `.skie`）并生成 / 校验 `.skie` bytecode 镜像；
2. 按版本、目标平台、profile、ABI / helper table 元数据匹配私有 runtime 载荷；
3. `bytecode`：生成内嵌 `.skie` 字节和入口注册的对象；
   `native`：执行 `aot_compile`，生成 provider 对象、manifest 和入口注册对象；
4. 使用平台链接器把 runtime 对象 + 镜像 / provider 数据 + 入口注册链接成
   `<name>-<os>-<arch>.so` / `.dylib` / `.dll`（或内部导入库），校验只导出
   `ski_engine_*`；
5. 扫描非系统动态库依赖：
   - 无第三方动态依赖：可交付单文件共享库（Windows 静态链接 runtime 后仅依赖
     系统 DLL，默认属于此类）；
   - 有第三方动态依赖：生成 `<name>-<os>-<arch>/`，放最终库、依赖库、manifest；
     Linux RPATH `$ORIGIN/ski`（legacy `--disable-new-dtags` 视依赖链需要）、
     macOS `@loader_path/ski` + `@rpath`、Windows native module / plugin 自带
     的动态库放库同目录；
6. 生成 `embed-manifest.json`：CLI / runtime 版本、目标 `os-arch`、profile、
   level、入口、ABI / helper / manifest 版本、库名、依赖清单、导出 C API、
   镜像 hash；缺失或损坏依赖直接失败。
7. 生成链接器 / 宿主调用 smoke 测试，校验 runtime 只存在一份。

命名实现集中在共享路径函数中，复用现有 `target_platform_tag()` 的
`-<os>-<arch>` 插入与去重规则；目录和内部主产物名称保持一致。

### 5.6 SDK 目录（`ski embed sdk`）

SDK 是明确的多文件开发布局，始终生成目录，不复用 standalone 单文件捷径：

```text
app_embed-linux-x86_64/
  include/ski/ski_engine.h
  lib/libapp_embed-linux-x86_64.so
  lib/ski/<third-party shared libraries>
  lib/pkgconfig/app_embed.pc
  lib/cmake/app_embed/app_embedConfig.cmake
  share/ski/embed-manifest.json
  share/doc/ski/LICENSE

app_embed-windows-x86_64/
  include/ski/ski_engine.h
  bin/app_embed-windows-x86_64.dll
  lib/app_embed-windows-x86_64.dll.a
  lib/cmake/app_embed/app_embedConfig.cmake
  share/ski/embed-manifest.json
  share/doc/ski/LICENSE
```

- 不复制原始 runtime 归档 / 公共静态库 / 中间 provider / 第二份 runtime。
- CMake / pkg-config 目标暴露 `ski_engine_*` C API，宿主只需
  `#include <ski/ski_engine.h>` + 链接最终共享库。
- Windows 导入库只服务 DLL 链接；嵌入式 runtime 自身静态链接，目录默认不包含
  第三方 DLL（native module 例外）。Linux / macOS 的第三方依赖与 RPATH 与
  standalone 布局共用同一依赖收集函数，避免两套实现。
- SDK manifest 额外记录 include 路径、库文件名、导入库路径和 pkg-config/CMake
  描述文件，供后续工具或宿主构建系统校验。

### 5.7 版本与兼容校验

- 所有产物头部写 `runtime_abi_hash`、`bytecode_ir_codec_version`、`std_fingerprint`、
  profile、format version；`.skie` 不写 `platform_key` 兼容性限制，但共享库 /
  AOT 对象绑定目标平台，元数据记录 target。
- CLI 在打包前拒绝：
  - 运行时版本 / profile / target / ABI / helper table 不匹配；
  - `.skie` format_version / BytecodeIr ABI / std 指纹不匹配；
  - native 编译目标不受支持、LLVM 工具缺失、BytecodeIr 无法 lower；
  - 期望单文件但检测到外部第三方动态依赖未处理。
- 不做跨版本二进制 ABI 兼容承诺；不匹配直接失败，不静默降级。

## 6. 实施阶段与验收

| 阶段 | 工作 | 依赖 | 估算 |
| --- | --- | --- | --- |
| E0 | 规格冻结与技术预研（规格 / Linux / Windows 完成，macOS 验证并入 E2） | 无 | 2–3 天 |
| E1 | `.skie` 镜像格式、build / inspect | E0 | 3–5 天 |
| E2 | 嵌入式 runtime 目标与 C ABI | E1 | 4–6 天 |
| E3 | 可复用 AOT 编译 + 静态 provider 注册 | E2 | 5–8 天 |
| E4 | `ski embed pack` standalone bytecode / native | E3 | 5–8 天 |
| E5 | `ski embed sdk` 与宿主构建集成 | E4 | 3–5 天 |
| E6 | 发布 / CI / 产物校验 | E5 | 3–5 天 |
| E7 | 全面验证、fuzz、性能与文档 | E6 | 3–5 天 |

### E0：规格冻结与技术预研（规格与 Linux / Windows 尖峰已完成）

已完成：

- [`embed-aot-spec.md`](embed-aot-spec.md) 冻结 `.skie` 格式 v1、上限、兼容判断、
  错误 kind、CLI 参数、C ABI（`ski_engine_run_entry` / `ski_engine_embed_info`
  + `ski_engine_image_info`）、`embed-manifest.json` v1 与私有 runtime 载荷元数据；
- Linux x86_64 与 Windows x86_64 静态 provider 对象链接尖峰通过：provider 符号
  隐藏、runtime 直接引用内部 descriptor / entry table、不写临时 provider 文件、
  动态/导出符号表只包含唯一 C API；
- 命名 / 目录 / 平台字符串 / 无公开静态库 / SDK 布局约束已同步到
  `docs/building.md`、`docs/embedding.md`、`docs/bootstrap-plan.md`。

剩余：

- macOS arm64 的同一尖峰需在 macOS CI 或本地 runner 验证（E2 / E3 验收项），
  当前结构性检查依赖现有 `cmake/ski_engine.exports` 导出列表。

验收：格式、CLI、SDK、命名规格文档评审通过；无代码行为变更。

### E1：`.skie` 镜像格式与 `ski embed build/inspect`（基础实现已完成）

已完成：

- 新增 `src/interpreter/embed_image.{h,cpp}`：按规格实现 `.skie` v1 编解码、
  SHA-256 / 压缩 / 上限 / 指纹校验、BytecodeIr 解码校验与结构化 `embed.*` 错误；
- 新增 `src/app/tools/embed_tool.{h,cpp}` 与 `ski embed build` / `inspect`
  CLI：源码闭包内存捕获、无源码文本、默认 `.skie` 扩展名、`--entry` /
  `--compress` / typecheck / package path 参数；
- 拒绝带 native module 声明的项目（`embed.native_unsupported`）；
- 新增 `embed_image_test` 单元测试与 `tests/cases/embed.py` CLI 测试，覆盖
  往返、压缩、checksum / 指纹 / flags / 截断 / 头大小校验、inspect JSON；
- 新增 `fuzz/fuzz_embed_image.cpp` 目标；
- 在 full profile 的 Linux / Windows 构建及 `embed_image_test` 上验证通过。

后续（E2 联调时补充）：

- 递归 BytecodeIr 图 / 恶意模块表更完整的 fuzz 语料；
- `.skie` 在嵌入式无前端 runtime 中的加载与执行集成（E2）；
- 包 manifest 元数据与 `.skie` 的协作方式需在 E2 本地包用例中验证。

### E2：嵌入式 runtime 目标与 C ABI（bytecode / C ABI / Windows 静态链接已完成）

已完成：

- 新增内部对象目标 `ski_embed_engine_bytecode_objects` 与
  `ski_embed_engine_native_objects`（`SKI_ENGINE_EMBEDDED` +
  `SKI_NO_SOURCE_FALLBACK`，native 另加 `SKI_NATIVE_AOT_RUNTIME`），复用已有
  CLI-free exec-host 对象，不复制源码前端；
- `src/engine/ski_engine_embed.h` 定义生成绑定对象调用的隐藏注册入口
  `ski_embed_register_image` 与只读镜像 descriptor；
- `ski_engine.h` / `ski_engine.cpp` 实现并验证：
  - `ski_engine_run_entry`：首次调用执行镜像 entry Protos（顶层绑定/函数定义），
    随后调用全局 entry；`NULL` / 空 entry 使用镜像或 descriptor 默认入口；
  - `ski_engine_embed_info`：返回 `ski_engine_image_info`（format / profile /
    level / ABI / 默认 entry 等）；
  - 嵌入式运行时内嵌 `.skie` 通过 `embed_image` 解码并转换为 active
    `application_image`；运行期不读取磁盘 `.skie`；引擎释放时卸载 active image；
  - `SKI_ENGINE_EMBEDDED` 构建不包含源码前端，`ski_engine_run_file` 返回
    `engine.unsupported`；native 目标的 `run_entry` 在 E3 provider 接入前返回
    `engine.embed`；
- 新增 `tests/test_embed_engine.cpp` 与 `tests/embed_engine_app.ski`：覆盖
  engine / 错误线程 / embed info / 默认 entry / 重复引擎 / 源码执行拒绝；
- Windows：新增 `SKI_STATIC_RUNTIME_DEPS`（Windows 默认 ON），全部启用的第三方
  库使用静态 `.a` 归档，`ski_engine` 共享库使用 `-static` 静态链接 MinGW
  compiler runtime；验证 `libski_engine.dll` 导入表仅剩 Windows 系统 DLL / UCRT
  （无 MinGW / libuv / PCRE2 / OpenSSL / SQLite / nghttp2 / libffi 等 DLL）；
- 在 full profile Linux/WSL 构建验证 `embed_engine_bytecode_test` 通过；
  `engine_c_api_test` 在 VM on/off 下保持通过。

后续（E3 / E4）：

- native 静态 provider 注册与 `ski_engine_run_entry` native 路径；
- 生成并安装带 `runtime-manifest.json` 的私有 embedded runtime 载荷，供
  `ski embed pack` 链接（E4）。

### E3：AOT 编译复用工具体系与静态 provider 注册（已完成）

已完成：

- 新增 `src/interpreter/aot_compile.{h,cpp}`，从 `image_tool.cpp` 抽取
  `visit_native_proto` / `collect_native_provider`：
  - `compile_application_image_to_native` 供现有 `ski image build --level=native`
    使用；
  - `compile_embed_image_to_native` 供 `.skie` / `ski embed pack` 使用；
  - native-AOT runtime 构建中该模块编译为明确报错 stub，不引入
    `ski_vm_decode_proto_payload` 依赖；
- `native_provider` 新增静态注册接口：
  - `attach_static(entry_table, manifest, error)` 直接从链接期对象取得
    helper table / entry table / manifest，不调用 `dlopen` / `LoadLibrary`，
    不写临时 provider 文件；
  - manifest 解析提取为 `load_manifest_bytes(std::string_view, ...)`，动态加载
    与静态注册共用同一校验路径；
- `ski_engine_embed.h` 扩展内部 descriptor：`native_provider` 指针、entry / module
  code id 表；`ski_engine.cpp` native 路径 attach 静态 provider、填充
  `application_image` native code id，并在首次 `run_entry` 时按 code id 调用
  native entry；
- 新增测试链路：
  - `tests/embed_native_provider_builder.cpp` 从 `.skie` 生成 AOT object +
    引用 `ski_aot_entry_table` / `ski_aot_manifest` 的 binding source；
  - `tests/test_embed_native_host.cpp` 链接共享库，验证 native 级别
    `ski_engine_run_entry` / `embed_info` / 默认 entry / 重复 engine；
  - `embed_native_engine_test` 在 Linux 与 Windows 上通过；
- 验证：
  - Linux WSL：`embed_native_engine_test`、`embed_engine_bytecode_test`、
    `embed_image_test` 通过；现有 `ski image build --level=native` 与
    `image verify` 通过；
  - Windows MSYS2 UCRT64：native provider object + binding 链接进测试共享库并通过，
    `objdump -p libembed_native_engine_test.dll` 只显示 Windows 系统 DLL / UCRT；
  - Windows 该测试共享库使用 `-static` 链接，未引入 MinGW / 第三方 DLL。

后续（E4）：

- `ski embed pack` 将 E2 runtime objects + E3 生成 provider object / binding +
  manifest 正式链接为最终 `.so/.dylib/.dll` 并按命名 / 目录规则交付。

### E4：`ski embed pack` standalone（已完成）

已完成：

- 新增 `ski embed pack <entry.ski|image.skie> -o <name>`（`src/app/tools/embed_pack.cpp`）：
  - 支持源码与 `.skie`（含压缩镜像）输入，默认 `bytecode`，显式
    `--level=native` 复用 `aot_compile` 生成静态 provider，无 VM 回退；
  - 支持 `--entry`、`--level`、`--profile`、`--target=host|<os>-<arch>`、
    `--runtime`、`--layout=standalone|sdk`、`--version` 参数与冻结退出码；
  - 平台目录 / 文件命名复用 `-<os>-<arch>` 插入与去重规则；有第三方动态
    依赖时生成 `<name>-<os>-<arch>/`（根目录库 + `ski/` 依赖目录 +
    `share/ski/embed-manifest.json`），无第三方动态依赖时交付单文件库；
  - 最终库经符号校验只导出 `ski_engine_*`，并生成嵌入镜像 / 运行时版本 /
    ABI / target / profile / 依赖哈希 / 导出表 manifest；
  - Windows 使用静态 payload 归档与 `-static` / `--exclude-all-symbols`
    链接，生成单文件 `<name>-windows-x86_64.dll`；检查导入表只允许系统
    DLL / UCRT；
- 私有 runtime 载荷（内部目标 `ski_embed_runtime_bytecode/native`）：
  - CMake 在每个构建的 `embed-runtime/<os>-<arch>/<profile>/` 生成
    `runtime-manifest.json` 与私有静态归档 / 直接与传递第三方依赖；
  - 通过配置期依赖闭包收集链接参数，构建期脚本校验 / 复制私有文件并写
    SHA-256；Linux 递归闭包包含第三方运行时库；Windows 去除第三方静态
    归档的意外 `.drectve` export 指令，只保留引擎 API 导出；
  - `ski` 构建依赖 payload，安装规则放到
    `lib/ski/private/embed/<os>-<arch>/<profile>/`，不进入公开 SDK；
- 新增 `tests/test_embed_pack.py` 端到端测试：
  - 源码 / `.skie` / 压缩镜像的 bytecode 与 native 打包；
  - C 宿主编译、链接并运行默认 entry（`math.add` 返回 42）、缺失 entry、
    `run_file` 拒绝与重复 engine；
  - 符号 / 目录 / 依赖 / manifest / 平台后缀去重 / 参数与 target 错误；
  - runtime manifest 版本与私有文件校验失败、显式 `--runtime` 发现；
  - Linux / Windows 本地构建均通过；Windows 最终 `.dll` 可脱离 MSYS2 PATH
    由静态 C 宿主加载运行。

后续（E5，已完成）：

- `ski embed sdk` 与 `ski embed pack --layout=sdk` 复用同一打包流程，增加
  头文件、最终库、Windows 导入库、CMake / pkg-config 描述、LICENSE 与 SDK
  目录校验；`--layout=sdk` 已不再是错误路径。

验收：`ski embed pack --level=bytecode|native` 均能运行嵌入式 entry；
产物只导出 `ski_engine_*`；单文件 / 目录规则符合命名规范；不交付公共静态库；
Windows `.dll` 无 MinGW / 第三方动态 DLL 依赖，可脱离 MSYS2 PATH 加载。

### E5：`ski embed sdk` 与宿主开发布局（已完成）

已完成：

- 新增 `ski embed sdk`（等价 `ski embed pack --layout=sdk`），复用 E4 链接 /
  符号 / 依赖收集逻辑，始终生成 `<name>-<os>-<arch>/` 多文件目录；
- Linux / macOS 布局：`include/ski/ski_engine.h`、`lib/lib<name>-<os>-<arch>.so|dylib`、
  `lib/ski/<third-party shared libraries>`、`lib/pkgconfig/<name>.pc`、
  `lib/cmake/<name>/<name>Config.cmake` + `ConfigVersion.cmake`、
  `share/ski/embed-manifest.json`、`share/doc/ski/LICENSE`；
- Windows 布局：`include/ski/ski_engine.h`、`bin/<name>-windows-x86_64.dll`、
  `lib/<name>-windows-x86_64.dll.a`、`lib/pkgconfig/<name>.pc`、
  `lib/cmake/<name>/<name>Config.cmake` + `ConfigVersion.cmake`、
  `share/ski/embed-manifest.json`、`share/doc/ski/LICENSE`；
- CMake / pkg-config 包名与主目标为 `<name>` / `<name>::<name>`，统一暴露
  `ski_engine_*` C API；宿主只需 `#include <ski/ski_engine.h>` 并链接导入目标；
  Linux/macOS RPATH `$ORIGIN/ski` / `@loader_path/ski`，pkg-config / CMake 描述
  均使用相对 SDK 前缀的可重定位路径；
- SDK manifest 在冻结顶层字段基础上记录 `sdk` 对象（package / include_dir /
  library / import_library / pkgconfig / cmake_config / cmake_version / license
  相对路径）；
- 新增 `tests/test_embed_sdk.py`：
  - bytecode `ski embed sdk` 与 native `ski embed pack --layout=sdk` 生成目录；
  - 目录内容 / manifest / 头文件 / LICENSE / 依赖哈希校验；
  - 移动 SDK 目录后分别通过 `pkg-config` 与 CMake `find_package` 编译并运行
    最小 C 宿主（默认 entry 返回 42）；
  - 校验无静态 runtime 归档 / 原始 `.a`/`.lib` / 中间 provider / duplicate
    runtime（Windows 仅保留导入库 `.dll.a`）；
  - Linux / Windows 本地验证通过，macOS 待 macOS CI runner 验证。

验收：Linux/macOS/Windows 各用最小 C 宿主通过 `pkg-config` 与 CMake
`find_package` 编译并运行；目录中不存在公开 runtime 静态库。

### E6：发布与 CI 集成（已完成）

已完成：

- 安装规则把当前 profile 的私有 embedded runtime 载荷放入
  `lib/ski/private/embed/<os>-<arch>/<profile>/`；发布归档保留该私有目录，
  公共头文件仍只有 `include/ski/ski_engine.h`，公开共享库仍只有
  `libski_engine` / runtime executables；
- 新增 `tools/check_embed_release.py` 与 `tests/embed_sdk_smoke.c`，供 release
  工作流对解压后的 Linux / macOS / Windows 发布包执行：
  - 校验 `runtime-manifest.json` 的版本、profile、target、ABI 字段、private
    files 哈希与 bytecode/native 链接计划，确认私有载荷包含 bytecode/native
    两套运行时归档；
  - 扫描发布包，拒绝私有目录外的原始 `.a` / `.lib`（Windows `.dll.a` 导入库
    例外）；
  - 运行包内 `ski embed build / inspect / pack / sdk`，验证 SDK 头文件与
    LICENSE 字节一致以及 manifest / target 元数据；
  - 用 `pkg-config` 与 CMake `find_package` 两种方式编译并运行最小 C 宿主
    （默认 entry 返回 42）；
- 更新 `.github/workflows/ci.yml`：
  - `windows-mingw` 安装 UCRT64 LLVM 并运行 `ctest -R embed`；
  - `macos` 安装 Homebrew LLVM 并加入 PATH，运行完整功能测试（含 embed）；
  - 新增 `embed-profile` job：`SKI_PROFILE=embed` 下构建并运行全部 embed
    image / pack / SDK / C ABI 测试；
  - 保留既有 `profiles` embed/app/full 语言语义矩阵；
- 更新 `.github/workflows/release.yml`：三平台 release smoke 调用
  `check_embed_release.py`，从解压包生成 SDK 并由宿主编译运行；
- 文档更新：`docs/releasing.md`、`docs/building.md`、`docs/embedding.md`、
  `docs/bootstrap-plan.md`。

验收：CI 与 release smoke 在 Linux / Windows 本地流程与脚本验证通过；macOS
路径待 macOS CI runner 运行；`embed` profile CTest、release 包私有载荷校验与
发布包 SDK smoke 通过。

### E7：全面验证与性能基线（已完成）

已完成：

- 测试与 sanitizer / 平台回归：
  - 完整 CTest 覆盖 E1–E6：embed image、bytecode embedded、native embedded、
    pack、SDK、release package checker；
  - `.github/workflows/ci.yml` sanitizer 的 ASan / UBSan 单元测试列表加入
    `embed_image_test`、`embed_engine_bytecode_test`、`embed_native_engine_test`；
  - Windows CI 增加 JIT（`jit_smoke_test`、`jit_differential_test`）与线程
    （`thread_stress_test`、`worker_vm_stress_test`）回归；
  - 既有 LSan / TSan 语言与并发测试矩阵保持启用；
- fuzz 与健壮性：
  - `fuzz_embed_image` 增强为完整容器 + BytecodeIr 校验解码，并在小输入上做编码
    往返，覆盖损坏 / 截断 / 未知 flags / 恶意长度 / 递归 BytecodeIr；
  - 新增 `fuzz_embed_manifest`，fuzz AOT provider manifest 元数据、版本、
    helper table / 类型编码解析；
  - CI fuzzers job 构建并短跑 `fuzz_embed_image`、`fuzz_embed_manifest`、
    `fuzz_bytecode_ir_store`；
  - `embed_pack_test` 增加 runtime manifest 非法 JSON、缺少必需字段、路径
    穿越 file 名、版本 / checksum 不匹配与无效 BytecodeIr 的拒绝测试；
- 体积与冷启动基线：
  - 新增 `tools/bench_embed.py`，生成 bytecode / native SDK 与宿主，记录
    `.skie` / `.skim` 大小、最终库 / SDK 体积、宿主 entry 冷启动、`.skim`
    CLI 启动基线，并验证 native 运行期不创建 `provider.*` 临时文件、库内
    不含动态 provider 加载字符串；注册为 `bench` 标签的 CTest
    `standalone_perf_test`；
  - 本地 Linux x86_64 full profile 基线（GCC / 当前构建，`--repeats 5`）：
    `.skie` 14,660 B、`.skim` 14,757 B；bytecode 库 10,980,824 B、SDK 47,133,661 B、
    entry 中位 ~6.46 ms；native 库 9,919,792 B、SDK 46,072,579 B、entry 中位
    ~5.99 ms；native provider 临时文件 0，库内无 `provider.so/dll/dylib`
    字符串；`.skim` CLI 启动中位 ~69.65 ms；
  - 本地 Windows x86_64 full profile 快照（`--repeats 1`）：bytecode 库
    28,028,076 B / entry ~19.47 ms；native 库 26,615,836 B / entry
    ~18.89 ms；native provider 临时文件 0；`ski_engine` 共享库 31,291,151 B；
  - 未观察到体积或冷启动回归，当前阶段不进一步激进裁剪；
- 文档同步更新构建、嵌入、发布、fuzz 与计划状态；macOS arm64 运行期与
  macOS sanitizer / CI 验证仍依赖 macOS runner（本地无 macOS 运行条件）。

## 7. 测试矩阵

| 类别 | 覆盖内容 |
| --- | --- |
| 单元 | `.skie` header / 校验 / 长度上限 / manifest / 命名去重 / 平台 tag |
| 集成 | `ski embed build → inspect → pack (bytecode/native) → sdk`，源码与 `.skie` 两种输入 |
| 差分 | VM vs bytecode embedded vs native embedded 执行结果、错误、GC / fiber / 宿主回调 |
| 安全 / 健壮性 | 损坏 / 截断 / 未知 flags / 超大 count / 递归 BytecodeIr / 版本不匹配 / 错误 manifest |
| 宿主链接 | C 与 C++ 宿主、pkg-config、CMake `find_package`、Windows 导入库、Linux/macOS RPATH |
| 平台 | Linux x86_64、macOS arm64、Windows x86_64 UCRT64 GCC；目标不匹配明确报错 |
| 打包 / 发布 | 单文件与目录规则、平台字符串去重、无公开静态库、依赖 `ldd` / `otool` / DLL 检查 |
| Sanitizer | ASan + UBSan、LSan、TSan；engine 创建 / 释放 / 卸载 / 线程生命周期 |
| 性能 / 体积 | `.skie` 大小、最终 `.so/.dll` 大小、冷启动与 entry 执行耗时基线 |

## 8. 预计改动文件

新增：

- `src/interpreter/embed_image.{h,cpp}`
- `src/interpreter/aot_compile.{h,cpp}`
- `src/interpreter/embed_provider.{h,cpp}`（静态描述符 / 镜像注册，按 E3 结果）
- `src/app/tools/embed_tool.{h,cpp}`
- `tests/test_embed_image.cpp`、`tests/test_embed_cli.py`、
  `tests/embed_host_smoke.c`、`tests/test_embed_native.py`
- 嵌入式 runtime 打包 CMake 辅助脚本与 manifest schema

修改：

- `src/engine/ski_engine.{h,cpp}`：嵌入式 entry API 与内嵌镜像路径
- `src/interpreter/native_provider.{h,cpp}`：静态 provider 注册、manifest 复用
- `src/app/main.cpp`：`ski embed` 命令分发与帮助
- `src/app/tools/image_tool.cpp`：复用抽取后的 AOT 编译；统一 standalone
  可执行文件 / 目录平台命名
- `CMakeLists.txt`：内部 runtime 对象目标、私有载荷安装 / 打包、测试 target
- `.github/workflows/ci.yml`、`.github/workflows/release.yml`
- `docs/bootstrap-plan.md`、`docs/aot-plan.md`、`docs/building.md`、
  `docs/embedding.md`、相关 roadmap 链接

## 9. 风险与待决点

- **静态 provider 链接边界**：不同平台符号可见性、helper table 注册与
  manifest 符号能否完全静态化；E0 需先在三个目标平台做尖峰验证，必要时保留
  生成注册函数而非符号查找。
- **链接器与编译器匹配**：CLI 打包阶段调用平台链接器；需要校验 runtime 载荷的
  编译器 / ABI / target 标签，错误信息必须明确，不能把内部静态归档暴露给宿主。
- **第三方依赖闭包**：Linux 传递依赖与 RPATH、macOS `@rpath` / codesign、
  Windows DLL 同目录规则需复用现有发布脚本行为并覆盖测试。
- **`.skie` 与 `.skim` 代码复用**：共享 BytecodeIr / 容器编码基础，但保持不同 magic
  与校验，避免误用和版本联动；避免过度抽象影响现有 `.skim` 行为。
- **profile 优先级**：先交付 `embed` profile 与 Linux / macOS / Windows 三个
  目标；`app` / `full` 与交叉编译在骨架稳定后再扩展，不在首阶段承诺。
- **调试信息与诊断**：剥离源文本后需保留 line table 与足够诊断；错误路径
  不能泄漏宿主路径或依赖源码树。
- **旧功能迁移**：`ski image pack` 的平台后缀规则调整会影响既有测试 / CI
  断言，需在 E4 统一修改并保持 `.skim` 旧格式兼容。

## 10. 完成标准

- `.skie`、standalone `.so` / `.dylib` / `.dll`、SDK 目录均可由 CLI 在
  Linux x86_64、macOS arm64、Windows x86_64 生成并通过宿主 smoke；
- native 嵌入式库直接链接 AOT provider，运行期无临时 provider 文件、无 VM
  回退、无前端 / 不必要依赖；
- 产物命名、目录规则、平台字符串、manifest 与版本拒绝行为全部符合本计划；
- 不交付公共静态库；最终库只有单一 runtime 与最小 `ski_engine_*` 导出；
- 完整测试、Sanitizer、fuzz、发布包 smoke 与性能基线均通过或记录为已知限制。
