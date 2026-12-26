#!/usr/bin/env python3
"""GC-stress and sanitizer regression for scalar fast paths.

Runs scalar direct calls, tail recursion and byte/char/float boundaries under
SKI_GC_STRESS / SKI_GC_VERIFY_ROOTS across VM, JIT and native-AOT, with the
scalar fast paths both enabled and disabled.  Error diagnostics are compared
with the VM baseline so sanitizer runs catch cleanup / ownership bugs too.
"""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TIMEOUT = float(os.environ.get("SKI_TEST_TIMEOUT", "120"))

PROGRAMS = [
    (
        "scalar-direct-loop-no-alloca-growth",
        "import std;\n"
        "func id(x: int): int { return x; }\n"
        "func run(n: int): int {\n"
        "  let i: int = 0;\n"
        "  let total: int = 0;\n"
        "  while (i < n) { total = id(total + 1); i += 1; }\n"
        "  return total;\n"
        "}\n"
        "std.console.write_line(str(run(300000)));\n",
        "300000\n",
    ),
    (
        "scalar-direct-gc",
        "import std;\n"
        "func finish(n: int, acc: int): int { return acc + n; }\n"
        "func countdown(n: int, acc: int): int {\n"
        "  if (n <= 0) { return finish(0, acc); }\n"
        "  return countdown(n - 1, acc + 1);\n"
        "}\n"
        "func add(a: int, b: int): int { return a + b; }\n"
        "func mul(a: int, b: int): int { return a * b; }\n"
        "func calc(n: int): int { return add(n, mul(n, 2)) + 1; }\n"
        "func fib(n: int): int {\n"
        "  if (n < 2) { return n; }\n"
        "  return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "let total: int = 0;\n"
        "let i: int = 0;\n"
        "while (i < 12) {\n"
        "  let xs = [i, i + 1];\n"
        "  total = total + calc(i) + fib(8) + xs[0];\n"
        "  i += 1;\n"
        "}\n"
        "let tail = countdown(300, 0);\n"
        "std.console.write_line(str(total));\n"
        "std.console.write_line(str(tail));\n",
        "528\n300\n",
    ),
    (
        "scalar-byte-char-float",
        "import std;\n"
        "func step_byte(b: byte, one: byte): byte { return b + one; }\n"
        "func scan(n: int, one: byte, split: byte): int {\n"
        "  let state: int = 0;\n"
        "  let count: int = 0;\n"
        "  let b: byte = split;\n"
        "  while (count < n) {\n"
        "    if b < split {\n"
        "      state = ((state * 3) + 1) & 0xFFFF;\n"
        "    } else if b == split {\n"
        "      state = (state ^ 0x5A) & 0xFFFF;\n"
        "    } else {\n"
        "      state = (state + 7) & 0xFFFF;\n"
        "    }\n"
        "    b += one;\n"
        "    count += 1;\n"
        "  }\n"
        "  return state;\n"
        "}\n"
        "func cmp_bool(a: char, b: char, f: float, flag: bool): int {\n"
        "  let out: int = 0;\n"
        "  if (a < b && flag) { out += 1; }\n"
        "  if (f != 0.0) { out += 1; }\n"
        "  return out;\n"
        "}\n"
        "let s: int = 0;\n"
        "let i: int = 0;\n"
        "while (i < 8) {\n"
        "  s += scan(500, byte(1), byte(128));\n"
        "  s += int(step_byte(byte(250), byte(10)));\n"
        "  s += cmp_bool('A', 'B', 1.5, true);\n"
        "  i += 1;\n"
        "}\n"
        "std.console.write_line(str(s));\n",
        "441728\n",
    ),
]

ERROR_PROGRAM = (
    "scalar-call-error",
    "import std;\n"
    "func div(a: int, b: int): int { return a / b; }\n"
    "func calc(n: int): int { return div(10, n) + 1; }\n"
    "std.console.write_line(str(calc(0)));\n",
    "division by zero",
)

VM_CONFIGS = [
    ("vm-default", {"SKI_JIT": "0"}),
    ("vm-scalar-off", {"SKI_JIT": "0", "SKI_SCALAR_FASTPATH": "0"}),
]

