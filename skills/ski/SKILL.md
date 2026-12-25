---
name: Ski
description: Write, run, and package Ski (.ski) programs. Use when creating, editing, reviewing, or debugging Ski scripts and examples, especially newline-sensitive control flow, for-in loops, match expressions, structs, enums, error handling, tensor/vectorized math, fiber/task concurrency, modules/packages, and .skim AOT images.
---

# Ski

Ski 是一门渐进类型、值语义的脚本语言，源文件使用 `.ski` 后缀。本 skill 聚焦
**写 Ski 程序与运行/打包**；完整语法见仓库的 `SYNTAX.md`，标准库函数见
`docs/stdlib.md`，路线与未来计划见 `docs/roadmap.md`。

快速定位：

| 任务 | 入口 | 重点 |
|---|---|---|
| 语法 / 类型 / 模式匹配 | `SYNTAX.md`、`docs/tutorial.md` | 值语义与 COW、约束与泛型、`match` / `struct` / `enum` |
| 向量化 Tensor / 线代 | `std.tensor`、`std.linalg`、`std.matrix` | dtype 枚举、视图与 COW、mask、SIMD、可选后端 |
| Fiber / 并发 | `launch` / `await`、`std.task`、`std.thread`、`std.server` | `*_async` 必须在 fiber 中调用，Channel 端点对 |
| 模块 / 包 / 扩展 | `package`、`module.ski`、`ski.mod` | `std` 默认可见，第三方包用 `import "path" as name` |
| AOT / `.skim` | `ski image build / inspect / verify / run`、`ski image pack` | 默认字节码镜像可移植；`--level=bytecode\|native` 选择镜像/standalone 级别；`native` 使用 LLVM 生成原生 provider |

## 先跑再交付

写完的代码要实际执行，不要只靠阅读：

```bash
ski path/to/file.ski          # 运行文件
printf '1 + 2\n' | ski -        # 运行 stdin 片段
ski -i                          # REPL
```

在本仓库内用 `./build/ski`。错误格式是
`line:col: syntax error: ...` 或 `line:col: runtime error: ...`，先读第一行。

最小程序：

```ski
func main() {
  std.console.write_line("hello");
}

main();
```

`main` 不会自动执行；顶层代码按顺序执行。`std` 是语言级默认根绑定，`std.*`
无需 `import std;`；显式导入合法且幂等。默认裸值只有 `list` / `dict` /
`input` / `print` / `println`；`str` / `int` / `float` / `bool` 等是词法识别的
转换函数。`len` / `iter!` 已移除，长度用 `x.length()`，迭代用 `x.iter()`，
`range` 用 `std.utils.range`。

## 运算符与成员测试

- 逻辑运算：`&&` / `||` / `!` 也可写 `and` / `or` / `not`，短路与返回 `bool` 规则相同；
- 类型测试：`x is T`；否定固定写 `x is not T`（等价 `!(x is T)`，`if`/`while` 条件里会交换收窄分支）；
- 成员测试：`x in c` / `x not in c`。list / pair / tuple / deque / heap 按值相等；
  dict / set 按 key 规则（不能作 key 的值报错）；string 接受子串或 `char`；bytes 接受子串或 `byte`；
- `and` / `or` / `not` / `in` 是 contextual keyword，声明名、字段名、参数名等普通
  名字位置仍可作标识符（如 `let not = 1;`、`obj.in`、`f(and)`）；`for x in xs` 的 `in`
  仍是循环分隔符；
- 非内置容器（如 tensor、用户 struct）不支持 `in`，报 `operator in is not defined for ...`。

## 管道与占位符

`|>` 把左侧值插入右侧调用的第一个参数，左结合：

```ski
xs |> f          // f(xs)
xs |> f(a)       // f(xs, a)
```

