#!/usr/bin/env python3
"""Deterministic AST/VM differential test.

Generates small valid programs and runs both backends.  Any difference in
stdout, stderr or exit status is reported with the generated source.

The default run also checks that the VM did not silently fall back to the AST
for generated programs.  ``--fuzz-seconds`` keeps generating cases for a
longer period, and failures are reduced line-by-line before reporting.
"""

import argparse
import os
import random
import subprocess
import sys
import time

TIMEOUT = float(os.environ.get("SKI_TEST_TIMEOUT", "20"))


def literal():
    kind = rng.randrange(8)
    if kind == 0:
        return str(rng.randint(-40, 40))
    if kind == 1:
        return f"{rng.randint(-20, 20)}.{rng.randrange(1, 10)}"
    if kind == 2:
        return rng.choice(["true", "false"])
    if kind == 3:
        return '"' + rng.choice(["a", "b", "xy", "hello"]) + '"'
    if kind == 4:
        return "null"
    if kind == 5:
        return "[" + ", ".join(str(rng.randint(0, 9))
                                for _ in range(rng.randint(0, 4))) + "]"
    if kind == 6:
        return "{" + ", ".join(
            f'"k{i}": {rng.randint(0, 9)}'
            for i in range(rng.randint(0, 3))) + "}"
    return f"'{rng.choice('abc')}'"


def simple_expr():
    kind = rng.randrange(6)
    if kind <= 2:
        return literal()
    if kind == 3:
        return rng.choice(["x", "y", "z"])
    if kind == 4:
        return rng.choice(["x + y", "x - z", "x * 2", "y + 3"])
    return rng.choice(["[x, y]", '{"v": x}', "x < y", "x == y"])


def statement():
    kind = rng.randrange(9)
    if kind == 0:
        return f"std.console.write({simple_expr()});"
    if kind == 1:
        return f"x = {simple_expr()};"
    if kind == 2:
        return f"y = x + {rng.randint(0, 9)};"
    if kind == 3:
        return f"if (x < {rng.randint(-5, 20)}) {{ std.console.write(x); }} else {{ std.console.write(y); }}"
    if kind == 4:
        return (
            "let i = 0;\n"
            f"while (i < {rng.randint(0, 4)}) {{ x = x + i; i = i + 1; }}"
        )
    if kind == 5:
        items = ", ".join(str(rng.randint(0, 9))
                          for _ in range(rng.randint(1, 4)))
        return (
            "let total = 0;\n"
            f"for (let v in [{items}]) {{ total = total + v; }}\n"
            "std.console.write(total);"
        )
    if kind == 6:
        return (
            "let r = match ([x, y]) {\n"
            "  case [a, b] => a + b;\n"
            "  default => 0;\n"
            "};\n"
            "std.console.write(r);"
        )
    if kind == 7:
        return (
            f"func add(a, b) {{ return a + b; }}\n"
            f"std.console.write(add(x, {rng.randint(0, 9)}));"
        )
    return (
        "func make(n) {\n"
        "  return func(v) { return v + n; };\n"
        "}\n"
        f"let f = make({rng.randint(0, 9)});\n"
        "std.console.write(f(x));"
    )


def basic_program():
    lines = ["let x = 1;", "let y = 2;", "let z = 3;"]
    for _ in range(rng.randint(2, 6)):
        lines.append(statement())
    return "\n".join(lines) + "\n"


def struct_program():
    return (
        "struct Point { x: int = 1; y: int = 2; }\n"
        "impl Point { func sum(self) { return self.x + self.y; } }\n"
        "let a = Point {};\n"
        "let b = Point { x: 5 };\n"
        "let c = Point { ...a, y: 9 };\n"
        "let f = b.sum;\n"
        "std.console.write(a.sum());\n"
        "std.console.write(f());\n"
        "std.console.write(c.x + c.y);\n"
    )


def enum_program():
    return (
        "enum E { A { n: int = 0; s: string = \"x\"; }; B; }\n"
        "let a = E::A {};\n"
        "let b = E::A { n: 7 };\n"
        "std.console.write(a.n);\n"
        "std.console.write(b.n);\n"
        "std.console.write(a.s);\n"
        "std.console.write(E::B is E);\n"
    )


