# 可选计算后端

状态：P4 已实现。默认构建只使用主程序内置的 CPU 实现；OpenBLAS/LAPACK
和后续 CUDA 后端都是可选插件，不改变默认语义。

## 默认语义

```text
默认构建：不加载任何可选后端
matmul / solve / inverse / det：使用内置 CPU 实现
qr / svd / cholesky / lstsq / eigh / eig / eigvals：内置 CPU fallback；插件同名 op 存在时优先
complex solve / inverse / det / eig / eigvals：内置 CPU fallback；插件同名 op 存在时优先
```

后端只改变实现选择，不改变：

```text
API
shape
dtype
错误 kind
确定性默认值
```

## 构建 OpenBLAS/LAPACK 插件

```text
cmake -S . -B build-openblas -DSKI_BUILD_OPENBLAS_PLUGIN=ON
cmake --build build-openblas --target ski_openblas_plugin
```

插件是独立共享库，不链接进 `ski` 主程序。需要在部署环境中显式加载：

```ski
import std;
import std.tensor;

let name = std.tensor.plugin_load("libski_openblas_plugin.so");
```

Windows 使用对应的 `.dll` 路径。

## 使用后端

核心 op 覆盖：

```ski
std.tensor.set_backend("matmul", "openblas.matmul");
std.tensor.set_backend("solve", "openblas.solve");
std.tensor.set_backend("inverse", "openblas.inverse");
std.tensor.set_backend("det", "openblas.det");

std.tensor.set_backend("matmul", "openblas.matmul_f32",
                       {"dtype": std.tensor.DType.F32});
```

分解 op 覆盖：

```ski
std.tensor.set_backend("qr", "openblas.qr");
std.tensor.set_backend("svd", "openblas.svd");
std.tensor.set_backend("cholesky", "openblas.cholesky");
std.tensor.set_backend("lstsq", "openblas.lstsq");
```

`std.linalg` 会优先使用 backend override；没有 override 时按默认规则选择
同名插件 op 或原生实现。

查看当前覆盖：

```ski
let items = std.tensor.backends();
// [{"op": "matmul", "dtype": null, "backend": "openblas.matmul"}]
```

清除：

```ski
std.tensor.clear_backend("matmul");
std.tensor.clear_backend("matmul", {"dtype": std.tensor.DType.F32});
```

## 生命周期

- `set_backend` 持有 bound op；插件在清除所有相关 backend 前不能卸载。
- `plugin_unload` 在有 bound op / active call 时返回 `tensor.plugin_busy`。
- 后端失败时返回结构化 `tensor.*` 或 `linalg.*` 错误；不得跨 C ABI 抛异常。
- 默认路径不依赖插件；插件缺失时原生 fallback 仍然工作。

## CUDA

CUDA / cuBLAS 属于后续独立插件，当前不进入默认构建，也不改变现有 API。
插件应通过同一 tensor plugin ABI 注册 `cuda.matmul`、`cuda.solve` 等 op；
是否启用由部署方显式加载和 `set_backend` 决定。