没有 `|>>`；需要把左值应用到右侧调用的返回值时，直接写 `(f(a))(xs)`。
调用参数中的 `$` 是占位符，`add($, 2)` 返回 `x -> add(x, 2)`；
`$1`–`$9` 是编号占位符，可复用（`add($1, $1)`）或换序（`add($2, $1)`），
编号必须连续覆盖 `1..N`，且不能与裸 `$` 混用。

## 必须记住的规则

### 1. 换行和分号

括号外换行通常表示语句结束；`()`、`[]`、`{}` 内部换行会被忽略。

- 块内每条表达式语句都要以 `;` 结尾，包括块的最后一条；
- 是否强制分号看是否指定脚本文件：脚本文件顶层表达式必须写 `;`；无脚本文件时（管道输入或 REPL）按交互顶层处理，可省略；`do { ... }` / `on error(e) { ... }` 在脚本文件中必须写 `;`，交互顶层可省略；带尾块的宏调用在两种模式下都可省略；
- 提示符的有无不改变分号规则，但改变头部换行：有 `> ` 提示符时头部后换行即结束语句并报错，不会等下一行的 `{`；无提示符的管道/脚本输入会吞掉换行，允许 `{` 写在下一行；
- `let` / `const` / `return` / `break` / `continue` / `fail` 等语句要 `;`；
- `if` / `while` / `for` / `func` 的块结束处不需要 `;`。

### 2. 提倡紧凑 K&R 风格

```text
if x {
  ...
} else {
  ...
}
```

- `ski fmt` 会把 `{` 贴到头部行，把 `}` 与后续 `else` / `while` 合并到同一行；
- 唯一强制要求是省略括号的控制头（`if x` / `while x` / `for x in xs`）的 `{` 必须与头部同一行；
- `else` / `else if` 和 `do ... while` 的 `while` 推荐紧接在 `}` 后面；
- `//` 固定在行尾，`/*` 另起一行，`*/` 后若有内容也另起一行。

进入 `{}` 之后可以自由换行。

### 3. 条件括号可以省略，但 body 必须是块

```ski
import std;
let x = 3;

if x > 0 {
  std.console.write_line("positive");
} else {
  std.console.write_line("other");
}

while x > 0 {
  x = x - 1;
}
```

- 省略条件括号时，`if` / `while` / `for` / `switch` / `match` 的 body 必须是
  `{ ... }`，不能写单条语句；
- 带括号的形式仍支持单条语句：`if (x > 0) std.console.write_line("positive");`；
- 条件里的 dict、struct、函数、`match` 等复合字面量必须加括号：
  `if (d == {"a": 1}) { ... }`；
- 条件本身以 `(` 开头时按带括号形式解析。

### 4. for 和 for-in

```ski
import std;
for x in [1, 2, 3] {
  std.console.write(x);
}

for key, value in {"a": 1, "b": 2} {
  std.console.write_line(key + "=" + str(value));
}

for let i = 0; i < 3; i = i + 1 {
  std.console.write_line(str(i));
}
```

- `for x in xs` / `for k, v in d` 不带 `let`，也不带圆括号；
- 双变量 for-in 只支持 dict；list / string / bytes / set / deque / heap /
  generator 只支持单变量；
- 旧的 `for (let x in xs) { ... }` 仍然有效；循环变量列表后的 `in` 是分隔符，不是成员测试
  （成员测试写作 `x in xs`，可用于 C 风格 `for` 的初始化/条件表达式）；
- C 风格 `for i = 0; ...` 是赋值，`i` 必须已经声明；要新建变量写
  `for let i = 0; ...`。

需要下标时用 `std.iter.for_each`，不要给 list 写双变量 for-in：

```ski
import std;

std.iter.for_each(["a", "b"], func(i, value) {
  std.console.write_line(str(i) + ":" + value);
});
```

回调 1 个参数时接收元素（dict 接收 key）；2 个参数时 list / string / bytes /
set / deque / heap / generator 接收 `(index, value)`，dict 接收
`(key, value)`。回调里的 `break` / `continue` 不可用，`return` 只退出回调。

