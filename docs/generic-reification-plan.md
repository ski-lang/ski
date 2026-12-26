# 泛型具体化与容器元素类型计划

状态：**已实现**（§7.1 清单全部完成；后续扩展按需）。本文记录已确认的方向与实施记录。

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
- 元素写入（`xs[0] = r`、`append`）按写入方法 / append 的参数类型判断是否解包：
  期望类型接受强 ref 的目标值时，检查器把实参改写为 `r.*`，运行时存入目标快照；
  用户定义 `set_at` 的参数绑定同样按具体化的 `T` 检查；

## 5. 跨线程传输

**类型描述文本完整发送，接收端重新解析。**

- `thread_transfer_codec` 随每个类型发送规范文本，接收端用类型文本解析器重建
  `TypeNode` 与 `detail`；union 成员图与容器元素类型不再丢失；
- 接收端无法解析的类型文本会带原文拒绝，并报明确错误；
- `type_instance` 的实参序列化复用同一 `write_type` / `read_type_ptr` 机制。

## 6. 待决事项

- 具体化对性能的影响（构造时 intern、比较实例）。

## 7. 已验证的相关改动

- 泛型实参兼容匹配与裸名通配；
- 容器字面量元素解包；
- ref 作为 key 时按目标值快照；
- `Hashable` / `Keyable` 拆分；
- `as` 容器元素校验（AST 与 VM，`CheckType` opcode + 解释器安装的 validator）。

## 7.1 当前进度

- [x] `type_instance` 数据结构、值字段、dupval；
- [x] intern 注册表与 shutdown 清理；
- [x] AST 字面量附加实例；
- [x] `ConstructDesc` 携带实参，VM / JIT 构造附加实例；
- [x] 相等性（`value_equals` / dict key）先比较实例；
- [x] 存储边界比较实例：`coerce_store_value` 调用解释器安装的
  `type_detail_instance_matcher`；槽位约束上的运行时 `detail` 已确认可用，
  `any` 中的 `EqBox[string]` 不再进入 `EqBox[int]` 槽位；
- [x] 推断字面量的实例填充（`Box { value: 1 }`）：检查器把推断实参写到字面量
  节点上，只在全部实参都具体时附加（部分未知保持擦除），VM / AST 构造共用；
- [x] 帧级 `TypeEnv` 与 `T` 替换：
  - `eval_context.type_envs` 保存每帧的 `T → type_constraint` 绑定，不参与 GC；
    每次调用压入一个帧（空帧隔离外层参数），随帧弹出；
  - 方法调用从接收者实例填入 struct / enum 的类型参数（AST 调用、VM fast
    frame、tail call、JIT 调用）；
  - 显式泛型调用（`f[int](...)`）的类型实参由检查器保留在调用节点上，
    编译器写入 `CallDesc`，VM fast frame / fallback / spread 与 AST 路径按
    函数 `generic_params` 顺序绑定；函数类型参数名保存在
    `function_code::generic_params`；
  - 存储检查通过 `type_var_store_checker` 把 `T` 解析为具体类型后做完整运行时
    匹配与实例比较；未绑定时保持擦除行为；
- [x] JIT 帧的 `TypeEnv`：`ski_jit_enter` 在 callee prologue 压入帧，帧头记录
  深度并在 epilogue 截断；直接 JIT 调用的调用点把 `CallDesc` 实参交给 prologue，
  slow path 通过 typed invoke helper 传给解释器；
- [x] 跨线程类型文本：`thread_transfer_codec` 发送规范类型文本，接收端用
  `parse_type_list_text` 重建 `detail`（union 成员与容器元素不再丢失）；
  struct / enum 值同时传输 `type_instance` 实参并重新 intern；文本随带类型变量
  名集合，嵌套的 `T` 也重建为 `TYPE_VAR`；
- [x] `is` 严格比较泛型实参：`Box[int]` 同时检查实例实参；裸名 `Box` 只判断
  基础类型是否满足；
- [x] `std.meta.type_args` 接受运行时值：返回 intern 实例的实参文本；
- [x] 元素写入 / `append` 按写入方法的参数类型解包强 ref（检查器改写为
  `r.*`），用户 `set_at` 与内置 list / deque 一致；
- [x] JIT Return 在 epilogue 内、`TypeEnv` 截断前按返回类型校验结果
  （`BytecodeIr::checks_return_type`），嵌套直接调用与顶层桥接行为一致；
- [x] ref / weak 句柄冗余保存 intern 实例：创建、weak 转换、快照与替换目标时
  同步；目标失效后句柄仍保留，供 `is` 与 `std.meta.type_args` 使用；
- [x] `launch f[int](...)` 与 raw async 的 AST / VM 入口携带显式类型实参，
  fiber 创建时把实参交给被调用帧。

已知限制（有意保留，不修复）：

- JIT 的 raw async helper 不读取调用描述符。raw async 是编译器内部的降级
  选择（`launch std.*_async(...)` 直接返回内置函数产生的 task，不建外层
  fiber），对用户不可见；是否携带类型实参应按编译器 / 运行时自身是否需要
  判断：该路径的 callee 一定是 `T_builtin`，内置调用没有 `function_code`、
  参数表或帧级 `TypeEnv`，类型实参没有任何消费者。因此不携带。
  若将来 raw async 的目标扩展到带泛型参数的 `T_func`，再仿照
  `ski_jit_invoke_typed` 增加 `r9` 实参和 typed raw helper。

## 8. 阶段 1 实施清单

按可独立验证的小步推进（第 5 步拆成 5a / 5b）：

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
   5a. 存储边界比较实例实参（`any` 通配）；先调试上次未生效的原因；
   5b. 运行时按帧的 `TypeEnv`（`T` → `type_constraint`）：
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
