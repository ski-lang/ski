# std.grad 自动微分计划

状态：**G0–G5 已实现；O/E 系列扩展按需**。

目标：为 tensor / Matrix / Vector 的前向计算提供反向模式自动微分，与
`std.nn` 的前向算子配合，可训练小型 MLP / CNN / attention 模型。

## 1. 目标与非目标

目标：

- 反向模式（reverse-mode）梯度；
- 显式记录，只在 `std.grad.*` 运算中建图，不影响推理路径；
- 与 `std.nn` 前向函数组合；
- 纯 Ski 实现优先，性能瓶颈出现后再下沉 C++。

非目标（第一版）：

- 高阶导数；
- 前向模式（dual number）；
- 通过 `ref`、生成器、FFI 的自动微分；
- 量化 / 整数 kernel 可微；
- JIT 编译 tape 或训练图；
- 分布式训练；
- traced 区域内的原地操作。

## 2. G0 契约（已冻结）

### 2.1 数据模型

```ski
export struct Node {
  value: any;
  grad: any;
  parents: list[int];
  backward: func;
}

export struct Tape {
  nodes: dict[int, Node];
  count: int;
}

export struct Var {
  tape: ref Tape;
  node: int;
}
```

- `Tape` 由 `ref` 持有；节点以连续整数 id 存入 `dict[int, Node]`，`count` 是
  已分配节点数；
- 父节点 id 一定小于子节点 id，因此反向遍历就是简单的 `count-1 .. 0`；
- `backward` 闭包只捕获父节点 id、保存的输入值和 shape，不捕获 `Var` 或
  `Tape`，避免 GC 环；
- `Var` 是指向 tape 的句柄，不拥有值。

### 2.2 值域与 dtype

- 支持 `tensor` 与标量 `number`（`int` / `float`）；
- tensor dtype 支持 `f16` / `bf16` / `f32` / `f64`；其他 dtype 在
  `leaf` / `param` 处报 `tensor.unsupported_dtype`；
- `f16` / `bf16` 为混合精度模式：前向值与反向局部计算使用低精度 dtype，
  **梯度累积与 master 参数使用 `f32`**；`f32` / `f64` 保持原 dtype；
- `Matrix` / `Vector` wrapper 在 G2 接入；
- 复数的可微规则不在第一版范围内。

### 2.3 tape 约束

- 同一次运算的两个 `Var` 必须属于同一个 tape，否则报
  `grad.tape_mismatch`（`variables belong to different tapes`）；
- `detach(v)` 在同一个 tape 上创建一个新叶子，切断该分支的梯度；
- `zero_grad(v)` 清空整个 tape 的梯度；
- `reset(v)` 清空 tape 的节点与计数。

### 2.4 梯度累加

- `null` 是加法单位元；
- 标量按数值相加；
- tensor 按元素相加；
- 不支持不同类型的梯度混合，报 `grad.type`。

### 2.5 运算集（G1）

```text
grad.add(a, b) / sub / mul / div
grad.neg(a)
grad.matmul(a, b)              // 仅 rank-2 tensor
grad.sum(a) / mean(a)
grad.reshape(a, shape)
grad.transpose(a)
grad.slice(a, dim, start, stop)
```

限制：

- `matmul` 只接受 rank-2 tensor；
- `sum` / `mean` 在 G1 中作为 loss 终点使用（返回标量）；标量参与
  `add` / `mul` 等运算已支持，但更复杂的广播反传在 G2 补齐；
- `slice` 的反传使用 `zeros(input_shape) + set_slice`，不写入共享 storage；
- `reshape` 反传前对梯度做 `contiguous`；
- traced 区域内禁止 `_assign` / `_in_place` 方法；G1 不强制拦截，由文档约束；
- 不支持 `ref`、生成器、FFI、异步值穿过 tape。

### 2.5 错误

| 场景 | kind / 消息 |
|---|---|
| tape 不一致 | `grad.tape_mismatch` + `variables belong to different tapes` |
| 梯度类型无法合并 | `grad.type` + 具体原因 |
| 非浮点 tensor | `tensor.unsupported_dtype` + `autograd requires f32 or f64 values` |
| 非数值梯度种子 | `grad.type` + `cannot seed a gradient for this value` |

