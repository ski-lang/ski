#!/usr/bin/env python3
"""Scan Ski scripts for native-AOT fallbacks.

Every corpus entry is built into a native image with SKI_AOT_DEBUG=1 (to
capture Protos the lowering rejects) and then run with SKI_AOT_STRICT=report
(to log every Proto that still executes in the VM while the native provider
is active).  Results are aggregated per corpus file and per Proto/reason.
"""

import argparse
import glob
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
import fnmatch

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SKIP_RE = re.compile(r"^\[aot\] skip (.*?): (.*)$")
STRICT_RE = re.compile(r"^\[aot-strict\] (.+?) executed by the VM$")
RUNTIME_ERROR_RE = re.compile(r"runtime error: (.*)$")


def platform_tag():
    if os.name == "nt":
        os_name = "windows"
    elif sys.platform == "darwin":
        os_name = "macos"
    elif sys.platform.startswith("linux"):
        os_name = "linux"
    elif sys.platform.startswith("freebsd"):
        os_name = "freebsd"
    elif sys.platform.startswith("openbsd"):
        os_name = "openbsd"
    elif sys.platform.startswith("netbsd"):
        os_name = "netbsd"
    else:
        os_name = "other"
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64"):
        arch = "x86_64"
    elif machine in ("aarch64", "arm64"):
        arch = "arm64"
    elif machine in ("i386", "i486", "i586", "i686", "x86"):
        arch = "x86"
    else:
        arch = "unknown"
    return os_name + "-" + arch
ENV_SKIP_RE = re.compile(r"^skip:\s*(.*)$", re.MULTILINE)


def base_env():
    env = dict(os.environ)
    env["SKI_VM"] = "1"
    env["SKI_JIT"] = "0"
    package_path = env.get("SKI_PACKAGE_PATH", "")
    extra = os.pathsep.join(
        [os.path.join(ROOT, "extras"), os.path.join(ROOT, "examples")]
    )
    env["SKI_PACKAGE_PATH"] = (
        extra + (os.pathsep + package_path if package_path else "")
    )
    return env


def collect_corpus(patterns):
    files = []
    for pattern in patterns:
        matches = sorted(glob.glob(pattern, recursive=True))
        if not matches and os.path.isfile(pattern):
            matches = [pattern]
        for path in matches:
            if os.path.isfile(path) and path.endswith(".ski"):
                files.append(os.path.abspath(path))
    seen = set()
    unique = []
    for path in files:
        if path in seen:
            continue
        seen.add(path)
        unique.append(path)
    return unique


def compute_gate_failures(skip_protos, runtime_fallbacks, build_failures,
                          runtime_failures, skipped_runs, allow_env_skip):
    failures = []
    if skip_protos:
        failures.append(
            f"{len(skip_protos)} statically skipped Proto(s)"
        )
    if runtime_fallbacks:
        failures.append(
            f"{len(runtime_fallbacks)} runtime fallback Proto(s)"
        )
    if build_failures:
        failures.append(f"{len(build_failures)} build failure(s)")
    if runtime_failures:
        failures.append(f"{len(runtime_failures)} runtime failure(s)")
    if skipped_runs and not allow_env_skip:
        failures.append(
            f"{len(skipped_runs)} env-skipped script(s) "
            "(use --allow-env-skip to permit them)"
        )
    return failures


