#!/usr/bin/env python3
"""Unified performance benchmark entry point.

Runs selected benchmark suites with a consistent CLI/output and optional
baseline comparison. Designed to wrap existing tools without replacing them.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

SUITES = {
    "backend-default": {
        "kind": "backends",
        "args": ["--suite", "default", "--backends", "vm,jit,aot"],
        "baseline": "benchmarks/bench_compiler_baseline.json",
        "description": "Core scalar/compiler-state VM/JIT/AOT throughput",
    },
    "backend-micro": {
        "kind": "backends",
        "args": ["--suite", "micro", "--backends", "vm,jit,aot"],
        "baseline": "benchmarks/bench_micro_baseline.json",
        "description": "Micro runtime/container/global/closure/builtin throughput",
    },
    "backend-compiler": {
        "kind": "backends",
        "args": ["--suite", "compiler", "--backends", "vm,jit,aot"],
        "baseline": None,
        "description": "Frontend/runtime mixed compiler-path throughput",
    },
    "jit-gate": {
        "kind": "tool",
        "cmd": ["tools/bench_jit.py"],
        "description": "JIT vs VM neutral/regression gate",
    },
    "vm-gate": {
        "kind": "tool",
        "cmd": ["tools/bench_vm.py"],
        "description": "VM vs AST regression gate",
    },
    "frontend-seed": {
        "kind": "frontend-seed",
        "description": "Pure-Ski seed lexer throughput baseline",
    },
    "frontend-bootstrap": {
        "kind": "tool",
        "cmd": ["tools/bench_bootstrap_frontend.py"],
        "description": "P4 pure-Ski seed lexer/parser/typechecker VM/JIT/AOT vs C++ frontend baseline",
    },
    "frontend-stage0": {
        "kind": "tool",
        "cmd": ["tools/bench_stage0_frontend.py"],
        "description": "P4 minimal stage0 native-runtime frontend closure baseline",
    },
    "frontend-stage1": {
        "kind": "tool",
        "cmd": ["tools/bench_stage1_frontend.py"],
        "description": "Minimal stage1 seed-frontend codegen/image closure baseline",
    },
    "frontend-stage1-selfhost": {
        "kind": "tool",
        "cmd": ["tools/bench_stage1_selfhost.py"],
        "description": "Stage1 self-hosting module-graph fixed-point baseline",
    },
}

DEFAULT_SUITES = ["backend-default", "backend-micro", "jit-gate", "frontend-seed"]


def run(cmd: list[str], timeout: int = 600) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True, timeout=timeout)


def run_backends(name: str, spec: dict, ski: str, repeats: int, check: bool,
                 max_regression: float) -> dict:
    cmd = [sys.executable, str(ROOT / "tools/bench_backends.py"), "--bin", ski,
           "--repeats", str(repeats), "--json"] + spec["args"]
    baseline = spec.get("baseline")
    if check and baseline and (ROOT / baseline).exists():
        cmd += ["--baseline", str(ROOT / baseline), "--max-regression", str(max_regression)]
    t0 = time.perf_counter()
    p = run(cmd)
    dt = time.perf_counter() - t0
    row = {
        "suite": name,
        "description": spec["description"],
        "ok": p.returncode == 0,
        "seconds": round(dt, 3),
        "command": cmd,
    }
    if p.returncode == 0:
        try:
            row["results"] = json.loads(p.stdout)
        except Exception:
            row["stdout"] = p.stdout.strip()[-4000:]
    else:
        row["stdout"] = p.stdout.strip()[-4000:]
        row["stderr"] = p.stderr.strip()[-4000:]
    return row


def run_tool(name: str, spec: dict, ski: str) -> dict:
    cmd = [sys.executable, str(ROOT / spec["cmd"][0]), "--bin", ski, "--check"]
    t0 = time.perf_counter()
    p = run(cmd)
    dt = time.perf_counter() - t0
    return {
        "suite": name,
        "description": spec["description"],
        "ok": p.returncode == 0,
        "seconds": round(dt, 3),
        "command": cmd,
        "stdout": p.stdout.strip()[-4000:],
        "stderr": p.stderr.strip()[-4000:],
    }


def run_frontend_seed(name: str, spec: dict, ski: str) -> dict:
    cmd = [sys.executable, str(ROOT / "tools/bench_frontend_seed.py"), ski, "5"]
    t0 = time.perf_counter()
    p = run(cmd, timeout=300)
    dt = time.perf_counter() - t0
    return {
        "suite": name,
        "description": spec["description"],
        "ok": p.returncode == 0,
        "seconds": round(dt, 3),
        "command": cmd,
        "stdout": p.stdout.strip()[-4000:],
        "stderr": p.stderr.strip()[-4000:],
    }


def print_summary(rows: list[dict]) -> None:
    print(f"{'suite':<20} {'ok':<6} {'time':>8}  description")
    for r in rows:
        print(f"{r['suite']:<20} {str(r['ok']):<6} {r['seconds']:>7.2f}s  {r['description']}")
        if r.get("results"):
            for item in r["results"]:
                name = item.get("benchmark", "?")
                parts = []
                for k in ("vm_ms", "jit_ms", "aot_ms", "jit_vm_ratio", "vm_ms_median", "jit_ms_median"):
                    if k in item and isinstance(item[k], (int, float)):
                        parts.append(f"{k}={item[k]:.3f}")
                if parts:
                    print(f"  - {name}: {', '.join(parts[:4])}")
        elif r.get("stdout"):
            for line in r["stdout"].splitlines()[-3:]:
                if line.strip():
                    print(f"  > {line.strip()}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", default=str(ROOT / "build-wsl-jit" / "ski"))
    ap.add_argument("--suite", action="append", choices=sorted(SUITES.keys()))
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--check", action="store_true", help="compare against committed baselines where available")
    ap.add_argument("--max-regression", type=float, default=0.25)
    ap.add_argument("--repeats", type=int, default=1)
    ap.add_argument("--json-out")
    args = ap.parse_args()

    names = list(SUITES.keys()) if args.all else (args.suite or DEFAULT_SUITES)
    ski = args.bin
    rows = []
    for name in names:
        spec = SUITES[name]
        if spec["kind"] == "backends":
            rows.append(run_backends(name, spec, ski, args.repeats, args.check, args.max_regression))
        elif spec["kind"] == "tool":
            rows.append(run_tool(name, spec, ski))
        elif spec["kind"] == "frontend-seed":
            rows.append(run_frontend_seed(name, spec, ski))
        else:
            rows.append({"suite": name, "ok": False, "seconds": 0, "description": spec.get("description", ""), "stderr": "unknown suite kind"})
        print_summary([rows[-1]])
        print()

    ok = all(r.get("ok") for r in rows)
    payload = {"ok": ok, "suites": rows, "bin": ski, "repeats": args.repeats, "check": args.check}
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {args.json_out}")
    print(f"overall: {'PASS' if ok else 'FAIL'} ({sum(1 for r in rows if r.get('ok'))}/{len(rows)} suites)")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())