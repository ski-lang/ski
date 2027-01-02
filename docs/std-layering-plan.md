# 标准库 API 与包分层规范化计划

| 项 | 内容 |
| --- | --- |
| 状态 | P0 / P1 / P2 / P3 / P4 / P5 全部完成（2027-01-02） |
| 日期 | 2027-01-02 |
| 定位 | 在现有 `std_layer` / package manifest / boundary check 基础上，把 API 可见性、模块分层、feature gate 与依赖方向变成可自动验证的约束 |
| 关联 | [`std-layers.md`](std-layers.md)、[`architecture.md`](architecture.md)、[`stdlib.md`](stdlib.md)、[`type-inference-plan.md`](type-inference-plan.md) |

## 1. 目标

把标准库规范化的重点放在**边界可验证**，而不是一次性拆包或大量重命名：

- 公开 API、模块间内部 API、native private 模块有清晰且可检查的边界；
- 每个 `std.*` 模块都有唯一的 layer、feature、分发类别（base / extension / application）
  元数据来源；
- 脚本依赖、native 依赖和 feature gate 依赖都有自动检查；
- 公共 API 的参数、超时、result / error、资源所有权和文档 / 静态签名保持一致；
- 迁移过程保持语法、运行时语义、诊断和动态回退语义不变，旧接口通过兼容别名过渡；
- `import std;` 继续作为统一门面，重型/领域能力继续留在 `extras`、用户包或第三方包。

## 2. 非目标

- 不改变语言语法、求值模型、GC / COW 语义或现有诊断文本；
- 不为了“分层好看”把稳定的 `std.*` 路径整体迁移到新包；
- 不在本阶段引入 GPU / 媒体 / 数据库等新模块；
- 不把 `std.nn` / `std.grad` / `std.train` 等已有能力移出 `std`；
- 不做全量 API 重命名；需要改名的接口只走 alias + 文档标记废弃的渐进路径；
- 不改变 `SKI_ENABLE_*` 的默认矩阵，除非单独评审 feature 依赖。

## 3. 当前基线与问题

现有资产：

- C++ 侧 L0–L4 分层与 include / link 边界由 `tools/check_boundaries.py` 检查；
- `src/interpreter/std_layers.h/.cpp` 维护 `std_layer`、`std_feature` 与模块表；
- `src/interpreter/builtin_registry.cpp` 维护 native builtin 模块与函数描述；
- `lib/std/modules.ski` 维护公开模块与条件加载；
- `tools/check_docs_sync.py` 维护模块 / export / 文档 / 静态签名的部分一致性；
- `docs/std-layers.md` 与 `docs/architecture.md` 记录当前分层政策。

需要解决的具体问题：

1. **元数据多份维护**：`std_layers.cpp`、`check_boundaries.py` 的
   `BASE_SCRIPT_MODULES` / `APP_SCRIPT_MODULES` / `BASE_NATIVE_MODULES`、
   `modules.ski`、`docs/std-layers.md` 各有一份分类，已存在漂移风险。例如
   `docs/std-layers.md` 的 compute 列表尚未列出 `std.grad` / `std.train`，
   而 `check_boundaries.py` 的 application 集合把多个模块归入
   `APP_SCRIPT_MODULES`，与 `std_layers.cpp` 的 `service` / `compute` 分类
   不是同一维度。
2. **层与分发类别混用**：`std_layer::application` 目前没有注册模块；`APP_SCRIPT_MODULES`
   同时承担“不进入 base 依赖”和“属于高层模块”的职责，需要明确分离
   `layer`（依赖方向）与 `distribution class`（base / extension / application）。
3. **依赖检查覆盖不完整**：当前脚本检查主要基于 `std.<name>` 引用和 layer rank，
   尚未统一校验：
   - feature gate 依赖，例如 `always` 模块不能依赖可选 feature 模块；
   - 脚本模块 import 环；
   - `std._raw` / private native 模块的允许边界；
   - `modules.ski`、`std_layers.cpp`、registry 和文档中的模块集合一致性；
   - 新增模块必须显式声明 layer / feature / distribution class。
