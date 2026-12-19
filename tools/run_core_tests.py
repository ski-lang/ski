#!/usr/bin/env python3
"""Run the portable language-core tests against a ski binary.

These tests only use std modules that exist in every build profile, so the
same list must pass for embed, app, app+tensor and full builds.  They are a
profile smoke test, not a replacement for the full ctest suite.
"""

import argparse
import subprocess
import sys
from pathlib import Path

CASES = [
    "language_core_defaults.ski",
    "language_core_functions.ski",
    "language_core_headers.ski",
    "language_core_indexing.ski",
    "language_core_iteration.ski",
    "language_core_match.ski",
    "language_core_numbers.ski",
    "language_core_operators.ski",
    "language_core_switch.ski",
    "language_core_traits.ski",
    "language_core_unions.ski",
    "language_core_updates.ski",
    "generic_enums.ski",
    "generic_functions.ski",
    "generic_meta.ski",
    "generic_serde.ski",
    "generic_structs.ski",
    "collections_containers.ski",
    "collections_mutation.ski",
    "key_semantics.ski",
    "tuple_semantics.ski",
    "traits.ski",
    "macros_assert.ski",
    "macros_capture.ski",
    "macros_iter.ski",
]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", help="path to the ski executable")
    parser.add_argument("--timeout", type=float, default=120.0)
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    binary = Path(args.binary)
    if not binary.exists():
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2

    failures = 0
    for name in CASES:
        path = root / "tests" / "ski" / name
        proc = subprocess.run(
            [str(binary), str(path)],
            text=True,
            encoding="utf-8",
            errors="replace",
            capture_output=True,
            timeout=args.timeout,
        )
        if proc.returncode != 0:
            failures += 1
            print(f"FAIL {name} (exit {proc.returncode})", file=sys.stderr)
            tail = (proc.stdout + proc.stderr).strip().splitlines()[-5:]
            for line in tail:
                print(f"  {line}", file=sys.stderr)
    if failures:
        print(f"profile tests: {failures} of {len(CASES)} failed",
              file=sys.stderr)
        return 1
    print(f"profile tests: {len(CASES)} cases passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