### 2.6 API

```text
grad.tape() -> ref Tape
grad.leaf(tape, value) -> Var
grad.param(tape, value) -> Var
grad.detach(v) -> Var
grad.value(v) / grad.grad(v) / grad.size(v)
grad.zero_grad(v) / grad.reset(v)
grad.backward(root)
grad.add(a, b) / sub / mul / div / neg
grad.matmul(a, b)
grad.sum(a) / mean(a)
grad.reshape(a, shape) / transpose(a) / slice(a, dim, start, stop)
```

## 3. 后续阶段

S 系列支持扩展（conv1d / pooling / norm / optimizer state）见
[`grad-support-plan.md`](grad-support-plan.md)。

### G1：tape 内核与基础 op（已完成）

- 节点记录、反向遍历、梯度累加；
- 基础元素运算、`matmul`、归约与 view；
- 有限差分梯度检查。

### G2：NN 前向可微集（已完成）

- `linear`、`relu`、`sigmoid`、`tanh`、`softmax_rows`、`log_softmax`、
  `cross_entropy`、`mse_loss`、`layer_norm`、`embedding_lookup`；
- `Matrix` / `Vector` wrapper 接入；
- MLP 端到端训练示例。

G2 验收记录：

- 所有 G2 op 与有限差分一致（AST / VM / JIT）；
- `leaf` 接受 `Matrix` / `Vector`，内部统一存为底层 tensor；梯度始终是
  tensor，调用方可自行 `Matrix.new` / `Vector.new` 包装；
- `linear` 支持可选 bias；`layer_norm` 支持可选 weight / bias；
- `cross_entropy` 使用 mean reduction（与 `std.nn.cross_entropy` 默认一致），
  支持 `f64` target 索引；`embedding_lookup` 对重复索引累加梯度；
- MLP 训练示例（2 层、300 步 SGD）loss 从 6.29 降到约 4e-15；
- `tests/ski/grad.ski` 共 17 个用例通过。

### G3：卷积 / attention / rope / dropout（已完成）

- `conv2d`、`max_pool2d`、`attention`、`causal_mask`、`rope`、`dropout`；
- 广播反传、view 反传全覆盖。

G3 验收记录：

- 新增 `grad.broadcast_to`（反向按广播轴求和）、`grad.dropout`（可选显式
  mask，便于确定性测试）、`grad.rope`、`grad.max_pool2d`、
  `grad.attention`（支持 `causal` 与显式 mask）、`grad.conv2d`；
- `grad.conv2d` 基于 `unfold2d` + `bmm` 实现，支持 `padding` / `dilation`
  和可选 bias；当前只支持 `stride = 1`、`groups = 1`，其他配置报
  `grad.unsupported`；
- `grad.attention` 不带 bias；`causal_mask` 由 `causal` 参数或显式 mask
  表达，mask 是常量，不参与求导；
- 所有算子与有限差分一致（AST / VM / JIT），`conv2d` 前向也与
  `std.nn.conv2d` 对照；`tests/ski/grad.ski` 共 24 个用例。

### G4：训练工具（已完成）

- 参数注册表；
- `SGD`、`Adam`、`zero_grad`、`step`；
- 与 `std.nn.state` 的 `state_dict` 兼容。

G4 验收记录：

- 参数注册：`bind(tape, parameters)` 把 dict 中的每个值绑定为同一 tape 的
  fresh leaf；`gradients(variables)` 收集对应梯度；
- `SGD { learning_rate, momentum, parameters, velocity }`：
  `sgd(...)` / `sgd_step(...)` / `sgd_parameters(...)`；
- `Adam { learning_rate, beta1, beta2, epsilon, steps, parameters,
  first_moment, second_moment }`：
  `adam(...)` / `adam_step(...)` / `adam_parameters(...)`，含偏差修正；
- 优化器持有参数值，`step` 返回新的优化器（值语义），未使用的参数
  （梯度为 `null`）保持不变；
- 参数值在构造时统一规范化为 tensor，可直接使用
  `std.nn.state_dict_tensors(...)` / `named_parameters(...)` 的返回值；
