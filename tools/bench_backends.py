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
    "lexer_byte_bench",
]
C_REFERENCE_BENCHMARKS = {
    "scalar_loop_bench",
    "compiler_state_bench",
    "lexer_byte_bench",
    "scalar_call_bench",
}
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


def run_c_reference(n=2000000, rounds=8):
    compiler = shutil.which(os.environ.get("CC", "cc"))
    if not compiler:
        return None
    source = ROOT / "benchmarks" / "reference" / "scalar_ref.c"
    with tempfile.TemporaryDirectory(prefix="ski-scalar-ref-") as raw:
        binary = Path(raw) / "scalar_ref"
        run_process([compiler, "-O3", "-std=c11", source, "-o", binary])
        proc = run_process([binary, n, rounds])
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
    parser.add_argument("--backends", default="vm,jit,aot",
                        help="comma-separated subset of vm,jit,aot")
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
    backends = [name.strip() for name in args.backends.split(",")
                if name.strip()]
    if any(name not in {"vm", "jit", "aot", "c"} for name in backends):
        print("--backends must be a subset of vm,jit,aot,c", file=sys.stderr)
        return 2
    if "c" in backends:
        args.c_reference = True

    c_results = run_c_reference() if args.c_reference else None
    rows = []
    failures = []
    for name in args.benchmarks:
        script = ROOT / "benchmarks" / f"{name}.ski"
        if not script.exists():
            failures.append(f"{name}: missing benchmark script")
            continue
        try:
            row = {"benchmark": name}
            results = {}
            if "vm" in backends:
                vm_ms, vm_result = run_source(binary, script, False,
                                              args.repeats)
                row["vm_ms"] = vm_ms
                results["vm"] = vm_result
            if "jit" in backends:
                jit_ms, jit_result = run_source(binary, script, True,
                                                args.repeats)
                row["jit_ms"] = jit_ms
                results["jit"] = jit_result
            if "aot" in backends:
                with tempfile.TemporaryDirectory(
                        prefix=f"ski-bench-{name}-") as tmp:
                    image = build_native_image(binary, script, Path(tmp))
                    aot_ms, aot_result = run_native(binary, image,
                                                    args.repeats)
                row["aot_ms"] = aot_ms
                results["aot"] = aot_result
            if len(set(results.values())) > 1:
                failures.append(f"{name}: result mismatch {results!r}")
            row["result"] = next(iter(results.values()), "")
            if c_results and name in c_results:
                row["c_ms"] = c_results[name]["ms"]
                if (results and
                        str(c_results[name]["result"]) != row["result"].strip()):
                    failures.append(
                        f"{name}: C reference result mismatch "
                        f"c={c_results[name]['result']!r} "
                        f"ski={row['result']!r}"
                    )
            rows.append(row)
        except Exception as exc:
            failures.append(f"{name}: {exc}")

    if args.json:
        print(json.dumps(rows, indent=2))
    else:
        header = f"{'benchmark':<22}"
        if "vm" in backends:
            header += f"{'VM(ms)':>10}"
        if "jit" in backends:
            header += f"{'JIT(ms)':>10}"
        if "aot" in backends:
            header += f"{'AOT(ms)':>10}"
        if c_results:
            header += f"{'C(ms)':>10}"
        print(header)
        for row in rows:
            line = f"{row['benchmark']:<22}"
            if "vm" in backends:
                line += f"{row.get('vm_ms', 0.0):10.3f}"
            if "jit" in backends:
                line += f"{row.get('jit_ms', 0.0):10.3f}"
            if "aot" in backends:
                line += f"{row.get('aot_ms', 0.0):10.3f}"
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
