# Optional backends

This directory contains optional tensor backends.  They are not part of the
default CPU build.

- `openblas/`: host-op provider loaded through `std.tensor.plugin_load` and
  the existing `ski_tensor_plugin` C ABI.  It uses the same toolchain as the
  main program and is built by the root CMake project when
  `SKI_BUILD_OPENBLAS_PLUGIN=ON`.
- `common/include/`: backend-neutral device backend C ABI shared by CUDA,
  Metal and HIP implementations.
- `cuda/`: standalone device backend subproject, built separately with
  MSVC + CUDA Toolkit as `ski_cuda_backend.dll`.  The MSYS2/MinGW main program
  only includes its pure C ABI header and loads the DLL dynamically.

Future device backends (Metal / HIP) should follow the `cuda/` pattern and
export the same `ski_device_backend_descriptor` symbol with their own provider
name; optional host-op plugins should follow the `openblas/` pattern.
