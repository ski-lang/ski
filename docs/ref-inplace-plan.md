# Ref / &self / in-place 未覆盖项计划

状态：**核心能力、ref 分派与原地 API 已完成；剩余限制见 §2 / §11；JIT 静态快路径已完成并冻结**。

本文盘点 `ref`、`&self` 和原地容器 API 的剩余内容，并给出验证与实施顺序。
`&self` 的语义细节见 [`inout-receiver-plan.md`](inout-receiver-plan.md)。

## 1. 现状

已完成：

- `&self` 三后端写回、proto `&self`、协议分派、嵌套/尾返回/异常/挂起；
- ref 可指向任意非 ref/weak/null 值，支持字段/下标读写、只读与可变方法分派、
  weak 升级、GC；
- `std.inplace` 与原生 `_in_place` 方法：list reverse/append、dict delete、
  默认 sort 真正原地，其余写回；
- JIT 覆盖全部可执行 opcode；静态快路径 P1–P3 与 A1/A2 已完成，后续 JIT 优化冻结（见 [`static-fast-path-plan.md`](static-fast-path-plan.md)）。

## 2. 未覆盖项

### A. Ref 容器

| ID | 项 | 现状 | 优先级 |
|---|---|---|---|
| R1 | `pop*` 通过 ref | 已决定：先拒绝并文档化；按需再做 `std.inplace.pop_*` 新 API | P2 |
| R2 | 实时视图 | 暂缓：`ref` 本身已是 live handle，`r[i]` / 方法调用可直接改目标；不新增 view API | 暂缓 |
| R3 | 泛型 ref 静态类型 | 下标/成员访问解包 ref；内建方法从多态签名推导（含 length/size/iter）；未收录方法仍为 any | 基本完成 |
| R4 | 方法分派覆盖 | 已改为单一表：容器方法 → 只读/替换目标；未收录方法明确拒绝 | 完成 |
| R5 | weak 写语义 | 已决定并实现：weak 只读，写入必须先 `std.ref.upgrade` | 完成 |
| R6 | 嵌套 ref 的线程拒绝 | 已有嵌套 ref/weak 的传输拒绝测试 | 完成 |
| R7 | ref 到 enum / 标量 / tensor | enum 字段、标量读写、tensor 方法分派（get/set/astype 等）已测；tensor `t[i]` 本身是通用语言缺口，不是 ref 特有 | 基本完成 |
| R8 | ref 身份 API | `==` 已提供目标身份语义（同目标 true，不同 false），无需新增 API | 完成 |

### B. 原地 API

| ID | 项 | 现状 | 优先级 |
|---|---|---|---|
| I1 | set / heap / deque 真正原地 | 已决定：保留写回（持久化结构共享） | 关闭 |
| I2 | comparator sort / keyed unique | 基准完成：sort/unique 在 2× 规模下分别约 1.9–2.1×（nlog）与 1.9–2.0×（linear）；无二次增长或明显分配瓶颈，不再新增 `sort_unstable_in_place` | 关闭 |
| I3 | 别名规则 | 已在 `docs/stdlib.md` 表格化：真正原地 / 快照替换 / 写回，并记录 envelope 排除规则 | 完成 |
| I4 | tensor / array 原地运算 | 已完成（既有 API 覆盖，见阶段 2 记录） | 完成 |
| I5 | string / bytes builder | 已有 string builder；bytes builder（push/extend/length/build）已加 | 完成 |
| I6 | API 膨胀控制 | 只对高价值操作开放 | P1 |

### C. `&self` 限制

| ID | 项 | 状态 |
|---|---|---|
| S1 | 装饰器方法 `&self` | 基础版已落地：wrapper 继承接收者并抑制自身捕获，body 的最终 self 写回；0 次不写回、1 次正确、多次为 last-wins。token 化尝试因跨 fiber 所有权问题回退，见下 |
| S2 | 完整借用检查 | 非目标，保持规则集合 |
| S3 | 深层只读诊断 | 可选补充 |
| S4 | JIT 优化 | 本轮静态快路径已完成，后续优化冻结 |

## 3. 目标

- 用基准证明 in-place / ref 是否有实际收益；
- 补齐 tensor/array 等高价值原地操作；
- 让 ref 方法分派由统一表驱动，而不是名字名单；
- 明确并文档化 ref / weak / value / in_place 四种模型的边界；
- 不改变现有值 API 的默认语义。

## 4. 非目标

- 把 `list` / `dict` 默认改成引用语义；
- 完整借用检查；
- `impl ref T`；
- moving / tracing GC；
- 后续 JIT 优化（本轮静态快路径已落地并收尾）。

## 5. 分阶段计划

### 阶段 1：基准与决策（P0，已完成第一版）

本机单次/三次取最优，Linux x86-64，`build/` 默认配置：

