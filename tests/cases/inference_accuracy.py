#!/usr/bin/env python3
"""Fixed accuracy baseline for parameter constraints and return inference."""

import os
import pathlib
import subprocess
import sys
import tempfile

import harness
from cases.lsp import LspSession


RETURN_CASES = [
    (
        "return-arithmetic",
        "func f(a: int, b: int) {\n"
        "  return a + b * 2;\n"
        "}\n"
        "let result = f(1, 2);\n",
        "int",
    ),
    (
        "return-branch-union",
        "func f(flag: bool) {\n"
        "  if (flag) { return 1; }\n"
        '  return "x";\n'
        "}\n"
        "let result = f(true);\n",
        "union<int, string>",
    ),
    (
        "return-ternary-union",
        "func f(flag: bool) {\n"
        '  return flag ? 1 : "x";\n'
        "}\n"
        "let result = f(true);\n",
        "union<int, string>",
    ),
    (
        "return-recursive",
        "func fact(n: int) {\n"
        "  if (n <= 1) { return 1; }\n"
        "  return n * fact(n - 1);\n"
        "}\n"
        "let result = fact(4);\n",
        "int",
    ),
    (
        "return-mutual",
        "func a(n: int) {\n"
        "  if (n <= 0) { return 1; }\n"
        "  return b(n - 1);\n"
        "}\n"
        "func b(n: int) {\n"
        '  if (n <= 0) { return "s"; }\n'
        "  return a(n - 1);\n"
        "}\n"
        "let result = a(1);\n",
        "union<int, string>",
    ),
    (
        "return-forward-call",
        "func caller() { return callee(1); }\n"
        "func callee(x: int) { return x + 1; }\n"
        "let result = caller();\n",
        "int",
    ),
    (
        "return-list-literal",
        "func f() { return [1, 2, 3]; }\n"
        "let result = f();\n",
        "list<int>",
    ),
    (
        "return-pair",
        'func f(a: int, b: string) { return (a, b); }\n'
        'let result = f(1, "s");\n',
        "pair<int, string>",
    ),
    (
        "return-dict-literal",
        'func f() { return {"a": 1, "b": 2}; }\n'
        "let result = f();\n",
        "dict<string, int>",
    ),
    (
        "return-context-empty-list",
        "func f(): list<int> { return []; }\n"
        "let result = f();\n",
        "list<int>",
    ),
    (
        "return-generic-wrapper",
        "func wrap<T any>(x: T) { return [x]; }\n"
        "let result = wrap(1);\n",
        "list<int>",
    ),
    (
        "return-generator-send",
        "func gen() {\n"
        "  let x: string = yield 1;\n"
        "  yield 2;\n"
        "}\n"
        "let result = gen();\n",
        "generator<int, string>",
    ),
    (
        "return-decorated-generator",
        "func echo(fn) { return fn; }\n"
        "@echo\n"
        "func gen() {\n"
        "  let x: string = yield 1;\n"
        "  yield 2;\n"
        "}\n"
        "let result = gen();\n",
        "generator<int, string>",
    ),
    (
        "return-implicit-generic-operator",
        "import std.ops;\n"
        "func inc(x) { return x + 1; }\n"
        "let result = inc(2);\n",
        "int",
    ),
    (
        "return-identity-int",
        "func id(x) { return x; }\n"
        "let result = id(1);\n",
        "int",
    ),
    (
        "return-identity-string",
        'func id(x) { return x; }\n'
        'let result = id("hi");\n',
        "string",
    ),
    (
        "return-lambda-multibranch-map",
        "import std;\n"
        "func scale(xs: list<int>) {\n"
        "  return std.list.map(xs, func(x) {\n"
        "    if (x > 0) { return x * 2; }\n"
        "    return -x;\n"
        "  });\n"
        "}\n"
        "let result = scale([1, -2]);\n",
        "list<int>",
    ),
    (
        "return-custom-iterable-inferred-iter",
        "import std;\n"
        "struct PairBox {\n"
        "  items: list<int>;\n"
        "  func iter(self) {\n"
        "    return std.list.iter(self.items);\n"
        "  }\n"
        "}\n"
        "func first(b: PairBox) {\n"
        "  for x in b { return x; }\n"
        "  return 0;\n"
        "}\n"
        "let result = first(PairBox { items: [1, 2] });\n",
        "int",
    ),
    (
        "return-stdlib-time-call",
        "import std;\n"
        "let result = std.time.monotonic_ms() + 1;\n",
        "int",
    ),
    (
        "return-stdlib-json-stringify",
        "import std;\n"
        'let result = std.json.stringify({"a": 1});\n',
        "string",
    ),
    (
        "return-stdlib-regex-match",
        "import std;\n"
        'let result = std.regex.match("a+", "aaa");\n',
        "bool",
    ),
    (
        "return-stdlib-random-int",
        "import std;\n"
        "let result = std.random.int(0, 10);\n",
        "int",
    ),
    (
        "return-open-any-fallback",
        "func f(v: any) { return v; }\n"
        "let result = f(1);\n",
        "any",
    ),
    (
        "return-one-seed-mutual-fallback",
        "func a(n: int) {\n"
        "  if (n <= 0) { return 0; }\n"
        "  return b(n - 1);\n"
        "}\n"
        "func b(n: int) { return a(n - 1) + 1; }\n"
        "let result = a(2);\n",
        "any",
    ),
]


