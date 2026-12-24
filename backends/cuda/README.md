# ski_cuda_backend

CUDA device backend subproject.  This is a standalone build with the MSVC +
CUDA toolchain; the ski main program is still built with MSYS2/MinGW and
loads the resulting `ski_cuda_backend.dll` dynamically through a pure C ABI.

The subproject is intentionally not added to the root CMake project, because
the root build uses a different compiler/generator.  CPU builds do not require
CUDA Toolkit or MSVC.

## Build (Windows)

```bat
cmake -S backends/cuda -B build-cuda-backend ^
  -G "Visual Studio 18 2026" -A x64 ^
  -DSKI_CUDA_ARCHITECTURES=120
cmake --build build-cuda-backend --config Release
```

Outputs `ski_cuda_backend.dll` under `build-cuda-backend/Release/` (or the
configuration matching the generator).

## Boundary

- `../common/include/ski_device_backend.h` is the only header shared with the
  host; it must stay pure C and must not include CUDA runtime/driver headers.
- Every device backend exposes the same pure C entry point
  `ski_device_backend_descriptor`; this DLL declares provider name `"cuda"`.
- CUDA contexts, streams, allocations, kernels and cuBLAS stay inside this
  subproject.  Exceptions must not cross the DLL boundary.
- G0/G0.5 only establish the subproject skeleton and generic ABI descriptor.
  Device memory, transfers, kernels and async events are implemented in G1+.
