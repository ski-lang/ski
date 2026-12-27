#!/usr/bin/env python3
"""Validate an installed/extracted release package and smoke-test its SDK.

Used by release.yml on Linux, macOS and Windows.  It checks that the private
embedded runtime payload is installed and complete, that the public package
does not expose static runtime archives, and that the packaged `ski embed sdk`
produces a relocatable SDK that a minimal host can build and run through both
pkg-config and CMake find_package.
"""

import argparse
import hashlib
import json
import os
import platform
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def run(args, cwd=None, env=None, expect=0, timeout=300):
    proc = subprocess.run([str(a) for a in args], cwd=cwd, env=env, text=True,
                          encoding="utf-8", capture_output=True,
                          timeout=timeout)
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            "command failed"
            f" (rc={proc.returncode}): {' '.join(str(a) for a in args)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
    return proc


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def platform_target():
    if sys.platform.startswith("win"):
        return "windows-x86_64"
    if sys.platform == "darwin":
        machine = platform.machine().lower()
        return "macos-" + ("arm64" if machine in ("arm64", "aarch64")
                           else "x86_64")
    machine = platform.machine().lower()
    return "linux-" + ("arm64" if machine in ("aarch64", "arm64")
                       else "x86_64")


def check_private_payload(root, version, tag, profile):
    payload_root = root / "lib" / "ski" / "private" / "embed"
    expected = payload_root / tag / profile / "runtime-manifest.json"
    if not expected.is_file():
        candidates = list(payload_root.glob("**/runtime-manifest.json"))
        if len(candidates) != 1:
            raise AssertionError(
                f"embedded runtime payload missing: {expected}")
        expected = candidates[0]
    with open(expected, encoding="utf-8") as handle:
        manifest = json.load(handle)
    assert manifest.get("format_version") == 1, manifest
    assert manifest.get("runtime_version") == version, manifest
    assert manifest.get("profile") == profile, manifest
    target = manifest.get("target", {})
    assert target.get("platform_tag") == tag, target
    for key in ("runtime_abi_hash", "bytecode_ir_codec_version", "std_fingerprint",
                "helper_table_version", "entry_table_version",
                "aot_manifest_version", "engine_api_version"):
        assert isinstance(manifest.get(key), int), (key, manifest.get(key))
    private_files = manifest.get("private_files")
    assert isinstance(private_files, list) and private_files, manifest
    names = [item["name"] for item in private_files]
    assert any("ski_embed_runtime_bytecode" in name for name in names), names
    assert any("ski_embed_runtime_native" in name for name in names), names
    payload_dir = expected.parent
    for item in private_files:
        name = item["name"]
        path = payload_dir / name
        assert path.is_file(), f"missing private runtime file: {path}"
        assert sha256_file(path) == item["sha256"], \
            f"checksum mismatch for private runtime file: {path}"
    link = manifest.get("link", {})
    for level in ("bytecode", "native"):
        tokens = link.get(level)
        assert isinstance(tokens, list) and tokens, (level, link)
    return payload_dir, manifest


def check_public_archives(root):
    private = (root / "lib" / "ski" / "private" / "embed").resolve()
    for base, dirs, files in os.walk(root):
        base_path = Path(base)
        try:
            rel_base = base_path.resolve().relative_to(root.resolve())
        except ValueError:
            continue
        for filename in files:
            path = base_path / filename
            lower = filename.lower()
            if lower.endswith((".a", ".lib")):
                try:
                    in_private = private in path.resolve().parents
                except ValueError:
                    in_private = False
                if in_private:
                    continue
                if lower.endswith(".dll.a"):
                    # Windows import library for a shared library is a public
                    # link artifact, not a static runtime archive.
                    continue
                raise AssertionError(
                    f"public static archive in release package: {path}")
    header = root / "include" / "ski" / "ski_engine.h"
    assert header.is_file(), f"missing public engine header: {header}"


