# Ski 三后端共同优化计划（VM / JIT / Native AOT）

| 项 | 内容 |
| --- | --- |
| 状态 | 已完成（2026-12-25，U0–U8）：共享 `ScalarPlan`、标量契约、AOT / JIT / VM 标量快路径、未装箱自递归 / 跨函数直接调用与 direct tail、默认启用冻结、开关矩阵、基准 / 启动 / RSS 基线、sanitizer / GC stress / soak 复核均已完成并签核 DoD；后续仅保留非阻塞可观测性与优化项 |
| 定位 | 为 native AOT 性能优化和后续前端 / 中端自举建立共享标量快路径；AOT 先行验证，JIT / VM 复用同一套静态事实与语义契约 |
| 关联 | [`roadmap.md`](roadmap.md)、[`aot-plan.md`](aot-plan.md)、[`native-frame-plan.md`](native-frame-plan.md)、[`static-fast-path-plan.md`](static-fast-path-plan.md)、[`bytecode.md`](bytecode.md)、[`architecture.md`](architecture.md) |

## 1. 目标与非目标

### 1.1 目标

- 建立 VM / JIT / Native AOT 共用的**静态类型事实**与**标量运算契约**；
- 在 native AOT 中先把已证明的 `int` / `float` / `bool` 参数、局部槽位、返回值、算术和比较原生化，减少 `value_t*` 装箱、helper 调用与引用计数开销；
- 把同一套元数据和契约反哺给 JIT（受限标量快路径）和 VM（选择性专用快路），避免三后端各自复制规则；
- 保持语言语义、值语义 / COW、引用计数 + 环收集、渐进类型、fiber / generator、handler / defer、`ref` / `weak` 与 FFI 行为不变；
- 为前端 / 中端自举准备可用的 native 编译性能基线与编译器类负载基准；
- 所有优化可通过开关关闭，关闭后恢复现有通用路径，并保持 VM 作为参考实现。

### 1.2 非目标

- 不重写 `ski_native_runtime`、值运行时、GC、fiber、builtins 或镜像 / 对象加载器；运行时继续由 C++ 实现；
- 不实现完整 V8 式多级 JIT、类型反馈推测优化、OSR / deopt / per-pc liveness；
- 不引入 moving / compacting GC；
- 第一阶段不重写全局 `value_t` 表示（不做 NaN-boxing / 全量 tagged union 改造）；
- 不冻结字节码 / BytecodeIr ABI，不预编译 stdlib；
- 不改变用户可见语法、类型规则或公共 API；
- 不优化 AST 解释器；AST 仅作为语义对照路径保留；
- 不承诺达到 C / Rust 级别性能；以可复现基准和回归门限验收。

## 2. 现状与约束

### 2.1 已有基础

- **静态类型事实**：`src/interpreter/static_type.h` 的 `TypeNode`、`typecheck_facts`、`exact_reference_trust`、`static_exact` / `static_enforced_exact` 已在类型检查阶段记录精确类型信任；
- **BytecodeIr 元数据**：`BytecodeIr::param_types`、`return_type`、`returns_exact`、`SlotDesc::type`、`kInstrFlagStoreExact`、`kInstrFlagReturnExact`、`CallDesc::static_args` 已存在，但还没有按函数 / 槽位 / 指令组织的统一标量计划；
- **VM**：已有 fast frame、`slots_direct_safe` / `params_direct`、`LoadParam` / `StoreParam` / `BinarySlots` / `BinarySlotConst` 等字节码路径；槽位和参数仍是 `value_t*`，算术主要经共享 `apply_binary_value` / `do_compare` 路径；
- **JIT**：`src/jit/jit.cpp` 使用 asmjit 在 x86-64 和 AArch64 上做逐 opcode 基线翻译；已有静态快路径、字段 / 下标 / 调用 IC、tiny leaf call、直接调用快路；帧槽位在内存中，很多操作调用 C++ helper；按调用阈值触发，不覆盖的方法 / 控制流回退 VM；
- **AOT**：`src/interpreter/aot_lower.cpp` 将 BytecodeIr lowering 为 LLVM IR，经 `opt` / `llc` 生成可重定位对象并嵌入镜像；`ski_native_runtime` 无 VM / JIT / 前端，严格零回退；目前是 helper 风格 lowering，函数参数和返回值仍以 `value_t*` 进出；
- **运行时契约**：`src/interpreter/value_runtime.cpp` 的 `apply_binary_value` / `do_compare` / `new_int_checked` 是现有多后端共用的语义基准；AOT helper 表版本化，`kSkiAotHelpersVersion = 60`。

### 2.2 关键约束

1. **语义优先**：类型检查关闭、`any`、union / intersection、`as`、动态调用、typecheck 之后重新检查（deferred recheck / statement re-record）都可能让静态事实失效或不存在；后端只能使用保守且可验证的事实。
2. **ABI 边界明确**：
   - AOT 生成代码不能直接依赖 `value_t` 布局，必须通过版本化 helper 表做边界检查和装箱 / 解箱；
   - JIT 与 runtime 同进程，可调用内部 C++ helper，但仍要通过共享语义入口；
   - VM、JIT、AOT、builtin、FFI、镜像之间传递的值仍遵守现有所有权规则。
3. **GC 根与所有权**：未装箱标量不持有 GC 指针；一旦装箱 / 存入容器 / 被闭包捕获 / 跨调用边界，必须恢复现有 `dupval` / `freeval`、COW 与 GC root 规则。
4. **控制流复杂语义**：handler / defer / generator / fiber / `&self` 写回 / 异常 unwinding 都有帧状态；首阶段对这些结构采取排除或整体 fallback，不能局部拆开处理。
5. **序列化版本化**：新增元数据必须覆盖 `bytecode_ir_codec`、`thread_transfer_serialize`、`bytecode_ir_store`、`image_store`、`aot_provider` helper 表与缓存 key；任何不匹配都按现有策略失效或拒绝，不静默使用旧产物。
6. **双架构**：JIT / AOT 都必须同时维护 x86-64 与 AArch64；不能只改一端。
7. **性能验证**：当前只有 `work(300)` 等少量微基准；必须先补编译器类负载与真实对照基线，再决定实现优先级。

## 3. 核心决策

- **D1 单一事实源**：静态标量事实由类型检查 + 编译器计算并写入 `BytecodeIr`；VM / JIT / AOT 不再各自重新推断类型。JIT 未来若加入运行时反馈，反馈只作为额外 guard 信息，不覆盖静态事实。
- **D2 共享语义契约**：`int` / `float` / `bool` 的运算、溢出、除零、取模、移位、比较、NaN / 负零、char / byte 边界、错误消息全部由一个共享契约和慢路径 helper 定义；各后端只生成快路径，慢路径必须回到同一语义入口。
- **D3 保守特化**：仅特化已证明的精确闭合标量类型（初始 `int`、`float`、`bool`；`char` / `byte` 在 U4 后评估）；`any`、union / intersection、泛型参数、nullable、`ref` / `weak`、未标注且无法证明的表达式一律保持通用路径。
- **D4 不急于新增字节码 opcode**：优先在 `BytecodeIr` 增加按函数 / 槽位 / 参数 / pc 的只读 side table（下称 `ScalarPlan`），由各后端读取；只有实测证明 VM 必须专用 superinstruction 且收益明显时，才讨论新 opcode，并同步 verifier、序列化与三后端。
- **D5 先保边界，再做内部调用 ABI**：第一阶段函数对外仍保持现有 `value_t*` 调用边界；在函数入口 guard + 解箱，在函数内部未装箱执行，出口装箱。等 U7 再对已证明的 scalar→scalar 直接调用引入未装箱内部调用 ABI。
- **D6 AOT 先行，JIT 次之，VM 选择性跟进**：LLVM 端没有解释器帧 / deopt / OSR 状态，最适合验证 `ScalarPlan` 和共享契约；JIT 只做受限标量快路径，不恢复完整 JIT 优化；VM 保持参考语义，只做低风险快路。
- **D7 通用路径必须永远可用**：每个特化函数保留 generic entry / 通用 lowering；入口 guard 失败、类型不匹配、溢出、除零、不支持的 opcode、handler / defer / generator 等情况走 generic 路径或现有错误处理。native runtime 的 generic 路径仍是 native 代码，不回退 VM。
- **D8 元数据版本化与失效**：`ScalarPlan` 带格式版本；`typecheck` 模式、编译器 re-record、源码 / 依赖 hash、runtime ABI、helper 表版本变化时，旧计划必须清除或重新生成；静态检查关闭时不生成计划。
- **D9 开关与观测**：
  - 总开关：`SKI_SCALAR_FASTPATH=0`；
  - 分后端开关：`SKI_AOT_SCALAR_FASTPATH=0`、`SKI_JIT_SCALAR_FASTPATH=0`、`SKI_VM_SCALAR_FASTPATH=0`；
  - 统计：当前由 `SKI_VALUE_STATS` / `SKI_VM_STATS` / `SKI_JIT_DUMP` 与基准 / 基线工具覆盖；独立 `SKI_SCALAR_STATS=1` 作为可选观测增强保留，不阻塞本次 DoD；
  - 默认值：U8 根据双架构 CI、开关矩阵与基准对照，把总开关 / 三后端开关 / VM 参数与槽位池冻结为默认 on；显式 `=0` 始终回退 generic 路径。
- **D10 与既有 JIT 冻结边界的关系**：`aot-plan.md` 中“不重启 JIT 优化”仍指不恢复多级优化 / 推测优化 / OSR / deopt / per-pc liveness；本计划允许的唯一例外是 JIT 读取共享 `ScalarPlan` 做受限标量快路径。

## 4. 共享元数据设计：`ScalarPlan`

### 4.1 类型格

初版只包含：

```cpp
enum class ScalarKind : uint8_t {
    None = 0,
    Int,    // 精确 int，对应运行时 int64_t 语义
    Float,  // 精确 float，对应运行时 double 语义
    Bool,   // 精确 bool
};
```

- `None` 表示没有特化，走后端通用路径；
- 后续可扩展 `Char` / `Byte`，但必须先验证其与 `int` 的混合运算、比较、存储转换和诊断语义；
- 不把可空 `int | null`、union、容器、struct、ref 纳入首版标量计划。

### 4.2 BytecodeIr 侧表

计划在 `BytecodeIr` 增加版本化只读计划（字段名在 U1 落地时确定，以下为逻辑结构）：

```cpp
struct ScalarParamInfo {
    uint32_t index = 0;
    ScalarKind kind = ScalarKind::None;
    bool entry_guard_required = false;
};

struct ScalarSlotInfo {
    uint32_t index = 0;
    ScalarKind kind = ScalarKind::None;
    bool immutable = false;
    bool castable = false;
};

struct ScalarOpInfo {
    uint32_t pc = 0;
    // 操作数 / 结果种类、是否为快路径候选、对应慢路径 helper id
};

struct ScalarPlan {
    bool eligible = false;
    uint32_t version = 0;
    ScalarKind return_kind = ScalarKind::None;
    std::vector<ScalarParamInfo> params;
    std::vector<ScalarSlotInfo> slots;
    std::vector<ScalarOpInfo> ops;  // 或按 pc 的紧凑数组
};
```

`ScalarPlan` 只描述“可以安全尝试的快路径”；是否生成未装箱代码由各后端根据自身能力决定。

### 4.3 资格条件（首版保守）

- 函数没有 pattern 参数 / 默认参数 / variadic / generator / `&self`；
- 参数或槽位具有精确闭合标量类型，且所有写入 / 赋值站点一致；
- 槽位未被闭包 / upvalue / `defer` 捕获，未被按名字动态访问；
- 首版排除 `handler` / `defer` / `yield` / 动态 `Call` / `CallSpread` / `Import` 等控制流；U4 再评估如何通过边界装箱或整体 fallback 扩大范围；
- 生成计划后由 verifier / 分析 pass 复核：任何不符合条件的函数直接 `eligible = false`，不报错；
- **deferred typecheck**：顶层语句 re-record 或函数体重新编译后必须重新生成或清除计划，禁止复用旧 BytecodeIr 的计划。

### 4.4 指令级事实

首版覆盖：

