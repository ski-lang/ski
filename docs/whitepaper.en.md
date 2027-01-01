# Ski Language Whitepaper

[中文](whitepaper.md) | English

**A functional, gradually typed language for Web backends, scientific computing, and AI training/inference**

> Baseline: v0.3.0  
> Project repository: [https://github.com/ski-lang/ski]
> This document describes Ski's design motivation, semantic model, type rules, and engineering delivery approach; for implementation details and the latest status, refer to the repository documentation and release notes.

---

## 0. Abstract

Ski is a modern functional, gradually typed language for **Web backends, scientific computing, and AI training/inference**. It uses a single unified set of language semantics to cover the entire chain from interactive scripts, data processing, and network services to model training/inference and embedded deployment, avoiding the need to switch between multiple languages and runtimes at different stages.

In terms of paradigm, Ski uses a **functional core** as its backbone: functions are first-class values, supporting closures, higher-order functions, function types, algebraic data types (`struct` / `enum`), pattern matching, pipeline composition, and lazy generators; data defaults to value semantics and immutable UTF-8 text, encouraging side-effect-free transformation and composition. At the same time, Ski does not pursue a purely functional language: local assignment, loops, I/O, `ref` shared mutable state, and explicit error paths exist as controlled capabilities, allowing scripts, services, and numerical computation to express side effects pragmatically.

Ski's design is built around four native pillars:

1. **Native vector/matrix computation**: `tensor` is a built-in value type of the language, natively providing multiple compact dtypes, shape/stride/view, element-wise and matrix operations, reductions, and linear algebra, with SIMD and parallelism support; OpenBLAS, device backends, and the like exist as optional plugins and do not change default semantics. Future GPU support will likewise be integrated through `tensor` values carrying device information and vendor-neutral device backend plugins, while CPU semantics remain the default and stay compatible.
2. **Native UTF-8 strings**: `string` is immutable UTF-8 text, indexed and counted by Unicode code point; `bytes` handles raw binary data; encoding conversion, normalization, and byte view boundaries are expressed explicitly.
3. **Efficient COW value types**: `list`, `dict`, `set`, `deque`, `struct`, `enum`, `tensor`, and other types default to copy-on-write value semantics: reads share the underlying storage, writes detach it, and hidden aliasing is avoided.
4. **GC-managed explicit `ref` types**: ordinary values are not implicitly shared by default; when shared mutable object identity is needed, use `ref T` / `weak T` explicitly. `ref` strong references are managed by reference counting, and strong reference cycles are handled by a cycle collector; this is not a moving tracing GC.

The type system is designed around "safety by default and gradual strictness": scalars remain minimal (the only general-purpose numeric types are 64-bit `int` and IEEE 754 `double` `float`), while gradual checking, structural `proto` protocols, call-site generic instantiation, union/intersection types, and flow-sensitive narrowing together reduce cognitive load; value types and `ref` types are explicitly distinguished at the type level, and errors are handled as values through `result` / `error` / `on error`.

At runtime, concurrency scheduling is based on **stackful fibers**: ordinary functions can suspend and resume at arbitrary call depths without async function coloring or state machine rewriting. The same semantics run through the AST reference interpreter, bytecode VM, JIT, and native-AOT, and can be delivered via `.skim` / `.skie` bytecode images, a C API, a single-file shared library, an SDK, and an append-based precompiled runtime.

---

## 1. Why Ski Is Needed

### 1.1 Gaps in Existing Language Stacks

Today's engineering systems typically need to stitch together multiple languages and runtimes:

- **Data and scientific computing** often rely on dynamic languages and numerical libraries (such as Python + NumPy/PyTorch), which offer high development efficiency but weak static constraints, deployment forms, and runtime boundaries;
- **Web backends** often use a different language and runtime, emphasizing concurrency, I/O, service governance, and stable deployment;
- **Embedded scripting / plugins** require a trimmed footprint, a stable C ABI, and cross-platform delivery; lightweight scripting engines such as Lua and QuickJS are often insufficient in type expressiveness, concurrency/modularity, native numeric and tensor capabilities, and engineering toolchains, so complex scenarios frequently have to introduce an additional heavier runtime or a host-language glue layer, leading to duplicated construction of the same capabilities;
- **AI training/inference** often suffers from fragmented model, numeric type, concurrency, and serialization boundaries between data exploration, training, and online serving.

This stitching incurs ongoing costs: data copying, type and precision conversion, hidden aliasing, fragmented deployment dependencies, and "the same logic having inconsistent semantics across different languages".

### 1.2 Specific Pain Points

1. **Confused boundaries between text and binary**: real-world text encodings are numerous (UTF-8 / UTF-16 / GBK / GB18030, etc.); mixing byte strings with text, implicit encoding conversion, and repeated copying not only produce a large number of boundary errors but also easily cause mojibake and performance loss;
2. **Reference semantics by default for containers**: copying and sharing are hard to distinguish, and writes may affect remote state through aliases, creating high risks in concurrency and refactoring;
3. **Fragmented numeric types**: multiple integer widths, floating-point precisions, and implicit promotion rules increase cognitive load, overload ambiguity, and FFI conversion costs;
4. **Numerical/matrix computation disconnected from the language**: arrays are often external library objects, and the type system, runtime value semantics, concurrent transfer, and deployment cannot be unified;
5. **Broken delivery chain**: scripts, bytecode images, native AOT, and embedded hosts often require different build and run approaches.

### 1.3 Ski's Answer

Ski does not simply pile the above capabilities together; instead, it converges them onto the same semantic model:

- **Unified language**: the same syntax, type system, and runtime semantics cover backend services, scientific computing, AI training/inference scripts, and embedded hosts;
- **Unified memory model**: default COW value semantics + explicit `ref`, serving data computation, concurrency, and refactoring safety at the same time;
- **Unified numeric model**: general-purpose scalars are minimal (`int` / `float`), while dense numerical data selects dtype and layout explicitly through native `tensor`;
- **Unified type model**: gradual typing, structural protocols, and call-site generic instantiation balance scripting flexibility with production checkability;
- **Unified delivery chain**: the same BytecodeIr can be executed by the VM, JIT, and native-AOT, and can be packaged as a general-purpose image, an embedded image, or a host shared library.

---

## 2. Target Scenarios and Design Constraints

### 2.1 Three Target Workloads

| Scenario | Core Requirements | Corresponding Ski Mechanisms |
| --- | --- | --- |
| **Web backend** | High-concurrency connections, asynchronous I/O, HTTP/TLS/WebSocket, databases/KV, processes and workers, graceful shutdown, deployable delivery | Stackful fibers/tasks/generators, `std.net` / `std.http` / `std.tls` / `std.websocket` / `std.server`, `std.db` / `std.kv`, `Shared`/`Locked`, `.skim` / native-AOT / SDK |
| **Scientific computing** | Arrays/matrices, linear algebra, predictable numeric semantics, interactive exploration, C/FFI interoperability, performance | Native `tensor`, dtype/shape/stride/view, SIMD/OpenBLAS, `std.linalg`, `std.complex`, minimal `int`/`float` scalars, FFI, REPL |
| **AI training/inference** | Tensor operations, low-precision dtypes, automatic differentiation, batching, parallel/backend acceleration, embedded inference deployment | Multiple `tensor` dtypes, `std.nn` forward, `std.grad` reverse-mode automatic differentiation, `std.train` data/batch composition, OpenBLAS/device backend plugin interface, native-AOT + `.skie`/SDK |

### 2.2 Shared Constraints

Because all three workloads share the same language, the design must simultaneously satisfy:

- **Safe by default**: value semantics, explicit sharing, explicit error paths; no unauditable implicit state is introduced for performance;
- **Gradually strict**: scripting users are not forced to write full type annotations from the start, while production code can enable strict checking;
- **Numerically efficient**: native tensors, SIMD, and optional high-performance backends coexist without sacrificing default semantic consistency;
- **Predictable concurrency**: stackful fiber scheduling + explicit thread-sharing capabilities + data-only cross-thread snapshots;
- **Consistent delivery**: scripts, services, images, native-AOT, and embedded SDKs share one set of semantics and one bytecode format.

### 2.3 Non-Goals

- Do not build a class-based inheritance OO system;
- Do not adopt a moving tracing GC, and do not require users to manually manage `ref` cycles;
- Do not put complete training frameworks, model repositories, or GPU vendor interfaces into the language core;
- Do not force a dependency on LLVM, CUDA, or any particular database client library in the default build;
- Do not promise the same cross-version compatibility boundary for native plugin ABIs and bytecode images.

---

## 3. Design Pillars

### 3.1 Native Vector and Matrix Computation

`tensor` is a built-in value type of the language, not merely a dynamic object living in some external library:

- Explicit **dtype**: `i8` / `i16` / `i32` / `i64`, `u8` / `u16` / `u32`, `f16` / `bf16` / `f32` / `f64`, `complex64` / `complex128`;
- Explicit **shape / stride / view**: `slice`, `transpose`, `reshape`, and the like follow view/layout and COW rules;
- Native **element-wise operations, comparisons, reductions, matrix multiplication, and linear algebra** (`std.linalg`);
- Supported paths use **AVX2 / NEON SIMD** and parallel tiling, and can also bind **OpenBLAS/LAPACK** host-op plugins or device backends;
- **Backend plugins only replace implementations and do not change default semantics**: APIs, shapes, dtypes, error kinds, and deterministic default behavior remain consistent; when a plugin is missing, the default implementation can still be used as a fallback;
- **Future-oriented GPU / device extension**: the `tensor` type treats device as part of value semantics, supporting device query/selection, explicit host↔device transfer, and same-device validation; GPU kernels, streams/events, and asynchronous scheduling are integrated through an independent device backend plugin ABI, so vendor interfaces do not enter the language core; default builds remain pure CPU, cross-platform, and bytecode-portable.

### 3.2 Native UTF-8 Strings

- `string` is immutable UTF-8 text; `length()` and indexing count by Unicode code point, and `s[i]` returns `char`;
- `bytes` is an independent raw binary value type, supports byte indexing and modification, and can hold arbitrary bytes (including `0x00`);
- Encoding conversion, Unicode normalization (NFC/NFD/NFKC/NFKD), and casefold are all expressed through explicit APIs; implicit comparison, concatenation, and indexing never silently normalize;
- Identifiers use NFC quick-check to reduce confusion between names that look identical but use different code points;
- Source files default to UTF-8, with automatic BOM detection and explicit source encodings (GBK/GB18030, etc.);
- `std.string.as_bytes(s)` provides a read-only bytes view (sharing the underlying storage without copying character data), suitable for read-only byte scenarios such as lexical scanning; when modification is needed, use `std.bytes.from_string` explicitly.

### 3.3 Efficient COW Value Types

- Assignment, argument passing, and return values default to **value semantics**: reads share underlying storage, and writes detach on demand;
- Containers and composite values (`list`, `dict`, `set`, `deque`, `struct`, `enum`, `tensor`) follow a consistent COW model;
- Value semantics eliminate the hidden aliasing problem of "modifying one variable unexpectedly changes another", and also make cross-thread value snapshot semantics clear;
- Performance-sensitive updates can be controlled through explicit in-place APIs or `ref` shared targets, with the trade-off explicitly chosen by the caller;
- Strings are immutable, while `bytes` and containers are mutable values, avoiding mixed "value/reference" semantics.

### 3.4 GC-Managed Explicit `ref` Types

- Use `ref T` explicitly when shared mutable identity or cyclic graphs are needed; use `weak T` for non-owning observation;
- `ref` strong references are managed by reference counting, and strong reference cycles are cleaned up by a cycle collector, so users do not need to break cycles manually;
- Ordinary COW values do not implicitly share object identity, so only explicit `ref` creates shared mutable paths in concurrency and refactoring;
- `ref` / `weak` are thread-local; cross-thread sharing requires value snapshots via `std.ref.snapshot`, data-only messages, or explicit `Shared` / `Locked` capability handles;
- This model avoids the interference of a moving tracing GC with host embedding, FFI pointers, and latency, while retaining automatic lifetime management for shared graph objects.

### 3.5 Scalar Minimalism: One `int`, One `float`

Ski's general-purpose numeric scalars are deliberately minimal:

- **`int`**: 64-bit signed integer; overflow reports an explicit error and does not silently wrap;
- **`float`**: IEEE 754 double-precision `double`;
- **`byte`**: a byte type dedicated to `0..255` semantics (used for `bytes`, binary protocols, etc.);
- **`char`**: a Unicode scalar value (used for string/text semantics);
- No `int8/int16/int32/int64/uint32/...` general-purpose scalar type family is provided.

Rationale:

1. On mainstream platforms such as x86-64 / ARM64, 64-bit integers and double-precision floats both have native register and instruction support, with almost no extra arithmetic cost;
2. A unified bit width eliminates truncation, sign extension, promotion rules, and overload ambiguity among multiple integer types, reducing cognitive load;
3. The memory overhead of 8-byte scalars in scripting, service, and business data scenarios is acceptable; dense data that truly needs compact layout, native vector/matrix computation, and SIMD throughput is uniformly handled by the language's **natively supported `tensor` type and its explicit dtypes**.

Thus Ski's division of labor is clear: **general-purpose scalars are minimal, dense numerical data is carried by explicit dtypes of native `tensor`, and binary data is handled by `bytes`**.

### 3.6 Functional Core and Controlled Mutability

Ski takes the functional paradigm as its language core while retaining controlled imperative and side-effect capabilities:

- **Functions are first-class citizens**: supports function types, closures, higher-order functions, anonymous lambdas/rest parameters, named functions and method decorators, `|>` pipelines, and `std.fn.compose/pipe` composition;
- **Algebraic data types and pattern matching**: `struct` / `enum` (including payload variants) serve as the foundation of data modeling; `match` supports variant patterns, field patterns, sequence/dictionary patterns, guards, and narrowing; generics and structural `proto` protocols provide abstraction capabilities;
- **Laziness and composition**: generators are fiber-based and are both lazy sequences and coroutines that can receive sent values; `std.iter` and the like provide functional data transformation composition;
- **Value semantics support functional data flow**: COW containers/tensors and immutable `string` make "return a new value instead of mutating in place" naturally efficient and prevent hidden aliasing from breaking referential transparency;
- **Side effects are explicit and controllable**: local assignment, loops, I/O, `ref` shared mutable objects, and error paths are all expressed through explicit syntax/types; `ref` / `weak` and `Shared` / `Locked` make sharing boundaries auditable, and errors are handled as values through `result` / `error` / `on error`;
- **A pragmatic non-pure design**: does not force monad/IO types to wrap all side effects, nor require complete elimination of mutable state; the goal is to make functional composition the default style while keeping necessary imperative and shared mutable logic clear, local, and checkable.

### 3.7 Unification of Design Principles

Ski's overall principle is: **value semantics by default, explicit sharing, native domain data types, a functional core, and the same runtime semantics**.

```text
                     ┌──────────────────────────────────┐
                     │  Ski Unified Semantics & Types   │
                     └────────────────┬─────────────────┘
         ┌────────────────────────────┼────────────────────────────┐
         ▼                            ▼                            ▼
  COW Value Types             Explicit Sharing           Native Domain Types
(list/dict/struct/...)     ref/weak (refcount + GC)      (string/bytes/tensor)
         │                            │                            │
         └───────────── Concurrent snapshots / messages / FFI ──────┘
```

Functional composition expresses "how data is transformed", and COW value semantics guarantee that transformations have no hidden sharing by default; `ref` / `weak` and thread capability handles handle explicit sharing; native `string` / `bytes` / `tensor` let domain data computation share the same semantics with the type system, concurrent transfer, and the delivery chain.

---

## 4. Type System Design

### 4.1 Gradual Typing: From Scripts to Production

Ski does not force type annotations on all code:

- Code runs even without type annotations;
- Supports type annotations, function types, container generics, struct/enum field types, etc.;
- The strictness of checking can be configured via `--typecheck=off|loose|warn|strict` or `SKI_TYPECHECK`;
- AST, VM, JIT, and native-AOT share the same language semantics and test baseline.

The goal of type checking is not to replace the runtime, but to move constraints forward to the compile/check stage when needed; the same program can progressively tighten checking strictness as the project matures.

### 4.2 Type Boundary Between Value Types and `ref` Types

- An ordinary `T` type is semantically a value; only `ref T` / `weak T` express shared identity and weak observation;
- Containers and tensors use COW value semantics; `ref` points to a shared target and supports mutable write-back;
- Nullable types `T?`, optional chaining `?.`, and `weak T` upgrade (`upgrade()`) are explicitly expressed in the type system;
- `ref` / `weak` cannot be passed across threads; cross-thread use requires snapshots or explicit shared capability handles.

### 4.3 Structural `proto` Protocols

Ski uses `proto` to declare structural contracts:

```ski
proto Drawable {
  func draw(self);
}

struct Point {
  x: int;
  y: int;
  func draw(self) {
    println("point");
  }
}

func render(x: Drawable) {
  x.draw();
}
```

- Matching is based on method name, parameter count/types, `self` receiver, and return type, without requiring an explicit `impl` declaration;
- Supports default method bodies; methods without a default body must be implemented by inline/`impl` methods;
- There is no class inheritance hierarchy, no `trait`/explicit implementation binding;
- Generic constraints can directly use protocols and combined constraints (such as `[T Hashable & Drawable]`);
- Method calls on unannotated types are looked up based on runtime capabilities; `x is Proto` checks by structural signature.

### 4.4 Generics and Call-Site Instantiation

- Supports generic `struct` / `enum` / `proto` / free functions, with constraints and default type parameters;
- Implicit generic parameters are inferred and instantiated from actual arguments at the call site; constraints on unannotated parameters are not guessed at definition time;
- Generic function bodies are instantiated and checked against actual arguments at the call site, and return branches are validated against the expected type with the result type backfilled;
- Generic lambdas and function values can flow through return values, parameters, assignments, `let` bindings, and unannotated struct fields, preserving their generic signatures;
- Indirect calls/polymorphic function values infer the return type at the call site;
- Type arguments participate only in static checking and are erased at runtime; generic metadata can be queried through `std.meta`.

### 4.5 Union / Intersection / Nullable and Flow-Sensitive Narrowing

- `A | B` denotes a union, `A & B` denotes an intersection, and `T?` is equivalent to `union[T, null];
- `is`, `match`, `?.`, and control-flow analysis provide type narrowing;
- Unions/intersections are validated by member at runtime; container/field path narrowing safely falls back after assignment;
- The type system rejects calls and assignments that clearly violate constraints ahead of time through static checking, but does not prevent gradual scripts from running.

### 4.6 Error Model

- The language provides `result` / `error` value types and structured error handling with `on error(e) { ... }`;
- Errors carry an explicit kind (for example, categories such as `tensor.*`, `embed.*`, `io.*`, etc.) and can be inspected by scripts;
- Built-in error paths do not silently swallow errors; macros/syntax sugar such as `try!` / `catch!` explicitly expand error handling when needed;
- Error paths do not execute user code (for example, structured value formatting diagnostics do not trigger custom methods).

### 4.7 Types and Runtime Representation

- The compiled artifact, BytecodeIr, carries instructions, constants, a location table, and type/declaration metadata;
- Static type checking occurs at build/load time; at runtime, value type tags and necessary constraint checks are retained;
- Type metadata supports `std.meta`, dynamic type queries, structural protocol checks, and image validation;
- The runtime value model remains lightweight and cross-platform portable, without depending on pointer width or platform-specific layouts.

### 4.8 Design Trade-offs and Boundaries

- Structural typing brings more flexible composition, but error messages need dedicated design to remain readable;
- Gradual typing is not zero-cost: `any` and unannotated boundaries still require runtime checks;
- Call-site generic instantiation improves expressiveness but increases type checker complexity (recursive re-entry needs protection);
- Features such as generic methods, `impl Box<int>` specialization, and generic inheritance are not supported, keeping the type model understandable;
- Function types are not supported as targets of `is`/pattern matching, avoiding complex runtime function type identity issues.

---

## 5. Runtime and Memory Model

### 5.1 Value Semantics and COW

- Containers and tensors use COW by default: copying only increments the reference count, and write operations detach after detecting sharing;
- `list` / `dict` / `set` / `deque` and struct/enum follow consistent value semantics;
- COW ensures that "pass-by-value" and "return-by-value" neither create implicit aliases nor require a deep copy every time;
- Performance-sensitive mutations can use explicit in-place methods or `ref` shared targets, with the trade-off explicitly chosen by the caller.

### 5.2 UTF-8 and Bytes

- Text and binary are strictly distinguished: `string` is UTF-8 text, and `bytes` is a raw byte sequence;
- Strings are immutable, while `bytes` are mutable;
- Encoding conversion, Unicode normalization, casefold, and error modes (strict/replace/ignore) are explicitly specified;
- `std.string.as_bytes` provides a read-only zero-copy view (falling back to a read-only copy for non-contiguous strings), and `std.bytes.from_string` provides an independent copy.

### 5.3 Memory Management: Reference Counting and `ref` Cycle Collection

- Ordinary values rely on reference counting to manage lifetimes;
- `ref` strong reference cycles are cleaned up by a cycle collector/scoped marking mechanism, so users do not need to break cycles manually;
- `weak` stores identity and generation information, and upgrades to `null` after the target is collected;
- No moving tracing GC is used: object addresses are stable, facilitating FFI, host embedding, and deterministic resource management;
- Thread-local `ref` heaps and cross-thread data-only snapshots/explicit sharing capabilities have a clear division of labor.

### 5.4 Scalar and Numeric Semantics

- `int` is a 64-bit signed integer, and overflow reports an error;
- `float` is IEEE 754 `double`;
- `byte` truncates with 8-bit unsigned semantics in `0..255`; `char` corresponds one-to-one with Unicode code points;
- Conversions between `int` / `float` and `byte` / `char` are performed through explicit constructors or controlled implicit rules, avoiding implicit precision loss.

---

## 6. Concurrency, Services, and Web Backends

### 6.1 Stackful Fibers and Tasks

- **Stackful coroutines**: each fiber has its own call stack; suspension/resumption can occur at arbitrary call depths of ordinary functions, including paths through higher-order functions, callbacks, decorators, or standard library helper functions, without requiring functions in the call chain to be explicitly annotated `async` or rewritten as state machines;
- **No function coloring**: `launch` starts a task, `await` waits for a task result, `std.task.wait!` provides a macro form, and `std.task.scope` manages subtask lifetimes, waiting, cancellation, and error propagation; synchronous style and asynchronous suspension share the same ordinary function syntax;
- **Suspension does not block OS threads**: asynchronous I/O is driven by an event loop (libuv); when a task suspends its current fiber, the scheduler can run other fibers;
- **Generators are likewise fiber-based**: `std.generator` supports send-value semantics, and `yield` can appear anywhere in an ordinary function call chain;
- **Costs and trade-offs**: each fiber holds its own stack space in exchange for suspension and composition at arbitrary points; compared with stackless async state machines, there is no need to split functions or propagate Future types, making it better suited to complex callbacks, generators, and recursive composition scenarios.

### 6.2 Threads, Processes, and Sharing

- `std.thread.Channel` provides directed endpoint pairs, bounded/unbounded/rendezvous lanes, and `select` / `broadcast`;
- Threads exchange data-only `Message` snapshots; ordinary values are copied/COW, and `ref` cannot cross threads directly;
- `std.thread.Shared` provides immutable cross-thread shared snapshots; `std.thread.Locked` provides an explicit lock-protected shared cell;
- `std.entry.encode` / `std.thread.spawn_entry` support serializing an entry point and its dependency graph (BytecodeIr, upvalues, globals, module namespaces) and starting it across processes;
- `std.worker` / `std.process` support worker/process pools, IPC, cross-process sharing, and process entry encoding.

### 6.3 Web Service Capabilities

- `std.net` provides network primitives such as TCP/UDP, addresses, and resolution;
- `std.http` supports HTTP/1.1 and optional HTTP/2 (nghttp2), synchronous and task-based clients/servers, connection pooling, multipart, redirects, compression, etc.;
- `std.tls` provides client/server TLS based on OpenSSL, ALPN, SNI multi-certificates, mTLS, session resumption, and certificate hot reload;
- `std.websocket` is built on the same network/task runtime;
- `std.server` unifies fiber / threads / processes service models and supports HTTP/TLS/WebSocket/custom protocol adapters;
- Production deployment supports platform rolling updates and `SIGTERM` drain, waiting for in-flight requests to complete before exiting.

### 6.4 Data Storage Boundaries

- `std.db` has a built-in SQLite driver; PostgreSQL / MySQL-MariaDB drivers are optional compile-time capabilities and will be delivered along an independent plugin route in the future;
- `std.kv` has built-in SQLite storage; RocksDB / LevelDB are optional backends and are likewise suited to future pluginization;
- `std.cache` provides Redis/Valkey client capabilities (the protocol implementation is based on the built-in network stack and does not require an additional client library).

---

## 7. Scientific Computing and AI Training/Inference

### 7.1 Native Tensor Computation

- Supports `std.tensor.from_list`, dtype conversion, shape/stride/view, broadcasting, element-wise and reduction operations;
- `std.linalg` provides Vector / Matrix and linear algebra capabilities such as LU, solve, inverse, det, QR, SVD, Eigh, Cholesky, and lstsq;
- `std.complex` provides complex number types and operations;
- The CPU path has built-in SIMD and thread tiling; OpenBLAS/LAPACK is an optional host-op plugin;
- `std.array` / `std.matrix` provide wrapper types with indexing and slice view semantics (`Array` / `Vector` / `Matrix`).

### 7.2 Automatic Differentiation and Training Primitives

- `std.nn` provides forward-only neural network math and lightweight layers (linear, layer_norm, attention, conv2d, etc.), losses, and sampling helpers; it does not include model files, tokenizers, or a complete inference runtime;
- `std.grad` provides reverse-mode automatic differentiation based on an explicit Tape, building the graph only in explicit `std.grad.*` operations and not affecting the default inference path;
- `std.train` provides a thin layer of dataset and batch composition;
- Complete training frameworks, optimizers/distributed training, model repositories, GPU kernels, and model format runtimes are organized by ecosystem/plugins/later stages, and are not forcibly bound into the language core semantics.

### 7.3 AI Inference and Deployment

- `.skim` application images and `.skie` bytecode images can carry inference scripts and preprocessing/postprocessing pipelines;
- native-AOT compiles BytecodeIr into a native provider, suitable for inference services sensitive to startup/runtime performance;
- `ski embed pack/sdk/append` supports packaging inference logic into host-loadable shared libraries or SDKs for embedding into existing services;
- GPU / device backends follow an independent C ABI plugin route, keeping the main interpreter vendor-neutral; device query/selection interfaces (G0/G0.5) are currently complete, and device memory and kernels will be expanded in stages.

### 7.4 Evolution of Tensor GPU / Device Backends

GPU support is a long-term evolution direction for the `tensor` type and runtime, with the following design boundaries:

- **Device is first-class semantics**: `tensor` values carry device information; `std.tensor.devices()` queries available devices, explicit interfaces such as `to_device` handle cross-device migration, and operations require inputs to reside on compatible devices, avoiding implicit copies;
- **Vendor-neutral plugin layer**: CUDA and other GPU backends are loaded as optional shared libraries through the C ABI (`ski_device_backend_descriptor`) in `backends/common/include/ski_device_backend.h`; vendor SDKs do not become default build dependencies of the main program;
- **Do not break default semantics**: CPU remains the default backend; when a device backend is not installed or not enabled, requesting a GPU device returns an explicit `tensor.device_unavailable`-class error rather than silently falling back to CPU or changing result semantics;
- **Phased implementation**: device query/selection interfaces (G0/G0.5) are already available; subsequent stages will advance device allocation and explicit transfer/synchronization, element-wise kernels, matrix multiplication (cuBLAS, etc.), reductions/NN, attention, fiber/stream coordination, and device memory pooling;
- **Consistency with delivery boundaries**: `.skim` / `.skie` bytecode remains platform-independent; GPU capabilities belong to the runtime capabilities of device backend plugins, and native plugins are not within the bytecode compatibility promise; CPU native-AOT and embedded SDKs can still run in GPU-free environments.

---

## 8. Execution, Delivery, and Embedding

### 8.1 One Set of Semantics, Multiple Execution Backends

- **AST reference interpreter**: the semantic reference implementation and fallback path;
- **Bytecode VM**: executes BytecodeIr, supports inline caches and fast paths; JIT is enabled by default on supported 64-bit platforms;
- **JIT**: based on vendored asmjit, compiling hot functions at runtime according to thresholds; `SKI_JIT=0` disables it;
- **native-AOT**: `--level=native` uses the LLVM toolchain to lower BytecodeIr into a native provider and embed it in the image; missing or invalid lowering reports an error at build time, and the VM is not silently used as a runtime fallback.

### 8.2 Bytecode Image Formats

- **`.skim` application image**: general-purpose application image; the default bytecode level is cross-platform portable, while `--level=native` produces an image with a platform suffix and an embedded native provider;
- **`.skie` embedded bytecode image**: independent `SKIEMB` magic, bytecode-only, contains no runtime, platform suffix, or source text; hermetic: user modules, embedded std, and the import closure are all written into the module table;
- Append container: `[runtime bytes][payload bytes][u64 payload_size LE][8-byte magic]`, where `.skim` uses `SKIPKIMG` and `.skie` uses `SKIPSKIE`; no LLVM/linker is required.

### 8.3 Embedded Delivery and SDK

- **Embedded C API**: `ski_engine` provides engine lifecycle, host function registration, evaluation/invocation, value access, and task posting;
- **`ski embed`**:
  - `build/inspect`: build/inspect `.skie`;
  - `pack --level=bytecode|native`: produce a single-file bytecode shared library or native-AOT shared library;
  - `sdk`: generate a self-contained SDK (headers, shared library, pkg-config, and CMake config);
  - `append`: append a `.skie`/`.skim` payload to a precompiled runtime, delivering a linker-free runtime form;
- **profile**: `embed` / `app` / `full` are merely build-time capability sets; on image/embedding-compatible identities, `full` is normalized to `app`. `v0.3.0` is externally released under the `app` profile; `full` serves as the complete capability tier for source builds; in the future, high-dependency features such as databases/KV will gradually become independent plugins.

### 8.4 Bytecode Compatibility Baseline

Starting from v0.3.0, the first long-term compatibility baseline is frozen:

- `.skim` container format v10;
- `.skie` container format v2;
- BytecodeIr ABI 3010;
- Append container magic and payload validation rules.

Conventions:

1. **Version range**: the runtime retains old decoders according to the `[min_supported, current]` supported range, distinguishing "version too old" from "version too new (runtime update required)";
2. **Extension mechanism**: new fields in header/payload use `BCX1` optional/required TLV extension blocks; unknown optional extensions are skipped, and unknown required extensions report that a runtime update is required; tag/opcode/flags numbers are never reused;
3. **std fingerprint policy**: `std_fingerprint` in `.skie`/`.skim` is diagnostic metadata only (the image carries its own compiled std modules) and does not reject old images due to ordinary std changes; the `.skibc` disk cache still enforces a strict fingerprint as a cache invalidation condition;
4. **Opcode freeze**: `Op` numeric values are explicitly numbered and permanently unchanging; new opcodes can only be appended before `Count`; unknown opcodes explicitly report that a runtime update is required;
5. **Compatibility gate**: `tests/fixtures/bytecode/` stores golden fixtures of old formats, and `bytecode_compat_test` verifies in CI that the new runtime continues to read old bytecode.

Native providers / native plugin bindings are tied to the platform ABI and are not included in the above bytecode compatibility promise.

---

## 9. Plugins and Extension Boundaries

Ski extensions are divided into several categories by clear interfaces:

- **OpenBLAS/LAPACK plugin**: an optional tensor host-op acceleration plugin, a separate shared library loaded explicitly, replacing only the implementation without changing default semantics;
- **Device backend plugin**: an independent C ABI (`ski_device_backend`) for devices such as GPUs, keeping the main program vendor-neutral;
- **Tensor op plugin**: the `ski_tensor_plugin` C ABI, supporting op registration, reference-counted binding, and safe unloading;
- **Native module / FFI**: static/dynamic extension via `std.ffi` and native modules;
- **Future DB/KV plugins**: MySQL/PostgreSQL as capability plugins for `std.db`, and RocksDB/LevelDB as backend plugins for `std.kv`, each carrying its own platform dependencies and installed on demand; these are not equivalent to OpenBLAS's optimization fallback semantics.

Principle: **the core stays general-purpose and predictable; optional third-party dependencies are isolated through versioned C ABI plugins; plugins are not part of the bytecode compatibility baseline.**

---

## 10. Current Status and Evolution

### 10.1 v0.3.0 Baseline

- Gradual typing, structural `proto`, call-site generic instantiation, control-flow narrowing, and the error model;
- Foundational native `tensor` / `std.linalg` / `std.nn` / `std.grad` / `std.train` capabilities;
- Web backend networking, HTTP/1, optional HTTP/2, TLS, WebSocket, server, and concurrent runtime;
- AST/VM/JIT/native-AOT execution chain and `.skim` / `.skie` bytecode images;
- `ski embed build/inspect/pack/sdk/append` and the `ski_engine` C API;
- v0.3.0 bytecode compatibility baseline and automated golden fixture validation.

### 10.2 Evolution Directions

- Pluginize high-dependency capabilities such as MySQL/PostgreSQL and RocksDB/LevelDB to keep the `app` base runtime lean;
- Continue expanding native lowering coverage and AOT/JIT performance;
- Expand `tensor` GPU/device support and the training ecosystem: progressively implement device memory, transfer/synchronization, GPU kernels, streams, and asynchronous scheduling through vendor-neutral device backend plugins; keep training frameworks/model runtimes at the library or plugin layer without polluting language core semantics;
- Advance front-end/mid-end self-hosting (while retaining the C++ runtime and stable delivery);
- Strengthen bytecode compatibility testing and the cross-platform release pipeline.

---

## Appendix A: Glossary

| Term | Meaning |
| --- | --- |
| **COW** | Copy-on-Write; reads share storage, writes detach |
| **`proto`** | The keyword for Ski's structural protocol declarations |
| **`ref` / `weak`** | Explicit shared mutable reference / non-owning weak observation reference |
| **BytecodeIr** | Portable bytecode intermediate representation, the basic unit of images and transfer |
| **`.skim`** | General-purpose application image format (bytecode / native provider tiers) |
| **`.skie`** | bytecode-only embedded image format (`SKIEMB`) |
| **`SKIPKIMG` / `SKIPSKIE`** | Append container trailer magics |
| **profile** | `embed` / `app` / `full` build capability tiers; image-compatible identities are only `embed`/`app` |
| **BCX1** | header/payload compatibility extension block format |

## Appendix B: Reference Documentation

- **GitHub repository**: [https://github.com/ski-lang/ski]
- [`README.en.md`](../README.en.md): Language and toolchain overview
- [`SYNTAX.en.md`](../SYNTAX.en.md): Lexical, syntactic, type, and evaluation semantics
- [`docs/tutorial.en.md`](tutorial.en.md): Tutorial from basics to engineering
- [`docs/stdlib.md`](stdlib.md): Standard library API and behavior details
- [`docs/embed-aot-spec.md`](embed-aot-spec.md): `.skie` / `ski embed` / compatibility baseline specification
- [`docs/aot-plan.md`](aot-plan.md): AOT and image plan
- [`docs/embedding.md`](embedding.md): Host embedding C API
- [`docs/backends.md`](backends.md): Compute backends and plugins
- [`docs/releasing.md`](releasing.md): Release and packaging process
- [`docs/release-notes/v0.4.0.md`](release-notes/v0.4.0.md): v0.4.0 release notes
- [`docs/release-notes/v0.3.1.md`](release-notes/v0.3.1.md): v0.3.1 release notes
- [`docs/release-notes/v0.3.0.md`](release-notes/v0.3.0.md): v0.3.0 release notes
