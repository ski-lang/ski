#!/usr/bin/env python3
"""Stage1 self-hosting / stage2 fixed-point check.

Compiles the complete seed frontend package closure plus the stage1 driver into
a monolithic bytecode image (``stage2``), then runs that stage2 compiler on the
same source bundle to produce ``stage3``.  The two images must be byte-for-byte
identical (fixed point), and stage2 must still compile and execute the stage1
closure test programs and diagnostics.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import check_stage1_frontend as stage1  # noqa: E402

STAGE1_SOURCE = ROOT / "tools" / "ski_frontend_stage1.ski"
SEED_FRONTEND = ROOT / "tools" / "seed_frontend"
BUNDLE_SOURCES = [
    SEED_FRONTEND / "lexer.ski",
    SEED_FRONTEND / "parser.ski",
    SEED_FRONTEND / "typecheck.ski",
    SEED_FRONTEND / "bytecode.ski",
    SEED_FRONTEND / "codegen.ski",
    SEED_FRONTEND / "module.ski",
    STAGE1_SOURCE,
]


def default_bin() -> str:
    if os.name == "nt":
        candidate = ROOT / "build-msys2-jit" / "ski.exe"
        if candidate.exists():
            return str(candidate)
    return str(ROOT / "build-wsl-jit" / "ski")


def run(cmd: list[str], env=None):
    proc = subprocess.run(
        [str(part) for part in cmd], cwd=ROOT, env=env,
        capture_output=True, text=True, timeout=180)
    return proc.returncode, proc.stdout, proc.stderr


def driver_env() -> dict:
    env = dict(os.environ)
    env.pop("SKI_JIT", None)
    env.pop("SKI_VM", None)
    return env


def compile_bundle(ski: str, compiler_image: str | None, output: Path):
    if compiler_image is None:
        cmd = [ski, str(STAGE1_SOURCE), "--bundle", str(output),
               *[str(path) for path in BUNDLE_SOURCES]]
    else:
        cmd = [ski, compiler_image, "--bundle", str(output),
               *[str(path) for path in BUNDLE_SOURCES]]
    return run(cmd, env=driver_env())


def check_fixed_point(ski: str, temp: Path) -> tuple[Path, bytes]:
    stage2 = temp / "stage2.skim"
    rc, out, err = compile_bundle(ski, None, stage2)
    if rc != 0 or out.strip() != "[]":
        raise AssertionError(
            f"stage1 bundle compile failed ({rc}): out={out!r}\n{err}")
    if not stage2.is_file():
        raise AssertionError("stage1 did not emit stage2 image")
    stage2_bytes = stage2.read_bytes()

    stage3 = temp / "stage3.skim"
    rc, out, err = compile_bundle(ski, str(stage2), stage3)
    if rc != 0 or out.strip() != "[]":
        raise AssertionError(
            f"stage2 self compile failed ({rc}): out={out!r}\n{err}")
    if not stage3.is_file():
        raise AssertionError("stage2 did not emit stage3 image")
    stage3_bytes = stage3.read_bytes()
    if stage2_bytes != stage3_bytes:
        raise AssertionError(
            "stage2/stage3 fixed point mismatch: "
            f"stage2={hashlib.sha256(stage2_bytes).hexdigest()} "
            f"stage3={hashlib.sha256(stage3_bytes).hexdigest()}")
    print(f"ok: stage1 self-host fixed point "
          f"({len(stage2_bytes)} bytes, "
          f"sha256={hashlib.sha256(stage2_bytes).hexdigest()})")
    return stage2, stage2_bytes


def check_stage2_case(ski: str, stage2: Path, name: str, source: str,
                      expected: str, temp: Path) -> None:
    src = temp / f"case_{name}.ski"
    image = temp / f"case_{name}.skim"
    src.write_text(source, encoding="utf-8")
    rc, out, err = run(
        [ski, str(stage2), str(src), str(image)], env=driver_env())
    if rc != 0 or out.strip() != "[]":
        raise AssertionError(
            f"stage2 compile {name} failed ({rc}): out={out!r}\n{err}")
    rc, out, err = run([ski, str(image)], env=driver_env())
    if rc != 0 or out != expected:
        raise AssertionError(
            f"stage2 image {name} mismatch ({rc}): "
            f"expected={expected!r} actual={out!r}\n{err}")
    print(f"ok: stage2 {name}")


def check_stage2_error(ski: str, stage2: Path, name: str, source: str,
                       expected_code: str, temp: Path) -> None:
    src = temp / f"err_{name}.ski"
    image = temp / f"err_{name}.skim"
    src.write_text(source, encoding="utf-8")
    rc, out, err = run(
        [ski, str(stage2), str(src), str(image)], env=driver_env())
    if rc == 0:
        raise AssertionError(f"stage2 error case {name} unexpectedly passed")
    if image.exists():
        raise AssertionError(f"stage2 error case {name} wrote an image")
    line = out.strip().splitlines()[-1] if out.strip() else ""
    try:
        diags = json.loads(line)
    except json.JSONDecodeError as exc:
        raise AssertionError(
            f"stage2 error case {name} invalid JSON: {out!r}\n{err}") from exc
    codes = [d.get("code") for d in diags]
    if expected_code not in codes:
        raise AssertionError(
            f"stage2 error case {name}: expected {expected_code}, got {codes}")
    print(f"ok: stage2 error {name}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default=default_bin())
    args = parser.parse_args()
    for path in BUNDLE_SOURCES:
        if not path.is_file():
            raise AssertionError(f"missing self-host source: {path}")
    with tempfile.TemporaryDirectory(prefix="ski-stage1-selfhost-") as raw:
        temp = Path(raw)
        stage2, _ = check_fixed_point(args.bin, temp)
        for name, source, expected in stage1.CASES:
            check_stage2_case(args.bin, stage2, name, source, expected, temp)
        for name, source, code in stage1.ERROR_CASES:
            check_stage2_error(args.bin, stage2, name, source, code, temp)
    print(f"stage1 self-host: fixed point + {len(stage1.CASES)} programs + "
          f"{len(stage1.ERROR_CASES)} error cases passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
