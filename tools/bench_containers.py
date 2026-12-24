#!/usr/bin/env python3
"""Benchmark common container operations and check growth factors.

The check is intentionally coarse: it verifies that operations expected to be
linear / O(n log n) do not grow like O(n^2) when n doubles.  Absolute timings
are printed but never asserted, to avoid CI flakiness.
"""

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

CASES = [
    {
        "name": "deque.push_back",
        "sizes": (40000, 80000),
        "expect": "linear",
        "imports": ("std", "std.deque"),
        "src": """
let d = std.deque.new();
let i = 0;
while (i < {n}) { d = std.deque.push_back(d, i); i = i + 1; }
std.console.write(std.deque.size(d));
""",
    },
    {
        "name": "heap.push",
        "sizes": (20000, 40000),
        "expect": "nlog",
        "imports": ("std", "std.heap"),
        "src": """
let h = std.heap.new(func(a, b) { return a < b; });
let i = 0;
while (i < {n}) { h = std.heap.push(h, i); i = i + 1; }
std.console.write(std.heap.size(h));
""",
    },
    {
        "name": "list.append",
        "sizes": (2000, 4000),
        "expect": "quadratic",
        "imports": ("std",),
        "src": """
let xs = [];
let i = 0;
while (i < {n}) { xs = std.list.append(xs, i); i = i + 1; }
std.console.write((xs).length());
""",
    },
    {
        "name": "dict.insert",
        "sizes": (40000, 80000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let d = {};
let i = 0;
while (i < {n}) { d[i] = i; i = i + 1; }
std.console.write((d).length());
""",
    },
    {
        "name": "dict.read",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let d = {};
let i = 0;
while (i < {n}) { d[i] = i; i = i + 1; }
let s = 0; i = 0;
while (i < 4 * {n}) { s = s + d[i % {n}]; i = i + 1; }
std.console.write(s);
""",
    },
    {
        "name": "dict.delete_all",
        "sizes": (2000, 4000),
        "expect": "quadratic",
        "imports": ("std",),
        "src": """
let d = {};
let i = 0;
while (i < {n}) { d[i] = i; i = i + 1; }
i = 0;
while (i < {n}) { d = std.dict.delete(d, i); i = i + 1; }
std.console.write((d).length());
""",
    },
    {
        "name": "set.add",
        "sizes": (20000, 40000),
        "expect": "nlog",
        "imports": ("std", "std.set"),
        "src": """
let s = std.set.new();
let i = 0;
while (i < {n}) { s = std.set.add(s, i); i = i + 1; }
std.console.write(std.set.size(s));
""",
    },
    {
        "name": "dict.tuple_key.insert",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let d = {};
let i = 0;
while (i < {n}) { d[(i, i + 1)] = i; i = i + 1; }
std.console.write((d).length());
""",
    },
    {
        "name": "dict.tuple_key.read",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let d = {};
let i = 0;
while (i < {n}) { d[(i, i + 1)] = i; i = i + 1; }
let s = 0; i = 0;
while (i < 4 * {n}) { s = s + d[(i % {n}, i % {n} + 1)]; i = i + 1; }
std.console.write(s);
""",
    },
    {
        "name": "dict.struct_key.insert",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
struct Key { id: int; tag: string; }
let d = {};
let i = 0;
while (i < {n}) { d[Key { id: i, tag: \"x\" }] = i; i = i + 1; }
std.console.write((d).length());
""",
    },
    {
        "name": "dict.enum_key.insert",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
enum Key { Item { id: int; }; }
let d = {};
let i = 0;
while (i < {n}) { d[Key.Item { id: i }] = i; i = i + 1; }
std.console.write((d).length());
""",
    },
    {
        "name": "dict.custom_key.insert",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std", "std.dict_key"),
        "src": """
struct Key { id: int; cache: list[int]; }
impl Key {
  func dict_hash(self) { return self.id; }
}
let d = {};
let i = 0;
while (i < {n}) { d[Key { id: i, cache: [] }] = i; i = i + 1; }
std.console.write((d).length());
""",
    },
    {
        "name": "set.tuple",
        "sizes": (20000, 40000),
        "expect": "nlog",
        "imports": ("std", "std.set"),
        "src": """
let s = std.set.new();
let i = 0;
while (i < {n}) { s = std.set.add(s, (i, i + 1)); i = i + 1; }
std.console.write(std.set.size(s));
""",
    },
    {
        "name": "dict.key_eq.insert",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std", "std.dict_key"),
        "src": """
struct User { id: int; cache: list[int]; }
impl User {
  func dict_hash(self) { return self.id; }
  func key_eq(self, other) { return self.id == other.id; }
}
let d = {};
let i = 0;
while (i < {n}) { d[User { id: i, cache: [] }] = i; i = i + 1; }
std.console.write((d).length());
""",
    },
    {
        "name": "dict.key_eq.read",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std", "std.dict_key"),
        "src": """
struct User { id: int; cache: list[int]; }
impl User {
  func dict_hash(self) { return self.id; }
  func key_eq(self, other) { return self.id == other.id; }
}
let d = {};
let i = 0;
while (i < {n}) { d[User { id: i, cache: [] }] = i; i = i + 1; }
let s = 0; i = 0;
while (i < 4 * {n}) {
  s = s + d[User { id: i % {n}, cache: [i] }];
  i = i + 1;
}
std.console.write(s);
""",
    },
    {
        "name": "dict.index_by",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
struct User { id: int; cache: list[int]; }
let users = std.list.map(std.utils.range({n}), func(i) {
  return User { id: i, cache: [] };
});
let d = std.dict.index_by(users, func(u) { return u.id; });
std.console.write((d).length());
""",
    },
    {
        "name": "dict.index_by.duplicates",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
struct User { id: int; cache: list[int]; }
let users = std.list.map(std.utils.range({n}), func(i) {
  return User { id: i % 1000, cache: [] };
});
let d = std.dict.index_by(users, func(u) { return u.id; });
std.console.write((d).length());
""",
    },
    {
        "name": "set.from_list",
        "sizes": (20000, 40000),
        "expect": "nlog",
        "imports": ("std", "std.set"),
        "src": """
let s = std.set.from_list(std.utils.range({n}));
std.console.write(std.set.size(s));
""",
    },
    {
        "name": "graph.from_edges+bfs",
        "sizes": (4000, 8000),
        "expect": "linear",
        "imports": ("std", "graph.graph as graph"),
        "src": """
let edges = std.deque.new();
let i = 1;
while (i < {n}) { edges = std.deque.push_back(edges, [i, i + 1]); i = i + 1; }
let g = graph.from_edges({n}, std.deque.to_list(edges));
std.console.write((graph.bfs(g, 1)).length());
""",
    },
    {
        "name": "graph.add_node",
        "sizes": (2000, 4000),
        "expect": "quadratic",
        "imports": ("std", "graph.graph as graph"),
        "src": """
let g = graph.new();
let i = 0;
while (i < {n}) { let r = graph.add_node(g, i); g = r[\"graph\"]; i = i + 1; }
std.console.write(graph.node_count(g));
""",
    },
    {
        "name": "Machine.run",
        "sizes": (10000, 20000),
        "expect": "linear",
        "imports": ("std", "fsm.fsm as fsm"),
        "src": """
let m = fsm.define(0, func(state, event) { return state + 1; });
let ctx = m.run(m.start(), std.utils.range({n}));
std.console.write(ctx.state);
""",
    },
    {
        "name": "lru.put",
        "sizes": (2000, 4000),
        "expect": "linear",
        "imports": ("std", "lru.lru as lru"),
        "src": """
let l = lru.new({n});
let i = 0;
while (i < {n}) { l.put(i, i); i = i + 1; }
std.console.write(l.size());
""",
    },
    {
        "name": "lru.get (cap=64)",
        "sizes": (20000, 40000),
        "expect": "linear",
        "imports": ("std", "lru.lru as lru"),
        "src": """
let l = lru.new(64);
let i = 0;
while (i < 64) { l.put(i, i); i = i + 1; }
i = 0;
let sum = 0;
while (i < {n}) { sum = sum + l.get(i % 64); i = i + 1; }
std.console.write(sum);
""",
    },
    {
        "name": "list.unique",
        "sizes": (100000, 200000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let xs = std.utils.range({n});
std.console.write((std.list.unique(xs)).length());
""",
    },
    {
        "name": "list.top_k(k=100)",
        "sizes": (200000, 400000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let xs = std.utils.range({n});
std.console.write((std.list.top_k(xs, 100)).length());
""",
    },
    {
        "name": "dict.eq",
        "sizes": (40000, 80000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let a = {}; let b = {}; let i = 0;
while (i < {n}) { a[i] = i; b[i] = i; i = i + 1; }
std.console.write(a == b);
""",
    },
    {
        "name": "list.sort_in_place",
        "sizes": (100000, 200000),
        "expect": "nlog",
        "imports": ("std",),
        "src": """
let xs: list[int] = std.list.map(std.utils.range(0, {n}), func(v) { return (v * 7919) % {n}; });
xs.sort_in_place();
std.console.write((xs).length());
""",
    },
    {
        "name": "list.sort_cmp_in_place",
        "sizes": (50000, 100000),
        "expect": "nlog",
        "imports": ("std",),
        "src": """
let xs: list[int] = std.list.map(std.utils.range(0, {n}), func(v) { return (v * 7919) % {n}; });
xs.sort_in_place(func(a, b) { return a - b; });
std.console.write((xs).length());
""",
    },
    {
        "name": "list.unique_in_place",
        "sizes": (100000, 200000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let xs: list[int] = std.list.map(std.utils.range(0, {n}), func(v) { return v % ({n} / 2); });
xs.unique_in_place();
std.console.write((xs).length());
""",
    },
    {
        "name": "list.unique_key_in_place",
        "sizes": (50000, 100000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let xs: list[int] = std.list.map(std.utils.range(0, {n}), func(v) { return v % ({n} / 2); });
xs.unique_in_place(func(v) { return v; });
std.console.write((xs).length());
""",
    },
    {
        "name": "array.scale_in_place",
        "sizes": (200000, 400000),
        "expect": "linear",
        "imports": ("std", "std.array"),
        "src": """
let a = std.array.new(std.utils.range({n}), std.tensor.DType.F64);
let i = 0;
while (i < 4) { a.scale_in_place(1.5); i = i + 1; }
std.console.write(a.len());
""",
    },
    {
        "name": "array.set_in_place",
        "sizes": (10000, 20000),
        "expect": "linear",
        "imports": ("std", "std.array"),
        "src": """
let a = std.array.new(std.utils.range({n}), std.tensor.DType.F64);
let i = 0;
while (i < {n}) { a.set_in_place(i, i + 1); i = i + 1; }
std.console.write(a.len());
""",
    },
    {
        "name": "bytes.extend_in_place",
        "sizes": (100000, 200000),
        "expect": "linear",
        "imports": ("std",),
        "src": """
let b = std.bytes.from_string("");
let i = 0;
while (i < {n}) { b.extend_in_place("x"); i = i + 1; }
std.console.write(std.bytes.length(b));
""",
    },
    {
        "name": "vector.add_in_place",
        "sizes": (1000000, 2000000),
        "expect": "linear",
        "imports": ("std", "std.linalg"),
        "src": """
let v = std.linalg.Vector.new(
  std.tensor.zeros([{n}], std.tensor.DType.F64));
let w = std.linalg.Vector.new(
  std.tensor.zeros([{n}], std.tensor.DType.F64));
let i = 0;
while (i < 32) { v.add_in_place(w); i = i + 1; }
std.console.write(v.len());
""",
    },
]

MODULE_DIRS = os.pathsep.join([
    str(Path(__file__).resolve().parent.parent / "extras"),
    str(Path(__file__).resolve().parent.parent / "examples"),
])
_BENCH_ENV = dict(os.environ)
_existing_path = _BENCH_ENV.get("SKI_PACKAGE_PATH", "")
_BENCH_ENV["SKI_PACKAGE_PATH"] = (
    MODULE_DIRS + os.pathsep + _existing_path
    if _existing_path else MODULE_DIRS
)

THRESHOLDS = {
    "linear": 3.2,
    "nlog": 3.2,
    "quadratic": 6.5,
}


def run_once(binary, source, timeout):
    started = time.perf_counter()
    proc = subprocess.run(
        [binary, "-"],
        input=source,
        text=True,
        encoding="utf-8",
        capture_output=True,
        timeout=timeout,
        env=_BENCH_ENV,
    )
    elapsed = time.perf_counter() - started
    if proc.returncode != 0:
        raise RuntimeError(
            f"benchmark failed (exit {proc.returncode}):\n{proc.stderr}")
    return elapsed


def measure(binary, source, repeat, timeout):
    run_once(binary, source, timeout)  # warmup
    samples = [run_once(binary, source, timeout) for _ in range(repeat)]
    # Noise only ever adds time, so the fastest run is the most stable
    # estimate for growth checks.
    return min(samples)


def baseline_source(imports):
    return "".join(f"import {name};\n" for name in imports) + "std.console.write(1);\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default="./build/ski",
                        help="path to the ski binary")
    parser.add_argument("--repeat", type=int, default=3,
                        help="timed runs per size (fastest is used)")
    parser.add_argument("--check", action="store_true",
                        help="fail when a linear case grows quadratically")
    parser.add_argument("--json", action="store_true",
                        help="emit JSON instead of a table")
    parser.add_argument("--timeout", type=float, default=120.0)
    args = parser.parse_args()

    baselines = {}
    results = []
    failed = False

    for case in CASES:
        attempt = 0
        while True:
            repeat = args.repeat * (attempt + 1)
            imports = tuple(case["imports"])
            if imports not in baselines:
                baselines[imports] = measure(
                    args.bin, baseline_source(imports), 3, args.timeout)
            elif attempt > 0:
                # A slow startup sample can leave the cached baseline too
                # high, which skews the adjusted growth ratio upward.  Refresh
                # it on retry and keep the faster estimate.
                refreshed = measure(
                    args.bin, baseline_source(imports),
                    3 * (attempt + 1), args.timeout)
                baselines[imports] = min(baselines[imports], refreshed)
            baseline = baselines[imports]

            imports_source = "".join(f"import {name};\n" for name in imports)
            times = []
            for n in case["sizes"]:
                source = imports_source + case["src"].replace("{n}", str(n))
                times.append(measure(args.bin, source, repeat, args.timeout))

            adjusted = [max(0.001, t - baseline) for t in times]
            ratio = adjusted[1] / adjusted[0] if adjusted[0] > 0 else 0.0
            expected = case["expect"]
            threshold = THRESHOLDS[expected]
            noisy = min(adjusted) < 0.01
            if noisy:
                status = "skip (noise)"
            elif expected == "quadratic":
                status = "ok (known)" if ratio <= threshold else "FAIL"
            else:
                status = "ok" if ratio <= threshold else "FAIL"

            # A loaded machine can inflate one size; retry once with more
            # samples before failing the whole benchmark.
            if status != "FAIL" or not args.check or attempt >= 1:
                break
            attempt += 1
            print(f"container benchmarks: retrying {case['name']} "
                  f"(growth {ratio:.2f})", file=sys.stderr)

        failed = failed or status == "FAIL"
        results.append({
            "name": case["name"],
            "n1": case["sizes"][0],
            "t1": adjusted[0],
            "n2": case["sizes"][1],
            "t2": adjusted[1],
            "growth": ratio,
            "expect": expected,
            "status": status,
        })

    if args.json:
        import json
        print(json.dumps(results, indent=2))
    else:
        print(f"{'case':28} {'n1':>8} {'t1':>9} {'n2':>8} {'t2':>9} "
              f"{'growth':>7}  {'expect':10} status")
        for r in results:
            print(f"{r['name']:28} {r['n1']:8d} {r['t1']:8.4f}s "
                  f"{r['n2']:8d} {r['t2']:8.4f}s {r['growth']:7.2f}  "
                  f"{r['expect']:10} {r['status']}")

    if args.check and failed:
        print("container benchmarks: growth check failed", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
