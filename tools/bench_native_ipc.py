#!/usr/bin/env python3
"""Measure Native-AOT IPC entry size and worker call latency.

Builds a small native image that emits an SKNP EntryDescriptor, then talks
directly to a `--ipc-native-worker` child to record:

  * entry_bytes / image_bytes / aot_build_ms
  * worker_start_ms / first_call_ms
  * repeat_p50_ms / repeat_p95_ms
  * worker_rss_mb

The entry frame is checked to be a native SKNP descriptor without Proto or
bytecode payloads.  Results can be stored and compared as a machine-local
relative baseline with --write-baseline / --baseline / --max-regression.
"""

import argparse
import importlib.util
import json
import os
import platform
import shutil
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BASELINE_SCHEMA = 1
WORKER_PROGRAM = """import std;
struct BenchPoint {
  x: int;
  y: int = 2;
  func sum(self): int { return self.x + self.y; }
}
func make_worker(k: int) {
  func worker(ctx) {
    let p = BenchPoint { x: k };
    return p.sum();
  }
  return worker;
}
let w = make_worker(4);
let blob = std.entry.encode(w);
std.fs.write_bytes("entry.bin", blob);
std.console.write_line("ENTRY=" + str(blob.length()));
"""


def load_ipc_helpers():
    path = ROOT / "tests" / "native_ipc.py"
    spec = importlib.util.spec_from_file_location("native_ipc_helpers", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def platform_tag():
    system = platform.system().lower()
    machine = platform.machine().lower()
    if machine in ("amd64", "x64"):
        machine = "x86_64"
    elif machine in ("arm64", "aarch64"):
        machine = "arm64"
    return f"{system}-{machine}"


def read_rss(pid):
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


def run_process(cmd, cwd, env=None, timeout=180):
    proc = subprocess.run(
        [str(part) for part in cmd], cwd=cwd, env=env,
        text=True, encoding="utf-8", errors="replace",
        capture_output=True, timeout=timeout)
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        raise RuntimeError(
            f"{cmd[0]} failed ({proc.returncode}): {detail}")
    return proc


def build_entry_blob(binary, temp):
    source = temp / "bench_worker.ski"
    source.write_text(WORKER_PROGRAM, encoding="utf-8")
    out = temp / "bench_app"
    env = dict(os.environ)
    env.setdefault("SKI_VM", "1")
    started = time.perf_counter()
    run_process(
        [binary, "image", "build", "--level=native", source, "-o", out],
        cwd=temp, env=env)
    build_ms = (time.perf_counter() - started) * 1000.0
    images = sorted(temp.glob("bench_app*.skim"))
    if not images:
        raise RuntimeError("native image was not produced")
    image = images[0]
    run_process(
        [binary, "image", "run", image],
        cwd=temp, env=env)
    entry_path = temp / "entry.bin"
    if not entry_path.exists():
        raise RuntimeError("native image did not emit entry.bin")
    blob = entry_path.read_bytes()
    if not blob.startswith(b"SKNP") or len(blob) < 32 or blob[8] != 12:
        raise RuntimeError("entry blob is not a SKNP EntryDescriptor")
    if b"STTH" in blob or b"SKPR" in blob:
        raise RuntimeError("entry descriptor contains bytecode/Proto payload")
    return blob, image.stat().st_size, build_ms


def percentile(values, fraction):
    if not values:
        return 0.0
    ordered = sorted(values)
    index = min(len(ordered) - 1,
                max(0, int(round((len(ordered) - 1) * fraction))))
    return ordered[index]


def measure_worker(binary, temp, helpers, blob, iterations, sample_index):
    providers, provider_index, code_id, upvalue_names, captures, types = \
        helpers._parse_entry_descriptor(blob)
    meta_len = struct.unpack_from("<I", blob, 16)[0]
    meta = blob[32:32 + meta_len]
    type_blobs = [meta[desc["start"]:desc["end"]] for desc in types]
    hello = helpers._frame(1, 0, helpers._hello_meta(providers))
    invoke_meta = helpers._invoke_meta(
        provider_index, code_id, upvalue_names, captures,
        type_blobs=type_blobs)
    env = dict(os.environ)
    env.setdefault("SKI_VM", "1")
    started = time.perf_counter()
    proc = subprocess.Popen(
        [str(binary), "--ipc-native-worker"], cwd=temp, env=env,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE)
    request_id = sample_index * 100000 + 1
    peak_rss = 0
    try:
        proc.stdin.write(hello)
        proc.stdin.flush()
        frame_type, response_id, _, _ = helpers._read_frame(proc.stdout)
        if frame_type != 2 or response_id != 0:
            raise RuntimeError(
                f"worker HELLO_ACK mismatch: {frame_type}/{response_id}")
        worker_start_ms = (time.perf_counter() - started) * 1000.0
        proc.stdin.write(helpers._frame(3, request_id, invoke_meta))
        proc.stdin.flush()
        frame_type, response_id, _, _ = helpers._read_frame(proc.stdout)
        if frame_type != 4 or response_id != request_id:
            raise RuntimeError(
                f"worker first INVOKE mismatch: {frame_type}/{response_id}")
        first_call_ms = (time.perf_counter() - started) * 1000.0

        for _ in range(3):
            request_id += 1
            proc.stdin.write(helpers._frame(3, request_id, invoke_meta))
            proc.stdin.flush()
            frame_type, response_id, _, _ = helpers._read_frame(proc.stdout)
            if frame_type != 4 or response_id != request_id:
                raise RuntimeError(
                    f"worker warmup INVOKE mismatch: "
                    f"{frame_type}/{response_id}")

        times = []
        for _ in range(iterations):
            request_id += 1
            call_started = time.perf_counter()
            proc.stdin.write(helpers._frame(3, request_id, invoke_meta))
            proc.stdin.flush()
            frame_type, response_id, _, _ = helpers._read_frame(proc.stdout)
            elapsed_ms = (time.perf_counter() - call_started) * 1000.0
            if frame_type != 4 or response_id != request_id:
                raise RuntimeError(
                    f"worker INVOKE mismatch: {frame_type}/{response_id}")
            times.append(elapsed_ms)
            rss = read_rss(proc.pid)
            if rss and rss > peak_rss:
                peak_rss = rss

        request_id += 1
        proc.stdin.write(helpers._frame(8, request_id, b""))
        proc.stdin.flush()
        frame_type, response_id, _, _ = helpers._read_frame(proc.stdout)
        if frame_type != 9 or response_id != request_id:
            raise RuntimeError(
                f"worker SHUTDOWN mismatch: {frame_type}/{response_id}")
        proc.stdin.close()
        rc = proc.wait(timeout=30)
        if rc != 0:
            raise RuntimeError(
                f"worker exited with {rc}: {proc.stderr.read()!r}")
        return {
            "worker_start_ms": worker_start_ms,
            "first_call_ms": first_call_ms,
            "repeat_p50_ms": percentile(times, 0.50),
            "repeat_p95_ms": percentile(times, 0.95),
            "worker_rss_mb": (peak_rss / (1024.0 * 1024.0)
                              if peak_rss else None),
        }
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def baseline_payload(metrics):
    return {
        "schema": BASELINE_SCHEMA,
        "platform": platform_tag(),
        "result": metrics.get("result", "ok"),
        "metrics": {
            key: value for key, value in metrics.items()
            if key != "result" and value is not None
        },
    }


def write_baseline(path, metrics):
    payload = baseline_payload(metrics)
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
    if not isinstance(data.get("metrics"), dict):
        raise RuntimeError(f"baseline {path} has no metrics table")
    return data


def compare_baseline(metrics, baseline, max_regression):
    failures = []
    checked = 0
    if (isinstance(baseline.get("result"), str) and
            metrics.get("result") != baseline["result"]):
        failures.append(
            f"result changed from {baseline['result']!r} "
            f"to {metrics.get('result')!r}")
    for key, ref_value in baseline.get("metrics", {}).items():
        if not isinstance(ref_value, (int, float)):
            continue
        if not isinstance(metrics.get(key), (int, float)):
            continue
        checked += 1
        value = float(metrics[key])
        limit = float(ref_value) * (1.0 + max_regression)
        if value > limit:
            failures.append(
                f"{key}: {value:.3f} exceeds {limit:.3f} "
                f"(baseline {ref_value:.3f}, "
                f"max regression {max_regression:.0%})")
    return failures, checked


def collect_metrics(binary, samples, iterations):
    binary = Path(binary).resolve()
    if not binary.exists():
        raise RuntimeError(f"missing binary: {binary}")
    helpers = load_ipc_helpers()
    with tempfile.TemporaryDirectory(prefix="ski-native-ipc-bench-") as raw:
        temp = Path(raw)
        blob, image_bytes, build_ms = build_entry_blob(binary, temp)
        sample_rows = []
        for sample in range(samples):
            sample_rows.append(
                measure_worker(binary, temp, helpers, blob, iterations,
                               sample + 1))
        metrics = {
            "result": "ok",
            "entry_bytes": len(blob),
            "image_bytes": image_bytes,
            "aot_build_ms": build_ms,
            "worker_start_ms": statistics.median(
                row["worker_start_ms"] for row in sample_rows),
            "first_call_ms": statistics.median(
                row["first_call_ms"] for row in sample_rows),
            "repeat_p50_ms": statistics.median(
                row["repeat_p50_ms"] for row in sample_rows),
            "repeat_p95_ms": statistics.median(
                row["repeat_p95_ms"] for row in sample_rows),
        }
        rss_values = [row["worker_rss_mb"] for row in sample_rows
                      if row["worker_rss_mb"] is not None]
        if rss_values:
            metrics["worker_rss_mb"] = max(rss_values)
        return metrics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default="./build/ski")
    parser.add_argument("--samples", type=int, default=3)
    parser.add_argument("--iterations", type=int, default=30)
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--baseline",
                        help="compare captured metrics against this JSON")
    parser.add_argument("--write-baseline",
                        help="write captured metrics to this JSON path")
    parser.add_argument("--max-regression", type=float, default=0.25)
    args = parser.parse_args()

    if args.samples < 1 or args.iterations < 1:
        print("--samples and --iterations must be positive", file=sys.stderr)
        return 2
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
    try:
        metrics = collect_metrics(args.bin, args.samples, args.iterations)
    except Exception as exc:
        print(f"native ipc benchmark failed: {exc}", file=sys.stderr)
        return 1

    failures = []
    checked = 0
    if baseline is not None:
        failures, checked = compare_baseline(
            metrics, baseline, args.max_regression)
    if args.write_baseline and not failures:
        try:
            write_baseline(args.write_baseline, metrics)
        except OSError as exc:
            failures.append(
                f"cannot write baseline {args.write_baseline}: {exc}")

    if args.json:
        print(json.dumps(metrics, indent=2))
    else:
        for key in ("entry_bytes", "image_bytes", "aot_build_ms",
                    "worker_start_ms", "first_call_ms",
                    "repeat_p50_ms", "repeat_p95_ms", "worker_rss_mb"):
            if key in metrics:
                print(f"{key:<18} {metrics[key]:.3f}"
                      if isinstance(metrics[key], float)
                      else f"{key:<18} {metrics[key]}")

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    if baseline is not None:
        print(f"native ipc baseline gate passed ({checked} metrics)")
    if args.write_baseline:
        print(f"wrote native ipc baseline: {args.write_baseline}")
    if args.check:
        print("native ipc benchmark check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
