# Ski 语法参考

[English](SYNTAX.en.md) | 中文

本文描述当前实现的语言语法、求值语义和必要的运行时约定。标准库函数清单、
参数、错误和示例统一见 [标准库指南](docs/stdlib.md)；入门内容见
[教程](docs/tutorial.md)。本文不重复标准库 API 细节。

## 目录

1. 词法
2. 字面量
3. 类型与真值
4. 表达式
5. 声明
6. 宏
7. 语句与控制流
8. 并发：launch / await / task
9. 包、导入与 module
10. FFI 声明
11. 标准库索引
12. 值语义与对象生命周期
13. 错误与退出码
14. 当前不支持

## 1. 词法

### 1.1 标识符

标识符首字符必须是 Unicode `XID_Start` 字符或下划线 `_`；后续字符必须是 Unicode `XID_Continue` 字符、下划线 `_` 或 ASCII 数字 `0-9`。

```text
let 变量 = 1;
let café = 2;
let λ = 3;
let foo变量 = 4;
```

- 标识符区分大小写；
- 当前使用 Unicode 16.0.0 的 `XID_Start` / `XID_Continue` 数据；
- 关键字和内置函数名仍只识别 ASCII；
- 源码默认按 UTF-8 读取；UTF-16/UTF-32 BOM 会自动转码，无 BOM 时可用 `--encoding NAME` 指定；转码后必须是合法 UTF-8；
- 标识符只使用源码中的字面 UTF-8 字符，不支持 `\u` / `\u{...}` 转义；
- 非 ASCII 标识符按 NFC 归一化（不做 NFKC），规范等价写法视为同一标识符；字符串可通过 `std.unicode.normalize` 显式归一化；
- 函数形参、变长参数名以及类型标注中的用户类型名使用与普通变量相同的标识符规则。

例如，`if` 是关键字，但 `if变量` 和全角的 `ｉｆ` 都是合法标识符；`😀`、`。` 等非 `XID` 字符不能出现在标识符开头。

### 1.2 关键字

```text
let const func yield defer
if else while do for
switch case default
struct impl proto
return break continue goto
null true false
```

`on` / `error` 不是全局保留字：它们只在 `do { ... } on error(e) { ... }` handler
位置作为 contextual keyword（保留 `%prec ON` 的绑定规则）；其他位置仍是普通
标识符，可声明为变量、字段名或类型名。日志宏使用规范路径
`std.log.log!(error, ...)`；`error!` 只有用户自定义宏时才会解析。

`as` 也不是全局保留字：它只在表达式之后（cast）、import 别名与模式绑定
（`case P as p`）位置作为 contextual keyword；其他位置可作为变量、字段或宏名。

`ref` 只在 `ref(x)` 转换、`ref Point { ... }` 字面量和 `ref T` 类型前缀位置作为
contextual keyword；其他位置可作为变量、字段或宏名。

`weak` 只在 `weak T` 类型前缀位置作为 contextual keyword；其他位置可作为变量、
字段或宏名。

`is` 只在 `expr is T`、`expr is not T` 与 `case is T` 类型测试位置作为
contextual keyword；其他位置可作为变量、字段、类型名或宏名。函数类型签名仍
不允许出现在 `is` 右侧。`is not` 是固定搭配，等价于 `!(expr is T)`。

`and` / `or` / `not` 是运算符位置的 contextual keyword：`a and b` / `a or b`
分别等价于 `a && b` / `a || b`，`not a` 等价于 `!a`。`a in b` / `a not in b`
是成员测试及其否定，`not in` 固定成对；`a is not T` 等价于 `!(a is T)`。
它们在声明名、字段名、函数参数、调用实参等普通名字位置仍是标识符，例如
`let not = 1;`、`obj.in`、`f(and)`。`in` 在 `for` 头部的循环变量列表后仍只作
分隔符；表达式 `a in b` 的成员测试语义见 4.2。

`def` 已不再使用，匿名/命名函数统一使用 `func`。

等待 task 使用内置宏 `std.task.wait!`（`std.task.wait!(t)` 或 `std.task.wait! t`，
展开为 `t.wait()`）；裸 `wait` 只是普通标识符。`launch`、`await` 仍是表达式起始
contextual keyword，不是全局保留字：`launch f()` 启动 task，`await f()` 等价
`std.task.wait!(launch f())`。详见任务章节。

`do` 既用于 `do { ... }` 块表达式，也用于 `do { ... } while (...)` 循环；`@` 后跟标识符仍是装饰器。

协议类型声明关键字为 `proto`，属于全局保留字（`proto Drawable`）。
`std.meta.type_info` 等反射结果的 kind 字符串为 `"proto"`。

`std` 是语言级默认根绑定，无需 `import std;` 即可使用；显式 `import std;` 仍然
合法且幂等。默认只提供 `std` 这个根名字，不等于 `import std.*`：不会把
`std.list` / `std.math` / `std.type` 等模块或其中的函数展开到全局，具体功能一律
通过 `std.*` 访问。这样新增标准库 API 不会隐式改变已有脚本的全局空间。
默认裸值是语言级固定白名单，目前只有 `list` / `dict` / `tuple` / `pair` /
`input` / `print` / `println`；新增 std 函数不扩大这份白名单。`len` / `iter!`
已完全移除，`range` 与类型内省使用规范路径 `std.utils.range`、
`std.type.kind_of` / `std.type.name` / `std.type.package_name` /
`std.type.module_name` / `std.type.source`。
容器长度用 `x.length()` 或 `std.list.length(x)` 等规范路径，迭代器用
`x.iter()` 或 `std.iter.*`；`deque` / `heap` / `set` 保留 `size()` 与
`std.*.size` 兼容别名。tuple / pair 也支持 `(t).length()` / `std.*.length(t)`
与 `(t).iter()` / `std.*.iter(t)`。
裸 `list(x)` / `dict(x)` / `tuple(x)` 等价于 `std.list.new(x)` /
`std.dict.new(x)` / `std.tuple.new(x)`；`pair(a, b)` / `pair([a, b])` 等价于
`std.pair.new(...)`，要求恰好两个元素；
类型注解里的 `list[T]` / `dict[K, V]` 始终按独立的类型命名空间解析。
`int` / `float` / `bool` / `str` / `char` / `byte`
目前仍由类型命名空间处理。`str` 在类型位置是 `string` 的短别名，两者是同一个
类型；规范类型名与诊断、反射输出统一为 `string`。值位置只有转换函数 `str(x)`，
`string` 不是值。

抛出、恢复与传播错误使用内置宏 `std.error.fail!` / `std.error.recover!` /
`std.error.pass!`；裸 `fail` / `recover` / `pass` 只是普通标识符。
`on` / `error` 已按 handler-scoped contextual 处理：
`std.log.log!(error, ...)` 是日志宏的规范路径，`: error` 走类型命名空间，`.error` 是普通字段。
`postfix` 只在紧接 `macro` 时作为宏声明修饰符；其他位置仍是普通标识符，
例如 `let postfix = 1;`。相关规则见本文“宏”章节。

### 1.3 注释

```text
// 单行注释
/* 块注释，可以跨行 */
```

`//` 注释到行尾结束；`/* ... */` 注释可以跨行、不嵌套，内部换行不作为语句分隔。`ski fmt` 会把 `//` 固定在行尾，让 `/*` 另起一行，并让 `*/` 后若有内容也另起一行。

### 1.4 空白和换行

- 空格、Tab、CR 会被忽略；
- 在 `()`、`[]`、`{}` 内部，换行会被忽略，因此可以多行书写表达式和字面量；
- 提倡紧凑 K&R 风格：`{` 跟头部同行。唯一强制要求是省略括号的控制头（`if cond`、`while cond`、`for x in xs`）的 `{` 必须与头部在同一行（见 7.2）；进入 `{}` 之后可以自由换行；
- 在括号外的换行通常表示语句结束；
- 有 `> ` 提示符的交互模式（终端或 `ski -i`）中，头部之后遇到换行就结束当前语句，**不会**等待下一行的 `{`；例如 `if (true)` 单独一行会报错，下一行才写 `{ ... }` 会被当成新的作用域块。没有提示符时（脚本文件、管道输入）会吞掉这个换行，允许 `{` 写在下一行；
- 同级语句可以用分号分隔；
- 脚本第一行的 `#!` shebang 会被跳过；
- 文件开头会按 BOM 识别 UTF-8 / UTF-16 / UTF-32 并转成 UTF-8；
- 没有 BOM 时默认 UTF-8，也可以用 `--encoding NAME` 显式指定其它编码。

## 2. 字面量

### 2.1 整数

```text
123
0
-42
0xff
0XFF
0b1010
0o17
1_000_000
0xFF_FF
```

整数是 64 位有符号整数。十进制整数字面量超出 `int64` 范围时会按浮点数解析；`0x` / `0b` / `0o` 字面量超出 `int64` 范围会报词法错误。

进制前缀大小写均可：`0x` / `0X`（十六进制）、`0b` / `0B`（二进制）、`0o` / `0O`（八进制）。十六进制数字也支持大小写。

数字之间可以用 `_` 分隔，例如 `1_000_000`、`0b1010_0101`。下划线只能出现在两个数字之间，不能连续、不能出现在末尾，也不能紧跟在进制前缀、小数点或指数符号之后。

### 2.2 浮点数

```text
1.0
1.
.5
1e3
1E+3
1.5e-2
1_000.5_5
1.5e1_0
```

浮点字面量支持小数和科学计数法；指数部分可带 `+` / `-` 符号。小数部分和指数部分同样可以用 `_` 分隔数字，规则与整数一致。

`int`（以及可隐式转 `int` 的 `byte` / `char`）可以隐式转换为 `float`（标注变量、函数参数/返回值、struct 字段等）；`float` 转 `int` 必须使用 `int(x)`，对流的小数部分按 C 语言默认语义向零截断。

### 2.3 字符串

```text
"hello"
"line\nnext"
"tab\there"
```

支持的转义：

```text
\n
\t
\r
\\
\"
\'
```

字符串按 UTF-8 解释，内部不能包含 NUL 字节。二进制数据请使用 `bytes`。

原始字符串写作 `r"..."`，不做转义处理，适合正则表达式和路径：

```text
r"\d+\s"        // 字面的 \d+\s
r"a""b"         // 双引号写成两个：a"b
```

未知转义（如普通字符串里的 `"\d"`）会丢弃反斜杠，因此正则请使用原始字符串。原始字符串同样不能跨行。

### 2.4 字符

```text
'a'
'你'
'\n'
'\u0041'
'\u{1F600}'
```

`char` 表示一个 Unicode 标量值。

规则：

- 字符字面量使用**单引号**；
- 支持 `\n`、`\t`、`\r`、`\\`、`\'`、`\"`、`\0`、`\uXXXX`、`\u{...}`；
- 必须恰好包含一个字符；
- 空字符、多个字符、代理区 `D800..DFFF`、超过 `0x10FFFF` 都会报错；
- `(char).length()` 为 `1`；
- 字符串下标和 `for ... in` 字符串返回 `char`；
- `char` 可以与 `string` 拼接，例如 `'a' + "bc"`；
- `int(char)` 得到码点，`str(char)` 得到单字符字符串，`char(int)` / `char(string)` 构造字符；
- `char` 可隐式转换为 `int`（码点）；`int` 转 `char` 必须使用 `char(i)`，超出 Unicode 标量范围或代理区报错；
- `std.bytes.from_char(c)` 得到 UTF-8 字节，`std.bytes.to_char(b)` / `char(b)` 从恰好一个 UTF-8 字符还原；
- `byte` 可隐式转为 `char`；`char` 转 `byte` 用 `byte(c)`，码点超出 `0..255` 报错；
- JSON 编码为单字符字符串。

### 2.5 字节值 byte

```text
byte(0)
byte(65)
byte(255)
let b: byte = 255;      // 0..255 的整数字面量可直接赋给 byte 目标
b = 10;
```

`byte` 表示一个 `0..255` 的无符号字节值。

规则：

- 在期望 `byte` 的位置（标注变量、函数参数/返回值、struct 字段、可空 `byte?` 等）可以直接写 `0..255` 的整数字面量；超出范围报错，非字面量 `int` 仍需要显式 `byte(x)`；
- `byte` 赋值给 `int` 允许隐式转换，转换结果为 `int`（变量、参数、返回值、struct 字段均适用）；
- `int` 赋值给 `byte` 必须使用 `byte(x)`；负数或超出 `0..255` 会报错；
- `byte` 可以隐式转换为 `char`，码点等于字节值（用于 ASCII 值处理）；`char` 转 `byte` 必须使用 `byte(c)`，码点超出 `0..255` 报错；也支持显式 `char(byte)` 与 `byte(char)`；
- `int(byte)` 取回 `0..255`；
- `byte` 支持 `int` 的全部运算符：`+ - * / % ** & | ^ << >> >>> ~`、一元 `-`、`++ --` 以及复合赋值；
- `byte` 与 `byte` 运算结果仍为 `byte`，按 8 位无符号数计算并在溢出时截断到低 8 位（模 256）；`byte` 与 `int` 混合运算提升为 `int`；`byte` 与 `float` 混合运算提升为 `float`；
- `byte` 的一元 `-` 和 `~` 仍为截断后的 `byte`；
- 复合赋值和 `++ --` 按左值类型存储：左值为 `byte` 时结果截断回 `byte`（例如 `b += 1`、`b++` 回绕）；普通二元 `b + 1` 是 `int`，赋值回 `byte` 需要 `byte(...)` 或使用复合赋值；
- 比较运算可以用于 `byte` 与 `int` / `float`，按无符号数值比较；
- 左操作数为 `byte` 时移位次数必须在 `0..7`；左操作数为 `int` 时移位次数在 `0..63`；`byte` 与 `byte` 移位结果截断到 `byte`，混合提升为 `int`；
- `byte ** byte` 的非负指数结果为按 256 取模的 `byte`，混合 `**` 提升为 `int`；负指数与 `int` 一样返回 `float`；`**=` 对 `byte` 目标禁止负指数；
- `byte` 可以作 dict key、`switch` 值；
- JSON 编码为整数；
- `bytes[i]` / `std.bytes.get` 返回 `byte`；赋值给 bytes 下标时接受 `byte` 或 `0..255` 的 `int`。

### 2.6 null

```text
null
```

`null` 是正常值，不等于“错误”。没有 `return` 的函数和 `print` / `println` 返回 `null`。

### 2.7 列表

```text
[]
[1, 2, 3]
[1, [2, 3], "x"]
```

列表字面量允许尾随逗号。函数参数和调用参数也允许尾随逗号；字典字面量不允许。
`std.list.new()` 返回空列表，`std.list.new(x)` 从任意可迭代对象复制元素；
裸 `list()` / `list(x)` 是默认绑定，等价于 `std.list.new()` / `std.list.new(x)`。

### 2.8 字典

```text
{"x": 1, "y": 2}
{1: "one", 2: "two"}
```

空字典可以直接使用 `{}`，也可以使用 `dict()` / `std.dict.new()`；单参数形式
`dict(x)` / `std.dict.new(x)` 从 dict 或 pair 序列构造：

```text
{}
dict()
std.dict.new()
dict({"a": 1})
std.dict.new([["a", 1]])
```

`{}` 在表达式/值位置表示空字典；在控制流、函数体或 `->` 后的块体位置表示空代码块：

```text
let d = {};      // 空字典
if (x) {}        // 空代码块
func f() {}      // 空函数体
while (x) {}     // 空循环体
let g = () -> {}; // 空 lambda 块体，返回 null
```

需要显式的空代码块时也可以写 `{ ; }`。空字典可以跨行书写，也可以包含注释：

```text
let d = {
  // empty dict
};
```

字典 key 只允许：

```text
int / float / bool / string / char / byte / bytes / null
```

`NaN`、`list`、`dict`、`struct`、`enum`、`function` 等不能作为 key，会报错；整数值 float 与同值 int 视为同一个 key，`-0.0` 规范化为 `0.0`。

- key 按值相等比较；
- 字典保持插入顺序；
- 删除后重新插入同一个 key 会排到末尾；
- 大字典内部使用哈希索引，但遍历、`keys`、`values`、`items`、`print`、JSON 始终按插入顺序。

### 2.9 bytes

`bytes` 没有字面量，通过内置函数创建：

```text
import std;
std.bytes.from_string("abc")
std.bytes.from_hex("00ff10")
std.fs.read_bytes("data.bin")
```

`bytes` 可以包含任意字节，包括 `0x00`。

### 2.10 函数值

命名函数和匿名函数都是一等值：

```text
func add(a, b) { return a + b; }
let double = func(x) { return x * 2; };
```

## 3. 类型和真值

当前类型：

```text
int
float
bool
string
bytes
tensor
list
dict
struct
method
function
builtin
userdata
result
null
```

布尔字面量：

```text
true
false
```

真值规则：

- 假：`null`、`false`、`0`、`0.0`、空字符串、空 bytes、空 tensor、空列表、空字典；
- 真：其他值，包括 `true`、非空 tensor、struct、方法值、函数、内置函数和 userdata（例如文件句柄）。

`bool(x)` 按真值规则转换为 `true` / `false`。`str(true)` 得到 `"true"`，`int(true)` 得到 `1`，`float(false)` 得到 `0.0`。类型标注中 `str` 与 `string` 等价（`let a: str = "x"` 和 `let b: string = a` 可以互相赋值），但只有 `str(x)` 是转换函数。

## 4. 表达式

### 4.1 算术

```text
1 + 2
3 - 4
5 * 6
7 / 2
7 % 2
2 ** 10
2 ** -1
-2 ** 2
```

规则：

- `int` 与 `float` 混合运算提升为 `float`；`byte` 与 `byte` 结果为按 8 位无符号截断的 `byte`，`byte` 与 `int` 混合提升为 `int`，`byte` 与 `float` 混合提升为 `float`；
- 整数除法向零截断；
- 整数取模结果符号随被除数；
- 浮点取模使用 `fmod` 语义；
- 除零和模零会报运行时错误；
- `**` 右结合，优先级高于一元负号；`-2 ** 2` 等价于 `-(2 ** 2)`；
- `**` 在 `int, int` 且指数非负时返回 `int` 并使用精确整数幂；其它情况返回 `float`；
- `2 ** -1` 返回 `float 0.5`；`0 ** -1` 报运行时错误；`(-1) ** 0.5` 返回 `nan`；
  需要复数主值时显式构造 `Complex`：`complex.new(-1.0, 0.0) ** 0.5` 或
  `(-1.0) ** complex.new(0.5, 0.0)`；`number ** number` 不做隐式复数延拓；
- `**=` 对显式 `int` 目标禁止负指数并报错；显式 `int` 目标带 `float` 指数是类型错误；
- 未标注的推断绑定可以经 `**=` 变为 `float`，与 `+=` 的行为一致；
- 整数 `**=` 溢出会报错；
- `+` 支持字符串拼接和列表拼接；`string * int` / `int * string` 重复字符串，
  次数小于等于 0 时得到空串（等价于 `join` 出对应个数的副本）；
- 静态已知的用户 struct/enum 可以通过 `op_add` / `op_sub` / `op_mul` /
  `op_div` / `op_mod` / `op_bitand` / `op_bitor` / `op_bitxor` / `op_shl` /
  `op_shr` / `op_ushr` 重载对应运算符；表达式在类型检查期改写为普通方法调用，
  内置类型不受影响。二元 `**` 暂不支持用户运算符重载（复合 `**=` 在类型定义
  `op_pow` 时可用）；`++` / `--` 通过 `op_inc` / `op_dec` 重载。

```text
struct Counter {
  value: int;
  func op_add(self, rhs: Counter): Counter {
    return Counter { value: self.value + rhs.value };
  }
}

let c = Counter { value: 1 } + Counter { value: 2 };
```

### 4.2 比较

```text
a == b
a != b
a <> b
a < b
a <= b
a > b
a >= b
```

- `==` / `!=` 支持所有类型；
- 大小比较只支持数值（含 `byte`）之间或字符串之间；
- 所有比较运算返回 `bool`；
- `<>` 是 `!=` 的别名；
- 静态已知的用户 struct/enum 可以通过 `op_eq` 重载 `==` / `!=`，通过
  `op_cmp` 的符号重载 `<` / `<=` / `>` / `>=`；表达式在类型检查期改写为
  普通方法调用或与其返回值的比较，内置类型不受影响；
- 比较运算符不能连续使用，例如 `a < b < c` 是语法错误。

```text
struct Counter {
  value: int;

  func op_eq(self, rhs: Counter): bool {
    return self.value == rhs.value;
  }
  func op_cmp(self, rhs: Counter): int {
    return self.value - rhs.value;
  }
}

let a = Counter { value: 1 };
let b = Counter { value: 2 };
a == b    // false
a < b     // true
```

`op_eq` 必须返回 `bool`，`op_cmp` 必须返回 `int`（负数 / 0 / 正数）。
`std.list.sort` / `std.list.sort_desc` 和 `std.math.min` / `std.math.max` 在全部
参数为 Comparable 用户值时也会调用 `op_cmp`。自定义相等不改变 dict/set key 判定、
`list.contains` 或模式匹配；这些路径仍使用各自的既有相等逻辑。

#### 成员测试：`in` / `not in`

```text
a in b
a not in b
```

- `in` 返回 `bool`，`not in` 是固定搭配，等价于 `not (a in b)`；
- `list` / `pair` / `tuple` / `deque` / `heap` 按元素结构值相等线性查找（与
  `std.list.contains` 相同；自定义 `op_eq` 不改变该路径）；
- `dict` 检查 key 是否存在，`set` 检查成员，使用与 `dict.has` / `set.has` 相同的
  key 判定与哈希规则；不能作为 key 的值会报错；
- `string` 左侧可以是 `string`（子串）或 `char`（该字符是否存在）；
- `bytes` 左侧可以是 `bytes`（子串）或 `byte`（该字节是否存在）；
- 其他容器（例如 `tensor`、用户 struct/enum）报
  `operator in is not defined for ...`，用户类型可先用 `std.list.contains` 或
  `iter()` 自行实现；
- `for x in xs` 中的 `in` 是循环语法分隔符，与表达式成员测试不冲突。

