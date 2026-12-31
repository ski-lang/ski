# Native AOT 前端类负载性能优化计划

| 项 | 内容 |
| --- | --- |
| 状态 | P1 / P2 目标已达成（2026-12-25）；P3 第一阶段 / 第二阶段已落地（2026-12-26），Windows 实机与长期固定机器门禁待补齐 |
| 定位 | [`backend-optimization-plan.md`](backend-optimization-plan.md) U0–U8 标量优化之后的第二阶段：面向编译器前端 / 混合运行时负载的 AOT 优化，为前端 / 中端自举准备性能条件 |
| 关联 | [`backend-optimization-plan.md`](backend-optimization-plan.md)、[`aot-plan.md`](aot-plan.md)、[`native-frame-plan.md`](native-frame-plan.md)、[`roadmap.md`](roadmap.md)、[`ipc-native-protocol.md`](ipc-native-protocol.md) |

## 1. 背景与基线

U0–U8 已完成标量快路径并签核，AOT 在纯标量循环 / 状态机负载上接近 C `-O3`。但新增的编译器前端类 / 混合负载基线显示：

- JIT 在混合负载上最快；
- AOT 在 string / dict / list / struct / closure / 方法路径上仍慢于 VM / JIT；
- 当前 AOT 主要依赖 generic helper lowering，标量计划不覆盖这些函数。

本机 Linux x86-64 Release 基线（`benchmarks/bench_compiler_baseline.json`，由 `python3 tools/bench_backends.py --bin ./build/ski --suite compiler --backends vm,jit,aot --repeats 3 --rss --write-baseline ... --check` 生成）：

| 负载 | VM(ms) | JIT(ms) | AOT(ms) | AOT/VM | AOT/JIT |
| --- | ---: | ---: | ---: | ---: | ---: |
| `frontend_lex_bench` | 219 | 66 | 159 | 0.73× | 2.41× |
| `frontend_parse_bench` | 203 | 60 | 245 | 1.21× | 4.08× |
| `frontend_typecheck_bench` | 260 | 138 | 209 | 0.80× | 1.51× |
| `runtime_mixed_bench` | 313 | 52 | 343 | 1.10× | 6.60× |

Native IPC 基线（`benchmarks/bench_native_ipc_baseline.json`，`--samples 3 --iterations 30`）：

- `entry_bytes=298`、`image_bytes=71085`、`aot_build_ms≈132`
- `worker_start_ms≈7.0`、`first_call_ms≈8.4`
- `repeat_p50_ms≈0.81`、`repeat_p95_ms≈0.99`
- `worker_rss_mb≈25.0`

基线是机器本地参考，固定机器上使用 `--write-baseline` / `--baseline` 建立相对门禁；共享 CI 只校验结果一致和 smoke。

## 2. 根因假设（按 AOT 代码路径）

1. **名称 / 常量字符串重复分配**：`LoadGlobal` / `StoreGlobal` / `CallMethod` / `GetFieldName` / `GetFieldOrEnum` / `Import` / `ExportName` 等 generic lowering 在每次执行时调用 `make_string` 构造名称并 `release_value`，即使名称来自编译期常量。
2. **generic 调用分派过重**：`Call` / `CallMethod` 统一走 `call_value_checked` / `call_method_value_checked`，`std.dict.has`、`std.list.append`、`str` 等静态可解析 builtin 仍经过 namespace / 字段查找和通用 call helper。
3. **容器 / 字符串 / bytes 无类型化快路径**：`GetIndex` / `AssignIndex` / `ListAppendSelf` 等走 `get_index` / `index_write` 通用 helper；`frontend_lex_bench` 的 `source[i]` + `int(...)` 逐字节访问仍承担通用分派。
4. **generic 帧槽位访问开销**：`LoadSlot` / `StoreSlot` / `LoadParam` / `StoreParam` 通过 `frame_slot` / `slot_store` / `param_store` helper，并伴随 `dup_value` / `release_value`；AOT 未缓存槽位地址，也没有借用值生命周期优化。
5. **结构体 / 闭包 / 方法调用开销**：`ParseResult` 等小结构体逐次 `new_construct` / 字段 helper；`Item.score` 等方法调用需要名称字符串与通用方法查找；非标量函数直接调用 ABI 尚未覆盖（现有 direct-call ABI 只服务 scalar 函数）。
6. **临时对象 / 引用计数**：generic 栈模型在 helper 边界频繁 `dup_value` / `release_value`，小结构体和临时容器分配难以栈上化或复用。

以上假设需在阶段 P0 通过拆分基准和 profile 验证，不直接按猜测大改。

## 3. 目标与非目标

### 目标

- 让 AOT 在编译器前端类 / 混合负载上不慢于 VM，并逐步接近 JIT；
- 保持 native runtime 严格零 VM 回退，不引入 VM / JIT / 前端依赖；
- 保持语义、错误位置、所有权 / COW、GC root、`&self` / handler / defer / fiber 行为不变；
- 通过版本化 helper 表 / provider ABI 扩展，保持 `ski_native_runtime` 与 native image 的边界；
- 为后续真实 lexer / parser / typechecker 自举原型提供可量化的性能基线。

### 非目标

- 不重写 C++ 运行时、GC、值表示或镜像加载器；
- 不引入 JIT 式 deopt / OSR / per-pc liveness / 多级优化；
- 不改变语言语义、公共 API、`bytecode` / `native` 级别边界；
- 不提前替换直接脚本 / REPL 的 C++ 前端；
- 不为共享 CI runner 设置绝对耗时断言。

## 4. 分阶段计划

### P0：拆分测量与基线固化（0.5–1 天）

- 在现有 4 个 compiler suite 基准之外，增加或临时运行聚焦微基准，分别隔离：
  - global / name 读取与写入；
  - struct 字段读写、struct 构造 / 返回；
  - method / closure / builtin 调用；
  - string / bytes 索引、长度、比较、hash；
  - list / dict 索引读写与字符串 key 查找；
  - generic 帧槽位 / 参数读写。
- 用 profile（如 `perf`）和可选 helper 计数确认 P1 的优先级；不把猜测当结论。
- 固定机器记录 `--suite compiler --repeats 3 --rss` 与 `bench_native_ipc.py` 的基线 JSON。
- 保持 `compiler_bench_test` / `native_ipc_bench_test` 为共享 CI smoke（结果一致 + 基本可运行）。

验收：

- 各微基准结果在 VM / JIT / AOT 一致；
- 能指出每个 compiler suite 基准的主要耗时来源和首要 helper / 指令路径；
- 基线命令与阈值记录在文档中。

#### P0 实施记录（2026-12-25）

- 新增 `--suite micro` 共 10 个聚焦基准：`micro_global_bench`、`micro_struct_bench`、`micro_method_bench`、`micro_closure_bench`、`micro_builtin_bench`、`micro_bytes_bench`、`micro_string_bench`、`micro_list_bench`、`micro_dict_bench`、`micro_slot_bench`；`micro_bench_test` 作为 CI smoke。
- 固定机器基线文件：
  - `benchmarks/bench_compiler_baseline.json`
  - `benchmarks/bench_micro_baseline.json`
  - `benchmarks/bench_native_ipc_baseline.json`
- Micro 基线（ms，`--suite micro --backends vm,jit,aot --repeats 3 --rss`）：

  | 微基准 | VM | JIT | AOT | AOT/VM |
  | --- | ---: | ---: | ---: | ---: |
  | `micro_global_bench` | 167 | 3 | 224 | 1.34× |
  | `micro_struct_bench` | 156 | 47 | 159 | 1.02× |
  | `micro_method_bench` | 276 | 9 | 382 | 1.38× |
  | `micro_closure_bench` | 252 | 22 | 254 | 1.01× |
  | `micro_builtin_bench` | 202 | 158 | 163 | 0.81× |
  | `micro_bytes_bench` | 178 | 79 | 141 | 0.79× |
  | `micro_string_bench` | 75 | 37 | 58 | 0.77× |
  | `micro_list_bench` | 146 | 64 | 120 | 0.82× |
  | `micro_dict_bench` | 131 | 72 | 107 | 0.82× |
  | `micro_slot_bench` | 249 | 15 | 191 | 0.77× |

- AOT 镜像 `perf record -e cycles:u -F 4000` 采样结论（热点按占比较高的符号归纳）：
  - `frontend_lex_bench`：`freeval` 11.3%、`dupval` 6.7%、`push_scope_impl` 5.0%、`do_compare` 3.9%、`truthy` 3.9%、`diag_set_location` 3.9%、`call_builtin_inner` 2.8%；主因是 generic boxed 栈 / 引用计数 / scope / 比较 / builtin 分派，bytes 类型化快路径（P2）之外 P1 的 scope / refcount 也有明显收益。
  - `frontend_parse_bench`：`find_builtin_method` 10.2%、`freeval` 4.7%、`dupval` 4.3%、`memmove/strlen/hash/malloc` 显著、`newstrval` 1.8%；主因是字段 / 方法查找、名称字符串和结构体分配。
  - `frontend_typecheck_bench`：`freeval` 10.0%、`dupval` 5.8%、`call_builtin_inner` 5.8%、`strlen` 3.9%、`newstrval` 3.6%、string ref_release 2.9%、`value_equals` 2.8%、`dict_find_index_raw` 2.7%；主因是 generic boxing / refcount、builtin 分派、字符串分配与 dict 查找。
  - `runtime_mixed_bench`：`find_builtin_method` 7.4%、`push_scope_impl` 6.5%、`freeval` 4.7%、`strlen` 3.6%、`dupval` 3.4%、`gc_roots_push_visitor` 1.9%、`try_native_call` 1.8%、`apply_binary_value` 1.8%；主因是方法查找、scope / frame 生命周期和 boxing。
  - 微基准进一步确认：`micro_global_bench` 的 `newstrval` 8.7% + `strlen` 5.1% 来自全局名称重复构造；`micro_method_bench` 的 `find_builtin_method` 12.1% 来自每次方法调用都先查 builtin 方法表；`micro_closure_bench` 的 `push_scope_impl` / `popscope` / `frame_values::reset` / `gc_roots_push_visitor` 来自每次闭包调用的帧 / scope 生命周期。
- 风险记录：`micro_string_bench` 在把迭代放大到 512 rounds（或 texts 扩大到 2048）时 AOT 出现 `SIGSEGV`，VM / JIT 正常；当前基线保留可稳定运行的 128 rounds，并把该稳定性问题列为 P1/P2 优化前必须单独定位的前置项。

### P1：消除 generic lowering 的固定开销（2–4 天）

优先级最高、语义风险最低。

1. **常量名称缓存 / raw-name helper**
   - 避免 `LoadGlobal` / `StoreGlobal` / `CallMethod` / `GetFieldName` / `GetFieldOrEnum` / `Import` / `ExportName` / `BindName` / `DefineName` 每次构造临时字符串。
   - 方案二选一或组合：
     - 在函数 / 模块 prologue 预创建并持有常量字符串值，后续复用；
     - 或 helper 表追加 `*_named` 入口，直接接收 `const char* + len`，内部按需缓存 / 查找，不生成临时 `value_t*`。
   - 所有 helper 表新增项 append-only，递增 `kSkiAotHelpersVersion`，同步 provider / manifest 校验。

2. **静态 builtin 直接分派**
   - 编译 / 类型检查阶段记录可静态确认的 builtin `functype`（放入 `CallDesc` 或指令 side metadata，并带失效 / guard 规则）。
   - AOT 对 `std.*` 静态调用生成直接 builtin helper 调用，绕过 namespace / 字段查找和 `call_value_checked`；优先覆盖基准中的热点：`str`、`int`、`std.dict.has/get`、`std.list.append/length`、`std.string.*`、`std.bytes.*`。
   - 若 namespace / 绑定可能被动态重绑定，入口或调用点 guard 失败时回退 generic 路径，保持语义。

3. **字段 / 方法名称与静态查找快路径**
   - 对静态已知 struct / enum 类型，记录字段索引或方法入口，生成带类型 guard 的字段 / 方法快路径；未知 / 动态目标回退 generic。
   - 至少先消除字段 / 方法名临时字符串和通用 `get_field_or_enum` 二次查找。

4. **generic 帧槽位地址缓存与 scope / frame 生命周期**
   - 在函数 prologue 缓存 `frame_slot_address` / `frame_param_address`（或提供更轻量的 slot get/store helper），减少逐 op 的 `frame_slot` / `slot_store` 调用。
   - 优化函数 / 循环块的 `PushScope` / `PopScope` 与 `scope_t` 分配，减少 `push_scope_impl` / `popscope` / `scope_t::~scope_t` / `register_scope` 开销；不能改变块作用域、闭包捕获和错误清理语义。
   - 保持现有所有权与 GC root 规则；对借用值不引入悬垂引用。

5. **临时 `dup_value` / `release_value` 收敛**
   - 在 generic lowering 中优先消除没有所有权变化的临时 `dup_value` / `release_value`（借用读取、栈值 move、只读参数 / 槽位访问）。
   - 先做保守的局部模式，任何可能逃逸 / 跨 GC safepoint / 存入容器的值仍按现有所有权规则处理；不改变 COW / GC 语义。

验收（P1 exit）：

- 4 个 compiler suite 基准 AOT 均 **不慢于 VM**；
- 相对本计划基线，4 个基准 AOT 几何平均下降 ≥ 20%；
- AOT 结果、错误、`SKI_SCALAR_FASTPATH=0` / 各后端开关、AST / VM / JIT / AOT 差分全部一致；
- native strict scan 0 skip / 0 runtime fallback；GC stress、ASan / LSan / TSan 通过；
- AOT build / image bytes / RSS 相对基线回退不超过 25%（固定机器门禁）。

#### P1 实施记录（2026-12-25）

- **raw-name helpers**：helper 表 append-only 增加 `load_global_named` / `store_global_named` / `check_redefine_named` / `get_field_named` / `call_method_value_checked_named`（`kSkiAotHelpersVersion = 69`）；AOT lowering 对 `LoadGlobal` / `StoreGlobal` / `CompoundGlobal` / `IncDecGlobal` / `CheckRedefine` / `CallMethod` / `GetFieldName` / `GetIndexBaseCached` 直接传编译期常量 `const char* + len`，不再每次构造并释放临时字符串值；`get_field_or_enum` 改用栈上 borrowed string probe，去掉临时 `newstrval` 与多余容器 refcount。
- **builtin / 方法查找**：
  - `call_builtin_inner` 由线性扫描 `kBuiltinDispatch` 改为按 `functype` 的静态 O(1) dispatch 表；
  - `find_builtin_method` 改为按 receiver 分组的 `string_view` hash 索引；
  - `read_member_value` 对 `builtin_receiver::none` 的接收者（struct / enum / scalar 等）跳过 builtin 方法解析。
- **AOT block scope 裁剪**：对没有 block-scope names / defers / handlers / patterns / iterators 的 slot-backed BytecodeIr，省略 `PushScope` / `PopScope` helper 调用，匹配 VM fast-frame 的 `block_scopes` 规则。
- **结果**（固定机器 Linux x86-64 Release，`--suite compiler --repeats 3 --rss`；新基线已更新到 `benchmarks/bench_compiler_baseline.json`）：

  | 负载 | P0 AOT(ms) | P1 AOT(ms) | P1 VM(ms) | P1 JIT(ms) | AOT 变化 |
  | --- | ---: | ---: | ---: | ---: | ---: |
  | `frontend_lex_bench` | 159 | 122 | 204 | 59 | -23% |
  | `frontend_parse_bench` | 245 | 181 | 183 | 58 | -26% |
  | `frontend_typecheck_bench` | 209 | 160 | 239 | 126 | -23% |
  | `runtime_mixed_bench` | 343 | 257 | 272 | 51 | -25% |

  4 个基准 AOT 均不慢于 VM，几何平均下降约 **24.5%**；AOT image bytes 相对 P0 基线略降或持平，build / RSS 无不可解释回退。
- **验证**：`compiler_bench_test`、`micro_bench_test`、`native_ipc_bench_test`、`perf_baseline_test`、`aot_probe_test`、`bytecode_ir_codec_test`、`ipc_native_protocol_test`、`native_ipc_test`、`vm_differential_test`、`backend_switches_test`、`docs_sync_test`、`native_strict_scan_test`、`ski_tests`、`ski_vm_tests`、`gc_stress_test`、`scalar_stress_test`、ASan/UBSan + LSan `scalar_stress_*`、TSan `scalar_stress_tsan_test` 通过；`aot_probe_test` 在 `ASAN_OPTIONS=detect_leaks=0`（CI 配置）通过。
- **后续**：P1 的高收益项已达成 exit；槽位地址缓存、静态 builtin lowering 细化与更大范围 `dup_value` / `release_value` 收敛按 profile 继续在 P2 / P3 推进。

### P2：类型化引用 / 容器 / 结构体快路径（1–2 周）

在 P1 固定开销下降后，针对 `frontend_lex_bench`、`frontend_typecheck_bench`、`runtime_mixed_bench` 的结构性差距。

1. **Typed reference 快路径元数据**
   - 在 `ScalarPlan` 之外或作为其扩展，为保守静态已知的 `string` / `bytes` / `list` / `dict` / `struct` / `enum` 槽位 / 参数 / 返回值记录类型事实与 guard 条件。
   - 仍以版本化 helper 表为 ABI 边界；生成代码不直接依赖 `value_t` 布局。
   - 入口 guard 失败回退 generic native entry，零 VM 回退。

2. **bytes / string / list / dict 快路径**
   - `bytes` / `string`：length、索引读取（含 byte / char 结果直接与标量运算衔接）、比较 / hash 常用路径。
   - `list` / `dict`：length、索引读取 / 写入、字符串 key 查找与常见 update；保持 COW / 错误 / 边界语义。
   - 优先从基准实际热路径开始，避免先做完整通用容器优化。

3. **struct 字段 / 构造 / 返回快路径**
   - 静态已知 struct 的字段读写按字段索引直接访问，构造走更轻量的 typed helper；
   - 评估非逃逸小结构体（如 `ParseResult`）的栈上化 / 字段标量化；若需要逃逸分析，先做保守的局部模式，不能影响语义 / GC。

验收（P2 exit）：

- `frontend_lex_bench` / `frontend_typecheck_bench` AOT ≤ 1.5× JIT；
- `frontend_parse_bench` / `runtime_mixed_bench` AOT ≤ 2.5× JIT，且相对基线下降 ≥ 50%；
- 容器 COW、边界错误、GC stress、ASan / LSan / TSan、native strict scan 全部通过；
- 新增 / 修改的 BytecodeIr / manifest / helper 版本测试与 round-trip 测试通过。

#### P2 实施记录（2026-12-25）

