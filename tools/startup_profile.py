#!/usr/bin/env python3
"""Measure Ski interpreter startup phases.

The in-process marks emitted by SKI_STARTUP_STATS only cover time inside
main().  Wall time also includes process creation, the OS loader, CRT startup
and shared-library initialization, which for short scripts is usually larger
than everything the interpreter does.

Marks are sequential deltas between lifecycle points.  Spans record
independently nested regions (imports, namespace construction, embedded package
parsing).  Span rows are indented by nesting depth in the profiler output.
"""

import argparse
import json
import os
import platform
import re
import statistics
import subprocess
import sys
import time

CASES = [
    ("empty", ""),
    ("import std", "import std;\n"),
    ("import web", "import web.web;\n"),
]

VARIANTS = [
    ("default", {}),
    ("jit=0", {"SKI_JIT": "0"}),
    ("no-vm", {"SKI_VM": "0"}),
]

MARK_RE = re.compile(r"\[startup\] (\S+)\s+([0-9.]+) ms$")
SPAN_RE = re.compile(r"\[startup\] ( *\S.*?)\s+([0-9.]+) ms$")
BASELINE_SCHEMA = 1


def platform_tag():
    system = platform.system().lower()
    machine = platform.machine().lower()
    if machine in ("amd64", "x64"):
        machine = "x86_64"
    elif machine in ("arm64", "aarch64"):
        machine = "arm64"
    return f"{system}-{machine}"


def run_once(binary, source, env):
    started = time.perf_counter()
    proc = subprocess.run(
        [binary, "-"],
        input=source,
        text=True,
        capture_output=True,
        env=env,
        timeout=30,
    )
    wall_ms = (time.perf_counter() - started) * 1000.0
    marks = {}
    spans = []
    total = None
    in_spans = False
    for line in proc.stderr.splitlines():
        match = re.match(r"\[startup\] total_ms=([0-9.]+)", line)
        if match:
            total = float(match.group(1))
            continue
        if line.rstrip() == "[startup] spans:":
            in_spans = True
            continue
        match = SPAN_RE.match(line) if in_spans else None
        if match:
            text = match.group(1)
            depth = max(0, (len(text) - len(text.lstrip()) - 2) // 2)
            spans.append((text.strip(), depth, float(match.group(2))))
            continue
        match = MARK_RE.match(line)
        if match:
            name = match.group(1)
            marks[name] = marks.get(name, 0.0) + float(match.group(2))
    if total is None:
        raise RuntimeError(
            f"profiler output missing; exit={proc.returncode}\n{proc.stderr}")
    return total, wall_ms, marks, spans


def measure(binary, source, env, runs):
    samples = [run_once(binary, source, env) for _ in range(runs + 3)]
    samples = samples[3:]
    phases = {}
    span_names = {}
    imports = []
    for _, _, marks, spans in samples:
        for name, value in marks.items():
            phases.setdefault(name, []).append(value)
        for name, depth, value in spans:
            span_names.setdefault(name, []).append(value)
        imports.append(sum(value for name, depth, value in spans
                           if depth == 0 and name.startswith("import ")))
    return {
        "total": statistics.median(item[0] for item in samples),
        "wall": statistics.median(item[1] for item in samples),
        "imports": statistics.median(imports),
        "phases": {
            name: statistics.median(values)
            for name, values in phases.items()
        },
        "spans": {
            name: statistics.median(values)
            for name, values in span_names.items()
        },
        "last_spans": samples[-1][3],
    }


def result_metrics(result):
    phases = result["phases"]
    spans = result["spans"]
    std_ns = spans.get("std_namespace", 0.0)
    eval_rest = max(0.0, phases.get("parse_eval", 0.0) - result["imports"])
    return {
        "wall_ms": result["wall"],
        "total_ms": result["total"],
        "imports_ms": result["imports"],
        "std_namespace_ms": std_ns,
        "eval_rest_ms": eval_rest,
    }


def public_results(collected):
    output = {}
    for variant, cases in collected.items():
        output[variant] = {}
        for label, result in cases.items():
            item = result_metrics(result)
            item["phases"] = result["phases"]
            item["spans"] = result["spans"]
            output[variant][label] = item
    return output


def baseline_payload(collected):
    return {
        "schema": BASELINE_SCHEMA,
        "platform": platform_tag(),
        "results": {
            variant: {
                label: result_metrics(result)
                for label, result in cases.items()
            }
            for variant, cases in collected.items()
        },
    }


def load_baseline(path):
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError) as exc:
        raise RuntimeError(f"cannot read baseline {path}: {exc}") from exc
    if not isinstance(data, dict) or data.get("schema") != BASELINE_SCHEMA:
        raise RuntimeError(
            f"unsupported baseline schema in {path}: "
            f"{data.get('schema') if isinstance(data, dict) else None!r}")
    if not isinstance(data.get("results"), dict):
        raise RuntimeError(f"baseline {path} has no startup results table")
    return data


