# Ski 前端 / 中端自举策略

| 项目 | 内容 |
| --- | --- |
| 状态 | 实施中：stage0 前端闭环、最小 stage1 代码生成 / `.skim` 镜像闭环、正式 package module / 镜像模块图与 stage1 自编译 / stage2 固定点已落地，`for` / `for-in`、`match` 基础及扩展模式（`is` 类型、struct / enum variant、list / tuple / dict、rest、负范围、标量 `==`）与 `let` / `const` 解构、多目标解构（`let` / `const a, b = ...`、裸元组赋值）与 `for` 模式循环、`switch`、三元/位运算、lambda / 闭包捕获、复合赋值 / 自增自减、基础 struct、`impl` 方法、基础 enum 与字段默认值、字段 / 索引位置写入（含复合赋值与 `++`/`--`）、struct 内联方法与 enum `impl` 方法、`&self` inout 接收者方法与方法构造函数 `new`（`Type.new(...)` / `Type(...)` 类型级构造，含 struct 内联 / `impl` 定义与成员 / 索引接收者写回）、结构化 `proto` 协议（声明 / 默认方法 / `&self` 协议 / 类型级结构式分派与运行时一致性校验）、`match` 值模式表达式（`== const` / `== Enum.Variant`）与组合 / 泛型类型模式（`|` / `&` / `list<T>` / `tuple<...>`）、泛型函数声明 / 显式与隐式泛型调用（含类型推断 / 类型代入与约束满足性检查）、泛型 struct / enum / `proto` 声明（含泛型字段 / 方法类型变量擦除、泛型字面量 / 枚举变体与 type_args / 构造与协议元数据编码、泛型协议结构式分派与默认方法）、ASCII 字节字符字面量 `b'...'`（`byte` 类型本身覆盖完整 `0..255`；`b'...'` 为仅允许 `0x00..0x7F` 的独立 ASCII 字面量形式，作为 `char` 上下文右值可隐式使用，普通 `byte` 需显式 `char()`）与 seed `byte` 类型支持、`std.bytes.view` 只读子视图与 seed lexer 零拷贝切片、lexer ASCII 比较迁移为字节字面量 `b'...'` 垂直切片、`launch` / `await` / `std.task.wait!` 任务语法与 `task<T>` 静态类型 / 调用 flags 编码垂直切片已接入、泛型 struct / enum / proto 类型实参深入代入与兼容性检查垂直切片已接入、`defer` 延迟执行 / 作用域捕获与 wire 编码垂直切片已接入、`defer` 前向引用校验垂直切片已接入、变参参数 / `...` spread 调用与结构体 copy-with 展开垂直切片已接入、行首标签 / `goto` 与带标签 `break` / `continue` 垂直切片已接入、默认参数与默认表达式函数 payload 垂直切片已接入、函数 / 方法 decorator（含默认参数 / 变参 / `&self` 写回与局部 `func` / `struct` / `impl` 声明）垂直切片已接入、`do { ... }` 块表达式与 `do ... while` 循环（含块值 / 单语句循环 / `defer` / 标签清理）垂直切片已接入、`on error` 处理器与 `fail!` / `recover!` / `pass!`（含 `PopHandlers` 跨控制流清理与 `defer`）垂直切片已接入、pattern 参数 / lambda 表达式体与 `|>` 管道 / 生成器静态类型与 `yield` / 函数类型与 `ref` / `weak` 静态检查 / warning 诊断 parity 批次已接入、函数类型 / 可调用值 / lambda 参数推断与 `std.iter` / `std.list` / `std.fn` 回调签名及 `ref` 字面量 / 成员解引用 / 容器拒绝 parity 批次已接入、可选链 `?.` / 可空类型运算与 `TYP0002` 警告 parity 批次已接入、未注解函数参数 / 返回与局部表达式类型推断 parity 批次已接入、参数约束推导（`std.ops` / `std.traits` 协议、字符串字面量 `+` union、iterable / 协议交集 / 方法名 / 函数值调用约束）parity 批次已接入、`include` 声明包含（声明层解析与禁用位置检查、include 文件仅允许声明校验、include-once / 循环 / 嵌套深度 / 相对与绝对路径、被包含文件相对 import 基准目录与 package/module 身份继承、脱离源码目录的镜像运行）垂直切片已接入、`extern "c" lib NAME from "path" { ... }` FFI 声明（`type` / 指针别名 / 数组 / `callback` / `func ... => ...` / `const`、`owns` / `consumes` / `retains` 所有权注解、manifest lowering 到 `B_ffi_bind` 等价语义、头部与注解错误诊断、package 与 include 内声明支持）垂直切片、完整用户宏（`macro` / `postfix macro` / `export macro` 声明与参数校验、`expr` / `ident` / `type` / `block` / `expr...` 片段、约束、`#name` / `#N` / `#recv` / `#(x)` / `##` / `#?` / `#join` / `#each` 模板占位符、hygiene、递归检测、模板声明 / 泛型边界诊断与跨包宏导入 / 导出）垂直切片、标准内建宏（`std.log.log!` / `std.log.log_to!` 守卫与惰性求值、`std.result.capture!`、`std.error.try!` / `catch!`、`std.assert.that!` / `schema!`、`std.sync.lock!` / `lock_as!`、`fail!` / `recover!` / `pass!` / `wait!` 规范路径与简写、宏模板内延迟展开及对应参数 / 上下文诊断）垂直切片、以及关键字表达式（`is` / `is not` 运行时类型测试含 union / intersection / nullable 降级与宏 `type` 片段、上下文 `and` / `or` / `not` 逻辑运算、`in` / `not in` 成员运算、上下文标识符与无括号 `if` / `while` 条件；同步修复 dict 字面量表达式键与 `&&` / `||` 布尔结果语义）垂直切片已接入、以及 P1 语法 / 类型补齐（泛型函数值 `id<int>`、嵌套泛型 struct 字面量 `Box<list<T>>`、交叉类型注解 `int & int`、`weak int? = null`、包限定 struct / enum 字面量与枚举值访问、跨包宏体包内类型解析）垂直切片、以及 P2 跨模块类型解析（导入模块导出元数据、别名 / 相对 / 嵌套包路径、导出 struct / enum / proto / 函数 / 全局量、导入协议结构式匹配与默认方法、跨模块泛型约束与选择性类型导入）垂直切片、以及 P2 诊断 parity / parser 恢复（语句分号缺失诊断与跨语句多错误恢复、`GEN0001` 未使用标签 warning 与 C++ 一致的 message / 位置）以及 P2 泛型可调用值与泛型 lambda 推断（未显式类型实参的泛型函数值、隐式泛型 lambda 经 let / const / 参数 / 返回 / 赋值 / 未标注 struct 字段流转并在调用点推断返回类型与协议约束、list / pair / dict 返回类型保留、泛型高阶回调推断）以及 P2 泛型约束 / 容器诊断与 strict 注解 warning（默认类型参数尾随与约束、`any` 联合 / 交集与 `&` 具体类型约束校验、ref 能力约束与 `ref T` 声明 / 类型实参 / 泛型参数推断、泛型协议结构式一致性含自引用与多方法类型参数一致、`Hashable` / `Iterable` / `Callable` / `std.ops` 协议约束、导出函数未注解参数 / 返回 warning、dict 键与 list / set / deque / heap 元素 / 回调诊断）以及 P2 严格流分析 / 隐式 any 赋值边界（`if x != null` / truthiness 窄化、提前 return 后续窄化、字段路径窄化与赋值 / 方法调用失效、分支赋值的 if/else/switch/match/循环类型合并与终止分支、三元 / match 结果 union 合并、switch case/default 与 match arm subject 窄化、union 字段分发；隐式 any 赋值到 union / 交集 / 容器 / tuple / pair / 泛型 struct / enum / nullable / 能力类型 / byte / ref / weak 的诊断、list / tuple / dict / 索引赋值强制元素检查、union 元素 narrowing warning、调用 / 返回与变量 store 的差异化 message；生成器 lambda 返回类型推导补齐）垂直切片已接入，继续推进完整前端 parity 与诊断差分；触发背景见 [`roadmap.md`](roadmap.md) |
| 关联 | [`roadmap.md`](roadmap.md)、[`architecture.md`](architecture.md)、[`aot-plan.md`](aot-plan.md)、[`embedding.md`](embedding.md)、[`embedded-minimal-plan.md`](embedded-minimal-plan.md) |
| 定位 | 记录前端 / 中端自举的实现顺序、lexer / parser 路线，以及嵌入式执行与 AOT / 共享库的交付边界 |

