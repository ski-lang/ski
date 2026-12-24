# Tensor 通用接口补全计划（规划中，暂不执行）

状态：**T0/T1/T2/T3/T4/T5 已实现（2026-12-24）；T6 暂不执行**。
本计划补齐后续媒体、图形学、`std.mesh` 与 GPU/device backend 都能复用的 **tensor 通用低层接口**。
`resize`、FFT/STFT、颜色转换、mesh 拓扑、BVH 等具体算法继续留在对应 std 包或第三方插件中，
不向 tensor 核心堆积业务算法。

实施状态：

- T0：`tensor.from_raw_bytes(bytes, shape[, dtype])` / `tensor.to_raw_bytes(t)` 已实现，
  首版为拷贝式 dense row-major raw bytes（不带 options/零拷贝）；
- T1：`eq/ne/lt/le/gt/ge`、`logical_and/or/not`、`isnan/isinf/isfinite` 已实现，
  统一返回 `u8` mask（0/1）；比较要求同 shape/dtype 且不支持 complex；连续 f32/f64
  比较、逻辑与浮点分类，以及连续 u8 mask 的逻辑运算走 AVX2/NEON SIMD（非连续视图和
  其他 dtype 走标量参考）；
- T2：`floor/ceil/round/trunc/sign`、`minimum/maximum`、`reciprocal/rsqrt/exp2/log2/log10`、
  `fmod/remainder` 已实现；round 为 half-away-from-zero，minimum/maximum 传播 NaN，
  fmod/remainder/倒数类函数只接受浮点 dtype；连续 f32/f64 的
  floor/ceil/round/trunc/sign、minimum/maximum、reciprocal/rsqrt/exp2/log2/log10
  走 AVX2/NEON SIMD（非连续视图和其他 dtype 走标量参考），fmod/remainder 保持标量；
- T4：`pad`（constant/reflect/replicate）、`flip`、`roll`、`tile`、`stack`、`unbind`
  已实现；前五者返回新 dense tensor，`unbind` 返回共享视图列表；
- T3：`nonzero`、`masked_select`、`scatter/scatter_add/index_put`（flat 或坐标索引）、
  `unique`、`searchsorted`、`any/all/prod/count_nonzero` 已实现；`nonzero` 返回
  `[N, rank]` i64 坐标（rank 0 为 `[N, 0]`），索引重复按输入顺序处理；连续 f32/f64
  的 any/all/count_nonzero 全量及任意轴归约、连续 u8 的全量及末轴归约走 AVX2/NEON
  SIMD（非连续视图和其他 dtype 走标量参考）；
- T5：`tensor_storage` 改用 `tensor_buffer`（nbytes、device、owner、readonly、
  host/device 指针）替代直接的 `shared_ptr<vector<uint64_t>>`；host-only 访问统一经
  `host_bytes()`/`host_writable()`，设备 buffer 不隐式同步；新增跨插件/后端
  `ski_tensor_view` 纯 C 描述（dtype/rank/shape/strides/offset/nbytes/provider/
  device_index/flags/data/buffer_handle），`ski_tensor_api` 追加向后兼容的 `view()`
  （`api->size` 保护），host 观察操作对非 host storage 返回 `tensor.device_unavailable`；
  CPU 构建无法分配设备 buffer，G1 接入实际设备同步与 kernel；
- T6 仍未实现，保持规划状态。

相关文档：

- [`tensor-plan.md`](tensor-plan.md)：tensor 值语义、存储、视图和既有 API；
- [`gpu-backend-plan.md`](gpu-backend-plan.md)：G0/G0.5 设备接口与 G1+ device backend；
- [`media-plan.md`](media-plan.md)：图像/音频基础算法与第三方 codec 边界；
- [`graphics-plan.md`](graphics-plan.md)：图形学基础算法；
- [`mesh-plan.md`](mesh-plan.md)：3D 网格数据模型与基础处理；
- [`architecture.md`](architecture.md)：std 分层和插件边界。

## 1. 目标与原则

目标：

- 补齐媒体、图形学、mesh 共同需要的通用数值/索引/layout/裸 buffer 接口；
- 所有新接口保持 COW 值语义、显式 dtype/shape 规则、统一错误 kind 和 CPU 参考；
- 先 CPU 标量/SIMD 实现，后续可按 `ski_device_backend` 扩展 GPU kernel；
- 不破坏现有 `std.tensor` API、插件 ABI（`ski_tensor_plugin`）和 CPU 默认路径。

原则：