### 5. `{}` 既是空字典也是空块

- 表达式位置：`let d = {};` 是空 dict；
- 语句体位置：`if x {}` 是空块；
- 需要明确的空块可以写 `{ ; }`；
- 非空 dict 字面量是 `{"a": 1}`，注意它和代码块长得一样，条件中要加括号。

### 6. match 是表达式

```ski
import std;
func describe(n) {
  return match n {
    case 0 => "zero";
    case 1 | 2 => "small";
    default => "other";
  };
}

std.console.write_line(describe(2));
```

- 表达式 arm 以 `;` 结尾，块 arm 不用；
- 没有 `default` 且没有覆盖所有情况时，运行时报
  `match: no arm matched`；
- 多值 subject 写 `match (a, b) { case [1, 2] => ...; }`。

### 7. struct 和 enum

```ski
import std;
struct Point {
  x: int;
  y: int;

  func length_sq(self) -> self.x * self.x + self.y * self.y;
}

impl Point {
  func sum(self) -> self.x + self.y;
}

let p = Point { x: 3, y: 4 };
std.console.write_line(str(p.length_sq()));
```

- 构造用 `Point { x: 1, y: 2 }`；字段有默认值时可写 `Config {}`；
- 方法可以直接写在 `struct` 中，也可以用 `impl Type` 追加；两者共享方法表，
  同名重复报 `method repeated <name>`；
- 方法第一个参数必须是显式 `self`，调用时写 `p.method()`；
- enum 变体也是结构体风格：`Event.Msg { text: "hi" }`、`Event.Timeout`；enum
  方法仍只写在 `impl Event` 中；
- `with` 是普通标识符，可作变量名或字段名；`struct Name with Protocol` 简写不存在；
- struct 是 copy-on-write 值语义，方法内改 `self` 不会改调用方原值。

### 8. 字符串没有插值

```ski
import std;
let name = "ski";
std.console.write_line("hello, " + name);
std.console.write_line("n=" + str(42));
```

`+` 用于数值加法、字符串/char 拼接和 list 拼接。数字、bool、list 等和
string 混合拼接时先套 `str()`，否则报 `cannot add string and int`。

- `string` 是原生 UTF-8 文本值（不可变），`length()` / 下标按 UTF-8 码点计数，`s[0]`
  返回 `char`；需要字节操作时用 `bytes`；
- 字符串比较 / 拼接不会自动归一化；Unicode 归一化与大小写折叠显式调用
  `std.unicode.normalize` / `is_normalized` / `casefold`。

### 9. dict 缺 key 会直接报错

```ski
import std;

let d = {"a": 1};
std.console.write_line(str(std.dict.has(d, "a")));
std.console.write_line(str(std.dict.get(d, "b", 0)));
```

`d["missing"]` 报 `runtime error: key not found`。需要默认值时用
`std.dict.get(d, key, default)`，需要判断存在性用 `std.dict.has(d, key)`。

### 10. 错误处理

```ski
import std;
func parse_positive(text) {
  let n = int(text);
  if n <= 0 {
    std.error.fail!("must be positive: " + str(n));
  }
  return n;
}

let n = parse_positive("0") on error(e) {
  std.console.write_line("bad input: " + str(e));
  std.error.recover!(0);
};

std.console.write_line(str(n));
```

- `std.error.fail!(expr);` 抛出错误，`std.error.fail!();` 抛出空错误；
- `do { ... } on error(e) { ... }` 捕获错误；
- handler 必须以 `recover`、`pass` 或 `fail` 结尾；
- `std.error.recover!(expr);` 的值成为整个 `on error` 表达式的值。

## 向量化 Tensor

`tensor` 是内建 COW 类型，必须显式 `import std.tensor;` 使用 API（`std` 默认根可见不代表其子模块无需导入）：

