#!/usr/bin/env python3
"""CLI tests for source-distributed native modules (`ski build`)."""

import glob
import os
import platform
import sys
import shutil
import subprocess
import tempfile

import harness

MODULE = "example.test/nativeutil"
TAG = "v1.0.0"

SOURCE = r'''
#include "ski_module.h"

namespace {

const ski_api *g_api = nullptr;

ski_status twice(ski_context *ctx, const ski_value *const *args,
                   size_t argc, ski_value **result) {
    if (argc != 1)
        return g_api->error(ctx, "type", "twice expects 1 argument");
    int64_t value = 0;
    if (!g_api->as_int(args[0], &value))
        return g_api->error(ctx, "type", "twice expects an integer");
    *result = g_api->new_int(ctx, value * 2);
    return SKI_OK;
}

const ski_function functions[] = {{"twice", twice}};

ski_status init(ski_context *, const ski_api *api) {
    g_api = api;
    return SKI_OK;
}

void fini(ski_context *) {}

const ski_module module = {
    SKI_MODULE_ABI_VERSION, "nativeutil", init, fini, functions, 1,
    nullptr, 0, nullptr, 0,
};

} // namespace

SKI_MODULE_EXPORT const ski_module *ski_module_descriptor(void) {
    return &module;
}
'''


def write(root, rel, text):
    path = os.path.join(root, rel) if rel else root
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    return path


def git(repo, *args):
    proc = subprocess.run(["git", "-C", repo, *args], text=True,
                          capture_output=True, timeout=harness.DEFAULT_TIMEOUT)
    assert proc.returncode == 0, proc.stderr


def run_ski(args, env=None, cwd=None, timeout=None):
    return subprocess.run([harness.BIN, *args], text=True, encoding="utf-8",
                          capture_output=True, env=env, cwd=cwd,
                          timeout=timeout or harness.DEFAULT_TIMEOUT)


