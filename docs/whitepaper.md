# Ski 语言白皮书

[English](whitepaper.en.md) | 中文

**面向 Web 后端、科学计算与 AI 训练/推理的函数式渐进类型语言**

> 适用基线：v0.3.0  
> 项目仓库：[https://github.com/ski-lang/ski]
> 本文阐述 Ski 的设计动机、语义模型、类型规则与工程交付方式；实现细节与最新状态以仓库文档及发布说明为准。

---

## 0. 摘要

Ski 是一门面向 **Web 后端、科学计算与 AI 训练/推理** 的现代函数式渐进类型语言。它用一套统一的语言语义覆盖交互式脚本、数据处理、网络服务、模型训练/推理与嵌入式部署的完整链路，避免在不同阶段切换多门语言和多套运行时。

在范式上，Ski 以**函数式核心**为骨架：函数是一等值，支持闭包、高阶函数、函数类型、代数数据类型（`struct` / `enum`）、模式匹配、管道组合与惰性 generator；数据默认采用值语义与不可变 UTF-8 文本，鼓励无副作用的转换与组合。同时，Ski 并不追求纯函数语言：局部赋值、循环、I/O、`ref` 共享可变状态以及显式错误路径作为受控能力存在，使脚本、服务与数值计算能够务实地表达副作用。

Ski 的设计围绕四个原生支柱展开：

1. **原生向量/矩阵运算**：`tensor` 是语言内建值类型，原生提供多种紧凑 dtype、shape/stride/view、逐元素与矩阵运算、归约与线性代数，并支持 SIMD 与并行；OpenBLAS、设备后端等作为可选插件存在，不改变默认语义。未来 GPU 支持同样通过携带 device 信息的 `tensor` 与厂商中立设备后端插件接入，CPU 语义保持默认与兼容。
2. **原生 UTF-8 字符串**：`string` 是不可变 UTF-8 文本，按 Unicode 码点索引与计数；`bytes` 负责原始二进制；编码转换、归一化与字节视图边界显式表达。
3. **高效 COW 值类型**：`list`、`dict`、`set`、`deque`、`struct`、`enum`、`tensor` 等默认采用写时复制值语义：读取共享底层存储，写入时分离，避免隐藏别名。
4. **GC 托管的显式 `ref` 类型**：普通值默认不隐式共享；需要共享可变对象身份时显式使用 `ref T` / `weak T`。`ref` 强引用由引用计数管理，强引用环由环回收器处理，不是移动式 tracing GC。

类型系统围绕“默认安全与渐进严格”设计：标量保持极简（通用数值只有 64 位 `int` 与 IEEE 754 `double` `float`），渐进检查、结构化 `proto` 协议、调用点泛型实例化、联合/交集类型与流敏感收窄共同降低心智负担；值类型与 `ref` 类型在类型层面显式区分，错误通过 `result` / `error` / `on error` 值化处理。

运行时以**有栈（stackful）fiber** 为并发调度基础：普通函数可以在任意调用深度挂起与恢复，不需要 async 函数着色或状态机改写。同一套语义贯穿 AST 参考解释器、字节码 VM、JIT 与 native-AOT，并可通过 `.skim` / `.skie` 字节码镜像、C API、单文件共享库、SDK 与追加式预编译 runtime 交付。

---

## 1. 为什么需要 Ski

### 1.1 现有语言栈的断层

今天的工程系统通常需要在多种语言和运行时之间拼接：

- **数据与科学计算**往往依赖动态语言及数值库（如 Python + NumPy/PyTorch），开发效率高，但静态约束、部署形态与运行时边界较弱；
- **Web 后端**常使用另一套语言与运行时，强调并发、I/O、服务治理与稳定部署；
- **嵌入式脚本 / 插件**要求裁剪体积、稳定 C ABI 与跨平台交付；Lua、QuickJS 等轻量脚本引擎在类型表达、并发/模块化、原生数值与 tensor 能力以及工程化工具链上往往不足，复杂场景经常不得不额外引入更重的运行时或宿主语言粘合层，造成同类能力重复建设；
- **AI 训练/推理**在数据探索、训练与线上服务之间的模型、数值类型、并发和序列化边界经常割裂。

这种拼接带来持续成本：数据复制、类型与精度转换、隐藏别名、部署依赖碎片化，以及“同一段逻辑在不同语言中语义不一致”。

### 1.2 具体痛点

1. **文本与二进制边界混乱**：现实文本编码种类繁多（UTF-8 / UTF-16 / GBK / GB18030 等），字节串与文本混用、隐式编码转换与重复拷贝不仅产生大量边界错误，也容易导致乱码与性能损耗；
2. **容器默认引用语义**：复制与共享难以区分，写操作可能穿过别名影响远端状态，并发与重构风险高；
3. **数值类型碎片化**：多种整数位宽、浮点精度和隐式提升规则增加心智负担、重载歧义与 FFI 转换成本；
4. **数值/矩阵运算与语言脱节**：数组常是外部库对象，类型系统、运行时值语义、并发传输与部署无法统一；
5. **交付链断裂**：脚本、字节码镜像、原生 AOT 与嵌入式宿主往往需要不同的构建和运行方式。

### 1.3 Ski 的回答

Ski 不是把上述能力简单堆叠，而是将它们收敛到同一套语义模型：

- **统一语言**：同一套语法、类型系统与运行时语义覆盖后端服务、科学计算、AI 训练/推理脚本和嵌入式宿主；
- **统一内存模型**：默认 COW 值语义 + 显式 `ref`，同时服务于数据计算、并发与重构安全；
- **统一数值模型**：通用标量极简（`int` / `float`），密集数值数据由原生 `tensor` 显式选择 dtype 与布局；
- **统一类型模型**：渐进类型、结构化协议与调用点泛型实例化，兼顾脚本灵活性与生产可检查性；
- **统一交付链**：同一份 BytecodeIr 可被 VM、JIT、native-AOT 执行，并可打包为通用镜像、嵌入式镜像或宿主共享库。

---

## 2. 目标场景与设计约束

### 2.1 三类目标负载

| 场景 | 核心需求 | Ski 对应机制 |
| --- | --- | --- |
| **Web 后端** | 高并发连接、异步 I/O、HTTP/TLS/WebSocket、数据库/KV、进程与 worker、优雅关闭、可部署交付 | 有栈 fiber/task/generator、`std.net` / `std.http` / `std.tls` / `std.websocket` / `std.server`、`std.db` / `std.kv`、`Shared`/`Locked`、`.skim` / native-AOT / SDK |
| **科学计算** | 数组/矩阵、线性代数、数值语义可预测、交互式探索、C/FFI 互操作、性能 | 原生 `tensor`、dtype/shape/stride/view、SIMD/OpenBLAS、`std.linalg`、`std.complex`、`int`/`float` 极简标量、FFI、REPL |
| **AI 训练/推理** | 张量运算、低精度 dtype、自动微分、批处理、并行/后端加速、推理嵌入部署 | `tensor` 多 dtype、`std.nn` forward、`std.grad` 反向模式自动微分、`std.train` 数据/批组合、OpenBLAS/设备后端插件接口、native-AOT + `.skie`/SDK |

### 2.2 共同约束

三类负载共享同一语言，因此设计必须同时满足：

- **默认安全**：值语义、显式共享、显式错误路径，不为了性能引入不可审计的隐式状态；
- **渐进严格**：不强迫脚本用户一开始写满类型，同时允许生产代码启用严格检查；
- **数值高效**：原生 tensor、SIMD 与可选高性能后端并存，且不牺牲默认语义一致性；
- **并发可预测**：有栈 fiber 调度 + 显式线程共享能力 + data-only 跨线程快照；
- **交付一致**：脚本、服务、镜像、native-AOT 与嵌入式 SDK 共用一套语义和字节码格式。

### 2.3 非目标

- 不构建类继承 OO 体系；
- 不采用移动式 tracing GC，也不要求用户手动管理 `ref` 环；
- 不把完整训练框架、模型仓库或 GPU 厂商接口塞进语言核心；
- 不在默认构建中强制依赖 LLVM、CUDA 或某一数据库客户端库；
- 不承诺 native 插件 ABI 与字节码镜像具有相同的跨版本兼容边界。

---

## 3. 设计支柱

### 3.1 原生向量与矩阵运算

`tensor` 是语言内建值类型，而非仅存在于某个外部库中的动态对象：

- 显式 **dtype**：`i8` / `i16` / `i32` / `i64`、`u8` / `u16` / `u32`、`f16` / `bf16` / `f32` / `f64`、`complex64` / `complex128`；
- 显式 **shape / stride / view**：`slice`、`transpose`、`reshape` 等遵循视图/布局与 COW 规则；
- 原生 **逐元素运算、比较、归约、矩阵乘与线性代数**（`std.linalg`）；
- 支持的路径使用 **AVX2 / NEON SIMD** 与并行分块，也可绑定 **OpenBLAS/LAPACK** host-op 插件或设备后端；
- **后端插件只替换实现，不改变默认语义**：API、shape、dtype、错误 kind 与确定性默认行为保持一致；插件缺失时仍可回退默认实现；
- **面向未来的 GPU / 设备扩展**：`tensor` 类型将设备（device）作为值语义的一部分，支持设备查询/选择、显式 host↔device 传输与同设备校验；GPU kernel、流/事件与异步调度通过独立 device backend 插件 ABI 接入，厂商接口不进入语言核心；默认构建继续保持纯 CPU、跨平台和字节码可移植。

### 3.2 原生 UTF-8 字符串

- `string` 是不可变 UTF-8 文本；`length()` 与下标按 Unicode 码点计数，`s[i]` 返回 `char`；
- `bytes` 是独立的原始二进制值类型，支持按字节索引与修改，可保存任意字节（包括 `0x00`）；
- 编码转换、Unicode 归一化（NFC/NFD/NFKC/NFKD）与 casefold 都通过显式 API 表达；隐式比较、拼接和下标不会悄悄归一化；
- 标识符使用 NFC quick-check，减少视觉相同但码位不同的名称混淆；
- 源文件默认 UTF-8，支持 BOM 自动识别与显式源编码（GBK/GB18030 等）；
- `std.string.as_bytes(s)` 提供只读 bytes 视图（共享底层存储、不复制字符数据），适合词法扫描等只读字节场景；需要修改时显式使用 `std.bytes.from_string`。

### 3.3 高效 COW 值类型

- 赋值、传参与返回默认是**值语义**：读取共享底层存储，写入按需分离；
- 容器与复合值（`list`、`dict`、`set`、`deque`、`struct`、`enum`、`tensor`）遵循一致的 COW 模型；
- 值语义消除“修改一个变量却意外改变另一个变量”的隐藏别名问题，也使跨线程值快照语义清晰；
- 性能敏感更新可通过显式 in-place API 或 `ref` 共享目标控制，权衡由调用方显式选择；
- 字符串不可变，`bytes` 与容器是可变值，避免“值/引用”语义混杂。

### 3.4 GC 托管的显式 `ref` 类型

- 需要共享可变身份或环状图时显式使用 `ref T`；需要非拥有观察时使用 `weak T`；
- `ref` 强引用由引用计数管理，强引用环由环回收器清理，用户无需手动断环；
- 普通 COW 值不会隐式共享对象身份，因此并发与重构中只有显式 `ref` 才产生共享可变路径；
- `ref` / `weak` 是线程本地的；跨线程共享需通过 `std.ref.snapshot` 取值快照、data-only 消息或显式 `Shared` / `Locked` 能力句柄；
- 该模型避免了移动式 tracing GC 对宿主嵌入、FFI 指针和延迟的干扰，同时保留对共享图对象的自动生命周期管理。

### 3.5 标量极简主义：一种 `int`、一种 `float`

Ski 的通用数值标量刻意保持极简：

- **`int`**：64 位有符号整数，溢出明确报错，不做静默回绕；
- **`float`**：IEEE 754 双精度 `double`；
- **`byte`**：`0..255` 语义专用字节类型（用于 `bytes`、二进制协议等）；
- **`char`**：Unicode 标量值（用于字符串/文本语义）；
- 不提供 `int8/int16/int32/int64/uint32/...` 作为通用标量类型族。

设计理由：

1. 在 x86-64 / ARM64 等主流平台上，64 位整数与双精度浮点都有原生寄存器与指令支持，几乎没有额外运算成本；
2. 统一位宽消除多整数类型之间的截断、符号扩展、提升规则与重载歧义，降低心智负担；
3. 8 字节标量在脚本、服务与业务数据场景中的内存开销可接受；真正需要紧凑布局、原生向量/矩阵运算与 SIMD 吞吐的密集数据由语言**原生支持的 `tensor` 类型及其显式 dtype** 统一负责。

因此 Ski 的分工清晰：**通用标量极简，密集数值数据由原生 `tensor` 的显式 dtype 承载，二进制数据交给 `bytes`**。

### 3.6 函数式核心与受控可变性

Ski 将函数式范式作为语言核心，同时保留受控的命令式与副作用能力：

- **函数是一等公民**：支持函数类型、闭包、高阶函数、匿名 lambda/rest 参数、命名函数与方法装饰器、`|>` 管道与 `std.fn.compose/pipe` 组合；
- **代数数据类型与模式匹配**：`struct` / `enum`（含载荷变体）作为数据建模基础；`match` 支持变体模式、字段模式、序列/字典模式、守卫与收窄；泛型与结构式 `proto` 协议用于抽象能力；
- **惰性与组合**：generator 基于 fiber，既是惰性序列也是可发送值的协程；`std.iter` 等提供函数式数据转换组合；
- **值语义支撑函数式数据流**：COW 容器/tensor 与不可变 `string` 让“返回新值而非原地修改”自然高效，避免隐藏别名破坏引用透明性；
- **副作用显式、可控**：局部赋值、循环、I/O、`ref` 共享可变对象与错误路径均通过明确语法/类型表达；`ref` / `weak`、`Shared` / `Locked` 让共享边界可审计，错误通过 `result` / `error` / `on error` 值化处理；
- **务实的非纯设计**：不强制 monad/IO 类型包裹所有副作用，也不要求完全消除可变状态；目标是让函数式组合成为默认风格，同时让确需的命令式与共享可变逻辑保持清晰、局部、可检查。

### 3.7 设计原则的统一

Ski 的总原则是：**默认值语义、显式共享、原生数据域类型、函数式核心与同一套运行时语义**。

```text
                    ┌──────────────────────────────┐
                    │       Ski 统一语义与类型      │
                    └──────────────┬───────────────┘
        ┌──────────────────────────┼──────────────────────────┐
        ▼                          ▼                          ▼
   COW 值类型                显式共享 ref/weak          原生数据域类型
(list/dict/struct/...)     (refcount + cycle GC)     (string/bytes/tensor)
        │                          │                          │
        └─────────────── 并发快照 / 消息传递 / FFI ───────────┘
```

函数式组合负责表达“数据如何转换”，COW 值语义保证转换默认无隐藏共享；`ref` / `weak` 与线程能力句柄负责显式共享；原生 `string` / `bytes` / `tensor` 让数据域计算与类型系统、并发传输和交付链路共享同一套语义。

---

## 4. 类型系统设计

### 4.1 渐进类型：从脚本到生产

Ski 不强制所有代码写类型注解：

- 不写类型也能运行；
- 支持类型标注、函数类型、容器泛型、结构体/枚举字段类型等；
- 检查强度可通过 `--typecheck=off|loose|warn|strict` 或 `SKI_TYPECHECK` 配置；
- AST、VM、JIT 与 native-AOT 共享同一套语言语义和测试基线。

类型检查的目标不是替代运行时，而是在需要时把约束前移到编译/检查阶段；同一份程序可随着项目成熟逐步收紧检查强度。

### 4.2 值类型与 `ref` 类型的类型边界

- 普通 `T` 类型在语义上是值；`ref T` / `weak T` 才表达共享身份与弱观察；
- 容器与 tensor 使用 COW 值语义；`ref` 指向共享目标并支持可变写回；
- 可空类型 `T?`、可选链 `?.`、`weak T` 的升级（`upgrade()`）在类型上显式表达；
- `ref` / `weak` 不能跨线程传递；跨线程需要快照或显式共享能力句柄。

### 4.3 结构化 `proto` 协议

Ski 用 `proto` 声明结构式契约：

```ski
proto Drawable {
  func draw(self);
}

struct Point {
  x: int;
  y: int;
  func draw(self) {
    println("point");
  }
}

func render(x: Drawable) {
  x.draw();
}
```

- 匹配依据是方法名、参数个数/类型、`self` 接收者与返回类型，不需要显式 `impl` 声明；
- 支持默认方法体；无默认体的方法需由 inline/`impl` 方法实现；
- 没有类继承体系，没有 `trait`/显式实现绑定；
- 泛型约束可直接使用协议与组合约束（如 `<T Hashable & Drawable>`）；
- 未标注类型的方法调用按运行时能力查找；`x is Proto` 按结构签名检查。

### 4.4 泛型与调用点实例化

- 支持泛型 `struct` / `enum` / `proto` / 自由函数，支持约束与默认类型参数；
- 隐式泛型参数在调用点按实参推断并实例化；不在定义时猜测未标注参数的约束；
- 泛型函数体在调用点按实参实例化检查，返回分支按期望类型校验并回填结果类型；
- 泛型 lambda 与函数值可以经返回值、参数、赋值、`let` 绑定和未标注 struct 字段流转，保留泛型签名；
- 间接调用/多态函数值在调用点推断返回类型；
- 类型实参只参与静态检查，运行时类型擦除；泛型元数据可通过 `std.meta` 查询。

### 4.5 union / intersection / 可空与流敏感收窄

- `A | B` 表示 union，`A & B` 表示 intersection，`T?` 等价于 `union[T, null]`；
- `is`、`match`、`?.` 与控制流分析提供类型收窄；
- union/intersection 在运行时按成员校验；容器/字段路径收窄在赋值后安全回退；
- 类型系统通过静态检查提前拒绝明显不满足约束的调用与赋值，但不阻止渐进脚本运行。

### 4.6 错误模型

- 语言提供 `result` / `error` 值类型与 `on error(e) { ... }` 结构化错误处理；
- 错误带有明确 kind（例如 `tensor.*`、`embed.*`、`io.*` 等分类），并可由脚本检查；
- 内建错误路径不静默吞错；`try!` / `catch!` 等宏/语法糖在需要时显式展开错误处理；
- 错误路径不执行用户代码（例如结构化值格式化诊断不会触发自定义方法）。

### 4.7 类型与运行时表示

- 编译产物 BytecodeIr 携带指令、常量、位置表与类型/声明元数据；
- 静态类型检查发生在构建/加载阶段；运行时保持值类型标签与必要约束校验；
- 类型元数据支撑 `std.meta`、动态类型查询、结构式协议检查与镜像校验；
- 运行时值模型保持轻量且可跨平台移植，不依赖指针宽度或平台特定布局。

### 4.8 设计代价与边界

- 结构化类型带来更灵活的组合，但错误信息需要专门设计以保持可读性；
- 渐进类型并非零成本：`any` 与未标注边界仍需要运行时检查；
- 调用点泛型实例化提升了表达能力，但增加类型检查器复杂度（递归重入需保护）；
- 不支持泛型方法、`impl Box<int>` 特化、泛型继承等能力，保持类型模型可理解；
- 不支持函数类型作为 `is`/模式匹配目标，避免复杂的运行时函数类型身份问题。

---

## 5. 运行时与内存模型

### 5.1 值语义与 COW

- 容器和 tensor 默认 COW：复制只增加引用计数，写操作检测共享后分离；
- `list` / `dict` / `set` / `deque` 与 struct/enum 遵循一致的值语义；
- COW 使“传值”和“返回值”既不产生隐式别名，也避免每次都深拷贝；
- 性能敏感修改可使用显式 in-place 方法或 `ref` 共享目标，权衡由调用方显式选择。

### 5.2 UTF-8 与字节

- 文本与二进制严格区分：`string` 是 UTF-8 文本，`bytes` 是原始字节序列；
- 字符串不可变，`bytes` 可修改；
- 编码转换、Unicode 归一化、casefold、错误模式（strict/replace/ignore）显式指定；
- `std.string.as_bytes` 提供只读零拷贝视图（无存储字符串回退为只读拷贝），`std.bytes.from_string` 提供独立拷贝。

### 5.3 内存管理：引用计数与 `ref` 环回收

- 普通值依靠引用计数管理生命周期；
- `ref` 强引用环由环回收器/作用域标记机制清理，用户无需手动断环；
- `weak` 保存身份与代际信息，目标回收后升级为 `null`；
- 不使用移动式 tracing GC：对象地址稳定，便于 FFI、宿主嵌入与确定性资源管理；
- 线程本地 `ref` 堆与跨线程 data-only 快照/显式共享能力分工明确。

### 5.4 标量与数值语义

- `int` 为 64 位有符号整数，溢出报错；
- `float` 为 IEEE 754 `double`；
- `byte` 在 `0..255` 下按 8 位无符号语义截断；`char` 与 Unicode 码点一一对应；
- `int` / `float` 与 `byte` / `char` 的转换通过显式构造或受控隐式规则完成，避免隐式精度丢失。

---

## 6. 并发、服务与 Web 后端

### 6.1 有栈 Fiber 与 task

- **有栈（stackful）协程**：每个 fiber 拥有独立调用栈；挂起/恢复可以在普通函数的任意调用深度发生，包括经过高阶函数、回调、装饰器或标准库辅助函数的路径，不要求调用链上的函数显式标注 `async` 或改写为状态机；
- **无函数着色**：`launch` 启动 task，`await` 等待 task 结果，`std.task.wait!` 提供宏形式，`std.task.scope` 管理子任务生命周期、等待、取消与错误传播；同步写法与异步挂起共享同一套普通函数语法；
- **挂起不阻塞 OS 线程**：异步 I/O 通过事件循环（libuv）推进，task 在当前 fiber 挂起时调度器可以运行其他 fiber；
- **generator 同样基于 fiber**：`std.generator` 支持发送值语义，`yield` 可以出现在普通函数调用链中；
- **代价与权衡**：每个 fiber 持有独立栈空间，换来任意点挂起与组合能力；相比无栈 async 状态机，不需要拆分函数或传播 Future 类型，更适合复杂回调、生成器与递归组合场景。

### 6.2 线程、进程与共享

- `std.thread.Channel` 提供有方向端点对、有界/无界/rendezvous lane、`select` / `broadcast`；
- 线程间通过 data-only `Message` 快照传递；普通值复制/COW，`ref` 不能直接跨线程；
- `std.thread.Shared` 提供不可变跨线程共享快照；`std.thread.Locked` 提供显式锁保护共享单元；
- `std.entry.encode` / `std.thread.spawn_entry` 支持将入口及依赖图（BytecodeIr、upvalue、全局、模块命名空间）序列化后跨进程启动；
- `std.worker` / `std.process` 支持 worker/进程池、IPC、跨进程共享与进程入口编码。

### 6.3 Web 服务能力

- `std.net` 提供 TCP/UDP/地址/解析等网络原语；
- `std.http` 支持 HTTP/1.1 与可选 HTTP/2（nghttp2）、同步与 task 客户端/服务端、连接池、multipart、重定向、压缩等；
- `std.tls` 基于 OpenSSL 提供客户端/服务端 TLS、ALPN、SNI 多证书、mTLS、会话复用与证书热重载；
- `std.websocket` 基于同一网络/任务运行时；
- `std.server` 统一 fiber / threads / processes 服务模型，支持 HTTP/TLS/WebSocket/自定义协议 adapter；
- 生产部署支持平台滚动更新与 `SIGTERM` drain，等待在途请求完成后退出。

### 6.4 数据存储边界

- `std.db` 内建 SQLite 驱动；PostgreSQL / MySQL-MariaDB 驱动为可选编译能力，未来按独立插件路线交付；
- `std.kv` 内建 SQLite 存储；RocksDB / LevelDB 为可选后端，未来同样适合插件化；
- `std.cache` 提供 Redis/Valkey 客户端能力（协议实现基于内置网络栈，不强制额外客户端库）。

---

## 7. 科学计算与 AI 训练/推理

### 7.1 原生 tensor 计算

- 支持 `std.tensor.from_list`、dtype 转换、shape/stride/view、广播、逐元素与归约运算；
- `std.linalg` 提供 Vector / Matrix 与 LU、solve、inverse、det、QR、SVD、Eigh、Cholesky、lstsq 等线性代数能力；
- `std.complex` 提供复数类型与运算；
- CPU 路径内置 SIMD 与线程分块；OpenBLAS/LAPACK 作为可选 host-op 插件；
- `std.array` / `std.matrix` 提供带下标与切片视图语义的包装类型（`Array` / `Vector` / `Matrix`）。

### 7.2 自动微分与训练原语

- `std.nn` 提供 forward-only 神经网络数学与轻量层（linear、layer_norm、attention、conv2d 等）、loss 与采样辅助；不包含模型文件、tokenizer 或完整推理运行时；
- `std.grad` 提供基于显式 Tape 的反向模式自动微分，只在显式 `std.grad.*` 运算中建图，不影响默认推理路径；
- `std.train` 提供薄层数据集与批处理组合；
- 完整训练框架、优化器/分布式训练、模型仓库、GPU kernel 与模型格式运行时按生态/插件/后续阶段组织，不强行绑定进语言核心语义。

### 7.3 AI 推理与部署

- `.skim` 应用镜像与 `.skie` 字节码镜像可以承载推理脚本与预处理/后处理管线；
- native-AOT 将 BytecodeIr 编译为原生 provider，适合对启动/运行性能敏感的推理服务；
- `ski embed pack/sdk/append` 支持将推理逻辑封装为宿主可加载的共享库或 SDK，嵌入现有服务；
- GPU / device backend 采用独立 C ABI 插件路线，主解释器保持厂商中立；当前已完成设备查询/选择接口（G0/G0.5），设备内存与 kernel 按阶段扩展。

### 7.4 Tensor 的 GPU / 设备后端演进

GPU 支持是 `tensor` 类型与运行时的长期演进方向，设计边界如下：

- **设备是一等语义**：`tensor` 值携带 device 信息；`std.tensor.devices()` 查询可用设备，`to_device` 等显式接口负责跨设备迁移，操作要求输入位于兼容设备，避免隐式拷贝；
- **厂商中立插件层**：CUDA 与其他 GPU 后端通过 `backends/common/include/ski_device_backend.h` 的 C ABI（`ski_device_backend_descriptor`）作为可选共享库加载；厂商 SDK 不成为主程序的默认构建依赖；
- **不破坏默认语义**：CPU 仍是默认后端；未安装或未启用设备后端时，请求 GPU 设备返回明确的 `tensor.device_unavailable` 类错误，而不是静默回退到 CPU 或改变结果语义；
- **分阶段落地**：设备查询/选择接口（G0/G0.5）已具备；后续按阶段推进设备分配与显式传输/同步、逐元素 kernel、矩阵乘（cuBLAS 等）、归约/NN、attention、fiber/流协同与显存池；
- **与交付边界的一致性**：`.skim` / `.skie` 字节码保持平台无关；GPU 能力属于设备后端插件的运行时能力，native 插件不在字节码兼容承诺内；CPU native-AOT 与嵌入式 SDK 仍可在无 GPU 环境运行。

---

## 8. 执行、交付与嵌入

### 8.1 一套语义，多种执行后端

- **AST 参考解释器**：语义参考实现与回退路径；
- **字节码 VM**：执行 BytecodeIr，支持内联缓存与快速路径；受支持的 64 位平台默认启用 JIT；
- **JIT**：基于 vendored asmjit，在运行时按阈值编译热函数；`SKI_JIT=0` 可关闭；
- **native-AOT**：`--level=native` 使用 LLVM 工具链将 BytecodeIr lowering 为原生 provider 并嵌入镜像；缺失或非法 lowering 在构建期报错，运行时不静默回退 VM。

### 8.2 字节码镜像格式

- **`.skim` 应用镜像**：通用应用镜像；默认 bytecode 级别跨平台可移植，`--level=native` 生成带平台后缀、嵌入原生 provider 的镜像；
- **`.skie` 嵌入式字节码镜像**：独立 `SKIEMB` magic、bytecode-only、不含 runtime、平台后缀或源码文本；hermetic：用户模块、内嵌 std 及 import 闭包全部写入 module table；
- 追加容器：`[runtime bytes][payload bytes][u64 payload_size LE][8-byte magic]`，`.skim` 使用 `SKIPKIMG`，`.skie` 使用 `SKIPSKIE`；不要求 LLVM/链接器。

### 8.3 嵌入式交付与 SDK

- **嵌入式 C API**：`ski_engine` 提供引擎生命周期、宿主函数注册、求值/调用、值访问与任务投递；
- **`ski embed`**：
  - `build/inspect`：生成/检查 `.skie`；
  - `pack --level=bytecode|native`：生成单文件 bytecode 共享库或 native-AOT 共享库；
  - `sdk`：生成自包含 SDK（头文件、共享库、pkg-config 与 CMake config）；
  - `append`：将 `.skie`/`.skim` payload 追加到预编译 runtime，交付无链接器运行形态；
- **profile**：`embed` / `app` / `full` 只是构建期能力集合；在镜像/嵌入兼容身份上 `full` 归一化为 `app`。`v0.3.0` 对外以 `app` 口径发布；`full` 作为源码构建的完整能力档；未来将数据库/KV 等高依赖特性逐步转为独立插件。

### 8.4 字节码兼容基线

从 v0.3.0 起冻结第一个长期兼容基线：

- `.skim` 容器格式 v10；
- `.skie` 容器格式 v2；
- BytecodeIr ABI 3010；
- 追加容器 magic 与 payload 校验规则。

约定：

1. **版本区间**：运行时按 `[min_supported, current]` 支持区间保留旧 decoder；区分“版本过旧”和“版本过新（需要更新 runtime）”；
2. **扩展机制**：header/payload 新增字段走 `BCX1` 可选/必需 TLV 扩展块；未知可选扩展跳过，未知必需扩展报需要更新 runtime；tag/opcode/flags 编号永不复用；
3. **std 指纹策略**：`.skie`/`.skim` 的 `std_fingerprint` 仅作诊断元数据（镜像携带自身编译的 std 模块），不因普通 std 变更拒绝旧镜像；`.skibc` 磁盘缓存仍保持严格指纹作为缓存失效条件；
4. **opcode 冻结**：`Op` 数值显式编号且永久不变，新 opcode 只能追加在 `Count` 之前；未知 opcode 明确报更新 runtime；
5. **兼容门禁**：`tests/fixtures/bytecode/` 保存旧格式 golden fixtures，`bytecode_compat_test` 在 CI 中验证新 runtime 持续读取旧字节码。

native provider / native 插件绑定平台 ABI，不纳入上述字节码兼容承诺。

---

## 9. 插件与扩展边界

Ski 的扩展按清晰接口划分为几类：

- **OpenBLAS/LAPACK 插件**：可选 tensor host-op 加速插件，独立共享库、显式加载，只替换实现不改变默认语义；
- **Device backend 插件**：面向 GPU 等设备的独立 C ABI（`ski_device_backend`），主程序保持厂商中立；
- **Tensor op 插件**：`ski_tensor_plugin` C ABI，支持注册 op、引用计数绑定与安全卸载；
- **Native module / FFI**：`std.ffi` 与 native module 静态/动态扩展；
- **未来 DB/KV 插件**：MySQL/PostgreSQL 作为 `std.db` 能力型插件，RocksDB/LevelDB 作为 `std.kv` 后端插件，各自携带平台依赖，按需安装；不等同于 OpenBLAS 的优化 fallback 语义。

原则：**核心保持通用与可预测，可选第三方依赖通过版本化 C ABI 插件隔离；插件不进入字节码兼容基线。**

---

## 10. 现状与演进

### 10.1 v0.3.0 基线

- 渐进类型、结构 `proto`、泛型调用点实例化、控制流收窄与错误模型；
- 原生 `tensor` / `std.linalg` / `std.nn` / `std.grad` / `std.train` 基础能力；
- Web 后端网络、HTTP/1、可选 HTTP/2、TLS、WebSocket、server 与并发运行时；
- AST/VM/JIT/native-AOT 执行链路与 `.skim` / `.skie` 字节码镜像；
- `ski embed build/inspect/pack/sdk/append` 与 `ski_engine` C API；
- v0.3.0 字节码兼容基线与 golden fixture 自动验证。

### 10.2 演进方向

- 将 MySQL/PostgreSQL、RocksDB/LevelDB 等高依赖能力插件化，保持 `app` 基础运行时精简；
- 继续扩展 native lowering 覆盖与 AOT/JIT 性能；
- 扩展 `tensor` 的 GPU/device 支持与训练生态：通过厂商中立的 device backend 插件逐步落地设备内存、传输/同步、GPU kernel、流与异步调度；训练框架/模型运行时保持在库或插件层，不污染语言核心语义；
- 推进前端/中端自举（在保留 C++ runtime 与稳定交付的前提下）；
- 强化字节码兼容测试与跨平台发布流水线。

---

## 附录 A：术语表

| 术语 | 含义 |
| --- | --- |
| **COW** | Copy-on-Write，写时复制；读取共享存储，写入时分离 |
| **`proto`** | Ski 的结构式协议声明关键字 |
| **`ref` / `weak`** | 显式共享可变引用 / 非拥有弱观察引用 |
| **BytecodeIr** | 可移植字节码中间表示，镜像与传输的基本单元 |
| **`.skim`** | 通用应用镜像格式（字节码 / native provider 两级） |
| **`.skie`** | bytecode-only 嵌入式镜像格式（`SKIEMB`） |
| **`SKIPKIMG` / `SKIPSKIE`** | 追加容器 trailer magic |
| **profile** | `embed` / `app` / `full` 构建能力档位；镜像兼容身份仅 `embed`/`app` |
| **BCX1** | header/payload 兼容性扩展块格式 |

## 附录 B：参考文档

- **GitHub 仓库**：[https://github.com/ski-lang/ski]
- [`README.md`](../README.md)：语言与工具链总览
- [`SYNTAX.md`](../SYNTAX.md)：词法、语法、类型与求值语义
- [`docs/tutorial.md`](tutorial.md)：从入门到工程化教程
- [`docs/stdlib.md`](stdlib.md)：标准库 API 与行为细节
- [`docs/embed-aot-spec.md`](embed-aot-spec.md)：`.skie` / `ski embed` / 兼容基线规格
- [`docs/aot-plan.md`](aot-plan.md)：AOT 与镜像方案
- [`docs/embedding.md`](embedding.md)：宿主嵌入 C API
- [`docs/backends.md`](backends.md)：计算后端与插件
- [`docs/releasing.md`](releasing.md)：发布与打包流程
- [`docs/release-notes/v0.4.0.md`](release-notes/v0.4.0.md)：v0.4.0 发布说明
- [`docs/release-notes/v0.3.1.md`](release-notes/v0.3.1.md)：v0.3.1 发布说明
- [`docs/release-notes/v0.3.0.md`](release-notes/v0.3.0.md)：v0.3.0 发布说明
