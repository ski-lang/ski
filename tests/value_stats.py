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

        env.pop("SKI_VALUE_STATS")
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