- `LoadConst` 标量常量、`LoadSlot` / `StoreSlot` / `DefineSlot` / `ClearSlot`；
- `LoadParam` / `StoreParam` / `CompoundParam` / `IncDecParam`；
- `BinarySlots` / `BinarySlotConst` / `CompoundSlot` / `IncDecSlot`；
- 标量栈运算 `Add` / `Sub` / `Mul` / `Div` / `Mod` / `Neg`、位运算、`Not` / 布尔逻辑；
- `CmpEq` / `CmpNe` / `CmpLt` / `CmpLe` / `CmpGt` / `CmpGe` / `CmpJump`；
- 标量条件跳转、循环回边、`Return`；
- 与动态值的交界指令作为**装箱/解箱边界**，不在边界内继续传播未装箱值。

栈临时值的种类也由编译器在 `ScalarOpInfo` 中给出，避免后端重复做栈类型推断；对某条指令类型不确定时该指令 `op = None`，该函数可以部分快路径或整体 fallback。

## 5. 共享标量契约与运行时支持

### 5.1 契约表

在 U0 从现有 `apply_binary_value` / `do_compare` / `apply_compound_value` / `new_int_checked` 和测试中冻结以下行为表：

| 类别 | 需要冻结的内容 |
| --- | --- |
| int 算术 | 溢出、`INT64_MIN / -1`、除零、取模符号、位移边界、一元负号 |
| float 算术 | NaN、±Inf、-0.0、舍入、int/float 混合 |
| 比较 | 数值比较、跨 int/float、bool/null 不可比较错误、NaN 比较 |
| 逻辑 / truthy | bool 与 truthy 规则；短路由控制流保证 |
| char / byte | 与 int 的兼容、截断与报错边界（首版不特化，但契约必须覆盖） |
| 转换 / 存储 | 标量赋值、参数检查、返回检查、显式 `int()` / `float()` 与错误文本 |
| 错误位置 | helper 慢路径必须保持当前源码行列和错误类别 |

任何快路径都必须满足：**对相同输入，结果、所有权、错误消息和诊断位置与参考路径完全一致**。

### 5.2 共享实现位置

建议在现有 `value_runtime` 层增加/整理标量快路径原语，不新增独立 runtime target：

- `try_binary_int(op, lhs, rhs, out, slow_reason)`、`try_binary_float(...)`、`try_compare_scalar(...)` 等纯运算快路函数；
- 统一慢路径入口，复用现有 `apply_binary_value` / 错误报告；
- AOT helper 表 append-only 增加需要的入口（如 `value_kind` / `try_unbox_int` / `unbox_float` / `unbox_bool` / `box_int` / `box_float` / `box_bool` / `check_scalar` / 慢路径包装），并递增 `kSkiAotHelpersVersion`；
- JIT 直接调用这些 C++ helper；VM 在专用指令分支调用同一语义入口；
- `int` / `float` 结果在当前值表示下通过 `newintval` / 浮点构造装箱；小整数表保持现有行为；只保证未装箱值在函数局部不触发引用计数操作。

### 5.3 装箱 / 解箱所有权规则

必须明确并测试：

- **参数入口**：AOT/JIT wrapper 从 `value_t*` 参数检查类型并读取标量；不消费调用方所有权；失败进入 generic path 并保留原参数；
- **返回值出口**：标量结果构造为 owned `value_t*` 返回；错误 / 控制流返回值保持原约定；
- **局部槽位**：未装箱标量不参与 `dupval` / `freeval`；从动态 `value_t*` 写入未装箱槽位前先校验并读取；从标量槽位写入通用栈 / 容器 / 参数前先装箱；
- **边界**：调用 builtin / FFI / C API / 未知脚本函数、容器 / 字段存储、闭包捕获、`ref` / `weak`、异常值、handler / defer 捕获全部视为装箱边界；
- **慢路径**：guard 失败或运算溢出时，先恢复对应 owned / borrowed 状态再进入 generic path；不得出现重复释放或泄漏。

## 6. 三后端执行方案

### 6.1 Native AOT（先导）

1. **U2/U3**：LLVM lowering 读取 `ScalarPlan`，对 eligible 函数生成：
   - 入口 wrapper：检查参数 kind，解箱为 LLVM `i64` / `double` / `i1`；失败跳转 generic native entry；
   - 函数体：eligible slot 使用 LLVM 标量 SSA / `alloca`，算术比较直接生成 IR；溢出 / 除零 / 类型错误 / 动态操作调用共享慢路径；
   - 出口：标量返回值装箱为 `value_t*`；保留现有 `ret` / `handler` / `defer` / `error` 控制流语义；
   - generic native entry 保留现有 helper lowering，确保 native runtime 无 VM 回退。
2. **provider ABI**：如需新增 entry 形式（fast entry + generic fallback），扩展 provider 元数据并递增版本；`native_provider.cpp/.h` 与 `aot_provider.h` 同步更新，拒绝旧版本不匹配产物。
3. **U4**：扩展控制流与指令覆盖（`CompoundSlot` / `IncDecSlot` / 融合比较跳转 / 短循环等），并逐个评估 handler / defer / closure / upvalue 捕获的边界；不能安全处理则保持 generic，不允许部分错误。
4. **验收**：`native_strict_scan` 零回退；`aot_probe_test` 覆盖标量边界、溢出、除零、NaN、类型检查关闭路径；镜像 build/verify/run 与交叉平台产物一致。

### 6.2 JIT（受限反哺）

1. **U5**：读取同一 `ScalarPlan`，先在 x86-64 与 AArch64 同步实现：
   - eligible 标量局部槽位 / 参数映射到原生寄存器或栈上未装箱槽位；
   - 标量算术 / 比较 / 条件跳转直接生成指令；
   - 入口 / 出口保持现有 boxed 调用边界（guard 失败走 generic JIT / VM 路径）；
   - 不支持的控制流、handler / defer / generator / upvalue 捕获、方法 spread 等继续走现有 JIT/VM fallback。
2. **U7**（可选扩展）：对静态可证明的 scalar→scalar 直接调用建立未装箱内部 ABI；调用点与 callee 计划一致才启用，否则装箱走通用调用。自递归 / 尾调用先做精确标量版本，跨模块 / 动态调用仍通过 wrapper。
3. **约束**：不引入 per-pc liveness、OSR、deopt、多级 JIT；帧 GC root 表只登记 boxed 槽位；handler / fiber 切换时按现有状态交换规则处理；x86-64 / AArch64 必须同提交更新。
4. **验收**：`jit_smoke`、`jit_differential`（默认与关闭标量快路）、`SKI_JIT=0`、阈值/顶层/递归用例、GC stress；AArch64 CI（macOS arm64）通过。

### 6.3 VM（选择性快路）

1. **U6**：VM 读取 `ScalarPlan` 处理现有 opcode 的专用快路径：
   - `LoadParam` / `StoreParam` / `LoadSlot` / `StoreSlot` / `BinarySlots` / `BinarySlotConst` / `CompoundSlot` / `IncDecSlot` 等跳过通用类型分派和重复检查；
   - 保持槽位 `value_t*` 表示，优先减少 helper 分派、类型检查和不必要的 `dupval` / `freeval`；
   - 利用已有小整数表 / free-list 减少装箱成本。
2. **可选帧侧表（U6.2）**：只有当 benchmark 证明有明显收益时才为少量 eligible 帧增加未装箱标量 side buffer，并在进入动态操作 / 容器 / upvalue / 调用 / 返回 / handler 时装箱；不改变 VM 作为参考语义实现的定位。
3. **约束**：不新增用户可见语义；不改变 AST 路径；`SKI_VM_PARAM_POOL=0` / `SKI_VM_SLOT_POOL=0` 等对照开关必须保持兼容；GC stress 与安全点预算检查不得回退。
4. **验收**：VM vs AST/JIT/AOT 差分、opcode 覆盖、VM fallback 为 0、单独关闭 VM 快路与全部关闭结果一致；若收益不足则只保留低风险专用快路，不强行做全局未装箱帧。

## 7. 阶段计划

| 阶段 | 内容 | 主要产出 | 验收 |
| --- | --- | --- | --- |
| **U0 基线与契约冻结** | 编译器类 / 数值 / 容器 / 调用基准；采集 VM/JIT/AOT 与 C/Rust 对照基线；冻结标量语义表和开关命名 | benchmark 脚本与基线记录；契约表；统计接口草案 | 同一机器可重复；基线纳入计划文档；现有测试不回退 |
| **U1 `ScalarPlan` 元数据** | 编译器 / 类型检查产出保守计划；BytecodeIr 编码、cache key、镜像指纹版本递增；deferred recheck 失效；verifier 校验 | `Bytecode`/`BytecodeIr` 侧表、序列化与缓存更新、round-trip 测试 | 关闭开关行为完全不变；BytecodeIr/线程传输/镜像 round-trip 一致；损坏/旧版本安全回退 |
| **U2 共享标量契约实现** | 在共享 runtime 层实现标量快路原语与慢路径入口；AOT helper 表 append-only + 版本递增；语义差分 / fuzz | 共享运算 / 转换 helper；AOT helper 表更新 | 快路径与 `apply_binary_value` 等参考路径在边界用例上完全一致 |
| **U3 AOT 函数内标量特化 MVP** | LLVM 生成入口 guard/unbox、标量槽位与算术比较、循环和条件跳转、出口 box；保留 generic native entry | `aot_lower.cpp`、provider ABI、AOT 测试 | `native_strict_scan` 通过；AOT 数值 / 编译器类基准有稳定正收益；generic 回退正确 |
| **U4 AOT 覆盖扩展** | `CompoundSlot` / `IncDecSlot` / 融合比较 / 更多指令；评估 handler/defer/closure/upvalue 边界；char/byte 评估 | AOT 扩展、边界规则文档化 | 四后端差分通过；溢出/错误/控制流用例通过；无 VM 回退 |
| **U5 JIT 标量快路** | JIT 读取同一计划；x86-64 + AArch64 未装箱局部 / 参数 / 返回值与标量运算；guard fallback | `jit.cpp` / `jit_helpers.cpp`、双架构测试 | `jit_smoke` / `jit_differential` / GC stress 通过；JIT 基准正收益；关闭开关回退基线 |
| **U6 VM 专用快路** | VM 对现有指令的标量快路径；按 benchmark 决定是否加未装箱 side buffer | VM 执行路径、对照测试 | AST/VM/JIT/AOT 差分、VM fallback 0、池关闭组合通过；低风险快路有收益 |
| **U7 未装箱内部调用 ABI（可选）** | AOT / JIT 对已证明 scalar→scalar 直接调用引入内部未装箱 ABI 与 wrapper；跨边界仍装箱 | 调用 ABI、provider/direct-call 元数据 | 调用密集基准正收益；混合调用 / 异常 / GC stress 通过；动态调用保持正确 |
| **U8 默认启用与自举前置验收** | 各后端逐项默认开启；CI 回归门禁；文档同步；把编译器类基准结果作为前端 / 中端自举前置条件 | roadmap/README/计划更新；CI 基线 | 总开关可回退；全套测试 / sanitizers / 双架构 / 基准门限通过；达到自举前端最低性能基线 |

### 7.1 U0 基准最低集合

至少覆盖并分别记录 VM / JIT / AOT：

- 数值：整数循环、浮点循环、递归（`fib`）、复合赋值、条件跳转；
- 调用：直接调用、方法调用、字段 / 下标读写；
- 编译器类：字节扫描状态机、字符串 / identifier 比较与 interning、list/dict 符号表、递归下降小函数调用、临时对象分配；
- 容器：list / dict 读写与 COW 分离；
- 启动 / 构建：`SKI_STARTUP_STATS`、AOT 构建时间、provider 大小、峰值 RSS；
- 可选 C / Rust 对照程序仅用于建立量级参考，不作为 CI 硬失败。

### 7.2 自举前置条件（对前端 / 中端自举）

U8 完成后，native AOT 至少应满足：

- 编译器类 Ski 负载相对 U0 有明显加速，且无某类编译器热路径退化；
- 标量参数 / 局部槽位 / 返回值 / 算术比较不依赖 per-op helper；
- 脚本冷启动 / REPL 前端性能测试框架可用（待自举前端原型接入后可测量）；
- U1 元数据和 U2 契约稳定，可作为自举编译器生成 BytecodeIr / IR 的共享规范。