def empty_program():
    return (
        "std.console.write(([]).length());\n"
        "std.console.write(({}).length());\n"
        "std.console.write((\"\").length());\n"
        "std.console.write(str([]));\n"
        "std.console.write(str({}));\n"
        "std.console.write([][0] on error(e) { std.error.recover!(\"caught\"); });\n"
        "std.console.write({\"k\": 1}[\"missing\"] on error(e) { std.error.recover!(\"miss\"); });\n"
    )


def overflow_program():
    return (
        "std.console.write(9223372036854775807 + 1);\n"
        "std.console.write(-9223372036854775807 - 2);\n"
        "std.console.write(1.0e308 * 10.0);\n"
        "std.console.write(-1.0e308 * 10.0);\n"
    )


def error_program():
    return rng.choice([
        "std.console.write(1 / 0);\n",
        "struct S { x: int; }\nlet s = S { x: 1 };\nstd.console.write(s.y);\n",
        "std.console.write([1, 2][9]);\n",
        "func f() { std.error.fail!(\"boom\"); }\nf();\n",
        "func f(a) { return a; }\nf();\n",
        "std.console.write(1 + \"x\");\n",
    ])


def generator_program():
    return (
        "import std;\n"
        "func gen(n) {\n"
        "  let i = 0;\n"
        "  while (i < n) { yield i; i = i + 1; }\n"
        "  return 99;\n"
        "}\n"
        "let g = gen(3);\n"
        "std.console.write(std.generator.next(g)[\"value\"]);\n"
        "std.console.write(std.generator.next(g)[\"value\"]);\n"
        "std.console.write(std.generator.next(g)[\"value\"]);\n"
        "std.console.write(std.generator.next(g)[\"value\"]);\n"
        "std.generator.close(g);\n"
    )


def task_program():
    return (
        "import std;\n"
        "func inc(x) -> x + 1;\n"
        "std.console.write(std.task.wait!(launch inc(3)));\n"
        "std.console.write(std.task.wait!(launch inc(std.task.wait!(launch inc(4)))));\n"
        "std.console.write(std.task.wait!(launch inc(6)));\n"
    )


def closure_scope_program():
    return (
        "func make(n) {\n"
        "  let total = n;\n"
        "  return func(x) {\n"
        "    total = total + x;\n"
        "    return func() { return total; };\n"
        "  };\n"
        "}\n"
        "let f = make(1);\n"
        "let g = f(2);\n"
        "let h = f(3);\n"
        "std.console.write(g());\n"
        "std.console.write(h());\n"
    )


def defer_error_program():
    return (
        "func run(n) {\n"
        "  defer std.console.write(\"done\");\n"
        "  let i = 0;\n"
        "  let total = 0;\n"
        "  while (i < n) {\n"
        "    total = total + ([][0] on error(e) { std.error.recover!(i); });\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "std.console.write(run(3));\n"
    )


def pattern_default_program():
    return (
        "func pat([a, b], c = 1, ...rest) {\n"
        "  return [a, b, c, rest];\n"
        "}\n"
        "std.console.write(pat([2, 3]));\n"
        "std.console.write(pat([4, 5], 6, 7, 8));\n"
    )


def match_binding_program():
    return (
        "let r = match ({\"a\": 1, \"b\": 2, \"c\": 3}) {\n"
        "  case {a, ...rest} => [a, rest];\n"
        "  default => [];\n"
        "};\n"
        "std.console.write(r);\n"
    )


def scalar_fastpath_program():
    return (
        "import std;\n"
        "func work(n: int, one: byte, split: byte): int {\n"
        "  let state: int = 0;\n"
        "  let b: byte = split;\n"
        "  let i: int = 0;\n"
        "  while (i < n) {\n"
        "    if (b < split) {\n"
        "      state = (state + 3) & 0xFFFF;\n"
        "    } else if (b == split) {\n"
        "      state = (state ^ 0x5A) & 0xFFFF;\n"
        "    } else {\n"
        "      state = (state + b) & 0xFFFF;\n"
        "    }\n"
        "    b += one;\n"
        "    i += 1;\n"
        "  }\n"
        "  return state;\n"
        "}\n"
        "func fp(x: float): float { return (x * 1.5 - 0.25) / 2.0; }\n"
        "func ch(a: char, b: char): bool { return a <= b; }\n"
        "func fib(n: int): int {\n"
        "  if (n < 2) { return n; }\n"
        "  return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "std.console.write(work(100, byte(1), byte(128)));\n"
        "std.console.write(str(fp(7.25)));\n"
        "std.console.write(ch('a', 'b'));\n"
        "std.console.write(fib(12));\n"
    )