def scan_one(
    binary, source, timeout, keep_images, image_dir, temp_root, work_env
):
    try:
        rel = os.path.relpath(source, ROOT)
    except ValueError:
        rel = os.path.abspath(source)
    task_tmp = tempfile.mkdtemp(prefix="scan-", dir=temp_root)
    result = {
        "file": rel,
        "status": "ok",
        "build_status": "ok",
        "run_rc": None,
        "skips": [],
        "fallbacks": [],
        "runtime_error": None,
        "skip_reason": None,
        "build_error": None,
        "stdout": "",
        "stderr_tail": "",
    }
    safe_rel = rel.replace(os.sep, "__").replace(":", "_").replace("/", "__")
    image_path = os.path.join(
        image_dir,
        safe_rel + "-" + platform_tag() + ".skim",
    )
    task_env = dict(work_env)
    task_env["TMPDIR"] = task_tmp
    build_env = dict(task_env)
    build_env["SKI_AOT_DEBUG"] = "1"
    try:
        try:
            build = subprocess.run(
                [binary, "image", "build", source, "-o", image_path,
                 "--level=native"],
                cwd=ROOT,
                env=build_env,
                text=True,
                encoding="utf-8",
                errors="replace",
                capture_output=True,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            result["status"] = "build_timeout"
            result["build_status"] = "timeout"
            return result
        for line in build.stderr.splitlines():
            match = SKIP_RE.match(line)
            if match:
                result["skips"].append(
                    {"proto": match.group(1), "reason": match.group(2)}
                )
        if build.returncode != 0:
            result["status"] = "build_failed"
            result["build_status"] = "failed"
            tail = "\n".join(build.stderr.splitlines()[-8:])
            result["build_error"] = tail
            result["stderr_tail"] = tail
            return result

        run_env = dict(task_env)
        run_env["SKI_AOT_STRICT"] = "report"
        try:
            run = subprocess.run(
                [binary, "image", "run", image_path],
                cwd=ROOT,
                env=run_env,
                text=True,
                encoding="utf-8",
                errors="replace",
                capture_output=True,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            result["status"] = "run_timeout"
            result["run_rc"] = None
            return result
        result["run_rc"] = run.returncode
        result["stdout"] = run.stdout[-2000:]
        lines = run.stderr.splitlines()
        for line in lines:
            match = STRICT_RE.match(line)
            if match:
                result["fallbacks"].append(match.group(1))
        for line in lines:
            match = RUNTIME_ERROR_RE.search(line)
            if match:
                result["runtime_error"] = match.group(1)
                break
        skip_match = (
            ENV_SKIP_RE.search(run.stdout)
            if run.returncode == 0 and result["runtime_error"] is None
            else None
        )
        if skip_match:
            result["status"] = "skipped_env"
            result["skip_reason"] = skip_match.group(1).strip()
        elif run.returncode != 0 or result["runtime_error"] is not None:
            result["status"] = "runtime_failed"
            result["stderr_tail"] = "\n".join(lines[-12:])
        elif "ok: " not in run.stdout and os.path.basename(source) not in {
            "ipc_shared.ski",
        }:
            result["status"] = "no_ok_marker"
            result["stderr_tail"] = "\n".join(lines[-12:])
        return result
    finally:
        if not keep_images:
            try:
                os.remove(image_path)
            except OSError:
                pass
        shutil.rmtree(task_tmp, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "paths",
        nargs="*",
        default=[os.path.join(ROOT, "tests", "ski", "*.ski")],
        help="script files or glob patterns (default: tests/ski/*.ski)",
    )
    parser.add_argument(
        "--bin",
        default=os.path.join(ROOT, "build", "ski"),
        help="ski executable (default: build/ski)",
    )
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=180.0)
    parser.add_argument(
        "--out",
        default=os.path.join(ROOT, "build", "native_strict_scan.json"),
        help="JSON report path",
    )
    parser.add_argument("--keep-images", action="store_true")
    parser.add_argument(
        "--serial",
        action="store_true",
        help="run corpus entries one at a time",
    )
    parser.add_argument(
        "--allow-env-skip",
        action="store_true",
        help=(
            "allow scripts that explicitly skip because an external test "
            "environment is missing; failures, static lowering skips and "
            "runtime fallbacks still fail the scan"
        ),
    )
    parser.add_argument(
        "--exclude",
        action="append",
        default=[],
        help="file, basename, or glob pattern to exclude (may be repeated)",
    )
    args = parser.parse_args()

    binary = os.path.abspath(args.bin)
    corpus = collect_corpus(args.paths)
    if args.exclude:
        excludes = args.exclude
        filtered = []
        for path in corpus:
            base = os.path.basename(path)
            norm = os.path.normpath(path)
            excluded = False
            for ex in excludes:
                ex_norm = os.path.normpath(ex)
                ex_base = os.path.basename(ex_norm)
                if (path == ex or base == ex or norm == ex_norm or
                    norm.endswith(os.sep + ex_norm) or base == ex_base or
                    fnmatch.fnmatch(path, ex) or fnmatch.fnmatch(base, ex) or
                    fnmatch.fnmatch(norm, ex_norm)):
                    excluded = True
                    break
            if excluded:
                continue
            filtered.append(path)
        corpus = filtered
    if not corpus:
        print("no .ski files matched", file=sys.stderr)
        return 2

    work_env = base_env()
    image_dir = tempfile.mkdtemp(prefix="ski-strict-scan-")
    temp_root = tempfile.mkdtemp(prefix="ski-strict-tmp-")
    results = []
    started = time.time()
    try:
        if args.serial or args.jobs <= 1:
            for source in corpus:
                result = scan_one(
                    binary,
                    source,
                    args.timeout,
                    args.keep_images,
                    image_dir,
                    temp_root,
                    work_env,
                )
                results.append(result)
                print(
                    f"{result['status']:<15} {result['file']}",
                    flush=True,
                )
        else:
            with ThreadPoolExecutor(max_workers=args.jobs) as pool:
                futures = [
                    pool.submit(
                        scan_one,
                        binary,
                        source,
                        args.timeout,
                        args.keep_images,
                        image_dir,
                        temp_root,
                        work_env,
                    )
                    for source in corpus
                ]
                for future in futures:
                    result = future.result()
                    results.append(result)
                    print(
                        f"{result['status']:<15} {result['file']}",
                        flush=True,
                    )
    finally:
        shutil.rmtree(temp_root, ignore_errors=True)
        if not args.keep_images:
            shutil.rmtree(image_dir, ignore_errors=True)

    results.sort(key=lambda item: item["file"])
    skip_counts = Counter()
    skip_reasons = defaultdict(Counter)
    skip_files = defaultdict(set)
    reason_counts = Counter()
    reason_protos = defaultdict(set)
    fallback_counts = Counter()
    fallback_files = defaultdict(set)
    fallback_not_skipped_counts = Counter()
    fallback_not_skipped_files = defaultdict(set)
    status_counts = Counter()
    runtime_failures = []
    build_failures = []
    skipped_runs = []
    for result in results:
        status_counts[result["status"]] += 1
        skipped_keys = set()
        for skip in result["skips"]:
            key = skip["proto"]
            skipped_keys.add(key)
            skip_counts[key] += 1
            skip_reasons[key][skip["reason"]] += 1
            skip_files[key].add(result["file"])
            reason_counts[skip["reason"]] += 1
            reason_protos[skip["reason"]].add(key)
        for proto in sorted(set(result["fallbacks"])):
            fallback_counts[proto] += 1
            fallback_files[proto].add(result["file"])
            if proto not in skipped_keys:
                fallback_not_skipped_counts[proto] += 1
                fallback_not_skipped_files[proto].add(result["file"])
        if result["status"] in ("build_failed", "build_timeout"):
            build_failures.append(result)
        elif result["status"] == "skipped_env":
            skipped_runs.append(
                {"file": result["file"], "reason": result["skip_reason"]}
            )
        elif result["status"] not in ("ok",):
            runtime_failures.append(result)

    report = {
        "binary": binary,
        "corpus_count": len(corpus),
        "elapsed_seconds": round(time.time() - started, 2),
        "status_counts": dict(status_counts),
        "skip_reasons": {
            reason: {
                "occurrences": reason_counts[reason],
                "distinct_protos": len(reason_protos[reason]),
            }
            for reason in sorted(
                reason_counts,
                key=lambda key: (-reason_counts[key], key),
            )
        },
        "skip_protos": {
            proto: {
                "count": skip_counts[proto],
                "reasons": dict(skip_reasons[proto]),
                "files": sorted(skip_files[proto]),
            }
            for proto in sorted(
                skip_counts,
                key=lambda key: (-skip_counts[key], key),
            )
        },
        "runtime_fallbacks": {
            proto: {
                "files": len(fallback_files[proto]),
                "statically_skipped": proto not in fallback_not_skipped_counts,
                "files_list": sorted(fallback_files[proto]),
            }
            for proto in sorted(
                fallback_counts,
                key=lambda key: (-fallback_counts[key], key),
            )
        },
        "runtime_fallbacks_not_skipped": {
            proto: {
                "files": len(fallback_not_skipped_files[proto]),
                "files_list": sorted(fallback_not_skipped_files[proto]),
            }
            for proto in sorted(
                fallback_not_skipped_counts,
                key=lambda key: (-fallback_not_skipped_counts[key], key),
            )
        },
        "build_failures": build_failures,
        "runtime_failures": runtime_failures,
        "skipped_runs": skipped_runs,
        "results": results,
    }
    gate_failures = compute_gate_failures(
        skip_counts,
        fallback_counts,
        build_failures,
        runtime_failures,
        skipped_runs,
        args.allow_env_skip,
    )
    report["gate_passed"] = not gate_failures
    report["gate_failures"] = gate_failures
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as handle:
        json.dump(report, handle, indent=2, ensure_ascii=False)
        handle.write("\n")

    print()
    print(f"corpus: {len(corpus)} scripts in {report['elapsed_seconds']}s")
    print("status:", dict(status_counts))
    print(
        f"static skips: {len(skip_counts)} distinct Protos, "
        f"{sum(skip_counts.values())} occurrences"
    )
    for reason, count in reason_counts.most_common():
        print(
            f"  {count:>5}  {reason} "
            f"({len(reason_protos[reason])} distinct Protos)"
        )
    print("  top skipped Protos:")
    for proto, count in skip_counts.most_common(20):
        reason = ", ".join(
            f"{text} x{n}" for text, n in skip_reasons[proto].most_common()
        )
        print(f"    {count:>5}  {proto}: {reason}")
    print(
        f"runtime fallbacks: {len(fallback_counts)} distinct Protos "
        f"({len(fallback_not_skipped_counts)} not statically skipped)"
    )
    print("  not statically skipped:")
    for proto, count in fallback_not_skipped_counts.most_common(50):
        print(f"    {count:>5}  {proto}")
    if build_failures:
        print(f"build failures: {len(build_failures)}")
        for result in build_failures:
            lines = (result["build_error"] or "").splitlines()
            message = lines[-1] if lines else result["status"]
            print(f"  {result['file']}: {message}")
    if skipped_runs:
        print(f"skipped env runs: {len(skipped_runs)}")
        for item in skipped_runs:
            print(f"  {item['file']}: {item['reason']}")
    if runtime_failures:
        print(f"runtime/non-ok runs: {len(runtime_failures)}")
        for result in runtime_failures:
            if result["run_rc"] is not None and result["run_rc"] < 0:
                detail = f"signal {-result['run_rc']}"
            else:
                detail = result["runtime_error"] or result["status"]
            print(
                f"  {result['file']} rc={result['run_rc']}: {detail}"
            )
    if gate_failures:
        print("strict scan failed:")
        for failure in gate_failures:
            print(f"  {failure}")
    else:
        print("strict scan passed")
    print(f"report: {args.out}")
    return 0 if not gate_failures else 1


if __name__ == "__main__":
    sys.exit(main())
