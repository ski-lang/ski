#!/usr/bin/env python3
"""Profile the seed typechecker over a generated or supplied Ski source."""
from __future__ import annotations

import argparse
import json
import os
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import bench_bootstrap_frontend as bootstrap  # noqa: E402

DRIVER = ROOT / "tools" / "ski_frontend_seed_typecheck.ski"


def median_map(items: list[dict]) -> dict:
    keys = set()
    for item in items:
        keys.update(item)
    out = {}
    for key in sorted(keys):
        values = [item[key] for item in items if isinstance(item.get(key), (int, float))]
        if values:
            out[key] = round(statistics.median(values), 3)
    return out


def merge_profile(samples: list[dict]) -> dict:
    counts = median_map([sample.get("counts", {}) for sample in samples])
    times = median_map([sample.get("times_ms", {}) for sample in samples])
    phases = median_map([sample.get("phases_ms", {}) for sample in samples])
    kinds = median_map([sample.get("node_kinds", {}) for sample in samples])
    return {
        "counts": counts,
        "times_ms": times,
        "phases_ms": phases,
        "node_kinds": kinds,
    }


def run_profile(ski: str, source: Path, repeats: int) -> dict:
    env = dict(os.environ)
    env["SKI_TC_PROFILE"] = "1"
    env.pop("SKI_VM", None)
    env.pop("SKI_JIT", None)
    samples = []
    wall_times = []
    for _ in range(repeats):
        started = time.perf_counter()
        proc = subprocess.run(
            [ski, str(DRIVER), str(source)],
            cwd=ROOT,
            env=env,
            capture_output=True,
            text=True,
            timeout=180,
        )
        wall_times.append((time.perf_counter() - started) * 1000.0)
        if proc.returncode != 0:
            raise RuntimeError(
                f"typechecker profile run failed ({proc.returncode}):\n"
                f"{proc.stderr or proc.stdout}"
            )
        lines = proc.stdout.strip().splitlines()
        if len(lines) < 2:
            raise RuntimeError(
                f"profile output missing (expected diagnostics + stats): {proc.stdout!r}"
            )
        diagnostics = json.loads(lines[0])
        if diagnostics:
            raise RuntimeError(f"unexpected diagnostics: {diagnostics!r}")
        samples.append(json.loads(lines[-1]))
    merged = merge_profile(samples)
    merged["wall_ms"] = round(statistics.median(wall_times), 3)
    merged["repeats"] = repeats
    return merged


def print_profile(profile: dict) -> None:
    print(f"typechecker profile: wall={profile['wall_ms']:.3f} ms "
          f"repeats={profile['repeats']}")
    print("  phases_ms:")
    for key, value in sorted(profile["phases_ms"].items(),
                             key=lambda item: (-item[1], item[0])):
        print(f"    {key:<20} {value:>10.3f}")
    print("  times_ms:")
    for key, value in sorted(profile["times_ms"].items(),
                             key=lambda item: (-item[1], item[0])):
        print(f"    {key:<20} {value:>10.3f}")
    print("  counts:")
    for key, value in sorted(profile["counts"].items(),
                             key=lambda item: (-item[1], item[0])):
        print(f"    {key:<20} {value:>10.0f}")
    top_kinds = sorted(profile["node_kinds"].items(),
                       key=lambda item: (-item[1], item[0]))[:15]
    print("  top_node_kinds:")
    for key, value in top_kinds:
        print(f"    {key:<20} {value:>10.0f}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default=str(ROOT / "build-wsl-jit" / "ski"))
    parser.add_argument("--input", type=Path,
                        help="Ski source file to profile")
    parser.add_argument("--blocks", type=int, default=60,
                        help="generated corpus block count when --input is omitted")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    source = args.input
    temp = None
    if source is None:
        temp = tempfile.TemporaryDirectory(prefix="ski-typechecker-profile-")
        source = Path(temp.name) / "corpus.ski"
        source.write_text(bootstrap.make_corpus(args.blocks), encoding="utf-8")
    try:
        profile = run_profile(args.bin, source, max(1, args.repeats))
    finally:
        if temp is not None:
            temp.cleanup()
    if args.json:
        print(json.dumps(profile, indent=2, sort_keys=True))
    else:
        print_profile(profile)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