这不等于“自举已可开始”：前端 / 中端迁移仍按 roadmap 的独立条件推进；本计划只提供其性能与语义基础设施。

## 8. 测试与回归矩阵

| 层次 | 用例 |
| --- | --- |
| 语义差分 | AST / VM / JIT / AOT 对同一测试集输出、错误类型、错误位置一致；包含 `tests/ski/*` 与专门标量用例 |
| 标量边界 | `INT64_MAX + 1`、`INT64_MIN / -1`、除零、模负号、位移溢出、NaN、±Inf、-0.0、int/float 混合、bool/truthy、char/byte 交互 |
| 类型关闭 / 动态 | `--typecheck=off`、`any`、union、`as`、动态重定义、动态调用、typecheck 后 re-record |
| 控制流 | handler / defer / recover / pass / `&self` / generator / fiber / tail call / 异常 unwinding |
| 所有权 / 内存 | `SKI_GC_STRESS=1`、ASan + UBSan、LSan；泄漏 / 重复释放 / 悬垂检查 |
| 序列化 / 缓存 | BytecodeIr codec round-trip、线程传输、`.skibc` 失效、镜像 build/verify/run、损坏元数据拒绝 |
| 后端开关 | `SKI_SCALAR_FASTPATH=0`、各后端单独关闭、`SKI_STATIC_FASTPATH=0`、`SKI_VM_PARAM_POOL=0` / `SKI_VM_SLOT_POOL=0`、`SKI_JIT=0` |
| 架构 / 平台 | Linux x86-64、macOS arm64（AArch64 JIT/AOT 编译至少 smoke/differential）、Windows x86-64 构建回归 |
| 性能 | U0 基准相对回归、helper 调用计数、ID 统计、启动 / 构建时间、二进制 / provider 大小、RSS |

CI 策略：

- 语义 / 序列化 / 开关测试进常规 CI；
- sanitizer / GC stress 走现有 sanitizer job；
- 性能只对固定机器相对基线设回归门槛，不在共享 runner 上设绝对耗时断言；
- `native_strict_scan_test` 在每次 AOT 变更后必须通过并保持 0 回退。

## 9. 风险与缓解

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| 静态事实错误 / 过期 | 生成错误代码或错误跳过检查 | 保守资格条件；verifier 复核；deferred recheck 清空重算；U1 差分与 fuzz |
| 标量语义与参考实现不一致 | 溢出 / NaN / 错误消息回退 | U0/U2 冻结契约；快路径与 `apply_binary_value` 随机差分；慢路径复用现有 helper |
| 装箱 / 解箱所有权错误 | GC 崩溃、泄漏、双重释放 | 明确边界规则；边界前后所有权审计；GC stress + ASan/UBSan |
| helper / provider ABI 不匹配 | 旧镜像加载崩溃或静默错行为 | append-only helper 表 + 版本递增；镜像 / runtime profile 校验；拒绝不匹配 |
| 元数据使序列化 / 缓存失效复杂 | 旧缓存错误命中 | 版本进入 codec / cache key / image fingerprint；round-trip 与旧版本失效测试 |
| JIT 双架构分叉 | x86 过、AArch64 错或反之 | 两后端同阶段实现同规则；macOS arm64 CI 覆盖；共享 helper / 契约 |
| 控制流复杂（handler / defer / fiber） | 状态或 GC 根错误 | U3/U5 首版排除；U4/U7 逐个建模；N 不对则 fallback generic |
| 性能收益不足 / 代码膨胀 | 新增复杂度无回报 | U0 基准先行；按阶段启用；开关可回退；记录 provider / 二进制大小；先优化局部不扩大范围 |
| VM 改造牺牲参考实现清晰度 | 难以调试语义 | VM 只做低风险专用快路；side buffer 仅在 benchmark 证明后评估；AST 保留为最终 oracle |
| 自举受前端整体成本限制 | AOT 变快但脚本总耗时仍差 | U0 加入编译器类负载；U8 前置门槛；后续前端 / 中端自举阶段继续优化前端算法 / 缓存（不在本计划内） |

## 10. 涉及文件与组件（预估）

- **类型事实与 BytecodeIr**：
  - `src/interpreter/bytecode.h` / `bytecode.cpp`（`ScalarPlan` 结构、版本、verifier 辅助）
  - `src/interpreter/static_type.h`、`typecheck_facts.*`、`typecheck_assign.cpp`、`typecheck_stmt.cpp`、`typecheck_expr.cpp`、`typecheck_call.cpp`
  - `src/interpreter/compiler.cpp`、`compiler_analysis.*`（生成 / 清理计划）
- **序列化与缓存**：
  - `src/interpreter/bytecode_ir_codec.*`、`thread_transfer_serialize.cpp`、`bytecode_ir_store.*`
  - `src/interpreter/image_store.*`、`src/interpreter/vm_bridge.cpp`（缓存失效 / 重录）
  - `src/app/tools/image_tool.cpp`、`src/interpreter/native_provider.*`
- **运行时契约**：
  - `src/interpreter/value_runtime.*`、必要时抽 `src/interpreter/scalar_*.{h,cpp}`
- **AOT**：
  - `src/interpreter/aot_lower.*`、`aot_provider.h`、`native_provider.*`
  - `tests/test_aot_probe.cpp`、`tools/native_strict_scan.py`
- **JIT**：
  - `src/jit/jit.cpp`、`src/jit/jit_helpers.cpp`、`src/jit/jit_internal.h`
- **VM**：
  - `src/interpreter/vm_bridge.cpp`、`vm_exec_binary.cpp`、`vm_slots.cpp`、`vm_exec_frames.cpp`、`vm_exec_run.cpp`
- **测试 / 基准**：
  - `benchmarks/` 新基准、`tests/jit*`、`tests/ski/*`、`tests/test_bytecode_ir_codec.cpp`、线程传输 / 镜像 / GC root 测试
  - `docs/backend-optimization-plan.md`、`docs/aot-plan.md`、`docs/bytecode.md`、`docs/roadmap.md`

## 11. 开关、指标与回退

- 开关：
  - `SKI_SCALAR_FASTPATH=0` 全局关闭；
  - 后端粒度开关用于对照与问题定位；
  - 当前默认值：`SKI_SCALAR_FASTPATH`、`SKI_AOT_SCALAR_FASTPATH`、`SKI_JIT_SCALAR_FASTPATH`、`SKI_VM_SCALAR_FASTPATH`、`SKI_VM_PARAM_POOL`、`SKI_VM_SLOT_POOL` 均默认 ON；任一项 `=0` 回退对应 generic 路径，`backend_switches_test` 覆盖组合矩阵与错误诊断一致性；
- 指标：
  - 现有 `SKI_VALUE_STATS` / `SKI_VM_STATS` / `SKI_JIT_DUMP` 保留并作为当前验证手段；
  - `SKI_STARTUP_STATS=1` 与 `tools/startup_profile.py`、`tools/bench_backends.py` 输出启动 / 耗时 / AOT 构建 / 镜像大小 / RSS 可解析指标，支持本机相对基线门禁；
  - 独立 `SKI_SCALAR_STATS=1`（eligible / specialized / guard fallback / slow helper / box-unbox 细粒度计数）保留为后续可观测性增强，不阻塞 DoD。
- 回退：
  - 元数据不合法 / 版本不匹配：忽略计划并回 generic path；
  - guard 失败：进入 generic native / 通用 JIT / VM path；
  - 性能或语义回归：先关分后端开关，再关总开关，不删除已有通用路径。

## 12. 完成定义（Definition of Done）

- [x] `ScalarPlan` 元数据在编译 / 类型检查 / 序列化 / 镜像 / 线程传输 / 缓存中完整 round-trip，verifier 可拒绝非法计划；
- [x] 共享标量契约覆盖 int/float/bool 全部受支持运算与边界，快路与参考路径差分通过；
- [x] AOT 的标量参数、返回值、局部槽位、算术比较默认快路径可用，严格零 VM 回退，generic fallback 可验证；
- [x] JIT 的受限标量快路径在 x86-64 / AArch64 同步通过 smoke / differential / GC stress，关闭开关可回退；
- [x] VM 低风险专用快路径通过 AST / VM / JIT / AOT 差分与 GC stress；未破坏池关闭开关；
- [x] `SKI_SCALAR_FASTPATH=0` 及分后端开关对照测试通过；
- [x] 编译器类、数值、调用、容器基准有前后对比并达到预登记收益门槛；启动 / 构建 / RSS / 二进制大小无不可接受回退；
- [x] roadmap、aot-plan、bytecode / building 文档与 CI 说明同步更新；
- [x] U8 自举前置条件满足，native AOT 作为前端 / 中端自举的性能基础可用（自举迁移本身不在本计划范围）。

## 13. 实施进度

### 2026-12-24 首轮落地

- **U0 首轮完成（完整矩阵待补）**
  - 新增 `benchmarks/scalar_loop_bench.ski`（整数循环 / 算术 / 取模 / 复合赋值）；
  - 新增 `benchmarks/compiler_state_bench.ski`（编译器类状态机、分支、移位、位掩码 / hash）；
  - 新增 `benchmarks/reference/scalar_ref.c` 作为同等负载的 C `-O3` 对照；
  - 新增 `tools/bench_backends.py`：采集 VM / JIT / Native AOT 稳态耗时、校验三后端结果一致、可选 C 对照，支持 `--json` / `--check`；
  - 首轮长跑基线（Linux x86-64 Release / 本机；脚本每轮执行 8 次 2M 负载以避开毫秒计时粒度；`--c-reference`）：
    - AOT / C 三次重复中位数（`python3 tools/bench_backends.py --backends aot,c --repeats 3 --c-reference`）：

      | 负载 | AOT (ms) | C -O3 (ms) | AOT / C |
      | --- | ---: | ---: | ---: |
      | `scalar_loop_bench` | 40.0 | 38.66 | 1.03× |
      | `compiler_state_bench` | 13.0 | 11.92 | 1.09× |

    - 全后端单次采样（`python3 tools/bench_backends.py --repeats 1 --c-reference`；VM/JIT 数值随机器波动较大）：

      | 负载 | VM (ms) | JIT (ms) | AOT (ms) | C -O3 (ms) |
      | --- | ---: | ---: | ---: | ---: |
      | `scalar_loop_bench` | 4832 | 453 | 40 | 39.12 |
      | `compiler_state_bench` | 9577 | 1100 | 25 | 18.11 |

    注：长跑后 AOT 与 C 处于同一量级，仍略慢（约 3%–9%，随负载与重复次数的波动）；启动时间 / RSS / 完整调用与容器矩阵待后续补齐。
- **U1 部分完成**
  - `bytecode.h` 增加 `ScalarKind` / `ScalarParamInfo` / `ScalarSlotInfo` / `ScalarOpInfo` / `ScalarPlan`；
  - `bytecode.cpp` 增加保守 `build_scalar_plan()`，覆盖标量参数 / 槽位 / 运算 / 比较 / 分支 / 循环资格分析；
  - 编译器在 `finalize_ir()` 生成计划，并从显式标量类型与字面量推断槽位种子；
  - `bytecode_ir_codec` 完成计划序列化 / 反序列化与合法性检查，`kPayloadVersion`、`kIrAbiVersion` 递增；`proto_fingerprint` 纳入计划；
  - `bytecode_ir_codec_test` 增加计划 round-trip 断言。
- **U2 核心完成（随机 fuzz / 统计待补）**
  - 新增 `src/interpreter/scalar_contract.{h,cpp}`，提供共享无 boxing 的 `int` / `float` / `bool` 运算、比较、truthy、negate、increment 快路原语和 owning `apply_*` 慢路径；
  - 契约语义对齐 `apply_binary_value` / `apply_unary_negate` / `apply_increment` / `do_compare`，覆盖溢出、除零 / 取模、移位范围、NaN、±Inf、-0.0 等边界；
  - AOT helper 表 append-only 增加 `scalar_int_binary` / `scalar_float_binary` / `scalar_int_unary`（`kSkiAotHelpersVersion = 62`）；AOT 标量慢路径改为直接调用该共享契约，不再自行装箱操作数再调用通用 `binary_op`；
  - 新增 `tests/test_scalar_contract.cpp`，对全部 int / float 运算、比较、负号、自增自减与边界值与参考实现做差分；已接入 CTest core。
