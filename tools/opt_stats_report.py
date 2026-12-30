#!/usr/bin/env python3
"""Collect P0 type-inference and scalar-plan coverage metrics for benchmarks.

Runs benchmark scripts with SKI_OPT_STATS=1 (VM backend, JIT disabled) and
prints a deterministic JSON report.  Performance timing remains owned by
tools/bench_backends.py; this tool captures static coverage and fallback
reasons so P1/P2 changes can be compared against a fixed baseline.
"""

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BENCHMARKS = [
    "scalar_loop_bench",
    "scalar_call_bench",
    "field_bench",
    "index_bench",
    "method_bench",
    "compiler_state_bench",
    "runtime_mixed_bench",
]
SCHEMA = 1


def parse_pairs(text):
    result = {}
    for token in text.split():
        if "=" not in token:
            continue
        key, value = token.rsplit("=", 1)
        try:
            result[key] = int(value)
        except ValueError:
            result[key] = value
    return result


def parse_stats(stderr):
    stats = {
        "infer": {},
        "bindings": {},
        "facts": {},
        "returns": {},
        "generic_calls": {},
        "narrowing": {},
        "infer_by_kind": {},
        "any_by_kind": {},
        "ir_types_units": {},
        "ir_types_instructions": {},
        "ir_types_operand_facts": {},
        "ir_types_fallback": {},
        "units": {},
        "functions": {},
        "instructions": {},
        "slots": {},
        "scalar_ops": {},
        "scalar_fallback": {},
    }
    for raw in stderr.splitlines():
        line = raw.strip()
        if line.startswith("[type-stats] infer "):
            stats["infer"] = parse_pairs(line[len("[type-stats] infer "):])
        elif line.startswith("[type-stats] bindings "):
            stats["bindings"] = parse_pairs(
                line[len("[type-stats] bindings "):])
        elif line.startswith("[type-stats] facts "):
            stats["facts"] = parse_pairs(
                line[len("[type-stats] facts "):])
        elif line.startswith("[type-stats] returns "):
            stats["returns"] = parse_pairs(
                line[len("[type-stats] returns "):])
        elif line.startswith("[type-stats] generic-calls "):
            stats["generic_calls"] = parse_pairs(
                line[len("[type-stats] generic-calls "):])
        elif line.startswith("[type-stats] narrowing "):
            stats["narrowing"] = parse_pairs(
                line[len("[type-stats] narrowing "):])
        elif line.startswith("[type-stats] infer-by-kind "):
            stats["infer_by_kind"] = parse_pairs(
                line[len("[type-stats] infer-by-kind "):])
        elif line.startswith("[type-stats] any-by-kind "):
            stats["any_by_kind"] = parse_pairs(
                line[len("[type-stats] any-by-kind "):])
        elif line.startswith("[ir-types] units "):
            stats["ir_types_units"] = parse_pairs(
                line[len("[ir-types] units "):])
        elif line.startswith("[ir-types] instructions "):
            stats["ir_types_instructions"] = parse_pairs(
                line[len("[ir-types] instructions "):])
        elif line.startswith("[ir-types] operand-facts "):
            stats["ir_types_operand_facts"] = parse_pairs(
                line[len("[ir-types] operand-facts "):])
        elif line.startswith("[ir-types] fallback "):
            stats["ir_types_fallback"] = parse_pairs(
                line[len("[ir-types] fallback "):])
        elif line.startswith("[ir-stats] units "):
            stats["units"] = parse_pairs(line[len("[ir-stats] units "):])
        elif line.startswith("[ir-stats] functions "):
            stats["functions"] = parse_pairs(
                line[len("[ir-stats] functions "):])
        elif line.startswith("[ir-stats] instructions "):
            stats["instructions"] = parse_pairs(
                line[len("[ir-stats] instructions "):])
        elif line.startswith("[ir-stats] slots "):
            stats["slots"] = parse_pairs(line[len("[ir-stats] slots "):])
        elif line.startswith("[ir-stats] scalar-ops "):
            stats["scalar_ops"] = parse_pairs(
                line[len("[ir-stats] scalar-ops "):])
        elif line.startswith("[ir-stats] scalar-fallback "):
            stats["scalar_fallback"] = parse_pairs(
                line[len("[ir-stats] scalar-fallback "):])
    return stats