```ski
import std;
import std.tensor;

let a = std.tensor.from_list([1, 2, 3, 4], std.tensor.DType.I32);
let mask = std.tensor.gt(
  a, std.tensor.full([4], 2, std.tensor.DType.I32));
println(str(std.tensor.to_list(std.tensor.masked_select(a, mask)))); // [3, 4]
```

- dtype 用枚举 `std.tensor.DType.*`：`F32` / `F64` / `I8` / `I16` / `I32` / `I64` /
  `U8` / `U16` / `U32` / `F16` / `BF16` / `C64` / `C128`；默认 `F64`；
- `tensor` 本身不支持下标语法；读取/修改用 `std.tensor.get` / `set` / `to_list` 等函数；
- `slice` / `transpose` 返回共享视图，`reshape` 仅支持连续或去掉长度 1 轴，否则报
  `tensor.not_contiguous`；`contiguous()` / `astype()` 显式复制；任何写入返回新 tensor（COW）；
- 常用入口：`zeros` / `full` / `from_list` / `from_raw_bytes`、`add/sub/mul/div/matmul`、
  `sum/mean/min/max/argmax/argmin`；T0–T5 通用接口包括 `from_raw_bytes/to_raw_bytes`、
  `eq/ne/lt/le/gt/ge`、`logical_and/or/not`、`isnan/isinf/isfinite`、`masked_select`、
  `where`、`nonzero`、`scatter/index_put`、`unique/searchsorted`、`pad/flip/roll/tile/stack/unbind`；
- 连续 `f32/f64` 的逐元素数学、比较/逻辑与 `any/all/count_nonzero` 走 AVX2/NEON SIMD；
  `SKI_SIMD_LEVEL=scalar` 或 `SKI_SIMD=OFF` 可强制标量参考；非连续视图和其他 dtype 走标量；
- `std.linalg` / `std.matrix` 提供 Vector / Matrix 包装和线性代数算法；矩阵计算可用
  `std.tensor.matmul`，可选 OpenBLAS 插件用 `std.tensor.set_backend("matmul", "openblas.matmul", {"dtype": std.tensor.DType.F64})`
  按 dtype 限定覆盖，不要用泛型覆盖误伤复数/整型；
- 查具体函数和行为：`grep -n 'std\\.tensor\\.' docs/stdlib.md | head`。

## Fiber 与并发

```ski
import std;

func work(n) {
  std.task.sleep(10).wait();
  return n * 2;
}

let t = launch work(21);
println(str(t.wait()));       // 42

let total = std.task.scope(func() {
  let a = launch work(1);
  let b = launch work(2);
  return a.wait() + b.wait();
});
println(str(total));          // 6
```

- `launch f()` 启动 task，返回 `task[T]`；`t.wait()` / `std.task.wait!(t)` 等待；
- `await f()` 等价于 `std.task.wait!(launch f())`；`await` 后必须是调用表达式，
  对已有 task 用 `t.wait()`；`launch f().wait()` 因后缀优先级启动的是 `f().wait()`；
- `std.task.scope(fn)` 等待所有未 detach 的子任务并传播错误；顶层 `launch` 默认 detached；
- `std.thread.Channel` 返回有方向端点对（有界/无界/rendezvous lane，`select` / `broadcast`）；
  跨线程仅传 data-only 值快照，不共享可变值；显式共享用 `std.thread.Shared`（不可变 copy-out
  `get()` / `load()`）或 `std.thread.Locked`（`lock!` / `lock_as!` / guard / `wait` / `notify`）；
- `*_async` 是普通函数，返回同步版本的值类型；只能在 fiber 内通过 `launch` / `await` 调用，
  fiber 外直接调用报 `async.requires_fiber`；HTTP/IO 等调用见 `docs/stdlib.md`；
- 服务端 `std.server.new` 的 `model` 用 `std.server.Model.Fiber` / `Threads` / `Processes`；
  `protocol` 保持字符串以支持自定义协议；`std.http.server` 是 HTTP 兼容入口。