## 1. 目标与非目标

目标：

- 在保留 C++ 运行时、GC / fiber、builtins、镜像与 native provider 的前提下，
  将编译器前端与中端逐步迁到 Ski；
- 先打通 `stage0 → stage1 → stage2` 自举闭环，再评估替换直接脚本 / REPL
  的 C++ 前端；
- 让 Ski 手写前端既能被嵌入式解释器加载，也能被 native AOT 编译，并在需要时
  打包成自包含共享库；
- 保持 C++ 前端在过渡期作为 oracle 和回退路径。

非目标：

- 不重写 C++ 运行时、GC、fiber、builtins 或镜像加载器；
- 不在自举第一阶段实现通用 lex/yacc 式代码生成器；
- 不把前端做成依赖宿主私有 runtime 的独立 `.so/.dll` 插件；
- 不在前端性能达标前替换直接脚本 / REPL 的 C++ 前端。

## 2. Lexer / Parser 实现路线

已确认方向：**手写 lexer + 手写递归下降 / Pratt parser**，不先生成器。

### 2.1 不先生成器的理由

- 生成器本身也需要解析器，会引入“生成器如何自举”的第二层问题；
- 当前 `parser.y` 约 176 KB，包含大量语义动作、上下文状态、用户宏、上下文关键字、
  模式、泛型等，生成器只能解决表驱动识别，不能消除语言语义和诊断复杂度；