### 4.3 逻辑运算

```text
a && b
a || b
!a

a and b
a or b
not a
```

- `&&` / `||` / `!` 与关键字形式 `and` / `or` / `not` 完全等价，返回 `bool`，
  并短路求值；`not` 与 `!` 优先级相同；
- 真值规则见上一节；关键字形式是 contextual keyword，名字位置仍可作为标识符。

### 4.4 位运算

```text
a & b
a | b
a ^ b
~a
a << b
a >> b
a >>> b
```

- 只支持整数（`byte` 支持全部位运算：`byte` 与 `byte` 结果截断到低 8 位，与 `int` 混合提升为 `int`；左操作数为 `byte` 时移位次数 `0..7`，为 `int` 时 `0..63`）；
- `|` 与 `&` 另有集合形式；这是有意保持的最小集合，其他组合不支持：
  - `enum | enum`（同一 enum 类型）生成按插入顺序排列的 `set`；不同类型报错；
  - `set | value` / `value | set` 插入元素，`set | set` 求并集；
  - `set & set` 求交集，`set & value` 保留等于该值的成员；
  - `enum & enum`、`enum ^ enum`、`set - set`、`set ^ set`、`dict | dict` 都不支持；
    需要时先转成 `set` 或使用 `std.set.union` / `std.set.intersect` /
    `std.set.difference`；
  - `^` 仍只支持整数；
- 移位次数必须在 `0..63`；
- 按 64 位整数处理；
- `>>` 是算术右移，负数补 1；
- `>>>` 是逻辑右移，把左操作数按 64 位无符号位模式右移；`x >>> 0` 保持原位模式，`x >>> n`（n > 0）结果一定非负。

### 4.5 三元表达式

```text
condition ? when_true : when_false
```

示例：

```text
x > 0 ? "positive" : "non-positive"

1 ? 2 : 3                 // 2
0 ? 2 : 3                 // 3
0 ? 1/0 : 5               // 5，未选中的分支不会求值
```

- 条件按真值规则判断；
- 只求值被选中的分支；
- 右结合，可以嵌套：`a ? b : c ? d : e` 等价于 `a ? b : (c ? d : e)`；
- 优先级低于 `||`，高于赋值；
- `?` 后（忽略空白与注释）跟表达式起始 token 时按三元解析，否则按可空类型后缀解析：
  `x is T ? a : b`、`x is T?`、`x is T? ? a : b` 都合法；需要强制可空时写
  `x is (T?)`。函数返回类型中的 `?` 始终是可空后缀，不受此规则影响。

### 4.6 索引和字段

```text
a[0]
d["key"]
obj.field
a[0][1]
d["x"].field
obj?.field
```

- list 下标必须是整数；负下标从末尾计数（`xs[-1]` 是最后一个元素），越界报错；
- string 下标按 UTF-8 码点计数，返回 `char`，负下标从末尾计数，字符串索引不能赋值；
- dict 键按值相等判断；
- bytes 下标是字节下标，返回 `byte`，负下标从末尾计数，索引赋值接受 `byte` 或 `0..255` 的 `int`；
- `Array` / `Vector` / `Matrix` 支持整数下标：`v[j]` / `a[j]` 得到 `number`；
  完整 `Matrix` 上 `m[i]` 得到 `MatrixLine`（shape `[1, cols]`），
  `m[i][j]` 在 line 上得到标量；`Matrix` 实现 `Indexable[int, MatrixLine]`，
  `MatrixLine` 实现 `Indexable[int, number]`；
  `Matrix` view 记录下一次下标作用的轴，整数下标也逐维推进：`m[0:][j]` /
  `m[1:3][j]` 得到第 `j` 列的 `MatrixLine`（shape `[rows, 1]`）；
  两条轴都消费后继续下标报 `matrix slice has no remaining dimension`；
  `Matrix` / `MatrixLine` 显式转 Vector 用 `to_vector()`，目标类型为 `Vector` 时
  （赋值、参数、字段或 Vector 切片赋值）自动转换，运行时校验 shape；负下标从末尾计数，越界报
  `tensor.index`；链式等价式：`m[a:b][j][i] == m[a + i][j]`；
  下标赋值（`a[i] = v`、`m[i] = row`、`m[i][j] = v`、`m[0:][j] = vec`、
  `m[a:b][j][i] = v`）写回接收者，接收者必须是可写位置；
- `Array` / `Vector` / `Matrix` 支持单维下标切片 `a[i:j]` / `v[i:j]` /
  `m[i:j]`：切片第 0 维并返回 view（`m[i:j]` 等价 `m.slice(0, i, j)`）；
  边界按 Python 切片规则归一化；step 支持任意非零整数（正 step 为 strided
  view，负 step 为反转副本）；`Matrix` 下一次下标切片
  或整数下标自动切下一维（`m[1:3][1:4]` 得到子矩阵块 view；也可显式
  `.slice(dim, start, stop)` 逐维切）；wrapper view 支持切片赋值
  `v[i:j] = w` / `a[i:j] = arr` / `m[i:j] = block` / `m[i:j][k:l] = block`；
  退化的 1 维矩阵 slice 目标（shape `[1, n]` 或 `[n, 1]`）接受 `Vector` 右值，
  一般 2D 目标需 `Matrix` 或显式转换；`string` 不可变，切片赋值被拒绝；
- `Array` / `Vector` / `Matrix` 通过 `std.ops` 的 `Indexable[K, V]` /
  `MutableIndexable[C, K, V]` 提供 `at` / `set_at` / `length`；用户 struct 定义
  匹配方法后也可被下标访问；`m[i]` 物化为普通 COW 值，`let row = m[i]` 后续写入
  不修改 `m`，只有左值链 `m[i][j] = v` 写回；完整语义见
  [docs/wrapper-indexing.md](docs/wrapper-indexing.md)；
- `ComplexVector` / `ComplexMatrix` 使用同一套下标规则：`ComplexVector`
  实现 `Indexable[int, Complex]`，`ComplexMatrix` 实现
  `Indexable[int, ComplexMatrixLine]`，`ComplexMatrixLine` 实现
  `Indexable[int, Complex]`；`cm[i]` 是 line，`cm[i][j]` 返回
  `Complex` 标量，`cm[a:b][j]` 是列 line；显式转换用
  `line.to_vector()`，目标类型为 `ComplexVector` / `ComplexMatrix` /
  `Complex` 时才自动转换；
  切片赋值规则与实数 wrapper 相同；实 `Vector` / `Matrix` 与复
  `ComplexVector` / `ComplexMatrix` 之间没有隐式转换，必须显式构造
  （`ComplexVector.new(v)` / `ComplexMatrix.new(m)`）或取分量
  （`cv.real()` / `cv.imag()`）；完整规则见
  [docs/complex-wrapper-plan.md](docs/complex-wrapper-plan.md)；
- 字段访问用于 struct 字段、enum 变体和 `std`/包命名空间；普通 dict 的键必须用下标；
- struct / enum 的 `x[k]` 只走下标协议 `at`，`x[k] = v` 只走 `set_at`；字段不再能通过字符串下标访问（`x["field"]` 报不可下标），字段和变体字段统一写 `x.field`；
- `?.` 是可选字段访问，左侧为 `null` 时整个表达式为 `null`，详见 5.3.3。

切片使用 Python 风格的 `start:stop:step`：

```text
a[1:4]        // 从下标 1 到 3，不含 4
a[:3]         // 从开头到下标 2
a[2:]         // 从下标 2 到末尾
a[:]          // 完整副本
a[-2:]        // 最后两个元素
a[::2]        // 每隔一个取一个
a[::-1]       // 反向
a[4:0:-2]     // 反向且步长为 -2
```

- 支持 list、string 和 bytes，结果类型与输入相同；
- `Array` / `Vector` / `Matrix` 支持单维下标切片 view（`a[i:j]` / `v[i:j]` /
  `m[i:j]`，切片第 0 维；step 必须为 `1`）；`Matrix` 的下一次下标切片切下一维
  （`m[1:3][1:4]` 得到子矩阵块 view），也可用 `.slice(dim, start, stop)` 逐维切；
- list 按元素、string 按 UTF-8 码点、bytes 按字节切片；
- `stop` 不包含在结果中；`step` 省略时为 `1`，不能为 `0`；
- 边界和 step 必须是整数；边界可以省略，负数下标从末尾计数；
- 越界下标会被截断到合法范围，不会报错；
- 切片表达式返回新值，不修改原值；
- `list` / `bytes` 支持切片赋值：`step == 1` 时可改变长度，`step != 1` 时要求右值长度与目标位置数一致；`string` 不可变，拒绝切片赋值；wrapper 切片赋值见 4.6；
- 用户类型可定义 `slice_range` / `set_slice_range`（并提供 `length()`）满足 `std.ops.Sliceable[S]` / `MutableSliceable[C, R]`，切片参数统一为 `start: int?`、`stop: int?`、`step: int?`；
- 省略 `stop` 时可直接写 `a[start::step]`，例如 `a[i::j]`、`a[2::2]`。

```text
import std;
let xs = [0, 1, 2, 3, 4];
xs[1:4]       // [1, 2, 3]
xs[::-1]      // [4, 3, 2, 1, 0]
"你好世界"[1:3] // "好世"
std.bytes.from_string("abcd")[1:3] // 两个字节 "bc"
```

### 4.7 函数调用

```text
f()
f(1, 2)
f(1, 2,)
obj["fn"](3)
```

函数调用参数从左到右求值。

管道 `|>` 把左侧值插入右侧调用的第一个参数：

```text
xs |> f          // f(xs)
xs |> f(a)       // f(xs, a)
```

- 右侧不是调用：等价于 `f(xs)`；
- 右侧是调用：等价于 `f(xs, ...)`；
- 左结合，适合 `std.list` / `std.iter` 等主体在第一个参数的 API；
- 需要把左值应用到右侧调用的返回值时，直接写 `(f(a))(xs)`；`|>` 只负责插入第一个参数。

调用参数中的 `$` 是占位符，`$1`–`$9` 是显式编号占位符：

```text
add($, 2)       // x -> add(x, 2)
f($, $, 3)      // (a, b) -> f(a, b, 3)
add($1, $1)     // x -> add(x, x)
f($2, $1)       // (a, b) -> f(b, a)
```

- `$` 只在调用参数位置生效；每个裸 `$` 生成一个参数，按从左到右的顺序填充；
- `$1`–`$9` 引用生成函数的第 n 个参数，可重复（`add($1, $1)`）或换序（`f($2, $1)`）；
- 同一调用里的编号必须连续覆盖 `1..N`，不允许跳号：`f($3)`、`f($1, $3)` 都是语法错误；
- 裸 `$` 和 `$n` 不能混用；`$0`、`$10`、`${n}` 均不支持；
- 多占位符返回多参数函数，不是自动柯里化；
- 非占位参数在被调用时求值；
- 嵌套调用的占位符绑定到最近的调用；
- `_` 仍然是 REPL 的上一次结果别名。

参数表达式中出现的 `return` / `break` / `continue` 会向外传播，当前函数调用不会执行：

```text
func f(x) { return x; }
func g() {
  let r = f(match (1) { case 1 => { return 10; } default => 0; });
  return 99;
}
g()    // 10
```

### 4.8 匿名函数

```text
let add = func(a, b) { return a + b; };
let inc = func(x) -> x + 1;

(func(x) { return x + 1; })(41)
(func(x) -> x + 1)(41)
```

也可以使用 `->` 简写，函数体可以是单个表达式，也可以是 `{ ... }` 块：

```text
let inc = x -> x + 1;
let inc2 = (x) -> x + 1;
let add = (a, b) -> a + b;
let zero = () -> 7;

let multiply_add = (a, b) -> do {
  let product = a * b;
  product + 1;
};

let brace_add = (a, b) -> {
  let sum = a + b;
  sum;
};
```

- `-> { ... }` 是 lambda 的函数体（裸 `{ ... }`），值为最后一个表达式的值；运行时等价于 `-> do { ... }`，但 lambda 体推荐直接写 `-> { ... }`，因为 `-> do { ... }` 仍触发 `return` 警告；
- 在 `-> { ... }` 块内写 `return` 会从该 lambda 返回，这是正常写法，与 `func` 一致；块的最后一个表达式也可以作为返回值；
- `->` 后也可以跟普通表达式；要返回 dict 作为 lambda 表达式体时用 `({...})`，因为 `->` 后第一个 `{` 固定按块处理；
- 单参数可以写 `x -> ...` 或 `(x) -> ...`，多参数使用 `(a, b) -> ...`，零参数使用 `() -> ...`；
- `(x)` 在普通表达式里仍然是分组，不是单元素 tuple；只有后随 `->` 时才按单参数 lambda 处理；
- `->` 的优先级最低，函数体延伸到表达式末尾。

命名函数和 `func` 匿名函数的参数可以直接解构：

```text
func sum([a, b]) { return a + b; }
func pair({x, y}) { return x * y; }
func tuple_pair((a, b)) { return a + b; }
struct P { x: int; y: int; }
func point(P {x, y}) { return x + y; }
func first([head, ...tail]) { return head; }
```

解构参数占一个参数位置；支持 list、dict、struct、enum 变体和 tuple 模式。解构失败会报
`function parameter does not match its pattern`。

- `[a, b]` 是序列模式，接受 list、pair 和 tuple；
- `(a, b)` 是 tuple 模式，只接受 pair/tuple；
- 无类型标注的 tuple 参数会推导为 `pair[any, any]` / `tuple[any, ...]`，
  调用时传 list 会被拒绝。

匿名函数体使用 `{ ... }` 语句列表，支持多语句和显式 `return`。

单表达式可以使用 `->` 简写，表达式结果就是返回值；多语句也可以写成 `-> { ... }`，块的最后一个表达式是返回值：

```text
import std;
std.list.map([1, 2, 3], func(x) -> x * 2)
std.list.filter([1, 2, 3], func(x) -> x % 2 == 1)

let normalize = (x) -> {
  let y = x * 2;
  y + 1;
};
```

- `->` 的优先级最低，`func(x) -> x * 2 + 1` 的函数体是 `x * 2 + 1`；
- 匿名表达式函数不需要分号；
- `-> { ... }` 内的 `return` 退出该 lambda；普通多语句函数仍可使用 `{ ... }` 和显式 `return`。

### 4.9 赋值

```text
x = 1
a[0] = 2
d["key"] = 3
obj.field = 4
```

赋值是右结合表达式：

```text
a = b = 1
```

复合赋值：

```text
x += 1
x -= 1
x *= 2
x /= 2
x %= 2
x &= mask
x |= mask
x ^= mask
x <<= 1
x >>= 1
```

规则：

- 目标和普通赋值一样必须是可赋值位置；
- `a[i] += 1` 的下标表达式只求值一次；
- 字符串和 list 支持 `+=`；
- 复合赋值也遵守变量和字段的类型约束；
- 静态检查按运算符推导结果类型；例如 `int += float` 的结果是 float，会因目标类型为 int 而报错；
- 静态已知的用户 struct / enum 定义匹配的 `op_*` 方法时，复合赋值调用对应方法：
  `+=` / `-=` / `*=` / `/=` / `%=` 使用 `op_add` / `op_sub` / `op_mul` /
  `op_div` / `op_mod`，`&=` / `|=` / `^=` 使用 `op_bitand` / `op_bitor` /
  `op_bitxor`，`<<=` / `>>=` / `>>>=` 使用 `op_shl` / `op_shr` / `op_ushr`，
  `**=` 使用 `op_pow`；内建类型继续走原有路径；`++` / `--` 使用 `op_inc` / `op_dec`；
- 固定类型目标的声明初始化和赋值支持构造转换：`let x: T = y`、`x = y`
  以及可写 struct 字段赋值中，若右值不能直接赋给 `T`，且 `T` 定义了单个参数
  可接受右值的构造函数 `new`（参数可为 `union`，尾部参数可带默认值），则
  调用 `T.new(y)` 构造后写回。未标注的 `let x = y` 仍直接按右值推导类型；
  目标类型为 `any`、未解析类型变量或 `union` 时不触发自动构造；函数参数、
  返回值和容器元素插入不触发自动构造；
- `const` 变量不能复合赋值。

不能给字面量或表达式结果赋值。

tuple 赋值语句（Python 风格，仅限语句位置）：

```text
a, b = b, a;
a, b, c = 1, 2, 3;
a, b = pair_value;         // 右侧单个表达式按 tuple 模式解构
a, _ = (1, 2);             // `_` 丢弃对应元素
```

规则：

- 目标至少两个，只能是不带类型标注的裸名字；
- 右侧是单个表达式或裸逗号列表；
- 右侧完整求值并解构后才写入目标，因此 `a, b = b, a` 交换的是旧值；
- 右侧多值列表在解析期检查个数；单个表达式要求静态类型是 pair/tuple，元素个数在运行期检查；
- 不支持单元素尾逗号（`a, = ...`）、混合模式（`a, [b, c] = ...`）和 `...rest`；
- 语句的值是右侧的值；
- 该形式只存在于语句位置（REPL 顶层可省略分号）；`(a, b) = ...` 仍不支持，表达式内需要同时更新时请用临时变量。

裸逗号列表只在特定位置的简略写法（feature-position sugar）：

```text
func pair_values() { return 1, 2; }   // 返回 (1, 2)
func gen_pair() { yield 1, 2; }     // 产出 (1, 2)
1, 2;                                // 语句值被丢弃
a, b;                                // 裸名字列表也是 tuple 表达式语句
let v = do { 1, 2; };                 // do 块的值是 (1, 2)
let f = x -> { x, x + 1; };            // lambda 块返回 (x, x + 1)
let g = (a, b) -> { a, b; };
```

- `return a, b;` 等价于 `return (a, b);`；
- 语句位置的裸逗号列表是 tuple 表达式语句，值被丢弃；表达式可以是任意单项，包括裸名字；
- `yield a, b;` 与 `return a, b;` 一样按 tuple 产出：
  逗号优先归入 yield，所以 `yield a, b` 等于 `yield (a, b)`；
  若要先 yield 再把结果组成 tuple 语句，写 `(yield a), b;`；
- `x = 5, 6;` 会被拒绝并提示写 `x = (5, 6);`，避免被理解成 `(x = 5), 6`；
- `a, b = b, a;` 仍按解构赋值解析：裸名字列表后跟 `=` 时才走赋值，没有 `=` 的 `a, b;` 是 tuple 表达式语句。

这里“简略写法”只指上述位置；它不是通用 tuple 表达式，函数参数 `f(a, b)` 仍是两个参数。

`const` 绑定不能重新赋值：

```text
const x = 1;
x = 2;              // cannot assign to constant x
```

`const` 只约束绑定，容器内容仍可修改：

```text
const a = [1, 2];
a[0] = 9;           // 允许
```

### 4.10 自增和自减

```text
x++
++x
x--
--x
```

示例：

```text
let i = 0;
i++               // 返回 0，i 变为 1
++i               // 返回 2，i 变为 2
i--               // 返回 2，i 变为 1
--i               // 返回 0，i 变为 0
```

规则：

- 后缀 `x++` / `x--` 返回修改前的值；前缀 `++x` / `--x` 返回修改后的值；用户 struct / enum 定义 `op_inc` / `op_dec` 时，`++` / `--` 调用对应方法并把结果写回目标（迭代器可借此实现 next / prev）；
- 只支持 `int` 和 `float`；
- 目标必须是可赋值的位置：变量、list/dict/bytes 下标或字段；
- 下标表达式只求值一次，例如 `a[i++]++` 中的 `i++` 只执行一次；
- `const` 变量不能自增/自减；`const` 容器中的元素可以；
- 整数溢出、bytes 超出 `0..255`、dict 键不存在会报运行时错误。

```text
import std;
let a = [1, 2];
a[0]++;

let d = {"n": 1};
d["n"]++;

let b = std.bytes.from_hex("00ff");
b[1]--;
```

### 4.11 运行时类型

```text
import std;
std.type.kind_of(x)
std.type.name(x)
std.type.package_name(x)
std.type.module_name(x)
std.type.source(x)
x is Type
x is not Type
```

- `std.type.kind_of(x)` 返回粗略运行时类别；
- `std.type.name(x)` 返回具体类型名；
- `std.type.package_name(x)` 返回逻辑包名：入口为 `main`，包内类型为包名；
- `std.type.module_name(x)` 返回 Module 容器名；普通包和入口为空字符串；
- `std.type.source(x)` 返回调试用源文件路径；普通值返回空字符串；
- `is` 用类型名判断运行时值是否匹配；`is not` 是固定搭配，等价于
  `!(x is Type)`，只用于表达式（模式类型仍写 `case is Type`）。

`kind_of` 返回值：

```text
int float bool string bytes list dict deque heap set
function builtin userdata struct null
```

示例：

```text
import std;
for (let value in values) {
  switch (std.type.kind_of(value)) {
    case "int" => std.console.write("int");
    case "string" => std.console.write("string");
    case "struct" => std.console.write("struct: " + std.type.name(value));
    default => std.console.write(std.type.kind_of(value));
  }
}
```

结构体：

```text
import std;
struct Point { x: int; }

let p = Point { x: 1 };

std.type.kind_of(p)        // "struct"
std.type.name(p)      // "Point"
std.type.package_name(p)   // "main" 或包名，例如 "aa.bb"
std.type.module_name(p) // Module 容器名；普通包为空
std.type.source(p)    // 调试用源文件路径

p is Point        // true
p is int          // false
```

proto：

```text
import std;
proto Drawable {
  func draw(self);
}

struct Point {
  x: int;
  func draw(self) {
    std.console.write("point");
  }
}

p is Drawable     // true，Point 有签名匹配的 draw
```

proto 默认方法：

```text
import std;
proto Drawable {
  func draw(self) { std.console.write("default"); }
  func area(self);
}

struct Point {
  x: int;
  func area(self) { return 1; }
  // draw 使用 proto 默认实现
}
```

- proto 方法可以写签名或默认方法体；类型自带的同名 inline 方法或 `impl Type`
  追加的同名方法覆盖默认实现；
- 没有默认体的纯签名方法必须由 inline 方法或 `impl Type` 方法匹配，否则不满足
  proto；
