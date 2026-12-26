#!/usr/bin/env python3
"""P0 frontend MVP: diagnostics oracle/schema harness.

Compares C++ `ski lint --format=json` diagnostics with std.syntax-produced
JSON diagnostics on the shared schema fields.
"""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def run(cmd: list[str]) -> tuple[int, str, str]:
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    return p.returncode, p.stdout, p.stderr


def normalize_cpp(diag: dict) -> dict:
    return {
        "severity": diag["severity"],
        "code": diag.get("code", ""),
        "message": diag["message"],
        "span": {
            "file": Path(diag["file"]).name,
            "startLine": diag["line"],
            "startCol": diag["column"],
            "endLine": diag["line"],
            "endCol": diag["column"],
            "startOffset": diag.get("byteOffset", -1),
            "endOffset": diag.get("byteOffset", -1),
        },
        "notes": [n.get("message", "") for n in diag.get("related", [])],
    }


def normalize_ski(diag: dict) -> dict:
    span = diag["span"]
    return {
        "severity": diag["severity"],
        "code": diag.get("code", ""),
        "message": diag["message"],
        "span": {
            "file": Path(span["file"]).name,
            "startLine": span["startLine"],
            "startCol": span["startCol"],
            "endLine": span["endLine"],
            "endCol": span["endCol"],
            "startOffset": span.get("startOffset", -1),
            "endOffset": span.get("endOffset", -1),
        },
        "notes": diag.get("notes", []),
    }


def emit_ski_diag(ski: str, source_name: str, source: str, severity: str,
                  code: str, message: str, start: int, end: int) -> dict:
    prog = f'''import std;
import std.syntax;
let src = std.syntax.make_source({json.dumps(source_name)}, {json.dumps(source)});
let cur = std.syntax.make_cursor();
let a = std.syntax.advance_n(src, cur, {start});
let b = std.syntax.advance_n(src, cur, {end});
let sp = std.syntax.make_span(src, a, b);
let d = std.syntax.make_diagnostic({json.dumps(severity)}, {json.dumps(code)}, {json.dumps(message)}, sp);
std.console.write_line(std.json.stringify(std.syntax.diagnostic_to_dict(d)));
'''
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "emit.ski"
        p.write_text(prog, encoding="utf-8")
        rc, out, err = run([ski, str(p)])
        if rc != 0:
            raise RuntimeError(err or out)
        return json.loads(out.strip().splitlines()[-1])


def check_case(ski: str, name: str, source: str, expected_code: str) -> None:
    with tempfile.TemporaryDirectory() as td:
        bad = Path(td) / f"{name}.ski"
        bad.write_text(source, encoding="utf-8")
        rc, out, err = run([ski, "lint", "--format=json", str(bad)])
        if rc == 0:
            raise AssertionError(f"{name}: lint unexpectedly succeeded")
        payload = json.loads(out)
        diags = payload.get("diagnostics", [])
        if not diags:
            raise AssertionError(f"{name}: no diagnostics")
        cpp = normalize_cpp(diags[0])
        if cpp["code"] != expected_code:
            raise AssertionError(f"{name}: expected {expected_code}, got {cpp['code']}")
        # Schema smoke: std.syntax can represent the same diagnostic fields.
        ski_diag = normalize_ski(emit_ski_diag(
            ski, bad.name, source, cpp["severity"], cpp["code"], cpp["message"],
            cpp["span"]["startOffset"], max(cpp["span"]["endOffset"], cpp["span"]["startOffset"])))
        for k in ["severity", "code", "message", "span", "notes"]:
            if k not in ski_diag:
                raise AssertionError(f"{name}: ski diag missing {k}")
        for k in ["file", "startLine", "startCol", "endLine", "endCol", "startOffset", "endOffset"]:
            if k not in ski_diag["span"]:
                raise AssertionError(f"{name}: ski span missing {k}")
        # The harness is a schema/oracle bridge; message text may differ for
        # self-hosted frontends, but code/severity/span presence must match.
        if ski_diag["severity"] != cpp["severity"]:
            raise AssertionError(f"{name}: severity mismatch {ski_diag['severity']} != {cpp['severity']}")
    print(f"ok: {name}")


def main() -> int:
    ski = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "build-wsl-jit" / "ski")
    cases = [
        ("missing_semicolon", "let x = 1\n", "PAR0001"),
        ("unterminated_string", "let s = \"oops\n", "LEX0001"),
    ]
    for name, source, code in cases:
        check_case(ski, name, source, code)
    print(f"frontend diagnostics harness: {len(cases)} case(s) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())