def sdk_paths(sdk_dir, tag, product):
    if sys.platform.startswith("win"):
        return {
            "header": sdk_dir / "include" / "ski" / "ski_engine.h",
            "license": sdk_dir / "share" / "doc" / "ski" / "LICENSE",
            "manifest": sdk_dir / "share" / "ski" /
                        "embed-manifest.json",
            "pc": sdk_dir / "lib" / "pkgconfig" / f"{product}.pc",
            "cmake": sdk_dir / "lib" / "cmake" / product /
                     f"{product}Config.cmake",
            "library": sdk_dir / "bin" / f"{product}-{tag}.dll",
        }
    suffix = ".dylib" if sys.platform == "darwin" else ".so"
    return {
        "header": sdk_dir / "include" / "ski" / "ski_engine.h",
        "license": sdk_dir / "share" / "doc" / "ski" / "LICENSE",
        "manifest": sdk_dir / "share" / "ski" / "embed-manifest.json",
        "pc": sdk_dir / "lib" / "pkgconfig" / f"{product}.pc",
        "cmake": sdk_dir / "lib" / "cmake" / product /
                 f"{product}Config.cmake",
        "library": sdk_dir / "lib" / f"lib{product}-{tag}{suffix}",
    }


def host_env(sdk_dir):
    if sys.platform.startswith("win"):
        return {
            "PATH": str(sdk_dir / "bin") +
                    r";C:\Windows\System32;C:\Windows",
            "SYSTEMROOT": os.environ.get("SYSTEMROOT", r"C:\Windows"),
            "WINDIR": os.environ.get("WINDIR", r"C:\Windows"),
        }
    return {"PATH": "/usr/bin:/bin", "HOME": str(sdk_dir)}


def compile_and_run_pkg_config(work, sdk_dir, product, cc, host_source,
                               expected_level):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config:
        raise AssertionError("pkg-config is required for release SDK smoke")
    pc_env = dict(os.environ)
    pc_env["PKG_CONFIG_PATH"] = str(sdk_dir / "lib" / "pkgconfig")
    cflags = shlex.split(run([pkg_config, "--cflags", product],
                             env=pc_env).stdout.strip())
    libs = shlex.split(run([pkg_config, "--libs", product],
                           env=pc_env).stdout.strip())
    exe = work / ("sdk_pc.exe" if sys.platform.startswith("win")
                  else "sdk_pc")
    cmd = [cc]
    if sys.platform.startswith("win"):
        cmd.append("-static")
    cmd += cflags + [str(host_source)] + libs + ["-o", str(exe)]
    run(cmd, env=pc_env)
    ran = run([str(exe), str(expected_level)], cwd=work,
              env=host_env(sdk_dir))
    assert f"embed sdk smoke ok level={expected_level}" in ran.stdout, \
        ran.stdout