| 场景 | 值 API | `_in_place` | 结论 |
|---|---:|---:|---|
| reverse 200k × 20 | 0.09 s | 0.01 s | 约 9×，RSS 40.6 → 31.4 MB |
| sort 100k × 10 | 0.05 s | 0.03 s | 约 1.7×，RSS 33.8 → 28.3 MB |
| append 200k | 0.05 s | 0.06 s | 无收益；`xs = std.list.append(xs, v)` 已有 COW 特化 |
| unique 100k × 5 | 0.15 s | 0.14 s | 基本持平 |

决策：

- `reverse_in_place` / `sort_in_place`：保留，收益明确；
- `append_in_place`：保留以维持 API 一致性，但文档不宣称更快；
- `unique_in_place`：保留，无回归但不宣称收益；
- 不再盲目扩张 `_in_place`；
- tensor / array 的原地 API 已覆盖（见阶段 2 记录）。

注意：这是指示性数据，不是正式 benchmark 门槛；需要时应纳入 `benchmarks/` 并多次采样。

### 阶段 2：tensor / array 原地操作（已完成）

候选：

```text
add_assign / sub_assign / mul_assign / div_assign
scale_assign
fill_assign
copy_assign
normalize_in_place
```

规则：

- 必须 `ensure_unique_tensor`，或在文档中声明共享；
- dtype / shape 检查与函数式版本一致；
- 失败时不部分写入。

验收：

- 大 tensor 内存峰值下降；
- 与函数式结果逐元素一致；
- 别名隔离测试。

实现记录：计划写作后，相关 API 已经落地，因此本阶段按“既有覆盖”关闭。

已提供：

```text
tensor 自由函数：
  add_assign / sub_assign / mul_assign / div_assign
  scale_assign / fill_assign / copy_assign
  abs_assign / clamp_assign / set_slice_assign

tensor 方法：
  add_in_place / sub_in_place / mul_in_place / div_in_place
  scale_in_place / fill_in_place / abs_in_place / clamp_in_place

Array：
  set_in_place / set_many_in_place / set_slice_in_place
  astype_in_place / fill_in_place / scale_in_place
  abs_in_place / clamp_in_place

Vector / Matrix（含 Complex 镜像）：
  set_in_place / add_in_place / sub_in_place / scale_in_place
```

未提供：

- `normalize_in_place`：没有冻结的语义（归一化轴、范数、零向量处理都不明确），暂不新增；
- `Array` 的 `add/sub/mul/div_in_place`：按 I6“API 膨胀控制”，等实际需求再加；
- 独立的内存峰值基准未做；现有测试覆盖值与别名隔离，tensor 的写时复制规则见
  `docs/stdlib.md`。

### 阶段 3：ref 方法分派表（P1）

- 把容器类型 → std 模块、方法 → 是否替换目标统一成一张表；
- 删除 `ref_method_replaces_target` 的手写名字名单；
- 覆盖 set / deque / heap / string / bytes / tensor；
- 对未收录方法给出稳定诊断。

验收：

- 新方法不需要改多处；
- 每个容器至少一个只读与一个可变方法测试。

### 阶段 4：ref 完整性（P2）

- R1：决定 `pop*` 是拒绝、解包 envelope，还是新增专用 API；
- R3：从目标值推导 `ref T` 的元素类型；
- R5：文档化 weak 写语义，或改为只读；
- R7：enum / 标量 / tensor ref 测试；
- R8：ref identity 对通用目标的行为。

### 阶段 5：API 与文档收尾（P1）

- 新增 `_in_place` 方法总表；
- 标注“真正原地”与“写回”两类；
- 更新 `SYNTAX.md`、`docs/stdlib.md`、roadmap；
- 统一错误提示：
  - 建议 `_in_place`；
  - 建议 `ref`；
  - 建议 `std.inplace`。

### 阶段 6：可选（S1）

装饰器 `&self`：

- 只有出现真实需求才做；
- 需要 wrapper 把最终 self 转发回调用点；
- 验收包括值与 ref 接收者。

## 6. 测试矩阵

| 维度 | 用例 |
|---|---|
| 容器 | list、dict、set、deque、heap、string、bytes、tensor、array |
| ref 目标 | struct、enum、容器、标量、tensor、weak |
| 方法 | 只读、返回新容器、返回 envelope |
| 别名 | 唯一、1 个别名、多别名、快照 |
| 后端 | AST、VM、JIT、VM-only |
| 工具 | ASan/LSan、TSan（线程边界） |
| 性能 | 批量更新、大 payload、ref 分派 |

## 7. 验收标准

- 基准数据支持保留或调整每个 in-place API；
- tensor/array 原地操作有内存与正确性测试；
- ref 方法表覆盖所有公开容器方法；
- 已知拒绝项都有文档和稳定错误；
- 全量 ctest、sanitizer、docs sync 通过；
- 不回归现有值语义。

> 以下 §8–§10 为跨 fiber 所有权方案的演进记录；最终采用 §9 的 out token
> （`function_def::out_token`），已在 AST / VM / JIT 落地，见
> [`value-api-refactor-plan.md`](value-api-refactor-plan.md) P1 与
> [`inout-receiver-plan.md`](inout-receiver-plan.md) L1。

