#!/usr/bin/env python3
"""End-to-end checks for `ski embed pack` standalone libraries."""

import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile

SKI = os.path.abspath(sys.argv[1])
CC = sys.argv[2] if len(sys.argv) > 2 else "cc"
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

HOST_SOURCE = r"""
#include "ski_engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static ski_value *add(void *ud, ski_engine *engine,
                      const ski_value *const *args, size_t argc) {
    (void)ud;
    int64_t a = 0, b = 0;
    if (argc != 2 || !ski_engine_as_int(args[0], &a) ||
        !ski_engine_as_int(args[1], &b)) {
        ski_engine_set_error(engine, "host.bad", "bad args");
        return NULL;
    }
    return ski_engine_int(engine, a + b);
}

int main(int argc, char **argv) {
    unsigned expected_level = argc > 1 ? (unsigned)atoi(argv[1]) : 0u;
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
    if (!ski_engine_embed_info(e, &info) ||
        info.version != SKI_ENGINE_IMAGE_INFO_VERSION ||
        info.format_version != 1 || info.level != expected_level ||
        info.default_entry == NULL || strcmp(info.default_entry, "main") != 0) {
        fprintf(stderr, "bad image info level=%u entry=%s\n", info.level,
                info.default_entry ? info.default_entry : "(null)");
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
    if (!ok) {
        fprintf(stderr, "unexpected entry value\n");
        return 1;
    }
    result = (ski_value *)1;
    if (ski_engine_run_entry(e, "missing", &fn, 1, &result) != SKI_ERROR ||
        result != NULL ||
        strcmp(ski_engine_last_error_kind(e), "engine.entry") != 0) {
        fprintf(stderr, "missing entry was not rejected\n");
        return 1;
    }
    result = NULL;
    if (ski_engine_run_file(e, "main.ski", "main", &fn, 1, &result) !=
            SKI_ERROR ||
        strcmp(ski_engine_last_error_kind(e), "engine.unsupported") != 0) {
        fprintf(stderr, "run_file was not rejected: %s\n",
                ski_engine_last_error_kind(e));
        return 1;
    }
    ski_engine_free(e);

    e = ski_engine_new(&cfg);
    if (!e) {
        fprintf(stderr, "second engine creation failed\n");
        return 1;
    }
    result = NULL;
    if (ski_engine_run_entry(e, "main", &fn, 1, &result) != SKI_OK ||
        !ski_engine_as_int(result, &value) || value != 42) {
        fprintf(stderr, "second engine run failed\n");
        return 1;
    }
    ski_engine_value_free(e, result);
    ski_engine_free(e);
    printf("host ok level=%u\n", expected_level);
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


def run(args, cwd=None, env=None, expect=0):
    proc = subprocess.run([SKI, *args], cwd=cwd, env=env, text=True,
                          encoding="utf-8", capture_output=True, timeout=300)
    if expect is not None and proc.returncode != expect:
        raise AssertionError(
            f"ski {' '.join(args)} exited {proc.returncode}, expected {expect}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
    return proc


def library_name(name):
    tagged = f"{name}-{TAG}"
    if sys.platform.startswith("win"):
        return tagged + ".dll"
    if sys.platform == "darwin":
        return "lib" + tagged + ".dylib"
    return "lib" + tagged + ".so"


def locate_product(root, name):
    tagged = f"{name}-{TAG}"
    directory = os.path.join(root, tagged)
    if os.path.isdir(directory):
        return True, directory, os.path.join(directory, library_name(name))
    single = os.path.join(root, library_name(name))
    if os.path.isfile(single):
        return False, root, single
    raise AssertionError(f"product missing for -o {name} under {root}")


def check_manifest(root, name, level, image_path):
    is_dir, product_dir, lib_path = locate_product(root, name)
    assert os.path.isfile(lib_path), lib_path
    if is_dir:
        manifest_path = os.path.join(product_dir, "share", "ski",
                                     "embed-manifest.json")
        assert os.path.isfile(manifest_path), manifest_path
        assert sys.platform.startswith("win") is False, \
            "Windows static DLL must be delivered as a single file"
        for base, dirs, files in os.walk(product_dir):
            for filename in files:
                lower = filename.lower()
                assert not lower.endswith((".a", ".lib", ".dll.a")), \
                    f"static archive leaked into standalone product: {filename}"
                assert "ski_engine" not in lower, \
                    f"duplicate runtime leaked into product: {filename}"
    else:
        manifest_path = None
        if sys.platform.startswith("win"):
            pass
    if manifest_path is None:
        assert not os.path.exists(os.path.join(root, f"{name}-{TAG}{'-' + TAG}")), \
            "platform suffix was appended twice"
        return lib_path, None
    with open(manifest_path, encoding="utf-8") as handle:
        manifest = json.load(handle)
    assert manifest["format_version"] == 1
    assert manifest["product"] == "ski-embed"
    assert manifest["level"] == level
    assert manifest["target"]["platform_tag"] == TAG
    assert manifest["library"]["file"] == os.path.basename(lib_path)
    assert manifest["exports"], manifest
    for symbol in manifest["exports"]:
        assert symbol.startswith("ski_engine_"), symbol
    for required in ("ski_engine_new", "ski_engine_run_entry",
                     "ski_engine_embed_info"):
        assert required in manifest["exports"]
    with open(image_path, "rb") as handle:
        image_bytes = handle.read()
    assert manifest["image"]["sha256"] == hashlib.sha256(image_bytes).hexdigest()
    for dep in manifest["dependencies"]:
        dep_path = os.path.join(product_dir, dep["path"])
        assert os.path.isfile(dep_path), dep
        assert not os.path.isabs(dep["path"]), dep
    if manifest["dependencies"]:
        assert os.path.isdir(os.path.join(product_dir, "ski"))
    return lib_path, manifest


def compile_host(root, lib_path, expected_level):
    host_dir = os.path.join(root, "host-" + str(expected_level))
    if os.path.isdir(host_dir):
        shutil.rmtree(host_dir)
    os.makedirs(host_dir)
    host_c = os.path.join(host_dir, "host.c")
    with open(host_c, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(HOST_SOURCE)
    exe = os.path.join(host_dir, "host.exe" if sys.platform.startswith("win")
                       else "host")
    cmd = [CC, "-I", os.path.join(REPO, "src", "engine"), host_c]
    if sys.platform.startswith("win"):
        cmd += ["-static", os.path.abspath(lib_path), "-o", exe]
        shutil.copy2(lib_path, os.path.join(host_dir,
                                            os.path.basename(lib_path)))
    else:
        lib_dir = os.path.dirname(os.path.abspath(lib_path))
        base = os.path.basename(lib_path)
        if sys.platform == "darwin":
            name = base[3:-6] if base.startswith("lib") and base.endswith(".dylib") else base
            cmd += [f"-L{lib_dir}", f"-l{name}",
                    f"-Wl,-rpath,{lib_dir}"]
        else:
            cmd += [f"-L{lib_dir}", f"-l:{base}",
                    f"-Wl,-rpath,{lib_dir}"]
        cmd += ["-o", exe]
    compiled = subprocess.run(cmd, text=True, capture_output=True, timeout=120)
    if compiled.returncode != 0:
        raise AssertionError(
            f"host compile failed: {cmd}\n{compiled.stdout}\n{compiled.stderr}")
    if sys.platform.startswith("win"):
        env = {
            "PATH": r"C:\Windows\System32;C:\Windows",
            "SYSTEMROOT": os.environ.get("SYSTEMROOT", r"C:\Windows"),
            "WINDIR": os.environ.get("WINDIR", r"C:\Windows"),
        }
    else:
        env = {"PATH": "/usr/bin:/bin", "HOME": host_dir}
    ran = subprocess.run([exe, str(expected_level)], cwd=host_dir, env=env,
                         text=True, capture_output=True, timeout=60)
    if ran.returncode != 0:
        raise AssertionError(
            f"host {(expected_level)} failed rc={ran.returncode}\n"
            f"stdout:\n{ran.stdout}\nstderr:\n{ran.stderr}")
    return ran.stdout


def pack_and_check(root, input_path, name, level, image_path, expect_level):
    args = ["embed", "pack", input_path, "-o", name, f"--level={level}",
            "--entry", "main"]
    proc = run(args, cwd=root)
    assert "packed" in proc.stdout, proc.stdout
    lib_path, manifest = check_manifest(root, name, level, image_path)
    if manifest is not None:
        assert manifest["entry"]["default"] == "main", manifest["entry"]
        assert manifest["profile"] == profile_of(image_path), manifest
    compile_host(root, lib_path, expect_level)


def profile_of(image_path):
    info = run(["embed", "inspect", "--json", image_path], expect=0)
    return json.loads(info.stdout)["profile"]


def run_cases():
    with tempfile.TemporaryDirectory(prefix="ski-embed-pack-") as root:
        app = os.path.join(root, "app.ski")
        with open(app, "w", encoding="utf-8", newline="\n") as handle:
            handle.write("let base = 40;\n"
                         "func main(host) {\n"
                         "  return host.math.add(base, 2);\n"
                         "}\n")
        image = os.path.join(root, "app.skie")
        built = run(["embed", "build", app, "--entry", "main", "-o", image],
                    cwd=root)
        assert "packed" in built.stdout
        compressed = os.path.join(root, "app-compressed.skie")
        built = run(["embed", "build", app, "--entry", "main", "--compress",
                     "-o", compressed], cwd=root)
        assert "packed" in built.stdout

        # Source input, bytecode and native levels.
        pack_and_check(root, app, "byte_app", "bytecode", image, 0)
        pack_and_check(root, app, "native_app", "native", image, 1)
        # Existing .skie input (including compressed) can be lowered to native.
        pack_and_check(root, image, "native_skie", "native", image, 1)
        pack_and_check(root, compressed, "compressed_byte", "bytecode",
                       compressed, 0)

        # Platform suffix deduplication.
        dedup = f"dedup-{TAG}"
        packed = run(["embed", "pack", app, "-o", dedup, "--entry", "main"],
                     cwd=root)
        assert "packed" in packed.stdout
        tagged_dir = os.path.join(root, dedup)
        tagged_file = os.path.join(root, library_name("dedup"))
        assert os.path.isdir(tagged_dir) or os.path.isfile(tagged_file)
        assert not os.path.exists(os.path.join(root, f"{dedup}-{TAG}"))

        # Conflicting --entry on an existing .skie is rejected.
        conflict = run(["embed", "pack", image, "-o", "conflict",
                        "--entry", "other"], cwd=root, expect=1)
        assert "embed.format" in conflict.stderr

        # Unsupported explicit target.
        other = "macos-arm64" if TAG != "macos-arm64" else "linux-x86_64"
        target = run(["embed", "pack", app, "-o", "cross",
                      f"--target={other}"], cwd=root, expect=1)
        assert "embed.toolchain" in target.stderr

        # Missing runtime payload.
        missing = run(["embed", "pack", app, "-o", "missing_runtime",
                       "--runtime", os.path.join(root, "no-such-runtime")],
                      cwd=root, expect=1)
        assert "embed.runtime" in missing.stderr

        # Profile mismatches are rejected using the frozen fingerprint kind.
        other_profile = "embed" if profile_of(image) != "embed" else "full"
        wrong_profile = run(["embed", "pack", app, "-o", "wrong_profile",
                             f"--profile={other_profile}"], cwd=root, expect=1)
        assert "embed.fingerprint" in wrong_profile.stderr

        # Runtime payload selection via --runtime (build-tree payload).
        payload_dir = os.path.join(os.path.dirname(SKI), "embed-runtime",
                                   TAG, profile_of(image))
        if os.path.isdir(payload_dir):
            explicit = run(["embed", "pack", image, "-o", "explicit_rt",
                            "--runtime", payload_dir], cwd=root)
            assert "packed" in explicit.stdout
            lib_path, manifest = check_manifest(root, "explicit_rt",
                                                "bytecode", image)
            compile_host(root, lib_path, 0)

            # Metadata version mismatch fails before linking.
            with open(os.path.join(payload_dir, "runtime-manifest.json"),
                      encoding="utf-8") as handle:
                modified_manifest = json.load(handle)
            modified_manifest["runtime_version"] = "9.9.9"
            modified_manifest["private_files"] = []
            modified_manifest["link"] = {"bytecode": [], "native": []}
            bad_meta_dir = os.path.join(root, "bad-meta-runtime")
            os.makedirs(bad_meta_dir)
            with open(os.path.join(bad_meta_dir, "runtime-manifest.json"),
                      "w", encoding="utf-8") as handle:
                json.dump(modified_manifest, handle)
            bad_meta = run(["embed", "pack", image, "-o", "bad_meta",
                            "--runtime", bad_meta_dir], cwd=root, expect=1)
            assert "embed.runtime" in bad_meta.stderr

            # Corrupted private file checksum is rejected.
            with open(os.path.join(payload_dir, "runtime-manifest.json"),
                      encoding="utf-8") as handle:
                checksum_manifest = json.load(handle)
            checksum_manifest["private_files"] = [
                {"name": "bad.a", "sha256": "0" * 64}]
            checksum_manifest["link"] = {"bytecode": [], "native": []}
            bad_hash_dir = os.path.join(root, "bad-hash-runtime")
            os.makedirs(bad_hash_dir)
            with open(os.path.join(bad_hash_dir, "runtime-manifest.json"),
                      "w", encoding="utf-8") as handle:
                json.dump(checksum_manifest, handle)
            with open(os.path.join(bad_hash_dir, "bad.a"), "wb") as handle:
                handle.write(b"not an archive")
            bad_hash = run(["embed", "pack", image, "-o", "bad_hash",
                            "--runtime", bad_hash_dir], cwd=root, expect=1)
            assert "embed.runtime" in bad_hash.stderr

            # Malformed JSON, unsupported format, path traversal and missing
            # required metadata are rejected before linking.
            malformed_dir = os.path.join(root, "malformed-runtime")
            os.makedirs(malformed_dir)
            with open(os.path.join(malformed_dir, "runtime-manifest.json"),
                      "w", encoding="utf-8") as handle:
                handle.write("{ not valid json")
            malformed = run(["embed", "pack", image, "-o", "malformed",
                             "--runtime", malformed_dir], cwd=root, expect=1)
            assert "embed.runtime" in malformed.stderr

            traversal_dir = os.path.join(root, "traversal-runtime")
            os.makedirs(traversal_dir)
            with open(os.path.join(payload_dir, "runtime-manifest.json"),
                      encoding="utf-8") as handle:
                traversal_manifest = json.load(handle)
            traversal_manifest["private_files"] = [
                {"name": "../escape.a", "sha256": "0" * 64}]
            traversal_manifest["link"] = {"bytecode": [], "native": []}
            with open(os.path.join(traversal_dir, "runtime-manifest.json"),
                      "w", encoding="utf-8") as handle:
                json.dump(traversal_manifest, handle)
            traversal = run(["embed", "pack", image, "-o", "traversal",
                             "--runtime", traversal_dir], cwd=root, expect=1)
            assert "embed.runtime" in traversal.stderr

            missing_target_dir = os.path.join(root, "missing-target-runtime")
            os.makedirs(missing_target_dir)
            with open(os.path.join(payload_dir, "runtime-manifest.json"),
                      encoding="utf-8") as handle:
                missing_target_manifest = json.load(handle)
            missing_target_manifest.pop("target", None)
            with open(os.path.join(missing_target_dir,
                                   "runtime-manifest.json"), "w",
                      encoding="utf-8") as handle:
                json.dump(missing_target_manifest, handle)
            missing_target = run(["embed", "pack", image, "-o",
                                  "missing_target", "--runtime",
                                  missing_target_dir], cwd=root, expect=1)
            assert "embed.runtime" in missing_target.stderr

        # Manifest metadata cross-check for a compressed input.
        _, manifest = check_manifest(root, "compressed_byte", "bytecode",
                                     compressed)
        if manifest is not None:
            info = json.loads(run(["embed", "inspect", "--json", compressed],
                                  expect=0).stdout)
            assert manifest["image"]["compressed"] is True
            assert manifest["image"]["module_count"] == info["module_count"]
            assert manifest["image"]["entry_proto_count"] == \
                info["entry_proto_count"]
            assert manifest["runtime"]["bytecode_ir_codec_version"] == \
                info["bytecode_ir_codec_version"]
            assert manifest["runtime"]["std_fingerprint"] == \
                info["std_fingerprint"]


if __name__ == "__main__":
    run_cases()
    print("embed pack tests passed")