def scalar_error_program():
    return (
        "func div(a: int, b: int): int { return a / b; }\n"
        "std.console.write(div(5, 2));\n"
        "std.console.write(div(5, 0));\n"
    )


def scalar_self_recursion_program():
    return (
        "import std;\n"
        "func half(n: int, x: float): float {\n"
        "  if (n <= 0) { return x; }\n"
        "  return half(n - 1, x * 0.5) + 0.25;\n"
        "}\n"
        "func pick(n: int, b: bool, c: byte): int {\n"
        "  if (n <= 0) { return (b ? 1 : 0) + c; }\n"
        "  return pick(n - 1, !b, c + byte(1));\n"
        "}\n"
        "func other(n: int): int { return 500 + n; }\n"
        "func f(n: int): int {\n"
        "  if (n <= 0) { return 1; }\n"
        "  return f(n - 1) + 1;\n"
        "}\n"
        "std.console.write(str(half(5, 8.0)));\n"
        "std.console.write(str(pick(3, true, byte(10))));\n"
        "let g = f;\n"
        "f = other;\n"
        "std.console.write(str(g(3)));\n"
    )


def scalar_self_recursion_error_program():
    return (
        "import std;\n"
        "func f(n: int): int {\n"
        "  if (n <= 0) { return 10 / n; }\n"
        "  return f(n - 1) + 1;\n"
        "}\n"
        "std.console.write(str(f(3)));\n"
    )


def scalar_direct_call_program():
    return (
        "import std;\n"
        "func add(a: int, b: int): int { return a + b; }\n"
        "func mul(a: int, b: int): int { return a * b; }\n"
        "func calc(n: int): int {\n"
        "  if (n <= 0) { return 0; }\n"
        "  return add(n, mul(n, 2));\n"
        "}\n"
        "func fl(a: float, b: float): float { return a * 0.5 + b; }\n"
        "func use_fl(x: float): float { return fl(x, 1.5); }\n"
        "func slot_add(x: int): int {\n"
        "  let y: int = x * 2;\n"
        "  return y + 1;\n"
        "}\n"
        "func use_slot(n: int): int { return slot_add(n); }\n"
        "func finish(n: int, acc: int): int { return acc + n; }\n"
        "func countdown(n: int, acc: int): int {\n"
        "  if (n <= 0) { return finish(n, acc); }\n"
        "  return countdown(n - 1, acc + 1);\n"
        "}\n"
        "func plain(a: int, b: int): int { return 500 + a + b; }\n"
        "func guarded(n: int): int { return add(n, 2); }\n"
        "std.console.write(str(calc(10)));\n"
        "std.console.write(str(use_fl(8.0)));\n"
        "std.console.write(str(use_slot(7)));\n"
        "std.console.write(str(countdown(500, 0)));\n"
        "std.console.write(str(guarded(1)));\n"
        "let saved = guarded;\n"
        "add = plain;\n"
        "std.console.write(str(saved(10)));\n"
    )


def scalar_direct_error_program():
    return (
        "import std;\n"
        "func div(a: int, b: int): int { return a / b; }\n"
        "func calc(n: int): int { return div(10, n) + 1; }\n"
        "std.console.write(str(calc(0)));\n"
    )


def scalar_self_tail_recursion_program():
    return (
        "import std;\n"
        "func sum(n: int, acc: int): int {\n"
        "  if (n <= 0) { return acc; }\n"
        "  return sum(n - 1, acc + 1);\n"
        "}\n"
        "func fl(n: int, x: float): float {\n"
        "  if (n <= 0) { return x; }\n"
        "  return fl(n - 1, x * 0.5 + 0.25);\n"
        "}\n"
        "func pick(n: int, b: bool, c: byte): int {\n"
        "  if (n <= 0) { return (b ? 1 : 0) + c; }\n"
        "  return pick(n - 1, !b, c + byte(1));\n"
        "}\n"
        "std.console.write(str(sum(500, 0)));\n"
        "std.console.write(str(fl(100, 8.0)));\n"
        "std.console.write(str(pick(500, true, byte(10))));\n"
    )


FIXED_PROGRAMS = [
    scalar_fastpath_program,
    scalar_error_program,
    scalar_self_recursion_program,
    scalar_self_recursion_error_program,
    scalar_self_tail_recursion_program,
    scalar_direct_call_program,
    scalar_direct_error_program,
]


