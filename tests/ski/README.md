# Ski test cases

Self-checking test files for language and stdlib behavior.  The Python suite
still owns the outer runner, timeouts, crash isolation, ctest sharding, and the
independent golden checks for output formatting and diagnostics.

## Running

```powershell
# One module through the normal Python entry point:
$env:SKI_TEST_ONLY_MODULES = "paths"
python tests/test_ski.py build-msys2/ski.exe

# One file directly:
build-msys2/ski.exe tests/ski/paths.ski

# One case while debugging:
$env:SKI_TEST_CASE = "path parse posix"
build-msys2/ski.exe tests/ski/paths.ski

# Skip by exact name or prefix:
$env:SKI_TEST_SKIP = "path parse posix"
$env:SKI_TEST_SKIP_PREFIX = "path parse "
```

`tests/harness.py:run_ski` runs each file in its own process with a timeout
(`SKI_FILE_TEST_TIMEOUT`, default 300 seconds) and requires the `ok:` marker
printed by `ts_finish()`.  A file that exits early without running anything is
reported as a failure.

The Python module for a migrated file stays as a thin shim, so the existing
ctest shards and `SKI_TEST_ONLY_MODULES` keep working:

```python
# tests/cases/paths.py
from harness import run_ski

def run_cases():
    run_ski("paths.ski")
```

`SKI_TEST_SKIP_SOURCE` only applies to Python `check` cases.  Ski cases
have no source string; use exact names via `SKI_TEST_SKIP` or prefixes via
`SKI_TEST_SKIP_PREFIX`.

## Writing a case

```ski
import std;
import std.path;
import std.test as check;

check.test("path parse posix", func() {
  let p = path.parse("/a/b/../c.txt", {"style": path.POSIX});
  check.equal(p["style"], "posix");
  check.same(p["parts"], ["a", "b", "..", "c.txt"]);
});

check.test("path wrong type", func() {
  check.error(func() { return path.normalize(1); },
              "expects a path string");
});

std.sys.exit(check.finish());
```

Helpers:

| Helper | Purpose |
|---|---|
| `check.test(name, body)` | Register one case; unexpected errors are reported and the rest still run. |
| `check.equal(got, want)` | Value equality. |
| `check.same(got, want)` | Kind + value equality; use for `int` versus `float`. |
| `check.is_true(value)`, `check.is_false(value)` | Boolean checks. |
| `check.contains(text, fragment)` | Substring check. |
| `check.error(thunk, fragment)` | Expect a runtime error whose message contains `fragment`. |
| `check.finish()` | Run registered cases, print the summary and return the exit code. |

`check` is the local alias for `std.test`; the `t` alias used in the docs collides with existing locals named `t` in some test files.

## Rules

- One feature per file.  Use the Python module name for single-file modules
  (`paths.ski`); large modules may use `<module>_<area>.ski`
  (`collections_containers.ski`) with one Python shim.  Keep files under
  roughly 150 cases; split larger groups.
- Test names match the old Python `check` names so skip filters keep working.
- Declarations share the file's global scope.  Give structs, enums, and helper
  functions unique names, or keep type-heavy stateful cases in Python.
- Cases should be pure.  Leave cwd/env mutation, temp files, subprocesses,
  threads, sockets, FFI, REPL/pipe behavior, and parser/type-check diagnostics
  in the Python suite.
- Remove the Python `check` in the same change that adds the Ski case.  Do not
  run both versions.
- Keep at least one Python golden case per migrated module for output/error
  formatting, so `==` / `str` bugs cannot hide behind self-consistent
  assertions.

## Migration ledger

