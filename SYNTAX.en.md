# Ski Syntax Reference

[中文](SYNTAX.md) | English

This document describes the language syntax, evaluation semantics, and necessary
runtime conventions of the current implementation. For the list of standard
library functions, parameters, errors, and examples, see the
[Standard Library Guide](docs/stdlib.md); for introductory material, see the
[Tutorial](docs/tutorial.en.md). This document does not repeat standard library
API details.

## Table of Contents

1. Lexical Structure
2. Literals
3. Types and Truthiness
4. Expressions
5. Declarations
6. Macros
7. Statements and Control Flow
8. Concurrency: launch / await / task
9. Packages, Imports, and module
10. FFI Declarations
11. Standard Library Index
12. Value Semantics and Object Lifetime
13. Errors and Exit Codes
14. Current Limitations

## 1. Lexical Structure

### 1.1 Identifiers

The first character of an identifier must be a Unicode `XID_Start` character or
an underscore `_`; subsequent characters must be Unicode `XID_Continue`
characters, an underscore `_`, or ASCII digits `0-9`.

```text
let 变量 = 1;
let café = 2;
let λ = 3;
let foo变量 = 4;
```

- Identifiers are case-sensitive;
- The Unicode 16.0.0 `XID_Start` / `XID_Continue` data is currently used;
- Keywords and built-in function names are still recognized only in ASCII;
- Source code is read as UTF-8 by default; UTF-16/UTF-32 BOMs are transcoded
  automatically, and without a BOM the encoding can be specified with
  `--encoding NAME`; the transcoded result must be valid UTF-8;
- Identifiers use only literal UTF-8 characters from the source; `\u` /
  `\u{...}` escapes are not supported;
- Non-ASCII identifiers are normalized to NFC (not NFKC), so canonically
  equivalent spellings are treated as the same identifier; strings can be
  explicitly normalized with `std.unicode.normalize`;
- Function parameters, variadic parameter names, and user type names in type
  annotations follow the same identifier rules as ordinary variables.

For example, `if` is a keyword, but both `if变量` and the full-width `ｉｆ` are
valid identifiers; non-`XID` characters such as `😀` and `。` cannot start an
identifier.

### 1.2 Keywords

```text
let const func yield defer
if else while do for
switch case default
struct impl proto
return break continue goto
null true false
```

`on` / `error` are not globally reserved words: they are contextual keywords only
at the handler position of `do { ... } on error(e) { ... }` (preserving the
binding rule of `%prec ON`); elsewhere they remain ordinary identifiers and may
be declared as variable, field, or type names. Logging macros use the canonical
path `std.log.log!(error, ...)`; `error!` only parses when the user has defined a
custom macro.

`as` is also not a globally reserved word: it is a contextual keyword only after
an expression (cast), in import aliases, and in pattern bindings (`case P as p`);
elsewhere it may be used as a variable, field, or macro name.

`ref` is a contextual keyword only in the `ref(x)` conversion, `ref Point { ... }`
literals, and the `ref T` type prefix; elsewhere it may be used as a variable,
field, or macro name.

`weak` is a contextual keyword only in the `weak T` type prefix; elsewhere it may
be used as a variable, field, or macro name.

`is` is a contextual keyword only in type-test positions: `expr is T`,
`expr is not T`, and `case is T`; elsewhere it may be used as a variable, field,
type name, or macro name. Function type signatures are still not allowed on the
right side of `is`. `is not` is a fixed phrase equivalent to `!(expr is T)`.

`and` / `or` / `not` are contextual keywords in operator positions: `a and b` /
`a or b` are equivalent to `a && b` / `a || b` respectively, and `not a` is
equivalent to `!a`. `a in b` / `a not in b` are membership tests and their
negation, with `not in` fixed as a pair; `a is not T` is equivalent to
`!(a is T)`. In ordinary name positions such as declaration names, field names,
function parameters, and call arguments, they remain identifiers, for example
`let not = 1;`, `obj.in`, `f(and)`. In the header of a `for` loop, `in` still
acts only as a separator after the loop variable list; see 4.2 for the membership
test semantics of the expression `a in b`.

`def` is no longer used; anonymous and named functions uniformly use `func`.

Waiting for a task uses the built-in macro `std.task.wait!` (`std.task.wait!(t)`
or `std.task.wait! t`, expanding to `t.wait()`); a bare `wait` is just an ordinary
identifier. `launch` and `await` remain expression-start contextual keywords, not
globally reserved words: `launch f()` starts a task, and `await f()` is
equivalent to `std.task.wait!(launch f())`. See the task section for details.

`do` is used both for the `do { ... }` block expression and for the
`do { ... } while (...)` loop; `@` followed by an identifier is still a decorator.

The protocol type declaration keyword is `proto`, which is a globally reserved
word (`proto Drawable`). The kind string of reflection results such as
`std.meta.type_info` is `"proto"`.

`std` is a language-level default root binding, usable without `import std;`; an
explicit `import std;` remains valid and idempotent. By default only the root name
`std` is provided, which is not the same as `import std.*`: modules such as
`std.list` / `std.math` / `std.type` and the functions within them are not
expanded into the global scope. All specific functionality is accessed through
`std.*`. This ensures that adding standard library APIs does not implicitly
change the global namespace of existing scripts. The default bare values are a
fixed language-level whitelist, currently only `list` / `dict` / `tuple` /
`pair` / `input` / `print` / `println`; adding std functions does not expand this
whitelist. `len` / `iter!` have been completely removed; `range` and type
introspection use the canonical paths `std.utils.range`, `std.type.kind_of` /
`std.type.name` / `std.type.package_name` / `std.type.module_name` /
`std.type.source`. Container lengths use `x.length()` or canonical paths such as
`std.list.length(x)`, and iterators use `x.iter()` or `std.iter.*`; `deque` /
`heap` / `set` retain `size()` and `std.*.size` compatibility aliases. tuple /
pair also support `(t).length()` / `std.*.length(t)` and `(t).iter()` /
`std.*.iter(t)`. Bare `list(x)` / `dict(x)` / `tuple(x)` are equivalent to
`std.list.new(x)` / `std.dict.new(x)` / `std.tuple.new(x)`; `pair(a, b)` /
`pair([a, b])` are equivalent to `std.pair.new(...)` and require exactly two
elements; `list[T]` / `dict[K, V]` in type annotations are always resolved in a
separate type namespace. `int` / `float` / `bool` / `str` / `char` / `byte` are
still handled by the type namespace for now. `str` is a short alias for `string`
in type positions; the two are the same type, with `string` as the canonical type
name in diagnostics and reflection output. In value positions there is only the
conversion function `str(x)`; `string` is not a value.

Throwing, recovering, and propagating errors use the built-in macros
`std.error.fail!` / `std.error.recover!` / `std.error.pass!`; bare `fail` /
`recover` / `pass` are just ordinary identifiers. `on` / `error` are treated as
handler-scoped contextual keywords: `std.log.log!(error, ...)` is the canonical
path of the logging macro, `: error` uses the type namespace, and `.error` is an
ordinary field. `postfix` acts as a macro declaration modifier only when
immediately followed by `macro`; elsewhere it remains an ordinary identifier, for
example `let postfix = 1;`. See the "Macros" section of this document for the
related rules.

### 1.3 Comments

```text
// single-line comment
/* block comment, can span lines */
```

`//` comments end at the end of the line; `/* ... */` comments can span lines and
do not nest, and newlines inside them do not act as statement separators.
`ski fmt` puts `//` fixed at the end of a line, makes `/*` start on a new line,
and also puts any content after `*/` on a new line.

### 1.4 Whitespace and Newlines

- Spaces, tabs, and CR are ignored;
- Inside `()`, `[]`, and `{}`, newlines are ignored, so expressions and literals
  can be written across multiple lines;
- Compact K&R style is recommended: `{` stays on the same line as the header. The
  only hard requirement is that for parenthesized-omitting control headers
  (`if cond`, `while cond`, `for x in xs`), the `{` must be on the same line as
  the header (see 7.2); after entering `{}`, newlines are free;
- A newline outside parentheses usually ends a statement;
- In interactive mode with a `> ` prompt (terminal or `ski -i`), a newline after
  the header ends the current statement and does **not** wait for `{` on the next
  line; for example, `if (true)` on a line by itself is an error, and a `{ ... }`
  written on the following line is treated as a new scope block. Without a prompt
  (script files, piped input), this newline is consumed, allowing `{` to be
  written on the next line;
- Statements at the same level can be separated by semicolons;
- A `#!` shebang on the first line of a script is skipped;
- At the start of a file, UTF-8 / UTF-16 / UTF-32 is detected via BOM and
  converted to UTF-8;
- Without a BOM, UTF-8 is the default; other encodings can be explicitly
  specified with `--encoding NAME`.

## 2. Literals

### 2.1 Integers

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

Integers are 64-bit signed integers. A decimal integer literal outside the
`int64` range is parsed as a float; an `0x` / `0b` / `0o` literal outside the
`int64` range raises a lexical error.

Base prefixes are case-insensitive: `0x` / `0X` (hexadecimal), `0b` / `0B`
(binary), `0o` / `0O` (octal). Hexadecimal digits are also case-insensitive.

Digits may be separated by `_`, for example `1_000_000` and `0b1010_0101`.
Underscores may only appear between two digits: they cannot be consecutive,
cannot appear at the end, and cannot immediately follow a base prefix, decimal
point, or exponent sign.

### 2.2 Floating-Point Numbers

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

Floating-point literals support fractional and scientific notation; the exponent
part may carry a `+` / `-` sign. The fractional and exponent parts may likewise
use `_` to separate digits, following the same rules as integers.

`int` (as well as `byte` / `char`, which can implicitly convert to `int`) can
implicitly convert to `float` (annotated variables, function parameters/return
values, struct fields, etc.); converting `float` to `int` requires `int(x)`, which
truncates the fractional part toward zero with the default C semantics.

### 2.3 Strings

```text
"hello"
"line\nnext"
"tab\there"
```

Supported escapes:

```text
\n
\t
\r
\\
\"
\'
```

Strings are interpreted as UTF-8 and cannot contain NUL bytes internally. Use
`bytes` for binary data.

Raw strings are written as `r"..."` with no escape processing, suitable for
regular expressions and paths:

```text
r"\d+\s"        // literal \d+\s
r"a""b"         // double quote written as two: a"b
```

Unknown escapes (such as `"\d"` in a normal string) drop the backslash, so use raw
strings for regular expressions. Raw strings likewise cannot span lines.

### 2.4 Characters

```text
'a'
'你'
'\n'
'\u0041'
'\u{1F600}'
```

`char` represents a Unicode scalar value.

Rules:

- Character literals use **single quotes**;
- Supported escapes: `\n`, `\t`, `\r`, `\\`, `\'`, `\"`, `\0`, `\uXXXX`,
  `\u{...}`;
- Must contain exactly one character;
- Empty characters, multiple characters, the surrogate range `D800..DFFF`, and
  values above `0x10FFFF` all raise errors;
- `(char).length()` is `1`;
- String indexing and `for ... in` over a string yield `char`;
- `char` can be concatenated with `string`, for example `'a' + "bc"`;
- `int(char)` yields the code point, `str(char)` yields a single-character
  string, and `char(int)` / `char(string)` construct characters;
- `char` can implicitly convert to `int` (its code point); converting `int` to
  `char` requires `char(i)`, and out-of-range Unicode scalar values or the
  surrogate range raise errors;
- `std.bytes.from_char(c)` yields UTF-8 bytes, and `std.bytes.to_char(b)` /
  `char(b)` reconstruct from exactly one UTF-8 character;
- `byte` can implicitly convert to `char`; converting `char` to `byte` uses
  `byte(c)`, and code points outside `0..255` raise errors;
- JSON encoding produces a single-character string.

### 2.5 Byte Values: byte

```text
byte(0)
byte(65)
byte(255)
let b: byte = 255;      // integer literals in 0..255 can be assigned directly to byte targets
b = 10;
```

`byte` represents an unsigned byte value in `0..255`.

Rules:

- Where `byte` is expected (annotated variables, function parameters/return
  values, struct fields, nullable `byte?`, etc.), an integer literal in `0..255`
  may be written directly; out-of-range values raise an error, and a non-literal
  `int` still requires an explicit `byte(x)`;
- Assigning `byte` to `int` allows implicit conversion with an `int` result
  (applicable to variables, parameters, return values, and struct fields);
- Assigning `int` to `byte` requires `byte(x)`; negative values or values outside
  `0..255` raise errors;
- `byte` can implicitly convert to `char`, with the code point equal to the byte
  value (for ASCII value handling); converting `char` to `byte` requires
  `byte(c)`, and code points outside `0..255` raise errors; explicit
  `char(byte)` and `byte(char)` are also supported;
- `int(byte)` retrieves the value in `0..255`;
- `byte` supports all `int` operators: `+ - * / % ** & | ^ << >> >>> ~`, unary
  `-`, `++ --`, and compound assignment;
- `byte` combined with `byte` yields `byte`, computed as an 8-bit unsigned number
  and truncated to the low 8 bits on overflow (modulo 256); `byte` mixed with
  `int` promotes to `int`; `byte` mixed with `float` promotes to `float`;
- Unary `-` and `~` on `byte` yield the truncated `byte`;
- Compound assignment and `++ --` store according to the lvalue type: when the
  lvalue is `byte`, the result is truncated back to `byte` (for example `b += 1`
  and `b++` wrap around); plain binary `b + 1` is `int`, and assigning it back to
  `byte` requires `byte(...)` or a compound assignment;
- Comparison operators work between `byte` and `int` / `float`, comparing as
  unsigned values;
- When the left operand is `byte`, the shift count must be in `0..7`; when the
  left operand is `int`, the shift count is in `0..63`; `byte` shifted by `byte`
  truncates to `byte`, while mixed operations promote to `int`;
- For `byte ** byte` with a non-negative exponent, the result is a `byte` modulo
  256; mixed `**` promotes to `int`; a negative exponent returns `float` like
  with `int`; `**=` on a `byte` target forbids negative exponents;
- `byte` can be used as a dict key and a `switch` value;
- JSON encodes it as an integer;
- `bytes[i]` / `std.bytes.get` returns `byte`; assigning to a bytes index accepts
  `byte` or an `int` in `0..255`.

### 2.6 null

```text
null
```

`null` is a normal value, not an "error". Functions without `return` and
`print` / `println` return `null`.

### 2.7 Lists

```text
[]
[1, 2, 3]
[1, [2, 3], "x"]
```

List literals allow a trailing comma. Function parameters and call arguments also
allow trailing commas; dictionary literals do not. `std.list.new()` returns an
empty list, and `std.list.new(x)` copies elements from any iterable; bare
`list()` / `list(x)` are default bindings equivalent to `std.list.new()` /
`std.list.new(x)`.

### 2.8 Dictionaries

```text
{"x": 1, "y": 2}
{1: "one", 2: "two"}
```

An empty dictionary can be written directly as `{}`, or via `dict()` /
`std.dict.new()`; the single-argument form `dict(x)` / `std.dict.new(x)`
constructs from a dict or a sequence of pairs:

```text
{}
dict()
std.dict.new()
dict({"a": 1})
std.dict.new([["a", 1]])
```

`{}` in expression/value position denotes an empty dictionary; in control-flow,
function-body, or block-body positions after `->`, it denotes an empty block:

```text
let d = {};      // empty dictionary
if (x) {}        // empty block
func f() {}      // empty function body
while (x) {}     // empty loop body
let g = () -> {}; // empty lambda block body, returns null
```

An explicit empty block can also be written `{ ; }`. An empty dictionary can span
lines and contain comments:

```text
let d = {
  // empty dict
};
```

Dictionary keys may only be:

```text
int / float / bool / string / char / byte / bytes / null
```

`NaN`, `list`, `dict`, `struct`, `enum`, `function`, etc. cannot be keys and raise
errors; a float with an integer value and an int with the same value are treated
as the same key, and `-0.0` is normalized to `0.0`.

- Keys compare by value equality;
- Dictionaries preserve insertion order;
- Deleting a key and reinserting the same key moves it to the end;
- Large dictionaries use a hash index internally, but iteration, `keys`,
  `values`, `items`, `print`, and JSON always follow insertion order.

### 2.9 bytes

`bytes` has no literal and is created through built-in functions:

```text
import std;
std.bytes.from_string("abc")
std.bytes.from_hex("00ff10")
std.fs.read_bytes("data.bin")
```

`bytes` can contain arbitrary bytes, including `0x00`.

### 2.10 Function Values

Named functions and anonymous functions are both first-class values:

```text
func add(a, b) { return a + b; }
let double = func(x) { return x * 2; };
```

## 3. Types and Truthiness

Current types:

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

Boolean literals:

```text
true
false
```

Truthiness rules:

- Falsy: `null`, `false`, `0`, `0.0`, the empty string, empty bytes, empty
  tensor, the empty list, the empty dictionary;
- Truthy: all other values, including `true`, non-empty tensors, structs, method
  values, functions, built-in functions, and userdata (such as file handles).

`bool(x)` converts to `true` / `false` according to the truthiness rules.
`str(true)` yields `"true"`, `int(true)` yields `1`, and `float(false)` yields
`0.0`. In type annotations `str` and `string` are equivalent (`let a: str = "x"`
and `let b: string = a` can be assigned to each other), but only `str(x)` is a
conversion function.

## 4. Expressions

### 4.1 Arithmetic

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

Rules:

- Mixing `int` and `float` promotes to `float`; `byte` with `byte` yields `byte`
  truncated as an 8-bit unsigned value, `byte` mixed with `int` promotes to
  `int`, and `byte` mixed with `float` promotes to `float`;
- Integer division truncates toward zero;
- The sign of the integer modulo result follows the dividend;
- Floating-point modulo uses `fmod` semantics;
- Division by zero and modulo by zero raise runtime errors;
- `**` is right-associative and binds tighter than unary minus; `-2 ** 2` is
  equivalent to `-(2 ** 2)`;
- `**` returns `int` with exact integer exponentiation when both operands are
  `int` and the exponent is non-negative; otherwise it returns `float`;
- `2 ** -1` returns `float 0.5`; `0 ** -1` raises a runtime error; `(-1) ** 0.5`
  returns `nan`; to get a complex principal value, explicitly construct
  `Complex`: `complex.new(-1.0, 0.0) ** 0.5` or
  `(-1.0) ** complex.new(0.5, 0.0)`; `number ** number` does not implicitly
  extend to complex numbers;
- `**=` forbids negative exponents on explicitly typed `int` targets and raises
  an error; a `float` exponent on an explicitly typed `int` target is a type
  error;
- Unannotated inferred bindings can become `float` through `**=`, consistent with
  the behavior of `+=`;
- Integer `**=` overflow raises an error;
- `+` supports string concatenation and list concatenation; `string * int` /
  `int * string` repeats the string, and a count less than or equal to 0 yields
  the empty string (equivalent to joining the corresponding number of copies);
- Statically known user structs/enums can overload the corresponding operators
  via `op_add` / `op_sub` / `op_mul` / `op_div` / `op_mod` / `op_bitand` /
  `op_bitor` / `op_bitxor` / `op_shl` / `op_shr` / `op_ushr`; expressions are
  rewritten to ordinary method calls during type checking, and built-in types are
  unaffected. Binary `**` does not yet support user operator overloading
  (compound `**=` is available when the type defines `op_pow`); `++` / `--` are
  overloaded via `op_inc` / `op_dec`.

```text
struct Counter {
  value: int;
  func op_add(self, rhs: Counter): Counter {
    return Counter { value: self.value + rhs.value };
  }
}

let c = Counter { value: 1 } + Counter { value: 2 };
```

### 4.2 Comparison

```text
a == b
a != b
a <> b
a < b
a <= b
a > b
a >= b
```

- `==` / `!=` support all types;
- Ordered comparisons only support numeric values (including `byte`) or strings;
- All comparison operations return `bool`;
- `<>` is an alias for `!=`;
- Statically known user structs/enums can overload `==` / `!=` via `op_eq`, and
  `<` / `<=` / `>` / `>=` via the sign of `op_cmp`; expressions are rewritten to
  ordinary method calls or comparisons with their return values during type
  checking, and built-in types are unaffected;
