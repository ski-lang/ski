#!/usr/bin/env python3
"""Benchmark &self call overhead against plain method calls.

Runs a generated script in VM mode by default (`SKI_VM=1`, `SKI_JIT=0`) and
compares per-call costs as ratios, so the gate does not depend on absolute
machine speed:

    inout_var      <= 2.5x plain
    inout_index    <= 3.0x plain
    decorated      <= 6.0x plain
    decorated_read <= 2.0x plain

With `--jit`, forces the JIT on (`SKI_JIT=1`, `SKI_JIT_THRESHOLD=1`) and gates
JIT-compiled inout calls against the JIT-compiled plain method:

    inout_var   <= 6.0x plain
    inout_index <= 7.0x plain

Decorated method wrappers stay off the JIT, so they are reported for context
but excluded from the JIT ratio gate.  With --check the script exits non-zero
when a ratio in the selected mode regresses.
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

VM_LIMITS = {
    "inout_var": 2.5,
    "inout_index": 3.0,
    "decorated": 6.0,
    "decorated_read": 2.0,
}

# Decorated method wrappers intentionally stay off the JIT, so comparing them
# against a JIT-compiled plain method would measure the JIT/VM boundary rather
# than inout call overhead.  They remain covered by the VM gate above.
JIT_LIMITS = {
    "inout_var": 6.0,
    "inout_index": 7.0,
}


def run_once(binary, jit):
    with tempfile.TemporaryDirectory(prefix="ski-inout-") as tmp:
        path = os.path.join(tmp, "bench.ski")
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(SCRIPT)
        env = dict(os.environ)
        env["SKI_VM"] = "1"
        # SKI_VM selects the bytecode executor; it is not the JIT kill switch.
        # Set SKI_JIT explicitly so the selected benchmark mode is stable
        # across JIT-enabled and non-JIT builds.
        if jit:
            env["SKI_JIT"] = "1"
            env["SKI_JIT_THRESHOLD"] = "1"
        else:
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
    parser.add_argument("--jit", action="store_true",
                        help="force JIT and gate compiled inout ratios")
    args = parser.parse_args(argv)

    runs = [run_once(args.bin, args.jit) for _ in range(args.repeats)]
    names = ["plain", "inout_var", "inout_index", "decorated",
             "decorated_read"]
    best = {name: min(r[name] for r in runs) for name in names}

    print(f"mode: {'jit' if args.jit else 'vm'}")
    print(f"{'case':<14}{'ns/op':>10}{'x plain':>10}")
    for name in names:
        ratio = best[name] / best["plain"] if best["plain"] else 0.0
        print(f"{name:<14}{best[name]:>10}{ratio:>9.2f}x")

    limits = JIT_LIMITS if args.jit else VM_LIMITS
    failures = []
    for name, limit in limits.items():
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