- `tests/ski/grad.ski` 覆盖单步 SGD、momentum、Adam 单步/两步、bind/gradients、
  nn.state 参数兼容，以及用 Adam 训练 MLP（loss 显著下降）；共 29 个用例。

### G5：验证、文档与性能（已完成）

- 全部 op 的梯度检查；
- AST / VM / JIT 一致；
- ASan/UBSan、TSan、全量 ctest、docs sync；
- tape 开销与内存峰值基准；
- 文档收尾。

G5 验收记录：

- 梯度检查：`grad.ski` 中所有算子（add/sub/mul/div/neg/matmul/sum/mean/
  reshape/transpose/slice/linear/relu/sigmoid/tanh/softmax_rows/
  log_softmax_rows/cross_entropy/mse_loss/layer_norm/embedding_lookup/
  broadcast_to/dropout/rope/max_pool2d/attention/conv2d）都有有限差分或解析
  对照；共 29 个用例。
- 后端：AST、VM、JIT 输出一致；`ski_tests` 与 `ski_vm_tests` 全量通过。
- 工具：ASan/UBSan 下 `grad`、`linalg`、`tensor` 测试通过；TSan 套件 5/5
  通过；全量 `ctest` 49/49 通过；docs sync 通过。
- 性能（RelWithDebInfo，128×64→32→16 MLP，500 次迭代）：

  | 操作 | 耗时 |
  |---|---:|
  | 纯前向 | 122 ms |
  | 前向 + 反向 | 490 ms |

  约为前向的 4.0 倍；小矩阵下 tape/闭包开销占主导，矩阵越大比例越低。
- 内存（5000 次迭代，`/usr/bin/time -v` 最大 RSS）：

  | 模式 | 最大 RSS |
  |---|---:|
  | 纯前向 | 26 MB |
  | 前向 + 反向 | 51 MB |

  每次迭代结束后 tape 被释放，RSS 不随迭代次数增长。
- 已知限制：tape 保存的 tensor 会额外持有一次 storage 引用，因此原地
  tensor kernel 遇到保存值时会 COW 分离而不是改写它；但绕过该引用
  （例如手工篡改共享 buffer）仍可能破坏梯度，`SKI_GRAD_CHECK` 检查模式
  可以通过快照发现；不支持 `ref`、生成器、FFI、复数与量化 dtype 的求导。

## 6. 后续优化：O0 正确性护栏

- `Tape.checking` / `SKI_GRAD_CHECK`：`value()` 返回 tensor 副本，
  `backward` 对每个节点比较保存值与快照，被原地修改时报
  `grad.value_modified`；
- `attention` 检测全 mask 行并报 `grad.invalid_value`；
- `cross_entropy` 和 `mse_loss` 对空输入给出明确错误；
- 新增 `check_gradient(traced, plain, x)` 数值梯度对照工具；
- `tests/ski/grad.ski` 增加对应用例（共 34 个）。

后续加强：每个 tape 节点额外保存一个同 buffer 的 tensor view（`pin`），
使底层 buffer 的引用计数大于 1；原地 kernel 的可写判断因此失败并走
copy-on-write，保存值不会被静默改写。该保护不复制数据，只增加一个 storage
句柄；`tests/ski/grad.ski` 新增原地写入回归用例（共 49 个）。


## 4. 测试矩阵

| 维度 | 用例 |
|---|---|
| 基础 op | add/sub/mul/div/neg/matmul/sum/mean 的数值梯度 |
| 形状 | 标量、rank-1、rank-2、视图 |
| 图 | 菱形依赖、同一叶多次使用、detach、深层链 |
| 视图 | reshape/transpose/slice 的 scatter-add |
| 归约 | sum/mean 作为终点、标量中间值 |
| 错误 | 非浮点 dtype、跨 tape、非数值种子 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、TSan、docs sync |
| 内存 | 反复 forward/backward/reset 不增长 |

## 5. 验收标准

- 每个 G1 op 与有限差分一致；
- 菱形图与重复使用梯度正确累加；
- 同一 tape 约束与错误信息稳定；
- AST / VM / JIT 输出一致；
- ASan/UBSan、TSan、全量 ctest、docs sync 通过。

