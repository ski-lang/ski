#!/usr/bin/env python3
"""Regression tests for the native-AOT strict scanner gate."""

import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCANNER = os.path.join(ROOT, "tools", "native_strict_scan.py")
BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1
                      else os.path.join(ROOT, "build", "ski"))


def load_scanner():
    spec = importlib.util.spec_from_file_location("native_strict_scan",
                                                  SCANNER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check_gate_rules(scanner):
    assert scanner.compute_gate_failures({}, {}, [], [], [], False) == []
    assert scanner.compute_gate_failures({}, {}, [], [], [], True) == []

    assert scanner.compute_gate_failures(
        {"p": {}}, {}, [], [], [], True)
    assert scanner.compute_gate_failures(
        {}, {"p": {}}, [], [], [], True)
    assert scanner.compute_gate_failures(
        {}, {}, [{"file": "bad.ski"}], [], [], True)
    assert scanner.compute_gate_failures(
        {}, {}, [], [{"file": "bad.ski"}], [], True)
    skipped = [{"file": "skip.ski", "reason": "missing env"}]
    assert scanner.compute_gate_failures(
        {}, {}, [], [], skipped, False)
    assert scanner.compute_gate_failures(
        {}, {}, [], [], skipped, True) == []


def run_scan(script, *, allow_env_skip=False, env_updates=None):
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "report.json")
        args = [sys.executable, SCANNER, "--serial", "--bin", BIN,
                "--out", out]
        if allow_env_skip:
            args.append("--allow-env-skip")
        args.append(script)
        env = os.environ.copy()
        env.pop("SKI_TEST_SCAN_UNIT_DSN", None)
        if env_updates:
            env.update(env_updates)
        proc = subprocess.run(
            args,
            text=True,
            encoding="utf-8",
            capture_output=True,
            env=env,
            timeout=120,
        )
        with open(out, "r", encoding="utf-8") as handle:
            report = json.load(handle)
        return proc, report


def check_cli_classification():
    if not all(shutil.which(tool) for tool in ("opt", "llc", "ld.lld")):
        return
    with tempfile.TemporaryDirectory() as tmp:
        skip_script = os.path.join(tmp, "skip.ski")
        with open(skip_script, "w", encoding="utf-8") as handle:
            handle.write(
                "import std;\n"
                'let v = std.env.get("SKI_TEST_SCAN_UNIT_DSN", "");\n'
                'if (v == "") {\n'
                '  std.console.write_line("skip: SKI_TEST_SCAN_UNIT_DSN '
                'is required");\n'
                "  std.sys.exit(0);\n"
                "}\n"
                'std.console.write_line("ok: 1 case(s), 0 skipped");\n'
            )
        ok_script = os.path.join(tmp, "ok.ski")
        with open(ok_script, "w", encoding="utf-8") as handle:
            handle.write(
                "import std;\n"
                'std.console.write_line("ok: 1 case(s), 0 skipped");\n'
            )
        fail_script = os.path.join(tmp, "fail.ski")
        with open(fail_script, "w", encoding="utf-8") as handle:
            handle.write(
                "import std;\n"
                'std.error.fail!("scan probe boom");\n'
            )
        broken_script = os.path.join(tmp, "broken.ski")
        with open(broken_script, "w", encoding="utf-8") as handle:
            handle.write("let x = ;\n")

        proc, report = run_scan(skip_script)
        assert proc.returncode == 1, (proc.returncode, proc.stdout,
                                      proc.stderr)
        assert report["gate_passed"] is False
        assert report["status_counts"] == {"skipped_env": 1}
        assert report["skipped_runs"][0]["reason"] == (
            "SKI_TEST_SCAN_UNIT_DSN is required")
        assert any("env-skipped" in failure
                   for failure in report["gate_failures"])

        proc, report = run_scan(skip_script, allow_env_skip=True)
        assert proc.returncode == 0, (proc.returncode, proc.stdout,
                                      proc.stderr)
        assert report["gate_passed"] is True
        assert report["gate_failures"] == []
        assert report["status_counts"] == {"skipped_env": 1}

        proc, report = run_scan(
            skip_script,
            env_updates={"SKI_TEST_SCAN_UNIT_DSN": "1"},
        )
        assert proc.returncode == 0, (proc.returncode, proc.stdout,
                                      proc.stderr)
        assert report["gate_passed"] is True
        assert report["status_counts"] == {"ok": 1}

        proc, report = run_scan(ok_script)
        assert proc.returncode == 0, (proc.returncode, proc.stdout,
                                      proc.stderr)
        assert report["gate_passed"] is True
        assert report["status_counts"] == {"ok": 1}

        proc, report = run_scan(fail_script)
        assert proc.returncode == 1, (proc.returncode, proc.stdout,
                                      proc.stderr)
        assert report["gate_passed"] is False
        assert report["status_counts"] == {"runtime_failed": 1}
        assert report["runtime_failures"]
        assert any("runtime failure" in failure
                   for failure in report["gate_failures"])

        proc, report = run_scan(broken_script)
        assert proc.returncode == 1, (proc.returncode, proc.stdout,
                                      proc.stderr)
        assert report["gate_passed"] is False
        assert report["status_counts"] == {"build_failed": 1}
        assert report["build_failures"]
        assert any("build failure" in failure
                   for failure in report["gate_failures"])


def main():
    scanner = load_scanner()
    check_gate_rules(scanner)
    check_cli_classification()
    print("ok: native strict scanner tests")
    return 0


if __name__ == "__main__":
    sys.exit(main())