- 手写 parser 更便于精确控制错误诊断、恢复、源码位置、上下文 lookahead；
- 自动生成的 parser 体积大、状态机不透明，不利于 AOT 镜像大小、调试与性能分析；
- 手写实现可以直接作为普通 Ski 模块运行在嵌入式解释器或 AOT 镜像中，无需额外
  代码生成步骤。

### 2.2 实现原则

- lexer 无进程全局状态、可重入，不依赖现有 C++ Flex 的全局 `yyin` / scanner 状态；
- parser 使用递归下降处理声明 / 语句，使用 Pratt / precedence climbing 处理表达式；
- 行为以现有 C++ 前端为 oracle，用全量语法、诊断、错误恢复差分测试对齐；
- 解析器模块对外提供纯 Ski / 字节接口，不直接暴露 C++ AST 指针；
- 后续只有在自举闭环稳定、语法修改频繁导致手写维护成本成为瓶颈时，才评估
  “解析表生成器 + 手写解析 runtime”，且生成器本身应基于已自举的手写 parser 实现。

## 3. 自举阶段与执行载体

### 3.1 阶段 A：嵌入式解释器验证

- Ski 手写 lexer / parser 先作为普通 Ski 模块，由现有嵌入式 VM / JIT 执行；
- C++ 前端继续作为 oracle / fallback，通过开关和差分测试逐步扩大覆盖率；
- 不新增动态库加载器或 ABI；优先验证语法语义、诊断、宏与错误恢复；
- 直接脚本 / REPL 在性能达标前继续使用 C++ 前端。

