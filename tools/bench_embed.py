#!/usr/bin/env python3
"""Measure embedded bytecode/native artifact size and cold-start entry time.

Builds a small application image, standalone SDKs at bytecode and native AOT
levels, compiles the minimal C host against each SDK, and measures process
startup plus the first embedded entry call.  It also records the existing
`.skim` image size/CLI startup baseline and verifies that native embedded
libraries do not create `provider.*` temp files or contain dynamic provider
loader strings.
"""

import argparse
import json
import os
import platform
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCHEMA = 1


def platform_tag():
    if sys.platform.startswith("win"):
        return "windows-x86_64"
    if sys.platform == "darwin":
        machine = platform.machine().lower()
        return "macos-" + ("arm64" if machine in ("arm64", "aarch64")
                           else "x86_64")
    machine = platform.machine().lower()
    return "linux-" + ("arm64" if machine in ("aarch64", "arm64")
                       else "x86_64")


TAG = platform_tag()


def run(args, cwd=None, env=None, timeout=300):
    proc = subprocess.run([str(a) for a in args], cwd=cwd, env=env, text=True,
                          encoding="utf-8", errors="replace",
                          capture_output=True, timeout=timeout)
    if proc.returncode != 0:
        raise RuntimeError(
            f"command failed ({proc.returncode}): "
            f"{' '.join(str(a) for a in args)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
    return proc


def tree_bytes(path):
    if path.is_file():
        return path.stat().st_size
    total = 0
    for base, dirs, files in os.walk(path):
        for filename in files:
            total += (Path(base) / filename).stat().st_size
    return total


def library_path(sdk, product):
    if sys.platform.startswith("win"):
        return sdk / "bin" / f"{product}-{TAG}.dll"
    if sys.platform == "darwin":
        return sdk / "lib" / f"lib{product}-{TAG}.dylib"
    return sdk / "lib" / f"lib{product}-{TAG}.so"


def host_env(sdk_dir, provider_dir):
    provider_dir.mkdir(parents=True, exist_ok=True)
    if sys.platform.startswith("win"):
        return {
            "PATH": str(sdk_dir / "bin") +
                    r";C:\Windows\System32;C:\Windows",
            "SYSTEMROOT": os.environ.get("SYSTEMROOT", r"C:\Windows"),
            "WINDIR": os.environ.get("WINDIR", r"C:\Windows"),
            "TEMP": str(provider_dir),
            "TMP": str(provider_dir),
        }, provider_dir, ".exe"
    env = {
        "PATH": "/usr/bin:/bin",
        "HOME": str(provider_dir.parent),
        "TMPDIR": str(provider_dir),
    }
    return env, provider_dir, ""


def compile_sdk_host(sdk_dir, product, cc, host_source, out_dir):
    exe = out_dir / f"host-{product}{'.exe' if sys.platform.startswith('win') else ''}"
    lib = library_path(sdk_dir, product)
    if not lib.is_file():
        raise RuntimeError(f"missing SDK library: {lib}")
    cmd = [cc, "-I", str(sdk_dir / "include"), str(host_source)]
    if sys.platform.startswith("win"):
        import_lib = sdk_dir / "lib" / f"{product}-{TAG}.dll.a"
        cmd += ["-static", str(import_lib)]
    elif sys.platform == "darwin":
        cmd += ["-L", str(lib.parent), f"-l{product}-{TAG}",
                f"-Wl,-rpath,{lib.parent}"]
    else:
        cmd += ["-L", str(lib.parent), f"-l:{lib.name}",
                f"-Wl,-rpath,{lib.parent}"]
    cmd += ["-o", str(exe)]
    run(cmd)
    return exe


def measure_host(exe, expected_level, env, cwd, repeats):
    times = []
    for iteration in range(repeats + 1):
        start = time.perf_counter()
        proc = run([exe, expected_level], cwd=cwd, env=env, timeout=60)
        elapsed = (time.perf_counter() - start) * 1000.0
        if f"embed sdk smoke ok level={expected_level}" not in proc.stdout:
            raise RuntimeError(f"unexpected host output: {proc.stdout!r}")
        if iteration > 0:
            times.append(elapsed)
    return statistics.median(times)


def measure_sdk_level(ski, image, cc, host_source, work, level, index,
                      repeats):
    sdk_base = work / f"bench_{level}"
    run([ski, "embed", "sdk", image, f"--level={level}",
         "-o", sdk_base], cwd=work)
    product = sdk_base.name
    sdk_dir = work / f"{product}-{TAG}"
    exe = compile_sdk_host(sdk_dir, product, cc, host_source, work)
    provider_dir = work / f"tmp-{level}"
    env, provider_dir, _ = host_env(sdk_dir, provider_dir)
    cold_ms = measure_host(exe, index, env, work, repeats)
    provider_files = [p.name for p in provider_dir.rglob("provider.*")]
    if provider_files:
        raise RuntimeError(
            f"{level} embedded library created temp provider files: "
            f"{provider_files}")
    lib = library_path(sdk_dir, product)
    if level == "native":
        data = lib.read_bytes()
        for needle in (b"provider.so", b"provider.dll", b"provider.dylib"):
            if needle in data:
                raise RuntimeError(
                    f"native embedded library contains dynamic provider "
                    f"loader string: {needle!r}")
    return {
        "library_bytes": lib.stat().st_size,
        "sdk_total_bytes": tree_bytes(sdk_dir),
        "entry_ms": cold_ms,
        "provider_files": len(provider_files),
    }


def measure_skim_cli(ski, skim, repeats):
    times = []
    env = dict(os.environ)
    env["SKI_VM"] = "1"
    for iteration in range(repeats + 1):
        start = time.perf_counter()
        run([ski, "image", "run", skim], env=env, timeout=60)
        elapsed = (time.perf_counter() - start) * 1000.0
        if iteration > 0:
            times.append(elapsed)
    return statistics.median(times)


def find_engine_library(ski):
    binary = Path(ski).resolve()
    candidates = []
    for directory in (binary.parent, binary.parent / "lib",
                      binary.parent.parent / "lib"):
        if not directory.is_dir():
            continue
        candidates.extend(directory.glob("libski_engine.so*"))
        candidates.extend(directory.glob("libski_engine*.dylib"))
        candidates.extend(directory.glob("*ski_engine*.dll"))
    for candidate in candidates:
        if candidate.is_file():
            try:
                return candidate.stat().st_size
            except OSError:
                continue
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", required=True, help="path to ski executable")
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--out", help="write the baseline JSON to this path")
    parser.add_argument("--host-source",
                        default=str(ROOT / "tests" / "embed_sdk_smoke.c"))
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be >= 1")
    ski = Path(args.bin).resolve()
    host_source = Path(args.host_source).resolve()
    if not ski.is_file():
        print(f"missing ski binary: {ski}", file=sys.stderr)
        return 2

    with tempfile.TemporaryDirectory(prefix="ski-embed-bench-") as raw:
        work = Path(raw)
        app = work / "app.ski"
        app.write_text(
            "let base = 40;\n"
            "func main(host) {\n"
            "  return host.math.add(base, 2);\n"
            "}\n",
            encoding="utf-8", newline="\n")
        image = work / "app.skie"
        run([ski, "embed", "build", str(app), "--entry", "main",
             "-o", str(image)], cwd=work)
        skim = work / "app.skim"
        run([ski, "image", "build", str(app), "-o", str(skim)], cwd=work)

        bytecode = measure_sdk_level(ski, image, args.cc, host_source, work,
                                     "bytecode", 0, args.repeats)
        native = measure_sdk_level(ski, image, args.cc, host_source, work,
                                   "native", 1, args.repeats)
        skim_cli_ms = measure_skim_cli(ski, skim, args.repeats)

        payload = {
            "schema": SCHEMA,
            "platform": TAG,
            "skie_bytes": image.stat().st_size,
            "skim_bytes": skim.stat().st_size,
            "skim_image_cli_ms": skim_cli_ms,
            "bytecode": bytecode,
            "native": native,
            "ski_engine_library_bytes": find_engine_library(ski),
        }
        if args.out:
            Path(args.out).write_text(
                json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(payload, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
