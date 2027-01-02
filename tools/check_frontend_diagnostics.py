#!/usr/bin/env python3
"""P0 frontend MVP: diagnostics/token/parse oracle harness."""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from functools import partial
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_jobs(count: int) -> int:
    raw = os.environ.get("SKI_TEST_JOBS", "").strip()
    if raw:
        try:
            return max(1, int(raw))
        except ValueError:
            pass
    return max(1, min(count, 8, os.cpu_count() or 1))


def run_parallel(tasks: list) -> None:
    if not tasks:
        return
    jobs = test_jobs(len(tasks))
    if jobs <= 1 or len(tasks) == 1:
        for task in tasks:
            task()
        return
    failure = None
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = [pool.submit(task) for task in tasks]
        for future in as_completed(futures):
            error = future.exception()
            if error is not None:
                failure = error
                for pending in futures:
                    pending.cancel()
                break
    if failure is not None:
        raise failure


def run(cmd: list[str]) -> tuple[int, str, str]:
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    return p.returncode, p.stdout, p.stderr


def normalize_cpp_diag(diag: dict) -> dict:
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


def normalize_ski_diag(diag: dict) -> dict:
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


def check_diag_case(ski: str, name: str, source: str, expected_code: str) -> None:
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
        cpp = normalize_cpp_diag(diags[0])
        if cpp["code"] != expected_code:
            raise AssertionError(f"{name}: expected {expected_code}, got {cpp['code']}")
        ski_diag = normalize_ski_diag(emit_ski_diag(
            ski, bad.name, source, cpp["severity"], cpp["code"], cpp["message"],
            cpp["span"]["startOffset"], max(cpp["span"]["endOffset"], cpp["span"]["startOffset"])))
        for k in ["severity", "code", "message", "span", "notes"]:
            if k not in ski_diag:
                raise AssertionError(f"{name}: ski diag missing {k}")
        for k in ["file", "startLine", "startCol", "endLine", "endCol", "startOffset", "endOffset"]:
            if k not in ski_diag["span"]:
                raise AssertionError(f"{name}: ski span missing {k}")
        if ski_diag["severity"] != cpp["severity"]:
            raise AssertionError(f"{name}: severity mismatch")
    print(f"ok: diag {name}")


def normalize_token(tok: dict) -> dict:
    t = dict(tok)
    span = dict(t.get("span", {}))
    if "file" in span:
        span["file"] = Path(span["file"]).name
    t["span"] = span
    return t


def normalize_span_file(x):
    if isinstance(x, dict):
        if "file" in x and "startLine" in x:
            x["file"] = Path(x["file"]).name
        for v in x.values():
            normalize_span_file(v)
    elif isinstance(x, list):
        for v in x:
            normalize_span_file(v)
    return x


def check_token_case(ski: str, source_path: Path, expected_path: Path) -> None:
    rc, out, err = run([ski, str(ROOT / "tools" / "ski_frontend_seed_lex.ski"), str(source_path)])
    if rc != 0:
        raise AssertionError(f"token {source_path.name}: lexer failed\n{err or out}")
    actual = [normalize_token(t) for t in json.loads(out.strip().splitlines()[-1])]
    expected = [normalize_token(t) for t in json.loads(expected_path.read_text(encoding="utf-8"))]
    if actual != expected:
        raise AssertionError(f"token {source_path.name}: mismatch\nactual={json.dumps(actual, ensure_ascii=False)}\nexpected={json.dumps(expected, ensure_ascii=False)}")
    print(f"ok: token {source_path.name}")


def check_parse_case(ski: str, source_path: Path, expected_path: Path) -> None:
    rc, out, err = run([ski, str(ROOT / "tools" / "ski_frontend_seed_parse.ski"), str(source_path)])
    if rc != 0:
        raise AssertionError(f"parse {source_path.name}: parser failed\n{err or out}")
    actual = normalize_span_file(json.loads(out.strip().splitlines()[-1]))
    expected = normalize_span_file(json.loads(expected_path.read_text(encoding="utf-8")))
    if actual != expected:
        raise AssertionError(f"parse {source_path.name}: mismatch\nactual={json.dumps(actual, ensure_ascii=False)}\nexpected={json.dumps(expected, ensure_ascii=False)}")
    print(f"ok: parse {source_path.name}")


