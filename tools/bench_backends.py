#!/usr/bin/env python3
"""Compare VM / JIT / Native-AOT backends on steady-state Ski benchmarks.

Each benchmark reports its own in-process timing as `SKI_BENCH_MS=`.  Native
AOT images are built with `ski image build --level=native` into a temporary
directory.  The runner also checks that every backend produces the same
benchmark result line.

Optional C reference timings compare the scalar workloads against an -O3 C
implementation.  ``--rss`` samples peak RSS, and native-AOT rows also record
image build time and image size.  ``--write-baseline`` / ``--baseline`` capture
and compare a machine-local JSON baseline for relative regression gates.
"""

import argparse
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BENCHMARKS = [
    "scalar_loop_bench",
    "compiler_state_bench",
    "lexer_byte_bench",
    "scalar_call_bench",
]
COMPILER_BENCHMARKS = [
    "frontend_lex_bench",
    "frontend_parse_bench",
    "frontend_typecheck_bench",
    "runtime_mixed_bench",
]
MICRO_BENCHMARKS = [
    "micro_global_bench",
    "micro_struct_bench",
    "micro_method_bench",
    "micro_closure_bench",
    "micro_builtin_bench",
    "micro_bytes_bench",
    "micro_string_bench",
    "micro_list_bench",
    "micro_dict_bench",
    "micro_slot_bench",
]
SUITES = {
    "default": DEFAULT_BENCHMARKS,
    "compiler": COMPILER_BENCHMARKS,
    "micro": MICRO_BENCHMARKS,
    "all": DEFAULT_BENCHMARKS + COMPILER_BENCHMARKS + MICRO_BENCHMARKS,
}
C_REFERENCE_BENCHMARKS = {
    "scalar_loop_bench",
    "compiler_state_bench",
    "lexer_byte_bench",
    "scalar_call_bench",
}
MARKER = "SKI_BENCH_MS="
BASELINE_SCHEMA = 1


def platform_tag():
    system = platform.system().lower()
    machine = platform.machine().lower()
    if machine in ("amd64", "x64"):
        machine = "x86_64"
    elif machine in ("arm64", "aarch64"):
        machine = "arm64"
    return f"{system}-{machine}"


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


def read_rss(pid):
    """Return process RSS in bytes, or None when unavailable."""
    if os.name == "nt":
        try:
            import ctypes
            from ctypes import wintypes

            class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
                _fields_ = [
                    ("cb", wintypes.DWORD),
                    ("PageFaultCount", wintypes.DWORD),
                    ("PeakWorkingSetSize", ctypes.c_size_t),
                    ("WorkingSetSize", ctypes.c_size_t),
                    ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                    ("PagefileUsage", ctypes.c_size_t),
                    ("PeakPagefileUsage", ctypes.c_size_t),
                ]

            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            psapi = ctypes.WinDLL("psapi", use_last_error=True)
            handle = kernel32.OpenProcess(0x1000 | 0x0400, False, pid)
            if not handle:
                return None
            try:
                counters = PROCESS_MEMORY_COUNTERS()
                counters.cb = ctypes.sizeof(counters)
                if not psapi.GetProcessMemoryInfo(
                        handle, ctypes.byref(counters), counters.cb):
                    return None
                return int(counters.WorkingSetSize)
            finally:
                kernel32.CloseHandle(handle)
        except Exception:
            return None
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as handle:
            for line in handle:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) * 1024
    except OSError:
        pass
    if sys.platform == "darwin":
        try:
            output = subprocess.check_output(
                ["ps", "-o", "rss=", "-p", str(pid)], text=True).strip()
            return int(output.split()[0]) * 1024 if output else None
        except (OSError, ValueError, subprocess.SubprocessError):
            return None
    return None


