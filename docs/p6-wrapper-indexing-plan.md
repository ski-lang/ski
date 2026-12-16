# P6 wrapper 下标计划

目标：给 `Array` / `Vector` / `Matrix` 提供下标语法，语义是**降维**，底层复用
tensor 的共享 storage view；不给 tensor 增加下标语法。

## 1. 已确认的设计

### 1.1 方法集

为兼容已有容器类型，`Indexable` 的方法集包括：

- `get`：读取一层下标；
- `set`：写回一层下标；
- `length`：当前第一维大小；
- 泛型参数：索引类型与元素类型（`Indexable[K, V]`；若 `set` 返回容器，
  则需要容器参数 `Indexable[C, K, V]`）。

### 1.2 下标即降维

```text
Matrix (rank 2) --m[i]--> Vector (rank 1) --v[j]--> number (rank 0)
Array  (rank 1) --a[i]--> number
Vector (rank 1) --v[i]--> number
```

`length(m)` 是行数，`length(m[i])` 是列数。

### 1.3 来源决定类型家族，rank 只决定形状

- tensor 来源永远是 `tensor`，即使降维到 1 维也不变成 `Vector` / `Matrix`；
- `Matrix` 来源按剩余 rank 得到 `Matrix`（rank 2）或 `Vector`（rank 1）；
- `Vector` / `Array` 来源得到标量；
- `dict` 等键查找容器不适用降维规则。

### 1.4 View 只是索引

- View 不是一等类型，也不进入类型系统；
- 作为右值时，索引结果物化为普通值；
- 绑定到新变量后是普通 COW 值：`let row = m[i]` 之后写 `row` 不修改 `m`；
- 只有左值链 `m[i][j] = v` 才写回基址。

### 1.5 Matrix view 接口与 tensor 对齐

| tensor 操作 | Matrix 对应 | 返回类型 |
|---|---|---|
| `slice(dim, start, stop)` | `m.slice(dim, start, stop)` | `Matrix` |
| `slice_multi(starts, stops)` | `m.slice_multi(starts, stops)` | `Matrix` |
| `transpose()` | `m.transpose()` | `Matrix` |
| `squeeze(dim)` | `m.squeeze(dim)` | `Vector` |
| `unsqueeze(dim)` | `m.unsqueeze(dim)` | `tensor` |
| `reshape(shape)` | `m.reshape(shape)` | `tensor` |
| `strides()` / `shape()` / `is_contiguous()` | 同名 | 元数据 |
| `contiguous()` | `m.contiguous()` | `Matrix`（副本） |
| — | `m.row(i)` / `m.col(j)` | `Vector`（view） |

规则：rank 保持 → 原 wrapper；rank 静态减少 → 低 rank wrapper；rank 未知或
增加 → `tensor`。

## 2. 待决策

1. 协议方法名：`get` / `set`，还是 `at` / `set_at`？
   `Matrix` 已有 `get(i, j)` / `set(i, j, v)`，同名不同元数会冲突。
2. `set` 的形式：
   - `set(self, index, value): C`（与 tensor / wrapper 现有 `set` 一致）；
   - 或 `set(&self, index, value)`（与 `_in_place` 一致，但需要新名字）。
3. `m[i][j] = v` 第一版：报错并提示 `m[i] = m[i].set(j, v)`，还是直接脱糖？
4. rank 0 的 tensor 结果：0 维 tensor 还是 `number`？
   建议保持 0 维 tensor，取标量用 `tensor.get`。
5. `string` / `bytes` 等只读容器：是否拆出只读协议，不要求实现 `set`？
6. 协议是否拆分 `Indexable`（读）与 `MutableIndexable`（写）。

## 3. 开发阶段

### P6.0 语义定稿（0.5–1 天）

- 决定第 2 节的问题；
- 写测试矩阵；
- 明确 `Indexable` 的最终签名与命名。

验收：文档中的协议、类型规则、错误信息全部确定。

### P6.1 只读下标（1–2 天）

- 定义协议与 `Array` / `Vector` 的 impl（补 `length` 别名）；
- typecheck 的 `'G'` 分支按来源类型推断；
- 读路径返回物化值；
- AST / VM / JIT 只读测试。

验收：`a[i]`、`v[i]` 在三个后端一致；没有写回。

### P6.2 Matrix 两层只读（1–2 天）

- `m[i]` 返回 view-backed `Vector`（复用 `row(i)`）；
- `m[i][j]` 读取标量；
- 别名测试：`let row = m[i]; row[j] = v` 不修改 `m`。

验收：`m[i]` 为 O(1) 读，不复制整行。

### P6.3 左值写回（1–2 天）

- `m[i] = v` 写回；
- `m[i][j] = v` 脱糖或优化为 `set_in_place`；
- 覆盖变量、字段、下标、ref target 作为基址；
- 错误：非 place、越界、只读容器。

验收：写回后基址更新；非 place 有稳定诊断。

### P6.4 文档与验收（1 天）

- 更新 `docs/stdlib.md`、`SYNTAX.md`；
- 全矩阵：ctest、JIT、ASan/UBSan、TSan；
- 记录基准：`m[i]` 读 vs 整行复制。

验收：文档与实现一致；docs sync 通过；全量测试通过。

总工作量估计：4–7 天。

## 4. 测试矩阵

| 维度 | 用例 |
|---|---|
| 来源 | tensor、Matrix、Vector、Array、dict |
| rank | 2 → 1、1 → 0、0 |
| 读写 | 读、`a[i] = v`、`a[i][j] = v` |
| 位置 | 变量、参数、字段、下标、ref target |
| 别名 | `let row = m[i]` 后写 row、两个变量共享 tensor |
| 错误 | 越界、非 place、只读、不可变 |
| 后端 | AST、VM、JIT |
| 工具 | ASan/UBSan、TSan |

## 5. 风险

| 风险 | 缓解 |
|---|---|
| 运行时 rank → 类型的动态返回 | 只允许静态确定的返回类型；未知 rank 返回 tensor |
| `m[i][j] = v` 写回复杂 | 第一版可先报错；脱糖用现有 `set` / `set_in_place` |
| 协议方法名冲突 | 先用 `at` / `set_at`，wrapper 再提供 `get` / `set` 别名 |
| View 逃逸产生隐藏别名 | View 只存在于索引内部；绑定即物化 |
| JIT 覆盖不足 | 沿用 `STORE_BACK` 回退策略，统计回退 |

## 6. 验收标准

- `a[i]` 每层下降一个维度，类型符合来源规则；
- `m[i]` 读取不复制整行（storage view）；
- `m[i][j] = v` 写回 `m`，`let row = m[i]` 不写回；
- 不给 tensor 增加下标语法；
- AST / VM / JIT 输出一致；
- docs sync、全量 ctest、sanitizer 通过。
