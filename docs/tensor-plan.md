# Tensor / Vector / Matrix 开发计划

状态：**P1 已完成（M1–M6，见 §10）；后续扩展按需**。

本计划对应 [`roadmap.md`](roadmap.md) 中的“向量 / 矩阵 / 张量”按需项。只有出现明确需求时才启动；启动后按本计划的里程碑推进。

长期分层与 API 边界见 [`linalg-ml-target.md`](linalg-ml-target.md)。本文件保留 P1 的历史里程碑记录；新的 tensor core 补全按目标文档 P1 执行。

## 1. 目标

P1 交付一个可用的数值基础：

- 新增内建 COW 值类型 `tensor`，语义类似 `bytes`，不是 userdata；
- `std.tensor` 提供存储、shape / dtype / stride、视图、逐元素运算、归约和矩阵乘；
- `std.linalg` 提供 `Vector` / `Matrix` 包装类型与线性代数算法入口；
- 第一版 dtype 为 `f32` / `f64` / `i32` / `i64`；
- row-major 连续布局优先 SIMD，非连续视图走标量路径；
- 写入是函数式：`t = tensor.set(t, i, x)`，父矩阵不会隐式改变。

## 2. 非目标

P1 明确不做：

- 类型级 shape / rank；
- `t[i]` / `t[i, j]` 下标语法：tensor 是容器与库的基础设施，普通用户应通过 `Array` / `Vector` / `Matrix` 或 `std.tensor.get/at/set_at` 使用；wrapper 若需要下标，走显式协议而不是给 tensor 加语法；
- 负 stride；
- 隐式 broadcast；
- `solve` / `inverse` / `det` / 分解算法；
- `f16` / `bf16` / `i8` / `u16` 等 dtype；
- 量化格式、BLAS、oneDNN、GPU 后端；
- 手写 SSE2 kernel 与 AVX-512；
- Tensor 二进制序列化；
- Tensor 作为 dict / set key；
- complex tensor 的完整算法 / 后端按需；连续 `complex64` / `complex128` 的逐元素 `add` / `sub` / `mul` / `div` / `scale` / `conj`、`from_parts` / 分量读取以及 `matmul` 使用 AVX2 / NEON（matmul 用 `f64` 累加，x86 需要 FMA，无 FMA 或 `SKI_SIMD_LEVEL=scalar` 回退标量；NEON 在 AArch64 上使用标量参考作为回退）；complex `exp` / `log` / `sqrt` / `pow` 仍走标量；基准见 `tools/bench_tensor.ski`；Jacobi SVD / eigh 的连续 `f64` 列点积和列旋转同样使用 AVX2 / NEON kernel，`SKI_SIMD_LEVEL=scalar` 或 `SKI_SIMD=OFF` 回退标量；
- C ABI 或跨版本稳定的内存布局。

## 3. 技术基线

### 3.1 值表示

```text
value_t
  T_tensor
    shared_ptr<tensor_storage>
      dtype
      shape
      strides
      offset
      byte buffer（对齐分配）
      contiguous 标记
```

- 复制 Tensor 只增加 storage 引用；
- 视图共享 storage，通过 `offset` / `strides` 表示；
- 写入产生新的 dense Tensor，不修改共享 storage；
- P1 不做“唯一所有权原地写”优化，后续再按 profiling 增加。

### 3.2 模块边界

```text
std.tensor     C++ 内建模块，tensor 类型与全部 tensor 操作
std.linalg     内嵌 Ski 包，Vector / Matrix 包装与算法入口
std._linalg    仅在 solve / inverse / det 等进入时添加
```

`Vector` / `Matrix` 是 `std.linalg` 中的普通 struct，字段持有一个 `tensor`：

```ski
struct Vector { _t: tensor; }
struct Matrix { _t: tensor; }
```

### 3.3 P1 API 冻结

`std.tensor`：