- Comparison operators cannot be chained, for example `a < b < c` is a syntax
  error.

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

`op_eq` must return `bool`, and `op_cmp` must return `int` (negative / 0 /
positive). `std.list.sort` / `std.list.sort_desc` and `std.math.min` /
`std.math.max` also call `op_cmp` when all arguments are Comparable user values.
Custom equality does not change dict/set key identity, `list.contains`, or pattern
matching; those paths still use their own existing equality logic.

#### Membership Tests: `in` / `not in`

```text
a in b
a not in b
```

- `in` returns `bool`; `not in` is a fixed phrase equivalent to `not (a in b)`;
- `list` / `pair` / `tuple` / `deque` / `heap` perform a linear search by
  element structural value equality (same as `std.list.contains`; custom `op_eq`
  does not change this path);
- `dict` checks whether the key exists, and `set` checks membership, using the
  same key identity and hashing rules as `dict.has` / `set.has`; values that
  cannot be keys raise errors;
- For `string`, the left side may be `string` (substring) or `char` (whether that
  character exists);
- For `bytes`, the left side may be `bytes` (substring) or `byte` (whether that
  byte exists);
- Other containers (such as `tensor` and user structs/enums) raise
  `operator in is not defined for ...`; user types can implement it themselves
  via `std.list.contains` or `iter()`;
- The `in` in `for x in xs` is a loop-syntax separator and does not conflict with
  the expression membership test.

### 4.3 Logical Operations

```text
a && b
a || b
!a

a and b
a or b
not a
```

- `&&` / `||` / `!` are fully equivalent to the keyword forms `and` / `or` /
  `not`; they return `bool` and short-circuit; `not` has the same precedence as
  `!`;
- For truthiness rules see the previous section; the keyword forms are contextual
  keywords and remain identifiers in name positions.

### 4.4 Bitwise Operations

```text
a & b
a | b
a ^ b
~a
a << b
a >> b
a >>> b
```

- Only integers are supported (`byte` supports all bitwise operations: `byte` with
  `byte` truncates to the low 8 bits, mixed with `int` promotes to `int`; when
  the left operand is `byte` the shift count is `0..7`, and when it is `int` the
  shift count is `0..63`);
- `|` and `&` also have set forms; this is an intentionally minimal set, and
  other combinations are not supported:
  - `enum | enum` (same enum type) produces a `set` in insertion order; different
    types raise an error;
  - `set | value` / `value | set` inserts an element, and `set | set` computes
    the union;
  - `set & set` computes the intersection, and `set & value` keeps the member
    equal to that value;
  - `enum & enum`, `enum ^ enum`, `set - set`, `set ^ set`, and `dict | dict` are
    not supported; when needed, convert to a `set` first or use
    `std.set.union` / `std.set.intersect` / `std.set.difference`;
  - `^` still supports only integers;
- The shift count must be in `0..63`;
- Operations are performed on 64-bit integers;
- `>>` is arithmetic right shift, filling with 1 for negative numbers;
- `>>>` is logical right shift, shifting the left operand as a 64-bit unsigned
  bit pattern; `x >>> 0` preserves the bit pattern, and `x >>> n` (n > 0) is
  always non-negative.

### 4.5 Ternary Expression

```text
condition ? when_true : when_false
```

Examples:

```text
x > 0 ? "positive" : "non-positive"

1 ? 2 : 3                 // 2
0 ? 2 : 3                 // 3
0 ? 1/0 : 5               // 5; the unselected branch is not evaluated
```

- The condition is evaluated according to the truthiness rules;
- Only the selected branch is evaluated;
- Right-associative and nestable: `a ? b : c ? d : e` is equivalent to
  `a ? b : (c ? d : e)`;
- Lower precedence than `||`, higher than assignment;
- If `?` is followed (ignoring whitespace and comments) by an expression-start
  token, it parses as a ternary; otherwise it parses as a nullable type suffix:
  `x is T ? a : b`, `x is T?`, and `x is T? ? a : b` are all valid; to force a
  nullable type, write `x is (T?)`. A `?` in a function return type is always a
  nullable suffix and is not affected by this rule.

### 4.6 Indexing and Fields

```text
a[0]
d["key"]
obj.field
a[0][1]
d["x"].field
obj?.field
```

- List indices must be integers; negative indices count from the end (`xs[-1]`
  is the last element), and out-of-bounds access raises an error;
- String indices count UTF-8 code points and return `char`; negative indices
  count from the end, and string indexing cannot be assigned to;
- Dictionary keys compare by value equality;
- bytes indices are byte indices and return `byte`; negative indices count from
  the end, and index assignment accepts `byte` or an `int` in `0..255`;
- `Array` / `Vector` / `Matrix` support integer indexing: `v[j]` / `a[j]` yield
  `number`; on a full `Matrix`, `m[i]` yields a `MatrixLine` (shape `[1, cols]`),
  and `m[i][j]` on a line yields a scalar; `Matrix` implements
  `Indexable[int, MatrixLine]` and `MatrixLine` implements
  `Indexable[int, number]`; a `Matrix` view records the axis for the next index,
  and integer indexing also advances dimension by dimension: `m[0:][j]` /
  `m[1:3][j]` yield the `MatrixLine` of column `j` (shape `[rows, 1]`); indexing
  again after both axes have been consumed raises
  `matrix slice has no remaining dimension`; explicit conversion of
  `Matrix` / `MatrixLine` to Vector uses `to_vector()`, and when the target type
  is `Vector` (assignment, parameter, field, or Vector slice assignment) it
  converts automatically with a runtime shape check; negative indices count from
  the end, and out-of-bounds raises `tensor.index`; chained equivalence:
  `m[a:b][j][i] == m[a + i][j]`; index assignment (`a[i] = v`, `m[i] = row`,
  `m[i][j] = v`, `m[0:][j] = vec`, `m[a:b][j][i] = v`) writes back to the
  receiver, which must be a writable location;
- `Array` / `Vector` / `Matrix` support single-dimensional index slicing
  `a[i:j]` / `v[i:j]` / `m[i:j]`: it slices dimension 0 and returns a view
  (`m[i:j]` is equivalent to `m.slice(0, i, j)`); bounds are normalized by Python
  slicing rules; step supports any non-zero integer (positive step gives a
  strided view, negative step gives a reversed copy); the next indexing of a
  `Matrix` (slice or integer) automatically slices the next dimension
  (`m[1:3][1:4]` yields a submatrix block view; you can also explicitly slice
  dimension by dimension with `.slice(dim, start, stop)`); wrapper views support
  slice assignment `v[i:j] = w` / `a[i:j] = arr` / `m[i:j] = block` /
  `m[i:j][k:l] = block`; a degenerate 1-D matrix slice target (shape `[1, n]` or
  `[n, 1]`) accepts a `Vector` rvalue, while a general 2D target requires
  `Matrix` or explicit conversion; `string` is immutable, and slice assignment is
  rejected;
- `Array` / `Vector` / `Matrix` provide `at` / `set_at` / `length` through
  `Indexable[K, V]` / `MutableIndexable[C, K, V]` in `std.ops`; user structs that
  define matching methods can also be subscripted; `m[i]` materializes an
  ordinary COW value, so subsequent writes to `let row = m[i]` do not modify `m`,
  and only the lvalue chain `m[i][j] = v` writes back; see
  [docs/wrapper-indexing.md](docs/wrapper-indexing.md) for full semantics;
- `ComplexVector` / `ComplexMatrix` use the same indexing rules: `ComplexVector`
  implements `Indexable[int, Complex]`, `ComplexMatrix` implements
  `Indexable[int, ComplexMatrixLine]`, and `ComplexMatrixLine` implements
  `Indexable[int, Complex]`; `cm[i]` is a line, `cm[i][j]` returns a `Complex`
  scalar, and `cm[a:b][j]` is a column line; explicit conversion uses
  `line.to_vector()`, and automatic conversion occurs only when the target type
  is `ComplexVector` / `ComplexMatrix` / `Complex`; slice assignment rules are
  the same as for real wrappers; there is no implicit conversion between real
  `Vector` / `Matrix` and complex `ComplexVector` / `ComplexMatrix`, so they must
  be explicitly constructed (`ComplexVector.new(v)` / `ComplexMatrix.new(m)`) or
  have components extracted (`cv.real()` / `cv.imag()`); see
  [docs/complex-wrapper-plan.md](docs/complex-wrapper-plan.md) for full rules;
- Field access is used for struct fields, enum variants, and `std`/package
  namespaces; ordinary dict keys must use subscripting;
- For structs/enums, `x[k]` only goes through the indexing protocol `at`, and
  `x[k] = v` only goes through `set_at`; fields can no longer be accessed via
  string subscripts (`x["field"]` raises not-indexable), and fields and variant
  fields are uniformly written `x.field`;
- `?.` is optional field access: when the left side is `null`, the whole
  expression is `null`; see 5.3.3 for details.

Slicing uses Python-style `start:stop:step`:

```text
a[1:4]        // from index 1 to 3, excluding 4
a[:3]         // from the start to index 2
a[2:]         // from index 2 to the end
a[:]          // full copy
a[-2:]        // the last two elements
a[::2]        // every other element
a[::-1]       // reversed
a[4:0:-2]     // reversed with step -2
```

- Supports list, string, and bytes; the result type matches the input type;
- `Array` / `Vector` / `Matrix` support single-dimensional index slice views
  (`a[i:j]` / `v[i:j]` / `m[i:j]`, slicing dimension 0; step must be `1`); the
  next indexing of a `Matrix` slices the next dimension (`m[1:3][1:4]` yields a
  submatrix block view), or you can slice dimension by dimension with
  `.slice(dim, start, stop)`;
- list slices by element, string by UTF-8 code point, and bytes by byte;
- `stop` is not included in the result; `step` defaults to `1` when omitted and
  cannot be `0`;
- Bounds and step must be integers; bounds may be omitted, and negative indices
  count from the end;
- Out-of-bounds indices are clamped to the valid range without raising errors;
- Slice expressions return new values and do not modify the original;
- `list` / `bytes` support slice assignment: when `step == 1` the length may
  change, while when `step != 1` the right-hand side length must match the number
  of target positions; `string` is immutable and rejects slice assignment; see
  4.6 for wrapper slice assignment;
- User types can define `slice_range` / `set_slice_range` (and provide
  `length()`) to satisfy `std.ops.Sliceable[S]` / `MutableSliceable[C, R]`,
  with slice parameters uniformly `start: int?`, `stop: int?`, `step: int?`;
- When `stop` is omitted, you can write `a[start::step]` directly, for example
  `a[i::j]` and `a[2::2]`.

```text
import std;
let xs = [0, 1, 2, 3, 4];
xs[1:4]       // [1, 2, 3]
xs[::-1]      // [4, 3, 2, 1, 0]
"你好世界"[1:3] // "好世"
std.bytes.from_string("abcd")[1:3] // two bytes "bc"
```

### 4.7 Function Calls

```text
f()
f(1, 2)
f(1, 2,)
obj["fn"](3)
```

Function call arguments are evaluated from left to right.

The pipe `|>` inserts the left-hand value as the first argument of the call on the
right:

```text
xs |> f          // f(xs)
xs |> f(a)       // f(xs, a)
```

- If the right side is not a call: equivalent to `f(xs)`;
- If the right side is a call: equivalent to `f(xs, ...)`;
- Left-associative, suitable for APIs such as `std.list` / `std.iter` where the
  subject is the first argument;
- To apply the left value to the return value of the right-hand call, write
  `(f(a))(xs)` directly; `|>` only inserts the first argument.

`$` in call arguments is a placeholder, and `$1`–`$9` are explicitly numbered
placeholders:

```text
add($, 2)       // x -> add(x, 2)
f($, $, 3)      // (a, b) -> f(a, b, 3)
add($1, $1)     // x -> add(x, x)
f($2, $1)       // (a, b) -> f(b, a)
```

- `$` only takes effect in call argument positions; each bare `$` generates one
  parameter, filled in left-to-right order;
- `$1`–`$9` reference the n-th parameter of the generated function, and can be
  repeated (`add($1, $1)`) or reordered (`f($2, $1)`);
- Numbers within the same call must contiguously cover `1..N`, with no gaps
  allowed: `f($3)` and `f($1, $3)` are both syntax errors;
- Bare `$` and `$n` cannot be mixed; `$0`, `$10`, and `${n}` are not supported;
- Multiple placeholders return a multi-parameter function, not automatic
  currying;
- Non-placeholder arguments are evaluated when the generated function is called;
- Placeholders in nested calls bind to the nearest call;
- `_` remains the alias for the previous result in the REPL.

A `return` / `break` / `continue` appearing in an argument expression propagates
outward, and the current function call is not executed:

```text
func f(x) { return x; }
func g() {
  let r = f(match (1) { case 1 => { return 10; } default => 0; });
  return 99;
}
g()    // 10
```

### 4.8 Anonymous Functions

```text
let add = func(a, b) { return a + b; };
let inc = func(x) -> x + 1;

(func(x) { return x + 1; })(41)
(func(x) -> x + 1)(41)
```

The `->` shorthand is also available; the function body can be a single
expression or a `{ ... }` block:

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

- `-> { ... }` is the lambda's function body (a bare `{ ... }`), whose value is
  the value of the last expression; at runtime it is equivalent to
  `-> do { ... }`, but for lambda bodies `-> { ... }` is recommended directly,
  because `-> do { ... }` still triggers the `return` warning;
- Writing `return` inside a `-> { ... }` block returns from that lambda, which is
  normal and consistent with `func`; the last expression of the block can also
  serve as the return value;
- `->` can also be followed by an ordinary expression; to return a dict as a
  lambda expression body, use `({...})`, because the first `{` after `->` is
  always treated as a block;
- A single parameter can be written `x -> ...` or `(x) -> ...`, multiple
  parameters use `(a, b) -> ...`, and zero parameters use `() -> ...`;
- `(x)` in an ordinary expression is still grouping, not a single-element tuple;
  it is treated as a single-parameter lambda only when followed by `->`;
- `->` has the lowest precedence, and its body extends to the end of the
  expression.

Named functions and `func` anonymous functions can destructure parameters
directly:

```text
func sum([a, b]) { return a + b; }
func pair({x, y}) { return x * y; }
func tuple_pair((a, b)) { return a + b; }
struct P { x: int; y: int; }
func point(P {x, y}) { return x + y; }
func first([head, ...tail]) { return head; }
```

A destructured parameter occupies one parameter position; list, dict, struct,
enum variant, and tuple patterns are supported. A destructuring failure reports
`function parameter does not match its pattern`.

- `[a, b]` is a sequence pattern and accepts list, pair, and tuple;
- `(a, b)` is a tuple pattern and only accepts pair/tuple;
- An unannotated tuple parameter infers to `pair[any, any]` / `tuple[any, ...]`,
  and passing a list at the call site is rejected.

Anonymous function bodies use a `{ ... }` statement list, supporting multiple
statements and explicit `return`.

A single expression can use the `->` shorthand, where the expression result is
the return value; multiple statements can also be written `-> { ... }`, where the
last expression of the block is the return value:

```text
import std;
std.list.map([1, 2, 3], func(x) -> x * 2)
std.list.filter([1, 2, 3], func(x) -> x % 2 == 1)

let normalize = (x) -> {
  let y = x * 2;
  y + 1;
};
```

- `->` has the lowest precedence; the body of `func(x) -> x * 2 + 1` is
  `x * 2 + 1`;
- Anonymous expression functions do not require a semicolon;
- `return` inside `-> { ... }` exits that lambda; ordinary multi-statement
  functions can still use `{ ... }` and explicit `return`.

### 4.9 Assignment

```text
x = 1
a[0] = 2
d["key"] = 3
obj.field = 4
```

Assignment is a right-associative expression:

```text
a = b = 1
```

Compound assignment:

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

Rules:

- The target, like ordinary assignment, must be an assignable location;
- The index expression of `a[i] += 1` is evaluated only once;
- Strings and lists support `+=`;
- Compound assignment also obeys the type constraints of variables and fields;
- Static checking infers the result type from the operator; for example,
  `int += float` results in float and raises an error because the target type is
  int;
- When a statically known user struct / enum defines matching `op_*` methods,
  compound assignment calls the corresponding method: `+=` / `-=` / `*=` / `/=` /
  `%=` use `op_add` / `op_sub` / `op_mul` / `op_div` / `op_mod`, `&=` / `|=` /
  `^=` use `op_bitand` / `op_bitor` / `op_bitxor`, `<<=` / `>>=` / `>>>=` use
  `op_shl` / `op_shr` / `op_ushr`, and `**=` uses `op_pow`; built-in types
  continue on the existing path; `++` / `--` use `op_inc` / `op_dec`;
- Declaration initialization and assignment to fixed-type targets support
  construction conversion: in `let x: T = y`, `x = y`, and assignments to
  writable struct fields, if the rvalue cannot be assigned directly to `T` and
  `T` defines a single-parameter constructor `new` that accepts the rvalue (the
  parameter may be a `union`, and trailing parameters may have defaults), then
  `T.new(y)` is called to construct the value and it is written back. An
  unannotated `let x = y` still infers the type directly from the rvalue; when
  the target type is `any`, an unresolved type variable, or a `union`, no
  automatic construction is triggered; function parameters, return values, and
  container element insertion do not trigger automatic construction;
- `const` variables cannot use compound assignment.

Literals or expression results cannot be assigned to.

Tuple assignment statements (Python style, statement position only):

```text
a, b = b, a;
a, b, c = 1, 2, 3;
a, b = pair_value;         // a single expression on the right is destructured as a tuple pattern
a, _ = (1, 2);             // `_` discards the corresponding element
```

Rules:

- There must be at least two targets, which can only be bare names without type
  annotations;
- The right side is a single expression or a bare comma list;
- The right side is fully evaluated and destructured before writing to the
  targets, so `a, b = b, a` swaps the old values;
- A multi-value list on the right has its count checked at parse time; a single
  expression must have a static pair/tuple type, with the element count checked
  at runtime;
- Single-element trailing commas (`a, = ...`), mixed patterns
  (`a, [b, c] = ...`), and `...rest` are not supported;
- The value of the statement is the value of the right side;
- This form exists only in statement position (the top level of the REPL may
  omit the semicolon); `(a, b) = ...` is still not supported; when an expression
  needs simultaneous updates, use temporary variables.

A bare comma list is shorthand only in specific positions (feature-position
sugar):

```text
func pair_values() { return 1, 2; }   // returns (1, 2)
func gen_pair() { yield 1, 2; }     // yields (1, 2)
1, 2;                                // the statement value is discarded
a, b;                                // a bare name list is also a tuple expression statement
let v = do { 1, 2; };                 // the value of the do block is (1, 2)
let f = x -> { x, x + 1; };            // the lambda block returns (x, x + 1)
let g = (a, b) -> { a, b; };
```

- `return a, b;` is equivalent to `return (a, b);`;
- A bare comma list in statement position is a tuple expression statement whose
  value is discarded; the expression can be any single item, including bare
  names;
- `yield a, b;` yields a tuple just like `return a, b;`: the comma binds to yield
  first, so `yield a, b` equals `yield (a, b)`; if you want to yield first and
  then form the result into a tuple statement, write `(yield a), b;`;
- `x = 5, 6;` is rejected with a suggestion to write `x = (5, 6);`, to avoid it
  being read as `(x = 5), 6`;
- `a, b = b, a;` is still parsed as destructuring assignment: a bare name list
  followed by `=` only goes to assignment; `a, b;` without `=` is a tuple
  expression statement.

Here "shorthand" refers only to the positions above; it is not a general tuple
expression, and the function arguments in `f(a, b)` are still two arguments.

A `const` binding cannot be reassigned:

```text
const x = 1;
x = 2;              // cannot assign to constant x
```

`const` only constrains the binding; container contents remain mutable:

```text
const a = [1, 2];
a[0] = 9;           // allowed
```

### 4.10 Increment and Decrement

```text
x++
++x
x--
--x
```

Examples:

```text
let i = 0;
i++               // returns 0, i becomes 1
++i               // returns 2, i becomes 2
i--               // returns 2, i becomes 1
--i               // returns 0, i becomes 0
```

Rules:

- Postfix `x++` / `x--` return the value before modification; prefix `++x` /
  `--x` return the value after modification; when a user struct / enum defines
  `op_inc` / `op_dec`, `++` / `--` call the corresponding method and write the
  result back to the target (iterators can implement next / prev this way);
- Only `int` and `float` are supported;
- The target must be an assignable location: a variable, list/dict/bytes index,
  or field;
- The index expression is evaluated only once, for example in `a[i++]++`, `i++`
  executes only once;
- `const` variables cannot be incremented/decremented; elements in a `const`
  container can;
- Integer overflow, bytes values outside `0..255`, and missing dict keys raise
  runtime errors.

```text
import std;
let a = [1, 2];
a[0]++;

let d = {"n": 1};
d["n"]++;

let b = std.bytes.from_hex("00ff");
b[1]--;
```

### 4.11 Runtime Types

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

- `std.type.kind_of(x)` returns a coarse runtime category;
- `std.type.name(x)` returns the concrete type name;
- `std.type.package_name(x)` returns the logical package name: `main` for the
  entry point, and the package name for types inside a package;
- `std.type.module_name(x)` returns the Module container name; empty string for
  ordinary packages and the entry point;
- `std.type.source(x)` returns the source file path for debugging; ordinary
  values return an empty string;
- `is` tests whether a runtime value matches by type name; `is not` is a fixed
  phrase equivalent to `!(x is Type)` and is used only in expressions (pattern
  types are still written `case is Type`).

`kind_of` returns:

```text
int float bool string bytes list dict deque heap set
function builtin userdata struct null
```

Examples:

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

Structs:

```text
import std;
struct Point { x: int; }

let p = Point { x: 1 };

std.type.kind_of(p)        // "struct"
std.type.name(p)      // "Point"
std.type.package_name(p)   // "main" or a package name, e.g. "aa.bb"
std.type.module_name(p) // Module container name; empty for ordinary packages
std.type.source(p)    // source file path for debugging

p is Point        // true
p is int          // false
```

proto:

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

p is Drawable     // true, Point has a draw with a matching signature
```

proto default methods:

```text
import std;
proto Drawable {
  func draw(self) { std.console.write("default"); }
  func area(self);
}

struct Point {
  x: int;
  func area(self) { return 1; }
  // draw uses the proto default implementation
}
```

- proto methods can be a signature or a default method body; a same-named inline
  method on the type or a same-named method added by `impl Type` overrides the
  default implementation;
- A pure signature method without a default body must be matched by an inline
  method or an `impl Type` method, otherwise the proto is not satisfied;
- If multiple protos provide same-named default methods and the type has no
  implementation of its own, a conflict is reported; it must be implemented
  directly in the `struct` or explicitly in `impl Type`.

proto is a structural contract: it is satisfied when method names, parameter
counts, parameter types, the `self` receiver, and return types all match; no
`impl Proto for Type` declaration is needed. `trait`, `impl Proto for Type`,
`export proto`, and the `struct Name with Proto` / `enum Name with Proto`
shorthands have all been removed, with no compatibility aliases; `with` is still
an ordinary identifier.

Method calls on unannotated types are resolved by the value's runtime
capabilities: if the value has a same-named method, it can be called, without
requiring a prior proto annotation. proto annotations and `is Proto` perform
structural checking according to the signature rules above.

`is` only accepts a type name or proto name as its right operand and performs a
structural runtime check; it does not accept arbitrary expressions. Type names are
resolved by package, so same-named structs will not be confused.

### 4.12 Operator Precedence

From lowest to highest:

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
comparison operators
is / is not
in / not in
<< >> >>>
+ -
* / %
unary - ! ~ not
**
prefix ++ --
index/field/call
postfix ++ --
```

## 5. Declarations

### 5.1 Variable Declarations

```text
let x = 1;
let name: string = "alice";
let count: int;
const y = 2;
const limit: int = 10;
```

- An initial value must be provided when there is no type annotation;
- When a type annotation is present, the initial value may be omitted and the type's default value is used; types without a natural default value still require explicit initialization;
- Type annotations are write constraints; the actual value type is determined by the initial value/written value; scalars support implicit widening (`byte`→`char`→`int`→`float`, `byte`→`int`), while narrowing must use explicit conversion and range checks;
- Variables with the same name cannot be declared twice in the same scope;
- Nested scopes may shadow outer variables;
- `const` bindings cannot be reassigned;
- Both `let` / `const` are block-scoped;
- Immutable scalar `const` values can participate in constant folding within the same compilation unit without changing runtime semantics;
- If initialization fails or the type does not match, no binding is created.

Supported types:

```text
any int float number bool string char byte bytes
list dict deque heap set function builtin null userdata result error task generator socket listener websocket stream file pair tuple union
```

`std.traits.Callable` is a separate proto, not a built-in type name.

Any type can have `?` appended to make it nullable, for example `int?`, `char?`, `Node?`. `T?` is shorthand for
`union[T, null]`; the two are completely equivalent in type checking, assignment, function types, and default values:

```text
let a: int? = null;
let b: union<int, null> = a;   // equivalent, allowed
let c: int? = b;               // reverse assignment is also allowed
let d: char?;                  // defaults to null
```

Nullable types (including `union`s that contain `null`) accept `null` or a value of the corresponding member; other values still produce an error.
A binary nullable union is still displayed as `T?` in diagnostics.

Default values:

| Type | Default value |
|---|---|
| `int` / `number` | `0` |
| `float` | `0.0` |
| `bool` | `false` |
| `string` | `""` |
| `char` | `'\0'` |
| `byte` | `byte(0)` |
| `bytes` | empty bytes |
| `list` | `[]` |
| `dict` | `{}` |
| `deque` / `set` / `heap` | empty container (the default heap has no comparator; sorting operations will error) |
| `pair[A, B]` / `tuple[...]` | recursively uses the default values of each element type |
| `struct` | recursively uses the explicit default value of fields or the default values of their field types; if any required field has no default value, the whole type has no default value |
| `enum` | recursively uses the field default values of the first declared variant; if the first variant is not defaultable, there is no default value |
| `any` / `null` | `null` |
| `T?` / `union` containing `null` | `null` |
| Non-nullable `union` | the first member in declaration order that has a default value; if none has one, there is no default value |

`tensor`, `function`, `builtin`, `Callable` / proto types, `userdata`, `result`, `error`, `task`, `generator`, non-nullable `ref T` / `weak T`, `socket`, `listener`, `websocket`, `stream`, `file`, other resource handles, as well as `union` / `pair` / `tuple` / `struct` / `enum` that contain no defaultable members, have no default value and must be initialized. `std.array.Array`, `std.linalg.Vector` / `Matrix` / `MatrixLine` / `ComplexVector` / `ComplexMatrix` / `ComplexMatrixLine` all store data via required `tensor` fields, so they likewise have no default value; their nullable form `T?` defaults to `null`:

```text
let t: tensor;              // error: must be initialized
let a: std.array.Array;     // error: must be initialized
let v: std.linalg.Vector?;  // defaults to null

struct S { t: tensor; }
S {};                       // error: field t of S is required
```

Declared `struct` / `proto` types can also be used in type annotations; types without a natural default value must be explicitly initialized:

```text
let x: int = 1;
x = 2;              // allowed
x = "two";          // error: variable x expects int, got string

let s: string;
s == ""             // true
```

Ordinary type annotations only constrain the binding, not the elements inside a container:

```text
let a: list = [0];
a[0] = "x";         // allowed
```

#### 5.1.1 Container Generic Constraints

Built-in containers can take type parameters; generic parameters are used only for static checking and are erased at runtime. Generic parameter lists support C++-style `<...>` and temporarily remain compatible with the legacy `[...]` spelling; both forms can be mixed with identical semantics, and new code should prefer `<...>`:

```text
import std;
let xs: list<int> = [1, 2];
let d: dict<string, list<int>> = {"a": [1]};
let s: set<int> = std.set.from_list([1, 2]);
let q: deque<int> = std.deque.from_list([1, 2]);
let h: heap<int> = std.heap.from_list([1, 2], less);

let old_xs: list[int] = [1, 2];       // legacy spelling remains accepted
let old_d: dict[string, list[int]] = {"a": [1]};
```

- Supports `list<T>`, `dict<K, V>`, `set<T>`, `deque<T>`, `heap<T>`, `task<T>`, `generator<T>`, `generator<T, S>`, `pair<A, B>`, `tuple<A, B, ...>`, `union<A, B, ...>` (and the equivalent legacy `[...]` forms; `A | B` is syntax sugar), including nested and nullable forms such as `list<int?>`, `dict<int, list<int>>`, `list<int>?`, `union<int, string>?`, `(int | string)?`; nested closings `>>` / `>>>` can be written consecutively without affecting expression operators such as `>`, `>=`, `>>`, and `>>>`;
- Supports type parameters on built-in containers, and also user-defined generic `struct` / `enum` / `proto` / functions; see "User-Defined Generics" below;
- User types can be used as arguments, for example `list[Point]`, `dict[string, Point]`;
- `list` / `dict` / `set` / `deque` / `heap` without parameters still mean no element constraint.

Static checking covers initialization and insertion operations:

```text
import std;
let xs: list<int> = [1, "a"];          // error: element type mismatch
xs[0] = "a";                           // error
xs = std.list.append(xs, "a");         // error
xs += ["a"];                           // error

let d: dict<int, int> = {1: "a"};      // error
d["a"] = 1;                            // error: key type mismatch
d[1] = "a";                            // error: value type mismatch

let s: set<int> = std.set.from_list([1, "a"]);  // error
s = std.set.add(s, "a");                         // error
let q: deque<int> = std.deque.from_list([1, "a"]); // error
q = std.deque.push_back(q, "a");                   // error
let h: heap<int> = std.heap.from_list([1, "a"], less); // error
h = std.heap.push(h, "a");                            // error
```

At runtime only the outer container type is checked, not the elements: `list[int]` is just `list` at runtime.
Therefore elements entering through unannotated code, `any`, FFI, or JSON decoding are not checked at runtime.

#### 5.1.2 User-Defined Generics

`struct`, `enum`, `proto`, and free functions can all declare type parameters. Declarations, type annotations, explicit generic calls, generic function values, struct/enum literals, and type descriptor strings all support C++-style `<...>` while temporarily remaining compatible with the legacy `[...]` spelling; both forms can be mixed, and new code should prefer `<...>`:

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

Legacy forms such as `struct Box[T any]`, `Option[T]`, and `identity[T](x)` remain valid.

Type parameter syntax (angle and square brackets are equivalent):

```text
<T any>                   // equivalent to [T any]
<T = any>                 // default type argument
<K int | string>          // set of concrete types
<V Drawable>              // proto group
<T Hashable>
<T Iterable>
<T Hashable & Drawable>
<T Iterable & Drawable>
```

- `[T]` is invalid; a constraint must give a type or protocol name, and `type` / `proto` are no longer constraint markers;
- Each operand of `&` must be a protocol (including prelude protos such as `Hashable` / `Iterable` / `Callable`); concrete types may only appear in `|` branches;
- `&` has higher precedence than `|`: `[T A & B | C]` is equivalent to `[T (A & B) | C]`; each `|` branch can be a concrete type or an `&` protocol group, for example `[T Drawable & Keyed | int]`;
- `any` can only be used alone and cannot be combined with `&` or `|`;
- The argument's actual type must satisfy at least one `|` branch; an `&` group requires satisfying all protocols in the group simultaneously;
- By default `T` only represents value types; `[T]` is equivalent to `[T any]` and also only accepts value types: `ref` / `weak` used as type arguments requires a constraint that explicitly allows them, such as `[T any | ref any]`, or for a specific protocol `[T Hashable | ref Hashable]`, otherwise it reports `type argument ref S does not satisfy generic constraint`. When a parameter type is written as `ref T` / `weak T`, `T` binds to the inner type, and `T` itself must be a value type (an error is reported when the constraint allows ref); unannotated parameters in implicit generic inference are equivalent to `[T any | ref any | weak any]`, preserving the `ref` / `weak` type of the argument;
- Inside a function body / method body, type parameters can access members through their constraints: under `[T Indexable[K, V]]`, `x[k]` yields `V`; under `[T Sliceable[S]]`, slicing yields `S`; under `[T Add[R, O]]`, `x + y` yields `O`; `&` / `|` constraint trees are resolved branch by branch;
- A proto is not a type argument: `Box[Keyed]` is invalid.

Default type parameters:

```text
struct Box<T = any> { value: T; }
struct Num<T int | string = int> { value: T; }
func make_list<T = int>(): list<T> { return []; }
```

- `[T = Default]` means a default type argument with no additional constraint;
- `[T constraint = Default]` declares both a constraint and a default value; `Default` must satisfy the constraint;
- Default type parameters must appear at the end of the parameter list; a parameter without a default cannot appear after a parameter with a default;
- Trailing default arguments may be omitted during instantiation: `Box` uses the default value, and `Box[string]` overrides the corresponding position;
- A bare generic name without default arguments used as a type annotation means any instantiation (a wildcard), consistent with `list` / `dict`: `func f(b: Box)` accepts `Box[int]` and `Box[string]`; `Box[int]` still matches exactly; `ref Box` similarly accepts `ref Box[int]`;
- Generic functions can also use default type parameters; the default is used when type inference fails or no explicit argument is provided at the call site;
- A default value is a type expression, not a value expression; `[T = any]` still means the default type is `any`.

Instantiation and inference:

```text
let a: Box<int> = Box { value: 1 };
let b = Box<int> { value: 2 };
let c = Option<int>.Some { value: 3 };
let d = Option<int>.None;

identity(1);
identity<int>(1);

let g = identity<int>;
g(1);

let old_b = Box[int] { value: 2 };  // legacy square-bracket spelling remains accepted
identity[int](1);
```

Explicit type arguments use full type expressions: `identity<int & string>`, `identity<ref T>`,
and `identity<A | B>` all parse (with the equivalent legacy `[...]` forms also accepted); `&` has higher precedence than `|`.
`ski fmt` normalizes generic angle brackets to their compact form (for example `Box<int> = ...`).

- Generic arguments match by compatibility (covariance): `Box[int]` can be assigned to `Box[any]`, `Box[number]`, `Box[int|string]`, but not the reverse; a bare name is equivalent to all `any` during matching; writes are separated through COW and do not corrupt the original value;
- Type arguments are erased at runtime; `Box[int]` and `Box[string]` share the same runtime shape;
- `is Box` is valid; `is Box[int]` reports an error;
- Generic methods, `impl Box[int]` specializations, and generic inheritance are not supported;
- Generic structs support recursive fields, such as `next: Node[T]?`.

Methods in `impl Box` use the struct's type parameters:

```text
impl Box {
  func get(self): T {
    return self.value;
  }
}
```

Generic protos match by structural method signatures; `[T Keyed]`, `[T Keyed[int]]`, and `[T Keyed[T]]` referencing the current type
parameter can all be used as constraints; type parameters in constraints are replaced by actual type
arguments at call or instantiation time. `x is Keyed` only checks structure; `x is Keyed[int]` is invalid.

Metadata and serialization:

```text
import std;
std.meta.generic_info("Box<int>")
std.meta.type_args("Box<int>")       // ["int"]
std.meta.type_params("Box<int>")     // ["T"]

std.struct.decode({"value": 1}, "Box<int>")
std.struct.encode(box, "Box<int>")   // {"$version": 1, "$type": "Box[int]", ...}
```

Type descriptor and reflection string inputs accept both `Box<int>` and `Box[int]`; current canonical output (such as nested arguments from `std.meta.type_args` and `$type`) still uses `Box[int]`.

Type arguments appear only in type descriptors or envelopes; ordinary payloads do not store type arguments.

Static checking modes:

```text
SKI_TYPECHECK=off|loose|warn|strict
--typecheck=off|loose|warn|strict
```

- `off`: disable static checking, keeping only runtime outer-layer checks;
- `loose`: report definite conflicts as errors, without producing `any` warnings;
- `warn` (default): report definite conflicts as errors, and warn on implicit `any -> container[T]`;
- `strict`: also report implicit `any -> container[T]` as an error; additionally warn about unannotated parameter / return types of `export func` in the current source file (local helper functions, imported packages, and lambdas are not checked).

Log levels (only affect the initial level of the default logger; `std.log.set_level` in a script can override it):

```text
--log-level trace|debug|info|warn|error
--debug                         // equivalent to --log-level debug
```

`--log-level` takes precedence over `--debug`; levels are inclusive, so `debug` does not enable `trace`.

Use `as` to explicitly assert dynamic boundaries:

```text
import std;
let raw = std.json.parse(text);
let xs = raw as list<int>;            // explicit trust boundary
let ys: list<int> = raw as list<int>;
```

- `as` affects only the static type and performs no runtime type conversion; however, `as` to a container type with concrete arguments (`list[int]`, `dict[K, V]`, `set[T]`) performs a one-time element check, and a mismatched element immediately reports `cast target expects ...`; strong ref elements are checked against the target value without rewriting;
- `as` does not mask definite conflicts: `[1, "a"] as list[int]` still errors;
- Indexing or field access on the result of `as` requires parentheses: `(raw as list[int])[0]`, `(raw as Point).x`;
- `as` cannot be used as an assignment target.

Static checking also covers:

- Function and method calls: checks explicit argument types; methods additionally require the receiver to have a static type;
- Cross-package: exported functions of imported packages use their signatures; field/method types of exported structs and type annotations of exported variables can be resolved;
- Destructuring declarations, `match` patterns, and `for` bindings: infer element/field types from the static type of the value;
- `std.list.map` infers the return type of simple expression lambdas or single-return lambdas; `std.list.zip` checks that the second argument is a list;
- Lambdas with unannotated parameters: the value's own type is `(any) -> any` (not marked as generic); implicit parameter signatures are retained in the function code and instantiated only at the **call site** from the arguments, so `let id = x -> x; let v: bool = id(1);` still reports `expected bool, got int` at `id(1)`; use `SKI_TC_TRACE=1` to debug call dispatch;
- An unannotated `let` infers its type from the initializer expression; it is not a fixed annotation, and reassignment to another type updates the inference.

```text
struct Box { xs: list<int>; }
impl Box {
  func add(self, x: int): list<int> {
    return self.xs + [x];
  }
}

let b: Box = Box { xs: [1] };
b.add("a");                         // error: expected int, got string
let ys: list<int> = b.add(2);       // return type propagates
ys[0] = "a";                        // error
```

#### 5.1.3 Built-in Container Methods

Built-in containers support value method calls corresponding to `std.list` / `std.tuple` / `std.dict` / `std.set` / `std.deque` / `std.heap`:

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
q.length();          // equivalent to q.size()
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

Method names are consistent with the corresponding namespace functions; a method call is equivalent to passing the receiver as the first argument:

```text
import std;
xs.length()     == std.list.length(xs)
t.length()      == std.tuple.length(t)
p.length()      == std.pair.length(p)
d.iter_keys()   == std.dict.iter_keys(d)
q.push_back(3)  == std.deque.push_back(q, 3)
```

Method dispatch is based on the receiver's static container type. When the receiver's static type is `any`, built-in method resolution is not performed;
annotate it with a concrete container type first, or use the namespace function directly.

Function values can have function types:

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

- The parameter list may be empty: `() -> int`;
- Nested function types are supported: `((int) -> int) -> int`;
- Function types can be container parameters, for example `list[(int) -> int]`;
- At runtime only checks whether the value is callable (`function` / `builtin` / `method` / `native`), not parameters or return values;
- Static checking validates function value assignments, parameter/return types, and calls made through function types:

  ```text
  let f: (int) -> int = func(x: int): int -> x * 2;
  f(3);              // OK
  f("a");            // error
  ```