## 模块、包与 AOT `.skim`

- 文件包：`package name { ... }`（文件名 `name.ski`），`export` 控制公共可见性；
  入口脚本包固定为 `main`，可省略；`include` 只展开声明；
- 模块：`module.ski` 清单声明公共导出并支持内部包；第三方包：

  ```bash
  ski mod init
  ski get module/path@version
  ski mod verify
  ski mod tidy
  ```

  依赖记录在 `ski.mod` / `ski.sum`，按 MVS 解析并用缓存/锁校验；`/vN` 支持不兼容
  major 并存；`std` 是语言级默认根，其他包用 `import "package/path" as name;`；
- 原生扩展：`std.ffi` 提供 libffi 绑定；tensor 插件通过 `ski_tensor_plugin`；
  CUDA/Metal 等 device backend 通过 `ski_device_backend`；
- AOT / 应用包（默认 `.skim` 是字节码应用镜像；可选 `--level=native`）：

  ```bash
  ski image build app.ski -o app.skim                       # 平台无关字节码镜像
  ski image build app.ski -o app_native.skim --level=native # LLVM native 镜像（自动加平台标记）
  ski image inspect app.skim
  ski image verify app.skim
  ski image run app.skim
  ski image pack app.ski -o app_bytecode --level=bytecode   # 输出 app_bytecode-<os>-<arch>/ 目录
  ski image pack app.ski -o app_native --level=native       # 输出 app_native-<os>-<arch>/ 目录
  ski image pack app.skim -o app                            # 省略 level 时按镜像推断
  ```

  - 默认字节码镜像可跨平台生成/运行，不依赖 LLVM；`.skibc` 字节码缓存按平台隔离；
  - `--level=native` 构建时调用 `opt`、`llc`，要求镜像内全部 Proto 可 lowering（编译器生成的字节码路径已全部覆盖），损坏或非法字节码在构建期报错；生成的原生对象作为 provider 嵌入 `.skim`，文件名自动带 `<os>-<arch>` 平台标记（如 `app-linux-x86_64.skim`）；`ski` 运行时内置对象加载与重定位，不依赖 `ld.lld` 等第三方链接器；缺少 native provider / entry 时直接报错，不回退 VM；需要本机 LLVM 工具链，产物绑定目标平台 / ABI；
  - `image pack` 可直接接收 `.ski` 源文件并一步生成字节码版或 native 版 standalone；`-o <名字>` 生成 `<名字>-<os>-<arch>/` 目录，目录内包含 `<名字>` 可执行文件和所需共享库；纯 `.skim` 镜像遇到 native module 直接构建失败，standalone 会自动收集 native module 及依赖；`--level=bytecode|native`，旧参数不再兼容；
  - 默认启用严格 VM 回退检查；`SKI_AOT_STRICT=report` 保留给严格语料扫描做诊断，`tools/native_strict_scan.py` 做全语料扫描；
  - `SKI_PROFILE=embed|app|full` 用于运行时裁剪；`ski_bytecode_runtime` 与 `ski_native_runtime` 与 `ski` 一同构建、一同安装，供 `ski image pack` 自动选择。

## 常见报错速查

