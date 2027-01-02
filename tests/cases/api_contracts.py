#!/usr/bin/env python3
"""P3 public API contract regression checks for core std modules."""
from harness import *  # noqa: F401,F403

import os
import tempfile


def run_cases():
    with tempfile.TemporaryDirectory(prefix="ski_api_contract_") as raw:
        path = os.path.join(raw, "contract.txt")
        quoted = path.replace("\\", "\\\\")

        check(
            "api contract io timeout and options",
            "import std;\n"
            f'let path = "{quoted}";\n'
            'std.fs.write_text(path, "hi");\n'
            "let f = std.fs.open(path, std.fs.OpenMode.Read);\n"
            "let r = std.result.capture(func() { return std.io.read("
            'f, 1, {"timeout_ms": -1}); });\n'
            'std.console.write_line("neg=" + std.error.kind('
            "std.result.error(r)) + \":\" + std.error.message("
            "std.result.error(r)));\n"
            "let bad = 1 as any;\n"
            "let r2 = std.result.capture(func() { return std.io.read("
            "f, 1, bad); });\n"
            'std.console.write_line("type=" + std.error.message('
            "std.result.error(r2)));\n"
            "let r3 = std.result.capture(func() { return std.io.read("
            'f, 1, {"nope": 1}); });\n'
            'std.console.write_line("unknown_ok=" + '
            "str(std.result.is_ok(r3)));\n"
            "std.io.close(f);\n"
            "let r4 = std.result.capture(func() { return std.fs.write_text("
            'path, "x", {"nope": 1}); });\n'
            'std.console.write_line("fs_unknown=" + std.error.kind('
            "std.result.error(r4)) + \":\" + std.error.message("
            "std.result.error(r4)));\n"
            "let r5 = std.result.capture(func() { return std.fs.read_bytes("
            'path, {"timeout_ms": 5}); });\n'
            'std.console.write_line("fs_sync_timeout=" + '
            "std.error.message(std.result.error(r5)));\n",
            stdout_all=[
                "neg=runtime:std.io.read option timeout_ms must be non-negative",
                "type=std.io.read expects the optional argument to be a dict",
                "unknown_ok=true",
                "fs_unknown=fs.invalid_option:unknown option nope",
                "fs_sync_timeout=unknown option timeout_ms",
            ],
        )

        check(
            "api contract task net select timeout validation",
            "import std;\n"
            "let r1 = std.result.capture(func() { return std.task.wait("
            "std.task.sleep(1), -1); });\n"
            'std.console.write_line("task_neg=" + std.error.message('
            "std.result.error(r1)));\n"
            "let bad = \"x\" as any;\n"
            "let r2 = std.result.capture(func() { return std.task.wait("
            "std.task.sleep(1), bad); });\n"
            'std.console.write_line("task_type=" + std.error.message('
            "std.result.error(r2)));\n"
            "let r3 = std.result.capture(func() { return std.net.tcp_connect("
            '"127.0.0.1", 1, -1); });\n'
            'std.console.write_line("net_neg=" + std.error.message('
            "std.result.error(r3)));\n"
            f'let f = std.fs.open("{quoted}", std.fs.OpenMode.Read);\n'
            "let r4 = std.result.capture(func() { return std.io.select("
            "[f as stream], -1); });\n"
            'std.console.write_line("io_select_neg=" + std.error.message('
            "std.result.error(r4)));\n"
            "let r5 = std.result.capture(func() { return std.task.select("
            "[std.task.sleep(1)], -1); });\n"
            'std.console.write_line("task_select_neg=" + std.error.message('
            "std.result.error(r5)));\n"
            "let r6 = std.result.capture(func() { return std.ipc.select("
            "[1], -1); });\n"
            'std.console.write_line("ipc_select_neg=" + std.error.message('
            "std.result.error(r6)));\n"
            "std.io.close(f);\n",
            stdout_all=[
                "task_neg=timeout_ms must be non-negative",
                "task_type=timeout_ms must be an integer",
                "net_neg=timeout_ms must be non-negative",
                "io_select_neg=std.io.select timeout must be a non-negative integer",
                "task_select_neg=timeout_ms must be non-negative",
                "ipc_select_neg=ipc.select timeout must be a non-negative integer",
            ],
        )

        check(
            "api contract close ownership and idempotence",
            "import std;\n"
            f'let path = "{quoted}";\n'
            'std.fs.write_text(path, "hi");\n'
            "let f = std.fs.open(path, std.fs.OpenMode.Read);\n"
            'std.console.write_line("close=" + str(std.io.close(f)) + ":" + '
            "str(std.io.close(f)));\n"
            "let r = std.result.capture(func() { return std.io.close("
            "std.io.stdin as stream); });\n"
            'std.console.write_line("stdio=" + std.error.kind('
            "std.result.error(r)) + \":\" + std.error.message("
            "std.result.error(r)));\n"
            "let borrowed = std.fs.open(path, std.fs.OpenMode.Read);\n"
            "let ch = std.ipc.connect(borrowed);\n"
            "ch.close();\n"
            "let r2 = std.result.capture(func() { return std.io.eof("
            "borrowed); });\n"
            'std.console.write_line("borrowed=" + std.error.kind('
            "std.result.error(r2)) + \":\" + std.error.message("
            "std.result.error(r2)));\n",
            stdout_all=[
                "close=true:false",
                "stdio=io.not_closable:standard stream cannot be closed",
                "borrowed=io.closed:file is closed",
            ],
        )

        check(
            "api contract result conventions",
            "import std;\n"
            "let ok = std.task.try_wait(std.task.sleep(1));\n"
            'std.console.write_line("try_ok=" + str(std.result.is_ok(ok)));\n'
            'let failed = std.task.launch(func() { fail!("boom"); });\n'
            "let caught = std.task.catch(failed).wait();\n"
            'std.console.write_line("catch_err=" + '
            "str(std.result.is_err(caught)) + \":\" + "
            "std.error.message(std.result.error(caught)));\n",
            stdout_all=["try_ok=true", "catch_err=true:boom"],
        )
