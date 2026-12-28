#!/usr/bin/env python3
"""P4 baseline: pure-Ski seed frontend (VM/JIT/AOT) vs C++ frontend.

Generates a deterministic syntax subset corpus supported by the seed lexer
and parser, then records end-to-end process timings, peak RSS, native-AOT
build time and image size.  Seed VM/JIT/AOT outputs are checked for equality.

Results can be stored and compared as a machine-local relative baseline with
``--write-baseline`` / ``--baseline`` / ``--max-regression``.
"""
from __future__ import annotations

import argparse
import json
import os
import statistics
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import bench_backends as backend_bench  # noqa: E402

BASELINE_SCHEMA = 1
DEFAULT_BASELINE = ROOT / "benchmarks" / "bench_bootstrap_frontend_baseline.json"
SEED_SCRIPTS = {
    "seed_lex": ROOT / "tools" / "ski_frontend_seed_lex.ski",
    "seed_parse": ROOT / "tools" / "ski_frontend_seed_parse.ski",
    "seed_typecheck": ROOT / "tools" / "ski_frontend_seed_typecheck.ski",
}


def make_corpus(blocks: int) -> str:
    parts: list[str] = []
    for i in range(blocks):
        parts.extend([
            f"let value_{i}: int = {i} + 1 * 2;",
            f"func helper_{i}(a: int, b: int): int {{",
            "  let x: int = a + b * 2;",
            "  if (x > 10) { return x - 1; } else { return x + 1; }",
            "}",
            f"let result_{i}: int = helper_{i}(value_{i}, {i + 1});",
        ])
    return "\n".join(parts) + "\n"


def median_ms(times: list[float]) -> float:
    return round(statistics.median(times), 3)


def timed_runs(cmd: list[str], repeats: int, env: dict | None = None):
    """Run once for warmup, then measure `repeats` times with peak RSS."""
    backend_bench.run_process(cmd, env=env, measure_rss=False)
    times: list[float] = []
    peak_rss = 0
    output = ""
    for _ in range(repeats):
        started = time.perf_counter()
        proc = backend_bench.run_process(cmd, env=env, measure_rss=True)
        times.append((time.perf_counter() - started) * 1000.0)
        output = proc.stdout
        if getattr(proc, "peak_rss", None):
            peak_rss = max(peak_rss, proc.peak_rss)
    return {
        "ms": median_ms(times),
        "rss_mb": round(peak_rss / (1024.0 * 1024.0), 3) if peak_rss else None,
        "output": output,
    }


def run_cpp(binary: str, command: list[str], corpus: Path, repeats: int):
    result = timed_runs([binary, *command, str(corpus)], repeats)
    # Both `ski lex --format=json` and `ski lint --format=json` emit JSON.
    json.loads(result["output"])
    return {
        "ms": result["ms"],
        "rss_mb": result["rss_mb"],
        "output_bytes": len(result["output"].encode("utf-8")),
    }


def run_seed(binary: str, name: str, corpus: Path, repeats: int, temp: Path):
    script = SEED_SCRIPTS[name]
    outputs = {}
    env_vm = dict(os.environ)
    env_vm["SKI_VM"] = "1"
    env_vm["SKI_JIT"] = "0"
    env_vm["SKI_JIT_THRESHOLD"] = "1"
    vm = timed_runs([binary, str(script), str(corpus)], repeats, env=env_vm)
    outputs["vm"] = vm["output"]

    env_jit = dict(env_vm)
    env_jit["SKI_JIT"] = "1"
    jit = timed_runs([binary, str(script), str(corpus)], repeats, env=env_jit)
    outputs["jit"] = jit["output"]

    image_out = temp / name
    build_started = time.perf_counter()
    backend_bench.run_process(
        [binary, "image", "build", "--level=native", str(script), "-o", str(image_out)],
        env=dict(os.environ))
    aot_build_ms = (time.perf_counter() - build_started) * 1000.0
    images = sorted(temp.glob(f"{name}*.skim"))
    if not images:
        raise RuntimeError(f"native AOT image was not produced for {name}")
    image = images[0]
    aot = timed_runs(
        [binary, "image", "run", str(image), str(corpus)], repeats)
    outputs["aot"] = aot["output"]

    if outputs["vm"] != outputs["jit"] or outputs["vm"] != outputs["aot"]:
        raise RuntimeError(f"{name}: VM/JIT/AOT output mismatch")
    if not outputs["vm"].strip():
        raise RuntimeError(f"{name}: empty output")
    if name == "seed_typecheck" and json.loads(outputs["vm"]) != []:
        raise RuntimeError(f"{name}: generated corpus produced diagnostics")
    return {
        "vm_ms": vm["ms"],
        "vm_rss_mb": vm["rss_mb"],
        "jit_ms": jit["ms"],
        "jit_rss_mb": jit["rss_mb"],
        "aot_ms": aot["ms"],
        "aot_build_ms": round(aot_build_ms, 3),
        "aot_image_bytes": image.stat().st_size,
        "aot_rss_mb": aot["rss_mb"],
        "output_bytes": len(outputs["vm"].encode("utf-8")),
    }


