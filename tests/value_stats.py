#!/usr/bin/env python3
"""Check opt-in value stats and the VM scalar frame on compound loops."""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

BIN = sys.argv[1]

SOURCE = """import std;

func scalar_work(n: int): int {
  let total: int = 0;
  let acc: int = 1;
  let i: int = 0;
  while (i < n) {
    total += i;
    acc = ((acc * 3) + 7) % 1000003;
    i += 1;
  }
  return total + acc;
}

std.console.write_line(str(scalar_work(20000)));
std.console.write_line(str(scalar_work(20000)));
"""


def expected_work(n):
    total = 0
    acc = 1
    for i in range(n):
        total += i
        acc = (acc * 3 + 7) % 1000003
    return total + acc


def main():
    expected = str(expected_work(20000))
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / "scalar_stats.ski"
        script.write_text(SOURCE, encoding="utf-8")

        env = os.environ.copy()
        env.update({"SKI_VM": "1", "SKI_JIT": "0", "SKI_VALUE_STATS": "1"})
        proc = subprocess.run(
            [BIN, str(script)], env=env, text=True, encoding="utf-8",
            capture_output=True, timeout=60,
        )
        if proc.returncode != 0:
            sys.stderr.write(proc.stderr)
            return 1
        lines = proc.stdout.strip().splitlines()
        if lines != [expected, expected]:
            sys.stderr.write(f"unexpected stdout: {proc.stdout!r}\n")
            return 1
        stats = [line for line in proc.stderr.splitlines()
                 if line.startswith("[value-stats]")]
        if len(stats) != 1:
            sys.stderr.write(f"expected one value-stats line, got {stats!r}\n")
            return 1
        line = stats[0]
        dup = re.search(r"\bdup=(\d+)", line)
        if not dup:
            sys.stderr.write(f"missing dup count: {line}\n")
            return 1
        if "closure=" not in line:
            sys.stderr.write(f"missing closure breakdown: {line}\n")
            return 1
        # Before the self-call flag fix, CompoundSlot's '+' operator byte
        # (0x2b & 0x20) disabled the scalar frame and produced ~440k dups.
        if int(dup.group(1)) > 10000:
            sys.stderr.write(f"VM scalar frame did not stay unboxed: {line}\n")
            return 1

        env.pop("SKI_VALUE_STATS", None)
        env.pop("SKI_SCALAR_STATS", None)
        quiet = subprocess.run(
            [BIN, str(script)], env=env, text=True, encoding="utf-8",
            capture_output=True, timeout=60,
        )
        if quiet.returncode != 0:
            sys.stderr.write(quiet.stderr)
            return 1
        if "[value-stats]" in quiet.stderr:
            sys.stderr.write("value stats emitted while disabled\n")
            return 1
        if "[scalar-stats]" in quiet.stderr:
            sys.stderr.write("scalar stats emitted while disabled\n")
            return 1

        direct_script = Path(tmp) / "direct_stats.ski"
        direct_script.write_text(
            "import std;\n"
            "func add(a: int, b: int): int { return a + b; }\n"
            "func run(n: int): int {\n"
            "  let total: int = 0;\n"
            "  let i: int = 0;\n"
            "  while (i < n) { total = total + add(i, 1); i += 1; }\n"
            "  return total;\n"
            "}\n"
            "std.console.write_line(str(run(1000)));\n",
            encoding="utf-8",
        )
        scalar_env = os.environ.copy()
        scalar_env.update({"SKI_VM": "1", "SKI_JIT": "0",
                           "SKI_SCALAR_STATS": "1"})
        direct_proc = subprocess.run(
            [BIN, str(direct_script)], env=scalar_env, text=True,
            encoding="utf-8", capture_output=True, timeout=60,
        )
        if direct_proc.returncode != 0 or direct_proc.stdout.strip() != "500500":
            sys.stderr.write(direct_proc.stderr)
            return 1
        direct_line = next(
            (line for line in direct_proc.stderr.splitlines()
             if line.startswith("[scalar-stats] vm frame ")), "")
        if direct_line != (
                "[scalar-stats] vm frame checks=1 hits=1 "
                "miss_cross_module=0 miss_other=0"):
            sys.stderr.write(f"unexpected VM guard stats: {direct_line!r}\n")
            return 1

        (Path(tmp) / "cross_lib.ski").write_text(
            "package cross_lib {\n"
            "  export func add(a: int, b: int): int { return a + b; }\n"
            "}\n",
            encoding="utf-8",
        )
        (Path(tmp) / "cross_app.ski").write_text(
            "import {add} from cross_lib;\n"
            "package cross_app {\n"
            "  export func sum(n: int): int {\n"
            "    let total: int = 0;\n"
            "    let i: int = 0;\n"
            "    while (i < n) { total = total + add(i, 1); i += 1; }\n"
            "    return total;\n"
            "  }\n"
            "}\n",
            encoding="utf-8",
        )
        cross_script = Path(tmp) / "cross_main.ski"
        cross_script.write_text(
            "import std;\n"
            "import {sum} from cross_app;\n"
            "std.console.write_line(str(sum(10)));\n",
            encoding="utf-8",
        )
        cross_proc = subprocess.run(
            [BIN, str(cross_script)], env=scalar_env, cwd=tmp, text=True,
            encoding="utf-8", capture_output=True, timeout=60,
        )
        if cross_proc.returncode != 0 or cross_proc.stdout.strip() != "55":
            sys.stderr.write(cross_proc.stderr)
            return 1
        cross_line = next(
            (line for line in cross_proc.stderr.splitlines()
             if line.startswith("[scalar-stats] vm frame ")), "")
        if cross_line != (
                "[scalar-stats] vm frame checks=1 hits=0 "
                "miss_cross_module=1 miss_other=0"):
            sys.stderr.write(
                f"unexpected cross-module guard stats: {cross_line!r}\n")
            return 1

        scope_script = Path(tmp) / "scope_loop.ski"
        scope_script.write_text(
            "import std;\n"
            "let total = 0;\n"
            "let i = 0;\n"
            "while (i < 1000) {\n"
            "  total += i;\n"
            "  i += 1;\n"
            "}\n"
            "std.console.write_line(str(total));\n",
            encoding="utf-8",
        )
        env["SKI_VALUE_STATS"] = "1"
        scope_proc = subprocess.run(
            [BIN, str(scope_script)], env=env, text=True, encoding="utf-8",
            capture_output=True, timeout=60,
        )
        if scope_proc.returncode != 0 or scope_proc.stdout.strip() != "499500":
            sys.stderr.write(scope_proc.stderr)
            return 1
        scope_lines = [line for line in scope_proc.stderr.splitlines()
                       if line.startswith("[value-stats]")]
        match = re.search(r"scope:m(\d+)/", scope_lines[0]) if scope_lines else None
        if not match or int(match.group(1)) > 64:
            sys.stderr.write(
                f"VM loop still materializes block scopes: {scope_lines!r}\n")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