- **U3 MVP 已落地**
  - 新增 `aot_scalar_lower.{h,cpp}`，对 eligible 函数生成 guarded unboxed scalar native entry：
    - 参数 kind guard，失败调用 generic native entry（仍无 VM 回退）；
    - 槽位 / 参数 / 栈临时值 `i64` / `double` 表示，`int` / `float` / `bool` 运算与比较直接生成 LLVM IR；
    - 溢出、除零 / 取模、非法移位等慢路径回退共享标量契约，保持语义；
    - 入口 / 出口保留 `value_t*` 边界；
  - `aot_lower.cpp` 在计划 eligible 时生成 generic + specialized 两个 native 函数，`SKI_SCALAR_FASTPATH=0` / `SKI_AOT_SCALAR_FASTPATH=0` 可回退 generic lowering；
  - `aot_probe_test` 增加标量算术、移位、浮点、循环 / 溢出边界验证；当前 `work(300)` 微基准从通用 native 路径约 50 µs/call 降到标量路径约 0.4 µs/call（同机单次观测，仅作方向参考）。
- **U4.1–U4.3 已落地**
  - `ScalarKind` 增加 `Char` / `Byte`；`scalar_kind_from_constraint`、常量分类、`ScalarPlan` 分析覆盖字符 / 字节参数、槽位、返回值、比较、truthy、`Neg`/`BitNot`/`IncDec`，以及 `Byte` 算术、位运算、移位、与 `Int` 的混合算术 / 比较；
  - `scalar_contract` 增加 `byte_binary` / `byte_mixed_shift` 及其 `apply_*` 慢路径，覆盖 `byte` 回绕（加法/减法/乘法/取模/移位）、除零、移位范围（byte 左值 limit 8、int 左值 limit 64）等语义；
  - AOT helper 表追加 `char_value` / `byte_value` / `scalar_byte_binary` / `scalar_byte_mixed_shift`（`kSkiAotHelpersVersion = 63`）；
  - `aot_scalar_lower` 支持 `char` / `byte` 参数 guard/unbox、槽位、常量、box/unbox、比较、`char` truthy、`byte` 算术/位运算/移位/取反/自增自减，慢路径统一走共享契约；
  - `bytecode_ir_codec` 的计划 kind 校验扩展到 `Char`/`Byte`，round-trip 测试覆盖新类型；
  - 测试补充 `char_lt`、`byte_add`、`byte_mix`、`byte_shift`、`byte_neg`、`byte_not`、`char_not`、`byte_cmp`，以及 `defer` / `handler` / `closure` 函数必须不获得 `ScalarPlan`、继续走 generic native fallback 的边界测试。
- **U4.4 已落地**
  - 新增 `benchmarks/lexer_byte_bench.ski`（byte 环绕状态机、`byte` 比较 / 复合赋值 / 位掩码）与 C 对照实现；
  - 长跑 AOT / C 对照（本机 `--backends aot,c --repeats 2 --c-reference`）：改造前 `lexer_byte_bench` AOT 15 ms vs C 9.70 ms（约 1.55×）；说明 `byte` 路径有掩码/慢路与整数溢出检查开销；
  - 测试进一步确认 `char` / `byte` scalar plan 与 generic 边界。
- **U4.5 部分落地（溢出快路优化；直接调用 ABI 继续评估）**
  - AOT 整数 `Add/Sub/Mul` 与 `Neg` 改用 LLVM `llvm.sadd/ssub/smul.with.overflow.i64` 内建函数，替换手写 XOR 溢出判定；在 `native_module_builder` 和 `lower_proto_to_llvm` 统一声明；
  - LLVM 可对已证明范围的操作消除溢出检查，词法类负载明显受益；最新本机三次重复中位数（`--backends aot,c --repeats 3 --c-reference`）：

    | 负载 | AOT (ms) | C -O3 (ms) | AOT / C |
    | --- | ---: | ---: | ---: |
    | `scalar_loop_bench` | 43.0 | 39.07 | 1.10× |
    | `compiler_state_bench` | 14.0 | 12.15 | 1.15× |
    | `lexer_byte_bench` | 8.0 | 9.15 | 0.87× |

    注：单机中位数波动仍存在；`lexer_byte_bench` 在本轮优化后达到 C 同量级。`scalar_loop_bench` / `compiler_state_bench` 的剩余差距主要来自必须保留的整数溢出/错误语义与装箱边界；
  - scalar→scalar 直接调用快路径暂缓：当前 callee 是运行时栈上的函数值（例如 `LoadGlobal` / `LoadName` 后的 `Call`），AOT provider 入口表仅暴露 boxed `value_t*` ABI，需先在 U7 设计跨 BytecodeIr 的未装箱调用 ABI / guard 回退，暂不把函数内调用纳入 `ScalarPlan`；
  - 测试：`aot_probe_test` / `scalar_contract_test` / `bytecode_ir_codec_test` 全部通过。
- **U5 主要落地（JIT 未装箱标量帧与标量快路径）**
  - JIT 新增 `ski_jit_scalar_binary` helper，x86-64 / AArch64 的标量二元 opcode 在 `ScalarPlan` eligible 时把 `lhs_kind / rhs_kind / result_kind` 打包传入 helper，避免通用 `apply_binary_value` 动态分派，失败时仍回退 generic；
  - `ski_jit_binary`、`ski_jit_compare`（CmpJump）、`ski_jit_compare_value`（Cmp*）、`ski_jit_neg` 接入 `scalar_contract` 的 int/float/byte/char/bool 快路；`ski_jit_neg` 的整数溢出仍走既有错误路径；
  - 进一步把 JIT x86-64 / AArch64 的整数 `Mul` / 位运算 / 移位纳入 inline int fast path（保留溢出与移位范围检查），避免通过 helper 分配/回退；
  - JIT slot helper 对精确标量槽位（int/float/char/byte）增加快速存储 / compound / incdec 路径，复用共享标量契约并跳过不必要的类型约束/re-match；`DefineSlot` / `StoreSlot` 的精确标量值直接走无 coercion 快路；
  - 对 `ScalarPlan` eligible 且无 call / handler / defer / closure / name / type-env 的函数新增专用未装箱标量 JIT entry（x86-64 / AArch64）：
    - 参数与局部槽位、操作数栈、返回值在帧内使用 8 字节未装箱表示（`int` / `byte` / `char` / `bool` 为 64 位原始值，`float` 为 IEEE-754 位模式）；标量帧不登记 GC 指针根，返回时装箱为 owned `value_t*`；
    - 入口在新建帧前完成 `argc` 与参数 runtime kind guard，guard 失败直接尾跳转已编译的 generic JIT entry，保持原参数与调用方栈不变；
    - 标量 `LoadParam/StoreParam/CompoundParam/IncDecParam`、`LoadSlot/StoreSlot/DefineSlot/ClearSlot/CompoundSlot/IncDecSlot`、`BinarySlots/BinarySlotConst`、栈算术/位运算/移位/比较/分支、`Neg`/`BitNot`/`Not`/`Return` 直接生成指令；
    - 同 kind int 的 `+ - *` 溢出、`/ %` 除零与 `INT64_MIN / -1`、移位范围、byte/char/float 边界及混合 kind 慢路统一调用无装箱标量 helper `ski_jit_scalar_binary_bits` / `ski_jit_scalar_negate_bits`，最终仍落到共享 `scalar_contract` 语义与诊断；
    - `SKI_SCALAR_FASTPATH=0` 或 `SKI_JIT_SCALAR_FASTPATH=0` 可关闭专用标量帧并回退 generic JIT；
  - 当前 generic JIT 帧仍保持 boxed；eligible 函数使用未装箱标量帧后基准（本机 `--backends jit,aot,c --repeats 2 --c-reference`）：

    | 负载 | JIT (ms) | AOT (ms) | C -O3 (ms) |
    | --- | ---: | ---: | ---: |
    | `scalar_loop_bench` | 54.5 | 42.5 | 41.92 |
    | `compiler_state_bench` | 106.5 | 14.5 | 14.04 |
    | `lexer_byte_bench` | 63.0 | 8.5 | 8.95 |

    相对上一轮 JIT 在 `scalar_loop_bench` 约快 6.0×、`compiler_state_bench` 约快 5.7×、`lexer_byte_bench` 约快 22×；剩余差距主要来自帧槽位/栈临时值仍为内存读写（尚未寄存器化 / 窥孔合并）、循环头 poll 以及 AOT 可做的更激进优化；
  - 测试补充 JIT 标量帧的 int/byte 循环、float/char/bool/NaN 比较与 truthy、溢出诊断、`SKI_TYPECHECK=off` 入口 guard 回退、关闭开关用例；`jit_smoke`、`jit_differential`（48 例）、`aot_probe`、`scalar_contract` 全部通过。
- **U6 已落地（VM 选择性未装箱标量帧）**
  - VM 读取同一 `ScalarPlan`，对 eligible、direct params/slots 可用且无 trace/stats 干扰的函数启用选择性未装箱标量帧（U6.2 side buffer）；其余帧继续走原有 `value_t*` 通用 VM dispatch，保持 VM 参考语义定位；
  - 参数在入口校验 runtime kind 后解箱到可复用缓冲区，校验失败回退通用 VM；标量槽位 / 操作数栈使用未装箱 64 位原始值（`float` 为 IEEE-754 位模式），帧内不产生 `dupval` / `freeval` / 小整数包装分配；返回时装箱为 owned `value_t*` 并沿用 `fast_frame_return` / `coerce_return_value` 语义；
  - 覆盖 eligible 计划允许的 `LoadConst/LoadParam/StoreParam/CompoundParam/IncDecParam`、`LoadSlot/StoreSlot/DefineSlot/ClearSlot/CompoundSlot/IncDecSlot`、`BinarySlots/BinarySlotConst`、栈算术/位运算/移位/比较/条件跳转、`Neg`/`BitNot`/`Not`/`Return`；常见 int/byte/float 运算内联，溢出、除零 / 取模、移位范围、NaN / ±Inf / -0.0、byte 回绕、char/bool 比较、混合 int/byte 慢路统一复用共享 `scalar_contract` 与同一诊断位置；
  - 保留与通用 VM 一致的 1024 指令中断 / 预算 / GC safepoint 检查与 GC stress tick；`SKI_VM_TRACE` / `SKI_VM_STATS` 开启时自动走通用 dispatch 以保留 trace 与 opcode 统计；
  - `SKI_SCALAR_FASTPATH=0` / `SKI_VM_SCALAR_FASTPATH=0` 或 `SKI_VM_PARAM_POOL=0` / `SKI_VM_SLOT_POOL=0` 时回退通用 VM；
  - 同步修正 `compute_scalar_plan` 对 `DefineSlot` 无初值（flags bit 0 为 0）的资格判断，使三后端标量计划保持保守一致；
  - 基准对比（本机 `--backends vm,jit,aot,c --repeats 2 --c-reference`）：

    | 负载 | VM 前 (ms) | VM 后 (ms) | 提速 | JIT (ms) | AOT (ms) | C -O3 (ms) |
    | --- | ---: | ---: | ---: | ---: | ---: | ---: |
    | `scalar_loop_bench` | 4748 | 955.5 | 5.0× | 58 | 43 | 39.65 |
    | `compiler_state_bench` | 9566 | 2065.5 | 4.6× | 108.5 | 15 | 11.99 |
    | `lexer_byte_bench` | 6839 | 1151 | 5.9× | 59 | 9 | 9.51 |

    VM 仍保持参考语义路径；当前收益来自 eligible 帧避免逐 op 装箱 / 引用计数 / 动态类型分派，通用 VM 路径未改变语义；
  - 测试：`vm_differential` 增加固定标量循环 / 浮点 / char / 错误诊断对照（160 例通过），`jit_differential`（48 例）、`vm_link_test`、`aot_probe`、`bytecode_ir_codec`、`scalar_contract`、`docs_sync` 全部通过。
