# 基础库抽取与引用所有权统一方案

状态：**方向已确定，尚未实施**

本文档记录后续代码组织与引用所有权方向，不改变当前已发布版本的语义。
基础库的目录名与命名空间在实施时确定，下文暂称基础库 / `ski::base`。

## 1. 背景

当前运行时处于引用计数逐步改造的过渡阶段：

- 已使用自定义 intrusive 引用计数的类型：
  - `function_def`
  - `upvalue_cell`
  - `string_storage`
  - `list_payload`
  - `dict_payload`
- 仍使用 `std::shared_ptr` / `std::weak_ptr` 的类型：
  - `scope_t`（`parent` / `current` / `global_scope` / `restore_stack` /
    `function_def::closure` / `all_scopes`）
  - `function_code`（`shared_ptr` + `enable_shared_from_this`）
  - `ref_object`、`task`、`worker_pool`、`db_pool`
  - `message_state`、`channel_state`、`thread_endpoint_state`、`mutex_state`
  - `deque_payload`、`heap_payload`、`set_payload` 及其节点
  - 部分类型约束、userdata/native owner 等

同时，同一个对象内部也可能出现混合成员引用，例如 `function_def` 本身是
intrusive 引用计数，但其 `code`、`closure`、`out_token` 成员仍使用
`std::shared_ptr`。

这种状态在迁移期可以接受，但不应成为长期代码风格。

## 2. 决策

### 2.1 基础库独立

将自定义数据结构、通用算法和基础内存/所有权设施抽取到独立基础库中，包括：

- `intrusive_ptr`、`intrusive_ref_counted`
- weak-aware 引用句柄与 `enable_intrusive_from_this`
- 自定义容器、内存池、`symbol_table` 等通用数据结构
- 不依赖解释器状态的通用算法
- 未来自定义 string 及其存储/视图类型

约束：

- 基础库不依赖 `interpreter / jit / builtins / runtime value_t`。
- 基础库应可独立编译、单测，并覆盖线程和生命周期测试。
- 上层只通过基础库 API 使用这些能力，不复制另一套实现。

### 2.2 同一功能层只保留一种所有权写法

- 内部运行时统一采用**支持 weak 引用的 intrusive 引用模型**：
  - 强引用使用统一 intrusive pointer
  - 弱引用使用配套 weak intrusive handle，不允许局部混入
    `std::weak_ptr`
  - 需要 `shared_from_this` 语义时使用基础库的 intrusive self/weak 设施
- 同一功能/应用层内不允许 `intrusive_ptr` 与 `std::shared_ptr` 并存。
- 裸指针仅作为非 owning view，并在接口中明确生命周期保证。
- 新类型默认使用基础库统一所有权模型，不再自行选择
  `std::shared_ptr`。

### 2.3 边界层例外

`std::shared_ptr` 只允许保留在明确的边界适配层：

- FFI / C ABI / 外部插件接口
- 必须与标准库或第三方库直接交互的 API
- 边界转换后立即进入内部统一类型

边界层使用的 `std::shared_ptr` 不得回渗到内部运行时接口。

### 2.4 自定义 string 按同一原则处理

未来如果引入自定义 string，必须作为基础库能力统一处理：

- 基础库提供值类型 string handle、非 owning string view、共享
  `string_storage`，以及 hash/compare/length/UTF-8 等基础操作。
- 内部应用层统一使用自定义 string，禁止在同一功能层混用
  `std::string` 与自定义 string。
- `std::string` 只用于 FFI、C ABI、文件系统/OS API、第三方库边界；边界显式
  转换。
- `string_storage` 使用基础库 intrusive 引用计数；需要 weak 观察时使用同一套
  weak-aware intrusive 机制。
- `string_view` 只作为非 owning view；跨 fiber 挂起、线程消息或异步回调时
  必须持有 string handle，不能保留裸 view/裸指针。
- 当前 `string_storage` 内遗留的 `std::shared_ptr<string_index>` 在自定义
  string 落地时一并收敛，避免基础类型内部继续混用所有权模型。

## 3. 编码约束

