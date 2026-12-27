# 构建与测试

本文件收录完整的构建选项、依赖、测试矩阵和平台说明。只想快速跑起来时，
先看根目录的 [README](../README.md#快速开始)。

## 构建与运行

```bash
cmake -S . -B build
cmake --build build
./build/ski
```

本文件后续示例使用 `-G Ninja`；也可省略该参数，使用 CMake 默认生成器
（GNU Make、MSBuild 等），两者都可正常构建。

字节码 VM 默认启用；`--no-vm` / `SKI_VM=0` 可切回 AST 解释器。
`--vm` / `SKI_VM=1` 仍可用于显式指定 VM。`SKI_VM_TRACE=1` 会打印
字节码和每步执行，`SKI_VM_DEBUG=1` 会说明哪些结构回退到了 AST。详见
[bytecode.md](bytecode.md)。JIT spike 的路线、依赖和验收标准见
[roadmap.md](roadmap.md)。

JIT 使用仓库内置的 `third_party/asmjit`（固定 1.25.0，版本与来源见
`third_party/asmjit/VERSION.md`），无需额外安装 asmjit；该版本要求 CMake
3.24 以上。平台仅支持 64 位 CPU（当前目标 x86-64 / ARM64）；x86-32
与 arm32 明确不支持。在受支持的 64 位 x86-64 / AArch64 平台（Linux、Windows、macOS）上
`SKI_ENABLE_JIT` 默认 ON，普通配置即可编译 JIT；其他平台默认 OFF，
可用 `-DSKI_ENABLE_JIT=ON` 显式开启。每次构建都会与 `ski` 一同构建并安装两个
CLI-free runtime target（无需额外开关）：

- `ski_bytecode_runtime`：字节码版 standalone 的 CLI-free runtime 宿主，运行
  `.skim` / 字节码镜像；随全局 `SKI_ENABLE_JIT` 决定是否带 JIT；如果镜像带
  native provider，则执行原生 entry，缺少 native entry 时直接报错而不回退 VM；
- `ski_native_runtime`：native 版 standalone 的 CLI-free runtime 宿主，
  运行 native 镜像；始终不链接 JIT（即使全局 `SKI_ENABLE_JIT=ON`），也不
  链接 VM interpreter（`ski_vm`）；要求镜像带 native provider 与 native
  entry，缺少原生实现时直接报错而不是回退 VM。

两者都以 `SKI_NO_SOURCE_FALLBACK=1` 编译，不包含 parser、AST 求值器、字节码
编译器、宏与 formatter 等前端，也不再把 `lib/std` 源码字符串编进二进制；
std 脚本模块从镜像中的预编译字节码加载。共享的 host/config/stats/pattern
等支撑代码放在 `ski_vm_support`，native runtime 只链接支撑层与 builtins，
不链接 `ski_vm`。`ski`、`ski_bytecode_runtime`、`ski_native_runtime` 位于同一
`bin/` 目录并一起进入安装包；镜像需要预编译好模块与字节码：

```bash
cmake -S . -B build-standalone -G Ninja \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-standalone --parallel
```

体积优先的 standalone 构建可加 `-DSKI_STANDALONE_MIN_SIZE=ON`（使用 `-Os`，
MSVC 为 `/O1`；未显式指定构建类型时默认 `MinSizeRel`），并可叠加
`-DSKI_LTO=ON` 启用 interprocedural optimization，最后 strip：

```bash
cmake -S . -B build-standalone-size -G Ninja \
  -DSKI_STANDALONE_MIN_SIZE=ON \
  -DSKI_LTO=ON \
  -DSKI_ENABLE_JIT=ON
cmake --build build-standalone-size --parallel --target \
  ski ski_bytecode_runtime ski_native_runtime
strip build-standalone-size/ski_bytecode_runtime build-standalone-size/ski_native_runtime
```

构建会启用 `SKI_LINK_GC`（非 Apple Unix 使用 `-ffunction-sections` / `-fdata-sections`
+ `--gc-sections`，macOS 使用 `-Wl,-dead_strip`）；exec host 残留的前端引用依赖它剥离，
否则链接会失败。

### AOT 三种产物：`.skim` 镜像包、字节码版 standalone、native 版 standalone

AOT 交付物分为三种；`ski_bytecode_runtime` / `ski_native_runtime` 是**运行时
宿主**，只有把 `.skim` 镜像追加到宿主并打包成目录后得到的 `image pack` 产物
才是可直接分发的 standalone。级别名称统一为 `--level=bytecode|native`：

```text
app.ski
  │ ski image build [--level=bytecode|native]
  ▼
app.skim  （.skim 应用镜像包，不含 runtime）
  ├─ ski image run app.skim                         # 由现有 ski 运行时加载执行
  ├─ ski image pack app.ski -o app_bytecode --level=bytecode
  │                                                 → app_bytecode-<os>-<arch>/ 目录
  └─ ski image pack app.ski -o app_native --level=native
                                                    → app_native-<os>-<arch>/ 目录
```

| | **`.skim` 镜像包** | **字节码版 standalone** | **native 版 standalone** |
| --- | --- | --- | --- |
| 产物形态 | 单个 `.skim` 文件，不含可执行 runtime | 单个目录：`<dir>-<os>-<arch>/<dir>`（`ski_bytecode_runtime` + 追加镜像）与同目录非系统共享库 | 单个目录：`<dir>-<os>-<arch>/<dir>`（`ski_native_runtime` + 追加镜像）与同目录非系统共享库 |
| 生成方式 | `ski image build app.ski -o app.skim`（默认 `--level=bytecode`）；`--level=native` 生成带 native provider 的镜像，文件名自动插入 `-<os>-<arch>` 平台标记 | `ski image pack app.ski -o app_bytecode --level=bytecode`；或对已有镜像 `ski image pack app.skim -o app_bytecode` | `ski image pack app.ski -o app_native --level=native`；或对已有 native 镜像 `ski image pack app_native-<os>-<arch>.skim -o app_native` |
| 运行方式 | `ski image run app.skim [args...]`（或由嵌入它的运行时加载）；不能独自执行 | 直接运行 `./app_bytecode-<os>-<arch>/app_bytecode [args...]` | 直接运行 `./app_native-<os>-<arch>/app_native [args...]` |
| 内容 / 执行后端 | 入口与模块字节码、行表/可选源文本；`--level=native` 额外内嵌 native provider；**不含 runtime** | VM + JIT（受支持的 64 位平台默认在构建和运行时启用，`SKI_JIT=0` 可关闭）；执行纯字节码镜像，不含 native provider，不依赖 LLVM | 无 VM / JIT / 编译器前端；只原生执行 native provider 中的 entry/body；缺少 native provider、entry 或原生 body 时直接报错 |
| 平台性 | 默认字节码镜像只校验可移植字段，跨平台可运行；带 `--level=native` 时内嵌目标平台 / ABI 的 native provider，不再跨平台 | 可执行文件与目标平台 / ABI 绑定；所需非系统共享库已复制到同目录 | 同左；native provider 也绑定目标平台 / ABI |
| 典型用途 | 分发单个可移植程序包，交给已安装 `ski`、嵌入宿主或后续 `image pack`；也可作为再打包输入 | 需要可复制目录部署并保留 VM / JIT 能力；字节码镜像可直接运行，native 镜像要求全量原生覆盖 | 需要无 VM / JIT 的最小原生目录部署；`tools/native_strict_scan.py` 持续验证严格路径 |

补充说明：

- **跨进程入口协议**：带 native provider 的镜像/运行模式使用 **SKNP Native Entry Protocol**（按 `provider_index + code_id` 解析 native entry）；无 native provider 的字节码镜像、`ski_bytecode_runtime` 与默认开发 CLI 长期使用 **SKPR Bytecode Entry Transport**（`SKPR` request + `STTH` BytecodeIr payload + `--run-entry`）。`ski_native_runtime` 只支持 SKNP；`SKI_IPC_NATIVE_ONLY=1` / `SKI_IPC_STRICT_NATIVE=1` / `SKI_IPC_BYTECODE_FALLBACK=0`（旧别名 `SKI_IPC_PROTO_FALLBACK=0`）可显式禁用 SKPR 路径，但未来清理不得删除 bytecode 传输功能。
- **级别取值**：只接受 `--level=bytecode|native`，默认 `bytecode`；
  `--level=ir`、`--level=native-aot`、`--native` 等旧参数不再兼容调用。
- **默认 vs native 镜像**：`--level=bytecode` 是默认值，镜像不含 native
  provider，不依赖 LLVM；`--level=native` 需要构建环境的 `opt`、`llc` 可用，
  要求镜像内所有入口 / 模块 / 函数 BytecodeIr 均可 lowering（当前编译器生成的字节码路径已全部覆盖），损坏或非法字节码在构建期报错；生成的原生 provider 随镜像保存。`ski` 自己加载并重定位可重定位对象文件，
  不调用 `ld.lld` 或其他系统链接器。
- **native 镜像平台标记**：平台字符串统一为小写 `<os>-<arch>`，与
  `ski --version` / release 包命名保持同源：
  `linux-x86_64`、`linux-arm64`、`windows-x86_64`、`windows-arm64`、
  `macos-x86_64`、`macos-arm64`、`freebsd-x86_64` 等。不使用 `win`/`mac`
  缩写、`m1` 等营销型号（M1/M2/M3 统一是 `arm64`）或编译器后缀。
  `image build --level=native` 会自动把当前平台的 `-<os>-<arch>` 插入文件名
  扩展名前；若命名已以该后缀结尾则保持不重复。
- **`image pack` 直接接收源码或镜像**：
  - 输入 `.ski` 时，默认按 `bytecode` 构建并打包；传 `--level=native` 会在
    内部完成 native 镜像构建并选择 `ski_native_runtime`，不需要先手动
    `image build`；
  - 输入 `.skim` 时，省略 `--level` 按镜像头自动选择宿主；显式
    `--level=native` 要求镜像已携带 native provider，否则在打包阶段报错；
    `--level=bytecode` 使用 `ski_bytecode_runtime`；
  - 显式指定 `--level` 而当前可执行文件旁找不到对应 runtime 时报错；
    未指定 `--level` 且找不到 sibling（同目录）runtime 时回退当前 `ski`。
  - `-o <名字>` 创建 `<名字>-<os>-<arch>/` 目录，把 packed 可执行文件命名为
    `<名字>`（Windows 加 `.exe`），并把 runtime 依赖的非系统共享库复制到同一
    目录；目录内通过 `$ORIGIN` / `@executable_path` / Windows 同目录 DLL 搜索
    加载。若目标路径是已有普通文件则报错。
  - 纯 `.skim` 镜像必须跨平台；如果项目依赖声明了 `native { }` 模块，
    `image build` 直接报错。`image pack` 的 standalone 目录会构建镜像并把
    native module 产物及其非系统动态依赖复制到可执行文件同目录，通过
    `ski-native-modules.txt` 校验和定位，因此 standalone 可直接运行。
  - `--runtime <path>` 仍可用于手动指定 runtime 宿主。
- **release 发布**：`cmake --build --target ski` 会连带构建两个 CLI-free
  runtime，CPack/安装规则将它们与 `ski` 一起安装到同一 `bin/`，因此用户
  通过安装包里的 `ski` 执行 `ski image pack` 时可直接复用匹配的 standalone
  宿主。
- **`ski pack` 是 `ski image pack` 的别名**，命令语义和参数与
  `ski image pack` 完全一致。
- `ski_bytecode_runtime` / `ski_native_runtime` 在没有附带镜像时，可以用
  `--image <app.skim> [args...]` 显式加载镜像；未附带镜像且未指定 `--image`
  时直接报错。`image pack` 生成的 standalone 已把镜像追加到可执行文件末尾，
  不需要同目录的 `.skim`。
- `ski_bytecode_runtime` / `ski_native_runtime` 这两个 CLI-free runtime 与
  `ski` 一同构建、一同安装；体积优先构建可加
  `-DSKI_STANDALONE_MIN_SIZE=ON` 和 `-DSKI_LTO=ON`。
普通完整构建仍可单独指定 `-DSKI_ENABLE_JIT=ON/OFF`：

```bash
cmake -S . -B build -G Ninja
cmake --build build
./build/ski benchmarks/fib_bench.ski
```

JIT 在运行时默认启用；`SKI_JIT=0` 关闭 JIT、回到纯 VM，
`SKI_JIT_THRESHOLD` 控制首次编译前的调用次数（默认 100），
`SKI_JIT_LOOPS=0` 关闭「含循环的函数首次调用即编译」，
`SKI_JIT_TOP_LEVEL=0` 只关闭顶层语句的 JIT，
`SKI_JIT_DUMP=1` 会输出生成的汇编。JIT/VM 对比基准：

```bash
python3 tools/bench_jit.py --bin ./build/ski --repeats 5 --check
```

基准脚本在进程内预热后只对工作负载计时，并输出 `SKI_BENCH_MS=`，因此不包含
进程启动和 JIT 编译时间。工具会先探测目标二进制是否真正进入 JIT；如果构建时
`SKI_ENABLE_JIT=OFF`，会直接报错而不是给出误导性的 1.0x 数据。
各平台收益见 [roadmap.md](roadmap.md)。

## 启动性能分析

`SKI_STARTUP_STATS=1` 会在进程退出时向 stderr 输出各阶段耗时：

```bash
SKI_STARTUP_STATS=1 ./build/ski - <<'EOF'
import std;
EOF
```

带 `spans:` 的部分是嵌套区间，按缩进表示层级，例如：
`import web.web` → `parse web.web` → `import std` → `std_adapters` →
`parse std.adapter`。缩进不参与计时。

`tools/startup_profile.py` 会多次采样，并给出 wall time 与 `main()` 内部各阶段
的中位数：

```bash
python3 tools/startup_profile.py --bin ./build/ski --runs 12
python3 tools/startup_profile.py --bin ./build/ski --verbose
```

启动基线可用于固定机器的相对回归门禁（共享 CI runner 不应据此断言绝对耗时）：

```bash
python3 tools/startup_profile.py --bin ./build/ski --runs 12 \
  --write-baseline /tmp/startup-baseline.json
python3 tools/startup_profile.py --bin ./build/ski --runs 12 \
  --baseline /tmp/startup-baseline.json
```

默认允许 wall / main / imports 等指标相对基线增长 50%，并额外给予 2 ms 的
噪声下限（`--max-regression` / `--floor-ms` 可调）。`--json` 可输出完整机器可读结果。

列的含义：

- `wall`：从创建进程到退出的总时间
- `main`：`[startup]` 覆盖的 `main()` 内部时间
- `config`：`runtime_config`
- `imports`：顶层 `import ...` span 的总和
- `std_ns`：`build_namespace()`（创建 `std` 命名空间）
- `eval_rest`：`parse_eval` 中不属于顶层 import 的剩余部分

在 Windows 的 RelWithDebInfo 构建上，空脚本 `wall ≈ 10 ms`，其中 `main`
只占约 `0.4 ms`。其余来自进程创建、OS loader、CRT 和动态库初始化。因此：

- `std` 命名空间的 eager 构建本身约 `0.1 ms`，不是启动瓶颈；
- 默认 `std` 绑定的 `main()` 成本约 `0.9 ms`，主要花在容器 adapter 的解析与执行；显式 `import std;` 是幂等的，不会重复构建；
- `lib/std/*.ski` 已经是按需加载，导入单个内嵌包约 `1.2–1.6 ms`，主要成本是
  解析对应源码；
- 内嵌包由编译器内置并随解释器一起测试，启动时不再跑类型检查；
  需要重新检查它们时设置 `SKI_TYPECHECK_EMBEDDED=1`
  （`tests/cases/typecheck.py` 用它做回归）；检查边界与模式矩阵见
  [typecheck-modes.md](typecheck-modes.md)；
- 源码直接从内存扫描，不再为内嵌包或已读入的脚本创建 `tmpfile()`；
  内存输入按行视图读取，不再复制到 `input_line`；
- AST 节点由 size-class arena 分配；`SKI_AST_ARENA=0` 可回退到逐节点
  `malloc`（用于排查分配相关问题）；
- 想缩短短脚本启动时间，应优先看进程/动态库初始化和解析器，而不是把
  `std.*` 改成懒加载。

Windows（MSYS2 / MinGW）下，构建 `ski` 后会自动把运行时依赖 DLL
（`libstdc++-6.dll`、`libgcc_s_seh-1.dll`、`libwinpthread-1.dll`、OpenSSL、libuv、
PCRE2 等）复制到可执行文件所在目录；System32 / SysWOW64 / WinSxS 中的系统 DLL
不会复制。这样 build 目录可以直接运行或打包，不依赖 MSYS2 的 `PATH`。该行为由
`SKI_COPY_RUNTIME_DLLS`（Windows 上默认 `ON`）控制：

```bash
cmake -S . -B build -DSKI_COPY_RUNTIME_DLLS=OFF
```

实现见 `tools/copy_windows_dlls.cmake`；无法解析的第三方 DLL 只警告，不中断构建。

只构建 VM 后端（不支持 `--no-vm`）：

```bash
cmake -S . -B build-vm-only -G Ninja -DSKI_VM_ONLY=ON
cmake --build build-vm-only
```

`f32` / `f64`、`f16` / `bf16`、`complex64` / `complex128` 连续路径和 Jacobi SVD / eigh 列内核默认启用 AVX2 运行时检测（AArch64 使用 NEON）；所有公共 SIMD wrapper 内部检查运行时可用性，失败时回退标量。FMA 仅用于确实使用 FMA 的 kernel：`f16` / `bf16` / complex matmul；`f16` 的转换类操作只需要 F16C，`bf16` 的逐元素、scale 与归约只需要 AVX2。可关闭全部 SIMD kernel，只保留标量实现：

```bash
cmake -S . -B build -DSKI_SIMD=OFF
```

测试时可用 `SKI_SIMD_LEVEL=scalar` 或 `SKI_SIMD_LEVEL=avx2` 强制选择；
`avx2` 在没有 AVX2 的 CPU 上回退标量。非连续 tensor 始终走标量路径。
complex 连续 kernel 覆盖逐元素算术、scale、conj、分量布局和 matmul；
Jacobi SVD / eigh 的连续 `f64` 列点积与列旋转使用 AVX2 / NEON kernel；
complex `exp` / `log` / `sqrt` / `pow` 及无法 SIMD 化的分解控制流仍使用标量实现。
低精度整数 `i8` / `u8` 的 SIMD 覆盖为 matmul、逐元素 add/sub/mul（含溢出
检测）、整数 `scale` / `neg`（含 i64 溢出检测）、`quantize_symmetric` /
`quantize_symmetric_axis` / `dequantize_symmetric`、`matmul_i8_scaled` 与
`conv2d_i8_scaled`（含 depthwise 直算）的融合 scale/bias 输出与无符号归约；
`i16` / `i32` / `i64` matmul 保持标量实现。

`std.net` 使用 libuv 作为同步网络后端，因此构建需要 libuv 开发文件；task / generator 使用 Boost.Context；`std.regex` 使用 PCRE2 8-bit。例如 Debian/Ubuntu：

```bash
sudo apt install libuv1-dev libboost-context-dev libpcre2-dev
```

HTTP/1.1 解析器使用 vendored `llhttp`（`third_party/llhttp`），Unicode 归一化使用 vendored `utf8proc`（`third_party/utf8proc`），密码哈希使用 vendored `libargon2`（`third_party/argon2`），都不需要额外的系统包。

`std.db` 的 SQLite 驱动使用系统 SQLite 3（`SKI_ENABLE_SQLITE=ON`，默认），PostgreSQL 驱动使用 libpq（`SKI_ENABLE_POSTGRES=ON`，默认），MySQL / MariaDB 驱动使用 MariaDB Connector/C 或 libmysqlclient（`SKI_ENABLE_MYSQL=ON`，默认）。找不到某个驱动的头文件或库时只禁用该驱动；PostgreSQL 还会执行一次链接测试，库存在但与当前工具链不兼容（例如 MinGW 找到 MSVC 构建的 `libpq.a`）时同样禁用；全部不可用时 `std.db` 整体禁用。Debian/Ubuntu 可安装 `libsqlite3-dev libpq-dev libmariadb-dev`。

TLS 在 `app` / `full` profile 下默认启用（`embed` 默认关闭），启用时需要 OpenSSL 开发文件：

```bash
sudo apt install libssl-dev
```

`app` / `full` 的 HTTPS client/server、`std.tls` 依赖 TLS/OpenSSL；没有 OpenSSL 时需显式使用 `-DSKI_ENABLE_TLS=OFF`，此时 `std.tls` 和 `https://` 不可用。

`std.ffi` 是可选模块，需要 libffi >= 3.3（用于布局校验）；找不到 libffi 时会自动禁用。可以显式关闭：

```bash
cmake -S . -B build -G Ninja -DSKI_ENABLE_FFI=OFF
```

用于验证 native module / plugin ABI 的 MySQL 示例插件是可选的独立目标，默认不构建。需要 MySQL/MariaDB 客户端头文件与库：

```bash
cmake -S . -B build -G Ninja -DSKI_BUILD_MYSQL_PLUGIN=ON
cmake --build build
ctest --test-dir build -R mysql_plugin_test --output-on-failure
```

找不到客户端开发文件时该目标自动跳过。测试覆盖 ABI、源码 native module 构建、
ABI v2 异步查询和 ABI v3 `new_string_len` 安全文本传输；构建、脚本封装和
环境变量见 [`examples/mysql/README.md`](../examples/mysql/README.md)。

tensor 插件 ABI 提供一个可选的 OpenBLAS 测试插件（`backends/openblas/`），
默认不构建。需要 OpenBLAS 开发文件和 `cblas.h`：

```bash
cmake -S . -B build -G Ninja -DSKI_BUILD_OPENBLAS_PLUGIN=ON
cmake --build build
```

构建出的 `ski_openblas_plugin` 会被 tensor 测试自动发现；它注册
`openblas.matmul` / `openblas.matmul_f32`，用于验证真实 BLAS 通过
`ski_tensor_plugin` 的调用路径。OpenBLAS 未安装时不要启用该选项；
Windows 下需要与当前 MSYS2 工具链前缀一致的 OpenBLAS（例如 UCRT64 构建使用
UCRT64 包）。

CUDA 后端不进入主构建，位于独立子项目 `backends/cuda/`，使用 MSVC + CUDA
Toolkit 单独构建；CPU 构建不要求 CUDA 或 MSVC。构建命令、通用
`ski_device_backend` ABI 与动态加载边界见 [`backends.md`](backends.md) 和
[`../backends/cuda/README.md`](../backends/cuda/README.md)。

Windows 还可选 `-DSKI_STATIC_CORE_DEPS=ON`：把必需的第三方库（libuv、PCRE2、
zlib、Boost.Context）静态链接进 `ski` / `ski_bytecode_runtime` / `ski_engine`；可选库
（OpenSSL、nghttp2、libffi、SQLite、Brotli 等）仍动态链接，其余 DLL 由构建后
的复制步骤放到可执行文件旁。

插件与主程序同版本发布，作为可选组件安装。脚本可用短名加载：

```ski
std.tensor.plugin_load("openblas");
```

查找顺序为 `SKI_TENSOR_PLUGIN_PATH`、`<exe目录>/plugins`、
`<exe目录>/../lib/ski/plugins`，文件名为
`libski_tensor_<name>.<ext>` 或 `ski_tensor_<name>.<ext>`。也可以继续传完整路径。

`std.net` 提供同步 API 和 task 形式的异步 API；libuv 只在内部驱动 socket、DNS 和 `std.task`，不向脚本暴露事件循环对象。

运行测试：

```bash
ctest --test-dir build --output-on-failure
```

PostgreSQL 集成测试默认跳过；设置 `SKI_TEST_POSTGRES_DSN` 后会执行：

```bash
SKI_TEST_POSTGRES_DSN=postgresql://user:password@127.0.0.1:5432/ski_test \
  ctest --test-dir build -R ski_tests --output-on-failure
```

MySQL / MariaDB 集成测试同理，设置 `SKI_TEST_MYSQL_DSN`：

```bash
SKI_TEST_MYSQL_DSN=mysql://user:password@127.0.0.1:3306/ski_test \
  ctest --test-dir build -R ski_tests --output-on-failure
```

Redis / Valkey `std.cache` 集成测试通过 `SKI_TEST_REDIS_DSN` 显式启用：

```bash
SKI_TEST_REDIS_DSN=redis://127.0.0.1:6379 \
  ctest --test-dir build -R ski_tests --output-on-failure
```

`.github/workflows/ci.yml` 的 Linux job 会自动启动 PostgreSQL、MySQL 和
Valkey 服务，并设置上述 DSN 跑完整 `ctest`。

### native-AOT strict 语料扫描

`tools/native_strict_scan.py` 会把 `tests/ski/*.ski` 逐个构建为原生镜像并运行，
检查 lowering 静态 skip、运行期 VM 回退、构建/运行失败以及外部环境跳过：

```bash
# 本地缺少 Redis / MySQL / PostgreSQL 等外部服务时，允许环境依赖脚本显式跳过；
# 静态 skip 和运行期回退仍然会失败。
python3 tools/native_strict_scan.py --bin build/ski --serial \
  --allow-env-skip --out build/native_strict_scan.json

# 配置全部外部环境后，以严格模式要求所有脚本实际执行（任何 skipped_env 都失败）。
SKI_TEST_REDIS_DSN=redis://127.0.0.1:6379 \
SKI_TEST_POSTGRES_DSN=postgresql://user:password@127.0.0.1:5432/ski_test \
SKI_TEST_MYSQL_DSN=mysql://user:password@127.0.0.1:3306/ski_test \
SKI_TEST_TENSOR_PLUGIN=build/libski_tensor_plugin.so \
SKI_TEST_OPENBLAS_PLUGIN=build/libski_openblas_plugin.so \
  python3 tools/native_strict_scan.py --bin build/ski --serial \
  --out build/native_strict_scan.json
```

`native_strict_scan_test` 在 CTest 中注册（需要本机有 `clang`、`opt`、`llc`），
并自动传入已构建的 tensor / OpenBLAS 插件路径。默认本机构建允许
环境依赖脚本跳过；配置 `-DSKI_NATIVE_STRICT_SCAN_REQUIRE_ENV=ON` 后要求完整
执行。CI Linux job 会启用 OpenBLAS 插件（`-DSKI_BUILD_OPENBLAS_PLUGIN=ON`）
并设置该严格开关，因此完整 73 个脚本都在门禁内。

日常开发使用快速回归循环（增量构建 + core 标签，不跑基准和 sanitizer）：

```bash
tools/check_fast.sh                 # 约 30s
tools/check_fast.sh --vm-only       # 约 15s，VM 改动
tools/check_fast.sh --ast-only      # 约 15s，AST 改动
tools/check_fast.sh --bench         # 额外跑基准
tools/check_fast.sh --docs          # docs / data 检查
tools/check_fast.sh --coverage      # opcode 覆盖
tools/check_fast.sh --fallback      # VM fallback 回归
```

提交前再跑完整矩阵即可。opcode 覆盖检查：

```bash
python3 tools/check_opcode_coverage.py --bin ./build/ski --check
python3 tools/check_vm_fallback.py --bin ./build/ski --check
```

ASan/UBSan 构建：

```bash
cmake -S . -B build-asan -G Ninja -DSKI_SANITIZE=ON
cmake --build build-asan
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 \
  SKI_TEST_TIMEOUT=120 \
  ctest --test-dir build-asan --output-on-failure -j 6 -E container_bench
```

sanitize 构建会把 Python 套件按模块分成 ASan/UBSan 分片和 LSan 分片；
`-j 6`（或接近 CPU 核数）可让 AST/VM/LSan 三组并行，避免整份套件串行跑三遍。
只需要 leak 检查时可以单独运行 `-R ski_vm_lsan_tests_shard`。

Windows（MSYS2/MinGW）的 GCC 不提供 `libasan`，`SKI_SANITIZE` 无法链接；
`tools/check_all.sh` 会自动探测并跳过 ASan 阶段。Windows 可执行文件预留
16 MiB 主线程栈，让解释器的递归深度限制先于系统栈溢出触发。

`SKI_TEST_TIMEOUT` 只影响测试子进程的超时，默认 5 秒；sanitizer 构建需要放宽。
task / generator 的 fiber 栈默认 1 MiB，带 guard page，栈按线程复用
（最多缓存 32 个）；可用 `SKI_FIBER_STACK_KB` 调整大小，sanitizer 构建建议
8192。`SKI_FIBER_STACK_POOL=0` 可关闭栈池，`SKI_FIBER_STACK_STATS=1`
会在 shutdown 时输出 `fiber stack pool: allocated=... reused=... pooled=...`。
栈即将耗尽时会在挂起点报 `fiber_stack` 错误；越过 guard page 会立即崩溃。
AST 参考后端的调用深度可用 `SKI_MAX_CALL_DEPTH` 调整（sanitizer 测试使用 128）。

TSan 构建（不能与 `SKI_SANITIZE` 同时启用）：

```bash
cmake -S . -B build-tsan -G Ninja -DSKI_TSAN=ON
cmake --build build-tsan
TSAN_OPTIONS=halt_on_error=1 ctest --test-dir build-tsan \
  -R 'thread_tsan|net_tsan' --output-on-failure
```

基准测试可加 `--rss` 同时采集各后端峰值 RSS，例如：

```bash
python3 tools/bench_backends.py --backends vm,jit,aot,c --c-reference \
  --repeats 3 --rss --check
```

`bench_backends.py` 同时记录 AOT 镜像构建时间与镜像字节数；固定机器上可先生成
本地基线，再用相对阈值门禁（默认允许时间 / RSS / 镜像大小增长 25%）：

```bash
python3 tools/bench_backends.py --backends vm,jit,aot,c --c-reference \
  --repeats 3 --rss --write-baseline /tmp/backends-baseline.json
python3 tools/bench_backends.py --backends vm,jit,aot,c --c-reference \
  --repeats 3 --baseline /tmp/backends-baseline.json --check
```

`--baseline` 隐含采集 RSS（当基线含 RSS 指标时）；基线按平台 / 架构记录，换机器
或升级工具链后应重新采集，不要在共享 CI runner 上用绝对基线失败作为性能断言。

编译器前端 / 运行时混合类基准使用 `--suite compiler`，聚焦微基准使用 `--suite micro`：

```bash
python3 tools/bench_backends.py --bin ./build/ski --suite compiler \
  --backends vm,jit,aot --repeats 3 --rss --check
python3 tools/bench_backends.py --bin ./build/ski --suite micro \
  --backends vm,jit,aot --repeats 3 --rss --check
```

当前仓库记录的本机参考基线位于 `benchmarks/bench_compiler_baseline.json`、
`benchmarks/bench_micro_baseline.json` 与 `benchmarks/bench_native_ipc_baseline.json`；
换机器后应使用 `--write-baseline` 重新采集。

Native IPC entry 大小 / worker 调用延迟 / RSS 基线：

```bash
python3 tools/bench_native_ipc.py --bin ./build/ski --samples 3 --iterations 30 \
  --write-baseline /tmp/native-ipc-baseline.json
python3 tools/bench_native_ipc.py --bin ./build/ski --samples 3 --iterations 30 \
  --baseline /tmp/native-ipc-baseline.json --check
```

统一的本地/CI 检查脚本覆盖 Debug、Release、ASan+UBSan、LSan、VM-only、
runtime-only 链接以及 docs / boundary / diff 检查：

```bash
tools/check_all.sh --clean
tools/check_all.sh --glibcxx-debug   # 额外运行 -D_GLIBCXX_DEBUG
```

容器基准与增长回归（不做绝对耗时断言，只检查 n 翻倍时是否出现超线性增长）：

```bash
python3 tools/bench_containers.py --bin ./build/ski --check
```

`--json` 输出 JSON，`--repeat` 控制每个规模的采样次数；该工具也注册为 CTest 的 `container_bench_test`。

运行时、解释器与 builtins 的分层边界见 [architecture.md](architecture.md)。

## 构建档位

`SKI_PROFILE` 选择能力预设，默认 `full`：

```bash
cmake -S . -B build -DSKI_PROFILE=embed   # 最小嵌入运行时
cmake -S . -B build -DSKI_PROFILE=app     # 应用运行时（SQLite 存储后端 + OpenSSL/TLS/HTTPS）
cmake -S . -B build -DSKI_PROFILE=full    # 全部能力（默认）
```

- 每个 `SKI_ENABLE_*` 都可以单独覆盖预设，例如
  `-DSKI_PROFILE=app -DSKI_ENABLE_TENSOR=ON`；
- 不满足依赖的组合在配置阶段直接报错（如 `SKI_ENABLE_TLS` 需要
  `SKI_ENABLE_NET`）；
- 档位只改变可用能力，不改变语言语义；详细矩阵见
  [embedded-minimal-plan.md](embedded-minimal-plan.md)。

## 打包与发布

CMake 同时生成安装规则和 CPack 配置；版本号用 `-DSKI_VERSION=<version>`
指定，包名统一为 `ski-<version>-<os>-<arch>`，生成在 build 目录：

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DSKI_VERSION=0.1.0
cmake --build build --target ski
cpack --config build/CPackConfig.cmake -G TGZ
```

- Windows：release 固定使用 MSYS2 UCRT64 GCC 构建 x86_64 包；主产物为 NSIS 安装包
  （`ski-<version>-windows-x86_64-setup.exe`，需要 `makensis`），使用 `cmake/NSIS.template.in`
  per-user 模板安装到 `%LOCALAPPDATA%\ski-lang\Ski`，默认加入当前用户 PATH 并提供可选
  开始菜单/桌面快捷方式；辅助产物为 `ZIP` 便携包；两者都包含运行时 DLL、`LICENSE`、
  `README.md` 和 `THIRD_PARTY_NOTICES.md`；CLANG64 不是 release 工具链；
- Linux：`TGZ` 压缩包 + `tools/install.sh` 用户级安装，安装到
  `$HOME/.ski`，包内 `lib/ski` 自带非系统运行时库并使用 `$ORIGIN` RPATH；
  本地也可生成 `DEB` / `RPM`（需要 `dpkg-deb` / `rpmbuild`）；
- macOS：`TGZ` 压缩包 + `tools/install.sh` 用户级安装，包内 `lib/ski` 自带
  Homebrew 依赖并改写为 `@rpath`；只发布 Apple Silicon `arm64` 包，Intel Mac
  用户从源码构建；后续可再增加签名 / 公证的 PKG。
- 发布包还包含嵌入式引擎共享库与公开头文件（`lib/libski_engine.*`、
  `include/ski/ski_engine.h`，Windows 为 `bin/libski_engine.dll` 与导入库），
  以及其所需的本机依赖；宿主可直接链接发布包内的嵌入式引擎。

嵌入式镜像 / standalone / SDK 的交付约定（详见
[`embed-aot-plan.md`](embed-aot-plan.md) 与 [`embed-aot-spec.md`](embed-aot-spec.md)；
E1–E7 已实现）：

- `ski embed build` 生成的 `.skie` 是 bytecode-only 单文件镜像，不包含 runtime，
  不添加平台字符串；
- `ski embed pack` 生成自包含共享库（Linux `.so`、macOS `.dylib`、Windows `.dll`），
  `bytecode` / `native` 均可；`native` 共享库与 standalone 可执行文件名称自动插入
  `-<os>-<arch>`，已有后缀时不重复；需要多文件交付时统一生成
  `<name>-<os>-<arch>/` 目录（根目录最终库 + `ski/` 第三方依赖 +
  `share/ski/embed-manifest.json`），无第三方动态依赖时交付单文件；
- `ski embed sdk`（或 `ski embed pack --layout=sdk`）始终生成宿主开发 SDK
  目录，包含 `include/ski/ski_engine.h`、最终共享库、第三方依赖、
  Windows 导入库、CMake package config、pkg-config、manifest 与 LICENSE；
  目录可整体移动，宿主通过 `find_package(<name> CONFIG)` + `<name>::<name>`
  或 `pkg-config <name>` 编译运行；
- 不向宿主公开静态 runtime 库；`.a` / `.lib` 仅作为 CLI / 发布流程私有中间产物，
  不进入 SDK，也不要求宿主编译器与 Ski runtime 的 C++ ABI 匹配；
- Windows 嵌入式运行时自身静态链接 MinGW compiler runtime 与启用的第三方库，
  最终 `.dll` 只依赖 Windows 系统 DLL / UCRT，不携带 MinGW/第三方业务 DLL；
  CMake 在 Windows 默认启用 `SKI_STATIC_RUNTIME_DEPS=ON`，使用静态第三方归档，
  `ski_engine` 共享库以 `-static` 链接 compiler runtime；宿主构建脚本仍可通过
  `-DSKI_STATIC_RUNTIME_DEPS=OFF` 仅用于本地调试（发布 / SDK 不允许关闭）。

嵌入式体积与冷启动基线可用工具记录（生成 bytecode / native SDK 宿主并验证
native 不创建临时 provider 文件）：

```bash
python3 tools/bench_embed.py --bin ./build/ski --cc cc --repeats 5
```

推送 `v*` tag 会触发 `.github/workflows/release.yml`：在 Linux x86_64、
macOS ARM64、Windows x86_64 上构建包并 smoke test Linux/macOS 压缩包与
Windows ZIP（检查 NSIS 安装包生成），汇总 `install.sh`、生成
`SHA256SUMS` 并上传到 GitHub Release。完整发布矩阵、签名现状和本地打包说明见
[releasing.md](releasing.md)。

`ski --version` 输出版本、平台/架构和 JIT 编译状态，便于发布包 smoke test
和问题定位。

Windows / MinGW（64 位 MinGW-w64 GCC）：

```bat
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
build\ski.exe
```

Windows 构建需要 MSYS2 中的 MinGW-w64 GCC、CMake、Bison、Flex、libuv、PCRE2 和 Boost.Context。平台相关代码集中在 `platform_win.cpp`：

- 设置控制台输入输出代码页为 UTF-8；
- 命令行参数通过 `GetCommandLineW` / `CommandLineToArgvW` 转换为 UTF-8，脚本路径和 `-I` / `--package-path` 支持中文路径；
- `SKI_PACKAGE_PATH`、`SKI_HISTORY`、`USERPROFILE` 等环境变量按 UTF-16 读取后转换为 UTF-8；
- 管道输入使用二进制模式，避免 CRLF / `0x1A` 转换；
- 使用 `SetConsoleCtrlHandler` 实现 Ctrl-C。

当前只面向 MinGW-w64/GCC，不包含 MSVC 专用适配；Windows x64 的发布与 CI 门槛只覆盖 MinGW-w64/GCC 构建。

脚本文件默认按 UTF-8 读取；UTF-8 / UTF-16LE / UTF-16BE / UTF-32LE / UTF-32BE 的 BOM 会被自动识别并转成 UTF-8。没有 BOM 的其它编码可以用 `--encoding NAME` 显式指定，例如 `--encoding gbk`。显式编码与 BOM 冲突时会直接报错。如果控制台无法切换到 UTF-8，中文下标、格式化和输出可能无法正常工作，需要在输入输出边界额外做代码页转换。

源码在转码后必须是合法 UTF-8，非法 UTF-8 字节会报词法错误。标识符首字符支持 Unicode `XID_Start`（以及 `_`），后续字符支持 `XID_Continue`、`_` 和 ASCII 数字，例如 `let 变量 = 1;`、`let café = 2;`、`let foo变量 = 3;`。当前使用 Unicode 16.0.0 的 XID 数据。关键字和内置函数名仍只识别 ASCII；标识符不支持 `\u` 转义，非 ASCII 标识符按 NFC 归一化（不做 NFKC），规范等价写法视为同一标识符；字符串可以通过 `std.unicode.normalize` 显式归一化。函数形参、变长参数名、结构体字段、类型名、label、包名和 import 路径组件使用相同的 NFC 规则。