- **U7 部分落地（AOT / JIT / VM 标量自递归 / tail self-call 未装箱内部调用 + AOT / JIT / VM 跨函数标量直接调用 / direct tail）**
  - 类型检查器在静态解析到 callee 函数代码等于当前正在检查函数时记录 `ufncall::scalar_self_call`，在函数体内解析到其他静态已知函数时记录 `ufncall::scalar_direct_code`；编译器为普通非 tail 与 return 位置的 tail 调用（无 spread / type-args / launch / raw-async 的简单命名调用）在 callee load（`LoadGlobal` / `LoadName`）与 `Call` / `TailCall` 上写入 `kInstrFlagScalarSelfCall = 0x20` 或 `kInstrFlagScalarDirectCall = 0x40`，并为非 self 直接调用附加 `CallDesc` scalar 参数 / 返回 kind 元数据；`CallDesc` 编码字段追加，`kIrAbiVersion` 递增到 7，bytecode / verifier / 通用后端忽略未知标记并保持原动态调用语义；
  - `compute_scalar_plan` 识别成对标记：`LoadGlobal/LoadName` 作为内部 callee token，self `Call` / `TailCall` 要求 argc 与当前函数参数个数一致、每个实参的静态 scalar kind 与参数类型匹配并以函数 `return_kind` 推导；direct `Call` / `TailCall` 从 `CallDesc` 校验参数 kind 并取得静态返回 kind，`Call` 继续栈类型推导，`TailCall` 作为终止控制流不 fallthrough；普通调用 / 混合参数 / 动态 callee 仍使函数保持 ineligible 并走通用路径；
  - AOT scalar lowering 对每个 scalar-plan BytecodeIr 生成 boxed wrapper + 内部未装箱 ABI：
    - 对外 `@symbol` boxed wrapper：保留原 entry guard / unpack / box 边界，新增入口 self-binding guard（`scalar_self_guard`）与直接目标 guard（`scalar_direct_guard`，递归校验目标及其可达 scalar direct-call graph、目标签名与 provider 内部 ABI 注册），失败回退 generic native entry（仍零 VM 回退）；随后以 raw i64 参数数组调用内部 ABI 并装箱结果；
    - 内部 `@symbol_scalar_abi(ptr table, ptr raw_args, ptr out)`：参数 / 槽位 / 操作数栈 / 返回值全部未装箱，`i32` 状态返回（1 成功，0 错误）；自递归调用直接传递 raw args 数组并接收 raw 结果，避免每次递归的参数装箱 / 解箱、函数值加载与通用 call helper；慢路径错误保持共享 `scalar_contract` 诊断位置，并通过 `scalar_call_enter` / `scalar_call_leave` helper 维护调用诊断栈；AOT helper 表追加 `scalar_direct_resolve` / `scalar_direct_guard` / `scalar_direct_call_enter`（`kSkiAotHelpersVersion = 66`），provider entry table 升至版本 2 并携带 `scalar_abi` 指针；
    - tail self-call 在内部 ABI 中直接复制新参数到参数槽、清空局部槽位并跳转 `L0`，复用当前未装箱帧，不增加递归深度；
    - 跨函数直接 `Call`（同闭包 / 同 package / 同 source 的静态已知 scalar 目标）：内部入口 prologue 每个 direct call site 通过 `scalar_direct_resolve` 解析一次目标 `_scalar_abi` 指针到 SSA；调用点直接 pack raw args、经 `scalar_direct_call_enter` / `scalar_call_leave` 维护目标诊断帧后间接调用未装箱 ABI，目标不 eligible / 签名不符 / 不可注册 / 动态绑定不兼容时 wrapper guard 失败回退 generic AOT；同签名 scalar 目标重绑定按当前绑定直接调用；直接 `TailCall` 通过 helper 表新增 `scalar_tail_request` / `scalar_tail_take_entry` / `scalar_tail_args`（`kSkiAotHelpersVersion = 67`）写入线程局部 raw 参数与目标 ABI 后返回状态 2，wrapper 与每个内部调用点用 trampoline loop 继续调用目标内部 ABI，跨函数 tail 链路不增加原生栈 / 逻辑帧，diag 帧保持调用者帧名与 VM 参考行为一致；跨模块 / 动态目标仍走 boxed wrapper；
  - 全局绑定在函数执行期间被重绑定时入口 guard 失败自动退回 generic AOT 路径，保持动态调用 / 重新赋值语义；`SKI_AOT_SCALAR_FASTPATH=0` / `SKI_SCALAR_FASTPATH=0` 仍完整回退 generic lowering；
  - JIT scalar lowering 对每个 scalar-plan BytecodeIr 在同一 CodeHolder 内生成 boxed 公共 wrapper + 内部未装箱入口 `(thread_state*, function_def*, uint64_t* raw_args, uint64_t* out) -> i32 status`（`JitCode` 暴露内部入口指针供直接调用）：wrapper 复用原 entry guard，新增 JIT helper `ski_jit_scalar_self_guard` 检查标记的自绑定仍指向当前函数，并新增 `ski_jit_scalar_direct_guard` 校验每个 direct 目标签名 / 可达 direct-call graph（目标须同闭包 / 同 package / 同 source、`ScalarPlan` eligible、已编译为标量内部 ABI；目标缺失 / 不 eligible / 签名不符或重绑定到不兼容函数时 wrapper 跳转 generic compiled entry，保持动态重绑定语义）；随后把 boxed 参数解箱到 raw i64 数组，调用内部入口并装箱 / 校验返回结果；内部入口直接由 raw 数组加载参数到未装箱帧，沿用 `ski_jit_enter_frame` / `ski_jit_finish_frame` 维护递归深度、诊断调用栈与 GC 状态；自递归调用点把错误位置设为调用点后直接相对调用内部入口；跨函数直接 `Call` 在内部入口 prologue 通过 VM bridge 安装的 `ski_jit_scalar_direct_resolve` 回调为每个 direct site 解析一次目标内部入口指针与目标 `function_def*`（必要时惰性编译目标标量 JIT），调用点打包 raw 参数后设置调用点诊断位置并间接调用目标内部 ABI，结果直接写回未装箱操作数栈；同签名 scalar 目标重绑定按当前绑定直接调用；直接 `TailCall` 把目标内部入口、目标 `function_def*` 与 raw 参数写入 `thread_state::scalar_tail` 并返回状态 2，wrapper 与每个内部调用点用 trampoline loop 消费 pending 目标并继续调用其内部 ABI，跨函数 tail 链路不增加原生栈，诊断帧在 tail 交接时复用调用者帧（与 VM scalar direct tail 输出一致）；target plan 不 eligible / 跨模块 / 动态目标回退 generic JIT；tail self-call 直接更新参数 / 清空槽位后跳回 `labels[0]` 并把循环头纳入 poll；x86-64 与 AArch64 实现保持同步，`SKI_JIT_SCALAR_FASTPATH=0` / `SKI_SCALAR_FASTPATH=0` 仍完整回退 generic JIT；
  - VM 标量 side buffer 现在也支持带自递归标记的 BytecodeIr：在入口一次性检查标记的 `LoadGlobal` / `LoadName` 绑定仍指向当前函数，不匹配时保持 frame 未改动并回退 generic VM；标量循环内用显式标量帧栈（参数 / 槽位 / 操作数栈复用池）直接执行同 BytecodeIr 自递归，子帧返回只回传 raw 标量位，不逐次装箱 / 解箱或经过通用调用 helper；递归深度、诊断调用栈、错误清理与中断 / GC stress 检查沿用 VM 语义，顶层返回仍只装箱一次并走 `fast_frame_return` / coerce 路径；tail self-call 直接更新当前标量帧参数、清空槽位 / 操作数栈并回到 `pc = 0`，不增加 `vm_call_depth`；同时修复无局部槽位标量函数被错误要求 `direct_slots_` 而无法进入 VM 标量帧的问题，并让通用 VM `try_tail_call` 不再为每次 tail 迭代累积诊断帧；
  - VM 跨函数标量直接调用（同闭包 / 同 package / 同 source 的静态已知 scalar 函数）：入口通过 DFS 校验当前帧可达的所有 self / direct 绑定，按线性 Load/Call 栈配对 `CallDesc` 与目标 `ScalarPlan` 的参数 / 返回 kind，目标 plan 不 eligible、签名不符、绑定被重绑到不兼容函数或跨模块 / 动态目标时保持 frame 未改动并回退 generic VM（同签名 scalar 重绑定仍按当前绑定直接调用，保持动态语义）；标量循环为 direct Call / TailCall 复用参数 / 槽位 / 操作数栈池与共享 target 列表，direct Call 走未装箱跨 BytecodeIr 帧、维护深度与诊断栈，direct TailCall 切换当前标量帧上下文复用深度，嵌套返回恢复父帧 ir / def / target 列表；AOT / JIT / VM 同步覆盖静态同闭包 / 同模块 non-tail 与 tail 直接 scalar 调用，跨模块 / 动态目标仍保守回退 boxed wrapper / generic 后端；
  - `SKI_VM_SCALAR_FASTPATH=0` / `SKI_SCALAR_FASTPATH=0` 及 `SKI_VM_PARAM_POOL=0` / `SKI_VM_SLOT_POOL=0` 仍回退通用 VM；
  - 新增 `benchmarks/scalar_call_bench.ski`（typed 递归 `fib(30)`）及 C `-O3` 对照；本机 `--backends vm,jit,aot,c --benchmarks scalar_call_bench --repeats 2 --c-reference --check`，另以 `SKI_VM_SCALAR_FASTPATH=0` / `SKI_JIT_SCALAR_FASTPATH=0` / `SKI_AOT_SCALAR_FASTPATH=0` 测 generic 基线：

    | 负载 | VM scalar (ms) | VM generic (ms) | JIT scalar (ms) | JIT generic (ms) | AOT scalar (ms) | AOT generic (ms) | C -O3 (ms) |
    | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
    | `scalar_call_bench` | 209.5 | 1030.5 | 37 | 86 | 31.5 | 1799 | 6.6 |

    已优化的 scalar tail self-call / direct tail-call 只复用当前未装箱帧、不增加 `vm_call_depth`，因此 `SKI_VM_MAX_DEPTH` 只限制初始调用与非 tail 栈帧，不限制 tail 迭代次数（测试以 `SKI_VM_MAX_DEPTH=2` 跑 100000 次 tail 递归验证）；非 tail 递归 / 未优化 generic 栈帧仍保留最大深度保护；VM / JIT / AOT 自递归未装箱内部调用相对各自 generic 基线均明显提速；`aot_probe_test` 补充 typed `fib` 自递归 VM / AOT 数值对照、全局重绑定 guard fallback、tail self-call 深度对照与直接调用 scalar ABI 注册 / 数值对照，`vm_differential` / `jit_differential` 补充自递归 / tail self-call / 直接调用 AST/VM/JIT 对照及 float / bool / byte 递归、全局重绑定 guard fallback、递归异常诊断用例；`vm_differential` 固定程序覆盖 VM 标量自递归 / tail self-call 混合参数 / 直接调用含槽位目标 / guard fallback / 递归异常，`jit_differential` 64 例（含 direct 链式调用 / 目标自递归 / float / bool / byte 目标 / 同签名 scalar 重绑定 / guard fallback 与 direct tail 图 / diag 用例），`aot_probe_test` 覆盖 direct-call 与 direct-tail scalar ABI 注册 / 数值对照，`bytecode_ir_codec` 覆盖 direct-call `CallDesc` round-trip；`vm_differential`、`ski_vm_tests`、`jit_smoke`、`aot_probe`、`vm_link`、`bytecode_ir_codec`、`scalar_contract`、`docs_sync`、`gc_stress` 通过；GC stress 递归、镜像 / 缓存 round-trip、AOT / JIT scalar direct-call 与 direct-tail 链式 / 100000 深 tail / 诊断 / 重绑定 fallback 与 AArch64 分支语法检查手工验证通过；typed tail self-call 10M 迭代手工对比：VM scalar 352 ms / VM generic 2165 ms，JIT scalar 26 ms / JIT generic 283 ms，AOT scalar ~1 ms 且不受 generic AOT 深度策略限制；typed direct-call 1M 循环手工对比：VM scalar 140 ms / VM generic 653 ms，AOT scalar 100k 循环约 2 ms / generic AOT 68 ms，JIT scalar 27 ms / generic JIT 53 ms；
