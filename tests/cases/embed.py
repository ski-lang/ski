#!/usr/bin/env python3
"""CLI tests for `.skie` embedded image build and inspection."""

import json
import os
import subprocess
import tempfile

import harness


def run_ski(args, cwd=None):
    return subprocess.run(
        [harness.BIN, *args], text=True, encoding="utf-8",
        capture_output=True, cwd=cwd,
        timeout=harness.DEFAULT_TIMEOUT)


def write(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    return path


def run_cases():
    with tempfile.TemporaryDirectory() as root:
        main = write(
            os.path.join(root, "main.ski"),
            "import std;\n"
            "func main(host) {\n"
            "  std.console.write_line(str(40 + 2));\n"
            "  return 42;\n"
            "}\n")

        image = os.path.join(root, "app")
        built = run_ski(["embed", "build", main, "--entry", "main",
                         "-o", image], cwd=root)
        assert built.returncode == 0, built.stderr
        assert "packed " in built.stdout and "module(s)" in built.stdout, \
            built.stdout
        image_path = image + ".skie"
        assert os.path.isfile(image_path), built.stdout

        with open(image_path, "rb") as handle:
            magic = handle.read(6)
        assert magic == b"SKIEMB", magic

        inspected = run_ski(["embed", "inspect", "--json", image_path],
                            cwd=root)
        assert inspected.returncode == 0, inspected.stderr
        info = json.loads(inspected.stdout)
        assert info["format_version"] == 1, info
        assert info["profile"] in ("embed", "app", "full"), info
        assert info["compressed"] is False, info
        assert info["entry_name"] == "main", info
        assert info["entry_proto_count"] > 0, info
        assert info["module_count"] >= 1, info
        assert info["modules"][0]["path"].startswith("std."), info
        assert info["source_name"] == main, info

        compressed = os.path.join(root, "compressed.skie")
        packed = run_ski(["embed", "build", main, "--compress",
                          "-o", compressed], cwd=root)
        assert packed.returncode == 0, packed.stderr
        assert "compressed" in packed.stdout, packed.stdout
        comp_info = run_ski(["embed", "inspect", "--json", compressed],
                            cwd=root)
        assert comp_info.returncode == 0, comp_info.stderr
        assert json.loads(comp_info.stdout)["compressed"] is True

        text_info = run_ski(["embed", "inspect", compressed], cwd=root)
        assert text_info.returncode == 0, text_info.stderr
        assert "profile: " in text_info.stdout
        assert "modules: " in text_info.stdout

        # Corrupting the checksum-covered body must be rejected with a
        # stable embed.* error kind.
        bad = os.path.join(root, "bad.skie")
        with open(image_path, "rb") as handle:
            data = bytearray(handle.read())
        data[20] ^= 1
        with open(bad, "wb") as handle:
            handle.write(data)
        rejected = run_ski(["embed", "inspect", bad], cwd=root)
        assert rejected.returncode == 1, rejected.stdout
        assert "embed.checksum" in rejected.stderr, rejected.stderr

        missing = run_ski(["embed", "inspect",
                           os.path.join(root, "missing.skie")], cwd=root)
        assert missing.returncode == 1, missing.stdout
        assert "embed." in missing.stderr, missing.stderr

        usage = run_ski(["embed", "build"], cwd=root)
        assert usage.returncode == 2, usage.stdout
        usage = run_ski(["embed", "unknown"], cwd=root)
        assert usage.returncode == 2, usage.stdout
