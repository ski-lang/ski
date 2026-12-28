#!/usr/bin/env python3
"""P4 minimal stage0 frontend closure benchmark.

Builds the pure-Ski seed frontend driver into a native application image with
the C++ AOT backend, then runs that image through ``ski_native_runtime`` on the
driver plus the complete ``seed_frontend`` package source (lexer, parser,
typechecker, module manifest), the valid frontend fixture, and the diagnostics
fixture.  The self-check and valid fixture must return ``[]`` diagnostics, and
source-mode/native-runtime outputs must match, proving the stage0 frontend
closure without source fallback.

Metrics are stored and compared as a machine-local relative baseline.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import bench_backends as backend_bench  # noqa: E402

BASELINE_SCHEMA = 1
DEFAULT_BASELINE = ROOT / "benchmarks" / "bench_stage0_frontend_baseline.json"
STAGE0_SOURCE = ROOT / "tools" / "ski_frontend_stage0.ski"
SEED_FRONTEND = ROOT / "tools" / "seed_frontend"
SELF_SOURCES = [
    STAGE0_SOURCE,
    SEED_FRONTEND / "lexer.ski",
    SEED_FRONTEND / "parser.ski",
    SEED_FRONTEND / "typecheck.ski",
    SEED_FRONTEND / "bytecode.ski",
    SEED_FRONTEND / "codegen.ski",
    SEED_FRONTEND / "module.ski",
]
VALID_INPUT = ROOT / "tests" / "frontend_oracle" / "typecheck" / "valid.ski"
ERROR_INPUT = ROOT / "tests" / "frontend_oracle" / "typecheck" / "errors.ski"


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
    """Read the provider length from the application image header.

    ``ski image inspect`` uses a metadata-only decode that intentionally skips
    payload fields, including the native provider.  The length still lives in
    the header, so read just that field here without decoding the image.
    """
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

    for _ in range(3):  # platform key, entry source name, entry source
        pos = skip_string(pos)
        if pos is None:
            return None
    pos += 4  # entry line count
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


def timed_runs(cmd: list[str], repeats: int):
    backend_bench.run_process(cmd, measure_rss=False)
    times = []
    peak_rss = 0
    output = ""
    for _ in range(repeats):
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


def run_allowing_diagnostics(cmd: list[str], env=None) -> str:
    proc = subprocess.run(
        [str(part) for part in cmd], env=env, text=True,
        capture_output=True, timeout=180)
    if proc.returncode not in (0, 1):
        raise RuntimeError(
            f"{cmd[0]} failed ({proc.returncode}): "
            f"{(proc.stderr or proc.stdout).strip()}")
    return proc.stdout


def run_source(ski: str, paths: list[Path], allow_diagnostics=False) -> str:
    env = dict(os.environ)
    env["SKI_VM"] = "1"
    env["SKI_JIT"] = "1"
    env["SKI_JIT_THRESHOLD"] = "1"
    cmd = [ski, str(STAGE0_SOURCE), *[str(path) for path in paths]]
    if allow_diagnostics:
        return run_allowing_diagnostics(cmd, env=env)
    return backend_bench.run_process(cmd, env=env).stdout


def collect(ski: str, runtime: str, repeats: int) -> dict:
    for path in SELF_SOURCES:
        if not path.is_file():
            raise RuntimeError(f"missing stage0 source: {path}")
    with tempfile.TemporaryDirectory(prefix="ski-stage0-frontend-") as raw:
        temp = Path(raw)
        image_base = temp / "stage0"
        build_started = time.perf_counter()
        backend_bench.run_process(
            [ski, "image", "build", "--level=native",
             str(STAGE0_SOURCE), "-o", str(image_base)])
        build_ms = (time.perf_counter() - build_started) * 1000.0
        images = sorted(temp.glob("stage0*.skim"))
        if not images:
            raise RuntimeError("stage0 native image was not produced")
        image = images[0]
        image_data = image.read_bytes()
        image_bytes = len(image_data)
        image_digest = hashlib.sha256(image_data).hexdigest()
        provider_bytes = parse_native_provider_bytes(image_data)

        self_paths = SELF_SOURCES
        self_run = timed_runs(
            [runtime, "--image", str(image), *[str(p) for p in self_paths]],
            repeats)
        if self_run["output"].strip() != "[]":
            raise RuntimeError(
                f"stage0 self-check diagnostics: {self_run['output']!r}")
        valid_run = timed_runs(
            [runtime, "--image", str(image), str(VALID_INPUT)], repeats)
        if valid_run["output"].strip() != "[]":
            raise RuntimeError(
                f"stage0 valid fixture diagnostics: {valid_run['output']!r}")
        error_output = run_allowing_diagnostics(
            [runtime, "--image", str(image), str(ERROR_INPUT)])
        if not error_output.strip() or error_output.strip() == "[]":
            raise RuntimeError(
                f"stage0 error fixture produced no diagnostics: "
                f"{error_output!r}")

        # Source-mode runs must match the native-runtime closure byte-for-byte.
        if run_source(ski, self_paths) != self_run["output"]:
            raise RuntimeError("stage0 native/source self-check mismatch")
        if run_source(ski, [VALID_INPUT]) != valid_run["output"]:
            raise RuntimeError("stage0 native/source valid fixture mismatch")
        if run_source(ski, [ERROR_INPUT], allow_diagnostics=True) != error_output:
            raise RuntimeError("stage0 native/source error fixture mismatch")

    lines = 0
    source_bytes = 0
    for path in SELF_SOURCES:
        text = path.read_text(encoding="utf-8")
        lines += len(text.splitlines())
        source_bytes += len(text.encode("utf-8"))
    return {
        "schema": BASELINE_SCHEMA,
        "platform": backend_bench.platform_tag(),
        "source": {
            "files": len(SELF_SOURCES),
            "lines": lines,
            "bytes": source_bytes,
        },
        "metrics": {
            "stage0_build_ms": round(build_ms, 3),
            "stage0_image_bytes": image_bytes,
            "stage0_native_provider_bytes": provider_bytes,
            "stage0_image_sha256": image_digest,
            "stage0_self_ms": self_run["ms"],
            "stage0_self_rss_mb": self_run["rss_mb"],
            "stage0_self_output_bytes": len(
                self_run["output"].encode("utf-8")),
            "stage0_valid_ms": valid_run["ms"],
            "stage0_valid_rss_mb": valid_run["rss_mb"],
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
        print(f"stage0 frontend closure ({data['platform']}): "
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