def run_process(cmd, env=None, timeout=180, measure_rss=False):
    command = [str(part) for part in cmd]
    if not measure_rss:
        proc = subprocess.run(
            command, env=env, text=True, capture_output=True, timeout=timeout)
        proc.peak_rss = None
    else:
        proc = subprocess.Popen(
            command, env=env, text=True, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE)
        peak = [0]
        stop = threading.Event()

        def sample_rss():
            # Sample tightly while the child execs and warms up; very short
            # benchmarks can otherwise finish between 10 ms polls.
            elapsed = 0.0
            stop.wait(0.001)
            elapsed += 0.001
            while not stop.is_set():
                rss = read_rss(proc.pid)
                if rss and rss > peak[0]:
                    peak[0] = rss
                step = 0.001 if elapsed < 0.05 else 0.01
                stop.wait(step)
                elapsed += step

        sampler = threading.Thread(target=sample_rss, daemon=True)
        sampler.start()
        try:
            stdout, stderr = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            stdout, stderr = proc.communicate()
            raise
        finally:
            stop.set()
            sampler.join(timeout=0.1)
        proc = subprocess.CompletedProcess(
            command, proc.returncode, stdout, stderr)
        proc.peak_rss = peak[0] or None
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        raise RuntimeError(f"{cmd[0]} failed ({proc.returncode}): {detail}")
    return proc


def run_source(binary, script, jit, repeats, measure_rss=False):
    env = dict(os.environ)
    env["SKI_VM"] = "1"
    env["SKI_JIT"] = "1" if jit else "0"
    env["SKI_JIT_THRESHOLD"] = "1"
    times = []
    peak_rss = 0
    result = None
    for i in range(repeats + 1):
        proc = run_process([binary, script], env=env, measure_rss=measure_rss)
        elapsed, result_line = parse_output(proc.stdout)
        if result is not None and result_line != result:
            raise RuntimeError(f"{script.name} result changed between runs")
        result = result_line
        if i > 0:
            times.append(elapsed)
            if proc.peak_rss:
                peak_rss = max(peak_rss, proc.peak_rss)
    return statistics.median(times), result, peak_rss or None


def build_native_image(binary, script, directory):
    out = directory / "image.skim"
    started = time.perf_counter()
    run_process([binary, "image", "build", "--level=native", script,
                 "-o", out], env=dict(os.environ))
    build_ms = (time.perf_counter() - started) * 1000.0
    images = sorted(directory.glob("*.skim"))
    if not images:
        raise RuntimeError(f"native image was not produced for {script.name}")
    return images[0], build_ms


def run_native(binary, image, repeats, measure_rss=False):
    times = []
    peak_rss = 0
    result = None
    for i in range(repeats + 1):
        proc = run_process([binary, "image", "run", image],
                           env=dict(os.environ), measure_rss=measure_rss)
        elapsed, result_line = parse_output(proc.stdout)
        if result is not None and result_line != result:
            raise RuntimeError(f"{image.name} result changed between runs")
        result = result_line
        if i > 0:
            times.append(elapsed)
            if proc.peak_rss:
                peak_rss = max(peak_rss, proc.peak_rss)
    return statistics.median(times), result, peak_rss or None


def run_c_reference(n=2000000, rounds=8, measure_rss=False):
    compiler = shutil.which(os.environ.get("CC", "cc"))
    if not compiler:
        return None
    source = ROOT / "benchmarks" / "reference" / "scalar_ref.c"
    with tempfile.TemporaryDirectory(prefix="ski-scalar-ref-") as raw:
        binary = Path(raw) / "scalar_ref"
        run_process([compiler, "-O3", "-std=c11", source, "-o", binary])
        proc = run_process([binary, n, rounds], measure_rss=measure_rss)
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
                "rss_mb": (proc.peak_rss / (1024.0 * 1024.0)
                           if getattr(proc, "peak_rss", None) else None),
            }
        return results


def baseline_payload(rows):
    """Build a JSON-serializable baseline from captured benchmark rows."""
    benchmarks = {}
    for row in rows:
        name = row.get("benchmark")
        if not name:
            continue
        benchmarks[name] = {
            key: value for key, value in row.items()
            if key != "benchmark" and value is not None
        }
    return {
        "schema": BASELINE_SCHEMA,
        "platform": platform_tag(),
        "benchmarks": benchmarks,
    }


def write_baseline(path, rows):
    payload = baseline_payload(rows)
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return payload