def compare_baseline(collected, baseline, max_regression, floor_ms):
    failures = []
    checked = 0
    reference = baseline.get("results", {})
    for variant, cases in collected.items():
        ref_cases = reference.get(variant)
        if not isinstance(ref_cases, dict):
            continue
        for label, result in cases.items():
            ref_metrics = ref_cases.get(label)
            if not isinstance(ref_metrics, dict):
                continue
            metrics = result_metrics(result)
            for key, ref_value in ref_metrics.items():
                if not isinstance(ref_value, (int, float)):
                    continue
                value = metrics.get(key)
                if not isinstance(value, (int, float)):
                    continue
                checked += 1
                limit = float(ref_value) * (1.0 + max_regression) + floor_ms
                if value > limit:
                    failures.append(
                        f"{variant}/{label}/{key}: {value:.3f} ms exceeds "
                        f"{limit:.3f} ms (baseline {ref_value:.3f} ms, "
                        f"max regression {max_regression:.0%}, "
                        f"floor {floor_ms:.1f} ms)")
    return failures, checked


def main():
    default_bin = "build/ski.exe" if os.name == "nt" else "build/ski"
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin", default=default_bin)
    parser.add_argument("--runs", type=int, default=12)
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="print every mark and the span tree for each case")
    parser.add_argument("--json", action="store_true",
                        help="emit measured results as JSON")
    parser.add_argument("--baseline",
                        help="compare startup metrics against this JSON")
    parser.add_argument("--write-baseline",
                        help="write captured startup metrics to this JSON")
    parser.add_argument("--max-regression", type=float, default=0.5,
                        help="allowed fractional increase over baseline")
    parser.add_argument("--floor-ms", type=float, default=2.0,
                        help="absolute millisecond slack for startup noise")
    args = parser.parse_args()
    if args.max_regression < 0 or args.floor_ms < 0:
        parser.error("--max-regression and --floor-ms must be non-negative")

    binary = os.path.abspath(args.bin)
    if not os.path.exists(binary):
        raise SystemExit(f"binary not found: {binary}")

    base = os.path.dirname(os.path.abspath(__file__))
    os.environ["SKI_PACKAGE_PATH"] = os.pathsep.join([
        os.path.abspath(os.path.join(base, "..", "extras")),
        os.path.abspath(os.path.join(base, "..", "examples")),
    ])

    baseline = None
    if args.baseline:
        try:
            baseline = load_baseline(args.baseline)
        except RuntimeError as exc:
            print(str(exc), file=sys.stderr)
            return 1
        if baseline.get("platform") != platform_tag():
            print(
                f"baseline platform {baseline.get('platform')!r} differs from "
                f"current {platform_tag()!r}; comparing anyway",
                file=sys.stderr)

    if not args.json:
        header = (f"{'variant':10s} {'case':14s} {'wall':>8s} "
                  f"{'main':>8s} {'config':>8s} {'imports':>8s} "
                  f"{'std_ns':>8s} {'eval_rest':>9s}")
        print(header)

    collected = {}
    for variant, extra in VARIANTS:
        env = os.environ.copy()
        env["SKI_STARTUP_STATS"] = "1"
        env.update(extra)
        collected[variant] = {}
        for label, source in CASES:
            result = measure(binary, source, env, args.runs)
            collected[variant][label] = result
            if args.json:
                continue
            phases = result["phases"]
            imports = result["imports"]
            std_ns = result["spans"].get("std_namespace", 0.0)
            eval_rest = max(0.0, phases.get("parse_eval", 0.0) - imports)
            print(f"{variant:10s} {label:14s} "
                  f"{result['wall']:8.3f} {result['total']:8.3f} "
                  f"{phases.get('runtime_config', 0.0):8.3f} "
                  f"{imports:8.3f} {std_ns:8.3f} {eval_rest:9.3f}")

    checked = 0
    if baseline is not None:
        failures, checked = compare_baseline(
            collected, baseline, args.max_regression, args.floor_ms)
        if failures:
            for failure in failures:
                print(f"FAIL: {failure}", file=sys.stderr)
            if args.json:
                print(json.dumps(public_results(collected), indent=2))
            return 1
        message = f"startup baseline gate passed ({checked} metrics)"
        print(message, file=sys.stderr if args.json else sys.stdout)

    if args.write_baseline:
        try:
            with open(args.write_baseline, "w", encoding="utf-8") as handle:
                json.dump(baseline_payload(collected), handle, indent=2)
                handle.write("\n")
        except OSError as exc:
            print(f"cannot write baseline {args.write_baseline}: {exc}",
                  file=sys.stderr)
            return 1
        message = f"wrote startup baseline: {args.write_baseline}"
        print(message, file=sys.stderr if args.json else sys.stdout)

    if args.json:
        print(json.dumps(public_results(collected), indent=2))
        return 0

    if not args.verbose:
        return 0

    for variant, extra in VARIANTS:
        if variant != "default":
            continue
        for label, source in CASES:
            result = collected[variant][label]
            print(f"\n[{label}] main={result['total']:.3f} ms "
                  f"wall={result['wall']:.3f} ms")
            for name, value in result["phases"].items():
                print(f"  {name:26s} {value:8.3f} ms")
            if result["last_spans"]:
                print("  spans:")
                for name, depth, value in result["last_spans"]:
                    print(
                        f"  {' ' * (2 + depth * 2)}{name:24s} "
                        f"{value:8.3f} ms")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except RuntimeError as error:
        print(error, file=sys.stderr)
        sys.exit(1)