### 3.2 阶段 B：Native AOT 自举闭环

- 用现有 C++ AOT 后端把 Ski 前端编译成 native provider / 应用镜像；
- 先产出独立 `ski_native_runtime` 执行文件作为 stage1 自举编译器；
- stage1 编译自身得到 stage2，比较 stage1 / stage2 的输出与语义，形成固定点；
- stage1 生成的 `.skim` 以正式模块图携带入口脚本、`module.ski` 清单与各
  package 的 BytecodeIr payload（`DeclarePackage` / `Import`），stage2 通过
  `Op::Import` 从镜像加载模块而非静态合并源码；
- 自举阶段不依赖通用 `.so/.dll` 功能；镜像与 native provider 继续使用现有
  AOT / helper table / 版本校验机制。

### 3.3 阶段 C：CLI / REPL 与嵌入式引擎

进程内前端不一定要使用 `.so/.dll`。我们的 CLI / REPL 与 Ski 共用同一套 runtime，
可以按交付形态选择：

1. **同二进制 / 静态链接**：Ski 前端随 CLI / REPL 一起构建或内嵌，共用同一
   runtime；适合自有 CLI / REPL。
2. **自包含共享库**：同一个嵌入式引擎目标同时提供静态与共享库构建，共享库包含
   C++ runtime、GC / fiber、builtins 与 AOT 前端；宿主只通过 C ABI 调用。
   共享库交付复用 [`embedded-minimal-plan.md`](embedded-minimal-plan.md) 的
   shared library / minimal profile 工作，不单独发明前端插件 ABI。
3. **独立 native 执行文件**：stage1 / stage2 自举编译器与构建工具优先采用此形态，
   避免过早引入进程内加载复杂度。

`.so/.dll` 主要服务于外部宿主、需要动态替换前端或插件化的场景，不是自举的必要前置。

## 4. 嵌入接口边界

无论底层是嵌入式 VM / JIT 还是 AOT，前端接口都建议保持为窄的批处理边界：

```text
parse_source(source_bytes, options)
  -> { ast_or_proto_bytes, diagnostics, status }
```

约束：

- 输入输出使用字节缓冲区或不透明句柄，不跨边界传递 C++ AST 指针、`std::string`
  或 C++ 异常；
- 解析器无全局 scanner 状态，每次 parse 使用独立 context，可重入；
- 诊断批量返回，避免按 token / AST 节点回调宿主；
- 数据所有权明确：输入由宿主复制进引擎，输出由引擎分配并提供对应的释放接口；
- 过渡期 C++ typechecker 若仍需消费 AST，使用可序列化的交换格式；
- 后续中端也迁入 Ski 后，统一输出现有 BytecodeIr / bytecode 格式供 C++ AOT 后端消费。

## 5. 自包含共享库与 AOT 打包

如果提供自包含 `ski_engine` 共享库（Linux `.so`、macOS `.dylib`、Windows `.dll`）：

- 库内部是完整的 runtime 单元，AOT 前端与 runtime / helper table 同一构建版本；
- AOT 前端直接链接或嵌入库内，避免运行时从镜像提取 provider 对象再加载，
  也避免临时 `provider.dll` / `provider.so` 的路径和权限问题；
- 宿主通过窄 C ABI 调用，库内部符号隐藏；不允许宿主再链接第二套 Ski runtime
  后与其共享对象或全局状态；
- 需要覆盖线程 / fiber / 后台任务停机、GC 根、取消、错误码、版本协商和库卸载
  生命周期；
- 外部嵌入库应支持裁剪 profile，避免把 HTTP / DB / tensor 等无关依赖带入最小前端库；
- 共享库是可选交付形态，构建依赖上不能让“生成共享库”成为 stage1 自举的前置条件。

### 5.1 发布产物与 CLI 打包

具体阶段、接口和验收见 [`embed-aot-plan.md`](embed-aot-plan.md)。

