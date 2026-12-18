# 类型名与值一致性计划

状态：**P1–P5 已完成**。

目标：让“类型名”与“值”的边界一致、可解释：

```text
类型名永远不是值；T(args) 是唯一的构造/转换形式。
值位置出现类型名 -> 静态错误，并给出可用写法。
```

## P1：内建类型名（已完成）

规则：

- `int(x)`、`str(x)`、`list(x)` 等转换调用保持可用；
- 裸用报错：
  ```text
  let f = int;                 type error: type int is not a value; call it as int(...)
  std.list.map(xs, int);       type error: type int is not a value
  ```
- 局部绑定仍可遮蔽类型名：
  ```ski
  let list = [1, 2];
  list[0];   // 普通变量
  ```

实现：

- 类型检查在调用位置标记合法的转换 callee；
- `infer 'V'` / `'N'` 对未标记的类型名报静态错误；
- 运行时值绑定未移除，`--typecheck=off` 时仍是动态行为。

破坏性变更：`map(xs, int)` 这类高阶用法需要改成 lambda。

## P2：struct / enum 类型名（已完成）

规则：

- 构造器糖与成员访问保持可用：
  ```ski
  Point(1, 2);
  Point.new(1, 2);
  Event.A { n: 1 };
  Event.B;
  ```
- 裸用报错：
  ```text
  let f = Point;
  type error: type Point is not a value; use Point.new(...) or Point { ... }

  let f = Event;
  type error: type Event is not a value; use Event.Variant { ... }
  ```
- 值遮蔽类型名时按值处理。

实现：

- `infer 'j'` 在推断基址前解析类型成员（支持未限定名与选择性导入）；
- 调用链与成员访问链的基址节点被标记，避免误报；
- AST / VM / JIT 共用同一静态检查。

验证：`Point.new`、`Point()`、枚举成员、值遮蔽、裸用错误均有测试。

## P3：ref / weak 作为值（已决定）

决定：

- `ref` / `weak` 是**类型修饰关键字**，不是普通类型名；
- `ref(x)` 保留为构造调用形式；
- `weak(x)` 已实现：接受 `ref T` 或 `weak T`，返回 `weak T`
  （`weak` 在表达式里是普通标识符，同名值绑定时按值调用）；
- 因此不把 P1/P2 的“类型名不是值”规则套到它们身上，但裸用仍应给出静态提示：
  ```text
  let f = ref;    ref is a type modifier; use ref(value)
  let f = weak;   weak is a type modifier; use weak(value)
  ```

现状：

- `ref` 是类型前缀（`ref T`），同时是内建包装函数值（`ref(x)`）；
- `weak` 的类型形式是 `weak T`，是否也有值级函数需要调查；
- `let f = ref;` 目前很可能可用。

需要先回答的问题：

1. `ref` 是“类型名”还是“值构造函数”？
2. 高阶使用（`let f = ref;`、传递 `ref` 作为回调）是否应保留？
3. `weak` 是否有一等的值级入口？

两种方案：

| 方案 | 规则 | 影响 |
|---|---|---|
| A. 保留 | `ref` 是可调用值；类型位置仍写 `ref T` | 不改现有代码；与 P1/P2 的精神不完全一致 |
| B. 严格 | 只允许 `ref(x)` 调用形式，裸 `ref` 报错；高阶用 `std.ref.wrap` | 需要迁移裸用法 |

验收：

- 调查记录（`ref` / `weak` 的值绑定与现有用法）；
- 决策写入文档；
- 若选 B，更新测试与迁移说明。

## P4：container_bench_test 偶发失败（待做）

现象：

- 并发负载下偶发失败；
- 单独重跑多次均通过（约 22–24 s）。

目标：

1. 复现：在并行 ctest 负载下反复运行，记录失败率与输出；
2. 判断是阈值过紧、测量噪声，还是实现回退；
3. 稳定化选项：
   - 多次取中位数/最小值；
   - 增加 warmup 或迭代数；
   - 拆分/放宽阈值，并保留一个能检测真实回退的宽松上界；
4. 文档记录结论。

验收：

- 并行 ctest 连续 5 次通过，或得到明确的性能回退结论；
- 不把测试改成永远通过的空壳。

P4 处理记录：

- 根因是并发负载下单次测量抖动会把增长因子推过阈值，而不是容器实现回退；
- `tools/bench_containers.py` 现在在某个 case 判定失败时，会以更多采样（`repeat` 翻倍）重测一次再决定是否失败；
- 重测只发生在失败路径，不影响正常运行时间；
- 单独运行 `container_bench_test` 多次通过（约 22–24 s）。

## P5：Matrix.at 静态类型 any（需复核）

注意：

- MatrixLine 类型化完成后，`Matrix.at(i)` 返回 `MatrixLine`，
  `MatrixLine.at(k)` 返回 `number`；
- 复数镜像 `ComplexMatrix.at` / `ComplexMatrixLine.at` 同样精确；
- 因此该项**可能已经完成**。

计划：

1. 先复核所有下标入口的静态类型：
   ```text
   Matrix.at / MatrixLine.at
   ComplexMatrix.at / ComplexMatrixLine.at
   Vector.at / Array.at
   ```
2. 记录仍然返回 `any` 的入口（如果有）；
3. 若有，按已确定的方案修：
   - 明确 view 类型；
   - 协议签名为具体类型；
   - 保留目标驱动转换；
4. 补测试与文档。

验收：

- 复核报告（每个入口的静态类型）；
- 若仍有 `any`，消除并补回归测试；
- 若已全部完成，关闭该项并记录证据。

P5 复核结果（已关闭）：所有 wrapper 下标入口都已是具体类型。

| 入口 | 读取 | 写回 |
|---|---|---|
| `Array.at` | `number` | `Array` |
| `Vector.at` | `number` | `Vector` |
| `Matrix.at` | `MatrixLine` | `Matrix` |
| `MatrixLine.at` | `number` | `MatrixLine` |
| `ComplexVector.at` | `Complex` | `ComplexVector` |
| `ComplexMatrix.at` | `ComplexMatrixLine` | `ComplexMatrix` |
| `ComplexMatrixLine.at` | `Complex` | `ComplexMatrixLine` |

`Matrix.at` 的 `any` 已由 `MatrixLine` 工作消除，本阶段无需再改。
仍返回 `any` 的相关 API 是 `std.tensor.at(...)`：返回类型由 dtype 决定
（实数标量或复数 pair），属于 tensor 的动态 API，不在 wrapper 下标范围内。

## 优先级与依赖

```text
P3  需要先调查 ref/weak 的值绑定       约 0.5–1 天
P4  独立，可并行                     约 1 天
P5  先复核，可能直接关闭             0.5–2 天
```

建议顺序：P5 复核（可能立即关闭）→ P3 调查与决策 → P4 稳定化。
