#!/usr/bin/env python3
"""Unit and CLI checks for backend/startup baseline tooling."""

import importlib.util
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools"


def load_tool(name):
    spec = importlib.util.spec_from_file_location(name, TOOLS / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


bench = load_tool("bench_backends")
startup = load_tool("startup_profile")
native_ipc = load_tool("bench_native_ipc")
bootstrap_frontend = load_tool("bench_bootstrap_frontend")
stage0_frontend = load_tool("bench_stage0_frontend")
stage1_frontend = load_tool("bench_stage1_frontend")
stage1_selfhost = load_tool("bench_stage1_selfhost")
opt_stats = load_tool("opt_stats_report")


def test_bench_compare():
    rows = [{
        "benchmark": "sample_bench",
        "vm_ms": 10.0,
        "vm_rss_mb": 20.0,
        "aot_build_ms": 100.0,
        "aot_image_bytes": 4096,
        "result": "42",
    }]
    payload = bench.baseline_payload(rows)
    assert payload["schema"] == bench.BASELINE_SCHEMA
    assert payload["benchmarks"]["sample_bench"]["vm_ms"] == 10.0

    failures, checked = bench.compare_baseline(rows, payload, 0.25)
    assert not failures, failures
    assert checked == 4, checked

    slower = [dict(rows[0], vm_ms=13.0)]
    failures, checked = bench.compare_baseline(slower, payload, 0.25)
    assert checked == 4
    assert any("vm_ms" in item and "exceeds" in item for item in failures), failures

    larger = [dict(rows[0], aot_image_bytes=6000)]
    failures, _ = bench.compare_baseline(larger, payload, 0.25)
    assert any("aot_image_bytes" in item for item in failures), failures

    changed = [dict(rows[0], result="43")]
    failures, _ = bench.compare_baseline(changed, payload, 0.25)
    assert any("result changed" in item for item in failures), failures

    # A subset run only compares the metrics that both sides recorded.
    subset = [{"benchmark": "sample_bench", "vm_ms": 10.0, "result": "42"}]
    failures, checked = bench.compare_baseline(subset, payload, 0.25)
    assert not failures, failures
    assert checked == 1, checked

    with tempfile.TemporaryDirectory() as raw:
        path = Path(raw) / "baseline.json"
        bench.write_baseline(path, rows)
        loaded = bench.load_baseline(path)
        assert loaded["benchmarks"]["sample_bench"]["result"] == "42"
        assert bench.baseline_has_rss(loaded)
        path.write_text('{"schema": 999, "benchmarks": {}}', encoding="utf-8")
        try:
            bench.load_baseline(path)
        except RuntimeError as exc:
            assert "schema" in str(exc)
        else:
            raise AssertionError("invalid baseline schema was accepted")

    for names in bench.SUITES.values():
        for name in names:
            script = ROOT / "benchmarks" / f"{name}.ski"
            assert script.exists(), script
    assert "frontend_lex_bench" in bench.SUITES["compiler"]
    assert "runtime_mixed_bench" in bench.SUITES["compiler"]
    assert "micro_global_bench" in bench.SUITES["micro"]
    for name in ("bench_compiler_baseline.json",
                 "bench_micro_baseline.json"):
        loaded = bench.load_baseline(ROOT / "benchmarks" / name)
        assert loaded["benchmarks"], name


def test_bootstrap_frontend_baseline():
    baseline = json.loads(
        (ROOT / "benchmarks" / "bench_bootstrap_frontend_baseline.json").read_text(
            encoding="utf-8"))
    assert baseline["schema"] == bootstrap_frontend.BASELINE_SCHEMA
    assert baseline["corpus"]["blocks"] > 0
    assert baseline["corpus"]["lines"] > 0
    assert baseline["corpus"]["bytes"] > 0
    for name in ("cpp_lex", "cpp_lint", "seed_lex", "seed_parse", "seed_typecheck"):
        assert name in baseline["benchmarks"], name
    assert baseline["benchmarks"]["seed_lex"]["aot_image_bytes"] > 0
    assert baseline["benchmarks"]["seed_typecheck"]["output_bytes"] > 0

    same = {"benchmarks": {
        name: dict(values)
        for name, values in baseline["benchmarks"].items()
    }}
    failures, checked = bootstrap_frontend.compare_baseline(
        same, baseline, 0.25)
    assert not failures, failures
    assert checked > 0

    slower = {"benchmarks": {
        "seed_lex": dict(baseline["benchmarks"]["seed_lex"], aot_ms=99999.0)
    }}
    failures, _ = bootstrap_frontend.compare_baseline(slower, baseline, 0.25)
    assert any("seed_lex/aot_ms" in item for item in failures), failures


def test_stage0_frontend_baseline():
    baseline = json.loads(
        (ROOT / "benchmarks" / "bench_stage0_frontend_baseline.json").read_text(
            encoding="utf-8"))
    assert baseline["schema"] == stage0_frontend.BASELINE_SCHEMA
    assert baseline["source"]["files"] >= 5
    assert baseline["source"]["lines"] > 0
    assert baseline["source"]["bytes"] > 0
    metrics = baseline["metrics"]
    for name in ("stage0_build_ms", "stage0_image_bytes",
                 "stage0_native_provider_bytes", "stage0_self_ms",
                 "stage0_self_rss_mb", "stage0_self_output_bytes",
                 "stage0_valid_ms", "stage0_valid_rss_mb"):
        assert metrics[name] > 0, name
    assert len(metrics["stage0_image_sha256"]) == 64

    same = {"metrics": dict(metrics)}
    failures, checked = stage0_frontend.compare_baseline(
        same["metrics"], baseline, 0.25)
    assert not failures, failures
    assert checked == 8, checked

    slower = {"metrics": dict(metrics, stage0_self_ms=99999.0)}
    failures, _ = stage0_frontend.compare_baseline(
        slower["metrics"], baseline, 0.25)
    assert any("stage0_self_ms" in item for item in failures), failures

    missing = {"metrics": dict(metrics)}
    del missing["metrics"]["stage0_native_provider_bytes"]
    failures, _ = stage0_frontend.compare_baseline(
        missing["metrics"], baseline, 0.25)
    assert any("stage0_native_provider_bytes" in item and "missing" in item
               for item in failures), failures

    changed = {"metrics": dict(metrics, stage0_image_sha256="0" * 64)}
    failures, _ = stage0_frontend.compare_baseline(
        changed["metrics"], baseline, 0.25)
    assert not failures, failures


def test_stage1_frontend_baseline():
    baseline = json.loads(
        (ROOT / "benchmarks" / "bench_stage1_frontend_baseline.json").read_text(
            encoding="utf-8"))
    assert baseline["schema"] == stage1_frontend.BASELINE_SCHEMA
    assert baseline["source"]["files"] >= 7
    assert baseline["source"]["lines"] > 0
    assert baseline["source"]["bytes"] > 0
    metrics = baseline["metrics"]
    for name in ("stage1_build_ms", "stage1_image_bytes",
                 "stage1_native_provider_bytes", "stage1_compile_ms",
                 "stage1_compile_rss_mb", "stage1_compile_output_bytes",
                 "stage1_generated_image_bytes", "stage1_run_ms",
                 "stage1_run_rss_mb", "stage1_run_output_bytes"):
        assert metrics[name] > 0, name
    assert len(metrics["stage1_image_sha256"]) == 64
    assert len(metrics["stage1_generated_image_sha256"]) == 64

    same = {"metrics": dict(metrics)}
    failures, checked = stage1_frontend.compare_baseline(
        same["metrics"], baseline, 0.25)
    assert not failures, failures
    assert checked == 10, checked

    slower = {"metrics": dict(metrics, stage1_compile_ms=99999.0)}
    failures, _ = stage1_frontend.compare_baseline(
        slower["metrics"], baseline, 0.25)
    assert any("stage1_compile_ms" in item for item in failures), failures

    missing = {"metrics": dict(metrics)}
    del missing["metrics"]["stage1_generated_image_bytes"]
    failures, _ = stage1_frontend.compare_baseline(
        missing["metrics"], baseline, 0.25)
    assert any("stage1_generated_image_bytes" in item and "missing" in item
               for item in failures), failures

    changed = {"metrics": dict(metrics,
                               stage1_generated_image_sha256="0" * 64)}
    failures, _ = stage1_frontend.compare_baseline(
        changed["metrics"], baseline, 0.25)
    assert not failures, failures


def test_stage1_selfhost_baseline():
    baseline = json.loads(
        (ROOT / "benchmarks" / "bench_stage1_selfhost_baseline.json").read_text(
            encoding="utf-8"))
    assert baseline["schema"] == stage1_selfhost.BASELINE_SCHEMA
    assert baseline["source"]["files"] >= 7
    assert baseline["source"]["lines"] > 0
    assert baseline["source"]["bytes"] > 0
    metrics = baseline["metrics"]
    for name in ("stage1_to_stage2_ms", "stage1_to_stage2_rss_mb",
                 "stage2_to_stage3_ms", "stage2_to_stage3_rss_mb",
                 "stage2_image_bytes", "stage3_image_bytes",
                 "stage2_modules", "fixed_point"):
        assert metrics[name] > 0, name
    assert metrics["stage2_image_bytes"] == metrics["stage3_image_bytes"]
    assert len(metrics["stage2_image_sha256"]) == 64
    assert metrics["stage2_image_sha256"] == metrics["stage3_image_sha256"]

    same = {"metrics": dict(metrics)}
    failures, checked = stage1_selfhost.compare_baseline(
        same["metrics"], baseline, 0.25)
    assert not failures, failures
    assert checked == 8, checked

    slower = {"metrics": dict(metrics, stage2_to_stage3_ms=99999.0)}
    failures, _ = stage1_selfhost.compare_baseline(
        slower["metrics"], baseline, 0.25)
    assert any("stage2_to_stage3_ms" in item for item in failures), failures

    missing = {"metrics": dict(metrics)}
    del missing["metrics"]["stage2_image_bytes"]
    failures, _ = stage1_selfhost.compare_baseline(
        missing["metrics"], baseline, 0.25)
    assert any("stage2_image_bytes" in item and "missing" in item
               for item in failures), failures

    changed = {"metrics": dict(metrics, stage2_image_sha256="0" * 64)}
    failures, _ = stage1_selfhost.compare_baseline(
        changed["metrics"], baseline, 0.25)
    assert not failures, failures


def test_native_ipc_compare():
    metrics = {
        "result": "ok",
        "entry_bytes": 298,
        "image_bytes": 71085,
        "aot_build_ms": 130.0,
        "worker_start_ms": 6.0,
        "first_call_ms": 7.5,
        "repeat_p50_ms": 0.8,
        "repeat_p95_ms": 1.0,
        "worker_rss_mb": 23.0,
    }
    payload = native_ipc.baseline_payload(metrics)
    assert payload["schema"] == native_ipc.BASELINE_SCHEMA
    assert payload["metrics"]["entry_bytes"] == 298

    failures, checked = native_ipc.compare_baseline(metrics, payload, 0.25)
    assert not failures, failures
    assert checked == 8, checked

    slower = dict(metrics, repeat_p95_ms=1.5)
    failures, _ = native_ipc.compare_baseline(slower, payload, 0.25)
    assert any("repeat_p95_ms" in item and "exceeds" in item
               for item in failures), failures

    changed = dict(metrics, result="bad")
    failures, _ = native_ipc.compare_baseline(changed, payload, 0.25)
    assert any("result changed" in item for item in failures), failures

    with tempfile.TemporaryDirectory() as raw:
        path = Path(raw) / "native_ipc.json"
        native_ipc.write_baseline(path, metrics)
        loaded = native_ipc.load_baseline(path)
        assert loaded["metrics"]["entry_bytes"] == 298
        path.write_text('{"schema": 999, "metrics": {}}', encoding="utf-8")
        try:
            native_ipc.load_baseline(path)
        except RuntimeError as exc:
            assert "schema" in str(exc)
        else:
            raise AssertionError("invalid native ipc baseline schema accepted")
    committed = native_ipc.load_baseline(
        ROOT / "benchmarks" / "bench_native_ipc_baseline.json")
    assert committed["metrics"]["entry_bytes"] > 0


def startup_result(wall, total=1.0, imports=0.0, eval_rest=0.05):
    return {
        "wall": wall,
        "total": total,
        "imports": imports,
        "phases": {"parse_eval": imports + eval_rest},
        "spans": {"std_namespace": 0.3},
        "last_spans": [],
    }


def test_startup_compare():
    collected = {
        "default": {
            "empty": startup_result(6.0),
            "import web": startup_result(20.0, total=13.0,
                                         imports=11.0, eval_rest=0.0),
        },
    }
    payload = startup.baseline_payload(collected)
    assert payload["schema"] == startup.BASELINE_SCHEMA
    failures, checked = startup.compare_baseline(
        collected, payload, 0.5, 2.0)
    assert not failures, failures
    assert checked == 10, checked

    # Tiny startup values get the absolute floor so scheduler noise is not
    # treated as a regression.
    noisy = {"default": {"empty": startup_result(9.0)}}
    failures, _ = startup.compare_baseline(noisy, payload, 0.5, 2.0)
    assert not failures, failures

    slow = {"default": {"empty": startup_result(50.0)}}
    failures, _ = startup.compare_baseline(slow, payload, 0.5, 2.0)
    assert any("wall_ms" in item and "exceeds" in item for item in failures), failures

    with tempfile.TemporaryDirectory() as raw:
        path = Path(raw) / "startup.json"
        path.write_text(json.dumps(payload), encoding="utf-8")
        loaded = startup.load_baseline(path)
        assert loaded["results"]["default"]["empty"]["total_ms"] == 1.0
        path.write_text('{"schema": 999, "results": {}}', encoding="utf-8")
        try:
            startup.load_baseline(path)
        except RuntimeError as exc:
            assert "schema" in str(exc)
        else:
            raise AssertionError("invalid startup baseline accepted")


def run(command, expect=0):
    proc = subprocess.run(
        [str(part) for part in command],
        text=True, encoding="utf-8", errors="replace",
        capture_output=True, timeout=120)
    if proc.returncode != expect:
        raise AssertionError(
            f"command {command!r} returned {proc.returncode}, "
            f"expected {expect}\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
    return proc


def test_opt_stats_baseline():
    baseline = json.loads(
        (ROOT / "benchmarks" / "opt_stats_baseline.json").read_text(
            encoding="utf-8"))
    assert baseline["schema"] == opt_stats.SCHEMA
    assert baseline["backend"] == "vm"
    assert baseline["jit"] is False
    assert baseline["benchmarks"], "empty optimization baseline"
    for name in opt_stats.DEFAULT_BENCHMARKS:
        assert name in baseline["benchmarks"], name
        metrics = baseline["benchmarks"][name]
        assert metrics["infer_total"] > 0, name
        assert metrics["facts"]["total"] > 0, name
        assert metrics["ir_types"]["units"]["total"] > 0, name
        assert metrics["ir_types"]["instructions"]["analyzed"] > 0, name
        assert metrics["ir_types"]["operand_facts"]["exact"] > 0, name
        assert metrics["ir_units"]["functions"] > 0, name
        assert 0.0 <= metrics["infer_concrete_ratio"] <= 1.0, name
        assert 0.0 <= metrics["eligible_function_ratio"] <= 1.0, name
        assert isinstance(metrics["scalar_fallback"], dict), name

    sample = """\
[type-stats] infer total=10 concrete=7 any=3 union=0 typevar=0 nullable=0 other=0
[type-stats] bindings total=2 annotated=1 inferred=1 implicit-any=0
[type-stats] facts total=4 proven=3 hint=1
[type-stats] returns total=1 concrete=1 any=0 union=0 typevar=0 nullable=0 other=0
[type-stats] generic-calls total=0 concrete=0 any=0 union=0 typevar=0 nullable=0 other=0
[type-stats] narrowing include=1 exclude=1 changed=0
[type-stats] infer-by-kind call=2 add=1
[type-stats] any-by-kind call=3
[ir-types] units total=1 complete=1 incomplete=0
[ir-types] instructions total=3 analyzed=3 scalar-valid-ops=2
[ir-types] operand-facts exact=2 dynamic=1 unknown=0
[ir-types] fallback none
[ir-stats] units total=2 top-level=1 functions=1
[ir-stats] functions scalar-eligible=1 ineligible=0
[ir-stats] instructions total=8 scalar-eligible=8
[ir-stats] slots total=1 scalar-typed=1
[ir-stats] scalar-ops total=8 typed=7
[ir-stats] scalar-fallback none
"""
    summary = opt_stats.summarize(opt_stats.parse_stats(sample))
    assert summary["infer_total"] == 10, summary
    assert summary["infer_concrete_ratio"] == 0.7, summary
    assert summary["eligible_function_ratio"] == 1.0, summary
    assert summary["facts"] == {"total": 4, "proven": 3, "hint": 1}, summary
    assert summary["any_by_kind"] == {"call": 3}, summary
    assert summary["ir_types"]["units"]["complete"] == 1, summary


def test_bench_cli(binary):
    with tempfile.TemporaryDirectory() as raw:
        baseline = Path(raw) / "bench.json"
        common = [sys.executable, TOOLS / "bench_backends.py",
                  "--bin", binary, "--benchmarks", "scalar_call_bench",
                  "--backends", "vm", "--repeats", "1"]
        run(common + ["--write-baseline", baseline, "--check"])
        data = json.loads(baseline.read_text(encoding="utf-8"))
        row = data["benchmarks"]["scalar_call_bench"]
        assert row["result"] == "832040", row
        assert row["vm_ms"] > 0 and row["vm_rss_mb"] > 0
        run(common + ["--baseline", baseline, "--max-regression", "10",
                      "--check"])

        row["vm_ms"] = 0.000001
        baseline.write_text(json.dumps(data), encoding="utf-8")
        proc = run(common + ["--baseline", baseline, "--max-regression", "0",
                             "--check"], expect=1)
        assert "exceeds" in proc.stderr, proc.stderr


def test_startup_cli(binary):
    with tempfile.TemporaryDirectory() as raw:
        baseline = Path(raw) / "startup.json"
        common = [sys.executable, TOOLS / "startup_profile.py",
                  "--bin", binary, "--runs", "1"]
        run(common + ["--write-baseline", baseline])
        data = json.loads(baseline.read_text(encoding="utf-8"))
        assert data["results"]["default"]["empty"]["wall_ms"] > 0
        run(common + ["--baseline", baseline, "--max-regression", "100",
                      "--floor-ms", "1000"])

        for variant in data["results"].values():
            for metrics in variant.values():
                for key in metrics:
                    metrics[key] = 0.000001
        baseline.write_text(json.dumps(data), encoding="utf-8")
        proc = run(common + ["--baseline", baseline, "--max-regression", "0",
                             "--floor-ms", "0"], expect=1)
        assert "exceeds" in proc.stderr, proc.stderr


def main():
    test_bench_compare()
    test_bootstrap_frontend_baseline()
    test_stage0_frontend_baseline()
    test_stage1_frontend_baseline()
    test_stage1_selfhost_baseline()
    test_native_ipc_compare()
    test_startup_compare()
    test_opt_stats_baseline()
    if len(sys.argv) > 1:
        binary = str(Path(sys.argv[1]).resolve())
        test_bench_cli(binary)
        test_startup_cli(binary)
    print("perf baseline tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