发布版应自带嵌入式运行时的构建产物，由 CLI 在打包阶段把“嵌入式运行时 + 嵌入式 Ski 代码”组装成一个最终库文件。E6 已将该私有 runtime 载荷随发布包安装到 `lib/ski/private/embed/<os>-<arch>/<profile>/`，release workflow 在解压包内执行 `ski embed sdk` 并用宿主编译运行；公开发布面只保留 `ski_engine.h` 与共享库。

- 发布包提供匹配目标平台 / 架构 / profile 的嵌入式产物，例如
  `ski_engine.h`、自包含共享库、版本/ABI/profile 元数据，以及仅供 CLI 在打包
  阶段使用的私有运行时对象/归档；优先覆盖 `embed` 档，避免把完整 HTTP / DB /
  tensor 依赖带入默认嵌入库。
- 不面向宿主提供静态库交付：C++ runtime 静态库与宿主编译器、标准库 ABI、
  链接参数和符号可见性容易不匹配。宿主/SDK 只使用窄 C ABI 的共享库
  （Linux `.so`、macOS `.dylib`、Windows `.dll` + 对应导入库）；
  `.a` / `.lib` 仅可作为发布工具链内部或 CLI 打包阶段的私有中间产物，不进入
  SDK、不作为公开产物文档化，也不承诺可被宿主直接链接。
- Windows 嵌入式运行时自身静态链接 compiler runtime 与全部启用的第三方库，
  最终 `.dll` 只依赖 Windows 系统 DLL / UCRT；不得要求宿主或部署目录携带
  MinGW runtime / 第三方业务 DLL。
- 嵌入式镜像使用 `.skie`（Ski Embedded Image），与通用应用镜像 `.skim` 区分：
  - `.skim` 是可移植或带 native provider 的应用镜像，不包含 runtime；
  - `.skie` 是面向嵌入式交付的镜像：封装解析完成的模块闭包、入口元数据、
    目标平台 / profile / ABI / runtime 摘要；
  - `.skie` 固定使用 `bytecode` 级别：单文件、跨平台可复用，内嵌 BytecodeIr / 字节码，
    由嵌入式 VM / JIT 执行，不携带平台相关原生代码；`native` 编译只用于
    standalone 交付或现有 `.skim` 镜像级别；
  - `.skie` 是 Ski 自有格式，不是可直接链接的共享库；CI 打包和后续
    `ski embed pack` 以它作为输入之一，最终嵌入式 standalone 交付统一使用平台
    共享库扩展名（Linux `.so` / macOS `.dylib` / Windows `.dll`）；
  - standalone 共享库支持 `bytecode` 与 `native` 两种级别：
    - `bytecode`：内嵌运行时与 `.skie` 字节码镜像，由嵌入式 VM / JIT 执行，
      镜像部分保持跨平台；库本身仍按目标平台构建；
    - `native`：编译期把模块闭包 lower 为 AOT provider / 原生机器码对象，并随
      最终共享库一起嵌入 manifest / helper table；产物绑定目标 OS / 架构 / ABI，
      运行时直接加载库内 provider，不写临时 provider 文件；
  - `native` 级别最终共享库名称自动插入 `-<os>-<arch>` 平台字符串（例如
    `libapp_embed-linux-x86_64.so`、`libapp_embed-macos-arm64.dylib`、
    `app_embed-windows-x86_64.dll`）；名称已以对应平台字符串结尾时不重复添加；
  - 所有需要生成目录的打包产物统一使用同一套目录规则：目录名在请求名称后插入
    `-<os>-<arch>`，已以该平台字符串结尾时不重复添加；目录内主产物（可执行文件 /
    共享库）以及平台相关镜像同样使用相同的平台字符串规则；
  - 独立 standalone 可执行文件名称同样自动插入 `-<os>-<arch>` 平台字符串
    （如 `hello-linux-x86_64/hello-linux-x86_64`、
    `hello-windows-x86_64/hello-windows-x86_64.exe`）；与现有 native 镜像命名
    规则一致，名称已以平台字符串结尾时不重复添加；
  - 仅当交付需要多文件（依赖非系统第三方动态库、同目录运行时文件或 native
    module 产物）时生成目录，目录名为 `<name>-<os>-<arch>/`，包含已带平台字符串
    的主库/可执行文件、第三方依赖库与 manifest；完全自包含、不依赖外部动态库时
    可输出单文件；`.skie` 是单文件字节码镜像，始终不生成目录。
