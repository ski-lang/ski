# 嵌入式镜像 / AOT / CLI 规格冻结（E0）

| 项目 | 内容 |
| --- | --- |
| 阶段 | E0：规格冻结与技术预研 |
| 状态 | `.skie` 格式、CLI、C ABI、manifest 与兼容规则已冻结；Linux / Windows 静态 provider 链接尖峰通过；macOS 尖峰待 macOS CI 验证 |
| 关联 | [`embed-aot-plan.md`](embed-aot-plan.md)、[`bootstrap-plan.md`](bootstrap-plan.md)、[`aot-plan.md`](aot-plan.md)、[`embedding.md`](embedding.md) |

## 1. `.skie` 嵌入式镜像格式 v2

所有整数均为小端；`string` 为 `u32 length + length bytes`；无对齐填充。
文件中不存在源码文本字段；诊断只依赖 BytecodeIr 中的位置表与 `line_count`。

```text
file:
  header
  payload
  sha256(header || payload)[32]

header:
  magic[6]                 "SKIEMB"
  u16  format_version      2
  u32  header_size         从文件开头到 header 末尾的字节数
  u32  flags               bit0 = compressed；其余位为 0
  u32  runtime_abi_hash    仅诊断 / 元数据；不参与跨平台拒绝
  u32  bytecode_ir_codec_version
  u32  std_fingerprint
  u8   profile             0 = embed, 1 = app（2 作为 full 别名归一为 app）
  u32  typecheck_mode      0 = off, 1 = loose, 2 = warn, 3 = strict
  u64  build_id
  string source_name
  string entry_name        可为空；非空时为默认 entry
  u32  line_count
  u32  entry_ir_count
  string entry_ir[entry_ir_count]
  u32  module_count
  module[module_count]:
    string path
    string version
    string key
    string source_name
    u32  payload_size      必须 > 0

payload:
  依次拼接每个 module 的 BytecodeIr payload，顺序与 module table 一致；
  flags.bit0 = 1 时整个 payload 为 zlib 压缩流

checksum:
  32 字节 SHA-256，覆盖 header 和存储态的 payload（压缩后的字节）
```

### 1.0.1 可选 header 扩展块（BCX1）

`module table` 之后、`header_size` 之前可以附加兼容性扩展块（旧 v10/v2
产物没有该块，读取器视为缺省）。布局：

```text
magic[4]        "BCX1"
u32             entry_count   (<= 1,000,000)
entry[entry_count]:
  u8            tag           (bit 0x80 = required if unknown)
  u32           payload_size
  bytes         payload
```

已知 tag：

| tag | payload | 含义 |
| --- | --- | --- |
| `1` | `u32 min_reader_version` | 解码/执行所需的最低 BytecodeIr ABI 版本；缺省回退到 `bytecode_ir_codec_version` |
| `2` | `u32 feature_flags` | 所需特性位；未知位视为需要更新 runtime |

未知 tag：`tag & 0x80 == 0` 为可选，跳过；`tag & 0x80 != 0` 为必需，
报“requires a newer runtime”。tag 编号一旦定义不得复用或改义。

### 1.1 上限与校验

| 项目 | 上限 / 规则 |
| --- | --- |
| `format_version` | 必须在运行时的支持区间内（当前 `[2, 2]`）；`> 当前` 报需要更新 runtime，`< 下限` 报 unsupported |
| `flags` | 只允许 `0x1`（compressed）；未知位报需要更新 runtime |
| `header_size` | 必须等于解析器实际 header 边界，且 `<= 64 MiB` |
| `entry_ir_count` / `module_count` | `<= 1,000,000` |
| 单个 `string` | `<= 64 MiB`（复用 `thread_transfer_codec` 限制） |
| 解压后 payload | `<= 512 MiB`，必须刚好等于 module payload 大小总和 |
| 模块 payload | 必须非空；解码后必须通过 `bc::verify()` |
| checksum | 必须匹配；任何截断 / 尾随数据 / 版本不符都返回错误 |

### 1.2 兼容判断

`.skie` 是可跨 OS / 架构迁移的 bytecode 镜像，兼容判断只检查：

