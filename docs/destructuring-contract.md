# Destructuring Contract

This note defines the shared semantics contract for destructuring in Ski.
It is a maintenance contract (P0): no syntax/semantic changes, but future
frontend/backend work should preserve these rules across AST interpreter, VM,
JIT, and native AOT.

## Surface Forms

- Declaration destructuring: `let <pattern> = expr;` / `const <pattern> = expr;`
- Parameter destructuring: `func f([a, b]) { ... }`, `func f((a, b)) { ... }`, `func f(Point { x, y }) { ... }`
- `for` destructuring is lowered by parser to declaration destructuring per iteration.
- Tuple assignment (`a, b = ...`) is lowered by parser to hidden bindings + assignments.

All forms share pattern matching/binding semantics.

## Pattern Binding Rules

- Supported patterns: binding name, wildcard `_`, literal, list, tuple, dict, struct/enum container pattern, rest (`...name`), as-pattern, type/range/or where supported by pattern syntax.
- Bindings are created only on successful match.
- Repeated binding names in the same destructuring pattern are an error (`symbol repeated ...`).
- `const` destructuring binds read-only names; assignment to them fails with constant-assignment error.
- Missing field/key, arity mismatch, or type/shape mismatch fails as a destructuring/match failure with source location.
- Runtime evaluation order is: evaluate source value, then match/bind; failed match must not partially publish bindings.

## Backend Contract

- Compiler lowers statement destructuring to `MatchBind` (pattern table entry).
- Parameter destructuring is compiled into `param_patterns` and bound at frame entry.
- VM has a fast path for simple list/dict parameter destructuring; it must be behavior-identical to the generic matcher.
- JIT/native AOT must preserve the same success/failure values and observable errors as VM.
- Any new pattern feature must add differential coverage (VM/JIT/AOT/native strict scan path).

## Minimum Regression Coverage (P0)

- `tests/ski/destructuring_contract.ski`: tuple/list/dict/struct/nested/rest, parameter destructuring, const read-only, mismatch failures.
- Existing cases: `tests/cases/match_types.py`, `tests/cases/tuple_semantics.py`, `tests/ski/tuple_semantics.ski`, `tests/cases/collections.py` (where applicable).
- JIT differential should include at least one destructuring case in curated matrix.

## Refactor Guidance (non-goal now)

- Do not redesign destructuring AST/bytecode now.
- Prefer small shared helpers/contracts for bind-plan checks over duplicating logic across backends.
- Keep fast paths only where profile-justified; semantics come first.