- 多个 proto 提供同名默认方法而类型没有自己的实现时报冲突，需要在 `struct`
  中直接实现，或在 `impl Type` 中显式实现。

proto 是结构式契约：方法名、参数个数、参数类型、`self` 接收者和返回类型都匹配即满足，不需要 `impl Proto for Type` 声明。`trait`、`impl Proto for Type`、`export proto`、`struct Name with Proto` / `enum Name with Proto` 简写均已移除，没有兼容别名；`with` 仍是普通标识符。

未标注类型的方法调用按值的运行时能力查找：值上有同名方法即可调用，不要求事先写 proto 标注。proto 标注和 `is Proto` 则按上述签名规则做结构式检查。

`is` 只接受类型名或 proto 名作为右操作数，并做结构式运行时检查；不接受任意表达式。类型名按包解析，因此同名结构体不会混淆。

### 4.12 运算优先级

从低到高：

```text
->
= += -= *= /= %= &= |= ^= <<= >>= >>>= **=
? :
or ||
and &&
|
|>
as
^
&
比较运算
is / is not
in / not in
<< >> >>>
+ -
* / %
一元 - ! ~ not
**
前缀 ++ --
索引/字段/调用
后缀 ++ --
```

## 5. 声明

### 5.1 变量声明

```text
let x = 1;
let name: string = "alice";
let count: int;
const y = 2;
const limit: int = 10;
```

- 无类型标注时必须提供初始值；
- 带类型标注时可以省略初始值，使用该类型的默认值；没有自然默认值的类型仍需显式初始化；
- 类型标注是写入约束，实际值类型由初始值/写入值决定；标量支持隐式扩宽（`byte`→`char`→`int`→`float`、`byte`→`int`），收窄必须显式转换并检查范围；
- 同一作用域不能重复声明同名变量；
- 嵌套作用域允许遮蔽外层变量；
- `const` 绑定不可重新赋值；
- `let` / `const` 都是块级作用域；
- 不可变标量 `const` 在同一个编译单元内可参与常量折叠，不改变运行时语义；
- 初始化失败或类型不匹配时不会创建绑定。

支持的类型：

```text
any int float number bool string char byte bytes
list dict deque heap set function builtin null userdata result error task generator socket listener websocket stream file pair tuple union
```

`std.traits.Callable` 是独立的 proto，不是内置类型名。

任意类型可以加 `?` 变成可空类型，例如 `int?`、`char?`、`Node?`。`T?` 是
`union[T, null]` 的简写，两者在类型检查、赋值、函数类型和默认值上完全等价：

```text
let a: int? = null;
let b: union<int, null> = a;   // 等价，允许
let c: int? = b;               // 反向赋值也允许
let d: char?;                  // 默认 null
```

可空类型（包括包含 `null` 的 `union`）接受 `null` 或对应成员的值，其它值仍会报错。
二元 nullable union 在诊断中仍显示为 `T?`。

默认值：

| 类型 | 默认值 |
|---|---|
| `int` / `number` | `0` |
| `float` | `0.0` |
| `bool` | `false` |
| `string` | `""` |
| `char` | `'\0'` |
| `byte` | `byte(0)` |
| `bytes` | 空 bytes |
| `list` | `[]` |
| `dict` | `{}` |
| `deque` / `set` / `heap` | 空容器（默认 heap 无比较器，排序操作会报错） |
| `pair[A, B]` / `tuple[...]` | 递归使用各元素类型的默认值 |
| `struct` | 递归使用字段的显式默认值或字段类型的默认值；任一必需字段无默认值则整个类型无默认值 |
| `enum` | 递归使用第一个声明变体的字段默认值；第一个变体不可默认则无默认值 |
| `any` / `null` | `null` |
| `T?` / 包含 `null` 的 `union` | `null` |
| 非空 `union` | 按声明顺序取第一个有默认值的成员；全都没有则无默认值 |

`tensor`、`function`、`builtin`、`Callable` / proto 类型、`userdata`、`result`、`error`、`task`、`generator`、非可空 `ref T` / `weak T`、`socket`、`listener`、`websocket`、`stream`、`file`、其他资源句柄，以及不包含可默认成员的 `union` / `pair` / `tuple` / `struct` / `enum` 都没有默认值，必须提供初始值。`std.array.Array`、`std.linalg.Vector` / `Matrix` / `MatrixLine` / `ComplexVector` / `ComplexMatrix` / `ComplexMatrixLine` 都以必需的 `tensor` 字段存储数据，因此同样没有默认值；可空形式 `T?` 默认 `null`：

```text
let t: tensor;              // 错误：必须初始化
let a: std.array.Array;     // 错误：必须初始化
let v: std.linalg.Vector?;  // 默认 null

struct S { t: tensor; }
S {};                       // 错误：field t of S is required
```

已声明的 `struct` / `proto` 类型也可以用于类型标注；没有自然默认值的类型必须提供初始值：

```text
let x: int = 1;
x = 2;              // 允许
x = "two";          // 错误：variable x expects int, got string

let s: string;
s == ""             // true
```

普通类型标注只约束绑定，不约束容器内部元素：

```text
let a: list = [0];
a[0] = "x";         // 允许
```

#### 5.1.1 容器泛型约束

内建容器可以写类型参数，泛型参数只用于静态检查，运行时会擦除。泛型参数列表支持 C++ 风格 `<...>`，并暂时兼容旧 `[...]` 写法；两种写法可以混用，语义相同，新代码推荐使用 `<...>`：

```text
import std;
let xs: list<int> = [1, 2];
let d: dict<string, list<int>> = {"a": [1]};
let s: set<int> = std.set.from_list([1, 2]);
let q: deque<int> = std.deque.from_list([1, 2]);
let h: heap<int> = std.heap.from_list([1, 2], less);

let old_xs: list[int] = [1, 2];       // 兼容旧写法
let old_d: dict[string, list[int]] = {"a": [1]};
```

- 支持 `list<T>`、`dict<K, V>`、`set<T>`、`deque<T>`、`heap<T>`、`task<T>`、`generator<T>`、`generator<T, S>`、`pair<A, B>`、`tuple<A, B, ...>`、`union<A, B, ...>`（以及对应的 `[...]` 兼容写法；`A | B` 是语法糖），包括嵌套和可空形式，例如 `list<int?>`、`dict<int, list<int>>`、`list<int>?`、`union<int, string>?`、`(int | string)?`；嵌套闭合的 `>>` / `>>>` 可连续书写，不影响 `>`、`>=`、`>>`、`>>>` 等表达式运算符；
- 支持内建容器类型参数，也支持用户自定义泛型 `struct` / `enum` / `proto` / 函数，见下文“用户自定义泛型”；
- 用户类型可以作为参数，例如 `list[Point]`、`dict[string, Point]`；
- 不带参数的 `list` / `dict` / `set` / `deque` / `heap` 仍然表示无元素约束。

静态检查覆盖初始化与插入操作：

```text
import std;
let xs: list<int> = [1, "a"];          // 错误：元素类型不匹配
xs[0] = "a";                           // 错误
xs = std.list.append(xs, "a");         // 错误
xs += ["a"];                           // 错误

let d: dict<int, int> = {1: "a"};      // 错误
d["a"] = 1;                            // 错误：key 类型不匹配
d[1] = "a";                            // 错误：value 类型不匹配

let s: set<int> = std.set.from_list([1, "a"]);  // 错误
s = std.set.add(s, "a");                         // 错误
let q: deque<int> = std.deque.from_list([1, "a"]); // 错误
q = std.deque.push_back(q, "a");                   // 错误
let h: heap<int> = std.heap.from_list([1, "a"], less); // 错误
h = std.heap.push(h, "a");                            // 错误
```

运行时只检查外层容器类型，不扫描元素：`list[int]` 在运行时就是 `list`。
因此通过未注解代码、`any`、FFI 或 JSON 解码进入的元素不会被运行时检查。

#### 5.1.2 用户自定义泛型

`struct`、`enum`、`proto` 和自由函数都可以声明类型参数。声明、类型标注、显式泛型调用、泛型函数值、struct/enum 字面量以及类型描述符字符串都支持 C++ 风格 `<...>`，同时暂时兼容旧 `[...]` 写法；两种语法可混用，推荐新代码使用 `<...>`：

```text
struct Box<T any> { value: T; }
enum Option<T any> { None; Some { value: T; } }

proto Keyed<K any> {
  func key(self): K;
}

func identity<T any>(x: T): T {
  return x;
}
```

旧写法 `struct Box[T any]`、`Option[T]`、`identity[T](x)` 等仍然可用。

类型参数写法（尖括号和方括号等价）：

```text
<T any>                   // 等价于 [T any]
<T = any>                 // 默认类型实参
<K int | string>          // 具体类型集合
<V Drawable>              // proto 组
<T Hashable>
<T Iterable>
<T Hashable & Drawable>
<T Iterable & Drawable>
```

- `[T]` 不合法；约束必须给出类型或协议名，`type` / `proto` 不再是约束标记；
- `&` 的每个操作数必须是协议（包括 `Hashable` / `Iterable` / `Callable` 等 prelude proto）；具体类型只能出现在 `|` 分支；
- `&` 优先级高于 `|`：`[T A & B | C]` 等价于 `[T (A & B) | C]`；`|` 的每个分支可以是具体类型或 `&` 协议组，例如 `[T Drawable & Keyed | int]`；
- `any` 只能单独使用，不能与 `&` 或 `|` 组合；
- 参数的实际类型必须满足至少一个 `|` 分支；`&` 组要求同时满足组内所有协议；
- `T` 默认只表示值类型，`[T]` 等价于 `[T any]`，也只接受值类型：`ref` / `weak` 作为类型实参需要约束显式接受，例如 `[T any | ref any]`，或对具体协议写 `[T Hashable | ref Hashable]`，否则报 `type argument ref S does not satisfy generic constraint`。参数类型写成 `ref T` / `weak T` 时，`T` 绑定为内层类型，且 `T` 本身必须是值类型（约束允许 ref 时报错）；未标注类型的参数在隐式泛型推导时等价于 `[T any | ref any | weak any]`，保留实参的 `ref` / `weak` 类型；
- 类型参数在函数体 / 方法体内可通过约束访问成员：`[T Indexable[K, V]]` 下 `x[k]` 得到 `V`，`[T Sliceable[S]]` 下切片得到 `S`，`[T Add[R, O]]` 下 `x + y` 得到 `O`；`&` / `|` 约束树按分支解析；
- proto 不是类型实参：`Box[Keyed]` 非法。

默认类型参数：

```text
struct Box<T = any> { value: T; }
struct Num<T int | string = int> { value: T; }
func make_list<T = int>(): list<T> { return []; }
```

- `[T = Default]` 表示无额外约束的默认类型实参；
- `[T constraint = Default]` 表示同时声明约束和默认值，`Default` 必须满足该约束；
- 默认类型参数必须位于参数列表末尾；一个有默认值的参数之后不能再出现无默认值的参数；
- 实例化时可以省略尾部默认实参：`Box` 使用默认值，`Box[string]` 覆盖对应位置；
- 没有默认值的裸泛型名作为类型标注时表示任意实例化（通配），与 `list` / `dict` 一致：`func f(b: Box)` 接受 `Box[int]`、`Box[string]`；`Box[int]` 仍然精确匹配；`ref Box` 同理接受 `ref Box[int]`；
- 泛型函数也可使用默认类型参数，调用时无法推断或未显式提供时使用默认值；
- 默认值是类型表达式，不是值表达式；`[T = any]` 仍表示默认类型为 `any`。

实例化和推断：

```text
let a: Box<int> = Box { value: 1 };
let b = Box<int> { value: 2 };
let c = Option<int>.Some { value: 3 };
let d = Option<int>.None;

identity(1);
identity<int>(1);

let g = identity<int>;
g(1);

let old_b = Box[int] { value: 2 };  // 旧方括号写法继续兼容
identity[int](1);
```

显式类型实参使用完整类型表达式：`identity<int & string>`、`identity<ref T>`、
`identity<A | B>` 都可以解析（也兼容对应的 `[...]` 写法）；`&` 的优先级高于 `|`。
`ski fmt` 会把泛型角度括号规范化为紧凑形式（例如 `Box<int> = ...`）。

- 泛型实参按兼容性匹配（协变）：`Box[int]` 可赋给 `Box[any]`、`Box[number]`、`Box[int|string]`，反向不允许；裸名在匹配时等价于全 `any`；写入通过 COW 分离，不会破坏原值；
- 运行时擦除类型实参，`Box[int]` 和 `Box[string]` 共享同一运行时形状；
- `is Box` 合法，`is Box[int]` 报错；
- 不支持泛型方法、`impl Box[int]` 特化或泛型继承；
- 泛型 struct 支持递归字段，例如 `next: Node[T]?`。

`impl Box` 中的方法使用 struct 的类型参数：

```text
impl Box {
  func get(self): T {
    return self.value;
  }
}
```

泛型 proto 按结构式方法签名匹配，`[T Keyed]`、`[T Keyed[int]]` 和引用当前类型
参数的 `[T Keyed[T]]` 都可用于约束；约束里的类型参数在调用或实例化时按实际类型
实参替换。`x is Keyed` 只检查结构，`x is Keyed[int]` 非法。

元数据和序列化：

```text
import std;
std.meta.generic_info("Box<int>")
std.meta.type_args("Box<int>")       // ["int"]
std.meta.type_params("Box<int>")     // ["T"]

std.struct.decode({"value": 1}, "Box<int>")
std.struct.encode(box, "Box<int>")   // {"$version": 1, "$type": "Box[int]", ...}
```

类型描述符和反射字符串的输入同时接受 `Box<int>` 与 `Box[int]`；当前规范化输出
（例如 `std.meta.type_args` 的嵌套实参和 `$type`）仍使用 `Box[int]` 形式。

类型实参只在类型描述符或 envelope 中出现；普通 payload 不保存类型实参。

静态检查模式：

```text
SKI_TYPECHECK=off|loose|warn|strict
--typecheck=off|loose|warn|strict
```

- `off`：关闭静态检查，只保留运行时外层检查；
- `loose`：确定冲突报错，不产生 `any` 警告；
- `warn`（默认）：确定冲突报错，隐式 `any -> 容器[T]` 发 warning；
- `strict`：隐式 `any -> 容器[T]` 也报错；此外对当前源文件中 `export func` 的未标注参数 / 返回类型发出 warning（本地辅助函数、导入的包和 lambda 不检查）。

日志级别（只影响默认 logger 的初始级别，脚本内 `std.log.set_level` 可覆盖）：

```text
--log-level trace|debug|info|warn|error
--debug                         // 等价于 --log-level debug
```

`--log-level` 优先于 `--debug`；级别是包含式的，`debug` 不会打开 `trace`。

对动态边界使用 `as` 显式断言：

```text
import std;
let raw = std.json.parse(text);
let xs = raw as list<int>;            // 显式信任边界
let ys: list<int> = raw as list<int>;
```

- `as` 只影响静态类型，运行时不做类型转换；但 `as` 到带具体实参的容器类型（`list[int]`、`dict[K, V]`、`set[T]`）时会做一次性元素校验，元素不匹配立即报 `cast target expects ...`；strong ref 元素按目标值检查，不做改写；
- `as` 不会掩盖确定冲突：`[1, "a"] as list[int]` 仍然报错；
- 对 `as` 结果取下标或字段需要加括号：`(raw as list[int])[0]`、`(raw as Point).x`；
- `as` 不能作为赋值目标。

静态检查还覆盖：

- 函数和方法调用：检查显式参数类型；方法还要求接收者有静态类型；
- 跨包：导入包的导出函数使用其签名，导出结构体的字段/方法和导出变量的类型标注可解析；
- 解构声明、`match` 模式和 `for` 绑定：从值的静态类型推断元素/字段类型；
- `std.list.map` 推断简单表达式 lambda 或单 return lambda 的返回类型；`std.list.zip` 检查第二个参数是 list；
- 未标注参数的 lambda：值本身的类型是 `(any) -> any`（不标记为泛型）；隐式参数签名保留在函数代码里，只在**调用点**按实参实例化，所以 `let id = x -> x; let v: bool = id(1);` 仍在 `id(1)` 处报 `expected bool, got int`；调试调用分派可用 `SKI_TC_TRACE=1`；
- 未注解的 `let` 会从初始化表达式推断类型；它不是固定标注，重新赋值为其他类型时会更新推断。

```text
struct Box { xs: list<int>; }
impl Box {
  func add(self, x: int): list<int> {
    return self.xs + [x];
  }
}

let b: Box = Box { xs: [1] };
b.add("a");                         // 错误：expected int, got string
let ys: list<int> = b.add(2);       // 返回类型传播
ys[0] = "a";                        // 错误
```

#### 5.1.3 内置容器方法

内置容器支持与 `std.list` / `std.tuple` / `std.dict` / `std.set` / `std.deque` / `std.heap` 对应的值方法调用：

```text
import std;
let xs: list<int> = [1, 2, 3];
xs.length();
xs.contains(2);
xs.map(func(x) { return x * 2; });
for x in xs.iter() { ... }

let d: dict<string, int> = {"a": 1};
d.length();
d.has("a");
d.keys();
d.values();
d.items();
for k in d.iter_keys() { ... }
for (k, v) in d.iter() { ... }

let q: deque<int> = std.deque.from_list([1, 2]);
q.length();          // 与 q.size() 等价
q = q.push_back(3);
q.to_list();

let t = tuple([1, 2, 3]);
t.length();
for x in t.iter() { ... }

let p = pair(1, 2);
p.length();
for x in p.iter() { ... }

("ab").length();
std.bytes.from_hex("00ff").length();
for c in "ab".iter() { ... }
for b in std.bytes.from_hex("00ff").iter() { ... }
for x in gen().iter() { ... }
for x in (1, 2).iter() { ... }
```

方法名与对应命名空间函数一致；方法调用等价于把接收者作为第一个参数：

```text
import std;
xs.length()     == std.list.length(xs)
t.length()      == std.tuple.length(t)
p.length()      == std.pair.length(p)
d.iter_keys()   == std.dict.iter_keys(d)
q.push_back(3)  == std.deque.push_back(q, 3)
```

方法调度基于接收者的静态容器类型。接收者静态类型是 `any` 时不会做内置方法解析，
需要先标注为具体容器类型，或直接使用命名空间函数。

函数值可以写函数类型：

```text
let f: (int) -> int;
let g: () -> bool;
let h: (int, string) -> result;
let nested: ((int) -> int) -> int;
let callbacks: list<(int) -> int>;

struct Handler {
  callback: (Event) -> result;
}
```

- 参数列表可以为空：`() -> int`；
- 支持嵌套函数类型：`((int) -> int) -> int`；
- 函数类型可以作为容器参数，例如 `list[(int) -> int]`；
- 运行时只检查值是否可调用（`function` / `builtin` / `method` / `native`），不检查参数和返回值；
- 静态检查会校验函数值赋值、参数/返回类型和通过函数类型发起的调用：

  ```text
  let f: (int) -> int = func(x: int): int -> x * 2;
  f(3);              // OK
  f("a");            // 错误
  ```

- 参数按逆变、返回值按协变比较；`any` 仍然作为渐进边界；
- 常见 math / string / bytes / 转换 / 文件 builtin 已有函数签名，例如 `import std; let f: (number) -> number = std.math.sqrt;` 可以直接通过；
- 可变参数 builtin 仍退化为 `callable`，部分带可选参数的容器 builtin 保留末尾可选参数信息；
- 静态检查会拒绝多传参数：

  ```text
  let f: (int) -> int = func(x: int): int -> x;
  f(1, 2);           // 错误：function expects 1 argument(s), got 2
  ```

  少传参数仍交给默认值或运行时处理；
- 不为函数类型提供显式默认参数或 rest 参数语法，`(int, int = 1) -> int`、`(...int) -> int` 均不可写；
- 默认参数函数和变参函数仍然可以作为参数传递：

  ```text
import std;
  func add(a: int, b: int = 1): int { return a + b; }
  func apply(f: (int) -> int): int { return f(3); }
  apply(add);       // OK

  func count(...xs: int): int { return xs.length(); }
  func pair(f: (int, int) -> int): int { return f(1, 2); }
  pair(count);      // OK，rest 类型是 int
  ```

  - 默认参数函数可以赋给更短的兼容函数类型；
  - 变参函数值显示为 `(...int) -> int`，rest 类型会在通过函数值调用时检查；
  - 不匹配的 rest 类型仍会报错，例如 `(...int) -> int` 不能赋给 `(string) -> int`；
- `obj.method` 会生成去掉 `self` 的函数类型；
- `list.map/filter/reduce/sort_by/group_by/unique/unique_by` 会检查回调签名，并从 `map` / `group_by` 的回调结果推断返回类型；
- `std.iter.map/filter` 会检查回调签名；`std.fn.compose/pipe` 只接受两个函数并推导完整组合类型，更多函数请嵌套组合；
- `task[T]` 可用于变量、参数和返回类型；task 方法有静态类型：
  `t.wait() -> T`、`t.try_wait() -> result[T, error]`、`t.detach() -> task[T]`；
- `std.task.wait` / `std.task.wait_all` 会保留任务结果类型；
- `task[T]` 采用 invariant：`task[Dog]` 不能赋给 `task[Animal]`；
- `func f(): void` 的 `launch f()` 推导为 `task[void]`，表示只有完成状态、没有成功值；
- 未知结果类型为 `task[any]`；
- `launch` 在当前 runtime 内启动新 fiber，返回 task：

  ```text
import std;
  func work(n) { return n + 1; }
  let t = launch work(41);
  t.wait()        // 42
  t.try_wait()    // result[int]
  t.cancel()
  t.done()
  t.detach()      // 不再由父作用域等待/取消
  t.detached()
  std.task.detach(t)  // 函数形式，便于 |>
  ```

  `launch` 默认 structured：当前 task/fiber 退出时等待未 detach 的子任务；
  子任务失败会取消同作用域其他子任务并向上传播。顶层 `launch` 默认 detached。
  `launch` 推导为 `task[T]`；静态已知 callee 返回 `task[...]` 时直接报错，
  应改为直接调用并 `.wait()`；只有 `any`/未知 callee 才允许运行时 adopt/proxy。
  `launch` 是表达式起始 contextual keyword，不是全局保留字。