```text
format_version 在 runtime 支持区间内（当前 [2, 2]）
bytecode_ir_codec_version 在 runtime 支持的 BytecodeIr ABI 区间内（当前 [3010, 3010]）
min_reader_version（缺省回退 bytecode_ir_codec_version）在支持区间内
feature_flags 不含未知位
profile == 当前嵌入式 runtime 构建的 profile
```

`runtime_abi_hash`、`typecheck_mode`、`build_id`、`source_name` 和
`line_count` 不参与拒绝判断；`runtime_abi_hash` 保存在 header 中供
`ski embed inspect` / manifest / 诊断显示。`std_fingerprint` 对已交付的
`.skie`/`.skim` 仅作为诊断与 manifest 元数据，不参与兼容拒绝（镜像已携带
自身编译的 std 模块；普通 std 变更不会使旧镜像失效）。加载后仍执行结构
校验和 `bc::verify()`；不通过则不进入执行路径。

profile 身份只分 `embed` / `app` 两档。`full` 不作为独立 runtime profile：
`full` 构建/镜像在兼容判定上归一为 `app`（区别仅为安装包携带的库/组件）。

### 1.3 hermetic 约束

- `.skie` 构建阶段必须把用户模块、内嵌 std 模块及其 import 闭包全部写入
  module table。
- 运行时安装该镜像后禁止源码树回退；镜像内缺失模块按 `package not found`
  类错误处理，不读取宿主磁盘源码。
- 带 native module 的项目不能生成 `.skie`；构建命令返回明确错误并提示使用
  `ski embed pack --level=native`。

### 1.4 错误 kind 冻结

| kind | 触发场景 |
| --- | --- |
| `embed.format` | magic / format_version / header_size / flags / profile 非法 |
| `embed.truncated` | 输入截断、长度越界、模块 / entry 表不完整 |
| `embed.limit` | 超过上表计数 / 字符串 / payload 上限 |
| `embed.checksum` | SHA-256 或压缩流校验失败 |
| `embed.fingerprint` | BytecodeIr ABI / std 指纹 / profile 不兼容 |
| `embed.payload` | BytecodeIr 解码或 `bc::verify()` 失败 |
| `embed.native_unsupported` | `.skie` 构建遇到 native module 或 native 字段 |
| `embed.toolchain` | `opt` / `llc` / 链接器缺失或目标不支持 |
| `embed.runtime` | 私有 runtime 载荷缺失、版本 / ABI / target 不匹配 |
| `embed.link` | 最终共享库链接、导出符号或唯一 runtime 校验失败 |
| `embed.deps` | 第三方依赖收集、RPATH / DLL 布局或 manifest 生成失败 |
| `embed.output` | 输出路径非法或写入失败 |

### 1.5 无链接器追加容器（bytecode）

为支持无 LLVM/无链接器环境，预编译 runtime（exe/dll/so）可携带 `.skie` 或 `.skim`
payload，布局为：

```text
[runtime bytes][payload bytes][u64 payload_size LE][8-byte magic]
```

- `.skim`：magic = `SKIPKIMG`（兼容现有 packed executable）
- `.skie`：magic = `SKIPSKIE`

runtime 启动/加载时从文件尾部定位 trailer 并加载 payload；不要求链接器重链接。
`.skie` payload 仍受 1.2 的兼容校验约束（profile 仅 `embed`/`app`）。


### 1.6 Windows 嵌入式运行时静态链接

Windows 平台上的嵌入式运行时（私有 runtime 载荷、最终 standalone `.dll` 与
SDK 内最终 `.dll`）自身必须静态链接：

- 必须静态链接 MinGW compiler runtime：`libgcc`、`libstdc++`、
  `libwinpthread`（例如 `-static-libgcc -static-libstdc++` 与静态
  `libwinpthread` 归档）；
- 所有启用的第三方库（libuv、PCRE2、zlib、Brotli、OpenSSL、nghttp2、
  libffi、SQLite 等）必须链接对应静态 `.a` 归档；构建/打包时缺少匹配静态
  归档直接失败（`embed.toolchain` / `embed.deps`），不允许静默回退动态库；
- 最终 `.dll` 的导入表只允许 Windows 系统 DLL / UCRT（如 `KERNEL32.dll`、
  `WS2_32.dll`、`SHELL32.dll`、`api-ms-win-crt-*`）；
