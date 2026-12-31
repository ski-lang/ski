#!/usr/bin/env python3
"""U8 backend switch matrix gate.

Runs deterministic scalar / call / container programs through VM, JIT and
native-AOT with each scalar fast-path switch disabled and compares the result
with the expected output.  AOT images are built once per build-time switch
configuration because AOT scalar lowering happens at image-build time.
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TIMEOUT = float(os.environ.get("SKI_TEST_TIMEOUT", "60"))

PROGRAMS = [
    (
        "scalar-boundaries",
        "import std;\n"
        "let a: int = 7;\n"
        "let b: int = 3;\n"
        "let f: float = 1.5;\n"
        "let c: byte = byte(250);\n"
        "let ch: char = 'A';\n"
        "let t: bool = true;\n"
        "let total: int = 0;\n"
        "let i: int = 0;\n"
        "while (i < 100) {\n"
        "  total = total + (i & 7);\n"
        "  i = i + 1;\n"
        "}\n"
        'std.console.write_line(str(a * b + 2));\n'
        'std.console.write_line(str(a / b));\n'
        'std.console.write_line(str(a % b));\n'
        'std.console.write_line(str(f * 2.0 + 0.25));\n'
        'std.console.write_line(str(c + byte(10)));\n'
        'std.console.write_line(str(ch < \'B\'));\n'
        'std.console.write_line(str(!t));\n'
        'std.console.write_line(str(total));\n'
        'std.console.write_line(str(c == 250));\n'
        'std.console.write_line(str(c < 100));\n'
        'std.console.write_line(str(c <= 250.5));\n'
        'std.console.write_line(str(250 == c));\n'
        'std.console.write_line(str(\'A\' == ch));\n'
        'std.console.write_line(str(255 > c));\n',
        ["23", "2", "1", "3.25", "4", "true", "false", "342",
         "true", "false", "true", "true", "true", "true"],
    ),
    (
        "calls-recursion-tail",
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
        'std.console.write_line(str(calc(10)));\n'
        'std.console.write_line(str(fib(10)));\n'
        'std.console.write_line(str(countdown(300, 0)));\n',
        ["31", "55", "300"],
    ),
    (
        "global-const-index",
        "import std;\n"
        "let m = {\"key\": 3, \"other\": 5};\n"
        "let xs = [10, 20, 30];\n"
        "func read(n: int): int {\n"
        "  let total: int = 0;\n"
        "  let i: int = 0;\n"
        "  while (i < n) {\n"
        "    total = total + m[\"key\"] + xs[1];\n"
        "    i += 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        'std.console.write_line(str(read(4)));\n'
        'std.console.write_line(str(m["other"]));\n',
        ["92", "5"],
    ),
    (
        "value-receiver-method",
        "import std;\n"
        "struct ValueCounter { n: int; }\n"
        "impl ValueCounter {\n"
        "  func add(self, d) { return self.n + d; }\n"
        "  func bump(&self, d: int): int {\n"
        "    self.n += d;\n"
        "    return self.n;\n"
        "  }\n"
        '  func label(self): string { return "ok"; }\n'
        "}\n"
        "func run(n) {\n"
        "  let c = ValueCounter { n: 3 };\n"
        "  let total = 0;\n"
        "  let i = 0;\n"
        "  while (i < n) {\n"
        "    total = total + c.add(4);\n"
        "    i += 1;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "let c = ValueCounter { n: 5 };\n"
        'std.console.write_line(str(run(6)));\n'
        'std.console.write_line(str(c.add(2)));\n'
        'std.console.write_line(str(c.bump(3)));\n'
        'std.console.write_line(c.label());\n',
        ["42", "7", "8", "ok"],
    ),
    (
        "value-method-loop",
        "import std;\n"
        "struct LoopAcc { n: int; }\n"
        "impl LoopAcc {\n"
        "  func sum(self, count: int): int {\n"
        "    let total = 0;\n"
        "    let i = 0;\n"
        "    while (i < count) {\n"
        "      total = total + self.n + i;\n"
        "      i += 1;\n"
        "    }\n"
        "    return total;\n"
        "  }\n"
        "}\n"
        "func run(): int {\n"
        "  let a = LoopAcc { n: 3 };\n"
        "  let value = a.sum(10);\n"
        "  return value;\n"
        "}\n"
        'std.console.write_line(str(run()));\n',
        ["75"],
    ),
    (
        "containers-dynamic-calls",
        "import std;\n"
        "func apply(fn, x) { return fn(x); }\n"
        "func inc(x: int): int { return x + 1; }\n"
        "let xs = [1, 2, 3];\n"
        "xs = std.list.append(xs, 4);\n"
        "let d = {\"a\": 1};\n"
        "d[\"b\"] = 2;\n"
        'std.console.write_line(str(xs[3]) + ":" + str(d["b"]) + ":" + '
        "str(apply(inc, 41)));\n",
        ["4:2:42"],
    ),
]

DEFAULT_PROBE = (
    "default-enable-probe",
    "import std;\n"
    "func sum(n: int): int {\n"
    "  let total: int = 0;\n"
    "  let i: int = 0;\n"
    "  while (i < n) { total += i; i += 1; }\n"
    "  return total;\n"
    "}\n"
    "std.console.write_line(str(sum(100)));\n",
)

ERROR_PROGRAM = (
    "division-errors",
    "import std;\n"
    "func div(a: int, b: int): int { return a / b; }\n"
    "func calc(n: int): int { return div(10, n) + 1; }\n"
    "std.console.write_line(str(calc(0)));\n",
)

METHOD_ERROR_PROGRAM = (
    "method-overflow-errors",
    "struct ErrorCounter { n: int; }\n"
    "impl ErrorCounter {\n"
    "  func add(self, d) { return self.n + d; }\n"
    "}\n"
    "func run(): int {\n"
    "  let c = ErrorCounter { n: 9223372036854775807 };\n"
    "  return c.add(1);\n"
    "}\n"
    "run();\n",
)

VM_SWITCHES = [
    ("vm-default", {}),
    ("vm-scalar-off", {"SKI_SCALAR_FASTPATH": "0"}),
    ("vm-scalar-backend-off", {"SKI_VM_SCALAR_FASTPATH": "0"}),
    ("vm-param-pool-off", {"SKI_VM_PARAM_POOL": "0"}),
    ("vm-slot-pool-off", {"SKI_VM_SLOT_POOL": "0"}),
    ("vm-static-fastpath-off", {"SKI_STATIC_FASTPATH": "0"}),
]

JIT_SWITCHES = [
    ("jit-default", {}),
    ("jit-scalar-off", {"SKI_SCALAR_FASTPATH": "0"}),
    ("jit-scalar-backend-off", {"SKI_JIT_SCALAR_FASTPATH": "0"}),
    ("jit-static-fastpath-off", {"SKI_STATIC_FASTPATH": "0"}),
]

AOT_SWITCHES = [
    ("aot-default", {}),
    ("aot-scalar-off", {"SKI_SCALAR_FASTPATH": "0"}),
    ("aot-scalar-backend-off", {"SKI_AOT_SCALAR_FASTPATH": "0"}),
    ("aot-static-fastpath-off", {"SKI_STATIC_FASTPATH": "0"}),
]


def clean_env():
    env = dict(os.environ)
    for key in (
        "SKI_SCALAR_FASTPATH",
        "SKI_AOT_SCALAR_FASTPATH",
        "SKI_JIT_SCALAR_FASTPATH",
        "SKI_VM_SCALAR_FASTPATH",
        "SKI_STATIC_FASTPATH",
        "SKI_VM_PARAM_POOL",
        "SKI_VM_SLOT_POOL",
    ):
        env.pop(key, None)
    package_path = os.pathsep.join(
        [str(ROOT / "extras"), str(ROOT / "examples")])
    existing = env.get("SKI_PACKAGE_PATH", "")
    env["SKI_PACKAGE_PATH"] = (
        package_path + os.pathsep + existing if existing else package_path)
    env["SKI_VM"] = "1"
    env["SKI_JIT_THRESHOLD"] = "0"
    return env


def run(command, env):
    return subprocess.run(
        [str(part) for part in command],
        env=env,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
        timeout=TIMEOUT,
    )


def execute(binary, script, cfg, env):
    local = clean_env()
    local.update(env)
    local.update(cfg)
    return run([binary, script], local)


def build_aot(binary, script, directory, cfg):
    local = clean_env()
    local.update(cfg)
    out = directory / "image.skim"
    proc = run([binary, "image", "build", "--level=native", script,
                "-o", out], local)
    if proc.returncode != 0:
        return None, proc
    images = sorted(directory.glob("*.skim"))
    if not images:
        return None, proc
    return images[0], proc


def check_success(binary, script, cfg, env):
    proc = execute(binary, script, cfg, env)
    return proc.returncode, proc.stdout


def check_default_enable(binary, temp, failures):
    """Verify default switches really select the scalar fast paths."""
    name, source = DEFAULT_PROBE
    script = temp / f"{name}.ski"
    script.write_text(source, encoding="utf-8")
    checked = 0

    jit_default = execute(
        binary, script, {}, {"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "0",
                             "SKI_JIT_DUMP": "1"})
    checked += 1
    if (jit_default.returncode != 0 or
            jit_default.stdout.strip() != "4950" or
            "[jit] scalar compile sum" not in jit_default.stderr):
        failures.append(
            f"{name}/jit-default: scalar JIT not selected "
            f"rc={jit_default.returncode} out={jit_default.stdout!r} "
            f"err_tail={jit_default.stderr[-400:]!r}")

    jit_off = execute(
        binary, script, {"SKI_JIT_SCALAR_FASTPATH": "0"},
        {"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "0", "SKI_JIT_DUMP": "1"})
    checked += 1
    if (jit_off.returncode != 0 or
            jit_off.stdout.strip() != "4950" or
            "[jit] scalar compile sum" in jit_off.stderr):
        failures.append(
            f"{name}/jit-off: scalar JIT still selected "
            f"rc={jit_off.returncode} out={jit_off.stdout!r}")

    def vm_dup(cfg):
        proc = execute(
            binary, script, dict(cfg, SKI_VALUE_STATS="1"),
            {"SKI_JIT": "0"})
        checked_local = 0
        if proc.returncode != 0 or proc.stdout.strip() != "4950":
            failures.append(
                f"{name}/vm{cfg}: bad run rc={proc.returncode} "
                f"out={proc.stdout!r} err={proc.stderr!r}")
            return proc, None, checked_local
        line = next((item for item in proc.stderr.splitlines()
                     if item.startswith("[value-stats]")), "")
        match = re.search(r"\bdup=(\d+)", line)
        if not match:
            failures.append(f"{name}/vm{cfg}: missing dup stats {line!r}")
            return proc, None, checked_local
        return proc, int(match.group(1)), 1

    _, default_dup, count = vm_dup({})
    checked += count
    _, off_dup, count = vm_dup({"SKI_VM_SCALAR_FASTPATH": "0"})
    checked += count
    if default_dup is not None and off_dup is not None:
        if default_dup >= off_dup:
            failures.append(
                f"{name}/vm-default: scalar frame did not reduce dup count "
                f"default={default_dup} off={off_dup}")
    return checked


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", nargs="?", default="./build/ski")
    parser.add_argument("--require-aot", action="store_true")
    args = parser.parse_args()
    binary = Path(args.binary).resolve()
    if not binary.exists():
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2

    failures = []
    checked = 0
    aot_available = True
    aot_skip_reported = False
    with tempfile.TemporaryDirectory(prefix="ski-switch-matrix-") as raw:
        temp = Path(raw)
        for name, source, expected in PROGRAMS:
            script = temp / f"{name}.ski"
            script.write_text(source, encoding="utf-8")
            expected_output = "\n".join(expected) + "\n"
            for cfg_name, cfg in VM_SWITCHES:
                proc = execute(binary, script, cfg, {"SKI_JIT": "0"})
                checked += 1
                if proc.returncode != 0 or proc.stdout != expected_output:
                    failures.append(
                        f"{name}/{cfg_name}: rc={proc.returncode} "
                        f"out={proc.stdout!r} err={proc.stderr!r}")
            for cfg_name, cfg in JIT_SWITCHES:
                proc = execute(binary, script, cfg,
                               {"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "0"})
                checked += 1
                if proc.returncode != 0 or proc.stdout != expected_output:
                    failures.append(
                        f"{name}/{cfg_name}: rc={proc.returncode} "
                        f"out={proc.stdout!r} err={proc.stderr!r}")
            if aot_available:
                for idx, (cfg_name, cfg) in enumerate(AOT_SWITCHES):
                    image_dir = temp / f"{name}-{cfg_name}"
                    image_dir.mkdir()
                    image, build_proc = build_aot(binary, script, image_dir,
                                                  cfg)
                    if image is None:
                        if args.require_aot:
                            aot_available = False
                            failures.append(
                                f"{name}/{cfg_name}: AOT build failed: "
                                f"{build_proc.stderr.strip()}")
                            break
                        if not aot_skip_reported:
                            print(
                                "backend switch matrix: AOT unavailable; "
                                "skipping AOT configurations",
                                file=sys.stderr)
                            aot_skip_reported = True
                        aot_available = False
                        break
                    proc = run([binary, "image", "run", image], clean_env())
                    checked += 1
                    if proc.returncode != 0 or proc.stdout != expected_output:
                        failures.append(
                            f"{name}/{cfg_name}: rc={proc.returncode} "
                            f"out={proc.stdout!r} err={proc.stderr!r}")

        checked += check_default_enable(binary, temp, failures)

        for error_name, error_source in (
                ERROR_PROGRAM, METHOD_ERROR_PROGRAM):
            error_script = temp / f"{error_name}.ski"
            error_script.write_text(error_source, encoding="utf-8")
            backends = [
                ("vm", {"SKI_JIT": "0"}, VM_SWITCHES),
                ("jit", {"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "0"},
                 JIT_SWITCHES),
            ]
            for backend_name, base, switches in backends:
                baseline = execute(binary, error_script, {}, base)
                for cfg_name, cfg in switches[1:]:
                    proc = execute(binary, error_script, cfg, base)
                    checked += 1
                    if (proc.returncode != baseline.returncode or
                            proc.stdout != baseline.stdout or
                            proc.stderr != baseline.stderr):
                        failures.append(
                            f"{error_name}/{backend_name}/{cfg_name}: "
                            f"diagnostic mismatch rc={proc.returncode} "
                            f"err={proc.stderr!r} "
                            f"baseline={baseline.stderr!r}")
            if aot_available:
                baseline_image = None
                for cfg_name, cfg in AOT_SWITCHES[:2]:
                    image_dir = temp / f"error-{error_name}-{cfg_name}"
                    image_dir.mkdir()
                    image, build_proc = build_aot(
                        binary, error_script, image_dir, cfg)
                    if image is None:
                        if args.require_aot:
                            failures.append(
                                f"{error_name}/{cfg_name}: AOT build "
                                f"failed: {build_proc.stderr.strip()}")
                        break
                    proc = run([binary, "image", "run", image], clean_env())
                    if baseline_image is None:
                        baseline_image = proc
                    else:
                        checked += 1
                        first_line = proc.stderr.splitlines()[:1]
                        baseline_line = (
                            baseline_image.stderr.splitlines()[:1])
                        if (proc.returncode !=
                                baseline_image.returncode or
                                proc.stdout != baseline_image.stdout or
                                first_line != baseline_line):
                            failures.append(
                                f"{error_name}/{cfg_name}: AOT diagnostic "
                                f"mismatch rc={proc.returncode} "
                                f"err={proc.stderr!r} "
                                f"baseline={baseline_image.stderr!r}")

    if failures:
        for failure in failures:
            print(f"FAIL {failure}", file=sys.stderr)
        return 1
    print(f"backend switch matrix: {checked} configurations matched")
    return 0


if __name__ == "__main__":
    sys.exit(main())