```text
通用性：只进入多个上层场景都需要的基础原语
显式性：shape/dtype/axis/mask/layout 约定显式，不做隐式布局或跨设备转换
COW：写入返回新值；原地变体与现有 `_assign` 规则一致
设备：新增接口必须遵守 device 规则；to_raw_bytes 等 host 观察操作需同步
类型：优先复用现有 dtype；不因媒体需求盲目扩 dtype 矩阵
边界：具体业务算法、codec、GPU vendor API 不进入 tensor
```

## 2. 接口缺口总览

| 类别 | 当前状态 | 缺口 | 主要使用方 |
| --- | --- | --- | --- |
| 原始 buffer | 只有 `SKTN` 容器格式 `from_bytes` / `to_bytes` | `from_raw_bytes` / `to_raw_bytes` | 媒体、mesh、第三方 native plugin |
| 比较/逻辑/mask | 只有标量 `equal` / `all_close`、`where` | 逐元素比较、逻辑运算、mask dtype 约定 | 媒体、mesh、图形学 |
| 逐元素数学 | 基础 `abs/sqrt/exp/log/tanh/sin/cos/pow/atan2` | 取整、符号、逐元素 min/max、倒数/rsqrt、log2/log10 等 | 媒体、mesh、图形学 |
| 索引/散射 | 有 `gather/take/sort/argsort/top_k` | `nonzero`、`masked_select`、`scatter`/`scatter_add`、`unique`、`searchsorted` | mesh 焊接/索引重排、媒体采样 |
| 通用 layout | 有 `slice/transpose/permute/reshape/broadcast_to` | generic `pad`、`flip`、`roll`、`tile`、`stack`、`unbind` | 媒体、mesh、图形学 |
| 归约 | 有 sum/mean/min/max/arg* | `any/all/prod/count_nonzero`，可选 `std/var` | mask、网格校验、统计 |
| device/storage | G0/G0.5 查询/传输接口 | storage buffer 抽象、跨插件 tensor view C ABI、异步/stream 接口 | GPU G1/G6、媒体/device kernel |

## 3. 设计约定

### 3.1 Mask dtype

第一阶段不新增 `bool` tensor dtype，统一约定：

- 逐元素比较、`logical_*`、`isnan/isinf/isfinite` 返回 `u8` tensor；
- 结果值为 `0` / `1`；
- `where`、`masked_select`、`any` / `all` 等接受 mask tensor，非零为 true；
- 后续如果出现强需求，再评估独立 `bool` dtype，不作为本计划前置。

理由：`u8` 已有存储、插件 ABI、视图、归约和 SIMD 基础，避免扩展 dtype 矩阵和插件 ABI；
mask 语义在文档和测试中固定。

### 3.2 规则一致性

- shape/dtype 校验、整数溢出、复杂 dtype、空 tensor 行为沿用现有 tensor 规则；
- 逐元素二元运算默认要求 shape 相同（显式 `broadcast_to` 之后再运算，不做隐式 broadcast）；
- 索引类接口返回/接受整数 dtype，默认索引 dtype 需在实现前冻结（建议使用 `i64` 作为通用索引，
  与现有 `take` / `gather` 规则对齐）；
- 所有新接口保留标量/SIMD CPU 参考，测试可强制 `SKI_SIMD_LEVEL=scalar` 对照；
- 不支持 `(op, device, dtype)` 时明确返回 `tensor.op_unsupported` / 现有 dtype 错误，不隐式回退。

## 4. 阶段规划

### T0：裸 buffer 接口（P0，媒体/mesh/plugin 公共前置）

API 草案：

```text
tensor.from_raw_bytes(bytes, shape, dtype = F64[, options]) -> tensor
tensor.to_raw_bytes(t[, options])                           -> bytes
```

语义：

- `from_raw_bytes`：按给定 shape/dtype 解释裸 bytes，默认生成新的 dense contiguous CPU tensor；
  - 校验 `len(bytes) == numel(shape) * itemsize(dtype)`；
  - 默认拷贝；字节序/offset/stride/零拷贝 view 选项是否进入第一版在实现前冻结；
  - 与 `SKTN` 容器格式的 `from_bytes` / `to_bytes` 严格区分；
- `to_raw_bytes`：输出逻辑 row-major 连续字节；
  - 非连续 view 输出 dense 逻辑字节（不直接暴露 stride padding）；
  - 设备 tensor 必须先同步/传输到 host 再输出；同步规则与 `to_bytes` 一致；
- 首版不暴露可写外部内存或零拷贝生命周期；需要时通过后续独立 API/插件 ABI 设计。

验收：