- `std.task.wait! e` 是 `e.wait()` 的内置宏糖，要求
  `e: task[T]`，结果为 `T`；`await f()` 是 `std.task.wait!(launch f())` 的
  contextual 简写，启动调用并立即等待，结果同样是 `T`：

  ```text
  let t = launch work(41);
  let v = std.task.wait!(t);   // 42，也可写 std.task.wait! t
  let w = await work(1);       // 2，启动后立即等待
  ```

  `await` 要求后面是调用表达式；`await t`（`t` 已是 task）报错，应写
  `std.task.wait!(t)`。`std.task.wait!` 不接受超时参数；需要超时请写
  `t.wait(ms)` 或 `std.task.wait(t, ms)`。`launch await f()` 会被拒绝。

  `*_async` 接口是普通函数，返回同步版本的值类型；`await std.net.tcp_recv_async(tcp, 4096)`
  等价于 `std.task.wait!(launch std.net.tcp_recv_async(tcp, 4096))`：新 fiber 内挂起，
  结果直接是值而不是 task。fiber 外直接调用会抛 `async.requires_fiber`。

  `launch` / `await` 在表达式起始位置识别：语句开头，`=`、`return`、
  `yield`、`(`、`[`、`{`、`,`、`:` 和二元运算符之后。`wait` 只是普通标识符；
  `.` 之后仍可按普通名字解析，也可以声明同名变量（调用时用 `(await)(...)`
  消除歧义）。示例：

  ```text
  d = await f();
  int(await f());
  (await f()).xxx;
  ```

  `await(f())` 是前缀形式，不是调用名为 `await` 的函数；要调用同名变量写
  `(await)(f())`。postfix 优先级高于前缀：`await f().xxx` 等价于
  `await (f().xxx)`；先 await 再取字段写 `(await f()).xxx`。
  `await f() on error(e) { ... }` 与 `std.task.wait!(launch f()) on error(...)` 等价，
  handler 覆盖 task 内失败；`launch f() on error(...)` 仍只覆盖启动调用并告警。
- `std.net` / `std.io` / `std.fs` / `std.http` / `std.websocket` / `std.ffi` 的部分接口提供 `*_async` 版本；它们是普通函数，直接返回同步版本的值类型（例如 `std.http.get_async` 返回 `dict[string, any]`），必须通过 `launch` / `await` 调用并在 fiber 内挂起当前 fiber，在 fiber 外调用抛 `async.requires_fiber`；旧 `*_task` 名称已删除；其余未覆盖的异步 builtin 仍可能退化为 `any`；
- 提供不可构造的静态 userdata 类型 `socket`、`listener`、`websocket`、`stream`；网络、I/O 和文件接口会返回这些类型，`socket` 可传给接受 `stream` 的接口；
- `file` 是 `std.fs.open` 返回的具体文件句柄类型，可赋给 `stream`，但 `stream` 不可赋给 `file`；
- `std.task.catch` 返回 `task[result[T, error]]`；`std.task.try_wait` / `std.task.try_wait_all` / `std.task.timeout` 返回 `result[...]`；`std.task.retry` 返回 task，回调结果类型暂不精化；
- generator 函数的类型为 `(参数) -> generator[T]`，`T` 由函数体中的 `yield` 表达式合并得到：

  ```text
import std;
  func parts() {
    yield "hello";
    yield "world";
  }
  // parts: () -> generator[string]

  let g: generator[string] = parts();
  let xs: list[string] = std.iter.collect(g);
  ```

  `for ... in generator[T]` 的元素类型为 `T`；`std.generator.next(generator[T])` 的 `"value"` 字段类型为 `T`；
  发送值类型可以写成 `generator[T, S]`，也可以由函数返回注解或 `let x: S = yield ...` 推断：

  ```text
import std;
  func echo() {
    let x: string = yield "a";
    yield x + "!";
  }
  // echo: () -> generator[string, string]

  std.generator.next(echo(), "hi");
  std.generator.next(echo(), 1);   // 错误：期望 string
  ```

- `pair[A, B]` 表示二元异构结构，值语法为 `(a, b)`：

  ```text
  let p = (1, "a");              // pair[int, string]
  let n: int = p[0];
  let s: string = p[1];
  let [n2, s2] = p;
  ```

  `zip`、`dict.items`、`iter.enumerate` 会返回 pair：

  ```text
import std;
  let pairs: list[pair[int, string]] = std.list.zip([1], ["a"]);
  let items: list[pair[string, int]] = std.dict.items({"a": 1});
  let e: generator[pair[int, int]] = std.iter.enumerate([10]);
  ```

- `union[A, B]` 表示成员之一，支持两个以上平铺成员：

  ```text
  let x: union[int, string, bool] = 1;
  x = "a";
  x = true;

  let xs = [1, "a", true];   // list[union[int, string, bool]]
  let ys: list[union[int, string, bool]] = xs;
  ```

  `A | B` 是 `union[A, B]` 的语法糖，内部归一化为同一个类型；支持三个及以上
  成员平铺（`A | B | C`），也支持括号分组：

  ```text
  let x: int | string = 1;
  let y: (int | string)? = null;   // 等价于 int | string | null
  let z: list[int | string] = [1, "a"];
  ```

  `?` 的优先级高于 `|`，所以 `A | B?` 表示 `A | (B?)`；顶层展开后仍是
  `A | B | null`。容器里的区别仍然明显：`list[A | B]?` 是整个 list 可空，
  `list[A | B?]` 是元素可空。括号只包含一个类型时可以作为分组；多类型括号
  只有后接 `->` 才是函数类型参数列表。反射/序列化使用的类型描述字符串仍写
  规范形式 `union[A, B]`。

  union 按成员进行赋值/参数检查，并支持常见控制流收窄。`union[A, B, null]`
  与 `union[A, B]?` 等价，默认为 `null`；`union[T, null]` 与 `T?` 完全等价，
  `union[T, S, null]` 与 `(T | S)?` 等价（内部表示中 `null` 不作为成员保留，
  只设置可空标志）；把 `any` 赋给 `union` / `intersection` 注解时，`warn`
  模式给警告，`strict` 模式报错，需要显式写 `value as union[...]` 收窄，
  包括运行时参数检查：

  ```text
import std;
  func f(x: union[int, string]) {
    if (x is int) {
      x + 1;          // x: int
    } else {
      x.length();               // x: string
    }
  }
  ```

  支持 `if (x is T)`、`!`、`&&`、`match` 的 `case is T` 和后续 `default` 分支；也支持稳定字段路径：

  ```text
  struct Box { value: union[int, string]; }

  if (b.value is int) {
    b.value + 1;   // b.value: int
  }
  ```

  对字段/变量写入、接收者方法调用会撤销相关路径收窄；`||` 只做安全的负向收窄。赋值后收窄会回退到声明类型。收窄也适用于推断类型的变量（不只是带标注的固定类型），例如未标注函数的返回值。
- `A & B` 表示交集：值必须同时满足所有成员。参数、返回类型、字段和 `union` 成员都可以使用，例如：

  ```text
  proto Drawable { func draw(self); }
  proto Keyed { func key(self): int; }

  func render(x: Drawable & Keyed) {
    x.draw();
    x.key();
  }

  let v: union[Drawable & Keyed, int] = 1;
  ```

  `&` 的优先级高于 `|`：`A & B | C` 等价于 `(A & B) | C`。交集成员通常是 proto，也可以是具体类型；具体类型交集必须完全一致，否则报类型不匹配。交集与 `union` 一样主要由静态检查器保证：运行时类型标注不逐成员检查，`is` / 模式仍不接受带类型参数的复合类型。
- `tuple[A, B, C, ...]` 表示异构结构，值语法为 `(a, b, c, ...)`；现在支持 0、1、2 个及以上类型实参：`tuple[]`、`tuple[int]`、`tuple[int, string]`；索引和解构按位置得到类型；
- tuple 字面量也支持单元素和空 tuple：`(a,)`、`()`；单元素必须保留尾逗号，`(a)` 只是括号表达式；
- `pair[A, B]` / `tuple[...]` 的初始化只接受 tuple 字面量 `(a, b, ...)`；`[a, b]` 是 list 字面量，不是 pair/tuple：
  - `let p: pair[int, int] = (1, 2);` 合法；
  - `let p: pair[int, int] = [1, 2];` 报 `pair expects a tuple literal; use (a, b)`；
  - 函数参数同理：`f((1, 2))` 合法，`f([1, 2])` 在参数类型为 pair/tuple 时被拒绝；
- tuple 解构模式 `(a, b, ...)` 要求 subject 的静态类型是 `pair` / `tuple`，元素个数必须一致；
  `[a, b]` 仍是宽松序列模式，可以匹配 list、pair 和 tuple；
- `pair` / `tuple` / `union` 是静态类型：pair/tuple 在运行时仍是 frozen list，但打印为 `(a, b)`；单元素 tuple 打印为 `(a,)`，空 tuple 为 `()`；union / intersection 注解在运行时按成员检查（union 任一成员、intersection 全部成员），成员中的泛型实参和 ref 内层类型仍是静态-only；包含 `null` 的 union 归一化为可空类型，`null` 只接受可空类型。
- `match (a, b)` 统一按 tuple/pair subject 处理，tuple 模式 `(x, y)` 只匹配 tuple，序列模式 `[x, y]` 匹配任意二元素序列；传单个 tuple 参数使用 `f((a, b))`。
- `std.list.append` / `std.dict.keys` / `std.set.from_list` 等容器 builtin 作为一等值时保留类型变量模板：

  ```text
import std;
  let f = std.list.append;
  f([1], 2);        // list[int]
  f([1], "a");      // 错误
  ```

  该模板行为仅限已知容器 builtin；用户自定义泛型函数使用独立的推断和显式实参规则，见“用户自定义泛型”；
- `is` 和模式类型不接受函数类型签名：`f is (int) -> int` 会报错。

`is` 和模式类型接受普通类型，但不接受函数类型签名。泛型实参只做静态检查；运行时检查外层 shape（`pair` / `tuple` 还检查元素个数），union / intersection 会逐成员检查：

```text
x is list              // 允许
x is list<int>         // 允许：运行时只检查 list 外层
x is int | string      // 允许：逐成员检查
x is A & B             // 允许：逐成员检查
x is ref Point         // 允许：检查 ref 句柄
x is (int?)            // 允许：可空类型
x is (int) -> int      // 错误：function type signatures are not allowed in 'is'
```

`?` 紧跟在类型后表示可空：`x is int?` 等价于 `x is (int | null)`。当 `?` 后面（忽略空白与注释）是表达式起始 token 时，它按三元表达式解析：`x is T ? a : b`；否则按可空后缀解析：`x is T?`。需要强制可空时加括号：`x is (T?)`。函数返回类型中的 `?` 始终是可空后缀。

`x is ref T` 为真时会把 `x` 收窄为 `ref T`，因此可以直接调用 ref 接收者方法。

`x is T` 对强 ref 会检查目标：普通类型（`int` / `list` / struct / 结构式 proto / `Lockable` 等）解包一层 ref；`Hashable`、`Iterable` 和 `Callable` 都按目标判断（ref 作为 dict/set key 时也按目标值快照），`weak T` 不自动升级，`x is T` 需要先 `std.ref.upgrade`；`x is weak T` 检查弱句柄本身。

`for` 初始化部分也支持类型标注：

```text
import std;
for (let i: int = 0; i < 3; i++) {
  std.console.write(i);
}
```

解构声明：

```text
let {a, b} = {"a": 1, "b": 2};
let {a: x} = {"a": 9};              // key "a" 绑定到 x
let {"a-b": z} = {"a-b": 7};        // 非标识符 key 用字符串
let [h, ...t] = [1, 2, 3];
let (a, b) = (1, 2);                // tuple 模式
let a, b = (1, 2);                  // 同上：至少两个裸名字时可省略括号
let x = 1, 2;                      // 单目标：x = (1, 2)
let (c, [d, e]) = (1, (2, 3));      // tuple 外层 + list 内层
let {user: {name}} = {"user": {"name": "alice"}};

struct P { x: int; y: int; }
let P {x, y} = P { x: 1, y: 2 };

import aa;
let aa.bb.T { x } = aa.bb.T { x: 1 };
```

规则：

- 解构声明和 match pattern 都支持多级包路径，例如 `aa.bb.T { x }`、`aa.bb.E.A { n }`；

- `:` 左边是**字面量 key**，右边是绑定名；省略 `:` 时绑定名等于 key；
- dict 开放匹配：只要求列出的 key 存在，多余的忽略；
- `...rest` 收集未列出的键或剩余元素；
- list 没有 `...rest` 时要求长度完全相等；
- `(a, b, ...)` 是 tuple 模式：支持 `()`、`(a,)` 和至少两个元素，禁止 `...rest`，要求 subject 是 pair/tuple，元素个数一致；
- `let a, b = ...` / `const a, b = ...` 是 tuple 模式的括号省略形式：至少两个裸名字，不能带类型标注，不支持单元素或混合模式；
- 省略括号时 `=` 两侧个数必须一致：`let a, b = 1, 2;` 是解构；
  单个目标必须写括号打包：`let x = (1, 2);`，`let x = 1, 2;` 会报错；
  `let x = 1, y = 2;` 不是多变量声明，同样报错；
- `(a)` 是分组表达式，不是单元素 tuple 模式；单元素 tuple 模式必须写 `(a,)`；
- `[a, b]` 是宽松序列模式，仍可解构 pair/tuple；
- 缺 key、长度不匹配、struct 字段不匹配 → 运行时错误；
- 绑定进入当前作用域：`let` 可写，`const` 只读；
- 不支持默认值、多变量声明、`as` 整体绑定；对已有变量的解构赋值只支持语句形式 `a, b = ...`（见 4.9），不支持 `(a, b) = ...`；
- 未绑定的 key 可以通过 `...rest` 或先保留原值访问。

### 5.2 命名函数

```text
import std;
func add(a, b) {
  return a + b;
}

func typed_add(a: int, b: int) {
  return a + b;
}

func hello() {
  std.console.write("hello");
}

func double(x) -> x * 2;
```

- 参数用逗号分隔；
- 参数可以带可选的类型约束：`name: type`；
- 支持空参数；
- 支持默认参数：`name = expr` 或 `name: type = expr`；
- 默认参数必须排在必填参数之后；
- 默认值在调用时求值，可以引用更早的参数和方法中的 `self`，不能引用后面的参数；
- 默认值每次调用重新求值；
- 支持最后一个参数为可变参数；
- 函数体使用 `{ list }`；
- 单表达式可以写成 `-> exp`，隐含 `return`；
- 函数可以带返回类型标注：`func f(...): T { ... }` 或 `func f(...): T -> exp;`；
- 函数/lambda 的表达式体统一使用 `->`；`=>` 只用于 match/switch arm 和 FFI 返回类型；
- 表达式函数需要以 `;` 结束；
- 函数调用深度上限为 1000。

参数类型约束在调用时进行运行时检查；标量支持隐式扩宽（`byte`→`char`→`int`→`float`、`byte`→`int`），收窄必须显式转换并检查范围。支持：

```text
any int float number bool string char byte bytes
list dict deque heap set function builtin null userdata result error task generator socket listener websocket stream file pair tuple union
```

`std.traits.Callable` 是独立的 proto，不是内置类型名。

示例：

```text
import std;

func apply(fn: Callable, x: int) {
  return fn(x);
}

apply(std.math.sqrt, 16)
```

默认参数：

```text
func greet(name: string, greeting: string = "hello") {
  return greeting + ", " + name;
}

func offset(a: int, b: int = a + 1) -> b;

greet("alice");          // "hello, alice"
greet("alice", "hi");    // "hi, alice"
offset(10);              // 11
```

默认值可以引用更早的参数：

```text
func span(start: int, end: int = start + 1, step: int = end - start) {
  return [start, end, step];
}

span(3)                  // [3, 4, 1]
```

默认值读取后面的参数会报错：

```text
func bad(a = b + 1, b = 2) { ... }
bad()                    // parameter b is used before it is initialized
```

方法中的默认值可以引用 `self`：

```text
struct Box { v: int; }
impl Box {
  func add(self, x: int = self.v + 1) -> self.v + x;
}

Box { v: 10 }.add()      // 21
```

`self` 本身不能有默认值，proto 方法声明也不能有默认值。

表达式函数同样支持类型约束：

```text
func typed_double(x: int) -> x * 2;
func fetch_value(x) -> fetch(x);
```

返回类型标注：

```text
func numbers(): list<int> {
  return [1, 2];
}

func numbers_fast(): list<int> -> [1, 2];

func maybe(): int? {
  return;
}
```

- `: type` 是可选的静态返回类型；运行时不做转换或逐元素检查；
- 检查器会检查每个 `return` 表达式；`return;` 对非可空返回类型报错；
- 返回类型会传播到调用方，例如 `let xs: list[int] = numbers();` 后 `xs[0] = "a";` 会报错；
- 表达式体函数把 `-> exp` 当作隐式 `return exp` 检查；
- 方法也支持返回类型标注；
- 匿名函数也支持返回类型标注，例如 `func(x: int): int -> x * 2`；短 lambda 不支持，需要时请使用 `func`；
- 没有返回类型标注时，检查器会把函数体所有 `return` 表达式的类型 join 后作为函数结果（多个不同分支得到 union 或数值提升，例如 `int | string`、`number`）；
- 推导结果只用于静态检查，运行时仍按实际返回值工作；`return;` 不参与推导；
- 递归函数在自身函数体内调用时，结果类型在推导完成前仍是 `any`。

```text
func numbers(): list<int> {
  return [1, "a"];   // 错误：expected int, got string
}

func bad(): int {
  return;            // 错误：expected int, got null
}
```

inline 结构体方法 / impl 方法也支持表达式体：

```text
struct Box {
  v: int;
  func twice(self) -> self.v * 2;
}
impl Box { func half(self) -> self.v / 2; }
```

类型不匹配会报告运行时错误，例如：

```text
function add argument 1 (a) expects int, got string
```

可变参数：

```text
func sum(...nums: number) {
  let total = 0;
  for (let n in nums) {
    total = total + n;
  }
  return total;
}

sum()           // 0
sum(1, 2, 3)    // 6
```

规则：

- `...rest` 只能是最后一个参数；
- 最多一个可变参数；
- `rest` 在函数内是 `list`；
- 没有额外参数时是 `[]`；
- 类型标注作用于每个额外参数；
- 固定参数不足会报错；
- 方法中 `self` 仍是第一个固定参数，例如 `func std.math.log(self, ...items)`；
- proto 方法暂不支持可变参数。

调用点展开：

```text
let xs = [1, 2, 3];

sum(...xs)       // 6
sum(0, ...xs)    // 6
```

- `...expr` 只能出现在调用参数列表；
- `expr` 必须是 `list`；
- 展开项可以和普通参数混用。

匿名函数：

```text
let add = func(a, b) { return a + b; };
```

匿名函数的参数同样支持类型约束、默认值和可变参数。默认值规则与命名函数一致，例如 `let inc = func(x = 0) -> x + 1;`。

#### 5.2.1 命名函数装饰器

命名函数支持 `@expr` 装饰器：

```text
import std;
func trace(fn) {
  return func(...args) {
    std.console.write("enter");
    let result = fn(...args);
    std.console.write("exit");
    return result;
  };
}

@trace
func add(a, b) {
  return a + b;
}

add(1, 2)      // enter / exit / 3
```

规则：

- `@expr` 放在命名 `func` 声明前，可以连续写多个；
- 支持普通函数、generator 函数和 `export func`；
- `@` 写在声明最前面，例如 `@dec export func f`，而不是
  `export @dec func f`；
- 多个装饰器从下往上应用，`@a @b func f` 等价于 `a(b(f))`；
- 装饰器表达式在函数绑定前求值，因此不会被同名函数遮蔽；应用在函数创建后完成；
- 装饰器是普通高阶函数，不需要专用定义语法；
- 装饰器收到 unbound function；对 generator 函数，装饰器可以返回普通函数或 generator 函数，最终结果必须是 callable；
- 装饰器在声明执行时应用一次，不随函数调用重复执行；
- 函数名最终绑定到装饰后的值，递归调用会经过装饰器；
- 装饰器表达式支持名称、成员访问、调用、下标和括号表达式；任意表达式请加括号，例如 `@(make_decorator(x))`；
- 装饰器结果非 callable 时在声明执行时报 `expects callable`。

带参数的装饰器：

```text
import std;
func retry(times: int) {
  return func(fn) {
    return func(...args) {
      let result = null;
      for (let i in std.utils.range(times)) {
        result = fn(...args);
      }
      return result;
    };
  };
}

@retry(3)
func fetch(x) { return x; }
```

当前限制：

- 匿名函数和 `let f = func(...)` 仍然手动包装：`f = dec(f)`；
- 不支持 `struct` / `enum` / `proto` 声明装饰器；
- 不支持在 `let` / `const` 声明前写 `@`；
- 方法装饰器见 5.3.1。

### 5.3 结构体、impl 与 proto

结构体：

```text
import std;
struct Point {
  x: int;
  y: int;

  func length(self) {
    return std.math.sqrt(self.x * self.x + self.y * self.y);
  }

  func moved(self, dx: int, dy: int) {
    return Point { x: self.x + dx, y: self.y + dy };
  }
}

// impl 是补充：给同一类型追加更多方法
impl Point {
  func sum(self) { return self.x + self.y; }
}
```

构造和访问：

```text
let p = Point { x: 3, y: 4 };

p.x
p.x = 5;
p.length()
p.sum()
```

copy-with 与字段声明形式：

```text
struct Config {
  host: string = "localhost"; // 显式默认值；写入约束为 string
  port: int;                  // 隐式使用 int 默认值 0；写入约束为 int
  note = "none";              // 省略类型：约束为 any，默认值为 "none"
  extra;                      // 省略类型且无默认表达式：约束为 any，默认 null
}

let a = Config {};
let b = Config { port: 8080 };
let c = Config { ...a, port: 9090 };
let d = Point { ...p, x: 9 };
```

