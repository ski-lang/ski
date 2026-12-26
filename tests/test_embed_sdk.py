#!/usr/bin/env python3
"""End-to-end checks for `ski embed sdk` and `--layout=sdk` host layouts."""

import hashlib
import json
import os
import platform
import shlex
import shutil
import subprocess
import sys
import tempfile

SKI = os.path.abspath(sys.argv[1])
CC = sys.argv[2] if len(sys.argv) > 2 else "cc"
CMAKE = sys.argv[3] if len(sys.argv) > 3 else "cmake"
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

HOST_SOURCE = r"""
#include <ski/ski_engine.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static ski_value *add(void *ud, ski_engine *e,
                      const ski_value *const *args, size_t argc) {
    (void)ud;
    int64_t a = 0, b = 0;
    if (argc != 2 || !ski_engine_as_int(args[0], &a) ||
        !ski_engine_as_int(args[1], &b)) {
        ski_engine_set_error(e, "host.bad", "bad args");
        return NULL;
    }
    return ski_engine_int(e, a + b);
}

int main(int argc, char **argv) {
    unsigned expected = argc > 1 ? (unsigned)atoi(argv[1]) : 0u;
    ski_engine_config cfg;
    ski_engine_config_init(&cfg);
    cfg.typecheck = 0;
    ski_engine *e = ski_engine_new(&cfg);
    if (!e) {
        fprintf(stderr, "engine creation failed\n");
        return 1;
    }
    ski_engine_image_info info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (!ski_engine_embed_info(e, &info) || info.level != expected ||
        !info.default_entry || strcmp(info.default_entry, "main") != 0) {
        fprintf(stderr, "bad image info level=%u\n", info.level);
        return 1;
    }
    ski_host_function fn = {"math.add", NULL, NULL, add, NULL};
    ski_value *result = NULL;
    if (ski_engine_run_entry(e, NULL, &fn, 1, &result) != SKI_OK) {
        fprintf(stderr, "run entry failed: %s %s\n",
                ski_engine_last_error_kind(e),
                ski_engine_last_error_message(e));
        return 1;
    }
    int64_t value = 0;
    int ok = ski_engine_as_int(result, &value) && value == 42;
    ski_engine_value_free(e, result);
    ski_engine_free(e);
    if (!ok) {
        fprintf(stderr, "unexpected result\n");
        return 1;
    }
    printf("sdk host ok level=%u\n", expected);
    return 0;
}
"""


def platform_tag():
    if sys.platform.startswith("win"):
        return "windows-x86_64"
    if sys.platform == "darwin":
        machine = platform.machine().lower()
        return "macos-" + ("arm64" if machine in ("arm64", "aarch64") else "x86_64")
    return "linux-" + ("arm64" if platform.machine().lower() in ("aarch64", "arm64") else "x86_64")


TAG = platform_tag()


def library_name(product):
    tagged = f"{product}-{TAG}"
    if sys.platform.startswith("win"):
        return tagged + ".dll"
    if sys.platform == "darwin":
        return "lib" + tagged + ".dylib"
    return "lib" + tagged + ".so"


def find_tool(name, hints=()):
    for hint in hints:
        for suffix in ("", ".exe"):
            candidate = hint + suffix
            if os.path.isfile(candidate):
                return candidate
    found = shutil.which(name)
    if found:
        return found
    raise AssertionError(f"required tool not found: {name}")


PKG_CONFIG = find_tool("pkg-config", (
    os.path.join(os.path.dirname(CC), "pkg-config"),
    "/opt/homebrew/bin/pkg-config",
    "/usr/local/bin/pkg-config",
))
NINJA = shutil.which("ninja")
if not NINJA:
    for candidate in (
        os.path.join(os.path.dirname(CMAKE), "ninja"),
        os.path.join(os.path.dirname(CMAKE), "ninja.exe"),
    ):
        if os.path.isfile(candidate):
            NINJA = candidate
            break


def run(args, cwd=None, env=None, expect=0):
    proc = subprocess.run([SKI, *args], cwd=cwd, env=env, text=True,
                          encoding="utf-8", capture_output=True, timeout=300)
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            f"ski {' '.join(args)} exited {proc.returncode}, expected {expect}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
    return proc


