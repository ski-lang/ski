#!/usr/bin/env python3
"""Compare VM / JIT / Native-AOT backends on steady-state Ski benchmarks.

Each benchmark reports its own in-process timing as `SKI_BENCH_MS=`.  Native
AOT images are built with `ski image build --level=native` into a temporary
directory.  The runner also checks that every backend produces the same
benchmark result line.

Optional C reference timings compare the scalar_loop_bench and
compiler_state_bench workloads against an -O3 C implementation.
"""

import argparse
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BENCHMARKS = [
    "scalar_loop_bench",
    "compiler_state_bench",
]
C_REFERENCE_BENCHMARKS = {"scalar_loop_bench", "compiler_state_bench"}
MARKER = "SKI_BENCH_MS="


def parse_output(stdout):
    elapsed = None
    result_lines = []
    for line in stdout.splitlines():
        if line.startswith(MARKER):
            elapsed = float(int(line[len(MARKER):].strip()))
        elif line.strip():
            result_lines.append(line)
    if elapsed is None:
        raise RuntimeError("benchmark did not report SKI_BENCH_MS")
    return elapsed, "\n".join(result_lines)


def run_process(cmd, env=None, timeout=180):
    proc = subprocess.run(
        [str(part) for part in cmd],
        env=env,
        text=True,
        capture_output=True,
        timeout=timeout,
    )
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        raise RuntimeError(f"{cmd[0]} failed ({proc.returncode}): {detail}")
    return proc


def run_source(binary, script, jit, repeats):
    env = dict(os.environ)
    env["SKI_VM"] = "1"
    env["SKI_JIT"] = "1" if jit else "0"
    env["SKI_JIT_THRESHOLD"] = "1"
    times = []
    result = None
    for i in range(repeats + 1):
        proc = run_process([binary, script], env=env)
        elapsed, result_line = parse_output(proc.stdout)
        if result is not None and result_line != result:
            raise RuntimeError(f"{script.name} result changed between runs")
        result = result_line
        if i > 0:
            times.append(elapsed)
    return statistics.median(times), result


def build_native_image(binary, script, directory):
    out = directory / "image.skim"
    run_process([binary, "image", "build", "--level=native", script,
                 "-o", out], env=dict(os.environ))
    images = sorted(directory.glob("*.skim"))
    if not images:
        raise RuntimeError(f"native image was not produced for {script.name}")
    return images[0]


def run_native(binary, image, repeats):
    times = []
    result = None
    for i in range(repeats + 1):
        proc = run_process([binary, "image", "run", image],
                           env=dict(os.environ))
        elapsed, result_line = parse_output(proc.stdout)
        if result is not None and result_line != result:
            raise RuntimeError(f"{image.name} result changed between runs")
        result = result_line
        if i > 0:
            times.append(elapsed)
    return statistics.median(times), result


def run_c_reference(n=2000000):
    compiler = shutil.which(os.environ.get("CC", "cc"))
    if not compiler:
        return None
    source = ROOT / "benchmarks" / "reference" / "scalar_ref.c"
    with tempfile.TemporaryDirectory(prefix="ski-scalar-ref-") as raw:
        binary = Path(raw) / "scalar_ref"
        run_process([compiler, "-O3", "-std=c11", source, "-o", binary])
        proc = run_process([binary, n])
        results = {}
        for line in proc.stdout.splitlines():
            parts = line.split()
            if len(parts) != 3 or not parts[0].endswith("_bench"):
                continue
            name = parts[0]
            values = dict(part.split("=", 1) for part in parts[1:] if "=" in part)
            results[name] = {
                "result": values.get("result"),
                "ms": int(values.get("ns", "0")) / 1_000_000.0,
            }
        return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default="./build/ski")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--benchmarks", nargs="+",
                        default=DEFAULT_BENCHMARKS)
    parser.add_argument("--c-reference", action="store_true")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    binary = Path(args.bin).resolve()
    if not binary.exists():
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2
    if args.repeats < 1:
        print("--repeats must be positive", file=sys.stderr)
        return 2

    c_results = run_c_reference() if args.c_reference else None
    rows = []
    failures = []
    for name in args.benchmarks:
        script = ROOT / "benchmarks" / f"{name}.ski"
        if not script.exists():
            failures.append(f"{name}: missing benchmark script")
            continue
        try:
            vm_ms, vm_result = run_source(binary, script, False, args.repeats)
            jit_ms, jit_result = run_source(binary, script, True, args.repeats)
            with tempfile.TemporaryDirectory(prefix=f"ski-bench-{name}-") as tmp:
                image = build_native_image(binary, script, Path(tmp))
                aot_ms, aot_result = run_native(binary, image, args.repeats)
            if not (vm_result == jit_result == aot_result):
                failures.append(
                    f"{name}: result mismatch vm={vm_result!r} "
                    f"jit={jit_result!r} aot={aot_result!r}"
                )
            row = {
                "benchmark": name,
                "result": vm_result,
                "vm_ms": vm_ms,
                "jit_ms": jit_ms,
                "aot_ms": aot_ms,
            }
            if c_results and name in c_results:
                row["c_ms"] = c_results[name]["ms"]
                if str(c_results[name]["result"]) != vm_result.strip():
                    failures.append(
                        f"{name}: C reference result mismatch "
                        f"c={c_results[name]['result']!r} ski={vm_result!r}"
                    )
            rows.append(row)
        except Exception as exc:
            failures.append(f"{name}: {exc}")

    if args.json:
        print(json.dumps(rows, indent=2))
    else:
        header = f"{'benchmark':<22}{'VM(ms)':>10}{'JIT(ms)':>10}{'AOT(ms)':>10}"
        if c_results:
            header += f"{'C(ms)':>10}"
        print(header)
        for row in rows:
            line = (f"{row['benchmark']:<22}{row['vm_ms']:10.3f}"
                    f"{row['jit_ms']:10.3f}{row['aot_ms']:10.3f}")
            if "c_ms" in row:
                line += f"{row['c_ms']:10.3f}"
            print(line)

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    if args.check:
        print("backend benchmark check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