- **最终收尾与 DoD 签核（2026-12-25，已 rebase 到上游 `8bef06aa`）**
  - 全量核心回归：`ctest --test-dir build -L core -j 8` 通过 **44/44**（含 VM / JIT 差分、GC stress、AOT probe、switch matrix、scalar stress、native strict scan、REPL / HTTP / soak 等）；
  - sanitizer / TSAN：`scalar_stress_sanitize_test`（ASan + UBSan）、`scalar_stress_lsan_test`（LSan）、`aot_probe_test`（ASan）与 `scalar_stress_tsan_test`（TSAN）通过；CI sanitizer job 已补齐 `clang` / `llvm` 与 `SKI_ENABLE_JIT=ON`；
  - 长跑 soak：`tools/soak_memory.py --mode both --rounds 600 --http-rounds 300 --http-requests 5 --max-growth-mb 64 --check` 通过；threads growth `+18.7 MiB`（预算 64 MiB），HTTP growth `+0.3 MiB`；另 300/150 轮 threads `+9.4 MiB` / HTTP `+0.5 MiB`；
  - 基准与回归门禁：rebase 后 `bench_backends.py --backends vm,jit,aot,c --c-reference --repeats 2 --rss --baseline /tmp/opencode/u8_bench_baseline.json --check` 通过 **40 项指标**；四基准结果与 C 对照一致；AOT 在数值 / 编译器类负载接近 C `-O3`（约 `0.9×–1.2×`，随机器波动），调用密集 `scalar_call_bench` 约 `4.8×`，相对各自 generic 基线仍显著加速；各后端相对本机基线与 C 对照门禁通过；
  - allocator 决策：继续使用系统 / CRT 分配器，不引入替换全局 `operator new/delete` 的第三方分配器；
  - DoD 全部签核；后续非阻塞事项：
    - 独立 `SKI_SCALAR_STATS=1` 细粒度观测增强（当前已覆盖 scalar guard / resolve 命中与未命中分类，slow helper / box-unbox 细粒度计数可后续补充）；
    - 固定性能 runner 上的长期相对基线门禁（共享 CI runner 不设绝对耗时断言）；
    - JIT 槽位寄存器化 / 窥孔合并、通用 VM（非 eligible 帧）低风险快路、跨模块 / 动态 scalar 目标 guard 缓存等进一步优化（跨模块 guard 缓存见下方 profiling 结论，暂缓）；
    - 前端 / 中端自举按独立 roadmap 条件立项。
- **U8 部分落地（默认启用冻结 / 开关与基准回归门禁）**
  - `backend_switches_test`：覆盖 VM / JIT / AOT × scalar 总开关 / 各后端开关 / VM param-pool / slot-pool / static-fastpath 组合（当前 55 个配置）、错误诊断一致性；并增加默认启用探针，确认 JIT 默认生成 `scalar compile`、关闭开关后不生成，VM 默认未装箱标量帧相较关闭开关显著减少 `dup`；
  - `bench_backends.py`：默认基准集加入 `scalar_call_bench`（共 4 项）；AOT 行记录 `aot_build_ms` / `aot_image_bytes`，`--rss` 采样各后端与 C 对照峰值 RSS；新增 `--write-baseline` / `--baseline` / `--max-regression`（所有时间 / RSS / 镜像字节均为越小越好，默认允许 25% 增长），同时校验结果行与基线一致；
  - `startup_profile.py`：新增 `--json` / `--write-baseline` / `--baseline` / `--max-regression` / `--floor-ms`，对 wall / main / imports / std namespace / 其余 eval 记录并比较，默认 50% + 2 ms 噪声下限；
  - 新增 `perf_baseline_test`（脚本单测 + CLI 基线写入 / 通过 / 超限失败）与 `backend_bench_test`（Linux CI 上四基准 × VM/JIT/AOT，结果一致 + AOT 构建 + RSS 采集，不断言绝对耗时）；
  - 默认启用冻结：总开关、三后端标量快路、VM 参数 / 槽位池默认 ON；
  - 当前机器基线（2026-12-25，Linux x86-64 Release，`--repeats 2 --rss --c-reference`，单位 ms / MiB）：

    | 负载 | VM(ms) | JIT(ms) | AOT(ms) | C -O3(ms) | VM/JIT/AOT RSS(MiB) | AOT build(ms) | AOT image(bytes) |
    | --- | ---: | ---: | ---: | ---: | --- | ---: | ---: |
    | `scalar_loop_bench` | 912.5 | 54.5 | 43.0 | 40.8 | 21.21 / 21.54 / 20.25 | 144.4 | 57001 |
    | `compiler_state_bench` | 1921.5 | 108.0 | 15.0 | 12.6 | 21.12 / 21.41 / 20.07 | 152.4 | 60696 |
    | `lexer_byte_bench` | 1069.0 | 60.0 | 9.0 | 9.1 | 21.24 / 21.52 / 20.21 | 153.1 | 60162 |
    | `scalar_call_bench` | 223.5 | 35.5 | 32.0 | 6.8 | 21.25 / 21.30 / 20.20 | 137.7 | 52924 |

    C 对照 RSS 约 1.97 MiB；启动基线（`startup_profile.py --runs 5`，默认 VM/JIT 配置）empty wall/main 7.278/1.065 ms，`import std` 6.604/1.079 ms，`import web` 20.032/13.254 ms（其中 imports 11.922 ms）；
  - 基线为机器本地参考：用 `--write-baseline` 在目标固定机器重新采集，再用 `--baseline` 设置相对回归门限；共享 CI runner 不做绝对耗时断言；
  - 新增 `tests/scalar_stress.py`：在 `SKI_GC_STRESS=1` / `SKI_GC_VERIFY_ROOTS=1` / `SKI_GC_STATS=1` 下覆盖标量 direct / tail call、byte / char / float 边界与除零诊断，对比 VM / JIT / AOT 默认与 scalar 开关关闭路径（当前 18 个配置）；注册 `scalar_stress_test`，并在 sanitizer 构建注册 `scalar_stress_sanitize_test`（ASan + UBSan）与 `scalar_stress_lsan_test`（LSan），TSAN 构建注册 `scalar_stress_tsan_test`；sanitizer CI 同时安装 `clang` / `llvm` 并设置 `SKI_ENABLE_JIT=ON`，覆盖 JIT 与 native AOT 路径及 `aot_probe_test`；
  - sanitizer / LSan 复跑发现并修复 JIT 标量 wrapper 泄漏：wrapper 将 boxed 参数解箱为 raw i64 数组后，未释放原 boxed 参数值；现在在 guard 通过后通过 `ski_jit_drop_slots` 释放并清空参数槽（x86-64 / AArch64 同步），guard 失败回退 generic entry 时仍由 generic frame 接管所有权；`scalar_stress_lsan_test` 复跑通过；
  - 当前已记录基线并补齐标量快路径 sanitizer / GC stress 门禁，后续仍需完成长跑 soak 与自举性能前置最终签核。
- **后续评估：跨模块 scalar guard 缓存（2026-12-25，profiling 后暂缓）**
  - 新增可选 `SKI_SCALAR_STATS=1` 观测：在 AOT wrapper guard / AOT direct resolve、JIT wrapper guard / JIT direct resolve、VM scalar frame 校验处统计 `checks` / `hits` / `miss_cross_module` / `miss_other`，退出时输出 `[scalar-stats] <channel> ...`；关闭时只检查缓存 bool，不改变任何执行路径；`value_stats_test` 补充关闭静默、同模块命中与跨模块未命中计数校验；
  - 在真实应用/示例（`examples/llm/llm_test.ski`、`examples/train/mlp.ski`、`tests/ski/web.ski`、`web_auth.ski`、`route.ski`、`auth.ski`、`collections_more.ski`、`train.ski`、`ipc.ski`、`metrics.ski` 以及 `benchmarks/*` 基准）下分别以 VM / JIT 运行，`miss_cross_module` 均为 0；扩展跑完 `tests/ski/*.ski`（78 个文件，VM）同样未观测到 `miss_cross_module`；仅有同模块 `scalar_call_bench` 的 VM scalar frame 校验命中 3 次（自递归 graph 首次校验），其余应用/基准 guard checks 均为 0；
  - 静态扫描仓库 158 个 `.ski` 文件：45 处 selective import 全部是类型 / protocol，未导入 scalar 函数；应用/库示例未发现跨模块 scalar direct-call 站点；构造的跨模块同签名 scalar 样例可在 VM 观测到 `miss_cross_module=1`，确认统计口径有效；
  - 结论：真实应用没有明确的跨模块 scalar 调用热点，收益不足以抵消跨模块目标校验缓存、模块重绑定失效与差分维护成本；本次不实现 guard cache，继续保留现有同模块 scalar 快路与跨模块保守回退。若后续真实应用出现稳定热点，再基于 `SKI_SCALAR_STATS=1` 数据按独立低风险变更推进。
- **编译器前端类基准补充（2026-12-25）**
  - 新增 4 个编译器 / 运行时混合基准：`benchmarks/frontend_lex_bench.ski`（bytes 扫描 / identifier / hash）、`frontend_parse_bench.ski`（递归下降小函数调用 / 结果 struct / list 索引）、`frontend_typecheck_bench.ski`（string-key dict / 嵌套 metadata / 字符串比较）、`runtime_mixed_bench.ski`（方法 / 闭包 upvalue / list / dict / 字符串分支）；
  - `bench_backends.py` 增加 `--suite compiler`（默认 suite 保持 4 个标量基准，避免增加共享 CI 成本）；新增 `compiler_bench_test` 与 `native_ipc_bench_test`（label `bench`）；
  - 本机 Linux x86-64 Release 基线（`python3 tools/bench_backends.py --bin ./build/ski --suite compiler --backends vm,jit,aot --repeats 3 --rss --check`）：

    | 负载 | VM(ms) | JIT(ms) | AOT(ms) | VM/JIT/AOT RSS(MiB) |
    | --- | ---: | ---: | ---: | --- |
    | `frontend_lex_bench` | 210 | 64 | 153 | 21.77 / 21.87 / 26.27 |
    | `frontend_parse_bench` | 180 | 57 | 215 | 22.32 / 21.90 / 24.09 |
    | `frontend_typecheck_bench` | 244 | 129 | 190 | 21.68 / 21.61 / 28.16 |
    | `runtime_mixed_bench` | 268 | 51 | 308 | 21.80 / 22.19 / 25.15 |

  - 基线揭示当前缺口：JIT 在混合负载上领先；AOT 在非标量 / 混合路径（string / dict / list / 结构体 / 闭包 / 方法）上仍慢于 VM / JIT，原因是这些路径主要走 generic helper lowering，尚未获得标量快路径或容器 / 调用专用优化；后续以该表作为优化与自举前端迁移的相对基线（固定机器用 `--write-baseline` / `--baseline`，共享 runner 只做结果一致与 smoke）。
- **共享标量比较快路径收敛（2026-12-29）**
  - 在 `src/runtime/value_ops.h` 新增唯一的 `ski::value_compare` 比较契约（`relation_from_cmp` / `int_relation` / `float_relation` / `bool_relation` / `try_scalar`）：统一 `int` / `byte` / `float` / `char` / `bool` 的关系比较编码、NaN 无序语义、byte/int 混合数值比较和 char 仅与 char 比较的边界；字符串与非标量等仍回退 `do_compare`。
  - `do_compare`、VM `compare_values`、JIT `ski_jit_compare*`、AOT `compare_value_pointers` / `compare_frame_values`、VM 未装箱标量帧 `scalar_compare_fast` 与 `scalar_contract` 的 `compare_int/float/bool` 全部改为复用该契约，删除 `Executor::compare_result`、JIT 重复的 scalar compare 分支和 native provider 的独立 int 比较分支；`byte == 整数字面量` 现与 `int` / `char` 比较走同一分派，不再因字面量为 `T_int` 而专门掉入 `do_compare` 慢路径。
  - 测试：`scalar_contract_test` 新增全标量 dtype 交叉比较与 `do_compare` 差分（含 int/byte/float/char/bool、NaN、混合宽度与不支持排序错误的拒绝边界）；`backend_switches_test` 的 `scalar-boundaries` 增加 byte/int、int/byte、byte/float、char/char 比较用例，覆盖 VM/JIT/AOT 与开关矩阵。Linux 下 `scalar_contract_test`、`aot_probe_test`、`backend_switches_test`（55 配置）、`jit_differential_test`、`vm_differential_test` 及 MSYS2 下同名门禁与 frontend 三项门禁全部通过。