规则：

- 字段声明支持 `name: T = expr;`、`name: T;`、`name = expr;`、`name;` 四种形式；
- 类型标注是写入约束，字段的实际运行时类型由默认值/写入值决定；省略类型等价于 `any` 约束；
- `name: T;` 使用 `T` 的默认值；没有默认值的类型（如 `tensor`、`Array`、`Callable`、`ref T`）未显式写入且无 `= expr` 时，构造报 `field <name> of <Type> is required`；
- 未知字段、重复字段、字段类型/写入约束不匹配都会报错；
- 字段顺序不影响构造；
- 支持 copy-with：`Point { ...p, x: 9 }`，`...` 必须放在最前，后面的显式字段覆盖原字段；
- 默认值在定义包作用域中求值，每次构造重新求值且可变默认值（list/dict/struct 等）每次独立；不能引用 `self` 或其他字段；
- 泛型字段的默认值在实例化后判断：例如 `Box[int] {}` 可用 `value: T` 的 `int` 默认值，`Box[tensor] {}` 报字段必需；
- `std.struct.decode` 默认不填充默认值，缺失字段报错；传 `{"defaults": true}` 时对可省略字段求值默认值，无自然默认值的字段仍报错；
- `struct` 可直接声明方法，也可以只声明字段；inline 方法使用与 `impl Type`
  方法相同的 `func` 语法；
- `impl Type` 保留为补充手段，用于给同一类型追加更多方法；
- inline 方法与 `impl Type` 方法共享同一个方法命名空间；同一名字不能定义两次
  （inline / inline、inline / impl、impl / impl 都一样），重复时报
  `method repeated <name>`；`impl Type` 不能覆盖已有的 inline 方法；
- 方法第一个参数必须是显式 `self`；
- `self` 的类型隐式为当前结构体；
- 方法参数支持默认值，但 `self` 不能有默认值；默认值可以引用 `self` 和更早的参数；
- 方法通过实例调用：`p.length()`，调用时不传 `self`；
- 方法值可以提取：`let f = p.length; f()`；
- 方法值绑定提取时的结构体快照，之后修改原结构体不会影响它；
- 方法可以修改 `self` 的字段和下标，修改的是接收者副本，调用方原值不变；需要保留修改时返回新结构体；
- 结构体使用 copy-on-write 值语义；
- 字段和方法默认公开；名称以 `_` 开头的成员是“包私有”，定义所在包内的函数和方法可直接访问，其他包直接访问报 `private member`；`_` 不改变 struct literal、`std.meta`、序列化和 `std.ref.snapshot()` 的行为；
- 字段类型必须是已声明的类型；支持自引用，例如 `struct Node { value: int; next: Node?; }`；
  两个 `struct` 的普通值互递归字段不支持，需使用 `ref T?` / `weak T?`（见 5.3.3）；
- 普通值不允许创建环：`a.next = b; b.next = a;` 会报 `recursive value would create a cycle`；共享子结构（DAG）允许；使用 `ref` 字段的强引用环由 GC 回收，见 5.3.3；
- 字段可以保存 `Callable` / `function` 值，作为普通回调使用，不会自动绑定 `self`；
- 不支持继承、静态方法或动态添加方法；`std.ops` 定义的 `Add` / `Sub` / `Mul` /
  `Div` / `Mod` / `Pow` / `BitAnd` / `BitOr` / `BitXor` / `Shl` / `Shr` / `Ushr` /
  `Neg` / `Equatable` / `Comparable` proto 对应的 `op_*` 方法可
  用于用户类型重载运算符：当左操作数是静态已知的 struct/enum 且定义了匹配方法时，
  `a + b` 在类型检查阶段改写为 `a.op_add(b)`，`-a` 改写为 `a.op_neg()`，
  `a == b` / `a != b` 改用 `op_eq`，`< <= > >=` 改用 `op_cmp` 的符号；内置类型
  仍走原有 fast path，泛型类型变量仍使用显式方法调用。唯一例外是构造函数，见
  5.3.4；泛型 `struct` / `enum` / `proto` / 函数见“用户自定义泛型”；
- 内建容器的类型参数见变量类型标注章节。

#### 5.3.1 方法装饰器

inline 结构体方法和 `impl` 方法都支持 `@expr` 装饰器：

```text
import std;
func trace(fn) {
  return func(...args) {
    std.console.write("enter");
    let result = fn(...args);
    std.console.write("exit");
    return result;
  };
}

struct Point {
  x: int;
  y: int;

  @trace
  func area(self, scale: int = 1) {
    return self.x * self.y * scale;
  }
}

let p = Point { x: 3, y: 4 };
p.area()      // enter / exit / 12
```

规则：

- `@expr` 放在 `struct` 内的方法或 `impl` 方法声明前，可以连续写多个；
- 支持 inline 结构体方法和 `impl Type` 中的方法；proto 默认方法也走同一套
  方法签名检查；
- 多个装饰器从下往上应用，`@a @b func m` 等价于 `a(b(m))`；
- 装饰器在 `struct` / `impl` 声明执行时应用一次，不随方法调用重复执行；
- 装饰器就是普通高阶函数，不新增 `decorator` 关键字；
- 装饰器表达式支持名称、成员访问、调用和下标；任意表达式请加括号，例如 `@(make_decorator(x))`；
- 装饰器必须返回 callable，否则在方法安装时报告 `expects callable`；
- 方法装饰器收到的是 unbound function，`self` 是第一个参数；推荐用 `...args` 转发；
- 装饰器可以修改参数，包括 `args[0]`（`self`），再调用原方法；
- 调用点不变：`p.area()`、`let f = p.area; f()`，proto 默认方法也走同一套方法查找；
- `std.meta.methods` / `std.meta.protocols` 看到的方法签名不变；
- generator 方法也支持装饰器：生成的 wrapper 是普通函数，直接返回装饰器链产生的
  generator；是否惰性由装饰器决定，与自由函数的 generator 装饰器一致。
  `next` / `for` 仍按 generator 协议驱动，迭代、发送值和 `close` / `defer`
  语义保持。

generator 方法装饰器示例：

```text
import std;
func trace(fn) {
  return func(...args) {
    std.console.write("enter");
    return fn(...args);
  };
}

struct Counter { n: int; }

impl Counter {
  @trace
  func items(self) {
    for (let i in std.utils.range(self.n)) {
      yield i;
    }
  }
}

for (let x in Counter { n: 3 }.items()) {
  std.console.write(x);
}
// enter / 0 / 1 / 2
```

装饰器也可以返回 generator 函数，在 yield 之间做过滤或限流；此时只有装饰器
自身的逐元素逻辑有额外开销，不会为每个元素多生成一层 wrapper。

方法装饰器的默认值由生成的 wrapper 解析，因此装饰器看到的是已经补全默认值的参数；默认值仍可引用 `self` 和更早的参数，并在每次调用时重新求值。

当前限制：

- 自由函数装饰器见 5.2.1；
- 不支持 `struct` / `enum` / `proto` 声明装饰器；
- 被装饰方法不能使用解构参数；
- 被装饰方法可以调用会挂起的 API；wrapper 会在当前 fiber 上一起挂起；
- 装饰器不能改变方法名或声明签名。

带参数的装饰器就是返回装饰器的普通函数：

```text
import std;
func retry(times: int) {
  return func(fn) {
    return func(...args) {
      let result = null;
      for (let i in std.utils.range(times)) {
        result = fn(...args);
      }
      return result;
    };
  };
}

impl Point {
  @retry(3)
  func area(self) { return self.x * self.y; }
}
```

#### 5.3.2 挂起方法

方法可以调用会挂起的 API：

```text
import std;
struct Client {
  host: string;
}

impl Client {
  func get(self, path: string) {
    return await std.http.get_async(self.host + path);
  }
}

let c = Client { host: "http://127.0.0.1:8080" };
let result = c.get("/api");
```

规则：

- 方法调用返回普通值；方法内部等待 task 时在当前 fiber 挂起；
- 方法值 `let f = c.get; f("/api")` 同样会挂起；
- 方法内部可以使用 `defer`、默认参数和可变参数；
- 默认值在方法体执行前求值；
- `self` 是接收者副本；字段中的 userdata 等共享句柄正常共享，普通字段修改不会自动回写调用方；
- enum 方法和 proto 默认方法同样适用，所有方法语义一致；
- 需要显式 task 句柄时使用 `launch c.get("/api")`，再 `task.wait()`；
- generator 方法可以挂起后 `yield`，类型仍为 `generator[T]`。

结构体类型可用于类型标注：

```text
import std;
let p: Point = Point { x: 1, y: 2 };

func show(p: Point) {
  std.console.write(p.x);
}
```

跨包类型：

```text
// package aa
export struct P { x: int; }

// main
import aa;
let p: aa.P = aa.make();

import aa as lib;
let q: lib.P = lib.make();
```

多级包路径同样可用于类型位置、构造和字面量：

```text
// aa/bb.ski
package bb {
  export struct T { x: int; }
  export enum E { A { n: int; }; B; }
  impl T { func new(x: int) { return T { x: x }; } }
}

// main
import aa;

let p: aa.bb.T = aa.bb.T { x: 1 };
let e: aa.bb.E = aa.bb.E.A { n: 2 };
let b = aa.bb.E.B;
let q = aa.bb.T.new(3);
std.console.write_line(str(p is aa.bb.T));
let r = value as aa.bb.T;
```

- 类型默认只在声明包内可见；`export struct` / `export enum` 后才能通过包路径引用；
- `export proto` 已移除；proto 名称按包解析，不使用 `export` 建立实现关系；
- 限定类型名使用 `.`，支持 `aa.bb.T` / `std.linalg.Vector` 等多级路径；
- 多级路径也用于 struct 字面量、enum 变体、`Type.new(...)`、`is` 和 `as`；
- 未导出的类型不能通过 `aa.Hidden` 引用，但它的值仍能正常传递和调用方法；
- 其他包的类型只要方法签名匹配就满足 proto，不需要声明实现关系。

proto 定义接口：

```text
proto Drawable {
  func draw(self);
}
```

类型可以直接在 `struct` 内提供匹配方法，`impl Type` 也可以追加匹配方法：

```text
import std;
struct Point {
  x: int;
  y: int;
  func draw(self) {
    std.console.write("point");
  }
}

impl Point {
  func area(self) { return self.x * self.y; }
}
```

接口使用：

```text
func render(x: Drawable) {
  x.draw();
}

render(Point { x: 1, y: 2 });
```

规则：

- proto 可以包含方法签名和默认方法体，不包含字段或 proto 继承；
- 一致性是结构式的：方法名、参数个数、参数类型、`self` 接收者和返回类型都要匹配，不需要 `impl Proto for Type`；
- 没有默认体的签名必须由 inline 方法或 `impl Type` 方法匹配，否则不满足
  proto；
- inline 方法和 `impl Type` 的同名方法都覆盖 proto 默认方法；多个 proto
  提供同名默认方法而类型没有自己的实现时报冲突，需要在 `struct` 中直接实现，
  或在 `impl Type` 中显式实现；
- proto 方法声明不支持默认值和可变参数；inline 方法和 `impl Type` 方法可以
  额外提供默认值；
- enum 上的方法名不能与任意变体字段重名；
- proto 可以声明类型参数和默认方法体；不支持 proto 继承、关联类型和静态方法；`trait`、`impl Proto for Type`、`export proto` 和 `with` 协议简写均已移除；
- struct、enum 和 proto 名称共享类型命名空间，不能在同一个包中重名；
- 类型名按包注册，一个包对应一个源文件；不同包可以定义同名结构体或 proto；
- 未标注类型的方法调用按运行时能力查找；proto 标注和 `is Proto` 是结构式契约；跨包返回的结构体值仍可以通过字段和方法使用。

#### 5.3.3 `ref` / `weak` 与可选链

完整的行为总表见 [docs/ref-semantics.md](docs/ref-semantics.md)。

```text
import std;
struct Node {
  value: int;
  next: ref Node? = null;
  prev: weak Node? = null;
  func bump(self) { self.value = self.value + 1; }
}

let a = ref Node { value: 1 };
let b = ref Node { value: 2 };
a.next = b;
b.prev = a;
b.bump();
std.console.write(a.next.value);        // 2
std.console.write(b.prev?.value);       // 1
```

规则：

- `ref T` 是类型化、受 GC 管理的安全句柄；不支持地址运算、手动释放或裸指针；`T` 可以是泛型实例，例如 `ref Box[int]`、`weak Box[int]?`；泛型实参只做静态检查，运行时仍只校验外层类型；
- `weak(x)` 从 `ref T` 或 `weak T` 构造 `weak T`（`weak` 在表达式里是普通标识符，
  同名值绑定时优先；`weak(1)` 报类型错误）；`?` 作用于整个 `ref T` / `weak T`：`ref T?` 等价于 `(ref T)?`，表示**可空 ref**（默认 `null`），不是“指向可空值的 ref”；后者写成 `ref union[T, null]`，此时 ref 句柄本身非空、目标值可为 `null`；目前不支持 `ref (T?)` 写法；
- `T { ... }` 仍是普通值；只有 `ref T { ... }` 创建引用对象；
- 目标类型为 `ref T` 时，值可以隐式包装为引用（复制字段内容，原值不受后续修改影响）；反向 `ref T` → `T` 在目标是显式具体类型时自动解包为目标快照，无标注的 `let x = r` 保持 `ref T`，union（有显式 ref 成员时保持 ref；否则解包，最具体的具体成员唯一时解包）/ 协议 / `any` 目标保持 ref；需要明确取得快照时写 `r.*` / `std.ref.get(r)`；
- `value as ref T` 是静态断言：要求 `value` 已经是 `ref T`；它不会包装值，包装请用 `ref(value)`；
- `ref(expr)` 接受任意非 ref/weak/null 值；`ref(ref_value)` 和 `ref(null)` 报类型错误；
  `ref` 指向容器时，字段/下标读写会直接作用于目标，方法通过 ref 分派到目标：只读方法
  （`length` / `contains` / `get` / `keys` 等）返回值；返回容器的方法
  （`append` / `reverse` / `delete` 等）会把结果写回 ref 目标；`pop`
  返回 envelope，暂不支持；`ref.*` / `std.ref.get`
  返回快照，`std.ref.set` 替换目标；容器元素不做自动包装，
  `list[ref T]` 的元素需要写成 `ref(T { ... })`；
- 复制 `ref` 只复制句柄：`let c = a` 与原值指向同一对象；`a = b` 只重新绑定
  `a`；替换整个目标内容用 `a.* = T { ... }` 或 `std.ref.set(a, T { ... })`；
- 通过 `ref` 调用方法时 `self` 是句柄，方法内修改会持久化；普通值接收者仍是
  副本语义；
- 方法接收者默认是只读 `self`；`&self` 表示 inout 接收者，可以修改成员，正常返回后写回接收者；
- 当前写回支持变量 / 参数 / 全局名，以及静态类型已知的字段和下标（如 `obj.field`、`list[T][i]`、`dict[K, V][k]`）；非位置接收者会报 `&self method X requires a writable variable, field or index`，并提示 `ref(value)` 或 `std.inplace`；
- 只在正常返回时写回；抛错或控制流退出不写回；嵌套 `&self` 调用逐层写回；
- `&self` 方法返回后，闭包中捕获的 self、存入容器的 self、`ref(self)` 得到的副本后续修改都不会写回调用者；需要共享请显式使用 `ref`；
- 只读检查是规则集合：直接赋值 `self` / 成员、对 `self` 调用 `&self` 方法会被拒绝；不做别名或生命周期分析；
- 普通值不能把 `&self` 方法提取为方法值；`ref T` 接收者可以，提取出的方法值捕获 ref 句柄，调用时修改目标并持久化；
- proto 方法的 `self` 仍是无类型的；`&self` 方法可以实现 proto 方法；
- 不支持 `impl ref T` 形式；需要 inout 接收者时在方法上声明 `&self`；
- `&self` 的写回目标是可写位置：变量、参数、全局名、字段、下标或 ref 目标；非位置接收者报 `&self method X requires a writable variable, field or index`，并提示 `ref(value)` 或 `std.inplace`；
- `weak T` 只暴露 `upgrade()`：不能直接读字段，也不能调用目标的方法；
  先 `upgrade()` 得到 `ref T?`，再通过 ref 访问字段或方法；
- `&self` 方法在 fiber 中挂起时，接收者位置可能被其他 fiber 修改；恢复并正常返回后写回最终值；
- `self = ...` 禁止；需要修改时赋值成员，或返回新值；替换 ref 目标用 `self.* = v` 或 `std.ref.set(self, v)`；
- proto 方法可以声明 `&self`；声明 inout 的 proto 要求实现方法也是 `&self`；无类型 self 的 proto 仍接受普通或 `&self` 实现；
- 装饰器方法可以使用 `&self`：wrapper 继承接收者模式，hidden body 的最终 self 由外层写回；多次调用 body 时以最后一次为准，延迟调用不支持；
- `&self` 方法不能是 generator；
- `weak T` 不保活，保存 `{id, generation}`；目标回收后 generation 失效；
  弱引用只读，写入前必须 `std.ref.upgrade` 得到 `ref T`；
  弱句柄提供 `upgrade()` 方法：`w.upgrade()`（`weak T`）或 `w?.upgrade()`
  （`weak T?`，句柄为空时返回 `null`），返回 `ref T?`，目标已回收时为 `null`；
  `weak T` 不能直接读取字段（`w.field` 报错），只能调用 `upgrade()` 或目标的方法；
  初始化 `weak T` 或 `weak T?` 时可直接使用
  `ref T` / `weak T` / `null`，运行时会转成弱引用；裸 struct 值不能赋给 `weak T`；
- `?.` 是通用可选字段访问：`a?.b` 在 `a` 为 `null` 时返回 `null`，否则读取字段；
  可继续组合成员访问。紧跟在 `?.` 成员之后的调用会一起短路：
  `a?.b(args)` 在 `a` 为 `null` 时直接返回 `null`，不计算参数、也不调用；
- 不存在 `?()` / `?[i]` 语法：可空函数和可空 list 应先用 `as` 收窄类型，
  再调用或下标；
- 两个不同类型互引用时应使用 `ref T?` / `weak T?`；普通值字段不支持前向互递归；
- 强引用环交给 GC 回收；普通 `struct` / `list` / `dict` 值环仍报
  `recursive value would create a cycle`；
- ref heap 是线程本地的；`ref` / `weak`（包括嵌套在容器、struct、enum 字段中）
  不能跨线程发送，需要显式 `std.ref.snapshot(r)` 得到值语义快照，或使用
  owner 线程消息协议。

#### 5.3.4 构造函数

`impl Type` 或 inline 方法中，**没有 `self` 且名为 `new`** 的函数是构造函数：

```text
struct Point {
  x: float;
  y: float;

  func new(x, y) {
    if (x < 0.0) { std.error.fail!("x must be >= 0"); }
    return Point { x: x, y: y };
  }
}

let p = Point.new(3.0, 4.0);
let q = Point(5.0, 6.0);   // 等价于 Point.new(5.0, 6.0)
```

规则：

- 只能叫 `new`；其他无 `self` 方法仍报 `method requires self`；
- 返回类型隐式固定为 `Type`，**不能**写返回类型标注（`func new(...): Point` 报 `constructor return type is implicit`）；
- 只能通过类型名调用：`Point.new(...)`，或构造器糖 `Point(...)`；`p.new(...)`
  报方法不存在；
- `Type(args...)` 在 `Type` 不是可见值、且是带构造函数的 struct 时改写为
  `Type.new(args...)`；同名值绑定优先（`let Point = ...` 后 `Point(...)` 调用该值）；
  只适用于 struct，enum 仍使用变体字面量；没有构造函数的类型报
  `type X has no constructor`；泛型参数按 `new` 的常规推断处理；
- 限定名同样可用：`pkg.Type(args...)` / `std.pkg.Type(args...)` 在对应模块已
  import 时等价于 `pkg.Type.new(args...)`（与 struct 字面量一致）；
- 把类型名当普通值使用（如 `let f = Point;`）报
  `type Point is not a value; use Point.new(...) or Point { ... }`；
- 不能用于 `enum`，不能带装饰器；
- 构造函数返回普通的 struct 值（值语义）；目标类型是 `ref T` 时可以隐式包装为引用，
  反向读取需要显式 `ref.*` / `std.ref.get`，见 5.3.3。

### 5.4 枚举

```text
enum Event {
  UserMsg { text: string; };
  ToolResult { ok: bool; data: any; };
  Timeout;
}
```

构造：

```text
let a = Event.UserMsg { text: "hi" };
let b = Event.Timeout;
```

规则：

- 变体字段支持与 struct 相同的四种声明形式（`name: T = expr;`、`name: T;`、`name = expr;`、`name;`）；有可默认值的字段可以省略，无自然默认值的类型仍需显式提供；
- 未知字段、重复字段、字段类型/写入约束不匹配都会报错；
- 无载荷变体直接写成 `Event.Timeout`；
- 可省略字段都可用默认值时允许 `Event.Variant {}`；枚举类型的默认值取第一个声明变体并递归初始化；
- 默认值在定义包作用域中求值，每次构造重新求值且默认可变值每次独立；不能引用 `self` 或其他字段；
- copy-with 目前只支持 struct，不支持 enum；
- 载荷字段只读：`a.text` 可读，`a.text = ...` 会报错；
- 字段访问按当前变体校验：`Event.Timeout.text` 报错；
- enum 体不声明方法；方法只能写在 `impl Event` 中；方法内 `self` 只读，修改状态时返回新 enum；
- enum 方法同样按结构式规则满足 proto：只要 `impl Event` 的方法签名匹配即可；`Event` 也能用于 `is` 和类型标注；
- 方法名不能与任意变体的字段重名；
- `std.type.kind_of(e)` → `"enum"`，`std.type.name(e)` → `"Event"`，`std.type.package_name(e)` → 包名；
- 类型标注：`let e: Event = Event.UserMsg { text: "hi" };`；
- 相等按 `def + variant + payload` 比较。