4. **内部钩子泄漏到公共表面**：跨模块实现需要的辅助接口（例如最近 select
   实现中 `process_io` 的 `_fill` / `_peek_line` / `_exact` / `_consume*`
   和 `Channel.io`）目前作为可发现成员存在。它们应归入明确的 internal 协议，
   而不是长期作为无文档公共 API。
5. **API 契约未集中检查**：`timeout_ms = 0`、options 校验、`result` vs 抛错、
   `*_async` / task 返回、资源 `close` 所有权等约定分散在文档与实现中；部分入口
   有静态类型签名，部分仍只依赖运行时 `any`。
6. **feature matrix 与文档漂移**：`docs/std-layers.md` 只列了部分 feature；
   `std_feature_for_module` 有独立的 private 模块映射，需要纳入同一份可检查元数据。

## 4. 规范化原则

### 4.1 两个维度分离

每个 `std.*` 模块声明：

```text
layer              runtime / data / service / compute
distribution       base / extension / application
feature            always / net / http / tensor / process / ...
public              public / internal
```

- `layer` 只表达**允许的依赖方向**；
- `distribution` 表达是否属于基础标准库、可选扩展，或仅作为 application
  示例/高层面门；
- `feature` 表达构建期可用性；
- `public = internal` 的模块不进入 `std` 顶层公开文档，不承诺跨版本 API 稳定。

依赖规则：

```text
低层不能依赖高层
base 不能依赖 extension / application
extension 可以依赖 base
application 可以依赖 base / extension
feature always 不能依赖 feature != always
```

层序先保持现有 `runtime < data < service < compute` 的调用事实，不借规范化
机会改变现有模块依赖；若某个 compute 模块使用了 service 能力（当前
`grad` / `nn` 使用 `env` / `random`），必须在元数据中记录为显式 decision，
而不是靠 rank 偶然允许。是否长期允许该方向由 P1 评审决定，并补充对应规则。

### 4.2 公开 / 内部 API 规则

- 用户 API 不以 `_` 开头，且必须在 `docs/stdlib.md` 或 `SYNTAX.md` 中有文档；
- 跨模块内部 helper 统一放在 `lib/std/internal/`、`std._raw.*` 或明确标记为
  `internal` 的模块中；
- native private 模块继续使用 `_name`，只允许 `std` 内部导入；
- 不允许公共 struct / userdata 直接暴露实现字段供其他包调用；确需跨包访问的
  能力提供 package-internal 约定或内部模块函数；
- 解释器 / 文档同步检查拒绝未声明的下划线公共导出。

### 4.3 API 契约规则

公共 API 按以下维度登记和校验：

```text
输入类型与 options 校验
timeout_ms = 0 的统一语义（阻塞/无限等待或明确文档化的非阻塞含义）
同步 API 抛错 vs try_* 返回 result vs *_async 返回 task
资源所有权：拥有 / 借用、close 是否幂等、close 是否关闭借用流
错误 kind 与可恢复性
静态类型签名与 runtime 校验一致
```

每个新公开 API 必须同时提交：实现、typecheck / 静态签名（如适用）、文档条目、
错误路径测试和 feature / layer 元数据。

## 5. 分阶段实施

### P0：审计与决策冻结（0.5–1 天）

任务：

1. 盘点所有 `std` 模块：
   - `layer`、`distribution`、`feature`、`public/internal`；
   - 脚本 import 的 `std.*` 与 private `_*` 依赖；
   - 每个公开函数 / struct / 方法是否已文档化、是否有静态签名；
   - 每个 `SKI_ENABLE_*` 对应的模块和 native private 依赖。
2. 盘点公共表面上的内部钩子：
   - `lib/std/*.ski` 中的下划线导出；
   - native userdata 的 `_` 方法和内部字段；
   - 记录为迁移清单（先不改行为）。
3. 评审并冻结：
   - `layer` 顺序与 compute → service 的例外策略；
   - `distribution` 分类清单；
   - `public/internal` 命名和允许的跨包内部通道；
   - feature 依赖闭包规则；
   - API 契约清单模板。