- **类型推导与标量计划 P0 观测基线（2026-12-29）**
  - 新增可选 `SKI_OPT_STATS=1`（默认关闭，退出时输出；关闭时只检查缓存 bool，不改变执行路径）：
    - `[type-stats]`：表达式推导总量及 `concrete` / `any` / `union` / `typevar` / `nullable` / `other` 分类、绑定注解与隐式 `any`、未注解返回值推导、隐式/显式泛型调用结果、narrowing include/exclude/changed，以及 `infer-by-kind` / `any-by-kind` 回退原因；
    - `[ir-stats]`：编译 IR 单元 / 函数数、函数 `ScalarPlan` eligible / ineligible 数量、eligible 指令比例、槽位 scalar 类型覆盖率、eligible plan 的 operand kind 覆盖率，以及 `compute_scalar_plan` 精确 fallback 原因（feature / 参数 / 返回 / 动态调用 / slot / 控制流合并 / 不支持的 opcode 等）；
  - `compute_scalar_plan` 保留原有保守判定，仅补充失败原因回传；`build_scalar_plan` 记录统计后保持原计划与非 eligible fallback 行为不变；
  - 新增 `tools/opt_stats_report.py`：以 `SKI_OPT_STATS=1` 固定运行 `scalar_loop_bench` / `scalar_call_bench` / `field_bench` / `index_bench` / `method_bench` / `compiler_state_bench` / `runtime_mixed_bench`，输出确定性 JSON（含 exact/any 比例、函数 eligible 比例、operand 覆盖率与 fallback 原因）；当前快照保存于 `benchmarks/opt_stats_baseline.json`；
  - 当前基线快照（VM，JIT 关闭）：各基准表达式 concrete 比例约 `49%–74%`、any 比例约 `26%–48%`；函数 ScalarPlan eligible 在数值 benchmark 为 `1/2`，`field` / `index` / `method` / `runtime_mixed` 为 `0`，主要 fallback 为 `return-type-unchecked`、`non-scalar-return`、`non-scalar-parameter`、`method-or-inout`、`closure-or-upvalue`；
  - 测试：新增 `opt_stats_test`（启用输出、字段非空、fallback 原因、关闭/`=0` 静默）并在 `perf_baseline_test` 校验 `opt_stats_baseline.json` schema 与解析器；现有推断精度、类型检查、AOT 标量、差分与诊断测试保持通过。
- **类型推导与编译事实统一 P1 首批（2026-12-30）**
  - 新增 `ast_type_fact`（`Proven` / `Hint` / `None`）并挂到可安全复用的表达式节点：`ufncall` 覆盖调用、算术/位运算/移位与比较结果，`index_node` 覆盖下标结果；无 side table / raw-pointer 生命周期问题，节点构造与宏 clone 均重置事实，decorator 下标与所有 `'G'` 节点统一使用 `index_node` 分配；
  - 类型检查器在 `Checker::infer` 出口记录结果类型：闭合精确类型（非可空、非 union/var/容器）标为 `Proven`，其余非 `any` 结果标为 `Hint`，`any` / null 清除旧事实；`SKI_OPT_STATS=1` 新增 `[type-stats] facts total=... proven=... hint=...` 观测；
  - 编译器 `infer_decl_type` 与 `receiver_type` 优先消费 AST 事实，但只接受 `Proven`（闭合精确类型、非可空、无类型变量）；`Hint` 仅用于观测，不参与会影响方法回写 / 接收者决策的编译控制流，旧有启发式推导保留为类型检查关闭或事实缺失时的 fallback；`aot_probe_test` 新增方法返回 struct 后字段访问的 `GetFieldName` field-index hint 断言，验证编译器确实消费方法结果类型事实；
  - 修复推断链中仅看显式 `ret_type` 的缺口：新增 `function_code_result_type()` 统一回退到 `inferred_ret_type`，接入 namespace 调用、方法签名、`iter` 协议匹配、自定义 iterable 与 `infer_lambda_result`；多分支未注解 lambda 的返回类型现在可被 `std.list.map` / `iter.map` 等回调结果推导保留（不再因上下文重检被抹成 `any`）；
  - `inference_accuracy` 扩充：多分支 lambda `map` 返回 `list<int>`、未注解 `iter` 自定义结构体 `for` 元素为 `int`、跨 package namespace 调用返回 `int`；当前基线 `return exact 18/18`、`fallback 2/2`、`param reject 5/5`、`accept 3/3`、`namespace exact 1/1`；
  - `benchmarks/opt_stats_baseline.json` 重新采集：7 个核心 benchmark 均记录到类型事实（`proven` 为主，`runtime_mixed_bench` 另含 1 条 `hint`），既有推导 any 比例与 ScalarPlan eligible 计数保持稳定（P1 仅改静态事实与推导，不改快路径资格或运行语义）。
- **P1 后续：stdlib builtin 签名与变量引用事实（2026-12-30）**
  - `ast_type_fact` 扩展到 `symref`（变量/名称引用），compiler 只消费 `Proven` 的规则保持不变；类型检查器在流敏感重绑定、收窄和调用实例化后的当前类型可直接进入静态槽位/字段提示；
  - 补齐 `builtin_function_type` 缺失的常用 stdlib 静态签名，保持保守渐进边界（参数类型不收紧已有 `any` 兼容性）：
    - `std.time.*`：`now` / `now_ms` / `monotonic_ms` / `utc_offset` -> `int`，`format` -> `string`，`parse` -> `int`，`sleep` -> `null`；
    - `std.random.*`：`seed` / `int` / `float` / `bytes` / 泛型 `choice` / `shuffle` / `uuid`；
    - `std.json.parse` / `try_parse`（`result<any, error>`）/ `stringify`；
    - `std.encoding.base64_encode/decode` 与 `url_encode/decode`；
    - `std.unicode.version`、`std.path.host_style`；
    - `std.regex.match` / `search` / `find_all` / `replace` / `split` 的结果类型与可选参数形状；
  - `inference_accuracy` 新增 time / json / regex / random 返回推导用例（当前 `return exact 22/22`、fallback `2/2`、param `5/5`+`3/3`、namespace `1/1`）；
  - 重新采集 `benchmarks/opt_stats_baseline.json`：核心 benchmark 的表达式 `any` 数较 P1 首批明显下降（例如 `scalar_loop_bench` 29→16、`field_bench` 33→20、`runtime_mixed_bench` 92→79），concrete 推导比例提升约 4–15 个百分点；`facts` 统计同步覆盖新增变量引用事实（`Proven` 为主，`Hint` 用于容器/union 等非闭合结果）。
- **IR 操作数级类型分析 P2（2026-12-30）**
  - 新增 `IrTypeState` / `IrTypeFact` / `IrOpTypeInfo` / `IrTypePlan` 与 `analyze_ir_types()`：按 CFG 数据流跟踪参数、槽位、操作数栈和返回值，输出每条指令的 lhs / rhs / result 抽象类型与 `scalar_valid`，类型格为 `Unknown`（无信息）、`Exact(ScalarKind)`（精确闭合标量）、`Dynamic`（非单一标量或分支冲突）、`Callable`（受保护的标量直接/自调用目标标记）；
  - 控制流合流采用保守 join：相同精确 kind 保持，不同精确 kind 或 exact/dynamic 合并为 `Dynamic`；栈合并冲突保留原 `ScalarPlan` fallback 语义，槽位写入 / `ClearSlot` / `DefineSlot` 更新流程状态，非法或未初始化槽位拒绝标量推导；`TailCall`、条件分支、循环回边和跳转到代码末尾的 verifier epilogue 均按终止/可达路径处理；
  - `ScalarPlan` 改为派生于 `IrTypePlan` 的视图：`compute_scalar_plan` 复用统一分析的 operand/result 事实，仅保留既有函数级资格条件与保守 `scalar_valid` 检查；`ScalarPlan::version` 维持 `1`，序列化 ABI / 缓存 key 不变，`IrTypePlan` 作为编译期派生计划不进入磁盘格式；
  - 对通用（非标量）指令提供保守栈效应建模（`LoadName` / `StoreName`、字段/下标读写、列表/字典/struct 构造、方法调用、声明/导入、`Closure`、`LoadUpvalue` 等），这些指令在 `IrTypePlan` 中继续传播 `Dynamic` 以便后续分析，同时 `scalar_valid=false` 保持 `ScalarPlan` 保守回退；`CheckRedefine` 等标量不支持的指令也会继续通用分析而不会提前截断；
  - `SKI_OPT_STATS=1` 新增 `[ir-types]`：unit complete/incomplete、已分析指令数、scalar-valid 指令数、操作数事实 exact/dynamic/unknown 统计与 fallback 原因；`tools/opt_stats_report.py` 与 `benchmarks/opt_stats_baseline.json` 同步记录；当前核心 benchmark 的 IR 分析全部 `complete`（7/7 基准中所有 19–30 个 IR 单元均完整分析），操作数事实与 scalar-valid 统计可比较；
  - 新增 `tests/test_ir_type_analysis.cpp` / `ir_type_analysis_test`：覆盖直线标量、同 kind 分支合并、int/float 分支冲突保持通用分析但拒绝 ScalarPlan、未知动态 call 边界、槽位定义/读取流程、unsupported opcode 局部截断，并断言 `ScalarPlan` 派生结果、版本 1 与 opcode 元数据；完整 core 回归通过 58/58。
- **标量快路径覆盖扩展 P3 首批（2026-12-30）**
  - 消费 P2 `IrTypePlan` 的流程槽位事实：`analyze_ir_types` 不再只信任静态槽位 hint/descriptor，而是对 `DefineSlot` / `StoreSlot` / `CompoundSlot` / `IncDecSlot` / `BinarySlots` / `BinarySlotConst` 写入做流程证明；所有写入/读取一致为同一闭合标量 kind 的槽位可导出为 `IrTypePlan.slots` 的精确事实，`ScalarPlan` 从中派生槽位 kind；出现动态写入、不同标量 kind、const 槽位或未初始化读取时仍保守拒绝；
  - 支持未显式标注返回类型的标量函数：`IrTypePlan` 的 `Return` 事实只要求每个返回值为精确标量，`compute_scalar_plan` 在无 `ret_type` 时要求所有 `Return` / `TailCall` 结果为同一精确标量 kind 才生成推断返回 kind；混合返回 kind 或动态返回值保持 `return-type-unchecked` / `return-type-mismatch` 回退；
  - 放宽 JIT `can_compile_scalar` 对 `checks_return_type` 的硬性要求，使 VM / JIT / AOT 共享的 `ScalarPlan` 可复用于未注解返回类型的标量函数；标量 wrapper 仍按 `plan.return_kind` 装箱，混合/动态返回函数不进入快路径，参数/操作数 guard 与慢路径语义保持不变；
  - 编译器直接标量调用签名在显式 `ret_type` 缺失时回退到 typechecker `inferred_ret_type`（仍只接受闭合标量 kind）；目标未进入 ScalarPlan、类型不符或跨模块/重绑定场景继续由现有 direct-call guard 回退 generic，`aot_probe_test` 的 direct-scalar provider 用例改为两个未注解返回类型 helper，验证 VM/AOT 直接调用 coverage；`jit_smoke` 的未注解返回类型用例同时覆盖 helper 直接调用；
  - 跨函数尾调用在 VM / JIT / AOT 标量快路径中保留目标诊断帧并匹配 AST 调用栈，同时在物理帧返回时按帧标记统一清理，避免非尾调用后残留旧帧；AOT helper 表追加 `scalar_diag_base`（`kSkiAotHelpersVersion = 83`）；
  - `ir_type_analysis_test` 新增流程证明槽位（descriptor 类型为 `any`、仅由 `DefineSlot`/`LoadSlot` 流程证明为 `int`）用例，断言 `IrTypePlan.slots`、`scalar_valid` 与 `ScalarPlan` eligibility / slot kind；`aot_probe_test` 新增未注解返回类型标量函数 VM/AOT 数值 probe 与混合返回类型拒绝用例；`jit_smoke` 新增未注解返回类型标量函数 VM/JIT 差分用例；
  - 重新采集 `benchmarks/opt_stats_baseline.json`。
