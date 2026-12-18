# Wrapper 切片 step（strided view）实现计划

状态：**已实现**。

目标：让 `a[i:j:k]` / `v[i:j:k]` / `m[a:b:k]` / 复数 wrapper / line view 支持任意
非零 step。当前 `B_slice` 在 step 非 1 时对 wrapper 报

```text
slice step is only supported for list, string, or bytes; <Type> slices are views
```

背景记录见 `docs/roadmap.md` 的“Wrapper 切片 step / strided view（待办）”：
tensor view 已支持 stride + offset，正 step 可以通过 `stride *= step` 构造；
负 step 需要带符号 stride 或反转拷贝；`Sliceable` 协议签名已携带 step。

## 1. 语义

复用 `normalize_slice(length, start, stop, step)` 的 Python 规则：

```text
k > 0:  默认 start=0, stop=n, 负数边界加 n，越界截断
k < 0:  默认 start=n-1, stop=-1，负数边界加 n，越界截断
k == 0: 报 slice step cannot be zero
```

结果长度为 `max(0, ceil((stop - start) / k))`。

### 1.1 正 step（k > 0）

零拷贝 view：

```text
shape[dim]  = ceil((stop - start) / k)
stride[dim] = base_stride[dim] * k
offset      = base_offset + start * base_stride[dim] * itemsize
```

tensor 层的 `tensor_make_view(base, shape, strides, offset, error)` 已经支持
任意 stride/offset，因此只需要构造参数并校验 span。

### 1.2 负 step（k < 0）

tensor storage 的 strides 是**无符号** `std::size_t`，不能直接表示负 stride。
两个选项：

| 方案 | 说明 | 代价 |
|---|---|---|
| V1（推荐先做） | 反转后的稠密拷贝，结果是新 tensor，不是 view | 简单、安全；失去别名/写回 |
| V2（后续） | 把 strides 改为有符号，并审计所有 kernel | 影响面大，风险高 |

计划采用 V1：负 step 返回反转副本，并在文档中明确它与正 step 的 view 语义
不同。之后如果需要零拷贝负 step，再单独评估 V2。

### 1.3 边界情况

- step 为 0：统一报错；
- 空切片（start >= stop 且 k > 0，或反向）：合法，shape 对应维为 0；
- `length()` 仍通过 `slice_axis_length()`（回退 `length()`）归一化；
- 负数 start/stop：由归一化处理，wrapper 不自行解释。

## 2. 视图与写回

- step == 1：保持现有 view + 切片赋值语义；
- step != 1：
  - 读取返回 strided view（正 step）或反转副本（负 step）；
  - 切片赋值 `a[i:j:k] = v` **暂不支持**，报明确错误
    （`cannot assign to a strided slice` 或沿用 `cannot assign through this expression`）；
  - 需要写入时先 `contiguous()`，或使用显式索引 `set_many` / `set_at`；
- 链式 `m[0:2:2][1:3]`：`_slice_axis` 继续递增，strided view 继续参与 view 链；
- `to_vector()`：只做“去掉长度为 1 的轴”的 reshape，非连续布局仍允许；
- 需要连续布局的算子会报 `tensor.not_contiguous` 或走标量路径，调用方按需
  `contiguous()`。

## 3. 实现位置

### tensor 层

- 扩展 `std.tensor.slice(t, dim, start, stop[, step])`：
  - 省略 step 或 step == 1 时行为不变；
  - step > 0 构造 view；
  - step < 0 返回反转副本；
- 或新增内部分支 `tensor_slice_step_view`，公开 API 仍走 `slice`；
- 增加边界校验：`dim < rank`、`start` / `stop` 已归一化、
  `step != 0`、span 不越界。

### B_slice

- 去掉“wrapper step != 1”的拒绝；
- 归一化后把 `start / stop / step` 传给 struct 方法；
- step == 1 时仍按两参调用，保持与旧 `slice_range(start, stop)` 兼容；
- step != 1 时按三参调用；接收者没有三参实现时给出清晰错误。

### wrapper 方法

为以下类型的 `slice_range` 增加 `step: int = 1`：

```text
Array, Vector, Matrix, MatrixLine
ComplexVector, ComplexMatrix, ComplexMatrixLine
```

- `set_slice_range(start, stop, step, value)` 在 step != 1 时报错；
- 对负 step，`slice_range` 内部调用 tensor 的反转拷贝；
- 各类型越界检查仍然在归一化之后，保持现有错误 kind。

