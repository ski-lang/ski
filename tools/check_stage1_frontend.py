#!/usr/bin/env python3
"""Minimal stage1 frontend closure check.

Runs ``tools/ski_frontend_stage1.ski`` (seed lexer + parser + typechecker +
codegen + image encoder) to compile Ski sources into standalone ``.skim``
bytecode images, then executes each generated image and verifies its output
matches both the expected value and direct source execution.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from functools import partial
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STAGE1_SOURCE = ROOT / "tools" / "ski_frontend_stage1.ski"

# (name, source, expected stdout)
CASES = [
    (
        "arithmetic_functions",
        '''
func add(a: int, b: int): int {
  return a + b;
}

func mul(a: int, b: int): int {
  return a * b;
}

let base: int = 41;
println(str(add(mul(6, 7), base - 40)));
''',
        "43\n",
    ),
    (
        "control_flow",
        '''
func sum_even(n: int): int {
  let i: int = 0;
  let total: int = 0;
  while (i < n) {
    i += 1;
    if (i % 2 == 0) {
      total += i;
    } else {
      continue;
    }
    if (total > 20) { break; }
  }
  return total;
}

println(str(sum_even(10)));
''',
        "30\n",
    ),
    (
        "globals_short_circuit",
        '''
let counter: int = 0;

func bump(n: int): int {
  counter = counter + n;
  return counter;
}

func check(a: int, b: int): bool {
  return (a > 0 && b > 0) || a == b;
}

func boom(): int {
  println("boom");
  return 1;
}

println(str(bump(4)) + ":" + str(bump(5)) + ":" + str(check(1, 2)));
let zero: int = 0;
if (zero != 0 && boom() == 1) { println("bad"); } else { println("ok"); }
''',
        "4:9:true\nok\n",
    ),
    (
        "recursion",
        '''
func fact(n: int): int {
  if (n <= 1) { return 1; }
  return n * fact(n - 1);
}

println(str(fact(6)));
''',
        "720\n",
    ),
    (
        "collections",
        '''
let xs: list<int> = [3, 1, 2];
let m: dict = {"a": 1, "b": 2};
xs[1] = 7;
m["c"] = 5;
println(str(xs[1]) + ":" + str(xs.length()) + ":" + str(m["b"]) + ":" + str(m["c"]));
''',
        "7:3:2:5\n",
    ),
    (
        "strings_floats_chars",
        '''
let s: string = "a\\nb\\t\\"c\\"";
let f: float = 1.5 + 2.25;
println(str(f) + "|" + s + "|" + str('A'));
''',
        '3.75|a\nb\t"c"|A\n',
    ),
    (
        "shadowed_blocks",
        '''
func pick(flag: bool): int {
  let x: int = 1;
  if (flag) {
    let x: int = 2;
    return x;
  }
  return x;
}

println(str(pick(true)) + ":" + str(pick(false)));
''',
        "2:1\n",
    ),
    (
        "std_console_and_const",
        '''
const step: int = 3;

func total(n: int): int {
  let sum: int = 0;
  let i: int = 0;
  while (i < n) {
    sum = sum + step;
    i = i + 1;
  }
  return sum;
}

std.console.write_line("total=" + str(total(4)));
''',
        "total=12\n",
    ),
    (
        "for_in_loops",
        '''
func sum_pos(xs: list<int>): int {
  let total: int = 0;
  for (let x in xs) {
    if (x < 0) { continue; }
    if (x > 10) { break; }
    total += x;
  }
  return total;
}

let xs: list<int> = [3, -1, 4, 12, 5];
let total: int = 0;
for x in xs {
  total += x;
}
let m: dict = {"a": 1, "b": 2};
let keys: int = 0;
for k, v in m {
  if (v > 1) { keys += v; }
}
let chars: int = 0;
for ch in "abc" {
  chars += 1;
}
println(str(sum_pos(xs)) + ":" + str(total) + ":" + str(keys) + ":" + str(chars));
''',
        "7:23:2:3\n",
    ),
    (
        "for_c_loops",
        '''
let acc: int = 0;
for (let i = 0; i < 6; i += 1) {
  if (i == 2) { continue; }
  if (i == 5) { break; }
  acc += i;
}
let nested: int = 0;
for (let i = 0; i < 3; i = i + 1) {
  for (let x in [1, 2, 3]) {
    if (x == 2) { continue; }
    nested += i * 10 + x;
  }
  let j = 0;
  while (j < 2) { acc += 1; j += 1; }
}
println(str(acc) + ":" + str(nested));
''',
        "14:72\n",
    ),
    (
        "match_bindings_guards",
        '''
func pick(x: int): int {
  return match (x) {
    case 1 => 10;
    case 2 => {
      return 20;
    }
    default => 99;
  };
}

let s: string = "";
let i: int = 0;
while (i < 4) {
  let label: string = match (i) {
    case 0 => "zero";
    case 1 => "one";
    case 3 => {
      break;
    }
    case n if n > 2 => "big";
    default => "other";
  };
  if (s != "") { s += ","; }
  s += label;
  i += 1;
}

let w: int = match (5) {
  case _ => 42;
};
let d: dict = match (1) {
  case 1 => {"ok": true};
  default => {"ok": false};
};
let nested: string = match (1) {
  case 1 => match (2) {
    case 2 => "yes";
    default => "no";
  };
  default => "no";
};
println(str(pick(1)) + ":" + str(pick(2)) + ":" + str(pick(7)) + ":" + s + ":" + str(w) + ":" + str(d["ok"]) + ":" + nested);
''',
        "10:20:99:zero,one,other:42:true:yes\n",
    ),
    (
        "match_literals_statement",
        '''
func classify(v: any): string {
  return match (v) {
    case true => "true";
    case false => "false";
    case null => "null";
    case "a" => "str_a";
    case 'b' => "chr_b";
    case _ => "other";
  };
}

let hits: int = 0;
match (1) {
  case 1 => {
    hits += 2;
  }
  default => {
    hits += 10;
  }
};
println(classify(true) + ":" + classify(false) + ":" + classify(null) + ":" + classify("a") + ":" + classify('b') + ":" + classify(7) + ":" + str(hits));
''',
        "true:false:null:str_a:chr_b:other:2\n",
    ),
    (
        "match_or_range_as",
        '''
func bucket(x: int): string {
  return match (x) {
    case 1..3 => "low";
    case 4 | 5 | 6 => "mid";
    case n if n > 6 => "high:" + str(n);
    default => "none";
  };
}

let s: string = "";
for (let i = 0; i < 9; i += 1) {
  s += bucket(i) + ";";
}
let v: int = match (4) {
  case 2 as two => two * 3;
  case 4 as four => four * 5;
  default => 0;
};
let w: int = match (7) {
  case 1 | 2 | 3 => 1;
  case n => n + 10;
};
println(s + str(v) + ":" + str(w));
''',
        "none;low;low;low;mid;mid;mid;high:7;high:8;20:17\n",
    ),
    (
        "switch_cases_and_control",
        '''
func pick(x: int): int {
  switch (x) {
    case 1 => return 10;
    case 2, 3 => return 23;
    default => return 99;
  }
}

let out: string = "";
let i: int = 0;
while (i < 5) {
  switch (i) {
    case 0 => out += "z";
    case 1, 2 => {
      out += "m";
    }
    case 3 => break;
    default => out += "d";
  }
  i += 1;
}

let cont: string = "";
for (let j = 0; j < 4; j += 1) {
  switch (j) {
    case 1 => continue;
    case 2 => {
      cont += "X";
      break;
    }
    default => cont += str(j);
  }
  cont += ".";
}

let nested: string = "";
switch (1) {
  case 1 => switch ("a") {
    case "a" => nested = "ok";
    default => nested = "bad";
  }
  default => nested = "bad";
}

let emptyhits: int = 0;
switch (1) {
  case 1 => {}
}
switch (2) {
  case 1 => ;
}
let boolout: string = "";
switch (true) {
  case false => boolout = "bad";
  case true => boolout = "true";
}
switch (null) {
  case null => boolout += ":null";
}
let label: string = "";
switch (7) {
  case 7 => label = "no-default";
}
println(str(pick(1)) + ":" + str(pick(3)) + ":" + str(pick(7)) + ":" + out + ":" + str(i) + ":" + cont + ":" + nested + ":" + str(emptyhits) + ":" + boolout + ":" + label);
''',
        "10:23:99:zmmd:5:0.X.3.:ok:0:true:null:no-default\n",
    ),
    (
        "lambdas_and_captures",
        '''
func make_adder(n: int) {
  return func(x: int) {
    return x + n;
  };
}
func apply(f, x: int): int {
  return f(x);
}
let add5 = make_adder(5);
let k: int = 10;
let bump = func(x: int) {
  k += x;
  return k;
};
let f2 = func(x) {
  return x * 2;
};
let r = apply(func(y: int) { return y * 3; }, 7);
println(str(add5(3)) + ":" + str(bump(2)) + ":" + str(bump(3)) + ":" + str(k) + ":" + str(f2(4)) + ":" + str(r));
''',
        "8:12:15:15:8:21\n",
    ),
    (
        "compound_assign_and_incdec",
        '''
let a: int = 17;
a %= 5;
a &= 7;
a |= 8;
a ^= 3;
a <<= 2;
a >>= 1;
let b: int = 5;
let c: int = b++;
let d: int = ++b;
let e: int = b--;
let f: int = --b;
let sum: int = 0;
for (let i = 0; i < 4; i++) {
  sum += i;
}
let dec: int = 3;
let r1: int = dec--;
let r2: int = --dec;
println(str(a) + ":" + str(b) + ":" + str(c) + ":" + str(d) + ":" + str(e) + ":" + str(f) + ":" + str(sum) + ":" + str(r1) + ":" + str(r2) + ":" + str(dec));
''',
        "18:5:5:7:7:5:6:3:1:1\n",
    ),
    (
        "struct_fields_basic",
        '''
struct Point {
  x: int;
  y: int;
}
func make(px: int, py: int): Point {
  return Point { x: px, y: py };
}
let p: Point = make(3, 4);
let q = Point { x: p.x + 5, y: p.y * 2 };
println(str(p.x) + ":" + str(q.x) + ":" + str(q.y) + ":" + str(make(4, 5).y));
''',
        "3:8:8:5\n",
    ),
    (
        "struct_impl_methods",
        '''
struct Point {
  x: int;
  y: int;
}
impl Point {
  func sum(self, z: int): int {
    return self.x + self.y + z;
  }
  func scaled(self): int {
    return self.x * 10 + self.y;
  }
}
let p = Point { x: 3, y: 4 };
let q = Point { x: 5, y: 6 };
println(str(p.sum(10)) + ":" + str(q.scaled()) + ":" + str(p.x + q.y));
''',
        "17:56:9\n",
    ),
    (
        "enum_variants_fields",
        '''
enum Color {
  Red;
  Blue;
}
enum Option {
  None;
  Some { value: int; }
}
let c = Color.Red;
let s = Option.Some { value: 42 };
let n = Option.None;
println(str(c) + ":" + str(s) + ":" + str(n) + ":" + str(s.value));
''',
        "Color.Red:Option.Some { value: 42 }:Option.None:42\n",
    ),
    (
        "struct_enum_defaults",
        '''
struct Config {
  host: string = "localhost";
  port: int = 80;
}
enum Mode {
  Fast;
  Slow { level: int = 3; }
}
let a = Config { };
let b = Config { port: 90 };
let m = Mode.Slow { };
println(str(a.host) + ":" + str(a.port) + ":" + str(b.host) + ":" + str(b.port) + ":" + str(m.level));
''',
        "localhost:80:localhost:90:3\n",
    ),
    (
        "ternary_bitwise",
        '''
let a: int = 5;
let b: int = 3;
let andv: int = a & b;
let orv: int = a | b;
let xorv: int = a ^ b;
let shl: int = a << 2;
let shr: int = a >> 1;
let inv: int = ~a;
let flag: bool = (a > 0) ? true : false;
let pick: string = (b == 3) ? "yes" : "no";
let nested: int = (a < 0) ? 1 : (b > 0) ? 2 : 3;
let prec: int = 1 + 2 << 1;
let mixed: int = 6 & 3 | 8 ^ 1;
let cond: int = a > b ? 10 : 20;
println(str(andv) + ":" + str(orv) + ":" + str(xorv) + ":" + str(shl) + ":" + str(shr) + ":" + str(inv) + ":" + str(flag) + ":" + pick + ":" + str(nested) + ":" + str(prec) + ":" + str(mixed) + ":" + str(cond));
''',
        "1:7:6:20:2:-6:true:yes:2:6:11:10\n",
    ),
    (
        "field_assign_compound",
        '''
struct Item {
  n: int;
  label: string;
}
let g = Item { n: 1, label: "g" };
func bump(it: Item, d: int): int {
  it.n += d;
  it.n *= 2;
  return it.n;
}
g.n = 4;
g.n += 6;
g.label += "row";
let local = Item { n: 3, label: "L" };
local.n -= 1;
let made = bump(local, 5);
let local_now = local.n;
g.n++;
let old_g = g.n--;
println(str(g.n) + ":" + g.label + ":" + str(local_now) + ":" + str(made) + ":" + str(old_g));
''',
        "10:grow:2:14:11\n",
    ),
    (
        "mixed_index_member_incdec",
        '''
struct Cell { v: int; }
struct Grid { cells: list<Cell>; lookup: dict; }
let grid = Grid { cells: [Cell { v: 1 }, Cell { v: 2 }], lookup: {"a": [10, 20], "b": [30]} };
let xs: list<int> = [3, 4, 5, 6, 7, 8, 9, 10, 11, 12];
xs[0] += 2;
xs[1] -= 1;
xs[2] *= 3;
xs[3] /= 2;
xs[4] %= 5;
xs[5] &= 14;
xs[6] |= 4;
xs[7] ^= 6;
xs[8] <<= 2;
xs[9] >>= 2;
grid.cells[0].v = 11;
grid.cells[1].v += 8;
grid.lookup["a"][1] *= 3;
grid.lookup["b"][0] -= 7;
grid.cells[0].v++;
let post1 = grid.cells[1].v++;
let pre1 = --grid.cells[0].v;
let post2 = xs[0]--;
println(str(xs[0]) + "," + str(xs[1]) + "," + str(xs[2]) + "," + str(xs[3]) + "," + str(xs[4]));
println(str(xs[5]) + "," + str(xs[6]) + "," + str(xs[7]) + "," + str(xs[8]) + "," + str(xs[9]));
println(str(grid.cells[0].v) + ":" + str(grid.cells[1].v) + ":" + str(grid.lookup["a"][1]) + ":" + str(grid.lookup["b"][0]));
println(str(post1) + ":" + str(pre1) + ":" + str(post2));
''',
        "4,3,15,3,2\n8,13,12,44,3\n11:11:60:23\n10:11:5\n",
    ),
    (
        "place_upvalue_and_index_keys",
        '''
struct Acc { total: int; }
func make_counter(start: int) {
  let box = Acc { total: start };
  return func(step: int) {
    box.total += step;
    ++box.total;
    return box.total;
  };
}
func fill(m: dict, keys: list<string>, delta: int): int {
  let i = 0;
  while (i < keys.length()) {
    m[keys[i]] += delta;
    i++;
  }
  m[keys[0]] *= 2;
  return m[keys[0]] * 100 + m[keys[1]];
}
let next = make_counter(4);
let r1 = next(3);
let r2 = next(5);
let m = {"a": 1, "b": 10};
let f1 = fill(m, ["a", "b"], 4);
let xs: list<int> = [10, 20, 30];
let idx = 0;
xs[idx + 1] += xs[idx];
println(str(r1) + ":" + str(r2) + ":" + str(f1) + ":" + str(m["b"]) + ":" + str(xs[1]));
''',
        "8:14:1014:10:30\n",
    ),
    (
        "struct_inline_methods",
        '''
struct Point {
  x: int = 1;
  y: int = 2;
  func sum(self): int {
    return self.x + self.y;
  }
  func scaled(self, k: int): int {
    return self.sum() * k;
  }
}
impl Point {
  func hypot2(self): int {
    return self.x * self.x + self.y * self.y;
  }
  func label(self): string {
    return "(" + str(self.x) + "," + str(self.y) + ")";
  }
}
func make(x: int, y: int): Point {
  return Point { x: x, y: y };
}
let p = Point { x: 3 };
let q = make(2, 5);
println(str(p.sum()) + ":" + str(p.scaled(4)) + ":" + str(p.hypot2()) + ":" + p.label());
println(str(q.sum()) + ":" + str(q.hypot2()) + ":" + str(make(4, 5).scaled(3)));
''',
        "5:20:13:(3,2)\n7:29:27\n",
    ),
    (
        "enum_impl_methods",
        '''
enum Shape {
  Circle { r: int; };
  Square { r: int; };
}
impl Shape {
  func area2(self): int {
    return self.r * self.r;
  }
  func ring(self, k: int): int {
    return self.area2() * k;
  }
  func describe(self): string {
    return "r=" + str(self.r) + ":a2=" + str(self.area2());
  }
}
let c = Shape.Circle { r: 5 };
let sq = Shape.Square { r: 3 };
func score(s: Shape): int {
  return s.ring(2) + s.area2();
}
println(str(c.area2()) + ":" + str(c.ring(3)) + ":" + str(sq.area2()));
println(c.describe() + ":" + sq.describe() + ":" + str(score(sq)));
let c2 = Shape.Circle { r: 4 };
println(c2.describe());
''',
        "25:75:9\nr=5:a2=25:r=3:a2=9:27\nr=4:a2=16\n",
    ),
    (
        "struct_method_chaining",
        '''
struct Counter {
  n: int = 0;
  tag: string = "c";
  func inc(self): Counter {
    return Counter { n: self.n + 1, tag: self.tag };
  }
  func add(self, k: int): Counter {
    return Counter { n: self.n + k, tag: self.tag + "!" };
  }
}
impl Counter {
  func value(self): int { return self.n; }
}
let c = Counter { };
let c2 = c.inc().add(4).inc();
println(str(c.value()) + ":" + str(c2.value()) + ":" + c2.tag + ":" + str(c2.inc().value()));
''',
        "0:6:c!:7\n",
    ),
    (
        "match_enum_variants_structs",
        '''
enum Shape { Circle { r: int; }; Rect { w: int; h: int; }; Empty; }
struct Point { x: int; y: int; z: int; }
struct Line { a: Point; b: Point; }

func describe(s: Shape): string {
  return match (s) {
    case Shape.Circle { r: r } if r > 10 => "big " + str(r);
    case Shape.Circle { r: r } => "circle " + str(r);
    case Shape.Rect { w: w, h: h } => "rect " + str(w * h);
    case Shape.Empty => "empty";
  };
}

let p = Point { x: 1, y: 2, z: 9 };
let l = Line { a: Point { x: 1, y: 2, z: 3 }, b: Point { x: 4, y: 5, z: 6 } };
let nested = match (l) {
  case Line { a: Point { x: ax, ... }, b: Point { y: 5, ... } } => ax + 5;
  default => 0;
};
let partial = match (p) {
  case Point { x: a, y: 9 } => a;
  case Point { x: a, ... } => a * 10;
  default => -1;
};
let restp = match (p) {
  case Point { x: a, ...rest } => a + rest["y"] + rest["z"];
  default => 0;
};
let runnamed = match (p) {
  case Point { x: a, ... } => a * 100;
  default => 0;
};
println(describe(Shape.Circle { r: 12 }) + "|" + describe(Shape.Circle { r: 3 }) + "|" + describe(Shape.Rect { w: 4, h: 5 }) + "|" + describe(Shape.Empty));
println(str(nested) + ":" + str(partial) + ":" + str(restp) + ":" + str(runnamed));
''',
        "big 12|circle 3|rect 20|empty\n6:10:12:100\n",
    ),
    (
        "match_list_tuple_dict_patterns",
        '''
let xs = [1, 2, 3, 4];
let l1 = match (xs) {
  case [1, b, ...rest] => b + rest.length() + rest[1];
  default => 0;
};
let l2 = match ([7]) {
  case [1, b, ...rest] => 1;
  default => 42;
};
let l3 = match (xs) {
  case [a, ...] => a;
  default => 0;
};
let t = (3, 4);
let t1 = match (t) {
  case (a, b) => a * b;
  default => 0;
};
let t2 = match (()) {
  case () => 5;
  default => 0;
};
let d = {"a": 1, "b": 2, "c": 3};
let d1 = match (d) {
  case {a: x, ...rest} => str(x) + ":" + str(rest.length()) + ":" + str(rest["b"]);
  default => "no";
};
let d2 = match (d) {
  case {"b": v, "a": u, ...} => u + v;
  default => 0;
};
let d3 = match (d) {
  case {a, b} => a * 10 + b;
  default => 0;
};
let d4 = match ({"a b": 5, "c": 6}) {
  case {"a b": v, ...rest} => v + rest.length();
  default => 0;
};
println(str(l1) + ":" + str(l2) + ":" + str(l3) + ":" + str(t1) + ":" + str(t2));
println(d1 + ":" + str(d2) + ":" + str(d3) + ":" + str(d4));
''',
        "8:42:1:12:5\n1:2:2:3:12:6\n",
    ),
    (
        "match_type_and_combinators",
        '''
struct Point { x: int; }
enum E { B { x: int; }; C { y: int; }; A; }
func kind(v: any): string {
  return match (v) {
    case is int as n => "int:" + str(n);
    case is string => "str";
    case is Point as p => "pt:" + str(p.x);
    case is float => "float";
    case is bool => "bool";
    case is null => "null";
    case is list => "list";
    case is dict => "dict";
    default => "other";
  };
}
let vals = [1, "two", Point { x: 3 }, 4.5, true, null, [1], {"k": 1}];
let i = 0;
let parts: string = "";
while (i < vals.length()) {
  if (i > 0) { parts += ","; }
  parts += kind(vals[i]);
  i += 1;
}
println(parts);
let nope = match (5) {
  case is Nope => "bad";
  case _ => "nope";
};
let neg = match (-3) {
  case -5 .. -1 as n => "neg:" + str(n);
  default => "other";
};
let eq = match (4) {
  case == 1 => "one";
  case == 4 => "four";
  case _ => "other";
};
let comb = match (E.C { y: 7 }) {
  case E.B { x: v } | E.C { y: v } => v * 2;
  case E.A => 0;
};
let whole = match ([3, 4]) {
  case [a, b] as w => a + b + w.length();
  default => 0;
};
let guard_fall = match (5) {
  case n if n > 10 => 1;
  case n if n > 3 => n * 2;
  default => 0;
};
println(kind(Point { x: 7 }) + "|" + nope);
println(neg + "|" + eq + "|" + str(comb) + "|" + str(whole) + "|" + str(guard_fall));
''',
        "int:1,str,pt:3,float,bool,null,list,dict\npt:7|nope\nneg:-3|four|14|9|10\n",
    ),
    (
        "match_value_and_composite_types",
        '''
const IDLE = "idle";
const LIMIT = 7;
enum E { A; B; }
let v1 = match (IDLE) { case == IDLE => "idle"; default => "no"; };
let v2 = match (LIMIT) { case == LIMIT => "limit"; default => "no"; };
let v3 = match (E.A) { case == E.A => "a"; default => "no"; };
let v4 = match (E.B) { case == E.A => "a"; default => "no"; };
println(v1 + ":" + v2 + ":" + v3 + ":" + v4);
let p1 = match ([1, 2]) { case is list<int> => "l"; default => "no"; };
let p2 = match (["a"]) { case is list<int> => "l"; default => "no"; };
let p3 = match (1) { case is int | string => "u"; default => "no"; };
let p4 = match (1) { case is int & number => "i"; default => "no"; };
let p5 = match (1.5) { case is int & number => "i"; default => "no"; };
let p6 = match ((1, "x")) { case is tuple<int, string> => "t"; default => "no"; };
println(p1 + ":" + p2 + ":" + p3 + ":" + p4 + ":" + p5 + ":" + p6);
''',
        "idle:limit:a:no\nl:l:u:i:no:t\n",
    ),
    (
        "generic_functions_basic",
        '''
func identity<T any>(x: T): T { return x; }
func choose<T any, U any>(a: T, b: U): T { return a; }
func limited<T int | string>(x: T): T { return x; }
func make_list<T = int>(): list<T> { return []; }
func add_one<T>(x: T) { return x + 1; }
let a = identity(1);
let b = identity<string>("x");
let c = limited<string>("y");
let d = choose<int, string>(1, "s");
let xs: list<int> = make_list();
let e = add_one(4);
println(str(a) + ":" + identity("hi") + ":" + b + ":" + c + ":" + str(d) + ":" + str(xs.length()) + ":" + str(e));
''',
        "1:hi:x:y:1:0:5\n",
    ),
    (
        "generic_structs_and_enums",
        '''
struct Box<T any> {
  value: T;
  func get(self): T { return self.value; }
}
struct Pair<A any, B any> { first: A; second: B; }
enum Option<T any> { None; Some { value: T; } }
func unwrap_int(x: Box<int>): int { return x.value; }
let a = Box<int> { value: 3 };
let b: Box<string> = Box { value: "x" };
let n: int = a.get();
let p: Pair<int, string> = Pair { first: 1, second: "s" };
let o = Option<int>.Some { value: 7 };
let n2 = Option<int>.None;
let v = match (o) { case Option.Some { value } => value; case Option.None => 0; };
println(str(a.value) + ":" + str(b.value) + ":" + str(n) + ":" + str(p.first) + p.second + ":" + str(v) + ":" + str(unwrap_int(a)));
''',
        "3:x:3:1s:7:3\n",
    ),
    (
        "generic_deep_substitution",
        '''
struct Box<T any> {
  value: T;
  func get(self): T { return self.value; }
  func echo(self, v: T): T { return v; }
}
struct Pair<A any, B any> { first: A; second: B; }
enum Option<T any> { None; Some { value: T; } }
proto Keyed<K any> { func key(self): K; }
struct Item { id: int; func key(self): int { return self.id; } }
func get_key(x: Keyed<int>): int { return x.key(); }
func label_key(x: Keyed<int>): string { return "k=" + str(x.key()); }
let a = Box<int> { value: 3 };
let b = Box<string> { value: "hi" };
let p = Pair<int, string> { first: 1, second: "x" };
let o = Option<int>.Some { value: 7 };
let n: int = a.get();
let e: int = a.echo(9);
let s: string = b.get();
let t: string = p.second;
let k: int = get_key(Item { id: 5 });
let l: string = label_key(Item { id: 6 });
let v = match (o) { case Option.Some { value } => value; case Option.None => 0; };
println(str(n) + ":" + str(e) + ":" + s + ":" + t + ":" + str(k) + ":" + l + ":" + str(v));
''',
        "3:9:hi:x:5:k=6:7\n",
    ),
    (
        "generic_proto_structural_dispatch",
        '''
proto Keyed<K any> {
  func key(self): K;
}
proto Mapper<A any, B any> {
  func map(self, x: A): B;
  func identity(self, x: A): A { return x; }
}
struct Item {
  id: int;
  func key(self): int { return self.id; }
  func map(self, x: string): string { return x + "!"; }
}
func get_key(x: Keyed<int>): int { return x.key(); }
func run_map(m: Mapper<string, string>, x: string): string { return m.map(x); }
func run_ident(m: Mapper<string, string>, x: string): string {
  return m.identity(x);
}
let it = Item { id: 7 };
println(str(get_key(it)));
println(run_map(it, "a"));
println(run_ident(it, "b"));
println(str(it.key()) + ":" + it.map("c"));
''',
        "7\na!\nb\n7:c!\n",
    ),
    (
        "generic_constraints_and_inference",
        '''
proto Drawable { func draw(self): string; }
proto Tagged { func tag(self): string; }
struct P { func draw(self): string { return "p"; } }
struct DoubleP {
  func draw(self): string { return "d"; }
  func tag(self): string { return "t"; }
}
struct Limited<T int | string> { value: T; }
func identity<T any>(x: T): T { return x; }
func choose<T any, U any>(a: T, b: U): T { return a; }
func limited<T int | string>(x: T): T { return x; }
func both<T Drawable & Tagged>(x: T): T { return x; }
func render<T Drawable>(x: T): T { return x; }
let a: int = identity(7);
let b: string = identity("ok");
let c: int = limited(3);
let d: string = limited("x");
let c2: int = limited<int>(4);
let e: P = render(P {});
let dp: DoubleP = both(DoubleP {});
let g = choose(1, "z");
let h: string = choose<string, int>("q", 1);
let x = Limited<int> { value: 2 };
let xs: list<int> = identity([1, 2]);
println(str(a) + ":" + b + ":" + str(c) + ":" + d + ":" + str(c2) + ":" + e.draw() + ":" + dp.tag() + ":" + str(g) + ":" + h + ":" + str(x.value) + ":" + str(xs[1]));
''',
        "7:ok:3:x:4:p:t:1:q:2:2\n",
    ),
    (
        "launch_await_wait_tasks",
        '''
func double_it(n: int): int {
  return n * 2;
}
func add_async(a: int, b: int): int {
  return a + b;
}
struct Box {
  value: int;
  func get(self): int { return self.value; }
}
func make_box(x: int): Box { return Box { value: x }; }
let t: task<int> = launch double_it(21);
let a: int = t.wait();
let b: int = await add_async(20, 22);
let c: int = std.task.wait!(launch double_it(7));
let d: int = wait!(launch double_it(8));
let t2 = launch double_it(4);
let e: int = wait! t2;
let t3 = launch double_it(5);
let f: int = std.task.wait! t3;
let mt = launch make_box(13).get();
let g: int = mt.wait();
let h: int = await make_box(11).value;
let i: int = await make_box(12).get();
let j: int = (launch double_it(6)).wait();
let k = launch double_it(9);
let det = k.detach();
let l: int = det.wait();
let m = launch double_it(10);
let try_res = m.try_wait();
let n: int = std.task.wait(launch double_it(11));
let typed: task<string> = launch str(23);
let s: string = await str(24);
let trace: string = "";
func trace_task(x: int): int {
  trace += str(x);
  return x;
}
let p1 = launch trace_task(1);
let p2 = launch trace_task(2);
let r1: int = p1.wait();
let r2: int = p2.wait();
println(str(a) + ":" + str(b) + ":" + str(c) + ":" + str(d) + ":" + str(e) + ":" + str(f) + ":" + str(g) + ":" + str(h) + ":" + str(i) + ":" + str(j) + ":" + str(l) + ":" + str(try_res) + ":" + str(n) + ":" + typed.wait() + ":" + s + ":" + trace + ":" + str(r1 + r2));
''',
        "42:42:14:16:8:10:13:11:12:12:18:ok(20):22:23:24:12:3\n",
    ),
    (
        "defer_order_scope_capture",
        '''
let log: string = "";
func mark(s: string): int {
  log += s;
  return 0;
}
func ordered() {
  defer mark("a");
  defer mark("b");
  mark("x");
}
func with_return(): int {
  defer mark("r");
  return 7;
}
func scoped() {
  defer mark("o");
  {
    defer mark("i");
    mark("m");
  }
  mark("p");
}
func captures_param(x: int) {
  defer mark("p" + str(x));
  x += 1;
  mark("b");
}
func shadow() {
  let x = 1;
  {
    let x = 2;
    defer mark("s" + str(x));
  }
  defer mark("t" + str(x));
}
func lambda_inside() {
  let x = 5;
  defer mark("l" + str(func() { return x; }()));
  x = 7;
}
func loop_test() {
  for (let i = 0; i < 4; i += 1) {
    defer mark("d" + str(i));
    if (i == 1) { continue; }
    if (i == 3) { break; }
    mark("b" + str(i));
  }
}
func outer() {
  let x = 10;
  let f = func() {
    defer mark("m" + str(x));
    x += 1;
  };
  f();
  f();
  mark("x" + str(x));
}
struct C {
  n: int;
  func show(self): int {
    defer mark("e" + str(self.n));
    return self.n;
  }
}
ordered();
let rv = with_return();
scoped();
captures_param(3);
shadow();
lambda_inside();
loop_test();
outer();
let c = C { n: 4 };
let cv = c.show();
println(str(rv) + ":" + str(cv) + ":" + log);
''',
        "7:4:xbarmipobp4s2t1l7b0d0d1b2d2d3m11m12x12e4\n",
    ),
    (
        "let_const_destructuring",
        '''
struct P { x: int; y: int; }
let [a, b, ...tail] = [1, 2, 3, 4];
println(str(a) + ":" + str(b) + ":" + str(tail.length()) + ":" + str(tail[0]));
a = 10;
const [c, d] = [5, 6];
let P { x: px, y: py } = P { x: 7, y: 8 };
let {"k": kv, ...restd} = {"k": 11, "j": 12};
let (p, q) = (13, 14);
let (u,) = (15,);
let () = ();
let nested = [P { x: 1, y: 2 }, P { x: 3, y: 4 }];
let [P { x: fx, ... }, second] = nested;
let sc = P { x: 30, y: 40 };
let P { x: sx, y: sy } = sc;
let [gx, gy] = [3, 4];
func read_global(): int { return gx * 10 + gy; }
func split(pair_val): int {
  let [m, n] = pair_val;
  m += 3;
  n = n * 2;
  return m + n;
}
func loop_destructure(): int {
  let total = 0;
  let i = 0;
  while (i < 3) {
    let [x, y] = [i, i + 1];
    total += x + y;
    i += 1;
  }
  return total;
}
println(str(a + b) + ":" + str(c * d) + ":" + str(px + py) + ":" + str(kv) + ":" + str(restd["j"]) + ":" + str(p + q) + ":" + str(u) + ":" + str(fx + second.x) + ":" + str(sx + sy));
println(str(read_global()) + ":" + str(split([1, 2])) + ":" + str(loop_destructure()));
''',
        "1:2:2:3\n12:30:15:11:12:27:15:4:70\n34:8:9\n",
    ),
    (
        "match_control_flow_and_lambda",
        '''
let x = 100;
let r = match ([1, 2]) {
  case [x, y] => {
    let x = 50;
    x + y;
  }
  default => 0;
};
println(x + r);
let s = 0;
for (let i = 0; i < 6; i += 1) {
  match (i) {
    case 2 => continue;
    case 4 => break;
    case n if n > 2 => s += 100;
    default => s += 0;
  };
  s += 1;
}
println(s);
func first_over(xs, lim: int): int {
  return match (xs) {
    case [a, b, ...] if a > lim => return a;
    case [a, ...] => return a;
    default => -1;
  };
}
let f = func(v) {
  return match (v) {
    case [a, b] => a + b;
    case n if n > 10 => n;
    default => 0;
  };
};
let nested = match (1) {
  case 1 => match (2) {
    case 2 => "yes";
    default => "no";
  };
  default => "no";
};
println(str(first_over([9, 8, 7], 5)) + ":" + str(first_over([1, 2], 5)) + ":" + str(first_over([], 5)));
println(str(f([1, 2])) + ":" + str(f(20)) + ":" + str(f(3)) + ":" + nested);
''',
        "152\n103\n9:1:-1\n3:20:0:yes\n",
    ),
    (
        "for_pattern_destructuring",
        '''
func make_pairs() { return [(1, "a"), (2, "b")]; }
func make_triples() { return [(1, true, "x"), (2, false, "y")]; }
func collect(): string {
  let out = "";
  for (a, b) in make_pairs() { out += str(a) + ":" + b + ";"; }
  for a, b in make_pairs() { out += str(a) + ":" + b + ";"; }
  for a, b, c in make_triples() {
    out += str(a) + ":" + str(b) + ":" + c + ";";
  }
  for (a, b, c, d) in [(1, 2, 3, 4)] {
    out += str(a + b + c + d) + ";";
  }
  for (a, _, c) in [(7, 8, 9)] {
    out += str(a) + ":" + str(c) + ";";
  }
  for k, v in {"x": 10, "y": 20} {
    out += k + "=" + str(v) + ";";
  }
  return out;
}
let dm: dict = {"p": 3, "q": 4};
let sum = 0;
for k, v in dm {
  if (k == "p") { sum += v; } else { sum += v * 10; }
}
println(collect());
println(str(sum));
''',
        "1:a;2:b;1:a;2:b;1:true:x;2:false:y;10;7:9;x=10;y=20;\n43\n",
    ),
    (
        "multi_target_destructure",
        '''
func pair_values(x, y) { return (x, y); }
let a, b = 1, 2;
const c, d = (3, 4);
let p, q = pair_values(5, 6);
println(str(a) + ":" + str(b) + ":" + str(c * d) + ":" + str(p) + ":" + str(q));
let x = 10;
let y = 20;
x, y = y, x;
println(str(x) + ":" + str(y));
let i = 0;
let j = 9;
let k = 0;
i, _, k = (1, 2, 3);
println(str(i) + ":" + str(j) + ":" + str(k));
func fib_loop(): string {
  let f = 0;
  let g = 1;
  for (let n = 0; n < 6; n++) f, g = g, f + g;
  return str(f) + ":" + str(g);
}
func swap_args(): string {
  let u = 1;
  let v = 2;
  let w = 3;
  u, v, w = (w + 1, u + 2, v + 3);
  return str(u) + ":" + str(v) + ":" + str(w);
}
println(fib_loop());
println(swap_args());
''',
        "1:2:12:5:6\n20:10\n1:9:3\n8:13\n4:3:5\n",
    ),
    (
        "byte_ascii_literals",
        '''
let a = b'A';
let esc = [b'\\n', b'\\t', b'\\r', b'\\0', b'\\\\', b'\\'', b'"'];
let vals = "";
let i = 0;
while (i < esc.length()) {
  if (i > 0) { vals += ","; }
  vals += str(int(esc[i]));
  i += 1;
}
println(str(int(a)) + ":" + std.type.kind_of(a) + ":" + vals);
let data = std.bytes.from_hex("2f0930ff");
let out = "";
let j = 0;
while (j < data.length()) {
  let kind = match (data[j]) {
    case b'/' => "slash";
    case b'\\t' => "tab";
    case b'0' => "digit";
    case b'~' => "tilde";
    default => "other";
  };
  out += kind + ";";
  j += 1;
}
println(out);
let x = b'0';
let ro = "";
switch (x) {
  case b'0' => ro = "zero";
  default => ro = "no";
}
println(ro);
let eq = match (b'A') {
  case == b'A' => "eq";
  default => "no";
};
println(eq);
println(str(byte(65) == a));
let c: char = b'A';
let nlch: char = b'\\n';
func takes_char(ch: char): char { return ch; }
let rc: char = takes_char(b'B');
struct CharLitS { ch: char; }
let sc = CharLitS { ch: b'C' };
func ret_char(): char { return b'D'; }
let rd: char = ret_char();
let c2: char = 'x';
c2 = b'E';
let lc: list<char> = [b'F', b'G'];
println(str(c) + ":" + std.type.kind_of(c) + ":" + str(int(nlch)) + ":" + str(rc) + ":" + str(sc.ch) + ":" + str(rd) + ":" + str(c2) + ":" + str(lc[1]));
println(str(int(char(byte(0)))) + ":" + str(int(char(byte(127)))));
''',
        "65:byte:10,9,13,0,92,39,34\nslash;tab;digit;other;\nzero\neq\ntrue\nA:char:10:B:C:D:E:G\n0:127\n",
    ),
    (
        "inout_self_methods",
        '''
struct Counter {
  n: int = 0;
  func bump(&self, d: int) { self.n += d; }
  func add_and_get(&self, d: int): int {
    self.bump(d);
    return self.n;
  }
}
impl Counter {
  func inc(&self) { self.n += 1; }
  func label(&self): string { return "n=" + str(self.n); }
}
struct Box { c: Counter; }
func use_copy(c: Counter): int {
  c.inc();
  return c.n;
}
let c = Counter { n: 5 };
println(str(c.n));
c.bump(3);
println(str(c.n));
println(str(c.add_and_get(2)));
println(str(c.n));
println(c.label());
let arr = [Counter { n: 1 }];
arr[0].inc();
println(str(arr[0].n));
let box = Box { c: Counter { n: 7 } };
box.c.inc();
println(str(box.c.n));
println(str(use_copy(c)) + ":" + str(c.n));
c.inc();
println(str(c.n));
''',
        "5\n8\n10\n10\nn=10\n2\n8\n11:10\n11\n",
    ),
    (
        "struct_constructors",
        '''
struct Point {
  x: float;
  func new(x: float) { return Point { x: x }; }
  func shifted(self, d: float): Point {
    return Point.new(self.x + d);
  }
}
impl Point {
  func scale(&self, k: float): Point {
    return Point(self.x * k);
  }
}
struct Holder { p: Point; }
struct Pair { a: int; b: int; }
impl Pair {
  func new(a: int, b: int) { return Pair { a: a, b: b }; }
}
let a = Point.new(1.5);
let b = Point(2.5);
let c = a.shifted(2.0);
let d = c.scale(3.0);
let t = Point.new(3.0).shifted(1.0);
let e = t.scale(2.0);
let holder = Holder { p: Point(4.0) };
let p1 = Pair(3, 4);
let p2 = Pair.new(5, 6);
println(str(a.x) + ":" + str(b.x) + ":" + str(c.x) + ":" + str(d.x) + ":" + str(e.x) + ":" + str(holder.p.x));
println(str(p1.a + p1.b) + ":" + str(p2.a * p2.b));
''',
        "1.5:2.5:3.5:10.5:8.0:4.0\n7:30\n",
    ),
    (
        "proto_structural_dispatch",
        '''
proto Drawable { func draw(self): string; }
proto Greeter {
  func name(self): string;
  func greet(self): string { return "hi " + self.name(); }
}
proto CounterP { func bump(&self, d: int): int; }
struct Point {
  x: int;
  y: int;
  func draw(self): string { return "P(" + str(self.x) + "," + str(self.y) + ")"; }
  func name(self): string { return "pt"; }
  func bump(&self, d: int): int { self.x += d; return self.x; }
}
impl Point {
  func label(&self): string { return self.name() + ":" + self.greet(); }
}
enum Shape { Circle { r: int; }; Square { r: int; } }
impl Shape {
  func draw(self): string {
    return match (self) {
      case Shape.Circle { r: r } => "C" + str(r);
      case Shape.Square { r: r } => "S" + str(r);
    };
  }
}
func render(d: Drawable): string { return d.draw(); }
func use_counter(c: CounterP): int { return c.bump(2); }
func use_greeter(g: Greeter): string { return g.greet(); }
let p = Point { x: 1, y: 2 };
println(render(p));
println(p.greet() + ":" + p.label());
println(use_greeter(p));
let c = Point { x: 3, y: 4 };
println(str(use_counter(c)));
println(str(p.x));
let q = Point { x: 5, y: 6 };
let f = q;
println(str(f.bump(1)) + ":" + str(f.x));
let s = Shape.Circle { r: 7 };
println(render(s));
''',
        "P(1,2)\nhi pt:pt:hi pt\nhi pt\n5\n1\n6:6\nC7\n",
    ),
    (
        "proto_typed_signatures",
        '''
proto Adder {
  func add(self, d: int): int;
  func sum(self, xs: list<int>): int;
}
struct Acc {
  base: int;
  func add(self, d: int): int { return self.base + d; }
  func sum(self, xs: list<int>): int {
    let t = self.base;
    let i = 0;
    while (i < xs.length()) { t += xs[i]; i += 1; }
    return t;
  }
}
func run(a: Adder): string {
  return str(a.add(4)) + ":" + str(a.sum([1, 2, 3]));
}
let acc = Acc { base: 10 };
println(run(acc));
println(str(acc.add(5)));
''',
        "14:16\n15\n",
    ),
    (
        "variadic_spread_calls",
        '''
func total(...nums: int): int {
  let s = 0;
  for (let n in nums) { s += n; }
  return s;
}
func pair(a: int, ...rest: string): string {
  return str(a) + ":" + str(rest.length()) + ":" + rest[0];
}
func fwd(xs: list<int>): int { return total(...xs); }
func first<T>(...xs: T): T { return xs[0]; }
let xs = [1, 2, 3];
let make = func(a: int, ...rest: int): int {
  return a + total(...rest);
};
println(str(total()) + ":" + str(total(...xs)) + ":" + str(total(0, ...xs, 4)));
println(str(fwd(xs)) + ":" + str(make(10, 2, 3)) + ":" + pair(7, "a", "b"));
println(str(first(9, 8, 7)) + ":" + str(first<int>(6, 5)));
''',
        "0:6:10\n6:15:7:2:a\n9:6\n",
    ),
    (
        "variadic_spread_methods",
        '''
func sum(...xs: int): int {
  let s = 0;
  for (let x in xs) { s += x; }
  return s;
}
struct Acc {
  total: int;
  func add(self, ...xs: int): int { return self.total + sum(...xs); }
  func add_to(&self, ...xs: int): int {
    for (let x in xs) { self.total += x; }
    return self.total;
  }
}
impl Acc {
  func add_all(self, base: int, ...xs: int): int {
    return base + self.total + sum(...xs);
  }
}
struct Box { acc: Acc; }
let acc = Acc { total: 10 };
let xs = [4, 5];
println(str(acc.add(...xs)) + ":" + str(acc.add_all(1, 2, 3)));
println(str(acc.add_to(...xs)) + ":" + str(acc.total));
println(str(Acc { total: 1 }.add(...xs)));
let box = Box { acc: Acc { total: 20 } };
let inner = box.acc;
inner.add_to(...xs);
println(str(inner.total));
let arr = [Acc { total: 30 }];
let elem = arr[0];
elem.add_to(...xs);
println(str(elem.total));
''',
        "19:16\n19:19\n10\n29\n39\n",
    ),
    (
        "spread_construct_and_copy_with",
        '''
struct Point { x: int; y: int; }
struct Pair {
  a: int;
  b: int;
  func new(a: int, b: int) { return Pair { a: a, b: b }; }
}
struct Sum {
  v: int;
  func new(...xs: int) {
    let s = 0;
    for (let x in xs) { s += x; }
    return Sum { v: s };
  }
}
let p = Point { x: 1, y: 2 };
let q = Point { ...p, x: 9 };
let r = Point { ...q };
let args = [3, 4];
let a = Pair(...args);
let b = Pair.new(...args);
println(str(q.x) + ":" + str(q.y) + ":" + str(r.x) + ":" + str(r.y));
println(str(a.a) + ":" + str(a.b) + ":" + str(b.a) + ":" + str(b.b));
println(str(Point { ...p, y: 7 }.y) + ":" + str(Pair { ...a, b: 8 }.b));
println(str(Sum.new(1, 2, 3).v) + ":" + str(Sum(...args).v));
''',
        "9:2:9:2\n3:4:3:4\n7:8\n6:7\n",
    ),
    (
        "goto_labels_and_cleanup",
        '''
func forward(): int {
  goto done;
  println("skipped");
  done: return 2;
}
func backward(): int {
  let i = 0;
  top: i += 1;
  if (i < 3) { goto top; }
  return i;
}
func block_defer(): int {
  {
    defer println("block-defer");
    goto done;
  }
  println("skipped");
  done: return 8;
}
func loop_defer(): int {
  for (let i in [1, 2]) {
    defer println("loop-" + str(i));
    goto done;
  }
  done: return 9;
}
func switch_goto(): int {
  switch (1) {
    case 1 => { goto done; }
    default => { return 3; }
  }
  println("skipped");
  done: return 11;
}
func match_goto(): int {
  let y = match (1) {
    case 1 => { goto done; }
    default => 20;
  };
  return y;
  done: return 12;
}
let make = func(): int {
  goto done;
  done: return 13;
};
println(str(forward()) + ":" + str(backward()) + ":" + str(block_defer()) + ":" + str(loop_defer()) + ":" + str(switch_goto()) + ":" + str(match_goto()) + ":" + str(make()));
''',
        "block-defer\nloop-1\n2:3:8:9:11:12:13\n",
    ),
    (
        "labeled_break_continue",
        '''
outer: for (let i in [1, 2, 3]) {
  for (let j in [1, 2, 3]) {
    if (i == 2 && j == 2) { break outer; }
    println(str(i) + "," + str(j));
  }
}
outer2: for (let i in [1, 2]) {
  for (let j in [1, 2]) {
    if (j == 1) { continue outer2; }
    println("bad");
  }
}
sw: switch (1) {
  case 1 => { break sw; }
  default => println("bad");
}
bad: if (true) { println("once"); }
let label = 4;
let d = {"label": label + 1};
println(str(d["label"]) + ":done");
''',
        "1,1\n1,2\n1,3\n2,1\nonce\n5:done\n",
    ),
    (
        "default_parameters",
        '''
struct Box {
  base: int;
  func add(self, a: int, b: int = self.base + a): int { return a + b; }
}
struct Pair {
  a: int;
  b: int;
  func new(a: int, b: int = 2) { return Pair { a: a, b: b }; }
}
func greet(name: string, greeting: string = "hello", punct: string = "!"): string {
  return greeting + ", " + name + punct;
}
func offset(a: int, b: int = a + 1, c: int = b + 1): int { return c; }
func total(a: int = 1, ...rest: int): int {
  let s = a;
  for (let x in rest) { s += x; }
  return s;
}
func fresh(xs = []): int {
  let n = xs.length();
  xs = [1];
  return n;
}
func callback(a: int = 3): int { return a; }
func add(a: int, b: int = 1): int { return a + b; }
func apply(f) { return f(3); }
let lam = func(x: int = 5, y: int = x + 1): int { return x + y; };
let inc = func(x = 0) { return x + 1; };
let p = Box { base: 10 };
let q = Pair(3);
let r = Pair.new(4);
let g = add;
let xs = [2];
println(greet("alice") + "|" + greet("bob", "hi", "?"));
println(str(offset(1)) + ":" + str(offset(1, 5)) + ":" + str(offset(1, 2, 9)));
println(str(total()) + ":" + str(total(4)) + ":" + str(total(2, 3, 4)));
println(str(p.add(5)) + ":" + str(p.add(5, 7)));
println(str(lam()) + ":" + str(lam(10)) + ":" + str(inc()) + ":" + str(inc(4)));
println(str(fresh()) + ":" + str(fresh()) + ":" + str(callback()));
println(str(q.a) + ":" + str(q.b) + ":" + str(r.a) + ":" + str(r.b));
println(str(total(...xs)) + ":" + str(apply(add)) + ":" + str(g(4)));
''',
        "hello, alice!|hi, bob?\n"
        "3:6:9\n"
        "1:4:9\n"
        "20:12\n"
        "11:21:1:5\n"
        "0:0:3\n"
        "3:2:4:2\n"
        "2:4:5\n",
    ),
    (
        "default_parameter_closures",
        '''
func closure(a = 1, cb = func() { return a + 1; }): int {
  a = 99;
  return cb();
}
let inc = func(x = 0) { return x + 1; };
let lam = func(x: int = 5, y: int = x + 1): int { return x + y; };
println(str(closure()) + ":" + str(closure(10)));
println(str(inc()) + ":" + str(inc(4)) + ":" + str(lam()) + ":" + str(lam(10)));
''',
        "2:11\n1:5:11:21\n",
    ),
    (
        "decorators_functions_and_methods",
        '''
import std;
let log = [];
func trace(fn) {
  return func(...args) {
    log = std.list.append(log, "enter");
    let r = fn(...args);
    log = std.list.append(log, "exit");
    return r;
  };
}
func around(tag) {
  return func(fn) {
    return func(...args) {
      log = std.list.append(log, tag);
      return fn(...args);
    };
  };
}
func count_args(fn) {
  return func(...args) {
    log = std.list.append(log, str((args).length()));
    return fn(...args);
  };
}
func bump_args(fn) {
  return func(...args) {
    args[1] = args[1] + 1;
    return fn(...args);
  };
}
let counted = 0;
func counted_dec(fn) {
  counted = counted + 1;
  return fn;
}
@trace
@around("outer")
func add(a, b) { return a + b; }
@trace
func fact(n) { if (n <= 1) { return 1; } return n * fact(n - 1); }
struct P { x: int; }
impl P {
  @trace
  func get(self, n: int = 1) { return self.x * n; }
  @around("m")
  @trace
  func ring(self) { return self.x; }
  @count_args
  func total(self, ...nums: int) {
    let s = self.x;
    for (let v in nums) { s += v; }
    return s;
  }
  @bump_args
  func bumped(self, n: int) { return self.x + n; }
  @counted_dec
  func touched(self) { return self.x; }
}
enum E { A { v: int; } B; }
impl E {
  @trace
  func value(self) { return 1; }
}
proto Draw { func draw(self); }
struct DrawP { x: int; }
impl DrawP {
  @trace
  func draw(self) { return "P" + str(self.x); }
}
func render(d: Draw) { return d.draw(); }
log = [];
println(str(add(1, 2)) + "|" + str(log));
log = [];
println(str(fact(3)) + "|" + str(log));
log = [];
let p = P { x: 3 };
println(str(p.get()) + ":" + str(p.get(2)) + "|" + str(log));
let f = p.get;
log = [];
println(str(f(4)) + "|" + str(log));
log = [];
println(str(p.ring()) + "|" + str(log));
log = [];
println(str(p.total()) + ":" + str(p.total(2, 3)) + "|" + str(log));
log = [];
println(str(p.bumped(5)));
log = [];
println(str(E.A { v: 2 }.value()) + "|" + str(log));
log = [];
println(render(DrawP { x: 7 }) + "|" + str(log));
let a = P { x: 1 };
let b = P { x: 2 };
println(str(a.touched()) + ":" + str(b.touched()) + ":" + str(counted));
let m = std.meta.method("P", "get");
println(m["name"] + ":" + str(m["params"]) + ":" + str(m["variadic"]) + ":" + str(m["has_defaults"]));
''',
        "3|[enter, outer, exit]\n"
        "6|[enter, enter, enter, exit, exit, exit]\n"
        "3:6|[enter, exit, enter, exit]\n"
        "12|[enter, exit]\n"
        "3|[m, enter, exit]\n"
        "3:8|[1, 3]\n"
        "9\n"
        "1|[enter, exit]\n"
        "P7|[enter, exit]\n"
        "1:2:1\n"
        "get:[int]:false:true\n",
    ),
    (
        "decorators_inout_and_locals",
        '''
func once(fn) { return func(...args) { return fn(...args); }; }
func never(fn) { return func(...args) { return null; }; }
struct D {
  n: int;
  @once
  func bump(&self) { self.n = self.n + 1; }
  @never
  func never_bump(&self) { self.n = self.n + 100; }
  @once
  func add(&self, d: int = 1) { self.n = self.n + d; }
  @once
  func get(&self): int { return self.n; }
}
func make_local() {
  struct LP { x: int; }
  impl LP {
    @once
    func get(self) { return self.x; }
  }
  return LP { x: 5 };
}
func local_fn() {
  @once
  func add(a, b) { return a + b; }
  return add(2, 3);
}
struct H { boxes: dict; }
let d = D { n: 0 };
d.bump();
d.add();
d.add(5);
d.never_bump();
println(str(d.n) + ":" + str(d.get()));
let h = H { boxes: {"a": D { n: 1 }} };
h.boxes["a"].bump();
let xs = [D { n: 5 }];
xs[0].add(2);
println(str(h.boxes["a"].n) + ":" + str(xs[0].n));
println(str(make_local().get()) + ":" + str(local_fn()));
''',
        "7:7\n2:7\n5:5\n",
    ),
    (
        "do_blocks_and_do_while",
        '''
func ret_do() {
  let v = do {
    return 5;
  };
  return v + 1;
}
func sum_do() {
  let i = 0;
  let total = 0;
  while (i < 5) {
    let v = do {
      i = i + 1;
      if (i == 2) { continue; }
      if (i == 4) { break; }
      i * 10;
    };
    total = total + v;
  }
  return total * 100 + i;
}
func defer_do() {
  let v = do {
    defer println("defer");
    7;
  };
  println(str(v));
}
defer_do();
let v = do { 1; 2; };
println(str(v));
let e = do {};
println(str(e));
let d = do { let x = 5; };
println(str(d));
let n = 1 + do { 3; };
println(str(n));
let a = do { let x = 0; x = 5; };
println(str(a));
println(str(ret_do()));
println(str(sum_do()));
let j = 0;
do {
  j = j + 1;
} while (j < 3);
println(str(j));
let k = 0;
do {
  k = k + 1;
  if (k == 2) { continue; }
  if (k == 4) { break; }
} while (k < 10);
println(str(k));
let m = 0;
do m = m + 1; while (m < 2);
println(str(m));
''',
        "defer\n7\n2\nnull\nnull\n4\n5\n5\n4004\n3\n4\n2\n",
    ),
    (
        "on_error_handlers",
        '''
import std;
func boom() { std.error.fail!("bad"); }
func ret_in_handler() {
  let x = boom() on error(e) { return 1; };
  return 2;
}
func defer_handler() {
  let v = boom() on error(e) {
    defer println("cleanup");
    std.error.recover!(3);
  };
  return v;
}
func break_defers() {
  for (let i in [1]) {
    defer println("loop");
    {
      defer println("inner");
      let x = boom() on error(e) { break; };
    }
  }
  return 0;
}
func goto_handler() {
  let x = boom() on error(e) { goto done; };
  done: return 10;
}
func nested_break() {
  let hits = 0;
  for (let i in [1, 2]) {
    let x = boom() on error(e) {
      let y = boom() on error(e2) { break; };
      hits = hits + 1;
      std.error.recover!(0);
    };
    hits = hits + 1;
  }
  return hits;
}
func nested_pass() {
  return (boom() on error(e) { std.error.pass!(e); }) on error(e2) {
    std.error.recover!(9);
  };
}
func loop_break() {
  let out = [];
  for (let i in [1, 2, 3]) {
    let x = boom() on error(e) { break; };
    out = std.list.append(out, i);
  }
  return out;
}
func loop_continue() {
  let out = [];
  for (let i in [1, 2]) {
    let x = boom() on error(e) { continue; };
    out = std.list.append(out, i);
  }
  return out;
}
println(str(boom() on error(e) { std.error.recover!(7); }));
println(str((10 / 0) on error(e) { std.error.recover!(5); }));
println(str(5 on error(e) { std.error.recover!(0); }));
println(str(boom() on error() { std.error.recover!(8); }));
println(str(ret_in_handler()));
println(str(defer_handler()));
println(str(break_defers()));
println(str(goto_handler()));
println(str(nested_break()));
println(str(nested_pass()));
println(str(loop_break()));
println(str(loop_continue()));
let d = do { std.error.fail!("bad"); } on error(e) { std.error.recover!(11); };
println(str(d));
''',
        "7\n5\n5\n8\n1\ncleanup\n3\ninner\nloop\n0\n10\n0\n9\n[]\n[]\n11\n",
    ),
    (
        "destructuring_parameters",
        '''
func sum([a, b]): int { return a + b; }
func pair({x, y}): int { return x * y; }
struct P { x: int; y: int; }
func point(P {x, y}): int { return x + y; }
func rest([h, ...t]): string {
  return str(h) + ":" + str((t).length());
}
func nested([[a, b], {x, y}]): int { return a + b + x + y; }
func rec([n, acc]): int {
  if (n <= 0) { return acc; }
  return rec([n - 1, acc + n]);
}
func aspat([a as whole]): int {
  return (whole).length() + a[0];
}
func pat([a, b], c: int = 1, ...rest: int): string {
  return str(a) + str(b) + str(c) + str((rest).length());
}
struct Q {
  n: int;
  func add(self, [a, b]): int { return self.n + a + b; }
}
impl Q {
  func sub(self, (a, b)): int { return self.n + a - b; }
}
println(str(sum([2, 3])) + ":" + str(pair({"x": 3, "y": 4})));
println(str(point(P { x: 5, y: 6 })) + ":" + rest([9, 8, 7]));
println(str(nested([[1, 2], {"x": 3, "y": 4}])) + ":" + str(rec([4, 0])));
println(str(aspat([[7]])));
println(pat([1, 2]) + ":" + pat([1, 2], 5, 6, 7));
let lam = func([a, b]): int { return a - b; };
println(str(lam([9, 4])));
println(str(Q { n: 10 }.add([2, 3])) + ":" +
        str(Q { n: 10 }.sub((8, 3))));
''',
        "5:12\n11:9:2\n10:10\n8\n1210:1252\n5\n15:15\n",
    ),
    (
        "generators_and_yield",
        '''
import std;
func nums() { yield 1; yield 2; yield 3; }
func echo(): generator<string, string> {
  let x: string = yield "a";
  yield x + "!";
}
struct Box {
  n: int;
  func range(self) { yield self.n; yield self.n + 1; }
}
let g: generator<int> = nums();
let xs: list<int> = std.iter.collect(g);
println(str(xs));
let e: generator<string, string> = echo();
std.console.write_line(std.generator.next(e)["value"]);
std.console.write_line(std.generator.next(e, "hi")["value"]);
let boxed: Box = Box { n: 4 };
for (let v in boxed.range()) { println(str(v)); }
let make = func(n: int) { for (let i in [0, 1]) { yield n + i; } };
let made: generator<int> = make(7);
println(str(std.iter.collect(made)));
let mapped: list<string> = std.iter.collect(
  std.iter.map(nums(), func(x: int): string -> str(x)));
let filtered: list<int> = std.iter.collect(
  std.iter.filter(nums(), func(x: int): bool -> x > 1));
println(str(mapped) + ":" + str(filtered));
''',
        "[1, 2, 3]\na\nhi!\n4\n5\n[7, 8]\n[1, 2, 3]:[2, 3]\n",
    ),
    (
        "lambdas_and_pipes",
        '''
import std;
func dbl(x) -> x * 2;
struct FB {
  v: int;
  func twice(self) -> self.v * 2;
}
impl FB {
  func plus(self, y) -> self.v + y;
}
println(str(dbl(21)));
println(str(FB { v: 4 }.twice()) + ":" + str(FB { v: 4 }.plus(3)));
let inc = x -> x + 1;
let add = (a, b) -> a + b;
let zero = () -> 7;
let block = (x) -> { x * 2; };
let dd = (x, y) -> do { let p = x * y; p + 1; };
println(str(inc(2)) + ":" + str(add(3, 4)) + ":" + str(zero()));
println(str(block(5)) + ":" + str(dd(3, 4)));
let mapped = [1, 2, 3] |> std.list.map(x -> x * 2);
println(str(mapped));
let apply = func(f: (int) -> int, x: int): int -> f(x);
println(str(apply(func(x: int): int -> x * 3, 7)));
let adder = func(x) -> func(y) -> x + y;
println(str(adder(2)(3)));
''',
        "42\n8:7\n3:7:7\n10:13\n[2, 4, 6]\n21\n5\n",
    ),
    (
        "function_types_and_callbacks",
        '''
import std;
import std.ops;
let xs: list<int> = [1, 2, 3];
let ys: list<string> = std.list.map(
  xs, func(x: int): string -> str(x));
let zs: list<int> = std.list.filter(
  xs, func(x: int): bool -> x > 1);
let total: int = std.list.reduce(
  xs, func(a: int, b: int): int -> a + b, 0);
let f: (int) -> int = x -> x**2;
let g: (int) -> float = x -> x**0.5;
let h: (int) -> int = x -> x + 1;
let app = func(cb: (int) -> int, v: int): int -> cb(v);
func named(x: int, y: int = 3): int { return x * y; }
let d: (int) -> int = named;
let cv = std.fn.compose;
let cf: (int) -> string = cv(
  func(x: int): string -> str(x),
  func(x: int): int -> x + 1);
let ma = std.list.map;
let ms: list<int> = ma([1, 2], x -> x * 2);
let fi = x -> x[0];
let idx = fi([7, 8]);
let bi = x -> x & 1;
let band = bi(6);
println(str(f(3)) + ":" + str(g(9)) + ":" + str(app(h, 4)));
println(str(d(2)) + ":" + str(cf(1)) + ":" + str(ms));
println(str(ys) + ":" + str(zs) + ":" + str(total));
println(str(idx) + ":" + str(band));
''',
        "9:3.0:5\n6:2:[2, 4]\n[1, 2, 3]:[2, 3]:6\n7:0\n",
    ),
    (
        "iter_helpers_and_ref_literals",
        '''
import std;
struct Point { x: float; }
let taken: list<int> = std.iter.collect(
  std.iter.take([1, 2, 3], 2));
let pairs: list<pair<int, string>> = std.iter.collect(
  std.iter.enumerate(["a"]));
let mapped: list<string> = std.iter.collect(
  std.iter.map([1, 2], func(x: int): string -> str(x)));
let filtered: list<int> = std.iter.collect(
  std.iter.filter([1, 2, 3], func(x: int): bool -> x > 1));
let r: ref Point = ref Point { x: 5.0 };
let arr: list<ref Point> = [ref Point { x: 7.0 }];
println(str(taken) + ":" + str(pairs));
println(str(mapped) + ":" + str(filtered));
println(str(r.x) + ":" + str(arr[0].x));
''',
        "[1, 2]:[(0, a)]\n[1, 2]:[2, 3]\n5.0:7.0\n",
    ),
    (
        "ref_weak_conversions_and_containers",
        '''import std;
struct Point { x: float; }
struct Node { value: int; next: ref Node? = null; }
struct Holder { p: ref Point; w: weak Node; }
struct Box<T any> { value: T; }
enum E { A { p: ref Point; q: Point; }; }
let p0 = Point { x: 1.0 };
let a: ref Point = p0;
let b = a;
b.x = 4.0;
std.console.write_line(str(a.x) + ":" + str(p0.x));
let r = ref(Point { x: 1.0 });
let s: Point = r;
s.x = 5.0;
std.console.write_line(str(r.x) + ":" + str(s.x) + ":" +
                       std.type.kind_of(s));
let pts: list<Point> = [r];
let d: dict<string, Point> = {"k": r};
let nested: list<list<Point>> = [[r]];
r.x = 7.0;
std.console.write_line(str(pts[0].x) + ":" + str(d["k"].x) + ":" +
                       str(nested[0][0].x));
pts[0] = r;
d["k"] = r;
std.console.write_line(str(std.type.kind_of(pts[0])) + ":" +
                       str(std.type.kind_of(d["k"])));
let kept: list<ref Point> = [r];
let appended = std.list.append(kept, r);
std.console.write_line(str(appended.length()) + ":" +
                       str(appended[1].x));
let n = ref Node { value: 3 };
let h = Holder { p: Point { x: 2.0 }, w: n };
let up = h.w.upgrade();
std.console.write_line(str(std.type.kind_of(h.p)) + ":" +
                       str(h.p.x) + ":" + str(up != null));
if (up != null) { std.console.write_line(str(up.value)); }
let e = E.A { p: Point { x: 6.0 }, q: r };
std.console.write_line(str(std.type.kind_of(e.p)) + ":" +
                       str(e.p.x) + ":" + str(e.q.x));
let inferred = Point { x: 1.0 };
inferred = r;
std.console.write_line(str(std.type.kind_of(inferred)) + ":" +
                       str(inferred.x));
let box: Box<string> = Box { value: "ok" };
std.console.write_line(box.value);
''',
        "4.0:1.0\n1.0:5.0:struct\n1.0:1.0:1.0\nstruct:struct\n"
        "2:7.0\nuserdata:2.0:true\n3\nuserdata:6.0:7.0\n"
        "struct:7.0\nok\n",
    ),
    (
        "ref_writeback_and_slices",
        '''import std;
struct Counter {
  n: int = 0;
  func bump(&self) { self.n += 1; }
  func add(&self, d: int): int { self.n += d; return self.n; }
}
struct Holder { inner: Counter; boxes: dict; items: list; r: ref Counter; }
let r = ref Counter {};
r.bump();
r.*.bump();
let out = r.*.add(3);
std.console.write_line(str(out) + ":" + str(r.n));
let h = Holder {
  inner: Counter { n: 0 },
  boxes: {"a": Counter { n: 0 }},
  items: [Counter {}],
  r: ref Counter { n: 1 }
};
h.inner.bump();
h.boxes["a"].bump();
h.items[0].bump();
h.r.bump();
h.r.*.add(2);
std.console.write_line(str(h.inner.n) + ":" +
                       str(h.boxes["a"].n) + ":" +
                       str(h.items[0].n) + ":" + str(h.r.n));
let xs = [3, 1, 2];
xs[0:2].sort_in_place();
std.console.write_line(str(xs));
let seq = [0, 1, 2, 3, 4];
std.console.write_line(str(seq[1:4]) + ":" + str(seq[:-1]) + ":" +
                       str(seq[::-1]) + ":" + str(seq[3:0:-2]));
seq[1:4] = [9, 8, 7];
std.console.write_line(str(seq));
struct SliceBox {
  items: list;
  func length(self): int { return self.items.length(); }
  func slice_range(self, start: int?, stop: int?, step: int?): list {
    let first = start == null ? 0 : start;
    let last = stop == null ? self.items.length() : stop;
    return self.items[first:last];
  }
  func set_slice_range(self, start: int?, stop: int?, step: int?,
                       value: list): SliceBox {
    let first = start == null ? 0 : start;
    let last = stop == null ? self.items.length() : stop;
    self.items[first:last] = value;
    return self;
  }
}
let sb = SliceBox { items: [Counter { n: 1 }] };
sb[0:1][0].bump();
std.console.write_line(str(sb.items[0].n) + ":" +
                       str(sb[0:1].length()));
sb[0:1] = [Counter { n: 5 }];
std.console.write_line(str(sb.items[0].n));
struct Fail {
  n: int = 0;
  func fail_after(&self) { self.n = 99; std.error.fail!("boom"); }
}
let f = Fail {};
let caught = false;
f.fail_after() on error(e) {
  caught = true;
  std.error.recover!(null);
};
std.console.write_line(str(caught) + ":" + str(f.n));
''',
        "5:5\n1:1:1:4\n[1, 3, 2]\n"
        "[1, 2, 3]:[0, 1, 2, 3]:[4, 3, 2, 1, 0]:[3, 1]\n"
        "[0, 9, 8, 7, 4]\n2:1\n5\ntrue:0\n",
    ),
    (
        "optional_chaining_and_nullable_ops",
        '''
import std;
struct Node {
  value: int;
  next: Node?;
  func add(self, d: int): int { return self.value + d; }
}
func bump(c: ref int): int {
  c.* = c.* + 1;
  return 1;
}
func make(v: int): Node {
  return Node { value: v, next: null };
}
let n: Node? = null;
let empty_val = n?.value;
let empty_call = n?.add(1);
let calls = ref(0);
let skipped = n?.add(bump(calls));
let live: Node? = make(5);
let chain_node: Node = Node {
  value: 7, next: Node { value: 9, next: null }
};
let chain = chain_node?.next?.value;
let s: string? = null;
let sl = s?.length();
let ns: string? = "ab";
let joined: string = ns + "c";
let num: int? = 3;
let powered: int = num ** 2;
println(str(empty_val) + ":" + str(empty_call) + ":" +
        str(skipped) + ":" + str(calls.*));
println(str(live?.value) + ":" + str(live?.add(3)) + ":" +
        str(chain) + ":" + str(sl));
println(joined + ":" + str(powered));
''',
        "null:null:null:0\n5:8:9:null\nabc:9\n",
    ),
    (
        "inferred_functions_and_methods",
        '''
func id(x) { return x; }
func add(a, b) { return a + b; }
func plus1(x) { return x + 1; }
func fib(n) {
  if (n < 2) { return n; }
  return fib(n - 1) + fib(n - 2);
}
struct Box {
  v: int;
  func add(self, x) { return self.v + x; }
  func id(self, y) { return y; }
}
let b = Box { v: 10 };
func apply(f, v) { return f(v); }
func later(y) { return y + 1; }
func forward(x) { return later(x); }
println(str(id(7)) + ":" + str(add(2, 3)) + ":" + add("a", "b") +
        ":" + str(plus1(1.5)) + ":" + str(fib(6)));
println(str(b.add(5)) + ":" + str(b.id(9)) + ":" +
        str(apply(plus1, 4)) + ":" + str(forward(5)));
''',
        "7:5:ab:2.5:8\n15:9:5:6\n",
    ),
    (
        "namespace_in_place_call",
        '''import std;
func remove_key(d, key) {
  std.dict.delete_in_place(d, key);
  return std.dict.get({"a": 1}, "a", 0);
}
let table = {"x": 1, "y": 2};
std.dict.delete_in_place(table, "x");
println(str(std.dict.has(table, "x")) + ":" +
        str(remove_key({"z": 3}, "z")));
''',
        "0:1\n",
    ),
    (
        "inferred_parameter_constraints",
        '''import std.ops;
func inc(x) { return x + 1; }
func choose(x) { return x + "!"; }
func first(xs) { return xs[0]; }
func walk(xs) {
  for v in xs { return v; }
  return 0;
}
println(str(inc(2)) + ":" + choose("a") + ":" +
        str(first([3, 4])) + ":" + str(walk([5, 6])));
''',
        "3:a!:3:5\n",
    ),
    (
        "macro_expr_and_zero_args",
        '''import std;
macro twice(x: expr) { #x * 2; }
macro forty_two() { 42; }
macro plus_one(x: expr) { #x + 1; }
func test(): int { return twice!(1 + 2); }
let x = 5;
std.console.write_line(str(test()));
std.console.write_line(str(forty_two!()));
std.console.write_line(str(plus_one! x));
''',
        "6\n42\n6\n",
    ),
    (
        "macro_ident_paste_and_stringify",
        '''import std;
macro make(a: ident, b: ident) {
  let #a ## #b = 9;
  println(#(a));
  return #a ## #b;
}
func test(): int { return make!(user, count); }
std.console.write_line(str(test()));
''',
        "user\n9\n",
    ),
    (
        "macro_ident_and_expr_constraints",
        '''import std;
macro emit_level(level: ident[fast, safe], msg: expr) {
  println(#(level) + ": " + #msg);
}
let safe_mode = 4;
macro mode(n: ident[fast, safe]) { #n ## _mode; }
macro setv(x: expr[lvalue], v: expr) { #x = #v; }
macro twice_const(x: expr[const]) { #x * 2; }
macro keep_literal(x: expr[literal]) { #x; }
func test(): int {
  let a = 1;
  setv!(a, 7);
  return a + twice_const!(-1 + 2) + keep_literal!(3) + mode!(safe);
}
emit_level!(fast, "hi");
std.console.write_line(str(test()));
''',
        "fast: hi\n16\n",
    ),
    (
        "macro_type_fragments_and_constraints",
        '''import std;
macro zero(T: type[int, float]) { let v: #T = 0; return v; }
macro val(T: type[str]) { let v: #T = "ok"; return v; }
macro take(T: type[int | string]) { return 1; }
macro listish(T: type[list]) { return 1; }
macro maybe(T: type) { let v: #T#? = null; return v; }
macro make(T: type, v: expr) { let x = #v as #T; return x; }
macro wrappers(T: type) { let r: ref #T? = null; return 1; }
proto A { func a(self); }
proto B { func b(self); }
struct Both { func a(self) { } func b(self) { } }
macro both(T: type[A & B]) { return 1; }
func test_zero(): int { return zero!(int); }
func test_val(): string { return val!(string); }
func test_take(): int { return take!(string); }
func test_listish(): int { return listish!(list<int>); }
func test_maybe(): int? { return maybe!(int); }
func test_make(): list<int> { return make!(list<int>, [1, 2, 3]); }
func test_wrappers(): int { return wrappers!(int); }
func test_both(): int { return both!(Both); }
std.console.write_line(str(test_zero()));
std.console.write_line(test_val());
std.console.write_line(str(test_take()));
std.console.write_line(str(test_listish()));
std.console.write_line(str(test_maybe()));
std.console.write_line(str(test_make()[1]));
std.console.write_line(str(test_wrappers()));
std.console.write_line(str(test_both()));
''',
        "0\nok\n1\n1\nnull\n2\n1\n1\n",
    ),
    (
        "macro_expr_list_and_join_args",
        '''import std;
func add3(a: int, b: int, c: int): int { return a + b + c; }
macro call_all(f: expr, args: expr...) { return #f(#args...); }
macro call_join_items(f: expr, args: expr...) {
  return #f(#join(args, ','));
}
macro call_join_list(f: expr, args: expr) {
  return #f(#join(args, ','));
}
func test(): int { return call_all!(add3, 1, 2, 3); }
func test2(): int {
  let args = [4, 5, 6];
  return call_join_list!(add3, args);
}
func test3(): int {
  return call_join_items!(add3, 7, 8, 9);
}
func test4(): int {
  return call_join_list!(add3, [1, 2, 3]);
}
std.console.write_line(str(test()));
std.console.write_line(str(test2()));
std.console.write_line(str(test3()));
std.console.write_line(str(test4()));
''',
        "6\n15\n24\n6\n",
    ),
    (
        "macro_join_statements_and_fold",
        '''import std;
macro emit(xs: expr...) {
  std.console.write_line("before");
  #join(xs, ';');
  std.console.write_line("after");
}
macro sum(xs: expr...) { return #join(xs, '+'); }
macro total() { return #join([4, 5, 6], '+'); }
macro fold(sep: expr, xs: expr...) { #join(xs, sep); }
macro make_list() { [#join([1, 2, 3], ',')]; }
func run_sum(): int { return sum!(1, 2, 3); }
func run_total(): int { return total!(); }
func run_fold(): int { return fold!('+', 2, 3, 4); }
func run_list(): list<int> { return make_list!(); }
std.console.write_line(str(run_sum()));
std.console.write_line(str(run_total()));
std.console.write_line(str(run_fold()));
std.console.write_line(str(run_list()));
emit!(std.console.write_line("a"), std.console.write_line("b"));
''',
        "6\n15\n9\n[1, 2, 3]\nbefore\na\nb\nafter\n",
    ),
    (
        "macro_each_repetition",
        '''import std;
func add3(a: int, b: int, c: int): int { return a + b + c; }
macro emit(xs: expr...) {
  #each(x, xs) { std.console.write_line(str(#x)); };
}
macro sum3(xs: expr...) { return add3(#each(x, xs) { #x; }); }
macro pairs(xs: expr...) {
  #each(x, xs) {
    #each(y, xs) { std.console.write(str(#x) + str(#y)); };
  };
}
macro pick(x: expr, xs: expr...) {
  #each(x, xs) { std.console.write(str(#x)); };
}
macro none(xs: expr...) {
  #each(x, xs) { std.console.write("never"); };
  std.console.write("done");
}
func run_sum3(): int { return sum3!(1, 2, 3); }
emit!(1, 2, 3);
std.console.write_line(str(run_sum3()));
pairs!(1, 2);
std.console.write_line("");
pick!(99, 7, 8);
std.console.write_line("");
none!();
std.console.write_line("");
''',
        "1\n2\n3\n6\n11122122\n78\ndone\n",
    ),
    (
        "macro_blocks_hygiene_positional",
        '''import std;
macro wrap(value: expr, body: block) {
  let tmp = #value;
  #body
  return tmp;
}
macro with_value(value: expr, body: block) { #body }
macro outer(value: expr, body: block) { #body }
macro inner(value: expr, body: block) { #body }
func test_hygiene(): int {
  let tmp = 100;
  return wrap!(2) { std.console.write_line(str(tmp)); };
}
func test_positional(): int {
  let value = "outer";
  return with_value!(42) {
    println(str(value));
    println(str(#1));
    return #1;
  };
}
func test_nested(): int {
  return outer!(10) {
    return inner!(#1 + 5) {
      return #1;
    };
  };
}
std.console.write_line(str(test_hygiene()));
std.console.write_line(str(test_positional()));
std.console.write_line(str(test_nested()));
''',
        "100\n2\nouter\n42\n42\n15\n",
    ),
    (
        "macro_positional_above_nine",
        '''import std;
macro many(a1: expr, a2: expr, a3: expr, a4: expr, a5: expr,
           a6: expr, a7: expr, a8: expr, a9: expr, a10: expr,
           a11: expr, body: block) { #body }
func test(): int {
  return many!(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11) {
    println(str(#11));
    return #2;
  };
}
println(str(test()));
''',
        "11\n2\n",
    ),
    (
        "macro_positional_ident_type_exprlist",
        '''import std;
func add4(a: int, b: int, c: int, d: int): int {
  return a + b + c + d;
}
macro call_all(f: expr, args: expr..., body: block) { #body }
macro set_name(name: ident, value: expr, body: block) { #body }
macro make(T: type, v: expr, body: block) { #body }
func test_list(): int {
  return call_all!(add4, 1, 2, 3, 4) { return #2 + #3 + #4 + #5; };
}
func test_names(): int {
  let named = 0;
  let typed = 0;
  set_name!(answer, 42) {
    let #1 = #2;
    named = #1;
  };
  make!(int, 7) {
    let x: #1 = #2;
    typed = x;
  };
  return named + typed;
}
std.console.write_line(str(test_list()));
std.console.write_line(str(test_names()));
''',
        "10\n49\n",
    ),
    (
        "macro_trailing_block_expression",
        '''import std;
macro m(v: expr, body: block) { #body #v; }
macro noop(v: expr, body: block) { #body }
func test_expr(): int {
  let x = m!(2) { let z = 0; } + 3;
  return x;
}
func test_stmt(): int {
  let x = 0;
  noop!(1) { x = x + 1; }
  x = x + 10;
  return x;
}
println(str(test_expr()));
println(str(test_stmt()));
''',
        "5\n11\n",
    ),
    (
        "macro_postfix_chain_receiver_once",
        '''import std;
func tick(): int {
  std.console.write_line("tick");
  return 2;
}
postfix macro once() { (#recv) + 0; }
postfix macro twice() { (#recv) + (#recv); }
postfix macro inc() { (#recv) + 1; }
postfix macro neg() { -(#recv); }
std.console.write_line(str(tick() once!()));
std.console.write_line(str(tick() twice!()));
std.console.write_line(str(1 inc!() inc!() inc!()));
std.console.write_line(str(1 + 2 neg!()));
''',
        "tick\n2\ntick\ntick\n4\n4\n-1\n",
    ),
    (
        "macro_postfix_shorthand_and_export",
        '''import std;
postfix macro add(x: expr) { (#recv) + #x; }
postfix macro with_block(x: expr, body: block) { #body }
postfix macro wrap(x: expr) { [#recv, #x]; }
postfix macro zero() { #recv + 1; }
export postfix macro twice() { (#recv) + (#recv); }
export macro plus_one(x: expr) { #x + 1; }
std.console.write_line(str(4 add!(3)));
let r = 4 with_block!(3) { #1 + 0; };
std.console.write_line(str(r));
std.console.write_line(str(1 wrap!(2)));
let n = 9;
std.console.write_line(str(1 wrap! n));
std.console.write_line(str(5 zero!()));
std.console.write_line(str(5 zero!));
std.console.write_line(str(4 twice!()));
std.console.write_line(str(plus_one!(8)));
''',
        "7\n3\n[1, 2]\n[1, 9]\n6\n6\n8\n9\n",
    ),
    (
        "macro_nested_calls_and_field_fragments",
        '''import std;
struct Point { x: int; }
enum Kind { A; B; }
enum Opt<T any> { Some { value: T; } None; }
macro inc(x: expr) { #x + 1; }
macro twice(x: expr) { inc!(#x) * 2; }
func add2(a: int, b: int): int { return a + b; }
macro call2(a: expr, b: expr) { return add2(#a, #b); }
macro mk(name: ident) { return Point { #name: 1 }; }
macro mk_type(N: ident) { return #N { x: 1 }; }
macro pick(E: ident, v: ident) { return #E.#v; }
macro pick_opt(v: ident) { return Opt<int>.#v; }
macro ternary(c: expr, a: expr, b: expr) { return #c ? #a : #b; }
func test_nested(): int { return twice!(5); }
func test_call2(): int { return call2!(20, 22); }
func make_member() { return mk!(x); }
func make_type() { return mk_type!(Point); }
func test_points(): int { return make_member().x + make_type().x; }
func pick_a() { return pick!(Kind, A); }
func pick_none() { return pick_opt!(None); }
func test_ternary(): int { return ternary!(true, 1, 2); }
std.console.write_line(str(test_nested()));
std.console.write_line(str(test_call2()));
std.console.write_line(str(test_points()));
std.console.write_line(str(pick_a()));
std.console.write_line(str(pick_none()));
std.console.write_line(str(test_ternary()));
''',
        "12\n42\n2\nKind.A\nOpt.None\n1\n",
    ),
    (
        "builtin_log_macros",
        '''import std;
func mark(s: string): string {
  std.console.write_line("eval:" + s);
  return s;
}
std.log.set_level("error");
std.log.log!(info, mark("hidden"), {"x": mark("field-hidden")});
let a = std.log.log!(error, mark("shown"), {"x": mark("field-shown")});
std.console.write_line("a=" + str(a));
std.log.log!(warn, "warned");
std.log.set_level("warn");
std.log.log!(warn, mark("now-warn"));
''',
        "eval:shown\neval:field-shown\na=null\neval:now-warn\n",
    ),
    (
        "builtin_log_to_macro",
        '''import std;
struct L1 { on: bool; }
impl L1 {
  func enabled(self, level) { std.console.write_line("L1.enabled:" + level); return self.on; }
  func emit(self, level, msg, fields) {
    std.console.write_line("L1.emit:" + level + ":" + msg + ":" + str(fields["k"]));
    return null;
  }
}
struct L2 { on: bool; }
impl L2 {
  func enabled(self, level) { std.console.write_line("L2.enabled:" + level); return self.on; }
  func emit(self, level, msg) {
    std.console.write_line("L2.emit:" + level + ":" + msg);
    return null;
  }
}
func make(): L1 {
  std.console.write_line("make");
  return L1 { on: true };
}
std.log.log_to!(make(), debug, "to logger", {"k": 1});
let off = L1 { on: false };
std.log.log_to!(off, debug, "never", {"k": std.error.fail!("no")});
let two = L2 { on: true };
let v = std.log.log_to!(two, error, "two");
std.console.write_line("v=" + str(v));
''',
        "make\nL1.enabled:debug\nL1.emit:debug:to logger:1\n"
        "L1.enabled:debug\nL2.enabled:error\nL2.emit:error:two\nv=null\n",
    ),
    (
        "builtin_capture_macro",
        '''import std;
let r = capture! { return 42; };
std.console.write_line(str(std.result.is_ok(r)));
std.console.write_line(str(std.result.value(r)));
let e = std.result.capture! { std.error.fail!("bad"); };
std.console.write_line(str(std.result.is_err(e)));
std.console.write_line(str(std.error.message(std.result.error(e))));
let empty = capture! {};
std.console.write_line(str(std.result.is_ok(empty)));
std.console.write_line(str(std.result.value(empty)));
func with_capture(): int {
  let inner = capture! { return 7; };
  return std.result.value(inner) + 1;
}
std.console.write_line(str(with_capture()));
let s = capture! { fail!; };
std.console.write_line(str(std.result.is_err(s)));
let m = "boom";
let sm = capture! { fail! m; };
std.console.write_line(str(std.error.message(std.result.error(sm))));
let cr = capture! { std.error.fail!("caught inside"); } on error(e) {
  std.error.recover!(std.result.ok(1));
};
std.console.write_line(str(std.result.value(cr)));
std.console.write_line(str(std.result.is_err(cr)));
''',
        "true\n42\ntrue\nbad\ntrue\nnull\n8\ntrue\nboom\n1\nfalse\n",
    ),
    (
        "builtin_assert_macros",
        '''import std;
std.console.write_line(str(assert!(1 == 1)));
std.console.write_line(str(assert!(1 == 1, "equal")));
std.console.write_line(str(assert_schema!({"name": "alice"}, {"name": "string", "age?": "int"})));
std.console.write_line(str(std.assert.that!(true)));
std.console.write_line(str(std.assert.schema!({"a": 1}, {"a": "int"})));
let r = std.result.capture(func() { std.assert.that!(false, "bad macro assert"); });
std.console.write_line(str(std.result.is_err(r)));
std.console.write_line(std.error.kind(std.result.error(r)));
std.console.write_line(std.error.message(std.result.error(r)));
let msg = "";
std.assert.that!(false, "via on error") on error(e) {
  msg = std.error.message(e);
  std.error.recover!(null);
};
std.console.write_line(msg);
let s = std.result.capture(func() { std.assert.schema!({"user": {"age": "old"}}, {"user": {"age": "int"}}); });
std.console.write_line(std.error.message(std.result.error(s)));
''',
        "true\ntrue\ntrue\ntrue\ntrue\ntrue\nassert\nbad macro assert\n"
        "via on error\nexpected int at value.user.age, got string\n",
    ),
    (
        "builtin_try_catch_macros",
        '''import std;
let r = try! { 5; } catch!(e) { recover!(7); };
std.console.write_line(str(r));
let r2 = try! { std.error.fail!("boom"); } catch!(e) {
  std.console.write_line("caught:" + str(e));
  recover!(7);
};
std.console.write_line(str(r2));
let r3 = try! { std.result.err("bad"); } catch!(e) {
  std.console.write_line("caught:" + str(e));
  recover!(7);
};
std.console.write_line(str(r3));
func boom(): int { std.error.fail!(123); return 1; }
let r4 = try! { boom(); } catch!(e) {
  std.console.write_line("caught:" + str(e));
  recover!(7);
};
std.console.write_line(str(r4));
let r5 = std.error.try! {
  std.error.fail!("boom");
} std.error.catch!(e) {
  std.console.write_line("caught:" + str(e));
  recover!(7);
};
std.console.write_line(str(r5));
let r6 = try! { 9; };
std.console.write_line(str(r6));
let r7 = try! { let x = 1; x + 1; };
std.console.write_line(str(r7));
func early(flag: bool): int {
  if (flag) { return 1; }
  let r = try! { return 42; };
  return r;
}
std.console.write_line(str(early(false)));
std.console.write_line(str(early(true)));
''',
        "5\ncaught:boom\n7\ncaught:bad\n7\ncaught:123\n7\ncaught:boom\n7\n"
        "9\n2\n42\n1\n",
    ),
    (
        "builtin_lock_macros",
        '''import std;
let m = std.thread.Locked(1);
lock!(m) {
  m = m + 1;
}
std.console.write_line(str(m.get()));
lock_as!(m, v) {
  v = v + 10;
}
std.console.write_line(str(m.get()));
let r = lock!(m) { m = m * 2; };
std.console.write_line(str(r));
std.console.write_line(str(m.get()));
let r2 = std.sync.lock!(m) { m = m + 3; };
std.console.write_line(str(r2));
std.console.write_line(str(m.get()));
std.sync.lock_as!(m, q) { q = q + 1; };
std.console.write_line(str(m.get()));
''',
        "2\n12\n24\n24\n27\n27\n28\n",
    ),
    (
        "keyword_contextual_operators",
        '''let hits = 0;
func bump(): bool {
  hits = hits + 1;
  return true;
}
std.console.write_line(str(true and true));
std.console.write_line(str(true and false));
std.console.write_line(str(false or true));
std.console.write_line(str(false or false));
std.console.write_line(str(not false));
std.console.write_line(str(not true));
std.console.write_line(str(not not true));
std.console.write_line(str(1 < 2 and 3 > 2 or false));
std.console.write_line(str(true and false or true));
std.console.write_line(str(true or false and false));
std.console.write_line(str(false and bump()));
std.console.write_line(str(hits));
std.console.write_line(str(true or bump()));
std.console.write_line(str(hits));
std.console.write_line(str(true and bump()));
std.console.write_line(str(hits));
std.console.write_line(str(false or bump()));
std.console.write_line(str(hits));
std.console.write_line(str(3 and 4));
std.console.write_line(str(0 or 5));
struct KeywordFields {
  in: int;
  and: int;
  or: int;
  not: int;
}
func keyword_params(and: int, or: int, not: int, in: int): int {
  return and + or + (not) + in;
}
let and = 3;
let or = 4;
let not = 5;
let in = 6;
std.console.write_line(str(and + or + (not) + in));
std.console.write_line(str((and) and (or)));
std.console.write_line(str(not));
let fields = KeywordFields { in: 7, and: 8, or: 9, not: 10 };
std.console.write_line(str(fields.in + fields.and + fields.or + fields.not));
std.console.write_line(str(keyword_params(1, 2, 3, 4)));
let flag = false;
if not flag {
  std.console.write_line("if-ok");
}
while not flag {
  flag = true;
  std.console.write_line("while-ok");
}
''',
        "true\nfalse\ntrue\nfalse\ntrue\nfalse\ntrue\ntrue\ntrue\ntrue\nfalse\n0\ntrue\n0\ntrue\n1\ntrue\n2\ntrue\ntrue\n18\ntrue\n5\n34\n10\nif-ok\nwhile-ok\n",
    ),
    (
        "is_expression_types",
        '''import std;
proto Drawable { func draw(self); }
struct D { func draw(self) { } }
std.console.write_line(str(1 is int));
std.console.write_line(str(1 is not int));
std.console.write_line(str("x" is not int));
std.console.write_line(str(1 is not int or "x" is not int));
std.console.write_line(str(1 is not string and 2 is int));
std.console.write_line(str((1 is int) == true));
std.console.write_line(str(not (1 is int)));
std.console.write_line(str(5 is number));
std.console.write_line(str(2.5 is number));
std.console.write_line(str(1 is list<int>));
std.console.write_line(str([1] is list<int>));
std.console.write_line(str(null is int));
std.console.write_line(str(null is int?));
std.console.write_line(str(1 is int?));
let a: any = 3;
let b: any = "x";
std.console.write_line(str(a is int | string));
std.console.write_line(str(b is int | string));
std.console.write_line(str(a is int & number));
std.console.write_line(str(b is int & number));
std.console.write_line(str(a is int | string | float));
let d = D { };
std.console.write_line(str(d is Drawable));
std.console.write_line(str(d is dict));
macro is_p(P: type, v: expr) { return #v is #P; }
func test_p(): bool { let x = D { }; return is_p!(Drawable, x); }
std.console.write_line(str(test_p()));
struct user_code { value: int; }
macro check(n: ident, v: expr) { return #v is #n ## _code; }
func test_code(): bool { return check!(user, 11); }
std.console.write_line(str(test_code()));
func generic_is<T any>(x: any) { return x is T; }
std.console.write_line(str(generic_is<int>(1)));
std.console.write_line(str(generic_is<string>(1)));
let value: int | string = "text";
if (value is not int) { std.console.write_line(value); }
''',
        "true\nfalse\ntrue\ntrue\ntrue\ntrue\nfalse\ntrue\ntrue\nfalse\ntrue\nfalse\ntrue\ntrue\ntrue\ntrue\ntrue\nfalse\ntrue\ntrue\nfalse\ntrue\nfalse\ntrue\nfalse\ntext\n",
    ),
    (
        "membership_operators",
        '''import std;
std.console.write_line(str(2 in [1, 2, 3]));
std.console.write_line(str(4 in [1, 2, 3]));
std.console.write_line(str(2 not in [1, 2, 3]));
std.console.write_line(str(4 not in [1, 2, 3]));
std.console.write_line(str(1 + 2 in [3, 4]));
std.console.write_line(str(1 in [1, 2] and "a" in {"a": 1}));
std.console.write_line(str("a" in {"a": 1}));
std.console.write_line(str("b" in {"a": 1}));
std.console.write_line(str(1 in {1: "one"}));
std.console.write_line(str(2 not in {1: "one"}));
std.console.write_line(str(2 in (1, 2, 3)));
std.console.write_line(str(4 not in (1, 2, 3)));
std.console.write_line(str("b" in pair("a", "b")));
std.console.write_line(str("bc" in "abcd"));
std.console.write_line(str("zz" in "abcd"));
std.console.write_line(str('c' in "abcd"));
std.console.write_line(str('z' in "abcd"));
std.console.write_line(str("cd" not in "abcd"));
let set = std.set.from_list([1, 2]);
std.console.write_line(str(1 in set));
std.console.write_line(str(3 in set));
let deque = std.deque.from_list([1, 2, 3]);
std.console.write_line(str(2 in deque));
let heap = std.heap.from_list([1, 2, 3], func(a, b) -> a < b);
std.console.write_line(str(4 in heap));
let bytes = std.bytes.from_string("abcd");
std.console.write_line(str(byte(98) in bytes));
std.console.write_line(str(byte(122) in bytes));
let k = "key";
let d2 = {k: 1};
std.console.write_line(str("key" in d2));
let i = 1;
std.console.write_line(str({i + 1: "v"}));
std.console.write_line(str(2 in {i + 1: "v"}));
std.console.write_line(str([i, "a"] in [[1, "a"], [2, "b"]]));
''',
        "true\nfalse\nfalse\ntrue\ntrue\ntrue\ntrue\nfalse\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\nfalse\ntrue\nfalse\nfalse\ntrue\nfalse\ntrue\nfalse\ntrue\nfalse\ntrue\n{2: v}\ntrue\ntrue\n",
    ),
    (
        "p1_syntax_and_type_parity",
        '''import std;
func id<T any>(x: T): T { return x; }
let g = id<int>;
struct Box<T any> { value: T; }
let b = Box<list<int>> { value: [1, 2] };
let x: int & int = 3;
let both = id<int & int>(4);
let w: weak int? = null;
let o = std.log.Output.Stdout;
std.console.write_line(str(g(7)));
std.console.write_line(str(b.value[1]));
std.console.write_line(str(x));
std.console.write_line(str(both));
std.console.write_line(str(w));
std.console.write_line(str(o));
''',
        "7\n2\n3\n4\nnull\nOutput.Stdout\n",
    ),
    (
        "generic_callable_values_and_lambdas",
        '''import std;
func identity(x) { return x; }
func id<T any>(x: T): T { return x; }
func make_adder() { return x -> x + 1; }
struct Holder { f: any; }
let g = identity;
let gid = id;
let lifted = make_adder();
let h = Holder { f: 0 };
h.f = x -> x * 2;
let fs = std.list.map([1, 2], lifted);
std.console.write_line(str(g(3)));
std.console.write_line(str(gid(7)));
std.console.write_line(str(gid("s")));
std.console.write_line(str(lifted(4)));
std.console.write_line(str(h.f(5)));
std.console.write_line(str(g("ok")));
std.console.write_line(str(fs));
std.console.write_line(str(std.list.map([1, 2], x -> x + 1)));
''',
        "3\n7\ns\n5\n10\nok\n[2, 3]\n[2, 3]\n",
    ),
    (
        "union_intersection_dispatch_runtime",
        '''import std;
struct A {
  f: int;
  func m(self): int { return self.f; }
  func at(self, i: int): int { return self.f + i; }
}
struct B {
  f: int;
  func m(self): int { return self.f * 2; }
  func at(self, i: int): int { return self.f - i; }
}
func show(v: A | B): int { return v.m(); }
func field(v: A | B): int { return v.f; }
func index(v: A | B, i: int): int { return v[i]; }
func opt(v: A | B): int? { return v?.f; }
let a = A { f: 3 };
let b = B { f: 4 };
println(str(show(a)) + ":" + str(show(b)));
println(str(field(a)) + ":" + str(field(b)));
println(str(index(a, 1)) + ":" + str(index(b, 1)));
let p: int? = opt(a);
println(str(p));
''',
        "3:8\n3:4\n4:3\n3\n",
    ),
    (
        "stdlib_callback_inference_runtime",
        '''import std;
let xs: list<int> = [1, 2, 3];
let ys: list<int> = std.list.map(xs, x -> x * 2);
let zs: list<int> = std.list.filter(xs, x -> x > 1);
let total: int = std.list.reduce(xs, func(a, b) { return a + b; }, 10);
let groups = std.list.group_by(xs, x -> x % 2);
let sorted = std.list.sort_by(xs, x -> 0 - x);
let uniq = std.list.unique([1, 2, 1, 3, 2]);
let uby = std.list.unique_by(xs, x -> x % 2);
let top = std.list.top_k(xs, 2);
let chunks = std.list.chunk([1, 2, 3, 4, 5], 2);
let wins = std.list.window([1, 2, 3, 4], 3);
let idx = std.dict.index_by(["a", "bb"], x -> str(x.length()));
let dropped = std.iter.collect(std.iter.drop(xs, 1));
let elements = std.iter.collect(std.iter.elements(xs));
let im = std.iter.collect(std.iter.map(xs, x -> str(x)));
let ifil = std.iter.collect(std.iter.filter(xs, x -> x % 2 == 1));
let bs = std.list.binary_search(xs, 2);
println(str(ys) + ":" + str(zs) + ":" + str(total));
println(str(groups) + ":" + str(sorted));
println(str(uniq) + ":" + str(uby));
println(str(top) + ":" + str(chunks));
println(str(wins) + ":" + str(idx));
println(str(dropped) + ":" + str(elements));
println(str(im) + ":" + str(ifil));
println(str(bs["found"]) + ":" + str(bs["index"]));
let appended = std.list.append(xs, 4);
println(str(appended) + ":" + str(appended.contains(4)));
println(str(uniq.unique()[0]));
let d = {"a": 1};
println(str(d.keys()) + ":" + str(d.keys().length()));
let setv = std.set.from_list(xs);
println(str(setv.has(3)));
let q = std.deque.from_list(xs);
println(str(q.to_list()));
''',
        "[2, 4, 6]:[2, 3]:16\n"
        "{1: [1, 3], 0: [2]}:[3, 2, 1]\n"
        "[1, 2, 3]:[1, 2]\n"
        "[1, 2]:[[1, 2], [3, 4], [5]]\n"
        "[[1, 2, 3], [2, 3, 4]]:{1: a, 2: bb}\n"
        "[2, 3]:[1, 2, 3]\n"
        "[1, 2, 3]:[1, 3]\n"
        "true:1\n"
        "[1, 2, 3, 4]:1\n"
        "1\n"
        "[a]:1\n"
        "true\n"
        "[1, 2, 3]\n",
    ),
    (
        "package_main_blocks",
        '''println("start");
{
  package main {
    enum E { A; B; }
    struct P { x: int; }
    func f(): int { return 7; }
    let p = P { x: 5 };
    println(str(E.A) + ":" + str(p.x) + ":" + str(f()));
  }
}
println("done");
''',
        "start\nE.A:5:7\ndone\n",
    ),
    (
        "package_main_in_function",
        '''func run_pkg() {
  package main {
    println("fn-pkg");
  }
}
println("before");
run_pkg();
println("after");
''',
        "before\nfn-pkg\nafter\n",
    ),
    (
        "logical_shift_power_assign",
        '''let a = 16;
a >>>= 2;
let b = -1;
let c = b >>> 1;
let p = 2;
p **= 3;
let x = 2.0;
x **= 3.0;
struct P { v: int; }
let s = P { v: 3 };
s.v **= 2;
let xs = [2];
xs[0] **= 3;
let pre = -2 ** 2;
println(str(a) + ":" + str(c) + ":" + str(p) + ":" + str(x) + ":" + str(s.v) + ":" + str(xs[0]) + ":" + str(pre));
''',
        "4:9223372036854775807:8:8.0:9:8:-4\n",
    ),
]

# (name, source, expected diagnostic code)
ERROR_CASES = [
    (
        "typecheck_error",
        'let x: int = "oops";\n',
        "TYP0001",
    ),
    (
        "lexer_unterminated_string",
        'let x: int = "s";\nlet s = "oops\n',
        "LEX0001",
        "unterminated string literal",
    ),
    (
        "duplicate_parameter_multiline",
        'func dup(\n  a: int,\n  a: int\n): int { return a; }\n',
        "RNT0001",
        "duplicate parameter a in function dup",
    ),
    (
        "method_first_param_self",
        'struct P { x: int; }\nimpl P {\n  func m(\n    x: int\n  ) { return x; }\n}\n',
        "RNT0001",
        "method first parameter must be self",
    ),
    (
        "unsupported_call_assign",
        'func make(): list<int> { return [1, 2]; }\nmake()[0] = 2;\n',
        "CG0001",
    ),
    (
        "generic_proto_missing_method",
        'proto Keyed<K any> { func key(self): K; }\n'
        'struct Bad { id: int; }\n'
        'func get_key(x: Keyed<int>): int { return x.key(); }\n'
        'let b = Bad { id: 1 };\n'
        'println(str(get_key(b)));\n',
        "TYP0001",
    ),
    (
        "return_outside_function",
        "return 1;\n",
        "CG0001",
    ),
    (
        "enum_impl_return_mismatch",
        'enum Flag { On; Off; }\nimpl Flag { func bad(self): int { return "oops"; } }\n',
        "TYP0001",
    ),
    (
        "multi_target_undefined",
        "a, b = (1, 2);\n",
        "TYP0001",
    ),
    (
        "byte_non_ascii_literal",
        "let x = b'é';\n",
        "PAR0001",
    ),
    (
        "byte_multi_char_literal",
        "let x = b'AB';\n",
        "PAR0001",
    ),
    (
        "byte_empty_literal",
        "let x = b'';\n",
        "PAR0001",
    ),
    (
        "byte_invalid_escape",
        "let x = b'\\x41';\n",
        "PAR0001",
    ),
    (
        "byte_variable_to_char",
        "let b = b'A';\nlet c: char = b;\n",
        "TYP0001",
    ),
    (
        "inout_self_readonly_call",
        'struct C { n: int; }\n'
        'impl C {\n'
        '  func inc(&self) { self.n = self.n + 1; }\n'
        '  func bad(self) { self.inc(); }\n'
        '}\n'
        'let c = C { n: 0 };\n'
        'c.bad();\n',
        "TYP0001",
    ),
    (
        "inout_self_as_value",
        'struct C { n: int; func bump(&self) { self.n = self.n + 1; } }\n'
        'let c = C { n: 0 };\n'
        'let f = c.bump;\n',
        "TYP0001",
    ),
    (
        "constructor_implicit_return",
        'struct Point { x: int; }\n'
        'impl Point { func new(x): Point { return Point { x: x }; } }\n',
        "RNT0001",
    ),
    (
        "constructor_requires_struct",
        'enum Color { Red; }\n'
        'impl Color { func new() { return Color.Red; } }\n',
        "RNT0001",
    ),
    (
        "constructor_missing",
        'struct P { x: int; }\nlet p = P(3);\n',
        "TYP0001",
    ),
    (
        "proto_signature_mismatch",
        'proto Drawable { func draw(self): string; }\n'
        'struct Bad { func draw(self): int { return 1; } }\n'
        'func render(d: Drawable): string { return d.draw(); }\n'
        'let b = Bad {};\n'
        'println(render(b));\n',
        "TYP0001",
    ),
    (
        "proto_missing_method",
        'proto Drawable { func draw(self): string; }\n'
        'struct Bad { x: int; }\n'
        'func render(d: Drawable): string { return d.draw(); }\n'
        'let b = Bad { x: 1 };\n'
        'println(render(b));\n',
        "TYP0001",
    ),
    (
        "proto_duplicate_method",
        'proto P { func f(self); func f(self); }\n',
        "TYP0001",
    ),
    (
        "match_value_undefined",
        'let x = match (1) { case == NOPE => 1; default => 0; };\n',
        "TYP0001",
    ),
    (
        "generic_type_arg_count",
        'func identity<T any>(x: T): T { return x; }\n'
        'let a = identity<int, string>(1);\n',
        "TYP0001",
    ),
    (
        "generic_struct_type_arg_count",
        'struct Box<T any> { value: T; }\n'
        'let a = Box<int, string> { value: 1 };\n',
        "TYP0001",
    ),
    (
        "generic_constraint_violation",
        'func limited<T int | string>(x: T): T { return x; }\n'
        'let b = limited(true);\n',
        "TYP0001",
    ),
    (
        "generic_explicit_arg_type_mismatch",
        'func identity<T any>(x: T): T { return x; }\n'
        'let x = identity<string>(1);\n',
        "TYP0001",
    ),
    (
        "generic_function_value_constraint",
        'func pick<T int | string>(x: T): T { return x; }\n'
        'let g = pick<float>;\n',
        "TYP0001",
    ),
    (
        "generic_inferred_return_mismatch",
        'func identity<T any>(x: T): T { return x; }\n'
        'let s: string = identity(7);\n',
        "TYP0001",
    ),
    (
        "generic_proto_constraint_violation",
        'proto Drawable { func draw(self): string; }\n'
        'struct Bad {}\n'
        'func render<T Drawable>(x: T): T { return x; }\n'
        'let b = render(Bad {});\n',
        "TYP0001",
    ),
    (
        "generic_struct_constraint_violation",
        'struct Limited<T int | string> { value: T; }\n'
        'let b = Limited<bool> { value: true };\n',
        "TYP0001",
    ),
    (
        "generic_struct_field_mismatch",
        'struct Box<T any> { value: T; }\n'
        'let box = Box<int> { value: "bad" };\n',
        "TYP0001",
    ),
    (
        "generic_struct_return_mismatch",
        'struct Box<T any> { value: T; func get(self): T { return self.value; } }\n'
        'let box = Box<int> { value: 3 };\n'
        'let s: string = box.get();\n',
        "TYP0001",
    ),
    (
        "generic_struct_type_mismatch",
        'struct Box<T any> { value: T; }\n'
        'let box = Box<int> { value: 3 };\n'
        'let other: Box<string> = box;\n',
        "TYP0001",
    ),
    (
        "generic_method_arg_mismatch",
        'struct Box<T any> { value: T; func echo(self, v: T): T { return v; } }\n'
        'let box = Box<int> { value: 3 };\n'
        'let bad: int = box.echo("x");\n',
        "TYP0001",
    ),
    (
        "generic_enum_literal_mismatch",
        'enum Option<T any> { None; Some { value: T; } }\n'
        'let o = Option<int>.Some { value: "bad" };\n',
        "TYP0001",
    ),
    (
        "generic_proto_return_mismatch",
        'proto Keyed<K any> { func key(self): K; }\n'
        'func use_key(x: Keyed<int>): string { return x.key(); }\n',
        "TYP0001",
    ),
    (
        "defer_forward_reference",
        'let x = 100;\n'
        'func f() {\n'
        '  defer println(str(x));\n'
        '  let x = 5;\n'
        '}\n'
        'f();\n',
        "RNT0001",
    ),
    (
        "defer_later_shadow",
        'func f() {\n'
        '  let x = 1;\n'
        '  { defer println(str(x)); let x = 2; }\n'
        '}\n'
        'f();\n',
        "RNT0001",
    ),
    (
        "defer_lambda_forward_reference",
        'let x = 100;\n'
        'let f = func() {\n'
        '  defer println(str(x));\n'
        '  let x = 5;\n'
        '};\n'
        'f();\n',
        "RNT0001",
    ),
    (
        "launch_expects_call",
        "let x = launch 1;\n",
        "PAR0001",
    ),
    (
        "launch_wait_expression",
        "func work(): int { return 1; }\n"
        "let t = launch work();\n"
        "let v = launch wait!(t);\n",
        "PAR0001",
    ),
    (
        "wait_macro_args",
        "import std;\nwait!();\n",
        "PAR0001",
    ),
    (
        "wait_non_task",
        "let x = 1;\nlet y = wait!(x);\n",
        "TYP0001",
    ),
    (
        "launch_task_result",
        "func work(): int { return 1; }\n"
        "func as_task(): task<int> { return launch work(); }\n"
        "let t = launch as_task();\n",
        "TYP0001",
    ),
    (
        "task_invariance",
        'struct Dog { name: string; }\n'
        'struct Animal { name: string; }\n'
        'func make_dog(): Dog { return Dog { name: "d" }; }\n'
        'let t: task<Animal> = launch make_dog();\n',
        "TYP0001",
    ),
    (
        "variadic_not_last",
        "func f(...xs: int, y: int): int { return y; }\n",
        "RNT0001",
    ),
    (
        "variadic_multiple",
        "func f(x: int, ...xs: int, ...ys: int): int { return x; }\n",
        "RNT0001",
    ),
    (
        "proto_variadic",
        "proto T { func f(self, ...args: int); }\n",
        "RNT0001",
    ),
    (
        "variadic_rest_type_mismatch",
        'func f(...xs: int): int { return xs.length(); }\n'
        'f(1, "x");\n',
        "TYP0001",
    ),
    (
        "variadic_arity",
        "func f(a: int, ...xs: int): int { return a; }\nf();\n",
        "TYP0001",
    ),
    (
        "label_inline",
        "func f() { goto done; done: return 1; }\nf();\n",
        "PAR0001",
    ),
    (
        "label_empty",
        "func f() {\n  done: ;\n}\n",
        "PAR0001",
    ),
    (
        "default_order",
        "func f(a = 1, b) { return b; }\n",
        "RNT0001",
    ),
    (
        "proto_default_parameter",
        "proto P { func f(self, x: int = 1); }\n",
        "RNT0001",
    ),
    (
        "method_self_default",
        'struct P { x: int; }\n'
        'impl P { func m(self = P { x: 1 }) { return 1; } }\n',
        "RNT0001",
    ),
    (
        "default_arg_type_mismatch",
        'func f(a: int = "bad") { return a; }\n',
        "TYP0001",
    ),
    (
        "default_too_few_args",
        "func f(a: int, b: int = 2): int { return b; }\nf();\n",
        "TYP0001",
    ),
    (
        "decorator_non_callable_function",
        "func bad(fn) { return 42; }\n@bad\nfunc f() { return 1; }\n",
        "TYP0001",
    ),
    (
        "decorator_non_callable_method",
        "func bad(fn) { return 42; }\n"
        "struct P { x: int; }\n"
        "impl P { @bad func m(self) { return 1; } }\n",
        "TYP0001",
    ),
    (
        "decorator_constructor",
        "func dec(fn) { return fn; }\n"
        "struct P { x: int; }\n"
        "impl P { @dec func new(x) { return P { x: x }; } }\n",
        "RNT0001",
    ),
    (
        "decorator_requires_self",
        "func trace(fn) { return fn; }\n"
        "struct P { x: int; }\n"
        "impl P { @trace func m(x) { return x; } }\n",
        "RNT0001",
    ),
    (
        "decorator_self_default",
        "func trace(fn) { return fn; }\n"
        "struct P { x: int; }\n"
        "impl P { @trace func m(self = P { x: 1 }) { return self.x; } }\n",
        "RNT0001",
    ),
    (
        "decorator_on_struct",
        "func dec(fn) { return fn; }\n"
        "@dec\n"
        "struct P { x: int; }\n",
        "PAR0001",
    ),
    (
        "do_block_requires_semicolon",
        'func f() {\n'
        '  do { println("body"); }\n'
        '  println("after");\n'
        '}\n'
        'f();\n',
        "PAR0001",
    ),
    (
        "decorator_destructuring_parameter",
        'func trace(fn) { return fn; }\n'
        'struct P { x: int; }\n'
        'impl P {\n'
        '  @trace\n'
        '  func m(self, [a, b]) { return a + b; }\n'
        '}\n',
        "RNT0001",
    ),
    (
        "generator_element_mismatch",
        'import std;\n'
        'func nums() { yield 1; yield 2; }\n'
        'let xs: list<string> = std.iter.collect(nums());\n',
        "TYP0001",
    ),
    (
        "generator_send_mismatch",
        'import std;\n'
        'func echo(): generator<string, string> {\n'
        '  let x: string = yield "a";\n'
        '  yield x;\n'
        '}\n'
        'std.generator.next(echo(), 1);\n',
        "TYP0001",
    ),
    (
        "weak_requires_ref",
        "weak(1);\n",
        "TYP0001",
    ),
    (
        "ref_rejects_ref",
        "let a = ref(1);\nlet b = ref(a);\n",
        "TYP0001",
    ),
    (
        "function_type_param_mismatch",
        "let f: (int) -> int = func(x: string): int -> 1;\n",
        "TYP0001",
    ),
    (
        "function_type_return_mismatch",
        'let f: (int) -> int = func(x: int): string -> "a";\n',
        "TYP0001",
    ),
    (
        "function_type_call_argument",
        "let f: (int) -> int = func(x: int): int -> x;\n"
        'f("a");\n',
        "TYP0001",
    ),
    (
        "lambda_inference_reject",
        "import std;\n"
        "let f = x -> x[0];\n"
        "f(1);\n",
        "TYP0001",
    ),
    (
        "ref_container_no_wrap",
        "struct Point { x: float; }\n"
        "let points: list<ref Point> = [Point { x: 1.0 }];\n",
        "TYP0001",
    ),
    (
        "optional_chain_narrowing",
        "struct Point { x: int; }\n"
        "func read(p: Point?): int {\n"
        "  let v: int = p?.x;\n"
        "  return v;\n"
        "}\n",
        "TYP0001",
    ),
    (
        "inferred_return_mismatch",
        "func id(x) { return x; }\n"
        "let s: string = id(1);\n",
        "TYP0001",
    ),
    (
        "inferred_param_constraint_reject",
        "import std.ops;\n"
        "func inc(x) { return x + 1; }\n"
        'inc("s");\n',
        "TYP0001",
    ),
    (
        "inferred_param_string_constraint_reject",
        'func cat(x) { return x + "!"; }\n'
        "cat(1);\n",
        "TYP0001",
    ),
    (
        "macro_duplicate_definition",
        'macro a(x: expr) { #x; }\nmacro a(x: expr) { #x; }\n',
        "PAR0001",
        "duplicate macro definition",
    ),
    (
        "macro_duplicate_parameter",
        'macro a(x: expr, x: expr) { 1; }\n',
        "PAR0001",
        "duplicate macro parameter: x",
    ),
    (
        "macro_reserved_recv_parameter",
        'macro a(recv: expr) { #recv; }\n',
        "PAR0001",
        "macro parameter 'recv' is reserved for postfix receivers",
    ),
    (
        "macro_block_parameter_not_last",
        'macro a(body: block, x: expr) { #body }\n',
        "PAR0001",
        "block fragment must be the last parameter",
    ),
    (
        "macro_expr_list_not_last",
        'macro a(xs: expr..., y: expr) { return #y; }\n',
        "PAR0001",
        "expr... fragment must be the last parameter",
    ),
    (
        "macro_unknown_fragment_kind",
        'macro a(x: wat) { 1; }\n',
        "PAR0001",
        "unknown macro fragment: wat",
    ),
    (
        "macro_variadic_requires_expr",
        'macro a(xs: ident...) { 1; }\n',
        "PAR0001",
        "only expr parameters support '...'",
    ),
    (
        "macro_block_constraint_rejected",
        'macro a(b: block[fast]) { #b }\n',
        "PAR0001",
        "only expr, ident and type parameters support constraints",
    ),
    (
        "macro_unknown_expr_constraint",
        'macro a(x: expr[fast]) { return 1; }\n',
        "PAR0001",
        "unknown macro expr constraint: fast",
    ),
    (
        "macro_unknown_ident_constraint_value",
        'macro a(n: ident[fast, safe]) { 1; }\na!(slow);\n',
        "PAR0001",
        "unknown macro ident value: slow",
    ),
    (
        "macro_type_constraint_rejected",
        'macro a(T: type[int, float]) { 1; }\na!(bool);\n',
        "PAR0001",
        "macro type constraint failed: bool",
    ),
    (
        "macro_lvalue_argument_required",
        'macro setv(x: expr[lvalue], v: expr) { #x = #v; }\n'
        'func f(): int { setv!(1 + 2, 7); return 1; }\n',
        "PAR0001",
        "expr argument must be an lvalue",
    ),
    (
        "macro_const_argument_required",
        'macro twice_const(x: expr[const]) { return #x * 2; }\n'
        'func f(): int { let n = 2; return twice_const!(n); }\n',
        "PAR0001",
        "expr argument must be constant",
    ),
    (
        "macro_literal_argument_required",
        'macro keep(x: expr[literal]) { return #x; }\n'
        'func f(): int { return keep!(1 + 2); }\n',
        "PAR0001",
        "expr argument must be a literal",
    ),
    (
        "macro_stringify_requires_ident",
        'macro label(x: expr) { println(#(x)); }\n'
        'func f() { label!(1); }\n',
        "PAR0001",
        "macro stringify requires an ident fragment",
    ),
    (
        "macro_paste_requires_ident",
        'macro bad(a: expr) { let #a ## _count = 1; return 0; }\n'
        'func f(): int { return bad!(1); }\n',
        "PAR0001",
        "identifier paste requires an ident fragment",
    ),
    (
        "macro_recursive_direct",
        'macro a(x: expr) { a!(#x); }\n',
        "PAR0001",
        "recursive user macro calls are not allowed",
    ),
    (
        "macro_recursive_indirect",
        'macro a(x: expr) { b!(#x); }\nmacro b(x: expr) { a!(#x); }\n',
        "PAR0001",
        "recursive user macro calls are not allowed",
    ),
    (
        "macro_wrong_arity",
        'macro a(x: expr, y: expr) { return #x; }\n'
        'func f(): int { return a!(1); }\n',
        "PAR0001",
        "macro expects a different number of arguments",
    ),
    (
        "macro_extra_expr_arguments",
        'macro a(x: expr, y: expr, z: expr...) { #x; }\n'
        'a!(1);\n',
        "PAR0001",
        "macro expects more expression arguments",
    ),
    (
        "macro_unexpected_block",
        'macro a(x: expr) { #x; }\n'
        'func f(): int { return a!(1) { 2; }; }\n',
        "PAR0001",
        "macro does not accept a block",
    ),
    (
        "macro_spread_argument_rejected",
        'macro a(x: expr) { #x; }\n'
        'func f(xs: list<int>): int { return a!(...xs); }\n',
        "PAR0001",
        "macro does not accept spread arguments",
    ),
    (
        "macro_unknown_macro_call",
        'func f(): int { return foo!(1); }\n',
        "PAR0001",
        "macro foo is not a known built-in or user-defined macro",
    ),
    (
        "macro_prefix_used_as_postfix",
        'macro plain(x: expr) { #x + 1; }\n'
        'std.console.write_line(str(1 plain!()));\n',
        "PAR0001",
        "macro plain is not a postfix macro",
    ),
    (
        "macro_postfix_requires_receiver",
        'postfix macro inc() { (#recv) + 1; }\n'
        'func f(): int { return inc!(); }\n',
        "PAR0001",
        "postfix macro inc requires a receiver",
    ),
    (
        "macro_template_declaration_rejected",
        'macro bad() { enum E { A; } return 1; }\n'
        'func f(): int { return bad!(); }\n',
        "PAR0001",
        "macro template cannot generate declarations",
    ),
    (
        "macro_expr_list_as_value",
        'macro bad(xs: expr...) { return #xs; }\n',
        "PAR0001",
        "expr... fragment must be used in an argument list",
    ),
    (
        "macro_block_fragment_as_expr",
        'macro bad(b: block) { let x = #b; return 1; }\n',
        "PAR0001",
        "unexpected macro block fragment",
    ),
    (
        "macro_join_invalid_separator",
        'macro bad(xs: expr...) { return #join(xs, "??"); }\n'
        'func f(): int { return bad!(1, 2); }\n',
        "PAR0001",
        "#join separator is not valid syntax: ??",
    ),
    (
        "macro_join_semicolon_in_args",
        'func add(a: int, b: int): int { return a + b; }\n'
        'macro bad(f: expr, xs: expr) { return #f(#join(xs, \';\')); }\n'
        'func f(): int { return bad!(add, [1, 2]); }\n',
        "PAR0001",
        "#join with ';' cannot splice multiple items into an argument list",
    ),
    (
        "macro_join_comma_in_statements",
        'macro bad(xs: expr...) { #join(xs, \',\'); }\n'
        'bad!(1, 2);\n',
        "PAR0001",
        "#join with ',' cannot splice multiple statements",
    ),
    (
        "macro_each_in_expression",
        'macro a(xs: expr...) { let v = #each(x, xs) { #x; }; return v; }\n'
        'func f(): int { return a!(1); }\n',
        "PAR0001",
        "macro repetition must be used in a statement or argument list",
    ),
    (
        "macro_each_outside_template",
        '#each(x, xs) { 1; }\n',
        "PAR0001",
        "macro repetition is only valid inside a macro template",
    ),
    (
        "macro_each_requires_expr_list",
        'macro a(x: expr) { #each(y, x) { #y; }; }\n',
        "PAR0001",
        "macro repetition expects an expr... fragment",
    ),
    (
        "macro_positional_zero",
        'macro m(v: expr, body: block) { #body }\n'
        'func f(): int { return m!(1) { return #0; }; }\n',
        "PAR0001",
        "invalid macro argument placeholder #0",
    ),
    (
        "macro_positional_out_of_range",
        'macro m(v: expr, body: block) { #body }\n'
        'func f(): int { return m!(1) { return #2; }; }\n',
        "PAR0001",
        "macro argument placeholder #2 is out of range",
    ),
    (
        "macro_named_placeholder_in_block",
        'macro m(v: expr, body: block) { #body }\n'
        'func f(): int { return m!(1) { return #v; }; }\n',
        "PAR0001",
        "named macro placeholder #v is not valid in a macro block",
    ),
    (
        "macro_positional_in_template",
        'macro m(v: expr) { return #1; }\n'
        'func f(): int { return m!(1); }\n',
        "PAR0001",
        "macro argument placeholder #1 is only valid in a macro block",
    ),
    (
        "macro_positional_outside_block",
        'println(str(#1));\n',
        "PAR0001",
        "macro argument placeholder #1 is only valid in a macro block",
    ),
    (
        "macro_type_argument_template_syntax",
        'macro m(T: type) { let x: #T = null; return x; }\n'
        'macro outer(T: type) { return m!(#join([T], \',\')); }\n'
        'func f() { return outer!(int); }\n',
        "PAR0001",
        "type arguments cannot contain template syntax",
    ),
    (
        "macro_type_path_fragments",
        'import std.config;\n'
        'macro mk(b: ident, n: ident) {\n'
        '  let x: #b.#n = std.config.Format.Json;\n'
        '  return x;\n'
        '}\n'
        'func run() { return mk!(config, Format); }\n',
        "PAR0001",
        "type path cannot be assembled from macro fragments",
    ),
    (
        "macro_unknown_placeholder",
        'macro m(x: expr) { return #y; }\n',
        "PAR0001",
        "unknown macro placeholder",
    ),
    (
        "builtin_log_missing_args",
        'import std;\nstd.log.log!(info);\n',
        "PAR0001",
        "macro expects more expression arguments",
    ),
    (
        "builtin_log_rejects_block",
        'import std;\nstd.log.log!(info, "x") { 1; };\n',
        "PAR0001",
        "macro does not accept a block: std.log.log",
    ),
    (
        "builtin_log_level_ident",
        'import std;\nstd.log.log!("info", "x");\n',
        "PAR0001",
        "ident fragment expects a plain identifier: level",
    ),
    (
        "builtin_log_unknown_level",
        'import std;\nstd.log.log!(verbose, "x");\n',
        "PAR0001",
        "unknown macro ident value: verbose",
    ),
    (
        "builtin_log_to_unknown_level",
        'import std;\nlet lg = std.log.new({});\n'
        'std.log.log_to!(lg, verbose, "x");\n',
        "PAR0001",
        "unknown macro ident value: verbose",
    ),
    (
        "builtin_log_to_missing_args",
        'import std;\nlet lg = std.log.new({});\n'
        'std.log.log_to!(lg, debug);\n',
        "PAR0001",
        "macro expects more expression arguments",
    ),
    (
        "builtin_log_alias_unknown",
        'import std;\ninfo!("x");\n',
        "PAR0001",
        "macro info is not a known built-in or user-defined macro",
    ),
    (
        "builtin_capture_requires_block",
        'import std;\nlet r = capture!();\n',
        "PAR0001",
        "macro std.result.capture expects a block",
    ),
    (
        "builtin_capture_rejects_args",
        'import std;\nlet r = capture!(1) {};\n',
        "PAR0001",
        "macro std.result.capture does not accept expression arguments",
    ),
    (
        "builtin_try_requires_block",
        'import std;\ntry!;\n',
        "PAR0001",
        "macro std.error.try expects a block",
    ),
    (
        "builtin_try_rejects_args",
        'import std;\nlet r = try!(1) { 5; };\n',
        "PAR0001",
        "macro std.error.try does not accept expression arguments",
    ),
    (
        "builtin_catch_requires_receiver",
        'import std;\nstd.error.catch!(e) { recover!(1); };\n',
        "PAR0001",
        "postfix macro std.error.catch requires a receiver",
    ),
    (
        "builtin_catch_requires_block",
        'import std;\nlet r = try! { 5; } catch!(e);\n',
        "PAR0001",
        "macro std.error.catch expects a block",
    ),
    (
        "builtin_catch_ident_arg",
        'import std;\nlet r = try! { 5; } catch!(e, 2) { recover!(1); };\n',
        "PAR0001",
        "macro std.error.catch expects 1 identifier argument",
    ),
    (
        "builtin_assert_arity",
        'import std;\nassert!();\n',
        "PAR0001",
        "macro std.assert.that expects 1 or 2 expression arguments",
    ),
    (
        "builtin_assert_rejects_block",
        'import std;\nassert!(true) { 1; };\n',
        "PAR0001",
        "macro std.assert.that does not accept a block",
    ),
    (
        "builtin_assert_rejects_spread",
        'import std;\nlet xs = [true];\nassert!(...xs);\n',
        "PAR0001",
        "macro std.assert.that does not accept spread arguments",
    ),
    (
        "builtin_assert_schema_arity",
        'import std;\nlet x = assert_schema!(1);\n',
        "PAR0001",
        "macro std.assert.schema expects 2 expression arguments",
    ),
    (
        "builtin_lock_requires_block",
        'import std;\nlet m = 1;\nlock!(m);\n',
        "PAR0001",
        "macro std.sync.lock expects a block",
    ),
    (
        "builtin_lock_target_ident",
        'import std;\nlet m = 1;\nlock!(m + 1) { }\n',
        "PAR0001",
        "macro std.sync.lock target must be a simple identifier",
    ),
    (
        "builtin_lock_as_binding_ident",
        'import std;\nlet m = 1;\nlock_as!(m, 1) { }\n',
        "PAR0001",
        "macro std.sync.lock_as binding name must be an identifier",
    ),
    (
        "builtin_lock_as_arity",
        'import std;\nlet m = 1;\nlock_as!(m) { }\n',
        "PAR0001",
        "macro std.sync.lock_as expects a place and a binding name",
    ),
    (
        "builtin_lock_rejects_spread",
        'import std;\nlet xs = [1];\nlock!(...xs) { };\n',
        "PAR0001",
        "macro std.sync.lock does not accept spread arguments",
    ),
    (
        "builtin_postfix_receiver_rejected",
        'import std;\nstd.console.write_line(str(1 fail!()));\n',
        "PAR0001",
        "macro std.error.fail does not accept a postfix receiver",
    ),
    (
        "builtin_fail_extra_args",
        'import std;\nstd.error.fail!(1, 2);\n',
        "PAR0001",
        "macro std.error.fail expects 0 or 1 arguments",
    ),
    (
        "builtin_fail_rejects_block",
        'import std;\nfail! { std.console.write_line(1); };\n',
        "PAR0001",
        "macro std.error.fail does not accept a block",
    ),    (
        "is_function_type_rejected",
        'func f(x: any): bool { return x is (int) -> int; }\n',
        "PAR0001",
        "function type signatures are not allowed in 'is'",
    ),
    (
        "is_requires_type",
        "let a = 1 is ;\n",
        "PAR0001",
    ),
    (
        "missing_semicolon_expression_recovery",
        "let a = 1;\na + 1\na + 2\n",
        "PAR0001",
        "missing ';' after expression",
    ),
    (
        "missing_semicolon_let_recovery",
        "let a = 1\nlet b = 2\n",
        "PAR0001",
        "unexpected end of line, expecting **, **=, ?., on, and, or, ...",
    ),
    (
        "generic_callable_return_mismatch",
        "func id(x) { return x; }\n"
        "let g = id;\n"
        "let bad: bool = g(1);\n",
        "TYP0001",
    ),
    (
        "generic_lambda_return_mismatch",
        "let id = x -> x;\n"
        "let bad: bool = id(1);\n",
        "TYP0001",
    ),
    (
        "generic_lambda_constraint_reject",
        "import std.ops;\n"
        "let inc = x -> x + 1;\n"
        'inc("s");\n',
        "TYP0001",
    ),
    (
        "generic_callback_return_mismatch",
        "func map2<T any, U any>(x: T, f: (T) -> U): U { return f(x); }\n"
        "let bad: bool = map2(1, x -> x + 1);\n",
        "TYP0001",
    ),
    (
        "generic_default_constraint_reject",
        "struct Bad<T int | string = bool> { }\n",
        "TYP0001",
        "does not satisfy the constraint",
    ),
    (
        "generic_protocol_constraint_reject",
        "proto PairKeyed<K any> {\n"
        "  func first(self): K;\n"
        "  func second(self): K;\n"
        "}\n"
        "struct Bad {\n"
        "  func first(self): int { return 1; }\n"
        "  func second(self): string { return \"x\"; }\n"
        "}\n"
        "func need<T PairKeyed>(x: T): T { return x; }\n"
        "let a = need(Bad {});\n",
        "TYP0001",
        "does not satisfy generic constraint for need",
    ),
    (
        "generic_ref_constraint_reject",
        "func keep<T>(x: T): T { return x; }\n"
        "keep(ref(1));\n",
        "TYP0001",
        "does not satisfy generic constraint for keep",
    ),
    (
        "generic_container_mismatch",
        "import std;\n"
        "let s: set<int> = std.set.from_list([1]);\n"
        's = std.set.add(s, "a");\n',
        "TYP0001",
        "expected int, got string",
    ),
    (
        "nullable_flow_narrowing_reject",
        "func takes_string(v: string) { }\n"
        "func f(x: int?) {\n"
        "  if (x == null) { return; }\n"
        "  takes_string(x);\n"
        "}\n",
        "TYP0001",
        "expected string, got int",
    ),
    (
        "flow_assignment_join_reject",
        "func takes_bool(v: bool) { }\n"
        "func f(c: bool) {\n"
        "  let x = 1;\n"
        '  if c { x = "s"; } else { x = 2.5; }\n'
        "  takes_bool(x);\n"
        "}\n",
        "TYP0001",
        "expected bool, got union<string, float>",
    ),
    (
        "implicit_any_boundary_reject",
        "let v: any = 1;\n"
        "let xs: list<int> = v;\n",
        "TYP0001",
        "implicit any assigned to list<int>",
    ),
    (
        "implicit_any_element_reject",
        "func give(): any { return 1; }\n"
        "let xs: list<int> = [give()];\n",
        "TYP0001",
        "implicit any assigned to int",
    ),
    (
        "callback_return_mismatch",
        "import std;\n"
        "let xs: list<int> = [1];\n"
        "std.list.filter(xs, x -> x);\n",
        "TYP0001",
        "expected bool, got int",
    ),
    (
        "union_method_return_mismatch",
        "struct A { func m(self): int { return 1; } }\n"
        "struct B { func m(self): int { return 2; } }\n"
        "func f(v: A | B): string { return v.m(); }\n",
        "TYP0001",
        "expected string, got int",
    ),
    (
        "intersection_index_mismatch",
        "struct A { func at(self, i: int): int { return i; } }\n"
        "struct B { }\n"
        "func f(v: A & B): string { return v[0]; }\n",
        "TYP0001",
        "expected string, got int",
    ),
    (
        "optional_union_field_mismatch",
        "struct A { f: int; }\n"
        "struct B { f: int; }\n"
        "func f(v: A | B) {\n"
        "  let y = v?.f;\n"
        "  let s: string = y;\n"
        "}\n",
        "TYP0001",
        "expected string, got int?",
    ),
    (
        "implicit_container_any_reject",
        "import std;\n"
        "let xs: list<int> = [1];\n"
        "let f: any = x -> x;\n"
        "let ys: list<int> = std.list.map(xs, f);\n",
        "TYP0001",
        "implicit list<any> assigned to list<int>",
    ),
    (
        "container_method_arg_mismatch",
        "import std;\n"
        "let d: dict<string, int> = {\"a\": 1};\n"
        "d.has(1);\n",
        "TYP0001",
        "expected string, got int",
    ),
]

# (name, source, expected runtime error message)
RUNTIME_ERROR_CASES = [
    (
        "destructure_redefinition",
        'let [a, b] = [1, 2];\nlet [a, d] = [3, 4];\n',
        "symbol repeated a",
    ),
    (
        "match_non_exhaustive",
        'enum E { A; B; }\nlet e = E.A;\n'
        'let r = match (e) {\n  case E.A => 1;\n};\nprintln(r);\n',
        "match is not exhaustive: missing E.B",
    ),
    (
        "destructure_list_mismatch",
        "let [a, b] = [1];\nprintln(a);\n",
        "destructuring pattern did not match list",
    ),
    (
        "destructure_wrong_type",
        "struct P { x: int; }\nlet P { x: px } = 123;\nprintln(px);\n",
        "destructuring pattern did not match int",
    ),
    (
        "match_unknown_field",
        'struct P { x: int; }\nlet p = P { x: 1 };\n'
        'let r = match (p) {\n  case P { z: zz } => zz;\n  default => 0;\n};\n'
        'println(r);\n',
        "unknown field z in P",
    ),
    (
        "match_unknown_variant",
        'enum E { A; }\nlet e = E.A;\n'
        'let r = match (e) {\n  case E.B => 1;\n  default => 0;\n};\n'
        'println(r);\n',
        "unknown enum variant E.B",
    ),
    (
        "match_duplicate_binding",
        'let l = [1, 2];\nlet r = match (l) {\n'
        '  case [x, x] => x;\n  default => 0;\n};\nprintln(r);\n',
        "pattern binds x more than once",
    ),
    (
        "match_const_binding_assign",
        'let x = [1, 2];\nlet r = match (x) {\n'
        '  case [a, b] => { a = 10; a; }\n  default => 0;\n};\nprintln(r);\n',
        "cannot assign to constant a",
    ),
    (
        "const_destructure_assign",
        'const [a, b] = [1, 2];\na = 5;\nprintln(a);\n',
        "cannot assign to constant a",
    ),
    (
        "const_multi_target_assign",
        "const c, d = (1, 2);\nc = 5;\nprintln(c);\n",
        "cannot assign to constant c",
    ),
    (
        "char_byte_non_ascii",
        "let b = byte(128);\nprintln(str(char(b)));\n",
        "char() byte is not an ASCII character",
    ),
    (
        "constructor_not_instance_method",
        'struct Point { x: float; }\n'
        'impl Point { func new(x) { return Point { x: x }; } }\n'
        'let p = Point.new(1.0);\n'
        'p.new(2.0);\n',
        "field new not found in Point",
    ),
    (
        "proto_runtime_conformance",
        'proto Drawable { func draw(self): string; }\n'
        'struct Bad { x: int; }\n'
        'func render(d: Drawable): string { return d.draw(); }\n'
        'let b: any = Bad { x: 1 };\n'
        'println(render(b));\n',
        "function render argument 1 (d) expects Drawable, got Bad",
    ),
    (
        "proto_return_mismatch_any",
        'proto Drawable { func draw(self): string; }\n'
        'struct Bad { func draw(self): int { return 1; } }\n'
        'func render(d: Drawable): string { return d.draw(); }\n'
        'let b: any = Bad {};\n'
        'println(render(b));\n',
        "function render argument 1 (d) expects Drawable, got Bad",
    ),
    (
        "task_failure_propagates",
        "func fail_task(): int {\n"
        "  let xs: list<int> = [1];\n"
        "  return xs[5];\n"
        "}\n"
        "let v: int = await fail_task();\n"
        "println(str(v));\n",
        "list index 5 out of range",
    ),
    (
        "defer_runs_on_error",
        'func boom(): int {\n'
        '  defer println("cleanup");\n'
        '  let x = 1 / 0;\n'
        '  return x;\n'
        '}\n'
        'println(str(boom()));\n',
        "division by zero",
    ),
    (
        "defer_root_rejected",
        'defer println("root");\n'
        'println("body");\n',
        "defer is only allowed inside a function or block",
    ),
    (
        "weak_read_only_field",
        "import std;\n"
        "struct Node { value: int; }\n"
        "let n = ref Node { value: 1 };\n"
        "let w: weak Node = n;\n"
        "println(str(w.value));\n",
        "weak values only support upgrade(), not .value",
    ),
    (
        "weak_write_through",
        "import std;\n"
        "struct Node { value: int; }\n"
        "let n = ref Node { value: 1 };\n"
        "let w: weak Node = n;\n"
        "w.value = 2;\n",
        "cannot write through a weak reference; upgrade it first",
    ),
    (
        "spread_expects_list",
        "func f(...xs: int): int { return xs.length(); }\n"
        "f(...1);\n",
        "spread expects a list, got int",
    ),
    (
        "variadic_rest_runtime_type",
        "func f(...xs: int): int { return xs.length(); }\n"
        'let bad: list<any> = [1, "x"];\n'
        "println(str(f(...bad)));\n",
        "function f rest argument 2 expects int, got string",
    ),
    (
        "struct_spread_must_be_first",
        "struct P { x: int; y: int; }\n"
        "let p = P { x: 1, y: 2 };\n"
        "let q = P { x: 9, ...p };\n",
        "struct spread must come first",
    ),
    (
        "struct_spread_type_mismatch",
        "struct P { x: int; y: int; }\n"
        "struct Q { x: int; y: int; }\n"
        "let p = Q { x: 1, y: 2 };\n"
        "let r = P { ...p };\n",
        "struct spread expects P, got Q",
    ),
    (
        "goto_missing_target",
        "func f() { goto missing; }\nf();\n",
        "goto target missing not found in this block",
    ),
    (
        "goto_cross_let_forward",
        "func f() {\n"
        "  goto done;\n"
        "  let x = 1;\n"
        "  done: return x;\n"
        "}\n"
        "f();\n",
        "goto cannot cross a let or const declaration",
    ),
    (
        "goto_cross_let_backward",
        "func f() {\n"
        "  top: println(str(1));\n"
        "  let x = 1;\n"
        "  goto top;\n"
        "}\n"
        "f();\n",
        "goto cannot cross a let or const declaration",
    ),
    (
        "duplicate_label",
        "func f() {\n"
        "  a: return 1;\n"
        "  a: return 2;\n"
        "}\n"
        "f();\n",
        "duplicate label a",
    ),
    (
        "break_target_not_enclosing",
        "func f() {\n"
        '  done: println("bad");\n'
        "  break done;\n"
        "  return 1;\n"
        "}\n"
        "f();\n",
        "break target done is not an enclosing loop or switch",
    ),
    (
        "break_target_missing",
        "func f() {\n"
        "  break missing;\n"
        "  return 1;\n"
        "}\n"
        "f();\n",
        "break target missing not found in this function",
    ),
    (
        "continue_target_switch",
        "func f() {\n"
        "  sw: switch (1) {\n"
        "    case 1 => { continue sw; }\n"
        "    default => { }\n"
        "  }\n"
        "  return 1;\n"
        "}\n"
        "f();\n",
        "continue target sw is not an enclosing loop",
    ),
    (
        "default_value_type",
        'let bad: any = "oops";\n'
        "func f(x: int = bad): int { return x; }\n"
        "println(str(f()));\n",
        "function f parameter x default expects int, got string",
    ),
    (
        "decorator_missing_symbol",
        "struct P { x: int; }\n"
        "impl P { @not_defined func m(self) { return self.x; } }\n"
        "let p = P { x: 1 };\n"
        "println(str(p.m()));\n",
        "symbol not found not_defined",
    ),
    (
        "decorator_inout_body_called_twice",
        "func twice(fn) {\n"
        "  return func(...args) { fn(...args); return fn(...args); };\n"
        "}\n"
        "struct D {\n"
        "  n: int;\n"
        "  @twice\n"
        "  func bump(&self) { self.n = self.n + 1; }\n"
        "}\n"
        "let d = D { n: 0 };\n"
        "d.bump();\n",
        "called its body more than once",
    ),
    (
        "decorator_inout_body_delayed",
        "let saved = null;\n"
        "func defer_call(fn) {\n"
        "  saved = fn;\n"
        "  return func(...args) { return null; };\n"
        "}\n"
        "struct D {\n"
        "  n: int;\n"
        "  @defer_call\n"
        "  func bump(&self) { self.n = self.n + 1; }\n"
        "}\n"
        "let d = D { n: 0 };\n"
        "d.bump();\n"
        "saved(d);\n",
        "called after its decorator returned",
    ),
    (
        "on_error_handler_fallthrough",
        "import std;\n"
        "func boom() { std.error.fail!(\"bad\"); }\n"
        "func bad_handler() {\n"
        "  let x = boom() on error(e) { println(\"handler\"); };\n"
        "  return x;\n"
        "}\n"
        "println(str(bad_handler()));\n",
        "error handler must end with recover, pass, or fail",
    ),
    (
        "parameter_pattern_mismatch",
        "func f([a, b]) { return a + b; }\n"
        "println(str(f([1])));\n",
        "function parameter does not match its pattern",
    ),
    (
        "membership_int_not_iterable",
        'import std;\nstd.console.write_line(str(1 in 5));\n',
        "operator in is not defined for int",
    ),
    (
        "membership_string_requires_text",
        'import std;\nstd.console.write_line(str(1 in "abc"));\n',
        "operator in expects string or char on the left of string, got int",
    ),
    (
        "membership_unhashable_dict_key",
        'import std;\nstd.console.write_line(str([] in {"a": 1}));\n',
        "operator in: dict key must be",
    ),
    (
        "package_entry_name_mismatch",
        'package other { println("o"); }\n',
        'entry package must be "main"; got "other"',
    ),
]


def _depth_include_files():
    files = {}
    for i in range(69):
        files[f"d{i}.ski"] = f'include "d{i + 1}.ski";\n'
    files["d69.ski"] = "func deep_value() { return 7; }\n"
    files["main.ski"] = 'include "d0.ski";\n'
    return files


INCLUDE_CASES = [
    {
        "name": "include_declarations",
        "files": {
            "shared/dep.ski": (
                "package dep {\n"
                "  export func twice(x) { return x * 2; }\n"
                "}\n"
            ),
            "shared/helpers.ski": (
                "import std;\n"
                "import .dep;\n"
                "let header_value = 5;\n"
                "func greet(name) {\n"
                '  return "hi " + name + " " + str(dep.twice(header_value));\n'
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                'include "shared/helpers.ski";\n'
                'include "shared/helpers.ski";\n'
                'std.console.write_line(greet("main"));\n'
                "std.console.write_line(str(header_value));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "hi main 10\n5\n",
        "check_direct": True,
    },
    {
        "name": "include_package_identity_and_relative_import",
        "files": {
            "proj/module.ski": (
                "module proj {\n"
                "  export package pkg as pkg;\n"
                "}\n"
            ),
            "proj/shared/dep.ski": (
                "package dep {\n"
                "  export func twice(x) { return x * 2; }\n"
                "}\n"
            ),
            "proj/shared/helpers.ski": (
                "import std;\n"
                "import .dep;\n"
                "let header_value = 5;\n"
                "struct Box { x: int; }\n"
                "func describe(name) {\n"
                '  return std.type.package_name(Box { x: 1 }) + ":" + name +'
                ' ":" + str(dep.twice(header_value));\n'
                "}\n"
            ),
            "proj/pkg.ski": (
                "package pkg {\n"
                '  include "shared/helpers.ski";\n'
                '  export func info() { return describe("pkg"); }\n'
                "}\n"
            ),
            "shared/entry.ski": (
                "import std;\n"
                "struct EntryBox { x: int; }\n"
                "func entry_desc() {\n"
                '  return std.type.package_name(EntryBox { x: 2 }) + ":entry";\n'
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import proj.pkg as pkg;\n"
                'include "shared/entry.ski";\n'
                "std.console.write_line(pkg.info());\n"
                "std.console.write_line(entry_desc());\n"
            ),
        },
        "entry": "main.ski",
        "expected": "proj.pkg:pkg:10\nmain:entry\n",
        "check_direct": True,
    },
    {
        "name": "include_absolute_path",
        "files": {
            "shared/value.ski": "let shared_value = 9;\n",
            "main.ski": (
                "import std;\n"
                'include "{{ABS:shared/value.ski}}";\n'
                "std.console.write_line(str(shared_value));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "9\n",
        "check_direct": True,
    },
    {
        "name": "include_impl_from_fragment",
        "files": {
            "frag.ski": "struct Box { x: int = 3; }\n",
            "main.ski": (
                "import std;\n"
                'include "frag.ski";\n'
                "impl Box {\n"
                "  func twice(self): int { return self.x * 2; }\n"
                "}\n"
                "let b = Box {};\n"
                "std.console.write_line(str(b.twice()));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "6\n",
        "check_direct": True,
    },
    {
        "name": "include_nested_relative",
        "files": {
            "shared/three.ski": "func three() { return 20; }\n",
            "shared/inner/two.ski": (
                'include "../three.ski";\n'
                "func two() { return three() + 1; }\n"
            ),
            "shared/one.ski": (
                'include "inner/two.ski";\n'
                "func one() { return two() + 1; }\n"
            ),
            "main.ski": (
                "import std;\n"
                'include "shared/one.ski";\n'
                'include "shared/three.ski";\n'
                'include "shared/one.ski";\n'
                "std.console.write_line(str(one()) + \":\" + str(three()));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "22:20\n",
        "check_direct": False,
    },
    {
        "name": "macro_cross_package_mixed_import",
        "files": {
            "util.ski": (
                "import std;\n"
                'std.console.write_line("UTIL RAN");\n'
                "package util {\n"
                "  export func twice() { return 7; }\n"
                "  export macro twice(x: expr) { #x * 2; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {twice, twice! as t} from util;\n"
                "func test(): int { return t!(21) + twice(); }\n"
                "std.console.write_line(str(test()));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "UTIL RAN\n49\n",
        "check_direct": True,
    },
    {
        "name": "macro_cross_package_pure_import",
        "files": {
            "util.ski": (
                "import std;\n"
                'std.console.write_line("UTIL RAN");\n'
                "package util {\n"
                "  export macro twice(x: expr) { #x * 2; }\n"
                "  macro scale(x: expr) { #x * 3; }\n"
                "  export macro triple(x: expr) { scale!(#x); }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {triple!} from util;\n"
                "func test(): int { return triple!(7); }\n"
                "std.console.write_line(str(test()));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "21\n",
        "check_direct": True,
    },
    {
        "name": "macro_cross_package_postfix_hygiene",
        "files": {
            "util.ski": (
                "import std;\n"
                'std.console.write_line("UTIL RAN");\n'
                "package util {\n"
                "  export macro wrap2(value: expr, body: block) {\n"
                "    let tmp = #value;\n"
                "    #body\n"
                "    return tmp;\n"
                "  }\n"
                "  export postfix macro inc() { (#recv) + 1; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {wrap2!, inc!} from util;\n"
                "func test(): int {\n"
                "  let tmp = 100;\n"
                "  return wrap2!(1 + 2) { tmp = 999; };\n"
                "}\n"
                "std.console.write_line(str(4 inc!()));\n"
                "std.console.write_line(str(test()));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "5\n3\n",
        "check_direct": True,
    },
    {
        "name": "macro_cross_package_chain",
        "files": {
            "helpers.ski": (
                "package helpers {\n"
                "  export macro scale(x: expr) { #x * 3; }\n"
                "}\n"
            ),
            "chain.ski": (
                "package chain {\n"
                "  import {scale!} from helpers;\n"
                "  export macro six(x: expr) { scale!(#x) * 2; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {six!} from chain;\n"
                "func test(): int { return six!(7); }\n"
                "std.console.write_line(str(test()));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "42\n",
        "check_direct": True,
    },
    {
        "name": "macro_cross_package_local_override",
        "files": {
            "util.ski": (
                "package util {\n"
                "  export macro twice(x: expr) { #x * 2; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {twice!} from util;\n"
                "macro twice(x: expr) { #x * 3; }\n"
                "func test(): int { return twice!(7); }\n"
                "std.console.write_line(str(test()));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "21\n",
        "check_direct": True,
    },
    {
        "name": "macro_cross_package_type_resolution",
        "files": {
            "types.ski": (
                "package types {\n"
                "  export struct P { x: int; }\n"
                "  export enum Opt { None; Some { value: int; } }\n"
                "  export func make() { return P { x: 7 }; }\n"
                "  export macro typed() {\n"
                "    let x: P = types.make();\n"
                "    return x.x;\n"
                "  }\n"
                "  export macro local_lit() {\n"
                "    let p = P { x: 11 };\n"
                "    return p.x;\n"
                "  }\n"
                "  export macro local_enum() {\n"
                "    let o = Opt.Some { value: 12 };\n"
                "    return o.value;\n"
                "  }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import types;\n"
                "import types as lib;\n"
                "import {typed!, local_lit!, local_enum!} from types;\n"
                "struct P { y: string; }\n"
                "func test_typed(): int { return typed!(); }\n"
                "func test_lit(): int { return local_lit!(); }\n"
                "func test_enum(): int { return local_enum!(); }\n"
                "std.console.write_line(str(test_typed()));\n"
                "std.console.write_line(str(test_lit()));\n"
                "std.console.write_line(str(test_enum()));\n"
                "std.console.write_line(str(lib.P { x: 13 }.x));\n"
                "std.console.write_line(str(lib.Opt.Some { value: 14 }.value));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "7\n11\n12\n13\n14\n",
        "check_direct": True,
    },
    {
        "name": "module_import_type_resolution",
        "files": {
            "aa.ski": (
                "package aa {\n"
                "  export struct Point {\n"
                "    x: int;\n"
                '    func name(self): string { return "p"; }\n'
                "  }\n"
                "  export enum Color { Red; Blue; }\n"
                "  proto Named {\n"
                "    func name(self): string;\n"
                '    func label(self): string { return "L"; }\n'
                "  }\n"
                "  export let answer: int = 42;\n"
                "  export func make(): Point { return Point { x: 7 }; }\n"
                "  export func greet(n: int): string { return str(n); }\n"
                "  export func show(v: Named): string {\n"
                '    return v.label() + ":" + v.name();\n'
                "  }\n"
                "  export func id<T any>(x: T): T { return x; }\n"
                "  struct Secret { y: int; }\n"
                "}\n"
            ),
            "bb.ski": (
                "package bb {\n"
                "  export func base(): int { return 40; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import aa;\n"
                "import aa as lib;\n"
                "import .bb;\n"
                "struct Good {\n"
                "  y: int;\n"
                '  func name(self): string { return "g"; }\n'
                "}\n"
                "func need(v: aa.Named): string { return v.label(); }\n"
                "let p = aa.make();\n"
                "let q: lib.Point = lib.Point { x: 9 };\n"
                "let g = Good { y: 1 };\n"
                "std.console.write_line(str(p.x));\n"
                "std.console.write_line(str(q.x));\n"
                "std.console.write_line(aa.greet(5));\n"
                "std.console.write_line(str(aa.answer));\n"
                "std.console.write_line(str(aa.Color.Blue));\n"
                "std.console.write_line(aa.show(p));\n"
                "std.console.write_line(str(aa.id(11)));\n"
                "std.console.write_line(need(g));\n"
                "std.console.write_line(g.label());\n"
                "std.console.write_line(str(bb.base() + 2));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "7\n9\n5\n42\nColor.Blue\nL:p\n11\nL\nL\n42\n",
        "check_direct": True,
    },
    {
        "name": "module_import_nested_path",
        "files": {
            "aa/bb.ski": (
                "package bb {\n"
                "  export struct T { x: int; }\n"
                "  export func make(): T { return T { x: 5 }; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import aa.bb;\n"
                "let t: bb.T = bb.make();\n"
                "std.console.write_line(str(t.x));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "5\n",
        "check_direct": True,
    },
    {
        "name": "module_manifest_exports_selection",
        "files": {
            "math/module.ski": (
                "module math {\n"
                "  export add.add;\n"
                "  export add.pkg_name;\n"
                "  export add.mod_name;\n"
                "  export vector.sum as sum;\n"
                "  export internal.helpers.normalize as normalize;\n"
                "  export package internal.helpers as helpers;\n"
                "}\n"
            ),
            "math/add.ski": (
                "import std;\n"
                "package add {\n"
                "  export struct Item { value: int; }\n"
                "  export func add(a: int, b: int): int { return a + b; }\n"
                "  export func make(): Item { return Item { value: 7 }; }\n"
                "  export func pkg_name(): string {\n"
                "    return std.type.package_name(Item { value: 1 });\n"
                "  }\n"
                "  export func mod_name(): string {\n"
                '    return std.meta.type_info(Item { value: 1 })["module"];\n'
                "  }\n"
                "}\n"
            ),
            "math/vector.ski": (
                "package vector {\n"
                "  import .internal.helpers;\n"
                "  export func sum(xs) {\n"
                "    return helpers.normalize(xs[0] + xs[1]);\n"
                "  }\n"
                "}\n"
            ),
            "math/internal/helpers.ski": (
                "package helpers {\n"
                "  export func normalize(x) { return x + 1; }\n"
                '  export func tag() { return "helpers"; }\n'
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import math;\n"
                "import math.helpers as h;\n"
                "import {add, normalize as norm} from math;\n"
                "std.console.write_line(str(math.add(2, 3)));\n"
                "std.console.write_line(str(math.sum([4, 5])));\n"
                "std.console.write_line(str(math.normalize(41)));\n"
                "std.console.write_line(str(math.helpers.tag()));\n"
                "std.console.write_line(str(h.tag()));\n"
                "std.console.write_line(str(add(4, 5)));\n"
                "std.console.write_line(str(norm(9)));\n"
                "std.console.write_line(math.pkg_name());\n"
                "std.console.write_line(math.mod_name());\n"
            ),
        },
        "entry": "main.ski",
        "expected": (
            "5\n10\n42\nhelpers\nhelpers\n9\n10\nmath.add\nmath\n"
        ),
        "check_direct": True,
    },
    {
        "name": "module_project_import",
        "files": {
            ".skiroot": "",
            "math/module.ski": (
                "module math {\n"
                "  export add.describe;\n"
                "  export add.module_of;\n"
                "}\n"
            ),
            "math/add.ski": (
                "import std;\n"
                "package add {\n"
                "  export struct T { x: int; }\n"
                "  export func describe(): string {\n"
                "    return std.type.package_name(T { x: 1 });\n"
                "  }\n"
                "  export func module_of(): string {\n"
                '    return std.meta.type_info(T { x: 1 })["module"];\n'
                "  }\n"
                "}\n"
            ),
            "app/main.ski": (
                "import std;\n"
                "import @math;\n"
                "std.console.write_line(math.describe());\n"
                "std.console.write_line(math.module_of());\n"
            ),
        },
        "entry": "app/main.ski",
        "expected": "math.add\nmath\n",
        "check_direct": True,
    },
    {
        "name": "module_package_reexport",
        "files": {
            "origin.ski": (
                "package origin {\n"
                "  export struct Item { value: int; }\n"
                "  export func make(): Item { return Item { value: 7 }; }\n"
                "  export let answer: int = 42;\n"
                "}\n"
            ),
            "facade.ski": (
                "package facade {\n"
                "  import {Item, make, answer} from origin;\n"
                "  export Item;\n"
                "  export make;\n"
                "  export answer;\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import facade;\n"
                "let item: facade.Item = facade.make();\n"
                "std.console.write_line(str(item.value));\n"
                "std.console.write_line(str(facade.answer));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "7\n42\n",
        "check_direct": True,
    },
    {
        "name": "selective_value_import_runtime",
        "files": {
            "aa.ski": (
                "package aa {\n"
                "  export struct Point { x: int; }\n"
                "  export enum Color { Red; Blue; }\n"
                "  export let answer: int = 42;\n"
                "  export func make(): Point { return Point { x: 7 }; }\n"
                "  export func id<T any>(x: T): T { return x; }\n"
                "  struct Secret { x: int; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {Point as P, Color as C, answer as a, make as mk,"
                " id} from aa;\n"
                "let p: P = mk();\n"
                "let q: P = P { x: 9 };\n"
                "let c: C = C.Blue;\n"
                'std.console.write_line(str(p.x) + ":" + str(q.x));\n'
                "std.console.write_line(str(c));\n"
                "std.console.write_line(str(a));\n"
                'std.console.write_line(str(id(5)) + ":" + id<string>("z"));\n'
            ),
        },
        "entry": "main.ski",
        "expected": "7:9\nColor.Blue\n42\n5:z\n",
        "check_direct": True,
    },
]


INCLUDE_ERROR_CASES = [
    {
        "name": "include_cycle",
        "files": {
            "a.ski": 'include "b.ski";\n',
            "b.ski": 'include "a.ski";\n',
            "main.ski": 'include "a.ski";\n',
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "cyclic include",
    },
    {
        "name": "include_missing",
        "files": {
            "main.ski": 'include "missing.ski";\n',
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "include file not found",
    },
    {
        "name": "include_rejects_executable_statement",
        "files": {
            "bad.ski": (
                "import std;\n"
                'std.console.write_line("nope");\n'
            ),
            "main.ski": 'include "bad.ski";\n',
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "include file may only contain declarations",
    },
    {
        "name": "include_rejects_package_declaration",
        "files": {
            "bad.ski": "package bad { export func f() { return 1; } }\n",
            "main.ski": 'include "bad.ski";\n',
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "include file may only contain declarations",
    },
    {
        "name": "include_rejects_function_include",
        "files": {
            "ok.ski": "func ok() { return 1; }\n",
            "main.ski": (
                "import std;\n"
                "func outer() {\n"
                '  include "ok.ski";\n'
                "  return 1;\n"
                "}\n"
                "std.console.write_line(str(outer()));\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "include is only allowed at declaration level",
    },
    {
        "name": "include_depth_limit",
        "files": _depth_include_files(),
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "include depth limit exceeded",
    },
    {
        "name": "include_type_error_in_fragment",
        "files": {
            "frag.ski": 'func bad(): int { return "oops"; }\n',
            "main.ski": 'include "frag.ski";\n',
        },
        "entry": "main.ski",
        "code": "TYP0001",
        "message": "",
    },
    {
        "name": "macro_missing_export",
        "files": {
            "util.ski": (
                "package util {\n"
                "  export macro twice(x: expr) { #x * 2; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {missing!} from util;\n"
                "std.console.write_line(1);\n"
            ),
        },
        "entry": "main.ski",
        "code": "PAR0001",
        "message": "macro not exported by package: missing",
    },
    {
        "name": "macro_no_exports",
        "files": {
            "util.ski": (
                "package util {\n"
                "  macro private_only(x: expr) { #x * 2; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {private_only!} from util;\n"
                "std.console.write_line(1);\n"
            ),
        },
        "entry": "main.ski",
        "code": "PAR0001",
        "message": "package has no macro exports: util",
    },
    {
        "name": "macro_duplicate_import_alias",
        "files": {
            "util.ski": (
                "package util {\n"
                "  export macro twice(x: expr) { #x * 2; }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {twice!, twice! as twice} from util;\n"
                "std.console.write_line(1);\n"
            ),
        },
        "entry": "main.ski",
        "code": "PAR0001",
        "message": "duplicate import alias",
    },
    {
        "name": "macro_cyclic_import",
        "files": {
            "a.ski": (
                "package a {\n"
                "  import {bm!} from b;\n"
                "  export macro am(x: expr) { bm!(#x); }\n"
                "}\n"
            ),
            "b.ski": (
                "package b {\n"
                "  import {am!} from a;\n"
                "  export macro bm(x: expr) { am!(#x); }\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                "import {am!} from a;\n"
                "std.console.write_line(1);\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "cyclic macro import",
    },
    {
        "name": "module_import_field_mismatch",
        "files": {
            "aa.ski": (
                "package aa {\n"
                "  export struct P { x: int; }\n"
                "  export func make(): P { return P { x: 7 }; }\n"
                "}\n"
            ),
            "main.ski": (
                "import aa;\n"
                "let s: string = aa.make().x;\n"
            ),
        },
        "entry": "main.ski",
        "code": "TYP0001",
        "message": "expected string, got int",
    },
    {
        "name": "module_import_protocol_mismatch",
        "files": {
            "aa.ski": (
                "package aa {\n"
                "  proto Named { func name(self): string; }\n"
                "  export func need(v: Named): string { return v.name(); }\n"
                "}\n"
            ),
            "main.ski": (
                "import aa;\n"
                "struct Bad { x: int; }\n"
                "let b = Bad { x: 1 };\n"
                "aa.need(b);\n"
            ),
        },
        "entry": "main.ski",
        "code": "TYP0001",
        "message": "expected aa.Named, got Bad",
    },
    {
        "name": "module_import_generic_constraint",
        "files": {
            "aa.ski": (
                "package aa {\n"
                "  proto Named { func name(self): string; }\n"
                "  export func take<T Named>(x: T): string {\n"
                "    return x.name();\n"
                "  }\n"
                "}\n"
            ),
            "main.ski": (
                "import aa;\n"
                "struct Bad { x: int; }\n"
                "let b = Bad { x: 1 };\n"
                "aa.take(b);\n"
            ),
        },
        "entry": "main.ski",
        "code": "TYP0001",
        "message": "type argument Bad does not satisfy generic constraint for take",
    },
    {
        "name": "module_import_private_type",
        "files": {
            "aa.ski": (
                "package aa {\n"
                "  struct Secret { y: int; }\n"
                "}\n"
            ),
            "main.ski": (
                "import aa;\n"
                "let p = aa.Secret { y: 1 };\n"
            ),
        },
        "entry": "main.ski",
        "code": "TYP0001",
        "message": "unknown struct 'aa.Secret'",
    },
    {
        "name": "module_manifest_missing_package",
        "files": {
            "main.ski": "import math;\n",
            "math/module.ski": "module math { export missing.pkg; }\n",
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "package not found",
    },
    {
        "name": "module_manifest_name_mismatch",
        "files": {
            "main.ski": "import math;\n",
            "math/module.ski": "module wrong { export add.add; }\n",
            "math/add.ski": (
                "package add { export func add(a, b) { return a + b; } }\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "does not match directory",
    },
    {
        "name": "module_manifest_duplicate_alias",
        "files": {
            "main.ski": "import math;\n",
            "math/module.ski": (
                "module math {\n"
                "  export add.add;\n"
                "  export vector.sum as add;\n"
                "}\n"
            ),
            "math/add.ski": (
                "package add { export func add(a, b) { return a + b; } }\n"
            ),
            "math/vector.ski": (
                "package vector { export func sum(xs) { return 0; } }\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "duplicate module export alias",
    },
    {
        "name": "module_manifest_missing_symbol",
        "files": {
            "main.ski": "import math;\n",
            "math/module.ski": "module math { export add.missing; }\n",
            "math/add.ski": (
                "package add { export func add(a, b) { return a + b; } }\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "does not export 'missing'",
    },
    {
        "name": "module_hidden_import",
        "files": {
            "main.ski": "import math.internal.helpers;\n",
            "math/module.ski": "module math { export add.add; }\n",
            "math/add.ski": (
                "package add { export func add(a, b) { return a + b; } }\n"
            ),
            "math/internal/helpers.ski": (
                "package helpers { export func normalize(x) { return x; } }\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "module member is not exported",
    },
    {
        "name": "module_missing_public_package",
        "files": {
            "main.ski": "import math.add;\n",
            "math/module.ski": "module math { export add.add; }\n",
            "math/add.ski": (
                "package add { export func add(a, b) { return a + b; } }\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "does not export package 'add'",
    },
    {
        "name": "module_cyclic_import",
        "files": {
            "main.ski": "import math;\n",
            "math/module.ski": "module math { export loop.loop; }\n",
            "math/loop.ski": (
                "package loop {\n"
                "  import math;\n"
                "  export func loop() { return 1; }\n"
                "}\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "cyclic module import",
    },
    {
        "name": "module_nested_manifest",
        "files": {
            "main.ski": "import @math;\n",
            "math/module.ski": "module math { export add.add; }\n",
            "math/add.ski": (
                "package add { export func add(a, b) { return a + b; } }\n"
            ),
            "math/sub/module.ski": "module sub { export leaf.v; }\n",
            "math/sub/leaf.ski": "package leaf { export let v = 1; }\n",
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "nested module manifest is not supported",
    },
    {
        "name": "module_relative_escape",
        "files": {
            "main.ski": "import @esc;\n",
            "esc/module.ski": "module esc { export add.go; }\n",
            "esc/add.ski": (
                "package add {\n"
                "  import ..outside;\n"
                "  export let go = outside.value;\n"
                "}\n"
            ),
            "outside.ski": "package outside { export let value = 1; }\n",
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "relative import escapes module root",
    },
    {
        "name": "module_root_package_conflict",
        "files": {
            "main.ski": "import math;\n",
            "math/module.ski": "module math { export add.add; }\n",
            "math/math.ski": (
                "package math { export func add() { return 1; } }\n"
            ),
            "math/add.ski": (
                "package add { export func add(a, b) { return a + b; } }\n"
            ),
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "module root cannot contain package file",
    },
    {
        "name": "selective_import_missing",
        "files": {
            "aa.ski": "package aa { export func make() { return 1; } }\n",
            "main.ski": "import {missing} from aa;\n",
        },
        "entry": "main.ski",
        "code": "RNT0001",
        "message": "import name not found: missing",
    },
    {
        "name": "selective_import_empty",
        "files": {
            "aa.ski": "package aa { export func make() { return 1; } }\n",
            "main.ski": "import {} from aa;\n",
        },
        "entry": "main.ski",
        "code": "PAR0001",
        "message": "selective import requires at least one name",
    },
    {
        "name": "selective_import_duplicate_name",
        "files": {
            "aa.ski": "package aa { export func make() { return 1; } }\n",
            "main.ski": "import {make, make} from aa;\n",
        },
        "entry": "main.ski",
        "code": "PAR0001",
        "message": "duplicate import name: make",
    },
    {
        "name": "selective_import_duplicate_alias",
        "files": {
            "aa.ski": (
                "package aa {\n"
                "  export func make() { return 1; }\n"
                "  export func other() { return 2; }\n"
                "}\n"
            ),
            "main.ski": "import {make as x, other as x} from aa;\n",
        },
        "entry": "main.ski",
        "code": "PAR0001",
        "message": "duplicate import alias: x",
    },
]


FFI_CASES = [
    {
        "name": "ffi_decl_basic",
        "files": {
            "main.ski": (
                "import std;\n"
                'extern "c" lib sample from "{{SHIM}}" {\n'
                "  type Point { x: f64; y: f64; }\n"
                "  type PointPtr = *Point;\n"
                "  const ANSWER: i32 = 42;\n"
                "  func shim_point_sum(p: Point) => f64;\n"
                "  func shim_point_make(x: f64, y: f64) => Point;\n"
                '  func shim_alloc_point() => PointPtr owns "shim_free_point";\n'
                "  func shim_free_count() => i32;\n"
                "}\n"
                'std.console.write_line(str(sample.shim_point_sum('
                '{"x": 1.0, "y": 2.0})));\n'
                "let made = sample.shim_point_make(3.0, 4.0);\n"
                'std.console.write_line(str(made.x) + ":" + str(made.y));\n'
                "std.console.write_line(str(sample.ANSWER));\n"
                "let owned = sample.shim_alloc_point();\n"
                "std.console.write_line(str(std.ffi.deref(owned).x) + "
                '":" + str(std.ffi.deref(owned).y));\n'
                "owned = null;\n"
                "std.console.write_line(str(sample.shim_free_count()));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "3.0\n3.0:4.0\n42\n1.0:2.0\n1\n",
        "check_direct": True,
    },
    {
        "name": "ffi_callback_and_retains",
        "files": {
            "main.ski": (
                "import std;\n"
                'extern "c" lib sample from "{{SHIM}}" {\n'
                "  callback Cmp(a: i32, b: i32) => i32;\n"
                "  func shim_apply_cmp(cmp: Cmp, a: i32, b: i32) => i32;\n"
                "  func shim_save_cmp(cb: Cmp) retains cb;\n"
                "  func shim_call_saved(a: i32, b: i32) => i32;\n"
                "}\n"
                'let Cmp = std.ffi.type(sample, "Cmp");\n'
                "let cb = std.ffi.callback(Cmp, func(a, b) { return a + b; });\n"
                "std.console.write_line(str(sample.shim_apply_cmp(cb, 9, 4)));\n"
                "sample.shim_save_cmp(cb);\n"
                "cb = null;\n"
                "std.console.write_line(str(sample.shim_call_saved(3, 4)));\n"
            ),
        },
        "entry": "main.ski",
        "expected": "13\n7\n",
        "check_direct": True,
    },
    {
        "name": "ffi_consumes_parameter",
        "files": {
            "main.ski": (
                "import std;\n"
                'extern "c" lib sample from "{{SHIM}}" {\n'
                "  type Point { x: f64; y: f64; }\n"
                "  type PointPtr = *Point;\n"
                "  func shim_consume_point(p: PointPtr) consumes p;\n"
                "}\n"
                'let Point = std.ffi.type(sample, "Point");\n'
                "let raw = std.ffi.alloc(Point);\n"
                "sample.shim_consume_point(raw);\n"
                'std.console.write_line("consumed");\n'
            ),
        },
        "entry": "main.ski",
        "expected": "consumed\n",
        "check_direct": True,
    },
    {
        "name": "ffi_package_binding",
        "files": {
            "extlib/module.ski": (
                "module extlib {\n"
                "  export package bind as bind;\n"
                "}\n"
            ),
            "extlib/bind.ski": (
                "package bind {\n"
                '  extern "c" lib sample from "{{SHIM}}" {\n'
                "    type Point { x: f64; y: f64; }\n"
                "    func shim_point_sum(p: Point) => f64;\n"
                "  }\n"
                "  export func sum() {\n"
                '    return sample.shim_point_sum({"x": 1.0, "y": 2.0});\n'
                "  }\n"
                "}\n"
            ),
            "main_ext.ski": (
                "import std;\n"
                "import extlib.bind as bind;\n"
                "std.console.write_line(str(bind.sum()));\n"
            ),
        },
        "entry": "main_ext.ski",
        "expected": "3.0\n",
        "check_direct": True,
        "allow_native": True,
    },
    {
        "name": "ffi_include_declaration",
        "files": {
            "shared/decl.ski": (
                'extern "c" lib sample from "{{SHIM}}" {\n'
                "  type Point { x: f64; y: f64; }\n"
                "  func shim_point_sum(p: Point) => f64;\n"
                "}\n"
            ),
            "main.ski": (
                "import std;\n"
                'include "shared/decl.ski";\n'
                'std.console.write_line(str(sample.shim_point_sum('
                '{"x": 5.0, "y": 6.0})));\n'
            ),
        },
        "entry": "main.ski",
        "expected": "11.0\n",
        "check_direct": True,
    },
]

FFI_ERROR_CASES = [
    {
        "name": "ffi_error_header",
        "source": (
            'extern "C" lib sample from "x.so" {\n'
            "  func f() => i32;\n"
            "}\n"
        ),
        "code": "RNT0001",
        "message": 'expected: extern "c" lib NAME from "path" { ... }',
    },
    {
        "name": "ffi_error_missing_path",
        "source": (
            'extern "c" lib sample from {\n'
            "  func f() => i32;\n"
            "}\n"
        ),
        "code": "RNT0001",
        "message": 'expected: extern "c" lib NAME from "path" { ... }',
    },
    {
        "name": "ffi_error_unknown_annotation",
        "source": (
            'extern "c" lib sample from "x.so" {\n'
            "  func f(a: i32) bogus a;\n"
            "}\n"
        ),
        "code": "RNT0001",
        "message": "ffi binding: unknown annotation",
    },
    {
        "name": "ffi_error_unknown_parameter",
        "source": (
            'extern "c" lib sample from "x.so" {\n'
            "  func f(a: i32) consumes missing;\n"
            "}\n"
        ),
        "code": "RNT0001",
        "message": "ffi binding: annotation refers to an unknown parameter",
    },
]

FFI_RUNTIME_ERROR_CASES = [
    {
        "name": "ffi_runtime_empty_struct",
        "source": (
            'extern "c" lib sample from "{{SHIM}}" {\n'
            "  type Empty { }\n"
            "}\n"
        ),
        "message": "ffi.open: struct Empty must have at least one field",
    },
    {
        "name": "ffi_runtime_consumed_pointer",
        "source": (
            "import std;\n"
            'extern "c" lib sample from "{{SHIM}}" {\n'
            "  type Point { x: f64; y: f64; }\n"
            "  type PointPtr = *Point;\n"
            "  func shim_consume_point(p: PointPtr) consumes p;\n"
            "}\n"
            'let Point = std.ffi.type(sample, "Point");\n'
            "let raw = std.ffi.alloc(Point);\n"
            "sample.shim_consume_point(raw);\n"
            "std.ffi.deref(raw);\n"
        ),
        "message": "ffi pointer was consumed by C",
    },
]


def default_ffi_shim(ski: str) -> str | None:
    base = Path(ski).resolve().parent
    for name in ("libski_ffi_shim.dll", "libski_ffi_shim.so"):
        candidate = base / name
        if candidate.is_file():
            return str(candidate).replace("\\", "/")
    return None


def _render_source(text: str, root: Path, shim: str | None = None) -> str:
    def repl(match):
        rel = match.group(1)
        return str((root / rel).resolve()).replace("\\", "/")

    out = re.sub(r"\{\{ABS:([^}]+)\}\}", repl, text)
    if shim is not None:
        out = out.replace("{{SHIM}}", shim)
    return out


def write_include_files(root: Path, files: dict[str, str],
                        shim: str | None = None) -> None:
    for rel, text in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(_render_source(text, root, shim), encoding="utf-8")


def run(cmd: list[str], env: dict | None = None, cwd: Path | None = None):
    proc = subprocess.run(
        [str(part) for part in cmd], cwd=cwd or ROOT, env=env,
        capture_output=True, text=True, timeout=120)
    return proc.returncode, proc.stdout, proc.stderr


def driver_env(allow_native: bool = False) -> dict:
    env = dict(os.environ)
    env.pop("SKI_JIT", None)
    env.pop("SKI_VM", None)
    if allow_native:
        env["SKI_ALLOW_NATIVE"] = "1"
    return env


def check_case(ski: str, name: str, source: str, expected: str) -> None:
    with tempfile.TemporaryDirectory(prefix=f"ski-stage1-{name}-") as raw:
        temp = Path(raw)
        src = temp / f"{name}.ski"
        image = temp / f"{name}.skim"
        src.write_text(source, encoding="utf-8")
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=driver_env())
        if rc != 0:
            raise AssertionError(
                f"{name}: stage1 compile failed ({rc})\n{out}\n{err}")
        if out.strip() != "[]":
            raise AssertionError(
                f"{name}: unexpected compile diagnostics: {out!r}")
        if not image.is_file() or image.stat().st_size == 0:
            raise AssertionError(f"{name}: no image produced")
        rc_img, out_img, err_img = run([ski, image], env=driver_env())
        if rc_img != 0:
            raise AssertionError(
                f"{name}: generated image failed ({rc_img})\n"
                f"{out_img}\n{err_img}")
        if out_img != expected:
            raise AssertionError(
                f"{name}: image output mismatch\n"
                f"expected={expected!r}\nactual  ={out_img!r}")
        rc_src, out_src, err_src = run([ski, src], env=driver_env())
        if rc_src != 0 or out_src != expected:
            raise AssertionError(
                f"{name}: direct source mismatch ({rc_src})\n"
                f"expected={expected!r}\nactual  ={out_src!r}\n{err_src}")
    print(f"ok: stage1 {name}")


def check_error_case(ski: str, name: str, source: str,
                     expected_code: str,
                     expected_message: str | None = None) -> None:
    with tempfile.TemporaryDirectory(prefix=f"ski-stage1-{name}-") as raw:
        temp = Path(raw)
        src = temp / f"{name}.ski"
        image = temp / f"{name}.skim"
        src.write_text(source, encoding="utf-8")
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=driver_env())
        if rc == 0:
            raise AssertionError(f"{name}: expected compile failure")
        if image.exists():
            raise AssertionError(f"{name}: image written despite diagnostics")
        line = out.strip().splitlines()[-1] if out.strip() else ""
        try:
            diags = json.loads(line)
        except json.JSONDecodeError as exc:
            raise AssertionError(
                f"{name}: invalid diagnostics JSON: {out!r}\n{err}") from exc
        codes = [d.get("code") for d in diags]
        if expected_code not in codes:
            raise AssertionError(
                f"{name}: expected {expected_code}, got {codes}: {diags}")
        if expected_message is not None:
            messages = [d.get("message", "") for d in diags]
            if not any(expected_message in m for m in messages):
                raise AssertionError(
                    f"{name}: expected message {expected_message!r}, "
                    f"got {messages}: {diags}")
    print(f"ok: stage1 error {name}")


def check_runtime_error_case(ski: str, name: str, source: str,
                             expected_message: str) -> None:
    with tempfile.TemporaryDirectory(prefix=f"ski-stage1-{name}-") as raw:
        temp = Path(raw)
        src = temp / f"{name}.ski"
        image = temp / f"{name}.skim"
        src.write_text(source, encoding="utf-8")
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=driver_env())
        if rc != 0:
            raise AssertionError(
                f"{name}: stage1 compile failed ({rc})\n{out}\n{err}")
        if out.strip() != "[]":
            raise AssertionError(
                f"{name}: unexpected compile diagnostics: {out!r}")
        rc_img, out_img, err_img = run([ski, image], env=driver_env())
        if rc_img == 0:
            raise AssertionError(f"{name}: image unexpectedly succeeded")
        if expected_message not in err_img:
            raise AssertionError(
                f"{name}: image missing runtime error {expected_message!r}\n"
                f"{err_img}")
        rc_src, out_src, err_src = run([ski, src], env=driver_env())
        if rc_src == 0:
            raise AssertionError(
                f"{name}: direct source unexpectedly succeeded")
        if expected_message not in err_src:
            raise AssertionError(
                f"{name}: direct source missing runtime error "
                f"{expected_message!r}\n{err_src}")
        if out_img != out_src:
            raise AssertionError(
                f"{name}: runtime stdout mismatch\n"
                f"image  ={out_img!r}\nsource ={out_src!r}")
    print(f"ok: stage1 runtime error {name}")


def check_include_case(ski: str, case: dict) -> None:
    name = case["name"]
    with tempfile.TemporaryDirectory(prefix=f"ski-stage1-{name}-") as raw:
        temp = Path(raw)
        write_include_files(temp, case["files"])
        src = temp / case["entry"]
        image = temp / f"{name}.skim"
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=driver_env())
        if rc != 0:
            raise AssertionError(
                f"{name}: stage1 include compile failed ({rc})\n{out}\n{err}")
        if out.strip() != "[]":
            raise AssertionError(
                f"{name}: unexpected compile diagnostics: {out!r}")
        if not image.is_file() or image.stat().st_size == 0:
            raise AssertionError(f"{name}: no image produced")
        rc_img, out_img, err_img = run([ski, image], env=driver_env())
        if rc_img != 0 or out_img != case["expected"]:
            raise AssertionError(
                f"{name}: image output mismatch ({rc_img})\n"
                f"expected={case['expected']!r}\nactual  ={out_img!r}\n"
                f"{err_img}")
        if case.get("check_direct", True):
            rc_src, out_src, err_src = run([ski, src], env=driver_env())
            if rc_src != 0 or out_src != case["expected"]:
                raise AssertionError(
                    f"{name}: direct source mismatch ({rc_src})\n"
                    f"expected={case['expected']!r}\nactual  ={out_src!r}\n"
                    f"{err_src}")
    print(f"ok: stage1 include {name}")


def check_include_error_case(ski: str, case: dict) -> None:
    name = case["name"]
    with tempfile.TemporaryDirectory(prefix=f"ski-stage1-{name}-") as raw:
        temp = Path(raw)
        write_include_files(temp, case["files"])
        src = temp / case["entry"]
        image = temp / f"{name}.skim"
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=driver_env())
        if rc == 0:
            raise AssertionError(f"{name}: expected compile failure")
        if image.exists():
            raise AssertionError(f"{name}: image written despite diagnostics")
        line = out.strip().splitlines()[-1] if out.strip() else ""
        try:
            diags = json.loads(line)
        except json.JSONDecodeError as exc:
            raise AssertionError(
                f"{name}: invalid diagnostics JSON: {out!r}\n{err}") from exc
        matched = any(
            diag.get("code") == case["code"] and
            case.get("message", "") in diag.get("message", "")
            for diag in diags)
        if not matched:
            raise AssertionError(
                f"{name}: expected {case['code']} containing "
                f"{case.get('message')!r}, got {diags}")
    print(f"ok: stage1 include error {name}")


def check_include_image_isolation(ski: str) -> None:
    files = {
        "shared/dep.ski": (
            "package dep {\n"
            "  export func twice(x) { return x * 2; }\n"
            "}\n"
        ),
        "shared/helper.ski": (
            "import .dep;\n"
            "let base_value = 20;\n"
            "func included_sum(x) { return base_value + dep.twice(x); }\n"
        ),
        "main.ski": (
            "import std;\n"
            'include "shared/helper.ski";\n'
            "std.console.write_line(str(included_sum(11)));\n"
        ),
    }
    with tempfile.TemporaryDirectory(prefix="ski-inc-src-") as src_raw, \
            tempfile.TemporaryDirectory(prefix="ski-inc-run-") as run_raw:
        project = Path(src_raw) / "project"
        write_include_files(project, files)
        src = project / "main.ski"
        image = Path(src_raw) / "isolated.skim"
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=driver_env())
        if rc != 0 or out.strip() != "[]":
            raise AssertionError(
                f"include isolation compile failed ({rc}): {out!r}\n{err}")
        if not image.is_file():
            raise AssertionError("include isolation: no image produced")
        run_dir = Path(run_raw)
        moved = run_dir / "app.skim"
        shutil.copyfile(image, moved)
        shutil.rmtree(project)
        rc_run, out_run, err_run = run(
            [ski, moved], env=driver_env(), cwd=run_dir)
        if rc_run != 0 or out_run != "42\n":
            raise AssertionError(
                f"include isolation run mismatch ({rc_run}): "
                f"out={out_run!r}\n{err_run}")
    print("ok: stage1 include image isolation")


def check_ffi_case(ski: str, case: dict, shim: str) -> None:
    name = case["name"]
    env = driver_env(case.get("allow_native", False))
    with tempfile.TemporaryDirectory(prefix=f"ski-stage1-{name}-") as raw:
        temp = Path(raw)
        write_include_files(temp, case["files"], shim)
        src = temp / case["entry"]
        image = temp / f"{name}.skim"
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=env)
        if rc != 0:
            raise AssertionError(
                f"{name}: stage1 ffi compile failed ({rc})\n{out}\n{err}")
        if out.strip() != "[]":
            raise AssertionError(
                f"{name}: unexpected compile diagnostics: {out!r}")
        if not image.is_file() or image.stat().st_size == 0:
            raise AssertionError(f"{name}: no image produced")
        rc_img, out_img, err_img = run([ski, image], env=env)
        if rc_img != 0 or out_img != case["expected"]:
            raise AssertionError(
                f"{name}: image output mismatch ({rc_img})\n"
                f"expected={case['expected']!r}\nactual  ={out_img!r}\n"
                f"{err_img}")
        if case.get("check_direct", True):
            rc_src, out_src, err_src = run([ski, src], env=env)
            if rc_src != 0 or out_src != case["expected"]:
                raise AssertionError(
                    f"{name}: direct source mismatch ({rc_src})\n"
                    f"expected={case['expected']!r}\nactual  ={out_src!r}\n"
                    f"{err_src}")
    print(f"ok: stage1 ffi {name}")


def check_ffi_error_case(ski: str, case: dict, shim: str) -> None:
    name = case["name"]
    with tempfile.TemporaryDirectory(prefix=f"ski-stage1-{name}-") as raw:
        temp = Path(raw)
        src = temp / f"{name}.ski"
        image = temp / f"{name}.skim"
        src.write_text(_render_source(case["source"], temp, shim),
                       encoding="utf-8")
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=driver_env())
        if rc == 0:
            raise AssertionError(f"{name}: expected compile failure")
        if image.exists():
            raise AssertionError(f"{name}: image written despite diagnostics")
        line = out.strip().splitlines()[-1] if out.strip() else ""
        try:
            diags = json.loads(line)
        except json.JSONDecodeError as exc:
            raise AssertionError(
                f"{name}: invalid diagnostics JSON: {out!r}\n{err}") from exc
        matched = any(
            diag.get("code") == case["code"] and
            case.get("message", "") in diag.get("message", "")
            for diag in diags)
        if not matched:
            raise AssertionError(
                f"{name}: expected {case['code']} containing "
                f"{case.get('message')!r}, got {diags}")
    print(f"ok: stage1 ffi error {name}")


def check_ffi_runtime_error_case(ski: str, case: dict, shim: str) -> None:
    name = case["name"]
    env = driver_env()
    with tempfile.TemporaryDirectory(prefix=f"ski-stage1-{name}-") as raw:
        temp = Path(raw)
        src = temp / f"{name}.ski"
        image = temp / f"{name}.skim"
        src.write_text(_render_source(case["source"], temp, shim),
                       encoding="utf-8")
        rc, out, err = run(
            [ski, STAGE1_SOURCE, src, image], env=env)
        if rc != 0:
            raise AssertionError(
                f"{name}: stage1 ffi compile failed ({rc})\n{out}\n{err}")
        if out.strip() != "[]":
            raise AssertionError(
                f"{name}: unexpected compile diagnostics: {out!r}")
        if not image.is_file() or image.stat().st_size == 0:
            raise AssertionError(f"{name}: no image produced")
        rc_img, out_img, err_img = run([ski, image], env=env)
        if rc_img == 0:
            raise AssertionError(f"{name}: image unexpectedly succeeded")
        if case["message"] not in err_img:
            raise AssertionError(
                f"{name}: image missing runtime error {case['message']!r}\n"
                f"{err_img}")
        rc_src, out_src, err_src = run([ski, src], env=env)
        if rc_src == 0:
            raise AssertionError(
                f"{name}: direct source unexpectedly succeeded")
        if case["message"] not in err_src:
            raise AssertionError(
                f"{name}: direct source missing runtime error "
                f"{case['message']!r}\n{err_src}")
        if out_img != out_src:
            raise AssertionError(
                f"{name}: runtime stdout mismatch\n"
                f"image  ={out_img!r}\nsource ={out_src!r}")
    print(f"ok: stage1 ffi runtime error {name}")


def test_jobs(requested: int, count: int) -> int:
    if requested > 0:
        return min(requested, count)
    raw = os.environ.get("SKI_TEST_JOBS", "").strip()
    if raw:
        try:
            return max(1, min(int(raw), count))
        except ValueError:
            pass
    return max(1, min(count, 8, os.cpu_count() or 1))


def run_parallel(tasks: list, requested_jobs: int = 0) -> None:
    if not tasks:
        return
    jobs = test_jobs(requested_jobs, len(tasks))
    if jobs <= 1 or len(tasks) == 1:
        for task in tasks:
            task()
        return
    failure = None
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = [pool.submit(task) for task in tasks]
        for future in as_completed(futures):
            error = future.exception()
            if error is not None:
                failure = error
                for pending in futures:
                    pending.cancel()
                break
    if failure is not None:
        raise failure


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default=str(ROOT / "build-wsl-jit" / "ski"))
    parser.add_argument("--case", action="append", default=None)
    parser.add_argument("--shim", default=None)
    parser.add_argument("--jobs", type=int, default=0,
                        help="parallel case workers (default: CPU count, max 8)")
    args = parser.parse_args()
    if os.path.exists(args.bin):
        args.bin = str(Path(args.bin).resolve())
    selected = set(args.case or [])
    tasks = []
    for name, source, expected in CASES:
        if selected and name not in selected:
            continue
        tasks.append(partial(check_case, args.bin, name, source, expected))
    for case in ERROR_CASES:
        name, source, code = case[0], case[1], case[2]
        if selected and name not in selected:
            continue
        message = case[3] if len(case) > 3 else None
        tasks.append(partial(check_error_case, args.bin, name, source, code,
                             message))
    for name, source, message in RUNTIME_ERROR_CASES:
        if selected and name not in selected:
            continue
        tasks.append(partial(check_runtime_error_case, args.bin, name,
                             source, message))
    for case in INCLUDE_CASES:
        if selected and case["name"] not in selected:
            continue
        tasks.append(partial(check_include_case, args.bin, case))
    for case in INCLUDE_ERROR_CASES:
        if selected and case["name"] not in selected:
            continue
        tasks.append(partial(check_include_error_case, args.bin, case))
    shim = args.shim or default_ffi_shim(args.bin)
    if shim is None:
        print("skip: ffi cases (no libski_ffi_shim next to --bin)")
    else:
        for case in FFI_CASES:
            if selected and case["name"] not in selected:
                continue
            tasks.append(partial(check_ffi_case, args.bin, case, shim))
        for case in FFI_ERROR_CASES:
            if selected and case["name"] not in selected:
                continue
            tasks.append(partial(check_ffi_error_case, args.bin, case, shim))
        for case in FFI_RUNTIME_ERROR_CASES:
            if selected and case["name"] not in selected:
                continue
            tasks.append(partial(check_ffi_runtime_error_case, args.bin, case,
                                 shim))
    if not selected or "include_image_isolation" in selected:
        tasks.append(partial(check_include_image_isolation, args.bin))
    run_parallel(tasks, args.jobs)
    ffi_suffix = ""
    if shim is not None:
        ffi_suffix = (f", {len(FFI_CASES)} ffi, "
                      f"{len(FFI_ERROR_CASES)} ffi-error, "
                      f"{len(FFI_RUNTIME_ERROR_CASES)} ffi-runtime-error")
    print(f"stage1 frontend closure: {len(CASES)} programs, "
          f"{len(ERROR_CASES)} error, "
          f"{len(RUNTIME_ERROR_CASES)} runtime-error, "
          f"{len(INCLUDE_CASES)} include and "
          f"{len(INCLUDE_ERROR_CASES)} include-error{ffi_suffix} cases passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
