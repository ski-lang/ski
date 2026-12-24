# GPU 后端与统一 Tensor Backend 接口实现计划

状态：**规划中；G0/G0.5 接口骨架已实现（CPU-only）**。CPU 仍是默认且唯一的必需后端；GPU 为可选加速设备后端。
本计划与 [`tensor-interface-plan.md`](tensor-interface-plan.md)、[`tensor-plugin-plan.md`](tensor-plugin-plan.md)、
[`backends.md`](backends.md) 配套；落地后需同步修正后两者中“CUDA 走 op 插件 ABI”的旧描述。

实施状态（2026-12-24）：G0/G0.5 的公开查询/选择接口已落地：`device` / `devices` /
`to_device` / `cpu` / `synchronize`、`backend_providers` / `resolve_backend`、
device 作用域的 backend override、构造函数可选 `device` 参数；无 CUDA 构建下
`devices()` 返回 `["cpu"]`，CUDA provider 报告不可用，跨设备操作返回
`tensor.device_unavailable` / `tensor.device_mismatch` / `tensor.invalid_device`。
设备表示已泛化为 provider + index（不再在 storage/解析层硬编码 CUDA）；
`backends/common/include/ski_device_backend.h` 定义所有 device backend 共用的
纯 C ABI 骨架。CUDA 子项目骨架已可在 MSVC + CUDA Toolkit 下独立构建，
设备数据面与 kernel 从 G1 开始实现。T5 内部前置已落地：`tensor_storage` 改用
`tensor_buffer`（device/nbytes/owner/readonly），host-only 访问收口到
`host_bytes()`/`host_writable()`；`backends/common/include/ski_tensor_view.h`
定义 `ski_tensor_view`，并由 `ski_tensor_api.view()` 提供借用视图，设备 buffer
不隐式同步。

## 1. 目标与原则

目标：

- 保持同一套 `tensor` 值类型和 `std.tensor` / `std.linalg` API；
- 设备是 tensor 值的一部分：`"cpu"` / `"cuda:N"`；
- 通过统一的 backend provider 模型管理 `native`、`openblas`、`cuda`；
- 显式设备边界：跨设备运算报错，只有显式传输改变设备；
- 提供可查询的设备、provider、最终解析实现接口；
- GPU 后端完全可选，`SKI_ENABLE_CUDA=OFF` 时 CPU 构建和行为不变。

原则：

```text
值语义：row-major 逻辑布局、COW、shape/dtype/stride 规则不变
分派：设备来自 tensor 值；backend 只选择该设备上的实现
传输：to_device / cpu 显式触发，不做隐式 H2D/D2H
回退：GPU 未实现的操作报错，不静默回退 CPU
依赖：默认构建不依赖 CUDA 头文件、库或驱动
ABI：现有 CPU op 插件 ABI 保持兼容；设备后端需要独立的扩展层
边界：解释器核心保持通用/厂商中立；GPU 后端作为可选解释器/runtime device backend 插件动态加载，
      允许直接接入 tensor storage/stream 以换取高效协作（工程妥协）；公开 API 不暴露 vendor 专用接口
```

非目标（本计划内不做）：

- `GpuTensor` 或 `std.tensor.gpu` 等分叉类型/模块；
- 隐式跨设备传输、隐式 CPU fallback；
- 自动微分规则重写；
- Metal / HIP 的具体实现（只预留设备抽象）；
- 分布式通信、CUDA graph、多机能力。

## 2. 统一接口设计

### 2.1 概念分层

```text
tensor 值
  device: "cpu" | "cuda:N"          // 数据所在位置，显式传输改变
  shape / dtype / strides / COW     // 与设备无关

backend provider                     // 运算实现提供者
  native   (host,   cpu)
  openblas (host,   cpu)
  cuda     (device, cuda:N)
  未来 metal / hip (device)

实现 id = provider.op
  native.matmul / openblas.matmul / cuda.matmul
```

`cuda:0` 是**设备**，不是 backend；cuBLAS 是 `cuda` provider 的内部实现，不单独暴露。

### 2.2 公开 API

设备与传输：

```text
std.tensor.devices()                         -> list[string]
std.tensor.device(t)                         -> string
std.tensor.to_device(t, device)              -> tensor
std.tensor.cpu(t)                            -> tensor
std.tensor.synchronize(t)
```

