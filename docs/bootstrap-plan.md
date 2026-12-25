# Ski 前端 / 中端自举策略

| 项目 | 内容 |
| --- | --- |
| 状态 | 策略规划（未立项实施，触发条件见 [`roadmap.md`](roadmap.md)） |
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
- 后续中端也迁入 Ski 后，统一输出现有 Proto / bytecode 格式供 C++ AOT 后端消费。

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

发布版应自带嵌入式运行时的构建产物，由 CLI 在打包阶段把“嵌入式运行时 + 嵌入式 Ski 代码”组装成一个最终库文件：

- 发布包提供匹配目标平台 / 架构 / profile 的嵌入式产物，例如
  `ski_engine.h`、`libski_engine_embed.a` 等静态运行时归档，以及版本/ABI/profile
  元数据；优先覆盖 `embed` 档，避免把完整 HTTP / DB / tensor 依赖带入默认嵌入库。
- CLI 提供独立打包子命令（命令名后续确定，例如 `ski embed pack`），输入嵌入式
  Ski 源码或应用镜像、入口、目标平台和 profile，输出单个库文件：
  - 共享库（`.so` / `.dylib` / `.dll`）：把预编译嵌入式运行时归档、AOT 生成的
    代码对象、嵌入式 manifest/注册表和导出配置链接成一个库；对外只导出
    `ski_engine_*` 等明确 C API，内部符号隐藏；
  - 静态归档（`.a`）如提供，只合并对象文件；宿主仍需自行处理系统依赖和编译器
    ABI 兼容，因此共享库是更推荐的跨编译单元交付形态。
- CLI 打包流程：
  1. 前端解析并生成应用镜像 / native AOT provider 对象；
  2. 按当前 CLI 版本、目标平台、profile 和 ABI 选择发布包中的匹配嵌入式运行时；
  3. 将运行时归档、AOT 代码、manifest 与入口注册一起链接/归档成单库；
  4. 校验导出符号、helper table / runtime ABI / 版本，必要时裁剪或签名。
- 约束：
  - 发布资产和 CLI 必须来自同一版本/构建配置，CLI 必须拒绝不匹配的嵌入式产物；
  - AOT 代码不能依赖运行时临时写出 provider 文件，helper table 应在同一库/进程内解析；
  - 共享库内部是唯一 runtime，宿主不再链接第二套 Ski runtime；
  - AOT 代码生成所需的 LLVM 工具链必须在打包时可用，或在发布版中提供受控路径；
  - 代码/入口元数据随库保存，使宿主只需加载最终库并通过 C API 调用嵌入式入口。

## 6. 验收门槛

- C++ / Ski 前端差分：语法、类型检查边界、诊断、宏与错误恢复一致；
- stage0 / stage1 / stage2：固定点结果一致，自举编译器可重复构建；
- 性能：直接脚本 / REPL 冷启动、编译类负载达到既定基线后才切换默认前端；
- 正确性：完整测试、ASan / LSan、Windows / Linux 回归通过后再评估进一步优化；
- 共享库（启用时）：Linux / Windows 加载、卸载、内存与线程生命周期测试通过，
  且不出现双 runtime 状态冲突。