4. 输出更新后的 `docs/std-layers.md` 草案（只修文档与分类，不改代码）。

验收：

- 每个模块都有唯一分类，不再同时出现在互相矛盾的清单里；
- 现有 `boundary_check_test` / `docs_sync_test` 仍通过；
- 形成可执行的迁移清单（模块、文件、风险、是否涉及公共 API）。

### P1：单一元数据源与自动依赖检查（1–2 天）

任务：

1. 选定单一模块元数据源（优先在 `std_layers.h/.cpp` 的 `std_layer_spec`
   扩展字段，或由 registry 生成检查输入），让以下信息从同一来源导出：
   `module`、`layer`、`distribution`、`feature`、`public/internal`。
2. 改造 `tools/check_boundaries.py`：
   - 从元数据源读取脚本 / native 模块分类，删除或生成硬编码集合；
   - 校验 `modules.ski` 与元数据模块集合、条件 feature 一致；
   - 校验脚本 `import std.*` / private `_*` 的 layer、distribution、feature 规则；
   - 检测脚本 import 环；
   - 校验 `feature::always -> feature::always` 依赖；
   - 允许 `std._raw` / internal 模块的显式白名单，并对新增白名单要求注释。
3. 扩展 `tools/check_docs_sync.py`：
   - 检查 `docs/std-layers.md` 的模块列表、layer、feature 与元数据一致
     （或生成该节并要求 diff 为空）；
   - 检查公开 export 与文档/静态签名的覆盖；
   - 增加 public/internal 命名扫描。
4. 统一 feature matrix：把 `std_feature_for_module` 的 private 映射纳入元数据，
   更新 `docs/std-layers.md` 的 feature 表。

验收：

- 新增/删除模块若未声明元数据、文档或 feature，测试失败；
- 人为移除一个 layer/feature 声明、制造跨层依赖或 feature 反向依赖，测试能报错；
- 现有模块全部通过，无意外依赖变更；
- `boundary_check_test`、`docs_sync_test`、`typecheck` 定向测试通过。

### P2：内部边界清理（1–2 天，行为不变）

任务：

1. 将 `std` 跨模块内部 helper 集中到内部边界：
   - 处理 `process_io` 的 `_fill` / `_peek_line` / `_peek_exact` /
     `_consume` / `_consume_line` / `_pending_size`；
   - 处理 `Channel.io` 等仅为模块间通信而暴露的字段；
   - 目标形态优先是“内部模块函数 / 明确 internal namespace”，其次才是
     受控的下划线 native 方法，并保证不在公共文档中宣传。
2. 扫描并清理其他 `lib/std/*.ski` 下划线导出与内部字段；
   对必须保留的兼容入口建立显式 exception 列表和移除版本计划。
3. 补测试：
   - 公共 `std` 文档同步检查拒绝未登记的下划线导出；
   - 用户脚本尝试访问内部模块 / 内部钩子的诊断与现状一致；
   - 现有 select / ipc / rpc / fs 行为回归通过。

验收：

- 公共符号表无新增内部泄漏；
- 内部 helper 不依赖用户可重绑定名称；
- 不改变现有公开 API 的调用结果、错误 kind 和类型推导；旧路径如需保留则保留 alias。

### P3：API 契约规范化（2–3 天，增量）

任务：

1. 建立公共 API 契约登记表（脚本模块 export + native builtin registry + struct 方法），
   先覆盖高频核心：
   - `std.io` / `std.fs` / `std.process` / `std.ipc` / `std.net`
   - `std.task` / `std.thread` / `std.channel`
   - `std.list` / `std.dict` / `std.string` / `std.bytes`
2. 统一并文档化行为：
   - `timeout_ms = 0` 的语义；负数/类型错误诊断；
   - options dict 的 key 校验与未知 key 策略；
   - `try_*` / `*_async` / 普通函数的返回 / 抛错约定；
   - handle 所有权和 `close` / 借用流语义；
   - 错误 kind 命名和稳定文本约束。
3. 在 `typecheck_builtin_types.cpp` / 脚本推导侧补齐或集中化公开入口静态签名；
   `check_docs_sync.py` 增加契约字段和签名一致性检查。