构造入口增加可选末尾参数 `device = "cpu"`：

```text
tensor.zeros(shape, dtype = "f64", device = "cpu")        -> tensor
tensor.full(shape, value, dtype = "f64", device = "cpu")  -> tensor
tensor.from_list(values, dtype = "f64", device = "cpu")   -> tensor
```

后端与查询：

```text
std.tensor.backend_providers()                    -> list[dict]
std.tensor.plugin_load(path_or_name)              -> string
std.tensor.plugin_unload(name)                    -> bool

std.tensor.set_backend(op, impl[, options])       -> string
std.tensor.clear_backend(op[, options])           -> bool
std.tensor.backend(op[, options])                 -> string | null
std.tensor.resolve_backend(op[, options])         -> string | null
std.tensor.backends()                             -> list[dict]
```

`options`：

```text
{
  "device": "cpu" | "cuda" | "cuda:0",
  "dtype": std.tensor.DType.F32
}
```

约定：

- 省略 `device` 默认 `"cpu"`，与现有 `set_backend("matmul", "openblas.matmul")`
  完全兼容；
- `set_backend` 只改变实现选择，不改变设备、不触发传输；
- `backend()` 查询显式 override；`resolve_backend()` 查询最终生效实现；
- `resolve_backend()` 在设备合法但无对应 kernel 时返回 `null`；
- `devices()` 只返回具体设备，始终包含 `"cpu"`，不返回 `"cuda"` 通配符；
- `device(t)` 与 `to_device` 结果规范化为具体设备字符串；
- `to_device(t, "cuda")` 解析为第一个可用 CUDA 设备（通常 `"cuda:0"`），
  无设备时返回 `tensor.device_unavailable`；
- 同设备 `to_device` / `cpu(cpu_tensor)` 返回同一 tensor（共享 storage），不复制。

`BackendInfo`：

```text
{
  "name": "cuda",
  "kind": "device",           // "host" | "device"
  "registered": true,
  "available": true,
  "reason": null,
  "devices": ["cuda:0"],
  "ops": ["add", "matmul"]
}
```

- 未启用 CUDA 构建时保留元数据项，`registered=false`、`available=false`、
  `reason="built without SKI_ENABLE_CUDA"`；
- 启用构建但无设备/驱动失败时 `available=false`，给出 `reason`；
- 只有 `available=true` 的设备才会出现在 `devices()` 中；
- 查询不分配 tensor、不执行 kernel、不等待流；不主动加载未加载插件。

### 2.3 解析优先级

```text
resolve(op, device, dtype):
  1. (op, device exact, dtype exact)
  2. (op, device exact, generic dtype)
  3. (op, device family, dtype exact)
  4. (op, device family, generic dtype)
  5. 该设备/op/dtype 的默认 provider
  6. 无实现 -> tensor.op_unsupported
```

- CPU override 不会作用于 CUDA tensor；
- CUDA tensor 不会因存在 OpenBLAS override 而回退 CPU；
- 元数据操作不解析 backend、不同步；
- `get` / `to_list` / `print` / `==` / `all_close` / `to_bytes` 等 host 观察
  操作内部同步到可用数据；
- 跨线程发送 tensor 前需同步（或按 Message 协议转移），G6 再做基于 event
  的异步交接。

### 2.4 统一内部接口

新增统一 provider 注册表（拟 `src/runtime/tensor_backend.h/.cpp`）：

```cpp
enum tensor_backend_kind {
    TENSOR_BACKEND_HOST,
    TENSOR_BACKEND_DEVICE
};

struct tensor_backend_provider {
    std::string name;
    tensor_backend_kind kind;
    std::vector<std::string> device_patterns;
    std::uint32_t capabilities; // OPS | DEVICE_MEMORY | STREAMS | EVENTS | ASYNC
    std::uint32_t priority;

    tensor_kernel_ptr (*resolve)(const char *op,
                                 const char *device,
                                 const char *dtype,
                                 const tensor_op_options &options);
    const tensor_device_ops *device_ops;
};
```

所有 kernel 共用调用结构：

```cpp
struct tensor_kernel_call {
    const tensor_storage *inputs[];
    tensor_storage *outputs[];
    std::string device;
    stream_handle stream;       // host 为 null
    tensor_op_options options;
};
```