```text
tensor.zeros(shape, dtype = "f64")        -> tensor
tensor.full(shape, value, dtype = "f64")  -> tensor
tensor.from_list(values, dtype = "f64")   -> tensor
tensor.copy(t)                            -> tensor

tensor.shape(t)                           -> list[int]
tensor.rank(t)                            -> int
tensor.dtype(t)                           -> string
tensor.strides(t)                         -> list[int]
tensor.numel(t)                           -> int
tensor.is_contiguous(t)                   -> bool

tensor.get(t, i)                          -> number
tensor.set(t, i, value)                   -> tensor
tensor.to_list(t)                         -> list

tensor.slice(t, dim, start, stop)         -> tensor   // 共享视图
tensor.transpose(t)                       -> tensor   // 共享视图
tensor.reshape(t, shape)                  -> tensor   // 仅连续
tensor.contiguous(t)                      -> tensor
tensor.astype(t, dtype)                   -> tensor

tensor.add(a, b) / sub / mul / div        -> tensor
tensor.neg(t) / scale(t, factor)          -> tensor
tensor.sum(t) / mean(t) / min(t) / max(t) -> number

tensor.equal(a, b)                        -> bool
tensor.all_close(a, b)                    -> bool
tensor.matmul(a, b)                       -> tensor
```

`std.linalg`：

```text
Vector.new(t)                             // rank 1 校验（import {Vector} from std.linalg 后）
Matrix.new(t)                             // rank 2 校验（import {Matrix} from std.linalg 后）
v.len() / v.to_tensor() / v.contiguous()
m.rows() / m.cols() / m.to_tensor() / m.contiguous()
m.row(i)                                  -> Vector
m.col(j)                                  -> Vector（strided）
m.set_row(i, v)                           -> Matrix
m.set_col(j, v)                           -> Matrix
linalg.dot(v, w)                          -> number
linalg.matmul(a, b)                       -> Matrix
```

`get` / `set` 只接受一维 flat index，按逻辑 row-major 顺序解释视图，不引入 `t[i, j]`。

## 4. 里程碑

### M0 设计冻结（0.5–1 天）

交付：

- 本计划文档；
- 冻结 P1 API 名称、参数、返回类型与错误 kind；
- 确认 dtype 常量与默认值；
- 确认 `std.tensor` / `std.linalg` 文档章节结构。

验收：

- API 列表不再增删，除非回到 roadmap 重新决策；
- 明确每个错误 kind 的触发条件；
- 不改代码。

### M1 Tensor 值类型与核心存储（4–5 天）

任务：

- 新增 `src/runtime/tensor.h` / `tensor.cpp`：
  - `tensor_dtype`；
  - `tensor_storage`：dtype、shape、strides、offset、对齐 buffer；
  - shape 乘积溢出、索引边界、rank / dtype 校验；
  - COW：`dupval` 共享 storage，写入生成新 storage。
- `src/runtime/valuetype.h` / `valuetype.cpp`：
  - `T_tensor` 与 `tensor_value_t`；
  - `newtensorval`、`dupval`、`freeval`、`print`、类型名；
  - `value_equals` 与哈希拒绝策略。
- `src/runtime/value_ops.cpp`、`cycle.cpp`、`thread_channel.cpp`：
  - 真值、比较、GC 访问、跨线程发送规则。
- `src/runtime/symbol.h` / `symbol.cpp`、`src/interpreter/static_type.*`、`typecheck_types.cpp`：
  - `TYPE_TENSOR` 与 `tensor` 类型名映射。
- `src/runtime/builtin_ids.h`、`src/builtins/builtins.cpp`、新建 `src/builtins/builtins_tensor.cpp`：
  - 构造、元数据、`get` / `set`、`to_list`、`copy`；
  - `std_namespace.cpp` 注册 `std.tensor`。
- `src/interpreter/typecheck_builtins.cpp`：
  - 上述 builtin 的静态签名。
- `CMakeLists.txt`：
  - `builtins_tensor.cpp` 加入 `ski_builtins`。
- 文档与测试：
  - `docs/stdlib.md` 模块列表与 `std.tensor` 章节；
  - `SYNTAX.md` 类型列表；
  - `tests/ski/tensor.ski`；
  - `tests/cases/tensor.py`，并在 `tests/test_ski.py` 注册。