## 7. 后续优化：O1 能力对齐

- 卷积：`conv2d` 支持任意 `stride`、`groups`（按组组合 `slice` / `concat`）、
  `padding`、`dilation` 与 bias；
- attention：新增 `bias` 参数；
- 新原语：`sum_axis` / `mean_axis`（带 `keepdim`）、`bmm`、`concat`；
- dropout：新增 `training` 开关；
- 训练工具：`SGD` / `Adam` 的解耦 weight decay、`learning_rate` /
  `set_learning_rate`、`exponential_decay` / `cosine_decay`、
  `gradient_norm` / `clip_grad_norm`；
- wrapper 访问：`matrix(v)` / `vector(v)`；
- checkpointing：`checkpoint(fn, inputs)` 前向执行后丢弃中间节点，反向在临时
  tape 上重算；`fn` 必须只依赖输入、确定性且无原地副作用；
- `tests/ski/grad.ski` 共 40 个用例，AST / VM / JIT 通过。

## 8. 后续优化：O2 性能

- 复合 kernel 直接指针访问：complex matmul/逐元素、tensor `exp` / `log` /
  `sqrt` / `abs`、`where`、`clamp` 在连续输入时不再逐元素计算
  `flat_byte_offset`；
- 基准（128×64→32→16 MLP，500 次迭代）：

  | 操作 | 优化前 | 优化后 |
  |---|---:|---:|
  | 纯前向 | 96 ms | 58 ms |
  | 前向 + 反向 | 419 ms | 325 ms |

- complex128 matmul：128×128 从 198 ms（5 次）降到 4 ms；
  256×256 从 642 ms（2 次）降到 12 ms（基准见 `tools/bench_tensor.ski`）；
- 剩余项：ARM64 NEON（未在 x86-64 环境验证）、complex 显式 SIMD
  （当前标量内核可被编译器自动向量化）、按 profiling 决定是否继续优化
  `sum_axis` 等标量 kernel。

## 9. 低精度与量化

- `f16` / `bf16`：前向与反向局部计算使用低精度 dtype，梯度累积与 master
  参数使用 `f32`；
- `fake_quantize(x, bits = 8)`：对称量化 + 反量化，反向为 straight-through
  estimator（恒等）；量化误差不可微，master 权重继续由优化器更新；
- 复数 autograd（D3）：
  - 约定：对实值 loss，梯度 `g` 表示实梯度
    `dL/da + i·dL/db`（等价于 `2·∂L/∂z*`）；
  - holomorphic 算子反向使用共轭局部导数（`mul` / `div` / `matmul` /
    `linear`）；
  - `conj` 反向 `conj(g)`；`real` 反向 `g`；`imag` 反向 `i·g`；
  - `sum` / `mean` 支持 complex，反向按 shape 广播；
  - `reshape` / `transpose` / `slice` 是实线性映射，反向不取共轭；
  - `std.nn` / real-only 算子（relu、softmax、cross_entropy、layer_norm 等）
    仍要求实数，可先 `real()` / `imag()` 分解；
  - 测试对实部/虚部分别做有限差分，覆盖 `mul`/`conj`、`Re(z²)`、
    `matmul`、`div`、`real`/`imag`；
  - 后续 E1：新增 `abs` / `abs2` / `angle`（`angle` 依赖新的
    `tensor.atan2`），均有有限差分测试；
  - 后续 E2：新增 `exp` / `log` / `pow`；tensor 层 complex `exp` / `log` /
    `sqrt` / `pow` 落地，`complex64` 保持 `complex64`，只有 `abs` 返回
    `f64`。分支约定：principal branch（`std::log` / `std::pow`），
    `log(0) = -inf`，负实轴 `arg = π`；在 0 和分支切割上梯度不保证有定义；
  - 后续 E3：`mod_relu`、`complex_layer_norm`（详见
    [`complex-nn-plan.md`](complex-nn-plan.md)）；`ComplexVector` 增加
    `op_eq` 与 `iter`，复数容器不实现 `Arithmetic` bundle。
