# 类型检查模式与静态检查边界

集中记录 `needs_static_check` 的目标类型策略，以及 `off / loose / warn / strict`
四种模式的行为矩阵。源码实现位置见文末。

## 1. 配置入口

- CLI：`ski`、`ski lint`、`ski lsp` 支持 `--typecheck=off|loose|warn|strict`；
- 环境变量：`SKI_TYPECHECK` 同上，未设置或非法值回退到 `warn`；
- 嵌入式引擎：`ski_engine_config.typecheck` 取 `0=off / 1=loose / 2=warn / 3=strict`；
- 内嵌标准库：启动时默认用 `suppressed()` 跳过静态检查；设置
  `SKI_TYPECHECK_EMBEDDED=1`（非 `0`/`false`）可恢复。它与模式开关独立，
  但和 `off` 一样在 `check_statement` 入口直接跳过语句。

## 2. 两条存储检查路径

存储在延迟边界上区分两种路径：

1. **完整静态检查路径**：`needs_static_check(expected)` 为真，或调用方传入的
   `force_element` 为真，或目标类型触发构造器特例
   （`needs_constructor_static_check`）。
   - 走 `warn_or_error` / `check_expr_impl` 的 `match_type`；
   - `Mismatch` 一律报静态错误；
   - `Unknown`（如 `any -> 具体类型`、未解析协议/泛型）按模式处理：
     `loose` 静默放行，`warn` 给 warning，`strict` 给 error；
   - 显式 `as` 的 `explicit_cast` 不报 `Unknown` 警告。

2. **延迟/浅层路径**：`needs_static_check(expected)` 为假且未强制元素检查。
   - 仍然用 `type_store_relation(actual, expected)` 做**确定**判断：
     `Same` / `Convert` / `Unwrap` 直接通过；`Mismatch` 报静态错误；
     `Narrow`（如 `number -> int`、部分 union 收窄）走 `warn_narrowing`；
     `Unknown` 留给运行时；
   - 并不意味着“完全不检查”；运行时仍会检查实际值的外层类型。

`needs_static_check` 不是“是否做任何静态检查”，而是“是否需要完整/递归
匹配而不能只依赖延迟 store relation”。`type_store_relation` 的确定
`Mismatch` 在 `loose`/`warn`/`strict` 下同样是错误。

### 2.1 `needs_static_check(type)` 返回 true 的目标类型清单

按当前实现（`src/interpreter/typecheck_types.cpp`）逐条判断，命中任意一条
即返回 true：

| 目标类型 | 说明 / 示例 |
| --- | --- |
| `byte` | 需要用字面量范围检查；`byte` 目标直接进入完整路径（`byte?` 也会通过 union 规则进入） |
| `union`（所有成员都不是 `any`） | `int \| string`、`int?`（即 `union[int, null]`）等；存在任意成员为 `any` 的开放 union 返回 false |
| `intersection` | 任何交集类型，如 `A & B` |
| 能力/句柄类原生类型 | `tcp_socket`、`tcp_listener`、`udp_socket`、`websocket`、`socket`、`listener`、`stream`、`worker_pool`、`worker_job`、`thread`、`thread_message`、`thread_endpoint`、`thread_pool`、`thread_future`、`endpoint`、`job`、`process`、`process_io`、`process_pipe`、`process_handle`、`file` |
| 带类型实参的具名类型 | 如 `Box[int]`、`Result[int, string]`、带泛型参数的协议类型 |
| 任意 enum 类型 | 包括非泛型 enum（运行时需要按 enum 值检查） |
| 内建协议（`builtin_kind != NONE`） | `Hashable`、`Keyable`、`Iterable`、`Callable`、`rpc_client`、`rpc_job`、`rpc_server`、`lockable`；普通用户协议且无类型实参时为 false |
| `has_concrete_container_arg(type)` | 容器类型（`list`/`set`/`deque`/`heap`/`task`/`ref`/`weak`/`dict`/`result`/`generator`/`pair`/`union`/`tuple`）至少有一个非 `any` 的“具体”实参；嵌套容器需递归到具体实参才算，如 `list[int]`、`dict[string, any]`、`list[list[int]]`、`ref Point` 为 true；`list`、`list[any]`、`list[list[any]]`、`ref any` 为 false |
| 函数签名类型且至少一个参数/返回类型非 `any` | `function` / `builtin` / `callable` 带签名；`() -> any`、`(any) -> any`、裸 `Callable` 为 false |