## 8. inout entry 的跨 fiber 所有权

基础版已工作，但“多次/延迟调用”仍是 last-wins。token 化尝试失败，原因：

- inout 栈是 fiber-local；
- `&self` 调用可能在等待时挂起；
- pending entry 的归属必须跟随**逻辑调用**，不能只靠栈顶或 token 比较；
- 多个 fiber 的 token 计数器独立，交错执行时难以判断 entry 属于谁。

已确认的不变量：

1. entry 必须由同一个逻辑调用创建和消费；
2. 挂起/恢复不能改变 entry 的归属；
3. 延迟调用必须在 entry 消失后得到稳定诊断，而不是误消费其他调用；
4. 嵌套调用必须 LIFO，但不能跨 fiber 误匹配。

已确认方向：**destination slot**，即调用点在自己的 frame 里拥有一个隐藏 out slot，callee 的 Return 只写入该 slot，`StoreBack` 再从 slot 写回位置。实现顺序为 AST 原型 → VM → JIT。

进展（已收尾）：

- 早期 destination slot 原型验证了调用者持有 out slot 与延迟调用诊断；
- 最终采用 §9 的 out token 方案：`function_def::out_token` 随 callable 传递，
  AST / VM / JIT 全部落地，返回值写入 caller-owned token slot，wrapper 退出时
  标记 `alive = false` 并检查 fills；多次 / 延迟调用有稳定诊断；
- 值所有权始终在调用者 frame，不依赖全局 token 栈或 frame 指针。

## 9. 统一调用路径的 out token 设计

进一步简化：token 可以随 **callable 本身** 传递，而不是走 TLS 或 frame 栈。

```text
inout_token { value_t **slot; bool alive; int fills; }

function_def { ...; std::shared_ptr<inout_token> out_token; }
```

流程：

1. wrapper 被调用时，调用点创建一个 token，slot 指向自己的隐藏 out slot；
2. token 短暂放在 fiber-local pending 字段；
3. wrapper lowering 用隐藏 builtin 取走它：
   - `_inout_token()`
   - `_inout_bind(fn, token)`
   - `_inout_finish(token)`
4. `_inout_bind` 返回一个 `fn` 的副本，副本的 `function_def` 携带 token；
5. 装饰器照常调用这个 forwarded callable；
6. hidden body 的 Return 读取当前 `function_def->out_token` 并写入 slot；
7. wrapper 退出时 `_inout_finish`：
   - `alive = false`；
   - `fills > 1` 报错。
8. 延迟调用看到 `alive == false`，稳定报错。

优点：

- 不需要每帧保存 destination mark；
- 不需要跨 frame unwind 恢复；
- token 随 callable 传播，装饰器无感知；
- 挂起时 token 由 function_def 持有。

仍需实现：

- 隐藏 `_inout` builtin 模块；
- VM CallMethod/Wrapper 的 token 交接；
- Return 从 `current_def_->out_token` 写回（AST / VM / JIT）；
- StoreBack 读取隐藏 slot；
- 测试。

## 10. 早先的 token 方案

VM 端口两次失败后的结论：destination 不能只靠 frame 指针或全局栈，需要一个显式的 out token。

```text
out_token {
    value_t **slot;   // caller frame 的隐藏 slot
    bool alive;
    int fills;
}
```

规则：

1. 调用点创建一个 token，slot 指向本 frame 的隐藏 slot；
2. token 通过 fiber-local 的 pending 字段交给 callee；
3. callee 在 frame 入口取走 pending token，存入 frame 字段（随 SavedVmState / JIT call_save 保存恢复）；
4. Return 若持有 token 且 alive：写入 slot，`++fills`；
5. StoreBack 消费 token：`fills > 1` 报错，`alive == false` 报错；
6. wrapper 在入口把 token 交给 forwarded body，退出时 `alive = false` 并检查 fills；
7. 延迟调用看到 `alive == false`，稳定报错；
8. 嵌套调用靠 token 身份匹配，而不是栈顶猜测。

这样：

- 值所有权始终在调用者 frame；
- 跨 frame 只需传 token；
- 挂起时 token 随 frame 保存；
- 多次/延迟调用可诊断；
- 不再需要 destination mark 的脆弱恢复。

实现顺序：

1. token 结构与 fiber-local pending；
2. VM frame 字段与 SavedVmState；
3. Return / StoreBack / CallMethod；
4. wrapper lowering（forwarded callable）；
5. JIT call_save 同步；
6. AST / VM / JIT 一致性测试。

## 11. 已决事项

1. `pop*` 通过 ref：先拒绝（文档化），后续按需新增 `std.inplace.pop_*`；不做 envelope 解包。
2. weak 写：只读，必须先升级。
3. set / heap / deque：保留写回。
4. `sort_in_place` / `unique_in_place` 分配优化：基准已完成并关闭；不再新增 `sort_unstable_in_place`。
5. 装饰器 `&self`：已支持（L1）。