def check_typecheck_case(ski: str, source_path: Path, expected_path: Path) -> None:
    rc, out, err = run([ski, str(ROOT / "tools" / "ski_frontend_seed_typecheck.ski"), str(source_path)])
    if rc != 0:
        raise AssertionError(f"typecheck {source_path.name}: checker failed\n{err or out}")
    actual = normalize_span_file(json.loads(out.strip().splitlines()[-1]))
    expected = normalize_span_file(json.loads(expected_path.read_text(encoding="utf-8")))
    if actual != expected:
        raise AssertionError(f"typecheck {source_path.name}: mismatch\nactual={json.dumps(actual, ensure_ascii=False)}\nexpected={json.dumps(expected, ensure_ascii=False)}")
    print(f"ok: typecheck {source_path.name}")


def normalize_diff_diags_cpp(diags: list[dict]) -> list[dict]:
    out = []
    for d in diags:
        out.append({
            "severity": d["severity"],
            "code": d["code"],
            "message": d["message"],
            "line": d["line"],
            "column": d["column"],
        })
    return sorted(out, key=lambda item: (item["line"], item["message"], item["code"], item["severity"]))


def normalize_diff_diags_seed(diags: list[dict]) -> list[dict]:
    out = []
    for d in diags:
        span = d["span"]
        out.append({
            "severity": d["severity"],
            "code": d["code"],
            "message": d["message"],
            "line": span["endLine"],
            "startLine": span["startLine"],
            "startCol": span["startCol"],
            "endCol": span["endCol"],
        })
    return sorted(out, key=lambda item: (item["line"], item["message"], item["code"], item["severity"]))


def check_typecheck_diff_case(ski: str, source_path: Path) -> None:
    rc, out, err = run(
        [ski, "lint", "--typecheck=strict", "--format=json", str(source_path)])
    if rc not in (0, 1):
        raise AssertionError(f"diff {source_path.name}: cpp lint failed\n{err or out}")
    cpp = normalize_diff_diags_cpp(json.loads(out).get("diagnostics", []))
    rc, out, err = run([ski, str(ROOT / "tools" / "ski_frontend_seed_typecheck.ski"), str(source_path)])
    if rc != 0:
        raise AssertionError(f"diff {source_path.name}: seed checker failed\n{err or out}")
    seed = normalize_diff_diags_seed(json.loads(out.strip().splitlines()[-1]))
    if len(seed) != len(cpp):
        raise AssertionError(
            f"diff {source_path.name}: diagnostic count mismatch\n"
            f"cpp ={json.dumps(cpp, ensure_ascii=False)}\n"
            f"seed={json.dumps(seed, ensure_ascii=False)}")
    for cpp_diag, seed_diag in zip(cpp, seed):
        for key in ("severity", "code", "message", "line"):
            if cpp_diag[key] != seed_diag[key]:
                raise AssertionError(
                    f"diff {source_path.name}: {key} mismatch\n"
                    f"cpp ={json.dumps(cpp_diag, ensure_ascii=False)}\n"
                    f"seed={json.dumps(seed_diag, ensure_ascii=False)}")
        if not (seed_diag["startLine"] <= cpp_diag["line"] <= seed_diag["line"]):
            raise AssertionError(
                f"diff {source_path.name}: line outside span\n"
                f"cpp ={json.dumps(cpp_diag, ensure_ascii=False)}\n"
                f"seed={json.dumps(seed_diag, ensure_ascii=False)}")
        if seed_diag["startLine"] == seed_diag["line"]:
            if not (seed_diag["startCol"] <= cpp_diag["column"] <= seed_diag["endCol"]):
                raise AssertionError(
                    f"diff {source_path.name}: column outside span\n"
                    f"cpp ={json.dumps(cpp_diag, ensure_ascii=False)}\n"
                    f"seed={json.dumps(seed_diag, ensure_ascii=False)}")
    print(f"ok: diff {source_path.name}")