- 基础库统一提供工厂函数，例如 `make_intrusive<T>()`；禁止通过隐式 raw
  pointer 构造接管所有权。
- 禁止在同一模块内同时使用 `std::shared_ptr` 和自定义 intrusive pointer
  管理强引用。
- 弱引用必须与强引用来自同一套生命周期实现；禁止对 intrusive 类型保留裸
  weak 指针并依赖调用方保证生命周期。
- 旧标准库指针迁移时，不保留两套公开语义；必要时仅在边界做转换。
- 最终增加静态检查/白名单：内部
  `interpreter / jit / builtins / runtime` 默认禁止新增
  `std::shared_ptr` / `std::weak_ptr`，边界文件显式例外。

## 4. 迁移顺序

1. **完成基础库与 weak-aware intrusive 设计**
   - strong + weak 计数语义、析构时机、`expired`/`lock`
   - 并发、TSan、weak 过期与最后的释放竞态测试
   - `enable_intrusive_from_this` 语义

2. **迁移数据结构与容器内部 payload**
   - `deque_payload`、`heap_payload`、`set_payload`
   - 类型约束及其他纯数据对象

3. **迁移 `scope_t` 与 `function_code`**
   - `scope_t`：`all_scopes` weak registry、GC 扫描/清理、
     `prune_scopes`、fiber `adopt_scopes`
   - `function_code`：`enable_shared_from_this`、lazy compile、缓存生命周期

4. **迁移线程与任务状态**
   - `ref_object`、`task`、`worker_pool`、`db_pool`
   - `message_state`、`channel_state`、线程句柄与 mutex registry

5. **收敛自定义 string 与边界转换**
   - 基础库 string / view / storage
   - 替换 `string_value_t`/`string_storage` 内部路径
   - 覆盖 COW、dict key hash/equality、序列化、线程传输、FFI 边界

每一步独立验证和提交，不把多类生命周期语义一次性混合改动。

## 5. 非目标

- 不改变现有值语义、COW、只读语义或线程/GC 可观察行为。
- 不把 GC 改成 tracing/moving/分代 GC；作用域环收集仍沿用现有机制。
- 不要求所有标准库容器立即替换；仅统一内部所有权和基础库抽取边界。
- 不在本方向下顺带改变公开 API 命名或语言语法。

## 6. 验收标准

- 基础库可独立构建和测试，内部实现不依赖 VM/解释器。
- 内部功能层中同一生命周期问题只存在一种写法。
- 不再出现内部模块新增 `std::shared_ptr` / `std::weak_ptr`。
- `scope_t`、`function_code`、ref/task/thread 状态迁移后的
  GC、fiber、线程、JIT/AOT/FFI 测试与 sanitizer 通过。
- 自定义 string 落地时，内部不存在并行的 `std::string` 路径。

## 附：`scope_t` 评估结论

在 WSL x86_64 / GCC 15 / libstdc++ / Release 下测得：

- `sizeof(scope_t) = 136` 字节；`std::make_shared<scope_t>()` 一次分配
  152 字节，控制块约 16 字节。
- `key_eq_20000` 中约 260,125 次 scope 创建，scope 生命周期约占 4–5%
  cycles；`closure_hold_50000` 中约 50,000 个 scope 同时存活，RSS 约
  65.9 MB。
- `std::shared_ptr` 与嵌入式 strong+weak 自定义 intrusive 的微基准对比中，
  自定义双计数版本反而慢约 0–14%；weak lock 虽更快（约 5.1 ns -> 3.1 ns），
  但现有负载中 weak lock 次数很少。
- 最优的 strong-only intrusive + GC 管理 raw weak registry 预期可让 scope
  路径快约 6–9%，折算到实际总耗时约 **0.2–0.4%**；在 scope 密集存活的
  场景，内存可节省约 **2–3% RSS**，普通场景更低。

因此 `scope_t` 的 intrusive + weak 改造主要收益是**所有权模型统一和长期
一致性**，不是当前的首要性能优化；实施前仍需先完成通用 weak-aware
intrusive 设计，并确认 scope/closure 的线程与 fiber 归属约束。
