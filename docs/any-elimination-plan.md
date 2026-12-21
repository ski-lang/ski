# 消除 any 计划

状态：**已完成**（各阶段记录见下；剩余动态边界见 §6）。

## 1. 目标与原则

Ski 是渐进类型系统，`any` 是动态边界的一部分，不可能也不应该全部消除。本计划的目标是
**消除“不必要”的 any**，并让剩余的 any 都有明确理由：

- 能静态推导的类型不返回 `any`；
- 协议约束下的成员访问（下标、切片、方法）按约束推导；
- 真正的动态边界（FFI、userdata 句柄、`std.eval`、显式 `any` 标注）保留并集中记录；
- 不通过强制注解来“消除” any，而是改进推导。

## 2. 度量与基线

先建立可比较的基线，避免凭感觉判断进展：

1. 在 `warn` 模式下运行完整测试集，统计 `implicit any` 警告数量，按模块聚合；
2. 统计 `type_any()` 在关键路径的返回次数（可选：临时加 `SKI_TYPECHECK_TRACE` 环境变量输出来源位置）；
3. 基线记录在本文件或 `docs/roadmap.md`，每个阶段结束后更新。

验收以“警告数下降且测试全绿”为准，不以单一数字为硬指标。

## 3. 阶段 A：约束驱动的成员类型（最高价值）

状态：已实现。泛型作用域中的约束在函数体 / 方法体内可见，`TYPE_VAR` 的成员访问按约束树解析，覆盖下标、切片与运算符重写。

现状：泛型函数体内 `T` 的成员访问不查约束，`x[k]`、`x.iter()`、`x + y` 都退化为 `any`。

任务：

- A1 在类型检查器的作用域中保存当前泛型参数的约束（`GenericConstraintMeta`），使
  `TYPE_VAR` 能解析自身约束；
- A2 `method_value_type(T, name)` 在具体类型查找失败后，按约束中的协议查找方法；
  `Indexable[K, V]` → `at(index: K): V`，`Sliceable[S]` → `slice_range(...): S`，
  用户 proto 的方法签名同样参与；
- A3 `x[k]` 对 `T Indexable[K, V]` 返回 `V`；`x[a:b]` 对 `T Sliceable[S]` 返回 `S`；
- A4 运算符重载在泛型约束下同样解析（`Add[R, O]`、`Incrementable[O]` 等）。

测试：泛型函数中 `x[0]` 的结果参与需要具体类型的运算（例如返回 `int`），
错误的索引类型在静态阶段报错。

## 4. 阶段 B：标准库签名补齐

状态：B1–B4 已完成。

- B1 已完成：`std.meta.*`（`type_info` / `fields` / `variants` / `methods` /
  `protocols` / `implements` / `has_type` / `has_method` / `has_field` /
  `generic_info` / `type_args` / `type_params`）都有静态签名。
- B2 已完成：`std.iter.*` 一等值路径已有签名；`std.list.*` 的容器方法由
  builtin spec 提供，继续按需补充。
- B3 已完成：`_complex_values_tensor`、`_update_values`、`_matrix_slice_values`
  （含 `std.array` 的同名辅助函数）都标注了参数并统一返回 `tensor`。
  list 输入通过 `std.tensor.from_list(values, std.tensor.dtype(like))` 按目标
  dtype 构造，wrapper 输入使用 `to_tensor()`。
- B4 已完成：`Matrix.set_at` 的 `value` 标注为 `Vector`，
  `ComplexMatrix.set_at` 标注为 `ComplexVector`。`MatrixLine` / `Matrix`
  右值仍然合法，因为存储边界允许它们转为 `Vector`（运行时校验 shape）。
  同时修正协议参数匹配：约束里写 `any` 时接受更精确的实现类型
  （反之亦然），因此 `MutableIndexable[T, int, any]` 与
  `MutableIndexable[T, int, Vector]` 都能正确匹配。

## 5. 阶段 C：字面量与上下文类型

状态：已验证，无需代码改动（补充回归测试即可）。

- C1 有目标类型时，空字面量直接按目标类型检查：`let xs: list[int] = []`、
  `takes([])`（参数 `list[int]`）、`return [];`（返回 `list[int]`）都已通过，
  且不产生 `implicit any` 警告。