- `native` / `openblas`：只实现 `resolve + kernel`，`device_ops = nullptr`；
- `cuda`：实现 `resolve + kernel` 与 `device_ops`（分配、释放、拷贝、pinned
  staging、stream、event、同步）；
- 现有 `ski_tensor_plugin` 通过 host 适配器包装为 provider，不破坏旧 ABI；
- 设备后端如以动态库提供，使用新的版本化 backend ABI，不复用 host-op
  插件的 `data` 指针假设。

### 2.5 统一错误 kind

| kind | 触发 |
| --- | --- |
| `tensor.invalid_device` | 设备/options 格式非法 |
| `tensor.device_unavailable` | 未启用 CUDA 或请求设备不存在/驱动初始化失败 |
| `tensor.device_mismatch` | 操作数设备不一致；provider 不支持目标设备 |
| `tensor.op_unsupported` | 该 `(op, device, dtype)` 无可用 kernel |
| `tensor.device_error` | 运行时拷贝/内核/同步错误 |

保留现有 `tensor.*` 校验错误和 `tensor.plugin_*` / `tensor.op_*` /
`tensor.abi_mismatch` 语义。

## 3. 分阶段实现

执行顺序：`G0 -> G1` 为硬前提；`G2 -> G3` 是最早收益点；`G4 -> G5`；
`G6 -> G7` 可在有性能需求时推进。每个阶段独立提交并通过对应 CPU 回归。

### G0：设备抽象、统一 provider 注册表与查询

范围：

- 设备字符串解析/规范化/校验：`"cpu"`、`"cuda"`、`"cuda:N"`；
- `tensor_storage` 增加设备字段（CPU 路径保持默认）；
- 建立统一 backend provider 注册表、override 按 `(op, device, dtype)` 存储；
- 实现查询 API：`devices()`、`device()`、`backend_providers()`、
  `resolve_backend()`；扩展 `set_backend/clear_backend/backend/backends` 支持
  `device` 选项并保留旧默认 `"cpu"`；
- 现有 OpenBLAS 插件适配为 host provider；
- 新增错误 kind 与参数校验；
- CUDA 子项目保持独立 MSVC+nvcc 构建，主构建不依赖 CUDA 工具链；
- 文档更新：`docs/stdlib.md`、`docs/backends.md`、`docs/architecture.md`
  （如涉及）、`tools/check_docs_sync.py` 对应表。

拟触达文件：

- 新增：`src/runtime/tensor_backend.h/.cpp`（provider/解析/查询）；
- 修改：`src/runtime/tensor.h/.cpp`、`tensor_core.cpp`、`tensor_ops.cpp`、
  `tensor_linalg.cpp`、`tensor_kernels.cpp`；
- 修改：`src/runtime/tensor_op.h/.cpp`、`tensor_plugin.cpp`；
- 修改：`src/runtime/builtin_ids.h`、`src/builtins/builtins_tensor*.cpp`、
  `builtins.cpp`、`src/interpreter/builtin_registry.cpp`、
  `src/interpreter/typecheck_builtin_types.cpp`；
- 测试：`tests/ski/tensor_plugin.ski`、新增 `tests/ski/tensor_backend.ski`。

关键点：

- 现有 `tensor_storage::data` / `bytes()` 的直接访问集中改为 buffer/accessor；
  CPU 访问成功，GPU 访问不得静默同步，必须由调用层显式拷贝；
- 空 tensor、视图、slice、transpose、reshape、COW 仍保留设备字段；
- `set_backend` 校验目标 provider 支持所选设备，非法返回
  `tensor.device_mismatch` / `tensor.op_unknown`。

验收：

- `SKI_ENABLE_CUDA=OFF` 构建不引入 CUDA 头文件/库/符号；
- 现有 CPU 脚本、OpenBLAS 插件测试零改动通过；
- `devices()` 返回 `["cpu"]`；`backend_providers()` 报告 `native`，CUDA 为
  `registered=false, available=false`；
- `set_backend(..., {"device":"cuda:0"})` 在无 CUDA 时被明确拒绝；
- 现有 `set_backend("matmul", "openblas.matmul")` 等价于 CPU 默认作用域；
- `check_docs_sync.py` 通过。

### G1：显式设备传输与同步（CUDA 最小可用）