- 与 `SKTN` 混用不串格式；shape/dtype/长度错误有明确错误 kind；
- round-trip、offset/stride 视图、空 tensor、非字符/多字节 dtype、u8/i16/f32/f64 测试；
- `from_raw_bytes` 大 buffer 不经过 `from_list`；
- 设备路径（G1 后）同步后输出正确。

### T1：比较、逻辑与 mask（P0）

API 草案：

```text
tensor.eq(a, b) / ne / lt / le / gt / ge -> tensor       # mask: u8
tensor.logical_and(a, b) / logical_or / logical_not       # mask: u8
tensor.isnan(t) / isinf(t) / isfinite(t)                 # mask: u8
```

语义：

- 数值比较要求 a/b shape、dtype 一致（或后续明确允许的数值比较提升规则）；
- 输出 u8 mask，0/1；非有限值比较行为与 IEEE 一致（NaN 比较为 false，`ne` 为 true）；
- 逻辑运算把非零视为 true，输出 0/1；
- 保持现有 `where` 兼容，并支持 mask 作为条件。

验收：

- 所有现有浮点/整数 dtype 覆盖；
- NaN/Inf/负数/边界值、比较与逻辑真值表、标量参考对照；
- 逐元素结果与 `SKI_SIMD_LEVEL=scalar` 一致；
- 与 `where`、后续 mask 函数的组合测试。

### T2：逐元素数学补齐（P1）

API 草案：

```text
tensor.floor / ceil / round / trunc -> tensor
tensor.sign -> tensor
tensor.minimum(a, b) / maximum(a, b) -> tensor
tensor.reciprocal / rsqrt / exp2 / log2 / log10 -> tensor
tensor.fmod(a, b) / remainder(a, b) -> tensor
```

规则：

- 取整函数对浮点 dtype 返回同 dtype（数值为整数但仍保持浮点存储），不静默转整数；
  需要整数结果时显式 `astype`；
- `minimum/maximum` 要求 shape/dtype 一致，语义对应逐元素 min/max；
- `fmod` / `remainder` 明确负数和除零语义，不与现有整数溢出规则混淆；
- 不支持的 dtype 返回明确错误。

验收：

- 与标准库/手算参考对照（含 ±0、NaN、Inf、极值、整数溢出边界）；
- `round` 舍入规则固定并文档化；
- scalar/SIMD/CPU 结果一致。

### T3：索引、散射与归约补齐（P1）

API 草案：

```text
tensor.nonzero(t) -> tensor                 # 或等价索引表示，实现前冻结
tensor.masked_select(t, mask) -> tensor     # 1D dense 结果
tensor.scatter(t, indices, src[, mode]) -> tensor
tensor.scatter_add(t, indices, values) -> tensor
tensor.index_put(t, indices, values) -> tensor
tensor.unique(t[, options]) -> tensor       # 排序/计数/反索引选项实现前冻结
tensor.searchsorted(sorted_t, values) -> tensor

tensor.any(t[, dim[, keepdim]]) -> tensor | bool
tensor.all(t[, dim[, keepdim]]) -> tensor | bool
tensor.prod(t[, dim[, keepdim]]) -> number | tensor
tensor.count_nonzero(t[, dim[, keepdim]]) -> int | tensor
```

优先顺序：

1. `nonzero / masked_select / scatter / index_put / unique`：mesh 焊接、索引重排、mask 筛选；
2. `any / all / prod / count_nonzero`：mask、退化几何、网格校验；
3. `searchsorted`：后处理/量化/网格排序查找按需加入；
4. `std / var` 可选后置。

验收：

- 索引越界、重复索引、空索引、负索引规则和解码顺序明确；
- COW：写入返回新 tensor，不修改输入；重复索引行为与文档一致；
- 与标量/循环参考、排序稳定性、确定性测试；
- `scatter` 与 `gather` 的 round-trip 测试；
- 形状、dtype、空 tensor、非连续输入覆盖。

### T4：通用 layout 操作（P1）

API 草案：

```text
tensor.pad(t, pads, mode = "constant", value = 0) -> tensor
tensor.flip(t, dims) -> tensor
tensor.roll(t, shift, dim) -> tensor
tensor.tile(t, reps) -> tensor
tensor.stack(tensors, dim = 0) -> tensor
tensor.unbind(t, dim = 0) -> list[tensor]
```

规则：

- `pad` 支持任意 rank 的每维 `[before, after]`，模式至少 constant/reflect/replicate；
  返回 dense 新 tensor；与 `nn.pad2d` 保持参数语义一致但不替代它；