- **未注解标量参数与自递归返回推导 P4（2026-12-30）**
  - `BytecodeIr` 增加仅编译期使用的 `param_unannotated` 提示；compiler 仅对未注解的普通参数标记，显式 `any` / 非标量注解参数保持通用路径；
  - `analyze_ir_types` 增加内部参数 kind hint 与返回 kind hint，`build_scalar_plan` 在参数/返回未被静态声明时尝试保守候选（优先无混合标量操作、其次稳定 kind 顺序），只在完整 CFG 分析、全部 `scalar_valid` 与闭合返回 kind 均成立时生成 `ScalarPlan`；候选参数全部以 `entry_guard_required` 进入各后端入口 guard，实际参数 kind 不匹配时继续回退 generic 路径，显式 `any`、混合返回、动态调用和非标量操作仍拒绝；
  - 修复 unannotated 函数在 deferred / polymorphic body 复查阶段重置自调用 scalar 标记的问题，使 `fib(n)` 等未注解自递归函数可生成推断参数/返回标量计划；`ScalarPlan::version` 仍为 `1`，最终推断 kind 通过现有 plan 序列化；
  - `ir_type_analysis_test` 新增未注解参数推断（int、由 float slot 约束选 float）、显式 `any` 拒绝用例；`aot_probe_test` 新增未注解参数/返回函数 native probe 与 explicit-any 边界；`jit_smoke` 新增未注解参数多类型调用（int/string/float fallback）VM/JIT 差分；
  - 默认 `benchmarks/opt_stats_baseline.json` 快照保持一致（结构体 / 动态访问边界不变）；额外实测 `fib_bench` 从 `0/2` 变为 `1/2` eligible（15 typed scalar ops），`call_bench` 的未注解 `add` 生成 4 typed scalar ops 的 guarded plan。
- **未注解标量函数跨函数直接调用 P5（2026-12-30）**
  - 在 `function_code` 上缓存最终 `ScalarPlan` 派生的标量直接调用签名（`scalar_signature_cache`），在函数体编译、缓存失效 / body 替换、AST backend 延迟补齐 upvalue / 父槽位 capture 重算时同步更新或清除；调用点编译器优先沿用既有显式标注签名，缺失时查询目标函数签名，必要时在禁音诊断的探测中按需编译目标函数体获取 guarded 标量计划；
  - 只有当目标 plan eligible、版本 / 参数数量 / 返回 kind 闭合且参数 kind 全部合法时才生成未装箱 scalar direct call descriptor；目标签名与运行时目标 plan 不符时仍由现有 VM / JIT / AOT direct-call guard 回退 generic，语义、错误与回退路径保持不变；
  - 递归自引用 / 互相调用的探测有线程局部 cycle guard，探测期间通过诊断 / `yyerror` suppression guard 保持用户诊断不变；跨 package / source 或诊断上下文不同的目标仅在函数体无自由名称（不依赖包全局）时允许探测，否则延迟到其所属上下文正常编译，避免调用方全局作用域污染导入模块函数 IR；探测限制为较小 AST（≤128 节点），并保留探测生成的 IR 供首次 VM / JIT / AOT 编译复用，避免重复编译和诊断副作用；探测失败缓存为 unavailable；`ScalarPlan::version`、序列化格式与 AOT helper 表不变；
  - `test_aot_probe` 新增未注解目标 `add_untyped` + 调用者 `calc_untyped` 的 guarded plan 与 direct-call descriptor 断言；`jit_smoke` 新增跨函数未注解 helper 直接调用与 int/float fallback 的 VM/JIT 差分；`call_bench` 的 `run` 现可生成 scalar plan 并直接调用未注解 `add`。
  - 同步修复 libuv 定时器使用过期缓存 loop 时间导致 `std.task.sleep` / async timeout 在长同步块后提前返回的问题：启动 timer 前调用 `uv_update_time()`；`runtime` 模块新增 busy-wait 后 `std.task.sleep` 最小持续时间回归，修复 LSan 并行 CI 中 `std.rpc pool circuit cooldown` 偶发 `cool=true` 的时序失败。
- **局部结构体字段标量化 SROA P6 首批（2026-12-31）**
  - `compiler_optimize` 新增保守 SROA pass：仅处理函数内非顶层、无闭包 / defer / handler / pattern 场景中，由 `NewStruct` 构造并通过 `DefineSlot` 绑定的局部结构体；要求结构体类型可解析、非 ref / 非枚举 / 非泛型，所有字段都有闭合标量类型且字面量字段全部显式给出并由匹配类型的标量 `LoadConst` 初始化；
  - 以独立标量槽位替换结构体字段（保留字段名、类型与 const 属性，并清理所有字段初始化 / 控制流跳转映射），将只读常量字段读取 `GET_INDEX_BASE_CACHED` 重写为 `LOAD_SLOT`；任何槽位逃逸、别名、字段写入、IndexDesc / StoreBack 引用、跳入初始化序列或非标量字段都会拒绝该候选并保留原始通用路径；
  - 重写发生在 `build_scalar_plan` 之前，因此流程槽位分析可自动证明字段槽位类型并让 `field_bench` 的 `sum` 进入共享 VM / JIT / AOT scalar plan；`ScalarPlan::version` / 序列化 / AOT helper 表不变；
  - `aot_probe_test` 新增局部结构体字段循环 native probe（含 `struct_write` 写回边界保持 generic）；`jit_smoke` 新增结构体字段读取、字段写入和结构体逃逸返回的 VM/JIT 差分；`benchmarks/opt_stats_baseline.json` 同步更新 `field_bench` 指标。
- **受保护常量 key 全局容器读取 P7 首批（2026-12-31）**
  - `IndexDesc` 增加编译期 `scalar_result_kind` hint：compiler 仅对 `base_kind == Global`、常量 scalar key、AST `index_node` 结果类型为 `Proven` 闭合标量的 `GetIndexBaseCached` 写入 hint；`analyze_ir_types` 在描述符校验（全局 base、单字段普通索引、常量 value key、闭合 result kind）全部成立时导出精确标量结果，其余动态索引 / 写入 / 非全局 base 保持通用路径；
  - 共享 `scalar_contract` 新增常量 key 全局容器读取契约（支持 int / float / bool / char / byte / string key，返回 unboxed 标量 bits；读取直接复用通用 member/index 语义，缺键、错误 key、未初始化符号保持原有诊断）；
  - VM scalar frame、JIT x86-64 / AArch64 scalar codegen 与 Native AOT scalar lowering 同步支持该 op：VM/JIT 传 IR descriptor 与目标 kind，AOT 在 lowering 时内嵌 base/key 常量并调用 provider helper `scalar_index_global`（`kSkiAotHelpersVersion = 84`）；运行时每次读取实际全局容器，语义保持一致；
  - `aot_probe_test` 新增全局常量字典/列表读取 scalar plan 断言；`backend_switches_test` 新增 `global-const-index` 在 VM/JIT/AOT 及开关矩阵下运行；`jit_smoke` 既有 `index-bench` / `index-error` 覆盖 scalar 读取与缺键诊断；`index_bench` 的 `read` 进入 scalar plan；`benchmarks/opt_stats_baseline.json` 同步更新 `index_bench` 指标（`1/2` eligible、12 typed scalar ops）。
- **只读值接收者方法标量快路径 P8 首批（2026-12-31）**
  - 为普通只读值接收者方法（显式 `self`，不含 `&self`）增加共享 `ScalarPlan` 支持：编译期记录方法所属结构体及字段类型，仅当接收者结构体所有字段均为闭合标量且方法为非泛型时启用；`ScalarPlan::version` 保持 `1`，序列化格式不变，最终 plan 的 `params` 以前置接收者字段 kind 加显式标量参数的扁平布局保存，运行期/后端从 `ir.is_method` 与 plan 参数数量推导字段数；
  - `analyze_ir_types` / `build_scalar_plan` 将 `GET_INDEX_BASE_CACHED` 的 `Param 0` 常量字段读取（结合已序列化 `field_hint` 与编译期 Proven 标量结果 hint）映射到对应接收者字段参数，显式参数索引整体后移；整体读取 `self`、字段写入、`&self`、非标量字段、泛型方法、非标量返回或动态接收者访问保持原通用路径；
  - 共享 `scalar_contract` 新增 `read_struct_field_bits` 字段提取 guard；VM 在标量帧入口从仍受 GC 根保护的 boxed 接收者提取实际字段并校验字段名/索引/类型，JIT x86-64/AArch64 标量 wrapper 通过 `ski_jit_scalar_method_receiver` 提取并校验字段，Native AOT wrapper 通过新增 provider helper `scalar_receiver_field` 提取并校验（`kSkiAotHelpersVersion = 85`）；任一 guard 不匹配都在执行用户代码前回退 generic 方法调用，错误、缺字段、只读与 `&self` 语义保持一致；
  - VM 标量帧入口跳过指令数不超过 8 的极小方法体（标量帧初始化成本无法摊薄），保留其原有通用快帧；较大只读方法（如循环方法体）使用共享标量帧，手工对比 VM 标量开启相对关闭约 4.5× 加速；JIT / AOT 既有 tiny method 快路径保持不变；
  - `aot_probe_test` 新增只读值接收者方法 plan 扁平参数断言、`&self` 与非标量返回保持 generic 的边界断言以及 Native AOT 方法调用数值验证；`backend_switches_test` 新增 `value-receiver-method` 与 `value-method-loop` 在 VM/JIT/AOT 及开关矩阵下运行；`benchmarks/opt_stats_baseline.json` 同步更新 `method_bench`（`1/3` eligible、4 typed scalar ops，fallback 仅剩 `closure-or-upvalue` 与 `return-type-unchecked`）与 `runtime_mixed_bench`（`1/5` eligible、6 typed scalar ops）。
- **只读值接收者方法调用点常量折叠 P9 首批（2026-12-31）**
  - 在 P6 局部结构体 SROA 之前新增保守的只读值接收者方法调用折叠：仅处理局部非逃逸结构体字面量（所有字段为闭合标量且由标量常量初始化）上的只读值接收者方法调用，且调用参数全部为标量 `LoadConst`；`&self`、字段写入、接收者其他逃逸/捕获、跳入参数序列、非标量字段/参数均保持原路径；
  - 通过 P8 的扁平方法 `ScalarPlan` 对目标方法 IR 做纯标量常量求值：仅接受 `LoadParam` / `LoadConst` / `GetIndexBaseCached` 接收者字段 / 标量算术与一元运算 / `Return` 的直线薄方法体，要求每个操作数/结果 kind 与 plan 完全一致；溢出、除零、类型不匹配、循环/分支、调用或其他副作用操作一律放弃折叠，保留原 `CallMethod` 与完整运行时诊断/回退语义；
  - 成功折叠后把原接收者加载、常量参数与 `CallMethod` 替换为结果 `LoadConst`（其余位置 Nop），使 P6 SROA 可以继续标量化接收者字段，并让调用点所在循环进入 VM / JIT / AOT 共享 `ScalarPlan`；`ScalarPlan::version` 与序列化 ABI 不变；
  - `aot_probe_test` 的只读值接收者方法 probe 扩展为断言折叠后的调用者 `run` 也进入 scalar plan；`backend_switches_test` 的 `value-receiver-method` 通过 VM/JIT/AOT 与开关矩阵覆盖折叠循环，新增 `method-overflow-errors` 验证常量溢出仍保持原诊断；`jit_smoke` 新增 `method-overflow-error` VM/JIT 差分；`benchmarks/opt_stats_baseline.json` 同步更新 `method_bench`（`2/3` eligible、18 typed scalar ops、fallback 仅剩 `closure-or-upvalue`）。