验收：

- `tensor.zeros` / `full` / `from_list` / `get` / `set` / `to_list` 正确；
- 复制后写入一个变量不影响另一个变量；
- `t = tensor.set(t, i, x)` 得到新值；
- `print` / `str` / `==` / `free` / GC 路径无崩溃；
- `check_docs_sync.py` 通过；
- ASan / LSan 通过。

### M2 视图与布局（3–4 天）

任务：

- `slice`：按维度切片，返回共享视图；
- `transpose`：交换 stride，返回共享视图；
- `contiguous`：已连续返回自身，否则生成 dense 副本；
- `reshape`：仅连续 tensor，否则报 `tensor.not_contiguous`；
- `astype`：dtype 转换，显式复制；
- `get` / `set` 支持 strided 视图；
- `set` 对视图返回该视图 shape 的 dense 新值，不复制父 tensor。

验收：

- `m.row(i)` / `m.col(j)` 的底层视图读写符合预期；
- 视图写入后原 tensor 不变；
- 非连续 tensor 的 `reshape` 报错而不是隐式复制；
- `contiguous()` 幂等；
- 视图 + `astype` + `to_list` 的数值正确；
- 文档补充视图与 COW 示例。

### M3 逐元素、归约与 SIMD（5–6 天）

任务：

- 逐元素 `add` / `sub` / `mul` / `div` / `neg` / `scale`；
- 归约 `sum` / `mean` / `min` / `max`；
- dtype 规则：
  - 运算要求 dtype 一致；
  - 浮点归约默认 `f64` 累加，整数默认 `i64`；
  - 整数写入越界报 `tensor.overflow`；
- SIMD：
  - 标量 baseline + x86-64 AVX2 运行时检测；
  - SSE2 不单独手写；编译器可自动向量化标量路径；
  - AVX-512 后置，等真实 profiling 证明收益再加入；
  - `f32` / `f64` 连续 kernel；
  - 非连续走标量；
  - `SKI_SIMD=OFF` 构建选项，测试用 `SKI_SIMD_LEVEL=scalar|avx2` 强制切换；
- 基准：
  - 连续 / 非连续；
  - 小尺寸与大尺寸；
  - 归约与逐元素。

验收：

- 每个 SIMD kernel 与标量参考实现逐元素一致；
- 尾部、奇数长度、空 tensor、rank 0 正确；
- 整数结果确定；
- 非连续路径不慢于标量预期；
- ASan / UBSan 通过；
- 基准数据记录到 `docs/roadmap.md` 性能回归或独立报告。

### M4 `std.linalg` 包装类型（2–3 天）

任务：

- `lib/std/linalg.ski`：
  - `Vector` / `Matrix` struct；
  - `new` 构造时校验 rank；
  - `len` / `rows` / `cols` / `to_tensor` / `contiguous`；
  - `row` / `col`；
  - `set_row` / `set_col`；
- `CMakeLists.txt` 内嵌 `linalg.ski`；
- `src/interpreter/package.cpp` 与 `std_namespace.cpp` 注册；
- `docs/stdlib.md` 增加 `std.linalg` 章节；
- `tests/ski/linalg.ski`。

验收：

- `Vector.new` 对 rank != 1 报 `tensor.rank`；
- `Matrix.new` 对 rank != 2 报 `tensor.rank`；
- `row` 写入不改变父矩阵；
- `set_row` 显式更新父矩阵；
- `col` 为 strided 包装，`contiguous()` 后可走 SIMD；
- `check_docs_sync.py` 通过。

### M5 `dot` / `matmul`（3–4 天）

任务：

- `tensor.matmul`：rank 2，dtype 一致，`accum_dtype` 默认规则；
- `linalg.dot`：rank 1；
- `linalg.matmul`：委托 `tensor.matmul` 并校验 `Matrix`；
- 非连续输入在算法入口显式连续化，文档写明；
- 标量实现先通过，再接入 SIMD；
- 测试：小矩阵、非方阵、空维度、shape mismatch、非连续输入。

