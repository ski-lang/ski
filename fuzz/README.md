# Fuzz targets

These targets use libFuzzer and therefore require Clang.

```bash
cmake -S . -B build-fuzz -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DBUILD_TESTING=OFF \
  -DSKI_BUILD_FUZZERS=ON
cmake --build build-fuzz --target \
  fuzz_http1_parser fuzz_type_text_parser fuzz_thread_transfer
```

Run a target directly; libFuzzer generates and mutates inputs itself:

```bash
./build-fuzz/fuzz_http1_parser
./build-fuzz/fuzz_type_text_parser
./build-fuzz/fuzz_thread_transfer
```

Useful options:

```text
-runs=N            stop after N inputs
-max_total_time=N  stop after N seconds
-corpus=DIR        persistent corpus directory
-artifact_prefix=DIR
```

The CI `fuzzers` job builds all three and runs a short smoke pass.

`SKI_BUILD_FUZZERS` adds ASan/UBSan instrumentation globally and cannot be
combined with `SKI_SANITIZE` or `SKI_TSAN`.