- Parameters are compared contravariantly and return values covariantly; `any` still acts as a gradual boundary;
- Common math / string / bytes / conversion / file builtins already have function signatures, for example `import std; let f: (number) -> number = std.math.sqrt;` passes directly;
- Variadic builtins still degrade to `callable`; some container builtins with optional arguments retain trailing optional parameter information;
- Static checking rejects passing too many arguments:

  ```text
  let f: (int) -> int = func(x: int): int -> x;
  f(1, 2);           // error: function expects 1 argument(s), got 2
  ```

  Passing fewer arguments is still handled by defaults or at runtime;
- Function types do not provide explicit default parameter or rest parameter syntax; `(int, int = 1) -> int` and `(...int) -> int` cannot be written;
- Functions with default parameters and variadic functions can still be passed as arguments:

  ```text
  import std;
  func add(a: int, b: int = 1): int { return a + b; }
  func apply(f: (int) -> int): int { return f(3); }
  apply(add);       // OK

  func count(...xs: int): int { return xs.length(); }
  func pair(f: (int, int) -> int): int { return f(1, 2); }
  pair(count);      // OK, rest type is int
  ```

  - Functions with default parameters can be assigned to shorter compatible function types;
  - Variadic function values display as `(...int) -> int`; the rest type is checked when called through the function value;
  - Mismatched rest types still produce errors, for example `(...int) -> int` cannot be assigned to `(string) -> int`;
- `obj.method` produces a function type with `self` removed;
- `list.map/filter/reduce/sort_by/group_by/unique/unique_by` check callback signatures and infer the return type from the callback result of `map` / `group_by`;
- `std.iter.map/filter` check callback signatures; `std.fn.compose/pipe` accept only two functions and derive the full composed type; nest compositions for more functions;
- `task[T]` can be used in variables, parameters, and return types; task methods have static types:
  `t.wait() -> T`, `t.try_wait() -> result[T, error]`, `t.detach() -> task[T]`;
- `std.task.wait` / `std.task.wait_all` preserve the task result type;
- `task[T]` is invariant: `task[Dog]` cannot be assigned to `task[Animal]`;
- `launch f()` for `func f(): void` infers as `task[void]`, representing completion status only with no success value;
- An unknown result type is `task[any]`;
- `launch` starts a new fiber in the current runtime and returns a task:

  ```text
  import std;
  func work(n) { return n + 1; }
  let t = launch work(41);
  t.wait()        // 42
  t.try_wait()    // result[int]
  t.cancel()
  t.done()
  t.detach()      // no longer waited on/cancelled by the parent scope
  t.detached()
  std.task.detach(t)  // function form, convenient for |>
  ```

  `launch` is structured by default: when the current task/fiber exits, it waits for non-detached child tasks;
  child task failures cancel other child tasks in the same scope and propagate upward. Top-level `launch` is detached by default.
  `launch` infers as `task[T]`; if a statically known callee returns `task[...]`, it reports an error directly,
  and you should call it directly and use `.wait()`; only `any`/unknown callees allow runtime adopt/proxy.
  `launch` is an expression-start contextual keyword, not a globally reserved word.
- `std.task.wait! e` is built-in macro sugar for `e.wait()`, requiring
  `e: task[T]`, with result `T`; `await f()` is contextual shorthand for `std.task.wait!(launch f())`,
  launching the call and waiting immediately, with the same result `T`:

  ```text
  let t = launch work(41);
  let v = std.task.wait!(t);   // 42; std.task.wait! t is also valid
  let w = await work(1);       // 2, launch then wait immediately
  ```

  `await` requires a call expression after it; `await t` (where `t` is already a task) errors, and you should write
  `std.task.wait!(t)` instead. `std.task.wait!` does not accept a timeout argument; for timeouts write
  `t.wait(ms)` or `std.task.wait(t, ms)`. `launch await f()` is rejected.

  `*_async` interfaces are ordinary functions returning the value type of the synchronous version; `await std.net.tcp_recv_async(tcp, 4096)`
  is equivalent to `std.task.wait!(launch std.net.tcp_recv_async(tcp, 4096))`: it suspends in a new fiber,
  and the result is the value directly rather than a task. Calling directly outside a fiber throws `async.requires_fiber`.

  `launch` / `await` are recognized at expression-start positions: at the start of a statement, after `=`, `return`,
  `yield`, `(`, `[`, `{`, `,`, `:`, and binary operators. `wait` is just an ordinary identifier;
  after `.` it is still parsed as an ordinary name, and a variable with the same name can also be declared (use `(await)(...)`
  at the call site to disambiguate). Examples:

  ```text
  d = await f();
  int(await f());
  (await f()).xxx;
  ```

  `await(f())` is the prefix form, not a call to a function named `await`; to call a variable with that name write
  `(await)(f())`. Postfix has higher precedence than prefix: `await f().xxx` is equivalent to
  `await (f().xxx)`; to await first and then access a field, write `(await f()).xxx`.
  `await f() on error(e) { ... }` is equivalent to `std.task.wait!(launch f()) on error(...)`;
  the handler covers failures inside the task; `launch f() on error(...)` still only covers the launch call and warns.
- Some interfaces in `std.net` / `std.io` / `std.fs` / `std.http` / `std.websocket` / `std.ffi` provide `*_async` versions; they are ordinary functions that directly return the value type of the synchronous version (for example `std.http.get_async` returns `dict[string, any]`), and must be called through `launch` / `await`, suspending the current fiber inside a fiber; calling them outside a fiber throws `async.requires_fiber`; the old `*_task` names have been removed; other asynchronous builtins not covered may still degrade to `any`;
- Provides non-constructible static userdata types `socket`, `listener`, `websocket`, `stream`; network, I/O, and file interfaces return these types, and `socket` can be passed to interfaces accepting `stream`;
- `file` is the concrete file handle type returned by `std.fs.open`, and can be assigned to `stream`, but `stream` cannot be assigned to `file`;
- `std.task.catch` returns `task[result[T, error]]`; `std.task.try_wait` / `std.task.try_wait_all` / `std.task.timeout` return `result[...]`; `std.task.retry` returns a task, and its callback result type is not refined for now;
- Generator functions have type `(parameters) -> generator[T]`, where `T` is obtained by joining the `yield` expressions in the function body:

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

  The element type of `for ... in generator[T]` is `T`; the `"value"` field of `std.generator.next(generator[T])` has type `T`;
  the sent value type can be written as `generator[T, S]`, or inferred from the function return annotation or `let x: S = yield ...`:

  ```text
  import std;
  func echo() {
    let x: string = yield "a";
    yield x + "!";
  }
  // echo: () -> generator[string, string]

  std.generator.next(echo(), "hi");
  std.generator.next(echo(), 1);   // error: expected string
  ```

- `pair[A, B]` represents a binary heterogeneous structure, with value syntax `(a, b)`:

  ```text
  let p = (1, "a");              // pair[int, string]
  let n: int = p[0];
  let s: string = p[1];
  let [n2, s2] = p;
  ```

  `zip`, `dict.items`, and `iter.enumerate` return pairs:

  ```text
  import std;
  let pairs: list[pair[int, string]] = std.list.zip([1], ["a"]);
  let items: list[pair[string, int]] = std.dict.items({"a": 1});
  let e: generator[pair[int, int]] = std.iter.enumerate([10]);
  ```

- `union[A, B]` represents one of the members and supports flattening two or more members:

  ```text
  let x: union[int, string, bool] = 1;
  x = "a";
  x = true;

  let xs = [1, "a", true];   // list[union[int, string, bool]]
  let ys: list[union[int, string, bool]] = xs;
  ```

  `A | B` is syntax sugar for `union[A, B]` and is normalized internally to the same type; three or more
  flattened members (`A | B | C`) are supported, as is grouping with parentheses:

  ```text
  let x: int | string = 1;
  let y: (int | string)? = null;   // equivalent to int | string | null
  let z: list[int | string] = [1, "a"];
  ```

  `?` has higher precedence than `|`, so `A | B?` means `A | (B?)`; after top-level expansion it is still
  `A | B | null`. The difference inside containers remains significant: `list[A | B]?` makes the whole list nullable,
  while `list[A | B?]` makes the elements nullable. Parentheses containing a single type act as grouping; a parenthesized list of
  multiple types is a function type parameter list only when followed by `->`. Type description strings used by
  reflection/serialization still use the canonical form `union[A, B]`.

  Unions check assignment/arguments by member and support common control-flow narrowing. `union[A, B, null]`
  is equivalent to `union[A, B]?` and defaults to `null`; `union[T, null]` is completely equivalent to `T?`;
  `union[T, S, null]` is equivalent to `(T | S)?` (in the internal representation `null` is not retained as a member,
  only a nullable flag is set); when assigning `any` to a `union` / `intersection` annotation, `warn`
  mode emits a warning and `strict` mode errors, requiring an explicit `value as union[...]` to narrow,
  including runtime parameter checks:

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

  Supports `if (x is T)`, `!`, `&&`, `match`'s `case is T`, and subsequent `default` branches; stable field paths are also supported:

  ```text
  struct Box { value: union[int, string]; }

  if (b.value is int) {
    b.value + 1;   // b.value: int
  }
  ```

  Writing to a field/variable or calling a receiver method revokes narrowing for the relevant path; `||` performs only safe negative narrowing. Narrowing reverts to the declared type after assignment. Narrowing also applies to inferred-type variables (not just annotated fixed types), such as the return value of an unannotated function.
- `A & B` represents an intersection: a value must satisfy all members simultaneously. It can be used in parameters, return types, fields, and `union` members, for example:

  ```text
  proto Drawable { func draw(self); }
  proto Keyed { func key(self): int; }

  func render(x: Drawable & Keyed) {
    x.draw();
    x.key();
  }

  let v: union[Drawable & Keyed, int] = 1;
  ```

  `&` has higher precedence than `|`: `A & B | C` is equivalent to `(A & B) | C`. Intersection members are usually protos but may also be concrete types; concrete-type intersections must match exactly, otherwise a type mismatch is reported. Like `union`, intersections are primarily guaranteed by the static checker: runtime type annotations do not check members individually, and `is` / patterns still do not accept compound types with type arguments.
- `tuple[A, B, C, ...]` represents a heterogeneous structure, with value syntax `(a, b, c, ...)`; it now supports 0, 1, 2, or more type arguments: `tuple[]`, `tuple[int]`, `tuple[int, string]`; indexing and destructuring yield types by position;
- Tuple literals also support single-element and empty tuples: `(a,)`, `()`; a single-element tuple must retain the trailing comma, since `(a)` is just a parenthesized expression;
- Initialization of `pair[A, B]` / `tuple[...]` accepts only tuple literals `(a, b, ...)`; `[a, b]` is a list literal, not a pair/tuple:
  - `let p: pair[int, int] = (1, 2);` is valid;
  - `let p: pair[int, int] = [1, 2];` reports `pair expects a tuple literal; use (a, b)`;
  - The same applies to function arguments: `f((1, 2))` is valid, and `f([1, 2])` is rejected when the parameter type is pair/tuple;
- Tuple destructuring patterns `(a, b, ...)` require the subject's static type to be `pair` / `tuple`, and the element count must match;
  `[a, b]` remains a loose sequence pattern and can match lists, pairs, and tuples;
- `pair` / `tuple` / `union` are static types: pairs/tuples are still frozen lists at runtime, but print as `(a, b)`; a single-element tuple prints as `(a,)` and an empty tuple as `()`; `union` / intersection annotations check members at runtime (any member for union, all members for intersection); generic arguments inside members and the inner type of refs remain static-only; unions containing `null` are normalized to nullable types, and `null` is accepted only by nullable types.
- `match (a, b)` uniformly treats the subject as a tuple/pair; tuple patterns `(x, y)` match only tuples, while sequence patterns `[x, y]` match any two-element sequence; to pass a single tuple argument use `f((a, b))`.
- Container builtins such as `std.list.append` / `std.dict.keys` / `std.set.from_list` retain type-variable templates when used as first-class values:

  ```text
  import std;
  let f = std.list.append;
  f([1], 2);        // list[int]
  f([1], "a");      // error
  ```

  This template behavior is limited to known container builtins; user-defined generic functions use separate inference and explicit argument rules, see "User-Defined Generics";
- `is` and pattern types do not accept function type signatures: `f is (int) -> int` reports an error.

`is` and pattern types accept ordinary types but not function type signatures. Generic arguments are only statically checked; runtime checks the outer shape (for `pair` / `tuple`, also the element count), and union / intersection check members individually:

```text
x is list              // allowed
x is list<int>         // allowed: at runtime only the outer list is checked
x is int | string      // allowed: check each member
x is A & B             // allowed: check each member
x is ref Point         // allowed: checks the ref handle
x is (int?)            // allowed: nullable type
x is (int) -> int      // error: function type signatures are not allowed in 'is'
```

`?` immediately following a type means nullable: `x is int?` is equivalent to `x is (int | null)`. When the token after `?` (ignoring whitespace and comments) can start an expression, it is parsed as a ternary expression: `x is T ? a : b`; otherwise it is parsed as a nullable suffix: `x is T?`. Use parentheses to force nullability: `x is (T?)`. `?` in a function return type is always a nullable suffix.

`x is ref T` narrows `x` to `ref T` when true, so ref receiver methods can be called directly.

`x is T` checks the target for strong refs: ordinary types (`int` / `list` / struct / structural proto / `Lockable`, etc.) unwrap one layer of ref; `Hashable`, `Iterable`, and `Callable` all check against the target (refs used as dict/set keys are also snapshotted by target value), `weak T` does not automatically upgrade, and `x is T` requires `std.ref.upgrade` first; `x is weak T` checks the weak handle itself.

The `for` initializer also supports type annotations:

```text
import std;
for (let i: int = 0; i < 3; i++) {
  std.console.write(i);
}
```

Destructuring declarations:

```text
let {a, b} = {"a": 1, "b": 2};
let {a: x} = {"a": 9};              // key "a" is bound to x
let {"a-b": z} = {"a-b": 7};        // non-identifier keys use strings
let [h, ...t] = [1, 2, 3];
let (a, b) = (1, 2);                // tuple pattern
let a, b = (1, 2);                  // same as above: parentheses may be omitted with at least two bare names
let x = 1, 2;                      // single target: x = (1, 2)
let (c, [d, e]) = (1, (2, 3));      // tuple outer layer + list inner layer
let {user: {name}} = {"user": {"name": "alice"}};

struct P { x: int; y: int; }
let P {x, y} = P { x: 1, y: 2 };

import aa;
let aa.bb.T { x } = aa.bb.T { x: 1 };
```

Rules:

- Both destructuring declarations and match patterns support multi-level package paths, such as `aa.bb.T { x }` and `aa.bb.E.A { n }`;

- The left side of `:` is a **literal key** and the right side is a binding name; when `:` is omitted, the binding name equals the key;
- Dict matching is open: only the listed keys are required to exist, and extra keys are ignored;
- `...rest` collects unlisted keys or remaining elements;
- A list without `...rest` requires an exact length match;
- `(a, b, ...)` is a tuple pattern: supports `()`, `(a,)`, and two or more elements; `...rest` is forbidden; the subject must be a pair/tuple with matching element count;
- `let a, b = ...` / `const a, b = ...` are parenthesized tuple pattern shorthand: at least two bare names, no type annotations, and no single-element or mixed patterns;
- When parentheses are omitted, the count on both sides of `=` must match: `let a, b = 1, 2;` is destructuring;
  a single target must be packed in parentheses: `let x = (1, 2);`; `let x = 1, 2;` reports an error;
  `let x = 1, y = 2;` is not a multi-variable declaration and likewise errors;
- `(a)` is a grouping expression, not a single-element tuple pattern; a single-element tuple pattern must be written `(a,)`;
- `[a, b]` is a loose sequence pattern and can still destructure pairs/tuples;
- Missing keys, length mismatches, and struct field mismatches are runtime errors;
- Bindings enter the current scope: `let` is writable, `const` is read-only;
- Default values, multi-variable declarations, and `as` whole-binding are not supported; destructuring assignment to existing variables supports only statement form `a, b = ...` (see 4.9), not `(a, b) = ...`;
- Unbound keys can be accessed via `...rest` or by retaining the original value beforehand.

### 5.2 Named Functions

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

- Parameters are comma-separated;
- Parameters may carry optional type constraints: `name: type`;
- Empty parameter lists are supported;
- Default parameters are supported: `name = expr` or `name: type = expr`;
- Default parameters must come after required parameters;
- Default values are evaluated at call time and may reference earlier parameters and `self` in methods, but not later parameters;
- Default values are re-evaluated on every call;
- The last parameter may be variadic;
- Function bodies use `{ list }`;
- A single expression can be written as `-> exp`, with an implicit `return`;
- Functions may have return type annotations: `func f(...): T { ... }` or `func f(...): T -> exp;`;
- Expression bodies of functions/lambdas uniformly use `->`; `=>` is used only for match/switch arms and FFI return types;
- Expression functions must be terminated with `;`;
- The function call depth limit is 1000.

Parameter type constraints are checked at runtime when called; scalars support implicit widening (`byte`→`char`→`int`→`float`, `byte`→`int`), while narrowing must use explicit conversion and range checks. Supported types:

```text
any int float number bool string char byte bytes
list dict deque heap set function builtin null userdata result error task generator socket listener websocket stream file pair tuple union
```

`std.traits.Callable` is a separate proto, not a built-in type name.

Example:

```text
import std;

func apply(fn: Callable, x: int) {
  return fn(x);
}

apply(std.math.sqrt, 16)
```

Default parameters:

```text
func greet(name: string, greeting: string = "hello") {
  return greeting + ", " + name;
}

func offset(a: int, b: int = a + 1) -> b;

greet("alice");          // "hello, alice"
greet("alice", "hi");    // "hi, alice"
offset(10);              // 11
```

Default values can reference earlier parameters:

```text
func span(start: int, end: int = start + 1, step: int = end - start) {
  return [start, end, step];
}

span(3)                  // [3, 4, 1]
```

Reading a later parameter in a default value reports an error:

```text
func bad(a = b + 1, b = 2) { ... }
bad()                    // parameter b is used before it is initialized
```

Default values in methods can reference `self`:

```text
struct Box { v: int; }
impl Box {
  func add(self, x: int = self.v + 1) -> self.v + x;
}

Box { v: 10 }.add()      // 21
```

`self` itself cannot have a default value, and proto method declarations cannot have default values either.

Expression functions also support type constraints:

```text
func typed_double(x: int) -> x * 2;
func fetch_value(x) -> fetch(x);
```

Return type annotations:

```text
func numbers(): list<int> {
  return [1, 2];
}

func numbers_fast(): list<int> -> [1, 2];

func maybe(): int? {
  return;
}
```

- `: type` is an optional static return type; at runtime no conversion or per-element check is performed;
- The checker checks every `return` expression; `return;` errors for non-nullable return types;
- Return types propagate to callers, for example after `let xs: list[int] = numbers();`, `xs[0] = "a";` reports an error;
- Expression-body functions treat `-> exp` as an implicit `return exp` for checking;
- Methods also support return type annotations;
- Anonymous functions also support return type annotations, for example `func(x: int): int -> x * 2`; short lambdas do not, so use `func` when needed;
- When there is no return type annotation, the checker joins the types of all `return` expressions in the function body as the function result (different branches yield a union or numeric promotion, such as `int | string`, `number`);
- The inferred result is only used for static checking; runtime still works from the actual return value; `return;` does not participate in inference;
- When a recursive function calls itself inside its own body, its result type is still `any` until inference is complete.

```text
func numbers(): list<int> {
  return [1, "a"];   // error: expected int, got string
}

func bad(): int {
  return;            // error: expected int, got null
}
```

Inline struct methods and `impl` methods also support expression bodies:

```text
struct Box {
  v: int;
  func twice(self) -> self.v * 2;
}
impl Box { func half(self) -> self.v / 2; }
```

Type mismatches report runtime errors, for example:

```text
function add argument 1 (a) expects int, got string
```