- CLI 提供独立打包子命令 `ski embed pack`（E4 已实现），输入嵌入式
  Ski 源码或 `.skie` 镜像、入口、目标平台和 profile，输出单个库文件：
  - 共享库（`.so` / `.dylib` / `.dll`）：把预编译嵌入式运行时归档、AOT 生成的
    代码对象、嵌入式 manifest/注册表和导出配置链接成一个库；对外只导出
    `ski_engine_*` 等明确 C API，内部符号隐藏；
  - 静态归档（`.a` / `.lib`）仅作为 CLI 内部打包时合并运行时材料和 AOT 对象的
    中间产物，不对外提供、不进入 SDK；嵌入式 standalone 交付统一为自包含共享库
    （Linux `.so`、macOS `.dylib`、Windows `.dll`），由宿主直接链接或加载。
- CLI 打包流程：
  1. 前端解析并生成单文件 `.skie` 字节码镜像；native 级别则生成平台相关 AOT
     provider 对象（需要可用 LLVM 工具链）；
  2. 按当前 CLI 版本、目标平台、profile 和 ABI 选择发布包中的匹配嵌入式运行时；
  3. 将运行时归档、可选 AOT 代码、manifest 与入口注册一起链接/归档成单库；
     若最终库依赖非系统第三方动态库，则整理为带平台字符串的目录交付；
  4. 校验导出符号、helper table / runtime ABI / 版本、第三方依赖闭包，必要时
     裁剪或签名。
- 约束：
  - 发布资产和 CLI 必须来自同一版本/构建配置，CLI 必须拒绝不匹配的嵌入式产物；
  - AOT 代码不能依赖运行时临时写出 provider 文件，helper table 应在同一库/进程内解析；
  - 共享库内部是唯一 runtime，宿主不再链接第二套 Ski runtime；
  - Windows 嵌入式运行时自身静态链接 compiler runtime 与启用的第三方库，
    最终 `.dll` 只允许依赖 Windows 系统 DLL / UCRT，不进入第三方 DLL 目录；
  - 宿主可见边界只暴露 C ABI 与共享库；不要求宿主编译器与 Ski 运行时使用相同
    C++ 标准库 / ABI，也不发布可供宿主静态链接的 runtime 归档；
  - `native` 级别允许打包裁剪源前端 / VM 的 AOT-only 运行时，此时不提供动态源码求值；
    `bytecode` 级别则保留嵌入式 VM / JIT 与字节码前端兼容路径；
  - AOT 代码生成所需的 LLVM 工具链必须在打包时可用，或在发布版中提供受控路径；
  - 代码/入口元数据随库保存，使宿主只需加载最终库并通过 C API 调用嵌入式入口。

### 5.2 宿主 SDK 目录：`ski embed sdk`

除了直接交付最终 standalone 库/可执行文件，还提供单独命令生成给宿主开发者使用的
SDK 目录（E5 已实现；`ski embed sdk` 与 `ski embed pack --layout=sdk` 等价）。
SDK 始终按平台组织并包含头文件、最终共享库、第三方依赖、导入库（Windows）、
打包元数据以及 CMake / pkg-config 描述：

```text
ski embed sdk <input.ski|input.skie> -o <name>
    [--level=bytecode|native] [--profile=embed|app|full]
    [--target=<os>-<arch>] [--runtime <embed-runtime>] [--version <version>]
```