def ratio(numerator, denominator):
    if not numerator or not denominator:
        return 0.0
    return round(numerator / denominator, 4)


def summarize(stats):
    infer = stats["infer"]
    functions = stats["functions"]
    instructions = stats["instructions"]
    slots = stats["slots"]
    ops = stats["scalar_ops"]
    return {
        "infer_total": infer.get("total", 0),
        "infer_concrete": infer.get("concrete", 0),
        "infer_any": infer.get("any", 0),
        "infer_concrete_ratio": ratio(
            infer.get("concrete", 0), infer.get("total", 0)),
        "infer_any_ratio": ratio(
            infer.get("any", 0), infer.get("total", 0)),
        "infer_union": infer.get("union", 0),
        "infer_typevar": infer.get("typevar", 0),
        "bindings": stats["bindings"],
        "facts": stats["facts"],
        "returns": stats["returns"],
        "generic_calls": stats["generic_calls"],
        "narrowing": stats["narrowing"],
        "infer_by_kind": stats["infer_by_kind"],
        "any_by_kind": stats["any_by_kind"],
        "ir_types": {
            "units": stats["ir_types_units"],
            "instructions": stats["ir_types_instructions"],
            "operand_facts": stats["ir_types_operand_facts"],
            "fallback": stats["ir_types_fallback"],
        },
        "ir_units": stats["units"],
        "scalar_functions": functions.get("scalar-eligible", 0),
        "ineligible_functions": functions.get("ineligible", 0),
        "eligible_function_ratio": ratio(
            functions.get("scalar-eligible", 0),
            functions.get("scalar-eligible", 0) +
            functions.get("ineligible", 0)),
        "instructions": instructions.get("total", 0),
        "eligible_instructions": instructions.get("scalar-eligible", 0),
        "slot_total": slots.get("total", 0),
        "slot_scalar_typed": slots.get("scalar-typed", 0),
        "scalar_ops_total": ops.get("total", 0),
        "scalar_ops_typed": ops.get("typed", 0),
        "scalar_fallback": stats["scalar_fallback"],
    }


def run_benchmark(binary, script, timeout):
    env = dict(os.environ)
    env.update({
        "SKI_VM": "1",
        "SKI_JIT": "0",
        "SKI_OPT_STATS": "1",
    })
    proc = subprocess.run(
        [str(binary), str(script)], env=env, text=True, encoding="utf-8",
        capture_output=True, timeout=timeout,
    )
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        raise RuntimeError(f"{script.name} failed ({proc.returncode}): {detail}")
    stats = parse_stats(proc.stderr)
    if not stats["infer"].get("total"):
        raise RuntimeError(f"{script.name} produced no [type-stats] output")
    result = []
    for line in proc.stdout.splitlines():
        if line.startswith("SKI_BENCH_MS="):
            continue
        if line.strip():
            result.append(line.strip())
    return summarize(stats), "\n".join(result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--binary", default=str(ROOT / "build" / "ski"),
        help="path to the ski executable")
    parser.add_argument(
        "--benchmark", action="append", default=None,
        help="benchmark script stem (repeatable); defaults to the P0 set")
    parser.add_argument(
        "--timeout", type=int, default=180,
        help="per-benchmark timeout in seconds")
    parser.add_argument(
        "--output", default="-",
        help="output JSON path, or '-' for stdout")
    args = parser.parse_args()

    binary = Path(args.binary)
    if not binary.exists():
        sys.stderr.write(f"ski binary not found: {binary}\n")
        return 1
    names = args.benchmark or DEFAULT_BENCHMARKS
    report = {
        "schema": SCHEMA,
        "backend": "vm",
        "jit": False,
        "benchmarks": {},
    }
    for name in names:
        script = ROOT / "benchmarks" / f"{name}.ski"
        if not script.exists():
            sys.stderr.write(f"benchmark not found: {script}\n")
            return 1
        try:
            metrics, result = run_benchmark(binary, script, args.timeout)
        except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
            sys.stderr.write(f"{name}: {exc}\n")
            return 1
        metrics["result"] = result
        report["benchmarks"][name] = metrics

    encoded = json.dumps(report, indent=2, sort_keys=True) + "\n"
    if args.output == "-":
        sys.stdout.write(encoded)
    else:
        Path(args.output).write_text(encoded, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