Variadic parameters:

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

Rules:

- `...rest` can only be the last parameter;
- At most one variadic parameter;
- `rest` is a `list` inside the function;
- With no extra arguments it is `[]`;
- The type annotation applies to every extra argument;
- Too few fixed arguments report an error;
- In methods `self` is still the first fixed parameter, for example `func std.math.log(self, ...items)`;
- Proto methods do not currently support variadic parameters.

Call-site expansion:

```text
let xs = [1, 2, 3];

sum(...xs)       // 6
sum(0, ...xs)    // 6
```

- `...expr` can appear only in call argument lists;
- `expr` must be a `list`;
- Expanded items can be mixed with ordinary arguments.

Anonymous functions:

```text
let add = func(a, b) { return a + b; };
```

Anonymous function parameters also support type constraints, default values, and variadic parameters. Default value rules are the same as for named functions, for example `let inc = func(x = 0) -> x + 1;`.

#### 5.2.1 Named Function Decorators

Named functions support `@expr` decorators:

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

Rules:

- `@expr` is placed before a named `func` declaration, and multiple decorators may be written consecutively;
- Ordinary functions, generator functions, and `export func` are supported;
- `@` is written at the very front of the declaration, for example `@dec export func f`, not
  `export @dec func f`;
- Multiple decorators are applied bottom-up: `@a @b func f` is equivalent to `a(b(f))`;
- Decorator expressions are evaluated before the function binding exists, so they are not shadowed by a function of the same name; application happens after the function is created;
- Decorators are ordinary higher-order functions and need no dedicated definition syntax;
- Decorators receive an unbound function; for generator functions, a decorator may return an ordinary function or a generator function, and the final result must be callable;
- A decorator is applied once when the declaration executes, not repeatedly on each function call;
- The function name is ultimately bound to the decorated value, and recursive calls go through the decorator;
- Decorator expressions support names, member access, calls, indexing, and parenthesized expressions; for arbitrary expressions use parentheses, for example `@(make_decorator(x))`;
- If the decorator result is not callable, `expects callable` is reported when the declaration executes.

Parameterized decorators:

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

Current limitations:

- Anonymous functions and `let f = func(...)` are still wrapped manually: `f = dec(f)`;
- Decorators on `struct` / `enum` / `proto` declarations are not supported;
- `@` cannot be written before `let` / `const` declarations;
- For method decorators see 5.3.1.

### 5.3 Structs, impl, and proto

Structs:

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

// impl is supplementary: adds more methods to the same type
impl Point {
  func sum(self) { return self.x + self.y; }
}
```

Construction and access:

```text
let p = Point { x: 3, y: 4 };

p.x
p.x = 5;
p.length()
p.sum()
```

copy-with and field declaration forms:

```text
struct Config {
  host: string = "localhost"; // explicit default value; write constraint is string
  port: int;                  // implicitly uses the int default value 0; write constraint is int
  note = "none";              // type omitted: constraint is any, default value is "none"
  extra;                      // type omitted and no default expression: constraint is any, default is null
}

let a = Config {};
let b = Config { port: 8080 };
let c = Config { ...a, port: 9090 };
let d = Point { ...p, x: 9 };
```

Rules:

- Field declarations support four forms: `name: T = expr;`, `name: T;`, `name = expr;`, `name;`;
- Type annotations are write constraints; the field's actual runtime type is determined by the default value/written value; omitting the type is equivalent to an `any` constraint;
- `name: T;` uses the default value of `T`; for types without a default value (such as `tensor`, `Array`, `Callable`, `ref T`), if not explicitly written and with no `= expr`, construction reports `field <name> of <Type> is required`;
- Unknown fields, duplicate fields, and field type/write constraint mismatches all report errors;
- Field order does not affect construction;
- copy-with is supported: `Point { ...p, x: 9 }`; `...` must appear first, and subsequent explicit fields override the original fields;
- Default values are evaluated in the defining package's scope, re-evaluated on every construction, and mutable defaults (list/dict/struct, etc.) are independent on each construction; they cannot reference `self` or other fields;
- Default values of generic fields are determined after instantiation: for example `Box[int] {}` can use the `int` default value of `value: T`, while `Box[tensor] {}` reports the field as required;
- `std.struct.decode` does not fill default values by default, and missing fields report errors; when passed `{"defaults": true}`, it evaluates default values for omittable fields, while fields without a natural default still report errors;
- `struct` can declare methods directly or declare only fields; inline methods use the same `func` syntax as `impl Type`
  methods;
- `impl Type` remains as a supplementary mechanism for adding more methods to the same type;
- Inline methods and `impl Type` methods share the same method namespace; the same name cannot be defined twice
  (whether inline / inline, inline / impl, or impl / impl), and duplicates report
  `method repeated <name>`; `impl Type` cannot override an existing inline method;
- The first parameter of a method must be an explicit `self`;
- The type of `self` is implicitly the current struct;
- Method parameters support default values, but `self` cannot have a default value; default values can reference `self` and earlier parameters;
- Methods are called through instances: `p.length()`, without passing `self`;
- Method values can be extracted: `let f = p.length; f()`;
- A method value binds the struct snapshot at extraction time; later modifications to the original struct do not affect it;
- Methods can modify `self`'s fields and indices, but they modify a copy of the receiver, so the caller's original value is unchanged; return a new struct when modifications need to be retained;
- Structs use copy-on-write value semantics;
- Fields and methods are public by default; members whose names start with `_` are "package-private" and can be accessed directly by functions and methods in the defining package, while direct access from other packages reports `private member`; `_` does not change the behavior of struct literals, `std.meta`, serialization, or `std.ref.snapshot()`;
- Field types must be declared types; self-reference is supported, for example `struct Node { value: int; next: Node?; }`;
  ordinary-value mutually recursive fields between two `struct`s are not supported, and `ref T?` / `weak T?` must be used (see 5.3.3);
- Ordinary values cannot create cycles: `a.next = b; b.next = a;` reports `recursive value would create a cycle`; shared substructures (DAGs) are allowed; strong reference cycles using `ref` fields are collected by the GC, see 5.3.3;
- Fields can hold `Callable` / `function` values and be used as ordinary callbacks; they do not automatically bind `self`;
- Inheritance, static methods, and dynamically added methods are not supported; the `op_*` methods corresponding to the `Add` / `Sub` / `Mul` /
  `Div` / `Mod` / `Pow` / `BitAnd` / `BitOr` / `BitXor` / `Shl` / `Shr` / `Ushr` /
  `Neg` / `Equatable` / `Comparable` protos defined in `std.ops` can
  be used for user-type operator overloading: when the left operand is a statically known struct/enum and a matching method is defined,
  `a + b` is rewritten to `a.op_add(b)` during type checking, `-a` to `a.op_neg()`,
  `a == b` / `a != b` use `op_eq`, and `< <= > >=` use the sign of `op_cmp`; built-in types
  still take the original fast path, and generic type variables still use explicit method calls. The only exception is constructors, see
  5.3.4; for generic `struct` / `enum` / `proto` / functions see "User-Defined Generics";
- For built-in container type parameters see the variable type annotation section.

#### 5.3.1 Method Decorators

Both inline struct methods and `impl` methods support `@expr` decorators:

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

Rules:

- `@expr` is placed before a method declaration inside `struct` or an `impl` method, and multiple decorators may be written consecutively;
- Supports inline struct methods and methods in `impl Type`; proto default methods also go through the same
  method signature checks;
- Multiple decorators are applied bottom-up: `@a @b func m` is equivalent to `a(b(m))`;
- Decorators are applied once when the `struct` / `impl` declaration executes, not repeatedly on each method call;
- Decorators are simply ordinary higher-order functions; no new `decorator` keyword is added;
- Decorator expressions support names, member access, calls, and indexing; for arbitrary expressions use parentheses, for example `@(make_decorator(x))`;
- A decorator must return a callable; otherwise `expects callable` is reported when the method is installed;
- Method decorators receive an unbound function where `self` is the first parameter; forwarding with `...args` is recommended;
- Decorators can modify arguments, including `args[0]` (`self`), before calling the original method;
- Call sites are unchanged: `p.area()`, `let f = p.area; f()`, and proto default methods go through the same method lookup;
- The method signatures seen by `std.meta.methods` / `std.meta.protocols` are unchanged;
- Generator methods also support decorators: the generated wrapper is an ordinary function that directly returns the
  generator produced by the decorator chain; laziness is determined by the decorator, consistent with generator decorators on free functions.
  `next` / `for` still drive it according to the generator protocol, and iteration, sent values, and `close` / `defer`
  semantics are preserved.

Generator method decorator example:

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

A decorator can also return a generator function to filter or rate-limit between yields; in this case only the decorator's
own per-element logic has extra overhead, and no extra wrapper layer is generated for each element.

Default values of method decorators are resolved by the generated wrapper, so the decorator sees arguments with default values already filled in; default values can still reference `self` and earlier parameters and are re-evaluated on each call.

Current limitations:

- For free function decorators see 5.2.1;
- Decorators on `struct` / `enum` / `proto` declarations are not supported;
- Decorated methods cannot use destructuring parameters;
- Decorated methods can call suspending APIs; the wrapper suspends along with them on the current fiber;
- Decorators cannot change the method name or declared signature.

Parameterized decorators are ordinary functions returning a decorator:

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

#### 5.3.2 Suspending Methods

Methods can call suspending APIs:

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

Rules:

- Method calls return ordinary values; waiting on a task inside the method suspends the current fiber;
- Method values `let f = c.get; f("/api")` also suspend;
- Methods can use `defer`, default parameters, and variadic parameters internally;
- Default values are evaluated before the method body executes;
- `self` is a copy of the receiver; shared handles such as userdata in fields are shared normally, and ordinary field modifications are not written back to the caller automatically;
- The same applies to enum methods and proto default methods; all method semantics are consistent;
- When an explicit task handle is needed, use `launch c.get("/api")`, then `task.wait()`;
- Generator methods can suspend before `yield`; their type is still `generator[T]`.

Struct types can be used in type annotations:

```text
import std;
let p: Point = Point { x: 1, y: 2 };

func show(p: Point) {
  std.console.write(p.x);
}
```

Cross-package types:

```text
// package aa
export struct P { x: int; }

// main
import aa;
let p: aa.P = aa.make();

import aa as lib;
let q: lib.P = lib.make();
```

Multi-level package paths can likewise be used in type positions, construction, and literals:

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

- Types are visible only within their declaring package by default; only after `export struct` / `export enum` can they be referenced through package paths;
- `export proto` has been removed; proto names are resolved by package, and `export` is not used to establish implementation relationships;
- Qualified type names use `.`, supporting multi-level paths such as `aa.bb.T` / `std.linalg.Vector`;
- Multi-level paths are also used in struct literals, enum variants, `Type.new(...)`, `is`, and `as`;
- Unexported types cannot be referenced as `aa.Hidden`, but their values can still be passed around and have methods called normally;
- Types from other packages satisfy a proto as long as method signatures match; no implementation relationship declaration is needed.

Protos define interfaces:

```text
proto Drawable {
  func draw(self);
}
```

Types can provide matching methods directly inside `struct`, and `impl Type` can also add matching methods:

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

Interface usage:

```text
func render(x: Drawable) {
  x.draw();
}

render(Point { x: 1, y: 2 });
```

Rules:

- A proto may contain method signatures and default method bodies, but no fields or proto inheritance;
- Conformance is structural: method names, parameter counts, parameter types, `self` receiver, and return types must all match; `impl Proto for Type` is not required;
- Signatures without a default body must be matched by an inline method or `impl Type` method, otherwise the proto is not
  satisfied;
- Inline methods and same-named methods in `impl Type` both override proto default methods; if multiple protos
  provide same-named default methods and the type has no implementation of its own, a conflict is reported; implement it directly in `struct`,
  or explicitly in `impl Type`;
- Proto method declarations do not support default values or variadic parameters; inline methods and `impl Type` methods may
  provide additional default values;
- Method names on enums cannot collide with any variant field name;
- Protos may declare type parameters and default method bodies; proto inheritance, associated types, and static methods are not supported; `trait`, `impl Proto for Type`, `export proto`, and `with` protocol shorthand have all been removed;
- Struct, enum, and proto names share a type namespace and cannot have duplicate names in the same package;
- Type names are registered per package, with one package per source file; different packages may define structs or protos with the same name;
- Method calls on unannotated types are resolved by runtime capability; proto annotations and `is Proto` are structural contracts; struct values returned across packages can still be used through fields and methods.

#### 5.3.3 `ref` / `weak` and Optional Chaining

For the complete behavior table see [docs/ref-semantics.md](docs/ref-semantics.md).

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

Rules:

- `ref T` is a typed, GC-managed safe handle; address arithmetic, manual release, and raw pointers are not supported; `T` can be a generic instantiation, such as `ref Box[int]`, `weak Box[int]?`; generic arguments are only statically checked, and runtime still only validates the outer type;
- `weak(x)` constructs a `weak T` from a `ref T` or `weak T` (`weak` is an ordinary identifier in expressions,
  and a same-named value binding takes precedence; `weak(1)` reports a type error); `?` applies to the whole `ref T` / `weak T`: `ref T?` is equivalent to `(ref T)?`, meaning a **nullable ref** (defaults to `null`), not a "ref to a nullable value"; the latter is written `ref union[T, null]`, where the ref handle itself is non-null and the target value may be `null`; `ref (T?)` syntax is not currently supported;
- `T { ... }` is still an ordinary value; only `ref T { ... }` creates a reference object;
- When the target type is `ref T`, a value can be implicitly wrapped as a reference (copies field contents; later modifications to the original value do not affect it); the reverse `ref T` → `T` automatically unwraps to a target snapshot when the target is an explicit concrete type, an unannotated `let x = r` keeps `ref T`, and union (stays ref when there is an explicit ref member; otherwise unwraps, and unwraps when there is a unique most-specific concrete member) / protocol / `any` targets keep the ref; to explicitly obtain a snapshot write `r.*` / `std.ref.get(r)`;
- `value as ref T` is a static assertion requiring `value` to already be a `ref T`; it does not wrap values; use `ref(value)` to wrap;
- `ref(expr)` accepts any non-ref/weak/null value; `ref(ref_value)` and `ref(null)` report type errors;
  when `ref` points to a container, field/index reads and writes act directly on the target, and methods dispatch to the target through the ref: read-only methods
  (`length` / `contains` / `get` / `keys`, etc.) return values; methods returning containers
  (`append` / `reverse` / `delete`, etc.) write the result back to the ref target; `pop`
  returns an envelope and is not currently supported; `ref.*` / `std.ref.get`
  returns a snapshot, and `std.ref.set` replaces the target; container elements are not automatically wrapped,
  so elements of `list[ref T]` need to be written as `ref(T { ... })`;
- Copying a `ref` copies only the handle: `let c = a` points to the same object as the original value; `a = b` only rebinds
  `a`; to replace the entire target contents use `a.* = T { ... }` or `std.ref.set(a, T { ... })`;
- When calling a method through a `ref`, `self` is a handle, so modifications inside the method persist; ordinary value receivers still use
  copy semantics;
- Method receivers are read-only `self` by default; `&self` denotes an inout receiver that can modify members and writes back to the receiver on normal return;
- Write-back currently supports variables / parameters / global names, and statically known fields and indices (such as `obj.field`, `list[T][i]`, `dict[K, V][k]`); non-place receivers report `&self method X requires a writable variable, field or index`, with hints for `ref(value)` or `std.inplace`;
- Write-back happens only on normal return; errors or control-flow exit do not write back; nested `&self` calls write back layer by layer;
- After an `&self` method returns, modifications to a `self` captured in a closure, a `self` stored into a container, or a copy obtained via `ref(self)` are not written back to the caller; use `ref` explicitly when sharing is needed;
- Read-only checking is a collection of rules: direct assignment to `self` / members and calling `&self` methods on `self` are rejected; no alias or lifetime analysis is performed;
- Ordinary values cannot extract `&self` methods as method values; `ref T` receivers can, and the extracted method value captures the ref handle, modifying the target persistently when called;
- The `self` of proto methods is still untyped; `&self` methods can implement proto methods;
- The `impl ref T` form is not supported; declare `&self` on the method when an inout receiver is needed;
- The write-back target of `&self` is a writable place: a variable, parameter, global name, field, index, or ref target; non-place receivers report `&self method X requires a writable variable, field or index`, with hints for `ref(value)` or `std.inplace`;
- `weak T` exposes only `upgrade()`: fields cannot be read directly, nor can the target's methods be called;
  first `upgrade()` to obtain `ref T?`, then access fields or methods through the ref;
- When an `&self` method suspends in a fiber, the receiver location may be modified by other fibers; after resuming and returning normally, the final value is written back;
- `self = ...` is forbidden; to modify, assign to members, or return a new value; to replace a ref target use `self.* = v` or `std.ref.set(self, v)`;
- Proto methods may declare `&self`; a proto declaring inout requires implementations to also be `&self`; a proto with untyped self still accepts ordinary or `&self` implementations;
- Decorated methods can use `&self`: the wrapper inherits the receiver mode, and the final self of the hidden body is written back by the outer layer; when the body is called multiple times, the last one wins; deferred calls are not supported;
- `&self` methods cannot be generators;
- `weak T` does not keep the target alive and stores `{id, generation}`; after the target is collected, the generation becomes invalid;
  weak references are read-only, and writing requires `std.ref.upgrade` to obtain a `ref T` first;
  weak handles provide an `upgrade()` method: `w.upgrade()` (`weak T`) or `w?.upgrade()`
  (`weak T?`, returns `null` when the handle is null), returning `ref T?`, which is `null` when the target has been collected;
  `weak T` cannot read fields directly (`w.field` errors); only `upgrade()` or methods on the target may be called;
  initializing `weak T` or `weak T?` accepts
  `ref T` / `weak T` / `null` directly, converted to a weak reference at runtime; a bare struct value cannot be assigned to `weak T`;
- `?.` is universal optional field access: `a?.b` returns `null` when `a` is `null`, otherwise reads the field;
  further member accesses can be chained. A call immediately following a `?.` member short-circuits as well:
  `a?.b(args)` returns `null` directly when `a` is `null`, without evaluating arguments or calling;
- There is no `?()` / `?[i]` syntax: nullable functions and nullable lists should first be narrowed with `as`,
  then called or indexed;
- When two different types reference each other, use `ref T?` / `weak T?`; ordinary value fields do not support forward mutual recursion;
- Strong reference cycles are left to the GC for collection; ordinary `struct` / `list` / `dict` value cycles still report
  `recursive value would create a cycle`;
- The ref heap is thread-local; `ref` / `weak` (including those nested in containers, struct fields, or enum fields)
  cannot be sent across threads; an explicit `std.ref.snapshot(r)` is required to obtain a value-semantics snapshot, or use
  an owner-thread message protocol.

#### 5.3.4 Constructors

In `impl Type` or inline methods, a function **without `self` and named `new`** is a constructor:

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
let q = Point(5.0, 6.0);   // equivalent to Point.new(5.0, 6.0)
```

Rules:

- It can only be named `new`; other methods without `self` still report `method requires self`;
- The return type is implicitly fixed to `Type`, and a return type annotation **cannot** be written (`func new(...): Point` reports `constructor return type is implicit`);
- It can only be called through the type name: `Point.new(...)`, or the constructor sugar `Point(...)`; `p.new(...)`
  reports that the method does not exist;
- `Type(args...)` is rewritten to `Type.new(args...)` when `Type` is not a visible value and is a struct with a constructor;
  a same-named value binding takes precedence (`let Point = ...` makes `Point(...)` call that value);
  applies only to structs; enums still use variant literals; types without a constructor report
  `type X has no constructor`; generic arguments follow normal inference for `new`;
- Qualified names work likewise: `pkg.Type(args...)` / `std.pkg.Type(args...)` are equivalent to `pkg.Type.new(args...)` when the corresponding module is
  imported (consistent with struct literals);
- Using a type name as an ordinary value (such as `let f = Point;`) reports
  `type Point is not a value; use Point.new(...) or Point { ... }`;
