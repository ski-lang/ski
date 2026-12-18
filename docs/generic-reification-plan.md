# 泛型具体化与容器元素类型计划

记录本轮讨论确认的方向。尚未实现的部分按阶段推进。

## 1. 泛型实参具体化（方案 1）

目标：`Box[int]` 与 `Box[string]` 在运行时可以区分。

- 运行时 intern `type_instance { struct_def *def; vector<type_constraint> args; }`；
- struct / enum 值携带实例指针；构造点从静态 `TypeNode` 生成；
- 字段、参数、返回按实例替换 `T` 后检查；
- 裸实例（无实参）表示未知，按渐进边界处理。

## 2. 匹配规则

- 泛型实参按**兼容性**匹配（协变）：
  `Box[int]` 可赋给 `Box[any]`、`Box[number]`、`Box[int | string]`，反向不允许；
- `any` 是通配实参，裸名在匹配时等价于全 `any`；
- 赋值保留右值的实例，不按左值重标；
- 写入通过 COW 分离，原视图不受影响。

## 3. 相等性

- 先比较类型实例：实例不同即不相等；
- 实例相同再按字段结构比较；
- COW 分离但内容相同仍相等（payload 共享不进入语义）。

## 4. 容器元素类型

- 元素类型元数据**跟随变量 / 槽位**（`type_constraint`），不挂在共享 payload 上；
- 字面量构造时按目标元素类型解包（已实现：AST 改写为 `r.*`）；
- 整体容器赋值不做逐元素转换：`list[ref S]` 不能赋给 `list[S]`；
- 元素写入（`xs[0] = r`、`append`）暂不解包；
- 如扩展到元素写入，从基址变量的静态类型逐层推导槽位类型（list → arg0，dict → arg1，struct → `at` 返回类型，字段 → 字段类型，切片 → `slice_range` 返回类型）。

## 5. 跨线程传输（待办）

**类型描述文本完整发送，接收端重新解析。**

- 现状：`thread_transfer_codec` 只序列化 `kind/name/source/nullable/arity/display`，union 成员图与容器元素类型丢失；
- 计划：把完整类型描述文本（`display` 的规范形式）随消息发送，接收端用类型文本解析器重建 `TypeNode` 与 `detail`；
- 无法解析的类型（接收端不可见）拒绝发送并报明确错误；
- 与 `type_instance` 的实参序列化使用同一机制。

## 6. 待决事项

- `as` 收窄容器的运行时元素校验（当前是纯断言）；
- 失效 weak / dead ref 在具体化实例中的表示；
- `is Box[int]` 与 `std.meta.type_args(value)` 的开放时机；
- 具体化对性能的影响（构造时 intern、比较实例）。

## 7. 已验证的相关改动

- 泛型实参兼容匹配与裸名通配；
- 容器字面量元素解包；
- ref 作为 key 时按目标值快照；
- `Hashable` / `Keyable` 拆分。
