#!/usr/bin/env python3
"""Check the opt-in seed frontend CLI paths.

Default invocations must keep using the C++ frontend.  With
``SKI_FRONTEND=seed`` or ``--frontend=seed``, ``ski lint``, ``ski image
build`` and direct script execution use the self-hosted seed frontend.
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def default_bin() -> str:
    if os.name == "nt":
        candidate = ROOT / "build-msys2-jit" / "ski.exe"
        if candidate.exists():
            return str(candidate)
    return str(ROOT / "build-wsl-jit" / "ski")


def base_env(extra: dict | None = None, include_frontend: bool = False) -> dict:
    env = dict(os.environ)
    if not include_frontend:
        env.pop("SKI_FRONTEND", None)
    env.pop("SKI_SEED_FRONTEND_CACHE", None)
    env.pop("SKI_FRONTEND_DRIVER", None)
    if extra:
        env.update(extra)
    return env


def run(cmd: list[str], env: dict | None = None, cwd: Path | None = None):
    proc = subprocess.run(
        [str(part) for part in cmd], cwd=cwd or ROOT, env=env,
        capture_output=True, text=True, timeout=180)
    return proc.returncode, proc.stdout, proc.stderr


def write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def check_lint(ski: str, temp: Path) -> int:
    ok = temp / "ok.ski"
    bad = temp / "bad.ski"
    write(ok, "let x: int = 1;\nprintln(str(x));\n")
    write(bad, 'let x: int = "bad";\n')

    rc, out, err = run([ski, "lint", "--typecheck=strict", "--format=json",
                        str(ok)], base_env())
    assert rc == 0 and json.loads(out)["diagnostics"] == [], (rc, out, err)

    rc, out, err = run([ski, "lint", "--typecheck=strict", "--format=json",
                        str(bad)], base_env())
    assert rc == 1, (rc, out, err)
    cpp_diags = json.loads(out)["diagnostics"]
    assert cpp_diags and cpp_diags[0]["code"] == "TYP0001", cpp_diags

    rc, out, err = run([ski, "lint", "--typecheck=strict", "--format=json",
                        str(ok)], base_env({"SKI_FRONTEND": "seed"}))
    assert rc == 0 and json.loads(out)["diagnostics"] == [], (rc, out, err)

    rc, out, err = run([ski, "lint", "--typecheck=strict", "--format=json",
                        str(bad)], base_env({"SKI_FRONTEND": "seed"}))
    assert rc == 1, (rc, out, err)
    seed_diags = json.loads(out)["diagnostics"]
    assert seed_diags, seed_diags
    assert seed_diags[0]["code"] == cpp_diags[0]["code"], seed_diags
    assert seed_diags[0]["line"] == cpp_diags[0]["line"], seed_diags
    assert seed_diags[0]["message"] == cpp_diags[0]["message"], seed_diags
    assert Path(seed_diags[0]["file"]).resolve() == bad.resolve(), seed_diags

    rc, out, err = run([ski, "lint", "--frontend=seed",
                        "--typecheck=strict", str(bad)], base_env())
    assert rc == 1 and "type error" in err and "expected int, got string" in err, (
        rc, out, err)

    proc = subprocess.run(
        [ski, "lint", "--frontend=seed", "--typecheck=strict",
         "--format=json", "-"], cwd=ROOT, env=base_env(),
        input='let x: int = "bad";\n', capture_output=True, text=True,
        timeout=180)
    assert proc.returncode == 1, (proc.returncode, proc.stdout, proc.stderr)
    stdin_diags = json.loads(proc.stdout)["diagnostics"]
    assert stdin_diags and stdin_diags[0]["file"] == "-", stdin_diags

    rc, out, err = run([ski, "lint", "--frontend=nope", str(ok)],
                       base_env())
    assert rc == 2 and "invalid frontend" in err, (rc, out, err)
    print("ok: seed frontend CLI lint")
    return 1


def check_package_path(ski: str, temp: Path) -> int:
    pkgroot = temp / "pkgroot"
    write(pkgroot / "mylib" / "module.ski",
          "module mylib {\n  export package util;\n}\n")
    write(pkgroot / "mylib" / "util.ski",
          "package util {\n"
          "  export func add(a: int, b: int): int { return a + b; }\n"
          "}\n")
    source = temp / "use_pkg.ski"
    write(source, "import mylib.util as u;\nprintln(str(u.add(2, 3)));\n")
    env = base_env({"SKI_FRONTEND": "seed"})
    rc, out, err = run([ski, "lint", "--typecheck=strict", "--format=json",
                        "-I", str(pkgroot), str(source)], env)
    assert rc == 0 and json.loads(out)["diagnostics"] == [], (rc, out, err)
    rc, out, err = run([ski, "-I", str(pkgroot), str(source)], env)
    assert rc == 0 and out == "5\n", (rc, out, err)
    print("ok: seed frontend CLI package path")
    return 1


def check_image_build(ski: str, temp: Path) -> int:
    source = temp / "image.ski"
    write(source, "let x: int = 4;\nprintln(str(x * 10));\n")
    image = temp / "image.skim"
    rc, out, err = run([ski, "image", "build", "--frontend=seed",
                        str(source), "-o", str(image)], base_env())
    assert rc == 0 and image.is_file(), (rc, out, err)
    rc, out, err = run([ski, str(image)], base_env())
    assert rc == 0 and out == "40\n", (rc, out, err)
    rc, out, err = run([ski, "image", "inspect", "--json", str(image)],
                       base_env())
    assert rc == 0, (rc, out, err)
    info = json.loads(out)
    assert info["hermetic"] is True, info
    assert info["entry"]["source_embedded"] is True, info
    assert info["entry"]["irs"] == 1, info

    stripped = temp / "stripped.skim"
    rc, out, err = run([ski, "image", "build", "--frontend", "seed",
                        "--compress", "--strip-source", "--allow-source",
                        str(source), "-o", str(stripped)], base_env())
    assert rc == 0 and stripped.is_file(), (rc, out, err)
    rc, out, err = run([ski, "image", "inspect", "--json", str(stripped)],
                       base_env())
    info = json.loads(out)
    assert info["hermetic"] is False, info
    assert info["compressed"] is True, info
    assert info["entry"]["source_embedded"] is False, info
    rc, out, err = run([ski, str(stripped)], base_env())
    assert rc == 0 and out == "40\n", (rc, out, err)

    env_image = temp / "env_image.skim"
    rc, out, err = run([ski, "image", "build", str(source), "-o",
                        str(env_image)],
                       base_env({"SKI_FRONTEND": "seed"}))
    assert rc == 0 and env_image.is_file(), (rc, out, err)
    rc, out, err = run([ski, str(env_image)], base_env())
    assert rc == 0 and out == "40\n", (rc, out, err)

    bad = temp / "image_bad.ski"
    write(bad, 'let x: int = "bad";\n')
    bad_image = temp / "bad.skim"
    rc, out, err = run([ski, "image", "build", "--frontend=seed",
                        str(bad), "-o", str(bad_image)], base_env())
    assert rc == 1 and not bad_image.exists(), (rc, out, err)
    assert "expected int, got string" in err, err
    print("ok: seed frontend CLI image build")
    return 1


def check_script(ski: str, temp: Path) -> int:
    source = temp / "script.ski"
    write(source, 'import std;\nprintln("ok:" + str(std.sys.args()));\n')
    default_env = base_env()
    rc, out, err = run([ski, str(source), "a", "b"], default_env)
    assert rc == 0 and out == "ok:[a, b]\n", (rc, out, err)

    seed_env = base_env({"SKI_FRONTEND": "seed"})
    rc, out, err = run([ski, str(source), "a", "b"], seed_env)
    assert rc == 0 and out == "ok:[a, b]\n", (rc, out, err)

    rc, out, err = run([ski, "--frontend=seed", str(source), "z"], default_env)
    assert rc == 0 and out == "ok:[z]\n", (rc, out, err)

    bad = temp / "script_bad.ski"
    write(bad, 'let x: int = "bad";\n')
    rc, out, err = run([ski, str(bad)], seed_env)
    assert rc == 1 and "expected int, got string" in err, (rc, out, err)

    proc = subprocess.run(
        [ski, "-"], cwd=ROOT, env=seed_env, input="println(str(7));\n",
        capture_output=True, text=True, timeout=180)
    assert proc.returncode == 0 and proc.stdout == "7\n", (
        proc.returncode, proc.stdout, proc.stderr)
    print("ok: seed frontend CLI script")
    return 1


def main() -> int:
    ski = sys.argv[1] if len(sys.argv) > 1 else default_bin()
    checked = 0
    with tempfile.TemporaryDirectory(prefix="ski-seed-cli-") as raw:
        temp = Path(raw)
        checked += check_lint(ski, temp)
        checked += check_package_path(ski, temp)
        checked += check_image_build(ski, temp)
        checked += check_script(ski, temp)
    print(f"seed frontend CLI: {checked} case(s) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
