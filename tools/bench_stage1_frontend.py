#!/usr/bin/env python3
"""Minimal stage1 frontend closure benchmark.

Builds ``tools/ski_frontend_stage1.ski`` into a native application image with
the C++ AOT backend, runs that native stage1 compiler through
``ski_native_runtime`` on the stage1 closure fixture to emit a bytecode-only
``.skim`` image, and executes the generated image with the portable VM.  The
generated image output must match the fixture's expected output.

Metrics are stored and compared as a machine-local relative baseline.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import statistics
import struct
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import bench_backends as backend_bench  # noqa: E402

BASELINE_SCHEMA = 1
DEFAULT_BASELINE = ROOT / "benchmarks" / "bench_stage1_frontend_baseline.json"
STAGE1_SOURCE = ROOT / "tools" / "ski_frontend_stage1.ski"
SEED_FRONTEND = ROOT / "tools" / "seed_frontend"
SOURCE_FILES = [
    STAGE1_SOURCE,
    SEED_FRONTEND / "lexer.ski",
    SEED_FRONTEND / "parser.ski",
    SEED_FRONTEND / "typecheck.ski",
    SEED_FRONTEND / "bytecode.ski",
    SEED_FRONTEND / "codegen.ski",
    SEED_FRONTEND / "module.ski",
]
CLOSURE_FIXTURE = ROOT / "tests" / "frontend_oracle" / "stage1" / "closure.ski"
CLOSURE_EXPECTED = ROOT / "tests" / "frontend_oracle" / "stage1" / "closure.expected"


def native_runtime_path(ski: str) -> str:
    path = Path(ski)
    name = "ski_native_runtime"
    if path.suffix.lower() == ".exe":
        name += ".exe"
    candidate = path.with_name(name)
    if candidate.exists():
        return str(candidate)
    return name


def parse_native_provider_bytes(image: bytes):
    if len(image) < 6 + 2 + 4 + 4 + 4 + 4 + 4 + 8 + 4 + 4 or image[:6] != b"SKIIMG":
        return None
    pos = 6
    header_size = struct.unpack_from("<I", image, pos + 2)[0]
    pos += 2 + 4 + 4 + 4 + 4 + 4 + 8 + 4 + 4

    def skip_string(offset: int):
        if offset + 4 > len(image):
            return None
        length = struct.unpack_from("<I", image, offset)[0]
        offset += 4 + length
        return offset if offset <= len(image) else None

    for _ in range(3):
        pos = skip_string(pos)
        if pos is None:
            return None
    pos += 4
    if pos + 4 > len(image):
        return None
    ir_count = struct.unpack_from("<I", image, pos)[0]
    pos += 4
    for _ in range(ir_count):
        pos = skip_string(pos)
        if pos is None:
            return None
    if pos + 4 > len(image):
        return None
    code_count = struct.unpack_from("<I", image, pos)[0]
    pos += 4 + code_count * 16
    if pos + 4 > len(image) or header_size > len(image):
        return None
    provider_bytes = struct.unpack_from("<I", image, pos)[0]
    return provider_bytes if pos + 4 + provider_bytes <= len(image) else None


def timed_runs(cmd: list[str], repeats: int, setup=None):
    if setup is not None:
        setup()
    backend_bench.run_process(cmd, measure_rss=False)
    times = []
    peak_rss = 0
    output = ""
    for _ in range(repeats):
        if setup is not None:
            setup()
        started = time.perf_counter()
        proc = backend_bench.run_process(cmd, measure_rss=True)
        times.append((time.perf_counter() - started) * 1000.0)
        output = proc.stdout
        if getattr(proc, "peak_rss", None):
            peak_rss = max(peak_rss, proc.peak_rss)
    return {
        "ms": round(statistics.median(times), 3),
        "rss_mb": round(peak_rss / (1024.0 * 1024.0), 3) if peak_rss else None,
        "output": output,
    }


def collect(ski: str, runtime: str, repeats: int) -> dict:
    for path in SOURCE_FILES + [CLOSURE_FIXTURE, CLOSURE_EXPECTED]:
        if not path.is_file():
            raise RuntimeError(f"missing stage1 source/fixture: {path}")
    expected = CLOSURE_EXPECTED.read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory(prefix="ski-stage1-frontend-") as raw:
        temp = Path(raw)
        image_base = temp / "stage1"
        build_started = time.perf_counter()
        backend_bench.run_process(
            [ski, "image", "build", "--level=native",
             str(STAGE1_SOURCE), "-o", str(image_base)],
            timeout=300)
        build_ms = (time.perf_counter() - build_started) * 1000.0
        images = sorted(temp.glob("stage1*.skim"))
        if not images:
            raise RuntimeError("stage1 native image was not produced")
        image = images[0]
        image_data = image.read_bytes()
        image_bytes = len(image_data)
        image_digest = hashlib.sha256(image_data).hexdigest()
        provider_bytes = parse_native_provider_bytes(image_data)

        generated = temp / "closure.skim"

        def clear_generated():
            if generated.exists():
                generated.unlink()

        compile_run = timed_runs(
            [runtime, "--image", str(image), str(CLOSURE_FIXTURE),
             str(generated)],
            repeats, setup=clear_generated)
        if compile_run["output"].strip() != "[]":
            raise RuntimeError(
                f"stage1 native compile diagnostics: "
                f"{compile_run['output']!r}")
        if not generated.is_file() or generated.stat().st_size == 0:
            raise RuntimeError("stage1 did not emit a generated image")
        generated_data = generated.read_bytes()
        generated_bytes = len(generated_data)
        generated_digest = hashlib.sha256(generated_data).hexdigest()

        run_run = timed_runs(
            [ski, str(generated)], repeats)
        if run_run["output"] != expected:
            raise RuntimeError(
                f"stage1 generated image output mismatch: "
                f"expected {expected!r}, got {run_run['output']!r}")
        if compile_run["ms"] <= 0 or run_run["ms"] <= 0:
            raise RuntimeError("invalid stage1 timing")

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
            "stage1_build_ms": round(build_ms, 3),
            "stage1_image_bytes": image_bytes,
            "stage1_native_provider_bytes": provider_bytes,
            "stage1_image_sha256": image_digest,
            "stage1_compile_ms": compile_run["ms"],
            "stage1_compile_rss_mb": compile_run["rss_mb"],
            "stage1_compile_output_bytes": len(
                compile_run["output"].encode("utf-8")),
            "stage1_generated_image_bytes": generated_bytes,
            "stage1_generated_image_sha256": generated_digest,
            "stage1_run_ms": run_run["ms"],
            "stage1_run_rss_mb": run_run["rss_mb"],
            "stage1_run_output_bytes": len(
                run_run["output"].encode("utf-8")),
        },
    }


def compare_baseline(metrics: dict, baseline: dict, max_regression: float):
    failures = []
    checked = 0
    reference = baseline.get("metrics", {})
    for key, ref in reference.items():
        if not isinstance(ref, (int, float)):
            continue
        if key.endswith("_sha256"):
            continue
        value = metrics.get(key)
        if not isinstance(value, (int, float)):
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
    parser.add_argument("--runtime", default=None)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--write-baseline", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--max-regression", type=float, default=0.25)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    runtime = args.runtime or native_runtime_path(args.bin)
    data = collect(args.bin, runtime, args.repeats)
    if args.write_baseline:
        args.write_baseline.parent.mkdir(parents=True, exist_ok=True)
        args.write_baseline.write_text(
            json.dumps(data, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {args.write_baseline}")
    if args.json:
        print(json.dumps(data, indent=2))
    else:
        print(f"stage1 frontend closure ({data['platform']}): "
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