验收：

- 与朴素三重循环参考结果一致；
- 非方阵与空维度正确；
- shape mismatch / dtype mismatch 错误 kind 正确；
- SIMD 与标量结果一致；
- 文档说明内部是否复制。

### M6 硬化与收尾（3–4 天）

任务：

- 全量测试矩阵：
  - AST / VM / JIT；
  - Windows MinGW-w64 + Linux；
  - ASan / UBSan / LSan / TSan；
- 文档最终校对：
  - `docs/stdlib.md` API 清单；
  - `SYNTAX.md` 类型与示例；
  - `docs/roadmap.md` 状态更新；
- 错误信息与错误 kind 表；
- 性能基准归档；
- 检查 `T_tensor` 在所有 `val_type` switch 中的覆盖。

验收：

- `tools/check_all.sh --clean` 通过（平台允许时）；
- `check_docs_sync.py` 通过；
- 无新增编译器警告；
- 无未处理的 `T_tensor` switch 分支；
- 原生模块 ABI 仍为 v5；
- 所有 P1 API 有示例和测试。

## 5. 文件触达清单

| 区域 | 文件 |
| --- | --- |
| 运行时值 | `src/runtime/valuetype.h`、`valuetype.cpp`、`value_ops.cpp`、`cycle.cpp`、`tensor.h`、`tensor.cpp` |
| 类型系统 | `src/runtime/symbol.h`、`symbol.cpp`、`src/interpreter/static_type.h/.cpp`、`typecheck_types.cpp`、`typecheck_builtins.cpp` |
| 注册与分发 | `src/runtime/builtin_ids.h`、`src/builtins/builtins.cpp`、`src/builtins/builtins_tensor.cpp`、`src/interpreter/std_namespace.cpp`、`package.cpp` |
| 线程与 FFI | `src/builtins/thread_channel.cpp`、FFI 边界检查；P1 不新增 ABI |
| 构建 | `CMakeLists.txt` |
| 内嵌包 | `lib/std/linalg.ski` |
| 文档 | `docs/stdlib.md`、`SYNTAX.md`、`docs/tensor-plan.md`、`docs/roadmap.md` |
| 测试 | `tests/ski/tensor.ski`、`tests/ski/linalg.ski`、`tests/cases/tensor.py`、`tests/test_ski.py`、`tests/test_tensor_kernels.cpp` |
| 文档同步 | `tools/check_docs_sync.py`（模块名、builtin 名、类型名映射） |

## 6. 测试矩阵

### 6.1 脚本级

- 构造：`zeros` / `full` / `from_list` / rank 0 / 空维度；
- 复制与 COW：赋值、函数传参、视图写入；
- 视图：slice / transpose / reshape / contiguous；
- dtype：四种 dtype、`astype`、越界、舍入；
- 逐元素与归约：相等 shape、shape mismatch、空 tensor；
- 错误：rank / index / overflow / not_contiguous / dtype_mismatch；
- 包装：Vector / Matrix rank 校验、row / col、set_row / set_col。

### 6.2 原生级

`tests/test_tensor_kernels.cpp`：

- 标量 vs SIMD 参考；
- 不同长度与尾部；
- 连续 / strided；
- 四种 dtype；
- 归约顺序；
- 对齐与非对齐 buffer。

### 6.3 后端矩阵

- AST；
- VM；
- JIT（启用时）；
- `SKI_VM=0`；
- `SKI_SIMD=OFF`；
- `SKI_SIMD_LEVEL=scalar` 与 `SKI_SIMD_LEVEL=avx2`；
- ASan / UBSan / LSan / TSan。

### 6.4 跨线程

- Tensor 作为 task / channel 负载；
- 两个线程分别持有副本并写入；
- TSan 下无数据竞争；
- 与 `bytes` / `list` 的发送规则保持一致。

## 7. 风险与应对

