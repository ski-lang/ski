# Seed typechecker differential fixtures

These fixtures are run by `tools/check_frontend_diagnostics.py` against both:

- C++ backend: `ski lint --typecheck=strict --format=json`
- pure-Ski seed frontend: `tools/ski_frontend_seed_typecheck.ski`

The harness compares diagnostics in emission order (without sorting) on
`severity`, `code`, `message`, and `line` (the seed span `startLine`), requires
seed diagnostic spans to stay on a single line, and requires the C++ diagnostic
column to fall inside the seed diagnostic span. Fixtures with no C++ diagnostics
also assert that the seed checker produces no diagnostics.

Covered parity cases: typed `let`/`const`, `return`, assignment, function and
method argument mismatch, too many function/method arguments, list element
mismatch, struct field mismatch, nested call return, global declarations,
member assignment, read-only `self` calling `&self` method, `&self` method as a
value, missing type-level constructor call, protocol missing method and
signature mismatch, `launch` task return wrapping, `task<T>` invariance,
`wait!` non-task operands, generic struct/enum literal field substitution,
generic method return/argument substitution, generic named type argument
mismatch, generic protocol return substitution, valid untyped
reassignment/mixed-list inference, variadic parameter validation/rest element
typing, `proto` variadic rejection, default parameter ordering/types and
inferred parameter types, valid spread call/struct copy-with forms, valid
`goto`/label control-flow forms, decorator non-callable function/method/variable
results, decorated constructor rejection, task-returning decorator diagnostics,
valid named/inline/local decorators, valid `do` block expressions / `do ... while` loops, valid `on error` handlers / error-flow macros, destructuring function / method parameters, generator element and send type inference / `std.generator` / `std.iter` typing, function-type annotations and expression-bodied lambdas, `ref` / `weak` type-modifier diagnostics and implicit ref read / wrap compatibility, and `return` inside a block-expression warning. Function-type parity additionally covers parameter/return variance diagnostics, function-type calls / arity errors, optional and variadic callable compatibility, context-guided and inferred lambda parameter constraints (`Pow`, `Indexable`, `BitAnd`, `Iterable`), `std.iter` / `std.list` / `std.fn` callback diagnostics, and implicit ref rejection in container elements. Nullable parity additionally covers optional chaining (`?.`) parsing, checking and bytecode codegen, nullable function-type parsing (`((int) -> int)?` vs `(int) -> int?`), implicit `any` binding warnings, narrowing diagnostics for nullable stores, and `TYP0002` possibly-null operand warnings for arithmetic, indexing, `**` and call targets. Unannotated function/method inference parity additionally covers implicit generic parameter substitution, forward calls, function-value calls, local-expression return inference, recursive literal-base return seeding, union return types / narrowing diagnostics, and call-site return re-evaluation for simple bodies. Parameter-constraint inference additionally covers `std.ops` / `std.traits` operator protocols, string-literal `+` unions, iterable constraints (including tuple pattern loops), protocol intersections, unique protocol-method names (`at`, `set_at`, `op_pow`, `op_neg`, etc.), and constrained function-value calls. Stage1 driver parity additionally covers declaration-level `include` parsing, declaration-only validation, include-once / cycle / nesting-depth checks, relative and absolute include paths, relative imports resolved from the included file directory, inherited package/module identity, source-independent image execution, and contextual `include` identifiers in value position (`include_contextual_identifier.ski`). FFI declaration parity additionally covers `extern "c" lib NAME from "path" { ... }` parsing (struct / pointer alias / array / callback types, functions, constants, `owns` / `consumes` / `retains` annotations), manifest lowering, parse-time header and annotation errors (`RNT0001`), and the bare binding name `TYP0002` warning (`extern_lib_binding.ski`).

Diagnostic order and span parity additionally covers lexer/parser diagnostics
emitted before typechecker diagnostics (`diagnostic_order.ski`,
`lexer_error_order.ski`), `LEX0001` messages and positions for unterminated
string/character/byte literals and block comments at end of input
(`lexer_error_block_comment.ski`), single-line declaration/method-validation
diagnostic spans for multiline functions, protos, generic structs/enums,
decorators, `impl` methods, and `extern_lib` bindings
(`multiline_*_diagnostic_spans.ski`), grouped-expression diagnostics pointing
at their inner expression, and `RNT0001` coding for method validation
diagnostics.

Known differences being tracked separately:

- Seed currently reports earlier diagnostics for undefined names, unknown
  fields/members, some operator mismatches, and too few arguments where the C++
  strict typechecker defers to runtime or stays silent. Variable redeclaration
  now follows C++ strict lint (`variable_redeclaration.ski`) and free-function
  duplicate parameters match `duplicate parameter ... in function ...`
  (`duplicate_parameter.ski`), while duplicate function/type/field/method/enum
  variant diagnostics are not yet matched.
- `GEN0001` unused-label warnings now match C++ (`label X is never used`), and
  parser semicolon diagnostics / multi-error recovery cover missing statement
  semicolons with C++-compatible line/column spans (`missing_semicolon_*`
  fixtures). Expression-level parsing now mirrors C++ expected-token common
  lists (`float, integer, identifier, built-in function, string, character,
  ...`; continuation operators; member-field and type-start lists), `EOL`
  versus EOF handling for top-level continuation, trailing comma acceptance
  for calls / lists / tuples, dict trailing-comma rejection, empty-index
  `RNT0001`, contextual `is` / `as` parsing, and line-granularity top-level
  statement recovery (`expr_error_*` fixtures). Exact expected-token lists for
  every less-common construct and some parser-side semantic diagnostics still
  lag the C++ parser.
