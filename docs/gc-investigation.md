# GC heap-use-after-free 排查记录

状态：**已修复**。

## 1. 现象

ASan + 强制 GC：

```bash
ASAN_OPTIONS=detect_leaks=0 SKI_GC_STRESS=1 \
  ./build-asan/ski examples/train/mlp.ski
```

报告：

```text
heap-use-after-free
READ of size 4 in drain (src/interpreter/gc.cpp:174)   // switch (v->type)
freed by: freeval <- assign_symbol_direct <- run_param_op (StoreParam)
allocated by: dupval <- run_symbol_op (LoadName)
```

AST 与 VM 后端都会出现。

## 2. 根因

`call_value_args_impl`（`src/interpreter/eval_call.cpp`）在调用前注册
`gc_root_scope`，并用快照方式保存参数：

```cpp
gc_root_scope roots(active_scope_context());
roots.add(callee);
roots.add_all(args);   // 快照：复制裸指针
```

随后 `invoke_value` → `invoke_function_body` 把参数所有权转移给被调函数的
参数符号，并执行 `args.clear()`。但 root scope 里的快照不会随
`args` 清空而更新，仍然指向这些值。

被调函数再次给同一个参数赋值时（`StoreParam` →
`assign_symbol_direct`），旧值被 `freeval` 释放。下一次 cycle collection
从 root scope 标记这个快照指针，就读取了已释放的 `value_t`。

这是运行时既有的生命周期缺陷；`std.grad` / `std.train` 的复杂调用图只是让它
更容易被触发。

## 3. 修复

在 `call_value_args_impl` 中改为跟踪**活的 vector**：

```cpp
roots.add(callee);
roots.add_vector(&args);
```

`gc_root_scope::add_vector` 在标记时重新读取 vector 内容；`args.clear()` 后
不再标记已转移的值（它们由被调函数的 scope/参数符号持有，本身就是 root）。

同时删除其他调用点中与 `add_vector(&args)` 重复的 `add_all(args)` 快照，避免
同类悬空指针。

## 4. 验证

- `gc_mlp_dict.ski`（`std.train.epoch` + dict collate + MLP + SGD）在
  `SKI_GC_STRESS=1` + ASan 下通过；
- `examples/train/mlp.ski` 在相同条件下通过；
- AST / VM / JIT 输出一致。

## 5. 相关命令

```bash
ninja -C build-asan ski
ASAN_OPTIONS=detect_leaks=0 SKI_GC_STRESS=1 ./build-asan/ski examples/train/mlp.ski
```