| 风险 | 应对 |
| --- | --- |
| 新增 `T_tensor` 后遗漏 switch 分支 | 用 `-Wswitch`；全仓 grep `T_bytes` 对照；补 print / equal / free / json / thread 测试 |
| COW 别名导致父矩阵被意外修改 | 所有写入返回新值；视图写入测试；不使用隐式回写 |
| 跨线程共享 storage 的竞争 | 复用 `bytes` 的规则；TSan 测试；必要时发送时深拷贝 |
| SIMD 与标量结果不一致 | 每个 kernel 保留标量参考；CI 运行 `SKI_SIMD=OFF` |
| shape / stride 边界错误 | 构造时集中校验；统一错误 kind；属性测试 |
| API 膨胀 | M0 冻结 API；新增操作必须回到 roadmap 决策 |
| 文档与注册表漂移 | 每个里程碑同提交更新文档并运行 `check_docs_sync.py` |
| 性能不及预期 | 先正确后优化；基准驱动；不在 P1 做通用 strided SIMD |

## 8. 工作量与顺序

| 里程碑 | 估算 |
| --- | ---: |
| M0 设计冻结 | 0.5–1 天 |
| M1 值类型与核心存储 | 4–5 天 |
| M2 视图与布局 | 3–4 天 |
| M3 逐元素、归约与 SIMD | 5–6 天 |
| M4 `std.linalg` 包装 | 2–3 天 |
| M5 `dot` / `matmul` | 3–4 天 |
| M6 硬化与收尾 | 3–4 天 |
| 合计 | 20.5–27.5 人天 |

单人开发含缓冲约 **5–7 周**。依赖顺序固定为 M0 → M1 → M2 → M3 → M4 → M5 → M6；M4 可以在 M2 后提前开始，M5 依赖 M3 与 M4。

每个里程碑独立提交、独立测试，不一次性合入。M1 / M2 只暴露 `std.tensor`；M4 才暴露 `std.linalg`。

## 9. 完成定义

P1 完成需同时满足：

- `std.tensor` 与 `std.linalg` 的 P1 API 全部实现；
- 文档、注册表、静态签名一致；
- AST / VM / JIT 行为一致；
- 四种 dtype、视图、COW、错误路径有回归测试；
- ASan / UBSan / LSan / TSan 通过；
- Windows 与 Linux 构建通过；
- 基准数据已记录；
- 原生模块 ABI 未变化；
- `docs/roadmap.md` 将该项移入已完成或更新状态。

## 10. 实施状态

M1–M5 已完成：COW tensor、视图、逐元素、归约、AVX2/标量 kernel、
`std.linalg` 的 Vector/Matrix 包装、`dot` 和 `matmul`。

M6 收尾已完成 Windows MinGW-w64 全量 ctest、AST/VM/JIT、`SKI_SIMD=OFF`
构建、WSL ASan/UBSan/LSan/TSan 定向测试、文档同步、边界检查和
`tools/bench_tensor.ski` 基准记录。

## 11. 按需后续能力

以下能力已记录为按需实现，不进入当前主线：

| 功能 | 依赖 | 难度 | 主要风险 |
| --- | --- | --- | --- |
| `det` | LU | 中低 | 整数溢出、奇异矩阵、空矩阵、返回 dtype |
| `inverse` | LU / solve | 中 | 奇异检测、数值稳定性、整数矩阵不可逆 |
| `solve` | LU | 中 | 主元选择、多右端 shape、奇异判定 |
| LU | tensor 存储与 matmul 基础 | 中低 | 主元为 0/接近 0、置换表示、rank 信息 |
| QR | Householder QR | 中高 | 矩形矩阵、thin/full Q、rank 缺失、最小二乘 |
| SVD | 双对角化 + QR 迭代或 Jacobi | 很高 | 收敛、符号、排序、精度、性能 |

建议顺序为：

```text
LU -> det -> solve -> inverse -> QR -> SVD
```

实现前需要冻结：

- 放在 `std._linalg` 的内部 kernel 与 `std.linalg` 的公开入口；
- 整数矩阵规则：拒绝并要求 `astype`，还是提升到 `f64`；
- 新增错误 kind，例如 `linalg.not_square` / `linalg.singular` /
  `linalg.convergence`；