def run_command(args, cwd=None, env=None, timeout=180):
    proc = subprocess.run(args, cwd=cwd, env=env, text=True, encoding="utf-8",
                          capture_output=True, timeout=timeout)
    if proc.returncode != 0:
        raise AssertionError(
            f"command failed ({proc.returncode}): {' '.join(args)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
    return proc


def check_sdk_tree(sdk_dir, product, level):
    assert os.path.isdir(sdk_dir), sdk_dir
    header = os.path.join(sdk_dir, "include", "ski", "ski_engine.h")
    license_path = os.path.join(sdk_dir, "share", "doc", "ski", "LICENSE")
    manifest_path = os.path.join(sdk_dir, "share", "ski", "embed-manifest.json")
    pc_path = os.path.join(sdk_dir, "lib", "pkgconfig", product + ".pc")
    cmake_path = os.path.join(sdk_dir, "lib", "cmake", product,
                              product + "Config.cmake")
    version_path = os.path.join(sdk_dir, "lib", "cmake", product,
                                product + "ConfigVersion.cmake")
    for path in (header, license_path, manifest_path, pc_path, cmake_path,
                 version_path):
        assert os.path.isfile(path), path
    with open(os.path.join(REPO, "src", "engine", "ski_engine.h"),
              encoding="utf-8") as handle:
        source_header = handle.read()
    with open(header, encoding="utf-8") as handle:
        sdk_header = handle.read()
    assert sdk_header == source_header
    with open(os.path.join(REPO, "LICENSE"), encoding="utf-8") as handle:
        source_license = handle.read()
    with open(license_path, encoding="utf-8") as handle:
        assert handle.read() == source_license

    if sys.platform.startswith("win"):
        lib_rel = f"bin/{library_name(product)}"
        import_rel = f"lib/{product}-{TAG}.dll.a"
        deps_rel = "bin"
        expected_lib = os.path.join(sdk_dir, "bin", library_name(product))
        expected_import = os.path.join(sdk_dir, "lib",
                                       f"{product}-{TAG}.dll.a")
        assert os.path.isfile(expected_lib)
        assert os.path.isfile(expected_import)
    else:
        lib_rel = f"lib/{library_name(product)}"
        import_rel = ""
        deps_rel = "lib/ski"
        expected_lib = os.path.join(sdk_dir, "lib", library_name(product))
        assert os.path.isfile(expected_lib)

    with open(manifest_path, encoding="utf-8") as handle:
        manifest = json.load(handle)
    assert manifest["format_version"] == 1
    assert manifest["product"] == "ski-embed"
    assert manifest["level"] == level
    assert manifest["target"]["platform_tag"] == TAG
    assert manifest["library"]["file"] == library_name(product)
    assert manifest["library"]["import_library"] == import_rel
    assert manifest["library"]["header"] == "include/ski/ski_engine.h"
    sdk = manifest["sdk"]
    assert sdk["package"] == product
    assert sdk["include_dir"] == "include"
    assert sdk["library"] == lib_rel
    assert sdk["import_library"] == import_rel
    assert sdk["pkgconfig"] == f"lib/pkgconfig/{product}.pc"
    assert sdk["cmake_config"] == \
        f"lib/cmake/{product}/{product}Config.cmake"
    assert sdk["cmake_version"] == \
        f"lib/cmake/{product}/{product}ConfigVersion.cmake"
    assert sdk["license"] == "share/doc/ski/LICENSE"
    for key in ("library", "pkgconfig", "cmake_config", "cmake_version",
                "license"):
        path = os.path.join(sdk_dir, sdk[key])
        if key != "library":
            assert os.path.isfile(path), (key, path)
    for dep in manifest["dependencies"]:
        assert not os.path.isabs(dep["path"]), dep
        assert dep["path"].startswith(deps_rel + "/"), dep
        path = os.path.join(sdk_dir, dep["path"])
        assert os.path.isfile(path), path
        with open(path, "rb") as handle:
            assert hashlib.sha256(handle.read()).hexdigest() == dep["sha256"]
    if sys.platform.startswith("win"):
        assert manifest["dependencies"] == []

    allowed_import = os.path.normpath(os.path.join(
        sdk_dir, "lib", f"{product}-{TAG}.dll.a"))
    for base, dirs, files in os.walk(sdk_dir):
        for filename in files:
            path = os.path.normpath(os.path.join(base, filename))
            lower = filename.lower()
            assert not lower.endswith(".skie"), path
            assert "provider." not in lower, path
            if lower.endswith((".a", ".lib")):
                if sys.platform.startswith("win") and path == allowed_import:
                    continue
                raise AssertionError(f"static archive in SDK: {path}")
            if filename == "ski_engine.h":
                continue
            assert "libski_engine" not in lower, path
    return manifest


def host_env(sdk_dir):
    if sys.platform.startswith("win"):
        return {
            "PATH": os.path.join(sdk_dir, "bin") +
                    r";C:\Windows\System32;C:\Windows",
            "SYSTEMROOT": os.environ.get("SYSTEMROOT", r"C:\Windows"),
            "WINDIR": os.environ.get("WINDIR", r"C:\Windows"),
        }
    return {"PATH": "/usr/bin:/bin", "HOME": sdk_dir}


def write_host(path):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(HOST_SOURCE)


def compile_with_pkg_config(root, sdk_dir, product, expected_level):
    host_dir = os.path.join(root, f"pc-{product}")
    os.makedirs(host_dir)
    host_c = os.path.join(host_dir, "host.c")
    write_host(host_c)
    pc_env = dict(os.environ)
    pc_env["PKG_CONFIG_PATH"] = os.path.join(sdk_dir, "lib", "pkgconfig")
    cflags = shlex.split(run_command(
        [PKG_CONFIG, "--cflags", product], env=pc_env).stdout.strip())
    libs = shlex.split(run_command(
        [PKG_CONFIG, "--libs", product], env=pc_env).stdout.strip())
    exe = os.path.join(host_dir, "host.exe" if sys.platform.startswith("win")
                       else "host")
    cmd = [CC]
    if sys.platform.startswith("win"):
        cmd += ["-static"]
    cmd += cflags + [host_c] + libs + ["-o", exe]
    run_command(cmd, env=pc_env)
    ran = run_command([exe, str(expected_level)], cwd=host_dir,
                      env=host_env(sdk_dir))
    assert f"sdk host ok level={expected_level}" in ran.stdout, ran.stdout


def compile_with_cmake(root, sdk_dir, product, expected_level):
    source_dir = os.path.join(root, f"cmake-{product}-src")
    build_dir = os.path.join(root, f"cmake-{product}-build")
    os.makedirs(source_dir)
    write_host(os.path.join(source_dir, "host.c"))
    with open(os.path.join(source_dir, "CMakeLists.txt"), "w",
              encoding="utf-8", newline="\n") as handle:
        handle.write(
            "cmake_minimum_required(VERSION 3.16)\n"
            "project(sdk_host C)\n"
            f"find_package({product} CONFIG REQUIRED)\n"
            "add_executable(host host.c)\n"
            f"target_link_libraries(host PRIVATE {product}::{product})\n")
    configure = [
        CMAKE, "-S", source_dir, "-B", build_dir,
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_COMPILER={CC}",
        f"-DCMAKE_PREFIX_PATH={sdk_dir}",
    ]
    if NINJA:
        configure += ["-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={NINJA}"]
    run_command(configure)
    run_command([CMAKE, "--build", build_dir, "-j", "4"])
    exe = os.path.join(build_dir, "host.exe" if sys.platform.startswith("win")
                       else "host")
    ran = run_command([exe, str(expected_level)], cwd=build_dir,
                      env=host_env(sdk_dir))
    assert f"sdk host ok level={expected_level}" in ran.stdout, ran.stdout


def run_cases():
    with tempfile.TemporaryDirectory(prefix="ski-embed-sdk-") as root:
        app = os.path.join(root, "app.ski")
        with open(app, "w", encoding="utf-8", newline="\n") as handle:
            handle.write("let base = 40;\n"
                         "func main(host) {\n"
                         "  return host.math.add(base, 2);\n"
                         "}\n")
        image = os.path.join(root, "app.skie")
        run(["embed", "build", app, "--entry", "main", "-o", image], cwd=root)

        byte_sdk_name = "sdk_byte"
        byte_out = os.path.join(root, byte_sdk_name)
        proc = run(["embed", "sdk", app, "--entry", "main",
                    "-o", byte_out], cwd=root)
        assert "packed bytecode embedded SDK" in proc.stdout, proc.stdout
        native_sdk_name = "sdk_native"
        native_out = os.path.join(root, native_sdk_name)
        proc = run(["embed", "pack", image, "--layout=sdk",
                    "--level=native", "-o", native_out], cwd=root)
        assert "packed native embedded SDK" in proc.stdout, proc.stdout

        # Move both products to a new location before compiling hosts to prove
        # that pkg-config, CMake config, manifest paths and RPATH relocate.
        moved_root = os.path.join(root, "relocated")
        os.makedirs(moved_root)
        moved_byte = os.path.join(moved_root, f"{byte_sdk_name}-{TAG}")
        moved_native = os.path.join(moved_root, f"{native_sdk_name}-{TAG}")
        shutil.move(os.path.join(root, f"{byte_sdk_name}-{TAG}"), moved_byte)
        shutil.move(os.path.join(root, f"{native_sdk_name}-{TAG}"),
                    moved_native)

        check_sdk_tree(moved_byte, byte_sdk_name, "bytecode")
        check_sdk_tree(moved_native, native_sdk_name, "native")

        compile_with_pkg_config(root, moved_byte, byte_sdk_name, 0)
        compile_with_cmake(root, moved_byte, byte_sdk_name, 0)
        compile_with_pkg_config(root, moved_native, native_sdk_name, 1)

        # `pack --layout=sdk` and `embed sdk` share naming and suffix rules.
        dedup_name = f"dedup-{TAG}"
        proc = run(["embed", "sdk", image, "-o",
                    os.path.join(root, dedup_name)], cwd=root)
        assert "packed" in proc.stdout
        assert os.path.isdir(os.path.join(root, dedup_name))
        assert not os.path.isdir(
            os.path.join(root, f"{dedup_name}-{TAG}"))


if __name__ == "__main__":
    run_cases()
    print("embed sdk tests passed")