JIT_CONFIGS = [
    ("jit-default", {"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "0"}),
    ("jit-scalar-off", {"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "0",
                        "SKI_SCALAR_FASTPATH": "0"}),
]

AOT_CONFIGS = [
    ("aot-default", {}),
    ("aot-scalar-off", {"SKI_AOT_SCALAR_FASTPATH": "0"}),
]

SWITCH_KEYS = (
    "SKI_SCALAR_FASTPATH",
    "SKI_AOT_SCALAR_FASTPATH",
    "SKI_JIT_SCALAR_FASTPATH",
    "SKI_VM_SCALAR_FASTPATH",
    "SKI_STATIC_FASTPATH",
    "SKI_VM_PARAM_POOL",
    "SKI_VM_SLOT_POOL",
)


def clean_env():
    env = dict(os.environ)
    for key in SWITCH_KEYS:
        env.pop(key, None)
    package_path = os.pathsep.join(
        [str(ROOT / "extras"), str(ROOT / "examples")])
    existing = env.get("SKI_PACKAGE_PATH", "")
    env["SKI_PACKAGE_PATH"] = (
        package_path + os.pathsep + existing if existing else package_path)
    env["SKI_VM"] = "1"
    env["SKI_GC_STRESS"] = "1"
    env["SKI_GC_VERIFY_ROOTS"] = "1"
    env["SKI_GC_STATS"] = "1"
    return env


def run(command, cfg, env):
    local = clean_env()
    local.update(cfg)
    local.update(env)
    return subprocess.run(
        [str(part) for part in command],
        env=local,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
        timeout=TIMEOUT,
    )


def build_aot(binary, script, directory, cfg):
    local = clean_env()
    local.update(cfg)
    out = directory / "image.skim"
    proc = subprocess.run(
        [str(part) for part in
         [binary, "image", "build", "--level=native", script, "-o", out]],
        env=local,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
        timeout=TIMEOUT,
    )
    if proc.returncode != 0:
        return None, proc
    images = sorted(directory.glob("*.skim"))
    if not images:
        return None, proc
    return images[0], proc


def first_diagnostic(stderr):
    for line in stderr.splitlines():
        if not line.startswith("[gc]"):
            return line
    return ""


def check_success(name, label, proc, expected, failures, expect_gc):
    if proc.returncode != 0 or proc.stdout != expected:
        failures.append(
            f"{name}/{label}: rc={proc.returncode} "
            f"out={proc.stdout!r} expected={expected!r} "
            f"err={proc.stderr[-1000:]!r}")
        return
    if expect_gc and "[gc] n=" not in proc.stderr:
        failures.append(
            f"{name}/{label}: GC stress stats missing "
            f"err_tail={proc.stderr[-500:]!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", nargs="?", default="./build/ski")
    parser.add_argument("--require-jit", action="store_true")
    parser.add_argument("--require-aot", action="store_true")
    args = parser.parse_args()
    binary = Path(args.binary).resolve()
    if not binary.exists():
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2

    failures = []
    checked = 0
    aot_available = True
    with tempfile.TemporaryDirectory(prefix="ski-scalar-stress-") as raw:
        temp = Path(raw)

        for name, source, expected in PROGRAMS:
            script = temp / f"{name}.ski"
            script.write_text(source, encoding="utf-8")
            for label, cfg in VM_CONFIGS + JIT_CONFIGS:
                proc = run([binary, script], cfg, {})
                checked += 1
                check_success(name, label, proc, expected, failures, True)

            if aot_available:
                for label, cfg in AOT_CONFIGS:
                    image_dir = temp / f"{name}-{label}"
                    image_dir.mkdir()
                    image, build_proc = build_aot(
                        binary, script, image_dir, cfg)
                    if image is None:
                        if args.require_aot:
                            failures.append(
                                f"{name}/{label}: AOT build failed: "
                                f"{build_proc.stderr[-1000:]}")
                            aot_available = False
                            break
                        print(
                            "scalar stress: AOT unavailable; skipping AOT",
                            file=sys.stderr)
                        aot_available = False
                        break
                    proc = run([binary, "image", "run", image],
                               {"SKI_JIT": "0"}, {})
                    checked += 1
                    check_success(name, label, proc, expected, failures,
                                  False)

        error_name, error_source, error_text = ERROR_PROGRAM
        error_script = temp / f"{error_name}.ski"
        error_script.write_text(error_source, encoding="utf-8")
        baseline = run([binary, error_script], VM_CONFIGS[0][1], {})
        baseline_first = first_diagnostic(baseline.stderr)
        checked += 1
        if (baseline.returncode == 0 or
                error_text not in baseline.stderr or
                not baseline_first):
            failures.append(
                f"{error_name}/name/baseline: unexpected VM error "
                f"rc={baseline.returncode} err={baseline.stderr!r}")
        for label, cfg in VM_CONFIGS[1:] + JIT_CONFIGS:
            proc = run([binary, error_script], cfg, {})
            checked += 1
            if (proc.returncode != baseline.returncode or
                    proc.stdout != baseline.stdout or
                    first_diagnostic(proc.stderr) != baseline_first):
                failures.append(
                    f"{error_name}/{label}: diagnostic mismatch "
                    f"rc={proc.returncode} err={proc.stderr!r} "
                    f"baseline={baseline_first!r}")
        if aot_available:
            for label, cfg in AOT_CONFIGS:
                image_dir = temp / f"error-{label}"
                image_dir.mkdir()
                image, build_proc = build_aot(
                    binary, error_script, image_dir, cfg)
                if image is None:
                    if args.require_aot:
                        failures.append(
                            f"{error_name}/{label}: AOT build failed: "
                            f"{build_proc.stderr[-1000:]}")
                        break
                    break
                proc = run([binary, "image", "run", image],
                           {"SKI_JIT": "0"}, {})
                checked += 1
                if (proc.returncode != baseline.returncode or
                        proc.stdout != baseline.stdout or
                        first_diagnostic(proc.stderr) != baseline_first):
                    failures.append(
                        f"{error_name}/{label}: AOT diagnostic mismatch "
                        f"rc={proc.returncode} err={proc.stderr!r} "
                        f"baseline={baseline_first!r}")

    if failures:
        for failure in failures:
            print(f"FAIL {failure}", file=sys.stderr)
        return 1
    print(f"scalar stress: {checked} configurations matched")
    return 0


if __name__ == "__main__":
    sys.exit(main())