- 主元容差、奇异判定和数值误差标准；
- 是否允许外部 LAPACK 依赖。

第一批 `LU` / `det` / `solve` / `inverse` 已实现；QR / SVD / Eigh / eig / eigvals / Cholesky / lstsq 与复数核心线性代数已提供内建 CPU fallback，并可通过可选 tensor plugin 加速，契约见
[`linalg-plan.md`](linalg-plan.md) 和 [`tensor-plugin-plan.md`](tensor-plugin-plan.md)。

P1 明确不包含这些能力，主程序只保留 tensor core 和默认 kernel。

## 12. 后端与异步边界

以下边界是当前架构决策，不随单个后端变化。

### 12.1 Tensor 与 fiber

- tensor 核心保持同步、纯值语义，不设计 tensor 专用 fiber 接口；
- 不在 kernel 内部做逐元素 `yield`，避免破坏连续循环、SIMD 和确定性；
- 取消检查放在操作边界或分块边界，不放进元素循环；
- CPU 密集任务使用 worker / thread pool；fiber 负责 I/O 等待和调度，不负责 CPU 并行。

异步 API 遵循现有 `std.*_async` 规则：

```text
*_async 是普通函数
返回值是同步版本的值类型
launch 创建 task[T]
await f() 等价于 std.task.wait!(launch f())
```

因此未来 linalg 异步接口应类似：

```ski
let c = await linalg.matmul_async(a, b); // Matrix
let t = launch linalg.matmul_async(a, b); // task[Matrix]
```

CPU 密集的 `*_async` 只有在内部接入 worker、OpenBLAS 或 CUDA 调度后才有实际意义；否则只是阻塞当前 fiber 所在线程。

### 12.2 Backend 分层

```text
前端：tensor 语义、shape、stride、dtype、COW、view、错误
中间：tensor_backend 操作接口
后端：native / AVX2 / OpenBLAS / CUDA
```

- backend 接口按 tensor 操作设计，不直接照搬 BLAS；
- BLAS 只作为 OpenBLAS 后端内部实现，不作为全局 tensor ABI；
- 默认保持 row-major，不为了 BLAS 改成 column-major；
- matmul 使用 CBLAS `CblasRowMajor`；LAPACK 优先 LAPACKE `LAPACK_ROW_MAJOR`，否则在 adapter 内转换；
- backend 包装层做成独立静态库 target；外部 OpenBLAS / CUDA 依赖按平台动态链接；
- 第一阶段不做动态插件后端 ABI；只有出现第三方后端热插拔需求时再设计稳定 C ABI；
- CUDA 需要额外扩展 storage、device buffer、stream、异步错误和完成事件，不能只加一个 kernel。

### 12.3 OpenMP 与并行后端

- OpenMP 不是当前默认并行模型；
- Ski 当前使用 `std::thread`、task、fiber 和线程池，不依赖 OpenMP；
- 不把 OpenMP 静态塞进主程序；未来如使用，只作为可选动态后端；
- `.so` 只能隔离链接依赖，不能隔离 OpenMP 线程池、环境变量和运行时全局状态；
- 需要严格隔离时使用独立进程，而不是共享库；
- 大 CPU 矩阵任务优先接入现有 worker / thread pool，避免与 OpenMP / OpenBLAS / CUDA 线程池过度订阅。

### 12.4 SIMD 并行模式（规划）

定位：SIMD 仍是唯一的 CPU 后端；并行只是同一内核之上的可选加速层，不引入新的
数值路径。默认单线程，开启后结果必须与单线程逐元素一致。

配置：

```text
SKI_TENSOR_THREADS=<n>   环境变量；0 或未设置 = 默认
SKI_TENSOR_PARALLEL=0    显式关闭（默认开启条件见下）
默认线程数 = CPU 物理核心数（不是逻辑线程数）
上限 = 1..物理核心数；只在线程能力可用的构建中生效（embed 无 threads 时恒为 1）
std.tensor.set_threads(n) / std.tensor.threads()  脚本层入口（可选）
```

