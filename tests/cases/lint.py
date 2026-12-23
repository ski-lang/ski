#!/usr/bin/env python3
"""CLI tests for `ski lint`."""

import json
import os
import subprocess
import tempfile

import harness
from harness import *  # noqa: F401,F403


def run_lint(source, *extra, env=None):
    with tempfile.NamedTemporaryFile(
        "w", suffix=".ski", encoding="utf-8", newline="\n", delete=False
    ) as handle:
        handle.write(source)
        path = handle.name
    try:
        proc = subprocess.run(
            [harness.BIN, "lint", *extra, path],
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=harness.DEFAULT_TIMEOUT,
            env=env,
        )
    finally:
        os.unlink(path)
    proc.stdout = proc.stdout.replace("\r\n", "\n")
    proc.stderr = proc.stderr.replace("\r\n", "\n")
    return proc


def run_cases():
    clean = run_lint(
        "import std;\nlet x: int = 1;\n"
        'std.console.write_line("SHOULD_NOT_PRINT");\n',
        "--typecheck=strict",
    )
    assert clean.returncode == 0, (
        f"lint clean: unexpected exit {clean.returncode}\n"
        f"stdout:\n{clean.stdout}\nstderr:\n{clean.stderr}"
    )
    assert clean.stdout == "", "lint must not print script stdout"
    assert clean.stderr == "", "lint clean should be silent"

    type_error = run_lint(
        'let xs: list[int] = [1, "a"];\n', "--typecheck=strict"
    )
    assert type_error.returncode == 1, (
        f"lint type error: expected exit 1, got {type_error.returncode}"
    )
    assert "type error" in type_error.stderr, type_error.stderr
    assert type_error.stdout == "", "lint text mode must not write stdout"

    nested_ref = run_lint(
        "func f[T any | ref any](x: ref T) { }\n", "--typecheck=strict"
    )
    assert nested_ref.returncode == 1, nested_ref.stderr
    assert "requires T to be a value type" in nested_ref.stderr, (
        nested_ref.stderr
    )

    json_result = run_lint(
        'let xs: list[int] = [1, "a"];\n',
        "--typecheck=strict",
        "--format=json",
    )
    assert json_result.returncode == 1, json_result.stderr
    assert json_result.stderr == "", "lint JSON mode must not write stderr"
    payload = json.loads(json_result.stdout)
    assert len(payload["diagnostics"]) == 1, payload
    item = payload["diagnostics"][0]
    assert item["severity"] == "error", item
    assert item["code"] == "TYP0001", item
    assert item["line"] == 1, item
    assert item["category"] == "type error", item

    warn_env = dict(os.environ, SKI_TYPECHECK="warn")
    warning_source = (
        "let raw: any = [1];\n"
        "let xs: list[int] = raw;\n"
    )
    warning = run_lint(warning_source, env=warn_env)
    assert warning.returncode == 0, warning.stderr
    assert "type warning" in warning.stderr, warning.stderr
    assert warning.stdout == "", "lint must not execute warned scripts"

    warning_json = run_lint(warning_source, "--format=json", env=warn_env)
    assert warning_json.returncode == 0, warning_json.stderr
    warning_payload = json.loads(warning_json.stdout)
    assert len(warning_payload["diagnostics"]) == 1, warning_payload
    assert warning_payload["diagnostics"][0]["severity"] == "warning"

    block_return_source = (
        "func f() {\n"
        "  let v = do { return 5; };\n"
        "  return v;\n"
        "}\n"
        "f();\n"
    )
    block_return = run_lint(block_return_source)
    assert block_return.returncode == 0, block_return.stderr
    assert "return inside a block expression" in block_return.stderr, block_return.stderr
    assert block_return.stdout == "", "lint must not execute warned scripts"

    block_return_json = run_lint(block_return_source, "--format=json")
    assert block_return_json.returncode == 0, block_return_json.stderr
    block_return_payload = json.loads(block_return_json.stdout)
    assert len(block_return_payload["diagnostics"]) == 1, block_return_payload
    block_return_item = block_return_payload["diagnostics"][0]
    assert block_return_item["severity"] == "warning", block_return_item
    assert block_return_item["category"] == "warning", block_return_item
    assert "return inside a block expression" in block_return_item["message"], (
        block_return_item
    )

    lambda_return_source = (
        "func f() {\n"
        "  let g = (x) -> { return x + 1; };\n"
        "  return g(1);\n"
        "}\n"
        "f();\n"
    )
    lambda_return = run_lint(lambda_return_source)
    assert lambda_return.returncode == 0, lambda_return.stderr
    assert "return inside a block expression" not in lambda_return.stderr, (
        lambda_return.stderr
    )

    syntax_error = run_lint("let = ;\n", "--typecheck=strict")
    assert syntax_error.returncode == 1, syntax_error.stderr
    assert "syntax error" in syntax_error.stderr, syntax_error.stderr

    multiple = run_lint(
        'let xs: list[int] = [1, "x"];\n'
        'let ys: list[int] = [1, "y"];\n',
        "--typecheck=strict",
    )
    assert multiple.returncode == 1, multiple.stderr
    assert multiple.stderr.count("type error") == 2, multiple.stderr

    if harness.NATIVE_MODULE:
        plugin_load = run_lint(
            "package p {\n"
            "  import std;\n"
            "  std.native.load(" + ski_string(harness.NATIVE_MODULE) +
            ");\n"
            "}\n"
        )
        assert plugin_load.returncode == 1, plugin_load.stderr
        assert "check-only mode" in plugin_load.stderr, plugin_load.stderr

    ffi_open = run_lint(
        "package p {\n"
        "  import std;\n"
        '  std.ffi.open("/definitely/not/a/library.so");\n'
        "}\n"
    )
    assert ffi_open.returncode == 1, ffi_open.stderr
    assert "check-only mode" in ffi_open.stderr, ffi_open.stderr

    # External imports are resolved against ski.mod without downloading or
    # evaluating the module.
    with tempfile.TemporaryDirectory() as project:
        main = os.path.join(project, "main.ski")
        with open(main, "w", encoding="utf-8", newline="\n") as handle:
            handle.write('import "example.test/util/json";\n')
        with open(os.path.join(project, "ski.mod"), "w",
                  encoding="utf-8", newline="\n") as handle:
            handle.write("module example.test/lint\n")
        env = os.environ.copy()
        env["SKIMODCACHE"] = os.path.join(project, "empty-cache")
        missing = subprocess.run(
            [harness.BIN, "lint", main],
            cwd=project,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=harness.DEFAULT_TIMEOUT,
        )
        assert missing.returncode == 1, missing.stderr
        assert "external module not required" in missing.stderr, missing.stderr

        with open(os.path.join(project, "ski.mod"), "w",
                  encoding="utf-8", newline="\n") as handle:
            handle.write(
                "module example.test/lint\n"
                "require example.test/util v1.0.0\n"
            )
        resolved = subprocess.run(
            [harness.BIN, "lint", main],
            cwd=project,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=harness.DEFAULT_TIMEOUT,
        )
        assert resolved.returncode == 0, resolved.stderr

    macro_locations = run_lint(
        "macro bad(T: type) { let x: #T = 1; return x; }\n"
        "func test(): int { return bad!(1 + 2); }\n",
        "--typecheck=strict",
        "--format=json",
    )
    assert macro_locations.returncode == 1, macro_locations.stderr
    payload = json.loads(macro_locations.stdout)
    error = next(
        item for item in payload["diagnostics"]
        if item["message"] == "type fragment expects a type name"
    )
    assert error["line"] == 2, error
    assert len(error["related"]) == 1, error
    assert error["related"][0]["line"] == 1, error
    assert "macro bad defined here" in error["related"][0]["message"], error

    definition_location = run_lint(
        "macro bad(T: type) { let x = #T; return 1; }\n",
        "--typecheck=strict",
        "--format=json",
    )
    assert definition_location.returncode == 1, definition_location.stderr
    payload = json.loads(definition_location.stdout)
    error = next(
        item for item in payload["diagnostics"]
        if "type fragment cannot be used as a value" in item["message"]
    )
    assert error["line"] == 1, error
    assert error["related"] == [], error

    unused = run_lint(
        "macro wrap(T: type) { return 1; }\n",
        "--typecheck=strict",
        "--format=json",
    )
    assert unused.returncode == 0, unused.stderr
    payload = json.loads(unused.stdout)
    warnings = [
        item for item in payload["diagnostics"]
        if "unused macro fragment" in item["message"]
    ]
    assert len(warnings) == 1, payload
    assert "T" in warnings[0]["message"], warnings[0]
    assert warnings[0]["line"] == 1, warnings[0]
    assert warnings[0]["severity"] == "warning", warnings[0]

    mixed_usage = run_lint(
        "macro wrap(T: type, v: expr) { let x: #T = 1; return x; }\n",
        "--typecheck=strict",
        "--format=json",
    )
    assert mixed_usage.returncode == 0, mixed_usage.stderr
    payload = json.loads(mixed_usage.stdout)
    warnings = [
        item for item in payload["diagnostics"]
        if "unused macro fragment" in item["message"]
    ]
    assert len(warnings) == 1, payload
    assert "v" in warnings[0]["message"], warnings[0]

    illegal_positions = [
        (
            "macro bad(T: type) { let x = #T; return 1; }\n",
            "type fragment cannot be used as a value or name",
        ),
        (
            "macro bad(T: expr) { let x: #T = 1; return x; }\n",
            "macro fragment cannot be used here",
        ),
        (
            "struct Box[T any] { value: T; }\n"
            "macro bad(P: expr) { let x: Box[#P] = 1; return 1; }\n",
            "macro fragment cannot be used here",
        ),
    ]
    for source, expected in illegal_positions:
        result = run_lint(source, "--typecheck=strict", "--format=json")
        assert result.returncode == 1, result.stderr
        payload = json.loads(result.stdout)
        assert any(
            expected in item["message"] for item in payload["diagnostics"]
        ), payload

    type_generic_usage = run_lint(
        "struct Box[T any] { value: T; }\n"
        "macro make(P: type, v: expr) {\n"
        "  let x: Box[#P] = Box[#P] { value: #v };\n"
        "  return x.value;\n"
        "}\n",
        "--typecheck=strict",
        "--format=json",
    )
    assert type_generic_usage.returncode == 0, type_generic_usage.stderr
    payload = json.loads(type_generic_usage.stdout)
    assert not any(
        "unused macro fragment" in item["message"]
        for item in payload["diagnostics"]
    ), payload

    forward_reference = run_lint(
        "func takes_string(v: string) {}\n"
        "func caller() { takes_string(callee()); }\n"
        "func callee(): int { return 1; }\n",
        "--typecheck=strict",
    )
    assert forward_reference.returncode == 1, forward_reference.stderr
    assert "expected string, got int" in forward_reference.stderr, (
        forward_reference.stderr
    )

    mutual_recursion = run_lint(
        "func takes_string(v: string) {}\n"
        "func a(n: int): int { return n > 0 ? b(n - 1) : 0; }\n"
        "func b(n: int): int { return n > 0 ? a(n - 1) : 1; }\n"
        "func caller() { takes_string(a(1)); }\n",
        "--typecheck=strict",
    )
    assert mutual_recursion.returncode == 1, mutual_recursion.stderr
    assert "expected string, got int" in mutual_recursion.stderr, (
        mutual_recursion.stderr
    )

    inline_operator = run_lint(
        "struct V {\n"
        "  v: int;\n"
        "  func op_pow(self, e: int): int { return 1; }\n"
        "}\n"
        "func f(v: V) { let y = v ** 2; }\n",
        "--typecheck=strict",
    )
    assert inline_operator.returncode == 0, inline_operator.stderr

    forward_let = run_lint(
        "func takes_string(v: string) {}\n"
        "func caller() { takes_string(g); }\n"
        "let g: int = 1;\n",
        "--typecheck=strict",
    )
    assert forward_let.returncode == 1, forward_let.stderr
    assert "expected string, got int" in forward_let.stderr, (
        forward_let.stderr
    )

    forward_unannotated_let = run_lint(
        "func takes_string(v: string) {}\n"
        "func caller() { takes_string(g); }\n"
        "let g = 1;\n",
        "--typecheck=strict",
    )
    assert forward_unannotated_let.returncode == 1, (
        forward_unannotated_let.stderr
    )
    assert "expected string, got int" in forward_unannotated_let.stderr, (
        forward_unannotated_let.stderr
    )

    forward_unannotated_chain = run_lint(
        "func takes_string(v: string) {}\n"
        "func caller() { takes_string(y); }\n"
        "let y = x + 1;\n"
        "let x = 1;\n",
        "--typecheck=strict",
    )
    assert forward_unannotated_chain.returncode == 1, (
        forward_unannotated_chain.stderr
    )
    assert "expected string, got int" in forward_unannotated_chain.stderr, (
        forward_unannotated_chain.stderr
    )

    forward_implicit_generic = run_lint(
        "import std.ops;\n"
        "func takes_string(v: string) {}\n"
        "func caller() { takes_string(first([1])); }\n"
        "func first(xs) { return xs[0]; }\n",
        "--typecheck=strict",
    )
    assert forward_implicit_generic.returncode == 1, (
        forward_implicit_generic.stderr
    )
    assert "expected string, got int" in forward_implicit_generic.stderr, (
        forward_implicit_generic.stderr
    )

    forward_unannotated_function = run_lint(
        "func takes_string(v: string) {}\n"
        "func caller() { takes_string(callee()); }\n"
        "func callee() { return 1; }\n",
        "--typecheck=strict",
    )
    assert forward_unannotated_function.returncode == 1, (
        forward_unannotated_function.stderr
    )
    assert "expected string, got int" in forward_unannotated_function.stderr, (
        forward_unannotated_function.stderr
    )

    mutual_unannotated_functions = run_lint(
        "func takes_bool(v: bool) {}\n"
        "func a(n: int) {\n"
        "  if n <= 0 { return 1; }\n"
        "  return b(n - 1);\n"
        "}\n"
        "func b(n: int) {\n"
        "  if n <= 0 { return \"s\"; }\n"
        "  return a(n - 1);\n"
        "}\n"
        "func caller() { takes_bool(a(1)); }\n",
        "--typecheck=strict",
    )
    assert mutual_unannotated_functions.returncode == 1, (
        mutual_unannotated_functions.stderr
    )
    assert "expected bool, got union[int, string]" in (
        mutual_unannotated_functions.stderr
    ), mutual_unannotated_functions.stderr

    self_recursive_unannotated_function = run_lint(
        "func takes_bool(v: bool) {}\n"
        "func fact(n: int) {\n"
        "  if n <= 1 { return 1; }\n"
        "  return n * fact(n - 1);\n"
        "}\n"
        "func caller() { takes_bool(fact(4)); }\n",
        "--typecheck=strict",
    )
    assert self_recursive_unannotated_function.returncode == 1, (
        self_recursive_unannotated_function.stderr
    )
    assert "expected bool, got int" in (
        self_recursive_unannotated_function.stderr
    ), self_recursive_unannotated_function.stderr

    forward_unannotated_generator = run_lint(
        "func takes_string(v: string) {}\n"
        "func caller() { takes_string(gen()); }\n"
        "func gen() { yield 1; }\n",
        "--typecheck=strict",
    )
    assert forward_unannotated_generator.returncode == 1, (
        forward_unannotated_generator.stderr
    )
    assert "expected string, got generator[int]" in (
        forward_unannotated_generator.stderr
    ), forward_unannotated_generator.stderr

    forward_generator_collect = run_lint(
        "import std;\n"
        "func caller() {\n"
        "  let xs: list[string] = std.iter.collect(gen());\n"
        "}\n"
        "func gen() { yield 1; }\n",
        "--typecheck=strict",
    )
    assert forward_generator_collect.returncode == 1, (
        forward_generator_collect.stderr
    )
    assert "expected list[string], got list[int]" in (
        forward_generator_collect.stderr
    ), forward_generator_collect.stderr

    forward_generator_send = run_lint(
        "import std;\n"
        "func takes_generator(g: generator[int, int]) {}\n"
        "func caller() { takes_generator(gen()); }\n"
        "func gen() {\n"
        "  let x: string = yield 1;\n"
        "  takes_string(x);\n"
        "  yield 2;\n"
        "}\n"
        "func takes_string(v: string) {}\n",
        "--typecheck=strict",
    )
    assert forward_generator_send.returncode == 1, (
        forward_generator_send.stderr
    )
    assert "expected generator[int, int], got generator[int, string]" in (
        forward_generator_send.stderr
    ), forward_generator_send.stderr

    forward_generator_send_valid = run_lint(
        "import std;\n"
        "func takes_generator(g: generator[int, string]) {}\n"
        "func caller() { takes_generator(gen()); }\n"
        "func gen() {\n"
        "  let x: string = yield 1;\n"
        "  takes_string(x);\n"
        "  yield 2;\n"
        "}\n"
        "func takes_string(v: string) {}\n",
        "--typecheck=strict",
    )
    assert forward_generator_send_valid.returncode == 0, (
        forward_generator_send_valid.stderr
    )

    self_recursive_generator_summary = run_lint(
        "import std;\n"
        "func caller() {\n"
        "  let xs: list[string] = std.iter.collect(countdown(2));\n"
        "}\n"
        "func countdown(n: int) {\n"
        "  yield n;\n"
        "  if n > 0 {\n"
        "    for x in countdown(n - 1) { yield x; }\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert self_recursive_generator_summary.returncode == 1, (
        self_recursive_generator_summary.stderr
    )
    assert "expected list[string], got list[int]" in (
        self_recursive_generator_summary.stderr
    ), self_recursive_generator_summary.stderr

    forward_generic_generator = run_lint(
        "func takes(g: generator[string]) {}\n"
        "func caller() { takes(gen(\"hi\")); }\n"
        "func gen[T any](x: T) {\n"
        "  yield x;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_generic_generator.returncode == 0, (
        forward_generic_generator.stderr
    )

    forward_generic_generator_wrong = run_lint(
        "func takes(g: generator[string]) {}\n"
        "func caller() { takes(gen(1)); }\n"
        "func gen[T any](x: T) {\n"
        "  yield x;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_generic_generator_wrong.returncode == 1, (
        forward_generic_generator_wrong.stderr
    )
    assert "expected generator[string], got generator[int]" in (
        forward_generic_generator_wrong.stderr
    ), forward_generic_generator_wrong.stderr

    forward_generic_generator_send = run_lint(
        "func takes(g: generator[int, string]) {}\n"
        "func caller() { takes(gen(1)); }\n"
        "func gen[T any](x: T) {\n"
        "  let s: string = yield x;\n"
        "  yield x;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_generic_generator_send.returncode == 0, (
        forward_generic_generator_send.stderr
    )

    forward_generator_method_collect = run_lint(
        "import std;\n"
        "func caller() {\n"
        "  let xs: list[string] = std.iter.collect(P { n: 5 }.nums());\n"
        "}\n"
        "struct P { n: int; }\n"
        "impl P {\n"
        "  func nums(self) {\n"
        "    yield self.n;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_generator_method_collect.returncode == 1, (
        forward_generator_method_collect.stderr
    )
    assert "expected list[string], got list[int]" in (
        forward_generator_method_collect.stderr
    ), forward_generator_method_collect.stderr

    forward_generator_method_send = run_lint(
        "func takes(g: generator[int, string]) {}\n"
        "func caller() { takes(P { n: 5 }.nums()); }\n"
        "struct P { n: int; }\n"
        "impl P {\n"
        "  func nums(self) {\n"
        "    let s: string = yield self.n;\n"
        "    yield self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_generator_method_send.returncode == 0, (
        forward_generator_method_send.stderr
    )

    forward_decorated_generator_method = run_lint(
        "func echo(fn) { return fn; }\n"
        "func takes(g: generator[int, string]) {}\n"
        "func caller() { takes(P { n: 5 }.nums()); }\n"
        "struct P { n: int; }\n"
        "impl P {\n"
        "  @echo\n"
        "  func nums(self) {\n"
        "    let x: string = yield self.n;\n"
        "    yield self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_decorated_generator_method.returncode == 0, (
        forward_decorated_generator_method.stderr
    )

    forward_decorated_generator_method_wrong = run_lint(
        "func echo(fn) { return fn; }\n"
        "func takes(g: generator[int, int]) {}\n"
        "func caller() { takes(P { n: 5 }.nums()); }\n"
        "struct P { n: int; }\n"
        "impl P {\n"
        "  @echo\n"
        "  func nums(self) {\n"
        "    let x: string = yield self.n;\n"
        "    yield self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_decorated_generator_method_wrong.returncode == 1, (
        forward_decorated_generator_method_wrong.stderr
    )
    assert "expected generator[int, int], got generator[int, string]" in (
        forward_decorated_generator_method_wrong.stderr
    ), forward_decorated_generator_method_wrong.stderr

    forward_decorated_generator_function = run_lint(
        "func echo(fn) { return fn; }\n"
        "func takes(g: generator[int, string]) {}\n"
        "func caller() { takes(gen()); }\n"
        "@echo\n"
        "func gen() {\n"
        "  let x: string = yield 1;\n"
        "  yield 2;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_decorated_generator_function.returncode == 0, (
        forward_decorated_generator_function.stderr
    )

    forward_decorated_generator_function_wrong = run_lint(
        "func echo(fn) { return fn; }\n"
        "func takes(g: generator[int, int]) {}\n"
        "func caller() { takes(gen()); }\n"
        "@echo\n"
        "func gen() {\n"
        "  let x: string = yield 1;\n"
        "  yield 2;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert forward_decorated_generator_function_wrong.returncode == 1, (
        forward_decorated_generator_function_wrong.stderr
    )
    assert "expected generator[int, int], got generator[int, string]" in (
        forward_decorated_generator_function_wrong.stderr
    ), forward_decorated_generator_function_wrong.stderr

    inline_decorated_generator_method = run_lint(
        "func echo(fn) { return fn; }\n"
        "func takes(g: generator[int, string]) {}\n"
        "func caller() { takes(P { n: 5 }.nums()); }\n"
        "struct P {\n"
        "  n: int;\n"
        "  @echo\n"
        "  func nums(self) {\n"
        "    let x: string = yield self.n;\n"
        "    yield self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert inline_decorated_generator_method.returncode == 0, (
        inline_decorated_generator_method.stderr
    )

    inline_decorated_generator_method_wrong = run_lint(
        "func echo(fn) { return fn; }\n"
        "func takes(g: generator[int, int]) {}\n"
        "func caller() { takes(P { n: 5 }.nums()); }\n"
        "struct P {\n"
        "  n: int;\n"
        "  @echo\n"
        "  func nums(self) {\n"
        "    let x: string = yield self.n;\n"
        "    yield self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert inline_decorated_generator_method_wrong.returncode == 1, (
        inline_decorated_generator_method_wrong.stderr
    )
    assert "expected generator[int, int], got generator[int, string]" in (
        inline_decorated_generator_method_wrong.stderr
    ), inline_decorated_generator_method_wrong.stderr

    suspend_inout_direct = run_lint(
        "import std;\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func bad(&self) {\n"
        "    self.n = self.n + 1;\n"
        "    std.task.sleep(1).wait();\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_direct.returncode == 0, (
        suspend_inout_direct.stderr
    )
    assert "type warning: &self method 'bad' may suspend" in (
        suspend_inout_direct.stderr
    ), suspend_inout_direct.stderr

    suspend_inout_transitive = run_lint(
        "import std;\n"
        "func pause() {\n"
        "  std.task.sleep(1).wait();\n"
        "}\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func bad(&self) {\n"
        "    pause();\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "  func ok(&self) {\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_transitive.returncode == 0, (
        suspend_inout_transitive.stderr
    )
    assert "&self method 'bad' may suspend" in (
        suspend_inout_transitive.stderr
    ), suspend_inout_transitive.stderr
    assert "&self method 'ok' may suspend" not in (
        suspend_inout_transitive.stderr
    ), suspend_inout_transitive.stderr

    suspend_inout_safe = run_lint(
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func ok(&self) {\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_safe.returncode == 0, suspend_inout_safe.stderr
    assert "may suspend" not in suspend_inout_safe.stderr, (
        suspend_inout_safe.stderr
    )

    suspend_ref_across = run_lint(
        "import std;\n"
        "func bad(r: ref int) {\n"
        "  let old = r.*;\n"
        "  std.task.sleep(1).wait();\n"
        "  r.* = old + 1;\n"
        "}\n"
        "func ok(r: ref int) {\n"
        "  let old = r.*;\n"
        "  r.* = old + 1;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_across.returncode == 0, suspend_ref_across.stderr
    assert "type warning: ref variable 'r' is used across a suspension " in (
        suspend_ref_across.stderr
    ), suspend_ref_across.stderr
    assert suspend_ref_across.stderr.count("ref variable 'r'") == 1, (
        suspend_ref_across.stderr
    )

    suspend_ref_local = run_lint(
        "import std;\n"
        "func bad() {\n"
        "  let x = 1;\n"
        "  let r = ref(x);\n"
        "  let old = r.*;\n"
        "  std.task.sleep(1).wait();\n"
        "  r.* = old + 1;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_local.returncode == 0, suspend_ref_local.stderr
    assert "ref variable 'r' is used across a suspension point" in (
        suspend_ref_local.stderr
    ), suspend_ref_local.stderr

    suspend_ref_helper = run_lint(
        "import std;\n"
        "func pause(r: ref int) {\n"
        "  let old = r.*;\n"
        "  std.task.sleep(1).wait();\n"
        "  r.* = old + 1;\n"
        "}\n"
        "func caller(r: ref int) {\n"
        "  let old = r.*;\n"
        "  pause(r);\n"
        "  r.* = old + 1;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_helper.returncode == 0, suspend_ref_helper.stderr
    assert "ref variable 'r' is used across a suspension point" in (
        suspend_ref_helper.stderr
    ), suspend_ref_helper.stderr

    suspend_mutex = run_lint(
        "import std;\n"
        "func hold() {\n"
        "  let m = std.thread.mutex(0);\n"
        "  let guard = m.acquire();\n"
        "  std.task.sleep(1).wait();\n"
        "  guard.release();\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_mutex.returncode != 0, suspend_mutex.stderr
    assert "mutex is held across a suspension point" in suspend_mutex.stderr, (
        suspend_mutex.stderr
    )

    suspend_mutex_released = run_lint(
        "import std;\n"
        "func hold() {\n"
        "  let m = std.thread.mutex(0);\n"
        "  let guard = m.acquire();\n"
        "  guard.release();\n"
        "  std.task.sleep(1).wait();\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_mutex_released.returncode == 0, suspend_mutex_released.stderr
    assert "mutex is held across a suspension point" not in (
        suspend_mutex_released.stderr
    ), suspend_mutex_released.stderr

    suspend_mutex_generator = run_lint(
        "import std;\n"
        "func hold() {\n"
        "  let m = std.thread.mutex(0);\n"
        "  let guard = m.acquire();\n"
        "  yield 1;\n"
        "  guard.release();\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_mutex_generator.returncode == 0, suspend_mutex_generator.stderr
    assert "mutex is held across a suspension point" not in (
        suspend_mutex_generator.stderr
    ), suspend_mutex_generator.stderr

    suspend_inout_decorated = run_lint(
        "import std;\n"
        "func echo(fn) { return fn; }\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  @echo\n"
        "  func bad(&self) {\n"
        "    std.task.sleep(1).wait();\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_decorated.returncode == 0, (
        suspend_inout_decorated.stderr
    )
    assert "type warning: &self method 'bad' may suspend" in (
        suspend_inout_decorated.stderr
    ), suspend_inout_decorated.stderr

    suspend_ref_field = run_lint(
        "import std;\n"
        "struct Holder { r: ref int; }\n"
        "func bad(h: Holder) {\n"
        "  let old = h.r.*;\n"
        "  std.task.sleep(1).wait();\n"
        "  h.r.* = old + 1;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_field.returncode == 0, suspend_ref_field.stderr
    assert "type warning: ref field 'r' is used across a suspension point" in (
        suspend_ref_field.stderr
    ), suspend_ref_field.stderr

    suspend_ref_alias = run_lint(
        "import std;\n"
        "func bad(r: ref int) {\n"
        "  let q = r;\n"
        "  let old = q.*;\n"
        "  std.task.sleep(1).wait();\n"
        "  q.* = old + 1;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_alias.returncode == 0, suspend_ref_alias.stderr
    assert "type warning: ref variable 'r' is used across a suspension point" in (
        suspend_ref_alias.stderr
    ), suspend_ref_alias.stderr

    suspend_ref_field_alias = run_lint(
        "import std;\n"
        "struct Holder { r: ref int; }\n"
        "func bad(h: Holder) {\n"
        "  let q = h.r;\n"
        "  let old = q.*;\n"
        "  std.task.sleep(1).wait();\n"
        "  q.* = old + 1;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_field_alias.returncode == 0, (
        suspend_ref_field_alias.stderr
    )
    assert "type warning: ref field 'r' is used across a suspension point" in (
        suspend_ref_field_alias.stderr
    ), suspend_ref_field_alias.stderr

    suspend_inout_readonly = run_lint(
        "import std;\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func poll(&self) {\n"
        "    std.task.sleep(1).wait();\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_readonly.returncode == 0, (
        suspend_inout_readonly.stderr
    )
    assert "may suspend" not in suspend_inout_readonly.stderr, (
        suspend_inout_readonly.stderr
    )

    suspend_inout_self_call = run_lint(
        "import std;\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func bump(&self) { self.n = self.n + 1; }\n"
        "  func bad(&self) {\n"
        "    std.task.sleep(1).wait();\n"
        "    self.bump();\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_self_call.returncode == 0, (
        suspend_inout_self_call.stderr
    )
    assert "&self method 'bad' may suspend" in (
        suspend_inout_self_call.stderr
    ), suspend_inout_self_call.stderr
    assert "&self method 'bump' may suspend" not in (
        suspend_inout_self_call.stderr
    ), suspend_inout_self_call.stderr

    suspend_ref_read_only = run_lint(
        "import std;\n"
        "func read_only(r: ref int): int {\n"
        "  let q = r;\n"
        "  let old = q.*;\n"
        "  std.task.sleep(1).wait();\n"
        "  return old;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_read_only.returncode == 0, suspend_ref_read_only.stderr
    assert "used across a suspension point" not in (
        suspend_ref_read_only.stderr
    ), suspend_ref_read_only.stderr

    suspend_custom_wait_method = run_lint(
        "import std;\n"
        "struct UserWait { x: int = 0; }\n"
        "impl UserWait {\n"
        "  func wait(self) { let y = self.x + 1; }\n"
        "}\n"
        "func run_wait() {\n"
        "  let w = UserWait {};\n"
        "  w.wait();\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_custom_wait_method.returncode == 0, (
        suspend_custom_wait_method.stderr
    )
    assert "may suspend" not in suspend_custom_wait_method.stderr, (
        suspend_custom_wait_method.stderr
    )

    suspend_inout_local_lambda = run_lint(
        "import std;\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func bad(&self) {\n"
        "    let step = func() { std.task.sleep(1).wait(); };\n"
        "    step();\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_local_lambda.returncode == 0, (
        suspend_inout_local_lambda.stderr
    )
    assert "&self method 'bad' may suspend" in (
        suspend_inout_local_lambda.stderr
    ), suspend_inout_local_lambda.stderr

    suspend_inout_direct_lambda = run_lint(
        "import std;\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func bad(&self) {\n"
        "    (func() { std.task.sleep(1).wait(); })();\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_direct_lambda.returncode == 0, (
        suspend_inout_direct_lambda.stderr
    )
    assert "&self method 'bad' may suspend" in (
        suspend_inout_direct_lambda.stderr
    ), suspend_inout_direct_lambda.stderr

    suspend_inout_callback = run_lint(
        "import std;\n"
        "func run_cb(cb) { cb(); }\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func bad(&self) {\n"
        "    run_cb(func() { std.task.sleep(1).wait(); });\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_inout_callback.returncode == 0, (
        suspend_inout_callback.stderr
    )
    assert "&self method 'bad' may suspend" in (
        suspend_inout_callback.stderr
    ), suspend_inout_callback.stderr

    suspend_ref_branch_no_false_positive = run_lint(
        "import std;\n"
        "func branch(r: ref int, flag: bool) {\n"
        "  if flag {\n"
        "    let old = r.*;\n"
        "  } else {\n"
        "    std.task.sleep(1).wait();\n"
        "    r.* = 1;\n"
        "  }\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_branch_no_false_positive.returncode == 0, (
        suspend_ref_branch_no_false_positive.stderr
    )
    assert "used across a suspension point" not in (
        suspend_ref_branch_no_false_positive.stderr
    ), suspend_ref_branch_no_false_positive.stderr

    suspend_ref_branch_true = run_lint(
        "import std;\n"
        "func branch_bad(r: ref int, flag: bool) {\n"
        "  if flag {\n"
        "    let old = r.*;\n"
        "  } else {\n"
        "    let old = r.*;\n"
        "  }\n"
        "  std.task.sleep(1).wait();\n"
        "  r.* = 1;\n"
        "}\n",
        "--typecheck=strict",
    )
    assert suspend_ref_branch_true.returncode == 0, (
        suspend_ref_branch_true.stderr
    )
    assert "ref variable 'r' is used across a suspension point" in (
        suspend_ref_branch_true.stderr
    ), suspend_ref_branch_true.stderr

    suspend_setting_source = (
        "import std;\n"
        "struct C { n: int = 0; }\n"
        "impl C {\n"
        "  func bad(&self) {\n"
        "    std.task.sleep(1).wait();\n"
        "    self.n = self.n + 1;\n"
        "  }\n"
        "}\n"
    )
    suspend_disabled = run_lint(
        suspend_setting_source,
        "--typecheck=strict",
        env=dict(os.environ, SKI_SUSPEND_LINT="0"),
    )
    assert suspend_disabled.returncode == 0, suspend_disabled.stderr
    assert "may suspend" not in suspend_disabled.stderr, (
        suspend_disabled.stderr
    )
    suspend_escalated = run_lint(
        suspend_setting_source,
        "--typecheck=strict",
        env=dict(os.environ, SKI_SUSPEND_LINT="error"),
    )
    assert suspend_escalated.returncode == 1, suspend_escalated.stderr
    assert "type error: &self method 'bad' may suspend" in (
        suspend_escalated.stderr
    ), suspend_escalated.stderr