范围：

- `backends/cuda` 子项目实现 device alloc/free、H2D/D2H 拷贝与 stream/synchronize；
- `tensor_storage` buffer 抽象与 `bytes()` 访问收口（特殊 deleter/device buffer）；
- `tensor.to_device` / `tensor.cpu` / `tensor.device` / `tensor.synchronize`；
- `zeros` / `full` / `from_list` 支持 `device` 参数，GPU 上可直接分配；
- 视图元数据操作留在 GPU；`contiguous` / `copy` 至少支持设备内拷贝；
- host 观察操作同步：`get` / `to_list` / `print` / `==` / `all_close` /
  `to_bytes`；
- 跨线程 tensor 传输规则：先同步再发送，或发送时复制到独立 storage；
- 线程/流归属：默认每个线程一条 stream；跨线程使用交接到 G6 完善；
- 未注册 GPU kernel 的操作返回 `tensor.op_unsupported`，不隐式回退。

拟触达文件：

- 新增独立子项目目录 `backends/cuda/`（MSVC + nvcc CMake 项目，产物
  `ski_cuda_backend.dll`，所有 device backend 共用纯 C ABI 头
  `backends/common/include/ski_device_backend.h`，导出统一入口
  `ski_device_backend_descriptor`）；主程序侧新增动态加载与适配：
  `src/runtime/tensor_cuda_backend.h/.cpp`、`src/runtime/tensor_cuda.cpp`；
  主程序不 include CUDA 头文件、不静态链接 CUDA；
- 修改：`tensor.h/.cpp` 及所有 `bytes()` 访问点、`value_ops.cpp`、
  `valuetype.cpp`、`thread_transfer_codec.cpp`、`builtins_tensor_storage.cpp`；
- 主构建增加加载配置/开关（如 `SKI_ENABLE_CUDA` / `SKI_CUDA_BACKEND_DLL`），不静态链接 CUDA；
  `backends/cuda` 独立使用 MSVC+nvcc 与 `CUDAToolkit` 构建；
- 测试：新增 `tests/ski/tensor_device.ski`、`tests/test_tensor_device.cpp`。

验收：

- 无 GPU 时 `to_device("cuda")` 返回 `tensor.device_unavailable`，message 区分
  未构建/无设备；
- 有 GPU 时：`zeros(..., device="cuda:0")`、`to_device`、`cpu` 往返数值一致；
- 同设备传输保持共享 storage；跨设备返回新 dense contiguous tensor；
- 所有操作数设备不一致时报 `tensor.device_mismatch`；
- 元数据操作不触发同步，host 观察操作结果正确；
- storage 在 GC/任意线程释放时能正确切回设备，无泄漏/崩溃（ASan/LSan 或
  compute-sanitizer 可用时）。

### G2：逐元素与 dtype 转换 CUDA kernel

范围：

- CUDA kernel：`add` / `sub` / `mul` / `div` / `neg` / `scale` / `clamp` /
  `abs` 及已纳入 `tensor_ops` 的逐元素一元运算；
- 支持 `astype`、`fill`、`set` 所需的设备路径；
- 连续快路径 + strided 通用路径（或显式连续化，但不得回退 CPU）；
- 与 CPU kernel 相同的 dtype 规则、整数溢出/除零语义和错误 kind；
- 差分测试框架：同一输入在 CPU 与 CUDA 上比较，按 op 明确精确/容差契约；
- 编译参数固定 FMA/舍入行为或记录容差，避免测试漂移。

验收：

- 覆盖 f32/f64/i32/i64 及已有整数/低精度 dtype 的支持矩阵明确；
- 连续、非连续视图、空 tensor、尾部/奇数长度正确；
- dtype_mismatch / shape_mismatch / overflow 等错误映射与 CPU 一致；
- 不支持的 dtype 返回 `tensor.op_unsupported`，不静默转换；
- 差分测试在 GPU runner 通过，无 GPU runner 自动跳过 GPU 部分。

### G3：matmul 与 cuBLAS

范围：

