#!/usr/bin/env python3
"""Expanded JIT differential matrix.

For each curated program, run the VM backend with the JIT disabled and with
the JIT forced on, then compare exit status, stdout and stderr.  This covers
control flow, tasks, GC roots and runtime assumptions that the smaller
``jit_smoke`` opcode subset does not reach.

Every case is deterministic: no fuzzing, no network, no fixed ports.  A case
may additionally assert that the JIT accepted or rejected its hot function,
so a test cannot pass merely because the JIT never engaged.
"""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

TIMEOUT = float(os.environ.get("SKI_TEST_TIMEOUT", "60"))


def case(name, source, extra_env=None, expect_debug=None):
    return {
        "name": name,
        "source": source,
        "extra_env": extra_env or {},
        "expect_debug": expect_debug,
    }


CASES = [
    case(
        "handlers",
        "import std;\nfunc risky(x) {\n"
        "  return (10 / x) on error(e) {\n"
        "    std.console.write(\"handler:\" + str(e) + \";\");\n"
        "    std.error.recover!(-1);\n"
        "  };\n"
        "}\n"
        "std.console.write_line(str(risky(2)));\n"
        "std.console.write_line(str(risky(0)));\n"
        "std.console.write_line(str(risky(5)));\n",
        expect_debug="[jit] enter risky",
    ),
    case(
        "p5-handler-contextual-names",
        "import std;\n"
        "struct Box { on: int; error: int; }\n"
        "let on = 1;\n"
        "let error = 2;\n"
        "let b = Box { on: on, error: error };\n"
        "func risky(x) {\n"
        "  return (10 / x) on error(e) { std.error.recover!(on + error); };\n"
        "}\n"
        "std.console.write_line(str(b.on + b.error));\n"
        "std.console.write_line(str(risky(2)));\n"
        "std.console.write_line(str(risky(0)));\n"
        "macro error(x: expr) { #x + 100; }\n"
        "std.console.write_line(str(error!(1)));\n",
        expect_debug="[jit] enter risky",
    ),
    case(
        "detached-task-fail",
        "import std;\n"
        "func bad() {\n"
        "  std.task.sleep(1).wait();\n"
        '  std.error.fail!("boom");\n'
        "}\n"
        "func parent() {\n"
        "  let t = launch bad();\n"
        "  t.detach();\n"
        "  std.task.sleep(30).wait();\n"
        "}\n"
        "parent();\n",
        expect_debug="cannot compile parent",
    ),
    case(
        "task-wait-and-suspend",
        "import std;\n"
        "func work(n) {\n"
        "  let data = [n, n + 1, n + 2];\n"
        "  std.task.sleep(1).wait();\n"
        "  return data[0] + data[1] + data[2];\n"
        "}\n"
        "std.console.write_line(str(work(3)));\n"
        "std.console.write_line(str(std.task.wait!(launch work(10))));\n"
        "std.console.write_line(str(std.task.wait!(launch work(20))));\n",
        expect_debug="[jit] enter work",
    ),
    case(
        "gc-stress-jit-frames",
        "import std;\nfunc make(n) {\n"
        "  let data = [n, n + 1, n + 2];\n"
        "  let extra = {\"k\": n};\n"
        "  return data[0] + data[1] + data[2] + extra[\"k\"];\n"
        "}\n"
        "let i = 0;\n"
        "while (i < 40) {\n"
        "  std.console.write_line(str(make(i)));\n"
        "  i = i + 1;\n"
        "}\n",
        extra_env={"SKI_GC_STRESS": "1"},
        expect_debug="[jit] enter make",
    ),
    case(
        "selective-import",
        "import std;\nimport {basename} from std.path;\n"
        "func selected(path) { return basename(path); }\n"
        'std.console.write_line(selected("/a/b.txt"));\n',
        expect_debug="[jit] enter selected",
    ),
    case(
        "runtime-types-and-inline-caches",
        "import std;\nfunc add(a, b) { return a + b; }\n"
        "func get(c, k) { return c[k]; }\n"
        "std.console.write_line(str(add(1, 2)));\n"
        'std.console.write_line(str(add("a", "b")));\n'
        "std.console.write_line(str(add(1.5, 2.5)));\n"
        'std.console.write_line(str(get({"x": 1}, "x")));\n'
        "std.console.write_line(str(get([10, 20], 1)));\n",
        expect_debug="[jit] enter add",
    ),
    case(
        "dict-index-by",
        "import std;\n"
        "struct User { id: int; name: string; }\n"
        "func lookup(i) {\n"
        '  let xs = [User { id: 1, name: "a" }, '
        'User { id: 2, name: "b" }];\n'
        "  let d = std.dict.index_by(xs, func(u) { return u.id; });\n"
        "  return d[i].name;\n"
        "}\n"
        "let i = 1;\n"
        "while (i <= 2) { std.console.write_line(lookup(i)); i = i + 1; }\n",
        expect_debug="[jit] enter lookup",
    ),
    case(
        "tuple-dict-keys",
        "import std;\nfunc roundtrip(i) {\n"
        "  let d = {(1, 'a'): i, (2, 'b'): i + 1};\n"
        "  d[(3, 'c')] = i + 2;\n"
        "  return d[(1, 'a')] + d[(2, 'b')] + d[(3, 'c')];\n"
        "}\n"
        "let i = 0;\n"
        "while (i < 20) { std.console.write_line(str(roundtrip(i))); i = i + 1; }\n",
        expect_debug="[jit] enter roundtrip",
    ),
    case(
        "struct-dict-keys",
        "import std;\nstruct Key { id: int; tag: string; }\n"
        "func roundtrip(i) {\n"
        '  let d = {Key { id: 1, tag: "a" }: i};\n'
        '  d[Key { id: 2, tag: "b" }] = i + 1;\n'
        '  return d[Key { id: 1, tag: "a" }] + '
        'd[Key { id: 2, tag: "b" }];\n'
        "}\n"
        "let i = 0;\n"
        "while (i < 20) { std.console.write_line(str(roundtrip(i))); i = i + 1; }\n",
        expect_debug="[jit] enter roundtrip",
    ),
    case(
        "enum-dict-keys",
        "import std;\nenum Key { A { id: int; }; B; }\n"
        "func roundtrip(i) {\n"
        "  let d = {Key.A { id: 1 }: i, Key.B: i + 1};\n"
        "  return d[Key.A { id: 1 }] + d[Key.B];\n"
        "}\n"
        "let i = 0;\n"
        "while (i < 20) { std.console.write_line(str(roundtrip(i))); i = i + 1; }\n",
    ),
    case(
        "custom-struct-hash",
        "import std;\nimport std.dict_key;\n"
        "struct Key { id: int; cache: list[int]; }\n"
        "impl Key {\n"
        "  func dict_hash(self): int { return self.id; }\n"
        "}\n"
        "func roundtrip(i) {\n"
        "  let d = {Key { id: 1, cache: [] }: i};\n"
        "  d[Key { id: 2, cache: [] }] = i + 1;\n"
        "  return d[Key { id: 1, cache: [] }] + "
        "d[Key { id: 2, cache: [] }];\n"
        "}\n"
        "let i = 0;\n"
        "while (i < 20) { std.console.write_line(str(roundtrip(i))); i = i + 1; }\n",
        expect_debug="[jit] enter roundtrip",
    ),
    case(
        "custom-key-equality",
        "import std;\nimport std.dict_key;\n"
        "struct Key { id: int; cache: list[int]; }\n"
        "impl Key {\n"
        "  func dict_hash(self): int { return self.id; }\n"
        "}\n"
        "impl Key {\n"
        "  func key_eq(self, other): bool { return self.id == other.id; }\n"
        "}\n"
        "func roundtrip(i) {\n"
        "  let d = {Key { id: 1, cache: [] }: i};\n"
        "  d[Key { id: 2, cache: [] }] = i + 1;\n"
        "  return d[Key { id: 1, cache: [i] }] + "
        "d[Key { id: 2, cache: [i] }];\n"
        "}\n"
        "let i = 0;\n"
        "while (i < 20) { std.console.write_line(str(roundtrip(i))); i = i + 1; }\n",
        expect_debug="[jit] enter roundtrip",
    ),
    case(
        "structural-protocol-dispatch",
        "import std;\nproto Doubler {\n"
        "  func value(self) -> int;\n"
        "  func double(self) { return self.value() * 2; }\n"
        "}\n"
        "struct Num { n: int; }\n"
        "impl Num { func value(self): int { return self.n; } }\n"
        "func roundtrip(x: Doubler) { return x.double(); }\n"
        "let i = 0;\n"
        "while (i < 20) { std.console.write_line(str(roundtrip(Num { n: i }))); i = i + 1; }\n",
    ),
    case(
        "inline-struct-method-dispatch",
        "import std;\nstruct Counter { n: int; func bump(self): int { return self.n + 1; } }\n"
        "impl Counter { func twice_bumped(self) -> self.bump() * 2; }\n"
        "func roundtrip(i) {\n"
        "  let c = Counter { n: i };\n"
        "  return c.bump() + c.twice_bumped();\n"
        "}\n"
        "let i = 0;\n"
        "while (i < 20) { std.console.write_line(str(roundtrip(i))); i = i + 1; }\n",
        expect_debug="[jit] enter roundtrip",
    ),
    case(
        "structural-protocol-thread-transfer",
        "import std;\n"
        "proto Doubler {\n"
        "  func value(self) -> int;\n"
        "  func double(self) { return self.value() * 2; }\n"
        "}\n"
        "struct Num { n: int; }\n"
        "impl Num { func value(self): int { return self.n; } }\n"
        "func work(x: Doubler) {\n"
        "  std.task.sleep(1).wait();\n"
        "  return x.double();\n"
        "}\n"
        "let i = 0;\n"
        "while (i < 20) {\n"
        "  std.console.write_line(str(std.task.wait!(launch work(Num { n: i }))));\n"
        "  i = i + 1;\n"
        "}\n",
    ),
    case(
        "globals-and-upvalues",
        "import std;\nlet g = 0;\n"
        "func bump() { g = g + 1; return g; }\n"
        "std.console.write_line(str(bump()));\n"
        "std.console.write_line(str(bump()));\n"
        "func outer(n) { return func(x) { return x + n; }; }\n"
        "let f = outer(10);\n"
        "std.console.write_line(str(f(5)));\n",
        expect_debug="[jit] enter bump",
    ),
    case(
        "defer",
        "import std;\nfunc f(n) {\n"
        "  defer std.console.write(\"defer;\");\n"
        "  return n * 2;\n"
        "}\n"
        "std.console.write_line(str(f(1)));\n"
        "std.console.write_line(str(f(2)));\n",
        expect_debug="[jit] enter f",
    ),
    case(
        "generator-fallback",
        "import std;\n"
        "func gen() { yield 1; yield 2; }\n"
        "for (let x in gen()) { std.console.write_line(str(x)); }\n",
        expect_debug="suspendable gen",
    ),
    case(
        "pattern-params-fallback",
        "import std;\nfunc pat([a, b]) { return a + b; }\n"
        "std.console.write_line(str(pat([1, 2])));\n"
        "std.console.write_line(str(pat([10, 20])));\n",
    ),
    case(
        "top-level-statements",
        "import std;\n"
        "func add(a, b) { return a + b; }\n"
        "let xs = [1, 2, 3];\n"
        "let total = 0;\n"
        "for (let x in xs) { total = total + add(x, 1); }\n"
        "std.console.write_line(str(total));\n"
        "let i = 0;\n"
        "while (i < 100) { total = total + add(i, 2); i = i + 1; }\n"
        "std.console.write_line(str(total));\n",
        expect_debug="[jit] top-level",
    ),
    case(
        "tight-loop",
        "import std;\nfunc sum(n) {\n"
        "  let i = 0;\n"
        "  let total = 0;\n"
        "  while (i < n) { total = total + i; i = i + 1; }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(sum(1000)));\n"
        "std.console.write_line(str(sum(2000)));\n",
        expect_debug="[jit] enter sum",
    ),
    case(
        "macro-type-fragment-annotation",
        "import std;\nmacro pick(T: type, v: expr) { let x: #T = #v; return x; }\n"
        "func hot(n) {\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < n) { total = total + pick!(int, i); i = i + 1; }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(100)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "macro-type-fragment-wrappers",
        "import std;\nmacro wrappers(T: type) {\n"
        "  let r: ref #T? = null;\n"
        "  let w: weak #T? = null;\n"
        "  return 1;\n"
        "}\n"
        "func hot(n) {\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < n) { total = total + wrappers!(int); i = i + 1; }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(100)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "macro-type-fragment-cast-is",
        "import std;\nmacro cast_it(T: type, v: expr) { let x = #v as #T; return x; }\n"
        "macro is_it(T: type, v: expr) { return #v is #T; }\n"
        "func hot(n) {\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < n) {\n"
        "    let x = cast_it!(int, i);\n"
        "    if is_it!(int, x) { total = total + x; }\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(100)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "macro-literal-generic-application",
        "func id[T any](x: T): T { return x; }\n"
        "struct Box[T any] { value: T; }\n"
        "macro call(v: expr) {\n"
        "  let b = Box[int] { value: id[int](#v) };\n"
        "  return b.value;\n"
        "}\n"
        "func hot(n) {\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < n) { total = total + call!(i); i = i + 1; }\n"
        "  return total;\n"
        "}\n"
        "println(str(hot(100)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "macro-generic-type-fragment-application",
        "func id[T any](x: T): T { return x; }\n"
        "struct Box[T any] { value: T; }\n"
        "macro call(T: type, v: expr) {\n"
        "  let b = Box[#T] { value: id[#T](#v) };\n"
        "  return b.value;\n"
        "}\n"
        "func hot(n) {\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < n) { total = total + call!(int, i); i = i + 1; }\n"
        "  return total;\n"
        "}\n"
        "println(str(hot(100)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "range-forin-fast-path",
        "import std;\n"
        "func hot(n) {\n"
        "  let total = 0;\n"
        "  for i in std.utils.range(1000000000) {\n"
        "    total = total + i;\n"
        "    if (i == 2) { break; }\n"
        "  }\n"
        "  for j in std.utils.range(5, 3, -2) {\n"
        "    total = total + j;\n"
        "  }\n"
        "  return total + n;\n"
        "}\n"
        "std.console.write_line(str(hot(1)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "inout receiver",
        "import std;\n"
        "struct Counter {\n"
        "  n: int = 0;\n"
        "  func bump(&self) { self.n = self.n + 1; }\n"
        "  func total(&self): int { return self.n; }\n"
        "}\n"
        "func hot(rounds: int): int {\n"
        "  let c = Counter {};\n"
        "  let i = 0;\n"
        "  while (i < rounds) { c.bump(); i = i + 1; }\n"
        "  return c.total();\n"
        "}\n"
        "std.console.write_line(str(hot(2000)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "inout upvalue receiver",
        "import std;\n"
        "struct Counter {\n"
        "  n: int = 0;\n"
        "  func bump(&self) { self.n = self.n + 1; }\n"
        "}\n"
        "func make(): int {\n"
        "  let c = Counter {};\n"
        "  let f = func() { c.bump(); };\n"
        "  f();\n"
        "  f();\n"
        "  return c.n;\n"
        "}\n"
        "std.console.write_line(str(make()));\n",
        expect_debug="[jit] enter <anonymous>",
    ),
    case(
        "inout parameter receiver",
        "import std;\n"
        "struct Counter {\n"
        "  n: int = 0;\n"
        "  func bump(&self) { self.n = self.n + 1; }\n"
        "}\n"
        "func use(c: Counter): int {\n"
        "  c.bump();\n"
        "  c.bump();\n"
        "  return c.n;\n"
        "}\n"
        "std.console.write_line(str(use(Counter {})));\n",
        expect_debug="[jit] enter use",
    ),
    case(
        "inout field receiver",
        "import std;\n"
        "struct Inner {\n"
        "  n: int = 0;\n"
        "  func bump(&self) { self.n = self.n + 1; }\n"
        "}\n"
        "struct Outer { inner: Inner = Inner {}; }\n"
        "func hot(rounds: int): int {\n"
        "  let o = Outer {};\n"
        "  let i = 0;\n"
        "  while (i < rounds) { o.inner.bump(); i = i + 1; }\n"
        "  return o.inner.n;\n"
        "}\n"
        "std.console.write_line(str(hot(1000)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "generic index read",
        "import std;\n"
        "func hot(xs: list): int {\n"
        "  let i = 0;\n"
        "  let total = 0;\n"
        "  while (i < 1000) { total = total + xs[0]; i = i + 1; }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot([7])));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "in-place method receivers",
        "import std;\n"
        "struct Holder { items: list[int]; }\n"
        "func hot(rounds: int): int {\n"
        "  let xs = [1, 2, 3];\n"
        "  let h = Holder { items: [1, 2, 3] };\n"
        "  let i = 0;\n"
        "  while (i < rounds) {\n"
        "    xs.reverse_in_place();\n"
        "    h.items.reverse_in_place();\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return xs[0] + h.items[0];\n"
        "}\n"
        "std.console.write_line(str(hot(1000)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "is type check",
        "import std;\n"
        "func hot(x: any): int {\n"
        "  let i = 0;\n"
        "  let total = 0;\n"
        "  while (i < 1000) {\n"
        "    if (x is int) { total = total + 1; } else { total = total + 2; }\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(3)));\n"
        "std.console.write_line(str(hot(\"s\")));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "match and destructuring",
        "import std;\n"
        "enum E { A; B { n: int; } }\n"
        "func hot(v: E): int {\n"
        "  let i = 0;\n"
        "  let total = 0;\n"
        "  while (i < 1000) {\n"
        "    total = total + match (v) {\n"
        "      case E.A => 1;\n"
        "      case E.B { n } => n;\n"
        "    };\n"
        "    let [a, b] = [i, i + 1];\n"
        "    total = total + a + b;\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(E.B { n: 5 })));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "switch statement",
        "import std;\n"
        "func hot(x: int): int {\n"
        "  let i = 0;\n"
        "  let total = 0;\n"
        "  while (i < 1000) {\n"
        "    switch (x) {\n"
        "      case 0 => { total = total + 10; }\n"
        "      case 1, 2 => { total = total + 20; }\n"
        "      default => { total = total + 30; }\n"
        "    }\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(1)));\n"
        "std.console.write_line(str(hot(9)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "call spread",
        "import std;\n"
        "func add3(a: int, b: int, c: int): int { return a + b + c; }\n"
        "func hot(rounds: int): int {\n"
        "  let i = 0;\n"
        "  let total = 0;\n"
        "  while (i < rounds) { total = total + add3(...[1, 2, 3]); i = i + 1; }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(1000)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "generic type arguments in jit frames",
        "import std;\n"
        "struct Slot[T any] { value: T; }\n"
        "func assign[T any](slot: Slot[T], raw: any) {\n"
        "  let typed: T = raw;\n"
        "  slot.value = typed;\n"
        "}\n"
        "func hot(slot: Slot[int], rounds: int): int {\n"
        "  let i = 0;\n"
        "  while (i < rounds) { assign[int](slot, i); i = i + 1; }\n"
        "  let bad = std.result.capture(func() { assign[int](slot, \"x\"); });\n"
        "  return std.result.is_err(bad) ? 1 : 0;\n"
        "}\n"
        "std.console.write_line(str(hot(Slot[int] { value: 0 }, 200)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "generic return validation in jit frames",
        "import std;\n"
        "func bad_return[T any](raw: any): T {\n"
        "  return raw;\n"
        "}\n"
        "func hot(rounds: int): int {\n"
        "  let i = 0;\n"
        "  while (i < rounds) { bad_return[int](i); i = i + 1; }\n"
        "  let bad = std.result.capture(func() { bad_return[int](\"x\"); });\n"
        "  return std.result.is_err(bad) ? 1 : 0;\n"
        "}\n"
        "std.console.write_line(str(hot(200)));\n",
        expect_debug="[jit] enter bad_return",
    ),
    case(
        "handler unwinding",
        "import std;\n"
        "func boom() { std.error.fail!(\"boom\"); }\n"
        "func hot(rounds: int): int {\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < rounds) {\n"
        "    let x = boom() on error(e) { std.error.recover!(1); };\n"
        "    total = total + x;\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(100)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "slice read through a view",
        "import std;\n"
        "func hot(rounds: int): int {\n"
        "  let xs = [0, 1, 2, 3, 4, 5];\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < rounds) {\n"
        "    let tail = xs[2:5];\n"
        "    total = total + tail[0] + xs[-1];\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(100)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "ref is and iteration",
        "import std;\n"
        "struct Target { v: int; }\n"
        "func hot(rounds: int): int {\n"
        "  let r = ref(Target { v: 2 });\n"
        "  let rl = ref([1, 2, 3]);\n"
        "  let rf = ref(func(x) { return x + 1; });\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < rounds) {\n"
        "    for x in rl { total = total + x; }\n"
        "    total = total + rf(1);\n"
        "    if (r is Target) { total = total + r.v; }\n"
        "    if (r is ref Target) { total = total + 1; }\n"
        "    if (r is Hashable) { total = total + 100; }\n"
        "    if (r is Target | int) { total = total + 1; }\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(hot(1000)));\n",
        expect_debug="[jit] enter hot",
    ),
    case(
        "scalar-plan-int-byte-loop",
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
        "std.console.write_line(str(work(100, byte(1), byte(128))));\n"
        "std.console.write_line(str(work(250, byte(3), byte(64))));\n",
        expect_debug="[jit] enter work",
    ),
    case(
        "scalar-plan-float-char-bool",
        "import std;\n"
        "func fl(a: float, b: float): bool { return a < b; }\n"
        "func fc(a: char, b: char): bool { return a <= b; }\n"
        "func fb(a: bool, b: bool): bool { return a != b; }\n"
        "func fn(a: float): bool { return !a; }\n"
        "let inf: float = 1.0e308 * 1.0e308;\n"
        "let nan: float = inf - inf;\n"
        "std.console.write_line(str(fl(1.5, 2.5)));\n"
        "std.console.write_line(str(fl(nan, 1.0)));\n"
        "std.console.write_line(str(fc('a', 'b')));\n"
        "std.console.write_line(str(fc('z', 'a')));\n"
        "std.console.write_line(str(fb(true, false)));\n"
        "std.console.write_line(str(fn(0.0)));\n"
        "std.console.write_line(str(fn(nan)));\n",
        expect_debug="[jit] enter fl",
    ),
    case(
        "char-index-compare-loop",
        "import std;\n"
        "func find_diff(a: string, b: string): int {\n"
        "  let i = 0;\n"
        "  while (i < a.length()) {\n"
        "    if (a[i] != b[i]) { return i; }\n"
        "    i = i + 1;\n"
        "  }\n"
        "  return -1;\n"
        "}\n"
        "std.console.write_line(str(find_diff(\"abc\", \"abd\")));\n"
        "std.console.write_line(str(find_diff(\"same\", \"same\")));\n",
        expect_debug="[jit] enter find_diff",
    ),
    case(
        "scalar-plan-overflow-diagnostic",
        "import std;\n"
        "func add(a: int, b: int): int { return a + b; }\n"
        "let m: int = 9223372036854775807;\n"
        "std.console.write_line(str(add(m, 1)));\n",
    ),
    case(
        "scalar-plan-guard-fallback",
        "import std;\n"
        "func id(a: int): int { return a; }\n"
        "std.console.write_line(str(id(5)));\n"
        "std.console.write_line(str(id(\"oops\")));\n",
        extra_env={"SKI_TYPECHECK": "off"},
        expect_debug="[jit] enter id",
    ),
    case(
        "scalar-plan-self-recursion",
        "import std;\n"
        "func fib(n: int): int {\n"
        "  if (n < 2) { return n; }\n"
        "  return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "std.console.write_line(str(fib(12)));\n"
        "std.console.write_line(str(fib(15)));\n",
        expect_debug="[jit] enter fib",
    ),
    case(
        "scalar-plan-self-recursion-mixed",
        "import std;\n"
        "func half(n: int, x: float): float {\n"
        "  if (n <= 0) { return x; }\n"
        "  return half(n - 1, x * 0.5) + 0.25;\n"
        "}\n"
        "func pick(n: int, b: bool, c: byte): int {\n"
        "  if (n <= 0) { return (b ? 1 : 0) + c; }\n"
        "  return pick(n - 1, !b, c + byte(1));\n"
        "}\n"
        "std.console.write_line(str(half(5, 8.0)));\n"
        "std.console.write_line(str(pick(3, true, byte(10))));\n",
        expect_debug="[jit] enter half",
    ),
    case(
        "scalar-plan-self-recursion-guard",
        "import std;\n"
        "func other(n: int): int { return 500 + n; }\n"
        "func f(n: int): int {\n"
        "  if (n <= 0) { return 1; }\n"
        "  return f(n - 1) + 1;\n"
        "}\n"
        "let g = f;\n"
        "f = other;\n"
        "std.console.write_line(str(g(3)));\n",
        expect_debug="[jit] enter f",
    ),
    case(
        "scalar-plan-self-recursion-error",
        "import std;\n"
        "func f(n: int): int {\n"
        "  if (n <= 0) { return 10 / n; }\n"
        "  return f(n - 1) + 1;\n"
        "}\n"
        "std.console.write_line(str(f(3)));\n",
        expect_debug="[jit] enter f",
    ),
    case(
        "scalar-plan-self-tail-recursion",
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
        "std.console.write_line(str(sum(100000, 0)));\n"
        "std.console.write_line(str(fl(100, 8.0)));\n"
        "std.console.write_line(str(pick(100000, true, byte(10))));\n",
        extra_env={"SKI_VM_MAX_DEPTH": "2"},
        expect_debug="[jit] enter sum",
    ),
    case(
        "scalar-plan-self-tail-recursion-guard",
        "import std;\n"
        "func other(n: int, acc: int): int { return 500 + n + acc; }\n"
        "func sum(n: int, acc: int): int {\n"
        "  if (n <= 0) { return acc; }\n"
        "  return sum(n - 1, acc + 1);\n"
        "}\n"
        "let g = sum;\n"
        "sum = other;\n"
        "std.console.write_line(str(g(3, 0)));\n",
        expect_debug="[jit] enter sum",
    ),
    case(
        "scalar-plan-self-tail-recursion-error",
        "import std;\n"
        "func f(n: int): int {\n"
        "  if (n <= 0) { return 10 / n; }\n"
        "  return f(n - 1);\n"
        "}\n"
        "std.console.write_line(str(f(3)));\n",
        extra_env={"SKI_VM_MAX_DEPTH": "2"},
        expect_debug="[jit] enter f",
    ),
    case(
        "scalar-direct-calls",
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
        "std.console.write_line(str(calc(10)));\n"
        "std.console.write_line(str(use_fl(8.0)));\n"
        "std.console.write_line(str(use_slot(7)));\n",
        expect_debug="[jit] enter calc",
    ),
    case(
        "scalar-direct-chain-rebind",
        "import std;\n"
        "func leaf(a: int, b: int): int { return a * 2 + b; }\n"
        "func mid(a: int, b: int): int { return leaf(a, b) + 1; }\n"
        "func top(n: int): int { return mid(n, 3) + 1; }\n"
        "func fl(a: float, b: float): float { return a * 0.5 + b; }\n"
        "func use_fl(x: float): float { return fl(x, 1.5); }\n"
        "func pick(b: bool, c: byte): int { return (b ? 1 : 0) + c; }\n"
        "func use_pick(n: int): int { return pick(n > 0, byte(10)) + 1; }\n"
        "func add(a: int, b: int): int { return a + b; }\n"
        "func other(a: int, b: int): int { return 100 + a + b; }\n"
        "func calc(n: int): int { return add(n, 2); }\n"
        "let g = calc;\n"
        "std.console.write_line(str(top(10)));\n"
        "std.console.write_line(str(use_fl(8.0)));\n"
        "std.console.write_line(str(use_pick(1)));\n"
        "std.console.write_line(str(use_pick(0)));\n"
        "std.console.write_line(str(g(1)));\n"
        "add = other;\n"
        "std.console.write_line(str(g(10)));\n"
        "std.console.write_line(str(calc(5)));\n",
        expect_debug="[jit] enter top",
    ),
    case(
        "scalar-direct-recursive-target",
        "import std;\n"
        "func fib(n: int): int {\n"
        "  if (n < 2) { return n; }\n"
        "  return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "func use_fib(n: int): int { return fib(n) + 1; }\n"
        "std.console.write_line(str(use_fib(15)));\n",
        expect_debug="[jit] enter use_fib",
    ),
    case(
        "scalar-direct-tail-call",
        "import std;\n"
        "func finish(n: int, acc: int): int { return acc + n; }\n"
        "func countdown(n: int, acc: int): int {\n"
        "  if (n <= 0) { return finish(n, acc); }\n"
        "  return countdown(n - 1, acc + 1);\n"
        "}\n"
        "std.console.write_line(str(countdown(100000, 0)));\n",
        extra_env={"SKI_VM_MAX_DEPTH": "2"},
        expect_debug="[jit] enter countdown",
    ),
    case(
        "scalar-direct-tail-graph",
        "import std;\n"
        "func sink(n: int, acc: int): int {\n"
        "  if (n <= 0) { return acc; }\n"
        "  return sink(n - 1, acc + 1);\n"
        "}\n"
        "func mid(n: int, acc: int): int {\n"
        "  if (n <= 0) { return sink(0, acc); }\n"
        "  return mid(n - 1, acc + 1);\n"
        "}\n"
        "func top(n: int, acc: int): int {\n"
        "  if (n <= 0) { return mid(0, acc); }\n"
        "  return top(n - 1, acc + 1);\n"
        "}\n"
        "func call_mid(n: int): int { return mid(n, 5); }\n"
        "func continue_after(n: int): int { return call_mid(n) + 1; }\n"
        "std.console.write_line(str(top(100000, 0)));\n"
        "std.console.write_line(str(continue_after(10)));\n",
        expect_debug="[jit] enter top",
    ),
    case(
        "scalar-direct-tail-error",
        "import std;\n"
        "func finish(n: int, acc: int): int { return acc / n; }\n"
        "func countdown(n: int, acc: int): int {\n"
        "  if (n <= 0) { return finish(n, acc); }\n"
        "  return countdown(n - 1, acc + 1);\n"
        "}\n"
        "std.console.write_line(str(countdown(3, 0)));\n",
        expect_debug="[jit] enter countdown",
    ),
    case(
        "scalar-direct-guard-fallback",
        "import std;\n"
        "func add(a: int, b: int): int { return a + b; }\n"
        "func other(a: int, b: int): int {\n"
        "  let xs = [1, 2, 3];\n"
        "  return 500 + a + b + xs[0] - 1;\n"
        "}\n"
        "func calc(n: int): int { return add(n, 2); }\n"
        "std.console.write_line(str(calc(1)));\n"
        "let g = calc;\n"
        "add = other;\n"
        "std.console.write_line(str(g(10)));\n",
        expect_debug="[jit] enter calc",
    ),
    case(
        "scalar-direct-error",
        "import std;\n"
        "func div(a: int, b: int): int { return a / b; }\n"
        "func calc(n: int): int { return div(10, n) + 1; }\n"
        "std.console.write_line(str(calc(0)));\n",
        expect_debug="[jit] enter calc",
    ),
    case(
        "scalar-plan-switch-off",
        "import std;\n"
        "func sum(n: int): int {\n"
        "  let total: int = 0;\n"
        "  let i: int = 0;\n"
        "  while (i < n) { total += i; i += 1; }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(sum(100)));\n"
        "std.console.write_line(str(sum(200)));\n",
        extra_env={"SKI_JIT_SCALAR_FASTPATH": "0"},
    ),
]


