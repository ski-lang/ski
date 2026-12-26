# 原生帧计划

| 项 | 内容 |
| --- | --- |
| 状态 | 草案：完整原生帧的第一阶段设计 |
| 目标 | `native` 级别零 VM 回退 |
| 关联 | [`aot-plan.md`](aot-plan.md)、[`architecture.md`](architecture.md) |

## 1. 目标

在 hermetic 的 `native` standalone 产物中，镜像函数全部由原生代码执行。
VM 仍是参考实现，但不是镜像函数的执行路径。

**非目标**

- 删除 VM 或 AST 后端；
- 让 `ir` 级别零回退；
- 冻结内部 C++ ABI；
- 把 C++ 内建函数改写成原生代码。

## 2. 现状

已有：

- 叶子原生帧：参数/槽位存储、作用域 push/pop、helper 表；
- provider 注册表（BytecodeIr 指纹 → 原生入口）；
- VM `CALL` / `CALL_METHOD` 的 provider 查询；
- 大量值/帧内 opcode 的 lowering；
- 运行时类型匹配、比较、下标读取等共享服务。

缺少：

- 共享帧对象（VM 与 AOT 同一份状态）；
- upvalue 打开/关闭的帧级生命周期；
- handler / unwind / defer；
- pattern 绑定；
- generator / fiber 挂起恢复；
- GC 栈映射与安全点根；
- `&self` 写回与 lvalue 符号。

## 3. 不变量

1. **单一语义**：VM 与 AOT 调用同一运行时服务，不复制规则。
2. **所有权显式**：每个值标记 owned / borrowed，所有路径释放。
3. **路径完整**：正常返回、控制流、错误、defer 都经过统一清理。
4. **无隐式回退**：原生函数只能通过显式调用 ABI 进入 VM。
5. **GC 可见**：原生帧中的所有存活值都可被标记。
6. **版本化**：helper 表、帧布局、provider 表都有版本，不跨构建兼容。

## 4. 帧模型

目标是让 VM 与 AOT 都围绕同一个帧服务工作：

```cpp
struct frame_services {
    // 参数与槽位
    value_t *param_get(uint32_t index);
    void param_set(uint32_t index, value_t *owned);
    value_t *slot_get(uint32_t index);
    void slot_set(uint32_t index, value_t *owned);
    void slot_clear(uint32_t index);

    // 作用域与 upvalue
    void scope_push();
    void scope_pop();
    void upvalue_open(value_t **storage);
    void upvalue_close_at(value_t **storage);

    // handler / defer
    handler_mark handler_push(handler_kind kind);
    void handler_pop(handler_mark mark);
    void defer_push(defer_record record);
    void defer_run_to(defer_mark mark);

    // 迭代与 pattern
    iterator_mark iter_begin(value_t *iterable);
    bool iter_next(iterator_mark mark, value_t *&key, value_t *&value);
    void iter_end(iterator_mark mark);

    // 调用与挂起
    value_t *call(value_t *callee, std::vector<value_t *> args);
};
```

第一阶段不要求一次性实现全部方法；接口先固定，实现逐步替换 VM 内部逻辑。

## 5. 迁移阶段

### F0：帧存储服务

- 把参数/槽位存储从 `Executor` 与 AOT alloca 收敛到共享结构；
- VM 先作为唯一客户端，AOT 随后接入；
- 验收：差分测试、GC stress。

### F1：作用域与 upvalue

- 共享 scope push/pop、upvalue 打开/关闭；
- `open_upvalues` 从 Executor 移到帧服务；
- 验收：闭包、循环捕获、ref/weak 用例。

### F2：handler / unwind / defer

- 先采用**显式控制码**：helper 返回 `normal / return / break / continue / fail`；
- 原生代码在清理块中运行 defer、弹出 handler；
- 后续再评估 landing pad。
- 验收：`fail/recover`、`defer`、嵌套 handler 的 AST/VM/AOT 差分。

### F2 细节：handler 记录

`dispatch_unwind` 的语义要求原生 handler 记录至少包含：

- handler 种类（fail / recover）；
- 目标 pc；
- 进入 handler 时的操作数栈深度；
- 作用域深度；
- handler body 深度；
- 捕获的错误值。

失败边会把错误值压入目标栈，并先把更内层的 handler 弹出。`Pass` / `Recover` 还需要向更外层或 recover handler 转发。原生 lowering 必须把这些状态作为分支合并的一部分（类似 phi），不能在 helper 里“顺手”处理。

### F3：pattern 绑定