线程池归属（需要写入 stdlib 文档）：

- `std.tensor.set_threads(n)` / `SKI_TENSOR_THREADS` 只控制 Ski 内置 SIMD
  内核的线程池；
- tensor backend 插件（例如 OpenBLAS）使用自己的线程模型，由各自的
  环境变量 / API 控制（OpenBLAS：`OPENBLAS_NUM_THREADS`），不受
  `set_threads` 影响；
- 插件 ABI 当前没有线程控制入口；若未来统一，通过可选的 ABI 钩子转发，
  并同时提供 `std.tensor.backend_threads()` 查询；
- 文档需要给出过订阅建议：同时使用脚本 worker、BLAS 与内置并行时，
  总并行度应保持接近物理核心数。

并行点（只做“每个输出元素由一个线程独占”的拆分，保证确定性）：

| 运算 | 拆分方式 |
| --- | --- |
| `matmul` f32/f64 | 按输出行（M）分块 |
| `matmul` i8 | 按输出列块或行块 |
| 逐元素 / `scale` / clamp | 按连续片段 |
| 量化 / 反量化 | 按片段 |
| 归约 | 默认不并行；如需要，先固定树形部分和以保证确定性 |

实现约束：

- 阈值：只有当工作量大到覆盖调度开销时才并行（按元素数 / 乘加次数配置）；
- 线程池：使用专用的固定大小 C++ 线程池（惰性创建），不与脚本 worker 池混用；
  文档说明与 `SKI_ENABLE_THREADS`、OpenBLAS、CUDA 线程池的过订阅策略；
- 内核内部不做逐元素 `yield`，不接触解释器状态；工作线程只写各自负责的输出区域；
- 错误处理：线程内错误汇总后回到调用线程统一报告；
- 物理核心探测：Linux 读 sysfs / `cpuinfo`，Windows 用
  `GetLogicalProcessorInformationEx`，macOS 用 `sysctl`，未知时回退到
  `std::thread::hardware_concurrency()`。

测试：

- 同一输入在线程数 1 / 2 / N 下结果逐元素一致（含尾部长度）；
- `SKI_SIMD=OFF` 与并行组合；
- TSan 下并发内核无数据竞争；
- 基准确认大矩阵有加速、小矩阵无回退。

里程碑：M1 配置与核心探测 → M2 `matmul` f32/f64 → M3 `matmul` i8 →
M4 逐元素 / 量化 → M5 阈值调优与基准。

实现状态（2026-12-23）：

- M1：已实现。`SKI_TENSOR_THREADS` 环境变量、`std.tensor.set_threads(n)` /
  `std.tensor.threads()`、物理核心探测（Linux sysfs、Windows
  `GetLogicalProcessorInformationEx`、macOS `sysctl hw.physicalcpu`），并按
  `sched_getaffinity` / cgroup v2 `cpu.max`（Linux）与
  `GetActiveProcessorCount`（Windows）限制上限；嵌套调用内联；无线程能力的
  构建恒为 1。
- M2：已实现（f32/f64 matmul 按行分块）。
- M3：已实现（i8 matmul 按行分块）。
- M4：部分实现。f32/f64 二元运算与 `scale` 已并行；量化 / 反量化实测受内存
  带宽限制（16.7M f64：add 51.75 → 49.4 ms，scale 50.1 → 48.6 ms），保持
  单线程。
- M5：阈值 `m*k*n >= 1M` 经基准校验（64³ 无变化，128³ 约 1.3×，
  192³ 约 2.4×，512³/1024³ 约 3.4–4.1×，8 线程，WSL 16 逻辑 / 8 物理核）；
  超过 8 线程收益递减（内存带宽）。
- 确定性：`tensor_kernel_test` 对 f32/f64/i8 在 1/2/4/8 线程下逐位比较。
- 后续：f16/bf16 matmul、卷积并行、TSan 并发跑、macOS 实测。

以上后端与异步能力均为按需实现，不属于 P1。
