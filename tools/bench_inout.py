#!/usr/bin/env python3
"""Benchmark &self call overhead against plain method calls.

Runs a generated script in VM mode and compares per-call costs as ratios, so
the gate does not depend on absolute machine speed:

    inout_var     <= 4x plain
    inout_index   <= 5x plain
    decorated     <= 12x plain

With --check the script exits non-zero when a ratio regresses.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

SCRIPT = """import std;

struct S {
  n: int = 0;
  func plain(self) { return self.n; }
  func bump(&self) { self.n = self.n + 1; }
}

func dec(fn) { return fn; }

struct D {
  n: int = 0;
  @dec func bump(&self) { self.n = self.n + 1; }
  @dec func read(self) { return self.n; }
}

let rounds = 200000;

func bench(label, fn) {
  let t0 = std.time.monotonic_ms();
  let i = 0;
  while (i < rounds) {
    fn();
    i = i + 1;
  }
  let elapsed = std.time.monotonic_ms() - t0;
  std.console.write_line(label + " " + str((elapsed * 1000000) / rounds));
}

let s = S {};
let holder = {"s": S {}};
let d = D {};
bench("plain", func() { s.plain(); });
bench("inout_var", func() { s.bump(); });
bench("inout_index", func() { holder["s"].bump(); });
bench("decorated", func() { d.bump(); });
bench("decorated_read", func() { d.read(); });
"""

LIMITS = {
    "inout_var": 4.0,
    "inout_index": 5.0,
    "decorated": 12.0,
    "decorated_read": 8.0,
}


def run_once(binary):
    with tempfile.TemporaryDirectory(prefix="ski-inout-") as tmp:
        path = os.path.join(tmp, "bench.ski")
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(SCRIPT)
        env = dict(os.environ)
        env["SKI_VM"] = "1"
        # Decorated &self wrappers are intentionally kept off the JIT, so with
        # the JIT enabled this gate measures the JIT/VM boundary rather than
        # the inout call overhead it is meant to track.  JIT-specific inout
        # costs belong in a separate benchmark with their own thresholds.
        env["SKI_JIT"] = "0"
        proc = subprocess.run(
            [os.path.abspath(binary), path], capture_output=True, text=True,
            timeout=300, env=env)
    if proc.returncode != 0:
        raise RuntimeError(
            f"benchmark failed (exit {proc.returncode}):\n{proc.stderr}")
    values = {}
    for line in proc.stdout.splitlines():
        match = re.match(r"^([a-z_]+) (\d+)$", line.strip())
        if match:
            values[match.group(1)] = int(match.group(2))
    return values


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default="./build/ski")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args(argv)

    runs = [run_once(args.bin) for _ in range(args.repeats)]
    names = ["plain", "inout_var", "inout_index", "decorated",
             "decorated_read"]
    best = {name: min(r[name] for r in runs) for name in names}

    print(f"{'case':<12}{'ns/op':>10}{'x plain':>10}")
    for name in names:
        ratio = best[name] / best["plain"] if best["plain"] else 0.0
        print(f"{name:<12}{best[name]:>10}{ratio:>9.2f}x")

    failures = []
    for name, limit in LIMITS.items():
        ratio = best[name] / best["plain"] if best["plain"] else 0.0
        if ratio > limit:
            failures.append(
                f"{name}: {ratio:.2f}x plain exceeds {limit:.1f}x")
    if args.check and failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