4. 对发现的不一致只做兼容性修复：保留旧别名 / 旧行为，新增明确约定和迁移说明。

验收：

- 核心模块契约登记覆盖率 ≥ 90%，每个缺签名的入口都有明确 `any` 例外说明；
- 文档、静态签名、runtime 校验和测试三者一致；
- 新增回归测试覆盖每个规范化错误路径；
- 不改变既有用户程序的求值结果和错误恢复语义。

### P4：分发类别与可选模块收口（按审计结果，1–2 天）

任务：

1. 根据 P0 清单确定 `base / extension / application` 最终归属：
   - `server / cache / kv / rpc / metrics` 等高层门面是否需要调整
     distribution（不强制移出 `std`）；
   - `grad / nn / train` 保持 compute 还是 extension/compute 双标记；
   - `application` 只用于 examples / 独立 package，不进入 std 注册表。
2. 处理 feature gate：
   - 可裁剪模块声明其必需 feature；
   - 依赖 feature 被关闭时的导入诊断保持一致；
   - 更新 `docs/std-layers.md`、`docs/architecture.md` 与 release notes。
3. 如确需拆分包，只迁移实现文件到内部模块，保持公开 `std.*` 路径和签名不变；
   新增 `std.*` 路径必须同时通过元数据、feature、文档、typecheck 检查。

验收：

- 不存在只靠文档约定维持的分类；
- 所有 `SKI_ENABLE_*` 关闭组合的现有构建 / 测试仍通过；
- 公共 `std` 路径无破坏性变更。

### P5：冻结与持续门禁（0.5 天）

任务：

- 将 `boundary_check_test`、`docs_sync_test` 与新增静态契约检查纳入 core 回归；
- 在 `docs/std-layers.md` 固定“新增模块检查清单”：
  1. 选择 layer / distribution / feature / public 级别；
  2. 更新单一元数据源与 registry；
  3. 补脚本 / native 实现与静态签名；
  4. 补文档与错误路径 / feature 关闭测试；
  5. 运行 `boundary_check`、`docs_sync`、typecheck 和 core 回归。
- 记录后续可选项：生成 `std-layers` 文档表格、按层生成 API 覆盖报告、
  对 extension/application 包提供单独测试矩阵。

验收：

- 文档与自动检查成为新模块合并门槛；
- 任何分层 / feature / 内部 API 漂移都能在 CI 本地阶段失败；
- 完整 core 回归通过，`git diff --check` 干净。

### P0 实施记录（2027-01-02）

- 新增 [`std-layering-audit.md`](std-layering-audit.md)：盘点 74 个公开 `std` 模块、
  51/23 native/script 划分、59 个 private native 模块描述、465 个公开脚本 export；
- 冻结 `layer` 与 `distribution` 两个维度：
  - layer 保持 `runtime < data < service < compute`，`application` 仅用于非 std 包；
  - extension = `cache / grad / kv / metrics / nn / rpc / server / train`，其余 66 个为 base；
  - `compute -> service` 冻结 allowlist：`grad -> env/random`、`nn -> random`；
- 冻结 public/internal 规则并记录当前内部泄漏清单：
  `process_io._*` 6 个内部方法和 `Channel.io`；16 个公开 struct 带包内私有字段；
- 冻结 feature 分类与 hard/soft 依赖，记录 private `_kv_rocks` / `_kv_leveldb`
  feature 映射缺口和 `std.server` / `std.cache` / `std.kv` 的 soft 依赖；
- 更新 [`std-layers.md`](std-layers.md) 为完整模块清单、distribution、feature matrix
  与边界决定草案（补齐 gc / inplace / matrix / vector / syntax / test / grad / train，
  补全 feature 表）；
- 建立 P2 迁移表与 P3 API 契约模板；本阶段未修改运行时、语法、诊断或公共 API；
- 验收：`tools/check_docs_sync.py` 与 `tools/check_boundaries.py` 通过。

### P1 实施记录（2027-01-02）

