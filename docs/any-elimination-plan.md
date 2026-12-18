# 消除 any 计划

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

状态：B1、B2、B4 已完成；B3 仅完成不建议延后的项。

- B1 已完成：`std.meta.*`（`type_info` / `fields` / `variants` / `methods` /
  `protocols` / `implements` / `has_type` / `has_method` / `has_field` /
  `generic_info` / `type_args` / `type_params`）都有静态签名。
- B2 已完成：`std.iter.*` 一等值路径已有签名；`std.list.*` 的容器方法由
  builtin spec 提供，继续按需补充。
- B3 部分完成：`_complex_values_tensor` 已标注参数并显式 `as tensor`。
  `_update_values` / `_matrix_slice_values` 暂不标注：它们的输入跨越 list、
  tensor 和多个 wrapper，精确 union 会让现有调用点（把结果直接传给
  `tensor.set_slice`）产生大量误报，需要先重构这些辅助函数的返回契约。
- B4 已完成：`Matrix.set_at` 的 `value` 标注为 `Vector`，
  `ComplexMatrix.set_at` 标注为 `ComplexVector`。`MatrixLine` / `Matrix`
  右值仍然合法，因为存储边界允许它们转为 `Vector`（运行时校验 shape）。
  同时修正协议参数匹配：约束里写 `any` 时接受更精确的实现类型
  （反之亦然），因此 `MutableIndexable[T, int, any]` 与
  `MutableIndexable[T, int, Vector]` 都能正确匹配。

## 5. 阶段 C：字面量与上下文类型

现状：空容器和部分聚合字面量在无目标类型时推导为 `list[any]` / `dict[any, any]`。

任务：

- C1 有目标类型时，空字面量直接使用目标类型（`let xs: list[int] = []`）；
- C2 无目标类型时保留 any（渐进边界），不引入全局统一变量推断；
- C3 异构字面量继续使用 union（`list[int | string]`），只有在包含 any 时才产生 any。

## 阶段 D：严格模式策略（可选）

- D1 在 `SKI_TYPECHECK=strict` 下增加对“未标注参数/返回值产生隐式 any”的警告或错误；
- D2 保持默认模式不变，避免破坏现有脚本；
- D3 与现有 `implicit any -> 容器[T]` 规则合并成一张诊断表。

## 6. 阶段 E：剩余 any 的登记

在 `docs/ref-semantics.md` 或新文档中登记并说明理由：

- FFI / native userdata 句柄；
- `std.eval` / 动态脚本入口；
- 显式 `any` 标注与 `any` 容器；
- wrapper 切片等依赖运行时目标驱动的表达式（若决定保留）；
- 动态派发路径（`any` 接收者的方法调用）。

任何新增 any 都必须能归入其中之一，或有对应的 TODO。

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
