# 可选计算后端

状态：P4 已实现；G0/G0.5 的 tensor 设备查询与 provider 选择接口已实现，CUDA device backend 子项目骨架已建立（G1 起实现设备数据面/kernel）。默认构建只使用主程序内置的 CPU 实现；OpenBLAS 是可选 host-op 插件，CUDA 是可选 device backend，二者不改变默认语义。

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

插件源码位于 `backends/openblas/`，是独立共享库，不链接进 `ski` 主程序。
需要在部署环境中显式加载：

```ski
import std;
import std.tensor;

let name = std.tensor.plugin_load("libski_openblas_plugin.so");
```

Windows 使用对应的 `.dll` 路径。

## 使用后端

核心 op 覆盖：

```ski
std.tensor.set_backend(
  "matmul", "openblas.matmul",
  {"dtype": std.tensor.DType.F64});
std.tensor.set_backend("solve", "openblas.solve");
std.tensor.set_backend("inverse", "openblas.inverse");
std.tensor.set_backend("det", "openblas.det");

std.tensor.set_backend(
  "matmul", "openblas.matmul_f32",
  {"dtype": std.tensor.DType.F32});
```

注意：不指定 `dtype` 的覆盖是 generic override，会作用于该 op 的所有 dtype（包括
`C64` / `C128`）。`openblas.matmul` 只支持 `F64`、`openblas.matmul_f32` 只支持
`F32`，因此 matmul 应始终按 dtype 限定覆盖，避免复数或整数 matmul 误用不支持的插件实现。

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
// [{"op": "matmul", "device": "cpu", "dtype": null, "backend": "openblas.matmul"}]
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

CUDA / cuBLAS 是显式设备后端，不是可替换 CPU op 的插件：

- `std.tensor.devices()` 查询当前可用设备，`device` 是 tensor 值的一部分；
- 通过 `to_device(t, "cuda:0")` 或构造函数的 `device` 参数显式进入 GPU；
- `set_backend` 仅在同一设备内替换实现，CPU host provider 不能绑定到 CUDA；
- `backend_providers()` 报告 CUDA 是否构建/可用；未启用 CUDA 时设备列表只有
  `"cpu"`，请求 `"cuda:0"` 返回 `tensor.device_unavailable`；
- 当前默认构建不包含 CUDA，GPU 能力按 `docs/gpu-backend-plan.md` 分阶段接入。

GPU 后端是**可选的解释器/runtime device backend 插件**：解释器核心保持通用、厂商中立；
为了与 tensor 的 COW storage、device buffer、stream/event 和 kernel 分派高效协作，允许
device backend 通过独立纯 C ABI 直接接入 runtime/storage 层（而不是强行走纯 op 插件 ABI），
这是有边界的工程妥协。`backends/cuda/` 子项目属于这一插件层，主程序仍通过动态加载使用它。

CUDA 后端位于独立子项目 `backends/cuda/`，使用 MSVC + CUDA Toolkit 单独构建，
主程序仍用 MSYS2/MinGW 构建并动态加载纯 C ABI DLL。所有 device backend 共用
`backends/common/include/ski_device_backend.h` 并导出统一入口
`ski_device_backend_descriptor`，通过 descriptor 的 `name` 区分 provider：

```text
cmake -S backends/cuda -B build-cuda-backend -G "Visual Studio 18 2026" -A x64
cmake --build build-cuda-backend --config Release
```

配置时需让 `CUDAToolkit_ROOT` 或环境变量 `CUDA_PATH` 指向已安装的 Toolkit。
当前子项目只包含通用 ABI 骨架，设备内存、传输与 kernel 在 G1 起实现。