- `flip` 返回新 dense tensor（或明确视图策略，实现前冻结）；
- `roll` 支持负 shift 和循环边界；
- `tile` 与现有 `broadcast_to` 区分：tile 实际复制数据，broadcast_to 只允许可广播维度；
- `stack` 新 dense tensor；`unbind` 返回共享视图列表（COW 安全）或复制，实现前冻结；
- 保持现有 `concat/split/slice` 行为和错误 kind 不变。

验收：

- 0D/1D/高 rank、空维度、负 shift、各 pad mode 边界；
- 结果 contiguous 与逻辑 row-major 顺序正确；
- COW/视图写入不污染输入；
- 与 `nn.pad2d` 现有实现的一致性测试（等价参数范围）。

### T5：storage buffer 抽象与跨插件 tensor view C ABI（G1 前置，内部接口，已实现）

这个阶段主要服务 GPU G1，但对媒体大 buffer 和 native plugin 也有价值：

- 用 `tensor_buffer` / `device buffer handle` 替代直接的
  `shared_ptr<vector<uint64_t>> data`；
- host/device 统一描述：device、nbytes、owner/deleter、只读/可写；
- 收口所有 host-only `bytes()` 访问点；设备访问不得静默同步；
- 定义纯 C 的 `ski_tensor_view`：
  - dtype、rank、shape、strides、offset、device、data handle、readonly；
  - 明确所有权/生命周期/是否可写；
  - 不跨 DLL 传 C++ `tensor_storage*`、`shared_ptr` 或异常；
- 给 `ski_device_backend` 的 kernel call 与第三方 media plugin 提供稳定描述；
- 设备 tensor 的 host 观察（`to_raw_bytes` / `to_bytes` / `get` / `to_list` 等）走同步约定。

验收：

- CPU 全量测试无回归；`SKI_ENABLE_TENSOR` 默认构建无新增依赖；
- 视图、slice、transpose、reshape、COW、空 tensor 都保留正确 device/buffer；
- 跨插件 C ABI 布局测试（C/C++ 编译、sizeof/offset 检查）；
- 设备 storage 析构/卸载 busy 计数规则与 G1 对齐。

### T6：异步/stream 公开接口（随 GPU G6，不在本计划先做）

- `*_async` 返回 task 的接口形式、stream/event 与 fiber 绑定由 G6 统一定义；
- tensor 侧只预留 device/stream/sync 语义，不提前暴露 vendor API；
- 无 GPU 时同步 API 语义不变。

## 5. 依赖与建议顺序

```text
T0 裸 buffer ───────────────┐
T1 比较/逻辑/mask ──────────┼─> 媒体/图形学/mesh CPU 参考实现
T2 数学补齐 ────────────────┤
T3 索引/散射/归约 ──────────┤
T4 通用 layout ─────────────┘
T5 storage buffer + C view ──> GPU G1/G2 与 device/media plugin
T6 async/stream ─────────────> GPU G6
```

建议开工顺序：

1. **T0 + T1**：最先解除媒体/网格对裸 buffer 与 mask 的阻塞；
2. **T2 + T4**：支撑图像/音频/网格基础算法；
3. **T3**：支撑 mesh 索引/焊接/查询与媒体采样；
4. **T5** 与 GPU G1 同步设计、先于任何 device buffer 实现；
5. **T6** 跟随 G6。

可以与各上层计划独立推进，但上层实现不要临时用 `from_list` 或脚本循环复制替代接口长期存在。

## 6. 非目标

以下不进入 tensor 通用接口补全：

- resize、插值、颜色空间转换、滤波、卷积、FFT/STFT、重采样、MFCC、mesh 法线/拓扑/BVH；
- 图像/音频/模型文件格式和 codec；
- 窗口、GPU API、shader、渲染器、材质、物理；
- 新的内存管理/GC 模型或 Python/NumPy 式隐式 broadcast；
- 为每个 dtype 组合无边界扩张；首版优先覆盖既有核心 dtype，其余按需求矩阵逐步增加。

## 7. 当前状态

- T0–T5 已实现；T6（异步/stream 公开接口）仍为规划项，随 GPU G6 推进；
- T5 的 `ski_tensor_view` 与 `ski_device_backend.h` 位于
  `backends/common/include/`，`tensor_view_from_storage` 从 CPU/设备 storage 生成
  借用视图；`tensor_buffer` 的 owner/shared_ptr deleter 负责释放，插件卸载 busy
  计数与既有 `ski_tensor_plugin` 生命周期规则一致；
- 设备 buffer 分配、同步/传输与设备 kernel 仍按 [`gpu-backend-plan.md`](gpu-backend-plan.md)
  从 G1 开始实现；在无设备构建中访问设备 storage 的 host 字节返回
  `tensor.device_unavailable`，不静默分配或回退 CPU。
