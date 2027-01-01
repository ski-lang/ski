# Ski 语言

[English](README.en.md) | 中文

**Ski 语言（The Ski Programming Language）** 是一门面向 **Web 后端、科学计算与 AI 训练/推理** 的函数式渐进类型语言：默认值语义（COW）、原生向量/矩阵 `tensor`、原生 UTF-8 字符串、GC 托管的显式 `ref`，以及有栈 fiber 并发；同时提供可扩展模块与包、C / FFI 插件、嵌入 C API，以及 `.skim` 应用镜像（含可选 LLVM 原生 AOT）与 `.skie` 嵌入式字节码交付。

> `.ski` 是唯一脚本扩展名，`module.ski` 是唯一 module 清单；`.skim` 是通用应用镜像（默认是跨平台可移植的字节码镜像，`--level=native` 可生成嵌入本机原生代码的 native 镜像）；`.skie` 是 bytecode-only 嵌入式字节码镜像（独立 `SKIEMB` 格式，不含 runtime、平台后缀或源码），可配合 `ski embed` 生成独立共享库、SDK 或追加到预编译 runtime。
> **设计白皮书：** [`docs/whitepaper.md`](docs/whitepaper.md)

**快速导航：** [核心特性](#核心特性) · [快速开始](#快速开始) · [类型与值语义](#类型与值语义) · [原生-utf-8-字符串与-unicode](#原生-utf-8-字符串与-unicode) · [向量化-tensor](#向量化-tensor) · [有栈-fiber-并发](#有栈-fiber-并发) · [包与扩展](#包模块与扩展) · [aot-与应用镜像](#aot-编译与-skim-应用镜像) · [嵌入式交付](#嵌入式运行时与-skie-字节码交付) · [未来计划](#未来计划) · [文档](#文档)

## 核心特性

| 能力 | 你会得到什么 |
| --- | --- |
| **函数式核心与渐进类型** | 函数是一等值：闭包、高阶函数、函数类型、装饰器、`\|>` 管道、代数数据类型（`struct` / `enum`）与模式匹配、惰性 generator；渐进类型支持标注、union / intersection、收窄、泛型约束、结构式 `proto` 协议与调用点泛型实例化 |
| **COW 值语义与 GC 托管 `ref`** | 容器与 tensor 默认写时复制值语义（读取共享、写入分离）；共享可变对象需显式 `ref T` / `weak T`，引用计数 + 环回收器管理，不是移动式 tracing GC |
| **原生 UTF-8 与 Unicode** | `string` 是原生不可变 UTF-8 文本值（按码点索引/计数），`bytes` 是原始二进制；标识符 NFC quick-check、Unicode 16.0.0，显式 NFC / NFD / NFKC / NFKD、casefold 与编码转换 |
| **原生向量/矩阵 Tensor** | 内建 `tensor` 值类型：多 dtype / shape / stride / 视图 / 逐元素 / 归约 / 线性代数；AVX2 / NEON SIMD、可选 OpenBLAS 插件、设备后端接口与未来 GPU/device 演进 |
| **有栈 Fiber 并发** | 有栈 fiber 调度：普通函数可在任意调用深度挂起，无需 async 着色/状态机改写；task / `launch` / `std.task.scope`、generator fiber、Channel、线程 / worker / process 与 `Shared` / `Locked` |
| **Web 后端与数据存储** | `std.net` / `std.http` / `std.http2` / `std.tls` / `std.websocket` / `std.server`（fiber / threads / processes 模型与 SIGTERM drain）；`std.db` / `std.kv`（内建 SQLite）与 `std.cache` |
| **AI 训练/推理原语** | `std.tensor` 多 dtype、`std.linalg`、`std.nn` forward、`std.grad` 反向模式自动微分、`std.train` 数据/批组合；GPU/device 与完整训练生态按插件/库层演进 |
| **可扩展模块与包** | `module.ski` 模块、值语义包、第三方 `ski.mod` / `ski.sum` 依赖管理、`std.ffi`、tensor 扩展 op 插件与 device backend C ABI |
| **AOT 与 `.skim` 应用镜像** | `ski image build / inspect / verify / run` 生成默认平台无关字节码 `.skim`；`--level=native` 使用 LLVM 工具链把镜像内全部 BytecodeIr 编译为原生 provider，覆盖编译器生成的全部字节码路径，不静默回退 VM；非法或损坏的字节码在构建期报错；`ski image pack --level=bytecode|native` 打包可执行入口 |
| **嵌入式运行时与 `.skie`** | `ski embed build / inspect / pack / sdk / append`：生成 bytecode-only `.skie`、bytecode/native 单文件共享库、自包含 SDK，或无 LLVM/无链接器地把 `.skie`/`.skim` payload 追加到预编译 runtime；提供 `ski_engine` C API 与 `embed`/`app` 预编译字节码 runtime |
| **完整工具链** | REPL、lint、formatter、`ski lex --format=json`、LSP、`ski test`、`ski image`、`ski embed`、Vim / VS Code 支持、CPack / NSIS / shell 安装包与多平台 CI |

## 快速开始

### 预编译安装

Windows 运行 release 中的 `ski-<version>-windows-x86_64-setup.exe`（安装到当前用户目录 `%LOCALAPPDATA%\ski-lang\Ski`，默认加入当前用户 PATH，可选创建开始菜单/桌面快捷方式，并提供卸载入口），绿色版使用 `.zip`。

Linux / macOS 使用一条命令安装，无需 root，默认前缀为 `$HOME/.ski`（版本目录 `$HOME/.ski/versions/<version>`，入口 `$HOME/.ski/bin/ski`）：

```bash
curl -fsSL https://github.com/ski-lang/ski/releases/latest/download/install.sh | sh

# 可选：指定版本 / 安装前缀 / 不修改 shell 配置
curl -fsSL https://github.com/ski-lang/ski/releases/latest/download/install.sh \
  | sh -s -- --version 0.2.1 --prefix "$HOME/.ski" --no-modify-path

# 卸载（也可以重新运行安装脚本并传 --uninstall，它会调用 $HOME/.ski/uninstall.sh）
"$HOME/.ski/uninstall.sh"
```

预编译发布矩阵：Linux x86_64、macOS arm64、Windows x86_64；其他 64 位平台请从源码构建。

### 源码构建

依赖：CMake 3.24+（关闭 JIT 时最低 3.10）、Flex、Bison、C++20 编译器、libuv、Boost.Context、PCRE2。可选依赖见 [`docs/building.md`](docs/building.md)。

```bash
cmake -S . -B build
cmake --build build
./build/ski
```

Windows / MinGW 示例：

```bat
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
build\ski.exe
```

平台范围：仅 64 位 CPU（x86-64 / ARM64）；x86-32 与 arm32 不支持。

### 运行与测试

```bash
./build/ski                      # REPL
./build/ski script.ski           # 执行脚本
./build/ski -                    # 从 stdin 读取
./build/ski lint script.ski      # 静态检查
./build/ski fmt --check script.ski
./build/ski lsp --stdio          # 编辑器语言服务器
ctest --test-dir build --output-on-failure
```

执行后端：

- 默认运行在字节码 VM 上（`--vm` / `SKI_VM=1`），`--no-vm` / `SKI_VM=0` 回退 AST 参考解释器；
- 受支持的 64 位平台默认构建 JIT，运行时默认启用；`SKI_JIT=0` 关闭 JIT，`SKI_JIT_THRESHOLD` 控制首次编译阈值；
- AST、VM、JIT 共用同一套语言语义与测试。

## 类型与值语义

Ski 是一门**函数式优先**的渐进类型语言：函数是一等值，数据结构以 `struct` / `enum` 代数数据类型与模式匹配为核心；同时数据默认是**值语义**，复制不会让两个名字隐式共享可变容器，需要共享时显式使用 `ref T`。

```ski
import std;

struct Point {
  x: int;
  y: int;

  func area(self) {
    return self.x * self.y;
  }
}

let p: Point = Point { x: 3, y: 4 };
println(str(p.area()));

let xs: list<int> = [1, 2, 3];
let copy = xs;              // 值语义 / COW：读取共享，写入分离

func twice(f, x) {
  return f(f(x));
}
let inc = func(x) { return x + 1; };
twice(inc, 1);              // 3：函数是一等值，可组合高阶函数/闭包
```

- **函数式核心**：函数类型、闭包、高阶函数、匿名 lambda/rest 参数、装饰器、`|>` 管道、`std.fn.compose/pipe`；`struct` / `enum`（含载荷变体）与 `match` 模式匹配；generator 基于 fiber，既是惰性序列也是可发送值的协程；同时保留受控的命令式赋值、循环、I/O 与 `ref` 共享可变状态。
- **标量极简**：通用数值标量只有 64 位有符号 `int` 与 IEEE 754 `double` `float`（8 字节成本换来统一语义与更低心智负担）；`byte` 是 `0..255` 语义专用类型，`char` 是 Unicode 标量值；多种紧凑 dtype 与**原生向量/矩阵运算**由原生内建的 `tensor` 类型统一承载，而非外部库对象。
- **容器与值语义**：`string` / `bytes`、`list` / `dict` / `set` / `deque` / `heap` / `struct` / `enum` / `tensor`；容器与 tensor 使用写时复制（COW）：读取共享底层存储，写入时分离，避免隐藏别名。
- **渐进类型与结构协议**：不写类型也能运行；支持 `list<T>`、`dict<K, V>`、`task<T>`、`generator<T, S>`、`pair`、`tuple`、`union`，以及 `|` / `&`、`is` / `as`、`match` 收窄、泛型约束与默认类型参数、调用点泛型实例化、结构式 `proto` 协议。检查强度可用 `--typecheck=off|loose|warn|strict` 或 `SKI_TYPECHECK`。
- **共享与生命周期（GC 托管 `ref`）**：`ref T` / `weak T` 显式建模共享可变身份与弱观察；`ref` 强引用由引用计数管理，强引用环由环回收器处理，不是移动式 tracing GC；`?.` 可选链、`ref` / `weak` 不能跨线程传递、`std.ref.snapshot()` 与 owner 线程消息协议保护并发边界。
- **对象与协议**：`struct` / `impl` / `proto` / enum 穷尽匹配；`std.ops` 支持用户类型重载算术、比较、位运算、移位与 `++` / `--`；没有类继承体系，结构化协议按签名匹配。
- **语法抽象**：hygienic 用户宏 `name!(...)`、`macro` / `postfix macro`、内置 `try!` / `catch!` / `wait!` / `lock!` 等；`|>` 管道、模式匹配、结构化 `on error` 错误恢复。
- **内存与并发模型**：普通值由引用计数管理，`ref` 强引用环由环回收器清理；线程之间通过 Channel / Message 传 data-only 值快照，显式共享用 `std.thread.Shared`（不可变快照）或 `std.thread.Locked`（带锁共享单元），跨进程用 `std.ipc`。

完整规则见 [SYNTAX.md](SYNTAX.md)、[docs/tutorial.md](docs/tutorial.md) 与 [docs/whitepaper.md](docs/whitepaper.md)。

### 原生 UTF-8 字符串与 Unicode

- `string` 是**原生 UTF-8 文本值**：内部按 UTF-8 存储，不可变；`length()` 与下标按 UTF-8 码点计数，`s[i]` 返回 `char`，支持多字节字符与 emoji；字符串内不能保存任意字节，二进制数据使用 `bytes`（按字节下标并支持原地字节修改）；
- `char` 表示 Unicode 标量值，可用 `int(char)` / `char(int)` 转换；字符串/字符与 `bytes` 之间通过 `std.bytes` / `std.encoding` 的显式转换处理；
- `std.string.as_bytes(s)` 提供只读 `bytes` 视图（共享底层存储、不复制字符数据；无存储字符串回退为只读拷贝），适合词法扫描等只读字节场景；需要修改时使用 `std.bytes.from_string(s)` 得到独立副本；
- **归一化是显式的**：字符串比较、拼接、下标和 `length()` 不会隐式归一化；需要时调用 `std.unicode.normalize(text, form)`（NFC / NFD / NFKC / NFKD）、`is_normalized` 与 `casefold`；
- 使用 vendored `utf8proc`（Unicode 16.0.0），无需系统 ICU；Unicode 标识符使用 NFC quick-check，避免视觉上相同但码位不同的名字混淆；
- 源文件默认 UTF-8；带 BOM 时自动识别 UTF-8 / UTF-16 / UTF-32 并转码，无 BOM 时可用 `--encoding` 指定 GBK / GB18030 等编码；详见 [`docs/unicode.md`](docs/unicode.md) 与 [`docs/encoding.md`](docs/encoding.md)。

## 向量化 Tensor

`tensor` 是语言**原生内建的向量/矩阵值类型**（而非外部库对象），默认 COW 值语义，具有明确 dtype / shape / stride / view 规则：

```ski
import std;
import std.tensor;

let a = std.tensor.from_list([1, 2, 3, 4], std.tensor.DType.I32);
let threshold = std.tensor.full([4], 2, std.tensor.DType.I32);
let mask = std.tensor.gt(a, threshold);
println(str(std.tensor.to_list(std.tensor.masked_select(a, mask)))); // [3, 4]

let m = std.tensor.from_list([[1.0, 2.0], [3.0, 4.0]]);
let y = std.tensor.matmul(std.tensor.add(m, m), m);
```

- **dtype 覆盖**：`f32` / `f64`、`i8` / `i16` / `i32` / `i64`、`u8` / `u16` / `u32`、`f16` / `bf16`、`complex64` / `complex128`；
- **视图与 COW**：`slice` / `transpose` 共享视图，`reshape` / `contiguous` / `astype` 遵循显式布局规则；写入返回新 tensor，不修改输入；
- **通用接口 T0–T5**：裸 raw bytes、比较 / 逻辑 / `u8` mask、数学扩展、索引 / 散射 / 搜索、`pad` / `flip` / `roll` / `tile` / `stack` / `unbind`、storage buffer 与 `ski_tensor_view` C ABI；
- **SIMD**：连续 `f32` / `f64` 的逐元素、比较 / 逻辑 / 分类、`any/all/count_nonzero` 等路径使用 AVX2 / NEON，并复用 `tensor_simd` 线程分块；`SKI_SIMD=OFF` 或 `SKI_SIMD_LEVEL=scalar` 回退标量；
- **线性代数与 AI 原语**：`std.linalg` 提供 Vector / Matrix 与 LU / det / solve / inverse、QR / SVD / Eigh / eig / eigvals、Cholesky / lstsq、least_squares / pseudo_inverse / rank / condition / norms；`std.nn` 与 `examples/llm` 提供 forward-only 推理层与参考运行时；`std.grad` 提供反向模式自动微分，`std.train` 提供数据集/批处理组合；
- **可选加速后端与 GPU 演进**：`std.tensor.set_backend` 支持 dtype 作用域覆盖，OpenBLAS / LAPACK 作为独立 host-op 插件；GPU / device backend 采用统一 C ABI（当前 G0/G0.5 设备查询/选择接口完成，G1+ 按需推进，见 [`docs/gpu-backend-plan.md`](docs/gpu-backend-plan.md)）。未来 GPU 支持通过携带 device 信息的 `tensor` 与厂商中立 device backend 插件接入，CPU 保持默认语义与字节码可移植性。

详见 [docs/stdlib.md](docs/stdlib.md) 的 `std.tensor` / `std.linalg` / `std.nn` 章节与 [`docs/tensor-interface-plan.md`](docs/tensor-interface-plan.md)。

## 有栈 Fiber 并发

Ski 以**有栈（stackful）fiber** 为并发调度单位：每个 fiber 拥有独立调用栈，普通函数可以在任意调用深度挂起/恢复（包括经过高阶函数、回调、装饰器和标准库辅助函数的调用链），**不需要 async 函数着色或状态机改写**；`*_async` 是普通函数并返回同步版本的值类型，在 fiber 内挂起当前 fiber，不阻塞 OS 线程。

```ski
import std;

func work(n) {
  std.task.sleep(10).wait();
  return n * 2;
}

let t = launch work(21);
println(str(t.wait())); // 42

let total = std.task.scope(func() {
  let a = launch work(1);
  let b = launch work(2);
  return a.wait() + b.wait();
});
```

- **无函数着色**：`launch` 启动 task，`std.task.scope` 管理一组子任务（等待、取消和错误传播）；`await` / `std.task.wait!` 等待 task 结果；同步写法与异步挂起共享普通函数语法；每个 fiber 持有独立栈空间，以少量内存换取任意点挂起与组合能力；
- generator 同样基于 fiber，`yield` 可出现在普通调用链中；`std.thread.Channel` 提供有方向端点对、有界 / 无界 / rendezvous lane、`select` 与 `broadcast`；
- 线程池、worker pool、进程入口 `std.entry` / `std.process.run_entry` 与跨进程共享内存 / 锁见 `std.thread`、`std.process`、`std.ipc`；
- `std.server.new` 支持 `fiber` / `threads` / `processes` 模型，HTTP/1、HTTP/2、TLS、WebSocket 与自定义协议 adapter 均基于同一套网络与任务运行时；生产部署支持 SIGTERM drain 优雅关闭；
- `std.task.wait!(t)` 是 `t.wait()` 的宏形式；错误在观察点抛出：`std.task.wait!(t) on error(e) { ... }`。

## 包、模块与扩展

- **模块**：`module.ski` 清单声明公共导出、内部包和深导出；`lib/std/modules.ski` 统一 native / script 模块解析；
- **文件包**：`package bb { ... }` 与文件名一致，`export` 控制可见性；`include` 仅展开声明层，用于共享常量、类型与函数；
- **第三方包**：

  ```bash
  ski mod init
  ski get module/path@version
  ski mod verify
  ski mod tidy
  ```

  `ski.mod` / `ski.sum` 使用 MVS 版本解析、git 缓存、项目/缓存/模块锁与哈希校验；支持 `/vN` 多 major 并存、离线模式与 `SKIMODCACHE`；

- **原生与插件扩展**：
  - `std.ffi`（libffi）：原生模块、回调、manifest 与 bindgen；
  - `ski_tensor_plugin` C ABI：注册 tensor op / host 后端实现，支持 bound op、引用计数卸载与 dtype 作用域 override；
  - `ski_device_backend` C ABI：设备后端可接入统一设备 / storage / stream 语义，不向公开 API 暴露厂商接口；
  - C 嵌入 API：`ski_engine`（`docs/embedding.md`）支持宿主注册函数、任务投递与跨语言值访问。

## AOT 编译与 `.skim` 应用镜像

Ski 的 AOT 交付物分为三种，不要把**镜像包**和**已打包的 standalone 目录**混为一谈：

| 产物 | 形态 | 生成方式 | 执行方式 | 关键区别 |
| --- | --- | --- | --- | --- |
| **`.skim` 应用镜像包** | 单个 `.skim` 镜像文件，**不含可执行 runtime** | `ski image build app.ski -o app.skim`（默认 `--level=bytecode`）；`--level=native` 生成带 native provider 的镜像 | `ski image run app.skim [args...]`，或作为 `ski image pack` 的输入 | 字节码镜像平台无关；native 镜像文件名自动带 `-<os>-<arch>.skim` 平台标记，内嵌构建期生成的原生 provider |
| **字节码版 standalone** | 单个分发目录：`<dir>-<os>-<arch>/<dir>` 可执行文件 + 同目录所需共享库 | `ski image pack app.ski -o app_bytecode --level=bytecode`（`ski pack` 同义） | 直接运行 `./app_bytecode-<os>-<arch>/app_bytecode [args...]` | 内置 VM，受支持的 64 位平台默认启用 JIT（运行时默认开启，可用 `SKI_JIT=0` 关闭） |
| **native 版 standalone** | 单个分发目录：`<dir>-<os>-<arch>/<dir>` 可执行文件 + 同目录所需共享库 | `ski image pack app.ski -o app_native --level=native` | 直接运行 `./app_native-<os>-<arch>/app_native [args...]` | 不链接 VM / JIT / 编译器前端；要求镜像带 native provider 与 native entry；缺少原生实现直接报错；体积最小 |

`.skim` 镜像有两种级别，用户可见参数统一为 `--level=bytecode|native`：

- **`bytecode`（默认）**：平台无关的 `.skim`，内部保存可移植字节码，不含 Ski 原生机器码，不依赖 LLVM；由 VM 执行，受支持的 64 位平台默认启用 JIT；
- **`native`**：在构建期使用 LLVM 工具（`opt`、`llc` 需在 `PATH`）把镜像内全部 BytecodeIr lowering 为原生 provider，并嵌入 `.skim`；当前覆盖编译器生成的全部 119 个字节码 opcode 及调用、索引、inout 写回形态，损坏或非法字节码在构建期直接报错。`ski` 自己加载和重定位可重定位原生对象，不需要系统链接器（如 `ld.lld`）。运行时加载原生代码并通过 native entry 执行，缺少 native entry 或 provider 加载失败时直接报错，不回退 VM。该 provider 是目标平台 / ABI 相关的，因此这种镜像不再是跨平台产物。
- **native 镜像自动平台标记**：`image build --level=native` 会在文件名 `-` `.skim` 之间插入规范平台标记 `<os>-<arch>`：`linux-x86_64`、`linux-arm64`、`windows-x86_64`、`windows-arm64`、`macos-x86_64`、`macos-arm64` 等（BSD 用具体系统名如 `freebsd-x86_64`）。例如 `ski image build app.ski -o app.skim --level=native` 在 Linux x86-64 上生成 `app-linux-x86_64.skim`；若指定文件名已经以当前平台标记结尾，则不重复追加。

```bash
# 1) 生成 .skim 应用镜像包
ski image build app.ski -o app.skim                    # 默认字节码镜像
ski image build app.ski -o app_native.skim --level=native
# 实际生成 app_native-linux-x86_64.skim（按当前 OS / 架构）
ski image inspect app.skim                              # 查看元数据 / 入口 / native provider 大小
ski image verify app.skim                               # 校验镜像完整性与指纹
ski image run app.skim                                  # 用当前 ski 运行时执行镜像包

# 2) 直接生成字节码版 standalone 目录
ski image pack app.ski -o app_bytecode --level=bytecode
# app_bytecode-linux-x86_64/app_bytecode + 同目录共享库
# 也可以打包已有镜像；省略 --level 时按镜像内容自动选择宿主
ski image pack app.skim -o app_bytecode

# 3) 直接生成 native 版 standalone 目录
ski image pack app.ski -o app_native --level=native
# 或从已构建的 native 镜像打包
ski image pack app_native-linux-x86_64.skim -o app_native
```

> 单独复制的 runtime 也可作为显式镜像加载器：`ski_bytecode_runtime --image app.skim [args...]` 或 `ski_native_runtime --image app_native-<os>-<arch>.skim [args...]`；`image pack` 生成的 standalone 已把镜像追加到可执行文件末尾，不需要同目录的 `.skim`。
>
> 命令在源码构建中对应 `./build/ski`，预编译安装后为 `ski`；两个 runtime 与 `ski` 一同编译并安装到同一个 `bin/` 目录，随安装包一起发布。`ski pack` 是 `ski image pack` 的同义写法，命令语义和参数与 `ski image pack` 完全一致。打包 `.ski` 源文件时，`--level=bytecode` 使用 `ski_bytecode_runtime` 并默认采用字节码级别，`--level=native` 自动调用 LLVM 生成 native provider 并选择 `ski_native_runtime`；打包已有 `.skim` 时省略 `--level` 按镜像头自动选择宿主，显式 `--level=native` 要求镜像已带 native provider。`-o <名字>` 会创建 `<名字>-<os>-<arch>/` 目录，把打包后的可执行文件命名为 `<名字>`（Windows 加 `.exe`），并默认把运行时所需的非系统动态库复制到同一目录；复制整个目录即可分发。`image build` 生成的纯 `.skim` 镜像必须保持跨平台，如果依赖声明了 `native` 的模块会直接构建失败；standalone 模式会自动收集这些 native module 及其非系统动态依赖放到可执行文件同目录（`ski-native-modules.txt` 记录校验信息）。未显式指定 `--runtime` 时优先复用当前可执行文件同目录的 runtime，`--runtime <path>` 仍可用于手动指定宿主。

- **已实现**：A0 字节码缓存与 A1 `.skim` 应用镜像（`build` / `inspect` / `verify` / `run` / `pack`）；默认字节码镜像只校验可移植字段，可跨平台生成和运行；
- **native-AOT（A3）**：`--level=native` 已实现，原生 provider 随 `.skim` 嵌入并在运行时加载；native 镜像构建要求全部 BytecodeIr 可 lowering（当前编译器生成的字节码路径已全部覆盖），运行时不静默回退 VM；`SKI_AOT_STRICT=report` 保留给严格语料扫描做诊断，`tools/native_strict_scan.py` 用于全语料扫描；该模式依赖本机 LLVM 工具链，产物绑定目标平台 / ABI，默认构建和字节码镜像不依赖 LLVM；
- **可选组件**：`SKI_PROFILE=embed|app|full` 裁剪构建期能力集合（`full` 在镜像兼容判定上归一化为 `app`；`app` 默认包含 SQLite 与 OpenSSL/TLS，支持 HTTPS；`v0.3.0` 官方以 `app` 口径发布，`full` 作为源码构建的完整能力档，未来数据库/KV 等高依赖特性转为独立插件），`SKI_ENABLE_*` 按依赖启用模块；`ski`、`ski_bytecode_runtime` 与 `ski_native_runtime` 在每次构建中一同编译并随安装包发布（安装布局同在 `bin/`），因此 `ski image pack` 默认能直接复用匹配的 CLI-free runtime；预编译 bytecode runtime `ski_embed_bytecode_runtime-{embed,app}` 也会构建并安装，用于 `ski embed append` 无链接器交付。另支持 `SKI_STANDALONE_MIN_SIZE` / `SKI_LTO` 优化体积（详见 [`docs/building.md`](docs/building.md)）；
- **后续**：继续按需扩展原生 lowering 覆盖与运行性能；A2 JIT 代码缓存仅作为运行时内部优化，不单独设打包级别；从 v0.3.0 起冻结 `.skim` v10 / `.skie` v2 / BytecodeIr ABI 3010 兼容基线，新 runtime 保留旧版本 decoder（详见 [`docs/embed-aot-spec.md`](docs/embed-aot-spec.md)）；扩展 `tensor` 的 GPU/device 支持（设备查询/选择接口已完成，device backend 插件按阶段推进）；不预编译 stdlib；详见 [`docs/aot-plan.md`](docs/aot-plan.md) 与 [`docs/native-frame-plan.md`](docs/native-frame-plan.md)。

## 嵌入式运行时与 `.skie` 字节码交付

`.skie` 与 `ski embed` 面向“预编译 runtime + 应用 payload”的嵌入式交付，不需要宿主环境安装 LLVM 或链接器：

```bash
# 1) bytecode-only 单文件镜像（SKIEMB，v2；不含 runtime / 源码 / 平台后缀）
ski embed build app.ski -o app.skie
ski embed inspect app.skie

# 2) 生成最终交付物
ski embed pack app.skie -o app_bc --level=bytecode   # 单文件 bytecode 共享库（.so/.dll）
ski embed pack app.skie -o app_native --level=native # native-aot 单一共享库
ski embed sdk app.skie -o app_sdk                    # 自包含 SDK（头文件 + 共享库 + CMake/pkg-config）

# 3) 无链接器追加：预编译 runtime + 文件尾部 payload
ski embed append app.skie -o app_runtime --runtime libski_embed_bytecode_runtime-app.so
```

- 预编译 bytecode runtime 按 profile 提供 `embed` / `app` 两档（`v0.3.0` 官方发布 `app` 口径；`full` 作为源码构建的完整能力档，兼容判定归一化为 `app`）；`app` 默认启用 OpenSSL/TLS 以支持 HTTPS；源码构建会生成 `libski_embed_bytecode_runtime-{embed,app}.so|.dll|.dylib` 及对应的私有 native runtime payload。
- 追加容器布局为 `[runtime bytes][payload bytes][u64 payload_size LE][8-byte magic]`：`.skim` 使用 `SKIPKIMG`，`.skie` 使用 `SKIPSKIE`。
- 兼容基线：`.skim` format v10、`.skie` format v2、BytecodeIr ABI 3010；新 runtime 保留旧版本 decoder，header/payload 新字段走 `BCX1` 扩展块；`.skie`/`.skim` 的 `std_fingerprint` 仅作诊断元数据，不再因普通 std 变更拒绝旧镜像。完整规则见 [`docs/embed-aot-spec.md`](docs/embed-aot-spec.md) 与 [`docs/embedding.md`](docs/embedding.md)。
## 标准库与工具链

| 领域 | 主要能力 |
| --- | --- |
| 数据 / 文本 | `std.json`、`std.regex`、`std.crypto`、`std.compress`、`std.encoding`、`std.unicode`、`std.math`、`std.complex`、`std.string.as_bytes` 只读字节视图 |
| 语法 / 前端（实验性） | `std.syntax`（`Source` / `Cursor` / `Span` / `Diagnostic` / `Token` / `Node`）、seed lexer/parser 工具与 `ski lex --format=json` |
| 系统 / 存储 | `std.fs`、`std.process`、`std.ipc`、`std.env`、`std.sys`、`std.time`、`std.random`、`std.config`、`std.kv`、`std.db`、`std.cache` |
| 容器 / 抽象 | `std.list`、`std.dict`、`std.iter`、`std.set`、`std.deque`、`std.heap`、`std.path`、`std.meta`、`std.type`、`std.struct`、`std.result`、`std.error`、`std.ops`、`std.traits` |
| 并发 / 网络 | `std.task`、`std.thread`、`std.worker`、`std.net`、`std.http`、`std.websocket`、`std.server`、`std.tls` |
| 计算 / ML | `std.tensor`、`std.array`、`std.linalg`、`std.matrix`、`std.complex`、`std.nn`、`std.grad`、`std.train` |
| 编辑器 | Vim / Neovim（`editors/vim`）、VS Code（`editors/vscode`），均通过 `ski lsp --stdio` 接入 |

## 未来计划

当前核心主线已完成并进入**维护 + 按需演进**模式；没有固定发布排期。已确认下一阶段方向为 native AOT 性能优化，以及在此基础上推进的前端 / 中端自举（详细触发条件与边界见 [`docs/roadmap.md`](docs/roadmap.md)）。

- **GPU / device backend**：G0/G0.5 设备查询与选择接口已完成；G1 设备分配 / 显式传输 / 同步 → G2 逐元素 kernel → G3 cuBLAS matmul → G4 归约 / NN → G5 attention → G6 fiber / 流协同 → G7 内存池按需推进；
- **Tensor 后续**：T0–T5 通用接口与 T1/T2/T3 SIMD 已完成；T6 异步 / stream 公开接口等待 G1 与 G6 前置，SIMD / 线程扩展以 benchmark / profile 为依据；
- **AOT**：默认字节码镜像与 `native` 级别已落地（`native` 依赖本机 LLVM 工具链，要求镜像内 BytecodeIr 全部可 lowering（编译器生成的字节码路径已全部覆盖），不回退 VM）；后续在现有 A0–A3 边界上继续扩展原生 lowering 覆盖与性能，A2 JIT 代码缓存不单独设级；
- **Native AOT 性能**：作为下一阶段优先方向，先建立编译器类负载与 C / Rust 对照基准，再按 [`backend-optimization-plan.md`](docs/backend-optimization-plan.md) 建立 VM / JIT / AOT 共享的静态标量元数据与语义契约，优化未装箱标量 / 槽位 / 参数 / 返回值、string / bytes 与容器快路径、直接调用 / 内联、分配与引用计数开销；运行时继续由 C++ 实现，不改默认的 `bytecode` / `native` 两级产物；
- **前端 / 中端自举**：在 `ski_native_runtime`、值运行时、GC / fiber、builtins 与镜像 / 对象加载器保持 C++ 的前提下，把 lexer / parser / typechecker / 字节码与 BytecodeIr 构造等前端和中端逐步改用 Ski 实现；先打通「Ski 编译器 → native 镜像 → stage1 自编译 → stage2」闭环，并以 native AOT 性能达标和前端冷启动 / REPL 性能不回退为前置门槛，未达标前直接脚本与 REPL 继续保留 C++ 前端；不重写 runtime；
- **嵌入与宿主**：`.skie`、`ski embed`（build/inspect/pack/sdk/append）、嵌入式 `ski_engine` C API 与字节码兼容基线已完成；E2 `std.eval`、K0–K3 极简嵌入内核仅在明确动态执行 / 裁剪需求时启动；
- **长尾能力**：配置新格式（TOML 写入 / YAML / INI）、旧编码后端、HTTP/2 extended CONNECT、QUIC / HTTP3、server runtime 抽取、私有包生态等按需求触发；
- **明确不做**：完整训练框架 / 模型仓库进入语言核心、公共包生态全面开放、SSR / 模板 / 完整 ORM、移动式 GC、预编译 stdlib、桌面 vendor API 暴露等，见路线图；训练原语（`std.grad` / `std.train`）与 GPU/device 后端保持在库/插件层演进。

## 文档

| 文档 | 内容 |
| --- | --- |
| [docs/whitepaper.md](docs/whitepaper.md) | Ski 语言白皮书：设计动机、四大原生支柱、类型系统与交付架构 |
| [docs/roadmap.md](docs/roadmap.md) | 唯一状态源：当前状态、按需路线、明确不做与已确认决策 |
| [docs/roadmap-history.md](docs/roadmap-history.md) | 历史路线、阶段执行记录、审计与历史 benchmark |
| [docs/release-notes/v0.4.0.md](docs/release-notes/v0.4.0.md) | v0.4.0 发布说明：泛型语法统一为 `<...>`、seed 前端自举与诊断 parity、标量优化、select API |
| [docs/release-notes/v0.3.1.md](docs/release-notes/v0.3.1.md) | v0.3.1 发布说明：修复 `proto` 关键字与 `X-Forwarded-Proto` 回归，新增英文文档 |
| [docs/release-notes/v0.3.0.md](docs/release-notes/v0.3.0.md) | v0.3.0 发布说明：泛型调用点实例化、嵌入式运行时/`.skie`、兼容基线与性能更新 |
| [docs/release-notes/v0.2.1.md](docs/release-notes/v0.2.1.md) | v0.2.1 发布说明：Windows 安装包修复与图标更新 |
| [docs/release-notes/v0.2.0.md](docs/release-notes/v0.2.0.md) | v0.2.0 发布说明：native-AOT、CLI-free runtime 与 Tensor 更新 |
| [docs/tutorial.md](docs/tutorial.md) | 从脚本运行、语言基础到并发、网络和标准库的教程 |
| [SYNTAX.md](SYNTAX.md) | 词法、语法、类型、求值语义与标准库索引 |
| [docs/stdlib.md](docs/stdlib.md) | `std` 各模块 API、参数和行为细节 |
| [docs/building.md](docs/building.md) | 构建选项、依赖、sanitizer / TSan 与平台矩阵 |
| [docs/architecture.md](docs/architecture.md) | 运行时、解释器、builtins 分层与源码边界 |
| [docs/embedding.md](docs/embedding.md) | 宿主嵌入 C API：生命周期、求值、调用、值与错误 |
| [docs/embed-aot-spec.md](docs/embed-aot-spec.md) | `.skie` 镜像格式、`ski embed` CLI/C ABI、追加容器与字节码兼容基线 |
| [docs/aot-plan.md](docs/aot-plan.md) | AOT / 字节码缓存与 `.skim` 应用镜像方案 |
| [docs/backend-optimization-plan.md](docs/backend-optimization-plan.md) | VM / JIT / Native AOT 共享静态元数据与标量快路径的计划 |
| [docs/package-manager.md](docs/package-manager.md) | module、缓存、锁、信任模型与依赖解析 |
| [docs/tensor-interface-plan.md](docs/tensor-interface-plan.md) | Tensor 通用接口：T0–T5 已实现，T6 按需 |
| [docs/linalg-plan.md](docs/linalg-plan.md) | Tensor / linalg、LU / det / solve / inverse 契约与基础矩阵库 |
| [docs/ml-inference-plan.md](docs/ml-inference-plan.md) | ML 推理、`std.nn` 轻量层、`examples/llm` 与训练 / CUDA 边界 |
| [docs/gpu-backend-plan.md](docs/gpu-backend-plan.md) | GPU / device backend G0–G7 与显式传输 / 设备接口 |
| [docs/backends.md](docs/backends.md) | OpenBLAS host 插件、device backend 与 backend override |
| [docs/tensor-plugin-plan.md](docs/tensor-plugin-plan.md) | Tensor 扩展 op、native 插件 ABI 与卸载生命周期 |
| [docs/ffi.md](docs/ffi.md) | FFI 契约、类型映射与示例 |
| [docs/wrapper-indexing.md](docs/wrapper-indexing.md) | `Array` / `Vector` / `Matrix` 下标、`Indexable` 协议与 view |
| [docs/ref-semantics.md](docs/ref-semantics.md) | `ref` / `weak` 转换、协议、迭代与身份规则 |
| [docs/unicode.md](docs/unicode.md) / [docs/encoding.md](docs/encoding.md) | Unicode 标识符 / 归一化与源文件编码 |
| [docs/lsp.md](docs/lsp.md) | LSP 协议、配置与编辑器接入 |
| [docs/migration.md](docs/migration.md) | 破坏性变更与旧名迁移出口 |
| [examples/README.md](examples/README.md) | 各类特性与 native module / plugin 示例 |

## AI / Agent skill

仓库提供面向 Ski 语言使用者的独立 agent skill： [`skills/ski/SKILL.md`](skills/ski/SKILL.md)。OpenCode 用户可复制到全局或项目 skills 目录：

```bash
mkdir -p ~/.config/opencode/skills
cp -r skills/ski ~/.config/opencode/skills/
```

该 skill 覆盖写 Ski 程序的核心规则、运行方式、常见报错速查与文档索引。

## 项目结构

```text
src/
  platform/      L0 OS 原语与动态库
  runtime/       L1 值 / 容器 / 编码 / JSON / tensor 内核与 SIMD
  interpreter/   L2 词法 / 语法 / AST / 类型检查 / VM / JIT / fiber / package
  builtins/      L3 内置函数与宿主模块、FFI
  app/           L4 CLI、REPL、LSP、工具链入口
backends/        可选 OpenBLAS host 插件与 CUDA device backend 子项目
lib/std/         以 Ski 编写的标准库包（构建时嵌入）
examples/        示例与参考应用
tests/           自动化回归与脚本测试
tools/           生成与一致性检查脚本
third_party/     llhttp、utf8proc、asmjit、argon2
docs/            架构、语言、Tensor、后端与路线文档
```

各层只向本层及以下层暴露 include 目录，配合 `tools/check_boundaries.py` 约束源码依赖与静态库符号边界。

## License

Ski 以 MIT License 发布，详见 [LICENSE](LICENSE)。第三方组件及许可见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
