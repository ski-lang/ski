#!/usr/bin/env python3
"""Check opt-in type-inference and scalar-plan observability (P0)."""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

BIN = sys.argv[1]

SOURCE = """import std;

func scalar(a: int, b: int): int {
  let sum = a + b;
  return sum * 2;
}

func anyf(v: any): any { return v; }

func dyn(x: any) { return x + 1; }

func make_adder(x: int) {
  return func(y: int): int { return x + y; };
}

func id<T any>(x: T): T { return x; }

func narrow(x: int | string): int {
  if (x is int) { return x; }
  return 0;
}

let inferred = scalar(1, 2);
let unknown = anyf(1);
let annotated: int = 3;
let generic = id(4);
let narrowed = narrow(5);
let adder = make_adder(1);
std.console.write_line(str(inferred + unknown + annotated + generic + narrowed + adder(2)));
"""


def find_value(line, key):
    match = re.search(rf"\b{re.escape(key)}=(\d+)", line)
    if not match:
        raise AssertionError(f"missing {key} in {line!r}")
    return int(match.group(1))


def main():
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / "opt_stats.ski"
        script.write_text(SOURCE, encoding="utf-8")

        env = os.environ.copy()
        env.update({"SKI_VM": "1", "SKI_JIT": "0",
                    "SKI_OPT_STATS": "1"})
        proc = subprocess.run(
            [BIN, str(script)], env=env, text=True, encoding="utf-8",
            capture_output=True, timeout=60,
        )
        if proc.returncode != 0:
            sys.stderr.write(proc.stderr)
            return 1
        if proc.stdout.strip() != "22":
            sys.stderr.write(f"unexpected stdout: {proc.stdout!r}\n")
            return 1

        lines = proc.stderr.splitlines()
        type_lines = [line for line in lines
                      if line.startswith("[type-stats]")]
        ir_lines = [line for line in lines
                    if line.startswith("[ir-stats]")]

        def one(prefix):
            matches = [line for line in lines
                       if line.startswith(prefix)]
            if len(matches) != 1:
                raise AssertionError(
                    f"expected one {prefix!r} line, got {matches!r}")
            return matches[0]

        infer = one("[type-stats] infer total=")
        if find_value(infer, "total") <= 0:
            raise AssertionError(f"empty infer stats: {infer}")
        if find_value(infer, "concrete") <= 0:
            raise AssertionError(f"no concrete inferences: {infer}")
        if find_value(infer, "any") <= 0:
            raise AssertionError(f"no any inferences: {infer}")

        bindings = one("[type-stats] bindings total=")
        if find_value(bindings, "annotated") < 1:
            raise AssertionError(f"annotated bindings missing: {bindings}")
        if find_value(bindings, "implicit-any") < 1:
            raise AssertionError(f"implicit-any missing: {bindings}")

        ir_types_units = one("[ir-types] units total=")
        if find_value(ir_types_units, "total") <= 0:
            raise AssertionError(f"missing IR type analysis units: {ir_types_units}")
        if find_value(ir_types_units, "complete") <= 0:
            raise AssertionError(f"missing complete IR type plan: {ir_types_units}")
        ir_types_instructions = one("[ir-types] instructions total=")
        if find_value(ir_types_instructions, "analyzed") <= 0:
            raise AssertionError(
                f"missing analyzed IR type instructions: {ir_types_instructions}")
        ir_types_facts = one("[ir-types] operand-facts exact=")
        if find_value(ir_types_facts, "exact") <= 0:
            raise AssertionError(
                f"missing exact IR operand facts: {ir_types_facts}")

        facts = one("[type-stats] facts total=")
        if find_value(facts, "total") <= 0:
            raise AssertionError(f"missing recorded AST type facts: {facts}")
        if find_value(facts, "proven") <= 0:
            raise AssertionError(f"missing proven type facts: {facts}")

        returns = one("[type-stats] returns total=")
        if find_value(returns, "total") <= 0:
            raise AssertionError(f"missing return stats: {returns}")

        generic = one("[type-stats] generic-calls total=")
        if find_value(generic, "total") < 1:
            raise AssertionError(f"missing generic call stats: {generic}")
        if find_value(generic, "concrete") < 1:
            raise AssertionError(f"generic call not concrete: {generic}")

        narrowing = one("[type-stats] narrowing include=")
        if find_value(narrowing, "include") < 1:
            raise AssertionError(f"missing include narrowing: {narrowing}")
        if find_value(narrowing, "exclude") < 1:
            raise AssertionError(f"missing exclude narrowing: {narrowing}")

        if not any("any-by-kind" in line and "=" in line
                   for line in type_lines):
            raise AssertionError("missing any inference reason breakdown")
        if not any("infer-by-kind" in line and "=" in line
                   for line in type_lines):
            raise AssertionError("missing inference kind breakdown")

        functions = one("[ir-stats] functions scalar-eligible=")
        if find_value(functions, "scalar-eligible") < 1:
            raise AssertionError(f"expected an eligible scalar function: {functions}")
        if find_value(functions, "ineligible") < 1:
            raise AssertionError(f"expected scalar fallback cases: {functions}")

        instructions = one("[ir-stats] instructions total=")
        if find_value(instructions, "scalar-eligible") < 1:
            raise AssertionError(f"missing eligible instructions: {instructions}")

        slots = one("[ir-stats] slots total=")
        if find_value(slots, "scalar-typed") < 1:
            raise AssertionError(f"missing typed scalar slot: {slots}")

        ops = one("[ir-stats] scalar-ops total=")
        if find_value(ops, "typed") < 1:
            raise AssertionError(f"missing typed scalar ops: {ops}")

        fallback = one("[ir-stats] scalar-fallback")
        if "non-scalar-parameter=" not in fallback:
            raise AssertionError(f"missing parameter fallback: {fallback}")
        if "closure-or-upvalue=" not in fallback:
            raise AssertionError(f"missing closure fallback: {fallback}")

        env.pop("SKI_OPT_STATS", None)
        quiet = subprocess.run(
            [BIN, str(script)], env=env, text=True, encoding="utf-8",
            capture_output=True, timeout=60,
        )
        if quiet.returncode != 0:
            sys.stderr.write(quiet.stderr)
            return 1
        if ("[type-stats]" in quiet.stderr or
                "[ir-stats]" in quiet.stderr or
                "[ir-types]" in quiet.stderr):
            sys.stderr.write("optimization stats emitted while disabled\n")
            return 1

        env["SKI_OPT_STATS"] = "0"
        disabled = subprocess.run(
            [BIN, str(script)], env=env, text=True, encoding="utf-8",
            capture_output=True, timeout=60,
        )
        if disabled.returncode != 0:
            sys.stderr.write(disabled.stderr)
            return 1
        if ("[type-stats]" in disabled.stderr or
                "[ir-stats]" in disabled.stderr or
                "[ir-types]" in disabled.stderr):
            sys.stderr.write("optimization stats emitted with =0\n")
            return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