显式返回 false 的常见类型：

- `any`、`null`、`void`；
- 标量 `int`、`float`、`number`、`bool`、`string`、`char`、`bytes`；
- 裸容器或无具体实参的容器（`list`、`list[any]`、`dict[any, any]`、
  `task[any]`、`result[any, any]`、`generator[any, any]` 等）；
- 无类型实参的普通具名 struct（如 `Point`）；dispatch 由运行时完成；
- 无类型实参的普通用户协议（如 `Drawable`）。

### 2.2 强制进入完整路径的上下文

即使目标类型不在上面的 true 清单中，以下上下文会通过 `force_element`
或专用判断强制走完整路径：

- `force_element = true`：
  - list / dict / tuple 字面量的元素逐个检查；
  - 切片边界、下标赋值 / 字段赋值目标（`check_lvalue` 中下标目标或
    `needs_static_check(target)`）；
  - 结构体字面量中显式泛型实参的字段（`check_initializer` 的
    `explicit_bindings` 分支）；
  - `check_unwrapped_expr` / 调用参数等需要逐元素验证的位置。
- `needs_constructor_static_check(expected) = true`：具名 struct 存在非可变
  构造器，且首个参数类型为 union 时，`check_store_expr` 强制完整检查。
- `check_coerced_expr`：在目标需要静态检查时用于 return、字段初始化等
  位置（allow_implicit_ref / ref_unwrap 语义更严格）。
- 字节字面量另有独立的范围检查（`byte_literal_expected`），在进入上述路径
  之前完成。

## 3. 模式行为矩阵

`off` 在 `check_statement` 入口直接返回，不执行该语句的静态检查；
`loose` / `warn` / `strict` 都执行静态检查，区别只在不确定/收窄诊断与
strict 附加提示：

| 场景 | `off` | `loose` | `warn`（默认） | `strict` |
| --- | --- | --- | --- | --- |
| 静态检查本身 | 跳过整条语句 | 执行 | 执行 | 执行 |
| 确定不匹配（`Mismatch`、确定 store `Mismatch`、参数/元数/类型契约错误） | 不报静态错误，留给运行时 | error | error | error |
| 完整路径 `Unknown`（如 `any -> list[int]`、未解析协议/泛型） | 不报静态错误 | 静默通过 | warning：`implicit X assigned to Y; use 'as Y' if intentional` | error：同左 |
| 延迟边界 `Narrow`（如 `number -> int`、可收窄 union） | 不报静态错误 | 静默通过 | warning：`implicit X assigned to Y; use 'as Y' to narrow explicitly` | error：同左 |
| 显式 `as` 转换（`explicit_cast`） | 跳过静态检查 | 静默通过 | 静默通过 | 静默通过 |
| `any` 到 `Vector` / `ComplexVector` / `Complex` 的运行时转换目标 | 跳过静态检查 | 静默通过（运行时转换） | 静默通过（运行时转换） | 静默通过（运行时转换） |
| 隐式标量转换（byte/char → int 等，`scalar_implicit_conversion`） | 跳过静态检查 | 通过 | 通过 | 通过 |
| strict 附加：未标注的 `export func` 参数 / 返回类型（当前源文件） | 无 | 无 | 无 | warning：`parameter x of f has no type annotation` / `function f has no return type annotation`（`new` 与 `self` 除外） |
| strict 附加：未标注 `let`/`const` 绑定到隐式 `any` | 无 | 无 | 无 | warning：`cannot infer a type for x; annotate it`（显式 `: any` 不报） |
| 运行时检查（参数/字段/下标/存储/约束/显式 cast 等） | 仍执行 | 仍执行 | 仍执行 | 仍执行 |

补充：

- `let` / `const` 的类型标注是存储约束：初始化和赋值按上述 store 关系
  检查，但变量自身的静态类型由右值推导（构造器/隐式转换取转换后的
  目标类型，空容器字面量等开放槽由约束补全）；显式 `: any` 仍是动态
  `any`；
- `strict` 的附加签名/隐式 `any` 提示是 **warning**，不是 error；
- 把 `const` ref / 只读 ref 视图赋给可变变量时，编译器在 `warn` /
  `strict` / `loose` 模式下发出 type warning，提示该只读视图会继续传播；
  `off` 不运行静态检查；