```text
enum Shape {
  Circle { r: int; };
  Rect { w: int; h: int; };
}

impl Shape {
  func area(self) {
    return match (self) {
      case Shape.Circle { r } => r * r;
      case Shape.Rect { w, h } => w * h;
    };
  }

  func draw(self) { return self.area(); }
}
```

`match` 变体模式：

```text
match (e) {
  case Event.UserMsg { text } => text;
  case Event.ToolResult { ok: true, data: d } => d;
  case Event.Timeout => "timeout";
  default => "other";
}
```

多级包路径可以直接出现在 pattern 中：

```text
import aa;

match (value) {
  case aa.bb.T { x } => x;
  case aa.bb.E.A { n } => n;
  case aa.bb.E.B => 0;
}
```

- 同一变体可以出现多个 arm，靠字段模式或守卫分流；
- 未列出的载荷字段忽略，写错字段名报错；
- `case Event.Timeout` 只匹配该变体；
- `case Event.ToolResult { ... }` 匹配该变体的任意载荷。

JSON：

```text
import std;
std.json.stringify(Event.UserMsg { text: "hi" })
// {"$enum":"Event.UserMsg","payload":{"text":"hi"}}

std.json.stringify(Event.Timeout)
// {"$enum":"Event.Timeout","payload":{}}
```

暂不支持：互递归 enum（自引用 enum 已支持）、enum 的 JSON 自动解码。enum 可以作为 dict/set key：载荷字段递归可哈希时自动哈希，也可以实现 `std.dict_key.DictHashable` 自定义 hash。

### 5.5 生成器

生成器使用 `yield` 产出多个值，并由 `std.generator.*` 驱动。

```text
import std;

func numbers() {
  yield 1;
  yield 2;
  yield 3;
}

let g = numbers();

std.generator.next(g)
std.generator.next(g)
std.generator.next(g)
std.generator.next(g)
std.generator.done(g)
```

规则：

- 函数体中出现 `yield` 时，该函数自动成为生成器；
- 第一次 `std.generator.next` 才开始执行函数体；
- `std.generator.next(g[, value])` 返回 `{done: bool, value: ...}`，第一次 `next` 的发送值会被忽略；
- `yield;` 等价于 `yield null;`；
- `yield` 恢复时返回 `next(value)` 发送的值；
- `return` 的返回值作为结束时 `{done: true, value: ...}` 的 value；
- 可以直接 `for (let x in generator)`；
- `std.generator.close(g)` 关闭生成器并执行 `defer`；
- 挂起生成器被直接丢弃且仍有待执行 `defer` 时，会打印 warning，但不会执行清理；
- 提前 `break` 出 `for (let x in g())` 时，临时生成器会被丢弃并触发 warning；需要清理时先绑定变量并 `defer std.generator.close(g)`；
- 未开始的生成器调用 `close` 不会执行函数体；
- 已结束的生成器调用 `close` 返回 `false`；
- `close` 期间 `defer` 抛出的 `fail` 会传给调用方，可被 `on error` / `std.result.capture` 捕获；
- 正在运行的生成器不能关闭自己；
- 不提供 `std.generator.throw`；生成器内部错误使用 `fail`，调用方使用 `on error` / `std.result.capture`；
- 生成器依赖 Boost.Context 提供的有栈协程。

生成器可以直接迭代：

```text
import std;
for (let x in numbers()) {
  std.console.write(x);
}
```

向生成器发送值：

```text
import std;
func echo() {
  let x = yield 1;
  yield x + 1;
}

let g = echo();
std.generator.next(g)       // {done: false, value: 1}
std.generator.next(g, 10)   // {done: false, value: 11}
```

关闭生成器：

```text
import std;
func worker() {
  defer std.console.write("cleanup");
  yield 1;
  std.console.write("not reached after close");
}

let g = worker();
std.generator.next(g)
std.generator.close(g)      // cleanup，返回 true
std.generator.done(g)       // true
std.generator.next(g)       // {done: true, value: null}
```

错误传播：

```text
import std;
func broken() {
  std.error.fail!(std.error.new("io", "generator boom"));
  yield 1;
}

let g = broken();
let v = std.generator.next(g) on error(e) {
  std.console.write(std.error.kind(e));    // io
  std.console.write(str(e));               // generator boom
  std.error.recover!(0);
};
```

没有 `std.generator.throw`。需要从外部注入错误时，用 `next(g, error)` 发送一个 `error` 值，生成器内部再显式 `fail` 它：

```text
import std;
func worker() {
  let signal = yield 1;
  if (signal is error) {
    std.error.fail!(signal);
  }
  yield 2;
}

let g = worker();
std.generator.next(g)

let v = std.generator.next(g, std.error.new("cancel", "stop")) on error(e) {
  std.console.write(std.error.kind(e));    // cancel
  std.console.write(str(e));               // stop
  std.error.recover!(0);
};
```

生成器内部错误使用 `fail`，调用方用 `on error` 或 `std.result.capture` 恢复。

## 6. 宏

本章定义宏声明、展开规则和内置宏；宏调用本身是表达式形式。

第一批宏是内置 AST 语法糖，调用形式：

```text
name!(expr, ...)
name! { statements }
name!(expr, ...) { statements }
```

`!` 紧跟宏名；括号内只能是表达式参数，`{}` 中最多一个尾部 block。
宏名本身不是一等值，不能赋值或传入函数；宏调用在展开后是普通表达式，
可用于赋值等表达式位置。用户自定义 `macro` 声明已支持：同文件声明先于使用，
跨包用 `export macro` / `import {name!} from pkg;`，规则见本文“宏”章节。

用户宏可以声明为前缀调用或后缀调用：

```text
macro name(params) { ... }
export macro name(params) { ... }

postfix macro name(params) { ... }
export postfix macro name(params) { ... }

name!(args) { ... }              // 前缀调用
expr name!(args) { ... }         // 后缀调用，expr 是隐式接收者
```

后缀宏按 `PRIMARY` 优先级绑定，可以连续书写 `expr a!() b!()`。后缀调用的接收者
在模板中用 `#recv` 引用；它是 `expr` 片段，不参与 `#1` / `#2` 的编号，且显式
参数 `recv` 被保留。前缀宏不能写成后缀调用，后缀宏也不能省略接收者，两种情况
都会在展开时报错。内置宏中只有 `catch!` 是后缀宏。

用户宏定义模板用 `#name` 引用片段；调用点的尾部 block 用 `#N` 按位置引用实参。
`#N` 从 1 开始，只计括号内实参，没有 1–9 上限；尾部 block 自身不占编号。
后缀接收者 `#recv` 也不占用编号。
它只在用户宏的尾部 block 内合法，不是普通名字绑定，因此不会遮蔽同名变量。
`expr...` 的每个展开值各占一个位置；嵌套宏的 block 中 `#N` 绑定最近的宏调用。
`ident` 片段可用 `#n ## suffix` 或 `#n ## #m` 拼接标识符，结果按调用点名字处理；
成员名也可以用片段：`#a.#b` 展开为 `a.b`（`#b` 必须是 `ident` 片段）；
类型路径逐段解析：`let x: #p.#T = ...;` 中每一段都必须是 `ident` 片段；
`#(n)` 把 `ident` 片段转为普通字符串。`ident[a, b]` 给标识符片段声明调用点白名单，
在实参绑定时检查；受约束片段仍可拼接和字符串化。`expr[lvalue]`、`expr[const]`、
`expr[literal]` 分别要求实参是左值、常量表达式或字面量；`type[...]` 的每一项是普通
类型表达式，类型实参必须匹配其中至少一项（逗号表示任一）：`type[int, float]`、
`type[int | string]`、`type[A & B]`、`type[list]` 都可用。这些约束都在宏展开前检查。

`#t#?` 给类型片段加可空后缀：`t` 必须绑定到 `type` 片段，展开为 `t?`；
绑定到其他片段时报错。模板中的裸 `?` 始终按三元运算符解析，因此
`#c ? #a : #b` 不需要额外处理，可空类型统一写 `#t#?`。

`#each(name, fragment) { ... }` 在模板中重复一个块：`fragment` 必须是 `expr...`
参数，块体按元素个数展开，`#name` 在块内引用当前元素。循环变量可以嵌套，内层同名
变量遮蔽外层，也遮蔽同名的宏片段。展开结果是语句或实参序列，因此只能用在语句列表
或参数列表中；作为表达式语句时和普通表达式一样需要结尾 `;`。`#each` 后紧跟 `(`
时是重复形式，不能再当作普通占位符调用。

`#join(values, separator)` 在模板中按分隔符拼接展开项，分隔符须是宏期可确定的字符或字符串字面量
（包括通过 `expr` / `ident` 片段传入的字面量）；是否合法由展开结果所在位置的普通语法和类型检查决定：
- `values` 是 `expr...` 参数名（或 `#name...`）时展开该片段的全部项；
- 是列表字面量 `[a, b]`（包括绑定到 `expr` 参数的列表字面量）时静态展开为各元素；
- 在参数列表中是普通运行时表达式（例如列表变量 `args`）时展开为调用点 `...args` 运行时展开；
  其他位置是普通表达式时作为单个项；
- `separator` 为 `,` 时在参数列表和列表/元组字面量中拼接多个项，为 `;` 时在语句列表中拼接多条语句；
- `separator` 是二元运算符（如 `+`、`-`、`*`、`/`、`%`、`**`、`&&`、`||`、`|>`、比较或赋值运算符）
  时把各项折叠为表达式，例如 `#join([1, 2, 3], '+')` 展开为 `1 + 2 + 3`；`**` 与赋值右结合，比较不结合；
- 单项展开不插入分隔符，空列表展开为空序列（位于必须产生表达式的位置时报错）。`#join` 仍只是模板语法，
  不能当普通表达式在模板外求值。

首批宏：

```text
import std;
std.assert.that!(condition[, message])
std.assert.schema!(value, spec)

std.log.log!(level, message[, fields])
std.log.log_to!(logger, level, message[, fields])

capture! { statements }

try! { statements } catch!(e) { statements }
```

日志宏的 `level` 是 `ident[trace, debug, info, warn, error]` 片段，写裸标识符并在
实参绑定时校验白名单；用户宏可用同样的 `ident[a, b]` 写法。宏先检查
`enabled(level)`，级别关闭时 `message` / `fields` 不求值。
`capture! { ... }` 展开成 `std.result.capture(func() { ... })`，是 result-valued
捕获路径。`try! { ... } catch!(e) { ... }` 是默认宏别名加内置后缀展开：`try!` 提供
受保护的块表达式，`catch!` 展开成 `(#recv) on error(e) { ... }`。`try!` 不把错误
包装成 `result`，成功值直接就是块表达式的值。两者也有规范路径
`std.error.try!` / `std.error.catch!`，可显式写出。

宏在 typecheck 前展开成普通 AST，不提供类型内省、编译期执行、递归展开或专用
opcode。用户宏另有受限 `type` 片段，把调用点的类型放进类型位置；类型实参按参数声明的片段类别直接解析，简单类型名和复合类型（如 `list[int]`、`(int) -> int`）都直接写，`type[...]`
可以在实参绑定阶段用类型表达式限制实参（`type[list]`、`type[A & B]`、
`type[int | string]`；逗号表示任一）；
详细规则见本文“宏”章节。

调用简写 `name!`（零参数）和 `name! x`（单个 `NAME` 参数）已实现；列表、字典、
表达式、嵌套宏和成员链仍写括号。控制流宏 `fail!` / `recover!` / `pass!` 与任务宏
`wait!`（规范路径 `std.task.wait!`，展开为 `#expr.wait()`）已实现，见本文“宏”章节。

保留的默认宏绑定有 `capture!` / `fail!` / `recover!` / `pass!` / `wait!` /
`try!` / `catch!` / `assert!` / `assert_schema!` / `lock!` / `lock_as!`；
它们是解析期便利别名，规范路径为 `std.result.capture!`、
`std.error.*!`、`std.task.wait!`、`std.assert.that!`、`std.assert.schema!`、
`std.sync.lock!`、`std.sync.lock_as!`。`iter!` 已移除，迭代使用 `x.iter()` 或
`std.iter.*`；日志宏没有裸名别名，必须写 `std.log.*!`。规范路径始终可以显式调用，
包括后缀形式 `expr std.error.catch!(e) { ... }`；用户宏只遮蔽裸名。
用户宏可用 `export macro name(params) { ... }` 或
`export postfix macro name(params) { ... }` 导出，再用
`import {name! [as alias]} from pkg;` 跨包导入；宏导入在解析期绑定，只读取导出
模板、不执行包代码，且与值/类型选择项互不冲突。

## 7. 语句与控制流

### 7.1 表达式语句

是否强制分号取决于**是否指定了脚本文件**，而不是是否显示 `> ` 提示符：

```text
1 + 2;   // ski script.ski
1 + 2    // 管道输入或 REPL（无脚本文件）
```

- 运行脚本文件（`ski script.ski`）是非交互模式，顶层普通表达式必须写结尾 `;`。
- 没有脚本文件时按交互顶层处理，包括无提示符的管道输入和 `ski -i` 的提示符 REPL：普通表达式、赋值和自增可以省略结尾分号；`let` / `const`（含解构）、`import` / `include`、`defer`、`return` / `break` / `continue` / `goto` 必须写分号；`if` / `while` / `for` / `switch` / `func` / `struct` / `enum` / `proto` / `macro` 等块语句不需要。
- `do { ... }` 块表达式语句和 `expr on error(e) { ... }` 表达式语句在脚本文件中必须写结尾 `;`；交互顶层按普通表达式规则可省略。
- 带尾块的宏调用作为语句时，在脚本和交互顶层都可省略结尾分号：词法器在 `}` 后 peek，若下一个 token 不能延续表达式（换行就是这种情况）就自动补上分隔符。因此交互模式按回车即求值，不会为了等待下一行而阻塞。

代码块中的表达式语句需要分号：

```text
import std;
{
  1 + 2;
  std.console.write("ok");
}
```

`if` / `while` / `for` / `func` / `package` 的块结束处不需要分号。

### 7.2 条件语句

```text
if (condition) {
  ...
}

if (condition) {
  ...
} else {
  ...
}

if (a) {
  ...
} else if (b) {
  ...
} else {
  ...
}
```

条件可以放在圆括号中，也可以省略（Go 风格）：

```text
if x { ... }
if x { ... } else { ... }
```

`if` / `while` / `for` / `do` 的带括号主体可以是代码块，也可以是单条语句；单条表达式语句需要分号。省略条件括号时，`if` / `while` / `for` 的 body 必须使用 `{ ... }`；`do` 仍可写单条语句，例如 `do i = i + 1; while i < 2;`。

如果条件本身以 `(` 开头，会按带括号形式解析；想让整个条件被括号包围时写成 `if (x + y) { ... }`。条件中的 dict、struct、函数或 `match` 等复合字面量必须用括号包起来：

```text
if (d == {"a": 1}) { ... }
if ((Point { x: 1 }) is Point) { ... }
```

Ski 提倡紧凑 K&R 风格：`{` 贴头部行，`}` 与后续 `else` / `while` 同行，末尾 `}` 单独一行；`ski fmt` 统一输出该风格。唯一强制要求是省略括号的控制头必须严格紧凑：`if cond` / `else if cond` / `while cond` / `for x in xs` 的 `{` 不允许换行。进入 `{}` 后可以自由换行，表达式和字面量内部的换行仍然会被忽略。

`ski fmt --max-width N`（默认 `100`，`0` 表示关闭）控制自动折行。行宽超出时，只在 `()` 参数/实参、`[]` 列表/类型参数、`{}` 字典字面量以及 `do {}` 块的分隔符后折行：参数按逗号一项一行，`do {}` 内按分号一条语句一行，闭合符号和尾随 `;` 留在最后一项所在行。带 `//` 行尾注释的行不参与自动折行，注释位置保持不变。折行只插入换行和缩进，不增删 token。

### 7.3 while / do while

```text
while (condition) {
  ...
}

while condition {
  ...
}

do {
  ...
} while (condition);

do {
  ...
} while condition;
```

`do ... while` 至少执行一次循环体。`}` 后直接跟 `while` 时按循环解析；独立的取值块在 `}` 后要写 `;`，再跟 `while` 就是另一条语句。推荐把循环的 `while` 紧接在 `}` 后面，`ski fmt` 会输出成 `} while (...);` 的紧凑形式。带括号形式的结尾分号可以省略，也可以保留（会当作空语句）；省略条件括号的形式必须以 `;` 结尾。

### 7.4 for

```text
import std;
for (let i = 0; i < 10; i = i + 1) {
  std.console.write(i);
}

for (;;) {
  break;
}

// 省略头部圆括号
for let i = 0; i < 10; i = i + 1 {
  std.console.write(i);
}
```

- 三个部分都可以为空；
- 初始化部分支持空、表达式或 `let` 声明；
- 条件和步进部分支持空或表达式；
- 省略头部括号时，body 必须是 `{ ... }`；
- 省略括号时，`for i = 0; ...` 是赋值，`i` 必须已经声明；要新建变量请写 `for let i = 0; ...`。

`for ... in`：

```text
import std;
for (let x in [1, 2, 3]) {
  std.console.write(x);
}

for (let entry in {"a": 1, "b": 2}) {
  std.console.write(entry[0] + "=" + str(entry[1]));
}

for (let key in ({"a": 1, "b": 2}).keys()) {
  std.console.write(key);
}

for (let key, value in {"a": 1, "b": 2}) {
  std.console.write(key + "=" + str(value));
}
```

可以省略 `let` 和圆括号：

```text
import std;
for x in [1, 2, 3] {
  std.console.write(x);
}

for key, value in {"a": 1, "b": 2} {
  std.console.write(key + "=" + str(value));
}

for a, b in [(1, "x"), (2, "y")] {
  std.console.write(str(a) + ":" + b);
}

for a, b, c in [(1, "x", true)] {
  std.console.write(str(a) + ":" + b + ":" + str(c));
}
```

`(a, b, c, ...)` 形式按 tuple 解构每个元素；在没有歧义时括号也可以省略：

```text
import std;
for (a, b) in [(1, "x"), (2, "y")] {
  std.console.write(str(a) + ":" + b);
}

for (a, b, c) in [(1, "x", true), (2, "y", false)] {
  std.console.write(str(a) + ":" + b + ":" + str(c));
}

func triples(): list<tuple<int, string, bool>> {
  return [(1, "x", true)];
}

for (a, b, c) in triples() {
  std.console.write(str(a) + ":" + b + ":" + str(c));
}

for a, b, c in triples() {
  std.console.write(str(a) + ":" + b + ":" + str(c));
}
```

这种形式与双变量 dict 形式不同：

- `for k, v in dict` 绑定 dict 的 key / value；
- `for a, b in pair_iterable` 在 iterable 不是 dict 时做 tuple 解构；
- `for (a, b, ...) in iterable` 始终按显式 tuple 解构处理；
- 元素静态类型必须是 pair 或 tuple，元素个数必须一致；
- 可用于 list、generator 等单值迭代；生成器每个 `yield` 的值会被解构；
- 循环体必须使用 `{ ... }` 形式。

这种写法等价于对应的 `for (let ... in ...)`。规则：

- 单变量形式：`for (let NAME in exp)` 或 `for NAME in exp`；
- 双变量形式：`for (let NAME1, NAME2 in exp)` 或 `for NAME1, NAME2 in exp`；iterable 是 dict 时绑定 key/value，非 dict 时按 tuple 解构；静态类型是 `any` 时保留运行时 dict key/value 行为；
- tuple 解构形式：`for (NAME1, NAME2, ...) in exp { ... }` 或省略括号的 `for NAME1, NAME2, ... in exp { ... }`，对每个元素做 pair/tuple 解构；元素静态类型必须是 pair 或 tuple，元素个数必须一致；
- 显式惰性迭代使用 `std.list.iter(xs)`、`std.dict.iter_keys(d)`、`std.dict.iter_values(d)`、`std.dict.iter_items(d)` 或 `std.dict.iter(d)`；这些返回 generator，可直接用于 `for` 或 `std.iter.*`；
- 省略形式中的循环变量是块级新变量，会遮蔽外层同名变量，循环结束后外层变量不变；
- 省略形式的循环体必须是 `{ ... }`，不支持单条语句；
- 操作数以 dict 字面量开头时可以省略括号，例如 `for k, v in {"a": 1}`；
- 操作数本身以 struct / 函数 / match 等复合字面量结尾时仍要加括号，例如
  `for p in (Point { x: 1 })`；
- `in` 是 contextual keyword：在 `for` 循环变量列表后作分隔符，在表达式中作
  成员测试运算符（`x in xs` / `x not in xs`，见 4.2）；在声明名、字段名或
  纯名字位置仍是普通标识符，例如 `let in = 1;`；
- 省略形式在顶层要求 `{` 和头部同一行，规则与 `if` / `while` 相同；
- list 单变量遍历元素；需要下标时用 `std.utils.range(list.length())` 或 C 风格 `for`；
- deque / heap / set 单变量遍历元素（heap 按层序，set 按插入顺序）；
- dict 单变量遍历 entry pair，双变量得到 `key, value`；遍历 key 使用 `dict.keys()` 或 `dict.iter_keys(d)`；非 dict 的双变量按 tuple 解构；静态类型是 `any` 的双变量保留运行时 dict key/value 行为；
- string 单变量遍历 UTF-8 字符，元素是 `char`；
- bytes 单变量遍历 `0..255` 的字节值；
- 用户类型必须满足 `std.traits.Iterable`（`iter(self): generator[T]`）才能被 `for` 遍历；不满足时编译期报错；静态类型是 `any` 时运行时检查；
- 强 `ref T` 在 `T` 可迭代时也可被 `for` 遍历，循环会解包一层 ref 并迭代目标；`weak T` 需要先 `std.ref.upgrade`；
- 可以配合 `std.utils.range()` 做计数循环；
- 被遍历对象在循环开始时求值一次；
- 循环变量只存在于循环作用域；
- 支持 `break` / `continue` / `return`。

`std.iter.for_each(iterable, fn)` 逐个调用 `fn` 并返回 `null`：

```ski
import std;

std.iter.for_each([1, 2, 3], func(x) { std.console.write(x); });
std.iter.for_each([10, 20], func(i, x) { std.console.write_line(str(i) + ":" + str(x)); });
std.iter.for_each({"a": 1}, func(k, v) { std.console.write_line(k + "=" + str(v)); });
```

