# SkiScript（Ski）

SkiScript（简称 Ski）是一门动态类型脚本语言，面向数据处理、并发和网络服务。它默认运行在字节码 VM 上（可选 JIT），同时保留 AST 解释器；标准库覆盖文件、网络、编码、容器与模块管理。语法上强调管道、模式匹配和表达式级 `on error`。

> `.ski` 是唯一扩展名，`module.ski` 是唯一 module 清单。C ABI、C++ namespace、内部静态库和 CMake 选项已完成 `ski` / `SKI` 迁移。

## 类型与内存模型

Ski 的容器默认是值语义，而不是 Python / JS 那样的引用语义，这是写代码前最值得先记住的一点：

- `int` / `float` 复制值；`string` / `bytes` 复制内容；`byte` 是 8 位无符号整数（`uint8`），`char` 底层是 32 位无符号值但只允许合法 Unicode 标量，不参与整数算术；
- 标量按扩宽方向隐式转换：`byte`→`char`→`int`→`float`（以及 `byte`→`int` 直接转换）；收窄必须调用 `byte()` / `char()` / `int()` 并检查范围，`int(float)` 向零截断；`byte` 按 8 位溢出截断，与 `int` 混合运算提升为 `int`；
- `list` / `dict` / `struct` 是值类型：赋值、传参和返回在语义上复制，内部使用写时复制（COW），只读时共享底层数据，真正修改时才分离；`set` / `deque` / `heap` / `tensor` 同样是值类型；
- 需要共享可变对象时用 `ref T`，弱观察用 `weak T`；`ref` 也可指向容器，字段/下标直接作用于共享目标，返回容器的方法把结果写回目标；`T` 到 `ref T` 可隐式包装；显式 `T` 目标（声明、赋值、参数、返回、struct 字段）会把强 `ref` 自动解包为目标快照，无标注时保持 `ref`，union（有显式 ref 成员时保持 ref；否则解包，最具体的具体成员唯一时解包）/ 协议 / any 目标保持 ref；强 `ref T` 在 `T` 可迭代时也满足 `Iterable`，迭代会解包目标，`weak T` 需先升级；普通值不能形成引用环，`ref` 的强引用环由 GC 回收，`?.` 处理 `null` 并短路紧随成员之后的调用；`weak T` 只能 `upgrade()` 后通过 `ref` 访问；
- 普通值由引用计数管理；闭包和作用域环由作用域粒度的标记式环回收器清理，它不是移动式或逐值 tracing GC；
- 线程之间不共享可变值，通过 Channel / Message 传递 data-only 值；需要在线程间共享可变单元时使用 `std.thread.mutex`（支持 `lock!` / `lock_as!`、guard 与条件等待），跨进程使用 `std.ipc`。

完整规则见 [SYNTAX.md](SYNTAX.md) 的“值语义与对象生命周期”和 [Ski 教程](docs/tutorial.md)。

按目标阅读：