- 不允许依赖 `libgcc_s_seh-1.dll`、`libstdc++-6.dll`、`libwinpthread-1.dll`
  或任何第三方业务 DLL；因此 Windows 嵌入式运行时默认不需要第三方依赖目录
  （若启用的 native module / plugin 自身依赖外部 DLL，仍按统一目录规则
  `<name>-<os>-<arch>/` 交付并记录在 manifest）；
- 验收使用 `objdump -p` / `llvm-objdump -p` 检查 DLL 导入表，并在清空
  MSYS2 PATH 的临时目录复制单个 `.dll` 后由宿主加载运行。

## 1.7 字节码兼容性约定（v0.3.0 基线）

从 v0.3.0 起，以下格式作为第一个长期兼容基线冻结：

- `.skim` application image format `v10`，`.skie` embed image format `v2`；
- BytecodeIr codec ABI `3010`（`kProtoAbiVersion`）；追加容器 trailer
  `SKIPKIMG` / `SKIPSKIE`。

约定：

1. **版本区间而非精确相等**：每个版本面维护 `[min_supported, current]`。
   新 runtime 必须继续解码区间内所有旧版本；只有保留旧 decoder 时才能提升
   `current`，只有明确放弃旧版本时才能提升 `min_supported`（需在发布日志
   声明不兼容）。读取器必须区分“版本过旧（unsupported）”和“需要更新
   runtime（too new）”。
2. **std 指纹策略**：`.skie` / `.skim` 的 `std_fingerprint` / `std_hash`
   仅为诊断元数据，不参与拒绝；`.skibc` 磁盘缓存仍是精确指纹（不匹配即
   缓存未命中并重建），不属于对外交付格式。
3. **扩展规则**：新增 header/BytecodeIr payload 字段优先使用 `BCX1`
   扩展块（可选/必需 tag；未知可选跳过、未知必需报需要更新 runtime），
   不得改变既有位置式字段的顺序或含义；无法用扩展表达的破坏性变更必须
   提升 `format_version`，且新 runtime 保留旧版本 decoder。payload 尾部的
   `BCX1` 块同样遵循该规则；旧版本产物没有扩展块。
4. **opcode 与指令 flags 冻结**：`Op` 枚举值是显式编号的永久 ABI；已有
   opcode 编号永不复用、不重排、不删除，新 opcode 只能追加在 `Count`
   之前。`Instr` 的 `flags` 位含义同样永久，不得复用或改义；未知 opcode
   在解码/校验阶段明确报“requires a newer runtime”。
5. **兼容基线门禁**：`tests/fixtures/bytecode/` 保存 v10/v2 旧产物 golden
   fixtures（由 `tools/gen_bytecode_fixtures.py` 生成），`bytecode_compat_test`
   必须在每个平台 CI 通过，锁定“新 runtime 能读取旧字节码”的契约。
6. **打包约束**：`.skie` / `.skim` 的兼容判断不再以 runtime 的
   `std_fingerprint` 或 `bytecode_ir_codec_version == 当前` 做拒绝；改为
   ABI 区间 + `min_reader_version` + `feature_flags` + profile。native
   provider / native-aot 产物的平台 ABI 契约单独管理，不在此字节码兼容
   承诺范围内。

## 2. CLI 命令冻结

```text
ski embed build <entry.ski> -o <name>.skie
    [--entry <default-entry>] [--compress]
    [--typecheck=off|loose|warn|strict]
    [-I <dir> | --package-path <dir>] [--encoding <name>]

ski embed pack <entry.ski|image.skie> -o <name>
    [--entry <default-entry>]
    [--level=bytecode|native] [--profile=embed|app|full(alias=app)]
    [--target=host|<os>-<arch>] [--runtime <embed-runtime-payload>]
    [--layout=standalone|sdk] [--version <version>]

ski embed sdk <entry.ski|image.skie> -o <name>
    [--entry <default-entry>]
    [--level=bytecode|native] [--profile=embed|app|full(alias=app)]
    [--target=host|<os>-<arch>] [--runtime <embed-runtime-payload>]
    [--version <version>]

ski embed inspect <file.skie|library> [--json]
```

