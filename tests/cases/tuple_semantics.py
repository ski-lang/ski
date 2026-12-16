#!/usr/bin/env python3
"""Tuple literals, static types, destructuring and match patterns."""

import os

from harness import *  # noqa: F401,F403


OFF_ENV = dict(os.environ, SKI_TYPECHECK="off")


def run_cases():
    run_ski("tuple_semantics.ski")

    check("assignment inside a bare tuple is rejected",
          "let x = 0;\n"
          "x = 5, 6;\n",
          stderr="after assignment creates a tuple")

    check("single target bare tuple declaration is rejected",
          "let x = 1, 2;\n",
          stderr="tuple declaration has 1 target and 2 values")

    check("tuple constructor exposes length and iter",
          "let t = tuple([1, 2, 3]);\n"
          "std.console.write_line(str((t).length()));\n"
          "std.console.write_line(str(std.tuple.length(t)));\n"
          "let total = 0;\n"
          "for x in (t).iter() { total = total + x; }\n"
          "std.console.write_line(str(total));\n",
          stdout_all=["3", "3", "6"])

    check("std.tuple.new copies iterables",
          "let t = std.tuple.new([1, 2]);\n"
          "let u = std.tuple.new(t);\n"
          "std.console.write_line(str((u).length()));\n"
          "std.console.write_line(str((u)[0]));\n"
          "std.console.write_line(str((std.tuple.new()).length()));\n",
          stdout_all=["2", "1", "0"])

    check("pair constructor aliases two-element tuples",
          "let p = pair(1, 2);\n"
          "std.console.write_line(str((p).length()));\n"
          "std.console.write_line(str(std.pair.length(p)));\n"
          "let (a, b) = p;\n"
          "std.console.write_line(str(a + b));\n"
          "let q = pair([3, 4]);\n"
          "std.console.write_line(str((q)[1]));\n"
          "let r = std.pair.new(5, 6);\n"
          "std.console.write_line(str((r).length()));\n",
          stdout_all=["2", "2", "3", "4", "2"])

    check("pair constructor rejects one element",
          "pair([1])\n",
          env=OFF_ENV,
          stderr="std.pair.new expects exactly 2 elements")

    check("pair constructor rejects extra arguments",
          "pair(1, 2, 3)\n",
          stderr="function expects at most 2 argument(s), got 3")

    check("tuple constructor rejects extra arguments",
          "tuple([1], [2])\n",
          stderr="function expects at most 1 argument(s), got 2")
    check("tuple constructor reports runtime arity without typecheck",
          "tuple([1], [2])\n",
          env=OFF_ENV,
          stderr="std.tuple.new expects 0 or 1 arguments")

    check("tuple pattern rejects list literal",
          "let (a, b) = [1, 2];\n"
          "std.console.write(a);\n",
          stderr="tuple pattern requires a pair or tuple, got list[int]")

    check("pair type rejects list literal",
          "let p: pair[int, int] = [1, 2];\n"
          "std.console.write(p);\n",
          stderr="pair expects a tuple literal; use (a, b)")

    check("tuple type rejects list literal",
          "let t: tuple[int, int, int] = [1, 2, 3];\n"
          "std.console.write(t);\n",
          stderr="tuple expects a tuple literal; use (a, b)")

    check("tuple parameter rejects list argument",
          "func f((a, b)) { return a + b; }\n"
          "std.console.write(f([1, 2]));\n",
          stderr="expected pair[any, any], got list[int]")

    check("tuple pattern arity mismatch",
          "let (a, b, c) = (1, 2);\n"
          "std.console.write(a);\n",
          stderr="tuple pattern expects 3 element(s), got 2")

    check("single item parenthesis is not a tuple pattern",
          "let (a) = (1, 2);\n"
          "std.console.write(a);\n",
          stderr="syntax error")

    check("tuple pattern rejects rest",
          "let (a, ...) = (1, 2);\n"
          "std.console.write(a);\n",
          stderr="syntax error")

    check("tuple pattern rejects any subject",
          "let x: any = (1, 2);\n"
          "let (a, b) = x;\n"
          "std.console.write(a);\n",
          stderr="tuple pattern requires a pair or tuple, got any")

    check("bare tuple assignment arity mismatch",
          "let a = 1;\n"
          "let b = 2;\n"
          "let c = 3;\n"
          "a, b, c = 1, 2;\n",
          stderr="syntax error: tuple assignment expects 3 values, got 2")

    check("bare tuple assignment rejects single target",
          "let a = 1;\n"
          "a, = (1, 2);\n",
          stderr="syntax error")

    check("bare tuple assignment rejects annotations",
          "let a = 1;\n"
          "let b = 2;\n"
          "a, b: int = (1, 2);\n",
          stderr="syntax error")

    check("bare tuple assignment rejects mixed patterns",
          "let a = 1;\n"
          "let b = 2;\n"
          "let c = 3;\n"
          "a, [b, c] = (1, 2);\n",
          stderr="syntax error")

    check("bare tuple assignment rejects non-tuple subject",
          "let a = 1;\n"
          "let b = 2;\n"
          "a, b = 42;\n",
          stderr="tuple pattern requires a pair or tuple, got int")

    check("bare tuple assignment rejects const target",
          "const a = 1;\n"
          "let b = 2;\n"
          "a, b = 3, 4;\n",
          stderr="cannot assign to constant a")

    check("bare tuple assignment static arity mismatch",
          "func f(): tuple[int, int, int] { return (1, 2, 3); }\n"
          "let a = 0;\n"
          "let b = 0;\n"
          "a, b = f();\n",
          stderr="tuple pattern expects 2 element(s), got 3")

    check("bare tuple assignment runtime arity mismatch",
          "func f(): tuple[int, int, int] { return (1, 2, 3); }\n"
          "let a = 0;\n"
          "let b = 0;\n"
          "a, b = f();\n",
          env=OFF_ENV,
          stderr="destructuring pattern did not match list")

    check("bare tuple assignment at interactive top level without semicolon",
          "let a = 1;\n"
          "let b = 2;\n"
          "a, b = b, a\n"
          "std.console.write_line(str(a) + \" \" + str(b));\n",
          stdout_all=["= (2, 1)", "2 1"])

    check("bare tuple declaration rejects a single target",
          "let x = 1, 2;\n",
          stderr="tuple declaration has 1 target and 2 values")

    check("bare tuple declaration rejects multiple variables",
          "let x = 1, y = 2;\n",
          stderr="',' creates a tuple, not another variable")

    check("tuple pattern rejects list match subject",
          "let m = match [1, 2] { case (x, y) => x * y; };\n"
          "std.console.write(m);\n",
          stderr="tuple pattern requires a pair or tuple, got list[int]")

    check("tuple value is immutable",
          "let a = (1, 2);\n"
          "a[0] = 9;\n",
          stderr="cannot modify an immutable tuple")

    check("typed pair runtime rejects mutable list",
          "let p: pair[int, int] = [1, 2];\n"
          "std.console.write(p);\n",
          stderr="expects pair[int, int], got list",
          env=OFF_ENV)

    check("typed pair runtime rejects wrong arity",
          "let p: pair[int, int] = (1, 2, 3);\n"
          "std.console.write(p);\n",
          stderr="expects pair[int, int], got list",
          env=OFF_ENV)

    check("typed tuple runtime rejects wrong arity",
          "let t: tuple[int, int, int] = (1, 2);\n"
          "std.console.write(t);\n",
          stderr="expects tuple[int, int, int], got list",
          env=OFF_ENV)

    check("typed pair parameter runtime rejects mutable list",
          "func f(p: pair[int, int]) { return p[0] + p[1]; }\n"
          "std.console.write(f([1, 2]));\n",
          stderr="expects pair[int, int], got list",
          env=OFF_ENV)

    check("tuple pattern runtime rejects mutable list",
          "let v = [1, 2];\n"
          "let (a, b) = v;\n"
          "std.console.write(a);\n",
          stderr="destructuring pattern did not match list",
          env=OFF_ENV)

    check("tuple parameter runtime rejects mutable list",
          "func f((a, b)) { return a + b; }\n"
          "std.console.write(f([1, 2]));\n",
          stderr="function parameter does not match its pattern",
          env=OFF_ENV)

    check("tuple match runtime rejects mutable list",
          "let v = [1, 2];\n"
          "let r = match v {\n"
          "  case (a, b) => \"tuple\";\n"
          "  default => \"list\";\n"
          "};\n"
          "std.console.write(r);\n",
          stdout="list",
          env=OFF_ENV)