约束与行为：

- 输出目录统一为 `<name>-<os>-<arch>/`（已带平台字符串时不重复添加）；
- 输入可为源码或 `.skie`；`bytecode` 级别将 `.skie` 镜像与嵌入式运行时打包，
  `native` 级别将 AOT provider 与运行时打包；最终共享库始终是原生二进制；
- 目录内不复制原始 `libski_engine_embed.a`、不重复放置 `libski_engine` 共享库、
  不放中间 `.skim` / `.skie` provider 文件；SDK 内只有一份最终 runtime 实现；
- Linux / macOS 目录示例：

  ```text
  app_embed-linux-x86_64/
    include/ski/ski_engine.h
    lib/libapp_embed-linux-x86_64.so
    lib/ski/<third-party shared libraries>
    lib/pkgconfig/app_embed.pc
    lib/cmake/app_embed/app_embedConfig.cmake
    share/ski/embed-manifest.json
    share/doc/ski/LICENSE
  ```

- Windows 目录示例：

  ```text
  app_embed-windows-x86_64/
    include/ski/ski_engine.h
    bin/app_embed-windows-x86_64.dll
    lib/app_embed-windows-x86_64.dll.a
    lib/cmake/app_embed/app_embedConfig.cmake
    share/ski/embed-manifest.json
    share/doc/ski/LICENSE
  ```

- `embed-manifest.json` 记录 CLI / 运行时版本、ABI / helper table / runtime 摘要、
  profile、level、目标平台、入口、库文件名、依赖列表和导出 C API；
- CMake / pkg-config 导入目标统一暴露 `ski_engine_*` C API；宿主只需要
  `#include <ski/ski_engine.h>` 并链接最终共享库；
- `ski embed sdk` 是 `ski embed pack --layout=sdk` 的等价显式入口，普通
  `ski embed pack` 只输出 standalone 交付，不自动复制头文件和 SDK 描述文件。

## 6. 验收门槛

- C++ / Ski 前端差分：语法、类型检查边界、诊断、宏与错误恢复一致；
- stage0 / stage1 / stage2：固定点结果一致，自举编译器可重复构建；
- 性能：直接脚本 / REPL 冷启动、编译类负载达到既定基线后才切换默认前端；
- 正确性：完整测试、ASan / LSan、Windows / Linux 回归通过后再评估进一步优化；
- 共享库（启用时）：Linux / Windows 加载、卸载、内存与线程生命周期测试通过，
  且不出现双 runtime 状态冲突。

## 7. Opt-in 前端切换

在默认前端完全切换前，先保留 C++ oracle / fallback，并提供显式 opt-in 开关：

- `SKI_FRONTEND=seed`（或 `ski`）或命令行 `--frontend=seed` 将 `ski lint`、`ski image build` 以及直接脚本执行切换到自举 seed frontend；默认仍使用 C++ 前端。
- seed 前端以 stage1 driver 形式运行，首次按源码哈希构建并缓存 `.skim` 镜像；`SKI_FRONTEND_DRIVER` 可指定自定义 driver / 预编译镜像，`SKI_SEED_FRONTEND_CACHE=0` 可禁用缓存。
- `ski lint --frontend=seed` 支持 `--format=text|json`、`--typecheck=...`、`-I`、`--encoding` 与 `-` 输入；诊断由 seed frontend 生成并转换回现有 lint JSON / 文本格式。
- `ski image build --frontend=seed` 支持 `--compress`、`--strip-source`、`--allow-source`、`--level=native` 等镜像选项，将 seed codegen 结果解码后重新按运行时镜像配置编码。
- 直接脚本执行通过 seed frontend 编译到临时镜像再执行；REPL 在性能达标前仍使用 C++ 前端（seed 模式会明确报错）。
- 回归用例：`tools/check_seed_frontend_cli.py`（CTest `frontend_seed_cli_test`）。
