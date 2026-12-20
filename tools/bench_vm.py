#!/usr/bin/env python3
"""Run the VM benchmark suite against the AST backend.

Each benchmark is executed several times with SKI_VM=0 and SKI_VM=1, with
SKI_JIT=0 so both arms compare the AST and VM executors without the JIT.
The benchmark reports its own steady-state time (`SKI_BENCH_MS=`), and the
median of the runs is compared.  In --check mode the script fails when the VM
is unexpectedly slower than AST or exceeds a generous absolute time budget.
"""

import argparse
import os
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BENCHMARKS = [
    ("slot", ROOT / "benchmarks" / "slot_bench.ski", 1.5),
    ("fib", ROOT / "benchmarks" / "fib_bench.ski", 1.5),
    ("call", ROOT / "benchmarks" / "call_bench.ski", 1.5),
    ("pattern", ROOT / "benchmarks" / "pattern_bench.ski", 1.5),
    ("field", ROOT / "benchmarks" / "field_bench.ski", 1.5),
    ("method", ROOT / "benchmarks" / "method_bench.ski", 1.5),
    ("global", ROOT / "benchmarks" / "global_bench.ski", 1.5),
    ("index", ROOT / "benchmarks" / "index_bench.ski", 1.5),
    ("index_write", ROOT / "benchmarks" / "index_write_bench.ski", 1.5),
    ("scope", ROOT / "benchmarks" / "scope_bench.ski", 1.5),
]


def run_once(binary, script, vm):
    env = dict(os.environ)
    env["SKI_VM"] = vm
    env["SKI_JIT"] = "0"
    proc = subprocess.run(
        [str(binary), str(script)],
        env=env,
        text=True,
        capture_output=True,
        timeout=120,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"{script.name} with SKI_VM={vm} failed: "
            f"{proc.stderr.strip()}"
        )
    for line in proc.stdout.splitlines():
        if line.startswith("SKI_BENCH_MS="):
            return int(line[len("SKI_BENCH_MS="):].strip()) / 1000.0
    raise RuntimeError(f"{script.name} did not report SKI_BENCH_MS")


def measure(binary, script, vm, repeats):
    return statistics.median(
        run_once(binary, script, vm) for _ in range(repeats)
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default="./build/ski")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--max-ratio", type=float, default=0)
    args = parser.parse_args()

    binary = Path(args.bin)
    if not binary.exists():
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2
    if args.repeats < 1:
        print("--repeats must be positive", file=sys.stderr)
        return 2

    failures = []
    print(f"{'benchmark':<12} {'AST':>8} {'VM':>8} {'ratio':>8}")
    for name, script, ratio_limit in BENCHMARKS:
        ast = measure(binary, script, "0", args.repeats)
        vm = measure(binary, script, "1", args.repeats)
        ratio = vm / ast if ast > 0 else 0.0
        print(f"{name:<12} {ast:8.3f} {vm:8.3f} {ratio:8.2f}")

        limit = args.max_ratio if args.max_ratio > 0 else ratio_limit
        if args.check and ratio > limit:
            failures.append(
                f"{name}: VM/AST ratio {ratio:.2f} exceeds {limit:.2f}"
            )
        if args.check and vm > 10.0:
            failures.append(f"{name}: VM took {vm:.2f}s (limit 10s)")

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    if args.check:
        print("vm benchmark regression check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