| Module | Status | Notes |
|---|---|---|
| `paths` | Ski | 29 Ski cases; 1 Python golden for list/string formatting. |
| `route` | Ski | 32 Ski cases; 1 Python golden for dispatch output. |
| `key_semantics` | Ski (non-thread) | 22 Ski cases; 5 thread/transfer cases and 1 golden stay in Python for TSan. |
| `collections` (set/deque/heap) | Ski (partial) | 24 Ski cases in `collections_containers.ski`; the rest stay in Python. |
| `collections` (graph/lru/list utilities) | Ski (partial) | 36 Ski cases in `collections_more.ski`; the rest stay in Python. |
| `meta` | Ski (pure) | 13 Ski cases; package-visibility tests and 1 golden stay in Python. |
| `language_core` (numeric literals/operators) | Ski (partial) | 48 Ski cases in `language_core_numbers.ski`; parse errors, REPL, and control-flow cases stay in Python. |
| `language_core` (for-in / for_each) | Ski (partial) | 26 Ski cases in `language_core_iteration.ski`; syntax/type-error cases stay in Python. |
| `language_core` (logical/bitwise/bool/ternary) | Ski (partial) | 45 Ski cases in `language_core_operators.ski`; print-format goldens stay in Python. |
| `language_core` (switch) | Ski (partial) | 21 Ski cases in `language_core_switch.ski`; invalid-case diagnostics stay in Python. |
| `language_core` (match) | Ski (partial) | 25 Ski cases in `language_core_match.ski`; binding/compile diagnostics stay in Python. |
| `language_core` (increment/compound/slice) | Ski (partial) | 20 Ski cases in `language_core_updates.ski`; update error diagnostics stay in Python. |
| `language_core` (default parameters/closures) | Ski (partial) | 15 Ski cases in `language_core_defaults.ski`; default-parameter diagnostics stay in Python. |
| `language_core` (lambdas/pipe/placeholders/string append) | Ski (partial) | 24 Ski cases in `language_core_functions.ski`; placeholder syntax errors, append errors, and `return` warnings in `do` blocks stay in Python. |
| `language_core` (protocols) | Ski (partial) | 7 Ski cases in `language_core_traits.ski`; protocol conflict diagnostics stay in Python. |
| `language_core` (control-flow headers) | Ski (partial) | 13 Ski cases in `language_core_headers.ski`; brace/paren syntax errors stay in Python. |
| `decorators` | Ski (partial) | 21 Ski cases in `decorators_behavior.ski`; generator/typecheck/temp-package cases stay in Python. |
| `collections` (builder/append/dict equality) | Ski (partial) | 7 Ski cases in `collections_mutation.ski`; error diagnostics stay in Python. |
| `match_types` (sorting) | Ski (partial) | 13 Ski cases in `match_types_sorting.ski`; sort error diagnostics stay in Python. |
| `match_types` (char/byte) | Ski (partial) | 22 Ski cases in `match_types_char_byte.ski`; literal/conversion diagnostics stay in Python. |
| `match_types` (enum/struct decode) | Ski (partial) | 14 Ski cases in `match_types_decode.ski`; decode diagnostics and temp-package tests stay in Python. |
| `task_methods` | Ski (partial) | 22 Ski cases in `task_methods_basic.ski` and `task_methods_launch.ski`; GC/error/temp-package cases stay in Python. |
| `runtime` (strings) | Ski (partial) | 26 Ski cases in `runtime_strings.ski`; string error/arity diagnostics stay in Python. |
| `runtime` (range) | Ski (partial) | 6 Ski cases in `runtime_range.ski`; range error diagnostics stay in Python. |
| `runtime` (list/dict copy-on-write) | Ski (partial) | 31 Ski cases in `runtime_collections.ski`; access/assignment diagnostics stay in Python. |
| `runtime` (length/list/math) | Ski (partial) | 16 Ski cases in `runtime_values.ski`; math/length error diagnostics stay in Python. |
| `runtime` (loop/control flow) | Ski (partial) | 30 Ski cases in `runtime_control.ski`; loop/range/import diagnostics stay in Python. |
| `runtime` (const/value semantics) | Ski (partial) | 8 Ski cases in `runtime_misc.ski`; const/package/error cases stay in Python. |

Current coverage: 625 Ski cases across the files above.

`diagnostics`, `typecheck`, `lint`, `fmt`, `lsp`, `build`, `get`, `net`,
`io_scripts`, `ffi_real`, stress/differential tests, and all host/REPL checks
stay in Python.