- `MATCH_BEGIN/TEST/BIND` 通过共享 pattern 服务；
- 绑定写入帧槽位/作用域；
- 验收：struct/enum/list/dict pattern、guard、`for-in` 解构。

### F4：调用 ABI 与分派

- 原生与 VM 函数统一调用接口；
- 镜像函数优先原生入口；
- 覆盖 method、`&self`、默认参数、type args。
- 验收：调用图回退计数为 0。

### F5：generator / fiber

- 原生状态机或混合模型；
- 保存/恢复 pc、栈、槽位、handler/defer 状态；
- GC 栈映射。
- 验收：generator next/send/throw、fiber 切换差分。

### F6：strict 零回退

- native-AOT 默认启用 strict 零回退：native 镜像构建要求镜像内全部 BytecodeIr 可 lowering（当前编译器生成的字节码路径已全部覆盖），损坏或非法字节码在构建期报错；运行期在 VM `execute_proto` 边界检查，有原生 provider 时任何 BytecodeIr 落入 VM 即报错，缺 native provider / entry 同样直接报错；`SKI_AOT_STRICT=report` 仅供严格语料扫描工具显式开启诊断日志；
- 完整 `tests/ski/*.ski` 语料（73 个脚本）已通过 native-AOT strict 扫描：73/73 ok、静态 lowering skip 0、运行期回退 0；5 个外部环境依赖脚本在配置 Redis、MySQL、PostgreSQL、tensor plugin 与 OpenBLAS plugin 后同样通过；
- `tools/native_strict_scan.py` 对静态 skip、运行期回退、构建/运行失败和环境 skip（除非显式 `--allow-env-skip`）返回非零状态；CTest `native_strict_scan_test` 与 CI 持续执行该门禁（CI 中 `SKI_NATIVE_STRICT_SCAN_REQUIRE_ENV=ON`）；
- 记录性能与体积基线。

## 6. GC 与安全点

- 原生帧通过显式根数组在 helper 调用边界登记；
- 后续使用栈映射；
- 所有 helper 都必须视为安全点；
- 禁止在未登记的情况下让 GC 能看到裸指针。

## 7. Unwind 设计

**首选：显式控制码**

- helper 返回控制结果，原生代码用基本块清理；
- 不依赖 C++ 异常穿过 LLVM 生成帧；
- 与 VM 的 `EVAL_CONTROL_*` 对齐。

**后续：landing pad**

- 只有性能或语义数据证明必要时再引入；
- 需要 unwind 表、栈映射和 ABI 版本化。

## 8. ABI 与版本

- helper 表：只追加字段，版本递增；
- 帧布局：独立版本；
- provider 表：`{ version, count, entries }`；
- 任何不匹配即拒绝，不做兼容。

## 9. 验收

- 默认 strict 下完整语料零回退：已达成（73/73 ok，静态 skip 0，运行期回退 0；由 `native_strict_scan_test` / CI 持续验证）；
- AST / VM / AOT 三方差分；
- GC stress / ASan / TSan；
- 性能基线：原生不得慢于 VM/JIT（或记录原因）；
- 体积基线。

## 10. 风险

- GC 根与栈映射错误会造成悬垂引用；
- unwind 与 defer 顺序错误；
- 共享服务重构影响 VM 参考实现；
- helper 调用开销可能抵消原生收益；
- ABI 漂移与跨构建不兼容。

- `&self` 接收者是下标 lvalue 时的写回已统一到 inout token：调用点创建 caller-owned token，原生 body 填充 `function_def::out_token`，`StoreBackPlace` 消费 token 后按 index 描述符（含动态下标槽）写回；镜像/字节码解码必须从 `BytecodeIr::inout_receiver` 恢复参数的 `&self` 标记。基址已覆盖 slot / param / upvalue / global / name，动态下标槽也走 `index_write`；切片 place 已按 `slice_range` / `set_slice_range` 协议写回（内建 list 的中间切片本来就不可赋值，运行期报错）；`r.*` 这类 ref target 通过快照接收者 + `B_ref_set` 写回。handler 入口会按压栈时记录的 mark 丢弃失败区域内发布的 inout token；原生 fiber 切换会整体交换 native helper 状态（帧栈、当前 BytecodeIr / function_def、top-level 标记），交错挂起的 `&self` 写回已用差分用例覆盖。残留风险是新增直接 resume 路径时遗漏状态交换，以及更多嵌套 lvalue 的差分覆盖。

每一项都必须有差分测试与回退开关。