- `src/interpreter/std_layers.h/.cpp` 扩展为单一元数据源：
  - `std_layer_spec` 增加 `distribution` / `kind` / `visibility`；
  - 新增 `std_private_module_spec`（60 个 private native 模块，含内部 `_script`）；
  - 新增 `std_feature_dependency`（5 条 hard、6 条 soft feature 依赖）；
  - `std_feature_for_module` 从 private → public → layer spec 派生 feature，
    修复 `_kv_rocks` / `_kv_leveldb` 的 feature 映射缺口。
- `tools/check_boundaries.py` 改为读取同一元数据：
  - 删除 `BASE_SCRIPT_MODULES` / `APP_SCRIPT_MODULES` / `BASE_NATIVE_MODULES`
    等硬编码分类集合；
  - 校验 `std_layers.cpp`、`lib/std/modules.ski`、`builtin_registry.cpp` 的模块、
    kind、feature 条件、private 映射一致；
  - 校验脚本依赖的 layer、distribution、feature 规则，compute -> service
    allowlist，feature hard/soft 依赖，脚本 import 环与 private 引用边界；
  - 校验 CMake 中的 hard feature 依赖；
  - 增加 `--self-test` 合成用例覆盖跨层、base→extension、always→feature、
    未声明 feature 依赖、环、缺失元数据/文档等失败路径。
- `tools/check_docs_sync.py`：
  - 解析新的元数据表并校验 `docs/std-layers.md` 的层模块列表、extension 列表、
    feature matrix、hard/soft feature 依赖；
  - 增加 public/internal 命名扫描（拒绝公共下划线 export，native 内部方法
    采用显式 allowlist）；
  - 增加 `--self-test` 覆盖文档模块缺失检测。
- `CMakeLists.txt` 新增 `stdlib_layering_policy_test` 与
  `stdlib_docs_layering_policy_test`；`docs/std-layers.md` / 审计文档同步更新。

### P2 实施记录（2027-01-02）

- 新增私有 native 模块 `std._process_io`（映射到 `std.ipc`，feature `process`），
  提供 `fill` / `peek_line` / `peek_exact` / `consume` / `consume_line` /
  `pending_size`；`process_io` userdata 不再暴露这些 `_` 方法，公开方法保持
  `write` / `flush` / `read_line` / `read_exact` / `close` 不变；
- `lib/std/ipc.ski` 通过 `import std._process_io as process_io_native` 调用内部
  缓冲操作，内部 helper 不再依赖可重绑定的 `std` 全局路径；
- `Channel.io` 公共字段收回为包内私有 `_io`，`ipc.select` 通过同包私有 helper
  `_channel_io` 访问 transport；`check_docs_sync.py` 的 native 下划线方法
  allowlist 清空，新增 `_` export / native 方法泄漏自动拒绝；
- `tests/ski/ipc.ski` 增加 internal hook 不可访问回归；`stdlib_builtins`（含
  IPC select / JSONL / Hybrid / Native / RPC / FS 场景）与 `ipc.ski` 通过；
- 私有 native 模块元数据更新为 61 个（新增 `_process_io`）。

### P3 实施记录（2027-01-02）

- 新增契约登记表 `docs/std-api-contracts.md`：登记 268 个核心 API
  （native 238 + script ipc 30），定义 25 个契约类，覆盖全局
  `timeout_ms` / `options` / result / 所有权 / 错误 kind 约定；登记覆盖率 100%；
- 新增 `tools/check_api_contracts.py` 并纳入 `docs_sync_test` 与
  `stdlib_api_contracts_test`：校验核心 API 清单、契约类定义、覆盖率、
  native 静态签名覆盖率（当前 97.1%）和缺失签名的显式 `any:` 例外说明；
- 在 `src/interpreter/typecheck_builtin_types.cpp` 补齐核心缺失静态签名：
  `std.io` / `std.fs` 同步与异步入口、`std.bytes` 打包/查找/切片/视图、
  `std.string.join/split/format`、`std.net.close`、
  `std.process.stderr_mode`；`std.string.substr` 与 `std.task.scope` 保留为
  显式 `any:` 例外以维持既有渐进类型与运行时诊断兼容性；