- `warn_narrowing` 的严格化只影响 `Narrow` 场景；`loose` 会静默接受
  `Narrow` 和 `Unknown`；确定的 `Mismatch` 在 `loose` 下仍报错；
- 每条语句的 `Checker` 遇到第一个 error 后不再继续报告该语句内的后续
  诊断（`report_error` 的 `error_` 短路）；相同位置+消息的 warning 会
  去重（`warnings` 集合）；
- `off` 只关闭编译/检查阶段的静态检查；解释器/VM/JIT 的运行时类型检查、
  `as` 的运行时校验、泛型约束检查等仍然生效；
- 封闭精确类型（不含 `number`/`any`/union/intersection/协议/泛型/类型变量/
  `ref`/`weak`）的显式标注变量在声明赋值和直接函数实参中引用同类型变量时，
  可走跳过冗余 `coerce_store_value`/`type_constraint_matches` 的快路径
  （AST/VM/JIT 一致；`SKI_STATIC_FASTPATH=0` 可关闭），写入与动态边界仍做运行时
  检查。
- VM/JIT 还会把编译器为未标注 struct/构造器声明生成的运行时槽位类型作为
  精确可信来源；AST 后端不强制该槽位约束，因此忽略这类额外标记并保留完整
  检查。目标约束为 `any` 的存储会跳过死约束检查，但仍保持 ref 包装与 COW 语义，
  不假设变量类型在多次赋值间保持不变。

## 4. 实现位置

| 内容 | 位置 |
| --- | --- |
| 模式枚举、解析、切换 | `src/interpreter/typecheck_mode.cpp`、`include` 对应的 `typecheck_mode.h` |
| `needs_static_check`、`type_store_relation`、`scalar_implicit_conversion` | `src/interpreter/typecheck_types.cpp` |
| 完整路径 / 浅层路径入口、`warn_or_error`、`warn_narrowing`、`check_expr_impl`、`check_return_expr` | `src/interpreter/typecheck_expr.cpp` |
| `check_store_expr`、`needs_constructor_static_check` | `src/interpreter/typecheck_assign.cpp` |
| 字面量字段的强制检查 | `src/interpreter/typecheck_literal.cpp` |
| strict 签名 / 隐式 `any` 提示 | `src/interpreter/typecheck_func.cpp`、`src/interpreter/typecheck_stmt.cpp` |
| 控制流前置/延迟检查 | `src/interpreter/typecheck.cpp` |
| 回归用例 | `tests/cases/typecheck.py`（模式、`needs_static_check` 相关边界）、`tests/cases/lint.py` |

## 5. 检查阶段绑定表拷贝优化

- **顺序检查路径**：`check_statement` 在普通非交互脚本模式下直接把
  `g_persistent_bindings` 的绑定表移动进出 `Env`，避免每个顶层语句复制一次
  完整的 O(N) 绑定表（大量顶层声明的脚本从 O(N²) 拷贝降为 O(N)）。交互
  REPL、`--keep-going`、lint/LSP 诊断收集以及包加载过程仍保留复制路径，确保
  失败语句不会污染后续检查使用的持久绑定。
- **延迟检查预扫描**：`run_deferred_checks` 的顶层未标注/带注解 `let` 多轮
  推导复用同一个 `Env`，仅对可能修改环境的表达式（赋值、块、lambda、控制流、
  构造等）创建隔离副本；纯读取表达式的推导共享当前绑定表并清理临时
  `narrowed_paths`，避免多轮扫描中的重复 O(N²) 环境复制。
- **延迟检查顺序阶段**：lint/LSP 的 `run_deferred_checks` 顺序复查对纯读取
  初始化的顶层 `let` 声明使用父子 `Env` 叠加（父层直接持有持久绑定，子层只
  暂存本次声明的绑定），成功时合并、失败时丢弃，避免每个声明复制整张绑定表；
  其他语句仍走带回滚保护的完整路径。
- **函数返回摘要预计算**：未标注返回类型的顶层函数只有在被更早语句引用、
  位于递归/互递归分量、被导出或带泛型/方法等特殊元数据时才在顺序检查前
  运行完整摘要检查；其余函数由顺序检查直接发布摘要。循环分量的固定点迭代
  按每个成员引用的分量内依赖摘要增量重算，未变化的成员复用上一轮摘要。
- **语义保持**：移动优化不改变诊断顺序、类型结果或失败回滚语义；脚本错误
  仍按原有路径在首个错误处终止。
