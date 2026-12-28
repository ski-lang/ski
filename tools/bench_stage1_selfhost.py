#!/usr/bin/env python3
"""Stage1 self-hosting / stage2 fixed-point benchmark.

Compiles the seed frontend package closure plus the stage1 driver with the
stage1 compiler into a module-graph ``stage2`` image, then runs ``stage2`` to
compile the same sources into ``stage3``.  The benchmark records compile time,
peak RSS, image sizes, fixed-point digest and module count.

Metrics are stored and compared as a machine-local relative baseline.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import statistics
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import bench_backends as backend_bench  # noqa: E402

BASELINE_SCHEMA = 1
DEFAULT_BASELINE = ROOT / "benchmarks" / "bench_stage1_selfhost_baseline.json"
STAGE1_SOURCE = ROOT / "tools" / "ski_frontend_stage1.ski"
SEED_FRONTEND = ROOT / "tools" / "seed_frontend"
SOURCE_FILES = [
    STAGE1_SOURCE,
    SEED_FRONTEND / "module.ski",
    SEED_FRONTEND / "lexer.ski",
    SEED_FRONTEND / "parser.ski",
    SEED_FRONTEND / "typecheck.ski",
    SEED_FRONTEND / "bytecode.ski",
    SEED_FRONTEND / "codegen.ski",
]
EXPECTED_MODULES = 6


def timed_run(ski: str, cmd: list[str], setup):
    setup()
    started = time.perf_counter()
    proc = backend_bench.run_process(cmd, measure_rss=True)
    elapsed_ms = (time.perf_counter() - started) * 1000.0
    return {
        "ms": elapsed_ms,
        "rss_mb": (round(proc.peak_rss / (1024.0 * 1024.0), 3)
                   if getattr(proc, "peak_rss", None) else None),
        "output": proc.stdout,
        "stderr": proc.stderr,
        "returncode": proc.returncode,
    }


def module_count(ski: str, image: Path) -> int:
    proc = backend_bench.run_process(
        [ski, "image", "inspect", "--json", str(image)])
    info = json.loads(proc.stdout)
    return len(info.get("modules", []))


def collect(ski: str, repeats: int) -> dict:
    for path in SOURCE_FILES:
        if not path.is_file():
            raise RuntimeError(f"missing self-host source: {path}")
    if repeats < 1:
        raise RuntimeError("repeats must be positive")
    with tempfile.TemporaryDirectory(prefix="ski-stage1-selfhost-bench-") as raw:
        temp = Path(raw)
        stage2 = temp / "stage2.skim"
        stage3 = temp / "stage3.skim"

        def clear_stage2():
            if stage2.exists():
                stage2.unlink()

        def clear_stage3():
            if stage3.exists():
                stage3.unlink()

        stage1_cmd = [ski, str(STAGE1_SOURCE), str(STAGE1_SOURCE), str(stage2)]
        stage2_cmd = [ski, str(stage2), str(STAGE1_SOURCE), str(stage3)]

        # Warm up both compiler stages and verify the fixed point once.
        warm1 = timed_run(ski, stage1_cmd, clear_stage2)
        if warm1["returncode"] != 0 or warm1["output"].strip() != "[]":
            raise RuntimeError(
                f"stage1 self compile failed: {warm1['output']!r} "
                f"{warm1['stderr']!r}")
        if not stage2.is_file():
            raise RuntimeError("stage1 did not emit stage2 image")
        warm2 = timed_run(ski, stage2_cmd, clear_stage3)
        if warm2["returncode"] != 0 or warm2["output"].strip() != "[]":
            raise RuntimeError(
                f"stage2 self compile failed: {warm2['output']!r} "
                f"{warm2['stderr']!r}")
        if not stage3.is_file():
            raise RuntimeError("stage2 did not emit stage3 image")
        if stage2.read_bytes() != stage3.read_bytes():
            raise RuntimeError("stage2/stage3 fixed point mismatch")
        modules = module_count(ski, stage2)
        if modules != EXPECTED_MODULES:
            raise RuntimeError(
                f"stage2 module graph: expected {EXPECTED_MODULES}, got {modules}")

        stage1_times = []
        stage2_times = []
        stage1_rss = 0
        stage2_rss = 0
        for _ in range(repeats):
            one = timed_run(ski, stage1_cmd, clear_stage2)
            if one["returncode"] != 0 or one["output"].strip() != "[]":
                raise RuntimeError(
                    f"stage1 self compile failed: {one['output']!r} "
                    f"{one['stderr']!r}")
            two = timed_run(ski, stage2_cmd, clear_stage3)
            if two["returncode"] != 0 or two["output"].strip() != "[]":
                raise RuntimeError(
                    f"stage2 self compile failed: {two['output']!r} "
                    f"{two['stderr']!r}")
            if stage2.read_bytes() != stage3.read_bytes():
                raise RuntimeError("stage2/stage3 fixed point mismatch")
            stage1_times.append(one["ms"])
            stage2_times.append(two["ms"])
            if one["rss_mb"]:
                stage1_rss = max(stage1_rss, one["rss_mb"])
            if two["rss_mb"]:
                stage2_rss = max(stage2_rss, two["rss_mb"])

        stage2_bytes = stage2.read_bytes()
        stage3_bytes = stage3.read_bytes()
        stage2_digest = hashlib.sha256(stage2_bytes).hexdigest()
        stage3_digest = hashlib.sha256(stage3_bytes).hexdigest()
        if stage2_digest != stage3_digest:
            raise RuntimeError("stage2/stage3 digest mismatch")

    lines = 0
    source_bytes = 0
    for path in SOURCE_FILES:
        text = path.read_text(encoding="utf-8")
        lines += len(text.splitlines())
        source_bytes += len(text.encode("utf-8"))
    return {
        "schema": BASELINE_SCHEMA,
        "platform": backend_bench.platform_tag(),
        "source": {
            "files": len(SOURCE_FILES),
            "lines": lines,
            "bytes": source_bytes,
        },
        "metrics": {
            "stage1_to_stage2_ms": round(statistics.median(stage1_times), 3),
            "stage1_to_stage2_rss_mb": round(stage1_rss, 3),
            "stage2_to_stage3_ms": round(statistics.median(stage2_times), 3),
            "stage2_to_stage3_rss_mb": round(stage2_rss, 3),
            "stage2_image_bytes": len(stage2_bytes),
            "stage3_image_bytes": len(stage3_bytes),
            "stage2_image_sha256": stage2_digest,
            "stage3_image_sha256": stage3_digest,
            "stage2_modules": modules,
            "fixed_point": 1 if stage2_bytes == stage3_bytes else 0,
        },
    }


def compare_baseline(metrics: dict, baseline: dict, max_regression: float):
    failures = []
    checked = 0
    reference = baseline.get("metrics", {})
    for key, ref in reference.items():
        if not isinstance(ref, (int, float)) or isinstance(ref, bool):
            continue
        if key.endswith("_sha256"):
            continue
        value = metrics.get(key)
        if not isinstance(value, (int, float)) or isinstance(value, bool):
            failures.append(f"{key}: missing metric")
            continue
        checked += 1
        limit = float(ref) * (1.0 + max_regression)
        if float(value) > limit:
            failures.append(
                f"{key}: {float(value):.3f} exceeds {limit:.3f} "
                f"(baseline {float(ref):.3f}, "
                f"max regression {max_regression:.0%})")
    return failures, checked


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default=str(ROOT / "build-wsl-jit" / "ski"))
    parser.add_argument("--repeats", type=int, default=2)
    parser.add_argument("--write-baseline", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--max-regression", type=float, default=0.25)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    data = collect(args.bin, args.repeats)
    if args.write_baseline:
        args.write_baseline.parent.mkdir(parents=True, exist_ok=True)
        args.write_baseline.write_text(
            json.dumps(data, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {args.write_baseline}")
    if args.json:
        print(json.dumps(data, indent=2))
    else:
        print(f"stage1 self-host fixed point ({data['platform']}): "
              f"files={data['source']['files']} "
              f"lines={data['source']['lines']} "
              f"bytes={data['source']['bytes']}")
        for key, value in data["metrics"].items():
            print(f"  {key}={value}")
    baseline_path = args.baseline
    if baseline_path is None and args.check:
        baseline_path = DEFAULT_BASELINE
    if baseline_path is not None:
        baseline = json.loads(baseline_path.read_text(encoding="utf-8"))
        if baseline.get("schema") != BASELINE_SCHEMA:
            raise RuntimeError(f"unsupported baseline schema in {baseline_path}")
        failures, checked = compare_baseline(
            data["metrics"], baseline, args.max_regression)
        if failures:
            for failure in failures:
                print(f"FAIL: {failure}", file=sys.stderr)
            return 1
        print(f"baseline check passed ({checked} metrics)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