- 先了解语义：[类型与内存模型](#类型与内存模型)
- 第一次运行：[快速开始](#快速开始)
- 学语言基础：[语言速览](#语言速览)
- 看它能做什么：[能力一览](#能力一览)
- 系统学习：[Ski 教程](docs/tutorial.md)
- 查完整语法：[SYNTAX.md](SYNTAX.md)
- 查标准库 API：[docs/stdlib.md](docs/stdlib.md)
- 参与解释器开发：[项目结构](#项目结构)

## 快速开始

### 安装预编译包

Windows 用户下载并运行 release 中的
`ski-<version>-windows-x86_64-setup.exe`（自动加入 PATH 并提供卸载入口）；
绿色版可使用对应的 `.zip` 包。

Linux / macOS 使用 release 中的压缩包和 `install.sh`，无需 root，默认安装到
`$HOME/.ski/versions/<version>` 并把 `$HOME/.ski/bin` 加入 shell 配置：

```bash
curl -fsSL -o install.sh \
  https://github.com/skiscript/skiscript/releases/latest/download/install.sh
sh install.sh
# 可选：指定版本 / 安装目录 / 不修改 shell 配置
sh install.sh --version 0.1.0 --prefix "$HOME/.ski" --no-modify-path
```

安装脚本会校验 SHA256，更新 `~/.zshrc` / `~/.bashrc` / `~/.bash_profile`
中的受管 PATH 块，并支持 `--uninstall`。也可以通过
`sh install.sh --archive <path>` 使用本地 release 压缩包。压缩包自带非系统
运行时库（Linux/macOS 位于 `lib/ski`，Windows 为同目录 DLL）；预编译发布矩阵
为 Linux x86_64、macOS arm64、Windows x86_64；Intel Mac、Linux ARM64 与
Windows ARM64 暂不支持预编译包，请从源码构建。

### 依赖

- CMake 3.24+（默认 JIT 构建；关闭 JIT 时最低 3.10）、Flex、Bison；
- Ninja、GNU Make 或其他 CMake 生成器（任选其一；未指定 `-G` 时使用默认生成器）；
- 支持 C++20 的编译器；
- libuv、Boost.Context、PCRE2；
- 可选：OpenBLAS（可选 host-op 插件）、MSVC + CUDA Toolkit（可选 `backends/cuda` 子项目）、OpenSSL（TLS）、libffi >= 3.3（FFI）、zlib / Brotli / nghttp2（压缩与 HTTP/2）、SQLite / libpq / MariaDB Connector-C（`std.db`）、mimalloc（可选分配器，Windows/Linux）、Python 3（测试与工具）；
- llhttp、utf8proc 和 asmjit 已随仓库提供，不需要额外安装。

Debian / Ubuntu 示例：

```bash
sudo apt install libuv1-dev libboost-context-dev libpcre2-dev
sudo apt install libssl-dev        # 需要 TLS 时
```

### 构建

```bash
cmake -S . -B build              # 也可加 -G Ninja
cmake --build build
```

平台支持：仅 64 位 CPU（当前目标 x86-64 / ARM64）；x86-32 与 arm32 明确不支持。

受支持的 64 位平台（Linux / Windows / macOS 的 x86-64 / AArch64）默认会编译 JIT，运行时默认启用：

```bash
./build/ski benchmarks/fib_bench.ski
# 对比纯 VM：SKI_JIT=0 ./build/ski benchmarks/fib_bench.ski
```

Windows / MinGW：

```bat
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
build\ski.exe
```

完整的构建选项、sanitizer / TSan 矩阵和平台说明见 [docs/building.md](docs/building.md)。

### 运行

```bash
./build/ski                 # REPL
./build/ski script.ski    # 脚本模式
./build/ski -               # 从 stdin 读取脚本
./build/ski --watch script.ski   # 改源码后自动重启
./build/ski --log-level trace script.ski  # 默认 logger 初始级别
./build/ski --debug script.ski            # 等价于 --log-level debug
```

`--watch` 监听脚本目录下的 `.ski` 文件；用 `--watch-dir DIR` 增加目录，
用 `--watch-dir=DIR` 也可以。每次变化先停止旧子进程，再从干净运行时启动新进程，
适合开发期使用。它不是进程内热更新，模块状态和内存数据不会保留。

工具链子命令不会执行脚本：

```bash
./build/ski lint --typecheck=strict script.ski   # 静态检查，JSON 输出加 --format=json
./build/ski fmt --check script.ski               # 检查格式；-w 原地；--max-width N 控制折行
./build/ski lsp --stdio                            # 编辑器通过 stdio 调用的语言服务器
```

### 第一个程序

把下面内容保存为 `hello.ski`：

```ski
println("hello, ski");
```

然后运行：

```bash
./build/ski hello.ski
```

### 执行后端与调试

同一份源码可以在 AST 解释器和字节码 VM 上运行，VM 默认启用，JIT 可选：

- `--no-vm` / `SKI_VM=0` 回退到 AST 解释器，`--vm` 显式选择 VM；
- Linux x86-64 默认编译 asmjit JIT，运行时默认启用；`SKI_JIT=0`
  可关闭，`SKI_JIT_THRESHOLD` 控制首次编译前的调用次数，
  `SKI_JIT_TOP_LEVEL=0` 只关闭顶层语句的 JIT；
- VM 暂不支持的结构会自动回退到 AST，`SKI_VM_DEBUG=1` 会说明回退点；
- AST、VM 和 JIT 共用同一套测试与语义，`SKI_VM_TRACE=1` 可查看字节码执行过程。

### 测试

```bash
ctest --test-dir build --output-on-failure
```

日常开发使用快速回归循环：

```bash
tools/check_fast.sh
tools/check_fast.sh --vm-only
tools/check_fast.sh --ast-only
```

提交前运行完整矩阵：

```bash
tools/check_all.sh --clean
```

测试矩阵覆盖 Windows、Linux、ASan/UBSan/LSan、TSan、VM-only、JIT 和文档一致性检查。

### 编辑器支持

- **Vim / Neovim**：`editors/vim`，提供 `.ski` 文件识别、语法高亮、注释、
  缩进，以及 `:SkiRun` / `:SkiRepl`。安装见
  [`editors/vim/README.md`](editors/vim/README.md)。
- **VS Code**：`editors/vscode`，提供语法高亮、代码片段、LSP 诊断/补全/格式化、
  运行当前文件和 REPL。安装见 [`editors/vscode/README.md`](editors/vscode/README.md)。

两个插件都通过 `ski lsp --stdio` 接入语言服务器，配置细节见
[`docs/lsp.md`](docs/lsp.md)。

## 语言速览

下面几段覆盖日常写 Ski 最常用到的语法。完整规则见 [SYNTAX.md](SYNTAX.md)。

### 变量、函数与渐进式类型

不写类型也能运行；需要时再加标注，类型检查器会沿着函数、容器、`match` 和 `union` 收窄：

```ski
let xs: list[int] = [1, 2, 3];
let name: string = "ski";

func add(a: int, b: int): int {
  return a + b;
}
```

- 可选参数 / 返回值 / 变量类型标注，运行时检查；标量支持隐式扩宽（`byte`→`char`→`int`→`float`、`byte`→`int`），收窄必须用 `byte()` / `char()` / `int()`，越界报错；`char` 仅表示合法 Unicode 标量，不参与整数算术；
- 内建容器支持 `list[T]`、`dict[K, V]`、`set[T]`、`deque[T]`、`heap[T]`、`task[T]`、`generator[T, S]`、`pair`、`tuple`、`union`；
- `union` 支持 `is` / `match` / 稳定字段路径的类型收窄；
- `A | B` 是 `union[A, B]` 的语法糖，规范形式仍是 `union[...]`；`T?` 归一化为 `union[T, null]`，`(A | B)?` 等价于 `A | B | null`；
- `A & B` 表示交集：值必须同时满足所有成员，常用于要求一个参数同时实现多个 proto，例如 `func f(x: Drawable & Keyed)`；`&` 优先级高于 `|`，`A & B | C` 等价于 `(A & B) | C`，交集也可以作为 `union` 成员；
- 函数类型支持参数逆变、返回值协变；
- 固定类型目标的声明初始化和变量/字段赋值支持从其他类型构造：右值不能直接赋给目标类型 `T` 且 `T` 有可接收右值的单参数 `new` 时调用 `T.new(value)`（`new` 参数可用 `union` 覆盖多个来源类型）；未标注的 `let x = y` 仍按右值类型推导；
- 检查强度可用 `SKI_TYPECHECK=off|loose|warn|strict` 或 `--typecheck=...` 调整。

### 数据处理与模式匹配

管道、占位符、模式匹配、解构、切片和一等函数让常见的数据处理保持紧凑：

```ski

let squares = (std.utils.range(0, 10)
  |> std.iter.filter(x -> x % 2 == 0)
  |> std.iter.map(x -> x * x)
  |> std.iter.collect());

let desc = match (event) {
  case {kind: "tool", ok: true, data: d} => "ok: " + str(d);
  case [head, ...tail] => "list starts with " + str(head);
  case n if n > 10 => "big";
  default => "other";
};
```

- `|>` 把左侧值插入右侧调用的第一个参数；
- 调用参数中的 `$` / `$1`–`$9` 是占位符，`add($, 2)` 生成新函数，`add($1, $1)` 复用同一参数；
- `match` 是表达式，支持字面量、绑定、dict / list / tuple / struct 模式、or-pattern、整数范围和守卫；
- 原始字符串 `r"..."` 不做转义，适合正则和路径；
- `return` / `yield` / `do` 块 / lambda 块末尾的裸逗号列表是 tuple 简写，`a, b = b, a` 为同时解构赋值；
- 支持 Python 风格切片、`for ... in`、标签跳转和 `switch`。

### 容器、下标与原地更新

Ski 的容器默认是 COW 值语义；`Array` / `Vector` / `Matrix` 包装类型提供降维下标和切片 view：

```ski
import std;
import std.array;
import {Matrix, Vector} from std.matrix;

let a = std.array.new([1, 2, 3], std.tensor.DType.I32);
a[1] = 9;              // 写回可写接收者；别名保持旧值
let part = a[1:3];     // 第 0 维 view，绑定后是普通 COW 值

let m = Matrix.new(std.tensor.from_list([[1.0, 2.0], [3.0, 4.0]]));
let row = m[0];        // 行 Matrix view，shape [1, 2]
m[0][1] = 8.0;         // 两层下标写回矩阵
let block = m[0:2][1:2];
let col = m[0:][0];    // 列 Matrix view，shape [2, 1]
let v: Vector = col.to_vector(); // 显式转换（目标为 Vector 时不再自动转换）
let rows = v.to_row_matrix(); // 或 linalg.row_matrix(v) / to_column_matrix()
```

- `Array` / `Vector` / `Matrix` 实现 `std.ops.Indexable` / `MutableIndexable`（`at` / `set_at` / `length`）；`v[i]` / `a[i]` 取标量；`Matrix` 实现 `Indexable[int, Matrix]`，完整 `m[i]` 返回行 `Matrix` view（shape `[1, cols]`），`m[i][j]` 返回 `[1, 1]` view，用 `.item()` 取标量；sliced view 上的 `m[0:][j]` 返回列 `Matrix` view（shape `[rows, 1]`）；
- `Matrix` 下标返回的是 view（内部带 line 标记），不做隐式折叠：转 `Vector` 用 `m.to_vector()` / `m[i].to_vector()`，取标量用 `m[i][j].item()`；`Vector.to_row_matrix()` / `to_column_matrix()` 及 `linalg.row_matrix(v)` / `linalg.column_matrix(v)` 用共享 view 构造 `[1, n]` / `[n, 1]` 矩阵；
- 下标写回支持变量、字段、下标和 ref target，非位置接收者报错；整数下标接受负数（从末尾计数）；`let row = m[0]` 是普通 COW 值 view，修改 `row` 自身不会修改 `m`；
- `a[i:j]` / `v[i:j]` / `m[i:j]` 返回同类型 view；`Matrix` 下一次整数下标或切片沿下一维推进，`m[i:j][k:l]` 切子矩阵块；wrapper 支持切片赋值（`a[i:j] = ...`、`v[i:j] = ...`、`m[i:j] = ...`），step 只支持 `1`；`list` / `bytes` 支持切片赋值，`string` 不可变；
- `tensor` 本身仍不提供下标语法，使用 `std.tensor.*` API；
- 原地方法统一命名：容器、wrapper 与 tensor 方法层使用 `*_in_place`（如 `xs.append_in_place(v)`、`a.set_in_place(i, v)`、`v.add_in_place(w)`、`t.add_in_place(w)`），返回更新后的接收者；tensor kernel 自由函数使用 `*_assign`（如 `std.tensor.add_assign(t, w)`）；ref 目标的原地辅助在 `std.inplace`。

### 组织代码：struct、proto、`ref` 与枚举

`proto` 是协议声明关键字，属于全局保留字。

`struct` 声明数据和方法，`impl` 可追加方法，`proto` 声明结构式接口；枚举支持带载荷变体和穷尽匹配：

```ski
proto Drawable {
  func draw(self);
}

struct Point {
  x: int;
  y: int;

  func area(self) {
    return self.x * self.y;
  }

  func draw(self) {
    print("point " + str(self.area()));
  }
}

impl Point {
  func scaled(self, k: int) -> self.area() * k;
}
```

- struct 支持字段默认值、内联方法和 copy-with：`Point { ...p, x: 9 }`；
- `impl Type` 给已有类型追加方法，与内联方法共享方法命名空间；同名重复会报错；
- 方法支持默认参数、可变参数、装饰器和 generator；方法默认只读 `self`，需要修改接收者时声明 `&self`，正常返回后写回变量、字段、下标或 ref 目标；
- enum 支持带字段变体、`impl`、proto 和 `match` 穷尽性检查；enum 方法仍写在 `impl` 中；
- 同一 enum 类型可用 `Enum.A | Enum.B` 构造有序 `set[Enum]`；`set` 的 `|` / `&` 分别表示并集 / 交集；不同类型 enum 用 `|` 报错；
- 用户 struct / enum 可通过 `std.ops` 的 `Add` / `Sub` / `Mul` / `Div` / `Mod` / `Pow` / `BitAnd` / `BitOr` / `BitXor` / `Shl` / `Shr` / `Ushr` / `Incrementable` / `Decrementable` / `Neg` / `Equatable` / `Comparable` 与 `op_*` 方法重载算术、位运算、移位、幂、`++` / `--`、一元负号、相等与比较运算符；复合赋值（`+=`、`&=`、`<<=`、`**=` 等）在目标类型定义对应 `op_*` 方法时优先调用该方法（二元 `**` 仍是内建数值幂）；内置类型保持原 fast path；
- 值语义、COW、`ref` / `weak` 与 GC 规则见[类型与内存模型](#类型与内存模型)；
- `ref` / `weak` 不能跨线程发送，用 `std.ref.snapshot()` 取快照，或走 owner 线程消息协议。

### 泛型：类型抽象

函数、`struct`、`enum` 和 `proto` 都可以声明类型参数；类型实参只参与静态检查，运行时擦除：

```ski
struct Box[T any] {
  value: T;
}

func first[T any](xs: list[T]): T {
  return xs[0];
}

proto Drawable {
  func draw(self);
}

func draw_all[T Drawable](items: list[T]) {
  for item in items {
    item.draw();
  }
}

let b = Box[int] { value: 7 };
println(str(first[int]([1, 2, 3])));
```

- 约束直接写类型或协议名，支持 `[T any]`、`[K int | string]`、`[V Drawable]`、`[T Hashable & Drawable]`、`[T Drawable & Keyed | int]` 等写法；`&` 表示同时满足多个协议且优先级高于 `|`，`|` 分支可以是具体类型或 `&` 协议组；
- 默认类型参数写作 `[T = Default]` 或 `[T constraint = Default]`，默认值必须满足约束，并且只能出现在参数列表末尾；省略尾部实参时使用默认值；
- 泛型实参按兼容性匹配（协变），`any` 与裸名是通配；写入通过 COW 隔离；
- 不支持泛型方法、`impl Box[int]` 特化和泛型继承；
- 完整规则见 [docs/tutorial.md](docs/tutorial.md) 和 [SYNTAX.md](SYNTAX.md)。

### 宏：语法抽象

宏调用写成 `name!(...)`，尾部 block 写成 `name!(...) { ... }`。用户宏定义模板用 `#name` 引用片段，调用点尾部 block 用 `#N` 按实参位置读取；内置宏以 `std.*!` 为规范路径：

```ski
macro twice(x: expr) {
  #x * 2;
}

macro typed(T: type, v: expr) {
  #v as #T;
}

macro trace(label: expr, body: block) {
  println(str(#label) + ": start");
  #body
  println(str(#label) + ": done");
}

postfix macro twice_postfix() {
  (#recv) + (#recv);
}

func demo() {
  println(str(twice!(3 + 4)));
  println(str(typed!(int, 21)));
  trace!("work") {
    println(str(#1) + ": running");
  };
  println(str(4 twice_postfix!()));
}

demo();
```

- 片段支持 `expr`、`ident`、`expr...`、`block` 和 `type`；复合类型（包括 `A & B` 交集）直接写类型表达式；`ident` 片段可用 `#n ## suffix` 拼接标识符、用 `#(n)` 字符串化；`ident[fast, safe]`、`expr[lvalue]` / `expr[const]` / `expr[literal]` 和 `type[int, float]` 可在实参绑定阶段声明调用点约束；`type[...]` 的每一项是普通类型表达式（逗号表示任一，支持 `A | B`、`A & B`、`list[int]` 等）；
- `postfix macro name(...)` 定义后缀宏，`expr name!(...)` 调用；接收者在模板中用 `#recv` 引用，按 `PRIMARY` 优先级绑定且可链式调用；`#recv` 不参与 `#1` / `#2` 编号；
- 尾部 block 中的 `#1`、`#2` 对应括号内实参，从 1 开始且没有 1–9 上限；它们不是变量绑定，不会遮蔽同名标识符；
- 宏不是文本替换，也不是编译期任意执行；不能生成声明，也不支持 `pattern` / `operator` 片段；
- `std.task.wait!`、`std.log.log!`、`std.error.recover!` 等是规范路径，部分内置宏还有 `wait!` / `capture!` / `fail!` / `recover!` / `pass!` / `try!` / `catch!` 裸写法；`catch!` 也可写成规范后缀形式 `expr std.error.catch!(e) { ... }`；
- 泛型负责类型抽象，宏负责语法抽象；规范见 [SYNTAX.md](SYNTAX.md) 的泛型与宏章节。

### 并发：task 与 launch

task / generator 使用 fiber，线程之间通过 Channel 和 Message 传递数据，不共享可变 `value_t*`：

```ski

func work(n) {
  std.task.sleep(10).wait();
  return n * 2;
}

let t = launch work(21);
let value = std.task.wait!(t);       // 等价于 t.wait()
print(value);

let total = std.task.scope(func() {
  let a = launch work(1);
  let b = launch work(2);
  return a.wait() + b.wait();
});
```

- `std.task.wait!(t)` 是 `t.wait()` 的宏写法；`std.task.wait!(launch f())` 等价于 `(launch f()).wait()`；
- `launch` 作用于完整调用链，`.` 优先级高于前缀 `wait` / `launch`：`launch f().wait()` 启动的是 `f().wait()`，不是“启动后再等待”；
- `std.task.scope` 等待并管理一组子任务，支持取消和错误传播；
- `std.thread.Channel` 返回有方向端点对，支持有界、无界和 rendezvous lane，以及 `select` / `broadcast`；
- 线程池、worker 池、进程入口 `std.entry` / `std.process.run_entry`；
- `*_async` 是普通函数，返回同步版本的值类型；在 fiber 内直接调用，顶层通过 `await` / `launch` 进入 fiber。

需要在线程间共享带锁单元时使用 `std.thread.mutex`，配合内建 `lock!` / `lock_as!` 宏：

```ski
let counter = std.thread.mutex(0);

lock!(counter) {
  counter = counter + 1;
}
lock_as!(counter, v) {
  v = v + 10;
}

let guard = counter.acquire();
defer guard.release();
guard.set(guard.value + 1);
```

- `std.thread.mutex(value)` 是跨线程共享的带锁单元：`lock(fn)` / `lock_timeout(fn, ms)` 独占执行并写回 `fn` 返回值，`get()` / `set(v)`，`acquire([timeout_ms])` 返回 guard（`value` / `set(v)` / `release()`），`wait(predicate[, timeout_ms])` / `notify()` / `notify_all()` 提供条件等待；句柄可放进 `Message.from(payload, handles)` 传给其他线程；
- 锁不可重入，`T` 必须是 data-only 值（支持标量、bytes、struct、enum、容器）；fiber 等待会 park 当前 fiber 而不阻塞线程；结构式 prelude proto `Lockable` 把 `lock(self, fn)` 方法统一起来；
- 跨进程使用 `std.ipc`：`ipc.shared_state(path, options)` 提供 64 位原子 slot（POSIX mmap / Windows file mapping），`ipc.lock(path, options)` 是 advisory 文件锁（POSIX `flock` / Windows `LockFileEx`，进程退出自动释放），`ipc.mutex(path[, initial[, options]])` 是跨进程带锁 data-only 值，内部用 `std.entry.encode_value` / `decode_value` 的二进制格式保留 bytes / struct / enum / 容器类型；
- `std.entry.encode_value(value)` / `decode_value(bytes)` 也可直接用于跨进程管道或文件保存带类型的 data-only 值。

### 错误处理：on error

`fail` 抛错，`on error` 在表达式边界恢复，`recover` 的值成为整个表达式的结果：

```ski
let n = parse_positive("0") on error(e) {
  print("bad input: " + str(e));
  std.error.recover!(0);
};

// try! / catch! 是同一套 on error 语义的默认宏别名写法：
let m = try! {
  parse_positive("-1");
} catch!(e) {
  print("bad input: " + str(e));
  std.error.recover!(0);
};
```

- 捕获 `fail`、运行时错误和 `result.err`；`result.ok(v)` 直接解包为 `v`；
- `try!` / `catch!` 的规范路径是 `std.error.try!` / `std.error.catch!`，可显式写出；
- `try!` 不包装 `result`，成功值直接返回；需要 result 值时用 `capture! { ... }`；
- `e` 是 `error` 值，可用 `str(e)` / `std.error.message(e)` / `std.error.kind(e)` 检查；
- `on error()` 可以不绑定错误值；handler 以 `recover`、`pass` 或 `fail` 结束；
- task 内的错误在观察点抛出：`std.task.wait!(t) on error(e) { ... }`、`std.task.wait!(launch f()) on error(e) { ... }`；
- `launch f() on error(...)` 不能捕获任务体错误，会产生 warning；
- `on` / `error` 是 handler-scoped contextual keyword，其他位置仍是普通标识符
  （变量、字段、类型名均可）；日志宏使用 `std.log.log!` / `std.log.log_to!`；
- 详见 [SYNTAX.md](SYNTAX.md) 和 [docs/stdlib.md](docs/stdlib.md)。

## 能力一览

### 标准库

`std` 是语言级默认绑定，无需 `import std;` 即可使用内置标准库；默认只提供 `std` 根名字，不展开 `std.*`，显式导入仍然合法且幂等：

- 数据：`std.json`、`std.regex`（PCRE2；原始字符串、命名捕获、回调替换、`std.regex.Flag` 类型化 flags 与线程本地编译缓存）、`std.crypto`、`std.compress`、`std.encoding`、`std.unicode`、`std.log`、`std.math`、`std.complex`；
- 系统：`std.fs`、`std.process`、`std.ipc`、`std.env`、`std.sys`、`std.time`、`std.random`；
- 容器与工具：`std.list`、`std.dict`、`std.iter`、`std.set`、`std.deque`、`std.heap`、`std.path`；
- 元编程与接口：`std.meta`、`std.type`、`std.enum`、`std.struct`、`std.result`、`std.error`；
- 部分标准库直接用 Ski 编写并嵌入解释器，例如 `std.path`、`std.ops`；`graph` / `lru` / `fsm` / `auth` 与高层 Web 框架 `route` / `web` 已迁入 `examples` module；
- 可选 `std.ffi` 基于 libffi，支持原生模块、回调、manifest 和 bindgen。

### 数值数组与线性代数

Ski 的数值容器都使用 COW 值语义，但职责不同：

| 类型 | 模块 | 维度 | 说明 |
| --- | --- | --- | --- |
| `tensor` | `std.tensor`（native） | 0–8 维 | 通用 typed ndarray，提供存储、逐元素运算、广播、矩阵乘和插件后端 |
| `Vector` / `Matrix` | `std.matrix`（`std.vector` 别名 `Vector`；`std.linalg` 重导出） | 1 / 2 维 | 基于 tensor 的包装类型，负责 rank 校验和线性代数接口 |
| `Array` | `std.array` | 1 维 | rank-1 tensor 的薄封装，只支持实数数值 dtype |
| `list` | 内建 | 1 维 | 异构动态数组，元素可以是任意值 |
| `bytes` | 内建 | 1 维 | 二进制字节序列，不做数值运算 |

```ski
import std;
import std.tensor;
import std.matrix;
import std.linalg;
import std.array;
import {Matrix, Vector} from std.matrix;

let m = Matrix.new(std.tensor.from_list([[1.0, 2.0], [3.0, 4.0]]));
let v = Vector.new(std.tensor.from_list([1.0, 2.0]));
let a = std.array.new([1, 2, 3], std.tensor.DType.I16);

std.console.write_line(str(m.rows()));             // 2
std.console.write_line(str(linalg.dot(v, v)));     // 5.0
std.console.write_line(str(std.array.len(a)));     // 3
```

- `Vector` / `Matrix` 定义在 `std.matrix`（`std.linalg` 仍重导出它们，`std.vector` 是 `Vector` 的别名模块）；
- `tensor` 最大 rank 为 8，覆盖主流 ML 推理；更高维数据应 reshape 或拆分为低 rank tensor；
- `tensor` 复制时共享底层存储，`set` 等写入返回新值，不会隐式修改原 tensor；`tensor` 本身不提供下标语法，使用 `std.tensor.*` API；
- `Array` / `Vector` / `Matrix` 支持下标读写：`a[i]` / `v[i]` 取标量；完整 `m[i]` 返回行 `Matrix` view，`m[i][j]` 返回 `[1, 1]` view（`.item()` 取标量），sliced view 的 `m[0:][j]` 返回列 `Matrix` view；`Matrix` view 用 `to_vector()` 显式转 `Vector`，不再隐式转换；负下标从末尾计数；`set_at` / `at` / `length` 是 `std.ops.Indexable` / `MutableIndexable` 协议方法（`Matrix` 为 `Indexable[int, Matrix]`），`get` / `set` 仍返回值语义的新容器；
- `a[i:j]` / `v[i:j]` / `m[i:j]` 返回同类型 view，`Matrix` 可链式 `m[i:j][k:l]` 切子矩阵块；wrapper 支持切片赋值，step 只支持 `1`；`list` / `bytes` 支持切片赋值，`string` 不可变；`let row = m[0]` 是普通 COW 值 view，不改写 `m`；
- `Vector.to_row_matrix()` / `to_column_matrix()`（及 `linalg.row_matrix(v)` / `column_matrix(v)`）构造共享 view 的行/列矩阵，可直接用于矩阵运算；
- 批量写入使用 `tensor.set_many` / `tensor.set_slice`（`Array` 同名方法），
  避免在循环里逐元素 `set` 时反复复制整个 tensor；
- 多维坐标写入使用 `tensor.set_at` / `tensor.set_many_at`，坐标统一为
  `list[int]` / `list[list[int]]`；
- 普通 `list` 仍是通用动态数组，`bytes` 是二进制序列，不参与数值运算；
- 完整 API 见 [docs/stdlib.md](docs/stdlib.md) 的 `std.tensor` / `std.linalg` / `std.array`，下标协议与视图规则见 [docs/wrapper-indexing.md](docs/wrapper-indexing.md)。

### 网络与协议

`std.net` 基于 libuv，HTTP/1.1 解析器使用 vendored llhttp；HTTP/2、WebSocket 和 TLS 都是内置模块。统一服务入口是 `std.server.new`，`std.http.server` 保留为内置 HTTP 的兼容入口：

```ski
import std;

let srv = std.server.new({
  "model": std.server.Model.Fiber,
  "protocol": "auto",
  "listen": {"host": "127.0.0.1", "port": 8080},
  "handler": func(req) {
    return {
      "status": 200,
      "headers": {"Content-Type": "text/plain"},
      "body": "hello " + req["path"]
    };
  },
  "limits": {"max_requests": 100}
});
srv.serve();
```

`std.server.new` 的 `protocol` 保持字符串，以支持 `register_protocol` 注册的自定义协议；`std.http.server` 只承载内置 HTTP，`protocol` 使用 `std.http.Protocol.Auto` / `Http1` / `Http2`。

服务端先选 `model`（fiber / threads / processes），再选 `strategy`
（dispatch / reuse_port），最后选 `protocol`（auto / http1 / http2）。
可运行的服务端示例与线程池 / 进程池选择建议见
[examples/http/README.md](examples/http/README.md)。

- HTTP/1.1 和 HTTP/2 客户端 / 服务端，支持 keep-alive、cookie jar、mTLS、ALPN 和 `reuse_port`（具体能力随协议和方向不同）；
- 生产环境支持优雅关闭：POSIX 用 `SIGTERM`、Windows 用控制台关闭/关机事件触发，停止 accept、等待在途请求、到期强制关闭，`SKI_DRAIN_TIMEOUT_MS` 控制截止时间（默认 20000ms）；
- WebSocket 客户端 / 服务端，基于 HTTP/1.1 Upgrade；
- TLS 支持 SNI 多证书、session reuse 和 `https://`；
- 所有主要网络操作都有同步和 `*_async` 两种形式；`*_async` 返回同步版本的值类型，需要 task 句柄时用 `launch`；`close` 等仍是同步操作。

### Unicode 与源文件编码

字符串按 UTF-8 处理，支持 Unicode 标识符；归一化是显式的，不会在比较或拼接时隐式发生：

```ski
let café = "café";
let nfc = std.unicode.normalize(
  café, std.unicode.NormalizationForm.Nfc);
let folded = std.unicode.casefold("Straße");
```

- Unicode 16.0.0，基于 vendored `utf8proc`；
- 标识符使用 NFC quick-check，防止视觉上相同但码位不同的名字混淆；
- `std.unicode` 提供 NFC / NFD / NFKC / NFKD、归一化检查和 casefold；
- 源文件支持 UTF-8 / UTF-16 / UTF-32 BOM 自动识别，以及 GBK / GB18030 转码；
- 详见 [docs/unicode.md](docs/unicode.md) 和 [docs/encoding.md](docs/encoding.md)。

### 包、模块与工程化

- 文件包：`package bb {}`，包名与文件名一致，`export` 控制可见性；项目内的包按 `project_root` 解析；
- Module：唯一的模块机制，目录 + `module.ski` 清单；内部仍然是文件包，支持公共导出、内部包和深导出；源码层不存在 Module v1 或兼容层；
- 第三方包使用字符串 import：`import "github.com/acme/util/json" as json;`；`ski mod init` 创建 `ski.mod`，`ski get module/path@version` 通过 git 下载、按 MVS 解析传递依赖并写入 `ski.sum`；`ski mod verify` 校验缓存，`ski mod download` 预取，`ski mod tidy` 清理未使用依赖，`ski mod prune` 安全裁剪未引用缓存，`ski mod clean` 清理全局缓存，`get --offline` 禁止联网；下载/构建使用项目锁、缓存锁和模块锁，支持 `SKI_LOCK_TIMEOUT_MS`，运行时只读校验缓存且不会隐式联网；`/vN` 路径支持不兼容 major 版本并存；
- `include` 在声明层展开，适合共享常量、类型和函数声明；
- REPL 支持历史、行编辑、水平滚动、自动缩进和运算符 continuation、词法高亮、Tab 补全（关键字 / REPL 命令 / 全局符号 / `std.*` / struct 字段 / 文件路径）、`:load`、`ans` / `_`；脚本支持 shebang 和 `--encoding`。

## 文档

| 文档 | 内容 |
| --- | --- |
| [docs/roadmap.md](docs/roadmap.md) | 唯一状态源：主线状态、按需触发条件、已确认决策与不做事项 |
| [docs/roadmap-history.md](docs/roadmap-history.md) | 2026-11-30 路线图归档：阶段执行记录、GC / 性能审计与历史 benchmark |
| [docs/tutorial.md](docs/tutorial.md) | 从脚本运行、语言基础到并发、网络和标准库的教程 |
| [SYNTAX.md](SYNTAX.md) | 语言词法、语法、类型、求值语义与标准库索引 |
| [docs/stdlib.md](docs/stdlib.md) | `std` 各模块的 API、参数和行为细节 |
| [docs/math-pow-plan.md](docs/math-pow-plan.md) | `**` 运算符与 `std.math.ipow` 的语义、错误分层和实现设计 |
| [docs/migration.md](docs/migration.md) | 破坏性变更迁移指南，包括旧名到新名的映射 |
| [docs/building.md](docs/building.md) | 构建选项、依赖、sanitizer / TSan 和平台说明 |
| [docs/architecture.md](docs/architecture.md) | 运行时、解释器和 builtins 的分层架构 |
| [docs/embedding.md](docs/embedding.md) | 宿主嵌入 C API：生命周期、求值、调用、值所有权和错误处理 |
| [docs/bytecode.md](docs/bytecode.md) | 字节码 VM、指令和 AST 回退策略 |
| [docs/ffi.md](docs/ffi.md) | FFI 契约、类型映射和示例 |
| [docs/tensor-plugin-plan.md](docs/tensor-plugin-plan.md) | Tensor 扩展 op、native 插件 ABI、生命周期和分阶段计划 |
| [docs/backends.md](docs/backends.md) | 可选计算后端：OpenBLAS host-op 插件、CUDA/device backend 与 backend override |
| [docs/gpu-backend-plan.md](docs/gpu-backend-plan.md) | GPU/device backend 统一接口、G0–G7 阶段计划与设备查询/传输边界 |
| [docs/media-plan.md](docs/media-plan.md) | 图像/音频基础算法 std 层与裸 buffer 边界；具体处理和文件格式/编解码由外层包与第三方 native plugin 提供（暂不执行） |
| [docs/graphics-plan.md](docs/graphics-plan.md) | 图形学基础算法 `std.graphics` 的算法范围、边界与阶段规划（暂不执行） |
| [docs/mesh-plan.md](docs/mesh-plan.md) | 3D 网格处理 `std.mesh`：数据模型、基础算法与模型格式边界（暂不执行） |
| [docs/tensor-plan.md](docs/tensor-plan.md) | Tensor / Vector / Matrix 核心开发计划与里程碑记录 |
| [docs/tensor-interface-plan.md](docs/tensor-interface-plan.md) | Tensor 通用接口补全：裸 buffer、mask/逻辑、数学、索引/归约、layout 与 storage ABI（暂不执行） |
| [docs/ml-inference-plan.md](docs/ml-inference-plan.md) | ML 推理数学、轻量层原型和训练/CUDA 边界 |
| [docs/attention-fusion-plan.md](docs/attention-fusion-plan.md) | Attention 融合（flash 式分块）设计：API、数值契约、掩码、反向路线 |
| [docs/lsp.md](docs/lsp.md) | LSP 协议、配置和编辑器接入 |
| [docs/key-semantics.md](docs/key-semantics.md) | dict / set key 的类型、哈希和相等规则 |
| [docs/wrapper-indexing.md](docs/wrapper-indexing.md) | `Array` / `Vector` / `Matrix` 下标、`Indexable` 协议与 view 规则 |
| [docs/ref-semantics.md](docs/ref-semantics.md) | `ref` / `weak` 的转换方向、协议分类、迭代、`is` 与身份规则 |
| [docs/encoding.md](docs/encoding.md) | 源文件编码、转码和编码表 |
| [docs/unicode.md](docs/unicode.md) | Unicode 标识符和归一化 |
| [docs/logging.md](docs/logging.md) | `std.log` 的 API、格式和写入语义 |
| [docs/package-manager.md](docs/package-manager.md) | module、缓存、锁、信任模型与按需计划 |
| [docs/thread-type-safety.md](docs/thread-type-safety.md) | 类型 / 方法缓存线程安全审计记录 |
| [docs/env-ffi-thread-safety.md](docs/env-ffi-thread-safety.md) | env / cwd / FFI 线程安全审计记录 |
| [docs/bench-http-threads-vs-processes.md](docs/bench-http-threads-vs-processes.md) | 一次性 benchmark 历史报告（不作为当前选型依据） |
| [examples/README.md](examples/README.md) | 各类特性用法示例，当前包含 MySQL native module / plugin ABI 示例 |

## AI / Agent skill

仓库提供一个面向 Ski 语言使用者的独立 agent skill：
[`skills/ski/SKILL.md`](skills/ski/SKILL.md)。其他工具可以直接读取该文件；
OpenCode 用户可以把它复制到全局或项目的 skills 目录：

```bash
mkdir -p ~/.config/opencode/skills
cp -r skills/ski ~/.config/opencode/skills/
```

该 skill 只覆盖「写 Ski 程序」：运行方式、换行和大括号规则、for-in、
`std.iter.for_each`、match、struct/enum、错误处理、常见报错速查，以及到
`SYNTAX.md` / `docs/stdlib.md` 的索引。

## 项目结构

```text
src/
  platform/      L0  OS 原语：platform.*、platform_posix.cpp、platform_win.cpp、
                  dynamic_library.*、runtime_state.*
  runtime/       L1  值/容器/编码/JSON/格式化：
                  valuetype.*、value_ops.*、dict.*、structtype.*、symbol.*、cycle.*、
                  serialization.*、typeinfo.*、json.*、format.*、encoding.*、unicode.*、
                  unicode_ident.*、stdio_stream.*、runtime_context.*、runtime_error.*、
                  tensor.*、tensor_backend.*、tensor_kernels.*、tensor_ops.*、tensor_simd.*、tensor_linalg.*、
                  binding_registry.*、builtin_ids.h、ski_module.h
    data/        L1  提交到仓库的生成表：encoding_gb18030_data.inc、
                  encoding_gbk_validity.inc、unicode_ident_data.inc、
                  unicode_quickcheck.inc、unicode_case_data.inc
  interpreter/   L2  词法/语法/AST/求值/执行模型：
                  tokens.l、parser.y、ast.*、diagnostics.*、error_report.*、eval.*、
                  eval_control.*、eval_call.*、eval_assign.*、
                  eval_context.*、eval_helpers.h、value_runtime.*、bytecode.*、
                  compiler.*、vm.*、vm_bridge.*、vm_eval.h、vm_host.*、
                  vm_host_calls.h、gc.*、package.*、
                  std_namespace.*、pattern.*、scopestack.*、structeval.*、fiber.*、
                  generator.*、iter.*、async_support.*、task.*、event_loop.*、
                  file_lock.*、native_artifact.*、completion_index.*、repl.*、repl_ui.*、source_encoding.*
  builtins/      L3  内置函数与宿主模块：
                  builtins.*、builtins_*.cpp（math/meta/list/dict/string/convert/file/text/bytes/deque/heap/set）、
                  *_builtin.*、compression.*、cookie.*、error.*、
                  filetype.*、fs_extra.*、http.*、http1_parser.*、http2.*、io.*、
                  net.*、process_*.*、result.*、tls.*、websocket.*、worker_pool.*
    ffi/         L3  可选的 std.ffi：ffi.*、ffi_types.*、ffi_value.*、ffi_marshal.*、
                  ffi_callbacks.*、ffi_manifest.*、ffi_check.*、ffi_bindgen.*
  app/           L4  main.cpp（参数、入口、hook 装配）
backends/         可选后端：common/include/ski_device_backend.h（通用 device backend C ABI）、
                  openblas/（host-op 插件）、cuda/（独立 MSVC+nvcc 子项目）
docs/            架构、编码、FFI、Unicode、字节码与各模块计划文档
lib/std/         以 Ski 编写的标准库包（构建时嵌入）
examples/         各类特性用法示例（当前：mysql/ native module / plugin ABI）
tests/           自动化回归测试（test_ski.py + cases/ + ski/）
tools/           生成器与一致性检查脚本
third_party/     llhttp、utf8proc、asmjit、argon2
cmake/           构建辅助脚本
```

每层只向本层及以下层暴露 include 目录，配合 `tools/check_boundaries.py`
同时约束源码包含关系和静态库符号依赖。

## License

Ski 以 MIT License 发布，详见 [LICENSE](LICENSE)。随仓库分发的第三方组件及其许可见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