PARAM_CASES = [
    (
        "param-add-reject",
        "import std.ops;\n"
        "func inc(x) { return x + 1; }\n"
        'inc("s");\n',
        1,
        "expected Add<int, any>, got string",
    ),
    (
        "param-indexable-reject",
        "import std.ops;\n"
        "func first(xs) { return xs[0]; }\n"
        "first(1);\n",
        1,
        "expected Indexable<any, any>, got int",
    ),
    (
        "param-iterable-reject",
        "import std;\n"
        "func f(x) { for v in x { return v; } return null; }\n"
        "f(1);\n",
        1,
        "expected Iterable<any>, got int",
    ),
    (
        "param-return-instantiation",
        "import std.ops;\n"
        "func inc(x) { return x + 1; }\n"
        "let value: string = inc(2);\n",
        1,
        "expected string, got int",
    ),
    (
        "param-multiple-protocols",
        "import std.ops;\n"
        "func use(x) { let a = x + x; let b = x[0]; return b; }\n"
        "use(1);\n",
        1,
        "expected Indexable<any, any> & Add<any, any>, got int",
    ),
    (
        "param-identity-accept",
        "func id(x) { return x; }\n"
        "let a: int = id(1);\n"
        'let b: string = id("s");\n',
        0,
        None,
    ),
    (
        "param-valid-operator-accept",
        "import std.ops;\n"
        "func f(x) { let a = x + 1; let b = x + 2.5; return a; }\n"
        "f(1);\n",
        0,
        None,
    ),
    (
        "param-user-overload-accept",
        "import std.ops;\n"
        "struct S { func op_add(self, rhs: any): S { return self; } }\n"
        "func f(x) { let a = x + 1; let b = x + [1]; return a; }\n"
        "let s: S = f(S {});\n",
        0,
        None,
    ),
]


def run_lint(source):
    with tempfile.NamedTemporaryFile(
        "w", suffix=".ski", encoding="utf-8", newline="\n", delete=False
    ) as handle:
        handle.write(source)
        path = handle.name
    try:
        return subprocess.run(
            [harness.BIN, "lint", "--typecheck=strict", path],
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=harness.DEFAULT_TIMEOUT,
        )
    finally:
        os.unlink(path)


def run_return_cases():
    exact = 0
    fallback = 0
    with tempfile.TemporaryDirectory() as temporary:
        path = pathlib.Path(temporary) / "inference_baseline.ski"
        path.write_text("", encoding="utf-8")
        uri = path.resolve().as_uri()
        session = LspSession("--typecheck=strict")
        try:
            session.request("initialize", {"capabilities": {}})
            session.notify("initialized", {})
            version = 0
            for name, source, expected in RETURN_CASES:
                version += 1
                session.notify(
                    "textDocument/didOpen" if version == 1 else "textDocument/didChange",
                    (
                        {
                            "textDocument": {
                                "uri": uri,
                                "languageId": "ski",
                                "version": version,
                                "text": source,
                            }
                        }
                        if version == 1
                        else {
                            "textDocument": {"uri": uri, "version": version},
                            "contentChanges": [{"text": source}],
                        }
                    ),
                )
                session.wait_for_diagnostics(uri)
                target_line = 0
                target_column = 0
                for index, line in enumerate(source.splitlines()):
                    if line.startswith("let result"):
                        target_line = index
                        target_column = line.index("result")
                        break
                hover = session.request(
                    "textDocument/hover",
                    {
                        "textDocument": {"uri": uri},
                        "position": {
                            "line": target_line,
                            "character": target_column,
                        },
                    },
                )
                actual = hover.get("contents", {}).get("value", "")
                expected_text = f"`let result: {expected}`"
                assert actual == expected_text, (
                    f"inference baseline return {name}: expected "
                    f"{expected_text!r}, got {actual!r}"
                )
                if expected == "any":
                    fallback += 1
                else:
                    exact += 1
            session.request("shutdown")
            session.notify("exit")
            session.process.wait(timeout=10)
        finally:
            if session.process.poll() is None:
                session.process.kill()
                session.process.wait(timeout=10)
    return exact, fallback


def run_param_cases():
    rejected = 0
    accepted = 0
    for name, source, expected_code, expected_stderr in PARAM_CASES:
        proc = run_lint(source)
        assert proc.returncode == expected_code, (
            f"inference baseline param {name}: expected exit "
            f"{expected_code}, got {proc.returncode}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
        if expected_stderr is not None:
            assert expected_stderr in proc.stderr, (
                f"inference baseline param {name}: expected {expected_stderr!r} "
                f"in stderr, got:\n{proc.stderr}"
            )
            rejected += 1
        else:
            assert "type error" not in proc.stderr, (
                f"inference baseline param {name}: unexpected type error:\n"
                f"{proc.stderr}"
            )
            accepted += 1
    return rejected, accepted


def run_namespace_inference_case():
    with tempfile.TemporaryDirectory() as temporary:
        root = pathlib.Path(temporary)
        (root / "infer_ns.ski").write_text(
            "package infer_ns {\n"
            "  export func twice(x: int) { return x * 2; }\n"
            "}\n",
            encoding="utf-8",
        )
        main = root / "main.ski"
        main.write_text(
            "import infer_ns;\n"
            "let result: string = infer_ns.twice(2);\n",
            encoding="utf-8",
        )
        proc = subprocess.run(
            [harness.BIN, "lint", "--typecheck=strict", main.name],
            cwd=temporary, capture_output=True, text=True, encoding="utf-8",
            timeout=harness.DEFAULT_TIMEOUT,
        )
        assert proc.returncode == 1, (
            "namespace inference baseline: expected type error\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
        assert "expected string, got int" in proc.stderr, proc.stderr


def run_cases():
    exact, fallback = run_return_cases()
    rejected, accepted = run_param_cases()
    run_namespace_inference_case()
    print(
        "inference baseline: "
        f"return exact {exact}/{exact}, fallback {fallback}/{fallback}, "
        f"param reject {rejected}/{rejected}, accept {accepted}/{accepted}, "
        "namespace exact 1/1"
    )