- Cannot be used for `enum`, and cannot carry decorators;
- Constructors return ordinary struct values (value semantics); when the target type is `ref T`, they can be implicitly wrapped as references;
  reverse reads require explicit `ref.*` / `std.ref.get`, see 5.3.3.

### 5.4 Enums

```text
enum Event {
  UserMsg { text: string; };
  ToolResult { ok: bool; data: any; };
  Timeout;
}
```

Construction:

```text
let a = Event.UserMsg { text: "hi" };
let b = Event.Timeout;
```

Rules:

- Variant fields support the same four declaration forms as structs (`name: T = expr;`, `name: T;`, `name = expr;`, `name;`); fields with defaultable values may be omitted, while types without a natural default still need to be provided explicitly;
- Unknown fields, duplicate fields, and field type/write constraint mismatches all report errors;
- Payload-free variants are written directly as `Event.Timeout`;
- When all omittable fields have default values, `Event.Variant {}` is allowed; an enum type's default value takes the first declared variant and initializes it recursively;
- Default values are evaluated in the defining package's scope, re-evaluated on every construction, and mutable defaults are independent each time; they cannot reference `self` or other fields;
- copy-with currently supports only structs, not enums;
- Payload fields are read-only: `a.text` can be read, while `a.text = ...` reports an error;
- Field access is validated against the current variant: `Event.Timeout.text` reports an error;
- Enum bodies do not declare methods; methods can only be written in `impl Event`; `self` inside methods is read-only, and state changes return a new enum;
- Enum methods likewise satisfy protos structurally: it is sufficient for method signatures in `impl Event` to match; `Event` can also be used in `is` and type annotations;
- Method names cannot collide with any variant field name;
- `std.type.kind_of(e)` → `"enum"`, `std.type.name(e)` → `"Event"`, `std.type.package_name(e)` → package name;
- Type annotation: `let e: Event = Event.UserMsg { text: "hi" };`;
- Equality compares by `def + variant + payload`.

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

`match` variant patterns:

```text
match (e) {
  case Event.UserMsg { text } => text;
  case Event.ToolResult { ok: true, data: d } => d;
  case Event.Timeout => "timeout";
  default => "other";
}
```

Multi-level package paths can appear directly in patterns:

```text
import aa;

match (value) {
  case aa.bb.T { x } => x;
  case aa.bb.E.A { n } => n;
  case aa.bb.E.B => 0;
}
```

- The same variant may appear in multiple arms, distinguished by field patterns or guards;
- Unlisted payload fields are ignored, while misspelled field names report errors;
- `case Event.Timeout` matches only that variant;
- `case Event.ToolResult { ... }` matches any payload of that variant.

JSON:

```text
import std;
std.json.stringify(Event.UserMsg { text: "hi" })
// {"$enum":"Event.UserMsg","payload":{"text":"hi"}}

std.json.stringify(Event.Timeout)
// {"$enum":"Event.Timeout","payload":{}}
```

Not currently supported: mutually recursive enums (self-referential enums are supported), automatic JSON decoding of enums. An enum can be used as a dict/set key: it is automatically hashed when payload fields are recursively hashable, or `std.dict_key.DictHashable` can be implemented for a custom hash.

### 5.5 Generators

Generators use `yield` to produce multiple values and are driven by `std.generator.*`.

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

Rules:

- When `yield` appears in a function body, the function automatically becomes a generator;
- The function body starts executing only on the first `std.generator.next`;
- `std.generator.next(g[, value])` returns `{done: bool, value: ...}`; the sent value of the first `next` is ignored;
- `yield;` is equivalent to `yield null;`;
- When resumed, `yield` returns the value sent by `next(value)`;
- The value of `return` becomes the `value` of `{done: true, value: ...}` at completion;
- Can directly iterate with `for (let x in generator)`;
- `std.generator.close(g)` closes the generator and runs `defer`;
- If a suspended generator is discarded directly while `defer` is still pending, a warning is printed but cleanup is not run;
- Breaking early out of `for (let x in g())` discards the temporary generator and triggers a warning; when cleanup is needed, bind it to a variable first and `defer std.generator.close(g)`;
- Calling `close` on a generator that has not started does not execute the function body;
- Calling `close` on a finished generator returns `false`;
- A `fail` thrown by `defer` during `close` is propagated to the caller and can be caught by `on error` / `std.result.capture`;
- A running generator cannot close itself;
- `std.generator.throw` is not provided; errors inside generators use `fail`, and callers use `on error` / `std.result.capture`;
- Generators rely on stackful coroutines provided by Boost.Context.

Generators can be iterated directly:

```text
import std;
for (let x in numbers()) {
  std.console.write(x);
}
```

Sending values to a generator:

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

Closing a generator:

```text
import std;
func worker() {
  defer std.console.write("cleanup");
  yield 1;
  std.console.write("not reached after close");
}

let g = worker();
std.generator.next(g)
std.generator.close(g)      // cleanup, returns true
std.generator.done(g)       // true
std.generator.next(g)       // {done: true, value: null}
```

Error propagation:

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

There is no `std.generator.throw`. To inject an error from outside, send an `error` value with `next(g, error)`, and explicitly `fail` it inside the generator:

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

Errors inside a generator use `fail`, and callers recover with `on error` or `std.result.capture`.

## 6. Macros

This chapter defines macro declarations, expansion rules, and built-in macros; a macro invocation itself is an expression form.

The first batch of macros is built-in AST syntax sugar, with invocation forms:

```text
name!(expr, ...)
name! { statements }
name!(expr, ...) { statements }
```

`!` immediately follows the macro name; within parentheses only expression arguments are allowed, and `{}` may contain at most one trailing block.
A macro name is not a first-class value; it cannot be assigned or passed to a function. After expansion a macro invocation is an ordinary expression, usable in expression positions such as assignments. User-defined `macro` declarations are supported: within the same file a declaration must precede use; across packages use `export macro` / `import {name!} from pkg;`. See the "Macros" chapter of this document for the rules.

User macros can be declared as prefix or postfix invocations:

```text
macro name(params) { ... }
export macro name(params) { ... }

postfix macro name(params) { ... }
export postfix macro name(params) { ... }

name!(args) { ... }              // prefix invocation
expr name!(args) { ... }         // postfix invocation; expr is the implicit receiver
```

Postfix macros bind at `PRIMARY` precedence and can be chained: `expr a!() b!()`. The receiver of a postfix invocation is referenced in the template as `#recv`; it is an `expr` fragment, does not participate in `#1` / `#2` numbering, and the explicit parameter name `recv` is reserved. A prefix macro cannot be written as a postfix invocation, and a postfix macro cannot omit its receiver; both cases report an error at expansion time. Among built-in macros only `catch!` is a postfix macro.

User macro definition templates reference fragments with `#name`; the trailing block at the call site is referenced positionally with `#N`.
`#N` starts at 1 and counts only arguments inside parentheses; there is no 1–9 limit. The trailing block itself does not take a number.
The postfix receiver `#recv` also does not take a number.
It is legal only inside the trailing block of a user macro and is not an ordinary name binding, so it does not shadow variables of the same name.
Each expanded value of `expr...` occupies one position; inside a nested macro's block, `#N` binds to the nearest macro invocation.
An `ident` fragment can concatenate identifiers with `#n ## suffix` or `#n ## #m`, and the result is treated as a call-site name;
member names can also use fragments: `#a.#b` expands to `a.b` (`#b` must be an `ident` fragment);
type paths are resolved segment by segment: in `let x: #p.#T = ...;` every segment must be an `ident` fragment;
`#(n)` converts an `ident` fragment to an ordinary string. `ident[a, b]` declares a call-site whitelist for an identifier fragment,
checked during argument binding; constrained fragments can still be concatenated and stringified. `expr[lvalue]`, `expr[const]`,
and `expr[literal]` require the argument to be an lvalue, a constant expression, or a literal, respectively; each item in `type[...]` is an ordinary
type expression, and a type argument must match at least one of them (commas mean any one): `type[int, float]`,
`type[int | string]`, `type[A & B]`, and `type[list]` all work. All of these constraints are checked before macro expansion.

`#t#?` adds a nullable suffix to a type fragment: `t` must be bound to a `type` fragment, and it expands to `t?`;
binding to another fragment reports an error. A bare `?` in a template is always parsed as the ternary operator, so
`#c ? #a : #b` needs no special handling; nullable types are uniformly written `#t#?`.

`#each(name, fragment) { ... }` repeats a block in a template: `fragment` must be an `expr...`
parameter, the block body is expanded once per element, and `#name` references the current element inside the block. Loop variables can be nested; an inner variable with the same name shadows the outer one and also shadows a macro fragment of the same name. The expansion result is a sequence of statements or arguments, so it can only be used in a statement list
or argument list; as an expression statement it requires a terminating `;` just like an ordinary expression. When `#each` is immediately followed by `(`,
it is the repetition form and can no longer be treated as an ordinary placeholder call.

`#join(values, separator)` joins expanded items with a separator in a template; the separator must be a character or string literal determinable at macro time
(including literals passed in through `expr` / `ident` fragments). Legality is determined by ordinary syntax and type checking at the position where the expansion lands:
- When `values` is an `expr...` parameter name (or `#name...`), it expands to all items of that fragment;
- When it is a list literal `[a, b]` (including a list literal bound to an `expr` parameter), it statically expands to each element;
- In an argument list it is an ordinary runtime expression (for example the list variable `args`); it expands to the call-site `...args` runtime spread;
  in other positions, an ordinary expression is treated as a single item;
- When `separator` is `,`, it joins multiple items in argument lists and list/tuple literals; when it is `;`, it joins multiple statements in statement lists;
- When `separator` is a binary operator (such as `+`, `-`, `*`, `/`, `%`, `**`, `&&`, `||`, `|>`, comparison or assignment operators),
  it folds the items into an expression, e.g. `#join([1, 2, 3], '+')` expands to `1 + 2 + 3`; `**` and assignment are right-associative, comparisons are non-associative;
- Single-item expansion inserts no separator; an empty list expands to an empty sequence (an error if the position must produce an expression). `#join` is still only template syntax and
  cannot be evaluated as an ordinary expression outside a template.

The first batch of macros:

```text
import std;
std.assert.that!(condition[, message])
std.assert.schema!(value, spec)

std.log.log!(level, message[, fields])
std.log.log_to!(logger, level, message[, fields])

capture! { statements }

try! { statements } catch!(e) { statements }
```

The log macros' `level` is an `ident[trace, debug, info, warn, error]` fragment: write a bare identifier and the whitelist is checked during
argument binding; user macros can use the same `ident[a, b]` notation. The macro first checks
`enabled(level)`; when the level is disabled, `message` / `fields` are not evaluated.
`capture! { ... }` expands to `std.result.capture(func() { ... })`, the result-valued
capture path. `try! { ... } catch!(e) { ... }` is the default macro alias plus built-in postfix expansion: `try!` provides
the protected block expression, and `catch!` expands to `(#recv) on error(e) { ... }`. `try!` does not wrap errors
in a `result`; the success value is directly the value of the block expression. Both also have canonical paths
`std.error.try!` / `std.error.catch!`, which can be written explicitly.

Macros expand to ordinary AST before typechecking and provide no type introspection, compile-time execution, recursive expansion, or dedicated
opcode. User macros also have a restricted `type` fragment that places call-site types into type positions; type arguments are resolved directly by the fragment category declared for the parameter, and both simple type names and compound types (such as `list[int]`, `(int) -> int`) are written directly; `type[...]`
can restrict arguments with type expressions during argument binding (`type[list]`, `type[A & B]`,
`type[int | string]`; commas mean any one);
see the "Macros" chapter of this document for detailed rules.

Invocation shorthands `name!` (zero arguments) and `name! x` (a single `NAME` argument) are implemented; lists, dictionaries,
expressions, nested macros, and member chains still require parentheses. Control-flow macros `fail!` / `recover!` / `pass!` and task macros
`wait!` (canonical path `std.task.wait!`, expanding to `#expr.wait()`) are implemented; see the "Macros" chapter of this document.

The reserved default macro bindings are `capture!` / `fail!` / `recover!` / `pass!` / `wait!` /
`try!` / `catch!` / `assert!` / `assert_schema!` / `lock!` / `lock_as!`;
they are parse-time convenience aliases whose canonical paths are `std.result.capture!`,
`std.error.*!`, `std.task.wait!`, `std.assert.that!`, `std.assert.schema!`,
`std.sync.lock!`, `std.sync.lock_as!`. `iter!` has been removed; iterate with `x.iter()` or
`std.iter.*`; log macros have no bare-name aliases and must be written `std.log.*!`. Canonical paths can always be called explicitly,
including postfix forms such as `expr std.error.catch!(e) { ... }`; user macros shadow only bare names.
User macros can be exported with `export macro name(params) { ... }` or
`export postfix macro name(params) { ... }`, then imported across packages with
`import {name! [as alias]} from pkg;`; macro imports bind at parse time and only read the exported
template without executing package code, and they do not conflict with value/type selectors.

## 7. Statements and Control Flow

### 7.1 Expression Statements

Whether a terminating semicolon is mandatory depends on **whether a script file is specified**, not on whether a `> ` prompt is displayed:

```text
1 + 2;   // ski script.ski
1 + 2    // piped input or REPL (no script file)
```

- Running a script file (`ski script.ski`) is non-interactive; top-level ordinary expressions must end with `;`.
- Without a script file, input is treated as interactive top level, including unprompted piped input and the prompt REPL of `ski -i`: ordinary expressions, assignments, and increments may omit the trailing semicolon; `let` / `const` (including destructuring), `import` / `include`, `defer`, and `return` / `break` / `continue` / `goto` must have semicolons; block statements such as `if` / `while` / `for` / `switch` / `func` / `struct` / `enum` / `proto` / `macro` do not require them.
- The block expression statement `do { ... }` and the expression statement `expr on error(e) { ... }` must end with `;` in script files; at interactive top level they may omit it by ordinary expression rules.
- A macro invocation with a trailing block used as a statement may omit the trailing semicolon in both scripts and interactive top level: after `}`, the lexer peeks; if the next token cannot continue the expression (a newline is such a case), it automatically inserts a separator. Thus interactive mode evaluates on Enter without blocking to wait for the next line.

Expression statements inside code blocks require semicolons:

```text
import std;
{
  1 + 2;
  std.console.write("ok");
}
```

No semicolon is needed at the end of an `if` / `while` / `for` / `func` / `package` block.

### 7.2 Conditionals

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

Conditions may be wrapped in parentheses or omit them (Go style):

```text
if x { ... }
if x { ... } else { ... }
```

The parenthesized body of `if` / `while` / `for` / `do` can be a code block or a single statement; a single expression statement requires a semicolon. When condition parentheses are omitted, the body of `if` / `while` / `for` must use `{ ... }`; `do` may still take a single statement, e.g. `do i = i + 1; while i < 2;`.

If the condition itself begins with `(`, it is parsed as the parenthesized form; to wrap the whole condition in parentheses write `if (x + y) { ... }`. Compound literals such as dicts, structs, functions, or `match` in a condition must be wrapped in parentheses:

```text
if (d == {"a": 1}) { ... }
if ((Point { x: 1 }) is Point) { ... }
```

Ski advocates a compact K&R style: `{` stays on the header line, `}` shares a line with a following `else` / `while`, and the final `}` is on its own line; `ski fmt` outputs this style uniformly. The only hard requirement is that control headers with omitted parentheses be strictly compact: `{` after `if cond` / `else if cond` / `while cond` / `for x in xs` must not be on a new line. Inside `{}` line breaks are free; line breaks inside expressions and literals are still ignored.

`ski fmt --max-width N` (default `100`, `0` disables it) controls automatic line wrapping. When a line exceeds the width, wraps occur only after separators in `()` parameter/argument lists, `[]` lists/type arguments, `{}` dict literals, and `do {}` blocks: arguments go one per line separated by commas, `do {}` goes one statement per line separated by semicolons, and closing symbols and trailing `;` stay on the line of the last item. Lines with a trailing `//` comment do not participate in automatic wrapping, and comment positions stay unchanged. Wrapping only inserts line breaks and indentation; it does not add or remove tokens.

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

`do ... while` executes its body at least once. A `}` directly followed by `while` is parsed as a loop; a standalone value block needs `;` after `}`, and a following `while` is a separate statement. Placing the loop's `while` directly after `}` is recommended; `ski fmt` outputs the compact form `} while (...);`. The terminating semicolon of the parenthesized form may be omitted or kept (it is treated as an empty statement); the form with omitted condition parentheses must end with `;`.

### 7.4 for

```text
import std;
for (let i = 0; i < 10; i = i + 1) {
  std.console.write(i);
}

for (;;) {
  break;
}

// Header parentheses omitted
for let i = 0; i < 10; i = i + 1 {
  std.console.write(i);
}
```

- All three parts may be empty;
- The initializer part supports empty, an expression, or a `let` declaration;
- The condition and step parts support empty or an expression;
- When header parentheses are omitted, the body must be `{ ... }`;
- Without parentheses, `for i = 0; ...` is an assignment, and `i` must already be declared; to create a variable write `for let i = 0; ...`.

`for ... in`:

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

`let` and parentheses may be omitted:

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

The `(a, b, c, ...)` form destructures each element as a tuple; when unambiguous, the parentheses may also be omitted:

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

This form differs from the two-variable dict form:

- `for k, v in dict` binds the dict's key / value;
- `for a, b in pair_iterable` performs tuple destructuring when the iterable is not a dict;
- `for (a, b, ...) in iterable` is always handled as explicit tuple destructuring;
- The element's static type must be a pair or tuple, and the element count must match;
- It can be used for single-value iteration over lists, generators, etc.; each `yield` value of a generator is destructured;
- The loop body must use the `{ ... }` form.

This syntax is equivalent to the corresponding `for (let ... in ...)`. Rules:

- Single-variable form: `for (let NAME in exp)` or `for NAME in exp`;
- Two-variable form: `for (let NAME1, NAME2 in exp)` or `for NAME1, NAME2 in exp`; when the iterable is a dict it binds key/value, otherwise it destructures as a tuple; when the static type is `any`, runtime dict key/value behavior is preserved;
- Tuple destructuring form: `for (NAME1, NAME2, ...) in exp { ... }` or with parentheses omitted, `for NAME1, NAME2, ... in exp { ... }`, destructures each element as a pair/tuple; the element's static type must be a pair or tuple, and the element count must match;
- Explicit lazy iteration uses `std.list.iter(xs)`, `std.dict.iter_keys(d)`, `std.dict.iter_values(d)`, `std.dict.iter_items(d)`, or `std.dict.iter(d)`; these return generators, usable directly in `for` or `std.iter.*`;
- In the omitted form, the loop variable is a new block-level variable that shadows an outer variable of the same name; the outer variable is unchanged after the loop ends;
- In the omitted form, the loop body must be `{ ... }`; single statements are not supported;
- When the operand begins with a dict literal, parentheses may be omitted, e.g. `for k, v in {"a": 1}`;
- When the operand itself ends with a compound literal such as a struct / function / match, parentheses are still required, e.g.
  `for p in (Point { x: 1 })`;
- `in` is a contextual keyword: in a `for` loop it is a separator after the variable list, and in expressions it is a
  membership test operator (`x in xs` / `x not in xs`, see 4.2); in declaration names, field names, or
  plain name positions it is still an ordinary identifier, e.g. `let in = 1;`;