- `--entry` 只在输出 `.skie` 时写入 `entry_name`；传入已有 `.skie` 时若与原
  `entry_name` 冲突则报错。
- `ski embed build` 输出扩展名缺省补 `.skie`；不添加平台字符串；不回写源码路径。
- `ski embed pack` 输出名称统一按 `-<os>-<arch>` 追加规则；`--layout=sdk` 与
  `ski embed sdk` 完全等价。
- `--target` 仅允许当前 host 支持的三个发布目标：
  `linux-x86_64`、`macos-arm64`、`windows-x86_64`；其他显式目标报
  `embed.toolchain`。
- 参数错误退出码 `2`；构建 / 打包 / 校验失败退出码 `1`。

## 3. 嵌入式引擎 C ABI 草案冻结

保留所有现有 `ski_engine_*` 符号与 `SKI_ENGINE_1` 导出约定；新增：

```c
#define SKI_ENGINE_IMAGE_INFO_VERSION 1u

typedef struct ski_engine_image_info {
    /* 调用方初始化为 sizeof(ski_engine_image_info) */
    size_t size;
    uint32_t version;             /* SKI_ENGINE_IMAGE_INFO_VERSION */
    uint32_t format_version;      /* .skie format_version */
    uint32_t runtime_abi_hash;
    uint32_t bytecode_ir_codec_version;
    uint32_t std_fingerprint;
    uint32_t profile;             /* 0 = embed, 1 = app (2=full alias -> app) */
    uint32_t level;               /* 0 = bytecode, 1 = native */
    uint32_t reserved;
    uint64_t build_id;
    const char *default_entry;    /* 可为 NULL；库内静态字符串 */
    const char *source_name;      /* 可为 NULL；库内静态字符串 */
} ski_engine_image_info;

/* 执行当前库内嵌镜像的 entry；entry 为 NULL 时使用 manifest 默认入口。 */
SKI_ENGINE_API ski_status ski_engine_run_entry(
    ski_engine *engine, const char *entry,
    const ski_host_function *functions, size_t function_count,
    ski_value **result);

/* 查询库内镜像元数据；成功返回 1，失败返回 0 并记录 engine 错误。 */
SKI_ENGINE_API int ski_engine_embed_info(
    const ski_engine *engine, ski_engine_image_info *out);
```

规则：

- `ski_engine_embed_info` 不执行脚本，可在 owner thread 上多次调用；`out->size`
  过小或 `out == NULL` 返回 0 并设 `engine.argument`。
- `ski_engine_run_entry` 在 owner thread 上执行；非 owner thread 返回
  `engine.thread`；镜像未初始化 / 无默认 entry / 找不到 entry 返回
  `engine.entry`；执行失败沿用现有错误 kind。
- 库内镜像描述符是链接期生成对象中的静态只读数据，运行期不读取 `/.skie`
  文件、不写临时 provider 文件。
- `ski_engine_run_file` 在完整源码构建保留；嵌入式库保留符号但返回
  `engine.unsupported`（源码前端已裁剪），或按构建宏裁剪；不启动源码回退。

## 4. `embed-manifest.json` v1

每个 standalone / SDK 产物写 `share/ski/embed-manifest.json`（Windows 为
`share\ski\embed-manifest.json`），字段固定为以下 JSON 对象（新增可选字段
必须提升 `format_version`）：

```json
{
  "format_version": 2,
  "product": "ski-embed",
  "cli_version": "<version>",
  "runtime": {
    "version": "<version>",
    "runtime_abi_hash": 0,
    "bytecode_ir_codec_version": 0,
    "std_fingerprint": 0,
    "helper_table_version": 0,
    "entry_table_version": 0,
    "manifest_version": 0
  },
  "target": {
    "os": "linux|macos|windows",
    "arch": "x86_64|arm64",
    "platform_tag": "<os>-<arch>",
    "toolchain": "<build toolchain id>"
  },
  "profile": "embed|app",  /* full alias -> app */
  "level": "bytecode|native",
  "entry": {
    "default": "<name or empty>",
    "source_name": "<name>"
  },
  "image": {
    "format_version": 2,
    "sha256": "<hex>",
    "compressed": false,
    "module_count": 0,
    "entry_ir_count": 0
  },
  "library": {
    "file": "<platform library filename>",
    "import_library": "<windows import lib or empty>",
    "header": "include/ski/ski_engine.h"
  },
  "dependencies": [
    {"name": "<soname/dll>", "path": "<relative path>", "sha256": "<hex>"}
  ],
  "exports": ["ski_engine_new", "..."]
}
```