- **helper / lowering 快路径**（helper 表 append-only，`kSkiAotHelpersVersion = 70`）：
  - 新增组合槽位 helper `binary_slots` / `binary_slot_const` / `compound_slot` / `incdec_slot` / `slot_store_discard`，并对随后紧跟 `POP` 的存储 / 复合赋值结果做 discard 裁剪，去掉无用的结果 `dup_value` / `release_value`；
  - 不可变值常量在每个函数入口物化一次并借用传递，覆盖 `LoadConst` / `BinarySlotConst` / `GetIndexBaseCached` 常量 key；字段名常量改走 `get_field_named` 原始名称路径，避免每次递归调用都重新分配字符串；
  - `intern_string` 生成的模块常量追加 NUL 终止符，raw-name helper（`load_global_named` / `store_global_named` / `check_redefine_named` / `get_field_named` / `call_method_value_checked_named`）直接使用常量指针，不再构造临时 `std::string`；
  - 修正 generic lowering 在循环体内发射 `alloca` 导致的逐次调用栈增长：将参数数组 / 临时列表 / 字典 / 构造 / spread / append 的 `alloca` 全部提升到函数入口；`micro_string_bench` 放大到 512 rounds（或 texts 2048）时的 AOT `SIGSEGV` 根因即为此，修复后 VM / JIT / AOT 结果一致且不再栈溢出；`aot_probe_test` 增加长循环调用栈增长回归探针；
  - `set_location_helper` 直接写 TLS 错误位置并声明 initial-exec TLS；`LoadSlot` / `LoadConst` / `LoadParam` / `LoadUpvalue` / `Dup` / `Swap` / `Pop` 等不会抛运行时错误的 op 跳过位置更新；`compare_values` 增加 int / string 快路径（string 相等比较先用已知长度过滤），`apply_binary_value` 增加 int/int 顶部快路径，绕过 operator 方法探测与通用数值分派；
  - `slot_store_internal` 对 primitive 槽位跳过不必要的 readonly thaw / 标记，对 `TYPE_ANY` 的纯标量赋值跳过通用约束路径并直接替换槽位；`frame_new` 直接写入参数槽位；`native_frame` 池化并修正池化帧析构，避免进程退出时泄漏 / TLS 析构顺序问题；`operand_roots` 由 `vector<vector>` 改为扁平缓冲 + mark 栈，消除每次 root push 的临时 vector 分配；
  - 无 scope 需求的函数跳过 closure scope（`native_proto_needs_scope`）；无 `function_def` 的手工 / 顶层探针保持保守建 scope；
  - 直接 struct / enum 方法分派改为按 `(owner, variant, name, registry/method generation)` 缓存字段冲突与方法解析结果，并经内部 `try_native_call_def` 直接进入 native entry；新增 `ski_vm_cached_code_ir_raw` 借用缓存 BytecodeIr，去掉热调用路径上的 `shared_ptr` 引用计数；`try_native_call` 的内联诊断帧直接使用 `diag_call_stack::push_back_inline` / `pop_back_inline`；
  - `read_member_value` 对 struct / enum 字段用字符串已知长度做 `string_view` 查找；dict 读路径去掉重复的 `dict_key_allowed`，dict key 相等 / 允许判断增加标量快路径；`compare_values` / `get_field_named` 等避免无谓 `strlen`。
- **结果**（本机 Linux x86-64 Release，`--suite compiler --repeats 3 --rss`；基线已更新到 `benchmarks/bench_compiler_baseline.json`）：

  | 负载 | P1 AOT(ms) | P2 AOT(ms) | P2 VM(ms) | P2 JIT(ms) | AOT/JIT | 相对 P1 基线 |
  | --- | ---: | ---: | ---: | ---: | ---: | ---: |
  | `frontend_lex_bench` | 122 | 71 | 209 | 55 | 1.29× | -41.8% |
  | `frontend_parse_bench` | 181 | 62 | 160 | 35 | 1.77× | -65.7% |
  | `frontend_typecheck_bench` | 160 | 94 | 225 | 111 | 0.85× | -41.3% |
  | `runtime_mixed_bench` | 257 | 98 | 275 | 51 | 1.92× | -61.9% |

  P2 exit 全部达成：`frontend_lex_bench` / `frontend_typecheck_bench` AOT 分别约 1.29× / 0.85× JIT（≤1.5×）；`frontend_parse_bench` / `runtime_mixed_bench` 分别约 1.77× / 1.92× JIT（≤2.5×），且相对 P1 基线分别下降 65.7% / 61.9%（≥50%）。AOT image bytes 相对 P1 基线基本持平或略降，RSS 无回退。
- **微基准**（`--suite micro --repeats 3 --rss`，基线已更新到 `benchmarks/bench_micro_baseline.json`）：AOT 分别为 `micro_global_bench` 128、`micro_struct_bench` 48、`micro_method_bench` 81、`micro_closure_bench` 73、`micro_builtin_bench` 91、`micro_bytes_bench` 62、`micro_string_bench` 27、`micro_list_bench` 61、`micro_dict_bench` 54、`micro_slot_bench` 75 ms；`micro_string_bench` 512 rounds 回归验证通过。另修正 `tools/bench_backends.py` 的 RSS 采样在极短进程上漏采的问题，并重录 compiler / micro / native IPC 基线（native IPC `entry_bytes=298`、`image_bytes=69701`、`worker_start_ms≈6.2`、`repeat_p50_ms≈0.84`、`worker_rss_mb≈23.5`）。
- **验证**：`compiler_bench_test`、`micro_bench_test`、`native_ipc_bench_test`、`perf_baseline_test`、`aot_probe_test`、`native_strict_scan_test`、`bytecode_ir_codec_test`、`ipc_native_protocol_test`、`native_ipc_test`、`vm_differential_test`、`backend_switches_test`、`jit_smoke_test`、`jit_differential_test`、`docs_sync_test`、`boundary_check_test`、`ski_tests`、`ski_vm_tests`、`gc_stress_test`、`scalar_stress_test`、ASan/UBSan + LSan `scalar_stress_*`、TSan `scalar_stress_tsan_test` 通过；`aot_probe_test` 在 `ASAN_OPTIONS=detect_leaks=0`（CI 配置）通过。native strict scan 0 skip / 0 VM fallback。
- **后续**：P2 类型化引用 / 容器 / 结构体快路径目标已达成；非标量直接调用 ABI、闭包调用与更大范围引用计数收敛按计划进入 P3，Windows 实机与固定机器长期门禁仍待补齐。

### P3：非标量直接调用、闭包 / 方法与引用计数优化（1–2 周）

1. **扩展直接调用 ABI**
   - 在现有 scalar direct-call 基础上，为静态已知非标量函数（返回 struct / string / list / dict 等）设计带 guard 的直接 native 调用 ABI 或直接 wrapper 路径；
   - 覆盖递归下降小函数调用与闭包 / 方法调用；动态重绑定、跨模块、签名不符回退 generic；
   - 复用现有诊断帧 / 深度 / GC root 维护规则。

2. **方法 / 闭包调用快路径**
   - 静态方法解析结果直接绑定到 entry；保留 runtime guard；
   - closure 调用在 guard 通过时避免通用 `call_value_checked` 路径。

3. **分配与引用计数**
   - 减少 generic lowering 中不必要的 `dup_value` / `release_value`（借用生命周期、move 语义、栈值所有权）；
   - 评估临时容器 / 小结构体分配复用或栈上化；
   - 只在 profile 证明收益且不破坏 COW / GC 的前提下实施。

验收（P3 exit）：

- `frontend_parse_bench` / `runtime_mixed_bench` AOT 接近 JIT 同量级（目标 ≤ 2× JIT 或按固定机器基线再下降 ≥ 40%）；
- 直接调用重绑定、递归深度、异常诊断、GC stress / sanitizer / differential 全通过；
- 无 ABI / provider 兼容性遗漏；旧镜像按现有策略明确拒绝。

#### P3 实施记录（第一阶段，2026-12-26）

- **引用计数 / 值操作快路径**：
  - 新增 `dup_value_fast` / `release_value_fast`（`valuetype.h`），在未开启 value stats 时跳过小整数 / bool / byte / char / null 单例的 `dupval` / `freeval` 完整调用，非 interned int 直接走内联 free list；`frame_values` 的槽位清理 / 释放路径和 AOT `dup_value` / `release_value`、`frame_new` 参数复制、槽位替换均接入；
  - 新增 `binary_frame_values` / `get_index_frame_values` / `compare_frame_values`（`kSkiAotHelpersVersion = 73`），AOT lowering 对 `LoadSlot/LoadParam/LoadConst` 组成的连续二元运算、索引读取、比较 / 分支模式做三指令融合，直接借用 frame 槽位或缓存常量，消除操作数的 `dup_value` / `release_value`、`frame_slot` / `frame_param` 与通用 helper 包装；
  - 对静态已知同类型标量比较跳过位置更新（不会产生运行时错误），其余融合比较 / 索引 / 二元运算仍保持原始错误位置；合并 `get_index_frame_values` 返回值的统一 failure check。
- **结构体 / 字段 / 字符串 / dict 快路径**：
  - `build_struct_value_fields` 增加常见 literal 快路径：非泛型、非 ref、无 spread、按声明顺序提供全部字段且字段类型与值匹配标量时，直接构造 payload 并跳过 entry staging、字段名查找、bool 集合、coercion 与默认值解析；
  - `get_field_named` 增加线程局部字段索引缓存（按类型 owner / 字段常量指针 / 长度 / registry generation 校验），减少 struct / enum 字段访问的重复名称比较；
  - `string_storage` 复用 FNV-1a hash，字符串相等比较先按 storage 指针 / 长度 / hash 过滤，减少 `strcmp`，同时用于 dict key equality；
- **调用 / 帧 / GC 维护快路径**：
  - `native_call_scope` 同 package / source 路径不再构造临时 `std::string`，改为按需分配保存的旧名；新增按 `function_code` 生命周期 ID 校验的源码 intern 缓存，调用时以 interned 指针比较代替长路径字符串比较；
  - `try_native_call_def` 增加按 `function_code* + lifetime_id + provider` 校验的 BytecodeIr / entry 线程局部缓存，避免每次调用重新查 VM cache / manifest；`call_value_checked` 直接进入内部 native call 路径，诊断调用栈和 interned source 复用一个 hot state 指针；
  - `native_frame` GC root 注册改为惰性：仅参数、槽位、operand roots、iterator / handler / defer 中出现可能参与循环收集的值时注册 visitor；标量参数 / 标量槽位帧（例如闭包 `bias`）不再执行 `gc_roots_push_visitor`；`frame_free` 仅在已注册时 pop；GC root push/pop 增加内联快路径；
  - `frame_clear_slot` 在无 upvalue 时跳过 `close_at`，`frame_roots_push` 先检查新的 operand root 是否值得注册后一次性挂入扁平缓冲；native frame 池化帧在进程 / 线程退出时析构，避免 TLS 池泄漏。
- **结果**（Linux x86-64 Release，`--suite compiler --repeats 3 --rss`；基线已更新到 `benchmarks/bench_compiler_baseline.json`）：

  | 负载 | P2 AOT(ms) | P3 AOT(ms) | P3 VM(ms) | P3 JIT(ms) | AOT/JIT | 相对 P2 |
  | --- | ---: | ---: | ---: | ---: | ---: | ---: |
  | `frontend_lex_bench` | 71 | 55 | 204 | 62 | 0.89× | -22.5% |
  | `frontend_parse_bench` | 62 | 52 | 153 | 29 | 1.79× | -16.1% |
  | `frontend_typecheck_bench` | 94 | 89 | 228 | 121 | 0.74× | -5.3% |
  | `runtime_mixed_bench` | 98 | 91 | 273 | 51 | 1.78× | -7.1% |

  P3 第一阶段性能目标已达成：`frontend_parse_bench` / `runtime_mixed_bench` AOT 约 1.79× / 1.78× JIT（≤2× JIT），`frontend_lex_bench` / `frontend_typecheck_bench` 已快于本机 JIT 基线。AOT image bytes / build / RSS 无明显回退。
- **微基准**（`--suite micro --repeats 3 --rss`，基线已更新到 `benchmarks/bench_micro_baseline.json`）：AOT 分别为 `micro_global_bench` 121、`micro_struct_bench` 40、`micro_method_bench` 76、`micro_closure_bench` 63、`micro_builtin_bench` 92、`micro_bytes_bench` 51、`micro_string_bench` 24、`micro_list_bench` 56、`micro_dict_bench` 52、`micro_slot_bench` 57 ms；Native IPC 基线 `entry_bytes=298`、`image_bytes=69357`、`worker_start_ms≈5.5`、`repeat_p50_ms≈0.78`、`worker_rss_mb≈24.3`。
- **验证**：`aot_probe_test`、`native_strict_scan_test`（0 skip / 0 VM fallback）、`bytecode_ir_codec_test`、`ipc_native_protocol_test`、`native_ipc_test`、`vm_differential_test`、`backend_switches_test`、`jit_smoke_test`、`jit_differential_test`、`ski_tests`、`ski_vm_tests`、`gc_stress_test`、`scalar_stress_test`、`value_stats_test`、`docs_sync_test`、`boundary_check_test`、`compiler_bench_test`、`micro_bench_test`、`native_ipc_bench_test` 通过；ASan/UBSan + LSan `scalar_stress_*`、TSan `scalar_stress_tsan_test` 通过；`aot_probe_test` 在 `ASAN_OPTIONS=detect_leaks=0` 下通过。
- **后续**：继续完成 P3 剩下的非标量直接调用 ABI 扩展、方法 / 闭包绑定与更大范围无装箱调用收敛，并补齐 Windows 实机 / 固定机器长期门禁；本阶段新增的 lowering 融合 / 缓存路径均保持旧镜像拒绝策略，helper 版本升至 73。

#### P3 实施记录（第二阶段，2026-12-26）

- **非标量直接调用 boxed direct wrapper**：
  - 复用现有 `CallDesc` 字段标记静态解析的非标量 non-tail 直接调用：`scalar_direct = true`、`scalar_return_kind = 0`、`scalar_param_kinds` 为空，并在 callee load 与 `Call` 上设置 `kInstrFlagScalarDirectCall`；不修改 BytecodeIr codec 布局，既有 scalar verifier 将该标记视为非标量计划候选并按原策略拒绝；
  - helper 表 append-only 增加 `boxed_direct_prepare` / `boxed_direct_call_handle` / `boxed_direct_prepare_frame`（索引 143–145，`kSkiAotHelpersVersion = 75`）；
  - AOT lowering 预扫描配对 flagged `LoadGlobal` / `LoadName` 与 non-tail `Call`，并保守配对 `LoadSlot` / `LoadParam` 作为 callee 的闭包 / 函数变量调用；使用 `stack_depth` 与跳转目标校验保证 callee 在参数求值前入栈位置和栈形状不变，跳过 callee load 并生成 frame 级 handle，调用点优先经 `try_native_call_def` 进入 native entry，跨模块 / 签名不符 / 非 native 目标回退 `call_value_checked`；
  - handle 在 load 点捕获 callee 绑定（`dupval` 保留值并兼容重绑定 / 参数求值期间槽位改写），调用期间保持在 frame 的 `direct_call_handles` 中由 GC visitor 标记 closure / upvalue，调用结束由 RAII 弹出并释放；参数求值异常被同帧 handler 捕获时残留 handle 在 frame teardown 清理，不泄漏 / 不串位。
- **方法 / 闭包调用快路径与无装箱收敛**：
  - `call_method_value_impl_named` 增加线程局部直接方法缓存（按 owner / variant / 方法名指针与内容 / registry + method generation 校验），只缓存公开、无同名字段、非 constructor、非 `&self` inout 的 struct / enum 方法；命中后跳过 `resolve_direct_struct_method` 与多次属性检查，保留 native entry / generic 回退与写回协议；
  - `try_native_call_def` 的 borrowed 参数快路径扩展 `simple_param_matches` 到 `TYPE_NAMED`（直接比对 struct / enum def source/name，alias 走回退）、`TYPE_NUMBER`、`TYPE_CALLABLE`、`TYPE_USERDATA`，使带 struct receiver 的方法调用不再每次 `dupval` / coerce / free 参数；非简单签名继续走原有完整校验与 coercion；
  - `value_needs_gc_root` 拆出内联标量快路径与 struct / enum 容器慢路径；仅包含标量 / string / bytes / tensor / null 字段的 struct / enum 不再注册 frame root visitor，带引用 / 闭包 / 容器的结构仍按原规则标记。
- **二元运算与引用计数 / 只读传播快路径**：
  - AOT `binary_op` / `binary_slots` / `binary_slot_const` / `compound_slot` / `binary_frame_values` 接入 int/int 内联快路径（含溢出检查、除零 / 取模 / 移位边界错误与原始 `yyerror` 语义），其余类型回退 `apply_binary_value`；
  - 新增 `value_may_be_readonly` / `value_thaw_for_store_fast` / `value_propagate_readonly_fast`（`valuetype.h`），`slot_store_internal` / `get_field_named` / `read_member_value` 对无法持有 readonly 位的结果跳过完整 thaw / propagate；`get_field_named` 与 `read_member_value` 的 struct / enum / list / dict 字段读取接入 `dup_value_fast`。
- **结果**（Linux x86-64 Release，`--suite compiler --repeats 3 --rss`；基线已更新到 `benchmarks/bench_compiler_baseline.json`）：

  | 负载 | P3 一阶段 AOT(ms) | P3 二阶段 AOT(ms) | P3 VM(ms) | P3 JIT(ms) | AOT/JIT | 相对一阶段 |
  | --- | ---: | ---: | ---: | ---: | ---: | ---: |
  | `frontend_lex_bench` | 55 | 56 | 206 | 58 | 0.97× | +1.8% |
  | `frontend_parse_bench` | 52 | 49 | 151 | 29 | 1.69× | -5.8% |
  | `frontend_typecheck_bench` | 89 | 84 | 227 | 115 | 0.73× | -5.6% |
  | `runtime_mixed_bench` | 91 | 84 | 271 | 51 | 1.65× | -7.7% |

  P3 exit 性能目标已达成：`frontend_parse_bench` / `runtime_mixed_bench` AOT 约 1.69× / 1.65× JIT（≤2× JIT），`frontend_lex_bench` / `frontend_typecheck_bench` 快于本机 JIT 基线；`frontend_lex_bench` 的 +1ms 属测量噪声，AOT image bytes / build / RSS 在门禁范围内。
- **微基准**（`--suite micro --repeats 3 --rss`，基线已更新）：AOT 分别为 `micro_global_bench` 121、`micro_struct_bench` 39、`micro_method_bench` 72、`micro_closure_bench` 63、`micro_builtin_bench` 89、`micro_bytes_bench` 49、`micro_string_bench` 22、`micro_list_bench` 53、`micro_dict_bench` 52、`micro_slot_bench` 55 ms；Native IPC 基线 `entry_bytes=298`、`image_bytes=69357`、`worker_start_ms≈6.2`、`repeat_p50_ms≈0.83`、`worker_rss_mb≈24.8`。
- **验证**：`aot_probe_test` 增加 boxed direct 回归（非标量返回重绑定、闭包调用、递归、异常 recover、参数求值失败残留 handle）；`aot_probe_test`、`native_strict_scan_test`（0 skip / 0 VM fallback）、`bytecode_ir_codec_test`、`ipc_native_protocol_test`、`native_ipc_test`、`vm_differential_test`、`backend_switches_test`、`jit_smoke_test`、`jit_differential_test`、`ski_tests`、`ski_vm_tests`、`gc_stress_test`、`scalar_stress_test`、`value_stats_test`、`docs_sync_test`、`boundary_check_test` 通过；ASan/UBSan + LSan `scalar_stress_*`、TSan `scalar_stress_tsan_test` 通过；`aot_probe_test` 在 `ASAN_OPTIONS=detect_leaks=0` 下通过；compiler / micro / native IPC 基线 `--check` 通过。
- **后续**：P3 非标量直接调用、方法 / 闭包快路径与引用计数 / 无装箱收敛已落地；剩余为 Windows 实机验证、长期固定机器相对门禁，以及进入 P4 真实前端原型 / Native IPC 收口。helper 版本升至 75，旧镜像继续按现有 manifest / helper 版本策略拒绝。

#### P3 补充优化：静态字段提示与小结构体构造缓存（2026-12-26）

