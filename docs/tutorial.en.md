# Ski Tutorial

[中文](tutorial.md) | English

This tutorial is organized in the order of "get it running first, then learn the language, then look up the standard library, and finally move on to engineering." For a first read, it is recommended to go through Parts 1 and 2 in order; the later parts are more like a manual to consult by scenario.

For syntax details, see [SYNTAX.en.md](../SYNTAX.en.md); for standard library APIs, see the [Standard Library Guide](stdlib.md); if you just want a quick overview of language features, see the [README](../README.en.md); to understand design motivations and trade-offs, you can start with the [Ski Language Whitepaper](whitepaper.en.md).

Ski is a **functional gradually typed language** for **web backends, scientific computing, and AI training/inference**: functions are first-class values, and data structures are centered on `struct` / `enum` and pattern matching; it uses COW value semantics and immutable UTF-8 `string` by default, has a native built-in vector/matrix `tensor`, and expresses shared mutable objects through explicit GC-managed `ref` / `weak`; generic numeric scalars retain a single 64-bit `int` and a `double` `float`; concurrency is scheduled on stackful fibers, so ordinary functions can suspend at any call depth without async coloring.

The protocol declaration keyword is `proto`, which is a globally reserved word. The reflection kind string is `"proto"`.

## Tutorial Contents

