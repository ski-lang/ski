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
  fuzz_http1_parser fuzz_type_text_parser fuzz_thread_transfer \
  fuzz_embed_image fuzz_embed_manifest fuzz_bytecode_ir_store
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

The CI `fuzzers` job builds these targets and runs a short smoke pass with
the checked-in corpus:

```text
fuzz/corpus/http1_parser/      HTTP/1 requests, responses, malformed input
fuzz/corpus/type_text_parser/  builtin, generic, function and ref type text
fuzz/corpus/embed_image/       valid .skie seed; container, checksum, flags, Proto verification
fuzz_embed_manifest            AOT provider manifest metadata/version/type parsing
fuzz_bytecode_ir_store               Proto store artifact header and section parsing
```

`fuzz_thread_transfer` takes encoded entry blobs, so it runs without a
checked-in corpus; artifacts are produced by the test suite.

Long-running fuzzing is left to a local or scheduled run:

```bash
./build/fuzz_http1_parser fuzz/corpus/http1_parser -max_total_time=600
```

`SKI_BUILD_FUZZERS` adds ASan/UBSan instrumentation globally and cannot be
combined with `SKI_SANITIZE` or `SKI_TSAN`.