| 现象 | 原因 / 修复 |
|---|---|
| `syntax error: unexpected end of line`，指向 header 末尾 | 省略括号的控制头后 `{` 写到了下一行；把它移到 header 同一行 |
| `syntax error: opening brace must be on the same line as its header` | 省略括号的 `if` / `while` / `for` 头部要求 `{` 与头部同一行 |
| `syntax error: unexpected built-in function` | 省略条件括号后写了单语句 body，或 for-in 后直接写语句；改用 `{ ... }` |
| `runtime error: cannot add string and int` | 字符串拼接里混入了非字符串，套 `str()` |
| `runtime error: operator in is not defined for ...` | `in` / `not in` 只支持内置容器、string、bytes；tensor/用户类型改用 `std.list.contains` 或迭代 |
| `runtime error: operator in: ...` | dict/set 的 key 不可哈希或类型不支持；先确认 key 类型 |
| `runtime error: key not found` | dict 没有该 key；用 `std.dict.get` / `std.dict.has` |
| `runtime error: two-variable for-in requires dict, got list` | list 不能用 `for i, x in xs`；用 `std.iter.for_each` |
| `runtime error: match: no arm matched` | match 未穷尽且没有 `default` |
| `runtime error: cannot assign to constant` | 给 `const` 重新赋值 |
| `runtime error: symbol not found X` | 名字拼错；`std.*` 默认可见；迁到 `examples` 的包（如 `lru`、`fsm`、`graph`、`auth`）仍需显式 import |
| `tensor.dtype_mismatch` / `tensor.shape_mismatch` | 运算前检查两 tensor 是否同 dtype / 同 shape |
| `tensor.rank` / `tensor.index` / `tensor.not_contiguous` | 检查 rank / 索引范围；reshape 需连续或去掉长度 1 轴 |
| `async.requires_fiber` | `*_async` 只能在 fiber 内用 `launch` / `await` 调用 |
| `cannot assign to ...` / `requires a writable variable` | 从左值赋值，或把结果赋回变量/字段/下标；`ref` 目标用 `std.ref.set` |

## 查标准库，不要猜

模块和函数很多，先查再写：

```bash
grep '^std\.dict\.' docs/stdlib.md
grep -n '^std\.' docs/stdlib.md | head -50
grep -n 'std\.iter' docs/stdlib.md SYNTAX.md
```

也可以看 `src/interpreter/std_namespace.cpp` 和
`src/interpreter/package.cpp` 的注册表。`std.*` 默认可见；其他包按模块清单显式
导入。模块清单在 `docs/stdlib.md` 的「模块：」代码块中。

## 语法地图（SYNTAX.md）

| 内容 | 章节 |
|---|---|
| 注释、空白、换行 | §1.3–1.4 |
| 整数/浮点/字符串/字符/bytes/null | §2 |
| 真值规则 | §3 |
| 算术、比较、成员测试、逻辑、三元、索引、切片、lambda | §4 |
| 变量与类型标注 | §5.2 |
| if / while / do while | §5.3–5.4 |
| for / for-in / `std.iter.for_each` | §5.5 |
| switch | §5.6 |
| match | §5.7 |
| 错误处理 | §5.10 |
| 函数、默认参数、可变参数 | §5.11 |
| struct / impl / proto | §5.12 |
| enum | §5.13 |
| package / import / std | §6 |

## 交付前检查

- [ ] 用 `ski -` 或实际文件跑过，退出码为 0；
- [ ] 采用紧凑 K&R 风格；省略括号的控制头 `{` 与头部同一行；
- [ ] 省略条件括号时，body 用了 `{ ... }`；
- [ ] for-in 没写 `let`，双变量 for-in 只用于 dict；
- [ ] 字符串拼接里的非字符串都套了 `str()`；
- [ ] dict 可疑 key 用了 `std.dict.get` / `std.dict.has`；
- [ ] Tensor 代码显式导入了 `std.tensor`，dtype 使用 `std.tensor.DType.*` 且输入 shape 一致；
- [ ] 异步/并发代码在 fiber 内用 `launch` / `await`，没有把 `*_async` 当同步函数在顶层裸调；
- [ ] 包/模块路径、入口包名和 `ski.mod` 依赖关系明确；
- [ ] 用到的 `std.*` 函数在 `docs/stdlib.md` 中存在；`std` 默认可见，其他包已显式导入。
- [ ] 需要 AOT/应用包时用 `ski image build` / `ski image run` / `ski image pack`；级别统一用 `--level=bytecode|native`，需要原生代码时确认本机有 `opt` / `llc`，默认字节码镜像保持跨平台可移植。
