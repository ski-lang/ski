# Tensor 扩展 op 计划

状态：**已实现**。Phase 1（内部 registry）、Phase 2（脚本入口）、Phase 3（独立 C ABI / 插件加载）和 Phase 4（bound op、dtype-aware backend override）均已完成；OpenBLAS/LAPACK 参考插件覆盖 matmul 与主要分解。异步 op 和额外 priority 策略按需扩展。

本文定义 tensor core 与外部算法/后端插件之间的 op 契约、生命周期和分阶段改造顺序。

目标：

- tensor 存储、COW、shape、dtype、view 和基础逐元素/归约继续由主程序提供；
- 矩阵算法和可选后端不再继续堆进主程序；
- 用户可以注册新 op 或替换后端；
- 标准库 `std.linalg` 只绑定抽象 op 名，不绑定具体插件；
- 插件卸载行为确定、可测试，不产生悬空函数指针。

非目标：

- 不把 `tensor` 内建值类型改成 native `userdata`；
- 不在第一版加入 autograd、ML layer、CUDA stream、分布式通信；
- 不要求现有 `add` / `sum` / `matmul` 立即经过插件 dispatcher。

## 1. 分层

```text
Ski 用户代码
  std.tensor.* / std.linalg.*
        ↓
脚本 facade
  类型转换、参数校验、默认值
        ↓
host op registry
  名字解析、bound op、dispatch、生命周期
        ↓
native tensor plugin（host-op provider）
  qr / svd / conv2d / vendor.blas.matmul
        ↓
plugin 内部 CPU kernel
  scalar / AVX2 / OpenBLAS
```

`std.linalg.qr` 绑定的是 op 名 `"qr"`，不是 `acme.tensor` 这个具体插件。
CUDA / Metal / HIP 等 device backend 不走本插件 ABI，而是使用独立子项目与
`backends/common/include/ski_device_backend.h`，见 [`gpu-backend-plan.md`](gpu-backend-plan.md)。

## 2. 核心契约

内部第一阶段先使用 C++ 接口：

```cpp
struct tensor_op_options {
    bool deterministic = true;
    bool allow_inplace = false;
};

using tensor_op_fn = bool (*)(const std::vector<tensor_storage_ptr> &inputs,
                              const tensor_op_options &options,
                              std::vector<tensor_storage_ptr> *outputs,
                              tensor_error *error);

struct tensor_op_desc {
    std::string name;
    uint32_t version;
    uint32_t flags;
    std::size_t input_count;
    std::size_t output_count;
    tensor_op_fn call;
};
```

registry 提供：

- `tensor_op_register` / `tensor_op_unregister`
- `tensor_op_has` / `tensor_op_names`
- `tensor_op_bind`：返回 `shared_ptr<const tensor_bound_op>`
- `tensor_op_call_bound`：直接通过缓存的函数指针调用
- `tensor_op_call`：按名字查表，作为动态入口

`tensor_bound_op` 持有 descriptor 的副本，因此 op 从 registry 移除后，已经绑定的 handle 仍然可以调用。真正的插件卸载必须等待所有 bound op 和 active call 结束。

## 3. 外部 ABI

第二阶段增加独立的 C ABI，不与 `ski_module` / `ski_api` 混用：

```text
src/runtime/ski_tensor_plugin.h
```

原则：

- tensor 以 opaque `ski_tensor *` 传递；
- 不暴露 `tensor_storage`、`std::shared_ptr` 或 C++ ABI；
- 访问通过 `dtype` / `rank` / `shape` / `strides` / `data` 函数；
- 输出通过 `create` 创建，所有权交给 host；
- 插件保留输入时必须 `retain`，之后 `release`；
- 错误通过结构化 `kind` / `message` 返回，异常不得跨 C ABI；
- ABI 带 `abi_version` / `size`，只追加字段。

- 插件描述符：

```c
const ski_tensor_plugin *ski_tensor_plugin_descriptor(void);
```

- 视图描述：`ski_tensor_view`（`backends/common/include/ski_tensor_view.h`）是借用、
  不拥有 storage 的纯 C 结构；`ski_tensor_api` 末尾追加 `view()` 回调，旧插件通过
  `api->size` 判断字段是否存在，布局保持向后兼容。设备 buffer 的视图不提供 host
  可访问位，需显式同步/传输后才可读 host 内存。编译使用插件头文件时 include 路径
  同时包含 `src/runtime` 与 `backends/common/include`。

插件在 `init` 中接收 host API 和注册函数，在 `fini` 中释放自己的资源。

## 4. 生命周期：严格禁止卸载仍有 bound op 的插件

`std.tensor.plugin_unload` 只有在以下计数全部为零时才能成功：