FEATURES = [
    basic_program,
    struct_program,
    enum_program,
    empty_program,
    overflow_program,
    error_program,
    generator_program,
    task_program,
    closure_scope_program,
    defer_error_program,
    pattern_default_program,
    match_binding_program,
]


def program():
    # Keep the original shape common, but regularly exercise feature-focused
    # programs that are difficult to reach with the random expression grammar.
    if rng.randrange(3) == 0:
        return rng.choice(FEATURES)()
    return basic_program()


def run(binary, source, vm, debug=False):
    env = dict(os.environ)
    env["SKI_VM"] = vm
    if debug:
        env["SKI_VM_DEBUG"] = "1"
    return subprocess.run(
        [binary],
        input=source,
        text=True,
        encoding="utf-8",
        capture_output=True,
        timeout=TIMEOUT,
        env=env,
    )


def outcome(binary, source):
    ast = run(binary, source, "0")
    vm = run(binary, source, "1")
    return (ast.returncode, ast.stdout, ast.stderr), (
        vm.returncode, vm.stdout, vm.stderr)


def differs(binary, source):
    ast, vm = outcome(binary, source)
    return ast != vm


def minimize(binary, source):
    lines = source.splitlines(keepends=True)
    changed = True
    while changed and len(lines) > 1:
        changed = False
        for index in range(len(lines)):
            candidate = "".join(lines[:index] + lines[index + 1:])
            try:
                if candidate.strip() and differs(binary, candidate):
                    lines = candidate.splitlines(keepends=True)
                    changed = True
                    break
            except subprocess.TimeoutExpired:
                continue
    return "".join(lines)


def report_failure(binary, source):
    ast, vm = outcome(binary, source)
    print("differential mismatch", file=sys.stderr)
    print("--- source ---", file=sys.stderr)
    print(source, file=sys.stderr)
    minimized = minimize(binary, source)
    if minimized != source:
        print("--- minimized source ---", file=sys.stderr)
        print(minimized, file=sys.stderr)
    print("--- AST ---", file=sys.stderr)
    print(repr(ast), file=sys.stderr)
    print("--- VM ---", file=sys.stderr)
    print(repr(vm), file=sys.stderr)


def check_fallbacks(binary, source):
    debug = run(binary, source, "1", debug=True)
    if "[vm] fallback" in debug.stderr:
        print("unexpected VM fallback", file=sys.stderr)
        print("--- source ---", file=sys.stderr)
        print(source, file=sys.stderr)
        print("--- VM debug ---", file=sys.stderr)
        print(debug.stderr, file=sys.stderr)
        return False
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", nargs="?", default="./ski")
    parser.add_argument("cases", nargs="?", type=int, default=160)
    parser.add_argument("--seed", type=int, default=0x5EED)
    parser.add_argument("--fuzz-seconds", type=float, default=0.0)
    parser.add_argument("--skip-fallback-check", action="store_true")
    args = parser.parse_args()

    global rng
    rng = random.Random(args.seed)

    started = time.monotonic()
    index = 0
    for factory in FIXED_PROGRAMS:
        source = factory()
        try:
            if differs(args.binary, source):
                report_failure(args.binary, source)
                return 1
            if not args.skip_fallback_check and not check_fallbacks(
                    args.binary, source):
                return 1
        except subprocess.TimeoutExpired:
            print(f"timeout at fixed scalar case", file=sys.stderr)
            print("--- source ---", file=sys.stderr)
            print(source, file=sys.stderr)
            return 1
        index += 1
    while True:
        if args.fuzz_seconds > 0:
            if time.monotonic() - started >= args.fuzz_seconds:
                break
        elif index >= args.cases:
            break

        source = program()
        if "std." in source and "import std;" not in source:
            source = "import std;\n" + source
        try:
            if differs(args.binary, source):
                report_failure(args.binary, source)
                return 1
            if not args.skip_fallback_check and not check_fallbacks(
                    args.binary, source):
                return 1
        except subprocess.TimeoutExpired:
            print(f"timeout at case {index}", file=sys.stderr)
            print("--- source ---", file=sys.stderr)
            print(source, file=sys.stderr)
            return 1
        index += 1

    print(f"vm differential: {index} cases matched")
    return 0


if __name__ == "__main__":
    sys.exit(main())