- **静态字段索引提示**：
  - 编译器为已知返回类型的直接调用补全静态类型推断（`ufncall::scalar_direct_code` 的 annotated / inferred 返回类型，仅用于编译期 hint；`infer_type_is_runtime_safe` 保持普通调用不改变 runtime slot type 约束）；
  - 为 `GetFieldName` 与 `GetIndexBaseCached` 的常量字符串字段读取写入 1-based `IndexDesc::field_hint`；`bytecode_ir_codec` 追加 `field_hint` 字段并把 `kIrAbiVersion` 增至 `3010`（旧字节码因版本拒绝，缺省 0 时回退完整字段名查找）；
  - helper 表追加 `get_field_hint`（146）与 `get_field_frame_hint`（147），`kSkiAotHelpersVersion = 77`；AOT 对 `LoadSlot/LoadParam/LoadConst + GetFieldName` 做借用 base 的融合读取，`GetIndexBaseCached` 的 Slot/Param base 直接走 `get_field_frame_hint`，避免容器 `dup_value` / `frame_slot` 开销；
  - runtime 对 hint 校验 `struct_def`、字段名和 registry generation（线程局部字段提示缓存避免每次 `memcmp`），校验失败回退 `get_field_named`；`get_field_named_slow` 标记 noinline，热路径保持小栈帧；`structtype_registry_generation()` 改为头文件内联 relaxed atomic 读取。
- **小结构体构造快路径**：
  - `new_construct` 增加按 `(BytecodeIr, ConstructDesc*, source/name, registry generation)` 校验的线程局部构造缓存，缓存 `struct_def` 与字段 expected kind 表；命中且字段类型匹配时直接分配 payload + `newstructval`，跳过 `runtime_resolve_type_args`、struct 名称解析、字段名比较与通用 `build_struct_value_fields`；
  - 不满足条件、存在 spread / is_ref / 泛型 / 字段类型不符时转入 noinline `new_construct_slow`，保持原有 coercion / 默认值 / 错误清理语义；provider 切换时清理构造与字段提示缓存；
  - 新增 `bytecode_ir_codec_test` 的 `field_hint` round-trip 校验与 `aot_probe_test` 的字段 hint / 小结构体构造 AOT 回归。
- **结果**（Linux x86-64 Release，`--suite compiler --repeats 3 --rss`；基线已更新）：

  | 负载 | 补充优化前 AOT(ms) | 当前 AOT(ms) | 当前 VM(ms) | 当前 JIT(ms) | AOT/JIT | 相对前基线 |
  | --- | ---: | ---: | ---: | ---: | ---: | ---: |
  | `frontend_lex_bench` | 56 | 55 | 203 | 57 | 0.96× | -1.8% |
  | `frontend_parse_bench` | 49 | 44 | 150 | 28 | 1.57× | -10.2% |
  | `frontend_typecheck_bench` | 84 | 83 | 229 | 113 | 0.73× | -1.2% |
  | `runtime_mixed_bench` | 84 | 82 | 267 | 49 | 1.67× | -2.4% |

- **微基准**（`--suite micro --repeats 3 --rss`，基线已更新）：`micro_struct_bench` AOT 从 39ms 降到 32ms（-17.9%），`micro_method_bench` 70ms、`micro_global_bench` 119ms、`micro_list_bench` 53ms、`micro_slot_bench` 55ms；其余微基准在测量噪声范围内。Native IPC `entry_bytes=298`、`image_bytes=69419`、`repeat_p50_ms≈0.83`、`worker_rss_mb≈23.5`，仍满足体积 / 延迟门禁。
- **验证**：`aot_probe_test`（含字段 hint + 小结构体构造回归）、`bytecode_ir_codec_test`（含 `field_hint` round-trip）、`native_strict_scan_test`（0 skip / 0 VM fallback）、`ipc_native_protocol_test`、`native_ipc_test`、`vm_differential_test`、`backend_switches_test`、`jit_smoke_test`、`jit_differential_test`、`ski_tests`、`ski_vm_tests`、`gc_stress_test`、`scalar_stress_test`、`value_stats_test`、`docs_sync_test`、`boundary_check_test` 通过；ASan/UBSan + LSan、TSan 通过；compiler / micro / native IPC 基线 `--check` 通过。

#### P3 补充优化二：帧 GC root 复用与 boxed direct 收敛（2026-12-26）

- **Native 帧 / GC root 注册复用**：
  - `scope_context` 增加 `native_root_frames` 与惰性单 visitor（`visit_native_frames`），native 帧需要 root 时只在 context 中注册/复用一次 visitor，`frame_new` / `frame_free` 只 push/pop frame 指针，不再每帧推入并裁剪 `gc_root_frame`；
  - visitor 在每次 `ensure_frame_roots` 校验 `gc_root_frame` 槽位有效性（外部 `gc_root_scope` 弹出后可自动重建），`donescope` / `adopt_scopes` 清理 native root 列表与注册状态；
  - 非 defer 函数跳过初始 / block `defer_scopes` vector 构造，降低递归调用帧的头尾开销。
- **Boxed direct call 收敛**：
  - helper 表追加 `boxed_direct_call_handle0` / `1` / `2` / `3`（索引 148–151，`kSkiAotHelpersVersion = 78`），AOT lowering 对 0–3 参数直接调用不再生成临时 `alloca` 参数数组，helper 内用局部小数组直接进入 native entry，超过 3 参数保留通用数组路径；
  - `push_boxed_direct_handle` 增加按 callee / root `function_code` 指针、lifetime ID 与 argc 校验的资格缓存，避免每次调用重复 package / interned source 比较；
  - 非 value-stats 构建下 boxed direct handle 内嵌 `func_value_t` 快照（保持 GC visitor 对 callee / closure 的标记），避免每次直接调用分配与回收临时 function value；value-stats 构建保留原 `dupval` / `freeval` 统计路径；
  - `try_native_call_def` 对无泛型参数、非 method、无捕获 `type_env` 且当前无活动 type env 的调用跳过 `type_env_push` / `pop`，保持存在 generic barrier 时的原语义；
  - 构造 / 字段提示缓存扩大到 128 槽并改进 hash，消除热点构造缓存冲突；补强 `aot_probe_test` 覆盖 0–3 参数 boxed direct 调用。
- **结果**：profile 采样（放大到 2048 rounds 定位）显示 `ensure_frame_roots` 2.16%→0.65%、`try_native_call_def` 2.76%→1.75%、`native_call_scope` 3.03%→2.11%、构造缓存 miss / `type_key` / `Hash_bytes` 热点基本消失；安静测量 `frontend_parse_bench` AOT 41–43ms（基线 JSON 在宿主机噪声下记录为 44ms），相对本阶段前 44ms 基线持平至约 -5%。基线 JSON 已按当前机器重新记录：compiler AOT `57 / 44 / 85 / 83ms`，micro AOT 以 `micro_struct_bench` 33ms 为代表（其余在噪声范围内），Native IPC `entry_bytes=298`、`image_bytes=69419`。
- **验证**：`aot_probe_test`、`bytecode_ir_codec_test`、`native_strict_scan_test`（0 skip / 0 VM fallback）、`ipc_native_protocol_test`、`native_ipc_test`、`vm_differential_test`、`backend_switches_test`、`jit_smoke_test`、`jit_differential_test`、`ski_tests`（一次并发网络用例瞬态失败，单独复跑通过）、`ski_vm_tests`、`gc_stress_test`、`scalar_stress_test`、`value_stats_test`、`docs_sync_test`、`boundary_check_test` 通过；ASan/UBSan + LSan、TSan 通过；compiler / micro / native IPC 基线 `--check` 通过。

#### P3 补充优化三：AOT ≤ JIT 全量收敛（2026-12-26）

- **全局 / 名称复合赋值与内联 int 快路径**：
  - 编译器 peephole 把 `LoadName + LoadConst/LoadNull + 二元运算 + StoreName` 的自赋值融合为 `CompoundName`（带 `kInstrFlagBinaryAssign`），与既有 `CompoundGlobal` 一致；JIT 校验同步接受该 flag 掩码，差分与开关矩阵覆盖；
  - AOT `CompoundName/CompoundGlobal` 新增内联 int 快路径（`fast_global_compound_value`）：命中非 interned 旧值箱或非 interned rhs 时就地复用，避免每轮分配 / 回收；支持 discarded 结果、溢出慢路径与 `compound_global_named`（索引 164）完整语义回退；`CompoundSlot` 同样复用非 interned 旧值箱，slot compound / ClearSlot 等快路径跳过无用 helper 与 release；
  - `fast_global_sites` 站点扫描补齐 `CompoundName/CompoundGlobal/IncDecName/IncDecGlobal`；`LoadConst` 不可变 singleton（small int / bool / null / char / byte）按 no-op release 处理，避免重复 `dup_value` / 释放检查；`ClearSlot` 在无 closure 函数中内联为置空 + 快释放。
- **调用 / 帧 / 作用域开销收敛**：
  - 新增 `fast_frame_enter`（索引 165，`kSkiAotHelpersVersion = 82`）合并 `frame_new` + fast frame state 绑定，复用池化帧时跳过冗余清理；`ClearSlot`、`frame_free` 等热路径同步减负；
  - `try_native_call_def` 内联轻量 `aot_native_call_scope`，缓存每个 `function_code` 的 canonical package/source 指针；包名采用线程局部 intern 池；`diag_hot_state_instance` 指针缓存避免每调用 TLS init 调用；`active_scope_context()` 以 initial-exec TLS 指针内联；
  - 名称 / 源码 / package / param-borrow / tiny / native-call 线程局部缓存改用混合哈希并扩槽，消除热点冲突；`borrow_global_name` 增加按 closure / global owner / generation 校验的全局 callee 借用缓存；
  - 稳定借用参数纯度判定扩展到 `GetIndexBaseCached/GetIndexCached/GetField/GetFieldName`；tiny direct 调用缓存校验参数类型约束（union / nullable 等复杂约束回退完整 native 校验），并跳过非 tiny 函数的多余调用；
  - safepoint 快检查接入线程局部 32 次倒计时（对齐 JIT 轮询节奏），仅到期才执行完整地址检查；elided `PushScope/PopScope`、循环回边 / 分支不再无谓更新错误位置。
- **标量 ABI 修复**：
  - `aot_scalar_lower` 将循环内 direct / self / tail 调用产生的 `alloca` 参数、out、status 槽提升到函数入口，修复长循环 scalar direct 调用栈持续增长导致的崩溃；同步覆盖 `/tmp` 复现的 `run -> id` 1M 次调用用例。
- **结果**（Linux x86-64 Release，`--suite compiler/micro --repeats 3 --rss`；基线已更新到 `benchmarks/bench_compiler_baseline.json` / `benchmarks/bench_micro_baseline.json`）：

  | 负载 | AOT(ms) | JIT(ms) | AOT ≤ JIT |
  | --- | ---: | ---: | :---: |
  | `frontend_lex_bench` | 37 | 53 | ✓ |
  | `frontend_parse_bench` | 26 | 27 | ✓ |
  | `frontend_typecheck_bench` | 61 | 112 | ✓ |
  | `runtime_mixed_bench` | 35 | 49 | ✓ |
  | `micro_global_bench` | 3 | 3 | ✓ |
  | `micro_struct_bench` | 17 | 18 | ✓ |
  | `micro_method_bench` | 6 | 8 | ✓ |
  | `micro_closure_bench` | 7 | 20 | ✓ |
  | `micro_builtin_bench` | 77 | 135 | ✓ |
  | `micro_bytes_bench` | 27 | 62 | ✓ |
  | `micro_string_bench` | 13 | 31 | ✓ |
  | `micro_list_bench` | 32 | 56 | ✓ |
  | `micro_dict_bench` | 38 | 54 | ✓ |
  | `micro_slot_bench` | 7 | 15 | ✓ |

- **验证**：`aot_probe_test`、`bytecode_ir_codec_test`、`bytecode_verifier_test`、`frame_values_test`、`scalar_contract_test`、`native_strict_scan_test`（78 scripts：74 ok / 4 env-skips，0 static skip / 0 runtime fallback）、`vm_differential_test`、`backend_switches_test`、`value_stats_test`、`jit_smoke_test`、`jit_differential_test`、`native_ipc_test`、`gc_stress_test`、`scalar_stress_test`、`thread_stress_test`、`worker_vm_stress_test`、`ski_tests`、`ski_vm_tests` 通过；ASan+UBSan 构建的 `aot_probe_test` / `bytecode_ir_codec_test` / `scalar_stress_test` 通过；compiler / micro 基线 `--check` 通过。

### P4：真实前端原型与 Native IPC 收口

1. **真实前端原型验证**
   - 用 Ski 实现最小 lexer / parser / typechecker 原型（或等价真实编译器前端负载），在 `ski_native_runtime` 中构建 stage0 / stage1 闭环；
   - 记录端到端编译耗时、AOT build 时间、镜像 / provider 大小、RSS，并与 C++ 前端对照；
   - 根据真实负载重新校准 compiler suite 基准，决定是否进入自举正式立项。

2. **Native IPC 性能 / 体积跟踪**
   - 维持 `bench_native_ipc.py` 基线：entry 字节数不增长超过 10%，worker 首调 / 重复调用延迟和 RSS 不出现不可解释回退；
   - 若 profile 显示 worker 重复调用仍主要耗在类型重复注册 / 结果序列化，评估 worker 侧类型注册缓存；
   - 固定机器 / Windows 实机复测，补齐长期相对门禁。

验收：

- 真实前端原型性能达到约定门槛（目标：AOT 编译耗时与 C++ 前端差距可解释且不阻塞自举立项）；
- Native IPC 基线无回归，entry 仍不含 BytecodeIr / 字节码 / 源码；
- 文档、基准与 CI smoke 同步。

#### P4 实施记录（基线、seed 前端优化、typechecker 原型、共享模块与诊断差分，2026-12-28）

- **真实前端基线接入**：新增 `tools/bench_bootstrap_frontend.py` 与 `benchmarks/bench_bootstrap_frontend_baseline.json`，对 seed lexer / parser / typechecker 在 VM、JIT、Native AOT 三后端验证输出逐字节一致；同时以 C++ `ski lex --format=json` 与 `ski lint --format=json --typecheck=strict` 作为前端对照。语料为 60 个声明块（360 行、11871 字节）的带类型标注合法 Ski 子集。
- **共享 seed 前端模块**：将 lexer / parser / typechecker 源码拆为正式 package module `tools/seed_frontend/`（`module.ski` 导出 `lexer` / `parser` / `typecheck`，后续加入 `bytecode` / `codegen`），三个 driver（`tools/ski_frontend_seed_*.ski`）只保留入口逻辑，使用 `import seed_frontend.*` 复用代码，消除源码重复。另修复语言 `include` 逃生通道在 application image 构建时 included declarations 未记录进 entry IR 的问题（`package_eval.cpp` 统一走 `ski_vm_eval_statement`），并在 `tests/cases/include_files.py` 增加 bytecode / native image 的 include 回归测试；seed 前端本身不使用 include。
- **seed 前端优化**：将 seed lexer / parser 改为直接基于 `std.string.as_bytes` 的字节扫描和 `std.list.builder()`，直接构建 token dict；移除热路径上逐字节 `std.syntax.peek/advance/make_span/make_token/token_to_dict` 的类型校验及 Cursor / Span / Token 中间结构（`std.syntax` 公共 API 与测试不变）；修复 AOT `make_string` helper 通过临时 `std::string` + `c_str()` 二次拷贝/`strlen` 的问题，改为直接 `newstrval(data, length)`。
- **typechecker 热点优化**：将 typechecker 状态从 `tc` 大字典改为顶层全局表，避免每次更新 `scopes` / 函数表时把容器存入容器触发 `value_reaches_single` 全图环检测；函数签名不再保存 AST `node`，结构体表不再保存 `method_nodes`，枚举表只保存变体名；作用域更新改为直接嵌套字典赋值；`tc_check_node` 热表达式分支前置；参数/表达式列表改用 builder。分段 profile 显示 typecheck 阶段 AOT 47ms→约 16ms。
- **语法覆盖与 typechecker 原型**：扩展 seed parser 支持 `import` / `export`、`const`、类型标注（`let`、参数、返回类型、`ref` / `weak`、可空、泛型类型名、并集）、`struct` 字段/内联方法、`enum` 变体、`proto` 签名、`impl`、成员/方法/索引访问、列表与结构体字面量、字典字面量、`as` 类型转换、复合赋值、`package` / `module` 声明、一元与逻辑运算；新增 `tools/ski_frontend_seed_typecheck.ski`，检查变量作用域/重定义/未定义、函数与方法的参数个数和类型、返回类型、字段/方法/索引、结构体字面量字段与类型、二元/一元运算，并输出统一诊断 JSON。新增 `tests/frontend_oracle/typecheck/{valid,errors}.ski` 及对应预期；`tools/check_frontend_diagnostics.py` 纳入 typecheck 用例。
- **C++ 诊断差分**：`tests/frontend_oracle/typecheck_diff/` 扩展为 25 个 differential fixtures，覆盖 `let` / `const` / `return` / assignment / member assignment / function & method argument / too-many-args / list element / struct field / nested call return / global declaration / read-only `self` 调用 `&self` 方法 / `&self` 方法作为值 / 缺失类型级构造函数调用 / 协议缺失方法与签名不匹配以及无诊断的 untyped reassign / mixed list 用例；`tools/check_frontend_diagnostics.py` 同时运行 C++ `ski lint --typecheck=strict --format=json` 与 seed typechecker，比较 severity / code / message / line 并校验 C++ column 落在 seed 诊断 span 内。已对齐列表字面量（标注上下文按元素报错、未标注异构列表推导为 `list<any>`）、untyped 赋值类型更新、方法过多参数文案/定位、缺失结构体字段允许默认填充，并按 Ski 真值语义放宽条件与逻辑运算检查；已知 seed 更严格的未定义名称 / 重复声明 / 未知成员 / 部分运算符推断 / 参数过少及尚未解析的 enum variant literal 差异记录在 `tests/frontend_oracle/typecheck_diff/README.md` 中继续收敛。
- **结果**（Linux x86-64 Release，`--repeats 3`，端到端进程墙钟含启动，基线文件已更新）：

  | 工具 | AOT(ms) | VM(ms) | JIT(ms) | AOT build(ms) | AOT image(bytes) | RSS(MB) |
  | --- | ---: | ---: | ---: | ---: | ---: | ---: |
  | C++ `ski lex` | 55.1 | - | - | - | - | 19.3 |
  | C++ `ski lint --typecheck=strict` | 87.5 | - | - | - | - | 21.1 |
  | seed lexer | 118.1 | 195.5 | 166.7 | 4309.5 | 324520 | 30.9 |
  | seed parser | 149.4 | 257.7 | 212.6 | 11034.1 | 1334994 | 36.4 |
  | seed typechecker | 166.6 | 300.1 | 258.5 | 16729.5 | 2070517 | 40.0 |