- The omitted form at top level requires `{` on the same line as the header, the same rule as `if` / `while`;
- For a list, single-variable iteration yields elements; for indices use `std.utils.range(list.length())` or a C-style `for`;
- For deque / heap / set, single-variable iteration yields elements (heap in level order, set in insertion order);
- For a dict, single-variable iteration yields entry pairs, and two variables give `key, value`; to iterate keys use `dict.keys()` or `dict.iter_keys(d)`; two variables on a non-dict destructure as a tuple; two variables with static type `any` preserve runtime dict key/value behavior;
- For a string, single-variable iteration yields UTF-8 characters, with elements of type `char`;
- For bytes, single-variable iteration yields byte values in `0..255`;
- User types must satisfy `std.traits.Iterable` (`iter(self): generator[T]`) to be traversed by `for`; otherwise a compile-time error occurs; when the static type is `any`, it is checked at runtime;
- A strong `ref T` can also be traversed by `for` when `T` is iterable; the loop unwraps one layer of ref and iterates the target; `weak T` requires `std.ref.upgrade` first;
- Can be combined with `std.utils.range()` for counting loops;
- The iterated object is evaluated once at loop start;
- Loop variables exist only in the loop scope;
- Supports `break` / `continue` / `return`.

`std.iter.for_each(iterable, fn)` calls `fn` for each item and returns `null`:

```ski
import std;

std.iter.for_each([1, 2, 3], func(x) { std.console.write(x); });
std.iter.for_each([10, 20], func(i, x) { std.console.write_line(str(i) + ":" + str(x)); });
std.iter.for_each({"a": 1}, func(k, v) { std.console.write_line(k + "=" + str(v)); });
```

- Supports list / dict / string / bytes / set / deque / heap / generator;
- 1 parameter: receives the element; for a dict it receives the key;
- 2 parameters: list / string / bytes / set / deque / heap / generator receive `(index, value)`, and a dict receives `(key, value)`;
- Ignores the callback's return value and returns `null`;
- `break` / `continue` are unavailable inside the callback; `return` only exits the callback itself;
- Callback errors propagate outward;
- Callbacks returning tasks are not automatically awaited.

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