- C2 无目标类型时保留 `any`：`let empty = [];` 仍是 `list[any]`，符合渐进边界。
- C3 异构字面量继续使用 union：`[1, "a", true]` 推导为
  `list[int | string | bool]`，不会退化为 `any`。

## 阶段 D：严格模式策略（可选）

状态：D1 已实现（warning）。

- D1 `SKI_TYPECHECK=strict` 现在还会对**当前源文件**中 `export func` 的未标注参数和
  返回类型发出 warning（`parameter x of f has no type annotation` /
  `function f has no return type annotation`）。本地辅助函数、导入包与匿名函数
  不检查，避免 strict 脚本被 stdlib 或装饰器噪音淹没；现有
  `implicit any -> 容器[T]` 在 strict 下仍为 error。
- D2 默认（warn）模式不变。
- D3 两种 any 诊断统一使用 `type warning` / `type error` 前缀和同一个
  `SKI_TYPECHECK=off|loose|warn|strict` 开关。

是否把未标注签名在 strict 下升级为 error，可后续单独决定。

## 6. 阶段 E：剩余 any 的登记

状态：已完成。以下边界保留 `any`；新增 any 必须归入其中之一，或有对应 TODO。

| 边界 | 位置 / 示例 | 理由 |
|---|---|---|
| FFI / native userdata | `std.ffi.*`、`socket` / `process` 等句柄字段 | 宿主对象没有静态 shape |
| 动态脚本入口 | `std.eval(source)`、`std.eval_file(path)` | 源码在运行时才确定 |
| 显式 any | `let x: any`、`list[any]`、`dict[string, any]` | 渐进类型的显式出口 |
| 动态派发 | 静态类型为 `any` 的接收者 / 参数 | 成员只能运行时解析 |
| 未标注签名 | `func f(x)`、无返回注解 | 渐进边界；strict 下给出 warning |
| 无目标类型的空字面量 | `let empty = [];` | 没有可用上下文，保持 `list[any]` |
| 无约束类型变量 | `[T any]` 下的 `x.field` | 没有可查询的成员表 |
| 泛型反射结果 | `std.meta.*` 返回 `dict[string, any]` / `list[any]` | 反射结果是动态形状 |
| 部分 builtin 签名 | 变参 / 多态 builtin 退化为 `callable` / `any` | registry 未提供完整签名 |

补充：

- wrapper 切片现在推导为精确的 `Matrix` / `Vector` 等类型；`any` 只在容器本身
  是 `any` 时出现。
- `Matrix → Vector` 等存储转换由运行时 shape 检查兜底，不引入 `any`。

## 9. 返回值类型推导（已完成）

未标注返回类型的函数现在把函数体所有 `return` 表达式的类型 join 后作为静态结果：

- 结果写入检查器的函数签名，并保存到 `function_code.inferred_ret_type`；
- 直接调用、函数值和显式泛型调用都读取该推导结果；
- 运行时仍只使用显式 `ret_type` 做返回转换，推导不改变运行时行为；
- 递归函数在自身体内调用时仍是 `any`；
- `return;` 不参与推导，只有带值的 return 会被记录。

## 7. 不做

- 不把 `any` 从语言中删除；
- 不强制所有代码添加类型注解；
- 不为了实现推导而引入完整的 Hindley–Milner 推断；
- 不改变显式 `any` 的运行时语义。

## 8. 顺序与依赖

```text
基线度量 -> A（约束成员类型） -> B（签名） -> C（字面量） -> D（严格模式，可选）
                                              -> E（登记）
```

A 与 B 可以并行；C 依赖 A 的 `TYPE_VAR` 解析；D 在 A–C 稳定后评估。

## 9. 泛型参数与 ref 的区分（已完成）

- `T` 默认表示值类型；`ref` / `weak` 作为类型实参需要约束显式接受：
  `[T any]`（`any` 包含 ref）或 `[T any | ref any]`；
- `ref T` 参数把 `T` 绑定为内层类型；
- 显式类型实参与推断使用同一规则；
- 嵌套容器保持精确匹配（`list[T]` 不会把 `list[ref S]` 解包成 `list[S]`）；
- `is Hashable` 等运行时查询仍按值判断，不受 `T` 的值类型约束影响。