- **最小 stage0 前端闭环**：新增 `tools/ski_frontend_stage0.ski`，经 package module 导入 `seed_frontend.*`，聚合多个输入文件的 parse/typecheck 诊断并对错误返回非零码；扩展 seed parser / typechecker 支持自举所需语法与语义（`package` / `module`、`export package`、字典字面量、`expr as type`、复合赋值、`break` / `continue`、裸 `return`、`dict` / `any` 字符串键索引、相对 package import、`any` 与异构列表推导），使 seed 前端在 VM/JIT/AOT 下对自身 driver 与 `tools/seed_frontend/{lexer,parser,typecheck,module}.ski`（5 文件、2128 行、66831 字节）输出 `[]` 诊断。新增 `tools/bench_stage0_frontend.py` 与 `benchmarks/bench_stage0_frontend_baseline.json`，用 C++ AOT 构建 native 应用镜像并经 `ski_native_runtime` 运行自身源码、合法 fixture（`[]`）与错误 fixture（非空且与源码模式输出逐字节一致），记录 AOT build / image / native provider 大小、执行耗时与 RSS，并纳入 `bench_regress.py --suite frontend-stage0`。Linux x86-64 Release 当前结果（`--repeats 3`）：AOT build 16455.1ms、image 2082367 bytes、native provider 1691904 bytes、self 390.4ms / RSS 47.1MB、valid 83.6ms / RSS 28.5MB。
- **P4 性能收敛（profile 驱动）**：用 `perf`、`SKI_GC_STATS` 与 startup spans 分段确认：AOT 镜像校验的标量 SHA-256 与 package 启动的源树 canonicalize 是固定开销，seed 热路径则集中在 GC 反复扫描大 live AST、AOT 字符串字面量分配和 dict 字符串查找。对应优化：1）`image_module_prefix` / `find_image_module_by_source_file` 在应用镜像内改为词法路径匹配，`load_module_manifest` 对镜像内 manifest 跳过磁盘校验，hermetic image 的 `relative_import_allowed` 不再遍历构建期源树，`import seed_frontend.*` 从约 17ms 降至约 0.1–0.9ms；2）镜像校验使用运行时探测的 x86 SHA-NI（`sha,sse4.1`）或 ARM64 SHA-256 加密扩展（`sha2`，覆盖 Linux `HWCAP_SHA2` / macOS `hw.optional.armv8_2_sha256` / Windows ARMv8 crypto feature）实现并保留标量回退，降低 native image 启动固定成本；3）GC 在大 live graph 且无可回收 scope 时把 scope budget 以 4× 步进提升到 1M 上限，避免每 64K scope 重扫整张 AST；4）AOT `make_string` 增加按常量指针/长度索引的线程局部缓存，避免循环内重复创建字符串字面量；5）`std.dict.get` / `has` 增加字符串键快路径和字符串键比较快路径，seed typechecker 作用域栈改用 `append_in_place` / `remove_at_in_place`。更新后的 bootstrap baseline 中 seed_typechecker AOT 217.9ms → 166.6ms（-23.5%），seed_parser AOT 190.2ms → 149.4ms（-21.5%）；stage0 self 534.4ms → 390.4ms（-26.9%）。
- **最小 stage1 代码生成 / 镜像闭环**：新增 `tools/seed_frontend/bytecode.ski`（BytecodeIr payload 与 `.skim` v10 / `BCX1` 兼容扩展 + SHA-256 trailer 的纯 Ski 编码器）和 `tools/seed_frontend/codegen.ski`（seed AST 子集到 BytecodeIr：绑定/赋值/复合赋值、字面量、算术/比较/短路逻辑、`if`/`while`/`break`/`continue`/`return`、函数声明与调用、成员读取/方法调用、索引、列表/字典字面量、`str/int/float/bool/char/byte/list/dict` 转换调用；不支持语法返回 `CG0001` 诊断）；`seed_frontend` module 导出 `bytecode` / `codegen`，`seed_frontend/typecheck.ski` 补充根绑定名识别。新增 `tools/ski_frontend_stage1.ski`（输入 `.ski` -> 输出 `.skim`，默认发布诊断 JSON 并对错误返回非零码）、`tools/check_stage1_frontend.py`（21 个正向程序与 4 个错误用例，逐字节对比生成镜像与直接执行输出）、`tools/bench_stage1_frontend.py` 与 `benchmarks/bench_stage1_frontend_baseline.json`（C++ AOT 构建 native stage1 driver，经 `ski_native_runtime` 编译 fixture 产出字节码镜像，再由 `ski` VM 执行并校验输出；纳入 `bench_regress.py --suite frontend-stage1`）。Linux x86-64 Release 当前结果（`--repeats 3`）：stage1 AOT build 34687.1ms、image 4708719 bytes、native provider 3795560 bytes、native 编译 90.8ms / RSS 38.7MB、生成镜像 2478 bytes、镜像执行 81.8ms / RSS 21.4MB，输出 `610:20825`；stage0 基线刷新为 7 个 seed 源文件（self 505.9ms / RSS 47.6MB、valid 83.1ms / RSS 27.1MB）。
- **stage1 自编译 / stage2 固定点闭环**：在 BytecodeIr 编码器补齐 `IndexDesc`、`StoreBackDesc`、`FieldOrEnumDesc` 与 `AssignIndex` / `StoreBack` / `StoreBackPlace` / `StoreResultBack(Place)` / `GetFieldOrEnum`；codegen 支持索引赋值、成员/索引接收者的 `&self` 写回与 `_in_place` 结果写回、`std.bytes.ByteOrder` 枚举变体、顶层块局部槽；`seed_frontend/typecheck.ski` 每次 `typecheck_program` 重置状态以支持多文件独立检查。新增 `tools/check_stage1_selfhost.py`：用 stage1 编译完整 seed_frontend 包闭包（lexer/parser/typecheck/bytecode/codegen/module + stage1 driver）生成 stage2 `.skim`，运行 stage2 再编译同一闭包生成 stage3 `.skim`，校验 stage2/stage3 字节完全一致，并用 stage2 运行全部 stage1 正向与错误用例。
- **正式 package module / 镜像模块图**：在 `bytecode.ski` 的 Proto 编码补齐 `imports`（路径/别名/base/selections）与 `packages`（`DeclarePackage` 描述符及嵌套 body proto），`.skim` 编码支持模块表与模块 payload/source 数据区；`codegen.ski` 新增 `compile_package`（每个 package 独立编译为 `<top>` + `DeclarePackage` payload，包内名字与 import 按命名空间语义解析）与 `compile_entry`（入口脚本发出 `Op::Import` 动态绑定模块命名空间），并移除旧的静态 `--bundle` 合并与包级名字修饰路径。stage1 driver 按 import 图递归解析绝对/相对 import 与 `module.ski` 清单，生成含 `seed_frontend@source` 清单模块与 5 个 BytecodeIr package 模块（`seed_frontend.{lexer,parser,typecheck,bytecode,codegen}`）的模块图镜像；stage2 运行时通过 `Op::Import` / `Op::DeclarePackage` 从镜像加载各模块。`tools/check_stage1_selfhost.py` 额外用 `image inspect --json` 与 `image verify` 校验模块图与模块 payload，并纳入 CTest 门禁（`frontend_diagnostics_test` / `frontend_stage1_closure_test` / `frontend_stage1_selfhost_test`）。新增 `tools/bench_stage1_selfhost.py` 与 `benchmarks/bench_stage1_selfhost_baseline.json`（纳入 `bench_regress.py --suite frontend-stage1-selfhost`），记录 stage2/stage3 生成耗时、RSS、镜像大小/哈希、固定点与模块数。验证结果：MSYS2 下 stage2 / stage3 均为 429946 bytes、SHA-256 `206536c7bbf0f591d19b8500d6a7b24acc4dcb6ddbef81a4181663bad2e9abaa`；Linux x86-64 Release 下均为 430022 bytes、SHA-256 `844d610ebca64bbb489f6138132aa3234e5cd9e5015c093cab32e8093b05626d`；固定点成立且 stage2 编译并运行当时的 8 个正向程序与 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 2777.7ms / RSS 84.5MB，stage2→stage3 3248.9ms / RSS 72.7MB，6 个模块。
- **垂直切片：`for` / `for-in` 循环**：seed parser 支持 `for x in iterable`、`for k, v in iterable`、可选 `let` / 括号以及 C 风格 `for (let i = 0; cond; step)`，并在无括号 for-in 的可迭代表达式顶层禁止 `ident {` 结构体字面量歧义（括号内恢复）；typechecker 增加循环作用域与循环变量绑定；bytecode 编码 `iters` 迭代描述符；codegen 使用 `IterNew` / `IterNext` / `IterEnd` 与 key/value slot 编译 for-in（含 `break` / `continue`），C 风格循环复用条件跳转与 step/continue/break patch 结构。`tools/check_stage1_frontend.py` 新增 `for_in_loops` / `for_c_loops`（正向用例增至 10 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 457670 bytes、SHA-256 `41d8874c604dabebdef5d3e7c27d9d47afbe6770f6bac49d09727e6870528817`；Linux x86-64 Release 下均为 457746 bytes、SHA-256 `a24d58443982757ff3437b1d8abf410a010ae56496563801f26013bea6a9daa9`；stage2 编译并运行 10 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3028.4ms / RSS 87.2MB，stage2→stage3 3585.5ms / RSS 75.7MB。
- **垂直切片：`match` / 模式匹配子集**：seed parser 支持 `match <expr> { case <pattern> [if guard] => body; default => body; }`，pattern 覆盖字面量（int/string/char/bool/null）、绑定名与 `_` 通配符，arm body 支持表达式与块（块尾表达式作为值，块内 `return` / 外层循环 `break` 可用），并处理 `match (expr) {` 与无括号 subject 的结构体字面量歧义；typechecker 增加 match 分支类型合并与绑定/guard 作用域；codegen 以隐藏 slot 缓存 subject，将 arm 降级为比较跳转 / guard 跳转 / 分支跳转到 merge（不新增 opcode / meta）。`tools/check_stage1_frontend.py` 新增 `match_bindings_guards` / `match_literals_statement`（正向用例增至 12 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 478291 bytes、SHA-256 `2a2e7b64c8f705da114fc851d63ea88b5f78f069ce74849c44f140b19eb2d0d1`；Linux x86-64 Release 下均为 478367 bytes、SHA-256 `e27fbeae5eed08e98d30885cb785a60d5ef01ce2a5341058de8750b935c00c39`；stage2 编译并运行 12 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3229.3ms / RSS 89.3MB，stage2→stage3 3679.0ms / RSS 77.8MB。
- **垂直切片：三元表达式与位运算**：seed lexer 增加 `<<` / `>>` token；parser 按 C 优先级加入 shift 与 bitwise `&` / `^` / `|` 层、右结合 `?:` 三元表达式和一元 `~`；typechecker 支持 int 位运算与三元分支类型合并；codegen 映射 `BitAnd` / `BitOr` / `BitXor` / `Shl` / `Shr` / `BitNot` 与条件跳转三元表达式。`tools/check_stage1_frontend.py` 新增 `ternary_bitwise`（正向用例增至 13 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 493588 bytes、SHA-256 `759c998124084eefc8dea7897c2bf059887746605bb2259243f7546b4e0ed4b3`；Linux x86-64 Release 下均为 493664 bytes、SHA-256 `211efbf9a0fcf5a0f90b1239b31c6261b0b407c581cfe592939c81aacbcfb99e`；stage2 编译并运行 13 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3336.0ms / RSS 91.4MB，stage2→stage3 4053.9ms / RSS 83.5MB。
- **垂直切片：`match` 扩展模式（或 / 范围 / as）**：seed lexer 增加 `..` token；parser pattern 支持 `pattern | pattern`、`INT .. INT` 范围与 `pattern as name`；typechecker 递归绑定 or/as 模式中的名字；codegen 将 range 降级为 `CmpGe` / `CmpLe`、or 模式降级为多分支成功/失败跳转、as 绑定复用 subject slot，保持无新增 opcode/meta 的降级策略。`tools/check_stage1_frontend.py` 新增 `match_or_range_as`（正向用例增至 14 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 507226 bytes、SHA-256 `51f66d5dfdec0ce15550cd3e1880547114f23247401714f7cf0f23730ff4aca7`；Linux x86-64 Release 下均为 507302 bytes、SHA-256 `2d39b1496aa527a992d9b75802cd0d8c3298794a0b21af1ca492106c7ff6f0cc`；stage2 编译并运行 14 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3372.6ms / RSS 93.2MB，stage2→stage3 4088.9ms / RSS 85.5MB。
- **垂直切片：`switch` 语句**：seed lexer 将 `switch` / `case` / `default` 识别为 keyword；parser 支持 `switch (expr) { ... }` 与无括号 `switch expr { ... }`、多值 `case a, b =>`、`default =>`、单语句 / 块 / 空语句 body 与嵌套 switch；typechecker 检查 selector / case 值 / 分支语句；codegen 将 selector 降级到隐藏 slot 的多值 `CmpEq` + `JumpIfTrue` 分支，switch 上下文只承接 `break`（`continue` 跳过 switch 落到外层循环）。`tools/check_stage1_frontend.py` 新增 `switch_cases_and_control`（正向用例增至 15 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 524811 bytes、SHA-256 `09c83eac59cf83a95a67b3c442db886e4405724e22b70bb59e21f32a61689eff`；Linux x86-64 Release 下均为 524887 bytes、SHA-256 `7af9a5e9442adf0a7d1f7bd87557036ed2924eae5206d7c57e82ad6a3d61581d`；stage2 编译并运行 15 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3535.0ms / RSS 94.7MB，stage2→stage3 4178.6ms / RSS 87.5MB。
- **垂直切片：lambda 与闭包捕获（upvalues）**：`bytecode.ski` 在 Proto 中编码 `upvalues` 名表与 `has_closures` 标志，内联函数 payload 编码 `upvalue_slots`（按名称捕获）；parser 支持 `func(params) [: ret] { ... }` 匿名函数表达式；typechecker 复用函数参数/返回检查；codegen 抽取 `cg_compile_function_body` 复用于命名函数与 lambda，通过外层作用域快照解析自由变量、自动提升为 upvalue，并支持 `LoadUpvalue` / `StoreUpvalue`、索引基址与 store-back upvalue 绑定；可捕获外层参数与局部槽并支持可变 upvalue 写回。`tools/check_stage1_frontend.py` 新增 `lambdas_and_captures`（正向用例增至 16 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 540600 bytes、SHA-256 `6e8c37ad786805e086bbc7f39eb607be4bee0bd64c917036089cdb90cea07db9`；Linux x86-64 Release 下均为 540676 bytes、SHA-256 `1c9d6ab1b164ce718e0ea4bb9d8aa8480de6ef86dbde84bf5d2ce5c550d6523d`；stage2 编译并运行 16 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3689.1ms / RSS 97.5MB，stage2→stage3 4389.0ms / RSS 89.6MB。
- **垂直切片：复合赋值与自增自减**：seed lexer 增加 `%=` / `&=` / `|=` / `^=` / `<<=` / `>>=` / `++` / `--`（含三字符 shift 赋值 token）；parser 统一 assign-op 识别并支持前缀/后缀 `++` / `--` 表达式；typechecker 增加 incdec 数值检查；codegen 补齐复合赋值二进制映射，并将 `++` / `--` 降级为 load/加减/store（postfix 用隐藏 slot 保留旧值）。`tools/check_stage1_frontend.py` 新增 `compound_assign_and_incdec`（正向用例增至 17 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 552920 bytes、SHA-256 `8229c641d0187c646565098f9611abeb6ff5ccdd6635263d201c74883612f9ea`；Linux x86-64 Release 下均为 552996 bytes、SHA-256 `0189dc02f3bf0d64d39c278600d0bf2e8634e75d5dc8b009eba78c8a28499d8c`；stage2 编译并运行 17 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3518.0ms / RSS 99.1MB，stage2→stage3 4342.9ms / RSS 89.9MB。
- **垂直切片：基础 struct 声明、字面量与字段读取**：`bytecode.ski` 编码 `constructs`（ConstructDesc）与 `struct_decls`（字段名 / any 类型 / 无默认函数）元数据；codegen 支持 `struct` / `export struct` 声明发出 `DeclareStruct`，支持 `Name { field: value }` 发出 `ConstructDesc` + `NewStruct`，字段读取沿用 `GetFieldName`；当前对 struct 方法与非空字段默认值返回 `CG0001`，留待后续切片。`tools/check_stage1_frontend.py` 新增 `struct_fields_basic`，并将原 `unsupported_struct` 错误用例替换为 `unsupported_enum`（仍校验 `CG0001`）；正向用例增至 18 个，错误用例 4 个。验证结果：MSYS2 下 stage2 / stage3 均为 564679 bytes、SHA-256 `ab85630f19ce18202ef291a9ae996aaaac41a4831251380d505fcd1a094c9850`；Linux x86-64 Release 下均为 564755 bytes、SHA-256 `f00c4ec3fc6f3f3aa9eb0ca484bfb8608b70b2b55a48d718624f96c726e2fb40`；stage2 编译并运行 18 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3893.1ms / RSS 101.1MB，stage2→stage3 4695.6ms / RSS 92.8MB。
- **垂直切片：struct `impl` 方法**：`bytecode.ski` 编码 `impl_decls`（source / type_name / protocol_name / has_protocol / 方法名与内联函数 payload）；codegen 通过共享 `cg_compile_function_body` 编译 `impl Type { func ... }` 方法并发出 `DeclareImpl`，方法体中的 `self` 参数与字段读取、方法调用复用现有 `LoadParam` / `GetFieldName` / `CallMethod` + store-back 路径。`tools/check_stage1_frontend.py` 新增 `struct_impl_methods`（正向用例增至 19 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 570178 bytes、SHA-256 `86a6b3ab6d89fe4a9a3aecb3c15e832cf9cc1a4f51defe01067ae8d35530b07e`；Linux x86-64 Release 下均为 570254 bytes、SHA-256 `c0e0c46a06967c6f5f0c727b254369598e6f283e353113145fa1b2fb98c721fb`；stage2 编译并运行 19 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 3900.9ms / RSS 102.1MB，stage2→stage3 4773.2ms / RSS 93.8MB。
- **垂直切片：基础 enum 声明、构造与字段读取**：`bytecode.ski` 编码 `enum_decls`（variant 名与 any 类型字段，默认函数为空）；parser 支持 `Type.Variant { field: value }` 限定枚举字面量节点，unit variant 继续走成员表达式；typechecker 保存 variant 字段类型表、校验枚举字面量与变体字段，并允许通过 enum 类型读取字段；codegen 收集 enum 声明、编译 `DeclareEnum`，为 unit / 带字段 variant 发出 `NewEnum`（ConstructDesc + variant），字段读取沿用 `GetFieldName`；枚举字段默认值在后续切片补齐。`tools/check_stage1_frontend.py` 新增 `enum_variants_fields`，并将原 `unsupported_enum` 错误用例替换为 `unsupported_proto`；正向用例增至 20 个，错误用例 4 个。验证结果：MSYS2 下 stage2 / stage3 均为 591645 bytes、SHA-256 `512ebc55c25f2c5046c6d78e46063540ab59b214b415aea37be9c9bb406a5f76`；Linux x86-64 Release 下均为 591721 bytes、SHA-256 `c60ea710648110e3679246132e34c1581909c668840f805fde03a8d224a18185`；stage2 编译并运行 20 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 4146.2ms / RSS 104.8MB，stage2→stage3 5022.1ms / RSS 95.5MB。
- **垂直切片：struct / enum 字段默认值**：新增 `cg_compile_expr_payload` 将字段默认表达式编译为内联函数 payload（求值后 `Return`）；`bytecode.ski` 在 `struct_decls` / `enum_decls` 字段元数据中按存在标志编码默认函数 payload；运行时在结构体 / 枚举字面量省略字段时执行默认函数填充。`tools/check_stage1_frontend.py` 新增 `struct_enum_defaults`（正向用例增至 21 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 595725 bytes、SHA-256 `b8d2abfbf7f91126a9c482611df6d3c3f0834d36b76f42b1f82476b0870f9889`；Linux x86-64 Release 下均为 595801 bytes、SHA-256 `6164befe9bd78b60f2908deb82de0499acbb9f85e5d792b42cb888fbe576533d`；stage2 编译并运行 21 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 4224.2ms / RSS 105.7MB，stage2→stage3 5132.3ms / RSS 96.0MB。
- **共享标量比较快路径收敛（2026-12-29）**：新增 `value_ops.h` 中的 `ski::value_compare` 统一比较契约，VM 通用/未装箱标量帧、JIT、AOT / `native_provider` 与 `scalar_contract` 共用同一套 `int` / `byte` / `float` / `char` / `bool` 比较分派与关系编码；`byte` 与整数字面量比较不再因字面量是 `T_int` 而单独落到 `do_compare` 慢路径，char 仍保持仅与 char 可排序的语义边界。`scalar_contract_test` 新增全标量类型组合差分，`backend_switches_test` 增加跨 VM/JIT/AOT 的 byte/int、byte/float、char/char 用例；MSYS2 / Linux 固定点与前端门禁保持一致。
- **垂直切片：字段 / 索引左值位置写入与复合修改**：codegen 将 `member` / `index` 混合链统一分解为标识符基址与位置步序列（成员步压入字段名常量字符串并将 `field` 标志置 1；索引步编译索引表达式且 `field` 标志为 0，同时识别枚举变体成员避免误判为字段位置），复用现有 `AssignIndex`（74）、`CompoundIndex`（75，`flags` 为运算符字符码）与 `IncDecIndex`（76，`flags` 为 prefix 标志、`a` 为增减方向）指令，支持局部槽 / 参数 / upvalue / 全局四种基址（`base_kind` 1/2/3/0），栈布局与 C++ 非融合路径一致（先值后键，`IncDecIndex` 仅压键）；typechecker 允许成员 / 索引目标 `string += string`（与命名绑定一致）。不支持的左值根（如函数调用结果索引 `make()[0] = 2`）返回 `CG0001`。`tools/check_stage1_frontend.py` 新增 `field_assign_compound` / `mixed_index_member_incdec` / `place_upvalue_and_index_keys`，并将原 `unsupported_compound_index_assign` 错误用例替换为 `unsupported_call_assign`（正向用例增至 24 个，错误用例 4 个）。验证结果：MSYS2 下 stage2 / stage3 均为 608689 bytes、SHA-256 `6929d34f7b541d51a015c8d95fa0d8043ee3f4188e0aee6591a2bda31f29e38e`；Linux x86-64 Release 下均为 608765 bytes、SHA-256 `0898296d036dfcc41890d1071fd1f8a3bc133b67c6282b14f53f8b916c8d5b99`；stage2 编译并运行 24 个正向 + 4 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 4510.1ms / RSS 107.5MB，stage2→stage3 5332.2ms / RSS 97.8MB。
- **垂直切片：struct 内联方法与 enum `impl` 方法**：codegen 抽取 `cg_emit_impl_methods` 共享 `DeclareImpl` 构造，将 struct 体内 `func` 方法在 `DeclareStruct` 之后降级为隐式 `impl`（与 C++ `lower_struct_inline_methods` 一致），不再返回 `CG0001`，支持同一 struct 内联方法与后续显式 `impl` 共存及链式方法调用；typechecker 在 enum 元数据上记录 `methods` 表，`tc_predeclare_impl` 支持 struct / enum 两种宿主并放到 struct/enum 预声明之后的第二趟执行（`impl` 方法类型解析不再依赖声明先后顺序；运行时 `DeclareImpl` 仍在源码位置执行，需晚于类型声明），`tc_check_call_member` 在 struct 未命中时回退 enum 方法表，方法体内 `self` 以宿主 enum 类型绑定。`&self` inout 接收者、无 `self` 构造函数与枚举变体 pattern 留待后续切片。`tools/check_stage1_frontend.py` 新增 `struct_inline_methods` / `enum_impl_methods` / `struct_method_chaining` 与错误用例 `enum_impl_return_mismatch`（正向用例增至 27 个，错误用例 5 个）。验证结果：MSYS2 下 stage2 / stage3 均为 610240 bytes、SHA-256 `25cd8aa584343adb60d4620135e0121194a0a3ef768daaf457120173a3abaa7f`；Linux x86-64 Release 下均为 610316 bytes、SHA-256 `b996bec761ba74df72053ec6b7d504a0887619ec1b18dab8ba7974ae21ae88f9`；stage2 编译并运行 27 个正向 + 5 个错误用例通过。Linux 自编译基准（`--repeats 2`）：stage1→stage2 4550.6ms / RSS 107.5MB，stage2→stage3 5447.8ms / RSS 98.3MB。
- **垂直切片：扩展 `match` 模式与 `let` / `const` 解构**：`lexer.ski` 增加三字符 `...`（`ellipsis`）token；`parser.ski` 模式文法补齐 `is type`、struct `Name { ... }` / 限定 `Path.Variant { ... }` / 无字段限定路径、dict `{ key: pat, ... }`（ident 简写、字符串键解码）、list `[p, ...rest]`、tuple `(p, q)` / `()`、负数范围 `-a .. -b`、标量 `== <literal>`，并支持无花括号的 `return` / `break` / `continue` / 赋值 arm body 与 `(a, b)` / `()` 元组字面量；`let` / `const` 支持 `[ ... ]` / `{ ... }` / `( ... )` / struct / 限定路径解构（`destructure` AST）。`typecheck.ski` 递归绑定全部模式（含 rest / as / or / 容器字段、struct / enum 已知字段类型、`is Type as x` 类型收窄、or 分支跨分支名字去重），并将 tuple 字面量视为 list。`codegen.ski` 为全部 `PatternDesc` kind 生成描述符（post-order 子节点、根 `binding_slots`、`qualified=1` 容器解析 struct / enum variant、`Type` 类型的 `write_type` 图编码、标量 `literal_value`），`match` 改用原生 `MatchBegin(71)` / `MatchTest(72)` / `MatchBind(73)` 与 subject 隐藏 slot（`MatchBegin` 校验穷尽性、`MatchTest` 写入不可变 slot、`MatchBind` 支持 `let` / `const` 并写 slot 值），`match` arm 发射 `PushScope(113)` / `PopScope(114)` 并在 `break` / `continue` 跳转前按运行期作用域深度补齐 `PopScope`（`cg_runtime_scopes` / 循环 `runtime_depth`）；顶层 `let` / `const` 解构在 `MatchBind` 后再把绑定槽复制到全局 decl（`DefineName`），函数 / 块内解构直接绑定局部 slot；`bytecode.ski` 按现有线格式写入 `patterns` 与 `match_arms`（`new_ir` 新增空列表，未改 wire layout）；并将 seed 前端与 C++ 运行时的 `BytecodeIr` 相关命名统一从 `proto` 归一化为 `ir`（seed 侧 `cg_ir` / `new_ir` / `encode_ir`，C++ 侧 `write_ir` / `read_ir` / `ski_vm_encode_ir_payload` / `IrLayout` / `pattern_ir.cpp` 等；语言关键字 `proto`、协议概念与 wire 格式不变）。`tools/check_stage1_frontend.py` 新增 `match_enum_variants_structs` / `match_list_tuple_dict_patterns` / `match_type_and_combinators` / `let_const_destructuring` / `match_control_flow_and_lambda`（正向用例增至 32 个）、错误用例 `destructure_redefinition`，以及 8 个要求镜像与 C++ 直接执行运行期错误信息一致的 runtime-error 用例（非穷尽 enum match、解构不匹配、未知字段 / 变体、重复绑定、match 绑定 / const 解构赋值），`tools/check_stage1_selfhost.py` 同步用 stage2 编译执行这些 runtime-error 用例。验证结果：MSYS2 下 stage2 / stage3 均为 740742 bytes、SHA-256 `3b5b3ad8eb61f164334d9c9d4c43b564f1aaf906046e5a8d837d5e1be1eb2e46`；Linux x86-64 Release 下均为 740818 bytes、SHA-256 `edc7671d0eb67641b9c6cf301a3e0cf313da574a0e5269bf52b7c9919a522579`；stage2 编译并运行 32 个正向 + 6 个错误 + 8 个 runtime-error 用例通过。Linux 自编译基准（`stage1_selfhost --repeats 2`，并刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`）：stage1→stage2 5751.8ms / RSS 122.5MB，stage2→stage3 6849.3ms / RSS 113.0MB；stage1 编译 96.1ms / RSS 43.8MB、镜像运行 81.6ms / RSS 21.3MB。
- **垂直切片：多目标解构与 `for` 模式循环**：`parser.ski` 支持 `for (a, b) in expr` / `for a, b in expr` / 3+ 名字模式循环（按 C++ 语义改写为隐藏单变量 `forin` + 循环体首条 tuple `destructure`）、`let` / `const a, b = rhs` 多目标声明（RHS 支持单表达式或逗号表达式列表元组），以及裸元组赋值 `a, b = b, a;` / `a, _, c = ...;`（按 C++ 语义用隐藏临时槽先完整求值再逐目标赋值，支持 `_` 通配符与 for-step 内使用）；复用现有 `MatchBind` / `destructure` / 元组模式 codegen，无新增 opcode、wire layout 或 C++ 运行时改动。`tools/check_stage1_frontend.py` 新增 `for_pattern_destructuring` / `multi_target_destructure`（正向用例增至 34 个）、错误用例 `multi_target_undefined`（7 个）与 runtime-error 用例 `const_multi_target_assign`（9 个），并验证与 C++ 直接执行输出/错误一致。验证结果：MSYS2 下 stage2 / stage3 均为 764333 bytes、SHA-256 `6c61764045def03250d31ab796f29b2e33abadaf9c4a0875644e647ea9ca6a91`；Linux x86-64 Release 下均为 764409 bytes、SHA-256 `7cfcc95740d1a90179e50facaa73a41fa9cfe7547babdd1a06cceddef33c1915`；stage2 编译并运行 34 个正向 + 7 个错误 + 9 个 runtime-error 用例通过。Linux 自编译基准（`stage1_selfhost --repeats 2`，刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 源 7 文件 7095 行 / 212201 bytes）：stage1→stage2 5849.8ms / RSS 133.1MB，stage2→stage3 7024.5ms / RSS 115.0MB；stage1 编译 98.0ms / RSS 44.6MB、镜像运行 83.4ms / RSS 21.0MB。
- **垂直切片：ASCII 字节字面量 `b'...'`**：C++ `tokens.l` 在 `CHARLIT` 状态以 `char_literal_is_byte` 区分字符与字节字面量，`"b'"` 规则优先于标识符（`b` 后不紧跟 `'` 时仍是普通标识符），`parse_byte_literal` 仅接受单个 ASCII 字符（`0x00..0x7F`）或换行 / 制表 / 回车 / NUL / 反斜杠 / 单引号 / 双引号七种转义，空、多字符、非 ASCII、其他转义与未闭合分别产生字节字面量词法诊断；parser 新增 `BYTE_CHAR` 并映射到既有 `T_byte` 值节点（`newbyte`），表达式与 `match` 模式均支持；formatter 将 `b'...'` 作为保留源码的字符 token 并报告独立的未闭合字节字面量错误。seed 侧 `lexer.ski` 产出 `byte_char` token（`b` 前缀在标识符分支之前扫描），`parser.ski` 校验解码为 `byte_char` AST 节点（非法返回 `error` 节点并产生 `PAR0001`），`typecheck.ski` 补齐 `byte` 为数值类型、`byte()` 构造、`bytes[i]` 返回 `byte` 与关系/位运算规则，`codegen.ski` 为 `byte_char` 及模式字面量发出 tag 5 常量，`bytecode.ski` 在常量池与模式值编码中加入 tag 5（既有 wire 格式与运行期值 tag 不变）。测试新增 C++ `match_types_char_byte.ski` 字节字面量语义块、`tests/cases/match_types.py` 非法字面量诊断、`tests/cases/fmt.py` 保留与幂等/未闭合检查，以及 `tools/check_stage1_frontend.py` 的 `byte_ascii_literals` 正向用例（类型、7 种转义、`bytes` 索引、`match` / `switch`、`byte(65) == b'A'`）与 `byte_non_ascii_literal` / `byte_multi_char_literal` / `byte_empty_literal` / `byte_invalid_escape` 四个错误用例（正向 35 个、错误 11 个、runtime-error 9 个）。验证结果：MSYS2 下 stage2 / stage3 均为 776582 bytes、SHA-256 `1c49e43439172dc73bf0479184b9ecc7f2f4e6a6b9a3b606aac202b1ae66bd74`；Linux x86-64 Release 下均为 776658 bytes、SHA-256 `54c980400bb56677579ae0f1816b640b5057cef8f8f49d884ced3ab6d5b16e9a`；stage2 编译并运行 35 个正向 + 11 个错误 + 9 个 runtime-error 用例通过。Linux 自编译 / 前端基准（`stage1_selfhost --repeats 2`、`stage1_frontend --repeats 3`，刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 源 7 文件 7228 行 / 216058 bytes）：stage1→stage2 6703.1ms / RSS 133.7MB，stage2→stage3 7771.9ms / RSS 116.1MB；stage1 build 49991.3ms、image 6135223 bytes、native provider 4959432 bytes、stage1 编译 101.1ms / RSS 44.8MB、镜像运行 81.4ms / RSS 21.4MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **字节字面量 `char` 上下文规则收敛**：`byte`→`char` 不再作为通用隐式扩宽：`static_type.cpp` 的关系表移除 `TYPE_BYTE`→`TYPE_CHAR` 的 `Convert`，运行时 `coerce_store_value` 移除 byte→char 通用转换，普通 `byte` 值必须显式 `char(x)`，且 `char(byte)` 仅接受 ASCII 字节 `0..127`（非 ASCII 单字节报 `char() byte is not an ASCII character`，完整 UTF-8 多字节序列由 `char(bytes)` / `std.bytes.to_char` 校验并解码）；但源码级 `b'...'` 是编译器已校验的 ASCII 字节字符字面量（独立于完整 `0..255` 的 `byte` 类型，仅允许 `0x00..0x7F`），作为右值可用于 `char` 上下文。C++ typechecker 新增 `is_byte_literal_expr` / `char_literal_expected`，在 `check_expr_impl`、`check_return_expr`、`check_direct_argument` 接受该字面量并将 AST 值节点规范化为 `T_char`（通过 `promote_byte_literal_to_char`，覆盖变量初始化/赋值、参数、返回值、struct/enum 字段、列表元素与默认值），其余位置仍保持 `byte`。seed 侧 `typecheck.ski` 在 `tc_require_node` 记录被接受为 `char` 的字节字面量 span 键（`tc_char_literals` / `get_char_literal_keys`，并递归处理 `list<char>` 元素与 struct/enum 默认值），`tools/ski_frontend_stage1.ski` 将键传给 `codegen.set_char_literals`，`codegen.ski` 对标记字面量发出 tag 4 常量、未标记字面量继续发出 tag 5，其他 wire layout 不变。测试更新 C++ `match_types_char_byte.ski` 的 `byte char conversions`（`let`/字段/参数/返回/转义及显式 `char(b)`，并覆盖 `char(byte)` 的 0/127 合法边界、128/255 与不完整 UTF-8 拒绝）、`tests/cases/match_types.py` 增加 byte 变量 / 返回值 / 参数 / 字段转入 char 及 `char(byte)` 非 ASCII / 不完整 UTF-8 诊断，`tools/check_stage1_frontend.py` 的 `byte_ascii_literals` 正向用例扩展 `char` 变量、转义、参数、返回、赋值、struct 字段、`list<char>` 与 `char(byte)` ASCII 边界场景，并新增 `byte_variable_to_char` 错误用例与 `char_byte_non_ascii` runtime-error 用例（正向 35 个、错误 12 个、runtime-error 10 个）；`docs/tutorial.md` / `tutorial.en.md` 同步新规则。验证结果：MSYS2 下 stage2 / stage3 均为 784320 bytes、SHA-256 `5d554372ec97f7f5c814051d05dc530763369f8ccb8c639b2df8ff09ecf9bc69`；Linux x86-64 Release 下均为 784396 bytes、SHA-256 `2f6d3f0a6a0f8458a0f30dd7b997216413315be60a17518fc6aa41aea60e5564`；stage2 编译并运行 35 个正向 + 12 个错误 + 10 个 runtime-error 用例通过；`scalar_contract_test`、`backend_switches_test`、`aot_probe_test`、`frontend_` CTest 与 `match_types` / `fmt` 测试通过。Linux 自编译 / 前端基准（`stage1_selfhost --repeats 2`、`stage1_frontend --repeats 3`，刷新两个 baseline，seed 源 7 文件 7301 行 / 218170 bytes）：stage1→stage2 6583.7ms / RSS 134.4MB，stage2→stage3 7719.5ms / RSS 116.8MB；stage1 build 52029.6ms、image 6205527 bytes、native provider 5018760 bytes、stage1 编译 98.9ms / RSS 45.4MB、镜像运行 79.9ms / RSS 20.2MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **bytes 只读视图与 seed lexer 零拷贝切片**：新增 `std.bytes.view(bytes, start[, length])` 及方法形式 `bytes.view(start[, length])`（`B_bytes_view`，`builtin_receiver::bytes`，返回带 owner 的只读 `bytes` 视图，共享底层 buffer、`start` / `length` 负值报错、越界截断），并从 `B_bytes_view` 注册到类型检查与字节运行时；同时修正只读视图读取路径，避免 `bytes` 索引、`get` / `find` / `to_string` / `to_int` / `slice` / `concat` / `hex`、迭代、比较等路径通过 `bytes_buffer::read()` 物化整个视图，只读读取直接使用 `data()` + `size()`。`std.syntax.slice_text` 与 seed `lexer.ski` 的 `text_slice` 改用 `std.bytes.view(...)` 后 `to_string`（token 仍产出 `string`），token 扫描全程保持源文本只读视图、不复制源/中间 bytes 副本；补测试覆盖 `std.bytes.view` 的基本/方法读取、视图套视图、越界截断、COW 隔离、只读临时视图修改诊断、`std.syntax` / `string_as_bytes` 回归。验证结果：MSYS2 下 stage2 / stage3 均为 784319 bytes、SHA-256 `0489d4fb62824ca11b33879be6fcd22bd3fedbcc0fd7134aaa2c76ea087fc38e`；Linux x86-64 Release 下均为 784395 bytes、SHA-256 `72e669a4fabd3bc65c5533ccef36c22267417fbe05d264b51d061e060cca9c92`；stage2 编译并运行 35 个正向 + 12 个错误 + 10 个 runtime-error 用例通过；`stdlib_builtins`、`syntax`、`syntax_lexer_smoke`、`string_as_bytes`、`frontend_` CTest 与 `builtin_registry_test` 通过。同机 `bench_bootstrap_frontend` 对比（`--repeats 3`，仅切换 `lexer.ski` 的 `text_slice` 为旧 `bytes.slice` vs 新 `bytes.view`）：seed_lex VM 190.8→188.1ms、JIT 161.0→156.4ms、AOT 116.7→116.0ms，收益主要来自去除源文本物化与一次中间 bytes 拷贝，短 token 场景提升有限。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 源 7 文件 7301 行 / 218169 bytes）：stage1→stage2 6980.1ms / RSS 134.6MB，stage2→stage3 8270.8ms / RSS 116.8MB；stage1 build 52012.1ms、image 6205566 bytes、native provider 5018800 bytes、stage1 编译 100.2ms / RSS 45.1MB、镜像运行 81.8ms / RSS 21.4MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **seed lexer ASCII 比较迁移为字节字面量**：`tools/seed_frontend/lexer.ski` 将字符类别与分派中的数值 ASCII 码全部替换为字节字符字面量：`is_alpha` / `is_digit` / `is_space` / `is_hex` 使用 `b'A'..b'Z'`、`b'0'..b'9'`、`b' '` / `b'\t'` / `b'\r'` 等，`two_char_kind` / `three_char_kind` / `one_char_kind` 使用 `b'='`、`b'<'`、`b'['` 等，注释、字节字面量、字符串、字符、数字/十六进制/浮点指数扫描直接与 `b'/'`、`b'*'`、`b'b'`、`b'\''`、`b'"'`、`b'\\'`、`b'.'`、`b'e'`、`b'+'`、`b'-'` 比较并移除扫描路径上的 `as int` / `int(data[pos])`；EOF 与越界前瞻哨兵保留为整数值 `-1`（不复用真实字节 `b'\0'`）。C++ 运行时、opcode / wire 格式均不变。验证结果：MSYS2 下 stage2 / stage3 均为 783313 bytes、SHA-256 `f2352620f8cb16349ba9b42ecdea9a46c43ae187a98adcffe39e8ee93cfc1562`；Linux x86-64 Release 下均为 783389 bytes、SHA-256 `a09a3d0bcc490f9791f3028757642c1aebc5d560ca702d4a78d366726b5d3590`；stage2 编译并运行 35 个正向 + 12 个错误 + 10 个 runtime-error 用例通过；`frontend_` CTest 与 `check_frontend_diagnostics.py` 通过。Linux 自编译 / 前端基准（刷新两个 baseline，seed 源 7 文件 7304 行 / 218214 bytes）：stage1→stage2 6687.8ms / RSS 134.4MB，stage2→stage3 8167.5ms / RSS 116.6MB；stage1 build 52830.6ms、image 6188219 bytes、native provider 5002768 bytes、stage1 编译 97.9ms / RSS 45.5MB、镜像运行 80.8ms / RSS 21.6MB。
- **垂直切片：`&self` 方法与类型级构造函数 `new`**：`parser.ski` 在 struct 内联方法、`impl` 方法与 `proto` 方法参数中支持 `&self`（记录 `inout_receiver`），普通函数仍不接受；`typecheck.ski` 增加方法签名校验（`method requires self` / `method first parameter must be self` / `constructor requires a struct type` / `constructor return type is implicit` / `&self requires a struct type` / `&self cannot declare a type` / `method self has an invalid type`）、构造函数隐式返回宿主 struct 类型、`Type.new(...)` 与 `Type(...)` 构造调用解析并导出按节点键索引的 `get_ctor_calls()`（与 `get_char_literal_keys()` 一同在 stage1 driver 按文件合并后传给 codegen）、read-only `self` 调用 `&self` 方法诊断与 `&self` 方法作为值诊断；`codegen.ski` / `bytecode.ski` 在函数 IR 编码 `is_method` 与 `inout_receiver`，构造函数调用降级为 `GetFieldOrEnum`（`source = cg_source`, `base = Type`, `field = "new"`）+ `Call`，并将成员 / 索引接收者方法调用泛化为 place 读取（字段步用 `GetField`、索引步用 `GetIndex`）与 `StoreBackPlace` 写回，支持 `obj.field.method()`、`box.c.inc()`、`arr[0].inc()` 等 `&self` 链式写回；C++ 运行时 / wire 布局不变（既有 `inout_receiver` 与构造运行时规则作为 oracle）。`tools/check_stage1_frontend.py` 新增 `inout_self_methods` / `struct_constructors` 正向用例（37 个）、`inout_self_readonly_call` / `inout_self_as_value` / `constructor_implicit_return` / `constructor_requires_struct` / `constructor_missing` 错误用例（17 个）与 `constructor_not_instance_method` runtime-error 用例（11 个）。验证结果：MSYS2 下 stage2 / stage3 均为 833576 bytes、SHA-256 `f8149f5c3386edc8396d799d00117cd7029f2ccdb3ea16334b7fd16ef05162ab`；Linux x86-64 Release 下均为 833652 bytes、SHA-256 `300dc045cdfe5fa2da49a6663364462751b9bdc4c6de2e0d9074d8be8a521aa6`；stage2 编译并运行 37 个正向 + 17 个错误 + 11 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 通过。Linux 自编译 / 前端基准（刷新两个 baseline，seed 源 7 文件 7514 行 / 225864 bytes）：stage1→stage2 6394.3ms / RSS 137.4MB，stage2→stage3 7830.9ms / RSS 120.4MB；stage1 build 67922.0ms、image 6387046 bytes、native provider 5165312 bytes、stage1 编译 103.0ms / RSS 45.9MB、镜像运行 84.6ms / RSS 21.1MB。
- **垂直切片：结构化 `proto` 协议（声明、默认方法、结构式分派与一致性校验）**：`parser.ski` 解析 `proto` 方法签名 / 参数与 `&self` / 返回类型 / 默认方法块或 `-> expr`，将方法作为 func AST 节点并标记泛型 `proto`（`generic`）；`typecheck.ski` 保存协议方法签名表，校验协议方法首参 `self`、`self` 不可带类型、重复方法，检查默认方法体、协议类型变量的方法调用，并实现 struct / enum 对协议的结构式兼容性检查（方法存在、默认方法、参数 / 返回类型一致与 `&self` 协议要求），调用点输出与 C++ 一致的 `expected Drawable, got Bad` 诊断；`codegen.ski` 收集并编码 `protocol_decls`（含方法参数 / 返回类型、默认方法内联函数 payload）与 `DeclareProtocol(94)`，新增源类型文本到运行时 `type_constraint` 的编码（基础类型、命名类型、泛型容器、nullable、union/intersection、`ref` / `weak`），并在 `bytecode.ski` 补齐 `protocol_decls` 线格式、函数 / 方法 `param_types` / `return_type` / `checks_return_type` 编码，使方法签名与协议一致性、类型化函数参数的运行时校验与 C++ 运行时一致；泛型 `proto` 暂以 `CG0001` 明确拒绝（原 `unsupported_proto` 错误用例替换为 `unsupported_generic_proto`）。`tools/check_stage1_frontend.py` 新增 `proto_structural_dispatch` / `proto_typed_signatures` 正向用例（39 个）、`proto_signature_mismatch` / `proto_missing_method` / `proto_duplicate_method` 错误用例（20 个）与 `proto_runtime_conformance` / `proto_return_mismatch_any` runtime-error 用例（13 个）；新增 `proto_missing_method` / `proto_signature_mismatch` 两个 `typecheck_diff` fixture（25 个）。验证结果：MSYS2 下 stage2 / stage3 均为 885743 bytes、SHA-256 `c3e8e9cbfc9954069a87adebfc46cf27bd465e76cb4a67db6745b43de551dbf1`；Linux x86-64 Release 下均为 885819 bytes、SHA-256 `a4baa9c457c6b029585ebd96ac1c3bb3e963385bbd94558bdadc8a0673e6f296`；stage2 编译并运行 39 个正向 + 20 个错误 + 13 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 通过。Linux 自编译 / 前端基准（刷新两个 baseline，seed 源 7 文件 7938 行 / 240588 bytes）：stage1→stage2 7472.3ms / RSS 145.4MB，stage2→stage3 8655.9ms / RSS 125.6MB；stage1 build 56305.6ms、image 6754158 bytes、native provider 5461400 bytes、stage1 编译 102.5ms / RSS 47.1MB、镜像运行 82.0ms / RSS 24.8MB。
- **垂直切片：`match` 值模式表达式与组合 / 泛型类型模式**：`parser.ski` 将 `==` 值模式从标量字面量扩展到表达式（支持 `== IDLE` 等常量名与 `== E.A` 等枚举变体，复用 `parse_unary` 与路径表达式），并将类型模式解析统一到 `parse_type_name`（支持 `<...>` 泛型参数、`|` union、`&` intersection 与 nullable / `ref` / `weak`）；`typecheck.ski` 递归检查值模式表达式并更新 `is Type as name` 对组合 / 泛型类型不再错误收窄；`codegen.ski` 将非字面量值模式编译为独立表达式 IR 通过 `literal_expr` 字段写入 pattern，新增 `cg_compile_expr_ir` 共享表达式 IR 编译（区分函数 payload 与无尾 Return 的模式表达式），并将类型模式按 union / intersection 递归降级为 `Or` / `And` / `Type` 描述符（继续使用现有 `MatchTest` 路径）；`bytecode.ski` 在 pattern 线格式中编码非空 `literal_expr`（`u8 1 + u8 0 + encode_ir(...)`）与 C++ 对象表读取兼容。`tools/check_stage1_frontend.py` 新增 `match_value_and_composite_types` 正向用例（40 个）与 `match_value_undefined` 错误用例（21 个）。验证结果：MSYS2 下 stage2 / stage3 均为 890244 bytes、SHA-256 `98f29fe2883fef069ce105534349558ba3229cabf146f15344a2d58f484e5ddd`；Linux x86-64 Release 下均为 890320 bytes、SHA-256 `d003bb50a092f8b0abcb1d66ec1086447a1c06cb4cb3171e21a4d66f5c260d81`；stage2 编译并运行 40 个正向 + 21 个错误 + 13 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 通过。Linux 自编译 / 前端基准（刷新两个 baseline，seed 源 7 文件 7979 行 / 241977 bytes）：stage1→stage2 7946.0ms / RSS 146.1MB，stage2→stage3 9333.8ms / RSS 127.6MB；stage1 build 66614.8ms、image 6790243 bytes、native provider 5489224 bytes、stage1 编译 105.6ms / RSS 48.1MB、镜像运行 84.4ms / RSS 21.2MB。
- **垂直切片：泛型函数声明、泛型调用与泛型元数据**：`parser.ski` 新增 `parse_generic_params` 解析函数声明 `<T any, U int | string, V = int>` 形式的类型参数名 / 约束 / 默认类型（含泛型约束、union/intersection、默认值），并新增 `parse_generic_call_args` 支持 `identity<int>(1)` / `choose<int, string>(...)` 等显式类型实参调用（仅在 `<...>` 后紧跟 `(` 时识别，避免与比较运算冲突）；`typecheck.ski` 记录泛型函数参数表，将函数签名与参数 / 返回值中的类型变量擦除为 `any` 参与检查，在函数体作用域跟踪当前泛型变量以放宽 `let` 标注 / 返回值检查，并校验显式类型实参数量，同时补充 `list<T>` 等容器泛型的兼容性比较；`codegen.ski` 在函数 IR 中编码 `generic_params` / `generic_constraints` / `generic_defaults`，将泛型类型变量编码为 `TYPE_VAR(26)`，新增 call descriptor 编码与 `Call(flags=8)` 显式类型实参传递；`bytecode.ski` 补齐符号区泛型参数 / 约束列表与 `call_descs` 线格式。当前泛型函数支持声明、显式 / 隐式调用与默认类型参数的基本运行，泛型 struct / enum / proto、约束满足性静态检查与完整类型代入推断留待后续切片。`tools/check_stage1_frontend.py` 新增 `generic_functions_basic` 正向用例（41 个）与 `generic_type_arg_count` 错误用例（22 个）。验证结果：MSYS2 下 stage2 / stage3 均为 925531 bytes、SHA-256 `184b0d228fd5892b7181b7b80f2fbbf7d9847af7667ff44b0c2d354aff9dc78d`；Linux x86-64 Release 下均为 925607 bytes、SHA-256 `4410c464c2420f22558a1d5fbd0ce6b84c40fbb95ba9299f5f25b28498383399`；stage2 编译并运行 41 个正向 + 22 个错误 + 13 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 通过。Linux 自编译 / 前端基准（刷新两个 baseline，seed 源 7 文件 8269 行 / 251323 bytes）：stage1→stage2 8048.7ms / RSS 149.0MB，stage2→stage3 9314.1ms / RSS 129.6MB；stage1 build 63191.3ms、image 7034576 bytes、native provider 5687776 bytes、stage1 编译 103.7ms / RSS 47.8MB、镜像运行 83.9ms / RSS 21.2MB。
- **垂直切片：泛型 struct / enum 声明与字面量**：`parser.ski` 将 struct / enum 泛型头接入 `parse_generic_params`（保存泛型参数 / 约束 / 默认类型），新增 `parse_generic_type_args` 支持 `Box<int> { ... }`、`Option<int>.Some { ... }` / `Option<int>.None` 泛型字面量与枚举变体解析（泛型调用仍仅在 `<...>(` 时识别）；`typecheck.ski` 在 struct / enum 元数据中保存泛型参数并擦除字段 / 方法签名中的类型变量，泛型 struct 方法与函数体内联合 owner 泛型变量放开属性 / 方法访问；新增泛型类型实参数量校验、struct / enum 泛型基名兼容性比较、`Box<int>` 字段与方法成员查找（剥离类型实参后查宿主），字面量返回带 type_args 的类型文本；`codegen.ski` 收集类型泛型参数并传入 impl / 方法编译（`TYPE_VAR(26)` 编码），struct / enum 声明元数据编码泛型参数 / 默认 / 约束，构造描述符编码显式 type_args；`bytecode.ski` 补齐 struct / enum 泛型元数据与 `ConstructDesc.type_args` 线格式。泛型 `proto`、泛型约束满足性静态检查与完整类型代入推断仍留待后续。`tools/check_stage1_frontend.py` 新增 `generic_structs_and_enums` 正向用例（42 个）与 `generic_struct_type_arg_count` 错误用例（23 个）。验证结果：MSYS2 下 stage2 / stage3 均为 957221 bytes、SHA-256 `c1a2154dce91caa711f271f4fce657ed4e6c8f82eb33ca6bca482ab6f60b759b`；Linux x86-64 Release 下均为 957297 bytes、SHA-256 `8147a4fce1d0236167a13e90141e52d5779cb97c454518832edc0b76ce9c4ef8`；stage2 编译并运行 42 个正向 + 23 个错误 + 13 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 通过。Linux 自编译 / 前端基准（刷新两个 baseline，seed 源 7 文件 8519 行 / 260434 bytes）：stage1→stage2 8186.9ms / RSS 153.8MB，stage2→stage3 9552.5ms / RSS 132.7MB；stage1 build 66335.0ms、image 7290605 bytes、native provider 5902496 bytes、stage1 编译 102.3ms / RSS 49.2MB、镜像运行 82.4ms / RSS 21.3MB。
- **垂直切片：泛型 `proto` 协议与结构式分派**：`parser.ski` 将 `proto` 泛型头接入 `parse_generic_params`（保存泛型参数 / 约束 / 默认元数据，移除跳过逻辑）；`typecheck.ski` 在协议信息中保存 `generic_params`，协议方法签名与默认方法体联合 proto 泛型变量做类型擦除，`tc_compatible` 对 `Keyed<int>` 等带类型实参的协议类型剥离基名后执行结构式兼容检查；`codegen.ski` 在编码协议方法参数 / 返回类型与默认方法 payload 时将 proto 泛型参数作为 `TYPE_VAR(26)`，并输出协议 `generic_params` / `generic_constraints`；`bytecode.ski` 补齐 `protocol_decls` 泛型参数与约束线格式。`tools/check_stage1_frontend.py` 新增 `generic_proto_structural_dispatch` 正向用例（43 个），并将原 `unsupported_generic_proto` 错误用例替换为 `generic_proto_missing_method`（23 个）。验证结果：MSYS2 下 stage2 / stage3 均为 960589 bytes、SHA-256 `35c6619376c3a435f30c9e437dd2a63d203703af7100d31a80ef6fbe7ae13b64`；Linux x86-64 Release 下均为 960665 bytes、SHA-256 `8eb16b42b2dbaf14a5eca2d0e478e1dc3eb6011dd475ce9584dc546c62ee7d30`；stage2 编译并运行 43 个正向 + 23 个错误 + 13 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 通过。Linux 自编译 / 前端基准（刷新两个 baseline，seed 源 7 文件 8549 行 / 261443 bytes）：stage1→stage2 8478.5ms / RSS 154.4MB，stage2→stage3 10095.8ms / RSS 133.2MB；stage1 build 66784.9ms、image 7295073 bytes、native provider 5902824 bytes、stage1 编译 105.4ms / RSS 50.0MB、镜像运行 85.2ms / RSS 21.1MB。
- **垂直切片：泛型约束满足性检查与类型代入推断**：`typecheck.ski` 在函数签名中保留 raw 参数 / 返回类型、泛型约束与默认类型；调用点支持显式类型实参绑定与从实参推断类型绑定（`identity(7)` → `int`、`choose(1, "x")` → `int`、`make_list()` 使用默认类型参数），实现类型变量替换 `tc_replace_type_vars`、约束满足性检查 `tc_satisfies_constraint`（`|` / `&` / 具体类型 / 协议）并在泛型函数调用与泛型 struct / enum 字面量上报告 `type argument ... does not satisfy generic constraint for ...`；同时补充 `number` 对 `int` / `float` / `byte` 的兼容性。`tools/check_stage1_frontend.py` 新增 `generic_constraints_and_inference` 正向用例（44 个）与 `generic_constraint_violation` / `generic_explicit_arg_type_mismatch` / `generic_inferred_return_mismatch` / `generic_proto_constraint_violation` / `generic_struct_constraint_violation` 错误用例（28 个）。验证结果：MSYS2 下 stage2 / stage3 均为 982748 bytes、SHA-256 `8c1eedccb272f4a754001c4cde1c6c5fc5ea84c9032d69cafeeb10fb98513c6c`；Linux x86-64 Release 下均为 982824 bytes、SHA-256 `012d131a3f4f72f25ff622de5aad7238a353c13b137bfccf0736d44d0e752e47`；stage2 编译并运行 44 个正向 + 28 个错误 + 13 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 通过。Linux 自编译 / 前端基准（刷新两个 baseline，seed 源 7 文件 8730 行 / 267363 bytes）：stage1→stage2 9062.9ms / RSS 154.9MB，stage2→stage3 11303.0ms / RSS 145.5MB；stage1 build 89500.8ms、image 7451646 bytes、native provider 6030792 bytes、stage1 编译 106.9ms / RSS 50.6MB、镜像运行 83.6ms / RSS 21.2MB。
- **垂直切片：`launch` / `await` / `std.task.wait!` 任务语法**：`parser.ski` 支持表达式前缀 `launch` / `await`（按完整调用链解析，`await f().xxx` 通过零参 lambda 包装调用链，`launch` 仅接受调用表达式并拒绝已 wait 表达式），以及 `wait!(expr)` / `wait! expr` / `std.task.wait!` 宏形式，标记 `launch` / `awaited` / `wait_sugar` 并生成 `t.wait()` 调用；`typecheck.ski` 支持 `task<T>` 类型、`launch` 包装并拒绝重复 task、`task<T>` 不变性、`task.wait/try_wait/detach/detached/done/cancel/catch` 与 `std.task.wait/wait_all/try_wait/try_wait_all/detach/catch/timeout/sleep` 静态类型，以及 `wait expects a task, got ...` 诊断；`codegen.ski` 在 `Call(102)` 编码 `launch` / `awaited` flags（与类型实参 bit 8 组合），launch 调用保留通用 callee 求值路径，C++ 运行时 / opcode / wire 布局不变。新增 `launch_await_wait_tasks` 正向用例（45 个）与 `launch_expects_call` / `launch_wait_expression` / `wait_macro_args` / `wait_non_task` / `launch_task_result` / `task_invariance` 错误用例（34 个）、`task_failure_propagates` runtime-error 用例（14 个），以及 3 个 `typecheck_diff` fixture（28 个）。验证结果：MSYS2 下 stage2 / stage3 均为 1020699 bytes、SHA-256 `b0ab020e0bf797aa553aec9913531dba836d22f4241e970df375b9b4dfdafc15`；Linux x86-64 Release 下均为 1020775 bytes、SHA-256 `17c587da577bf5e1b58a7d6051029717d7f4f2b029025aaf8983f70f97026c59`；stage2 编译并运行 45 个正向 + 34 个错误 + 14 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 与自检通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 源 7 文件 9055 行 / 279151 bytes）：stage1→stage2 10184.1ms / RSS 158.3MB，stage2→stage3 11564.6ms / RSS 148.5MB；stage1 build 80429.2ms、image 7783080 bytes、native provider 6308240 bytes、stage1 编译 106.6ms / RSS 52.0MB、镜像运行 80.3ms / RSS 21.9MB。
- **垂直切片：泛型 struct / enum / proto 类型参数深入代入**：`typecheck.ski` 在 struct / enum 元数据中保留 `raw_fields` / `raw_variant_fields`，新增类型实参切分与代入辅助（`tc_type_args` / `tc_split_type_args` / `tc_substitute_args` / `tc_substitute_from_type`）；泛型 struct / enum 字面量（`Box<int> { ... }`、`Option<int>.Some { ... }`）按显式实参校验字段类型，`Box<int>` 字段读取与 struct / enum / proto 方法参数、返回类型（含 `Keyed<int>` 的 `K` 返回）按接收者实际类型实参代入，泛型命名类型（`Box<string>` vs `Box<int>`）兼容性比较递归检查类型实参；未显式提供实参的泛型字面量（`Box { ... }` 配合目标类型推断）保持原有宽松兼容，enum 字段读取行为保持与 C++ oracle 一致。新增 `generic_deep_substitution` 正向用例（46 个）、`generic_struct_field_mismatch` / `generic_struct_return_mismatch` / `generic_struct_type_mismatch` / `generic_method_arg_mismatch` / `generic_enum_literal_mismatch` / `generic_proto_return_mismatch` 错误用例（40 个）及 4 个 `typecheck_diff` fixture（32 个）。验证结果：MSYS2 下 stage2 / stage3 均为 1039858 bytes、SHA-256 `17eb26f4f39c99f4ff2183ac0571e723770cfe811bb6288c32cdd7e7ca638bb1`；Linux x86-64 Release 下均为 1039934 bytes、SHA-256 `57f7e8e19bb4452d2dc91374c5b18f986be73f05c10ac820fed478fb8a1a50e0`；stage2 编译并运行 46 个正向 + 40 个错误 + 14 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 与自检通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 源 7 文件 9199 行 / 284150 bytes）：stage1→stage2 11093.1ms / RSS 159.8MB，stage2→stage3 13390.4ms / RSS 149.0MB；stage1 build 84833.7ms、image 7907934 bytes、native provider 6408208 bytes、stage1 编译 106.2ms / RSS 52.5MB、镜像运行 82.5ms / RSS 21.4MB。
- **垂直切片：`defer` 延迟执行与作用域捕获**：`parser.ski` 解析 `defer expr;`；`typecheck.ski` 检查 defer 表达式类型；`codegen.ski` 新增表达式引用名扫描，按当前 `cg_scopes` 捕获 slot / param / upvalue（保留 live cell 语义，覆盖参数、方法 `self`、遮蔽局部与外层闭包 upvalue），生成独立 `$defer` BytecodeIr 并发射 `DeferPush(89)`；对直接包含 defer 的块发射 `PushScope(113)` / `PopScope(114)`，使块退出 / `break` / `continue` 时执行延迟体，根脚本 `defer` 发射 `RuntimeError` 诊断；`bytecode.ski` 补齐 `uses_defers` 标志、`defer_irs`（新对象标记 + 嵌套 IR）与 `defer_captures` 线格式，C++ opcode / wire 格式不变。新增 `defer_order_scope_capture` 正向用例（47 个）覆盖顺序、返回、块作用域、循环 `continue` / `break`、参数 / `self` / 遮蔽 / 闭包 upvalue 捕获，以及 `defer_runs_on_error` / `defer_root_rejected` runtime-error 用例（16 个）；错误用例保持 40 个。后续切片补齐 `defer` 前向引用校验（见下）。验证结果：MSYS2 下 stage2 / stage3 均为 1070223 bytes、SHA-256 `3ec7b1dae0114409df4a0d7d190204e2a2fc140ee3197c9a833d9a327c9f0094`；Linux x86-64 Release 下均为 1070299 bytes、SHA-256 `3985632d77d89104d08c7ea258e57817f6bf463b16fb075b1582288fd01b805a`；stage2 编译并运行 47 个正向 + 40 个错误 + 16 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 与自检通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 源 7 文件 9527 行 / 293283 bytes）：stage1→stage2 10792.6ms / RSS 164.1MB，stage2→stage3 12987.5ms / RSS 154.1MB；stage1 build 84756.6ms、image 8123483 bytes、native provider 6580720 bytes、stage1 编译 109.9ms / RSS 53.3MB、镜像运行 82.7ms / RSS 21.3MB。
- **垂直切片：`defer` 前向引用校验**：`typecheck.ski` 增加 `tc_validate_defers` 预扫描：按函数、struct / impl 方法、proto 默认方法与顶层语句作用域收集 `let` / `const` / 解构绑定 / `forin` 变量 / `match` arm 绑定（跳过嵌套函数与 lambda body 并分别递归校验），递归扫描 `defer` 表达式引用名并与声明位置比较，报告 `RNT0001` `defer at L:C references ... before its declaration`；支持 lambda 内 defer、遮蔽局部与多引用拼接。新增 `defer_forward_reference` / `defer_later_shadow` / `defer_lambda_forward_reference` 错误用例（43 个），其余 47 正向 + 16 runtime-error 用例保持通过。验证结果：MSYS2 下 stage2 / stage3 均为 1117450 bytes、SHA-256 `acd3f39a9df70d97738e82f78198a4c2edb967f4cd1f3d3eaba14c2689e59610`；Linux x86-64 Release 下均为 1117526 bytes、SHA-256 `03018bd9b27d187dde48252a6e788409f18129b7433510c7c4005825dcfa0757`；stage2 编译并运行 47 个正向 + 43 个错误 + 16 个 runtime-error 用例通过，`check_frontend_diagnostics.py` 与自检通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 源 7 文件 10047 行 / 308020 bytes）：stage1→stage2 13086.5ms / RSS 168.9MB，stage2→stage3 14972.6ms / RSS 157.0MB；stage1 build 88340.2ms、image 8432736 bytes、native provider 6821664 bytes、stage1 编译 109.2ms / RSS 54.7MB、镜像运行 82.2ms / RSS 21.4MB。
- **垂直切片：变参参数、`...` spread 调用与结构体 copy-with 展开**：`parser.ski` 在函数、lambda、方法与 `proto` 参数中解析 `...name[: type]`，记录 `variadic` 与首个 `variadic_index`（保留非尾部与多重变参诊断，并让 `proto` 变参进入类型检查拒绝路径），同时支持调用实参与结构体字面量中的 `...expr`（新增 `spread` 表达式节点与结构体字段 `spread` 标记），并修复结构体字面量后的成员 / 调用 postfix 解析；`typecheck.ski` 将函数体内变参参数类型表示为 `list<T>`、按元素类型检查变参实参、校验固定参数最小元数、跳过 spread 调用的静态精确元数 / 类型检查且不让泛型推断跨 spread 绑定、处理变参 / spread 构造函数调用、放行结构体 copy-with spread 值检查；`codegen.ski` 在函数 IR 写入 `variadic`，生成 `CallSpread(99)` 及 call descriptor 的 spread 标志 / 类型实参 / 方法名 / 写回标志，覆盖直接与泛型调用、方法调用（含 `&self` 写回）、构造函数调用和结构体 copy-with spread；`bytecode.ski` 编码 `variadic` 标志与扣除 rest 后的固定 `nparams` / `required_params`（`param_names` / `param_types` 保持全量）。`tools/check_stage1_frontend.py` 新增 `variadic_spread_calls` / `variadic_spread_methods` / `spread_construct_and_copy_with` 正向用例（50 个）、`variadic_not_last` / `variadic_multiple` / `proto_variadic` / `variadic_rest_type_mismatch` / `variadic_arity` 错误用例（48 个）与 `spread_expects_list` / `variadic_rest_runtime_type` / `struct_spread_must_be_first` / `struct_spread_type_mismatch` runtime-error 用例（20 个）；新增 5 个 `typecheck_diff` fixture（37 个），`check_frontend_diagnostics.py` 与自检通过。验证结果：MSYS2 下 stage2 / stage3 均为 1149955 bytes、SHA-256 `7c09141aed2e34d1574bd1d0d55ebd79685f03d7ce3f3f2f889a700372417bd1`；Linux x86-64 Release 下均为 1150031 bytes、SHA-256 `ee32a2aca7d5f07896878cc59cd58ed8d3390cc8d035ecb6da53c7e3fb0a547c`；stage2 编译并运行 50 个正向 + 48 个错误 + 20 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 10375 行 / 318871 bytes）：stage1→stage2 13920.3ms / RSS 172.4MB，stage2→stage3 15767.8ms / RSS 160.8MB；stage1 build 100697.6ms、image 8705168 bytes、native provider 7049352 bytes、stage1 编译 112.6ms / RSS 55.5MB、镜像运行 82.3ms / RSS 21.5MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **垂直切片：行首标签、`goto` 与带标签 `break` / `continue`**：`lexer.ski` 将 `goto` 纳入关键字（`label` 仍为普通标识符）；`parser.ski` 仅接受行首独立 `NAME:` 标签（按前一个 token 的结束行判断，空标签体与行内标签返回 `PAR0001`），支持 `goto NAME;` 与 `break NAME;` / `continue NAME;`，生成 `label` / `goto` AST 节点；`typecheck.ski` 递归检查标签与跳转节点并同步 `defer` 站点收集 / 前向引用扫描；`codegen.ski` 在每个函数入口执行静态标签校验（同块重复标签、`goto` 目标须在当前或外层块、同块 `goto` 不得跨越 `let` / `const` / 解构声明、带标签 `break` / `continue` 必须指向包围循环或 `switch`，错误通过函数入口 `RuntimeError` 在调用时报告，消息与 C++ 一致），并为每个语句块建立标签上下文，支持前向 / 后向跳转、非循环标签、标签修饰循环与 `switch`；跳转与带标签控制流按目标运行期作用域深度和迭代器深度发射 `PopScope` / `IterEnd` 清理，退出块 / 循环时执行 `defer`，覆盖块、循环、`switch`、`match` 与 lambda 内 `goto`。`tools/check_stage1_frontend.py` 新增 `goto_labels_and_cleanup` / `labeled_break_continue` 正向用例（52 个）、`label_inline` / `label_empty` 错误用例（50 个）与 `goto_missing_target` / `goto_cross_let_forward` / `goto_cross_let_backward` / `duplicate_label` / `break_target_not_enclosing` / `break_target_missing` / `continue_target_switch` runtime-error 用例（27 个）；新增 1 个 `typecheck_diff` fixture（38 个），`check_frontend_diagnostics.py` 与自检通过。验证结果：MSYS2 下 stage2 / stage3 均为 1205720 bytes、SHA-256 `60cc55c675a6b63510134ff03eec41cf0a0bf26d1e7663d9b4ef31a4a7c63f0f`；Linux x86-64 Release 下均为 1205796 bytes、SHA-256 `b3014c61513c727893c8e91aab0926bd3747a3038b78dea604868f57cd9d02b6`；stage2 编译并运行 52 个正向 + 50 个错误 + 27 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 10936 行 / 335499 bytes）：stage1→stage2 14325.3ms / RSS 180.6MB，stage2→stage3 17526.6ms / RSS 167.6MB；stage1 build 102145.1ms、image 9164402 bytes、native provider 7427616 bytes、stage1 编译 112.5ms / RSS 57.0MB、镜像运行 82.3ms / RSS 21.3MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **垂直切片：默认参数与默认表达式函数 payload**：`parser.ski` 在函数、lambda、方法与构造函数参数中解析 `= expr` 并记录 `param_defaults`（`proto` 参数也解析以进入诊断拒绝路径）；`typecheck.ski` 校验默认参数顺序（`parameter ... without default cannot follow a parameter with default`）、`proto` 方法禁止默认值、方法 `self` 禁止默认值、变参禁止默认值，支持省略尾随默认实参的调用元数、默认值类型检查与函数体内未标注默认参数的类型推断，并保持方法 / 构造函数调用默认参数规则，同时允许函数名作为一等值用于回调与函数值调用；`codegen.ski` 在函数 / 方法 payload 中把默认表达式编译为独立 `$defaultN` BytecodeIr（仅绑定前序参数，可引用更早参数与方法 `self`，运行时按调用重新求值），`bytecode.ski` 将函数 IR 的 `required_params` 与默认表达式 payload 写入线格式。`tools/check_stage1_frontend.py` 新增 `default_parameters` / `default_parameter_closures` 正向用例（54 个）、`default_order` / `proto_default_parameter` / `method_self_default` / `default_arg_type_mismatch` / `default_too_few_args` 错误用例（55 个）与 `default_value_type` runtime-error 用例（28 个）；新增 5 个 `typecheck_diff` fixture（43 个），`check_frontend_diagnostics.py` 与自检通过。验证结果：MSYS2 下 stage2 / stage3 均为 1230053 bytes、SHA-256 `6e7ea7831c9493c47988ab87f05410f5e8c6a2bbf6fa2e85092f398020cd6e9c`；Linux x86-64 Release 下均为 1230129 bytes、SHA-256 `8ff9400dc46e80c23de880154b654335496bfa399891632615f6c9db8ec9cc0f`；stage2 编译并运行 54 个正向 + 55 个错误 + 28 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 11183 行 / 343913 bytes）：stage1→stage2 11696.3ms / RSS 183.1MB，stage2→stage3 13775.5ms / RSS 170.0MB；stage1 build 88475.4ms、image 9345263 bytes、native provider 7575040 bytes、stage1 编译 114.3ms / RSS 57.7MB、镜像运行 85.3ms / RSS 21.2MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **垂直切片：函数 / 方法 decorator**：`parser.ski` 新增 `parse_decorators`，在命名 `func` / `export func` 与 `struct` 内联方法、`impl` 方法前解析连续 `@expr`（仅接受装饰器表达式，并记录 `decorators` 列表）；`typecheck.ski` 校验装饰器表达式与非可调用结果（含 `expected callable, got int` / `task<null>` 等诊断）、`constructor new cannot have decorators`、`decorated method ... must start with self`、`decorated method ... cannot have a default self parameter`，并将缺失符号延后到运行时 `symbol not found`，同时在块作用域预声明 / 恢复局部 `func` / `struct` / `enum` / `proto` / `impl` 使局部声明与局部装饰器可类型检查；`codegen.ski` 按 decorator 自下而上应用规则生成隐藏函数 / 装饰器链与包装方法，命名函数在绑定函数前求值装饰器表达式、递归调用经过装饰后名称，方法在声明时应用一次且包装体处理默认参数与变参 spread，`&self` 装饰器使用 `_inout_token` / `_inout_bind` / `_inout_finish`（内置 768..770）与隐藏接收者 token 协议实现单次 / 多次 / 延迟调用检查及写回，隐藏方法体保留 `is_method` / `inout_receiver` 标志；`bytecode.ski` 编码函数 IR 的 `suppress_inout_capture` 标志。`tools/check_stage1_frontend.py` 新增 `decorators_functions_and_methods` / `decorators_inout_and_locals` 正向用例（56 个）、`decorator_non_callable_function` / `decorator_non_callable_method` / `decorator_constructor` / `decorator_requires_self` / `decorator_self_default` / `decorator_on_struct` 错误用例（61 个）与 `decorator_missing_symbol` / `decorator_inout_body_called_twice` / `decorator_inout_body_delayed` runtime-error 用例（31 个）；新增 6 个 `typecheck_diff` fixture（49 个），`check_frontend_diagnostics.py` 与自检通过。验证结果：MSYS2 下 stage2 / stage3 均为 1277912 bytes、SHA-256 `2d7867089a1ae43e3aced32e6bb20e5cc1865241c4680eb9e6f8b9e3127f5513`；Linux x86-64 Release 下均为 1277988 bytes、SHA-256 `7808e48f1ac797a17c6332a3633bfadd9f9026a1c700e20f7d0b0053a96330e9`；stage2 编译并运行 56 个正向 + 61 个错误 + 31 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 11637 行 / 358499 bytes）：stage1→stage2 12716.4ms / RSS 209.7MB，stage2→stage3 14888.5ms / RSS 175.4MB；stage1 build 96101.0ms、image 9694898 bytes、native provider 7857624 bytes、stage1 编译 114.6ms / RSS 58.8MB、镜像运行 82.1ms / RSS 21.3MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **垂直切片：`do { ... }` 块表达式与 `do ... while` 循环**：`lexer.ski` 将 `do` 纳为关键字；`parser.ski` 支持表达式位置 `do { ... }`（解析为 `do_block` 节点）与语句位置 `do ... while (cond)` / `do ... while cond;`（解析为 `do_while`，同时支持单语句循环体与跨行 `while`），块表达式语句要求以 `;` 结束否则报 `PAR0001`；`typecheck.ski` 为 `do_block` 复用块作用域与局部声明预声明 / 恢复、推导最后表达式 / 赋值语句结果类型，并将控制转移结尾按 `any` 处理，为 `do_while` 检查循环体与条件，同时将两者接入 `defer` 站点收集与前向引用校验；`codegen.ski` 为 `do_block` 生成块作用域 / `PushScope` / `PopScope`（含直接 `defer`）、标签上下文与最后表达式 / 赋值 / 控制转移的栈值语义（空块 / 声明 / 控制语句返回 `null`），为 `do_while` 复用循环上下文生成首轮必执行体、条件回跳与 `break` / `continue` / 标签清理，并把两者接入标签校验与 `defer` 引用扫描。`tools/check_stage1_frontend.py` 新增 `do_blocks_and_do_while` 正向用例（57 个）、`do_block_requires_semicolon` 错误用例（62 个），新增 `do_blocks_valid` `typecheck_diff` fixture（50 个）；`check_frontend_diagnostics.py` 与自检通过。验证结果：MSYS2 下 stage2 / stage3 均为 1303296 bytes、SHA-256 `cdcd527b41279849a7d5a659004aab8cf5ea071b4137ab80c3f0c1b0b4c448d5`；Linux x86-64 Release 下均为 1303372 bytes、SHA-256 `169f0c073bf11a4e2495261efae68eceda72d41fa9d8dba92741d99099318027`；stage2 编译并运行 57 个正向 + 62 个错误 + 31 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 11864 行 / 365858 bytes）：stage1→stage2 16486.4ms / RSS 210.2MB，stage2→stage3 18952.3ms / RSS 178.8MB；stage1 build 109065.1ms、image 9866424 bytes、native provider 7991736 bytes、stage1 编译 115.1ms / RSS 60.6MB、镜像运行 80.7ms / RSS 21.6MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **垂直切片：`on error` 处理器与 `fail!` / `recover!` / `pass!`**：`parser.ski` 在表达式 postfix 中解析 `expr on error(name) { ... }`（支持省略错误名）与 `fail!` / `recover!` / `pass!`（含裸名与 `std.error.*` 路径），生成 `on_error` / `error_flow` 节点，并让 `launch` / `await` 保留 `on error` 包装同时标记内部调用；`typecheck.ski` 检查被保护表达式、在处理器作用域内绑定只读 `error` 变量并检查处理器体，同时将处理器与错误流节点接入 `defer` 收集和前向引用校验；`codegen.ski` 按 `PushFailHandler(81)` / `CheckResult(85)` / `PopHandler(83)` / `Jump` / `BindName(86)` / `PushRecoverHandler(82)` / `EnterHandlerBody(87)` / `LeaveHandlerBody(88)` / `PopScope` / `RuntimeError` 生成处理器作用域与恢复目标，未以 `recover!` / `pass!` / `fail!` 结束的处理器运行时报 `error handler must end with recover, pass, or fail`，并跟踪处理器栈深度 / 处理器体深度，在 `break` / `continue` / `goto` 跨处理器边界时发射 `PopHandlers(84)` 与作用域清理使 `defer` 按顺序执行；`bytecode.ski` 编码函数 IR 的 `uses_handlers` 标志。`tools/check_stage1_frontend.py` 新增 `on_error_handlers` 正向用例（58 个）与 `on_error_handler_fallthrough` runtime-error 用例（32 个），新增 `on_error_valid` `typecheck_diff` fixture（51 个）；`check_frontend_diagnostics.py` 与自检通过。验证结果：MSYS2 下 stage2 / stage3 均为 1328873 bytes、SHA-256 `5f05e097bb9012f9991020cfda99dfafbed85ae3c32327078ce7f9d46a0fe8ac`；Linux x86-64 Release 下均为 1328949 bytes、SHA-256 `4cc1bd9fa0a01d7e8b66c977e4aed78d576d9180472be8f3d07f3cb438360433`；stage2 编译并运行 58 个正向 + 62 个错误 + 32 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 12120 行 / 374849 bytes）：stage1→stage2 15598.1ms / RSS 211.3MB，stage2→stage3 17823.9ms / RSS 181.6MB；stage1 build 112836.6ms、image 10080617 bytes、native provider 8169784 bytes、stage1 编译 113.4ms / RSS 61.0MB、镜像运行 81.8ms / RSS 21.5MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 两个套件均通过。
- **结论与下一步**：seed lexer / parser / typechecker / bytecode / codegen 现已作为正式 module package 共享，stage1 自编译固定点通过正式 `.skim` 模块图（`DeclarePackage` + `Import` + 模块 payload）达成；stage0 诊断闭环、最小 stage1 镜像闭环、stage2 固定点以及 `for` / `for-in`、`match`（字面量 / 值模式表达式 / 绑定 / guard / 通配符 / or / range / as / `is` 类型含组合与泛型 / struct / enum variant / list / tuple / dict / rest / 负范围 / 标量 `==`）与 `let` / `const` 解构、多目标解构 / `for` 模式循环、`switch`、三元与位运算、lambda / 闭包捕获、复合赋值 / 自增自减、基础 struct、`impl` 方法、基础 enum 与字段默认值、字段 / 索引位置写入（含复合赋值与自增自减）、struct 内联方法与 enum `impl` 方法、`&self` inout 接收者方法与方法构造函数 `new`、结构化 `proto` 协议（声明 / 默认方法 / `&self` 协议 / 类型级结构式分派与运行时一致性校验）、泛型函数声明与显式 / 隐式泛型调用（含约束满足性检查与类型代入推断）、泛型 struct / enum 声明与字面量、泛型 `proto` 协议、ASCII `b'...'` 字节字面量、其 `char` 上下文右值规则与 seed `byte` 类型支持（数值比较 / `bytes` 索引返回 `byte` / tag 5 常量与模式编码 / 普通 `byte` 显式 `char()`）、`std.bytes.view` 只读子视图与 seed lexer 零拷贝切片、lexer ASCII 比较迁移为 `b'...'` 字节字面量、`launch` / `await` / `std.task.wait!` 任务语法与 `task<T>` 静态类型、泛型类型实参深入代入、`defer` 延迟执行 / 作用域捕获与前向引用校验、变参参数 / `...` spread 调用与结构体 copy-with 展开、行首标签 / `goto` 与带标签 `break` / `continue`、默认参数与默认表达式函数 payload、函数 / 方法 decorator（含 `&self` 写回与局部声明）、`do { ... }` 块表达式与 `do ... while` 循环、`on error` 处理器与 `fail!` / `recover!` / `pass!` 垂直切片均可在现有 `ski_native_runtime` / VM 上验证。P4 startup 优化把镜像加载与 package 初始化固定开销压低后，seed_typechecker AOT 与 C++ lint 的差距收敛到约 1.9×（166.6ms vs 87.5ms），剩余成本主要在值分配 / 引用计数 / 作用域生命周期；下一步继续推进 macro、生成器 decorator 与完整诊断差分等垂直切片（变参 / spread、默认参数 payload 与 `&self` 接收者 token 协议已补齐装饰器包装器路径，控制流标签、清理路径与 `do` 块作用域语义也已补全），每步保留 C++ oracle 差分与 stage0/stage1/selfhost 回归；性能优化继续按 profile 和基线分批推进。
- **Native IPC 复测**：v0.3.1 后 `entry_bytes=298` 不变，`repeat_p50≈0.88ms`、`repeat_p95≈0.98ms` 稳定；当前宿主上 `image_bytes=80692` 与旧基线 `69419` 存在 +16% 漂移，`aot_build_ms`/`worker_start_ms` 也高于旧基线，判断为后续 std 增量与宿主环境/固定机器基线未刷新所致，需在固定机器上复核后再决定重记基线或做 worker 侧类型注册缓存优化。

- **垂直切片：语言前端 parity 批次（pattern 参数 / lambda 表达式体 / 生成器 / 函数类型 / ref 与 warning）**：`parser.ski` 在函数、lambda、方法与 `proto` 参数中支持 `[pattern]` / `(tuple)` / `{dict}` / `Name {fields}` / qualified pattern 参数，解析 `func(...) [: T] -> expr` 表达式体、简写 lambda（`x -> expr`、`(a, b) -> expr`、`(...xs) -> expr`、`-> { block }`、`-> do { ... }`）、`|>` 管道调用以及 `(T, ...) -> R` / `() -> R` / 分组类型语法；`typecheck.ski` 增加 pattern 参数绑定与装饰器拒绝、`generator<T>` / `generator<T, S>` 类型兼容、`yield` 元素与 send 类型推断、`std.generator.next/done/close` 与 `std.iter.collect/map/filter` 静态检查、generator 方法返回类型推断、函数类型兼容与 `Indexable` / `BitAnd` 发送约束、`ref` / `weak` 类型修饰符与 `ref()` / `weak()` 诊断、隐式 ref 读取 / 包装兼容，以及 `GEN0001`（块表达式内 `return`、`launch ... on error`）与生成器 send 绑定 `TYP0002` warning；`codegen.ski` 为表达式体 lambda、函数类型约束（`TYPE_CALLABLE`）、pattern 参数函数 IR `param_patterns` / `param_patterns_bound` 及函数 payload 的 `pattern_ir` / `pattern_roots` 补齐编码；`bytecode.ski` 编码 `param_patterns` 与函数 payload pattern 元数据；`stage0` / `stage1` driver 区分 warning 与 error，warning 不阻断编译；`tools/check_stage1_frontend.py` 新增 `destructuring_parameters` / `generators_and_yield` / `lambdas_and_pipes` 正向用例（61 个）、`decorator_destructuring_parameter` / `generator_element_mismatch` / `generator_send_mismatch` / `weak_requires_ref` / `ref_rejects_ref` 错误用例（67 个）、`parameter_pattern_mismatch` runtime-error 用例（33 个）；新增 9 个 `typecheck_diff` fixture（共 60 个）。验证结果：MSYS2 下 stage2 / stage3 均为 1453849 bytes、SHA-256 `d91b29ac383223602a197b6a4f22ffb8f2826f989aab730ba67fc694dc9e4238`；Linux x86-64 Release 下均为 1453925 bytes、SHA-256 `2b7598564822a1695bb18c5c45969fe3625d973cbf8f160f490ac2d534df1de6`；stage2 编译并运行 61 个正向 + 67 个错误 + 33 个 runtime-error 用例通过，`check_frontend_diagnostics.py`（2 diag / 3 token / 4 parse / 2 typecheck / 60 diff / 7 self-source）与自检通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 13214 行 / 412193 bytes）：stage1→stage2 17733.1ms / RSS 209.3MB，stage2→stage3 22018.0ms / RSS 192.4MB；stage1 build 134225.0ms、image 11106873 bytes、native provider 9024560 bytes、stage1 编译 124.8ms / RSS 65.4MB、镜像运行 83.1ms / RSS 21.5MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 2/2 通过。

- **垂直切片：函数类型 / 可调用值与 lambda 参数推断**：`parser.ski` 规范化 `(T, ...) -> R` / `() -> R` / 嵌套与可空函数类型解析，支持 `**` 幂运算、空语句 `;`、`ref Type { ... }` 字面量、嵌套泛型 `>>` 与 `proto` 默认方法 `-> expr` 表达式体；`typecheck.ski` 增加函数类型结构解析与兼容（参数逆变、返回协变、可选参数计数与变参 rest）、lambda 上下文参数/返回引导、命名函数值签名、函数值调用参数/元数检查、匿名 lambda 参数约束推断（`Pow` / `Indexable` / `MutableIndexable` / `BitAnd` 等 / `Iterable`）以及 `std.iter.collect/map/filter/take/enumerate/for_each`、`std.list.map/filter/reduce/group_by/sort_by/sort/append/zip`、`std.dict.keys`、`std.set.from_list`、`std.fn.compose/pipe` 可调用签名检查；补齐 `ref` 成员 / 方法 / 索引自动解引用类型检查、`as ref T` 非 ref 拒绝、容器元素不隐式包装 ref 诊断和函数类型隐式 any 诊断；`codegen.ski` 支持函数类型 `TYPE_CALLABLE` 变参/rest 与可空编码以及 `**` 映射到内置 `pow_numeric`；`tools/check_stage1_frontend.py` 新增 `function_types_and_callbacks` / `iter_helpers_and_ref_literals` 正向用例（63 个）、`function_type_param_mismatch` / `function_type_return_mismatch` / `function_type_call_argument` / `lambda_inference_reject` / `ref_container_no_wrap` 错误用例（72 个），runtime-error 用例保持 33 个；新增 9 个 `typecheck_diff` fixture（共 69 个），`check_frontend_diagnostics.py` 与自检通过。验证结果：MSYS2 下 stage2 / stage3 均为 1596096 bytes、SHA-256 `91ebfa3cecd1ff45376d406b117be638a98352e57645451d0f452eb8d6a3fbff`；Linux x86-64 Release 下均为 1596172 bytes、SHA-256 `7e8bfa4aef862ad8ad44401f5e998d73c95cc05934ba2d46e09635945a732f6a`；stage2 编译并运行 63 个正向 + 72 个错误 + 33 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 14367 行 / 453489 bytes）：stage1→stage2 26661.2ms / RSS 240.2MB，stage2→stage3 29822.1ms / RSS 225.1MB；stage1 build 175305.3ms、image 12218322 bytes、native provider 9939032 bytes、stage1 编译 131.3ms / RSS 69.8MB、镜像运行 84.0ms / RSS 21.2MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 2/2 通过。

- **垂直切片：可选链 `?.` 与可空类型诊断 / 运算 parity**：`lexer.ski` 增加 `?.`（`question_dot`）token；`parser.ski` 在 postfix 链解析 `optional_chain` 节点；`bytecode.ski` / `codegen.ski` 支持 Type 常量（`IsType`）编码与可选链成员/调用短路降级（null 分支跳过成员读取与实参求值，`a?.b()` 同时检查 callee 是否为 null）；`typecheck.ski` 增加可选链字段/方法类型解析与调用返回类型规则，区分 `(int) -> int?` 与 `((int) -> int)?` 可空函数类型，补齐可空算术 / 索引 / `**` / 调用目标 `TYP0002` possibly-null 警告、可空操作数与 union 结果推断（`s? + "a"` 得 `string`、`int? + 1` 得 `any` 等）、nullable 向非 nullable 赋值 narrowing 诊断、未注解 any 绑定 `cannot infer a type for ...` 警告；`tests/frontend_oracle/typecheck_diff/` 新增 5 个 fixture（可选链 valid/narrow、可空运算、可空函数类型、可空调用目标，共 74 个），`tests/frontend_oracle/typecheck/errors.json` 同步 any 绑定警告；`tools/check_stage1_frontend.py` 新增 `optional_chaining_and_nullable_ops` 正向用例（64 个）与 `optional_chain_narrowing` 错误用例（73 个），runtime-error 保持 33 个。验证结果：MSYS2 下 stage2 / stage3 均为 1644209 bytes、SHA-256 `85ea84280f0d7d2c94db426384b540949e3cb60289a6f3259809d9f593c1a1fd`；Linux x86-64 Release 下均为 1644285 bytes、SHA-256 `c456f5056af8fdc58fbad47dbc861f212fdcc1360e2ef31ad110d08d9d596a99`；stage2 编译并运行 64 个正向 + 73 个错误 + 33 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 14752 行 / 466778 bytes）：stage1→stage2 22875.9ms / RSS 244.7MB，stage2→stage3 25921.4ms / RSS 225.1MB；stage1 build 156704.2ms、image 12535435 bytes、native provider 10186784 bytes、stage1 编译 131.7ms / RSS 71.2MB、镜像运行 82.8ms / RSS 21.5MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 2/2 通过。

- **垂直切片：函数参数 / 返回类型推断 parity**：`typecheck.ski` 为未注解函数 / 方法参数生成隐式泛型变量并在调用点代入，支持前向调用、函数值调用、局部表达式 / 常量返回推导、递归字面量返回种子与 union 返回 / 窄化诊断，并记录函数 AST 用于简单函数体调用点重算（`tc_eval_simple_call_return`）；`codegen.ski` 识别模块限定调用（`std.*` / 导入包别名）避免把命名空间 `*_in_place` 函数误判为接收者写回（此前 `std.dict.delete_in_place` 会覆盖 `std.dict` 导致 stage2 运行时参数错位）；`tests/frontend_oracle/typecheck_diff/` 新增 4 个 fixture（inferred returns / methods / locals / forward，共 78 个），`tools/check_stage1_frontend.py` 新增 `inferred_functions_and_methods` / `namespace_in_place_call` 正向用例（66 个）与 `inferred_return_mismatch` 错误用例（74 个），runtime-error 保持 33 个。验证结果：MSYS2 下 stage2 / stage3 均为 1712088 bytes、SHA-256 `1cb045bf46f71cc07b546057039a4d6a0fc0ee510b9f08393a25fe3fac4c31ce`；Linux x86-64 Release 下均为 1712164 bytes、SHA-256 `f06a4e6846e6b495e3c072e7eda1f3adc70f91956590e1bedcd81aa9c5d82752`；stage2 编译并运行 66 个正向 + 74 个错误 + 33 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 15749 行 / 499368 bytes）：stage1→stage2 23143.3ms / RSS 255.2MB，stage2→stage3 26703.8ms / RSS 235.9MB；stage1 build 156105.1ms、image 13290006 bytes、native provider 10777480 bytes、stage1 编译 130.7ms / RSS 74.1MB、镜像运行 82.4ms / RSS 21.4MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 2/2 通过。
- **垂直切片：未注解参数约束推导 parity**：`typecheck.ski` 移植 C++ 参数约束扫描：`std.ops` / `std.traits` 算子与 `Iterable` 协议约束、`std.ops` 可见性与字符串字面量 `+` 特化的 `union<string, char, Add<string, any>>`、索引 / 可变索引、位运算 / 移位、逆向幂、算术与幂约束、协议交集合并、唯一协议方法名（`at` / `set_at` / `op_pow` / `op_neg` 等）以及函数值调用约束；支持约束与数字、union、protocol 参数匹配及协议泛型参数合并，并在直接调用、方法调用和函数值调用处执行参数校验；`tools/bench_stage1_frontend.py` 将 native image 构建超时由 180s 调整为 300s。新增 8 个 `typecheck_diff` fixture（inferred param operator / string literal / iterable / protocol intersection / pow / method / function-value / valid ops，共 86 个），`tools/check_stage1_frontend.py` 新增 `inferred_parameter_constraints` 正向用例（67 个）与 `inferred_param_constraint_reject` / `inferred_param_string_constraint_reject` 错误用例（76 个），runtime-error 保持 33 个。验证结果：MSYS2 下 stage2 / stage3 均为 1817804 bytes、SHA-256 `d80eb85c2c32d4d735539b31ace6a0ca6fd509a0447449b8e8f1b29348b081a6`；Linux x86-64 Release 下均为 1817880 bytes、SHA-256 `4266a921424a5e04e7adc777243b6e7948c7dcf01709ac1c6d22d21934f2c98f`；stage2 编译并运行 67 个正向 + 76 个错误 + 33 个 runtime-error 用例通过。Linux 自编译 / 前端基准（刷新 `bench_stage1_selfhost_baseline.json` / `bench_stage1_frontend_baseline.json`，seed 7 文件 16674 行 / 530157 bytes）：stage1→stage2 27712.5ms / RSS 267.1MB，stage2→stage3 29821.6ms / RSS 249.2MB；stage1 build 194893.6ms、image 14038950 bytes、native provider 11366096 bytes、stage1 编译 138.3ms / RSS 77.2MB、镜像运行 83.2ms / RSS 21.4MB；`bench_regress.py --suite frontend-stage1-selfhost --suite frontend-stage1 --check` 2/2 通过。
## 5. 测试与回归矩阵

每次阶段提交至少运行：

- `compiler_bench_test`、`native_ipc_bench_test`、`perf_baseline_test`；
- `frontend_diagnostics_test`、`frontend_stage1_closure_test`、`frontend_stage1_selfhost_test`；
- `aot_probe_test`、`native_strict_scan_test`、`bytecode_ir_codec_test`、`ipc_native_protocol_test`；
- `native_ipc_test`；
- `vm_differential_test`、`backend_switches_test`；
- `jit_smoke_test` / `jit_differential_test`（涉及共享路径或 JIT 同步改动时）；
- `ski_tests` / `ski_vm_tests`（涉及语言语义、类型检查或序列化时）；
- GC stress / sanitizer / LSan / TSAN 按 CI 矩阵执行；
- 固定机器基线比较：`--suite compiler --baseline ... --max-regression 0.25`、`bench_native_ipc.py --baseline ... --max-regression 0.25`、`bench_regress.py --suite frontend-stage1-selfhost`。

## 6. 风险与约束

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| 静态元数据失效（重绑定 / `SKI_TYPECHECK=off` / deferred recheck） | 走错快路径或错误结果 | 保守资格条件 + 运行时 guard + 失败回退 generic；差分与开关矩阵覆盖 |
| helper 表 / provider ABI 版本遗漏 | 旧镜像加载失败或错误行为 | 每次新增 helper 递增版本；manifest / entry table 校验；拒绝不匹配产物 |
| 所有权 / COW / GC root 错误 | 泄漏、悬垂、COW 语义破坏 | 明确借用 / owned 边界；GC stress + ASan/LSan/TSan；保持 helper 边界 |
| 名称缓存持有临时值 | 生命周期 / 释放错误 | 常量名称模块级持有或 helper 内部缓存；避免未 root 的跨 GC 指针 |
| 过度针对基准优化 | 真实前端收益不足 | P4 用真实 lexer / parser / typechecker 原型复核；基准只作为方向与回归门禁 |
| AOT 构建 / 镜像 / RSS 膨胀 | 发布体积与启动回退 | 每阶段记录 build / image / RSS，固定机器相对基线门禁 |

## 7. 文件与组件（预估）

- AOT lowering / provider ABI：
  - `src/interpreter/aot_lower.{h,cpp}`
  - `src/interpreter/aot_provider.h`
  - `src/interpreter/native_provider.{h,cpp}`
  - `src/interpreter/aot_scalar_lower.{h,cpp}`（若扩展 typed / direct-call 计划）
- 编译 / 类型元数据：
  - `src/interpreter/bytecode.{h,cpp}`、`bytecode_ir_codec.*`
  - `src/interpreter/compiler.cpp`、`compiler_analysis.*`、`typecheck_*`
  - `src/interpreter/ipc_native_protocol.*`、`aot_lower.cpp` manifest 编码
- 运行时共享服务：
  - `src/interpreter/value_runtime.*`、`src/interpreter/vm_bridge.cpp`（仅共享 helper 边界，不重写 VM）
  - `src/interpreter/native_provider.cpp` helper 实现
- 基准 / 测试 / 文档：
  - `benchmarks/frontend_*_bench.ski`、`benchmarks/runtime_mixed_bench.ski`
  - `tools/bench_backends.py`、`tools/bench_native_ipc.py`
  - `tests/test_perf_baselines.py`、`tests/test_aot_probe.cpp`、`tests/native_ipc.py`
  - 本计划、`docs/backend-optimization-plan.md`、`docs/ipc-native-protocol.md`、`docs/roadmap.md`