- 支持 list / dict / string / bytes / set / deque / heap / generator；
- 1 个参数：接收元素；dict 接收 key；
- 2 个参数：list / string / bytes / set / deque / heap / generator 接收 `(index, value)`，dict 接收 `(key, value)`；
- 忽略回调返回值，返回 `null`；
- 回调里的 `break` / `continue` 不可用，`return` 只退出回调本身；
- 回调错误会向上传播；
- 返回 task 的回调不会被自动等待。

### 7.5 switch

```text
import std;
switch (value) {
  case 1 => std.console.write("one");

  case 2, 3 => {
    std.console.write("two or three");
  }

  default => std.console.write("other");
}

// 省略条件圆括号
switch value {
  case 1 => std.console.write("one");
  default => std.console.write("other");
}
```

规则：

- `switch` 的选择值只求值一次；
- 按 case 顺序匹配，匹配成功后不再尝试后续 case；
- 没有 fallthrough，不需要用 `break` 阻止贯穿；
- `case` 值用逗号分隔，例如 `case 1, 2, 3`；
- case 体可以是单条语句或代码块，并且有独立作用域；
- `default` 可选，只能出现一次，且必须放在最后；
- `break` 退出当前 switch；
- `continue` 作用于外层循环；
- `return` 退出函数。

支持的 switch 值类型：

```text
int
bool
string
char
byte
bytes
null
```

不支持：

```text
float
list
dict
function
builtin
userdata
result
```

浮点相等容易产生 `0.1 + 0.2 != 0.3`、`NaN` 等问题，因此 switch 不支持 float；浮点判断请使用 `if/else`。

case 值按值比较，使用 `==` 语义；case 值本身不能是逻辑或比较表达式：

```text
switch (x) {
  case x > 1 && x < 5 => ...   // 错误：case 值不能是条件表达式
}
```

需要条件判断时使用 `if / else if`。当前不支持 `case int` 这种类型模式；`int` 只是内置函数值，会作为不支持的 case 值报错。

示例：

```text
import std;
switch (std.bytes.from_hex("00ff")) {
  case std.bytes.from_hex("00ff") => std.console.write("bytes match");
}

switch (null) {
  case null => std.console.write("null");
  default => std.console.write("other");
}
```

### 7.6 match

`match` 是**表达式**：按顺序尝试模式，返回第一个匹配 arm 的值。

```text
let next = match (state) {
  case "idle" => "planning";

  case {kind: "tool_result", ok: true, data: d} => d;

  case [head, ...tail] => head;

  case n if n > 10 => n;

  case is int as n => n;

  case is Point as p => p.x;

  case Point {x, y} => x + y;

  default => state;
};
```

条件圆括号可以省略：`match state { ... }`。如果 subject 以 `(` 开头，会按 `match (subject) { ... }` 解析；subject 中的复合字面量需要括号。

规则：

- 选择值只求值一次；
- 首匹配生效，无 fallthrough；
- arm 体可以是单条语句或代码块；表达式 arm 需要 `;`，块不需要；
- arm 的值是块内最后一条语句的值；
- 绑定只读，作用域限于该 arm；
- `if` 守卫失败时继续尝试下一个 arm；
- 没有 arm 命中且没有 `default` → 运行时错误 `match: no arm matched`；
- enum 匹配在没有 `default` 且缺少变体时报告 `match is not exhaustive: missing Enum.Variant`；
- `case _` 与 `default` 等价，都是兜底 arm；裸 `_ =>` 不合法
  （必须写 `case _ =>`）；
- `case is Type` 是类型模式，例如 `case is int`、`case is Point`；
- 模式匹配无副作用，不能调用函数，也不能写比较表达式；
- 不支持 float 字面量，浮点判断用 `if/else`；
- `as` 可以把整个匹配值绑定到变量：`case Point {x} as p => ...`；
- `case == CONST` 匹配一个常量/名字/无载荷枚举变体；
- `match (a, b)` 是 tuple/pair subject；tuple 模式 `(x, y)` 只匹配 tuple，序列模式 `[x, y]` 匹配任意二元素序列。

支持的模式：

| 模式 | 示例 | 说明 |
|---|---|---|
| 字面量 | `1`、`"idle"`、`'a'`、`true`、`null` | 按 `==` 比较 |
| 值模式 | `case == IDLE`、`case == E.A` | 匹配常量、名字或无载荷枚举变体 |
| 绑定 | `x` | 匹配任意值并绑定 |
| 通配 | `_` | 匹配任意值，不绑定 |
| 整体绑定 | `p as Point {x}` | 先匹配子模式，再把整个值绑定到 `p` |
| 类型 | `case is int`、`case is Point as p` | 按运行时类型匹配，支持内建类型、结构体、enum 和 proto |
| or | `case 1 \| 2`、`case E.A \| E.B` | 任一子模式匹配即可 |
| 整数范围 | `case 1..9` | 包含两端，按 int 比较 |
| dict | `{kind: "tool", data: d}` | 开放匹配，只要求列出的字符串 key 存在 |
| dict rest | `{kind, ...rest}` | `rest` 收集未列出的键 |
| list | `[a, b]` | 定长匹配 |
| list rest | `[h, ...t]` | `t` 是剩余元素组成的新 list |
| tuple | `(a, b)` | 只匹配 pair/tuple，固定长度，禁止 rest |
| struct | `Point {x, y}` | 按字段匹配，未知字段报错 |
| struct 任意 | `Point {}` / `Point { ... }` | 只校验类型 |
| dict 任意 | `{...}` | 匹配任意 dict |
| 守卫 | `case n if n > 0 => ...` | 守卫可访问已绑定变量 |

多值 scrutinee：

```text
match (state, event) {
  case [State.Idle, Event.UserMsg { text }] =>
    State.Planning { goal: text };
  default => state;
}
```

等价于 `match ([state, event])`，所以模式要写成 list 模式。

示例：

```text
import std;
std.console.write(match ({"kind": "tool", "ok": true, "data": [1, 2]}) {
  case {kind: "tool", ok: true, data: d} => d;
  default => null;
});
```

`std.regex.match` 的 `match` 是字段名，不受关键字影响，仍然可用：

```text
import std;
std.regex.match("a+", "aaa")
```

### 7.7 代码块

```text
import std;
{
  let x = 1;
  std.console.write(x);
}

{ ; }
```

空代码块可以写在控制流/函数体位置（如 `if (x) {}`、`func f() {}`），也可以显式写成 `{ ; }`。`->` 后的第一个 `{}` 是空 lambda 块体（返回 `null`）。块内单独出现的 `{}` 按空字典表达式处理；表达式位置的 `{}` 也是空字典。

### 7.8 return / break / continue

```text
return;
return value;
break;
continue;

break outer;
continue outer;
```

- `return` 只能用于函数；
- `break` 可用于循环或 switch；
- `continue` 只能用于循环；
- 都需要分号。

带标签的控制流：

```text
import std;
outer: for (let i in [1, 2, 3]) {
  for (let j in [1, 2, 3]) {
    if (i == 2 && j == 2) {
      break outer;
    }
    std.console.write(str(i) + "," + str(j));
  }
}
```

`goto`：

```text
import std;
func f() {
  goto done;
  std.console.write("skipped");
  done: return 1;
}
```

规则：

- 标签写成 `NAME: statement`，可以修饰任意语句；
- `break NAME;` 只能指向当前位置外层的循环或 switch label；`continue NAME;` 只能指向外层循环 label；否则报错；
- 标签必须是行首（允许缩进）的第一个代码 token；
- `label` 不再是关键字，可以作为普通标识符使用；
- label 是函数级命名空间，嵌套函数和 lambda 各自独立；同一函数内重复 label 报错；
- `goto NAME;` 跳到当前块或外层块的标签；不能跳入内层块或兄弟块；
- 无标签的 `break` / `continue` 仍然作用于最近的循环或 switch；
- 含 `yield` 的生成器函数禁止使用 `goto`；
- 同一块内 `goto` 不能向前或向后跨越 `let` / `const` 声明；
- 未被任何 `goto` / `break` / `continue` 引用的 label 会产生 warning；
- 无标签的越界 `break` / `continue` 仍报 `break outside loop` / `continue outside loop`；带标签时找不到目标报 `break target NAME not found in this function` / `continue target NAME not found in this function`，目标存在但不是外层循环或 switch 时报对应错误；`goto` 找不到当前作用域链内的标签时报 `goto target NAME not found in this block`。

### 7.9 错误处理

抛出错误：

```text
func parse_positive(text) {
  let n = int(text);

  if (n <= 0) {
    std.error.fail!("must be positive: " + str(n));
  }

  return n;
}
```

捕获错误：

```text
import std;
let n = parse_positive("0") on error(e) {
  std.console.write("bad input: " + str(e));
  std.error.recover!(0);
};
```

规则：

- `std.error.fail!(expr);` 抛出错误；
- `std.error.fail!();` 抛出空错误；
- 普通值会被包装成 `error(kind="fail", message=...)`；
- `call() on error(e) { ... }` 捕获 `fail`、运行时错误和 `result.err`；
  `on` / `error` 只在紧贴表达式的 `on error(...)` 中作为 contextual keyword，
  变量名 `on` / `error`、字段 `.on` / `.error` 与类型名 `error` 不受影响；
  两者之间只有空格、制表符或换行且没有注释时，`ski fmt` 会合并到同一行；
- `result.ok(v) on error(...)` 直接得到 `v`，不执行 handler；
- `e` 是 `error` 值，只在 handler 作用域内有效；
- `str(e)` 或 `std.error.message(e)` 取得消息；
- `std.error.kind(e)` 取得错误类别；
- handler 必须以 `std.error.recover!`、`std.error.pass!` 或 `std.error.fail!` 结束，或通过 `return` / `break` / `continue` / `goto` 退出；
- `on error()` 可以不绑定错误值；需要检查错误时用 `on error(e)`；
- `std.task.wait!(t) on error(e) { ... }`、`await f() on error(e) { ... }` 的
  handler 覆盖任务错误，可直接捕获任务内的 `fail`；被观察的任务不会再报
  detached task 诊断；
- `launch f() on error(...)` 会给出 `launch` warning：handler 只覆盖启动调用，
  不能捕获任务体内的 `fail`；请改用 `await f() on error(...)`；
- `std.error.recover!(expr);` 结束 handler，并把 `expr` 作为整个 `on error` 表达式的值；
- `std.error.recover!();` 等价于 `std.error.recover!(null);`；
- `std.error.pass!(e);` 继续向外层传播错误；
- handler 可以用 `return`、`break`、`continue` 或 `goto` 退出；控制流退出时原始错误视为已处理；
- 默认参数值和 `defer` 表达式中的 handler 仍只允许 `std.error.recover!` / `std.error.pass!` / `std.error.fail!`；
- `std.error.recover!` / `std.error.pass!` 只能出现在 handler 内；
- 未捕获的错误在脚本顶层报错并停止脚本。

`try!` / `catch!` 是同一套错误语义的默认宏别名写法：

```text
import std;
let n = try! {
  std.error.fail!("boom");
} catch!(e) {
  std.console.write(str(e));              // boom
  std.error.recover!(0);
};
```

`try! { ... }` 提供受保护的块表达式，`expr catch!(e) { ... }` 展开为
`expr on error(e) { ... }`。规范路径 `std.error.try!` / `std.error.catch!` 可以
显式写出，后缀形式如 `expr std.error.catch!(e) { ... }`。`try!` 不包装 `result`：
成功时整个表达式就是块的值，失败时由 handler 的 `recover` 给出恢复值。要得到
result 值本身时使用 `capture! { ... }` / `std.result.capture`。

`on error` 也直接消费 `result`：

```text
import std;
func parse(s) {
  if (s == "") { return std.result.err("empty"); }
  return std.result.ok(42);
}

let n = parse(input) on error(e) {
  std.console.write(str(e));
  std.error.recover!(0);
};
```

| `expr` 的结果 | `on error` 的行为 |
|---|---|
| `ok(v)` | 表达式值是 `v` |
| `err(e)` | 执行 handler |
| `std.error.fail!` / 运行时错误 | 执行 handler |
| 普通值 | 原样返回 |

- `ok` 只解包一层；
- 不会自动解包嵌套在普通表达式里的 result；
- 如果只想拿到 result 本身，不要对它使用 `on error`。

示例：

```text
import std;
func load() {
  let n = parse_positive("-1") on error(e) {
    std.console.write("load failed: " + str(e));
    std.error.pass!(e);
  };

  return n;
}

load() on error(e) {
  std.console.write("top: " + str(e));
  std.error.recover!(0);
};
```

`do { ... }` 是块表达式：

它用于需要值的位置，例如 `let a = do { ... };`、函数参数或返回值。如果只是想开一个局部作用域，写裸 `{ ... }`；作为脚本语句时必须写结尾 `;`。普通代码块（函数体、`if` / `while` / `for` 体、`-> { ... }` 的 lambda 体）继续使用裸 `{ ... }`。

```text
import std;
let n = do {
  let a = parse_positive(input);
  a * 2;
};

let safe = do {
  let a = parse_positive(input);
  a * 2;
} on error(e) {
  std.console.write("bad: " + str(e));
  std.error.recover!(0);
};
```

规则：

- 块的值是最后一个语句的值：表达式和赋值取其值；`let` / `const` / 函数等声明、`while` / `for`、空块为 `null`；
- 块内语句仍然必须写分号，包括最后一条；
- `on error` 可选；`std.error.recover!` 的值成为整个 `do { ... } on error` 表达式的值；
- `return` / `break` / `continue` 直接穿出块；在块表达式中使用 `return` 会发出警告（包括 `-> do { ... }` 和 lambda 体内的 `do { ... }`），推荐用块的最后一条表达式作为值，或改用裸 `{ ... }` 写普通语句块；
- 该警告只针对块表达式；`do { ... } while (...)` 循环体中的 `return` 不触发警告；`-> { ... }` 直接作为 lambda 块体时也不触发该警告；
- `do { ... }` 和 `on error(e) { ... }` 作为脚本语句时必须写末尾 `;`，交互顶层按普通表达式规则可省略；

`std.error.fail!` 接受任意值，但统一转换成 `error`：

```text
import std;
std.error.fail!(42);
std.error.fail!({"code": 7, "message": "bad"});
std.error.fail!(std.error.new("io", "bad"));
```

需要保留错误类别时，直接抛出 `error`：

```text
import std;
func load() {
  std.error.fail!(std.error.new("io", "open failed"));
}
```

### 7.9.1 result 与 task 错误

```text
import std;

let r = std.result.capture(func() {
  return std.net.tcp_connect("127.0.0.1", 1, 100);
});

std.result.is_err(r)
std.result.error(r)
```

task 错误恢复：

```text
import std;
let t = launch std.net.tcp_connect_async("127.0.0.1", 1, 1000);
let r = std.task.catch(t).wait();
std.result.is_err(r)
```

Result 函数：

```text
import std;
std.result.ok(value)
std.result.err(message)
std.result.is_ok(result)
std.result.is_err(result)
std.result.unwrap(result)
std.result.unwrap_or(result, default)
std.result.value(result)
std.result.error(result)
std.result.capture(fn)

std.error.new(kind, message)
std.error.new(message)
std.error.kind(error)
std.error.message(error)
```

规则：

- `result` 和 `error` 是独立类型；
- `ok(result)` 为真，`err(result)` 为假；
- `std.result.error(result)` 返回 `error` 值，`str(error)` 返回消息；
- `fail` 和 `std.result.err` 会把普通值包装成 `error`；
- `capture` 捕获同步 `fail` 和运行时错误，不打印错误；
- `std.result.unwrap` 在 `err` 时通过 `fail` 抛出；
- `std.task.catch(task)` 返回总会以 result 完成的 task；
- `std.task.catch(task).wait()` 可以恢复 task 失败；
- `std.task.try_wait` / `try_wait_all` 是同步 result 等待；
- `on error` 捕获显式 `fail`、运行时错误和 `result.err`，并对 `result.ok` 解包。

### 7.10 defer

```text
import std;
func work() {
  let h = std.fs.open("x", std.fs.OpenMode.Write);
  defer std.io.close(h);
  ...
}
```

规则：

- 块级或函数级作用域退出时执行；
- LIFO；
- 支持 return / break / continue / 运行时错误；
- 没有其他错误时，defer 内的错误会继续向外传播；
- 已有错误正在展开时，原错误优先，defer 错误以 `error in defer: ...` 报告；
- defer 表达式只能引用在 defer 之前已经声明的局部变量、参数或 upvalue；
  引用同一函数/代码块中后续才声明的同名局部会报编译错误；
- 顶层 `defer` 不允许；
- 生成器正常结束会执行 defer；
- `std.generator.close(g)` 会执行生成器的 defer；
- 直接丢弃挂起生成器不会执行脚本级 defer；如果仍有待执行 defer，会打印 warning。

## 8. 并发：launch / await / task

```text
import std;

func fetch(port) {
  let tcp = await std.net.tcp_connect_async("127.0.0.1", port, 1000);
  let data = await std.net.tcp_recv_async(tcp, 4096, 1000);
  std.net.close(tcp);
  return data;
}

let a = launch fetch(8080);
let b = launch fetch(8081);

let da = a.wait();
let db = b.wait();
```

规则：

- 普通函数可以直接调用会挂起的 API，并在当前 fiber 上隐式挂起；
- `launch` 创建新 task 并立即返回 `task[T]`，不阻塞、不自动 `.wait()`；
- `launch` 作用于其后的完整调用链：`launch make().get()` 启动的是
  `make().get()`；`launch f().wait()` 解析为 `launch (f().wait())`，
  不会先 launch 再 wait。需要“启动后等待”请写 `await f()` 或
  `(launch f()).wait()`；
- `t.wait()` 等待并返回值；`std.task.wait(t)` 是同包命名空间函数形式，
  `std.task.wait!` 展开为 `t.wait()`；
- `std.task.wait!(t)` 是 `t.wait()` 的内置宏糖；`await f()` 等价于
  `std.task.wait!(launch f())`，即启动调用并立即等待；
- 多个 task 可以先 `launch`，再分别 `wait()`，从而并发执行；
- task 内部错误会变成 task 失败，在 `wait()` 处抛出；
- `t.try_wait()` 返回 `result[T]`，可在不抛出的情况下检查结果；
- `yield` 不用于 task；主动让出使用 `std.task.yield()`；
- 使用 Boost.Context 提供有栈协程。

旧的 `async` 函数颜色与 `await` 任意表达式写法已移除。当前 `await` 是
表达式起始 contextual 语法：只接受调用表达式，表示“启动子 fiber 并立即等待”，不引入函数
颜色，也不等待任意 task 表达式（后者用 `std.task.wait!(t)`）：

```text
import std;
// 旧写法不再解析
// async func old_fetch(port) { return await ...; }

func fetch(port) {
  let socket = await std.net.tcp_connect_async("127.0.0.1", port, 1000);
  return socket;
}

let socket = await fetch(8080);
let t = launch fetch(8081);
let other = std.task.wait!(t);
```

## 9. 包、导入与 module

### 9.1 package

```text
package cc {
  export let value = 42;

  export func hello(name) {
    return "hi " + name;
  }

  func private_helper() {
    return 1;
  }
}
```

- 入口脚本的包固定是 `main`；`package main {}` 可以位于任意目录，也可以省略；
- `package name {}` 创建独立作用域；
- 入口脚本声明其他包名会报错；普通包文件不能直接作为入口运行；
- 被 `import` 的包名必须与所在文件夹名相同，且不能是 `main`；
- `main` 不能被 `import`；
- stdin / REPL 没有文件包身份，`package name {}` 仍可创建临时命名空间；
- 没有 `export` 的定义是包私有；
- `export NAME;` 在 import 之后重导出已导入的绑定（值和类型都保持同一身份）：
  `import {Matrix} from std.linalg; export Matrix;`；
- 包块是独立作用域；导出值在加载时写入命名空间，导出函数保留包闭包；
- 包块本身不需要分号。
- `package` 是 contextual keyword，只在语句开头作包声明；其他位置仍是普通
  标识符，例如 `let package = 1;`。

### 9.2 import

```text
import aa.bb.cc;
import aa.bb;
import aa;
import aa.bb.cc as c;
import std as s;

import .sibling;        // 当前包目录
import ..common;        // 上一级目录
import @top.pkg;        // 项目根目录

import {answer} from util;              // 只绑定 answer
import {answer as a} from util;         // 绑定别名 a
import {Point, make} from @top.shapes;  // 值和导出类型都可选择
import {parse} from .jsonutil;
import {parse} from ..common;
import {parse} from "github.com/acme/util/json";
import {retry!} from util;              // 只导入宏 retry
import {retry! as r} from util;        // 宏别名 r，调用时写 r!(...)
```

- `import aa.bb.cc;` 绑定最后一个包名 `cc`；
- `import aa.bb;` 绑定 `bb`，子包通过 `bb.cc` 访问；
- `import aa;` 绑定 `aa`，子包通过 `aa.bb` 访问；
- `import aa.bb.cc as c;` 使用别名 `c` 绑定，后续通过 `c.value` 访问；
- 普通包导入只绑定包名；导出类型必须写成 `pkg.Type`，或通过
  `import {Type} from pkg;` 显式绑定。裸 `Type.new(...)`、`Type { ... }`
  和裸 enum variant 只在 selective import 后可用；
- `pkg.Type` 中的 `pkg` 可以是可见的多级包路径，例如 `import aa;` 后的
  `aa.bb.T`，或 `std.linalg.Vector`；同一路径也用于 struct/enum 字面量、
  `Type.new(...)`、`is` 和 `as`；
