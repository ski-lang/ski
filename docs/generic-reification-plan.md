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
- `Hashable` / `Keyable` 拆分；
- `as` 容器元素校验（AST 与 VM，`CheckType` opcode + 解释器安装的 validator）。

## 8. 阶段 1 实施清单

按可独立验证的小步推进：

1. **数据结构**
   - `valuetype.h`：`struct type_instance { const struct_def *def; std::vector<std::shared_ptr<const struct type_constraint>> args; };`
   - `struct_value_t` / `enum_value_t` 末尾增加 `const struct type_instance *instance = nullptr;`
   - `dupval` / `freeval` 只复制指针，不释放实例（进程级 intern）。
2. **intern**
   - `structtype.cpp`：以 `def` 指针 + 各实参规范文本为 key 的线程安全注册表；
   - `structtype_intern_instance(...)`；空实参返回 `nullptr`（裸实例）。
3. **构造点填充**
   - struct / enum 字面量（AST 节点携带静态类型实参）；
   - `new` 构造；
   - 泛型函数返回值；
   - 无法确定实参时保持 `nullptr`。
4. **相等性**
   - `value_equals` 的 struct / enum 分支：实例非空且不同 → false；相同或任一为空 → 继续字段比较。
5. **存储检查**
   - `coerce_store_value` 对 named 目标比较实例实参（`any` 通配）；
   - 运行时需要按帧的 `TypeEnv`（`T` → `type_constraint`）：
     - 方法调用从接收者实例填入 struct 的类型参数；
     - 显式泛型调用从类型实参填入函数的类型参数；
     - 无法确定时为空，`TYPE_VAR` 目标保持擦除行为；
   - 字段写入、参数绑定、返回路径都查询当前帧的 `TypeEnv`；
   - `TypeEnv` 是栈上数据，不参与 GC，随帧销毁。
6. **跨线程**
   - `thread_transfer_codec`：发送实例的完整类型文本（`display`），接收端重新解析；失败拒绝发送。
7. **测试**
   - `Box[int] != Box[string]`（同字段值）；
   - `Box[int] == Box[int]`（字段相同）；
   - COW 分离后仍相等；
   - `Box[int]` 可存入 `Box[any]`，反向拒绝；
   - 跨线程发送 `Box[int]` 后类型仍为 `Box[int]`；
   - VM / AST / JIT 差分。

每步完成后构建并运行 `language_core` / `typecheck`，全部通过后再进入下一步。