def check_warning_case(ski: str, name: str, source: str,
                       expected_code: str, expected_message: str) -> None:
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / f"{name}.ski"
        src.write_text(source, encoding="utf-8")
        rc, out, err = run([ski, str(src)])
        if rc != 0 or out != "1\n":
            raise AssertionError(
                f"warning {name}: cpp run failed rc={rc} out={out!r} err={err!r}")
        if expected_message not in err:
            raise AssertionError(
                f"warning {name}: cpp warning missing {expected_message!r}: {err!r}")
        rc, out, err = run(
            [ski, str(ROOT / "tools" / "ski_frontend_seed_typecheck.ski"),
             str(src)])
        if rc != 0:
            raise AssertionError(
                f"warning {name}: seed checker failed rc={rc}\n{err or out}")
        diags = json.loads(out.strip().splitlines()[-1])
        matched = any(
            d.get("severity") == "warning" and
            d.get("code") == expected_code and
            d.get("message") == expected_message
            for d in diags)
        if not matched:
            raise AssertionError(
                f"warning {name}: seed missing {expected_code} "
                f"{expected_message!r}: {diags}")
    print(f"ok: warning {name}")


def check_self_sources(ski: str, sources: list[Path]) -> None:
    rc, out, err = run(
        [ski, str(ROOT / "tools" / "ski_frontend_stage0.ski"),
         *[str(path) for path in sources]])
    if rc != 0 or out.strip().splitlines()[-1:] != ["[]"]:
        raise AssertionError(
            f"self-check failed: rc={rc}\n{out}\n{err}")
    print(f"ok: self-check {len(sources)} source(s)")


def main() -> int:
    ski = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "build-wsl-jit" / "ski")
    diag_cases = [
        ("missing_semicolon", "let x = 1\n", "PAR0001"),
        ("unterminated_string", "let s = \"oops\n", "LEX0001"),
    ]
    warning_cases = [
        ("unused_label",
         'func f() {\n'
         '  let x = 1;\n'
         '  unused: return x;\n'
         '}\n'
         'std.console.write_line(str(f()));\n',
         "GEN0001", "label unused is never used"),
    ]

    token_dir = ROOT / "tests" / "frontend_oracle" / "tokens"
    token_sources = sorted(token_dir.glob("*.ski"))
    for src in token_sources:
        expected = src.with_suffix(".json")
        if not expected.exists():
            raise AssertionError(f"missing expected JSON for {src.name}")

    parse_dir = ROOT / "tests" / "frontend_oracle" / "parse"
    parse_sources = sorted(parse_dir.glob("*.ski")) if parse_dir.exists() else []
    for src in parse_sources:
        expected = src.with_suffix(".json")
        if not expected.exists():
            raise AssertionError(f"missing expected JSON for {src.name}")

    typecheck_dir = ROOT / "tests" / "frontend_oracle" / "typecheck"
    typecheck_sources = sorted(typecheck_dir.glob("*.ski")) if typecheck_dir.exists() else []
    for src in typecheck_sources:
        expected = src.with_suffix(".json")
        if not expected.exists():
            raise AssertionError(f"missing expected JSON for {src.name}")

    diff_dir = ROOT / "tests" / "frontend_oracle" / "typecheck_diff"
    diff_sources = sorted(diff_dir.glob("*.ski")) if diff_dir.exists() else []

    self_sources = [
        ROOT / "tools" / "ski_frontend_stage0.ski",
        ROOT / "tools" / "seed_frontend" / "lexer.ski",
        ROOT / "tools" / "seed_frontend" / "parser.ski",
        ROOT / "tools" / "seed_frontend" / "typecheck.ski",
        ROOT / "tools" / "seed_frontend" / "bytecode.ski",
        ROOT / "tools" / "seed_frontend" / "codegen.ski",
        ROOT / "tools" / "seed_frontend" / "module.ski",
    ]

    tasks = []
    for name, source, code in diag_cases:
        tasks.append(partial(check_diag_case, ski, name, source, code))
    for name, source, code, message in warning_cases:
        tasks.append(partial(check_warning_case, ski, name, source, code,
                             message))
    for src in token_sources:
        tasks.append(partial(check_token_case, ski, src,
                             src.with_suffix(".json")))
    for src in parse_sources:
        tasks.append(partial(check_parse_case, ski, src,
                             src.with_suffix(".json")))
    for src in typecheck_sources:
        tasks.append(partial(check_typecheck_case, ski, src,
                             src.with_suffix(".json")))
    for src in diff_sources:
        tasks.append(partial(check_typecheck_diff_case, ski, src))
    tasks.append(partial(check_self_sources, ski, self_sources))
    run_parallel(tasks)

    print(f"frontend harness: {len(diag_cases)} diag, {len(warning_cases)} warning, {len(token_sources)} token, {len(parse_sources)} parse, {len(typecheck_sources)} typecheck, {len(diff_sources)} typecheck-diff, {len(self_sources)} self-source case(s) passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
