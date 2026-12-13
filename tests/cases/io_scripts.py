#!/usr/bin/env python3
"""Files, scripts, imports, formatting and REPL behavior.

Extracted from the original test_ski.py main() body, lines 8922-10145.
"""
from harness import *  # noqa: F401,F403


def run_cases():
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "io.txt")
        quoted = path.replace("\\", "\\\\").replace('"', '\\"')
        check("write_text and read_text",
              f'std.fs.write_text("{quoted}", "hello");\n'
              f'std.fs.read_text("{quoted}")\n',
              stdout="= hello")
        check("write_text returns byte count",
              f'std.fs.write_text("{quoted}", "hello")\n',
              stdout="= 5")
        check(
            "file api read read_text eof close acceptance",
            f'std.fs.write_text("{quoted}", "hello");\n'
            f'let f: file = std.fs.open("{quoted}", std.fs.OpenMode.Read);\n'
            'let b: any = std.io.read(f, 16);\n'
            'std.bytes.to_string(b);\n'
            'std.io.seek(f, 0, {"whence": std.io.SeekWhence.Set});\n'
            'let s: any = std.io.read_text(f, 16);\n'
            's;\n'
            'std.type.kind_of(std.io.eof(f));\n'
            'std.type.kind_of(std.io.close(f))\n',
            stdout_all=["= hello", "= hello", "= bool", "= bool"],
        )
        check("append_text",
              f'std.fs.write_text("{quoted}", "hello");\n'
              f'std.fs.append_text("{quoted}", " world");\n'
              f'std.fs.read_text("{quoted}")\n',
              stdout="= hello world")
        check("append_text returns byte count",
              f'std.fs.write_text("{quoted}", "hello");\n'
              f'std.fs.append_text("{quoted}", " world")\n',
              stdout="= 6")
        check("write_text truncates",
              f'std.fs.write_text("{quoted}", "reset");\n'
              f'std.fs.read_text("{quoted}")\n',
              stdout="= reset")
        check("file exists", f'std.fs.exists("{quoted}")\n', stdout="= true")
        check("file does not exist",
              f'std.fs.exists("{quoted}.missing")\n', stdout="= false")
        check("exists is bool",
              f'std.fs.exists("{quoted}") == true\n', stdout="= true")
        check("read_text missing error kind",
              "import std;\n"
              "let r = std.result.capture(func() { return "
              f'std.fs.read_text("{quoted}.missing"); }});\n'
              'std.error.kind(std.result.error(r))\n',
              stdout="= fs.not_found")
        missing_dir = os.path.join(tmp, "missing", "file.txt")
        quoted_missing = missing_dir.replace("\\", "\\\\")
        check("write_text missing directory error kind",
              "import std;\n"
              "let r = std.result.capture(func() { return "
              f'std.fs.write_text("{quoted_missing}", "x"); }});\n'
              'std.error.kind(std.result.error(r))\n',
              stdout="= fs.not_found")

        empty = os.path.join(tmp, "empty.txt")
        quoted_empty = empty.replace("\\", "\\\\")
        check("empty file",
              f'std.fs.write_text("{quoted_empty}", "");\n'
              f'std.fs.read_text("{quoted_empty}")\n',
              stdout="= ")
        check("empty write returns zero",
              f'std.fs.write_text("{quoted_empty}", "")\n',
              stdout="= 0")

        nul_file = os.path.join(tmp, "nul.bin")
        with open(nul_file, "wb") as f:
            f.write(b"a\0b")
        quoted_nul = nul_file.replace("\\", "\\\\")
        check("read_text rejects NUL",
              "import std;\n"
              "let r = std.result.capture(func() { return "
              f'std.fs.read_text("{quoted_nul}"); }});\n'
              'std.error.kind(std.result.error(r));\n'
              'std.error.message(std.result.error(r))\n',
              stdout_all=["= encoding.error",
                          "= decoded text contains NUL"])
        check("read_bytes keeps NUL",
              f'std.bytes.hex(std.fs.read_bytes("{quoted_nul}"))\n',
              stdout="= 610062")

        text_path = os.path.join(tmp, "text-encoding.txt")
        quoted_text = text_path.replace("\\", "\\\\").replace('"', '\\"')
        check(
            "std.fs read_text/write_text gbk options",
            "import std;\n"
            f'let n = std.fs.write_text("{quoted_text}", "中国", '
            '{"encoding": "gbk"});\n'
            'std.console.write_line(str(n));\n'
            f'std.console.write_line(std.bytes.hex(std.fs.read_bytes("{quoted_text}")));\n'
            f'std.fs.read_text("{quoted_text}", {{"encoding": "gbk"}})\n',
            stdout_all=["4", "d6d0b9fa", "中国"],
        )
        check(
            "std.fs read_text/write_text utf16 options",
            "import std;\n"
            f'let n = std.fs.write_text("{quoted_text}", "中", '
            '{"encoding": "utf-16"});\n'
            'std.console.write_line(str(n));\n'
            f'std.console.write_line(std.bytes.hex(std.fs.read_bytes("{quoted_text}")));\n'
            f'std.fs.read_text("{quoted_text}", {{"encoding": "utf-16"}})\n',
            stdout_all=["4", "fffe2d4e", "中"],
        )
        check(
            "std.fs write_text errors replace option",
            "import std;\n"
            f'let n = std.fs.write_text("{quoted_text}", "é", '
            '{"encoding": "ascii", "errors": std.encoding.ErrorMode.Replace});\n'
            'std.console.write_line(str(n));\n'
            f'std.bytes.hex(std.fs.read_bytes("{quoted_text}"))\n',
            stdout_all=["1", "3f"],
        )
        invalid_text = os.path.join(tmp, "invalid-text.bin")
        with open(invalid_text, "wb") as f:
            f.write(b"\xff")
        quoted_invalid_text = invalid_text.replace("\\", "\\\\")
        check(
            "std.fs read_text strict option",
            "import std;\n"
            "let r = std.result.capture(func() { return "
            f'std.fs.read_text("{quoted_invalid_text}", '
            '{"encoding": "gbk"}); });\n'
            'std.error.kind(std.result.error(r));\n'
            'std.error.message(std.result.error(r))\n',
            stdout_all=["= encoding.error", "= invalid gbk"],
        )
        check(
            "std.fs read_text replace option",
            'import std;\n'
            f'std.fs.read_text("{quoted_invalid_text}", '
            '{"encoding": "gbk", "errors": std.encoding.ErrorMode.Replace})\n',
            stdout="= \ufffd",
        )
        check(
            "std.fs read_text ignore option",
            'import std;\n'
            f'(std.fs.read_text("{quoted_invalid_text}", '
            '{"encoding": "gbk", "errors": std.encoding.ErrorMode.Ignore})).length()\n',
            stdout="= 0",
        )
        check(
            "std.fs text defaults to utf-8",
            'import std;\n'
            f'std.fs.write_text("{quoted_text}", "plain");\n'
            f'std.fs.read_text("{quoted_text}", {{}})\n',
            stdout="= plain",
        )
        check(
            "std.fs read_text type",
            'import std;\nstd.fs.read_text(1, {"encoding": "gbk"})\n',
            stderr="type error: expected string, got int",
        )
        check(
            "std.fs write_text type",
            'import std;\nstd.fs.write_text("x", 1, {"encoding": "gbk"})\n',
            stderr="type error: expected string, got int",
        )
        check(
            "std.fs read_text arity",
            'import std;\nstd.fs.read_text("x", {}, {})\n',
            stderr="expects at most 2 argument(s), got 3",
        )
        check(
            "std.fs write_text arity",
            'import std;\nstd.fs.write_text("x", "y", {}, {})\n',
            stderr="expects at most 3 argument(s), got 4",
        )
        check(
            "std.fs text option validation",
            "import std;\n"
            "let r = std.result.capture(func() { return "
            f'std.fs.write_text("{quoted_text}", "x", {{"nope": 1}}); }});\n'
            'std.error.kind(std.result.error(r));\n'
            'std.error.message(std.result.error(r))\n',
            stdout_all=["= fs.invalid_option", "= unknown option nope"],
        )
        binary_file = os.path.join(tmp, "binary.bin")
        quoted_binary = binary_file.replace("\\", "\\\\")
        check("write_bytes and read_bytes",
              f'std.fs.write_bytes("{quoted_binary}", '
              'std.bytes.from_hex("00ff10"))\n',
              stdout="= 3")
        check("read_bytes options",
              f'std.bytes.hex(std.fs.read_bytes("{quoted_binary}", {{}}))\n',
              stdout="= 00ff10")
        check("append_bytes",
              f'std.fs.append_bytes("{quoted_binary}", '
              'std.bytes.from_hex("20"))\n',
              stdout="= 1")
        check("append_bytes keeps data",
              f'std.bytes.hex(std.fs.read_bytes("{quoted_binary}"))\n',
              stdout="= 00ff1020")
        check("read_bytes missing error kind",
              "import std;\n"
              "let r = std.result.capture(func() { return "
              f'std.fs.read_bytes("{quoted_binary}.missing"); }});\n'
              'std.error.kind(std.result.error(r))\n',
              stdout="= fs.not_found")
        check("write_bytes type",
              'import std;\nstd.fs.write_bytes("x", "text")\n',
              stderr="type error: expected bytes, got string")
        check(
            "file handle binary seek/write",
            f'let h = std.fs.open("{quoted_binary}", std.fs.OpenMode.WriteUpdate);\n'
            'std.io.write(h, std.bytes.from_hex("01020304"));\n'
            'std.io.seek(h, 1, {"whence": std.io.SeekWhence.Set});\n'
            'std.io.write(h, std.bytes.from_hex("ff"));\n'
            'std.io.close(h);\n'
            f'std.bytes.hex(std.fs.read_bytes("{quoted_binary}"))\n',
            stdout_all=["= 4", "= 1", "= 1", "= true", "= 01ff0304"],
        )
        check(
            "file handle read bytes",
            f'let h = std.fs.open("{quoted_binary}", std.fs.OpenMode.Read);\n'
            'let chunk: any = std.io.read(h, 2);\n'
            'std.bytes.hex(chunk);\n'
            'std.io.tell(h);\n'
            'std.bytes.hex(std.io.read_all(h, {"limit": 100}));\n'
            'std.io.close(h);\n',
            stdout_all=["= 01ff", "= 2", "= 0304", "= true"],
        )
        check(
            "file handle read bytes keeps NUL",
            f'let h = std.fs.open("{quoted_nul}", std.fs.OpenMode.Read);\n'
            'std.bytes.hex(std.io.read_all(h, {"limit": 100}))\n',
            stdout="= 610062",
        )
        stream_path = os.path.join(tmp, "stream.bin")
        quoted_stream = stream_path.replace("\\", "\\\\")
        stream_copy = os.path.join(tmp, "stream-copy.bin")
        quoted_stream_copy = stream_copy.replace("\\", "\\\\")
        text_stream = os.path.join(tmp, "io-text.bin")
        quoted_text_stream = text_stream.replace("\\", "\\\\")
        check(
            "io file stream",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_stream}", std.fs.OpenMode.WriteUpdate);\n'
            f'std.io.readable(f)\n'
            f'std.io.writable(f)\n'
            f'std.io.seekable(f)\n'
            f'std.io.write_text(f, "hello\\nworld\\n")\n'
            f'std.io.flush(f)\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'let first: any = std.io.read(f, 5);\n'
            f'std.bytes.to_string(first)\n'
            f'std.io.seek(f, 6, {{"whence": std.io.SeekWhence.Set}})\n'
            f'let line: any = std.io.read_line(f);\n'
            f'std.bytes.to_string(line)\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'(std.io.read_all(f, {{"limit": 100}})).length()\n'
            f'std.io.eof(f)\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'std.bytes.to_string(std.io.read_exact(f, 5))\n'
            f'std.io.close(f)\n'
            f'std.io.close(f)\n',
            stdout_all=[
                "= true", "= true", "= true", "= 12",
                "= hello", "= world", "= 12", "= true",
                "= hello", "= true", "= false",
            ],
        )
        check(
            "io text api",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_text_stream}", std.fs.OpenMode.WriteUpdate);\n'
            f'std.io.write_text(f, "hello\\n", {{"encoding": "utf-8"}})\n'
            f'std.io.flush(f)\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'std.io.read_text(f, 16, {{"encoding": "utf-8"}})\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'std.io.read_line_text(f, {{"encoding": "utf-8"}})\n'
            f'std.io.close(f)\n',
            stdout_all=["= 6", "= 0", "= hello\n", "= hello", "= true"],
        )
        check(
            "io task variants",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.WriteUpdate);\n'
            f'await std.io.write_text_async(f, "hello\\n")\n'
            f'await std.io.flush_async(f)\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'await std.io.read_text_async(f, 16)\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'await std.io.read_line_text_async(f)\n'
            f'await std.io.close_async(f)\n',
            stdout_all=["= 6", "= 0", "= hello\n", "= hello", "= true"],
        )
        check(
            "io composite task api",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_text_stream}", std.fs.OpenMode.WriteUpdate);\n'
            f'await std.io.write_all_async(f, std.bytes.from_string('
            f'"hello\\nworld\\n"))\n'
            f'await std.io.flush_async(f)\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'std.bytes.to_string(await std.io.read_exact_async(f, 5))\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'(await std.io.read_all_async(f, {{"limit": 100}})).length()\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'let line: any = await std.io.read_line_async(f);\n'
            f'std.bytes.to_string(line)\n'
            f'await std.io.close_async(f)\n'
            f'let src = std.fs.open("{quoted_text_stream}", std.fs.OpenMode.Read);\n'
            f'let dst = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.WriteUpdate);\n'
            f'await std.io.copy_async(src, dst)\n'
            f'await std.io.close_async(dst)\n'
            f'await std.io.close_async(src)\n'
            f'let check = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.Read);\n'
            f'std.bytes.to_string(std.io.read_all(check, {{"limit": 100}}))\n'
            f'std.io.close(check)\n',
            stdout_all=[
                "= 12", "= hello", "= 12", "= hello", "= true",
                "= 12", "= true", "= true", "= hello\nworld\n", "= true",
            ],
        )
        check(
            "io structured error kind",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_text_stream}", std.fs.OpenMode.Read);\n'
            f'let r = std.result.capture(func() {{ '
            f'return std.io.read_exact(f, 100); }});\n'
            f'std.error.kind(std.result.error(r))\n'
            f'std.io.close(f)\n',
            stdout_all=["= io.unexpected_eof", "= true"],
        )
        check(
            "io file eof read",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_stream}", std.fs.OpenMode.Read);\n'
            f'(std.io.read(f, 100)).length()\n'
            f'std.io.eof(f)\n'
            f'std.io.read(f, 100) == null\n'
            f'std.io.close(f)\n',
            stdout_all=["= 12", "= true", "= true", "= true"],
        )
        check(
            "io copy",
            f'import std;\n'
            f'let src = std.fs.open("{quoted_stream}", std.fs.OpenMode.Read);\n'
            f'let dst = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.WriteUpdate);\n'
            f'std.io.copy(src, dst)\n'
            f'std.io.close(dst)\n'
            f'std.io.close(src)\n'
            f'let check = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.Read);\n'
            f'std.bytes.to_string(std.io.read_all(check, {{"limit": 100}})) == "hello\\nworld\\n"\n'
            f'std.io.close(check)\n',
            stdout_all=["= 12", "= true", "= true", "= true", "= true"],
        )
        copy_src = os.path.join(tmp, "copy-direction.txt")
        quoted_copy_src = copy_src.replace("\\", "\\\\")
        copy_dst = os.path.join(tmp, "copy-direction-dst.txt")
        quoted_copy_dst = copy_dst.replace("\\", "\\\\")
        check(
            "io copy direction",
            f'import std;\n'
            f'std.fs.write_text("{quoted_copy_src}", "copied bytes");\n'
            f'let src = std.fs.open("{quoted_copy_src}", std.fs.OpenMode.Read);\n'
            f'let dst = std.fs.open("{quoted_copy_dst}", std.fs.OpenMode.Write);\n'
            'let n = std.io.copy(src, dst);\n'
            'let r = std.result.capture(func() { return '
            'std.io.copy(dst, src); });\n'
            'std.console.write_line(str(n));\n'
            'std.error.kind(std.result.error(r));\n'
            'std.io.close(dst);\n'
            'std.io.close(src);\n'
            f'std.fs.read_text("{quoted_copy_dst}")\n',
            stdout_all=["12", "= io.error", "= true", "= true",
                        "= copied bytes"],
        )
        check(
            "io buffered read",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_stream}", std.fs.OpenMode.Read);\n'
            f'let r = std.io.buffered(f, {{"size": 4}});\n'
            f'let c0: any = std.io.read(r, 2);\n'
            f'let c1: any = std.io.read(r, 2);\n'
            f'let c2: any = std.io.read(r, 2);\n'
            f'let c3: any = std.io.read(r, 2);\n'
            f'let c4: any = std.io.read(r, 2);\n'
            f'let c5: any = std.io.read(r, 2);\n'
            f'std.bytes.hex(c0)\n'
            f'std.bytes.hex(c1)\n'
            f'std.bytes.hex(c2)\n'
            f'std.bytes.hex(c3)\n'
            f'std.bytes.hex(c4)\n'
            f'std.bytes.hex(c5)\n'
            f'std.io.read(r, 2) == null\n'
            f'std.io.eof(r)\n'
            f'std.io.close(r)\n',
            stdout_all=[
                "= 6865", "= 6c6c", "= 6f0a", "= 776f", "= 726c",
                "= 640a", "= true", "= true", "= true",
            ],
        )
        check(
            "io buffered write close flush",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.WriteUpdate);\n'
            f'let w = std.io.buffered(f, {{"size": 4}});\n'
            f'std.io.write_text(w, "buffered data")\n'
            f'std.io.close(w)\n'
            f'let check = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.Read);\n'
            f'std.bytes.to_string(std.io.read_all(check, {{"limit": 100}}))\n'
            f'std.io.close(check)\n',
            stdout_all=["= 13", "= true", "= buffered data", "= true"],
        )
        check(
            "io seek tell",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_stream}", std.fs.OpenMode.Read);\n'
            f'std.io.tell(f)\n'
            f'std.io.seek(f, 6, {{"whence": std.io.SeekWhence.Set}})\n'
            f'std.io.tell(f)\n'
            f'std.bytes.to_string(std.io.read_exact(f, 1))\n'
            f'std.io.seek(f, 0, {{"whence": std.io.SeekWhence.Set}})\n'
            f'std.io.tell(f)\n'
            f'std.io.close(f)\n',
            stdout_all=["= 0", "= 6", "= 6", "= w", "= 0", "= 0", "= true"],
        )
        check(
            "io buffered seek tell",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_stream}", std.fs.OpenMode.Read);\n'
            f'let b = std.io.buffered(f, {{"size": 4}});\n'
            f'std.io.tell(b)\n'
            f'let head: any = std.io.read(b, 2);\n'
            f'std.bytes.to_string(head)\n'
            f'std.io.tell(b)\n'
            f'std.io.seek(b, 6, {{"whence": std.io.SeekWhence.Set}})\n'
            f'std.io.tell(b)\n'
            f'std.bytes.to_string(std.io.read_exact(b, 1))\n'
            f'std.io.close(b)\n',
            stdout_all=["= 0", "= he", "= 2", "= 6", "= 6", "= w", "= true"],
        )
        check(
            "io file async",
            f'import std;\n'
            f'let w = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.WriteUpdate);\n'
            f'await std.io.write_text_async(w, "file async data")\n'
            f'std.io.close(w)\n'
            f'let r = std.fs.open("{quoted_stream_copy}", std.fs.OpenMode.Read);\n'
            f'let first: any = await std.io.read_async(r, 4);\n'
            f'std.bytes.to_string(first)\n'
            f'(await std.io.read_async(r, 100)).length()\n'
            f'await std.io.read_async(r, 100) == null\n'
            f'std.io.eof(r)\n'
            f'std.io.close(r)\n',
            stdout_all=[
                "= 15", "= true", "= file", "= 11", "= true",
                "= true", "= true",
            ],
        )
        check(
            "io file async pending",
            f'import std;\n'
            f'let f = std.fs.open("{quoted_stream}", std.fs.OpenMode.Read);\n'
            f'let t = launch std.io.read_async(f, 4);\n'
            f'std.io.read(f, 1)\n',
            stderr="pending async operation",
        )
        check(
            "io stdio async stdout",
            'import std;\n'
            'let n = await std.io.write_text_async(std.io.stdout, '
            '"stdio async ok\\n", {"timeout_ms": 1000});\n'
            'let r = std.result.capture(func() { '
            'return std.io.close(std.io.stdout); });\n'
            'std.error.kind(std.result.error(r))\n',
            stdout_all=["stdio async ok", "= io.not_closable"],
        )
        check(
            "io stdio async no async on stdin write",
            'import std;\n'
            'let r = std.result.capture(func() { return '
            'await std.io.write_text_async(std.io.stdin, "x"); });\n'
            'std.error.kind(std.result.error(r))\n',
            stdout_all=["= io.not_writable"],
        )
        stdio_script = os.path.join(tmp, "stdio_task.ski")
        with open(stdio_script, "w", encoding="utf-8") as handle:
            handle.write(
                'import std;\n'
                'let line: any = await std.io.read_line_async(std.io.stdin, '
                '{"timeout_ms": 1000});\n'
                'std.console.write(std.bytes.to_string(line));\n'
                'std.console.write("|");\n'
                'let n = await std.io.write_text_async(std.io.stderr, '
                '"err-task\\n", {"timeout_ms": 1000});\n'
                'std.console.write(str(n));\n'
            )
        proc = subprocess.run(
            [BIN, stdio_script], input=b"from pipe\n", capture_output=True,
            timeout=5)
        stdout = proc.stdout.decode("utf-8", errors="replace").replace(
            "\r\n", "\n")
        stderr = proc.stderr.decode("utf-8", errors="replace").replace(
            "\r\n", "\n")
        assert proc.returncode == 0, (
            "io stdio async stdin/stderr: expected exit 0, got "
            f"{proc.returncode}\nstdout:\n{stdout}\nstderr:\n{stderr}")
        assert "from pipe|9" in stdout, (
            f"io stdio async stdin: missing read result, stdout:\n{stdout}")
        assert "err-task" in stderr, (
            f"io stdio async stderr: missing write, stderr:\n{stderr}")
        check(
            "io stream type",
            "import std;\nstd.io.read(42, 10)\n",
            stderr="type error: expected stream, got int",
        )
        handle_path = os.path.join(tmp, "handle.txt")
        quoted_handle = handle_path.replace("\\", "\\\\")
        check(
            "file handle seek from end via std.io",
            f'let h = std.fs.open("{quoted_handle}", std.fs.OpenMode.WriteUpdate);\n'
            'std.io.write_text(h, "hello");\n'
            'std.io.seek(h, -1, {"whence": std.io.SeekWhence.End});\n'
            'std.io.read_text(h, 1)\n',
            stdout="= o",
        )
        check(
            "file handle close invalidates copies via std.io",
            f'let h = std.fs.open("{quoted_handle}", std.fs.OpenMode.Read);\n'
            "let g = h;\n"
            "std.io.close(h);\n"
            "std.io.read(g, 1)\n",
            stderr="file is closed",
        )
        check(
            "file handle factory via std.io",
            "func open_file(path, mode) {\n"
            "  let h = std.fs.open(path, mode);\n"
            "  func write(s) { return std.io.write_text(h, s); }\n"
            '  func seek(n) { return std.io.seek(h, n, {"whence": std.io.SeekWhence.Set}); }\n'
            "  func read(n) { return std.io.read_text(h, n); }\n"
            "  func close() { return std.io.close(h); }\n"
            '  return {"write": write, "seek": seek, "read": read, '
            '"close": close};\n'
            "}\n"
            f'let f = open_file("{quoted_handle}", std.fs.OpenMode.WriteUpdate);\n'
            'f["write"]("abcdef");\n'
            "f[\"seek\"](0);\n"
            "f[\"read\"](3);\n"
            "f[\"close\"]()\n",
            stdout="= abc",
        )
        check("std.fs open arity", 'std.fs.open("x")\n',
              stderr="std.fs.open expects 2 or 3 arguments, got 1")
        fs_root = os.path.join(tmp, "fs-api")
        quoted_fs_root = fs_root.replace("\\", "\\\\").replace('"', '\\"')
        check(
            "std.fs open_mode parser",
            'std.enum.tag(std.fs.open_mode("a+"))\n',
            stdout="= std.fs.OpenMode.AppendUpdate")
        check(
            "std.io seek_whence parser",
            'std.enum.tag(std.io.seek_whence("current"))\n',
            stdout="= std.io.SeekWhence.Current")
        check(
            "std.encoding error_mode parser",
            'std.enum.tag(std.encoding.error_mode("replace"))\n',
            stdout="= std.encoding.ErrorMode.Replace")
        check(
            "std.io seek_whence rejects junk",
            'std.io.seek_whence("nope")\n',
            stderr='std.io.seek_whence must be "set", "current", or "end"')
        check(
            "std.encoding error_mode rejects junk",
            'std.encoding.error_mode("nope")\n',
            stderr="std.encoding.error_mode must be")
        check(
            "std.io seek whence must be enum",
            "import std;\n"
            f'let f = std.fs.open("{quoted_text_stream}", std.fs.OpenMode.Read);\n'
            'std.io.seek(f, 0, {"whence": 0})\n',
            stderr="std.io.seek option whence must be std.io.SeekWhence")
        check(
            "std.io text errors must be enum",
            "import std;\n"
            f'std.io.read_text(std.fs.open("{quoted_text_stream}", '
            'std.fs.OpenMode.Read), 4, {"errors": "replace"})\n',
            stderr="option errors must be std.encoding.ErrorMode")
        check(
            "std.fs text errors must be enum",
            "import std;\n"
            f'std.fs.read_text("{quoted_invalid_text}", '
            '{"encoding": "gbk", "errors": "replace"})\n',
            stderr="option errors must be std.encoding.ErrorMode")
        check(
            "std.fs mkdir stat and listdir options",
            "import std;\n"
            f'let root = "{quoted_fs_root}";\n'
            'let first = std.fs.mkdir(root + "/a/b", {"recursive": true});\n'
            'let second = std.fs.mkdir(root + "/a/b", {"recursive": true});\n'
            'std.fs.write_text(root + "/a/b/a.txt", "first");\n'
            'std.fs.write_text(root + "/a/b/b.bin", "second");\n'
            'let st = std.fs.stat(root + "/a/b/a.txt", {});\n'
            'std.console.write_line("mkdir=" + str(first) + "," + str(second));\n'
            'std.console.write_line("stat=" + std.enum.tag(st["kind"]) + "," + str(st["size"]) + '
            '"," + str(std.dict.has(st, "mtime_ns") == 1));\n'
            'std.console.write_line("listdir=" + '
            'str(std.fs.listdir(root + "/a/b", {})));\n'
            'std.console.write_line("absolute=" + str('
            'std.fs.listdir(root + "/a/b", '
            '{"absolute": true, "sorted": false}).length() == 2));\n'
            'std.console.write_line("dir_kind=" + '
            'std.enum.tag(std.fs.stat(root + "/a/b", {})["kind"]));\n',
            stdout_all=["mkdir=true,false", "stat=std.fs.FileKind.File,5,true",
                        "listdir=[a.txt, b.bin]", "absolute=true",
                        "dir_kind=std.fs.FileKind.Dir"],
        )
        check(
            "std.fs mkdir exist_ok false",
            "import std;\n"
            f'let root = "{quoted_fs_root}";\n'
            'std.fs.mkdir(root + "/exist-ok", {"recursive": true});\n'
            'let r = std.result.capture(func() { return '
            'std.fs.mkdir(root + "/exist-ok", {"exist_ok": false}); });\n'
            'std.error.kind(std.result.error(r))\n',
            stdout="= fs.already_exists",
        )
        check(
            "std.fs remove directory requires recursive",
            "import std;\n"
            f'let root = "{quoted_fs_root}";\n'
            'std.fs.mkdir(root + "/plain-dir");\n'
            'let r = std.result.capture(func() { return '
            'std.fs.remove(root + "/plain-dir", {}); });\n'
            'std.error.kind(std.result.error(r))\n',
            stdout="= fs.is_dir",
        )
        check(
            "std.fs copy rename and remove options",
            "import std;\n"
            f'let root = "{quoted_fs_root}";\n'
            'std.fs.mkdir(root + "/ops", {"recursive": true});\n'
            'std.fs.write_text(root + "/ops/a.txt", "copy me");\n'
            'let copied = std.fs.copy(root + "/ops/a.txt", '
            'root + "/ops/b.txt", {});\n'
            'let overwritten = std.fs.copy(root + "/ops/a.txt", '
            'root + "/ops/b.txt", {"overwrite": true});\n'
            'let renamed = std.fs.rename(root + "/ops/b.txt", '
            'root + "/ops/c.txt", {});\n'
            'let renamed_exists = std.fs.exists(root + "/ops/c.txt");\n'
            'let removed = std.fs.remove(root + "/ops/c.txt", {});\n'
            'let missing = std.fs.remove(root + "/ops/c.txt", '
            '{"missing_ok": true});\n'
            'std.console.write_line("copy=" + str(copied) + "," + '
            'str(overwritten));\n'
            'std.console.write_line("rename=" + str(renamed) + "," + '
            'str(renamed_exists));\n'
            'std.console.write_line("remove=" + str(removed) + "," + '
            'str(missing));\n'
            'std.fs.mkdir(root + "/tree/src/nested", {"recursive": true});\n'
            'std.fs.write_text(root + "/tree/src/one.txt", "abc");\n'
            'std.fs.write_text(root + "/tree/src/nested/two.txt", "de");\n'
            'let tree = std.fs.copy(root + "/tree/src", '
            'root + "/tree/dst", {"recursive": true});\n'
            'std.console.write_line("tree=" + str(tree) + "," + str(std.fs.exists('
            'root + "/tree/dst/nested/two.txt")));\n'
            'let tree_removed = std.fs.remove(root + "/tree", '
            '{"recursive": true, "missing_ok": true});\n'
            'std.console.write_line("tree_removed=" + str(tree_removed) + "," + '
            'str(std.fs.exists(root + "/tree")));\n',
            stdout_all=["copy=7,7", "rename=null,true", "remove=true,false",
                        "tree=5,true", "tree_removed=true,false"],
        )
        check(
            "std.fs which glob and mkdtemp options",
            "import std;\n"
            "import std.path;\n"
            f'let root = "{quoted_fs_root}";\n'
            'let exe = std.fs.which(std.sys.executable());\n'
            'let missing = std.fs.which("definitely-not-a-real-tool-xyz");\n'
            'std.console.write_line("which=" + str(exe != null) + "," + '
            'str(missing));\n'
            'std.fs.mkdir(root + "/search/nested", {"recursive": true});\n'
            'std.fs.write_text(root + "/search/a.txt", "x");\n'
            'std.fs.write_text(root + "/search/nested/b.txt", "y");\n'
            'let simple = std.fs.glob(root + "/search/*.txt", {});\n'
            'let recursive = std.fs.glob(root + "/search/**/*.txt", '
            '{"recursive": true});\n'
            'let none = std.fs.glob(root + "/search/no-match-*", {});\n'
            'std.console.write_line("glob=" + str((simple).length() == 1) + "," + '
            'str((recursive).length() > 1) + "," + '
            'str((none).length() == 0));\n'
            'let temp = std.fs.mkdtemp({"prefix": "ski-io-"});\n'
            'std.console.write_line("mkdtemp=" + '
            'std.enum.tag(std.fs.stat(temp, {})["kind"]) + "," + str('
            'std.string.starts_with(path.basename(temp, {"style": path.HOST}), '
            '"ski-io-") == 1));\n'
            'std.console.write_line("mkdtemp_removed=" + str(std.fs.remove(temp, '
            '{"recursive": true, "missing_ok": true})));\n',
            stdout_all=["which=true,null", "glob=true,true,true",
                        "mkdtemp=std.fs.FileKind.Dir,true", "mkdtemp_removed=true"],
        )
        check(
            "std.fs which and glob no-match exact results",
            "import std;\n"
            'str(std.fs.which("definitely-not-a-real-tool-xyz") == null)\n'
            f'str(std.fs.glob("{quoted_fs_root}/search/no-match-*", '
            '{}) == [])\n',
            stdout_all=["= true", "= true"],
        )
        tasks_root = os.path.join(tmp, "fs-tasks")
        quoted_tasks_root = tasks_root.replace("\\", "\\\\").replace('"', '\\"')
        check(
            "std.fs task variants with timeout_ms",
            "import std;\n"
            "import std.path;\n"
            f'let root = "{quoted_tasks_root}";\n'
            'let a = await std.fs.mkdir_async(root + "/d", '
            '{"recursive": true, "timeout_ms": 1000});\n'
            'let w = await std.fs.write_text_async(root + "/d/a.txt", "abc", '
            '{"timeout_ms": 1000});\n'
            'let wb = await std.fs.write_bytes_async(root + "/d/b.bin", '
            'std.bytes.from_hex("00ff"), {"timeout_ms": 1000});\n'
            'let at = await std.fs.append_text_async(root + "/d/a.txt", "de", '
            '{"timeout_ms": 1000});\n'
            'let ab = await std.fs.append_bytes_async(root + "/d/b.bin", '
            'std.bytes.from_hex("10"), {"timeout_ms": 1000});\n'
            'let rt = await std.fs.read_text_async(root + "/d/a.txt", '
            '{"timeout_ms": 1000});\n'
            'let rb = std.bytes.hex(await std.fs.read_bytes_async(root + "/d/b.bin", '
            '{"timeout_ms": 1000}));\n'
            'let ex = await std.fs.exists_async(root + "/d/a.txt", '
            '{"timeout_ms": 1000});\n'
            'let st = await std.fs.stat_async(root + "/d/a.txt", '
            '{"timeout_ms": 1000});\n'
            'let ld = await std.fs.listdir_async(root + "/d", '
            '{"timeout_ms": 1000});\n'
            'let cp = await std.fs.copy_async(root + "/d/a.txt", '
            'root + "/d/c.txt", {"overwrite": true, '
            '"timeout_ms": 1000});\n'
            'let rn = await std.fs.rename_async(root + "/d/c.txt", '
            'root + "/d/e.txt", {"timeout_ms": 1000});\n'
            'let gl = await std.fs.glob_async(root + "/d/*.txt", '
            '{"timeout_ms": 1000});\n'
            'let wh = await std.fs.which_async("definitely-not-a-real-tool-xyz", '
            '{"timeout_ms": 1000});\n'
            'let td = await std.fs.mkdtemp_async({"prefix": "task-", '
            '"timeout_ms": 1000});\n'
            'let rm1 = await std.fs.remove_async(root + "/d/e.txt", '
            '{"timeout_ms": 1000});\n'
            'let rm2 = await std.fs.remove_async(root + "/d", '
            '{"recursive": true, "missing_ok": true, '
            '"timeout_ms": 1000});\n'
            'let rmtemp = await std.fs.remove_async(td, '
            '{"recursive": true, "missing_ok": true, '
            '"timeout_ms": 1000});\n'
            'std.console.write_line("mkdir=" + str(a));\n'
            'std.console.write_line("writes=" + str(w) + "," + str(wb) + "," + '
            'str(at) + "," + str(ab));\n'
            'std.console.write_line("reads=" + rt + "," + rb);\n'
            'std.console.write_line("exists_stat=" + str(ex) + "," + '
            'std.enum.tag(st["kind"]) + '
            '"," + str(st["size"]));\n'
            'std.console.write_line("listdir=" + str((ld).length()));\n'
            'std.console.write_line("copy_rename=" + str(cp) + "," + str(rn));\n'
            'std.console.write_line("glob_which=" + str((gl).length()) + "," + '
            'str(wh));\n'
            'std.console.write_line("mkdtemp=" + str(std.string.starts_with('
            'path.basename(td, {"style": path.HOST}), "task-") == 1));\n'
            'std.console.write_line("remove=" + str(rm1) + "," + str(rm2) + "," + '
            'str(rmtemp));\n',
            stdout_all=["mkdir=true", "writes=3,2,2,1",
                        "reads=abcde,00ff10", "exists_stat=true,std.fs.FileKind.File,5",
                        "listdir=2", "copy_rename=5,null",
                        "glob_which=2,null", "mkdtemp=true",
                        "remove=true,true,true"],
        )
        check(
            "std.fs structured error kinds",
            "import std;\n"
            'func kind(f) {\n'
            '  let r = std.result.capture(f);\n'
            '  return std.error.kind(std.result.error(r));\n'
            '}\n'
            f'let root = "{quoted_fs_root}/errors";\n'
            'std.fs.mkdir(root, {"recursive": true});\n'
            'std.fs.write_text(root + "/file.txt", "x");\n'
            'std.console.write_line("read_missing=" + kind(func() { return '
            'std.fs.read_text(root + "/missing"); }));\n'
            'std.console.write_line("write_missing_dir=" + kind(func() { return '
            'std.fs.write_text(root + "/missing/x", "y"); }));\n'
            'std.console.write_line("read_bytes_missing=" + kind(func() { return '
            'std.fs.read_bytes(root + "/missing"); }));\n'
            'std.console.write_line("mkdir_not_dir=" + kind(func() { return '
            'std.fs.mkdir(root + "/file.txt", {"recursive": true}); }));\n'
            'std.console.write_line("remove_missing=" + kind(func() { return '
            'std.fs.remove(root + "/missing"); }));\n'
            'std.console.write_line("rename_exists=" + kind(func() { return '
            'std.fs.rename(root + "/file.txt", root + "/file.txt"); }));\n'
            'std.console.write_line("copy_dir=" + kind(func() { return '
            'std.fs.copy(root, root + "/copy", {}); }));\n'
            'std.console.write_line("glob_recursive=" + kind(func() { return '
            'std.fs.glob(root + "/**/*.txt"); }));\n'
            'std.console.write_line("open_mode=" + kind(func() { return '
            'std.fs.open_mode("rb"); }));\n'
            'std.console.write_line("open_option=" + kind(func() { return '
            'std.fs.open(root + "/file.txt", std.fs.OpenMode.Read, {"nope": 1}); }));\n'
            'std.console.write_line("mkdtemp_prefix=" + kind(func() { return '
            'std.fs.mkdtemp({"prefix": "a/b"}); }));\n',
            stdout_all=["read_missing=fs.not_found",
                        "write_missing_dir=fs.not_found",
                        "read_bytes_missing=fs.not_found",
                        "mkdir_not_dir=fs.not_dir",
                        "remove_missing=fs.not_found",
                        "rename_exists=fs.already_exists",
                        "copy_dir=fs.is_dir",
                        "glob_recursive=fs.invalid_option",
                        "open_mode=fs.invalid_mode",
                        "open_option=fs.invalid_option",
                        "mkdtemp_prefix=fs.invalid_path"],
        )
        watch_root = os.path.join(tmp, "fs-watch")
        quoted_watch_root = watch_root.replace("\\", "\\\\").replace('"', '\\"')
        check(
            "std.fs.watch directory events and close",
            "import std;\n"
            f'let root = "{quoted_watch_root}";\n'
            'std.fs.mkdir(root + "/sync", {"recursive": true});\n'
            'let w = std.fs.watch(root + "/sync", {});\n'
            'std.fs.write_text(root + "/sync/a.txt", "hello");\n'
            'let events = w.events(2000);\n'
            'std.console.write_line("events=" + str(events.length() > 0));\n'
            'std.console.write_line("first=" + std.enum.tag(events[0]["type"]));\n'
            'std.console.write_line("path=" + str(std.string.ends_with('
            'events[0]["path"], "a.txt")));\n'
            'std.console.write_line("close=" + str(w.close()) + "," + '
            'str(w.close()));\n',
            stdout_all=["events=true", "first=std.fs.WatchEventType.Create", "path=1",
                        "close=true,true"],
        )
        check(
            "std.fs.watch zero timeout",
            "import std;\n"
            f'let root = "{quoted_watch_root}";\n'
            'std.fs.mkdir(root + "/timeout", {"recursive": true});\n'
            'let w = std.fs.watch(root + "/timeout", {});\n'
            'std.console.write_line("timeout=" + '
            'str(w.events(0).length() == 0));\n'
            'w.close();\n',
            stdout="timeout=true",
        )
        check(
            "std.fs.watch events_async",
            "import std;\n"
            f'let root = "{quoted_watch_root}";\n'
            'std.fs.mkdir(root + "/task", {"recursive": true});\n'
            'let w = std.fs.watch(root + "/task", {});\n'
            'let t = launch w.events_async(2000);\n'
            'std.fs.write_text(root + "/task/b.txt", "hello");\n'
            'let events = t.wait();\n'
            'std.console.write_line("task_events=" + '
            'str(events.length() > 0));\n'
            'w.close();\n',
            stdout="task_events=true",
        )
        check(
            "std.fs.watch filter",
            "import std;\n"
            f'let root = "{quoted_watch_root}";\n'
            'std.fs.mkdir(root + "/filter", {"recursive": true});\n'
            'let w = std.fs.watch(root + "/filter", '
            '{"filter": "keep*.txt"});\n'
            'std.fs.write_text(root + "/filter/skip.log", "x");\n'
            'std.fs.write_text(root + "/filter/keep.txt", "y");\n'
            'let events = w.events(2000);\n'
            'let ok = events.length() > 0;\n'
            'for event in events {\n'
            '  if (!std.string.ends_with(event["path"], "keep.txt")) {\n'
            '    ok = false;\n'
            '  }\n'
            '}\n'
            'std.console.write_line("filter=" + str(ok));\n'
            'w.close();\n',
            stdout="filter=true",
        )
        check(
            "std.fs.watch recursive",
            "import std;\n"
            f'let root = "{quoted_watch_root}";\n'
            'std.fs.mkdir(root + "/rec/sub", {"recursive": true});\n'
            'let w = std.fs.watch(root + "/rec", {"recursive": true});\n'
            'std.fs.write_text(root + "/rec/sub/deep.txt", "z");\n'
            'let events = w.events(2000);\n'
            'let found = false;\n'
            'for event in events {\n'
            '  if (std.string.ends_with(event["path"], "deep.txt")) {\n'
            '    found = true;\n'
            '  }\n'
            '}\n'
            'std.console.write_line("recursive=" + str(found));\n'
            'w.close();\n',
            stdout="recursive=true",
        )
        check(
            "std.fs.watch file delete and rename",
            "import std;\n"
            f'let root = "{quoted_watch_root}";\n'
            'std.fs.mkdir(root + "/files", {"recursive": true});\n'
            'std.fs.write_text(root + "/files/target.txt", "x");\n'
            'let w = std.fs.watch(root + "/files/target.txt", {});\n'
            'std.fs.rename(root + "/files/target.txt", '
            'root + "/files/renamed.txt", {});\n'
            'let events = w.events(2000);\n'
            'let renamed = false;\n'
            'let old_path = false;\n'
            'for event in events {\n'
            '  if (event["type"] == std.fs.WatchEventType.Rename) {\n'
            '    renamed = true;\n'
            '    if (std.dict.has(event, "old_path") == 1) {\n'
            '      old_path = true;\n'
            '    }\n'
            '  }\n'
            '}\n'
            'std.console.write_line("rename=" + str(renamed) + "," + '
            'str(old_path));\n'
            'w.close();\n'
            'std.fs.write_text(root + "/files/deleted.txt", "y");\n'
            'let d = std.fs.watch(root + "/files/deleted.txt", {});\n'
            'std.fs.remove(root + "/files/deleted.txt", {});\n'
            'let deleted_events = d.events(2000);\n'
            'let deleted = false;\n'
            'for event in deleted_events {\n'
            '  if (event["type"] == std.fs.WatchEventType.Delete) {\n'
            '    deleted = true;\n'
            '  }\n'
            '}\n'
            'std.console.write_line("delete=" + str(deleted));\n'
            'd.close();\n',
            stdout_all=["rename=true,true", "delete=true"],
        )
        check(
            "std.fs.watch structured error kinds",
            "import std;\n"
            'func kind(f) {\n'
            '  let r = std.result.capture(f);\n'
            '  return std.error.kind(std.result.error(r));\n'
            '}\n'
            f'let root = "{quoted_watch_root}";\n'
            'std.fs.mkdir(root + "/errors", {"recursive": true});\n'
            'std.fs.write_text(root + "/errors/file.txt", "x");\n'
            'std.console.write_line("invalid_path=" + kind(func() { return '
            'std.fs.watch(""); }));\n'
            'std.console.write_line("not_found=" + kind(func() { return '
            'std.fs.watch(root + "/errors/missing"); }));\n'
            'std.console.write_line("invalid_option=" + kind(func() { return '
            'std.fs.watch(root + "/errors", {"nope": 1}); }));\n'
            'std.console.write_line("recursive_file=" + kind(func() { return '
            'std.fs.watch(root + "/errors/file.txt", '
            '{"recursive": true}); }));\n',
            stdout_all=["invalid_path=fs.invalid_path",
                        "not_found=fs.not_found",
                        "invalid_option=fs.invalid_option",
                        "recursive_file=fs.invalid_option"],
        )
        check(
            "std.fs open modes are strict",
            "import std;\n"
            'func kind(f) {\n'
            '  let r = std.result.capture(f);\n'
            '  return std.error.kind(std.result.error(r));\n'
            '}\n'
            f'let path = "{quoted_fs_root}/modes.txt";\n'
            'std.fs.write_text(path, "x");\n'
            'func ok(mode) {\n'
            '  let f = std.fs.open(path, mode);\n'
            '  std.io.close(f);\n'
            '  return true;\n'
            '}\n'
            'std.console.write_line("modes=" + str(ok(std.fs.OpenMode.Read)) + "," + '
            'str(ok(std.fs.OpenMode.Write)) + "," + '
            'str(ok(std.fs.OpenMode.Append)) + "," + '
            'str(ok(std.fs.OpenMode.ReadUpdate)) + "," + '
            'str(ok(std.fs.OpenMode.WriteUpdate)) + "," + '
            'str(ok(std.fs.OpenMode.AppendUpdate)));\n'
            'std.console.write_line("bad_rb=" + kind(func() { return '
            'std.fs.open_mode("rb"); }));\n'
            'std.console.write_line("bad_wb=" + kind(func() { return '
            'std.fs.open_mode("wb"); }));\n'
            'std.console.write_line("bad_rt=" + kind(func() { return '
            'std.fs.open_mode("rt"); }));\n',
            stdout_all=["modes=true,true,true,true,true,true",
                        "bad_rb=fs.invalid_mode", "bad_wb=fs.invalid_mode",
                        "bad_rt=fs.invalid_mode"],
        )

    proc = run("func bad() { 1/0; }\nbad() + 1\n")
    assert "division by zero" in proc.stderr
    assert "cannot add null" not in proc.stderr

    proc = run(
        "func f(n) { if (n == 0) { return 1/0; } return f(n - 1); }\n"
        "f(3)\n"
    )
    assert "division by zero" in proc.stderr
    assert "maximum recursion depth" not in proc.stderr

    proc = run('1/0; std.console.write("after");\n')
    assert "division by zero" in proc.stderr
    assert "after" not in proc.stdout


    check("int conversion from float", "int(2.9)\n", stdout="= 2")
    check("int conversion truncates toward zero", "int(-2.9)\n", stdout="= -2")
    check("int conversion from string", 'int("  -42  ")\n', stdout="= -42")
    check("float conversion from int", "float(3)\n", stdout="= 3.0")
    check("float conversion from string", 'float("1.5")\n', stdout="= 1.5")
    check("str conversion of float", "str(1.0)\n", stdout="= 1.0")
    check("str conversion of list", "str([1, 2])\n", stdout="= [1, 2]")
    check("int conversion rejects float string", 'int("4.2")\n',
          stderr="int() cannot convert")
    check("int conversion out of range", "int(9223372036854775808.0)\n",
          stderr="int() value out of range")
    check("int conversion from int64 string",
          'int("9223372036854775807")\n', stdout="= 9223372036854775807")

    check("format basic", 'std.string.format("x = {}", 3)\n', stdout="= x = 3")
    check("format multiple", 'std.string.format("{} + {} = {}", 1, 2, 3)\n',
          stdout="= 1 + 2 = 3")
    check("format positional", 'std.string.format("{1} {0}", "a", "b")\n',
          stdout="= b a")
    check("format escaped braces", 'std.string.format("{{}} = {}", 1)\n',
          stdout="= {} = 1")
    check("format float precision", 'std.string.format("{:.2f}", 1.5)\n',
          stdout="= 1.50")
    check("format integer type", 'std.string.format("{:d}", 42)\n', stdout="= 42")
    check("format hex", 'std.string.format("{:x} {:X}", 255, 255)\n', stdout="= ff FF")
    check("format width", 'std.string.format("[{:>6}]", "hi")\n', stdout="= [    hi]")
    check("format center", 'std.string.format("[{:*^8}]", "hi")\n', stdout="= [***hi***]")
    check("format zero padding", 'std.string.format("{:08}", -42)\n', stdout="= -0000042")
    check("format utf8 width", 'std.string.format("[{:4}]", "你")\n', stdout="= [你   ]")
    check("format utf8 precision", 'std.string.format("{:.2s}", "你好ab")\n',
          stdout="= 你好")
    check("format extra args ignored", 'std.string.format("{}", 1, 2)\n', stdout="= 1")
    check("format too few args", 'std.string.format("{} {}", 1)\n',
          stderr="out of range")
    check("format mixed numbering", 'std.string.format("{} {0}", 1)\n',
          stderr="cannot mix")
    check("format unmatched brace", 'std.string.format("{")\n', stderr="unmatched")
    check("format unknown type", 'std.string.format("{:q}", 1)\n',
          stderr="unknown format type")
    check("format type mismatch", 'std.string.format("{:d}", "x")\n',
          stderr="requires an integer")
    check("format precision requires type", 'std.string.format("{:.2}", 1.5)\n',
          stderr="precision requires")
    check("print formatting", 'std.console.print("x = {}", 3)\n', stdout="x = 3")
    check("print raw single argument", 'std.console.print("{{}}")\n', stdout="{{}}")
    check("print multi-arg formatting", 'std.console.print("{} + {} = {}", 1, 2, 3)\n',
          stdout="1 + 2 = 3")
    check("print extra args ignored", 'std.console.print("x", 1)\n', stdout="x")
    check("print non-string format", 'std.console.print(1, 2)\n',
          stderr="first argument must be a string")
    check("console write is raw", 'std.console.write("{{}}")\n', stdout="{{}}")
    check("console write rejects formatting args",
          'std.console.write("x = {}", 3)\n',
          stderr="expects at most 1 argument")
    proc = run('std.console.write("a");\nstd.console.write("b");\n')
    assert proc.stdout == "ab", repr(proc.stdout)
    proc = run('import std;\nstd.console.write("a");\nstd.console.write("b");\n')
    assert proc.stdout == "ab", repr(proc.stdout)
    check("println single argument", 'std.console.print_line("hello")\n', stdout="hello\n")
    check("println formatting", 'std.console.print_line("x = {}", 3)\n', stdout="x = 3\n")
    check("println empty", "std.console.print_line()\n", stdout="\n")
    check("println appends one newline",
          'std.console.print_line("a");\nstd.console.print_line("b");\n', stdout="a\nb\n")
    check("println non-string format", "std.console.print_line(1, 2)\n",
          stderr="first argument must be a string")
    check("console write_line via import", 'import std;\nstd.console.write_line("io")\n',
          stdout="io\n")
    check("console write returns null", 'import std;\nstd.console.write("x") == null\n',
          stdout="= true")
    check("console write_line returns null",
          'import std;\nstd.console.write_line("x") == null\n',
          stdout_all=["x", "= true"])
    check("console read_line from stdin",
          'import std;\nstd.console.read_line()\nhello\n', stdout="= hello")
    check("format stays in std.string", 'import std;\nstd.string.format("{}", 7)\n',
          stdout="= 7")
    check("old io print removed", 'import std;\nstd.io.print("x")\n',
          stderr="key not found")
    check("old io println removed", 'import std;\nstd.io.println("x")\n',
          stderr="key not found")
    check("old io input removed", 'import std;\nstd.io.input()\n',
          stderr="key not found")
    check("old io format removed", 'import std;\nstd.io.format("{}", 1)\n',
          stderr="key not found")
    check("console has no format", 'import std;\nstd.console.format("{}", 1)\n',
          stderr="key not found")
    check("builtin arity", "std.math.sqrt(4,9)\n", stderr="expects 1 argument")
    check("return outside", "return 5;\n", stderr="return outside function")
    check("break outside", "break;\n", stderr="break outside loop")
    check("mystery character", "1 ` 2\n",
          stderr="lexical error: unexpected character '`' (0x60)")
    check("placeholder outside call", "1 $ 2\n",
          stderr="syntax error: unexpected $")

    # Unterminated strings must never hang or crash.
    check("unterminated string newline", 'std.console.write("unterminated)\n',
          stderr="unterminated string literal")
    proc = run('std.console.write("unterminated)', timeout=5)
    assert "unterminated string literal" in proc.stderr
    assert "Segmentation fault" not in proc.stderr

    check("empty input", "", code=0)
    check("empty block statement", "{ ; }\n", code=0)
    check("empty if block", "if (1) {}\n", code=0)
    check("empty if else blocks", "if (0) {} else {}\n", code=0)
    check("empty while body", "while (0) {}\n", code=0)
    check("empty for body", "for (let i = 0; i < 1; i = i + 1) {}\n", code=0)
    check("empty func body", "func f() {}\nf()\n", code=0)
    check("empty package body", "package pkg {}\n", code=0)
    check("empty dict in expression", "({}).length()\n", stdout="= 0")
    check("empty dict as value", 'let d = {"a": {}};\nd["a"]\n',
          stdout="= {}")
    check("empty block inside block", "if (1) { {} }\n", code=0)
    check("utf8 bom", "\ufeff1+2\n", stdout="= 3")
    check("crlf input", "1+2\r\n", stdout="= 3")

    with tempfile.TemporaryDirectory() as tmp:
        def write(rel, text):
            path = os.path.join(tmp, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
            return path

        write("app/aa.ski",
              "package aa { export struct Point { x: int; y: int; } }\n")
        main = write("app/main.ski",
              "import std;\nimport aa;\n"
              "let p = std.struct.decode({\"x\": 1, \"y\": 2}, "
              "\"aa.Point\");\n"
              "std.console.write_line(p);\nstd.console.write_line(std.type.kind_of(p));\n"
              "let q = std.struct.decode({\"x\": 3, \"y\": 4}, "
              "\"Point\");\n"
              "std.console.write_line(q.x);\n")
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == [
            "Point { x: 1, y: 2 }",
            "struct",
            "3",
        ], proc.stdout
        assert proc.stderr == "", proc.stderr

    with tempfile.TemporaryDirectory() as tmp:
        script = os.path.join(tmp, "script.ski")
        with open(script, "w", encoding="utf-8") as f:
            f.write(
                "#!/usr/bin/env ski\nimport std;\n"
                'std.console.write_line("script");\n'
                "1 + 2;\n"
            )
        proc = run_file(script)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "script\n", repr(proc.stdout)
        assert proc.stderr == "", proc.stderr

        bare_script = os.path.join(tmp, "bare.ski")
        with open(bare_script, "w", encoding="utf-8") as f:
            f.write("1 + 2\n")
        proc = run_file(bare_script)
        assert proc.returncode != 0, proc.stdout
        assert "missing ';' after expression" in proc.stderr, proc.stderr

        bom_script = os.path.join(tmp, "bom.ski")
        with open(bom_script, "w", encoding="utf-8") as f:
            f.write("﻿#!/usr/bin/env ski\nimport std;\nstd.console.write_line(\"bom\");\n")
        proc = run_file(bom_script)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "bom\n", repr(proc.stdout)

        input_script = os.path.join(tmp, "input.ski")
        with open(input_script, "w", encoding="utf-8") as f:
            f.write('import std;\nstd.console.print_line(std.console.input("? "));\n')
        proc = subprocess.run(
            [BIN, input_script],
            input="hello\n",
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "? hello\n", repr(proc.stdout)

        if sys.platform != "win32":
            executable = os.path.abspath(BIN)
            if " " not in executable:
                shebang_script = os.path.join(tmp, "shebang.ski")
                with open(shebang_script, "w", encoding="utf-8") as f:
                    f.write(
                        f"#!{executable}\nimport std;\n"
                        'std.console.write_line("shebang");\n'
                    )
                os.chmod(shebang_script, 0o755)
                proc = subprocess.run(
                    [shebang_script],
                    text=True,
                    encoding="utf-8",
                    capture_output=True,
                    timeout=5,
                )
                assert proc.returncode == 0, proc.stderr
                assert proc.stdout == "shebang\n", repr(proc.stdout)

    proc = subprocess.run(
        [BIN, "-"],
        input='import std;\nstd.console.write_line("stdin-script");\n',
        text=True,
        encoding="utf-8",
        capture_output=True,
        timeout=5,
    )
    assert proc.returncode == 0, proc.stderr
    assert proc.stdout == "stdin-script\n", repr(proc.stdout)

    with tempfile.TemporaryDirectory() as tmp:
        runtime_script = os.path.join(tmp, "runtime.ski")
        with open(runtime_script, "w", encoding="utf-8") as f:
            f.write('import std;\nstd.console.write_line("a");\n1/0;\n')
        proc = run_file(runtime_script)
        assert proc.returncode == 1, proc.stderr
        assert "3:1: runtime error: division by zero" in proc.stderr, proc.stderr
        assert "  1/0;\n  ^" in proc.stderr, proc.stderr

        nested_script = os.path.join(tmp, "nested.ski")
        with open(nested_script, "w", encoding="utf-8") as f:
            f.write(
                "func g() {\n"
                "  return 10 / 0;\n"
                "}\n"
                "func f() {\n"
                "  return g();\n"
                "}\n"
                "f();\n"
            )
        proc = run_file(nested_script)
        assert proc.returncode == 1, proc.stderr
        assert "2:10: runtime error: division by zero" in proc.stderr, proc.stderr
        assert "in g() called from line 5" in proc.stderr, proc.stderr
        assert "in f() called from line 7" in proc.stderr, proc.stderr

        clean_script = os.path.join(tmp, "clean.ski")
        with open(clean_script, "w", encoding="utf-8") as f:
            f.write("import std;\nstd.console.write_line(\"ok\");\n")
        proc = run_file(clean_script)
        assert proc.returncode == 0, proc.stderr

        syntax_script = os.path.join(tmp, "syntax.ski")
        with open(syntax_script, "w", encoding="utf-8") as f:
            f.write("let x = ;\n")
        proc = run_file(syntax_script)
        assert proc.returncode == 1, proc.stderr
        assert "1:9: syntax error: unexpected ';'" in proc.stderr, proc.stderr

        invalid_utf8_script = os.path.join(tmp, "invalid_utf8.ski")
        with open(invalid_utf8_script, "wb") as f:
            f.write(b"let a\x80b = 1;\n")
        proc = subprocess.run(
            [BIN, invalid_utf8_script],
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 1, proc.stderr
        assert b"invalid UTF-8 byte 0x80" in proc.stderr, proc.stderr

    check("syntax error detail", "let x = ;\n",
          stderr="syntax error: unexpected ';', expecting")
    check("syntax error snippet", "let x = ;\n",
          stderr="  let x = ;\n          ^")
    check("lexical error position", "1 ` 2\n",
          stderr="1:3: lexical error: unexpected character '`' (0x60)")
    check("unterminated string position", 'std.console.write("unterminated)\n',
          stderr="2:19: lexical error: unterminated string literal")
    check("definition error location", "func f(a, a) {\n  return a;\n}\n",
          stderr="1:1: runtime error: duplicate parameter")
    check("break error location", "{\n  break;\n}\n",
          stderr="2:3: runtime error: break outside loop")

    with tempfile.TemporaryDirectory() as tmp:
        def write(rel, text):
            path = os.path.join(tmp, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
            return path

        write(
            "app/aa.ski",
            'package aa { export let root = "aa"; }\n',
        )
        write(
            "app/aa/bb.ski",
            'package bb { export let name = "bb"; }\n',
        )
        write(
            "app/aa/bb/cc.ski",
            "package cc {\n"
            "  export let value = 42;\n"
            "  export const fixed = 7;\n"
            "  export func hello(name) { return \"hi \" + name; }\n"
            "  func hidden() { return 99; }\n"
            "}\n",
        )
        app_main = write(
            "app/main.ski",
            "import std;\nimport aa.bb.cc;\n"
            "std.console.write_line(cc.value);\n"
            "std.console.write_line(cc.fixed);\n"
            "std.console.write_line(cc.hello(\"x\"));\n"
            "import aa.bb;\n"
            "std.console.write_line(bb.name);\n"
            "std.console.write_line(bb.cc.value);\n"
            "import aa;\n"
            "std.console.write_line(aa.root);\n"
            "std.console.write_line(aa.bb.cc.value);\n"
            "import aa.bb.cc as c;\n"
            "std.console.write_line(c.value);\n"
            "import aa.bb as b;\n"
            "std.console.write_line(b.cc.value);\n"
            "import aa as a;\n"
            "std.console.write_line(a.root);\n"
            "std.console.write_line(a.bb.cc.value);\n",
        )
        proc = run_file(app_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == [
            "42",
            "7",
            "hi x",
            "bb",
            "42",
            "aa",
            "42",
            "42",
            "42",
            "aa",
            "42",
        ], proc.stdout
        assert proc.stderr == "", proc.stderr

        write(
            "app/aa/state.ski",
            "package state {\n"
            "  let n = 0;\n"
            "  export func inc() { n = n + 1; return n; }\n"
            "  export func get() { return n; }\n"
            "}\n",
        )
        state_main = write(
            "app/state_main.ski",
            "import std;\n"
            "import aa.state;\n"
            "func again() {\n"
            "  import aa.state;\n"
            "  return state.inc();\n"
            "}\n"
            + "1;\n" * 70
            + "std.console.write_line(state.inc());\n"
            "std.console.write_line(again());\n"
            "std.console.write_line(state.get());\n",
        )
        proc = run_file(state_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["1", "2", "2"], proc.stdout

        write("container/aa.ski", "package aa {}\n")
        write("container/aa/bb.ski", "package bb {}\n")
        write(
            "container/aa/bb/cc.ski",
            'package cc { export let value = "deep"; }\n',
        )
        container_main = write(
            "container/main.ski",
            "import std;\nimport aa;\nstd.console.write_line(aa.bb.cc.value);\n",
        )
        proc = run_file(container_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "deep\n", repr(proc.stdout)

        # Module lookup paths: source dir > CLI dirs > environment dirs.
        def write_module(rel_root, value):
            write(
                f"{rel_root}/aa/module.ski",
                "module aa {\n  export leaf.v;\n}\n",
            )
            write(
                f"{rel_root}/aa/leaf.ski",
                'package leaf { export let v = "%s"; }\n' % value,
            )

        write_module("search/app", "source")
        search_main = write(
            "search/app/main.ski",
            "import std;\nimport aa;\nstd.console.write_line(aa.v);\n",
        )
        write_module("search/lib1", "cli1")
        write_module("search/lib2", "cli2")
        write_module("search/env", "env")
        proc = run_file(search_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "source\n", repr(proc.stdout)

        app_without_local = write(
            "search/app2/main.ski",
            "import std;\nimport aa;\nstd.console.write_line(aa.v);\n",
        )
        lib1 = os.path.join(tmp, "search/lib1")
        lib2 = os.path.join(tmp, "search/lib2")
        envlib = os.path.join(tmp, "search/env")
        proc = subprocess.run(
            [BIN, "-I", lib1, app_without_local],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "cli1\n", repr(proc.stdout)

        proc = subprocess.run(
            [BIN, "-I", lib1, "-I", lib2, app_without_local],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "cli1\n", repr(proc.stdout)

        proc = subprocess.run(
            [BIN, "-I", lib2, "-I", lib1, app_without_local],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "cli2\n", repr(proc.stdout)

        env = os.environ.copy()
        env["SKI_PACKAGE_PATH"] = envlib
        proc = subprocess.run(
            [BIN, app_without_local],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
            env=env,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "env\n", repr(proc.stdout)

        # CLI dirs take priority over environment dirs.
        proc = subprocess.run(
            [BIN, "-I", lib1, app_without_local],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
            env=env,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "cli1\n", repr(proc.stdout)

        proc = subprocess.run(
            [BIN, "-I", lib1],
            input="import std;\nimport aa;\nstd.console.write_line(aa.v);\n",
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 0, proc.stderr
        assert "cli1\n" in proc.stdout, repr(proc.stdout)

        # Packages are isolated from the main package's globals.
        write(
            "isolated/aa/bb/cc.ski",
            "package cc { export let leaked = main_secret; }\n",
        )
        isolated_main = write(
            "isolated/main.ski",
            "let main_secret = 1;\nimport aa.bb.cc;\n",
        )
        proc = run_file(isolated_main)
        assert proc.returncode == 1, proc.stderr
        assert "symbol not found main_secret" in proc.stderr, proc.stderr

        # Package names must match their containing folder.
        write(
            "wrongname/aa/bb/cc.ski",
            "package wrong { export let value = 1; }\n",
        )
        wrong_main = write(
            "wrongname/main.ski",
            "import aa.bb.cc;\n",
        )
        proc = run_file(wrong_main)
        assert proc.returncode == 1, proc.stderr
        assert "must match folder" in proc.stderr, proc.stderr

        # Explicit main package and exported/private names.
        main_pkg = write(
            "mainpkg/main/main.ski",
            "import std;\npackage main {\n"
            "  export let x = 5;\n"
            "  func private() { return 9; }\n"
            "}\n"
            "std.console.write_line(main.x);\n",
        )
        proc = run_file(main_pkg)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "5\n", repr(proc.stdout)

        # The entry package may be named main in any directory.
        main_anywhere = write(
            "mainpkg/anywhere/entry.ski",
            "import std;\npackage main {\n"
            "  export let x = 7;\n"
            "}\n"
            "std.console.write_line(main.x);\n",
        )
        proc = run_file(main_anywhere)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "7\n", repr(proc.stdout)

        # A file entry may only use package main.
        entry_named = write(
            "entrypkg/entry/entry.ski",
            "import std;\npackage entry { export let x = 3; }\n"
            "std.console.write_line(entry.x);\n",
        )
        proc = run_file(entry_named)
        assert proc.returncode == 1, proc.stderr
        assert "entry package must be \"main\"" in proc.stderr, proc.stderr

        # stdin/REPL have no file package identity, so scratch names still work.
        proc = run(
            "package scratch { export let x = 3; }\n"
            "std.console.write_line(scratch.x);\n"
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "3\n", repr(proc.stdout)

        # main is reserved for the entry package and cannot be imported.
        reserved_import = write("reservedimport/main.ski", "import main;\n")
        proc = run_file(reserved_import)
        assert proc.returncode == 1, proc.stderr
        assert "reserved for the entry script" in proc.stderr, proc.stderr

        reserved_import_sub = write(
            "reservedimport/sub.ski", "import main.sub;\n")
        proc = run_file(reserved_import_sub)
        assert proc.returncode == 1, proc.stderr
        assert "reserved for the entry script" in proc.stderr, proc.stderr

        # A normal package cannot declare itself as main.
        write(
            "reservedmain/aa/bb.ski",
            "package main { export let x = 1; }\n",
        )
        reserved_main = write(
            "reservedmain/main.ski",
            "import aa.bb;\n",
        )
        proc = run_file(reserved_main)
        assert proc.returncode == 1, proc.stderr
        assert "reserved for the entry script" in proc.stderr, proc.stderr

        # Cyclic imports fail cleanly instead of hanging.
        write(
            "cycle/aa/bb.ski",
            "package bb { import aa.cc; export let x = 1; }\n",
        )
        write(
            "cycle/aa/cc.ski",
            "package cc { import aa.bb; export let y = 2; }\n",
        )
        cycle_main = write(
            "cycle/main.ski",
            "import aa.bb;\n",
        )
        proc = run_file(cycle_main)
        assert proc.returncode == 1, proc.stderr
        assert "cyclic package import" in proc.stderr, proc.stderr

        missing_main = write(
            "missing/main.ski",
            "import no.such;\n",
        )
        proc = run_file(missing_main)
        assert proc.returncode == 1, proc.stderr
        assert "package not found" in proc.stderr, proc.stderr

        # Directory package conventions are gone.
        write(
            "olddir/aa/aa.ski",
            "package aa { export let value = 1; }\n",
        )
        olddir_main = write("olddir/main.ski", "import aa;\n")
        proc = run_file(olddir_main)
        assert proc.returncode == 1, proc.stderr
        assert "package not found" in proc.stderr, proc.stderr

        write(
            "oldindex/aa/index.ski",
            "package aa { export let value = 1; }\n",
        )
        oldindex_main = write("oldindex/main.ski", "import aa;\n")
        proc = run_file(oldindex_main)
        assert proc.returncode == 1, proc.stderr
        assert "package not found" in proc.stderr, proc.stderr

        write(
            "oldsingle/aa/only.ski",
            "package aa { export let value = 1; }\n",
        )
        oldsingle_main = write("oldsingle/main.ski", "import aa;\n")
        proc = run_file(oldsingle_main)
        assert proc.returncode == 1, proc.stderr
        assert "package not found" in proc.stderr, proc.stderr

        # Direct dotted imports are path-based and do not require parents.
        write(
            "direct/aa/bb/cc.ski",
            'package cc { export let value = "direct"; }\n',
        )
        direct_main = write(
            "direct/main.ski",
            "import std;\nimport aa.bb.cc;\nstd.console.write_line(cc.value);\n",
        )
        proc = run_file(direct_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "direct\n", repr(proc.stdout)

        # Namespace traversal only follows real child packages.
        write("strict/aa.ski", "package aa {}\n")
        write(
            "strict/aa/bb/cc/dd.ski",
            "package dd { export let value = 1; }\n",
        )
        strict_main = write(
            "strict/main.ski",
            "import std;\nimport aa;\nstd.console.write_line(aa.bb);\n",
        )
        proc = run_file(strict_main)
        assert proc.returncode == 1, proc.stderr
        assert "key not found" in proc.stderr, proc.stderr

        # Unicode package names and directories.
        write(
            "unicode/包.ski",
            "package 包 {\n"
            "  export let 值 = 42;\n"
            "}\n",
        )
        write(
            "unicode/包/子包.ski",
            "package 子包 {\n"
            "  export let 名称 = \"子\";\n"
            "}\n",
        )
        unicode_main = write(
            "unicode/main.ski",
            "import std;\nimport 包;\n"
            "import 包.子包;\n"
            "std.console.write_line(包.值);\n"
            "std.console.write_line(包.子包.名称);\n",
        )
        proc = run_file(unicode_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["42", "子"], proc.stdout

    # Relative imports (. and ..) and project-root imports (@).
    with tempfile.TemporaryDirectory() as tmp:
        root = os.path.join(tmp, "proj")
        os.makedirs(root, exist_ok=True)

        def write(rel, text):
            path = os.path.join(root, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
            return path

        with open(os.path.join(root, ".skiroot"), "w", encoding="utf-8"):
            pass

        write("top/pkg.ski",
              'package pkg { export let value = "root"; }\n')
        write("lib/top/pkg.ski",
              'package pkg { export let value = "global"; }\n')
        write("src/common.ski",
              'package common { export let value = "common"; }\n')
        write("src/app/local.ski",
              'package local { export let value = "local"; }\n')
        write("src/app/sibling.ski",
              'package sibling { export let value = "sibling"; }\n')
        write("src/app/user/helper.ski",
              'package helper { export let value = "helper"; }\n')
        write(
            "src/app/user.ski",
            "package user {\n"
            "  export func run() {\n"
            "    import .user.helper;\n"
            "    import .sibling;\n"
            "    import @top.pkg;\n"
            '    return helper.value + ":" + sibling.value + ":" + pkg.value;\n'
            "  }\n"
            "}\n",
        )
        relative_main = write(
            "src/app/main.ski",
            "import std;\nimport @top.pkg;\n"
            "std.console.write_line(pkg.value);\n"
            "import .local;\n"
            "std.console.write_line(local.value);\n"
            "import ..common;\n"
            "std.console.write_line(common.value);\n"
            "import .local as l;\n"
            "std.console.write_line(l.value);\n"
            "import ..common as c;\n"
            "std.console.write_line(c.value);\n"
            "import @top.pkg as p;\n"
            "std.console.write_line(p.value);\n"
            "import {value as top_value} from @top.pkg;\n"
            "std.console.write_line(top_value);\n"
            "import {value as local_value} from .local;\n"
            "std.console.write_line(local_value);\n"
            "import {value as common_value} from ..common;\n"
            "std.console.write_line(common_value);\n"
            "import user;\n"
            "std.console.write_line(user.run());\n"
            "func later() {\n"
            "  import .local;\n"
            "  return local.value;\n"
            "}\n"
            "std.console.write_line(later());\n",
        )
        proc = subprocess.run(
            [BIN, "-I", os.path.join(root, "lib"), relative_main],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == [
            "root",
            "local",
            "common",
            "local",
            "common",
            "root",
            "root",
            "local",
            "common",
            "helper:sibling:root",
            "local",
        ], proc.stdout

        # Without a .skiroot marker, @ falls back to the main script dir.
        nomarker = os.path.join(tmp, "nomarker")
        os.makedirs(os.path.join(nomarker, "local"), exist_ok=True)
        with open(os.path.join(nomarker, "local.ski"),
                  "w", encoding="utf-8") as f:
            f.write('package local { export let value = "local"; }\n')
        fallback_main = os.path.join(nomarker, "main.ski")
        with open(fallback_main, "w", encoding="utf-8") as f:
            f.write("import std;\nimport @local;\nstd.console.write_line(local.value);\n")
        proc = run_file(fallback_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "local\n", repr(proc.stdout)

        # @ never falls back to -I directories.
        os.makedirs(os.path.join(nomarker, "lib", "top"),
                    exist_ok=True)
        with open(os.path.join(nomarker, "lib", "top", "pkg.ski"),
                  "w", encoding="utf-8") as f:
            f.write('package pkg { export let value = "global"; }\n')
        nofallback_main = os.path.join(nomarker, "nofallback.ski")
        with open(nofallback_main, "w", encoding="utf-8") as f:
            f.write("import @top.pkg;\n")
        proc = subprocess.run(
            [BIN, "-I", os.path.join(nomarker, "lib"), nofallback_main],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 1, proc.stderr
        assert "package not found" in proc.stderr, proc.stderr

    with tempfile.TemporaryDirectory() as tmp:
        def write(rel, text):
            path = os.path.join(tmp, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
            return path

        write(
            "app/aa.ski",
            "package aa {\n"
            "  export struct P { x: int; }\n"
            "  struct Hidden { h: int; }\n"
            "  proto D { func d(self); }\n"
            "  impl P {\n"
            "    func d(self) { return self.x; }\n"
            "    func get(self) { return self.x; }\n"
            "  }\n"
            "  export func make() { return P { x: 7 }; }\n"
            "  export func hidden() { return Hidden { h: 9 }; }\n"
            "}\n",
        )
        main = write(
            "app/main.ski",
            "import std;\nimport aa;\n"
            "struct P { y: string; }\n"
            "let pkg = aa.make();\n"
            'let local: P = P { y: "ok" };\n'
            "let imported: aa.P = pkg;\n"
            "std.console.write_line(pkg.get());\n"
            "std.console.write_line(local.y);\n"
            "func local_get(p: P) { return p.y; }\n"
            "std.console.write_line(local_get(local));\n"
            "std.console.write_line(pkg is P);\n"
            "std.console.write_line(local is P);\n"
            "std.console.write_line(std.type.package_name(pkg) == std.type.package_name(local));\n"
            "std.console.write_line(std.type.package_name(pkg));\n"
            "std.console.write_line(std.type.package_name(local));\n"
            "std.console.write_line(std.type.source(pkg) != \"\");\n"
            "std.console.write_line(imported.x);\n"
            "std.console.write_line(pkg is aa.D);\n",
        )
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == [
            "7", "ok", "ok", "false", "true", "false",
            "aa", "main", "true", "7", "true",
        ], proc.stdout
        assert proc.stderr == "", proc.stderr

        main2 = write(
            "app/main2.ski",
            "import aa;\n"
            "let p = aa.make();\n"
            "let q: P = p;\n",
        )
        proc = run_file(main2)
        assert proc.returncode == 1, proc.stdout
        assert "unknown type name P" in proc.stderr, proc.stderr

        main3 = write(
            "app/main3.ski",
            "import aa;\n"
            'let h: aa.Hidden = aa.hidden();\n',
        )
        proc = run_file(main3)
        assert proc.returncode == 1, proc.stdout
        assert "unknown type name aa.Hidden" in proc.stderr, proc.stderr

    with tempfile.TemporaryDirectory() as tmp:
        def write(rel, text):
            path = os.path.join(tmp, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
            return path

        write(
            "app/lib.ski",
            "package lib {\n"
            "  export struct P { x: int; }\n"
            "  proto D { func d(self); }\n"
            "  proto T { func take(self, p: P); }\n"
            "  func default_x() { return 7; }\n"
            "  export struct C { v: int = default_x(); }\n"
            "  export func make_p(x: int) { return P { x: x }; }\n"
            "  export func make_c() { return C {}; }\n"
            "}\n",
        )
        main = write(
            "app/main.ski",
            "import std;\nimport lib;\n"
            "struct Q { y: int; }\n"
            "impl Q {\n"
            "  func d(self) { return self.y; }\n"
            "  func take(self, p: lib.P) { return self.y + p.x; }\n"
            "}\n"
            "enum E { A { n: int; }; B; }\n"
            "impl E {\n"
            "  func d(self) {\n"
            "    return match (self) {\n"
            "      case E.A { n } => n;\n"
            "      case E.B => 0;\n"
            "    };\n"
            "  }\n"
            "}\n"
            "let q = Q { y: 3 };\n"
            "std.console.write_line(q.d());\n"
            "std.console.write_line(q is lib.D);\n"
            "std.console.write_line(q.take(lib.make_p(4)));\n"
            "let e = E.A { n: 5 };\n"
            "std.console.write_line(e.d());\n"
            "std.console.write_line(e is lib.D);\n"
            "std.console.write_line(lib.make_c().v);\n",
        )
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == [
            "3", "true", "7", "5", "true", "7",
        ], proc.stdout
        assert proc.stderr == "", proc.stderr

        alias_main = write(
            "app/alias.ski",
            "import std;\nimport lib as l;\n"
            "struct Q2 { y: int; }\n"
            "impl Q2 { func d(self) { return self.y; } }\n"
            "std.console.write_line(Q2 { y: 6 }.d());\n"
            "std.console.write_line(Q2 { y: 1 } is l.D);\n",
        )
        proc = run_file(alias_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["6", "true"], proc.stdout

        adapter_main = write(
            "app/adapter.ski",
            "import std;\nimport lib;\n"
            "struct Q3 { y: int; }\n"
            "impl Q3 { func d(self) { return self.y; } }\n"
            "std.console.write_line(Q3 { y: 8 } is lib.D);\n"
            "std.console.write_line(Q3 { y: 8 }.d());\n",
        )
        proc = run_file(adapter_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["true", "8"], proc.stdout

        write(
            "app/badlib.ski",
            "package badlib {\n"
            "  struct Hidden { x: int; }\n"
            "  proto Bad { func b(self, h: Hidden); }\n"
            "}\n",
        )
        bad_main = write(
            "app/bad.ski",
            "import badlib;\n",
        )
        proc = run_file(bad_main)
        assert proc.returncode == 1, proc.stdout
        assert "uses non-exported type Hidden" in proc.stderr, proc.stderr

    with tempfile.TemporaryDirectory() as tmp:
        def write(rel, text):
            path = os.path.join(tmp, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
            return path

        write(
            "app/d.ski",
            "package d {\n"
            "  func helper(x) { return x + 1; }\n"
            "  proto D {\n"
            "    func d(self, x) { return helper(x); }\n"
            "  }\n"
            '  proto E { func e(self) { return "e"; } }\n'
            "  export struct P { x: int; }\n"
            "  export func make() { return P { x: 1 }; }\n"
            "}\n",
        )
        main = write(
            "app/main.ski",
            "import std;\nimport d;\n"
            "struct S { }\n"
            "std.console.write_line(S { }.d(4));\n"
            "std.console.write_line(S { }.e());\n"
            "let p = d.make();\n"
            "std.console.write_line(p.d(9));\n"
            "std.console.write_line(p.e());\n",
        )
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["5", "e", "10", "e"], proc.stdout
        assert proc.stderr == "", proc.stderr

    with tempfile.TemporaryDirectory() as tmp:
        failfast = os.path.join(tmp, "failfast.ski")
        with open(failfast, "w", encoding="utf-8") as f:
            f.write('import std;\nstd.console.write_line("before");\n1/0;\nstd.console.write_line("after");\n')
        proc = run_file(failfast)
        assert proc.returncode == 1, proc.stderr
        assert "before\n" in proc.stdout, proc.stdout
        assert "after\n" not in proc.stdout, proc.stdout

        proc = subprocess.run(
            [BIN, "-k", failfast],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 1, proc.stderr
        assert "before\n" in proc.stdout, proc.stdout
        assert "after\n" in proc.stdout, proc.stdout

        uncaught = os.path.join(tmp, "uncaught.ski")
        with open(uncaught, "w", encoding="utf-8") as f:
            f.write('import std;\nstd.console.write_line("before");\nstd.error.fail!("boom");\nstd.console.write_line("after");\n')
        proc = run_file(uncaught)
        assert proc.returncode == 1, proc.stderr
        assert "before\n" in proc.stdout, proc.stdout
        assert "after\n" not in proc.stdout, proc.stdout
        assert "uncaught fail: boom" in proc.stderr, proc.stderr

        check(
            "assignment failure preserves old value",
            "let x = 1;\n"
            "func f() { return 1/0; }\n"
            "x = f();\n"
            "x\n",
            stdout="= 1",
        )

        lexical_script = os.path.join(tmp, "lexical.ski")
        with open(lexical_script, "w", encoding="utf-8") as f:
            f.write('import std;\n1 ` 2;\nstd.console.write("after");\n')
        proc = run_file(lexical_script)
        assert proc.returncode == 1, proc.stderr
        assert "lexical error" in proc.stderr, proc.stderr
        assert "syntax error" not in proc.stderr, proc.stderr
        assert "after\n" not in proc.stdout, proc.stdout

        proc = subprocess.run(
            [BIN, "--bad-option"],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 2, proc.stderr

        proc = subprocess.run(
            [BIN, os.path.join(tmp, "missing.ski")],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=5,
        )
        assert proc.returncode == 2, proc.stderr

        if sys.platform != "win32":
            interrupt_script = os.path.join(tmp, "interrupt.ski")
            with open(interrupt_script, "w", encoding="utf-8") as f:
                f.write("while (1) { }\n")
            proc = subprocess.Popen(
                [BIN, interrupt_script],
                text=True,
                encoding="utf-8",
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            time.sleep(0.2)
            proc.send_signal(signal.SIGINT)
            stdout, stderr = proc.communicate(timeout=5)
            if proc.returncode != 130:
                # Sanitizer builds and loaded runners need longer to install
                # the interpreter's SIGINT handler before the signal arrives.
                for delay in (1.0, 2.0):
                    proc = subprocess.Popen(
                        [BIN, interrupt_script],
                        text=True,
                        encoding="utf-8",
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                    )
                    time.sleep(delay)
                    proc.send_signal(signal.SIGINT)
                    try:
                        stdout, stderr = proc.communicate(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        stdout, stderr = proc.communicate()
                        break
                    if proc.returncode == 130:
                        break
            assert proc.returncode == 130, (proc.returncode, stdout, stderr)

    check_encoding_two_byte_tables()
    check_unicode_normalization_samples()
    check_extended_stdlib()
    check_source_encoding()
    check_interactive_continuation()

    print(f"all tests passed for {BIN}")