def run(binary, script, jit, extra_env, debug=False):
    env = dict(os.environ)
    env["SKI_VM"] = "1"
    env["SKI_JIT"] = "1" if jit else "0"
    env["SKI_JIT_THRESHOLD"] = "0"
    env.update(extra_env)
    if debug:
        env["SKI_JIT_DEBUG"] = "1"
    return subprocess.run(
        [str(binary), str(script)],
        env=env,
        text=True,
        encoding="utf-8",
        capture_output=True,
        timeout=TIMEOUT,
    )


def outcome(proc):
    return proc.returncode, proc.stdout, proc.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", nargs="?", default="./ski")
    args = parser.parse_args()

    binary = Path(args.binary)
    if not binary.exists():
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2

    ok = True
    with tempfile.TemporaryDirectory() as temporary:
        for entry in CASES:
            script = Path(temporary) / (entry["name"] + ".ski")
            script.write_text(entry["source"], encoding="utf-8")

            baseline = run(binary, script, False, entry["extra_env"])
            jit = run(binary, script, True, entry["extra_env"])
            if outcome(baseline) != outcome(jit):
                print(f"jit differential: {entry['name']} mismatch",
                      file=sys.stderr)
                print(f"--- source ---\n{entry['source']}", file=sys.stderr)
                print(f"  vm : {outcome(baseline)!r}", file=sys.stderr)
                print(f"  jit: {outcome(jit)!r}", file=sys.stderr)
                ok = False
                continue

            expected = entry["expect_debug"]
            if expected:
                debug = run(binary, script, True, entry["extra_env"],
                            debug=True)
                if expected not in debug.stderr:
                    print(f"jit differential: {entry['name']} did not "
                          f"produce {expected!r}", file=sys.stderr)
                    print(f"  stderr: {debug.stderr!r}", file=sys.stderr)
                    ok = False

    if not ok:
        return 1
    print(f"jit differential: {len(CASES)} cases matched")
    return 0


if __name__ == "__main__":
    sys.exit(main())