def collect(binary: str, blocks: int, repeats: int) -> dict:
    corpus_text = make_corpus(blocks)
    with tempfile.TemporaryDirectory(prefix="ski-bootstrap-frontend-") as raw:
        temp = Path(raw)
        corpus = temp / "corpus.ski"
        corpus.write_text(corpus_text, encoding="utf-8")
        benchmarks = {
            "cpp_lex": run_cpp(binary, ["lex", "--format=json"], corpus, repeats),
            "cpp_lint": run_cpp(
                binary, ["lint", "--format=json", "--typecheck=strict"], corpus, repeats),
        }
        for name in SEED_SCRIPTS:
            benchmarks[name] = run_seed(binary, name, corpus, repeats, temp)
    return {
        "schema": BASELINE_SCHEMA,
        "platform": backend_bench.platform_tag(),
        "corpus": {
            "blocks": blocks,
            "lines": len(corpus_text.splitlines()),
            "bytes": len(corpus_text.encode("utf-8")),
        },
        "benchmarks": benchmarks,
    }


def compare_baseline(data: dict, baseline: dict, max_regression: float):
    failures = []
    checked = 0
    reference_benchmarks = baseline.get("benchmarks", {})
    for name, values in data.get("benchmarks", {}).items():
        reference = reference_benchmarks.get(name)
        if not isinstance(reference, dict):
            continue
        for key, ref_value in reference.items():
            if not isinstance(ref_value, (int, float)):
                continue
            value = values.get(key)
            if not isinstance(value, (int, float)):
                continue
            checked += 1
            limit = float(ref_value) * (1.0 + max_regression)
            if float(value) > limit:
                failures.append(
                    f"{name}/{key}: {float(value):.3f} exceeds {limit:.3f} "
                    f"(baseline {float(ref_value):.3f}, "
                    f"max regression {max_regression:.0%})")
    return failures, checked


def print_summary(data: dict) -> None:
    corpus = data["corpus"]
    print(f"bootstrap frontend baseline ({data['platform']}): "
          f"blocks={corpus['blocks']} lines={corpus['lines']} bytes={corpus['bytes']}")
    for name, values in data["benchmarks"].items():
        parts = [f"{key}={value}" for key, value in values.items()]
        print(f"  {name:<11} " + " ".join(parts))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default=str(ROOT / "build-wsl-jit" / "ski"))
    parser.add_argument("--blocks", type=int, default=60)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--write-baseline", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--max-regression", type=float, default=0.25)
    parser.add_argument("--check", action="store_true",
                        help="compare against --baseline or the committed default")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()

    data = collect(args.bin, args.blocks, args.repeats)
    if args.write_baseline:
        args.write_baseline.parent.mkdir(parents=True, exist_ok=True)
        args.write_baseline.write_text(
            json.dumps(data, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {args.write_baseline}")

    if args.json:
        print(json.dumps(data, indent=2))
    else:
        print_summary(data)

    baseline_path = args.baseline
    if baseline_path is None and args.check:
        baseline_path = DEFAULT_BASELINE
    if baseline_path is not None:
        baseline = json.loads(baseline_path.read_text(encoding="utf-8"))
        if baseline.get("schema") != BASELINE_SCHEMA:
            raise RuntimeError(f"unsupported baseline schema in {baseline_path}")
        failures, checked = compare_baseline(data, baseline, args.max_regression)
        if failures:
            for failure in failures:
                print(f"FAIL: {failure}", file=sys.stderr)
            return 1
        print(f"baseline check passed ({checked} metrics)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