- `cuda.matmul`（含现有 `tensor.matmul` / `bmm` 等公开入口的适配）；
- f32/f64 优先，支持 batch / 非方阵 / 空维度；
- row-major 通过交换 A/B 与 cuBLAS transpose 参数适配，结果逻辑布局不变；
- 每线程 cuBLAS handle 与 stream 绑定，workspace 管理；
- 非连续输入显式连续化并文档说明内部复制；
- 非确定性算法在文档声明；测试使用容差并注明无法逐位比较的范围；
- 性能基准：小/中/大矩阵相对 CPU（日志/报告，不作为 CI 硬失败）。

验收：

- 与 CPU 参考 / 朴素三重循环在容差内一致；边界 shape 和错误 kind 正确；
- 不修改输入；COW 下输出独立；同设备视图语义正确；
- GPU 上 `matmul` 的 resolve 结果为 `cuda.matmul`；
- CPU OpenBLAS override 不影响 CUDA matmul；
- `SKI_ENABLE_CUDA=OFF` 时该实现不存在且 CPU 基准无回归。

### G4：归约、归一化与量化热点

范围：

- `sum` / `mean` / `min` / `max`、`sum_squares` / `max_abs`；
- softmax、`layer_norm`、`rms_norm`（含现有 fused 变体）；
- 量化/反量化热点；
- 与现有 CPU 算法（P1/F1/F3 的累加顺序、eps、dtype 规则）对齐；
- 归约确定性策略固定（固定树/分块顺序或文档声明结果差异范围）。

验收：

- 各热点在 GPU 上与 CPU 参考满足约定容差；
- 空维度、非连续、含 NaN/Inf、极端值行为与 CPU 一致；
- 精度测试覆盖 f32/f64 及量化 dtype；
- 错误 kind 不新增未文档化名称。

### G5：Attention CUDA 内核

范围：

- 复现阶段 A 的 attention 设计：按块 tiling、online softmax、mask/bias、
  causal offset、GQA/MQA 适配；
- 先 forward，再 backward（若现有 CPU/api 已暴露 backward）；
- 与 CPU attention / attention_backward 数值对齐；
- 内存占用与序列长度边界检查，头维度/dtype 支持矩阵明确；
- 性能基准记录。

验收：

- 随机、mask、causal、bias、GQA 组合与 CPU 参考在容差内一致；
- 长序列稳定（softmax 不溢出），空/单 token 边界正确；
- 不支持的头维度或 dtype 明确报 `tensor.op_unsupported`；
- CUDA 不可用时测试自动跳过，CPU 套件不受影响。

### G6：与 fiber / task 协同

范围：

- 设备操作完成事件接入事件循环；
- `*_async` 返回 `task[T]`，等待时让出 fiber，不阻塞事件循环线程；
- GPU stream 与线程上下文绑定；跨线程使用 event/显式同步协议；
- 同步 API 行为不变：返回时数据可用，或按现有语义等待；
- 异步错误在 await 处按 `tensor.*` 结构化返回；
- 跨线程 Message / channel 发送 GPU tensor 的规则：
  同线程先同步，跨线程通过 event 转移或复制。

验收：

- 异步 matmul / 逐元素可与其它 task I/O 并发，fiber 等待可调度；
- 取消/未等待 task 的 storage 生命周期正确，无 use-after-free；
- 多线程共享设备资源无竞争（TSan 对 CPU 调度路径、设备测试对 CUDA）；
- `launch` / `await` 语义遵循现有 `*_async` 规则，无新增语言特性。

### G7：内存管理与每线程 stream 优化

范围：

- CUDA 缓存分配器（按设备/流、size class、事件同步复用）；
- pinned host buffer 池；
- 每线程 stream 缓存与清理策略；
- 可选内存诊断接口/统计（若加入需文档化，不改变核心 API）；
- 减少分配抖动与 `cudaFree` 同步开销。

验收：

- 重复小算子/小矩阵性能优于直接分配基线；
- 异步复用不发生跨流覆盖（compute-sanitizer / 压力测试）；
- 进程退出、GC 回收、插件卸载、设备重置路径无泄漏/崩溃；
- 可配置上限或关闭缓存以控制显存占用；文档说明。

## 4. 测试与 CI 矩阵

### 4.1 测试分层