- Imported module metadata now covers aliases, relative and nested package
  paths, exported structs / enums / protos / functions / globals, imported
  protocol conformance and default methods, cross-module generic constraints,
  and selective-import type aliases. Stage1 module/runtime parity now also
  covers directory `module.ski` manifests (name/root/nesting validation,
  export-package aliases, duplicate alias and missing-symbol checks, project
  `@module` imports, relative-import module-boundary enforcement), package
  re-exports (`export Name;` for types, functions and globals with preserved
  type identity), and native selective value-import lowering with runtime
  type/value binding, aliases, missing-name diagnostics and generic functions.
  Some ambiguous protocol-method names still lag the C++ checker.
- Full user macro definitions / expansions are now covered by the stage1
  frontend tests (fragments, constraints, template placeholders, paste /
  stringify, hygiene, `#join`, `#each`, postfix macros, recursive-macro
  diagnostics and cross-package `export macro` / `import {name!}` resolution,
  including cyclic macro imports), together with built-in standard macros
  (`std.log.log!` / `std.log.log_to!`, `std.result.capture!`, `std.error.try!`
  / `catch!`, `std.assert.that!` / `schema!`, `std.sync.lock!` / `lock_as!`,
  `fail!` / `recover!` / `pass!` / `wait!` canonical paths and shorthand),
  keyword expressions (`is` / `is not` runtime type tests including
  union / intersection / nullable types and macro type fragments, contextual
  `and` / `or` / `not`, `in` / `not in` membership), expression-keyed dict
  literals, and boolean `&&` / `||` result semantics. Generic function
  values (`id<int>`), nested generic struct literals (`Box<list<T>>`),
  intersection type annotations (`int & int`), `weak int? = null`, and
  package-qualified enum value access (`std.log.Output.Stdout`) are also
  covered, together with node-source-aware macro type resolution for
  package-qualified struct field access inside macro bodies
  (`p1_syntax_valid.ski`, `generic_function_value_constraint.ski`). Generic
  callable parity now also covers bare generic function values (`let g = id`),
  generic lambda implicit parameters preserving call-site return types and
  protocol constraints through `let` / `const` bindings, parameters, returns,
  assignments and unannotated struct-field overrides, nested list / pair / dict
  return-type preservation, and higher-order generic callbacks
  (`generic_callable_*` / `generic_lambda_*` fixtures). Generic constraint and
  container diagnostics also cover default type parameter trailing/constraint
  validation, `any` union/intersection and concrete `&` constraint rejection,
  ref-capable constraints and `ref T` declaration / type-argument validation,
  generic protocol conformance (including self-referential and multi-method
  type-parameter consistency), Hashable / Iterable / Callable and `std.ops`
  protocol constraints, exported signature annotation warnings, and dict key
  / list / set / deque / heap element and callback diagnostics
  (`generic_constraint_*`, `generic_protocol_*`, `generic_default_*`,
  `generic_explicit_ref_constraint.ski`, `generic_container_diagnostics.ski`,
  `strict_export_signature_warnings.ski`). Strict flow / nullable parities now
  cover null comparisons, truthiness guards, early-return continuation,
  guarded `&&` / `||` conditions, field-path narrowing and invalidation,
  branch assignment joins across `if` / `else` / `switch` / `match` / loops,
  terminating branches, ternary result joins, switch case/default and match
  arm subject narrowing, and union member field distribution
  (`nullable_flow_narrowing.ski`, `flow_assignment_joins.ski`,
  `flow_termination_narrowing.ski`, `flow_field_path_narrowing.ski`,
  `flow_switch_match_narrowing.ski`, `flow_ternary_join.ski`). Implicit `any`
  assignment boundaries now cover union / intersection / container / tuple /
  pair / generic struct / enum / nullable / capability / byte / ref / weak
  targets, forced list / tuple / dict / index elements, union element
  narrowing warnings, and the distinct variable-store vs call/return messages
  (`implicit_any_boundaries.ski`, `implicit_any_elements.ski`,
  `strict_union_narrowing_messages.ski`). Higher-order stdlib callback
  inference now covers list `map` / `filter` / `reduce` / `group_by` /
  `sort_by` / `unique` / `unique_by` / `top_k` / `chunk` / `window` /
  `binary_search`, dict `index_by`, iter `map` / `filter` / `drop` /
  `elements` / `collect`, flip-style and generic function-to-callback result
  propagation, container method aliases (`map`, `keys`, `has`, ...), and union
  / intersection index, field, method and optional-chain dispatch
  (`union_intersection_dispatch.ski`, `stdlib_callback_inference.ski`,
  `container_method_dispatch.ski`), including strict implicit container-`any`
  store diagnostics. Stage1 driver and parser parity now also covers
  cross-module type
  resolution (aliases, relative / nested package paths, exported types /
  functions / globals, imported protocol conformance and default methods),
  missing-semicolon diagnostics, expression-level expected-token diagnostics,
  trailing-comma and empty-index parity, multi-error statement recovery, and
  `GEN0001` unused-label warnings. Stage1 ref / weak lowering now also covers
  typed ref / weak slot and field storage, implicit value / ref wrapping and
  snapshot unwrapping, container literal and index-assignment element
  conversion, append / push element snapshots, generic struct literal
  type-argument inference, nested `ref.*` and place receiver `&self`
  write-back, weak read-only runtime errors, and slice syntax / read / assign /
  write-back lowering. Stage1 frontend runtime parity now also covers
  union/intersection dispatch and higher-order stdlib callback results, with
  matching diagnostic error cases.