Windows 嵌入式运行时静态链接，因此 `dependencies` 应记录非系统外部依赖集合为空
（native module / plugin 例外）；不得记录 MinGW runtime 或第三方 DLL 作为
必需运行依赖。

- `target.platform_tag` 与产物文件名 `-<os>-<arch>` 必须一致；
- `level=native` 时 `target` 必须非空且与 AOT 对象目标一致；
- 依赖路径必须是产物目录内相对路径；
- manifest 自身不包含 `.skie` 字节或源码文本。

## 5. 私有 runtime 载荷元数据 v1

发布包中 CLI 私有目录下的嵌入式 runtime 载荷附带 `runtime-manifest.json`，
供 `ski embed pack` 在链接前校验：

```text
format_version = 1
runtime_version
runtime_abi_hash
bytecode_ir_codec_version
std_fingerprint
helper_table_version
entry_table_version
aot_manifest_version
profile          embed | app  (full 别名归一为 app)
target           os / arch / platform_tag / toolchain
engine_api_version
private_files    [对象 / 归档 / 元数据文件名与 sha256]
dependencies     [需要随最终库交付的第三方动态库 basename]
```

Windows 嵌入式运行时为静态链接：`dependencies` 必须为空（native module 例外），
并记录 compiler runtime / 第三方库静态归档清单及校验摘要。

任何字段与当前 CLI / 目标 / profile 不匹配时，在创建输出前直接失败
（`embed.runtime`），不尝试链接不匹配的对象文件。

## 6. E0 静态 provider 链接尖峰结果

目标：验证“AOT provider 对象静态链接进最终共享库、runtime 通过内部符号引用
descriptor / entry table、不写临时 provider 文件、外部只导出 C API”在三平台可行。

### 6.1 Linux x86_64（WSL2 GCC，已验证）

- provider 对象以 `-fvisibility=hidden` 编译，含 static helper table、entry table
  与只读 descriptor；
- API 对象引用 descriptor，以 `default` visibility 导出唯一入口；
- 共享库链接 `-Wl,--version-script` 仅导出 API；
- 结果：`dlopen` + `dlsym` 调用返回预期值；`nm -D --defined-only` 只出现 API
  符号；descriptor / helper table / entry table 未进入动态符号表。

### 6.2 Windows x86_64（MSYS2 UCRT64 GCC，已验证）

- provider 对象以 hidden visibility 编译，API 使用 `__declspec(dllexport)`；
- 共享库不写临时 provider 文件，runtime 与 provider 在同一 DLL 内直接通过
  内部符号解析；
- 结果：`LoadLibraryA` + `GetProcAddress` 调用返回预期值；`objdump -p` 的导出表
  只有 API 符号，provider descriptor 未导出。

### 6.3 macOS arm64（结构性检查，待 CI 运行时验证）

- 现有 `cmake/ski_engine.exports` 只导出 `_ski_engine_*` 符号，静态 provider
  对象与 runtime 同处一个 dylib，内部引用由链接器解析，不依赖动态导出；
- E0 本地环境无 macOS 运行条件，纳入 E2 / E3 的 macOS CI 验证项；若
  `-dead_strip` 或导出列表影响内部 descriptor 引用，使用显式保留链接选项，
  不改变只导出 C API 的约束。

## 7. E0 结论与后续入口

- `.skie` 格式、CLI、C ABI、manifest / runtime 元数据与错误 kind 冻结为本文件；
  后续实现以本文件为准。
- E1 直接按 §1 / §2 实现 `embed_image` 与 `ski embed build/inspect`；
- E2 / E3 按 §3 / §6 实现嵌入式引擎与静态 provider 注册；
- 命名、目录、平台字符串、成功路径布局同步写入 `docs/building.md` 与
  `docs/embedding.md`。