- [Part 1: Getting Started](#part-1-getting-started)
  - [Script Mode and REPL](#script-mode-and-repl)
  - [Reading Input](#reading-input)
  - [Interactive Mode](#interactive-mode)
- [Part 2: Language Basics](#part-2-language-basics)
  - [2.1 Expressions](#21-expressions)
  - [2.2 Variables, Types, and Containers](#22-variables-types-and-containers)
  - [2.3 Assignment and Data Operations](#23-assignment-and-data-operations)
  - [2.4 Control Flow](#24-control-flow)
  - [2.5 Error Handling and Logging](#25-error-handling-and-logging)
  - [2.6 Functions and Closures](#26-functions-and-closures)
  - [2.7 Type Declarations](#27-type-declarations)
  - [2.8 Runtime Types and Built-in Functions](#28-runtime-types-and-built-in-functions)
  - [2.9 Syntax Conventions](#29-syntax-conventions)
  - [2.10 Types and Conversions](#210-types-and-conversions)
  - [2.11 Object Lifecycle](#211-object-lifecycle)
  - [2.12 Formatting](#212-formatting)
  - [2.13 Error Messages](#213-error-messages)
- [Part 3: Common Standard Library](#part-3-common-standard-library)
  - [String Handling](#string-handling)
  - [Console Input](#console-input)
  - [File Read/Write](#file-readwrite)
  - [Encapsulating File Objects with dict + Closures](#encapsulating-file-objects-with-dict--closures)
  - [Characters, Bytes, and Encoding](#characters-bytes-and-encoding)
  - [Native tensor and numerical computing](#native-tensor-and-numerical-computing)
  - [Regular expressions](#regular-expressions)
  - [Time, random numbers, and UUID](#time-random-numbers-and-uuid)
  - [Base64, URL, and hashing](#base64-url-and-hashing)
  - [Directories, paths, and compression](#directories-paths-and-compression)
- [Part 4: Concurrency and Processes](#part-4-concurrency-and-processes)
  - [launch, await, and `std.task.wait!`](#launch-await-and-stdtaskwait)
  - [Threads, Channels, and Concurrency](#threads-channels-and-concurrency)
  - [Thread sharing and lock!](#thread-sharing-and-lock)
  - [Cross-process sharing and std.ipc](#cross-process-sharing-and-stdipc)
  - [Environment Variables and Process Capture](#environment-variables-and-process-capture)
  - [External Commands](#external-commands)
- [Part 5: Engineering](#part-5-engineering)
  - [Packages and Imports](#packages-and-imports)
  - [Automatic Restart During Development](#automatic-restart-during-development)
  - [Production Deployment and Graceful Shutdown](#production-deployment-and-graceful-shutdown)
  - [Images and Embedded Delivery](#images-and-embedded-delivery)
  - [Source Frontend Tools and `std.syntax` (Experimental)](#source-frontend-tools-and-stdsyntax-experimental)

## Part 1: Getting Started

Goal: get a script running and become familiar with the REPL, source file encodings, and the minimal script syntax.

### Script Mode and REPL

You can run a script file directly by passing it as the first argument:

```bash
./build/ski script.ski
```

If the script is not UTF-8, you can explicitly specify the source file encoding:

```bash
./build/ski --encoding gbk script.ski
```

The same encoding applies to package files loaded by `import` and to files loaded by `:load`. UTF-16/UTF-32 files with a BOM do not need an explicit encoding.

You can also use a shebang:

```text
#!/usr/bin/env ski
print("hello");
```

```bash
chmod +x script.ski
./script.ski
```

When using `/usr/bin/env ski`, make sure `ski` is in `PATH`; alternatively, write the absolute path to the interpreter directly.

Script mode does the following:

- Skips `#!` on the first line;
- Reads as UTF-8 by default and automatically detects UTF-8 / UTF-16 / UTF-32 BOMs;
- When there is no BOM, `--encoding NAME` can specify GBK, GB18030, and other encodings;
- Does not print the `> ` prompt;
- Does not print `= result` for top-level expressions; use `print` when you need output;
- Ignores ordinary comments outside the first line, using `//` or `/* ... */`;
- `ski -` can run in script mode from stdin;
- When a lexical, syntax, or runtime error occurs in the script, the exit code is `1`;
- Stops the script after the first error by default; use `-k` / `--keep-going` to continue executing subsequent top-level statements.

Windows/MinGW has no native shebang support; use the following directly:

```bat
build\ski.exe script.ski
```

The shebang line is also skipped.

Minimal example:

```ski
println("hello, ski");
```

Save it as `hello.ski` and run `./build/ski hello.ski`.

### Reading Input

`input([prompt])` reads one line from stdin and returns a string (without the trailing newline):

```ski
let name = input("Name: ");
if (name == null) {
  println("no input");
} else {
  println("hello " + name);
}
```

- The optional `prompt` must be a string and is written to stdout as-is;
- An empty line returns the empty string `""`;
- When EOF is reached with no remaining content, it returns `null`; if the last line has no trailing newline, that line is still returned;
- When reading multiple values, you can split them with `std.string.split` and then convert their types (`std` is visible by default).

For the complete rules, see the "Console Input" section later.

### Interactive Mode

- The `> ` / `...> ` prompts are shown only when stdin is a terminal; piped input does not show prompts;
- `ski -i` forces prompts to be shown;
- Whether semicolons are mandatory depends on whether a script file was specified: piped input and the REPL have no script file, so top-level ordinary expressions can omit the trailing `;`; only `ski file.ski` enforces it. The presence or absence of prompts does not affect this rule;
- When the `> ` prompt is shown, the header and `{` must be on the same line; a newline immediately after the header ends the current statement and reports an error instead of waiting for `{` on the next line. Piped/script input without prompts swallows that newline, allowing `{` on the next line;
- Macro trailing blocks, `do { ... }`, and `on error(e) { ... }` are evaluated when a newline is encountered at top level; they do not wait for the next input line just to peek at the next token;
- After a syntax error, the prompt immediately returns to `> `; it enters `...> ` to continue waiting only when parentheses/blocks are genuinely unclosed;
- `print` does not automatically add a newline; the REPL adds one as needed before the next prompt to avoid placing the prompt immediately after output without a newline. Output bytes in script mode are unaffected;
- Both POSIX terminals and the Windows console support arrow keys, Home/End, Delete, Ctrl-A/E/K/U/W, and Ctrl-L;
- Up and down arrow keys browse history;
- History is saved to `~/.ski_history` by default, and `SKI_HISTORY` can specify the path;
- Tab completion supports language keywords, REPL commands, current global symbols, and `std.*`; when there are multiple candidates, a candidate window pops up below the input line (displayed in columns) and completes the common prefix;
- Multi-line input is automatically indented according to the current syntax nesting level; when a line ends with an operator, comma, or `.`, it indents one extra level; when a line starts with `}`, `)`, or `]`, it automatically dedents one level;
- Input lines support lexical highlighting: keywords, strings, comments, numbers, and REPL commands;
- Highlighting is enabled by default only when both stdin and stdout are terminals; `SKI_REPL_COLOR=always|auto|never` can override this, and setting `NO_COLOR` forces it off;
- Current completion covers keywords, REPL commands, global symbols, `std.*`, struct / enum variant fields, and `:load` file paths; long-line editing uses horizontal scrolling;
- The completion candidate window lays out columns according to terminal width, shows at most 6 rows, and indicates how many remain when there are more; `↑` / `↓` or `Ctrl-P` / `Ctrl-N` switch candidates, `Tab` accepts the current candidate, and `Esc` / `Ctrl-G` closes the popup; pressing Enter closes the popup first and then submits the input;
- `Ctrl-C` cancels the current input or interrupts the running program;
- `Ctrl-D` exits the interpreter;
- The last non-`null` result is saved as `ans` and can also be referenced with `_`;
- At the interactive top level, ordinary expressions, assignments, and `x++` can omit the trailing semicolon; macro calls with trailing blocks can also omit it when used as statements; `let` / `const` / `import` / `include` / `defer` / `return` / `break` / `continue` / `goto` must end with a semicolon; block statements such as `if` / `while` / `for` / `switch` / `func` / `struct` / `enum` / `proto` / `macro` do not need one;
- In script files, `do { ... }` and `on error(e) { ... }` expression statements must end with `;`; at the interactive top level they can omit it under the ordinary-expression rule;
- For `else` / `else if` and the `while` in `do ... while`, it is recommended to place `while` immediately after `}`; `fmt` outputs this form;
- If you just want to open a local scope, write a bare `{ ... }`; `do { ... }` is a block expression, so do not use it in place of a scope block;
- REPL commands:
  - `:help`
  - `:quit` / `:q`
  - `:load FILE`
  - `:history`

Example:

```text
> 1 + 2
= 3
> ans * 4
= 12
> _
= 12
> :load demo.ski
> :quit
```

## Part 2: Language Basics

Goal: master the syntax, type system, and error model needed for everyday Ski programming.

### 2.1 Expressions

#### Basic Operations

```text
1 + 2
-3 + 5
10 / 4.0
7 % 4
1 & 3
1 << 4
"hello" + " world"
[1, 2, 3][1]
{"a": 1, "b": 2}["b"]
```

Supports `%`, `&&`, `||`, `!`, `&`, `|`, `^`, `~`, `<<`, `>>`, `>>>`.
`&&` / `||` short-circuit. `>>` is arithmetic right shift, `>>>` is logical right shift; `-1 >> 1 == -1`,
`-1 >>> 1 == 9223372036854775807`.

Logical operations also provide contextual keyword forms: `a and b`, `a or b`, `not a` are equivalent to
`a && b`, `a || b`, `!a`, respectively; `a is not T` is equivalent to `!(a is T)`. Membership tests use
`a in b` / `a not in b`, supporting list / pair / tuple / deque / heap / dict key /
set / string (substring or char) / bytes (substring or byte):

```text
2 in [1, 2, 3]          // true
4 not in [1, 2, 3]      // true
"a" in {"a": 1}         // true
"bc" in "abcd"          // true
'c' in "abcd"           // true
1 is not string         // true
not (2 in [1, 2])       // false
```

`and` / `or` / `not` / `in` / `is not` are contextual keywords in these operator positions,
but can still be used as ordinary identifiers in name positions such as variables, fields, and parameters.

#### Pipelines and Placeholders

The pipeline `|>` passes the value on its left as the first argument of the call on its right:

```text
xs |> f              // f(xs)
xs |> f(a)           // f(xs, a)
std.utils.range(0, 10) |> std.iter.filter(func(x) -> x % 2 == 0) |> std.iter.collect()
```

- `|>` is left-associative, with lower precedence than arithmetic, comparison, and `as`, but higher precedence than logical operations; for example, `1 + 1 |> f` is equivalent to `(1 + 1) |> f`;
- If the right side is not a call, it is treated as `f(xs)`; if the right side is a call, the value is inserted as the first argument;
- Suitable for APIs such as `std.list` / `std.iter` where the subject is the first argument;
- To apply the left value to the return value of the call on the right, write `(f(a))(x)` directly; `|>` only inserts the first argument.

`$` in call arguments is a placeholder:

```text
func add(a, b) { return a + b; }

let add2 = add($, 2);     // x -> add(x, 2)
add2(1)                   // 3

let three = add($, $);    // (a, b) -> add(a, b)
three(4, 5)               // 9

[1, 2, 3] |> std.list.map($, x -> x * 2)    // [2, 4, 6]

let twice = add($1, $1);  // x -> add(x, x)
twice(3)                  // 6

let swapped = add($2, $1); // (a, b) -> add(b, a)
swapped(1, 2)              // 3
```

Placeholder rules:

- `$` only takes effect in call arguments; each bare `$` corresponds to a new parameter of the returned function, filled in from left to right;
- `$1`–`$9` explicitly reference the nth parameter of the generated function and may be repeated (`add($1, $1)`) or reordered (`add($2, $1)`);
- Numbers in the same call must consecutively cover `1..N`; skipping numbers is not allowed: `f($3)` and `f($1, $3)` are both syntax errors;
- Bare `$` and `$n` cannot be mixed; `$0`, `$10`, and `${n}` are not supported;
- Multiple placeholders produce a multi-parameter function, not automatic currying;
- Non-placeholder arguments are evaluated only when the returned function is called;
- Placeholders in nested calls bind to the nearest call; if you need an outer placeholder, write an explicit lambda;
- `_` remains the REPL's previous-result alias and is not taken over by placeholders.

#### Ternary Expressions

Ternary expression:

```text
x > 0 ? "positive" : "non-positive"
0 ? 1/0 : 5          // 5, only the selected branch is evaluated
```

`? :` is right-associative, with lower precedence than `||` and higher precedence than assignment.

### 2.2 Variables, Types, and Containers

#### Variables and Constants

Variables:

```text
let x = 10;
x = x + 1;
x

const y = 20;
y = 21;        // Error: cannot assign to constant y
```

`const` is a deeply read-only binding: it cannot be reassigned, nor can fields, subscripts, slices, or nested containers be modified through that binding, nor can methods that need to write back to the receiver / in-place modification methods be called:

```text
const a = [1, 2];
a[0] = 9;      // Error: cannot modify a read-only list
a              // [1, 2]

let b = a;     // An ordinary value variable gets a mutable copy
b[0] = 9;      // Allowed; copy-on-write separates the internal storage
a              // [1, 2]
b              // [9, 2]
```

Copying a `const` value into an ordinary variable keeps it mutable and separates it from the original `const` value through COW.
A `const` reference, by contrast, is a read-only view:

```text
struct Counter { n: int = 0; func bump(&self) { self.n++; } }

let a = ref(Counter {});
const r = a;        // r is a read-only view of the shared target

a.n = 5;           // Allowed: a is still a writable view
r.n;               // 5, readable
r.n = 6;           // Error: read-only view
r.bump();          // Error: &self requires a writable receiver
r.* = Counter {};  // Error
std.ref.set(r, Counter {}); // Error

let r2 = r;        // Compiler warning: const ref assigned to mutable variable; read-only view continues to propagate
r2.n = 7;          // Error; r2 is still a read-only view
```

Values read from a `const` ref are snapshots (for example `r.*`, `std.ref.snapshot(r)`) and are new
mutable value copies; `ref(value)` wraps a value copy to obtain a new writable ref. Weak refs created through a read-only ref, as well as strong refs obtained by upgrading a read-only weak ref, also remain read-only views.

Immutable scalar `const`s (`int` / `float` / `bool` / `string` / `char` / `byte` /
`null`) can participate in compile-time constant folding within the same compilation unit; runtime semantics are unchanged, and it can be disabled with
`SKI_NO_CONST_PROP=1`.

#### Type Annotations

Variables can carry type annotations:

```text
let name: string = "alice";
let count: int;

count = 3;          // Allowed
count = "three";    // Error: variable count expects int, got string
```

- Types are checked during initialization and reassignment at runtime; scalars support implicit widening (`char`→`int`→`float`, `byte`→`int`, `byte`→`float`), while narrowing and `byte`→`char` must call `byte()` / `char()` / `int()` and check the range (an ASCII byte literal `b'...'` may be used directly as an rvalue in a `char` context); `char` is always a valid Unicode scalar and does not participate in integer arithmetic; see 2.10 for the complete rules;
- Declarations initialized for fixed-type targets and variable/field assignments support construction from other types: if the RHS cannot be directly assigned to the target type `T`, and `T` has a single-parameter constructor `new` that can accept the RHS (the parameter may use `union` to cover multiple source types, and trailing parameters may have default values), then `T.new(y)` is called, for example `let t: Tag = 1` or `t = "x"`; an unannotated `let x = y` still directly infers its type from the RHS; function parameters, return values, and container element insertion do not auto-construct;
- Supports any int float number bool string char byte bytes list dict deque heap set function builtin callable null userdata result error task generator socket listener websocket stream file pair tuple union;
- A typed `let` can omit the initial value and use a default value:

```text
int / number  → 0
float         → 0.0
bool          → false
string        → ""
char          → '\0'
byte          → byte(0)
bytes         → empty bytes
list          → []
dict          → {}
deque / set / heap → empty container (heap has no comparator by default)
pair / tuple  → recursively use the default value of each element type
struct        → recursively use field defaults/field type defaults
enum          → recursively initialize the first declared variant
any / null    → null
T? / union containing null → null
non-null union → take the first member with a default value in declaration order
```

- `tensor`, `function`, `builtin`, `Callable` / proto, `userdata`, `result`, `error`, `task`, `generator`, non-nullable `ref T` / `weak T`, resource handles, and `struct` / `enum` / `pair` / `tuple` / `union` containing required fields without defaults must all be given an initial value; wrapper types such as `std.array.Array` and `std.matrix.Vector` / `Matrix` also have no default value because of their required `tensor` fields, while their nullable form `T?` still defaults to `null`;
- Type annotations are write constraints; the actual value type is determined by the initial value / assigned value; `const` can also carry a type, for example `const x: int = 1;`;
- Ordinary type annotations constrain only the variable binding, not elements inside containers; for example, `let a: list = [0]; a[0] = "x";` is still allowed;
- The initialization part of `for` also supports type annotations: `for (let i: int = 0; i < 3; i++)`.

`T?` is equivalent to `union<T, null>`: `int?` and `union<int, null>` can be assigned to each other, and their function types are also the same;
both accept `null`, and default to `null` when the initial value is omitted. `A | B` is syntactic sugar for `union<A, B>` and
is normalized to the same type internally; `(A | B)?`, `A | B?`, and `union<A, B, null>` are equivalent.

```text
let a: int? = null;
let b: union<int, null> = a;   // Allowed
let c: int? = b;               // Allowed
let d: (int | string)? = null;
let e: int | string? = null;
```

#### Container Generics

Containers can take generic parameters; the parameters only participate in static checking and are erased at runtime. Generic parameters use C++-style `<...>`:

```text
let xs: list<int> = [1, 2];
let d: dict<int, list<int>> = {1: [2]};
let s: set<int> = std.set.from_list([1, 2]);
let q: deque<int> = std.deque.from_list([1, 2]);
let h: heap<int> = std.heap.from_list([1, 2], less);

let raw = std.json.parse(text);
let ys = raw as list<int>;          // explicit trust boundary
let first = (raw as list<int>)[0];  // Parentheses are required when indexing a cast result
```

- Supports `list<T>` / `dict<K,V>` / `set<T>` / `deque<T>` / `heap<T>` / `task<T>` / `generator<T>` / `generator<T, S>` / `pair<A, B>` / `tuple<A, B, ...>` / `union<A, B, ...>` (`A | B` is syntactic sugar), including nested and nullable forms; nested closings `>>` / `>>>` can be written consecutively without affecting expression operators such as `>`, `>=`, `>>`, and `>>>`;
- Supports built-in container type arguments as well as user-defined generic `struct` / `enum` / `proto` / functions; see "User-Defined Generics" below;
- User types can be used as arguments, for example `list<Point>`; `list` still means no element constraint;
- Checks initialization (literals, `from_list`, constructed fields, function arguments, default values) and insertion (index assignment, `append`, `+=`, `set.add`, `push`, `merge`);
- At runtime only the outer container type is checked; elements are not scanned; dynamic paths can still bypass checks via `any`;
- Modes: `SKI_TYPECHECK=off|loose|warn|strict` or `--typecheck=...`, default `warn`;
  - `loose` reports only definite conflicts;
  - `warn` additionally emits a warning for implicit `any -> container<T>`;
  - `strict` promotes that warning to an error;
  - For the complete target list of `needs_static_check`, deferred storage boundaries, and the full behavior matrix of the four modes, see [typecheck-modes.md](typecheck-modes.md);
- std packages embedded in the interpreter are not type-checked at startup (they are covered by the build and tests);
  setting `SKI_TYPECHECK_EMBEDDED=1` restores checking for validating standard library source;
- `as` only changes the static type and is an identity operation at runtime; it performs no conversion; definite element conflicts still report errors;
- `as` cannot be an assignment target; generic arguments in `is` / patterns are static only (runtime checks the outer shape, and checks union / intersection member by member); function type signatures are still rejected;
- Function and method calls check explicit parameter types; methods also require the receiver to have a static type;
- Exported functions of imported packages use their parameter/return type signatures, and the type annotations of fields/methods of exported structs and of exported variables are also resolved;
- Destructuring declarations, `match` patterns, and `for` bindings infer element/field types from the value's static type;
- `std.list.map` infers the return type of simple-expression lambdas or single-return lambdas, and `std.list.zip` checks that the second argument is a list;
- An unannotated `let` infers its type from the initializer expression; it is not a fixed annotation, and the inference updates when it is reassigned to another type.

#### User-Defined Generics

`struct`, `enum`, `proto`, and free functions can all declare type parameters. Declarations, type annotations, explicit generic calls, generic function values, struct/enum literals, and type descriptor strings use C++-style `<...>`:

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

Constraint syntax:

```text
<T any>
<T = any>                 // default type argument
<K int | string>          // concrete type set
<V Drawable>              // proto group
<T Hashable>
<T Iterable>
<T Hashable & Drawable>
<T Iterable & Drawable>
```

Constraints are written directly as type or protocol names: `<K int | string>` is a concrete type set, `<V Drawable>` matches by protocol, and `<T Hashable & Drawable>` requires satisfying multiple protocols simultaneously. `&` has higher precedence than `|`, and the two kinds of branches can be mixed, for example `<T Drawable & Keyed | int>`. `T` by default represents only value types, and so does `<T>` (equivalent to `<T any>`): when a ref needs to be accepted, write `<T any | ref any>` or, for a concrete protocol, `<T Hashable | ref Hashable>`; writing `ref T` as the parameter type binds `T` to the inner type, and an unannotated parameter is equivalent to `<T any | ref any | weak any>` during implicit generic inference. Type parameters can access members through constraints inside a function body / method body: under `<T Indexable<K, V>>`, `x[k]` yields `V`; under `<T Sliceable<S>>`, slicing yields `S`; under `<T Add<R, O>>`, `x + y` yields `O`. `Hashable`, `Iterable<T>`, and `Callable`
are all prelude irs imported by default; built-in containers automatically satisfy `Hashable` / `Iterable`, and user types satisfy them via
`dict_hash` / `iter(self): generator<T>`.

Default type parameters:

```text
struct Box<T = any> { value: T; }
struct Num<T int | string = int> { value: T; }
func make_list<T = int>(): list<T> { return []; }
```

- `<T = Default>` has no additional constraint; it only provides a default type;
- `<T constraint = Default>` declares both a constraint and a default value; `Default` must satisfy the constraint;
- Default type parameters must come last; a parameter with a default value cannot be followed by a parameter without one;
- When using the type, trailing default arguments can be omitted, for example `Box`, `Num`, `make_list()`;
- A default value is a type expression, not a value expression.

Instantiation:

```text
let a: Box<int> = Box { value: 1 };
let b = Box<int> { value: 2 };
let c = Option<int>.Some { value: 3 };
let d = Option<int>.None;

identity(1);
identity<int>(1);

let g = identity<int>;
g(1);

```

Explicit type arguments use full type expressions: `identity<int & string>`, `identity<ref T>`,
and `identity<A | B>` all parse; `&` has higher precedence than `|`.
`ski fmt` normalizes generic angle brackets to their compact form (for example `Box<int> = ...`).

Rules:

- Generic arguments match by compatibility (covariant); `any` and bare names are wildcards; writes are isolated via COW;
- Type arguments participate only in static checking and are erased at runtime;
- `is Box` is valid, `is Box<int>` reports an error;
- Generic methods, `impl Box<int>` specialization, and generic inheritance are not supported;
- Generic structs support recursive fields, such as `next: Node<T>?`;
- Methods in `impl Box` use the struct's type parameters;
- An unannotated parameter with an unannotated type parameter is inferred as implicit generic from the argument at the call site, and the function body is checked per instantiation at the call site; return branches after instantiation are checked against the expected type, and the result type can be back-propagated to the call expression;
- Generic lambdas and function values can flow through return values, parameters, assignments, `let` bindings, and unannotated struct fields while preserving their generic signatures; indirect calls infer the return type from the arguments at the call site;
- Generic function bodies and protocol constraints are checked at the call site; type variables lacking explicit operator constraints fall back to operator capability checking at the call site;
- Recursive generic function body instantiation has a reentrancy guard; lambdas also support rest parameters (for example `func(...args) { ... }`).

Generic proto matches by structural signature:

```text
func need<T Keyed>(x: T): T { return x; }
func need_int<T Keyed<int>>(x: T): T { return x; }

// Constraints can also refer to the current type parameter: key() must return T itself
func need_self<T Keyed<T>>(x: T): T { return x; }

x is Keyed        // Allowed
x is Keyed<int>   // Error
```

`std.ops` provides `Add` / `Sub` / `Mul` / `Div` / `Mod` / `Pow` / `BitAnd` / `BitOr` / `BitXor` / `Shl` / `Shr` / `Ushr` / `Neg` / `Equatable` / `Comparable`
as well as composite protocols such as `Arithmetic` / `Ordered`, and other structural irs that can be used as generic constraints. The corresponding `op_*`
methods are also wired to operators: when a statically known user struct/enum defines the methods, `+` / `-` / `*` / `/` / `%`
and unary `-` use the corresponding arithmetic or `op_neg` method, `&` / `|` / `^` / `<<` / `>>` / `>>>` use
`op_bitand` / `op_bitor` / `op_bitxor` / `op_shl` / `op_shr` / `op_ushr`, `==` / `!=` use `op_eq`, and `<` / `<=` / `>` /
`>=` use the sign of `op_cmp`; corresponding compound assignments call the same method when the target defines the method (`**=` uses `op_pow`,
while binary `**` is still built-in numeric exponentiation); built-in types are unchanged. Type variables and generic calls check operator overloading/protocol constraints from arguments at the call site; when an explicit constraint is missing, they can fall back to operator capability checking at the call site.

```text
struct Counter {
  value: int;
  func op_add(self, rhs: Counter): Counter {
    return Counter { value: self.value + rhs.value };
  }
  func op_eq(self, rhs: Counter): bool {
    return self.value == rhs.value;
  }
  func op_cmp(self, rhs: Counter): int {
    return self.value - rhs.value;
  }
}

let a = Counter { value: 1 };
let b = Counter { value: 2 };
let c = a + b;    // Counter { value: 3 }
a == b            // false
a < b             // true
```

A custom `op_eq` does not change the existing equality logic for dict/set keys, `list.contains`, or pattern matching.
`std.list.sort` / `std.list.sort_desc` and `std.math.min` / `std.math.max` also call `op_cmp` when all
arguments are Comparable user values; explicit comparators still take precedence.

Metadata and serialization:

```text
std.meta.generic_info("Box<int>")
std.meta.type_args("Box<int>")       // ["int"]
std.meta.type_params("Box<int>")     // ["T"]

std.struct.decode({"value": 1}, "Box<int>")
std.struct.encode(box, "Box<int>")   // envelope, including $type
```

Type descriptors, reflection strings, and envelope `$type` consistently use the `Box<int>` form (including nested types).

Ordinary payloads do not store type arguments; dynamic messages use the envelope's `$type`.

#### Built-in Container Methods

Built-in containers support value-method calls; method names match the corresponding namespace functions:

```text
let xs: list<int> = [1, 2, 3];
xs.length();
xs.contains(2);
xs.map(func(x) { return x * 2; });
for x in xs.iter() { ... }

let d: dict<string, int> = {"a": 1};
d.length();
d.has("a");
d.keys();
for k in d.iter_keys() { ... }
for (k, v) in d.iter() { ... }

let q: deque<int> = std.deque.from_list([1, 2]);
q.size();
q = q.push_back(3);

for c in "ab".iter() { ... }
for b in std.bytes.from_hex("00ff").iter() { ... }
for x in gen().iter() { ... }
for x in (1, 2).iter() { ... }
```

A method call is equivalent to passing the receiver as the first argument:

```text
xs.length()        == (xs).length()
d.iter_keys()   == std.dict.iter_keys(d)
q.push_back(3)  == std.deque.push_back(q, 3)
```

Method dispatch is based on the receiver's static container type; when the static type is `any`, annotate it with a concrete container type first,
or use the namespace functions directly.

#### Wrapper Containers and Indexable Indexing

`std.array.Array` and `std.matrix.Vector` / `Matrix` are tensor wrapper types that preserve COW value semantics and support dimension-reducing indexing, slice views, and protocol methods:

```ski
import std;
import std.array;
import std.matrix;
import std.linalg;
import {Matrix, Vector} from std.matrix;
import {Indexable, MutableIndexable} from std.ops;

let a = std.array.new([1, 2, 3], std.tensor.DType.I32);
let x = a[0];
a[1] = 9;                // Write back to a writable receiver; aliases retain the old value
let s = a[1:3];          // View along dimension 0; once bound, it is an ordinary COW value
a[1:3] = std.array.new([8, 7], std.tensor.DType.I32); // wrapper slice assignment

let source = Vector.new(std.tensor.from_list([1.0, 2.0, 3.0]));
let column = source.to_column_matrix(); // [3, 1] column Matrix view

let m = Matrix.new(std.tensor.from_list([[1.0, 2.0], [3.0, 4.0]]));
let row = m[0];          // Row Matrix view, shape [1, 2]
let y = m[0][1].item();   // Two levels of indexing yield a [1, 1] view; item() reads the scalar
m[0][1] = 8.0;           // Two-level indexing writes back to the matrix
let block = m[0:2][1:2];
let col = m[0:][0];      // Take a column along the next axis on a sliced view, shape [2, 1]
let v: Vector = col.to_vector(); // Explicit conversion (no more automatic conversion)
m[0:1][0:2] = v;         // Degenerate 1-D Matrix slice accepts a Vector RHS

func first<T Indexable<int, number>>(v: T): number {
  return v[0];
}

func write_first<T MutableIndexable<T, int, number>>(
    v: T, x: number): T {
  v[0] = x;
  return v;
}
```

- `Indexable<K, V>` (`at` / `length`) and `MutableIndexable<C, K, V>` (`set_at`) are defined in `std.ops`; the single-index element type of `Array` / `Vector` is `number`; `Matrix` implements `Indexable<int, Matrix>`, where `at(i)` returns a row view with a line marker (shape `[1, cols]`), `m[i][j]` returns a `[1, 1]` view, `.item()` reads the scalar, and `length(m)` is the number of rows;
- `Array` / `Vector` / `Matrix` satisfy both read and write protocols and retain `get` / `set` / `len` value methods (returning a new container); `at` / `set_at` belong to the protocol layer; `set_at` accepts a row/column `Matrix` view, a `Vector`, or the element scalar of a row view;
- `m[i][j] = v` writes back along the lvalue chain; the target can be a variable, field, index, or ref target; non-place receivers report `cannot assign through this expression`; modifying `row` after `let row = m[0]` does not affect `m`;
- Index slices `a[i:j]` / `v[i:j]` / `m[i:j]` return a view of the same type sharing storage; `m[1:3][1:4]` yields a submatrix block view; bounds are normalized by Python slicing rules; step supports only `1` (non-1 reports an error);
- A `Matrix` view records the axis on which the next index operates: integer indexing on a sliced view (such as `m[0:][j]`) and further slicing advance along the next dimension, returning a column `Matrix` view (shape `[rows, 1]`) rather than a `Vector`; indexing again after both axes are consumed reports `matrix slice has no remaining dimension`;
- `Matrix` views remain `Matrix` by default; use `m.to_vector()` to convert to `Vector` (only accepts shape `[1, n]` or `[n, 1]`), and use `m[i][j].item()` to get a scalar; there is no longer an implicit conversion to `Vector`; unannotated `let x = m[i]` / `let x = m[0:][j]` are both `Matrix` views;
- Wrappers support slice lvalue assignment: `a[i:j] = arr`, `v[i:j] = vec`, `m[i:j] = block`, `m[i:j][k:l] = block`, `m[i:j][k] = vec`; step still only supports `1`, and writes use COW value semantics with aliases retaining the old value; degenerate 1-D matrix slice targets (shape `[1, n]` or `[n, 1]`) accept a `Vector` RHS, while general 2D targets require a `Matrix`; `list` / `bytes` support slice assignment, and `string` is immutable;
- `Vector.to_row_matrix()` / `to_column_matrix()` (and `linalg.row_matrix(v)` / `column_matrix(v)`) construct `[1, n]` / `[n, 1]` matrices through shared views and can directly participate in matrix operations;
- Out-of-bounds integer indexing reports `tensor.index`; negative integer indices count from the end of the corresponding axis; `tensor` itself still does not provide index syntax, so continue using the `std.tensor.*` API;
- `Matrix` view interfaces such as `slice` / `slice_multi` / `transpose` / `squeeze` / `reshape` / `contiguous` / `to_vector` / `row` / `col` align with tensor; see [wrapper-indexing.md](wrapper-indexing.md) for the complete rules.

#### Function Types

Function values can have function types:

```text
let f: (int) -> int;
let g: () -> bool;
let nested: ((int) -> int) -> int;
let callbacks: list<(int) -> int>;

struct Handler {
  callback: (Event) -> result;
}
```

- Supports empty parameters, nested function types, and function types inside containers;
- At runtime only checks whether the value is callable, not its parameters/return value;
- Static checking validates function assignments, parameter/return types, and calls made through function types;
- Parameters are compared contravariantly and return values covariantly; `any` still serves as the gradual boundary;
- Common math / string / bytes / conversion / file builtins already have function signatures; variadic builtins still degrade to `callable`, and some container builtins with optional parameters retain trailing optional parameter information;
- Does not provide explicit syntax for `(int, int = 1) -> int` or `(...int) -> int`;
- Functions with default parameters can be passed as arguments and assigned to shorter compatible function types;
- Variadic functions retain the rest type and can be assigned to function types that accept the corresponding arguments; for example, `(...int) -> int` can be assigned to `(int, int) -> int`;
- Static checking rejects passing too many arguments; passing too few is still left to default values or runtime handling;
- `obj.method` produces a function type with `self` removed;
- `list.map/filter/reduce/sort_by/group_by/unique/unique_by` check callback signatures and infer the return type from the callback result of `map` / `group_by`;
- `std.iter.map/filter` check callback signatures; `std.fn.compose/pipe` accept only two functions and derive the full composed type; nest compositions for more functions;
- `task<T>` can be used in variables, parameters, and return types; `launch f()` is inferred as `task<T>`;
- Task methods have static types: `t.wait() -> T`, `t.try_wait() -> result<T, error>`, `t.detach() -> task<T>`; `task<T>` is invariant;
- Some `std.net` / `std.io` / `std.fs` / `std.http` / `std.websocket` / `std.ffi` interfaces provide `*_async` versions; they are ordinary functions that return the synchronous version's value type and must be called through `launch` / `await`; calling them outside a fiber throws `async.requires_fiber`; the remaining uncovered async builtins may still degrade to `any`;
- Provides non-constructible static userdata types `socket`, `listener`, `websocket`, `stream`; network, I/O, and file interfaces return these types, and a `socket` can be passed to interfaces that accept `stream`;
- `std.task.catch` returns `task<result<T, error>>`; `std.task.try_wait` / `std.task.try_wait_all` / `std.task.timeout` return `result<...>`;
- A generator function has the type `(params) -> generator<T>`, where `T` is obtained by merging the `yield` expressions in the function body; the send value type can be written as `generator<T, S>`;
- The send type `S` can be specified by the return annotation `generator<T, S>` or inferred from `let x: S = yield ...`; `std.generator.next(g, value)` checks whether `value` matches `S`;
- The element type of `for ... in generator<T>` is `T`;
- `std.iter.collect` returns `list<T>` for `generator<T>`, and `std.iter.map` / `std.iter.filter` return a new generator for a generator; the `"value"` field of `std.generator.next(generator<T>)` has type `T`;
- `pair<A, B>` represents a binary heterogeneous structure that can be initialized with `(a, b)`; `p[0]` / `p[1]` yield `A` / `B`, respectively; `zip`, `dict.items`, and `iter.enumerate` use pairs;
- `tuple<A, B, C, ...>` represents a ternary or larger heterogeneous structure that can be initialized with `(a, b, c, ...)`; indexing and destructuring yield types by position;
- `union<A, B>` represents one of the members, with `A | B` as its syntactic sugar; multiple members can be flattened, for example `int | string | bool`; heterogeneous list literals are inferred as `list<union<...>>`; assignment and arguments are checked by member; `union<T, null>` is exactly equivalent to `T?`, and `(A | B)?` is equivalent to `union<A, B, null>` (`null` only enters the nullable flag and is not retained as a member);
- Union supports common control-flow narrowing: the then/else of `if (x is T)`, `!`, `&&`, `case is T` in `match`, and subsequent `default` branches;
- Supports narrowing of stable field paths, for example `if (b.value is int) { b.value + 1; }`, including nested fields;
- Writes to fields/variables and receiver method calls invalidate relevant path narrowings; `||` only performs safe negative narrowing;
- Narrowing bindings revert to the declared type after an assignment to avoid continuing to use stale narrowed types in branches;
- `A & B` represents an intersection: the value must satisfy all members simultaneously, and it is used to require parameters, fields, or return values to implement multiple irs at once, for example `func render(x: Drawable & Keyed)`; `&` has higher precedence than `|`, `A & B | C` is equivalent to `(A & B) | C`, and an intersection can be a `union` member, such as `union<Drawable & Keyed, int>`;
- `pair` / `tuple` / `union` are static types: pairs/tuples are still lists at runtime, but tuple/pair literals and pairs produced by `zip`, `dict.items`, and `iter.enumerate` are immutable lists that cannot be index-assigned and print as `(a, b)`; union / intersection annotations are checked by member at runtime (generic arguments and ref inner types are still static-only); unions containing `null` normalize to nullable types;
- Variables, parameters, fields, and return values annotated with `pair` / `tuple` verify at runtime that the value is an immutable tuple and that its element count matches the annotation;
- Tuples/pairs can be used as `dict` keys or `set` elements provided all elements recursively belong to legal key types (`int/float/bool/string/char/byte/bytes/null`, nested tuple/pair, hashable struct/enum); tuples containing mutable list/dict, NaN, or similar elements cannot be keys;
- Structs can also be `dict` keys or `set` elements: they can be hashed automatically when all fields recursively belong to legal key types; otherwise they can implement `std.dict_key.DictHashable` and provide a pure function `dict_hash(self) -> int` to customize hashing; if custom key equality is also needed, implement `key_eq(self, other) -> bool` from `std.dict_key.KeyEquatable`, which only affects dict/set key semantics and does not change ordinary `==`; structs containing mutable list/dict, NaN, or similar fields without a custom hash cannot be keys;
- When key/element types are statically known, the type checker rejects unhashable types early at `dict<K, V>` / `set<T>` annotations, parameters, return values, fields, and `std.dict.*` / `std.set.*` builtin calls; `dict<any, V>` / `set<any>` are still checked at runtime;
- For the complete key rules, errors, and `std.dict.index_by` usage, see [key-semantics.md](key-semantics.md);
- The subject of `match (a, b)` is a tuple/pair; the tuple pattern `(x, y)` matches only pair/tuple, while the sequence pattern `[x, y]` matches any two-element sequence; to pass a single tuple argument, use `f((a, b))`;
- Container builtins such as `std.list.append` / `std.dict.keys` / `std.set.from_list` preserve type variable templates as first-class values: `let f = std.list.append; f([1], 2)` yields `list<int>`, while `f([1], "a")` reports an error; this template behavior is limited to known container builtins; for user-defined generic functions, see "User-Defined Generics";
- `is` and pattern types do not accept function type signatures.

### 2.3 Assignment and Data Operations

#### Increment, Decrement, and Compound Assignment

Increment and decrement:

```text
let i = 0;
i++            // 0, i becomes 1
++i            // 2, i becomes 2
i--            // 2, i becomes 1
--i            // 0, i becomes 0
```

- `x++` / `x--` return the value before modification, while `++x` / `--x` return the value after modification;
- Supports `int` / `byte` / `float` (`char` does not perform integer arithmetic):
  - `int` overflow reports `integer overflow`;
  - `byte` wraps and truncates as an 8-bit unsigned number (`byte(255)++` yields `0`);
  - `float` uses floating-point addition;
- Mixed binary operations between `byte` and `int` promote to `int`; compound assignments and `++` / `--` write the result back as the lvalue's type, so a `byte` lvalue is truncated back to `byte`;
- The target can be a variable, list/dict/bytes subscript, or struct field, for example `a[0]++`, `d["x"]--`, `p.x++`;
- When a user struct / enum defines `op_inc` / `op_dec`, `++` / `--` call the corresponding method and write back to the target; iterators can use this to implement next / prev;
- The index expression is evaluated only once;
- `const` variables and their container elements cannot be incremented/decremented; value copies of ordinary variables can;
- Integer overflow, bytes subscript assignment outside `0..255`, and a missing dict key all report errors.

Compound assignment:

```text
x += 1;
x -= 1;
x *= 2;
x /= 2;
x %= 2;
x &= mask;
x |= mask;
x ^= mask;
x <<= 1;
x >>= 1;
x >>>= 1;
```

- Supports variables, subscripts, and fields;
- The subscript in `a[i] += 1` is evaluated only once;
- Strings and lists support `+=`;
- Static checking infers the result type from the operator; for example, `int += float` results in float and reports an error because the target type is int;
- When a user struct / enum defines matching `op_*` methods, compound assignments call the corresponding method (arithmetic, bitwise operations, shifts, `op_pow` for `**=`, etc.); built-in types are unchanged; `++` / `--` call `op_inc` / `op_dec`;
- Type constraints and `const` rules are the same as for ordinary assignment.

#### In-Place Update Methods

Mutable APIs distinguish semantics by suffix:

```ski
xs.reverse_in_place();       // returns the updated list
xs.append_in_place(v);
xs.insert_in_place(i, v);
xs.remove_at_in_place(i);
xs.sort_in_place();
d.delete_in_place(k);
d.merge_in_place(other);
ss.add_in_place(v);
pp.push_in_place(v);
b.extend_in_place(chunk);    // bytes / string branch: reuses the buffer when bytes is unique

a.set_in_place(i, v);        // Array / Vector / Matrix wrapper update
v.add_in_place(w);
m.set_in_place(i, j, v);

t.add_in_place(w);           // tensor method: updates the receiver and returns it
t.fill_in_place(0.0);
tensor.fill_assign(t, 0.0);  // tensor kernel free function: returns the updated tensor
```

- Container, wrapper, and tensor method layers uniformly use `_in_place`; `_in_place` methods return the updated receiver and support write-back to variables, fields, subscripts, and ref targets; non-writable receivers report errors;
- tensor kernel free functions use `_assign` and return the updated tensor; method forms such as `t.add_in_place(w)` call the corresponding `*_assign` free functions such as `std.tensor.add_assign(t, w)`, and the two do not conflict;
- Value methods (`append` / `set` / `add`, etc.) always return a new value without modifying the original; builders are used to accumulate multiple times and then build once;
- `std.inplace` is a helper layer for ref targets: `swap_list` / `set_list` / `set_dict` / `extend_list` / `clear_list` / `clear_dict` / `pop_deque_back` / `pop_deque_front` / `pop_heap`; among them, `pop_*` returns `{ok, value}` and writes the updated container back to the ref target;
- `string` is an immutable value and does not provide `_in_place`; `bytes.extend_in_place` is the current special value-method name, whose value-semantic counterpart is `concat`;
- Common truly in-place methods (when the payload is unique) include `reverse_in_place` / `append_in_place` / `delete_in_place` / `sort_in_place` with the default comparison / `unique_in_place` without a key / `bytes.extend_in_place`; other persistent or wrapper methods primarily write back;
- `&self` methods also write modifications back to the receiver; see the ref / inout rules in 2.7 for details.

Tuple assignment statement (Python style):

```text
let a = 0;
let b = 1;
a, b = b, a + b;      // Simultaneous assignment: RHS is evaluated as a whole first
a, b = pair(5, 6);    // A single RHS expression is destructured as a tuple
```

- There must be at least two targets, and they can only be bare names without type annotations; the RHS is a single expression or a bare comma-separated list;
- The RHS is fully evaluated and destructured before writing to the targets, so `a, b = b, a` swaps the values;
- Only exists in statement position; the interactive top level can omit the semicolon; `(a, b) = ...` is still not supported.

Destructuring declarations can also omit tuple parentheses: `let a, b = (1, 2);`, `const c, d = 3, 4;`; for a single target, a comma-separated RHS list is packed into a tuple: `let x = 1, 2;` is equivalent to `let x = (1, 2);`.

The final bare comma-separated statement in a block expression or lambda block can likewise serve as a tuple value: `do { 1, 2; }` and `x -> { x, x + 1; }` yield `(1, 2)` and `(x, x + 1)`, respectively.

Variable names can contain underscores: `my_value`.

#### Lists, Dictionaries, and Slices

Lists and dictionaries:

```text
let a = [1, 2, 3];
a[0] = 9;
a

let d = {"a": 1};
d["b"] = 2;
d

let empty_list = [];
let empty_dict = {};
let empty_list_alt = std.list.new();
let empty_dict_alt = std.dict.new();
let copied_list = std.list.new([1, 2]);
let copied_dict = std.dict.new({"a": 1});
```

Container construction can be written as `list()` / `dict()`, or using the canonical paths `std.list.new()` /
`std.dict.new()`; the single-argument form constructs from an iterable, and `dict` accepts a dict or an iterable of length-2
pair/list items. Type annotations `list<T>` / `dict<K, V>` are unaffected.

Chained subscript assignment is supported: `a[0][1] = 9`, `d["a"]["b"] = 1`.

Slicing uses Python-style `start:stop:step` and supports list, string, and bytes:

```text

let xs = [0, 1, 2, 3, 4];
xs[1:4]        // [1, 2, 3]
xs[:3]         // [0, 1, 2]
xs[2:]         // [2, 3, 4]
xs[:]          // [0, 1, 2, 3, 4]
xs[-2:]        // [3, 4]
xs[::2]        // [0, 2, 4]
xs[::-1]       // [4, 3, 2, 1, 0]
xs[4:0:-2]     // [4, 2]
"你好世界"[1:3] // "好世"
std.bytes.from_string("abcd")[1:3] // two bytes "bc"
```

- `stop` is not included in the result; `step` defaults to `1` when omitted and cannot be `0`;
- string slices by UTF-8 code point, bytes by byte, and list by element;
- Bounds and step must be integers; bounds can be omitted, negative indices count from the end, and out-of-range bounds are truncated;
- Slicing returns a new value and does not modify the original; `list` / `bytes` support slice assignment (`step == 1` can change length, while `step != 1` requires equal length), and `string` is immutable; user types can be sliced after implementing `slice_range` / `set_slice_range` (for slice assignment on `Array` / `Vector` / `Matrix` wrappers, see "Wrapper Containers and Indexable Indexing" above);
- When `stop` is omitted, you can write `xs[start::step]` directly, for example `xs[i::j]`, `xs[2::2]`.

Dictionary keys always use subscript access: `p["x"]`. Dot notation is used for struct fields, enum variants, and the `std`/package namespaces; writing `p.x` for an ordinary dict reports an error.

```text
let p = {"x": 1, "y": 2};
p["x"]           // read
p["y"] = 3;      // assignment
p["x"] + p["y"]
```

Nested access also uses subscripts: `p["a"]["b"] = 1`.

### 2.4 Control Flow

#### Control Flow

Control flow:

```text
if (x > 5) {
  print("big");
} else {
  print("small");
}

while (x > 0) {
  x = x - 1;
}

do {
  x = x - 1;
} while (x > 0);

for (let i = 0; i < 3; i = i + 1) {
  print(i);
}

for (let x in [1, 2, 3]) {
  print(x);
}

for (let key, value in {"a": 1, "b": 2}) {
  print(key + "=" + str(value));
}

for (let i in std.utils.range(0, 3)) {
  print(i);
}

for (let entry in {"a": 1, "b": 2}) {
  print(entry[0] + "=" + str(entry[1]));
}

for (let key in ({"a": 1, "b": 2}).keys()) {
  print(key);
}
```

Parentheses around control-flow conditions can also be omitted (Go style):

```text
if x > 5 { print("big"); } else { print("small"); }
while x > 0 { x = x - 1; }
do { x = x - 1; } while x > 0;
for let i = 0; i < 3; i = i + 1 { print(i); }
switch x { case 1 => print("one"); default => print("other"); }
match x { case 1 => "one"; default => "other"; }
```

Compound literals such as dict, struct, functions, or `match` in conditions must be parenthesized, for example `if (d == {"a": 1}) { ... }`. In C-style `for` with parentheses omitted, `for i = 0; ...` is an assignment and `i` must already be declared; to create a new variable, write `for let i = 0; ...`. If the condition itself starts with `(`, it is parsed as the parenthesized form.

Omitting `let` and parentheses:

```text
for x in [1, 2, 3] {
  print(x);
}

for key, value in {"a": 1, "b": 2} {
  print(key + "=" + str(value));
}

for a, b in [(1, "x"), (2, "y")] {
  print(str(a) + ":" + b);
}

for a, b, c in [(1, "x", true)] {
  print(str(a) + ":" + b + ":" + str(c));
}
```

Tuple destructuring form; parentheses can be omitted when there is no ambiguity:

```text
for (a, b) in [(1, "x"), (2, "y")] {
  print(str(a) + ":" + b);
}

for (a, b, c) in [(1, "x", true), (2, "y", false)] {
  print(str(a) + ":" + b + ":" + str(c));
}

func triples(): list<tuple<int, string, bool>> {
  return [(1, "x", true)];
}

for (a, b, c) in triples() {
  print(str(a) + ":" + b + ":" + str(c));
}

for a, b, c in triples() {
  print(str(a) + ":" + b + ":" + str(c));
}
```

`for a, b in iterable` destructures as a tuple when iterable is not a dict;
`for (a, b, ...) in iterable` always destructures as an explicit tuple. The element's static type must be pair or tuple,
and the element count must match; it can be used for single-value iteration such as list and generator. This differs from `for k, v in dict`,
which binds the dict's key/value.

`for ... in` rules:

- Single variable: list iterates over elements, dict iterates over entry pairs; deque / heap / set also iterate over elements (heap in level order, set in insertion order);
- Two variables: when the iterable is a dict, you get `key, value`; when it is not a dict, it destructures as a tuple; two variables with static type `any` retain runtime dict key/value behavior;
- To iterate over a dict's keys, use `dict.keys()` or `dict.iter_keys(d)`;
- `for (a, b, ...) in iterable` or `for a, b, ... in iterable` performs tuple destructuring on each element and supports single-value iteration such as list and generator; the element's static type must be pair or tuple, and the element count must match;
- For explicit lazy iteration, use `std.list.iter(xs)`, `std.dict.iter_keys(d)`, `std.dict.iter_values(d)`, `std.dict.iter_items(d)`, or `std.dict.iter(d)`; these return generators that can be used directly in `for` or `std.iter.*`;
- When list indices are needed, use `std.utils.range((list).length())` or a C-style `for`;
- string iterates over UTF-8 characters; bytes iterates over byte values in `0..255`;
- User types must satisfy `std.traits.Iterable` (`iter(self): generator<T>`) to be traversed by `for`; otherwise a compile-time error is reported; `any` is checked at runtime;
- A strong `ref T` can also be traversed by `for` when `T` is iterable; the loop unwraps one ref layer and iterates over the target; `weak T` must be upgraded with `std.ref.upgrade` first;
- The object being iterated over is evaluated once at the start of the loop; modifying the original object during the loop does not change this traversal;
- The loop variable is valid only within the loop scope; even when `let` is omitted, it is still a new block-scoped variable that shadows an outer variable of the same name;
- When `let` and parentheses are omitted, the loop body must be `{ ... }`; when the operand starts with a dict literal, parentheses can be omitted (such as `for k, v in {"a": 1}`), but compound literals such as struct / function / match still need parentheses as operands;
- Supports `break` / `continue` / `return`.

`do ... while` executes the loop body at least once; it is recommended to place `while` immediately after `}`, which `fmt` outputs, and the trailing semicolon can be omitted.

`break` / `continue` can be used in loops; `break` can also be used in `switch`.

Labeled `break` / `continue`:

```text
outer: for (let i in [1, 2, 3]) {
  for (let j in [1, 2, 3]) {
    if (i == 2 && j == 2) { break outer; }
    print(str(i) + "," + str(j));
  }
}
```

- Labels are written as `NAME: statement` and can modify any statement;
- A label must be the first code token on a line (indentation is allowed);
- `label` is an ordinary identifier and is no longer a keyword;
- `break NAME;` exits the specified outer loop or switch;
- `continue NAME;` continues to the next iteration of the specified outer loop;
- `goto NAME;` jumps to a label in the current block or an outer block; it cannot jump into an inner or sibling block:

  ```text
  func f() {
    goto done;
    print("skipped");
    done: return 1;
  }
  ```

#### switch

`switch` value matching:

```text
switch (x) {
  case 1 => print("one");

  case 2, 3 => {
    print("two or three");
  }

  default => print("other");
}
```

- The selector value is evaluated only once;
- There is no fallthrough; after the first matching case executes, the switch exits;
- A case body can be a single statement or a block, and has its own scope;
- `case` supports multiple values, such as `case 1, 2, 3`;
- `default` is optional and must come last;
- `break` exits the switch, `continue` applies to the outer loop, and `return` exits the function;
- Supports `int`, `bool`, `string`, `bytes`, `null`;
- Does not support `float`, `list`, `dict`, `function`, `builtin`, `userdata`;
- Case values must be values; conditions such as `case x > 1 && x < 5` cannot be written; use `if/else` for conditional checks;
- `case int` is not a type pattern but a built-in function value, and reports an unsupported case value error.

#### match

`match` pattern matching (expression):

```text
let next = match (state) {
  case "idle" => "planning";

  case {kind: "tool_result", ok: true, data: d} => d;

  case [head, ...tail] => head;

  case n if n > 10 => n;

  case Point {x, y} => x + y;

  default => state;
};
```

Tuple/pair subjects can be destructured strictly by position with tuple patterns:

```ski
let point = (3, 4);

let sum = match point {
  case (x, y) => x + y;
  default => 0;
};
```

- `match` is an expression that returns the value of the first matching arm;
- `case _` is equivalent to `default`; bare `_ =>` is invalid;
- An arm body is a single statement or a block, and the value of a block is the value of its last statement;
- Supports literals, bindings, `_`, dict (open matching + `...rest`), list (fixed length + `...rest`), tuple (fixed length; matches only pair/tuple; `...rest` forbidden), struct (by field);
- Supports or-patterns: `case 1 | 2 | 3`, `case E.A | E.B`;
- Supports integer range patterns: `case 1..9` (inclusive of both ends);
- `case is Type` is a type pattern, for example `case is int`, `case is Point`, `case is Callable`; `Callable` is a prelude proto imported by default;
- `x is not T` is an expression; to exclude a type in `match`, write it in a guard, for example `case x if x is not int => ...`;
- Enum matching without `default` and with missing variants reports `match is not exhaustive`;
- `case pattern as name` binds the entire matched value to `name`;
- `case == IDLE` matches a constant, name, or payload-less enum variant;
- The subject of `match (a, b)` is a tuple/pair, not two matched values; to pass a single tuple argument, use `f((a, b))`;
- The tuple pattern `(x, y, ...)` has at least two elements, matches only pair/tuple, requires matching length, and forbids `...rest`; `(a)` is a grouping expression, not a single-element tuple pattern; these rules also apply to `let (x, y) = ...` and function parameter patterns;
- `[x, y]` is a lenient sequence pattern that can match list, pair, and tuple; use `(x, y)` when you need to restrict it to pair/tuple;
- Guards are written as `case pattern if expr => ...`;
- Bindings are read-only and scoped to that arm;
- If no arm matches and there is no `default`, a runtime error is reported;
- Patterns cannot call functions or contain comparison expressions;
- Does not support float literals.

### 2.5 Error Handling and Logging

#### Error Handling

Error handling:

```text
func parse_positive(text) {
  let n = int(text);

  if (n <= 0) {
    std.error.fail!("must be positive: " + str(n));
  }

  return n;
}

let n = parse_positive("0") on error(e) {
  print("bad input: " + str(e));
  std.error.recover!(0);
};
```

Error values record the throw point:

```text
func inner() { std.error.fail!("boom"); }
func outer() { inner(); }

let v = outer() on error(e) {
  println(std.error.format_trace(e));
  // example.ski:1:20: fail: boom
  //   in inner() called from line 2
  //   in outer() called from line 3
  let where = std.error.location(e);
  println(str(where["line"]));    // 1
  std.error.recover!(0);
};
```

- `std.error.fail!(expr);` throws an error; `std.error.fail!();` throws an empty error;
- Ordinary values are wrapped as `error(kind="fail", message=...)`;
- An error records the source location and call stack at the throw point, which remain readable after capture;
- `std.error.location(e)` returns `{source, line, column}`; for errors created by `std.error.new`, it returns `null`;
- `std.error.trace(e)` returns the call stack (at most 64 frames), with the innermost frame first;
- `std.error.format_trace(e)` returns multiline text matching the CLI diagnostic format;
- `call() on error(e) { ... }` catches `fail`, runtime errors, and `result.err`;
  `on` / `error` are contextual keywords only in handler positions immediately following an expression; elsewhere they are still ordinary identifiers, `: error` uses the type namespace, and `.error` is an ordinary field;
- `result.ok(v) on error(...)` directly yields `v` and does not execute the handler;
- `e` is an `error` value and is valid only within the handler scope;
- `str(e)` or `std.error.message(e)` gets the message;
- `std.error.kind(e)` gets the error kind;
- `std.error.recover!(expr);` ends the handler and returns the recovery value;
- `std.error.pass!(e);` passes the error on to the outer layer, preserving the original location and call stack;
- A handler must exit via `recover`, `pass`, `fail`, or `return` / `break` / `continue` / `goto`;
- When control flow exits the handler, the original error is treated as handled;
- Handlers in default parameter values and `defer` expressions only allow `recover` / `pass` / `fail`;
- An uncaught `fail` is reported at the throw point, and prints the call stack;
- An `error` passed across tasks / threads preserves its location and call stack.

`do { ... }` is a block expression whose value is the value of its last statement:

```text
let v = do {
  let a = 1;
  a + 1;
};                                  // v = 2
```

Statements inside a block must end with semicolons; declarations, loops, and empty blocks have the value `null`.

Used with `on error`:

```text
let n = do {
  let a = parse_positive(input);
  a * 2;
} on error(e) {
  print("bad input: " + str(e));
  std.error.recover!(0);
};
```

`return` / `break` / `continue` pass straight out of the block; using `return` in a `do { ... }` block expression emits a warning, and it is recommended to let the final expression serve as the value. `do { ... }` is for scenarios that need a block value (such as `let v = do { ... };`), while ordinary code blocks (function bodies, `if` / `while` / `for` bodies, `-> { ... }` lambda bodies) continue to use bare `{ ... }`. A `}` immediately followed by `while` is parsed as a do-while loop; after a block expression, write `;` first, and a following `while` is then a separate statement. For the `while` of a loop, it is recommended to place it immediately after `}`, which `fmt` outputs.

#### Logging

For design notes, see [logging.md](logging.md).

```text
std.log.log!(level, message[, fields])               // macro, default logger
std.log.log_to!(logger, level, message[, fields])    // macro

std.log.new(options?)                  → logger
std.log.emit(level, message[, fields])
std.log.format(text)                   → std.log.Format
std.log.output(text)                   → std.log.Output
std.log.timezone(text)                 → std.log.TimeZone
std.log.on_error(text)                 → std.log.OnError
logger.emit(level, message[, fields])
logger.with(fields)                    → logger
```

Example:

```text

let lg = std.log.new({
  "name": "app",
  "level": "info",
  "format": std.log.Format.Text,
  "fields": {"service": "demo"}
});

std.log.log_to!(lg, info, "started", {"port": 8080});
std.log.log_to!(lg.with({"request_id": "r1"}), warn, "slow request", {"ms": 1200});
std.log.log_to!(lg, error, "failed", {"code": 500});
```

Output:

```text
2026-11-20T12:34:56.789+08:00 INFO  app: started service=demo port=8080
2026-11-20T12:34:57.001+08:00 WARN  app: slow request service=demo request_id=r1 ms=1200
```

JSON output:

```text
let lg = std.log.new({"format": std.log.Format.Json, "time": std.log.TimeZone.Utc, "name": "app"});
std.log.log_to!(lg, info, "done", {"ms": 12});
```

```json
{"time":"2026-11-20T04:34:56.789Z","level":"info","logger":"app","message":"done","fields":{"ms":12}}
```

Writing to a file:

```text
let lg = std.log.new({
  "output": std.log.Output.File,
  "path": "logs/app.log",
  "append": true
});
```

Rules:

- Writes to stderr by default and does not pollute `print` output;
- Calls below `level` are neither formatted nor output;
- Fields are the last `dict` argument and are merged with the `with` context; for keys with the same name, call arguments take precedence;
- `with` returns a new logger that shares the output target;
- `output` supports `stderr` / `stdout` / `file`; `writer` can take over the entire line record;
- Write failures default to `fail`, and `on_error` can change this to `warn` / `ignore`;
- `logger` cannot be passed across threads, and `writer` is also a thread-local value.

> The math function `log` is in `std.math` (`std` is visible by default); the logger variable in the examples uses `lg`.

### 2.6 Functions and Closures

#### Functions and Closures

Functions, anonymous functions, and closures:

```text
func add(a, b) {
  return a + b;
}

func typed_add(a: int, b: int) {
  return a + b;
}

func double(x) -> x * 2;

func fib(n) {
  if (n < 2) { return n; }
  return fib(n - 1) + fib(n - 2);
}

func make_counter() {
  let n = 0;
  func inc() {
    n = n + 1;
    return n;
  }
  return inc;
}

let c = make_counter();
c()
c()
```

Parameters can carry optional type constraints:

```text

func apply(fn: Callable, x: int) {
  return fn(x);
}

apply(std.math.sqrt, 16)
```

- The syntax is `param: type`; omitting the type means `any`;
- Supports `any`, `int`, `float`, `number`, `bool`, `string`, `char`, `byte`, `bytes`, `list`, `dict`, `function`, `builtin`, `null`, `userdata`, `task`, `generator`, `socket`, `listener`, `websocket`, `stream`, `file`, `pair`, `tuple`, `union`, as well as irs such as `std.traits.Callable`;
- Runtime checks are performed on calls; scalar parameters allow implicit widening conversions (`char`→`int`→`float`, `byte`→`int`, `byte`→`float`), and narrowing and `byte`→`char` must be explicit with `byte()` / `char()` / `int()` (an ASCII byte literal `b'...'` may be used directly as an rvalue for a `char` argument);
- Type errors do not enter the function body;
- Logical operations and comparison operations both return `bool`.

Functions can carry return type annotations:

```text
func numbers(): list<int> {
  return [1, 2];
}

func numbers_fast(): list<int> -> [1, 2];

let xs: list<int> = numbers();
xs[0] = "a";   // Error: expected int, got string
```

- Return types are used only for static checking and perform no conversion at runtime;
- The checker checks every `return` expression;
- `return;` reports an error for non-nullable return types;
- Return types propagate to callers, reducing `any` warnings;
- Methods also support return type annotations;
- Anonymous functions also support return type annotations, for example `func(x: int): int -> x * 2`; short lambdas do not support them, so use `func` when needed;
- After writing `import std.ops;`, closed-set usages such as arithmetic / indexing / bitwise operations / iteration infer unannotated parameters as implicit generic type variables with protocol constraints; at call sites they are instantiated with the argument types and constraints are checked, so relationships between parameters and return types are preserved (for example, identity functions, `wrap(x) -> [x]`, `first(xs) -> xs[0]`, or `inc(x) -> x + 1`), and operator results are not expanded into a union at `return`;
- Without a return type annotation, the types of all `return` expressions in the function body are joined into the inferred result (different branches produce a union or numeric promotion), used only for static checking; implicit generic variables in the inferred result are instantiated at call time, and recursive calls remain `any` until inference completes; `import std.ops;` also makes built-in types satisfy the corresponding operator protocols for constraint validation;
- Expression bodies of functions/lambdas always use `->`; `=>` is used only for match/switch arms and FFI return types.

Parameters can use default values:

```text
func greet(name: string, greeting: string = "hello") {
  return greeting + ", " + name;
}

func offset(a: int, b: int = a + 1) -> b;

greet("alice");          // "hello, alice"
greet("alice", "hi");    // "hi, alice"
offset(10);              // 11
```

- Default parameters must come after required parameters;
- Values are evaluated only when the argument is omitted, and re-evaluated on each call;
- Default values can reference earlier parameters, for example `b = a + 1`;
- Default values cannot reference later parameters; otherwise `parameter ... is used before it is initialized` is reported;
- Defaults in methods can reference `self`, but `self` itself cannot have a default value;
- proto method declarations cannot have default values; `impl` methods can provide additional defaults;
- Variadic parameters must come last and cannot have default values.

Functions are first-class values and can be stored in variables, lists, or dictionaries, and called through arbitrary expressions:

```text
let fs = [adder(1), adder(2)];
fs[0](10)
d["handler"](42)
adder(3)(4)
```

Anonymous functions can use the `->` shorthand; single-parameter, multi-parameter, and zero-parameter forms are all supported. The function body can be a single expression or a block wrapped in `{ ... }`:

```text
let inc = x -> x + 1;
let add = (a, b) -> a + b;
let zero = () -> 7;

[1, 2, 3] |> std.list.map(x -> x * 2)

let normalize = (x) -> {
  let y = x * 2;
  y + 1;
};

let empty = () -> {};
```

- `-> { ... }` is a block-body lambda; the final expression of the block is the return value;
- `return` can be written directly inside the block; it exits that lambda, consistent with `func`;
- `-> do { ... }` is treated as a block expression; `return` inside the block emits a warning;
- The first `{` after `->` is always parsed as a block, so to use a dict as the function body write `({ ... })`;
- Ordinary code blocks (function bodies, `if` / `while` / `for` bodies) continue to use bare `{}`; `do { ... }` is only for expression scenarios that need a block value.

Anonymous functions use the same `func` keyword, omitting the function name:

```text
let double = func(x) { return x * 2; };
double(21)

let inc = func(x) -> x + 1;
inc(41)

(func(x) { return x + 1; })(41)
(func(x) -> x + 1)(41)
```

A single expression can use the `->` shorthand, and the expression result automatically becomes the return value; use `-> { ... }` when multiple statements are needed. `->` has the lowest precedence, so the function body of `func(x) -> x * 2 + 1` is `x * 2 + 1`.

Anonymous functions can likewise capture the scope where they are defined and be used as parameters or return values:

```text
func make_adder(n) {
  return func(x) { return x + n; };
}

let add5 = make_adder(5);
add5(3)                 → 8
```

Recursion can also be achieved through variable binding:

```text
let fact = func(n) {
  if (n <= 1) { return 1; }
  return n * fact(n - 1);
};

fact(5)                 → 120
```

Anonymous function rules:

- They have no name and appear as `<anonymous>` in diagnostics and call stacks;
- Each evaluation creates a new closure;
- `func(x) { ... }` and `x -> { ... }` are both block bodies; `return` in a block body exits that function or lambda;
- `-> exp` function body implicitly means `return exp`;
- `-> do { ... }` has the same runtime semantics as `-> { ... }`, but `return` inside the block expression emits a warning;
- Supports empty parameters and empty function bodies;
- Parameters support type constraints, default values, and variadic parameters, with the same rules as named functions;
- For immediate invocation, it is recommended to parenthesize the anonymous function, for example `(func(x) { ... })(1)`.

Functions without an explicit `return`, as well as `print`, return `null`. `null` is falsy, can be used in conditions, and can also be passed as an argument.

Function parameters can also be destructured directly:

```text
func sum([a, b]) { return a + b; }
func pair({x, y}) { return x * y; }
struct P { x: int; y: int; }
func point(P {x, y}) { return x + y; }
func first([head, ...tail]) { return head; }
```

- A destructuring parameter occupies one position and does not participate in named lookup;
- Supports list, dict, struct, and enum variant patterns;
- Destructuring failure reports `function parameter does not match its pattern`.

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
- At most one;
- `rest` is a `list` inside the function, and is `[]` when there are no extra arguments;
- The type annotation indicates the type of each extra argument, for example `...nums: number`;
- Too few fixed arguments report an error;
- Can also be used in methods; `self` remains the first fixed parameter;
- proto methods do not currently support variadic parameters.

Call sites can spread a list with `...`:

```text
func sum(...nums: number) {
  let total = 0;
  for (let n in nums) { total = total + n; }
  return total;
}

let xs = [1, 2, 3];
sum(...xs)       // 6
sum(0, ...xs)    // 6
```

Spread items must be `list` and can be mixed with ordinary arguments.

### 2.7 Type Declarations

#### Structs, impl, and proto

Structs, `impl`, and `proto`:

```text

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

// impl is supplementary: continue adding methods to Point
impl Point {
  func sum(self) { return self.x + self.y; }
}

let p = Point { x: 3, y: 4 };
p.x
p.length()
let q = p.moved(1, 2);
p.sum()
```

- `struct` fields support four declaration forms: `name: T = expr;`, `name: T;`, `name = expr;`, and `name;`; a type annotation is a write constraint, omitting the type is equivalent to `any`, and the actual runtime type is determined by the default value or the written value;
- Construction uses `Point { x: 3, y: 4 }`, with fields in any order; unknown fields, duplicate fields, or write-constraint mismatches raise errors;
- Copy-with is supported: `Point { ...p, x: 9 }`; `...` must come first, and explicit fields that follow override the original fields;
- `name: T;` uses the default value of `T`; `name = expr;` / `name: T = expr;` use explicit default values; `name;` defaults to `null`; for types with no natural default (such as `tensor`, `Callable`, `ref T`), if no default value is provided and the field is not written during construction, it reports `field <name> of <Type> is required`;
- Default values are evaluated in the scope of the defining package; they are re-evaluated on every construction and mutable defaults (list/dict/struct, etc.) are independent each time; they cannot reference `self` or other fields;
- `std.struct.decode` does not fill in defaults by default, and missing fields still produce an error; when passed `{"defaults": true}`, it fills in defaults for omittable fields, while fields without natural defaults still report an error;
- Fields are readable and writable: `p.x`, `p.x = 5`; struct/enum fields are accessed only with `.field`; string subscripting `x["field"]` no longer accesses fields, and `x[k]` only goes through `at` / `set_at` (`Indexable`);
- When all fields are recursively hashable, a struct can automatically be used as a `dict` key or `set` element; it can also implement `dict_hash(self) -> int` from `std.dict_key.DictHashable` to skip the field check and use a custom hash; the key stores a snapshot of the fields at insertion time, so later modifications to the original variable do not change the inserted key;
- `struct` can define methods directly or contain only fields; inline methods use the same `func` syntax as `impl Type` methods;
- `impl Type` remains a supplementary mechanism for adding methods to the same type; inline and `impl` methods share a method namespace, and duplicate names (inline / inline, inline / impl, impl / impl) report `method repeated <name>`; `impl` cannot override inline methods;
- The first parameter of a method must be an explicit `self`; the exception is the constructor `func new(...)` (no `self`, callable only through `Type.new(...)`, its return type is implicitly fixed to `Type`, and it cannot declare a return type or have decorators);
- When the target type is `ref T`, a value is implicitly wrapped as a reference (copying its contents); conversely, `ref T` → `T` automatically unwraps to a snapshot of the target when the target is an explicit concrete type, while an unannotated target stays `ref`; a union target (keeps ref when it has an explicit ref member; otherwise unwraps, and unwraps when the most specific concrete member is unique) / protocol / `any` target keeps ref; `value as ref T` is only a static assertion and does not wrap;
- Method parameters support default values, but `self` cannot have a default value; default values can reference `self` and earlier parameters;
- Methods can only be called through an instance: `p.length()`; constructors are the only exception, called as `Point.new(...)`;
- Methods themselves can be extracted as values, e.g. `let f = p.length; f()`;
- A method value is bound to a snapshot of the struct from when it was extracted; later modifications to the original struct do not affect the bound method;
- Methods can modify `self`'s fields and subscripts; structs are value types, so modifications affect only the receiver copy inside the method, and the caller's original value is unchanged. To preserve modifications, return the new struct, e.g. `return self`;
- The method receiver defaults to a read-only `self`; to modify members, declare `&self` (inout), and the receiver is written back after a normal return; variables / parameters / global names and fields and indexes whose static type is known are supported; a non-place receiver reports `&self method X requires a writable variable, field or index` and suggests `ref(value)` or `std.inplace`; no write-back occurs on exceptional paths; a `self` obtained via closure capture, container storage, or `ref(self)` is no longer written back after the method returns; `self = ...` is forbidden (to replace the ref target use `self.* = v`); `&self` methods cannot be generators; the `impl ref T` form is not supported;
- An `&self` method value cannot be extracted from an ordinary value; a `ref T` receiver can;
- `proto` methods can declare `&self`; an inout proto requires the implementation to be `&self` as well, while an proto with untyped self accepts either ordinary or `&self` implementations;
- `x is ref T` checks whether `x` is `ref T` and narrows it to `ref T` within the branch; `x is T` on a strong ref checks the target (ordinary type, struct proto, `Iterable`, `Callable`, `Hashable`), but the narrowed result is `T` and may lose ref information; `Hashable` on a ref means the target is hashable, and when a ref is used as a key it takes a snapshot of the target value; `weak T` must be upgraded first;
- Structs have value semantics; assignment and parameter passing use copy-on-write;
- Struct types can be used in variable and parameter type annotations: `let p: Point = Point { x: 1, y: 2 }`, `func f(p: Point)`; when all required fields have defaults, `let p: Point;` can directly construct the default value; if there are fields such as `tensor` without defaults, the variable must be explicitly initialized;
- Field types must be declared types; self-reference is supported, e.g. `struct Node { value: int; next: Node?; }`;
  Two mutually referencing `struct`s must use `ref T?` / `weak T?`;
- Cycles cannot be created: `a.next = b; b.next = a;` reports `recursive value would create a cycle`; shared substructures (DAGs) are allowed;
- Fields and methods are public by default; `_`-prefixed members are package-private: functions and methods in the defining package can access them directly, while direct access from other packages reports `private member`; construction, reflection, serialization, and snapshots still include these members;
- Fields can hold function values and be used as ordinary callbacks; they do not automatically bind `self`:

```text

struct Handler {
  callback: Callable;
}

let h = Handler {
  callback: func(x) { return x + 1; }
};

h.callback(41)      // 42
```

```text
struct Config {
  host: string = "localhost";
  port: int = 80;
}

let a = Config {};
let b = Config { port: 8080 };
let c = Config { ...a, port: 9090 };
```

- Inheritance, dynamic method addition, and static methods are not supported; arithmetic, equality, and comparison operators can be overloaded via the corresponding `op_*` methods in `std.ops`; for generic struct/enum/proto/functions see "User-Defined Generics", and for built-in container type parameters see the variable type annotation section.

`proto` defines structural interfaces:

```text
proto Drawable {
  func draw(self);
}

struct DrawPoint {
  x: int;
  func draw(self) {
    print("point");
  }
}

func render(x: Drawable) {
  x.draw();
}

render(DrawPoint { x: 1 })
```

- `proto` can contain method signatures and default method bodies, but not fields or proto inheritance;
- Conformance is structural: method names, parameter counts, parameter types, the `self` receiver, and return types must all match; no implementation relationship needs to be declared;
- proto methods without a default body must be matched by an inline method or an `impl Type` method; otherwise the proto is not satisfied;
- Both inline methods and methods of the same name in `impl Type` override proto default methods; if multiple irs provide default methods with the same name and the type has no own implementation, a conflict is reported, and it must be implemented directly in `struct` or explicitly in `impl Type`;
- proto method declarations cannot have default values; inline methods and `impl` methods may additionally provide default values;
- Calls to methods with no type annotation are looked up according to the value's runtime capabilities; proto annotations and `is Proto` are structural contracts;
- Method names on an enum cannot collide with any variant field name;
- struct, enum, and proto names share the type namespace and cannot duplicate names within the same package;
- Type names are registered per package, with one source file per package; different packages can define structs or irs with the same name;
- Types are not visible across packages by default; after `export struct` / `export enum` they can be used through the package path;
- proto names are resolved per package; `export` is not used to establish implementation relationships;
- `trait`, `impl Proto for Type`, `export proto`, and the `struct Name with Proto` / `enum Name with Proto` shorthands have all been removed, with no compatibility aliases; `with` remains an ordinary identifier;
- After import, reference them with qualified names such as `aa.Point` and `lib.Drawable`:

Default method example:

```text
proto Drawable {
  func draw(self) { print("default draw"); }
  func area(self);
}

struct Point {
  x: int;
  func area(self) { return self.x; }
  // draw uses the proto default implementation
}

Point { x: 3 }.draw();
```

```text
// package aa
export struct P { x: int; }
proto D { func d(self); }

// main
import aa;
let p: aa.P = aa.make();
p is aa.D

import aa as lib;
let q: lib.P = lib.make();
```

- Types from other packages satisfy an imported proto as long as the method signatures match; no implementation relationship needs to be declared:

```text
// main
import aa;
struct Q { y: int; }
impl Q {
  func d(self) { return self.y; }
}
```

- Non-exported types cannot be referenced through the package path, but their values can still be passed as ordinary values and have methods called on them.

#### `ref` / `weak` and Optional Chaining

When shared mutable objects or cyclic references are needed, explicitly use `ref T`; an ordinary `T { ... }` is still a COW value:

```text
struct Node {
  value: int;
  next: ref Node? = null;   // strong edge
  prev: weak Node? = null;  // weak edge, does not keep the target alive
  func bump(&self) { self.value = self.value + 1; }
}

let a = ref Node { value: 1 };
let b = ref Node { value: 2 };
a.next = b;
b.prev = a;

b.bump();                 // modifications on a ref receiver persist
print(a.next.value);      // 3
let maybe = b.prev.upgrade();          // ref Node?; null if the target has been reclaimed
print(maybe?.value);                  // 3; the result is null when maybe is null
print(std.ref.upgrade(b.prev).value);  // 3
```

Rules:

- `let c = a` copies the handle rather than the target; `a = b` only rebinds the variable;
- To replace the entire content of the target, write `a.* = Node { value: 9 }` or `std.ref.set(a, Node { value: 9 })`;
- `weak T` stores `{id, generation}` and upgrades to `null` after the target is reclaimed by GC; weak references are read-only and expose only `upgrade()`: fields and methods must be accessed through a `ref T` obtained by upgrading;
- `weak` is a contextual keyword only in the `weak T` type-prefix position; elsewhere it can be used as a variable, field, or macro name;
- `?.` is general optional field access; when the left side is `null`, the result is `null`; a call immediately following a member is also short-circuited together (`a?.b(args)` does not evaluate the arguments); `?()` and `?[index]` are not supported; nullable functions / lists should first have their type narrowed with `as`;
- When different types reference each other, `ref T?` can point to a type that has not yet been declared, while `weak T?` is used for a non-owning reverse edge;
- `?` binds to the whole `ref T`: `ref T?` is a **nullable ref** (equivalent to `(ref T)?`), not "a ref pointing to a nullable value"; for the latter use `ref union<T, null>`; `ref (T?)` is currently unsupported;
- Strong `ref` cycles are left to the GC; value cycles in ordinary struct / list / dict still report `recursive value would create a cycle`;
- The ref heap is strictly thread-local. `ref` / `weak` (including nested ones) cannot be channel payloads; before crossing threads, take a plain value snapshot with `std.ref.snapshot(a)`, or use an owner-thread message protocol.

`ref` can also point to non-struct values, especially containers:

```ski
let xs = ref([1, 2]);
xs[0] = 9;              // write directly to the shared target
xs.append(3);           // methods that return a container write the result back to the target
let d = ref({"a": 1});
d["b"] = 2;
let snapshot = xs.*;    // value snapshot; modifying the snapshot does not affect xs
std.ref.set(xs, [4, 5]);
```

- `ref(expr)` accepts any non-ref/weak/null value; `ref.*` / `std.ref.get` gets a snapshot, and `std.ref.set` replaces the target; container elements are not wrapped automatically, so elements of `list<ref T>` need `ref(...)`;
- When calling container methods through a ref, read-only methods (`length` / `contains` / `get` / `keys`, etc.) return a value, while methods that return a container (`append` / `reverse` / `delete`, etc.) write the result back to the shared target; `pop*` methods that return an envelope do not currently support method write-back and require `std.inplace` or `std.ref.snapshot` followed by replacing the target;
- Weak references can read the shared target only through `upgrade()`; before writing, similarly upgrade first to obtain a strong ref;
- The write-back target of an `&self` method is a variable, parameter, global name, field, index, or ref target; a non-place receiver reports `&self method X requires a writable variable, field or index` and suggests `ref(value)` or `std.inplace`; copies captured by closures, stored in containers, or obtained via `ref(self)` are not written back to the caller after the method returns;
- `std.inplace` provides `swap_list` / `set_list` / `set_dict` / `extend_list` / `clear_list` / `clear_dict` / `pop_deque_back` / `pop_deque_front` / `pop_heap` for ref containers; `set` / `swap` / `extend` / `clear` return the updated target, and `pop_*` returns `{ok, value}`.

Named function decorators:

```text
func trace(fn) {
  return func(...args) {
    print("enter");
    let result = fn(...args);
    print("exit");
    return result;
  };
}

@trace
func add(a, b) {
  return a + b;
}

add(1, 2)      // enter / exit / 3
```

- `@expr` is written before a named `func`, and multiple can be written consecutively; multiple decorators are applied from bottom to top;
- Ordinary functions, generator functions, and `export func` are supported;
- Decorator expressions are evaluated before the function binding, and application completes after the function is created;
- Decorators are ordinary higher-order functions, and the final result must be callable;
- The function name is bound to the decorated value, so recursive calls go through the decorator;
- Anonymous functions and `let f = func(...)` are still wrapped manually: `f = dec(f)`.

Method decorators:

```text
func trace(fn) {
  return func(...args) {
    print("enter");
    let result = fn(...args);
    print("exit");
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

Point { x: 3, y: 4 }.area()      // enter / exit / 12
```

- `@expr` is written before a method inside `struct` or before an `impl` method, and multiple can be written consecutively; multiple decorators are applied from bottom to top;
- Decorators are applied once when the `struct` / `impl` declaration is executed, not repeatedly on each method call;
- Decorators are ordinary higher-order functions and do not need dedicated definition syntax;
- A decorator receives the unbound function, with `self` as the first parameter; forwarding with `...args` is recommended;
- Inline struct methods and `impl Type` methods are supported; call sites, method value extraction, and proto default method lookup are unchanged;
- Default values are resolved by the generated wrapper, so the decorator sees the completed arguments;
- A decorator must return a callable; decorators on type declarations and methods with destructuring parameters are not supported;
- Generator methods also support decorators; the generated wrapper is an ordinary function that directly returns the generator produced by the decorator chain, and laziness is determined by the decorator; iteration, sending values, and `close` / `defer` semantics are preserved.

Suspending methods:

```text

struct Client { host: string; }

impl Client {
  func get(self, path: string) {
    return await std.http.get_async(self.host + path);
  }
}

let c = Client { host: "http://127.0.0.1:8080" };
let result = c.get("/api");
```

- Methods can call APIs that suspend; the caller suspends on the current fiber whether in an ordinary function or in a task;
- Methods support default parameters, variadic parameters, `defer`, and recursion;
- `self` is a receiver copy; shared userdata handles are shared as usual, and ordinary field modifications are not written back to the caller;
- Enum methods and proto default methods work the same way; all method semantics are consistent;
- When an explicit task handle is needed, use `launch c.get(...)`, then `task.wait()`;
- Decorators wrap ordinary methods; if the wrapped method suspends, the wrapper also suspends on the current fiber when it calls it.

#### Enums

Enums (with payload variants):

```text
enum Event {
  UserMsg { text: string; };
  ToolResult { ok: bool; data: any; };
  Timeout;
}

let a = Event.UserMsg { text: "hi" };
let b = Event.Timeout;

match (a) {
  case Event.UserMsg { text } => text;
  case Event.ToolResult { ok: true, data: d } => d;
  case Event.Timeout => "timeout";
  default => "other";
}
```

- Variants with payloads must be written as `Event.Variant { field: value, ... }`;
- Variants without payloads are written directly as `Event.Variant`;
- Variant fields support the same four declaration forms as structs; fields with default values can be omitted, types without natural defaults must be provided explicitly, and `Event.Variant {}` is allowed;
- An enum type defaults to its first declared variant and recursively initializes its fields; if the first variant has no default, the type also has no default;
- Field default values are evaluated in the scope of the defining package, re-evaluated on each construction, and mutable defaults are independent each time; they cannot reference `self` or other fields;
- Copy-with currently supports only struct, not enum;
- Payload fields are read-only, and field access is checked against the current variant;
- Methods can only be written in `impl Event`; inside an enum method `self` is read-only, and modifying state requires returning a new enum;
- Enum methods satisfy irs according to structural rules: it is enough that the method signature in `impl Event` matches; `Event` can also be used in `is` and type annotations;
- Method names cannot collide with fields of any variant;
- `std.type.kind_of(e)` is `"enum"`, and `std.type.name(e)` is the enum name;
- `match` supports variant patterns, field patterns, and guards;
- JSON encoding is `{"$enum":"Event.UserMsg","payload":{...}}`;
- An enum can be used as a `dict` key or `set` element: it is automatically hashed when all payload fields are recursively hashable; it can also implement `std.dict_key.DictHashable` to customize `dict_hash`; an enum containing mutable list/dict, NaN, or similar fields and having no custom hash cannot be used as a key;
- Values of the same enum type can use `|` to construct an ordered set: `Perm.Read | Perm.Write` yields `set<Perm>`; using `|` between different enum types reports an error;
- For `set`, `|` / `&` compute union / intersection respectively, and `set & value` keeps members equal to that value; `^` still supports only integers;
- Mutually recursive enums are not yet supported (self-referential enums are supported), nor is automatic JSON decoding for enums.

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

### 2.8 Runtime Types and Built-in Functions

#### Runtime Type Checks

Runtime type checks:

```text
std.type.kind_of(x)        // "int" / "list" / "struct" / ...
std.type.name(x)        // "int" / "Point" / ...
std.type.package_name(x) // logical package name: "main" for the entry point, package name for package types
std.type.module_name(x) // Module container name; empty string for ordinary packages and the entry point
std.type.source(x)    // source file path for debugging

x is int
x is Point
x is Drawable
x is not string
```

`any` is only a type constraint and does not lose the runtime type. When iterating over a heterogeneous list, dispatch can be done like this:

```text
for (let value in values) {
  if (std.type.kind_of(value) == "struct") {
    print(std.type.name(value));
  } else if (value is int) {
    print("int");
  }
}
```

`is` accepts only a type name or proto name as its right operand, and performs a runtime check using structural signature matching; type names are resolved per package.
`is` is a contextual keyword: it acts as an operator only when a type follows on the right side of `expr is T` / `expr is not T` / `case is T`;
in other positions it is still an ordinary identifier and can be used as a variable, field, type name, or macro name. Function type signatures are still not allowed as the right operand.
`x is not T` is equivalent to `!(x is T)` and can be used for conditional narrowing (the narrowing directions in the then/else branches are swapped).

`and` / `or` / `not` are contextual-keyword forms of `&&` / `||` / `!`, with exactly the same short-circuiting and `bool` return rules. `in` / `not in` are membership tests: list / pair / tuple / deque / heap search by value equality, dict / set search by key rules, string accepts a substring or `char`, and bytes accepts a substring or `byte`; `not in` is always paired. They remain ordinary identifiers in declaration names, field names, parameters, and ordinary name positions (e.g. `let not = 1;`, `obj.in`, `f(and)`).

#### Built-in Functions

`std` is the language-level default root binding, with no need for `import std;`; an explicit import is still legal and idempotent. By default only the `std` root name is provided, which is not equivalent to `import std.*`: modules such as `std.math` / `std.string` and the functions in them must always be written with their full paths, and new std APIs will not implicitly change the global namespace of existing scripts. The default bare values are a fixed whitelist, currently only `input` / `print` / `println`; `list` / `dict` / `tuple` / `pair` are type names and support only call forms such as `list(x)`, and are no longer passable values. New std functions do not expand this whitelist. `len` / `iter!` have been completely removed; `range` and type introspection use the canonical paths `std.utils.*` / `std.type.*`. Container length uses `x.length()`, and iteration uses `x.iter()`. `int`, `float`, `bool`, `str`, `char`, `byte` are lexically recognized type names and conversion calls (`int(x)`); type names themselves are not values, and `let f = int;` reports an error. In type positions, `str` is a short alias for `string`, while the canonical type name and diagnostic/reflection output are `string`; in value positions only `str(x)` exists, and `string` is not a value. Math, string, formatting, file, and bytes functions live in `std.math`, `std.string`, `std.fs`, `std.bytes`. Other built-in functions are first-class values:

```text

let f = std.math.sqrt;
f(9)

func apply(fn, x) { return fn(x); }
apply(std.math.sqrt, 16)
```

`std.iter.for_each(iterable, fn)` calls `fn` for each element, ignores the return value, and returns `null`. The callback can have 1 or 2 parameters: with 1 parameter it receives the element (an entry pair for dict); with 2 parameters, list / string / bytes / set / deque / heap / generator receive `(index, value)`, and dict receives `(key, value)`. `break` / `continue` are unavailable inside the callback, and `return` only exits the callback itself; a callback that returns a task is not awaited automatically.

Function calls first evaluate arguments from left to right, then check the callee type and argument count, so side effects in arguments always execute.

`return` / `break` / `continue` in argument expressions propagate outward, and the current function call does not execute.

Extremely deep values have protection limits: `print` / `str` output `...` beyond 100 levels, `value_equals` returns `false` beyond 512 levels, `freeval` stops freeing beyond 1000 levels, and JSON depth is limited to 512.

Strings support common escapes: `\n`, `\t`, `\r`, `\\`, `\"`, `\'`.

### 2.9 Syntax Conventions

- Ordinary expressions at script top level require semicolons; at the interactive top level, expressions can be written directly without semicolons.
- Ordinary expression statements inside blocks `{ ... }` must end with `;`.
- `[]` and `{}` denote an empty list and an empty dictionary respectively; an empty dictionary can span multiple lines and can contain comments.
- `{}` in a control-flow/function-body position still denotes an empty code block, e.g. `if (x) {}`, `func f() {}`, `while (x) {}`.
- `-> {}` is an empty block-body lambda (returns `null`); the first `{` after `->` is always parsed as a block body, so to return a dictionary literal write `({...})`, e.g. `x -> ({ "v": x })`.
- A standalone `{}` inside a block is treated as an empty dictionary expression; when an empty code-block statement is needed, write `{ ; }`.
- Both empty dictionaries and empty code blocks can span multiple lines and can contain comments.
- Comparison operators include `>`, `<`, `<>`/`!=`, `==`, `>=`, `<=`; membership tests use `a in b` / `a not in b`;
- Logical operations can use `&&` / `||` / `!` or `and` / `or` / `not`; type tests can use `is T` / `is not T`;
- `//` starts a single-line comment, and `/* ... */` starts a multi-line block comment (non-nesting).
- Newlines inside curly braces, square brackets, and parentheses are automatically ignored, supporting multi-line expressions.
- The compact K&R style is recommended: `{` stays on the header line, and `}` shares a line with a following `else` / `while`. The only strict requirement is that the `{` of a parenthesis-less control header (`if cond` / `else if cond` / `while cond` / `for x in xs`) must be on the same line as the header;
- `ski fmt` uniformly outputs compact K&R style: `{` stays on the header line, `}` is on the same line as `else`, and the final `}` is on its own line; `on` / `error` are also joined on the same line when separated only by whitespace; `//` is fixed at the end of the line and does not participate in cross-line merging, while content after `/*` and `*/` each starts on a new line.
- `ski fmt --max-width N` wraps at 100 columns by default, and `0` disables wrapping; when a line is too long, it wraps after commas in `()` / `[]` / `{}`, and after semicolons inside `do {}`; closing symbols and trailing `;` stay on the same line as the last item. Lines containing `//` are not wrapped automatically.
- Closures capture the lexical scope at the definition site; closure environments are cleaned up uniformly when the program exits.
- User function call depth is limited to 1000; exceeding it reports `maximum recursion depth`.

### 2.10 Types and Conversions

Ski's general-purpose scalars are deliberately minimal: there is only one 64-bit signed `int` and one IEEE 754 double-precision `float`, avoiding conversion, promotion, and overload ambiguity among multiple integer widths/floating precisions; `byte` and `char` are semantically specialized types, and various compact dtypes are explicitly carried by native `tensor`.

- `int` is a 64-bit signed integer (`int64`); decimal integer literals that exceed the 64-bit range are parsed as `float`, while `0x` / `0b` / `0o` literals that exceed the `int64` range report a lexical error; integer arithmetic overflow reports `integer overflow`.
- `byte` is an 8-bit unsigned integer (`uint8`, `0..255`); `char` is a valid Unicode scalar (underlying `uint32`, range `0..0x10FFFF` excluding `D800..DFFF`) and does not participate in integer arithmetic; `float` is a double-precision floating-point number.
- Implicit scalar conversions only go in widening directions: `byte`→`int`, `char`→`int`, `byte`/`char`/`int`→`float`; they apply to variables, parameters, return values, struct fields, and nullable scalars. A `byte` value is not implicitly converted to `char`—use explicit `char(x)`—but a compiler-validated ASCII byte literal `b'...'` may be used directly as an rvalue in those `char` contexts.
- Narrowing must use explicit conversion: `int`→`byte` uses `byte(x)`, and `int`/`char`→`byte` outside `0..255` throws `byte() value out of range`; `int`→`char` uses `char(i)`, with out-of-range or surrogate-range values throwing `char() codepoint out of range`, while `byte`→`char` uses `char(b)` and accepts only ASCII bytes `0..127`, otherwise throwing `char() byte is not an ASCII character` (decode a complete multi-byte UTF-8 sequence with `std.bytes.to_char` / `char(bytes)`); `float`→`int` uses `int(x)`, truncating toward zero according to C's default semantics (e.g. `int(1.9) == 1`, `int(-1.9) == -1`);
- Mixed `int` and `float` operations promote to `float`, e.g. `1 + 2.5` gives `3.5`; `1 == 1.0` is true. Comparisons between integers above 2^53 and floats are still decided exactly by mathematical value, but precision is lost when converting to `float` (mixed arithmetic or `float()`).
- Integer literals support the `0x` / `0X`, `0b` / `0B`, and `0o` / `0O` radix prefixes, and float literals support scientific notation (e.g. `1e3`, `1.5e-2`); `_` may separate digits, e.g. `1_000_000`, `0xFF_FF`, `1.5e1_0`. An underscore can only appear between two digits.
- Arithmetic between two `byte` values is performed as 8-bit unsigned, with overflowing results truncated to the low 8 bits; mixed binary operations between `byte` and `int` promote to `int`, and `byte` with `float` promotes to `float`; unary `-` and `~` on `byte` still return a truncated `byte`; compound assignments and `++` / `--` write the result back according to the lvalue type, truncating a `byte` lvalue back to `byte` (e.g. `b += 1`); ordinary `b + 1` is an `int`, and assigning it back to `byte` requires explicit `byte(...)` or a compound assignment;
- When the left operand is `byte`, the shift count must be in `0..7`, and when the left operand is `int`, it must be in `0..63`; shifting two `byte` values yields a truncated `byte`, mixing with `int` promotes to `int`; `byte` right shift is an unsigned logical shift;
- For `byte ** byte` with a non-negative exponent, the result is a `byte` modulo 256; mixed `**` promotes to `int`; like `int`, a negative exponent returns `float`; `**=` on a `byte` target forbids negative exponents;
- Integer division truncates toward zero, and the sign of the modulo result follows the dividend: `-7 / 4 == -1`, `-7 % 4 == -3`, `7 % -4 == 3`.
- `int` bitwise operations are performed at 64 bits; `byte` bitwise operations are performed as 8-bit unsigned, and mixing `byte` / `int` promotes to `int`.
- The `bool` type has two literals `true` / `false`; `bool(x)` converts according to truthiness rules.
- Truthiness rules: `null`, `false`, `0`, `0.0`, the empty string, empty bytes, empty list, empty dictionary, empty deque, empty heap, and empty set are false; all other values (including `true`, functions, and built-in functions) are true.
- `str(true)` yields `"true"`, `int(true)` yields `1`, and `float(false)` yields `0.0`.
- `null` is the null-value literal, meaning "no value": user functions without `return`, `print` / `println`, and `return;` all return `null`. A top-level `null` result is not displayed, but it can be assigned, compared, passed, or output via `print(null)` / `std.string.format("{}", null)`.
- `&&`, `||`, and `!` return `bool` and evaluate with short-circuiting.
- `==` / `!=` are valid for all types and return `bool`; ordering comparisons are supported only between numeric values (including mixed comparisons of `byte` with `int` / `float`), between `char` and `char`, or between strings, and also return `bool`; `char` only supports comparison with `char`, not ordering comparison with `int`.
- List and string subscripts must be `int`; `1.0` is not implicitly truncated; string indexing counts UTF-8 code points, so `"你好"[0]` yields `你`; `bytes` indexing returns `byte`.
- `x.length()` / `std.list.length(x)` and similar support string, char, bytes, list, dict, deque, heap, and set: strings count UTF-8 code points, char is 1, bytes counts bytes, and the rest count elements.
- `std.utils.range(length)` / `std.utils.range(start, length[, step])` generates an integer sequence; the second parameter is the length, not the end value; `step` cannot be 0.
- Dictionary keys are compared by value equality, so `1` and `1.0` are the same key; duplicate keys in a literal use the last one; a `byte` key and an `int` key with the same value remain distinct by type.
- `list`, `dict`, and `struct` are value types: assignment, parameter passing, and returning semantically copy, but internally use copy-on-write (COW), sharing underlying data for reads or copies and detaching only on actual modification.
- `method` is a method value bound to a struct instance; an ordinary value captures a snapshot of the instance at extraction time, while a `ref` receiver stores a handle and supports write-back to the target.
- `bytes` and strings currently still copy their contents; function values share the closure environment, and native resources such as file handles share the underlying handle.
- Explicit conversions:
  - `int(x)`: integer, `float` (truncated toward zero), `bool`, `char`, `byte`, or a parseable string; a NaN/infinite `float` or a value outside the `int64` range reports an error;
  - `float(x)`: integer, `float`, `bool`, `char`, `byte`, or a parseable string;
  - `byte(x)`: `int` or `char` must be in `0..255`; `byte` is returned as-is; out of range reports `byte() value out of range`;
  - `char(x)`: `int` must be a valid Unicode scalar; `byte` must be an ASCII byte (`0..127`), otherwise `char() byte is not an ASCII character` is reported; `char` is returned as-is, and `string`/`bytes` must be exactly one UTF-8 character (`bytes` is decoded as a complete UTF-8 sequence, so a single non-ASCII byte is invalid); out of range, surrogates, or multiple characters report an error;
  - `bool(x)` converts according to truthiness rules; `str(x)` accepts any value.
  - For type annotations, use the canonical type name `string` (`str` is also usable as a type alias, but only `str(x)` is a conversion function).
- Floating-point output uses the shortest round-trippable representation and preserves `.0`: `1.0` displays as `1.0`, and `1.23456` displays as `1.23456`.
- There is no implicit conversion between strings and numbers; `1 + "2"` reports an error; use `int()` / `float()` / `str()` when needed.

### 2.11 Object Lifecycle

Ski uses a memory model of "reference counting for ordinary values + explicitly GC-managed `ref`": ordinary data defaults to COW value semantics; when shared mutable object identity or cyclic graphs are needed, explicitly use `ref T` / `weak T`; strong reference cycles are cleaned up by the cycle collector, not by a moving tracing GC.

- Ordinary values are managed by reference counting; `list` / `dict` / `struct` / `bytes` payloads are shared by aliases and detached on write; `string` / `bytes` use reference-counted buffers;
- Copying a function value shares the function code and closure environment, and native resources such as file handles share the underlying handle;
- Closures capture the scope at the definition site by reference, so local variables continue to exist as long as the closure is alive;
- The runtime uses a **scope-granular mark-based cycle collector** (`gc.cpp`): starting from the global scope, the current scope chain, and the resume stack, it marks reachable scopes and then cleans up the symbol tables of unreachable scopes;
- Collection is triggered by scope / upvalue cell / `ref` budgets and top-level statement counts; the VM instruction loop, AST loop, JIT loop header, worker job, server request loop, and native async / FFI callbacks all have safepoints, so collection also happens inside long statements;
- The default budgets are `scopes=8192`, `cells=8192`, and `refs=256`, adjustable via `SKI_GC_SCOPE_BUDGET` / `SKI_GC_CELL_BUDGET`; `SKI_GC_STATS=1` outputs live/sweep counts; `SKI_GC_STRESS=1` forces collection at VM / AST / JIT safepoints;
- With `SKI_VALUE_STATS=1`, a single `[value-stats]` line is written to stderr when a scope/thread exits: per-type `dup` / `free` counts, wrapper pool `hits/misses/recycles/drops` (string / list / dict / func / int), payload reference-count `shared_make` / `shared_copy` / `shared_release` (field names retain the historical shared_* naming), and `cow_detach` hot spots, plus `closure` breakdown counts (`fn_def` make/copy/destroy and ref copy/release, `fn_code`, `scope` make/destroy/weak lock, `cell` make/destroy); off by default, adding branches only in measurement builds/runtimes;
- Value traversal covers `list` / `dict` / `struct` / `enum` / `result` / `method`, so a closure is not mistakenly reclaimed even if it is only held by an enum, an LRU (struct), or a result;
- This is not a full per-value tracing GC: values themselves are still managed by reference counting, with no compaction, moving, or finalizers;
- Thread Message handles are weak capabilities: the Endpoint is kept alive by user values / thread_state / pool jobs, and accessing it after invalidation returns `thread.handle_stale`.

### 2.12 Formatting

`std.string.format(fmt, ...)` returns a formatted string (`std` is visible by default); `print` supports two argument forms:

- `print(x)`: directly print one value;
- `print(fmt, ...)`: the first argument is a format string, and the rest are used for formatting;
- `print()`: outputs an empty line.

Examples:

```text

std.string.format("x = {}", 3)
std.string.format("{} + {} = {}", 1, 2, 3)
std.string.format("{1} {0}", "a", "b")
std.string.format("{{}} = {}", 1)
print("x = {:.2f}", 1.5)
```

Supported formats:

| Syntax | Meaning |
| --- | --- |
| `{}` / `{0}` | default stringification |
| `{:s}` | string |
| `{:d}` | integer |
| `{:f}` / `{:.2f}` | floating point, 6 decimal places by default |
| `{:x}` / `{:X}` | hexadecimal integer |
| `{:10}` / `{:<10}` / `{:>10}` / `{:^10}` | width and alignment |
| `{:*^10}` | custom fill character |
| `{:08}` | zero-padding |
| `{{` / `}}` | literal `{` / `}` |

Automatic numbering `{}` and explicit numbering `{0}` cannot be mixed; too few arguments report an error, and extra arguments are ignored. Note that `print("x", 1)` is treated in format mode, outputs `x`, and ignores the extra `1`.

### 2.13 Error Messages

Error output uniformly includes a position, category, and source snippet:

```text
3:1: runtime error: division by zero
  1/0;
  ^
```

- Line and column numbers start at `1`;
- Column numbers are calculated by terminal display width; full-width characters such as Chinese, Japanese, and Korean occupy two columns;
- Categories are `lexical error`, `syntax error`, and `runtime error`;
- Runtime errors point to the actual failing AST node rather than the end of the statement;
- The `^` below the source line points to the error column;
- Source must be valid UTF-8; invalid UTF-8 bytes report `invalid UTF-8 byte 0x..`;
- Lexical errors display the character and hexadecimal byte, e.g. `unexpected character '`' (0x60)`; invalid Unicode characters are represented as `U+....`;
- Syntax errors list the offending token and some expected tokens:

```text
1:9: syntax error: unexpected ';', expecting float, integer, identifier, ...
  let x = ;
          ^
```

Runtime errors inside function calls include a call stack:

```text
2:10: runtime error: division by zero
    return 10 / 0;
           ^
  in g() called from line 5
  in f() called from line 7
```

The call stack displays at most the most recent 8 frames.

#### Error Recovery

- Runtime errors abort the current statement/function and do not roll back side effects that have already occurred;
- Explicit `fail`, runtime errors, and `result.err` can be caught by `on error`; uncaught `fail` reports an error at the script top level and stops;
- `on error` unwraps `result.ok(v)` to `v`;
- Division by zero, out-of-bounds, network, and FFI errors are converted to `error` and can be caught by `on error` or `std.result.capture`;
- Syntax errors, internal invariant errors, and control-flow misuse are not converted to `result`;
- Functions do not return partial results when an error occurs;
- A failed `let` initialization does not create a binding; a failed ordinary assignment keeps the old value;
- Reassigning a `const` binding or modifying its fields / subscripts / container contents reports an error; an ordinary variable that copies a `const` value detaches via COW and can be modified independently;
- Script mode stops after the first error by default;
- `-k` / `--keep-going` lets the script continue executing the next top-level statement, but the final exit code is still `1`;
- REPL returns to the prompt after an error, and exits with code `0` on normal EOF;
- Syntax and lexical errors recover line by line;
- At most one lexical error is reported per line, and duplicate syntax errors caused by it are suppressed;
- Package load failure is atomic: `import` does not bind a partial namespace;
- EOF from `input()` returns `null`, not an error;
- The exit status of `std.process.command()` is not an interpreter error; use `std.process.command_status()` when the status is needed.

#### Exit Codes

| Case | Exit code |
|---|---:|
| Normal termination | `0` |
| Normal REPL EOF | `0` |
| Script language error (lexical/syntax/runtime/package) | `1` |
| Command-line argument error | `2` |
| Cannot open script file | `2` |
| Source file encoding declaration conflict or transcoding failure | `2` |
| Script interrupted by Ctrl-C | `130` |

Exit statuses of external commands are returned through `std.process.command_status()` / `std.process.run_command()` and do not directly become interpreter exit codes.

## Part 3: Common Standard Library

Goal: find common APIs such as strings, files, encodings, regular expressions, time, and hashing by task.

### String Handling

```text

std.string.trim(text)                     → strip leading and trailing whitespace
std.string.split(text[, separator])       → list<string>
std.string.find(text, substring)          → code-point index / -1
std.string.substr(text, start[, length])  → string
```

Examples:

```text

std.string.trim("  hello\t\n")          → "hello"
std.string.split("a,b,c", ",")          → ["a", "b", "c"]
std.string.split(",a,", ",")            → ["", "a", ""]
std.string.split("  a  b\tc ")          → ["a", "b", "c"]
std.string.find("hello", "ll")          → 2
std.string.find("hello", "x")           → -1
std.string.substr("hello", 1, 3)        → "ell"
std.string.substr("你好世界", 1, 2)      → "好世"
```

Rules:

- `std.string.trim` and `std.string.split(text)` treat only ASCII whitespace (space, tab, newline, etc.) as whitespace;
- `std.string.split(text)` splits on consecutive whitespace and drops leading and trailing empty fields;
- `std.string.split(text, separator)` splits on the exact separator and preserves leading and trailing empty fields;
- `separator` cannot be the empty string;
- `std.string.split("")` returns `[]`, and `std.string.split("", ",")` returns `[""]`;
- `std.string.find` returns a **UTF-8 code-point index**, returns `-1` if not found, and returns `0` for an empty substring;
- Both `start` and `length` of `std.string.substr` are in code points; if `start` is beyond the length it returns an empty string, and `length` extending past the end is truncated;
- `start` and `length` cannot be negative.

Combined usage:

```text

let parts = std.string.split(input("请输入两个数: "));
let a = int(parts[0]);
let b = int(parts[1]);
print(a + b);
```

#### Builders

When appending frequently, use a builder to avoid copying the entire list / string each time:

```text

let lb = std.list.builder();
for (let i in std.utils.range(1000)) {
  lb.push(i);
}
let xs = lb.build();

let sb = std.string.builder();
for (let i in std.utils.range(1000)) {
  sb.push("x");
}
let text = sb.build();
```

Rules:

- `push` / `extend` are amortized O(1), and `build()` returns an independent value each time;
- `std.list.append(xs, v)` grows in place using COW in the form `xs = std.list.append(xs, v)` (VM/JIT backends);
- `s = s + "x"` / `s = s + 'c'` appends in place using COW in the VM and AST, while aliases retain the old value;
- For complex concatenation (e.g. `s + str(i)`), `std.string.builder` is still recommended;
- Other call forms still keep the semantics of "returning a new list / new string without modifying the arguments";
- A builder is a mutable object; assignment shares the same builder.

### Console Input

`input([prompt])` reads a line from stdin:

```text
let name = input("Name: ");
print("hello " + name);
```

- The returned string does not include the trailing newline;
- The optional `prompt` must be a string and is output to stdout as-is, without going through `std.string.format`;
- When EOF is reached with no remaining content, it returns `null`; if the last line has no newline, that line is still returned;
- An empty line returns an empty string;
- CRLF is handled, and `\r` does not enter the result;
- The console handles line editing and backspace; backspace in piped input is filtered by `input`;
- In script mode it still reads from the original stdin, not from the script file itself;
- `input` is a first-class built-in function and can be saved and passed around;
- Bare `print` / `println` / `input` correspond to `std.console.print` / `print_line` / `input` respectively; `std.console.write` / `write_line` only perform raw single-value output, and `std.console.read_line()` does not print a prompt.

```text
let read = input;
read("> ")
```

Reading multiple values:

```text

let parts = std.string.split(input("x y: "));
let x = int(parts[0]);
let y = int(parts[1]);
println(x + y);
```

Example:

```text

let name = input("Name: ");
print(std.string.format("hello {}", name));
```

### File Read/Write

```text
std.fs.read_text(path[, options])         → string
std.fs.write_text(path, text[, options])  → int, overwrite
std.fs.append_text(path, text[, options]) → int, append
std.fs.exists(path)                       → bool
```

The functions above are used through the default-visible `std.fs`, with no explicit `import std;` required.

Example:

```text

std.fs.write_text("out.txt", "hello\n");
std.fs.append_text("out.txt", "world\n");
print(std.fs.read_text("out.txt"));

std.fs.exists("out.txt")
```

Rules:

- `std.fs.read_text` reads the entire file and returns a string; an empty file returns an empty string;
- `std.fs.write_text` creates or truncates a file, while `std.fs.append_text` creates or appends;
- Write functions return the number of bytes actually written;
- Files are opened in binary mode, so CRLF is not converted automatically and trailing newlines are not stripped;
- Text is read and written as UTF-8 by default; `options` can specify other encodings;
- `std.fs.read_text` reports an error when it encounters a NUL byte, to avoid internal C-string truncation; use `std.fs.read_bytes` for binary reads;
- Parent directories are not created automatically;
- Failed file operations return structured errors with kinds such as `fs.*` / `encoding.error`;
- On Windows/MinGW, file paths are converted to UTF-16 and then opened with `_wfopen`.

#### Text Files with Encodings

When reading and writing text encodings other than UTF-8, use:

```text
std.fs.read_text(path, options = {})        → string
std.fs.write_text(path, text, options = {})  → int
std.fs.append_text(path, text, options = {}) → int
```

The `encoding` in `options` uses an encoding name supported by `std.encoding`, and `errors` is
`std.encoding.ErrorMode` (default `Strict`). Write functions return the number of bytes actually written.

Example:

```text

std.fs.write_text("out-gbk.txt", "中国", {"encoding": "gbk"});
std.fs.read_text("out-gbk.txt", {"encoding": "gbk"})          // 中国

std.fs.write_text("out-utf16.txt", "中", {"encoding": "utf-16"});
std.fs.read_text("out-utf16.txt", {"encoding": "utf-16"})     // 中
```

Rules:

- `read_text` first reads bytes, then decodes them to a UTF-8 `string` according to the specified encoding;
- `write_text` / `append_text` first encodes the `string` into bytes, then writes them to the file;
- With `errors = std.encoding.ErrorMode.Replace`, decoding substitutes `U+FFFD` and encoding substitutes `?`;
- With `errors = std.encoding.ErrorMode.Ignore`, invalid sequences or unrepresentable characters are skipped;
- An error is reported if the decoded result contains `U+0000`;
- `utf-16` / `utf-32` follow BOM rules; explicit byte-order variants do not automatically strip the BOM;
- `utf-8` does not automatically strip a UTF-8 BOM; the BOM is preserved as `U+FEFF`;
- Whole-file text APIs use UTF-8 by default;
- File-handle APIs do not carry an encoding; when another encoding is needed, use the options of `std.io.read_text` / `std.io.write_text`.

#### File Handles

When the same file needs multiple operations, low-level file handles can be used:

```text
std.fs.open(path, mode, options = {})             → file
std.io.read(handle, max_bytes, options = {})      → bytes / null
std.io.read_all(handle, options = {})             → bytes
std.io.write(handle, bytes, options = {})         → int
std.io.write_text(handle, text, options = {})     → int
std.io.read_text(handle, max_bytes, options = {}) → string / null
std.io.seek(handle, offset, options = {})         → int
std.io.tell(handle)                               → int
std.io.eof(handle)                                → bool
std.io.flush(handle)                              → null
std.io.close(handle)                              → bool
```

`mode` allows only `r`, `w`, `a`, `r+`, `w+`, `a+`; `b` / `t` suffixes are no longer accepted.
File streams are always treated as binary; text reading and writing explicitly specify the encoding through `std.io`'s `*_text` APIs.
`file` is the concrete handle type returned by `std.fs.open`, and it can be assigned to `stream`, but `stream` cannot be assigned to `file`.

Example:

```text

let h = std.fs.open("data.txt", std.fs.OpenMode.WriteUpdate);
std.io.write_text(h, "hello world");
std.io.seek(h, 0, {"whence": std.io.SeekWhence.Set});
std.io.read_text(h, 5)
std.io.close(h)
```

- A file handle is a resource object whose underlying pointer is not printable; printing it displays `<file: path>`;
- Copying a handle shares the same underlying file; closing one affects all copies;
- `std.io.read_all(h)` reads all remaining content, and `std.io.read(h, n)` reads at most n bytes;
- `options.whence` for `std.io.seek`: `0` beginning of file, `1` current position, `2` end of file;
- Continuing to read or write after closing throws the structured error `io.closed`;
- `std.io.read_text` reports an error if decoding produces a NUL byte; for raw binary reads use `std.io.read` / `std.io.read_all`;
- Handles left unclosed at the end are closed when the process exits.

### Encapsulating File Objects with dict + Closures

The current language has no method binding, but an interface-like object can be implemented with a dict + closures:

```text
func open_file(path) {
  let h = std.fs.open(path, std.fs.OpenMode.Read);

  func read(n) { return std.io.read(h, n); }
  func seek(n) { return std.io.seek(h, n, {"whence": std.io.SeekWhence.Set}); }
  func close() { return std.io.close(h); }

  return {"read": read, "seek": seek, "close": close};
}

let f = open_file("data.txt");
f["read"](10)
f["close"]()
```

The underlying file resource uses the generic native userdata lifecycle management; the upper-layer object interface can be extended in the language itself without modifying the built-in implementation.

File functions can access any path the process has permission to access and should only be used in trusted scripts.

### Characters, Bytes, and Encoding

`char` represents a Unicode scalar value and uses single-quoted literals:

```text
'a'
'你'
'\n'
'\u0041'
'\u{1F600}'
```

- `('a').length() == 1`;
- String indexing and `for ... in` over a string return `char`;
- `int('A') == 65`, `str('A') == "A"`, `char(65) == 'A'`;
- `char` can implicitly convert to `int` (code point); converting `int` to `char` must use `char(i)`, out of range or surrogate area reports an error;
- `int` can implicitly convert to `float`; converting `float` to `int` uses `int(x)`, truncating toward zero (C language default semantics);
- `char` can be concatenated with strings: `'a' + "bc"`;
- `std.bytes.from_char(c)` / `std.bytes.to_char(b)` convert between UTF-8 byte sequences and `char`; `char(b)` accepts only ASCII bytes `0..127`, and multi-byte non-ASCII UTF-8 must be decoded as a complete sequence with `std.bytes.to_char`;
- JSON encodes it as a single-character string;
- Empty, multi-character, surrogate area, and values above `0x10FFFF` report an error.

#### Byte value byte

`byte` represents an unsigned byte value in `0..255`:

```text
byte(0)
byte(65)
byte(255)
let b: byte = 255;
b += 10;                // 9, overflow truncates to the low 8 bits
```

The valid domain of the `byte` type is always the full `0..255` (`byte(0)`..`byte(255)` and `bytes[i]` are all valid). `b'...'` is a separate **ASCII byte-character literal** form: only its character content must be a single valid ASCII character (`0x00..0x7F`) or one of the specified escapes, and this does not restrict the `byte` type itself to ASCII; use `byte(128)`..`byte(255)` for bytes `0x80..0xFF`.

- ASCII byte-character literals can be written as `b'A'` (evaluates to type `byte`, value 65), supporting `b'\n'`, `b'\t'`, `b'\r'`, `b'\0'`, `b'\\'`, `b'\''`, and `b'"'`; `b'...'` allows only a single valid ASCII character (`0x00..0x7F`) or those escapes—empty, multi-character, non-ASCII, and `\x` / `\u` escapes report errors, and a literal may be used as a `char` rvalue; `0x80..0xFF` cannot be written as `b'...'` and must be represented with `byte(x)` / byte operations; `b` remains an ordinary identifier unless immediately followed by `'`;
- Where a `byte` is expected, integer literals in `0..255` can be written directly; out of range reports an error, and non-literal `int` still uses explicit `byte(int)` conversion;
- Assigning `byte` to `int` allows implicit conversion (result is `int`); assigning `int` to `byte` must go through `byte(x)`, negative or outside `0..255` reports an error;
- Converting `byte` to `char` must be explicit with `char(b)`, and only ASCII bytes `0..127` are valid (a single non-ASCII byte is not a complete UTF-8 character and reports `char() byte is not an ASCII character`; this is the UTF-8 single-byte rule, not an invalidity of the `byte` type—`byte(128..255)` remains valid, can be converted by code point with `char(int(b))`, and complete multi-byte sequences are decoded with `char(bytes)` / `std.bytes.to_char`); an ASCII byte-character literal `b'...'` may be used directly as an rvalue in `char` contexts (variables, parameters, return values, struct fields, etc.); converting `char` to `byte` must go through `byte(c)`, code point above `0..255` reports an error; `char(byte)` can also construct explicitly;
- `int(byte)` retrieves `0..255`; `byte(int)` out of range reports an error;
- Supports all `int` operators; `byte` with `byte` operates as 8-bit unsigned numbers and truncates on overflow, `byte` mixed with `int` promotes to `int`, `byte` mixed with `float` promotes to `float`;
- Compound assignment and `++ --` write the result back to the `byte` lvalue and truncate, e.g. `b += 1`; ordinary `b + 1` is `int`;
- When the left operand is `byte`, the shift count is `0..7`; when it is `int`, `0..63`;
- `byte` can be used as a dict key or a `switch` value;
- JSON encodes it as an integer;
- `bytes[i]` / `std.bytes.get` return `byte`.

#### Binary buffer

Text strings are handled as UTF-8 and cannot store arbitrary bytes. Binary data uses the separate `bytes` type:

```text
std.bytes.from_string(text)        → bytes (copy)
std.string.as_bytes(text)          → bytes (read-only view, shares underlying UTF-8 storage)
std.bytes.to_string(bytes)         → string
std.bytes.length(bytes)            → int
std.bytes.get(bytes, index)        → byte
std.bytes.slice(bytes, start[, length]) → bytes
std.bytes.view(bytes, start[, length])  → bytes (read-only view, shares underlying buffer, no copy)
std.bytes.concat(a, b)             → bytes
std.bytes.hex(bytes)               → hexadecimal string
std.bytes.from_hex(text)           → bytes
std.bytes.to_int(bytes, size, byteorder: std.bytes.ByteOrder[, offset[, signed]]) → int
std.bytes.from_int(value, size, byteorder: std.bytes.ByteOrder) → bytes
std.fs.read_bytes(path[, options])         → bytes
std.fs.write_bytes(path, bytes[, options])  → int, overwrite
std.fs.append_bytes(path, bytes[, options]) → int, append
std.io.read(handle, max_bytes[, options])   → bytes / null
std.io.read_all(handle[, options])          → bytes
std.io.write(handle, bytes[, options])      → int
bytes[index]                       → byte
bytes[index] = byte               // also accepts an int in 0..255
```

`std` is visible by default; an explicit `import std;` also works.

Example:

```text

let b = std.bytes.from_hex("00ff10");
std.bytes.length(b)                  → 3
std.bytes.hex(b)                     → "00ff10"
std.bytes.get(b, 1)                  → 255
std.bytes.hex(std.bytes.slice(b, 1, 2)) → "ff10"

let c = std.bytes.from_string("abc");
c[1] = 255;
std.bytes.hex(c)                     → "61ff63"

std.bytes.to_int(std.bytes.from_hex("78563412"), 4, std.bytes.ByteOrder.Little)
                                     → 305419896
std.bytes.to_int(std.bytes.from_hex("78563412"), 4, std.bytes.ByteOrder.Big)
                                     → 2018915346
std.bytes.to_int(std.bytes.from_hex("ffff"), 2, std.bytes.ByteOrder.Little, 0, true)
                                     → -1
std.bytes.hex(std.bytes.from_int(305419896, 4, std.bytes.ByteOrder.Little))
                                     → "78563412"
std.bytes.hex(std.bytes.from_int(-1, 2, std.bytes.ByteOrder.Little))
                                     → "ffff"
```

Rules:

- `bytes` can store arbitrary bytes, including `0x00`; length is determined by the byte count;
- Printing `bytes` directly displays `<bytes: N>` and does not write raw binary to the terminal; when you need to inspect the content use `std.bytes.hex`;
- `std.bytes.length`, `std.bytes.get`, `std.bytes.slice`, indexing, and `std.io.seek` all use **byte indices**, not UTF-8 code points;
- `bytes[i]`, `std.bytes.get(bytes, i)`, and `for` iteration all return `byte` (`0..255`); index assignment accepts `byte` or an `int` in `0..255`, out of bounds reports an error; compound assignment / `++` on `bytes[i]` truncates and wraps as `byte`;
- `std.bytes.slice`'s `start` / `length` cannot be negative; out of bounds is truncated; `std.bytes.view(bytes, start[, length])` / `bytes.view(start[, length])` returns a read-only bytes view sharing the underlying buffer without copying; `start` / `length` cannot be negative and out-of-bounds values are truncated; reads (length, indexing, `get` / `find` / `to_string` / `to_int`, etc.) do not materialize a copy, writes detach via COW, and modifying an unmaterialized read-only view reports `cannot modify read-only bytes`; suitable for lexical scanning and zero-copy slicing;
- `std.bytes.from_hex` only accepts an even number of hexadecimal digits, either case;
- `std.bytes.to_int`'s `size` is 1..8, and `byteorder` uses `std.bytes.ByteOrder.Little` / `std.bytes.ByteOrder.Big`;
- `std.bytes.to_int`'s `offset` defaults to 0, `signed` defaults to `false`; if `offset + size` exceeds the buffer it reports an error and does not silently truncate;
- `std.bytes.to_int(..., signed = true)` interprets as two's complement; an unsigned 64-bit value above the `int64` maximum reports an error;
- `std.bytes.from_int`'s `size` is 1..8; the value can fall between the signed lower bound and the unsigned upper bound, and is encoded in the low `size` bytes;
- Negative numbers are written using two's complement, for example `std.bytes.from_int(-1, 2, std.bytes.ByteOrder.Little)` gives `ff ff`;
- `std.bytes.to_string` requires the content to be valid UTF-8 and contain no NUL, otherwise it reports an error;
- `std.fs.read_bytes` / `std.fs.write_bytes` / `std.fs.append_bytes` do not perform text NUL checks; write functions return the number of bytes actually written;
- `std.io.read_all(h)` reads all remaining content, `std.io.read(h, n)` reads at most n bytes;
- `std.string.as_bytes(s)` returns a read-only bytes view: shares the underlying string storage and does not copy character data; strings without storage fall back to a read-only copy. Suitable for read-only byte scenarios such as lexical scanning; when modification is needed first use `std.bytes.from_string(s)` to get an independent copy;
- `bytes` is a value type; assignment and copying both copy the content.

#### Encoding conversion

See [encoding.md](encoding.md) for design notes.

`std.encoding` performs explicit transcoding between `bytes` and UTF-8 `string`:

```text
std.encoding.decode(bytes, encoding[, errors])  → string
std.encoding.encode(string, encoding[, errors]) → bytes
std.encoding.supports(encoding)                 → bool
std.encoding.error_mode(text)                   → ErrorMode
```

Supported encodings:

```text
utf-8  ascii  latin-1  windows-1252
utf-16le  utf-16be  utf-16
utf-32le  utf-32be  utf-32
gbk / cp936
gb18030
```

`errors` is `std.encoding.ErrorMode`:

```text
std.encoding.ErrorMode.Strict   default; illegal sequences or unrepresentable characters report an error
std.encoding.ErrorMode.Replace  decode replaces with U+FFFD; encode replaces with "?"
std.encoding.ErrorMode.Ignore   skips illegal sequences or unrepresentable characters
```

Dynamic strings are converted with `std.encoding.error_mode("strict" / "replace" / "ignore")`.

Example:

```text

let s = std.encoding.decode(std.bytes.from_hex("d6d0b9fa"), "gbk");
print(s);                                      // 中国

print(std.bytes.hex(std.encoding.encode("中国", "gbk")));
                                               // d6d0b9fa

print(std.bytes.hex(std.encoding.encode("€", "gbk")));
                                               // 80

print(std.bytes.hex(std.encoding.encode("€", "gb18030")));
                                               // a2e3

std.encoding.supports("gbk")                   // true
std.encoding.supports("gb18030")               // true
```

Rules:

- GBK and GB18030 use built-in tables and do not depend on iconv or Windows code pages;
- `0x80` in `gbk` decodes to `€`; `€` in `gb18030` is `A2 E3`;
- `std.encoding`'s `utf-16` / `utf-32` require a BOM; explicit byte order versions do not automatically handle BOM;
- `utf-16` / `utf-32` encoding fixedly outputs BOM + little-endian;
- When the decoding result contains `U+0000` it always reports an error, because `string` cannot store embedded NUL;
- `std.bytes.to_string` remains a strict UTF-8 shortcut and does not participate in GBK / GB18030 conversion.

#### Unicode normalization

See [unicode.md](unicode.md) for design notes.

`std.unicode` provides explicit NFC / NFD / NFKC / NFKD normalization:

```text
std.unicode.normalize(text, form: std.unicode.NormalizationForm) → string
std.unicode.is_normalized(text, form: std.unicode.NormalizationForm) → bool
std.unicode.normalization_form(text)   → std.unicode.NormalizationForm
std.unicode.version()                  → string
```

`form` uses `std.unicode.NormalizationForm.Nfc` / `Nfd` / `Nfkc` / `Nfkd`;
configuration strings are converted via `std.unicode.normalization_form("nfc" / "nfd" / "nfkc" /
"nfkd")`, case-insensitive. The underlying implementation uses vendored
`utf8proc` 2.10.0, with Unicode version 16.0.0.

Example:

```text

let decomposed = std.encoding.decode(std.bytes.from_hex("65cc81"), "utf-8");
let composed = std.unicode.normalize(decomposed, std.unicode.NormalizationForm.Nfc);
std.bytes.hex(std.encoding.encode(composed, "utf-8"))  // c3a9

std.unicode.is_normalized(decomposed, std.unicode.NormalizationForm.Nfc)       // false
std.unicode.is_normalized(composed, std.unicode.NormalizationForm.Nfc)         // true

let circled = std.encoding.decode(std.bytes.from_hex("e291a0"), "utf-8");
std.unicode.normalize(circled, std.unicode.NormalizationForm.Nfkc)             // "1"
std.unicode.version()                              // "16.0.0"
```

Rules:

- Normalization only happens when `std.unicode.normalize` is explicitly called;
- String comparison, concatenation, indexing, and `len` do not automatically normalize;
- Identifiers are normalized by NFC, not NFKC;
- Input must be a valid UTF-8 `string`, and output remains valid UTF-8;
- Normalization does not produce embedded NUL.

#### Case conversion and case folding

```text
std.string.to_lower(text)              → string
std.string.to_upper(text)              → string
std.unicode.casefold(text)             → string
```

`to_lower` / `to_upper` use Unicode **default full case mapping** (locale-independent),
for display; `casefold` is **full case folding**, for case-insensitive comparison.

```text

std.string.to_lower("ABC")        // "abc"
std.string.to_upper("ß")          // "SS"
std.string.to_upper("Straße")     // "STRASSE"
std.string.to_upper("ﬁ")          // "FI"
std.string.to_lower("İ")          // "i" + U+0307
std.string.to_lower("ΟΣ")         // "ος" (word-final ς)
std.string.to_lower("ΟΣΑ")        // "οσα"

std.unicode.casefold("Straße")    // "strasse"
std.unicode.casefold("STRASSE")   // "strasse"
std.unicode.casefold("ς")         // "σ"
```

Rules:

- Full mapping allows `1 → N`; the output length may differ from the input;
- The mapping is **lossy and irreversible**: `to_upper("ß") == to_upper("ss")`,
  and `to_lower(to_upper("ß")) == "ss"` rather than `"ß"`;
- Do not use them for case-insensitive comparison: `"Straße"` and `"STRASSE"` are still not equal after conversion;
- Comparison should first apply NFC, then `casefold`, then compare;
- `casefold` results may likewise grow longer; use only for comparison and lookup, do not display directly;
- Both reject invalid UTF-8, and neither performs normalization as a side effect.

### Native tensor and numerical computing

`tensor` is Ski's **native built-in vector/matrix value type** (not an external library object), and follows COW value semantics by default:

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

- **Division of labor between scalars and dtypes**: general scalars are only 64-bit `int` and double-precision `float` (plus the `byte` / `char` semantic types); when compact storage, SIMD, and hardware interop are needed, explicitly choose a dtype on `tensor`: `i8` / `i16` / `i32` / `i64`, `u8` / `u16` / `u32`, `f16` / `bf16` / `f32` / `f64`, `complex64` / `complex128`;
- **shape / stride / view**: `slice`, `transpose`, etc. share view storage; `reshape` / `contiguous` / `astype` follow explicit layout rules; writes return a new tensor and do not modify the input (when in-place updates are needed use `*_in_place` methods or `*_assign` kernels);
- **Elementwise / reduction / matrix and linear algebra**: `std.tensor` provides elementwise operations, comparison, reduction, and broadcasting; `std.linalg` provides Vector / Matrix, LU / det / solve / inverse, QR / SVD / Eigh / Cholesky / lstsq, etc.;
- **SIMD and optional backends**: contiguous `f32` / `f64` and similar paths use AVX2 / NEON and thread chunking; OpenBLAS / LAPACK serve as optional host-op plugins (`std.tensor.set_backend` binds explicitly and does not affect default semantics);
- **AI training/inference primitives**: `std.nn` provides forward-only neural network math and lightweight layers, `std.grad` provides reverse-mode automatic differentiation based on an explicit Tape, and `std.train` provides lightweight dataset/batch composition;
- **GPU / device evolution**: device query/selection interfaces already exist; future GPU support is integrated through `tensor` carrying device information and vendor-neutral device backend plugins (`ski_device_backend` C ABI), while CPU remains the default backend and bytecode stays portable; when no device is enabled, requesting a device reports an explicit error rather than silently falling back.

For the full API see the `std.tensor` / `std.linalg` / `std.nn` / `std.grad` chapters of the [Standard Library Guide](stdlib.md).

### Regular expressions

```text
std.regex.match(pattern, text[, flags])       → bool (full-string match)
std.regex.search(pattern, text[, flags])      → dict / null
std.regex.find_all(pattern, text[, flags[, limit]]) → list
std.regex.replace(pattern, text, replacement[, flags]) → string
std.regex.split(pattern, text[, flags])       → list
```

Example:

```text

std.regex.match(r"a+", "aaa")                 // true
std.regex.match(r"abc", "ABC", "i")           // true
std.regex.match(r".", "你", std.regex.Flag.Unicode) // true
std.regex.match(r"\p{L}+", "中文", std.regex.Flag.Unicode) // true

let m = std.regex.search(r"(a+)(b)", "xxaaabyy");
m["text"]                                     // aaab
m["start"]                                    // 2
m["groups"]                                   // [aaa, b]

let u = std.regex.search(r"(\p{L}+)", "123中文456",
                         std.regex.Flag.Unicode);
u["text"]                                     // 中文
u["start"]                                    // 3 (code point offset)
u["end"]                                      // 5 (code point offset)

let named = std.regex.search(r"(?<year>\d{4})-(?<month>\d{2})",
                             "on 2026-12-16");
named["named"]["year"]                        // 2026
named["named"]["month"]                       // 12

std.regex.replace(r"(a+)", "xxaaabyy", "[$1]") // xx[aaa]byy
std.regex.replace(r"(?<name>[a-z]+)", "one two", func(m) {
  return std.string.to_upper(m["named"]["name"]);
})                                             // ONE TWO
std.regex.split(",", "a,b,c")                  // [a, b, c]
```

Rules:

- Uses PCRE2 regex syntax, compatible with common ECMAScript usage; raw strings `r"..."` are recommended for regexes/paths (no escaping; write double quotes as `""`); Unicode code point escapes use `\x{...}` (such as `\x{4f60}`), not `\uXXXX`;
- `flags` can be the string `"imu"` or typed `std.regex.Flag.Caseless` / `Multiline` / `Unicode`, or a `set<Flag>` combined with `Flag.Caseless | Flag.Multiline`; typed flags map to `i`/`m`/`u`;
- Without `u`, matching is by UTF-8 bytes, and `start` / `end` of `search` / `find_all` are byte offsets;
- With `u`, matching is by Unicode code points, supporting `\p{...}`, Unicode character classes, and Unicode case folding; `start` / `end` are code point offsets; `u` mode requires the pattern and text to be valid UTF-8;
- `search` / `find_all` return `{text, start, end, groups}`; when the pattern contains named capture groups `(?<name>...)`, an additional `named` dictionary is included; named groups that did not participate in the match have value `null`; when there are no named groups, the result does not contain a `named` key;
- `replace`'s replacement argument can be a string (supporting `$1` / `${1}` references to capture groups), or a `func(match) -> string` callback; the callback receives the same match dict as `search`, returning a non-string reports an error;
- Compiled regexes are cached thread-locally by `(pattern, flags)` (up to 64 entries); callers do not need to cache manually;
- Invalid regexes report a runtime error.

### Time, random numbers, and UUID

```text
std.time.now()                    → Unix seconds
std.time.now_ms()                 → Unix milliseconds
std.time.monotonic_ms()           → in-process monotonic milliseconds
std.time.utc_offset()             → local timezone offset in seconds
std.time.format(ts[, format[, utc]]) → string
std.time.parse(text[, format[, utc]]) → int
std.time.sleep(ms)                → null

std.random.seed(n)
std.random.int(min, max)          → inclusive integer
std.random.float()                → [0, 1)
std.random.bytes(n)               → bytes
std.random.choice(list)
std.random.shuffle(list)          → new list
std.random.uuid()                 → UUID v4 string
```

The default time format is `%Y-%m-%d %H:%M:%S`, and local time is used by default; passing `true` as the
third argument uses UTC.

### Base64, URL, and hashing

```text
std.encoding.base64_encode(bytes) → string
std.encoding.base64_decode(string) → bytes
std.encoding.url_encode(string) → string
std.encoding.url_decode(string) → string

std.crypto.sha256(data)            → lowercase hex
std.crypto.hmac_sha256(key, data)  → lowercase hex
```

`sha256` / `hmac_sha256` accept `string` or `bytes`. `url_decode` treats `+`
as a space and validates that the decoded result is valid UTF-8.

### Directories, paths, and compression

```text
std.fs.exists(path)                 → bool
std.fs.listdir(path[, options])     → list<string>
std.fs.mkdir(path[, options])       → bool
std.fs.remove(path[, options])      → bool
std.fs.rename(old, new[, options])
std.fs.stat(path[, options])        → dict
std.fs.cwd()
std.fs.chdir(path)
std.fs.mkdtemp([options])           → string
std.fs.copy(src, dst[, options])    → int
std.fs.which(name)                  → string | null
std.fs.glob(pattern[, options])     → list<string>
```

Path string handling uses the embedded package `std.path` (not a C++ builtin module and not listed in the builtin function registry):

```text
import std;
import std.path;

path.POSIX / path.WINDOWS / path.HOST  // std.path.Style constants
path.style()                           → std.path.Style
path.style_name(style)                 → "posix" | "windows" | "host"
path.style_from_string(text)           → std.path.Style
path.parse(text, options = {})         → dict
path.join(parts, options = {})         → string, parts is a list of path segments
path.normalize(text, options = {})     → string
path.is_absolute(text, options = {})   → bool
path.is_relative(text, options = {})   → bool
path.resolve(base, text, options = {}) → string
path.absolute(text, options = {})      → string, options.cwd required
path.relative(from, to, options = {})  → string
path.basename(text, options = {})      → string
path.dirname(text, options = {})       → string
path.extname(text, options = {})       → string
path.stem(text, options = {})          → string
path.with_ext(text, extension, options = {}) → string
path.equals(a, b, options = {})        → bool
path.to_posix(text, options = {})      → string
path.to_windows(text, options = {})    → string
path.sep(options = {})                 → "/" | "\\"
path.delimiter(options = {})           → ":" | ";"
```

`options` is the final optional dict: `style` defaults to `path.HOST`, and you can explicitly pass
`path.POSIX` / `path.WINDOWS`; it does not auto-detect the style from the input string; `cwd` is only for
`path.absolute` and must explicitly provide an absolute path, for example
`path.absolute("x", {"cwd": std.fs.cwd()})`. Example:
`path.join(["a", "b"], {"style": path.WINDOWS})` gives `"a\\b"`.
The host-native `std.fs.path_*` and `path.AUTO` / `path.detect` / `path.join_list`
have all been removed.

- `std.fs.mkdtemp` creates a unique directory under the system temp directory; `options.prefix` cannot contain path separators;
- `std.fs.remove` passing `{"recursive": true, "missing_ok": true}` can delete recursively and treat nonexistent as success;
- `std.fs.copy` returns the number of bytes copied; directory copying requires `{"recursive": true}`, and whether a file destination is overwritten is controlled by `overwrite`;
  if the destination is a directory, it copies to `dst/src_name`;
- `std.fs.which` searches for an executable according to the current thread's `PATH`; on Windows it tries `PATHEXT`;
  returns `null` if not found;
- `std.fs.glob` by default only supports `*` / `?` in the last path segment, and returns sorted absolute paths;
  passing `{"recursive": true}` supports `**`;
- `std.fs.mkdir` passing `{"recursive": true}` can create directories recursively; a boolean positional argument is invalid.

`std.fs.cwd` / `std.fs.chdir` is a thread-local working directory: relative-path `std.fs` operations, `std.fs.open` / file reads and writes, `std.process.spawn_command` / `std.process.run_command` / `std.process.command` use the current thread's working directory by default; it does not change the process-level OS cwd. New threads inherit the creating thread's working directory at startup.

std.compress.gzip(bytes)          → bytes
std.compress.gunzip(bytes)        → bytes
std.compress.zlib(bytes)          → bytes
std.compress.unzlib(bytes)        → bytes
std.compress.deflate(bytes)       → bytes
std.compress.inflate(bytes)       → bytes
```

`std.fs.stat` returns:

```text
{"kind": std.fs.FileKind, "size": int, "mtime_ns": int}
```

Compression functions require zlib enabled at build time; when not enabled, calling them reports `zlib support is disabled`.

Binary file reading and writing:

```text
let h = std.fs.open("data.bin", std.fs.OpenMode.ReadUpdate);
std.io.seek(h, 8, {"whence": std.io.SeekWhence.Set});
std.io.write_all(h, std.bytes.from_hex("00ff"));
std.io.seek(h, 0, {"whence": std.io.SeekWhence.Set});
std.bytes.hex(std.io.read_all(h, {"limit": 16}))
std.io.close(h)
```

Reading fixed-width integers:

```text
let h = std.fs.open("data.bin", std.fs.OpenMode.Read);
let magic = std.bytes.to_int(std.io.read_exact(h, 4), 4, std.bytes.ByteOrder.Big);
let length = std.bytes.to_int(std.io.read_exact(h, 4), 4, std.bytes.ByteOrder.Little);
std.io.close(h);
```

## Part 4: Concurrency and Processes

Goal: Understand the boundaries and usage of fibers/tasks, thread Channels, environment variables, and external commands.

Ski's fibers are **stackful coroutines**: each fiber has its own call stack, and suspend/resume can happen at arbitrary call depth in ordinary functions (including inside higher-order functions, callbacks, decorators, and standard library helper functions), **requiring no async function coloring or state machine rewriting**. Asynchronous I/O is advanced by an event loop, and when a task suspends it does not block the OS thread.

### launch, await, and `std.task.wait!`

Waiting for a task uses the built-in macro `std.task.wait!` (`std.task.wait!(t)` or `std.task.wait! t`,
which expands to `t.wait()`); a bare `wait` is just an ordinary identifier. `launch` / `await` are still
expression-start contextual keywords, not global reserved words.

`launch f()` creates a new task and immediately returns `task<T>`; `std.task.wait!(t)` is equivalent to `t.wait()`;
`await f()` is equivalent to `std.task.wait!(launch f())`, starting the call and waiting immediately:

```ski

func work(n) {
  std.task.sleep(10).wait();
  return n * 2;
}

let t = launch work(21);
let value = std.task.wait!(t); // equivalent to t.wait(), can also write std.task.wait! t
let same = await work(21);  // start then immediately wait
print(value + same);
```

Rules:

- `launch` / `await` are recognized at expression-start positions: at the beginning of a statement, after `=`, `return`,
  `yield`, `(`, `[`, `{`, `,`, `:` and binary operators; after `.` they are still ordinary names. For example:

  ```ski
  d = await f();
  int(await f());
  (await f()).xxx;
  ```

- `await` requires a call expression after it; for an existing task write `std.task.wait!(t)`; `await t` reports an error;
- `await(f())` is the prefix form; to call a variable with the same name write `(await)(f())`;
- `launch` and `await` apply to the complete call chain following them, and postfix has higher precedence:
  `launch make().get()` launches `make().get()`, and `await f().xxx` is
  `await (f().xxx)`; to await first and then access a field write `(await f()).xxx`;
- `await f() on error(e) { ... }` is equivalent to `std.task.wait!(launch f()) on error(...)`,
  and the handler covers failure inside the task; `launch f() on error(...)` still only covers the launch call and emits a warning;
- `std.task.wait!` does not accept a timeout argument; for a timeout write `t.wait(ms)` or
  `std.task.wait(t, ms)`;
- `t.try_wait()` returns `result<T, error>`, allowing you to inspect the result without throwing;
- `std.task.select(tasks[, timeout_ms])` waits for the first completed task and returns `{index, ok, value|error}` or a timeout `{index: -1, timeout: true}`; it does not cancel the other tasks;
- `std.*_async` are ordinary functions that return the sync version's value type; when called directly inside a stackful fiber they can suspend the current fiber at arbitrary call depth; at top level use `await` / `launch` to enter a fiber; calling directly outside a fiber reports `async.requires_fiber`;
- Embedded hosts and the standard library follow the same async convention: interfaces that need a result or may fail use `*_async`, called via
  `await` / `launch`; one-way fire-and-forget delivery interfaces use `post_*`, which when called directly enqueue immediately
  without using `launch` / `await` and return no completion result; enqueue failure reports synchronously. The `post` in `std.http.post_async`
  is the HTTP method name and is still awaited as `*_async`.

### Threads, Channels, and Concurrency

```text
std.thread.Channel(capacity) -> (parent_endpoint, child_endpoint)
std.thread.Channel.unbounded() -> (parent_endpoint, child_endpoint)
std.thread.Message.from(payload[, handles]) -> message

endpoint.send(message)
endpoint.try_send(message) -> bool
endpoint.recv([timeout_ms]) -> message | null
endpoint.try_recv() -> {"ok": bool, "closed": bool, "value": message?}
endpoint.close_send()
endpoint.close_recv()
endpoint.close()

endpoint.child / endpoint.peer -> endpoint
endpoint.closed
endpoint.send_closed
endpoint.recv_closed
endpoint.capacity
endpoint.length
endpoint.waiters
endpoint.send_waiters
endpoint.recv_waiters
endpoint.total_sends
endpoint.total_recvs
endpoint.send_timeouts
endpoint.recv_timeouts
endpoint.stats -> dict
```

- `Channel` returns a pair of directed endpoints; each lane is independent: `parent.send` sends to `child.recv`,
  and `child.send` sends to `parent.recv`;
- `capacity >= 1` is a bounded queue; `capacity == 0` is rendezvous; `capacity == -1`
  is an unbounded queue; `Channel.unbounded()` is equivalent to `Channel(-1)`;
  old names `Channel.bounded(n)` / `Channel.new(n)` / `unbounded_channel()` have been removed;
- Channel only accepts `std.thread.Message`;
- `Message.from` shares the payload (COW); subsequent writes by the sender detach and do not affect the message;
- payload supports scalars, `error` / `result`, `list` / `dict`, `deque` / `set`, `heap`, `struct` / `enum` (including `lru` in ordinary struct form); the comparator transfers with the payload, and non-transferable special values such as functions still cannot be placed in `lru` fields;
- `handles` is a dict from string to thread handle, currently supporting `thread_endpoint`;
- `send` writes to the local out lane and blocks when the queue is full; under rendezvous (capacity 0) it blocks until the peer receiver waits;
  `try_send` does not block and returns `false` when there is no space/no receiver;
- `recv` reads the local in lane and blocks when the queue is empty; returns `null` when closed and drained;
- `recv(timeout_ms)` throws an error on timeout;
- `close_send` closes the out lane, `close_recv` closes the in lane, `close` closes both; idempotent,
  preserves unread messages in the queue, and wakes all waiters;
- endpoint send/recv/select in a fiber suspend/wake via event loop async wake;
  non-fiber contexts use OS thread waits;
- waiters wake in FIFO order (OS thread waiters take priority over fiber waiters);
- `std.thread.select` uses a round-robin starting point to avoid starvation from a fixed order;
- `waiters` / `send_waiters` / `recv_waiters` return the current waiter count;
- `total_sends` / `total_recvs` / `send_timeouts` / `recv_timeouts` are cumulative statistics;
- `stats` returns a dict containing the above fields;
- Static types: `Channel` returns `pair<thread_endpoint, thread_endpoint>`, and endpoints can be assigned to
  `endpoint`; `pool.submit` returns `thread_future`, assignable to `job`; `Message.from`
  returns `thread_message`, and the spawn family returns `thread`.

Example:

```ski

let ends = std.thread.Channel(2);
let parent = ends[0];
let child = ends[1];
let msg = std.thread.Message.from({"x": 1});
parent.send(msg);

let r = child.try_recv();
print(r["value"].payload["x"]);
print(parent.stats["total_sends"]);

parent.close();
```

Unbounded and rendezvous:

```ski
let a = std.thread.Channel.unbounded();   // each lane capacity == -1
let b = std.thread.Channel(0);            // send waits for recv
```

#### Thread pool

```text
std.thread.pool(size, script[, options]) -> pool

pool.submit(value[, timeout_ms]) -> future
future.wait([timeout_ms]) -> {"ok": bool, "value"?: any, "error"?: error}
future.try_wait() -> {"ok": bool, "closed": bool, "canceled"?: bool, "value"?: payload}
future.cancel() -> bool

pool.close()
pool.join()
pool.stats() -> dict
```

`options`:

```text
entry         default "handle"
queue         default 1024; positive integer or "unbounded"
restart_limit default 0; number of restarts after a worker exits abnormally
worker_vm     default false; when enabled workers use VM/JIT (concurrent stress/TSAN verified)
```

The worker script exports `handle(payload)`:

```ski
# worker.ski
func handle(payload) {
    return {"n": payload["n"] * 2};
}
```

Usage:

```ski

let pool = std.thread.pool(2, "worker.ski");
let f1 = pool.submit({"n": 21});
let f2 = pool.submit({"n": 5});
let r1 = f1.wait();
let r2 = f2.wait();
print(r1["value"]["n"]);
print(r2["value"]["n"]);
pool.close();
pool.join();
```

Rules:

- Each worker is an independent runtime that loads the script once and loops processing jobs;
- When `handle` throws, it returns `{"ok": false, "error": ...}` and the worker continues;
- Worker return values must be data-only; generators / userdata / function values etc. return an error;
- When a worker has an uncaught native exception, the current job's future returns `error("thread.worker_crashed", ...)`;
- When `restart_limit > 0`, abnormally exited workers are restarted, at most that many times;
- After all workers die, new `submit` reports `thread.pool_failed`;
- `pool.submit` shares the validated payload (containers COW, string/bytes share underlying buffer), detaching on write; `submit(value, timeout_ms)` throws `thread.timeout` on timeout;
- `future.cancel()` closes the result channel; subsequent `wait()` throws `thread.cancelled`, and `try_wait()` returns `canceled: true`; queued jobs that have not started are skipped by workers, and currently executing jobs cannot be interrupted;
- `pool.close()` stops accepting new jobs, and workers exit after draining;
- `pool.join()` waits for worker threads to finish;
- `stats()` returns `size/workers/ready/alive/dead/restarts/restart_limit/submitted/completed/failed/active/queued`;
- Supports creating pools/spawns at the top level of imported modules; the parser releases the parse lock when evaluating top-level statements, allowing workers to parse entry scripts within that window.

#### Single thread

```text
std.thread.spawn_script(script, message[, options]) -> thread
std.thread.spawn_source(source, message[, options]) -> thread
std.thread.spawn_function(function, message) -> thread
std.entry.encode(function) -> bytes
std.entry.encode_value(value) -> bytes
std.entry.decode_value(bytes) -> value
std.thread.spawn_entry(bytes, message) -> thread

Old name `std.thread.spawn` has been removed; use `spawn_script` instead.

thread.join([timeout_ms]) -> {"ok": bool, "value"?: any, "error"?: error}
thread.detach()
thread.is_alive() -> bool
thread.cancel() -> bool
thread.id
```

`options`:

```text
entry     default "main"
```

`spawn_source` directly accepts script text, internally writes it to a temporary file in the current thread's working directory, and deletes it after the child thread finishes parsing; relative imports resolve against the current thread's cwd, and the source is still re-parsed in the child thread. When reusing BytecodeIr/bytecode, use `func` or `std.thread.spawn_function`.

BytecodeIr entry:

```ski
func worker(ctx) {
    return {"v": ctx.payload["n"] + 1};
}

let t = std.thread.spawn_function(worker, std.thread.Message.from({"n": 4}));
```

- `Message.from` payload allows `heap`, including heaps inside containers; the heap comparator must be a self-contained function:
  captures no closure, defines no nested functions, and uses only parameters / `std.*`; it cannot reference user globals or non-`std.*` imports;
- heap is a persistent data structure, sharing a read-only structure across thread/process entry; payload still does not allow standalone function values;
- `std.thread.pool` submit payloads and thread return values likewise support heap.

- Any function satisfying the entry signature can be used as a thread entry, with no extra declaration marker needed;
- The entry signature requires a fixed single parameter; nested functions and `defer` can be used inside the entry; captured upvalues are snapshotted by value as data-only at spawn time;
- The function body is compiled into immutable BytecodeIr in the parent thread, and the child thread clones it and executes via VM without parsing source again;
- The function body can use parameters, language builtins, auto-injected base `std`, captured upvalues, and parent thread global data values; parent thread function values are passed as BytecodeIr, recursively carrying their captured values and dependent global data/functions;
- Nested functions and `defer` are passed as BytecodeIr/declaration metadata, and the child thread re-captures local variables on its own stack frames; user `import`s are loaded in the parent thread and namespace snapshots are passed to the child thread, which reuses namespaces via path seeds so module source no longer needs to exist; module exports must be transferable under the data/function rules;
- `std.thread.spawn_function` can directly accept a qualifying ordinary function as a low-level BytecodeIr entry;
- `std.entry.encode(fn)` serializes the entry and dependency graph (BytecodeIr, upvalues, globals, module namespaces) into `bytes`; `std.thread.spawn_entry(bytes, Message)` can deserialize and start a thread in another process:
- `std.entry.encode_value(value)` / `decode_value(bytes)` are binary codecs for data-only values (bytes, struct, enum, containers), used for cross-process pipes or files to save type-complete values;
  ```ski
  std.fs.write_bytes("entry.bin", std.entry.encode(worker));
  # Another process:
  let t = std.thread.spawn_entry(std.fs.read_bytes("entry.bin"), msg);
  ```
  Currently serializable BytecodeIr supports local `struct` / `enum` / `proto` / `impl` declarations inside the entry, nested functions, and `defer`; struct/enum field default values, struct inline methods, and impl methods are passed with declaration metadata, though default values of local method parameters are currently still limited. data values support null/bool/int/float/char/byte/string/bytes/error/result/list/dict/set/deque, struct/enum (field/variant metadata is registered with the payload; field default values, and methods with defaults/patterns/variadic parameters, data captures, and global data dependencies are also transferred; if a method captures a function/heap/namespace, it currently gives an explicit diagnostic and rejects), as well as builtin function constants. `list` / `dict` / `set` / `deque` now recursively carry nested values, so function tables, heap containers, and multi-level mixed containers can be passed across threads/processes; LRU is an ordinary struct and follows struct transfer rules, and cannot nest special values such as functions / heaps.

The thread entry receives a Message:

```ski
# thread_worker.ski
func main(ctx) {
    let signal = ctx.handles["signal"];
    signal.send(std.thread.Message.from({"x": ctx.payload["x"]}));
    return {"x": ctx.payload["x"]};
}
```

Usage:

```ski

let ends = std.thread.Channel(1);
let msg = std.thread.Message.from(
    {"x": 5},
    {"signal": ends[1]}
);

let t = std.thread.spawn_script("thread_worker.ski", msg);
let signal = ends[0].recv();
let result = t.join();

print(signal.payload["x"]);
print(result["ok"]);
print(result["value"]["x"]);
```

Rules:

- `spawn_script` returns after script loading and entry parsing complete;
- Child threads have their own runtime, eval context, and AST/function cache;
- The entry function defaults to `main` and receives one Message parameter;
- `join()` returns `{ok, value}` or `{ok:false, error}`;
- After `detach()` the thread runs and exits on its own;
- `cancel()` only sets a cooperative cancellation flag and cannot preempt a running thread;
- Child thread results must be data-only values; the return value is validated and shared by COW, and the caller detaches on write.

#### Directed endpoint pairs

Channel is the only directed model; the old shared queue and `std.thread.duplex` have been removed.
`Channel(n)` returns `(parent, child)`, and each endpoint has one in lane and one out lane:
`parent.send` sends to `child.recv`, and `child.send` sends to `parent.recv`.
`endpoint.child` / `endpoint.peer` return the peer endpoint.

```text
std.thread.spawn_script(script, message[, options]) -> thread
options: {"entry": string, "channel": int}
thread.channel -> endpoint
```

- `spawn_script`'s `options.channel` creates an endpoint pair; the child endpoint is injected into `ctx.handles["channel"]`, and the parent endpoint is accessed via `thread.channel`; `channel` takes a non-negative integer or `-1` (unbounded); the old `spawn_script_with_channel` has been removed;
- `close_send` only closes the out direction; the peer's `recv` returns `null` after draining;
- `close_recv` only closes the in direction; `closed` reflects whether either direction is closed;
- `select` accepts endpoints and uses their in direction; `broadcast` / `try_broadcast` send one copy to each endpoint's out direction in the list;
- The handle type visible to scripts is uniformly `thread_endpoint`;
- A Message handle is a weak capability; accessing it after the Endpoint is invalidated returns `thread.handle_stale`;
- `std.thread.debug_counts()` returns diagnostic counts for `messages/channels/pairs/endpoints`.

#### select / broadcast

```text
std.thread.select(endpoints[, timeout_ms]) -> dict
std.thread.try_broadcast(endpoints, message) -> dict
std.thread.broadcast(endpoints, message) -> null
```

`select` returns:

```text
{"index": 0, "value": message}
{"index": 1, "closed": true}
{"index": -1, "timeout": true}
```

Example:

```ski
let a = std.thread.Channel(1)[0];
let ends = std.thread.Channel(1);
ends[0].send(std.thread.Message.from({"v": "b"}));
let b = ends[1];

let r = std.thread.select([a, b], 1000);
print(r["index"]);
print(r["value"].payload["v"]);
```

Rules:

- Currently only `thread_endpoint` is supported; `select` takes messages from each endpoint's in lane;
- When multiple endpoints are ready at the same time, a round-robin starting point is used to avoid always selecting index 0;
- Data takes priority; closed is returned only after draining;
- `timeout_ms = 0` means no timeout;
- `try_broadcast` returns:
  ```text
  {"sent": [0, 1], "full": [], "closed": []}
  ```
- `broadcast` sends one by one, blocking; throws an error if any fails, and already sent ones are not rolled back.

#### Thread sharing and lock!

```text
std.thread.Shared(value) -> Shared<T>
shared.get() -> T
shared.load() -> T

std.thread.Locked(value) -> Locked<T>
locked.lock(fn) -> new value
locked.lock_timeout(fn, timeout_ms) -> new value
locked.get() -> value
locked.set(value)
locked.acquire([timeout_ms]) -> LockedGuard<T>
guard.value / guard.set(v) / guard.release()
locked.wait(predicate[, timeout_ms]) -> bool
locked.notify()
locked.notify_all()

lock!(locked) { ... }
lock_as!(locked, name) { ... }
```

`Shared<T>` is an immutable cross-thread shared snapshot capability, lock-free; each `get()` / `load()` yields a new private
data-only copy. `Locked<T>` is a shared data-only cell protected by an explicit lock, shared across threads in the same process;
both can be placed in `std.thread.Message.from(payload, handles)` handles to pass to other threads, or used via
`spawn_function`'s ctx.handles. Handles keep strong references in handles, and remain valid after the sender drops the original value
(Channel Endpoint still keeps weak reference/invalidation semantics). Capability handles such as `Shared` / `Locked` / Endpoint cannot be
captured directly as closure upvalues or entry globals and must be passed via `Message.handles`. The old `std.thread.mutex` has been removed.

```ski
let shared = std.thread.Shared({"items": [1, 2]});
let first = shared.get();
let second = shared.load();

let counter: Locked<int> = std.thread.Locked(0);

lock!(counter) {
  counter = counter + 1;
}
lock_as!(counter, value) {
  value = value + 10;
}

let guard = counter.acquire(1000);
guard.set(guard.value + 1);
guard.release();
```

Rules:

- `Shared<T>` takes an immutable snapshot of the data-only value at construction; `get()` / `load()` return independent copies that do not share
  values; subsequent modifications to the source value or any copy do not affect the shared snapshot or other copies;
- `Locked<T>`'s `T` must be a data-only value; construction, `set()`, and `lock(fn)` write-back all validate;
- `lock(fn)` holds the lock throughout the closure's execution (including suspension inside the closure) and writes `fn`'s return value back to the shared value;
  `lock_timeout(fn, ms)` reports `thread.mutex_timeout` on timeout;
- `lock!(m) { ... }` binds the value inside the lock to `m`, and writes back the value at block end/return; `lock_as!(m, v) { ... }`
  is used for fields/subscripts or when a renamed binding is needed; the built-in macro canonical paths are `std.sync.lock!` / `std.sync.lock_as!`;
- Non-reentrant: locking again on the same fiber/thread (including nested `lock!` / guard) throws `thread.mutex_reentrant`;
- What you get inside the lock is a copy of `T`; modifications must be written back via the closure return value or `guard.set(v)`; `get()` returns
  a copy; when `T` is a value such as struct/bytes you likewise only observe the result after write-back;
- Fiber contention parks the current fiber instead of blocking the thread; non-fiber threads block on a condition variable; there is no deadlock detection,
  and multiple locks should use a unified lock order;
- `wait(predicate[, timeout_ms])` can only be called while holding the lock: it releases the lock while waiting, reacquires the lock and then evaluates
  `predicate`, returns `true` if satisfied and `false` on timeout;
- `set()` does not automatically wake waiters; call `notify()` / `notify_all()` after changing state that the predicate depends on;
- Destroying a guard without releasing it automatically unlocks; a common pattern is `acquire()` plus `defer guard.release()`;
- `Lockable` is a default-imported structural prelude proto (any value implementing `lock(self, fn)` satisfies it),
  and can be used in `<T Lockable>` generic constraints; `Locked<T>` satisfies `Lockable` at runtime;
- `Locked<T>` is only shared between threads in the same process; cross-process mutual exclusion uses `std.ipc.shared_value` / `std.ipc.lock`.

#### Cross-process sharing and std.ipc

```text
import std.ipc;    // or use std.ipc.* directly

ipc.shared_state(path[, options]) -> SharedState
shared.load(slot) -> int
shared.store(slot, value)
shared.fetch_add(slot, delta) -> old value
shared.compare_exchange(slot, expected, desired) -> bool
shared.slots() -> list<string>
shared.close()

ipc.lock(path[, options]) -> Lock
lock.held -> bool
lock.release() -> bool

ipc.shared_value(path[, initial[, options]]) -> SharedValue
shared_value.lock(fn) -> new value
shared_value.get() -> value
shared_value.set(value)
```

```ski
import std.ipc;

let state = ipc.shared_state("/tmp/app.state", {
  "create": true,
  "slots": ["served", "stopping"]
});
state.fetch_add("served", 1);
state.close();

let guard = ipc.lock("/tmp/app.lock", {"timeout_ms": 1000});
guard.release();

let m = ipc.shared_value("/tmp/app.value", {"hits": 0});
m.lock(func(v) { return {"hits": v["hits"] + 1}; });
print(m.get()["hits"]);
```

Rules:

- `ipc.shared_state` provides cross-process shared 64-bit integer slots and atomic `load` / `store` / `fetch_add` / `compare_exchange`; POSIX uses mmap/atomic operations, Windows uses CreateFileMapping / MapViewOfFile with Interlocked atomic operations; the file stores and validates magic / version / slot list;
- `shared_state`'s `options`: `create: bool` (default `false`), `slots: list<string>` (required), `remove_on_close: bool` (default `false`); `close()` is idempotent, and continued use after closing reports an error;
- `ipc.lock` takes an OS-level advisory exclusive lock on a normal file: POSIX `flock`, Windows `LockFileEx`; the kernel automatically releases the lock when the process exits; `options.timeout_ms` defaults to `0` (wait indefinitely), timeout reports `ipc.lock`; fiber waiting yields scheduling; lock file permissions `0600`;
- `ipc.shared_value` is a cross-process locked value: the file lock provides mutual exclusion, and the value is stored in a data file at the same path in the binary format of `std.entry.encode_value`; initialization is done inside the lock, writing `initial` only on first creation; any data-only value is supported, including int/float/bool/string/null, bytes, struct, enum, list/dict, and nested combinations, with types restored along with the value;
- `ipc.shared_value(path, initial, options)`'s `options` are passed through to the file lock (`timeout_ms`, `create`); `shared_value.lock(fn)` executes exclusively and writes back the return value, while `get()` / `set(v)` read and write inside the lock; if the closure fails, the old value remains unchanged and the lock is released; multiple handles to the same path share the same value, and subsequent `initial` values are ignored;
- `std.entry.encode_value(value)` / `decode_value(bytes)` can be used as a general data-only value codec for cross-process pipes or files; does not accept ref / weak / functions / native handles; corrupted or truncated input reports an error;
- `std.ipc` also provides frame channels `ipc.spawn` / `ipc.connect` based on `std.process.spawn_pipe` / `std.io` (`Jsonl` default, `Hybrid` as JSON lines + binary body), with `write_frame` / `read_frame` for custom streams; `ipc.select(channels[, timeout_ms])` returns the first complete frame `{index, frame, body}`, a closed channel `{index, closed: true}`, or a timeout, and partial reads/timeouts preserve subsequent frames; `std.rpc` provides request/response and error envelopes on top.

#### Capability queries

```text
std.sys.capabilities() -> dict
```

Returns global capabilities:

```text
{
  "schema": 1,
  "platform": "linux",
  "strategy": std.server.Strategy.Auto,
  "strategies": [std.server.Strategy.Dispatch,
                 std.server.Strategy.ReusePort],
  "reuse_port": true,
  "dispatch": true,
  "http1": true,
  "http2": true,
  "tls": true,
  "keep_alive": true,
  "stream_request_body": true,
  "stream_response": true,
  "websocket": false,
  "sse": false,
  "raw_socket": false
}
```

The unified server's `capabilities()` returns the actual capabilities of the selected model/strategy/protocol, and includes the same
`schema` / `platform` / `strategy` / `strategies` fields. Because
`std.server.new(config)` is lazy, it will not accept requests after construction, so you can query capabilities first before deciding whether to
`start()`:

```ski
let autoSrv = std.server.new({
  "model": std.server.Model.Threads,
  "strategy": std.server.Strategy.Auto,
  "listen": {"host": "127.0.0.1", "port": 0},
  "entry": {"script": "worker.ski", "func": "handle"}
});
let caps = autoSrv.capabilities();
let dispatchSrv = std.server.new({
  "model": std.server.Model.Threads,
  "strategy": std.server.Strategy.Dispatch,
  "listen": {"host": "127.0.0.1", "port": 0},
  "entry": {"script": "worker.ski", "func": "handle"}
});
let dispatch = dispatchSrv.capabilities();
```

- `"auto"`: queries current platform capabilities; platforms that do not support `reuse_port` return
  `reuse_port=false`;
- `"reuse_port"`: reports an error on unsupported platforms;
- Returned fields match `std.sys.capabilities()`. When starting a service, `"auto"` is the recommended
  value: platforms that support `reuse_port` resolve to `reuse_port`, otherwise resolve to `dispatch`.

The server is unified as `std.server.new(config)`: first choose `model`, then `strategy`, and finally
`protocol`. Protocol is a layer below the model; clients also select it inside `std.http.*` via
`options.protocol`, and there is no longer a separate `std.http2` module. The five runtime combinations are as follows:

- `model: std.server.Model.Fiber`: single-process event loop with no pooling overhead, using a `handler` function;
- `model: std.server.Model.Threads` + `strategy: std.server.Strategy.Dispatch` / `std.server.Strategy.ReusePort`: thread pool;
- `model: std.server.Model.Processes` + `strategy: std.server.Strategy.Dispatch` / `std.server.Strategy.ReusePort`: process pool.

`protocol` takes `auto` (TLS ALPN / plaintext h2c detection), `http1`, or `http2`;
`http2` requires `model: std.server.Model.Fiber` or `strategy: std.server.Strategy.ReusePort`. Recommendation: on platforms supporting `reuse_port` use process pool +
`reuse_port`, taking advantage of independent accept and global shared counters to gain process isolation; on platforms that do not support it use
thread pool + `dispatch`. `strategy: std.server.Strategy.Auto` resolves according to this rule. Whether reuse_port is supported
can be determined with `std.sys.os_info()["reuse_port"]`. For runnable examples see
[`examples/http/README.md`](../examples/http/README.md).

```ski
let srv = std.server.new({
  "model": std.server.Model.Threads,
  "strategy": std.server.Strategy.ReusePort,
  "protocol": "auto",
  "listen": {"host": "127.0.0.1", "port": 8080},
  "entry": {"script": "worker.ski", "func": "handle"},
  "workers": 4,
  "require": ["http2"],
  "on_unsupported": std.server.UnsupportedPolicy.Status501
});
srv.serve();
```

Semantics of `require` / `on_unsupported`:

- `"error"`: startup fails when a capability is missing;
- `"warn"`: output a warning and continue;
- `"501"`: startup succeeds, but requests return 501.

### Environment Variables and Process Capture

```text
std.env.get(name[, default])
std.env.has(name)
std.env.set(name, value)
std.env.unset(name)
std.env.all()                     → dict

std.process.run_command(command[, options]) → dict
```

Reads and writes through `std.env` use a thread-local override layer: reads check the current thread's overrides first, then fall back to the process environment; `set` / `unset` do not modify the process environment. New threads inherit a snapshot of the creating thread's environment at startup; `std.process.spawn_command` / `std.process.run_command` / `std.process.command` apply the current thread's environment overrides to child processes.

For thread-local env/cwd, owner-thread constraints for FFI callbacks, and environment visibility limits of `ffi.call_async`, see
[env-ffi-thread-safety.md](env-ffi-thread-safety.md).

`std.sys` exposes script invocation information:

```text
std.sys.args()        → list<string>  // arguments after the script path
std.sys.script()      → string        // script path; empty for stdin/REPL
std.sys.executable()  → string        // interpreter executable
std.sys.exit([code])                  // stop the script and exit with code (0–255)
std.sys.is_main()     → bool          // whether the current code belongs to the entry main package
std.sys.os_info()     → dict          // {name, version, release, arch, reuse_port}
std.sys.capabilities() → dict         // capability snapshot actually enabled in this build/runtime
```

Interpreter options must be written before the script path; all arguments after the script path
(including those starting with `-`) are passed to the script as-is. Example:

```text
ski tool.ski --bin build/ski --check "a b"
```

Inside the script, `std.sys.args()` returns `["--bin", "build/ski", "--check", "a b"]`.
`std.sys.exit(code)` is intended for command-line tools: it immediately stops the current script (subsequent statements no longer run),
flushes the standard streams, and exits with `code`; omitting `code` is equivalent to `0`.
`std.sys.is_main()` is determined by the package in which the code is defined: the entry script, stdin/REPL, and
main package functions called by the entry script return `true`; imported packages and their functions return `false`.

`std.sys.os_info()` returns
`{"name", "version", "release", "arch", "reuse_port"}`: `name` is a stable platform name
(`windows` / `linux` / `macos` / `freebsd` / `dragonfly` / `solaris` / `aix` /
`unix`), consistent with the platform reported by `std.http`; `version` / `release` / `arch` come from
libuv `uv_os_uname()`, and are empty strings if the query fails; `reuse_port` is a bool indicating whether the platform
supports libuv `UV_TCP_REUSEPORT` (`true` for Linux / FreeBSD / DragonFly / Solaris / AIX). For example, on Windows you may get
`{name: windows, version: Windows 11 Pro, release: 10.0.26300, arch: x86_64, reuse_port: false}`.

`std.sys.capabilities()` returns a capability snapshot actually enabled in this build/runtime: `schema` /
`platform` / `strategy` / `strategies` / `reuse_port` / `dispatch` / `http1` /
`http2` / `tls` / `keep_alive` / `stream_request_body` / `stream_response` /
`websocket` / `sse` / `raw_socket`. Fields are append-only, never renamed or removed, and are suitable for capability probing;
it does not replace the static platform information from `os_info()`. The old `std.thread.capabilities()` has been removed.

With `reuse_port`, you can decide the HTTP server model yourself, for example:

```ski
import std;
let info = std.sys.os_info();
let model = std.server.Model.Threads;
let strategy = std.server.Strategy.Dispatch;
if (info["reuse_port"]) {
  model = std.server.Model.Processes;
  strategy = std.server.Strategy.ReusePort;
}
let srv = std.server.new({
  "model": model,
  "strategy": strategy,
  "protocol": "auto",
  "listen": {"host": "127.0.0.1", "port": 0},
  "entry": {"script": "worker.ski", "func": "handle"},
  "handler": func(req) { return {"status": 200, "body": "ok"}; }
});
srv.start();
```

The five combinations are always chosen by the caller; `strategy: std.server.Strategy.Auto` is merely a convenient recommended value and does not prevent you from specifying things explicitly.

The old name `std.process.run` has been removed; use `run_command`.

`options` for `std.process.run_command` supports:

```text
stdin   string / bytes, empty by default
cwd     working directory
env     dict, overrides the child process environment
```

It returns:

```text
{"status": int, "stdout": bytes, "stderr": bytes}
```

Example:

```text

let r = std.process.run_command("printf hello");
print(std.bytes.to_string(r["stdout"]));

let r2 = std.process.run_command("cat", {"stdin": "abc"});
std.bytes.to_string(r2["stdout"])
```

Note: the current implementation captures output via shell redirection and does not provide timeouts or streaming reads/writes.

### External Commands

Run shell commands through `std.process`. The global `command` / `command_status` have been removed.

`std.process.command(cmd[, env])` runs a command and returns the standard output string:

```text

std.process.command("echo hi")                    → "hi"
std.process.command("echo $FOO", {"FOO": "bar"})  → "bar"
print(std.process.command("ls"))
```

- POSIX uses `/bin/sh -c`;
- Windows/MinGW uses `cmd.exe /C`;
- The optional `env` is a dict; keys and values must be strings;
- `env` overrides on top of the parent process environment and applies only to the current command;
- Standard error is inherited by the current process and is not captured;
- Trailing `\r` / `\n` are stripped from the return value;
- If the command cannot start, it reports `command failed to start`;
- Non-zero exit codes do not automatically raise an error; the current return value contains only standard output, not the exit code.

If you only need the exit code, use `std.process.command_status(cmd[, env])`:

```text

std.process.command_status("exit 0")                     → 0
std.process.command_status("exit 3")                     → 3
std.process.command_status("exit $CODE", {"CODE": "3"})  → 3
```

`std.process.command_status` directly inherits stdin/stdout/stderr, so command output is displayed normally; it returns an integer exit code.

If you need status, stdout, and stderr together, or need to control stdin/cwd/env, use
`std.process.run_command`:

```text

let r = std.process.run_command("printf hello");
r["status"]
std.bytes.to_string(r["stdout"])
```

#### Encoded Process Entry Points

```text
std.process.run_entry(blob, message[, options]) → envelope
std.process.spawn_entry(blob, message[, options]) → process
std.process.run_function(function, message[, options]) → envelope
std.process.spawn_function(function, message[, options]) → process
std.process.result(process[, timeout_ms]) → envelope
```

- `run_function` / `spawn_function` internally execute `std.entry.encode(function)` first;
- `blob` comes from `std.entry.encode(entry)`;
- The message payload is serialized as a data-only value and sent via stdin;
- The child process uses `--run-entry` to read the request, deserialize the BytecodeIr entry, and execute it;
- The return value is an `{"ok": bool, ...}` envelope;
- `options` supports `env`, `cwd`, `stderr`, `timeout_ms`;
- The child process does not depend on the entry source code and does not need to re-parse the script;
- Process IPC does not support Channel / Thread / Task handles.

```ski

func worker(ctx) {
  return {"v": ctx.payload["n"] + 1};
}
let blob = std.entry.encode(worker);
let r = std.process.run_entry(blob, std.thread.Message.from({"n": 4}));
r["value"]["v"]   // 5
```

An ordinary single-parameter function can serve as a process entry point:

```ski

func entry(ctx) {
  return {"v": ctx.payload["n"] * 2};
}

let blob = std.entry.encode(entry);
let r = std.process.run_entry(blob, std.thread.Message.from({"n": 21}));
r["value"]["v"]   // 42
```

- The entry must be a single-parameter, non-generator, non-variadic, non-method function;
- Encode it with `std.entry.encode` and then start it with `std.process.spawn_entry` / `run_entry`,
  or use `spawn_function` / `run_function` directly;
- The child process deserializes and executes it via `--run-entry`, without depending on the entry source code.

#### Long-lived Processes and Pipes

```text
std.process.spawn_command(file[, options]) → process
std.process.wait(process[, timeout_ms]) → status
std.process.kill(process[, signal])
std.process.close(process)
std.process.pid(process)
std.process.rss(process_or_pid) → int (bytes)
std.process.children(process_or_pid) → list<int>
std.process.tree_rss(process_or_pid) → int (bytes)
```

`rss` returns the process's current RSS (in bytes); if the process handle has exited, it returns `0`.
`children` returns direct child process pids; `tree_rss` sums the RSS of the process and all its descendants,
for process pool memory observation. The argument can be a process handle or a positive integer pid.

The old name `std.process.spawn` has been removed; use `spawn_command`.

`options`:

```text
args   list<string>, excluding argv[0]; the program path is provided by file
env    dict<string, string>; inherits the parent process environment when omitted
cwd    string
stderr std.process.StderrMode.Pipe (default) or std.process.StderrMode.Inherit
```

Configuration strings are converted via `std.process.stderr_mode("pipe" / "inherit")`.

`spawn_command` executes `file` directly, without going through a shell. It returns:

```text
{
  "pid": int,
  "stdin": stream,
  "stdout": stream,
  "stderr": stream,
  "handle": process
}
```

Pipes are ordinary `std.io` streams and support synchronous and asynchronous reads/writes:

```text

let p = std.process.spawn_command("/bin/cat");

std.io.write_text(p["stdin"], "hello");
std.io.close(p["stdin"]);

print(std.bytes.to_string(std.io.read(p["stdout"], 4096)));
print(std.process.wait(p));
```

In task form:

```text
let data = await std.io.read_async(p["stdout"], 4096);
```

`std.io.stdin`, `std.io.stdout`, and `std.io.stderr` are also exposed as standard streams, making it easy to implement your own protocol on the child process side.

Standard streams are process-wide shared resources; when multiple worker threads output concurrently, individual `std.console.write` / `write_line` and `std.io.write_all` / `std.io.flush` calls are serialized through a process-level lock, preventing other threads from interleaving within a single call.

Standard streams also support streaming tasks, for example reading requests and writing back results on the child process side:

```text
let line = await std.io.read_line_async(std.io.stdin, {"timeout_ms": 1000});
await std.io.write_text_async(std.io.stdout, "ok\n");
await std.io.write_text_async(std.io.stderr, "warn\n");
```

OS-level async is provided only when a standard stream is a pipe or redirected file; handles such as TTYs for which the platform does not support async throw `io.async_unsupported` instead of silently degrading to a synchronous task. `std.io.close` by default refuses to close stdin / stdout / stderr (throwing `io.not_closable`), the underlying `FILE*` is not closed, and `std.console.write` / `write_line` / `read_line` are unaffected.

`std.io.select(streams[, timeout_ms])` waits for readiness across multiple streams (regular files, process pipes, process_io, TCP sockets) and returns `{index, readable, writable, closed}` or `{index: -1, timeout: true}`; unsupported streams report an explicit error.

Notes:

- `std.process.close` only closes pipes and does not kill the process; to terminate it, call `kill` first;
- `stderr` is always a pipe, and the parent process should read it to avoid the child blocking when stderr fills up;
- Pipes do not support `seek` / `tell`;
- A timed-out `wait()` does not automatically kill the process.

##### JSON Lines Worker Example

Worker script:

```text

while (true) {
  let line = std.io.read_line(std.io.stdin);
  if (line == null) { break; }

  let request = std.json.parse(std.bytes.to_string(line));
  let result = request["params"][0] + request["params"][1];
  let response = {"id": request["id"], "ok": true, "result": result};

  std.io.write_all(std.io.stdout,
                   std.bytes.from_string(std.json.stringify(response) + "\n"));
  std.io.flush(std.io.stdout);
}
```

Parent process:

```text

let p = std.process.spawn_command("ski", {"args": ["worker.ski"]});
std.io.write_all(p["stdin"],
                 std.bytes.from_string("{\"id\":1,\"params\":[2,3]}\n"));
std.io.flush(p["stdin"]);

print(std.bytes.to_string(std.io.read_line(p["stdout"])));
std.io.close(p["stdin"]);
print(std.process.wait(p));
```

#### Worker Pool

Provides a process pool on top of spawn + the JSON Lines protocol:

```text
std.worker.pool(size, script[, options]) -> pool
std.worker.call(pool, method, args[, timeout_ms]) -> result
std.worker.call_bytes(pool, method, args, body[, timeout_ms]) -> result
std.worker.map(pool, method, items[, timeout_ms]) -> list
std.worker.submit(pool, method, args) -> job
std.worker.submit_bytes(pool, method, args, body) -> job
std.worker.wait(job[, timeout_ms]) -> result
std.worker.shutdown(pool)
std.worker.stats(pool) -> dict
```

`options`:

```text
queue_limit       default 1024
restart_limit     default 3
ready_timeout_ms  default 5000
protocol          "jsonl" (default) or "hybrid"
```

`protocol = "hybrid"` uses a JSON header + raw body, avoiding the JSON
escaping and base64 overhead for large bodies. Request frame:

```text
{"id":1,"method":"handle","params":[...],"body_len":N}\n
<N bytes of raw body>
```

Response frame:

```text
{"id":1,"ok":true,"result":...,"body_len":M}\n
<M bytes of raw body>
```

A hybrid worker sends the following on startup:

```text
{"ready":true,"version":1,"protocol":"hybrid"}
```

And adds:

```text
std.worker.call_bytes(pool, method, args, body[, timeout_ms]) -> result
std.worker.submit_bytes(pool, method, args, body) -> job
```

On success, the value returned by `call_bytes` / `wait()` is:

```text
{"value": <result>, "body": <bytes>}
```

The maximum size of a single body is 256 MiB. Default JSON Lines worker scripts are unaffected.

A worker script reads hybrid requests:

```text

let line = std.io.read_line(std.io.stdin);
let request = std.json.parse(std.bytes.to_string(line));
let body = std.bytes.from_string("");
if (request["body_len"] > 0) {
  body = std.io.read_exact(std.io.stdin, request["body_len"]);
}

let response = {
  "id": request["id"],
  "ok": true,
  "result": request["params"][0],
  "body_len": (body).length()
};
std.io.write_all(std.io.stdout,
                 std.bytes.from_string(std.json.stringify(response) + "\n"));
std.io.write_all(std.io.stdout, body);
std.io.flush(std.io.stdout);
```

- `size`: number of worker processes
- `script`: worker script path
- `method`: the dispatch logic in the worker script
- `args` / `items`: JSON-serializable data
- `timeout_ms`: optional; 0 or omitted means no timeout
- `call` returns `result`; worker errors, timeouts, and broken pipes never directly interrupt the process
- `submit` submits a task immediately and returns a `job`; `wait()` blocks until the result is available
- When there are more tasks than workers, they enter a queue driven by `wait()`
- After a worker crashes or times out, that worker is closed and restarted
- After a single worker restarts more than 3 consecutive times, it is marked unavailable
- `map` dispatches tasks in batches to multiple workers while preserving input order; reports an error if any task fails

Worker scripts are expected to use JSON Lines and send a ready frame first after startup:

```text

std.io.write_all(std.io.stdout,
                 std.bytes.from_string("{\"ready\":true,\"version\":1}\n"));
std.io.flush(std.io.stdout);

while (true) {
  let line = std.io.read_line(std.io.stdin);
  if (line == null) { break; }

  let request = std.json.parse(std.bytes.to_string(line));
  let result = request["params"][0] + request["params"][1];
  let response = {"id": request["id"], "ok": true, "result": result};

  std.io.write_all(std.io.stdout,
                   std.bytes.from_string(std.json.stringify(response) + "\n"));
  std.io.flush(std.io.stdout);
}
```

Main process:

```text

let pool = std.worker.pool(4, "worker.ski");
let r = std.worker.call(pool, "add", [2, 3]);
print(std.result.unwrap(r));

print(std.worker.map(pool, "add", [[1, 2], [3, 4], [5, 6]]));

let a = std.worker.submit(pool, "add", [7, 8]);
let b = std.worker.submit(pool, "add", [9, 10]);
print(std.result.unwrap(std.worker.wait(a)));
print(std.result.unwrap(std.worker.wait(b)));

std.worker.shutdown(pool);
```

`std.worker.stats(pool)` returns:

```text
{
  "workers": int,
  "busy": int,
  "available": int,
  "queued": int,
  "restarts": int
}
```

Current limitations:

- Uses JSON Lines and does not support raw `bytes`;
- After a timeout or crash, only the current worker is restarted; there is no restart count limit or pool-level circuit breaker;
- Worker scripts need to implement `method` dispatch and error responses themselves;
- Windows worker behavior remains to be verified separately.

Environment variable names cannot be empty and cannot contain `=`. In Windows cmd, reference variables using `%FOO%`; in POSIX shells, use `$FOO`.

On Windows/MinGW, commands use `CreateProcessW` to pass a Unicode command line and Unicode environment block; captured stdout is conventionally UTF-8.

**Security note**: These functions execute arbitrary shell commands and should only be used with trusted input.

## Part 5: Engineering

Goal: organize multi-file projects, import dependencies, and handle development restarts and production deployment.

### Packages and Imports

The entry script's package is always `main`; you can explicitly write `package main {}` or omit it. Package files use explicit package blocks:

```text
package cc {
  export let value = 42;
  export const fixed = 7;

  export func hello(name) {
    return "hi " + name;
  }

  func private_helper() {
    return 1;
  }
}
```

- `package name {}` creates an independent scope;
- `export let` / `export const` / `export func` export identifiers;
- You can also use the `export name = expr;` shorthand;
- `export` currently supports `let`, `const`, named `func`, `struct`, and `enum`;
- Definitions without `export` are package-private;
- The entry script's package is always `main`; `package main {}` can be located in any directory and can be omitted;
- Declaring another package name in the entry script is an error; ordinary package files cannot be run directly as an entry point;
- The name of an imported package must match its folder name and cannot be `main`; multiple levels of nesting are allowed;
- `main` cannot be `import`ed;
- stdin / REPL have no file package identity, but `package name {}` can still create a temporary namespace.

#### Directory Structure

Each importable package must be an actual `.ski` file:

```text
aa/
  bb.ski            # package bb
  bb/
    cc.ski          # package cc
    cc/
      dd.ski        # package dd
```

```text
import aa.bb;
print(bb.value);
```

- Write only the leaf name in the package block name: `aa/bb/cc.ski` writes `package cc`;
- Importable packages must have a corresponding file; `<name>/<name>.ski`, `index.ski`, and single-file directories are no longer supported;
- Directories are only used to organize paths and cannot serve as packages or implicit namespaces;
- Child packages are exposed with their parent package by default: after `import aa.bb`, `bb.cc` is available, provided
  `aa/bb/cc.ski` exists;
- `bb.cc.dd` requires both `aa/bb/cc.ski` and `aa/bb/cc/dd.ski` to exist;
- Direct `import aa.bb.cc.dd` resolves by file path and does not require intermediate package files to exist.

#### Import Rules

```text
import aa.bb.cc;       // binds cc
import aa.bb;          // binds bb; child packages are accessed as bb.cc
import aa;             // binds aa; child packages are accessed as aa.bb
import aa.bb.cc as c;  // binds to alias c
import std as s;       // the standard library can also use an alias

import .sibling;       // current file directory
import ..common;       // parent directory
import @top.pkg;       // project root directory

import {answer} from util;              // binds only answer, not util
import {answer as a} from util;         // binds alias a
import {Point, make} from @top.shapes;  // both exported values and exported types can be selected
import {parse} from .jsonutil;
import {parse} from ..common;
import {parse} from "github.com/acme/util/json";
```

- The base for ordinary `import aa.bb` packages is the main script directory;
- `import @aa.bb` resolves only from the project root;
- The project root is determined preferentially by searching upward from the main script directory for `ski.mod`, with `.skiroot` as a compatibility fallback; if neither exists, the main script directory is used;
- `project_root` is resolved lazily: not needed for single-file scripts, scripts that only import `std`, or scripts that only import modules;
- `-I` / `SKI_PACKAGE_PATH` are only module search paths and do not resolve ordinary file packages;
- Ordinary file packages must be inside `project_root`; organize external reuse as modules;
- Relative imports inside a module cannot escape the module root;
- Bare `std` is the built-in standard library; `.std`, `..std`, and `@std` resolve as filesystem package paths;
- `main` cannot be imported; `import main;` and `import main.*;` are errors;
- Ordinary package files cannot declare `package main {}`;
- Aliases must be ordinary identifiers; `as` is only a contextual keyword at the alias separator position and remains an ordinary identifier elsewhere;
- `import {name} from pkg;` binds only the selected exported value or exported type, not `pkg` itself;
  selection items can be written as `name as alias`, at least one item is required, and duplicate names or aliases are errors;
- `from` is a contextual keyword only after `import { ... }`; elsewhere it remains an ordinary identifier or
  field name; check-only / lint / LSP do not execute imported packages to validate selections;
- The same package is loaded only once and its cache is reused afterward;
- Circular imports are errors and do not hang recursively;
- No wildcard imports are currently provided.

#### Third-party Packages

Third-party modules use quoted import paths, clearly distinguished from local dot paths:

```text
import "github.com/acme/util/json";              // binds json by default
import "github.com/acme/util/json" as jsonutil;  // explicit alias
```

Initialize the project first, then use `ski get` to fetch and record versions:

```text
ski mod init github.com/acme/myapp
ski get github.com/acme/util@v1.2.3
```

`get` clones repository tags via git, traverses all dependencies' `ski.mod` files, uses MVS to select the highest semver version for each module path, then writes back the main project's `ski.mod` (non-direct dependencies marked `// indirect`) and the `h1:` checksums in `ski.sum`; omitting the version selects the highest semver tag. Incompatible major versions coexist using `/vN` paths; for example, `example.com/c` and `example.com/c/v2` are two independent modules. The cache defaults to `~/.ski/mod` (`%LOCALAPPDATA%\ski\mod` on Windows) and can be overridden with `SKIMODCACHE`. At runtime, paths are resolved using the longest `require` prefix and the cache is verified; missing dependencies or checksum failures error immediately instead of downloading implicitly. `lint`, `fmt`, and `lsp` also do not download or execute external packages.

`ski.sum` is the single root of trust for checksums: `ski get` **will not** silently re-download and rewrite it on checksum failure. If the cache contents do not match `ski.sum`, or a checksum already exists but the cache was not downloaded and newly downloaded content does not match, it fails hard; only an explicit `ski get --force <module>@<version>` refreshes the cache and rewrites the corresponding checksum when a checksum already exists. If the cache exists but the current project has no checksum for it, it is not trusted directly; instead it is re-downloaded and a new `h1:` is written.

When the network is unreachable, you can use `SKI_MODULE_URL` to rewrite modules to a mirror. It supports both a single URL and a `path=url,path=url` mapping; both forms support `{path}` and `{version}` templates, for example:

```text
SKI_MODULE_URL=https://mirror.example/ski/{path}
SKI_MODULE_URL=github.com/acme/util=https://mirror.example/acme/util,example.test/x=https://mirror.example/x
```

`{version}` is unavailable during tag enumeration for `@latest`, which errors directly and requires an explicit version. Templates only handle "where to fetch from"; integrity is still verified by `ski.sum`.

Concurrent operations are coordinated through multi-layered file locks: `ski get` holds a project-level exclusive lock `<project>/.ski/lock`, and `ski build` holds a project shared lock; both also hold a cache shared lock and take module locks by `module@version` under the cache root's `.locks/`. Running scripts also lazily acquire the cache shared lock when loading an external module for the first time, so `ski mod clean` waits for running `get` / `build` operations and scripts to exit and never deletes the cache during reading, downloading, or building. Locks are released automatically when processes exit; when waiting is needed, a notice is printed to stderr. `.ski/` is a local lock state directory and should not be committed to version control.

`ski.mod` and `ski.sum` are written via temporary file replacement. On success, `ski get` batch-writes new `ski.sum` entries and then updates `ski.mod`; if a later module fails, `ski.mod` remains unchanged and `ski.sum` retains at most the valid checksums of completed modules, so there are no half-written files or unverified cache entries.

`ski mod clean` deletes the entire global cache root (`SKIMODCACHE` or the default directory) and does not affect the project's `ski.mod` and `ski.sum`. `--dry-run` only prints the directories that would be cleaned; if the cache root is explicitly set to the home directory, current directory, or filesystem root, an additional `--force` is required before cleaning is allowed.

Common maintenance commands:

```text
ski mod verify                 # verify the cache and ski.sum for each require in ski.mod
ski mod download               # prefetch the cache according to ski.mod without modifying ski.mod
ski get <module>@<version> --offline
ski mod tidy [--offline]       # recompute transitive dependencies from direct dependencies, removing unused // indirect entries
ski mod prune [--all]           # by default only lists cache versions not referenced by the current project
```

`--offline` completely disables the network: `@latest` must be changed to an explicit version; if the cache is missing, or the cache exists but the current project has no checksum, it fails directly and requires an online `ski get` first. `mod download` backfills `ski.sum` for modules downloaded for the first time but does not rewrite `ski.mod`. `mod prune` only previews by default; the global cache may be shared by other projects, so only an explicit `--all` deletes unreferenced versions and the corresponding native build artifacts. Lock waiting is unlimited by default; set `SKI_LOCK_TIMEOUT_MS=<milliseconds>` to make waiting time out and error.

#### Native Modules Distributed as Source (MVP)

A module can declare an optional `native { ... }` block in `module.ski`, shipping
C/C++ implementations alongside the source, to be explicitly compiled into a dynamic library by the host:

```text
module myutil {
  export package api;
  native {
    sources "native/add.cpp" "native/extra.cpp";
    includes "native/include";
    defines "MYUTIL_TRACE=1";
    libs "m";
    output "myutil";
  }
}
```

- `ski get` still only downloads, verifies, and records source; it **does not** compile at import time;
- `ski build [<module/path>[@version]]` compiles on the downloaded cache; with no arguments,
  it compiles all dependencies in `ski.mod`; the compiler defaults to `SKI_CXX`, `CXX`, otherwise `c++`;
- Artifacts are placed in the `.build/<platform>-<arch>-<compiler>/` directory next to the source cache and are **not included**
  in `ski.sum`'s source dirhash, so builds do not break checksums;
- `ski build` writes `artifact.meta` next to the artifacts, recording source hashes, artifact hashes, compiler,
  compiler version, build flags, and normalized command hash; `std.module.native` only returns artifacts that pass
  source hash, artifact hash (and compiler version when available) verification; after tampering or source changes you must re-run
  `ski build`;
- Reproducible options are enabled by default for builds: GCC/Clang use `-ffile-prefix-map`, MinGW uses
  `--no-insert-timestamp`, and `SOURCE_DATE_EPOCH=0` is set;
  consecutive builds from the same inputs should produce identical artifact bytes;
- Ski wrapper packages obtain the source directory and build artifact path via `std.module.dir(path)` / `std.module.native(path)`
  and then load them with `std.native.load(...)`; the same applies to `std.ffi.open(...)`;
- Native calls in the main script retain their original behavior; **within third-party modules**,
  `std.native.load` / `std.ffi.open` are prohibited by default and require explicitly setting `SKI_ALLOW_NATIVE=1`
  (setting it to `0` / `false` / `off` / `no` globally disables them);
- `ski_module.h` is a pure C ABI header; modules should ship their own copy and do not need to link Ski symbols;
  see `docs/stdlib.md` for ABI v2 async export rules.

#### `include` Declaration Inclusion

`include` is a declaration-level escape hatch for files outside the project, behaving similarly to C declaration inclusion:

```text
include "shared/helpers.ski";
```

- Only allowed at the declaration level (top level or inside `package {}`); errors inside function bodies;
- Only imports declaration-like statements: `import`, `include`, `func`, `struct`, `enum`,
  `proto`, `impl`, `let` / `const`;
- Included files can `import std`; relative imports use the included file's directory as their base;
- Included files cannot declare `package` / `module` and cannot contain top-level executable code;
- Include-once by default: deduplicated by `(package, module, normalized path)`;
- Automatically detects cycles and limits nesting depth;
- Relative paths are based on the current including file's directory; `..` and absolute paths are allowed;
  not restricted by `project_root` / `-I` / `SKI_PACKAGE_PATH`;
- Included declarations inherit the includer's package/module, while `source` points to the included file;
- The same header included separately by main and by a package produces two sets of declarations, with identities belonging to their respective packages.

`include` does not provide namespace isolation and is not recommended as a long-term library interface; external libraries should still use modules.

Packages can also import other packages, either inside package blocks or at the top level of a file:

```text
import aa.util;

package bb {
  export func get() {
    return util.value;
  }
}
```

#### Module

A module is the only module mechanism; there is no Module v1 or compatibility layer at the source level. When a top-level directory contains `module.ski`, that directory becomes a module. Inside a module, only file packages are used:

```text
math/                 # module: math
  module.ski        # public export manifest
  add.ski           # package: add      → math.add
  vector.ski        # package: vector   → math.vector
  internal/
    helpers.ski     # package: helpers  → math.internal.helpers
```

Directory package layouts such as `math/add/add.ski` are no longer supported.

```ski
// math/module.ski
module math {
  export add.add;
  export vector.sum as sum;
  export internal.helpers.normalize as normalize;
  export package internal.helpers as helpers;
}
```

External:

```ski
import math;

math.add(1, 2);
math.sum([1, 2]);
math.normalize(x);
math.helpers.normalize(x);

import math.helpers as helpers;
```

Rules:

- The module name must match the top-level directory name;
- The package name must match the file name (leaf name only);
- Symbols without `export` are package-private;
- A package's `export` only promotes to the module's interior;
- Only symbols/packages declared in `module.ski` are accessible from outside;
- `export package internal.helpers as helpers;` exposes `math/internal/helpers.ski`
  as `math.helpers`;
- External code cannot use the physical path `import math.internal.helpers`;
- Inside a module, use ordinary relative imports, such as `import .internal.helpers`;
- Absolute `import math` / `import math.helpers` written inside a module also resolve to the public API;
  use relative imports to access unexported internal packages;
- Relative imports inside a module cannot escape the module root;
- The module root directory cannot contain `<module>.ski` or `index.ski`;
- Nested `module.ski` is prohibited;
- Running a file inside a module directly is treated as an independent `main` entry and does not inherit the module identity;
- Symbols in the manifest must already be `export`ed in the target package, otherwise startup errors;
- Duplicate aliases, missing packages, and module name mismatches all error;
- The same module is loaded only once and its cache is reused;
- `python3 tools/check_modules.py <project-root>` can validate manifest structure offline,
  and `--list` lists public exports; it does not execute package code.

Type and package metadata inside modules:

```text
std.type.package_name(x)      // "math.add" / "math.internal.helpers"
std.type.module_name(x)  // "math"
std.type.source(x)       // source file path
```

For entry scripts and ordinary file packages, `std.type.module_name(x)` is an empty string.

#### Scopes and Exported Values

- Imported packages execute in an independent scope and cannot read the main package's global variables;
- `package` blocks in the main file are also independent scopes; needed `import`s should be placed inside the block;
- Package functions retain their own closure environment;
- The values of `export let` / `export const` are copied to the namespace when the package loads; if the exported variable itself changes afterward, it is not automatically synced to already-imported namespaces;
- Exported functions can still access and modify package-internal state.

### Testing

`ski test` runs test files named by convention (`*_test.ski`, `test_*.ski`):

```bash
./build/ski test                  # discover from tests/ (or current directory if it does not exist)
./build/ski test path/to/tests    # specify a directory or file
./build/ski test --filter kv      # filter by path
./build/ski test --timeout 5000   # hard timeout per file (milliseconds)
./build/ski test --format tap     # text / tap / json / junit
```

Test files use the built-in `std.test` package:

```ski
// tests/math_test.ski
import std;
import std.test as t;

t.group("math", func() {
  t.before_each(func() { });

  t.test("add", func() {
    t.expect(1 + 1).to_equal(2);
    t.expect([1, 2]).to_contain(2);
    t.expect(func() { std.list.sort([1, "x"]); }).to_error("sort");
  });

  t.test("nullable", func() {
    let x: int? = null;
    t.expect(x).to_be_null();
  });
});

std.sys.exit(t.finish());
```

- `t.test` / `t.only` / `t.skip` register cases, and `t.group` groups them;
- `t.before_each` / `t.after_each` / `t.before_all` / `t.after_all` manage fixtures;
- `t.expect(value)` returns a matcher: `to_equal`, `to_be`, `to_be_true`, `to_be_false`, `to_be_null`, `to_contain`, `to_match`, `to_have_length`, `to_close`, `to_error`, `to_be_ok`, `to_be_err`;
- `t.snapshot(name, value)` works with the runner's `--update-snapshots` to manage golden files;
- `t.finish()` outputs a summary and returns an exit code.

The runner starts a separate child process for each test file; on timeout it terminates the entire process tree, so a crash or infinite loop in one file does not affect other files. Test files can also filter cases with `SKI_TEST_CASE` / `SKI_TEST_SKIP` / `SKI_TEST_SKIP_PREFIX`.

### Automatic Restart During Development

`--watch` performs development hot restarts via a child process without modifying the script:

```bash
./build/ski --watch server.ski
./build/ski --watch --watch-dir ../shared server.ski
```

- By default recursively watches `.ski` files in the script's directory;
- Polls `mtime` / `size` every 200ms without relying on platform inotify / FSEvents;
- `--watch-dir DIR` / `--watch-dir=DIR` can add watch directories;
- Existing `-I` / `--package-path` directories are also added to the watch set;
- After a file change, the old process is stopped first, then a new process is started from a clean runtime;
- If compilation or execution fails, the new process exits and the watcher remains waiting for the next file change;
- `Ctrl-C` stops the child process and exits the watcher; `SIGTERM` likewise stops the child process first, then exits;
- Directories such as `.git`, `.cache`, `node_modules`, and `build*` are skipped.

`--watch` is a process-level restart: module state, global variables, and in-memory data are all reset. Put state that must be preserved in
external storage or have the parent process hold it. It does not change the language runtime and is not an in-process hot update.

### Production Deployment and Graceful Shutdown

Production environments use "platform rolling updates + runtime SIGTERM drain", without needing `--watch` or
`reuse_port` listening handle handoff:

```bash
SKI_DRAIN_TIMEOUT_MS=15000 ./build/ski server.ski
```

- On receiving `SIGTERM`, stop accepting, close the listening socket, and wait for in-flight requests to complete;
- After `SKI_DRAIN_TIMEOUT_MS` (default 20000; `0` means no deadline), forcibly
  close remaining connections;
- `model: std.server.Model.Processes` forwards `SIGTERM` to workers and waits for them to exit;
- The exit code is `0` when drain completes; `Ctrl-C` (`SIGINT`) still has interruption semantics;
- Windows has no catchable `SIGTERM`; drain is triggered by console close/shutdown/logoff events
  (closing the window waits up to 5 seconds); `taskkill` does not trigger drain;
- Windows does not support `reuse_port`; `model: std.server.Model.Processes` combined with
  `strategy: std.server.Strategy.Auto` automatically uses `dispatch`, and on shutdown workers are told to exit after completing the current request by closing their stdin;
- In Kubernetes, make `terminationGracePeriodSeconds` greater than the drain deadline,
  and use `preStop` to allow time for traffic removal; the readiness probe can be implemented directly with `std.http`.

For full behavior, unified server timeout rules, and Kubernetes examples, see
the "Graceful shutdown (SIGTERM drain)" section of `docs/stdlib.md`.

### Images and Embedded Delivery

`.skim` is a universal application image (can be run directly with `ski image run`, or used as input to `ski image pack`); `.skie` is a bytecode-only embedded bytecode image, generated with `ski embed` as a shared library, SDK, or appended runtime that the host can integrate:

```bash
# Universal application image and standalone
ski image build app.ski -o app.skim                     # default bytecode image (cross-platform)
ski image build app.ski -o app_native.skim --level=native
ski image run app.skim
ski image pack app.skim -o app_bc

# Embedded bytecode image (standalone SKIEMB format, no runtime / source / platform suffix)
ski embed build app.ski -o app.skie
ski embed inspect app.skie

# Embedded delivery artifacts
ski embed pack app.skie -o app_lib --level=bytecode     # single bytecode shared library (.so/.dll)
ski embed pack app.skie -o app_lib_native --level=native # native-aot single shared library
ski embed sdk app.skie -o app_sdk                       # self-contained SDK (headers + libraries + CMake/pkg-config)
ski embed append app.skie -o app_runtime \
  --runtime libski_embed_bytecode_runtime-app.so         # append delivery without LLVM/linker
```

- `.skie` is hermetic: user modules, embedded std and its import closure are all written into the image table, and the runtime does not fall back to reading host source; projects containing native modules should switch to `ski embed pack --level=native`;
- `ski embed append` uses the `[runtime bytes][payload bytes][u64 payload_size LE][8-byte magic]` container: `.skim` uses `SKIPKIMG`, `.skie` uses `SKIPSKIE`; the precompiled bytecode runtime distinguishes `embed` / `app` profiles (v0.3.0 officially releases the `app` profile; `app` includes SQLite and OpenSSL/TLS by default to support HTTPS; `full` is the complete capability tier built from source, with compatibility determination normalized to `app`; future high-dependency capabilities such as DB/KV will be delivered as separate plugins);
- Compatibility baseline (since v0.3.0): `.skim` format v10, `.skie` format v2, BytecodeIr ABI 3010; new runtimes retain old-version decoders, newly added header/payload fields go through `BCX1` extensible blocks, and unknown required extensions / higher versions explicitly report "runtime update required"; `std_fingerprint` in `.skie`/`.skim` is only diagnostic metadata and does not reject old images due to ordinary std changes;
- For the full format, CLI/C ABI, and error kinds, see [`docs/embed-aot-spec.md`](embed-aot-spec.md) and [`docs/embedding.md`](embedding.md).

### Source Frontend Tools and `std.syntax` (Experimental)

`std.syntax` is an embedded Ski package for frontend / toolchain bootstrap experiments:

```ski
import std;
import std.syntax;

let src = std.syntax.make_source("demo.ski", "let x = 1;");
let cur = std.syntax.make_cursor();
let b = std.syntax.peek(src, cur);              // current UTF-8 byte (-1 at EOF)
let next = std.syntax.advance(src, cur);        // advance one UTF-8 code point
let span = std.syntax.make_span(src, cur, next);
let tok = std.syntax.make_token("keyword", "let", span);
let diag = std.syntax.make_diagnostic("error", "E001", "demo", span);
println(std.syntax.format_diagnostic_with_source(diag, src));
```

- Provides `Source` / `Cursor` / `Span` / `Diagnostic` / `Token` / `Node`, UTF-8 decoding, diagnostic formatting, and JSON export; `std.syntax.make_source` uses `std.string.as_bytes` to construct a read-only byte view;
- The repository includes pure Ski seed lexers / parsers (`tools/ski_frontend_seed_lex.ski`, `tools/ski_frontend_seed_parse.ski`) and frontend oracle fixtures; `ski lex --format=json file.ski` exports minimal C++ token JSON for diffing against Ski frontend results;
- This module and the seed frontend remain experimental; APIs and coverage may continue to change.
