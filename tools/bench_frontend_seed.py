#!/usr/bin/env python3
"""P1: quick throughput baseline for the pure-Ski seed lexer."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    ski = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "build-wsl-jit" / "ski")
    iters = int(sys.argv[2]) if len(sys.argv) > 2 else 5
    lines = 200
    body = "let value_{i} = {i};\n"
    src = "".join(body.format(i=i) for i in range(lines))
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "bench.ski"
        p.write_text(src, encoding="utf-8")
        # warmup
        subprocess.run([ski, str(ROOT / "tools" / "ski_frontend_seed_lex.ski"), str(p)],
                       cwd=ROOT, capture_output=True, text=True, check=True)
        best = None
        for _ in range(iters):
            t0 = time.perf_counter()
            r = subprocess.run([ski, str(ROOT / "tools" / "ski_frontend_seed_lex.ski"), str(p)],
                               cwd=ROOT, capture_output=True, text=True)
            dt = time.perf_counter() - t0
            if r.returncode != 0:
                print(r.stderr or r.stdout)
                return 1
            best = dt if best is None else min(best, dt)
    print(f"seed lexer baseline: lines={lines} best={best*1000:.1f}ms iters={iters}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())