- `bound_ops`
- `active_calls`
- `pending_async`

任一非零返回 `tensor.plugin_busy`，且不修改任何状态。

规则：

- user bound op 必须显式 `close()`；
- bound op 的 GC 回收也释放计数，但文档要求长时间持有时显式关闭；
- `close()` 幂等，关闭后再调用报 `tensor.op_closed`；
- 标准库内部 cache 不算 user bound op，但 unload 时必须清空；
- 卸载后重新 load 可以重新绑定；
- 有 active call 时 unload 必须失败，不做隐式等待。

错误 kind：

```text
tensor.plugin_not_loaded
tensor.plugin_busy
tensor.plugin_unloading
tensor.op_unknown
tensor.op_exists
tensor.op_arity
tensor.op_invalid
tensor.op_closed
tensor.abi_mismatch
```

## 5. 分阶段改造

### Phase 1：内部 registry

- 新增 `src/runtime/tensor_op.{h,cpp}`；
- 实现注册、查找、绑定、调用、错误映射；
- 增加 C++ 单元测试；
- 不改动现有 `std.tensor` 行为。

### Phase 2：脚本入口

- `std.tensor.call(name, inputs[, options])`；
- `std.tensor.has_op(name)` / `std.tensor.ops()`；
- 参数转换在 builtin 边界完成，不逐元素复制；
- 新增 builtin 后同步 `docs/stdlib.md` / `SYNTAX.md` 的函数表。

### Phase 3：外部插件

- 独立 C ABI 头文件；
- 插件加载器 `std.tensor.plugin_load` / `plugin_unload` / `plugin_list`；
- `plugin_load` 接受显式路径或短名：短名依次在
  `SKI_TENSOR_PLUGIN_PATH`、`<exe目录>/plugins`、
  `<exe目录>/../lib/ski/plugins` 下查找
  `libski_tensor_<name>.<ext>` / `ski_tensor_<name>.<ext>`；
- 插件与主程序同版本发布、可选安装：ABI 校验仍保留，用于拒绝残留旧插件；
- 一个测试插件（`tests/native/tensor_plugin.cpp`）；
- 覆盖 ABI 校验、重复注册、unload busy、错误隔离。

### Phase 4：facade 与后端

- `std.tensor.bind` / `call_bound` / `op_close` 已实现；
- `std.tensor.set_backend` / `clear_backend` / `backend` / `backends` 已实现，支持 `matmul` / `solve` / `inverse` / `det` 的通用和 dtype 专用覆盖；`qr` / `svd` / `cholesky` / `lstsq` / `eigh` / `eigvals` / `eig` 也可通过 backend override 选择分解实现；
- 可选 OpenBLAS/LAPACK 插件 `backends/openblas/openblas_plugin.cpp`，通过 `SKI_BUILD_OPENBLAS_PLUGIN=ON` 构建为独立共享库；不依赖 Python 测试开关，默认不构建、不加载；
- `linalg.qr` / `linalg.svd` / `linalg.eigh` / `linalg.eigvals` / `linalg.eig` 及复数线代在插件注册同名 op 时优先使用 OpenBLAS 插件；`f32` 使用 `*_f32` op；缺少插件时回退内建 CPU fallback。
- `linalg.least_squares` 在秩亏且 SVD 可用时使用伪逆，否则优先 LAPACK `lstsq` op，最后回退 QR；`linalg.pseudo_inverse` 通过 SVD 组合 API 实现。
- `linalg.rank` / `linalg.condition_number` 基于 SVD；`linalg.cholesky` / `cholesky_solve` / `logdet` 优先插件 `cholesky` op，否则使用内建 Cholesky fallback。
- `std.linalg` 的 `ComplexMatrix` 在插件注册 `complex_solve` / `complex_inverse` / `complex_det` / `complex_eig` / `complex_eigvals` op 时接入插件；包装底层已是交错 complex tensor，插件边界仍按 re/im 打包调用 LAPACK `zgesv` / `zgetrf` / `zgeev`；tensor 核心也已提供交错 `complex64` / `complex128` dtype，并内建对应 CPU fallback。
- 现有 `det` / `solve` / `inverse` 保留 core 实现；
- `matmul` 等核心 op 的 backend override 已实现；priority 策略仍按需。

## 6. 约束

- 第一版只支持连续 tensor；非连续输入由 host 显式 `contiguous()`；
- 第一版只支持同步 op；`call_async` 后续追加；
- op 不直接持有脚本值；如果将来需要，使用独立扩展字段和 GC root；
- 插件是可信 native 代码，受 `SKI_ALLOW_NATIVE` 和 check-only 策略约束；
- 不在第一版支持 autograd。ML 层在脚本包里组合 `std.tensor` / `std.linalg`。