- `tests/test_tensor_kernels.cpp`：CPU 标量/SIMD 回归保持；
- 新增 `tests/test_tensor_cuda*.cpp` / `.cu`：GPU 差分、边界、错误、内存；
- `tests/ski/tensor_backend.ski`：查询/override/解析/错误 kind；
- `tests/ski/tensor_device.ski`：device/传输/同步/工厂设备参数；
- `tests/ski/tensor_gpu.ski`：GPU 端到端语义（无 GPU 跳过）；
- 现有 `tests/ski/tensor.ski`、`linalg.ski`、`openblas_plugin.ski` 保持全通过。

### 4.2 CI 策略

- 无 GPU runner：`SKI_ENABLE_CUDA=OFF` 全量 CPU 测试；另跑一次
  `SKI_ENABLE_CUDA=ON` 编译检查（如工具链可用）但不跑 GPU 用例；
- GPU runner：`devices()` 包含 `"cuda:0"` 时运行 GPU 套件；
- 用能力查询跳过，不用构建宏或异常探测；
- 向量化/线程矩阵保持：`SKI_SIMD=OFF`、`SKI_SIMD_LEVEL=scalar|avx2`、
  AST/VM/JIT、ASan/UBSan/LSan/TSan（CPU 路径）；
- GPU 可用时额外运行 compute-sanitizer（按 runner 能力）；
- 文档同步：`tools/check_docs_sync.py`。

## 5. 跨切面约束

- **序列化**：`to_bytes` 前必须同步到 host；序列化格式只包含 host 字节，
  不包含设备句柄；
- **线程/通道**：设备指针只由所有者线程/流使用；跨线程按 Message 协议显式
  同步/转移，不在析构时假设线程归属；
- **析构**：GPU storage deleter 可能在 GC/任意线程执行，需保存设备 id 并
  切换后再释放/归还缓存池；
- **确定性**：CPU 路径保持精确测试；cuBLAS 部分算法非确定性需文档声明，
  GPU 测试按 op 定义容差；不因 GPU 引入改变 CPU 默认行为；
- **扩展性**：provider 接口不硬编码 CUDA，后续 Metal/HIP 只新增 device
  provider 与 kernel 表；
- **兼容性**：现有 `ski_tensor_plugin` ABI 不变；旧插件适配为
  `kind=host, devices=["cpu"]` 的 provider；`set_backend` 省略 `device` 仍为
  `"cpu"`。

## 6. 风险与应对

| 风险 | 应对 |
| --- | --- |
| `tensor_storage::data` 直接访问散落各处 | G0 先集中 buffer/accessor，CPU 行为不变；逐阶段替换并加 host-only 断言 |
| GPU 操作静默回退 CPU | 分派层显式检查 device；未实现即 `tensor.op_unsupported` |
| CUDA 构建污染 CPU/默认构建 | `SKI_ENABLE_CUDA=OFF` 零 CUDA 依赖；条件编译隔离；CI 构建验证 |
| 视图/COW 与设备指针冲突 | 视图只共享 storage；写入生成新 storage；异步写入只在拥有唯一输出时 |
| 整数/错误语义漂移 | 每个 GPU kernel 保留 CPU 参考，差分测试与错误 kind 对照 |
| cuBLAS 非确定性导致测试抖动 | 明确容差和算法声明；必要时固定算法/模式；不承诺逐位一致 |
| 析构/卸载线程不安全 | deleter 记录设备并安全切换；provider 卸载检查活跃 storage/stream/task |
| 异步生命周期 use-after-free | 输出 storage 由 task 持有；事件/stream 完成前不释放；压力测试 |
| 显存抖动/泄漏 | G7 缓存分配器与 pinned 池；可关闭；压力与 sanitizer 测试 |

## 7. 交付顺序与阶段门槛

```text
G0 设备抽象 + provider/查询
  -> G1 显式传输与同步（CPU 全回归 + 无 GPU 错误路径）
  -> G2 逐元素 kernel（差分测试通过）
  -> G3 matmul/cuBLAS（最早性能收益）
  -> G4 归约/归一化/量化
  -> G5 attention
  -> G6 fiber/async 协同
  -> G7 缓存分配器/每线程 stream
```

每个阶段完成条件：

- 功能与文档同步提交；
- 对应原生/脚本测试与错误 kind 覆盖；
- `SKI_ENABLE_CUDA=OFF` CPU 测试矩阵无回归；
- 新增公开 API 已登记到 builtin registry、静态签名与 `docs/stdlib.md`；
- 无未处理设备字段的 switch/GC/序列化/线程路径。