### 兼容性

- 既有两参 `slice_range(start, stop)` 的用户类型继续可用（step == 1 路径）；
- 三参是新增能力；
- 协议签名 `Sliceable.slice_range(start: int?, stop: int?, step: int?)`
  已在协议层携带 step，无需改协议。

## 4. 阶段

### W0：契约（本文件）

冻结语义、负 step 策略、写回策略和测试矩阵。

### W1：tensor 正 step view

- `tensor.slice` 可选 step；
- `tensor_make_view` 构造与 span 校验；
- 单元测试：1D / 2D / 负数边界 / 空切片 / step 0 报错；
- 与 `SKI_SIMD` 无关（view 构造不涉及 kernel）。

验收：`tensor.slice(t, 0, 1, 9, 2)` 与手动 gather 的元素一致，且共享 storage。

### W2：B_slice 与 wrapper 正 step

- B_slice 传递 step；
- wrapper `slice_range` 三参实现；
- 链式切片、整数下标组合、line 类型；
- 测试正 step 的 view 行为。

验收：`v[::2]`、`m[0:3:2][1:4:2]`、`cm[::2]` 返回预期 view。

### W3：负 step 与边界

- tensor 反转拷贝；
- wrapper 负 step；
- 空切片与极端边界；
- 文档标注“负 step 不是 view”。

验收：`v[::-1]`、`m[::-1]`、`m[3:0:-1]` 值与 Python 语义一致。

### W4：写回策略、文档、基准与收尾

- 拒绝非单位 step 的切片赋值，错误信息稳定；
- 更新 `docs/wrapper-indexing.md`、`SYNTAX.md`、`docs/stdlib.md`；
- 基准：连续 vs strided view 的后续运算；`contiguous()` 前后对比；
- ASan/UBSan、TSan、全量 ctest、docs sync；
- 移除 roadmap 的待办条目。

### W4 验收记录

- 切片赋值：非单位 step 报
  `slice assignment with a step is not supported`；
- 文档：`docs/wrapper-indexing.md`、`SYNTAX.md`、`docs/stdlib.md`、
  `docs/roadmap.md` 已同步；
- 基准（`tools/bench_tensor.ski`，1024×1024 隔列取 512×1024，20 次）：

  | 操作 | 耗时 |
  |---|---:|
  | `sum` strided view | 92 ms |
  | `sum` contiguous | 2 ms |
  | `contiguous()` + `sum` | 97 ms |
  | `add` strided view | 271 ms |
  | `add` contiguous | 3 ms |

  非连续运算走标量逐元素路径，明显更慢。建议：
  - view 会重复参与计算时，先 `contiguous()`（`add` 场景约 3 倍收益）；
  - 只做一次便宜操作（如单次 `sum`）时，拷贝成本与标量路径相当，未必值得；
  - 负 step 本来就是副本，不涉及此问题。
- ASan/UBSan 定向测试、全量 ctest、docs sync 通过。

## 5. 测试矩阵

| 维度 | 用例 |
|---|---|
| step | 1、2、3、大于长度、负 1、负 2 |
| 边界 | 省略 start/stop、负数、越界截断、空切片、step 0 |
| 来源 | Array、Vector、Matrix、MatrixLine、ComplexVector、ComplexMatrix、ComplexMatrixLine |
| 链式 | `m[a:b:k][c:d:k]`、`m[i][a:b:k]`、`m[a:b:k][j]` |
| 语义 | view 与副本的别名差异、COW、写回拒绝 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、TSan、docs sync |

## 6. 风险与对策

| 风险 | 对策 |
|---|---|
| 负 step 语义不一致 | 明确 V1 为副本，文档、测试标注 |
| strided view 后续运算变慢 | 基准驱动；必要时提示 `contiguous()` |
| reshape 失败 | 仅做单例轴移除；失败时给出 `tensor.not_contiguous` |
| 写穿透共享 storage | 非单位 step 拒绝赋值；单位 step 保持 COW 规则 |
| offset / span 计算错误 | 单测覆盖 offset、负数边界、空切片 |
| `_slice_axis` 与 line 状态交互 | 复用现有 line 测试矩阵 |
| 兼容性 | step == 1 走旧两参路径 |

## 7. 工作量估算

```text
W0  0.5 天
W1  1–2 天
W2  1–2 天
W3  1–2 天
W4  1–2 天
```

总计约 1 周，W1/W2 是主要实现，W3 决定负 step 的用户体验。