- `.name` 相对于导入语句所在文件目录；
- `..name` 相对于该目录的上一级；
- `import aa.bb` 的普通包基准是主脚本目录；
- `@name` 只从项目根目录解析，不回退到 `-I` 或环境变量；
- 项目根优先由从主脚本目录向上查找的 `ski.mod` 确定，其次兼容 `.skiroot` 标记；都没有时使用主脚本目录（stdin 模式使用当前目录）；
- `project_root` 惰性解析：单文件脚本、只 import `std` 或只 import module 时不需要；
- `-I` / `SKI_PACKAGE_PATH` 只用于 module，不解析普通文件包；
- 普通文件包必须在 `project_root` 内；
- 裸 `std` 才是内置标准库；`.std`、`..std`、`@std` 都按文件系统包路径解析；
- `main` 不能被导入；`import main;` 和 `import main.*;` 会报错；
- 普通包文件不能声明 `package main {}`；
- 别名必须是普通标识符；`as` 只在别名分隔符位置是 contextual keyword，
  其他位置仍是普通标识符；
- import 语句需要分号；
- 包名绑定到当前作用域。
- `import {name} from pkg;` 只把选中的导出值或导出类型绑定到当前作用域，不绑定
  `pkg` 本身；需要 `pkg.name` 写法时仍要另写 `import pkg;`。
- 选择项可以写 `name as alias`；alias 是普通标识符，不能重复。
- 选择列表至少一项；重复名字、重复 alias、找不到导出名都会报错。
- `import {name!} from pkg;` 只导入该包用 `export macro` 发布的宏，可写
  `name! as alias` 后用 `alias!(...)` 调用。宏选择项不进入值/类型绑定或 bytecode，
  与同名的值选择项互不冲突；同一选择列表里 `name` 与 `name!` 不重复。
- 宏导入在解析期以 parse-only 方式读取包源码，不执行包代码；包内辅助宏随导出模板
  迁移，循环宏依赖会报错。外部 module 的引号路径暂不支持宏导入。syntax-only 工具
  不会执行或解析宏导入包。
- `from` 只在 `import { ... }` 之后、`importref` 之前是 contextual keyword；
  其他位置仍是普通标识符或字段名，例如 `let from = 7;`、
  `std.path.relative(from, to)`。
- check-only / lint / LSP 不执行被导入的包来验证选择项。
- `import` 是 contextual keyword，只在语句开头作导入声明；其他位置仍是普通
  标识符，例如 `let import = 1;`；
- `include` 同样是 contextual keyword，只在语句开头作声明包含；其他位置仍是
  普通标识符，例如 `let include = 1;`。

### 9.2.1 外部包（第三方 module）

```text
import "github.com/acme/util/json";
import "github.com/acme/util/json" as jsonutil;
```

- 带引号的 import 路径只用于 `ski.mod` 中 `require` 的第三方 module；本地包和 module 仍使用点号路径；
- 默认绑定最后一个 `/` 段（上例为 `json`）；非法标识符字符会替换为 `_`，也可用 `as` 指定别名；
- 路径按最长 `require` 前缀匹配；剩余段的第一段必须是 module 的公共 package 导出别名，后续段在导出目标下按文件路径解析；没有前缀匹配时直接报错，不会联网；
- 每个外部 module 的根目录必须有 `module.ski`，模块名与路径最后一段一致（`/vN` 路径取前一段）；
- `ski mod init [module/path]` 创建 `ski.mod`；`ski get <module/path>@<version>` 通过 git 克隆 tag，解析完整依赖图，写入 `require` 和 `ski.sum`；`ski mod verify` 校验缓存，`ski mod download` 预取，`ski mod tidy` 从直接依赖重算，`ski mod clean` 删除全局缓存（`--dry-run` 只预览）；`get --offline` 禁止联网；
- `ski get` 使用 MVS（最小版本选择）：遍历所有依赖的 `ski.mod`，同一 module path 选最高 semver 版本，结果写回主项目 `ski.mod`，非直接依赖标记为 `// indirect`；`ski.mod` 是最终完整构建列表，运行时只读它；
- `/vN`（如 `/v2`）是 module path 的一部分，用于并存不兼容 major 版本：版本 major 必须匹配 N，缓存路径与 import 都保持区分；匹配 `require` 前缀时 `/vN` 不会当作普通子包；
- 不写版本时 `ski get` 用 `git ls-remote --tags --refs` 选择最高 semver tag；`SKI_MODULE_URL` 可覆盖仓库 URL（单个 URL 或 `path=url,path=url` 映射，均支持 `{path}` / `{version}` 模板，测试/镜像用）；
- 默认缓存目录为 `~/.ski/mod`（Windows 为 `%LOCALAPPDATA%\ski\mod`），可用 `SKIMODCACHE` 覆盖；`get` / `build` 使用项目锁、缓存共享锁和 `module@version` 模块锁，`mod clean` 使用缓存独占锁；`ski.mod` / `ski.sum` 以临时文件替换方式写入；
- `ski.sum` 使用 `h1:` dirhash（按相对路径排序的文件 SHA-256 清单再做 SHA-256/base64）；运行时校验缓存，哈希不符直接失败；
- import 是只读的：缺少 `require`、`ski.sum`、缓存或校验失败都是硬错误，运行时不会隐式 `get`；`lint` / `fmt` / `lsp` 不下载、不执行外部包。

### 9.2.2 include 声明包含

```text
include "shared/helpers.ski";
```

- 只在声明层允许（顶层或 `package {}` 内）；
- 只导入声明：`import`、`include`、`func`、`struct`、`enum`、`proto`、
  `impl`、`let` / `const`；
- 被包含文件可 `import std`；相对 import 以被包含文件目录为基准；
- 被包含文件不能声明 `package` / `module`，不能含顶层可执行代码；
- 默认 include-once，按 `(package, module, 规范化路径)` 去重；
- 检测循环并限制嵌套深度；
- 相对路径基于当前包含文件目录，允许 `..` 和绝对路径；
- 被包含声明继承包含者 package/module，`source` 指向被包含文件。

### 9.3 文件包目录约定

项目内的普通文件包和 module 内的包都使用文件包布局：每个可导入包必须是真实 `.ski` 文件：

```text
aa/
  bb.ski
  bb/
    cc.ski
```

```text
import aa.bb;
```

- 包块名只写叶子名：`aa/bb/cc.ski` 写 `package cc`；
- 项目内的普通文件包必须位于 `project_root` 内；module 内的文件包必须位于 module root 内；
- 子包根目录 = 包文件父目录 / 包文件 stem；
- `bb.cc` 需要 `aa/bb/cc.ski` 存在；
- 不支持 `<name>/<name>.ski`、`index.ski`、单文件目录或隐式命名空间容器；
- 直接 `import aa.bb.cc` 按文件路径解析，不要求中间包文件存在。

### 9.4 Module

Module 是唯一的模块机制；源码层不存在 Module v1 或兼容层。顶层目录包含 `module.ski` 时成为 module。module 内仍然只使用文件包：

```text
math/
  module.ski
  add.ski
  vector.ski
  internal/
    helpers.ski
```

manifest：

```ski
module math {
  export add.add;
  export vector.sum as sum;
  export internal.helpers.normalize as normalize;
  export package internal.helpers as helpers;
}
```

- `module` 名必须匹配目录名；
- `module` 只作为 `module.ski` manifest 的结构关键字；在 `.ski` 源码中不是
  保留字，可作为普通标识符；
- package 名必须匹配文件名（只写叶子名）；
- `export <path>.<symbol> [as alias]` 扁平化导出符号；
- `export package <path> [as alias]` 导出 package namespace；
- 只有 manifest 声明的符号/package 对 module 外部可见；
- 子目录 package 默认是 module 内部代码，必须显式提升；
- package 私有符号不会进入 module 公共 namespace；
- 外部不能 `import math.internal.helpers`，只能 `import math` 或使用公共 package 别名；
- module 内部使用普通相对导入；绝对 `import math` / `import math.helpers`
  也解析为公共 API，不能用于访问未导出的内部 package；
- module 内相对导入不能越过 module root；
- module 根目录不能包含 `<module>.ski` 或 `index.ski`；
- 禁止嵌套 `module.ski`；
- 直接运行 module 内文件按独立 `main` 入口处理；
- manifest 中的目标 package/符号不存在、别名重复、module 名不匹配都会报错；
- `std.type.package_name(x)` 返回 `math.add` 等完整包身份，`std.type.module_name(x)` 返回 `math`。

### 9.5 导出声明

只能在包中有实际意义：

```text
export let value = 1;
export const fixed = 2;
export func hello() { return "hi"; }
export struct Point { x: int; }

export x = 3;
```

形式：

```text
export let NAME = expr;
export const NAME = expr;
export func NAME(params) { ... }
export struct NAME { ... }
export enum NAME { ... }
export NAME = expr;
```

`export NAME = expr` 等价于导出可变的 `let` 绑定。
导出类型后，其他包可以用 `包名.类型名` 作为类型标注或 `is` 的右操作数。
`export` 是 contextual keyword，只在声明开头作导出修饰符；其他位置仍是普通
标识符，例如 `let export = 1;`。

### 9.6 查找路径

优先级：

```text
入口脚本所在目录
> 命令行 -I / --package-path
> 环境变量 SKI_PACKAGE_PATH
```

示例：

```bash
./ski -I ./lib --package-path ./vendor app/main.ski
SKI_PACKAGE_PATH=./lib:./vendor ./ski app/main.ski
```

POSIX 使用 `:`，Windows 使用 `;`。

## 10. FFI 声明

```text
extern "c" lib shape from "./libshape.so" {
  type Point {
    x: f64;
    y: f64;
  }

  type PointPtr = *Point;

  callback Compare(a: i32, b: i32) => i32;

  func point_len(p: Point) => f64;
  func point_new(x: f64, y: f64) => Point;
  func sort(base: *Point, n: usize, cmp: Compare);

  const POINT_MAX: i32 = 16;
}

shape.point_len({"x": 1.0, "y": 2.0});
shape.POINT_MAX;
```

块内条目用 `;` 结束，返回类型箭头是 `=>`；声明 lowering 到 manifest，
运行时等价于 `std.ffi.open(path, manifest)`。

函数可以带所有权注解：

```text
func point_new(x: f64, y: f64) => *Point owns "point_free";
func point_destroy(p: *Point) consumes p;
func point_sort(base: *Point, n: usize, cmp: Compare) retains cmp;
```

- `owns "free_fn"`：返回的指针由绑定自动释放；
- `consumes p`：参数所有权转移给 C，之后脚本再访问会报错；
- `retains cb`：C 保存该回调/指针，绑定保持其存活。

FFI 示例：

```text
import std;

let lib = std.ffi.open("libm.so.6");
std.ffi.call(lib, "cos", "f64", ["f64"], [0.0])
std.ffi.close(lib)
```

FFI 支持的类型：

```text
void i8 u8 i16 u16 i32 u32 i64 u64 f32 f64
cstring bytes buffer usize isize
```

`bytes` 作为输入参数时，FFI 会复制脚本 bytes 的内容并传 `const void *`。
`buffer` 是 FFI 管理的原生内存，可作为 C 的输出缓冲区。

```text
import std;
let buf = std.ffi.buffer(1024);
let n = std.ffi.call(lib, "shim_read", "i64",
                     ["buffer", "usize"], [buf, 1024]);
let data = std.ffi.buffer_bytes(buf, n);
std.ffi.buffer_free(buf);
```

`buffer` 相关函数：

```text
import std;
std.ffi.buffer
std.ffi.buffer_len
std.ffi.buffer_bytes
std.ffi.buffer_free
```

`bytes` / `buffer` 不能直接作为 `std.ffi.call` 的返回类型；二进制输出请使用 `buffer` 或 C shim 返回字符串/句柄。

`bytes` 传递的是调用期间的临时副本，C 侧不能保存该指针。
`buffer` 的容量和写入边界由调用方保证，C 侧越界写入会破坏内存。

`u64` / `usize` 返回值必须在脚本有符号 64 位整数范围内，否则 `std.ffi.call` 报错。

限制：

- 只支持 C ABI 边界（C 库或 `extern "C"` 导出）；不支持 C++ ABI；
- 拒绝 packed/bitfield、union、柔性数组、匿名 struct/union、`long double`、
  `_Complex`、`__int128`、平台不支持的调用约定，以及影响布局的属性；
- 变参函数通过 `std.ffi.call_variadic` 显式传入变参类型；
- `stdcall` / `fastcall` 通过 manifest 的 `calling_convention` 指定；
- `std.ffi.call_async` 不可取消、没有超时，必须在 fiber 内通过 `await` 调用；
- 完整 FFI 契约和类型限制见 [FFI 文档](docs/ffi.md)。

## 11. 标准库索引

标准库的完整函数清单、参数、错误语义和示例见
[标准库指南](docs/stdlib.md)。标准库仍以 `std.*` 规范路径访问；本文只列出
模块地图和与语言语义相关的约定。

### 11.1 默认裸绑定

默认只提供 `std` 根名字，以及固定白名单裸值：

```text
std
list dict tuple pair
input print println
```

其他模块和函数一律写完整路径，例如 `std.math.sqrt`、`std.fs.read_text`。
`len` / `iter!` 已移除；容器长度用 `x.length()`，迭代用 `x.iter()` 或
`std.iter.*`。`range` 使用 `std.utils.range`。

### 11.2 模块分组

模块：

```text
import std;
std.list
std.array
std.inplace
std.tuple
std.pair
std.fn
std.iter
std.dict
std.json
std.log
std.assert
std.string
std.bytes
std.encoding
std.unicode
std.regex
std.time
std.random
std.env
std.sys
std.crypto
std.password
std.db（可选）
std.cache（内嵌 Ski 源码包）
std.kv（内嵌 Ski 源码包）
std.compress
std.math
std.complex
std.grad
std.tensor
std.matrix
std.linalg
std.vector
std.nn
std.train
std.io
std.console
std.fs
std.process
std.worker
std.thread
std.gc
std.type
std.utils
std.ref
std.meta
std.native
std.module
std.entry
std.net
std.http
std.server
std.websocket
std.tls（可选）
std.task
std.generator
std.result
std.error
std.enum
std.struct
std.ffi（可选）
std.set（原生实现）
std.deque（原生实现）
std.heap（原生实现）
std.metrics（内嵌 Ski 源码包）
std.path（内嵌 Ski 源码包）
std.dict_key（内嵌 Ski 源码包）
std.ops（内嵌 Ski 源码包）
std.traits（内嵌 Ski 源码包）
std.ipc（内嵌 Ski 源码包）
std.rpc（内嵌 Ski 源码包）
std.config（内嵌 Ski 源码包）
std.test（内嵌 Ski 源码包）
std.syntax（内嵌 Ski 源码包）（实验性）
```

`std.test` 是内嵌测试框架：`std.test.test` / `std.test.only` /
`std.test.skip` / `std.test.group`、`std.test.before_each` /
`std.test.after_each` / `std.test.before_all` / `std.test.after_all`、
`std.test.expect`（返回 `std.test.Expectation`，含 `to_equal`、`to_be`、
`to_be_true`、`to_be_false`、`to_be_null`、`to_contain`、`to_match`、
`to_have_length`、`to_close`、`to_error`、`to_be_ok`、`to_be_err`）、
`std.test.equal` / `std.test.same` / `std.test.is_true` /
`std.test.is_false` / `std.test.contains` / `std.test.error` /
`std.test.fail` / `std.test.snapshot` / `std.test.finish`。

按用途分组：

| 分类 | 模块 |
| --- | --- |
| 核心 / 错误 / 并发 | `std.assert`、`std.error`、`std.result`、`std.task`、`std.thread`、`std.gc`、`std.worker`、`std.process`、`std.sys`、`std.env`、`std.module`、`std.native`、`std.entry` |
| 数据 / 容器 | `std.bytes`、`std.string`、`std.list`、`std.dict`、`std.set`、`std.deque`、`std.heap`、`std.tuple`、`std.pair`、`std.iter`、`std.generator`、`std.fn`、`std.enum`、`std.struct`、`std.type`、`std.meta`、`std.ref`、`std.utils` |
| I/O / 数据格式 | `std.io`、`std.fs`、`std.console`、`std.encoding`、`std.unicode`、`std.time`、`std.random`、`std.json`、`std.compress`、`std.crypto`、`std.password`、`std.regex` |
| 网络 / 服务 | `std.net`、`std.http`、`std.websocket`、`std.tls`、`std.db`，以及 `std.cache`、`std.kv`、`std.config`、`std.path`、`std.rpc`、`std.metrics` |
| 数学 / 张量 / FFI / 日志 | `std.math`、`std.complex`、`std.tensor`、`std.linalg`、`std.ffi`、`std.log` |

标准库包还包含 `std.ops`、`std.traits`、`std.dict_key` 等内嵌 Ski 源码包。
`std.fsm`、`std.lru`、`std.graph`、`std.auth` 以及高层 Web 框架的 `route` /
`web` 包位于 `examples` module，不再属于 `std`；使用 `-I examples` 或
`SKI_PACKAGE_PATH=examples` 后按 `import fsm.fsm as fsm;`、
`import lru.lru as lru;`、`import graph.graph as graph;`、
`import auth.auth as auth;`、`import web.route;`、`import web.web;` 导入。

### 11.3 与语法相关的约定

- 同步和异步 API 分组：`*_async` 是普通函数，返回同步版本的值类型；
  在 fiber 内直接调用，顶层通过 `await` / `launch` 进入 fiber；
- `await f()` 等价于 `std.task.wait!(launch f())`；
- `std.config` 当前只内置 JSON；TOML / YAML / INI 的格式处理器属于后续能力；
- 原生模块 ABI 见 [FFI 文档](docs/ffi.md)，当前 ABI 为 v5。

## 12. 值语义与对象生命周期

- `int` / `float`：复制值；
- `string`：复制内容；
- `bytes`：复制内容；
- `list` / `dict`：值语义，内部使用写时复制；
- `deque`：值语义，push/pop 返回新 deque，内部节点结构共享；
- `heap`：值语义，push/pop 返回新 heap，内部节点结构共享；
- 函数值：共享函数代码和闭包环境；
- 文件句柄等 userdata：共享底层资源。

示例：

```text
let a = [1, 2];
let b = a;
b[0] = 9;

a               // [1, 2]
b               // [9, 2]
```

函数值共享闭包：

```text
func make_counter() {
  let n = 0;
  func inc() { n = n + 1; return n; }
  return inc;
}

let c = make_counter();
c()             // 1
c()             // 2
```

递归深度保护：

- `print` / `str` 超过 100 层后输出 `...`；
- `value_equals` 超过 512 层后返回 `false`；
- `freeval` 超过 1000 层后停止释放，避免 C++ 栈溢出（极深值可能泄漏）；
- JSON 编解码深度上限为 512。

### 12.1 可变 API 的命名与返回值

| 类别 | 典型写法 | 语义 | 例子 |
|---|---|---|---|
| value | `f(x)` | 返回新值，原值不变 | `std.list.append`, `std.tensor.add` |
| in_place | `x.f_in_place(...)` | 更新接收者并返回它 | `xs.append_in_place(v)`, `t.add_in_place(w)` |
| ref | `ref(value)` / `ref T` | 显式共享身份，可写目标 | `std.inplace.*`, ref 方法 |
| weak | `weak T` | 非拥有只读观察，用 `std.ref.upgrade` 取回 | `std.ref.upgrade(w)` |
| builder | `builder()` | 累积后 `build()` | `std.list.builder` |

- 容器、wrapper 与 tensor 方法层统一使用 `_in_place`；
- tensor kernel 自由函数统一使用 `_assign`；`t.add_in_place(w)` 方法形式对应
  `std.tensor.add_assign(t, w)`；
- `std.inplace` 是针对 `ref` 目标的辅助层；
- `_in_place` 方法返回更新后的接收者，`_assign` kernel 自由函数返回更新后的
  tensor；`std.inplace` 的 set / swap / extend / clear 返回更新后的目标，
  `pop_*` 返回 `{ok, value}`。

### 12.2 对象生命周期与回收

- 普通值由引用计数管理；
- 闭包按引用捕获定义处的作用域，局部变量在闭包存活期间继续存在；
- 运行时有一个**作用域粒度的标记式环回收器**：从全局作用域、当前作用域链和恢复栈出发标记可达 scope，再清理不可达 scope 的符号表；
- 触发来源包括顶层语句计数、live scope 增长，以及 `scope` / upvalue cell / `ref` 预算；长语句内也有安全点；
- VM 指令循环、AST 循环、JIT 循环 header、worker job、server connection 循环、native async / FFI callback 都会检查安全点；
- 默认预算为 `scopes=8192`、`cells=8192`、`refs=256`，可用 `SKI_GC_SCOPE_BUDGET` / `SKI_GC_CELL_BUDGET` 调整；`SKI_GC_STATS=1` 输出 live/sweep 计数；`SKI_GC_STRESS=1` 在 VM / AST / JIT 安全点强制收集；
- 标记遍历覆盖 `list` / `dict` / `struct` / `enum` / `result` / `method`；
- 它不是完整的逐值 tracing GC：值本身仍由引用计数管理，没有压缩、移动或 finalizer；
- 线程 Message handles 是 weak capability；Endpoint 由用户值 / thread_state / pool job 保活，失效后访问返回 `thread.handle_stale`；线程句柄不进入值 GC 图。

## 13. 错误与退出码

脚本默认在第一条错误后停止；REPL 继续交互。

```text
ski -k script.ski
```

`-k` / `--keep-going` 会继续执行后续顶层语句，但最终退出码仍为 `1`。

| 情况 | 退出码 |
|---|---:|
| 正常结束 | `0` |
| REPL 正常 EOF | `0` |
| 脚本语言错误（词法/语法/运行时/包） | `1` |
| 命令行参数错误 | `2` |
| 脚本文件无法打开 | `2` |
| 脚本被 Ctrl-C 中断 | `130` |

## 14. 当前不支持

```text
def
var
多变量声明
for ... of
try/catch 关键字语句（宏 try! / catch! 已支持）
通配导入
命名参数
静态方法 / 关联函数（构造函数 `new` 除外）
类型声明装饰器
mut self 关键字形式（方法默认可修改接收者副本）
private 修饰符（`_` 前缀包私有已支持）
struct 继承
proto 继承
trait / impl Proto for Type / export proto / with 协议简写
Option / 匿名联合类型
```

语言不提供直接 `dlopen` 语法；动态库通过 `std.native.load`、`extern "c" lib`
或 FFI 使用。