- 新增 `tests/cases/api_contracts.py` 回归并注册到 `tests/test_ski.py`，覆盖
  `timeout_ms` 负数/类型错误、options 类型与未知 key 策略、close 幂等性、
  标准流不可关闭、`ipc.connect` 借用流关闭和 `try_*` / `catch` result 约定；
- 修复 `ipc.connect` 的 close 路径：对 process_io 调用适配器 close，对普通
  stream 使用 `std.io.close`，使文档中的“关闭借用流”契约成立；
- 定向验证：`typecheck`、`io_scripts`、`stdlib_builtins`、`api_contracts`、
  `docs_sync`、`boundary_check`、`stdlib_api_contracts_test` 通过。

### P4 实施记录（2027-01-02）

- distribution 最终收口：8 个 `extension` 模块全部为 script + feature 非 `always`，
  `base` 66 个，`application` 不进入 `std`；`check_boundaries.py` 新增强制检查，
  self-test 覆盖 native extension / always extension 失败路径；
- feature 元数据一致性：检查 `std_layers.h` 的 `std_feature` 枚举、`std_layers.cpp`
  的 `std_feature_enabled` 分支、`package_std.cpp` 的 `std_feature_known` 集合与
  模块 feature 集合一致；hard feature 依赖继续与 CMake 强制规则校验；
- 统一 feature 关闭导入路径：`package.cpp` 在解析 `std.*` 导入前检查 layer feature，
  对 script / native 被裁模块统一返回 `package not found: std.<name>`，禁止源码目录回退；
- 更新 `docs/std-layers.md`、`docs/architecture.md` 与
  `docs/release-notes/v0.4.0.md`，补充 P4 distribution/feature gate 规则；
- 保持公开 `std.*` 路径、签名与已有 feature 默认矩阵不变。

### P5 实施记录（2027-01-02）

- `CMakeLists.txt` 将 `docs_sync_test`、`boundary_check_test`、
  `stdlib_layering_policy_test`、`stdlib_docs_layering_policy_test`、
  `stdlib_api_contracts_test` 的标签改为 `core;docs`，纳入 core 回归门禁；
- `tools/check_docs_sync.py` 增加 `check_layering_guide()`，强制
  `docs/std-layers.md` 保留新增模块检查清单与后续可选章节及关键门禁文本；
- `docs/std-layers.md` 固定“新增模块检查清单”与“后续可选”，覆盖 layer /
  distribution / feature 选择、元数据与 registry、静态签名与 `any:` 例外、
  文档/错误路径/feature 关闭测试、本地完整检查命令；
- 更新 `docs/release-notes/v0.4.0.md` 记录分层与 API 契约检查门禁；
- 验收：完整 core 回归（含新增 docs/layering/API contract 检查）通过，
  `git diff --check` 干净。

## 6. 风险与回滚策略

| 风险 | 缓解 |
| --- | --- |
| 元数据迁移误改现有依赖 | P1 只校验不改变解析；先以“告警+白名单”跑一轮再收紧 |
| 内部钩子迁移影响 `ipc` / `rpc` / select | P2 保持旧内部入口兼容，先用原入口完成重构和差分测试 |
| 静态签名收紧导致用户 `any` 代码报错 | 保持 gradual 规则；只对已证明类型报错，动态值继续走 `Any` |
| feature gate 检查误伤可选组合 | 建立 feature 依赖闭包表并跑现有 `backend_switches` / minimal build 组合 |
| API 契约“统一”破坏旧行为 | 新约定只加检查与文档；旧行为保留 alias，重大变化另开兼容版本讨论 |

## 7. 总体完成标准

1. 模块元数据单源、无重复硬编码分类；
2. 依赖方向、脚本环、feature 依赖、文档同步、内部 API 泄漏均有自动测试；
3. 公开 API 有统一契约登记与静态签名覆盖；
4. `docs/std-layers.md` / `docs/architecture.md` / `docs/stdlib.md` 与实际代码一致；
5. 语法、运行时语义、诊断与回退语义不变；
6. 定向测试、完整 core（含 `boundary_check_test`、`docs_sync_test`）全部通过。