def compile_and_run_cmake(work, sdk_dir, product, version, cc, host_source,
                          expected_level):
    cmake = shutil.which("cmake")
    if not cmake:
        raise AssertionError("cmake is required for release SDK smoke")
    source_dir = work / "cmake-src"
    build_dir = work / "cmake-build"
    source_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(host_source, source_dir / "host.c")
    with open(source_dir / "CMakeLists.txt", "w", encoding="utf-8",
              newline="\n") as handle:
        handle.write(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(embed_release_smoke C)\n"
            f"find_package({product} {version} CONFIG REQUIRED)\n"
            "add_executable(host host.c)\n"
            f"target_link_libraries(host PRIVATE {product}::{product})\n")
    configure = [
        cmake, "-S", str(source_dir), "-B", str(build_dir),
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_COMPILER={cc}",
        f"-DCMAKE_PREFIX_PATH={sdk_dir}",
    ]
    ninja = shutil.which("ninja")
    if ninja:
        configure += ["-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={ninja}"]
    run(configure)
    run([cmake, "--build", str(build_dir), "-j", "4"])
    exe = build_dir / ("host.exe" if sys.platform.startswith("win")
                       else "host")
    ran = run([str(exe), str(expected_level)], cwd=build_dir,
              env=host_env(sdk_dir))
    assert f"embed sdk smoke ok level={expected_level}" in ran.stdout, \
        ran.stdout


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--package-root", required=True)
    parser.add_argument("--binary")
    parser.add_argument("--version", required=True)
    parser.add_argument("--tag", default=platform_target())
    parser.add_argument("--profile", default="app")
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("--host-source", required=True)
    args = parser.parse_args()
    # Runtime/image profile identity is embed/app; full is an app alias.
    if args.profile == "full":
        args.profile = "app"

    root = Path(args.package_root).resolve()
    binary = (Path(args.binary).resolve() if args.binary else
              root / "bin" / ("ski.exe" if sys.platform.startswith("win")
                              else "ski"))
    host_source = Path(args.host_source).resolve()
    assert root.is_dir(), f"package root missing: {root}"
    assert binary.is_file(), f"packaged ski missing: {binary}"
    assert host_source.is_file(), f"host smoke source missing: {host_source}"

    payload_dir, payload_manifest = check_private_payload(
        root, args.version, args.tag, args.profile)
    check_public_archives(root)

    with tempfile.TemporaryDirectory(prefix="ski-release-embed-") as tmp:
        work = Path(tmp)
        app = work / "app.ski"
        app.write_text(
            "let base = 40;\n"
            "func main(host) {\n"
            "  return host.math.add(base, 2);\n"
            "}\n",
            encoding="utf-8", newline="\n")
        image = work / "app.skie"
        run([str(binary), "embed", "build", str(app), "--entry", "main",
             "-o", str(image)], cwd=work)
        assert image.is_file()
        assert image.read_bytes()[:6] == b"SKIEMB"
        inspected = run([str(binary), "embed", "inspect", "--json",
                         str(image)], cwd=work)
        image_info = json.loads(inspected.stdout)
        assert image_info["format_version"] == 2
        assert image_info["profile"] == args.profile
        assert image_info["entry_name"] == "main"
        assert image_info["runtime_abi_hash"] == \
            payload_manifest["runtime_abi_hash"]
        assert image_info["std_fingerprint"] == \
            payload_manifest["std_fingerprint"]

        packed = work / "packed_app"
        run([str(binary), "embed", "pack", str(image), "--level=bytecode",
             "-o", str(packed)], cwd=work)
        tagged = f"packed_app-{args.tag}"
        if sys.platform.startswith("win"):
            exists = (work / f"{tagged}.dll").is_file()
        else:
            exists = (work / tagged).is_dir()
        assert exists, "embedded pack output missing from release SKI"

        product = "release_app"
        sdk_base = work / product
        run([str(binary), "embed", "sdk", str(image), "-o", str(sdk_base)],
            cwd=work)
        sdk_dir = work / f"{product}-{args.tag}"
        paths = sdk_paths(sdk_dir, args.tag, product)
        for key, path in paths.items():
            assert path.is_file(), f"SDK missing {key}: {path}"
        with open(paths["manifest"], encoding="utf-8") as handle:
            sdk_manifest = json.load(handle)
        assert sdk_manifest["format_version"] == 1
        assert sdk_manifest["level"] == "bytecode"
        assert sdk_manifest["target"]["platform_tag"] == args.tag
        assert sdk_manifest["profile"] == args.profile
        with open(paths["header"], "rb") as handle:
            sdk_header = handle.read()
        with open(root / "include" / "ski" / "ski_engine.h", "rb") as handle:
            public_header = handle.read()
        assert sdk_header == public_header
        assert paths["license"].read_bytes() == \
            (Path(__file__).resolve().parent.parent / "LICENSE").read_bytes()

        compile_and_run_pkg_config(work, sdk_dir, product, args.cc,
                                   host_source, 0)
        compile_and_run_cmake(work, sdk_dir, product, args.version, args.cc,
                              host_source, 0)

    print(f"release embed smoke ok: {root} ({args.tag}/{args.profile}, "
          f"payload {payload_dir.relative_to(root)})")


if __name__ == "__main__":
    main()