def run_cases():
    compiler = shutil.which("c++") or shutil.which("g++") or shutil.which("clang++")
    if not compiler or shutil.which("git") is None:
        return

    ski_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..",
                                              ".."))
    with tempfile.TemporaryDirectory() as root:
        repo = os.path.join(root, "repo")
        os.makedirs(repo)
        git(repo, "init", "-q")
        git(repo, "config", "user.email", "test@example.com")
        git(repo, "config", "user.name", "Ski Test")
        write(repo, "module.ski",
              "module nativeutil {\n"
              "  export package api;\n"
              "  native {\n"
              '    sources "native/add.cpp";\n'
              '    output "nativeutil";\n'
              "  }\n"
              "}\n")
        write(repo, "api.ski",
              "package api {\n"
              "  import std;\n"
              '  std.native.load(std.module.native("' + MODULE + '"));\n'
              "  export func marker() { return 1; }\n"
              "}\n")
        write(repo, "native/add.cpp", SOURCE)
        header = os.path.join(ski_root, "src", "runtime", "ski_module.h")
        shutil.copyfile(header, os.path.join(repo, "native", "ski_module.h"))
        git(repo, "add", "-A")
        git(repo, "commit", "-qm", "initial")
        git(repo, "tag", TAG)

        repo_url = os.path.abspath(repo).replace(os.sep, "/")
        env = os.environ.copy()
        env["SKI_MODULE_URL"] = repo_url
        env["SKIMODCACHE"] = os.path.join(root, "cache")
        env["SKI_CXX"] = compiler

        project = os.path.join(root, "project")
        os.makedirs(project)
        init = run_ski(["mod", "init", "-C", project, "example.test/app"], env)
        assert init.returncode == 0, init.stderr
        fetched = run_ski(["get", "-C", project, MODULE + "@" + TAG], env)
        assert fetched.returncode == 0, fetched.stderr

        main = write(project, "main.ski",
                     "import std;\n"
                     'import "' + MODULE + '/api";\n'
                     "import nativeutil;\n"
                     "std.console.write_line(nativeutil.twice(21));\n")

        # Before building there is no artifact.
        missing = run_ski([main], dict(env, SKI_ALLOW_NATIVE="1"),
                            cwd=project)
        assert missing.returncode == 1, missing.stdout
        assert "run 'ski build" in missing.stderr, missing.stderr

        built = run_ski(["build", "-C", project, MODULE + "@" + TAG], env)
        assert built.returncode == 0, built.stderr
        artifacts = [name for name in os.listdir(os.path.join(
            env["SKIMODCACHE"], "example.test", TAG, ".build"))
            if name.startswith("win-") or name.startswith("linux-") or
               name.startswith("macos-")]
        assert artifacts, built.stdout
        assert "built " in built.stdout, built.stdout

        build_dirs = glob.glob(os.path.join(
            env["SKIMODCACHE"], "example.test", TAG, ".build", "*",
            "nativeutil"))
        assert build_dirs, built.stdout
        metadata = os.path.join(build_dirs[0], "artifact.meta")
        assert os.path.isfile(metadata), built.stdout
        with open(metadata, encoding="utf-8") as handle:
            metadata_text = handle.read()
        assert "source_hash=" in metadata_text, metadata_text
        assert "artifact_hash=" in metadata_text, metadata_text
        assert "compiler_version=" in metadata_text, metadata_text
        assert "build_flags=" in metadata_text, metadata_text
        assert "build_command_hash=" in metadata_text, metadata_text
        artifacts = glob.glob(os.path.join(build_dirs[0], "*.dll")) + \
            glob.glob(os.path.join(build_dirs[0], "*.so")) + \
            glob.glob(os.path.join(build_dirs[0], "*.dylib"))
        assert len(artifacts) == 1, artifacts
        artifact = artifacts[0]
        with open(artifact, "rb") as handle:
            first_bytes = handle.read()

        # The source checksum still describes source only, and two builds
        # produce identical bytes.
        run_again = run_ski(["build", "-C", project], env)
        assert run_again.returncode == 0, run_again.stderr
        with open(artifact, "rb") as handle:
            assert handle.read() == first_bytes, "native build is not reproducible"

        allowed = dict(env, SKI_ALLOW_NATIVE="1")
        result = run_ski([main], allowed, cwd=project)
        assert result.returncode == 0, result.stderr
        assert result.stdout.strip() == "42", result.stdout

        # A tampered artifact must not load, even with native allowed.
        with open(artifact, "ab") as handle:
            handle.write(b"tampered")
        tampered = run_ski([main], allowed, cwd=project)
        assert tampered.returncode == 1, tampered.stdout
        assert "run 'ski build" in tampered.stderr, tampered.stderr

        rebuilt = run_ski(["build", "-C", project, MODULE + "@" + TAG], env)
        assert rebuilt.returncode == 0, rebuilt.stderr
        restored = run_ski([main], allowed, cwd=project)
        assert restored.returncode == 0, restored.stderr
        assert restored.stdout.strip() == "42", restored.stdout

        # Metadata is part of the artifact trust boundary.
        os.remove(metadata)
        unverified = run_ski([main], allowed, cwd=project)
        assert unverified.returncode == 1, unverified.stdout
        assert "run 'ski build" in unverified.stderr, unverified.stderr
        rebuilt_again = run_ski(
            ["build", "-C", project, MODULE + "@" + TAG], env)
        assert rebuilt_again.returncode == 0, rebuilt_again.stderr

        denied = run_ski([main], env, cwd=project)
        assert denied.returncode == 1, denied.stdout
        assert "SKI_ALLOW_NATIVE" in denied.stderr, denied.stderr

        # A portable .skim image cannot carry a platform-specific native
        # module; standalone packing collects the artifact and its libraries.
        portable = run_ski(
            ["image", "build", main, "-o", os.path.join(root, "app.skim")],
            allowed, cwd=project)
        assert portable.returncode == 1, portable.stdout
        assert "portable .skim" in portable.stderr, portable.stderr
        pack_base = os.path.join(root, "app_native")
        packed = run_ski(
            ["image", "pack", main, "-o", pack_base,
             "--level=bytecode"], allowed, cwd=project)
        assert packed.returncode == 0, packed.stderr
        if os.name == "nt":
            os_name = "windows"
        elif sys.platform == "darwin":
            os_name = "macos"
        else:
            os_name = "linux"
        machine = platform.machine().lower()
        arch = "arm64" if machine in ("aarch64", "arm64") else "x86_64"
        exe_suffix = ".exe" if os.name == "nt" else ""
        standalone_exe = os.path.join(
            pack_base + "-" + os_name + "-" + arch,
            "app_native" + exe_suffix)
        assert os.path.isfile(standalone_exe), standalone_exe
        clean_env = dict(allowed)
        clean_env["SKIMODCACHE"] = os.path.join(root, "empty-cache")
        standalone = subprocess.run(
            [standalone_exe], text=True, encoding="utf-8",
            capture_output=True, env=clean_env, cwd=root,
            timeout=harness.DEFAULT_TIMEOUT)
        assert standalone.returncode == 0, standalone.stderr
        assert standalone.stdout.strip() == "42", standalone.stdout
