#!/usr/bin/env python3
"""Stage1 self-hosting / stage2 fixed-point check.

Compiles the complete seed frontend package closure plus the stage1 driver into
a module-graph bytecode image (``stage2``): the ``seed_frontend`` manifest is
carried as a source module and each imported package is carried as its own
BytecodeIr module payload with ``DeclarePackage`` metadata.  The stage2 image
is then run on the same source tree to produce ``stage3``.  The two images must
be byte-for-byte identical (fixed point), and stage2 must still compile and
execute the stage1 closure test programs and diagnostics.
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
REQUIRED_SOURCES = [
    SEED_FRONTEND / "module.ski",
    SEED_FRONTEND / "lexer.ski",
    SEED_FRONTEND / "parser.ski",
    SEED_FRONTEND / "typecheck.ski",
    SEED_FRONTEND / "bytecode.ski",
    SEED_FRONTEND / "codegen.ski",
    STAGE1_SOURCE,
]
EXPECTED_MODULES = {
    "seed_frontend": "source",
    "seed_frontend.lexer": "ir",
    "seed_frontend.parser": "ir",
    "seed_frontend.typecheck": "ir",
    "seed_frontend.bytecode": "ir",
    "seed_frontend.codegen": "ir",
}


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


def check_module_graph(ski: str, image: Path) -> None:
    rc, out, err = run(
        [ski, "image", "inspect", "--json", str(image)], env=driver_env())
    if rc != 0:
        raise AssertionError(
            f"stage2 image inspect failed ({rc}): {out!r}\n{err}")
    try:
        info = json.loads(out)
    except json.JSONDecodeError as exc:
        raise AssertionError(
            f"stage2 image inspect invalid JSON: {out!r}\n{err}") from exc
    modules = {entry["path"]: entry["kind"]
               for entry in info.get("modules", [])}
    for path, kind in EXPECTED_MODULES.items():
        if modules.get(path) != kind:
            raise AssertionError(
                f"stage2 module graph mismatch for {path}: expected {kind}, "
                f"got {modules.get(path)!r} (modules={sorted(modules)})")
    if len(modules) != len(EXPECTED_MODULES):
        raise AssertionError(
            f"stage2 module graph has unexpected modules: {sorted(modules)}")
    rc, out, err = run(
        [ski, "image", "verify", str(image)], env=driver_env())
    if rc != 0:
        raise AssertionError(
            f"stage2 image verify failed ({rc}): {out!r}\n{err}")
    print(f"ok: stage2 module graph ({len(modules)} modules)")


def check_fixed_point(ski: str, temp: Path) -> tuple[Path, bytes]:
    stage2 = temp / "stage2.skim"
    rc, out, err = run(
        [ski, str(STAGE1_SOURCE), str(STAGE1_SOURCE), str(stage2)],
        env=driver_env())
    if rc != 0 or out.strip() != "[]":
        raise AssertionError(
            f"stage1 self compile failed ({rc}): out={out!r}\n{err}")
    if not stage2.is_file():
        raise AssertionError("stage1 did not emit stage2 image")
    stage2_bytes = stage2.read_bytes()
    check_module_graph(ski, stage2)

    stage3 = temp / "stage3.skim"
    rc, out, err = run(
        [ski, str(stage2), str(STAGE1_SOURCE), str(stage3)],
        env=driver_env())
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


def check_stage2_runtime_error(ski: str, stage2: Path, name: str,
                               source: str, expected_message: str,
                               temp: Path) -> None:
    src = temp / f"rerr_{name}.ski"
    image = temp / f"rerr_{name}.skim"
    src.write_text(source, encoding="utf-8")
    rc, out, err = run(
        [ski, str(stage2), str(src), str(image)], env=driver_env())
    if rc != 0 or out.strip() != "[]":
        raise AssertionError(
            f"stage2 runtime-error compile {name} failed ({rc}): "
            f"out={out!r}\n{err}")
    rc, out, err = run([ski, str(image)], env=driver_env())
    if rc == 0:
        raise AssertionError(
            f"stage2 runtime-error case {name} unexpectedly succeeded")
    if expected_message not in err:
        raise AssertionError(
            f"stage2 runtime-error case {name} missing "
            f"{expected_message!r}: err={err!r}")
    print(f"ok: stage2 runtime error {name}")


def check_stage2_include_case(ski: str, stage2: Path, case: dict,
                              temp: Path) -> None:
    name = case["name"]
    work = temp / f"inc_{name}"
    work.mkdir(parents=True, exist_ok=True)
    stage1.write_include_files(work, case["files"])
    src = work / case["entry"]
    image = work / "out.skim"
    rc, out, err = run(
        [ski, str(stage2), str(src), str(image)], env=driver_env())
    if rc != 0 or out.strip() != "[]":
        raise AssertionError(
            f"stage2 include compile {name} failed ({rc}): "
            f"out={out!r}\n{err}")
    if not image.is_file():
        raise AssertionError(f"stage2 include {name}: no image produced")
    rc, out, err = run([ski, str(image)], env=driver_env())
    if rc != 0 or out != case["expected"]:
        raise AssertionError(
            f"stage2 include {name} mismatch ({rc}): "
            f"expected={case['expected']!r} actual={out!r}\n{err}")
    print(f"ok: stage2 include {name}")


def check_stage2_include_error(ski: str, stage2: Path, case: dict,
                               temp: Path) -> None:
    name = case["name"]
    work = temp / f"incerr_{name}"
    work.mkdir(parents=True, exist_ok=True)
    stage1.write_include_files(work, case["files"])
    src = work / case["entry"]
    image = work / "out.skim"
    rc, out, err = run(
        [ski, str(stage2), str(src), str(image)], env=driver_env())
    if rc == 0:
        raise AssertionError(f"stage2 include error {name} unexpectedly passed")
    if image.exists():
        raise AssertionError(
            f"stage2 include error {name} wrote an image")
    line = out.strip().splitlines()[-1] if out.strip() else ""
    try:
        diags = json.loads(line)
    except json.JSONDecodeError as exc:
        raise AssertionError(
            f"stage2 include error {name} invalid JSON: "
            f"{out!r}\n{err}") from exc
    matched = any(
        diag.get("code") == case["code"] and
        case.get("message", "") in diag.get("message", "")
        for diag in diags)
    if not matched:
        raise AssertionError(
            f"stage2 include error {name}: expected {case['code']} "
            f"containing {case.get('message')!r}, got {diags}")
    print(f"ok: stage2 include error {name}")


def check_stage2_ffi_case(ski: str, stage2: Path, case: dict, shim: str,
                          temp: Path) -> None:
    name = case["name"]
    work = temp / f"ffi_{name}"
    work.mkdir(parents=True, exist_ok=True)
    stage1.write_include_files(work, case["files"], shim)
    src = work / case["entry"]
    image = work / "out.skim"
    env = driver_env()
    if case.get("allow_native"):
        env["SKI_ALLOW_NATIVE"] = "1"
    rc, out, err = run(
        [ski, str(stage2), str(src), str(image)], env=env)
    if rc != 0 or out.strip() != "[]":
        raise AssertionError(
            f"stage2 ffi compile {name} failed ({rc}): "
            f"out={out!r}\n{err}")
    if not image.is_file():
        raise AssertionError(f"stage2 ffi {name}: no image produced")
    rc, out, err = run([ski, str(image)], env=env)
    if rc != 0 or out != case["expected"]:
        raise AssertionError(
            f"stage2 ffi {name} mismatch ({rc}): "
            f"expected={case['expected']!r} actual={out!r}\n{err}")
    print(f"ok: stage2 ffi {name}")


def check_stage2_ffi_error(ski: str, stage2: Path, case: dict, shim: str,
                           temp: Path) -> None:
    name = case["name"]
    work = temp / f"ffierr_{name}"
    work.mkdir(parents=True, exist_ok=True)
    src = work / f"{name}.ski"
    image = work / "out.skim"
    src.write_text(stage1._render_source(case["source"], work, shim),
                   encoding="utf-8")
    rc, out, err = run(
        [ski, str(stage2), str(src), str(image)], env=driver_env())
    if rc == 0:
        raise AssertionError(f"stage2 ffi error {name} unexpectedly passed")
    if image.exists():
        raise AssertionError(f"stage2 ffi error {name} wrote an image")
    line = out.strip().splitlines()[-1] if out.strip() else ""
    try:
        diags = json.loads(line)
    except json.JSONDecodeError as exc:
        raise AssertionError(
            f"stage2 ffi error {name} invalid JSON: {out!r}\n{err}") from exc
    matched = any(
        diag.get("code") == case["code"] and
        case.get("message", "") in diag.get("message", "")
        for diag in diags)
    if not matched:
        raise AssertionError(
            f"stage2 ffi error {name}: expected {case['code']} "
            f"containing {case.get('message')!r}, got {diags}")
    print(f"ok: stage2 ffi error {name}")


def check_stage2_ffi_runtime_error(ski: str, stage2: Path, case: dict,
                                   shim: str, temp: Path) -> None:
    name = case["name"]
    work = temp / f"ffirerr_{name}"
    work.mkdir(parents=True, exist_ok=True)
    src = work / f"{name}.ski"
    image = work / "out.skim"
    src.write_text(stage1._render_source(case["source"], work, shim),
                   encoding="utf-8")
    rc, out, err = run(
        [ski, str(stage2), str(src), str(image)], env=driver_env())
    if rc != 0 or out.strip() != "[]":
        raise AssertionError(
            f"stage2 ffi runtime-error compile {name} failed ({rc}): "
            f"out={out!r}\n{err}")
    if not image.is_file():
        raise AssertionError(
            f"stage2 ffi runtime-error {name}: no image produced")
    rc, out, err = run([ski, str(image)], env=driver_env())
    if rc == 0:
        raise AssertionError(
            f"stage2 ffi runtime-error {name} unexpectedly succeeded")
    if case["message"] not in err:
        raise AssertionError(
            f"stage2 ffi runtime-error {name} missing "
            f"{case['message']!r}: err={err!r}")
    print(f"ok: stage2 ffi runtime error {name}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", default=default_bin())
    parser.add_argument("--shim", default=None)
    args = parser.parse_args()
    for path in REQUIRED_SOURCES:
        if not path.is_file():
            raise AssertionError(f"missing self-host source: {path}")
    with tempfile.TemporaryDirectory(prefix="ski-stage1-selfhost-") as raw:
        temp = Path(raw)
        stage2, _ = check_fixed_point(args.bin, temp)
        for name, source, expected in stage1.CASES:
            check_stage2_case(args.bin, stage2, name, source, expected, temp)
        for case in stage1.ERROR_CASES:
            check_stage2_error(args.bin, stage2, case[0], case[1], case[2],
                               temp)
        for name, source, message in stage1.RUNTIME_ERROR_CASES:
            check_stage2_runtime_error(
                args.bin, stage2, name, source, message, temp)
        for case in stage1.INCLUDE_CASES:
            check_stage2_include_case(args.bin, stage2, case, temp)
        for case in stage1.INCLUDE_ERROR_CASES:
            check_stage2_include_error(args.bin, stage2, case, temp)
        shim = args.shim or stage1.default_ffi_shim(args.bin)
        if shim is None:
            print("skip: stage2 ffi cases "
                  "(no libski_ffi_shim next to --bin)")
        else:
            for case in stage1.FFI_CASES:
                check_stage2_ffi_case(args.bin, stage2, case, shim, temp)
            for case in stage1.FFI_ERROR_CASES:
                check_stage2_ffi_error(args.bin, stage2, case, shim, temp)
            for case in stage1.FFI_RUNTIME_ERROR_CASES:
                check_stage2_ffi_runtime_error(
                    args.bin, stage2, case, shim, temp)
    ffi_suffix = ""
    if shim is not None:
        ffi_suffix = (f" + {len(stage1.FFI_CASES)} ffi + "
                      f"{len(stage1.FFI_ERROR_CASES)} ffi-error + "
                      f"{len(stage1.FFI_RUNTIME_ERROR_CASES)} "
                      f"ffi-runtime-error")
    print(f"stage1 self-host: fixed point + {len(stage1.CASES)} programs + "
          f"{len(stage1.ERROR_CASES)} error + "
          f"{len(stage1.RUNTIME_ERROR_CASES)} runtime-error + "
          f"{len(stage1.INCLUDE_CASES)} include + "
          f"{len(stage1.INCLUDE_ERROR_CASES)} include-error"
          f"{ffi_suffix} cases passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