def load_baseline(path):
    try:
        data = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise RuntimeError(f"cannot read baseline {path}: {exc}") from exc
    if not isinstance(data, dict) or data.get("schema") != BASELINE_SCHEMA:
        raise RuntimeError(
            f"unsupported baseline schema in {path}: "
            f"{data.get('schema') if isinstance(data, dict) else None!r}")
    if not isinstance(data.get("benchmarks"), dict):
        raise RuntimeError(f"baseline {path} has no benchmarks table")
    return data


def baseline_has_rss(baseline):
    for row in baseline.get("benchmarks", {}).values():
        if not isinstance(row, dict):
            continue
        if any(key.endswith("_rss_mb") for key in row):
            return True
    return False


def compare_baseline(rows, baseline, max_regression):
    """Compare captured rows with a baseline.

    All recorded metrics are "lower is better" (ms, MiB, bytes).  Extra keys
    in the current rows are allowed so a baseline can cover a subset of
    backends/options without forcing identical CLI flags.
    """
    failures = []
    checked = 0
    reference_rows = baseline.get("benchmarks", {})
    for row in rows:
        name = row.get("benchmark")
        reference = reference_rows.get(name)
        if not isinstance(reference, dict):
            continue
        if (isinstance(reference.get("result"), str) and
                "result" in row and row["result"] != reference["result"]):
            failures.append(
                f"{name}: result changed from {reference['result']!r} "
                f"to {row['result']!r}")
        for key, ref_value in reference.items():
            if key == "result" or not isinstance(ref_value, (int, float)):
                continue
            if not isinstance(row.get(key), (int, float)):
                continue
            checked += 1
            value = float(row[key])
            limit = float(ref_value) * (1.0 + max_regression)
            if value > limit:
                failures.append(
                    f"{name}/{key}: {value:.3f} exceeds {limit:.3f} "
                    f"(baseline {ref_value:.3f}, "
                    f"max regression {max_regression:.0%})")
    return failures, checked


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default="./build/ski")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--suite", choices=tuple(SUITES),
                        help="named benchmark suite (default: default)")
    parser.add_argument("--benchmarks", nargs="+",
                        help="explicit benchmark names (overrides --suite)")
    parser.add_argument("--backends", default="vm,jit,aot",
                        help="comma-separated subset of vm,jit,aot")
    parser.add_argument("--c-reference", action="store_true")
    parser.add_argument("--rss", action="store_true",
                        help="sample and report peak RSS per backend")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--baseline",
                        help="compare captured metrics against this JSON")
    parser.add_argument("--write-baseline",
                        help="write captured metrics to this JSON path")
    parser.add_argument("--max-regression", type=float, default=0.25,
                        help="allowed fractional increase over baseline")
    args = parser.parse_args()

    binary = Path(args.bin).resolve()
    if not binary.exists():
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2
    if args.repeats < 1:
        print("--repeats must be positive", file=sys.stderr)
        return 2
    if args.benchmarks and args.suite:
        print("--benchmarks and --suite cannot be combined", file=sys.stderr)
        return 2
    benchmarks = (args.benchmarks if args.benchmarks else
                  SUITES[args.suite] if args.suite else DEFAULT_BENCHMARKS)
    backends = [name.strip() for name in args.backends.split(",")
                if name.strip()]
    if any(name not in {"vm", "jit", "aot", "c"} for name in backends):
        print("--backends must be a subset of vm,jit,aot,c", file=sys.stderr)
        return 2
    if "c" in backends:
        args.c_reference = True
    if args.max_regression < 0:
        print("--max-regression must be non-negative", file=sys.stderr)
        return 2
    baseline = None
    if args.baseline:
        try:
            baseline = load_baseline(args.baseline)
        except RuntimeError as exc:
            print(str(exc), file=sys.stderr)
            return 2
        if baseline.get("platform") != platform_tag():
            print(
                f"baseline platform {baseline.get('platform')!r} differs from "
                f"current {platform_tag()!r}; comparing anyway",
                file=sys.stderr)
        if baseline_has_rss(baseline):
            args.rss = True
    if args.write_baseline:
        args.rss = True

    need_c_reference = (
        args.c_reference and
        any(name in C_REFERENCE_BENCHMARKS for name in benchmarks))
    c_results = (run_c_reference(measure_rss=args.rss)
                 if need_c_reference else None)
    rows = []
    failures = []
    for name in benchmarks:
        script = ROOT / "benchmarks" / f"{name}.ski"
        if not script.exists():
            failures.append(f"{name}: missing benchmark script")
            continue
        try:
            row = {"benchmark": name}
            results = {}
            if "vm" in backends:
                vm_ms, vm_result, vm_rss = run_source(
                    binary, script, False, args.repeats, args.rss)
                row["vm_ms"] = vm_ms
                if args.rss:
                    row["vm_rss_mb"] = (vm_rss / (1024.0 * 1024.0)
                                        if vm_rss else None)
                results["vm"] = vm_result
            if "jit" in backends:
                jit_ms, jit_result, jit_rss = run_source(
                    binary, script, True, args.repeats, args.rss)
                row["jit_ms"] = jit_ms
                if args.rss:
                    row["jit_rss_mb"] = (jit_rss / (1024.0 * 1024.0)
                                         if jit_rss else None)
                results["jit"] = jit_result
            if "aot" in backends:
                with tempfile.TemporaryDirectory(
                        prefix=f"ski-bench-{name}-") as tmp:
                    image, aot_build_ms = build_native_image(
                        binary, script, Path(tmp))
                    aot_image_bytes = image.stat().st_size
                    aot_ms, aot_result, aot_rss = run_native(
                        binary, image, args.repeats, args.rss)
                row["aot_ms"] = aot_ms
                row["aot_build_ms"] = aot_build_ms
                row["aot_image_bytes"] = aot_image_bytes
                if args.rss:
                    row["aot_rss_mb"] = (aot_rss / (1024.0 * 1024.0)
                                         if aot_rss else None)
                results["aot"] = aot_result
            if len(set(results.values())) > 1:
                failures.append(f"{name}: result mismatch {results!r}")
            row["result"] = next(iter(results.values()), "")
            if c_results and name in c_results:
                row["c_ms"] = c_results[name]["ms"]
                if args.rss:
                    row["c_rss_mb"] = c_results[name]["rss_mb"]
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

    baseline_checked = 0
    if baseline is not None:
        comparison_failures, baseline_checked = compare_baseline(
            rows, baseline, args.max_regression)
        failures.extend(comparison_failures)

    if args.write_baseline and not failures:
        try:
            write_baseline(args.write_baseline, rows)
        except OSError as exc:
            failures.append(f"cannot write baseline {args.write_baseline}: {exc}")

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
        if args.rss and rows:
            rss_header = f"{'benchmark':<22}"
            if "vm" in backends:
                rss_header += f"{'VM RSS(MiB)':>13}"
            if "jit" in backends:
                rss_header += f"{'JIT RSS(MiB)':>14}"
            if "aot" in backends:
                rss_header += f"{'AOT RSS(MiB)':>14}"
            if c_results:
                rss_header += f"{'C RSS(MiB)':>13}"
            print()
            print(rss_header)
            for row in rows:
                rss_line = f"{row['benchmark']:<22}"
                def fmt_rss(key):
                    value = row.get(key)
                    return f"{value:13.2f}" if value is not None else f"{'-':>13}"
                if "vm" in backends:
                    rss_line += fmt_rss("vm_rss_mb")
                if "jit" in backends:
                    rss_line += fmt_rss("jit_rss_mb")
                if "aot" in backends:
                    rss_line += fmt_rss("aot_rss_mb")
                if c_results:
                    rss_line += fmt_rss("c_rss_mb")
                print(rss_line)

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    if baseline is not None:
        message = (
            f"backend baseline gate passed ({baseline_checked} metrics)")
        print(message, file=sys.stderr if args.json else sys.stdout)
    if args.write_baseline:
        message = f"wrote backend baseline: {args.write_baseline}"
        print(message, file=sys.stderr if args.json else sys.stdout)
    if args.check:
        print("backend benchmark check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