// Condition parentheses omitted
switch value {
  case 1 => std.console.write("one");
  default => std.console.write("other");
}
```

Rules:

- The `switch` selector value is evaluated only once;
- Cases are matched in order; after a match succeeds, subsequent cases are not tried;
- There is no fallthrough, so `break` is not needed to prevent it;
- `case` values are comma-separated, e.g. `case 1, 2, 3`;
- A case body can be a single statement or a code block, and has its own scope;
- `default` is optional, may appear only once, and must be last;
- `break` exits the current switch;
- `continue` applies to the enclosing loop;
- `return` exits the function.

Supported switch value types:

```text
int
bool
string
char
byte
bytes
null
```

Unsupported:

```text
float
list
dict
function
builtin
userdata
result
```

Floating-point equality is prone to issues such as `0.1 + 0.2 != 0.3` and `NaN`, so switch does not support float; use `if/else` for floating-point tests.

Case values are compared by value using `==` semantics; a case value itself cannot be a logical or comparison expression:

```text
switch (x) {
  case x > 1 && x < 5 => ...   // Error: case values cannot be conditional expressions
}
```

Use `if / else if` when conditional tests are needed. Type patterns such as `case int` are currently unsupported; `int` is merely a built-in function value and reports an error as an unsupported case value.

Examples:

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

`match` is an **expression**: it tries patterns in order and returns the value of the first matching arm.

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

Condition parentheses may be omitted: `match state { ... }`. If the subject begins with `(`, it is parsed as `match (subject) { ... }`; compound literals in the subject require parentheses.

Rules:

- The selector value is evaluated only once;
- The first match wins; there is no fallthrough;
- An arm body can be a single statement or a code block; an expression arm requires `;`, a block does not;
- The arm value is the value of the last statement in the block;
- Bindings are read-only and scoped to that arm;
- When an `if` guard fails, the next arm is tried;
- No arm matches and no `default` → runtime error `match: no arm matched`;
- Enum matching without `default` and missing a variant reports `match is not exhaustive: missing Enum.Variant`;
- `case _` is equivalent to `default`; both are catch-all arms; a bare `_ =>` is invalid
  (you must write `case _ =>`);
- `case is Type` is a type pattern, e.g. `case is int`, `case is Point`;
- Pattern matching is side-effect free: it cannot call functions or contain comparison expressions;
- Float literals are unsupported; use `if/else` for floating-point tests;
- `as` can bind the whole matched value to a variable: `case Point {x} as p => ...`;
- `case == CONST` matches a constant / name / payloadless enum variant;
- `match (a, b)` is a tuple/pair subject; the tuple pattern `(x, y)` matches only tuples, and the sequence pattern `[x, y]` matches any two-element sequence.

Supported patterns:

| Pattern | Example | Description |
|---|---|---|
| Literal | `1`, `"idle"`, `'a'`, `true`, `null` | Compared by `==` |
| Value pattern | `case == IDLE`, `case == E.A` | Matches a constant, name, or payloadless enum variant |
| Binding | `x` | Matches any value and binds it |
| Wildcard | `_` | Matches any value without binding |
| Whole binding | `p as Point {x}` | Matches the subpattern first, then binds the whole value to `p` |
| Type | `case is int`, `case is Point as p` | Matches by runtime type; supports built-in types, structs, enums, and protos |
| or | `case 1 \| 2`, `case E.A \| E.B` | Matches if any subpattern matches |
| Integer range | `case 1..9` | Inclusive on both ends, compared as int |
| dict | `{kind: "tool", data: d}` | Open match; only requires the listed string keys to exist |
| dict rest | `{kind, ...rest}` | `rest` collects unlisted keys |
| list | `[a, b]` | Fixed-length match |
| list rest | `[h, ...t]` | `t` is a new list of the remaining elements |
| tuple | `(a, b)` | Matches only a pair/tuple, fixed length, rest forbidden |
| struct | `Point {x, y}` | Matches by fields; unknown fields report an error |
| struct any | `Point {}` / `Point { ... }` | Checks only the type |
| dict any | `{...}` | Matches any dict |
| Guard | `case n if n > 0 => ...` | The guard can access bound variables |

Multi-value scrutinee:

```text
match (state, event) {
  case [State.Idle, Event.UserMsg { text }] =>
    State.Planning { goal: text };
  default => state;
}
```

This is equivalent to `match ([state, event])`, so the pattern must be written as a list pattern.

Example:

```text
import std;
std.console.write(match ({"kind": "tool", "ok": true, "data": [1, 2]}) {
  case {kind: "tool", ok: true, data: d} => d;
  default => null;
});
```

The `match` in `std.regex.match` is a field name, unaffected by the keyword and still usable:

```text
import std;
std.regex.match("a+", "aaa")
```

### 7.7 Code Blocks

```text
import std;
{
  let x = 1;
  std.console.write(x);
}

{ ; }
```

An empty code block can be written in control-flow/function body positions (such as `if (x) {}`, `func f() {}`), or explicitly as `{ ; }`. The first `{}` after `->` is an empty lambda block body (returns `null`). A standalone `{}` inside a block is treated as an empty dictionary expression; `{}` in expression position is also an empty dictionary.

### 7.8 return / break / continue

```text
return;
return value;
break;
continue;

break outer;
continue outer;
```

- `return` can only be used in functions;
- `break` can be used in loops or switch;
- `continue` can only be used in loops;
- All require semicolons.

Labeled control flow:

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

`goto`:

```text
import std;
func f() {
  goto done;
  std.console.write("skipped");
  done: return 1;
}
```

Rules:

- A label is written `NAME: statement` and can modify any statement;
- `break NAME;` can only target an enclosing loop or switch label; `continue NAME;` can only target an enclosing loop label; otherwise an error is reported;
- A label must be the first code token on its line (indentation allowed);
- `label` is no longer a keyword and can be used as an ordinary identifier;
- Labels are in a function-level namespace; nested functions and lambdas each have their own; duplicate labels in the same function report an error;
- `goto NAME;` jumps to a label in the current block or an enclosing block; it cannot jump into an inner block or a sibling block;
- `break` / `continue` without a label still apply to the nearest loop or switch;
- Generator functions containing `yield` are forbidden from using `goto`;
- Within the same block, `goto` cannot jump forward or backward across a `let` / `const` declaration;
- A label not referenced by any `goto` / `break` / `continue` produces a warning;
- Unlabeled out-of-bounds `break` / `continue` still report `break outside loop` / `continue outside loop`; with a label, if the target is not found it reports `break target NAME not found in this function` / `continue target NAME not found in this function`, and if the target exists but is not an enclosing loop or switch the corresponding error is reported; if `goto` cannot find the label in the current scope chain it reports `goto target NAME not found in this block`.

### 7.9 Error Handling

Throwing errors:

```text
func parse_positive(text) {
  let n = int(text);

  if (n <= 0) {
    std.error.fail!("must be positive: " + str(n));
  }

  return n;
}
```

Catching errors:

```text
import std;
let n = parse_positive("0") on error(e) {
  std.console.write("bad input: " + str(e));
  std.error.recover!(0);
};
```

Rules:

- `std.error.fail!(expr);` throws an error;
- `std.error.fail!();` throws an empty error;
- Ordinary values are wrapped as `error(kind="fail", message=...)`;
- `call() on error(e) { ... }` catches `fail`, runtime errors, and `result.err`;
  `on` / `error` are contextual keywords only in `on error(...)` immediately following an expression;
  variable names `on` / `error`, fields `.on` / `.error`, and the type name `error` are unaffected;
  when there is only whitespace, tabs, or newlines and no comment between the two, `ski fmt` merges them onto the same line;
- `result.ok(v) on error(...)` yields `v` directly without executing the handler;
- `e` is an `error` value, valid only in the handler scope;
- `str(e)` or `std.error.message(e)` obtains the message;
- `std.error.kind(e)` obtains the error kind;
- A handler must end with `std.error.recover!`, `std.error.pass!`, or `std.error.fail!`, or exit via `return` / `break` / `continue` / `goto`;
- `on error()` may omit binding the error value; use `on error(e)` when the error needs to be inspected;
- The handler of `std.task.wait!(t) on error(e) { ... }` or `await f() on error(e) { ... }`
  covers task errors and can directly catch `fail` inside the task; the observed task no longer reports
  the detached task diagnostic;
- `launch f() on error(...)` emits a `launch` warning: the handler only covers the launch call and
  cannot catch `fail` in the task body; use `await f() on error(...)` instead;
- `std.error.recover!(expr);` ends the handler and makes `expr` the value of the whole `on error` expression;
- `std.error.recover!();` is equivalent to `std.error.recover!(null);`;
- `std.error.pass!(e);` continues propagating the error outward;
- A handler can exit via `return`, `break`, `continue`, or `goto`; on such control-flow exit the original error is considered handled;
- Handlers in default parameter values and `defer` expressions still only allow `std.error.recover!` / `std.error.pass!` / `std.error.fail!`;
- `std.error.recover!` / `std.error.pass!` can only appear inside a handler;
- An uncaught error reports at script top level and stops the script.

`try!` / `catch!` are default macro alias syntax for the same error semantics:

```text
import std;
let n = try! {
  std.error.fail!("boom");
} catch!(e) {
  std.console.write(str(e));              // boom
  std.error.recover!(0);
};
```

`try! { ... }` provides the protected block expression, and `expr catch!(e) { ... }` expands to
`expr on error(e) { ... }`. The canonical paths `std.error.try!` / `std.error.catch!` can be
written explicitly, including postfix forms such as `expr std.error.catch!(e) { ... }`. `try!` does not wrap a `result`:
on success the whole expression is the block's value; on failure the handler's `recover` supplies the recovery value. To obtain the
result value itself, use `capture! { ... }` / `std.result.capture`.

`on error` also consumes `result` directly:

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

| Result of `expr` | Behavior of `on error` |
|---|---|
| `ok(v)` | The expression value is `v` |
| `err(e)` | Executes the handler |
| `std.error.fail!` / runtime error | Executes the handler |
| Ordinary value | Returned unchanged |

- `ok` unwraps only one layer;
- Results nested inside ordinary expressions are not automatically unwrapped;
- If you only want the result itself, do not apply `on error` to it.

Example:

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

`do { ... }` is a block expression:

It is used where a value is needed, such as `let a = do { ... };`, function arguments, or return values. If you only want to open a local scope, write a bare `{ ... }`; as a script statement it must end with `;`. Ordinary code blocks (function bodies, `if` / `while` / `for` bodies, lambda bodies after `-> { ... }`) continue to use bare `{ ... }`.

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

Rules:

- The block's value is the value of its last statement: expressions and assignments take their value; declarations such as `let` / `const` / functions, `while` / `for`, and empty blocks yield `null`;
- Statements inside the block still require semicolons, including the last one;
- `on error` is optional; the value of `std.error.recover!` becomes the value of the whole `do { ... } on error` expression;
- `return` / `break` / `continue` pass directly out of the block; using `return` in a block expression emits a warning (including `-> do { ... }` and `do { ... }` inside a lambda body); using the block's last expression as the value is recommended, or switch to a bare `{ ... }` for an ordinary statement block;
- This warning applies only to block expressions; `return` in a `do { ... } while (...)` loop body does not trigger the warning; `-> { ... }` used directly as a lambda block body also does not trigger it;
- `do { ... }` and `on error(e) { ... }` must end with `;` as script statements; at interactive top level they may omit it by ordinary expression rules;

`std.error.fail!` accepts any value but uniformly converts it into an `error`:

```text
import std;
std.error.fail!(42);
std.error.fail!({"code": 7, "message": "bad"});
std.error.fail!(std.error.new("io", "bad"));
```

To preserve the error kind, throw an `error` directly:

```text
import std;
func load() {
  std.error.fail!(std.error.new("io", "open failed"));
}
```

### 7.9.1 result and task errors

```text
import std;

let r = std.result.capture(func() {
  return std.net.tcp_connect("127.0.0.1", 1, 100);
});

std.result.is_err(r)
std.result.error(r)
```

Task error recovery:

```text
import std;
let t = launch std.net.tcp_connect_async("127.0.0.1", 1, 1000);
let r = std.task.catch(t).wait();
std.result.is_err(r)
```

Result functions:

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

Rules:

- `result` and `error` are independent types;
- `ok(result)` is true and `err(result)` is false;
- `std.result.error(result)` returns an `error` value, and `str(error)` returns the message;
- `fail` and `std.result.err` wrap ordinary values as `error`;
- `capture` catches synchronous `fail` and runtime errors without printing the error;
- `std.result.unwrap` throws via `fail` on `err`;
- `std.task.catch(task)` returns a task that always completes with a result;
- `std.task.catch(task).wait()` can recover task failures;
- `std.task.try_wait` / `try_wait_all` are synchronous result waits;
- `on error` catches explicit `fail`, runtime errors, and `result.err`, and unwraps `result.ok`.

### 7.10 defer

```text
import std;
func work() {
  let h = std.fs.open("x", std.fs.OpenMode.Write);
  defer std.io.close(h);
  ...
}
```

Rules:

- Executes when a block-level or function-level scope exits;
- LIFO;
- Supports return / break / continue / runtime errors;
- When there is no other error, errors inside defer continue to propagate outward;
- While an existing error is unwinding, the original error takes priority; defer errors are reported as `error in defer: ...`;
- A defer expression can only reference local variables, parameters, or upvalues already declared before the defer;
  referencing a same-named local declared later in the same function/block reports a compile error;
- Top-level `defer` is not allowed;
- Normal completion of a generator executes defer;
- `std.generator.close(g)` executes the generator's defer;

- Directly dropping a suspended generator does not execute script-level defers; if any defers are still pending, a warning is printed.

## 8. Concurrency: launch / await / task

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

Rules:

- A normal function can directly call an API that suspends, implicitly suspending on the current fiber;
- `launch` creates a new task and immediately returns `task[T]`; it does not block and does not automatically `.wait()`;
- `launch` applies to the complete call chain that follows it: `launch make().get()` starts
  `make().get()`; `launch f().wait()` parses as `launch (f().wait())`,
  so it does not launch first and then wait. For "launch then wait", write `await f()` or
  `(launch f()).wait()`;
- `t.wait()` waits for and returns the value; `std.task.wait(t)` is the namespaced function form in the same package,
  and `std.task.wait!` expands to `t.wait()`;
- `std.task.wait!(t)` is built-in macro sugar for `t.wait()`; `await f()` is equivalent to
  `std.task.wait!(launch f())`, that is, launch the call and wait immediately;
- Multiple tasks can be `launch`ed first and then `wait()`ed separately, allowing concurrent execution;
- An error inside a task becomes task failure and is thrown at `wait()`;
- `t.try_wait()` returns `result[T]`, allowing the result to be inspected without throwing;
- `yield` is not used for tasks; use `std.task.yield()` for explicit yielding;
- Boost.Context provides stackful coroutines.

The old `async` function color and `await` on arbitrary expressions have been removed. The current `await` is
expression-start contextual syntax: it only accepts a call expression and means "start a child fiber and wait immediately"; it does not introduce a function
color, nor does it wait on an arbitrary task expression (use `std.task.wait!(t)` for that):

```text
import std;
// Old syntax no longer parses
// async func old_fetch(port) { return await ...; }

func fetch(port) {
  let socket = await std.net.tcp_connect_async("127.0.0.1", port, 1000);
  return socket;
}

let socket = await fetch(8080);
let t = launch fetch(8081);
let other = std.task.wait!(t);
```

## 9. Packages, imports, and modules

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

- The entry script's package is always `main`; `package main {}` may appear in any directory and may be omitted;
- `package name {}` creates an independent scope;
- Declaring another package name in the entry script is an error; ordinary package files cannot be run directly as the entry;
- A package name imported via `import` must match its folder name and cannot be `main`;
- `main` cannot be imported;
- stdin / REPL have no file package identity; `package name {}` can still create a temporary namespace;
- Definitions without `export` are package-private;
- `export NAME;` after an import re-exports the imported binding (both value and type keep the same identity):
  `import {Matrix} from std.linalg; export Matrix;`;
- A package block is an independent scope; exported values are written into the namespace on load, and exported functions retain the package closure;
- The package block itself does not need a semicolon;
- `package` is a contextual keyword, used as a package declaration only at the start of a statement; elsewhere it remains an ordinary
  identifier, for example `let package = 1;`.

### 9.2 import

```text
import aa.bb.cc;
import aa.bb;
import aa;
import aa.bb.cc as c;
import std as s;

import .sibling;        // current package directory
import ..common;        // parent directory
import @top.pkg;        // project root directory

import {answer} from util;              // bind only answer
import {answer as a} from util;         // bind alias a
import {Point, make} from @top.shapes;  // both values and exported types can be selected
import {parse} from .jsonutil;
import {parse} from ..common;
import {parse} from "github.com/acme/util/json";
import {retry!} from util;              // import only macro retry
import {retry! as r} from util;         // macro alias r, called as r!(...)
```

- `import aa.bb.cc;` binds the final package name `cc`;
- `import aa.bb;` binds `bb`; subpackages are accessed via `bb.cc`;
- `import aa;` binds `aa`; subpackages are accessed via `aa.bb`;
- `import aa.bb.cc as c;` binds with alias `c`, subsequently accessed via `c.value`;
- An ordinary package import binds only the package name; exported types must be written as `pkg.Type`, or explicitly bound via
  `import {Type} from pkg;`. Bare `Type.new(...)`, `Type { ... }`, and bare enum variants are available only after a selective import;
- `pkg` in `pkg.Type` may be a visible multi-level package path, for example
  `aa.bb.T` after `import aa;`, or `std.linalg.Vector`; the same path is also used for struct/enum literals,
  `Type.new(...)`, `is`, and `as`;
- `.name` is relative to the directory of the file containing the import statement;
- `..name` is relative to the parent directory of that directory;
- The normal package base for `import aa.bb` is the main script directory;
- `@name` resolves only from the project root, with no fallback to `-I` or environment variables;
- The project root is determined first by searching upward from the main script directory for `ski.mod`, then compatibly by the `.skiroot` marker; if neither exists, the main script directory is used (the current directory in stdin mode);
- `project_root` is resolved lazily: single-file scripts that only import `std` or only import modules do not need it;
- `-I` / `SKI_PACKAGE_PATH` are used only for modules, not for resolving ordinary file packages;
- Ordinary file packages must be inside `project_root`;
- Only bare `std` is the built-in standard library; `.std`, `..std`, and `@std` all resolve as filesystem package paths;
- `main` cannot be imported; `import main;` and `import main.*;` are errors;
- Ordinary package files cannot declare `package main {}`;
- Aliases must be ordinary identifiers; `as` is a contextual keyword only in the alias separator position,
  and remains an ordinary identifier elsewhere;
- Import statements require a semicolon;
- Package names are bound to the current scope.
- `import {name} from pkg;` binds only the selected exported value or exported type to the current scope, not `pkg`
  itself; to use the `pkg.name` form, still write `import pkg;` separately.
- A selection item may be written as `name as alias`; the alias is an ordinary identifier and cannot be duplicated.
- The selection list must have at least one item; duplicate names, duplicate aliases, or a missing exported name are errors.
- `import {name!} from pkg;` imports only a macro published by that package with `export macro`; it may be written as
  `name! as alias` and called as `alias!(...)`. Macro selection items do not enter value/type bindings or bytecode,
  and do not conflict with a value selection item of the same name; `name` and `name!` are not duplicates within the same selection list.
- Macro imports read package source in parse-only mode during the parse phase without executing package code; package helper macros migrate with exported templates,
  and cyclic macro dependencies are errors. Quoted paths for external modules do not support macro imports for now. Syntax-only tools
  do not execute or parse macro-imported packages.
- `from` is a contextual keyword only after `import { ... }` and before `importref`;
  elsewhere it remains an ordinary identifier or field name, for example `let from = 7;`,
  `std.path.relative(from, to)`.
- check-only / lint / LSP do not execute imported packages to validate selection items.
- `import` is a contextual keyword, used as an import declaration only at the start of a statement; elsewhere it remains an ordinary
  identifier, for example `let import = 1;`;
- `include` is likewise a contextual keyword, used as a declaration inclusion only at the start of a statement; elsewhere it remains an
  ordinary identifier, for example `let include = 1;`.

### 9.2.1 External packages (third-party modules)

```text
import "github.com/acme/util/json";
import "github.com/acme/util/json" as jsonutil;
```

- Quoted import paths are only for third-party modules listed under `require` in `ski.mod`; local packages and modules still use dotted paths;
- By default the final `/` segment is bound (in the example above, `json`); invalid identifier characters are replaced with `_`, and `as` may be used to specify an alias;
- Paths are matched by the longest `require` prefix; the first segment of the remainder must be a public package export alias of the module, and subsequent segments resolve as file paths under the export target; if no prefix matches, an error is reported directly and no network access occurs;
- Each external module's root directory must contain `module.ski`, and the module name must match the final segment of the path (or the segment before it for `/vN` paths);
- `ski mod init [module/path]` creates `ski.mod`; `ski get <module/path>@<version>` clones the tag via git and resolves the complete dependency graph, writing `require` and `ski.sum`; `ski mod verify` verifies the cache, `ski mod download` prefetches, `ski mod tidy` recomputes from direct dependencies, and `ski mod clean` deletes the global cache (`--dry-run` only previews); `get --offline` disables network access;
- `ski get` uses MVS (Minimal Version Selection): it traverses all dependencies' `ski.mod`, selects the highest semver version for the same module path, writes the result back to the main project's `ski.mod`, and marks indirect dependencies with `// indirect`; `ski.mod` is the final complete build list, and the runtime only reads it;
- `/vN` (such as `/v2`) is part of the module path and is used to allow incompatible major versions to coexist: the version's major number must match N, and cache paths and imports keep them distinct; when matching a `require` prefix, `/vN` is not treated as an ordinary subpackage;
- When no version is specified, `ski get` uses `git ls-remote --tags --refs` to select the highest semver tag; `SKI_MODULE_URL` can override repository URLs (a single URL or a `path=url,path=url` mapping, both supporting `{path}` / `{version}` templates, for testing/mirrors);
- The default cache directory is `~/.ski/mod` (`%LOCALAPPDATA%\ski\mod` on Windows), and can be overridden with `SKIMODCACHE`; `get` / `build` use a project lock, a shared cache lock, and a `module@version` module lock, while `mod clean` uses an exclusive cache lock; `ski.mod` / `ski.sum` are written via temporary-file replacement;
- `ski.sum` uses `h1:` dirhash (a SHA-256 manifest of files sorted by relative path, then SHA-256/base64); the runtime verifies the cache and fails directly on hash mismatch;
- Imports are read-only: missing `require`, `ski.sum`, cache, or verification failure are hard errors; the runtime never implicitly runs `get`; `lint` / `fmt` / `lsp` do not download or execute external packages.

### 9.2.2 include declaration inclusion

```text
include "shared/helpers.ski";
```

- Only allowed at the declaration level (at top level or inside `package {}`);
- Only imports declarations: `import`, `include`, `func`, `struct`, `enum`, `proto`,
  `impl`, `let` / `const`;
- Included files may `import std`; relative imports are based on the included file's directory;
- Included files cannot declare `package` / `module` and cannot contain top-level executable code;
- include-once by default, deduplicated by `(package, module, normalized path)`;
- Detect cycles and limit nesting depth;
- Relative paths are based on the current including file's directory, and `..` and absolute paths are allowed;
- Included declarations inherit the includer's package/module, and `source` points to the included file.

### 9.3 File package directory conventions

Ordinary file packages within a project and packages within modules both use the file package layout: every importable package must be a real `.ski` file:

```text
aa/
  bb.ski
  bb/
    cc.ski
```

```text
import aa.bb;
```

- Package block names contain only the leaf name: `aa/bb/cc.ski` declares `package cc`;
- Ordinary file packages within a project must be inside `project_root`; file packages within a module must be inside the module root;
- Subpackage root directory = package file's parent directory / package file stem;
- `bb.cc` requires `aa/bb/cc.ski` to exist;
- `<name>/<name>.ski`, `index.ski`, single-file directories, and implicit namespace containers are not supported;
- Direct `import aa.bb.cc` resolves by file path and does not require intermediate package files to exist.

### 9.4 Module

A module is the only module mechanism; there is no Module v1 or compatibility layer at the source level. A top-level directory containing `module.ski` becomes a module. Modules still use only file packages:

```text
math/
  module.ski
  add.ski
  vector.ski
  internal/
    helpers.ski
```

manifest:

```ski
module math {
  export add.add;
  export vector.sum as sum;
  export internal.helpers.normalize as normalize;
  export package internal.helpers as helpers;
}
```

- The `module` name must match the directory name;
- `module` is only a structural keyword of the `module.ski` manifest; in `.ski` source it is not a
  reserved word and may be used as an ordinary identifier;
- Package names must match file names (only the leaf name is written);
- `export <path>.<symbol> [as alias]` flattens exported symbols;
- `export package <path> [as alias]` exports a package namespace;
- Only symbols/packages declared in the manifest are visible outside the module;
- Subdirectory packages are module-internal code by default and must be explicitly promoted;
- Package-private symbols do not enter the module public namespace;
- Outside code cannot `import math.internal.helpers` and can only `import math` or use public package aliases;
- Inside a module, ordinary relative imports are used; absolute `import math` / `import math.helpers`
  also resolve to the public API and cannot be used to access unexported internal packages;
- Relative imports within a module cannot cross the module root;
- The module root directory cannot contain `<module>.ski` or `index.ski`;
- Nested `module.ski` is forbidden;
- Running a file inside a module directly is handled as an independent `main` entry;
- A missing target package/symbol in the manifest, duplicate aliases, or a module name mismatch are errors;
- `std.type.package_name(x)` returns the full package identity such as `math.add`, and `std.type.module_name(x)` returns `math`.

### 9.5 Export declarations

Meaningful only within a package:

```text
export let value = 1;
export const fixed = 2;
export func hello() { return "hi"; }
export struct Point { x: int; }

export x = 3;
```

Forms:

```text
export let NAME = expr;
export const NAME = expr;
export func NAME(params) { ... }
export struct NAME { ... }
export enum NAME { ... }
export NAME = expr;
```

`export NAME = expr` is equivalent to exporting a mutable `let` binding.
After a type is exported, other packages can use `package_name.type_name` as a type annotation or as the right operand of `is`.
`export` is a contextual keyword, used as an export modifier only at the start of a declaration; elsewhere it remains an ordinary
identifier, for example `let export = 1;`.

### 9.6 Search paths

Priority:

```text
Directory containing the entry script
> command-line -I / --package-path
> environment variable SKI_PACKAGE_PATH
```

Example:

```bash
./ski -I ./lib --package-path ./vendor app/main.ski
SKI_PACKAGE_PATH=./lib:./vendor ./ski app/main.ski
```

POSIX uses `:`, and Windows uses `;`.

## 10. FFI declarations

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

Block entries end with `;`, and the return type arrow is `=>`; the declaration lowers to a manifest and is
equivalent at runtime to `std.ffi.open(path, manifest)`.

Functions can carry ownership annotations:

```text
func point_new(x: f64, y: f64) => *Point owns "point_free";
func point_destroy(p: *Point) consumes p;
func point_sort(base: *Point, n: usize, cmp: Compare) retains cmp;
```

- `owns "free_fn"`: the returned pointer is automatically freed by the binding;
- `consumes p`: ownership of the parameter is transferred to C; accessing it from the script afterward is an error;
- `retains cb`: C retains the callback/pointer, and the binding keeps it alive.

FFI example:

```text
import std;

let lib = std.ffi.open("libm.so.6");
std.ffi.call(lib, "cos", "f64", ["f64"], [0.0])
std.ffi.close(lib)
```

Types supported by FFI:

```text
void i8 u8 i16 u16 i32 u32 i64 u64 f32 f64
cstring bytes buffer usize isize
```

When `bytes` is used as an input parameter, FFI copies the contents of the script bytes and passes a `const void *`.
`buffer` is native memory managed by FFI and can be used as a C output buffer.

```text
import std;
let buf = std.ffi.buffer(1024);
let n = std.ffi.call(lib, "shim_read", "i64",
                     ["buffer", "usize"], [buf, 1024]);
let data = std.ffi.buffer_bytes(buf, n);
std.ffi.buffer_free(buf);
```

`buffer`-related functions:

```text
import std;
std.ffi.buffer
std.ffi.buffer_len
std.ffi.buffer_bytes
std.ffi.buffer_free
```

`bytes` / `buffer` cannot be used directly as the return type of `std.ffi.call`; for binary output, use `buffer` or have a C shim return a string/handle.

`bytes` passes a temporary copy for the duration of the call; the C side must not retain that pointer.
The capacity and write bounds of `buffer` are the caller's responsibility; out-of-bounds writes on the C side corrupt memory.

`u64` / `usize` return values must fall within the script's signed 64-bit integer range; otherwise `std.ffi.call` reports an error.

Limitations:

- Only C ABI boundaries are supported (C libraries or `extern "C"` exports); C++ ABI is not supported;
- Rejects packed/bitfield, unions, flexible arrays, anonymous structs/unions, `long double`,
  `_Complex`, `__int128`, calling conventions unsupported by the platform, and attributes that affect layout;
- Variadic functions explicitly pass variadic types via `std.ffi.call_variadic`;
- `stdcall` / `fastcall` are specified via the manifest's `calling_convention`;
- `std.ffi.call_async` is not cancellable and has no timeout; it must be called with `await` inside a fiber;
- See the [FFI documentation](docs/ffi.md) for the complete FFI contract and type restrictions.

## 11. Standard library index

For the full standard library function list, parameters, error semantics, and examples, see
the [standard library guide](docs/stdlib.md). The standard library is still accessed via canonical `std.*` paths; this document lists only
the module map and conventions related to language semantics.

### 11.1 Default bare bindings

By default, only the `std` root name and a fixed whitelist of bare values are provided:

```text
std
list dict tuple pair
input print println
```

All other modules and functions must use full paths, for example `std.math.sqrt`, `std.fs.read_text`.
`len` / `iter!` have been removed; use `x.length()` for container length and `x.iter()` or
`std.iter.*` for iteration. Use `std.utils.range` for `range`.

### 11.2 Module groups

Modules:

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
std.db (optional)
std.cache (embedded Ski source package)
std.kv (embedded Ski source package)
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
std.tls (optional)
std.task
std.generator
std.result
std.error
std.enum
std.struct
std.ffi (optional)
std.set (native implementation)
std.deque (native implementation)
std.heap (native implementation)
std.metrics (embedded Ski source package)
std.path (embedded Ski source package)
std.dict_key (embedded Ski source package)
std.ops (embedded Ski source package)
std.traits (embedded Ski source package)
std.ipc (embedded Ski source package)
std.rpc (embedded Ski source package)
std.config (embedded Ski source package)
std.test (embedded Ski source package)
std.syntax (embedded Ski source package) (experimental)
```

`std.test` is the embedded test framework: `std.test.test` / `std.test.only` /
`std.test.skip` / `std.test.group`, `std.test.before_each` /
`std.test.after_each` / `std.test.before_all` / `std.test.after_all`,
`std.test.expect` (returns `std.test.Expectation`, with `to_equal`, `to_be`,
`to_be_true`, `to_be_false`, `to_be_null`, `to_contain`, `to_match`,
`to_have_length`, `to_close`, `to_error`, `to_be_ok`, `to_be_err`),
`std.test.equal` / `std.test.same` / `std.test.is_true` /
`std.test.is_false` / `std.test.contains` / `std.test.error` /
`std.test.fail` / `std.test.snapshot` / `std.test.finish`.

Grouped by purpose:

| Category | Modules |
| --- | --- |
| Core / errors / concurrency | `std.assert`, `std.error`, `std.result`, `std.task`, `std.thread`, `std.gc`, `std.worker`, `std.process`, `std.sys`, `std.env`, `std.module`, `std.native`, `std.entry` |
| Data / containers | `std.bytes`, `std.string`, `std.list`, `std.dict`, `std.set`, `std.deque`, `std.heap`, `std.tuple`, `std.pair`, `std.iter`, `std.generator`, `std.fn`, `std.enum`, `std.struct`, `std.type`, `std.meta`, `std.ref`, `std.utils` |
| I/O / data formats | `std.io`, `std.fs`, `std.console`, `std.encoding`, `std.unicode`, `std.time`, `std.random`, `std.json`, `std.compress`, `std.crypto`, `std.password`, `std.regex` |
| Networking / services | `std.net`, `std.http`, `std.websocket`, `std.tls`, `std.db`, as well as `std.cache`, `std.kv`, `std.config`, `std.path`, `std.rpc`, `std.metrics` |
| Math / tensors / FFI / logging | `std.math`, `std.complex`, `std.tensor`, `std.linalg`, `std.ffi`, `std.log` |

The standard library packages also include embedded Ski source packages such as `std.ops`, `std.traits`, and `std.dict_key`.
`std.fsm`, `std.lru`, `std.graph`, `std.auth`, and the high-level web framework's `route` /
`web` packages are located in the `examples` module and no longer belong to `std`; after using `-I examples` or
`SKI_PACKAGE_PATH=examples`, import them as `import fsm.fsm as fsm;`,
`import lru.lru as lru;`, `import graph.graph as graph;`,
`import auth.auth as auth;`, `import web.route;`, `import web.web;`.

### 11.3 Conventions related to syntax

- Synchronous and asynchronous API grouping: `*_async` is an ordinary function that returns the value type of its synchronous version;
  call it directly inside a fiber; at the top level, enter a fiber via `await` / `launch`;
- `await f()` is equivalent to `std.task.wait!(launch f())`;
- `std.config` currently only has JSON built in; TOML / YAML / INI format handlers are future capabilities;
- For the native module ABI, see the [FFI documentation](docs/ffi.md); the current ABI is v5.

## 12. Value semantics and object lifetime

- `int` / `float`: copy the value;
- `string`: copy the contents;
- `bytes`: copy the contents;
- `list` / `dict`: value semantics, using copy-on-write internally;
- `deque`: value semantics; push/pop return a new deque, with structural sharing of internal nodes;
- `heap`: value semantics; push/pop return a new heap, with structural sharing of internal nodes;
- Function values: share function code and closure environment;
- Userdata such as file handles: share the underlying resource.

Example:

```text
let a = [1, 2];
let b = a;
b[0] = 9;

a               // [1, 2]
b               // [9, 2]
```

Function values share closures:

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

Recursion depth protection:

- `print` / `str` outputs `...` beyond 100 levels;
- `value_equals` returns `false` beyond 512 levels;
- `freeval` stops freeing beyond 1000 levels to avoid C++ stack overflow (extremely deep values may leak);
- The JSON encode/decode depth limit is 512.

### 12.1 Naming and return values of mutating APIs

| Category | Typical form | Semantics | Example |
|---|---|---|---|
| value | `f(x)` | Returns a new value; the original value is unchanged | `std.list.append`, `std.tensor.add` |
| in_place | `x.f_in_place(...)` | Updates the receiver and returns it | `xs.append_in_place(v)`, `t.add_in_place(w)` |
| ref | `ref(value)` / `ref T` | Explicit shared identity, writable target | `std.inplace.*`, ref methods |
| weak | `weak T` | Non-owning read-only observation; retrieved via `std.ref.upgrade` | `std.ref.upgrade(w)` |
| builder | `builder()` | Accumulates, then `build()` | `std.list.builder` |

- Container, wrapper, and tensor method layers uniformly use `_in_place`;
- Tensor kernel free functions uniformly use `_assign`; the method form `t.add_in_place(w)` corresponds to
  `std.tensor.add_assign(t, w)`;
- `std.inplace` is a helper layer for `ref` targets;
- `_in_place` methods return the updated receiver, and `_assign` kernel free functions return the updated
  tensor; `std.inplace`'s set / swap / extend / clear return the updated target,
  and `pop_*` returns `{ok, value}`.

### 12.2 Object lifetime and reclamation

- Ordinary values are managed by reference counting;
- Closures capture the defining scope by reference; local variables continue to exist for as long as the closure lives;
- The runtime has a **scope-granularity mark-based cycle collector**: it marks reachable scopes starting from the global scope, the current scope chain, and the resume stack, then cleans up the symbol tables of unreachable scopes;
- Triggers include top-level statement counts, live scope growth, and `scope` / upvalue cell / `ref` budgets; there are also safe points within long statements;
- VM instruction loops, AST loops, JIT loop headers, worker jobs, server connection loops, native async / FFI callbacks all check safe points;
- The default budgets are `scopes=8192`, `cells=8192`, `refs=256`, adjustable with `SKI_GC_SCOPE_BUDGET` / `SKI_GC_CELL_BUDGET`; `SKI_GC_STATS=1` outputs live/sweep counts; `SKI_GC_STRESS=1` forces collection at VM / AST / JIT safe points;
- Mark traversal covers `list` / `dict` / `struct` / `enum` / `result` / `method`;
- It is not a full per-value tracing GC: values themselves are still managed by reference counting, and there is no compaction, moving, or finalizer;
- Thread Message handles are weak capabilities; Endpoints are kept alive by user values / thread_state / pool jobs, and accessing an invalidated one returns `thread.handle_stale`; thread handles do not enter the value GC graph.

## 13. Errors and exit codes

Scripts stop after the first error by default; the REPL continues interacting.

```text
ski -k script.ski
```

`-k` / `--keep-going` continues executing subsequent top-level statements, but the final exit code is still `1`.

| Situation | Exit code |
|---|---:|
| Normal termination | `0` |
| REPL normal EOF | `0` |
| Script language error (lexical/syntax/runtime/package) | `1` |
| Command-line argument error | `2` |
| Script file cannot be opened | `2` |
| Script interrupted by Ctrl-C | `130` |

## 14. Currently unsupported

```text
def
var
Multiple variable declarations
for ... of
try/catch keyword statements (macros try! / catch! are supported)
Wildcard imports
Named parameters
Static methods / associated functions (except the constructor new)
Type declaration decorators
mut self keyword form (methods can modify a copy of the receiver by default)
private modifier (_ prefix for package-private is supported)
struct inheritance
proto inheritance
trait / impl Proto for Type / export proto / with protocol shorthand
Option / anonymous union types
```

The language does not provide direct `dlopen` syntax; dynamic libraries are used via `std.native.load`, `extern "c" lib`,
or FFI.
