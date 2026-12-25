#!/usr/bin/env python3
"""Module: module manifests and explicit subdirectory package exports."""
import os
import platform
import shutil
import subprocess
import sys
import tempfile

from harness import *  # noqa: F401,F403

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CHECK_MODULES = os.path.join(ROOT, "tools", "check_modules.py")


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


def native_image_path(path):
    suffix = ".skim"
    base = path[:-len(suffix)] if path.endswith(suffix) else path
    tag = platform_tag()
    if base.endswith("-" + tag):
        return base + suffix
    return base + "-" + tag + suffix


def write(tmp, rel, text):
    path = os.path.join(tmp, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(text)
    return path


def with_std(main_source):
    if "std." in main_source and "import std;" not in main_source:
        return "import std;\n" + main_source
    return main_source


def run_module(tmp, main_source, expected):
    main = write(tmp, "main.ski", with_std(main_source))
    proc = run_file(main)
    assert proc.returncode == 0, proc.stderr
    assert proc.stdout.splitlines() == expected, proc.stdout


def run_module_error(tmp, main_source, expected_error):
    main = write(tmp, "main.ski", with_std(main_source))
    proc = run_file(main)
    assert proc.returncode != 0, proc.stdout
    assert expected_error in proc.stderr, proc.stderr


def directory_module(tmp):
    write(
        tmp,
        "math/module.ski",
        "module math {\n"
        "  export add.add;\n"
        "  export vector.sum as sum;\n"
        "  export internal.helpers.normalize as normalize;\n"
        "  export package internal.helpers as helpers;\n"
        "}\n",
    )
    write(
        tmp,
        "math/add.ski",
        "package add {\n"
        "  export func add(a, b) { return a + b; }\n"
        "  func hidden() { return 99; }\n"
        "}\n",
    )
    write(
        tmp,
        "math/vector.ski",
        "package vector {\n"
        "  import .internal.helpers;\n"
        "  export func sum(xs) {\n"
        "    return helpers.normalize(xs[0] + xs[1]);\n"
        "  }\n"
        "}\n",
    )
    write(
        tmp,
        "math/internal/helpers.ski",
        "package helpers {\n"
        "  export func normalize(x) { return x + 1; }\n"
        "  export func tag() { return \"helpers\"; }\n"
        "  func hidden_helper() { return 7; }\n"
        "}\n",
    )


def file_module(tmp):
    write(
        tmp,
        "math/module.ski",
        "module math {\n"
        "  export add.add;\n"
        "  export vector.sum as sum;\n"
        "  export internal.helpers.normalize as normalize;\n"
        "  export package internal.helpers as helpers;\n"
        "}\n",
    )
    write(
        tmp,
        "math/add.ski",
        "package add {\n"
        "  export func add(a, b) { return a + b; }\n"
        "}\n",
    )
    write(
        tmp,
        "math/vector.ski",
        "package vector {\n"
        "  import .internal.helpers;\n"
        "  export func sum(xs) {\n"
        "    return helpers.normalize(xs[0] + xs[1]);\n"
        "  }\n"
        "}\n",
    )
    write(
        tmp,
        "math/internal/helpers.ski",
        "package helpers {\n"
        "  export func normalize(x) { return x * 2; }\n"
        "}\n",
    )


def native_extern_policy(tmp):
    """extern "c" lib inside an imported module must honour the native policy."""
    if not FFI_SHIM:
        return
    shim_path = os.path.abspath(FFI_SHIM)
    write(
        tmp,
        "extlib/module.ski",
        "module extlib {\n"
        "  export bind.sum as sum;\n"
        "}\n",
    )
    write(
        tmp,
        "extlib/bind.ski",
        "package bind {\n"
        '  extern "c" lib sample from ' + ski_string(shim_path) + ' {\n'
        "    type Point { x: f64; y: f64; }\n"
        "    func shim_point_sum(p: Point) => f64;\n"
        "  }\n"
        "  export func sum() {\n"
        '    return sample.shim_point_sum({"x": 1.0, "y": 2.0});\n'
        "  }\n"
        "}\n",
    )
    main = write(tmp, "main.ski",
                 "import std;\nimport extlib;\n"
                 "std.console.write_line(extlib.sum());\n")
    denied = subprocess.run([BIN, main], env=os.environ, cwd=tmp,
                            capture_output=True, text=True, encoding="utf-8",
                            errors="replace")
    assert denied.returncode != 0, denied.stdout
    assert "SKI_ALLOW_NATIVE" in denied.stderr, denied.stderr
    allowed = subprocess.run(
        [BIN, main], env=dict(os.environ, SKI_ALLOW_NATIVE="1"),
        cwd=tmp, capture_output=True, text=True, encoding="utf-8",
        errors="replace")
    assert allowed.returncode == 0, allowed.stderr
    assert allowed.stdout.strip() == "3.0", allowed.stdout


def run_cases():
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "legacy/module.skein",
              "module legacy { export foo.hello; }\n")
        write(tmp, "legacy/foo.ski",
              "package foo { export func hello() { return 1; } }\n")
        run_module_error(tmp, "import legacy;\n", "package not found")

        write(tmp, "oldpkg/module.ski",
              "module oldpkg { export foo.hello; }\n")
        write(tmp, "oldpkg/foo.skein",
              "package foo { export func hello() { return 1; } }\n")
        run_module_error(tmp, "import oldpkg;\n", "package not found")

    with tempfile.TemporaryDirectory() as tmp:
        native_extern_policy(tmp)

    with tempfile.TemporaryDirectory() as tmp:
        directory_module(tmp)
        run_module(
            tmp,
            "import std;\nimport math;\n"
            "import math.helpers as h;\n"
            "std.console.write_line(str(math.add(2, 3)));\n"
            "std.console.write_line(str(math.sum([4, 5])));\n"
            "std.console.write_line(str(math.normalize(41)));\n"
            "std.console.write_line(str(math.helpers.tag()));\n"
            "std.console.write_line(str(h.tag()));\n",
            ["5", "10", "42", "helpers", "helpers"],
        )
        run_module_error(
            tmp,
            "import math.internal.helpers;\n",
            "module member is not exported",
        )
        run_module_error(
            tmp,
            "import math.add;\n",
            "does not export package 'add'",
        )
        run_module_error(
            tmp,
            "import std;\nimport math;\nstd.console.write_line(str(math.hidden));\n",
            "key not found",
        )
        run_module_error(
            tmp,
            "import std;\nimport math;\nstd.console.write_line(str(math.helpers.hidden_helper()));\n",
            "key not found",
        )
        run_module(
            tmp,
            "import std;\nimport {add, normalize as norm} from math;\n"
            "std.console.write_line(str(add(2, 3)));\n"
            "std.console.write_line(str(norm(41)));\n",
            ["5", "42"],
        )
        run_module_error(
            tmp,
            "import std;\nimport {add} from math;\n"
            "std.console.write_line(str(math.add(1, 2)));\n",
            "symbol not found math",
        )
        run_module_error(
            tmp,
            "import {missing} from math;\n",
            "import name not found: missing",
        )
        run_module_error(
            tmp,
            "import {} from math;\n",
            "selective import requires at least one name",
        )
        run_module_error(
            tmp,
            "import {add, add} from math;\n",
            "duplicate import name: add",
        )
        run_module_error(
            tmp,
            "import {add as x, normalize as x} from math;\n",
            "duplicate import alias: x",
        )
        run_module_error(
            tmp,
            "let add = 1;\nimport {add} from math;\n",
            "import name already exists: add",
        )
        run_module(
            tmp,
            "import std;\nlet from = 7;\nstd.console.write_line(str(from));\n",
            ["7"],
        )
        run_module(
            tmp,
            "import std;\n"
            "import math;\n"
            "func worker(ctx) {\n"
            '  return {"v": math.normalize(ctx.payload["x"])};\n'
            "}\n"
            "let blob = std.entry.encode(worker);\n"
            "let again = std.entry.encode(worker);\n"
            "std.console.write_line(str(blob == again));\n"
            "let t = std.thread.spawn_entry(blob, "
            'std.thread.Message.from({"x": 41}));\n'
            "let r = t.join();\n"
            'std.console.write_line(str(r["ok"]));\n'
            'std.console.write_line(str(r["value"]["v"]));\n',
            ["true", "true", "42"],
        )
        run_module(
            tmp,
            "import std;\n"
            "import math;\n"
            "func worker(ctx) {\n"
            '  return {"v": math.normalize(ctx.payload["x"])};\n'
            "}\n"
            "let blob = std.entry.encode(worker);\n"
            "let r = std.process.run_entry(blob, "
            'std.thread.Message.from({"x": 41}));\n'
            'std.console.write_line(str(r["ok"]));\n'
            'std.console.write_line(str(r["value"]["v"]));\n',
            ["true", "42"],
        )
        run_module(
            tmp,
            "import std;\n"
            "func worker(ctx) {\n"
            "  func helper(n: int = 3): int { return n * 2; }\n"
            '  return helper() + ctx.payload["x"];\n'
            "}\n"
            "let blob = std.entry.encode(worker);\n"
            "let r = std.process.run_entry(blob, "
            'std.thread.Message.from({"x": 5}));\n'
            'std.console.write_line(str(r["ok"]));\n'
            'std.console.write_line(str(r["value"]));\n',
            ["true", "11"],
        )

    with tempfile.TemporaryDirectory() as tmp:
        file_module(tmp)
        run_module(
            tmp,
            "import std;\nimport math;\n"
            "std.console.write_line(str(math.add(1, 2)));\n"
            "std.console.write_line(str(math.sum([3, 4])));\n"
            "std.console.write_line(str(math.normalize(5)));\n"
            "std.console.write_line(str(math.helpers.normalize(6)));\n",
            ["3", "14", "10", "12"],
        )

    with tempfile.TemporaryDirectory() as tmp:
        write(
            tmp,
            "aa.ski",
            "package aa {\n"
            "  export struct Point { x: int; }\n"
            "  export enum Color { Red; Blue; }\n"
            "  struct Secret { x: int; }\n"
            "  export func make() { return Point { x: 7 }; }\n"
            "}\n",
        )
        run_module(
            tmp,
            "import std;\nimport {Point, Color, make} from aa;\n"
            "let p: Point = make();\n"
            "std.console.write_line(str(p.x));\n"
            "std.console.write_line(Color.Blue);\n",
            ["7", "Color.Blue"],
        )
        run_module(
            tmp,
            "import std;\nimport {Point as P, make} from aa;\n"
            "let p: P = P { x: 9 };\n"
            "std.console.write_line(str(p.x));\n",
            ["9"],
        )
        run_module_error(
            tmp,
            "import {Hidden} from aa;\n",
            "import name not found: Hidden",
        )
        run_module_error(
            tmp,
            "import {Secret} from aa;\n",
            "import name not found: Secret",
        )

    with tempfile.TemporaryDirectory() as tmp:
        write(
            tmp,
            "math/module.ski",
            "module math { export add.add; }\n",
        )
        write(
            tmp,
            "math/add/add.ski",
            "package add { export func add(a, b) { return a + b; } }\n",
        )
        run_module_error(
            tmp,
            "import math;\n",
            "package not found",
        )

    with tempfile.TemporaryDirectory() as tmp:
        write(
            tmp,
            "math/module.ski",
            "module wrong { export add.add; }\n",
        )
        write(
            tmp,
            "math/add.ski",
            "package add { export func add(a, b) { return a + b; } }\n",
        )
        run_module_error(
            tmp,
            "import math;\n",
            "does not match directory",
        )

    with tempfile.TemporaryDirectory() as tmp:
        write(
            tmp,
            "math/module.ski",
            "module math { export add.missing; }\n",
        )
        write(
            tmp,
            "math/add.ski",
            "package add { export func add(a, b) { return a + b; } }\n",
        )
        run_module_error(
            tmp,
            "import math;\n",
            "does not export 'missing'",
        )

    with tempfile.TemporaryDirectory() as tmp:
        write(
            tmp,
            "math/module.ski",
            "module math {\n"
            "  export add.add;\n"
            "  export vector.sum as add;\n"
            "}\n",
        )
        write(
            tmp,
            "math/add.ski",
            "package add { export func add(a, b) { return a + b; } }\n",
        )
        write(
            tmp,
            "math/vector.ski",
            "package vector { export func sum(xs) { return 0; } }\n",
        )
        run_module_error(
            tmp,
            "import math;\n",
            "duplicate module export alias",
        )

    with tempfile.TemporaryDirectory() as tmp:
        write(
            tmp,
            "math/module.ski",
            "module math { export loop.loop; }\n",
        )
        write(
            tmp,
            "math/loop.ski",
            "package loop {\n"
            "  import math;\n"
            "  export func loop() { return 1; }\n"
            "}\n",
        )
        run_module_error(
            tmp,
            "import math;\n",
            "cyclic module import",
        )

    with tempfile.TemporaryDirectory() as tmp:
        write(
            tmp,
            "math/module.ski",
            "module math { export add.add; }\n",
        )
        write(
            tmp,
            "math/math.ski",
            "package math { export func add() { return 1; } }\n",
        )
        write(
            tmp,
            "math/add.ski",
            "package add { export func add(a, b) { return a + b; } }\n",
        )
        run_module_error(
            tmp,
            "import math;\n",
            "module root cannot contain package file",
        )

    with tempfile.TemporaryDirectory() as tmp:
        directory_module(tmp)
        proc = subprocess.run(
            [sys.executable, CHECK_MODULES, tmp],
            capture_output=True, text=True)
        assert proc.returncode == 0, proc.stderr
        assert "module manifests ok" in proc.stdout, proc.stdout

        listing = subprocess.run(
            [sys.executable, CHECK_MODULES, tmp, "--list"],
            capture_output=True, text=True)
        assert listing.returncode == 0, listing.stderr
        assert "math.helpers\tpackage\tinternal.helpers" in listing.stdout, (
            listing.stdout)

    with tempfile.TemporaryDirectory() as tmp:
        write(
            tmp,
            "math/module.ski",
            "module math { export missing.pkg; }\n",
        )
        proc = subprocess.run(
            [sys.executable, CHECK_MODULES, tmp],
            capture_output=True, text=True)
        assert proc.returncode != 0, proc.stdout
        assert "was not found" in proc.stderr, proc.stderr

    # -I / SKI_PACKAGE_PATH are module search roots only.
    with tempfile.TemporaryDirectory() as tmp:
        lib = os.path.join(tmp, "lib")
        os.makedirs(lib)
        write(tmp, "lib/aa.ski",
              "package aa { export let v = 1; }\n")
        plain_main = write(tmp, "app/main.ski", "import aa;\n")

        proc = subprocess.run(
            [BIN, "-I", lib, plain_main],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=10,
        )
        assert proc.returncode == 1, proc.stdout + proc.stderr
        assert "package not found" in proc.stderr, proc.stderr

        env = os.environ.copy()
        env["SKI_PACKAGE_PATH"] = lib
        proc = subprocess.run(
            [BIN, plain_main],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=10,
            env=env,
        )
        assert proc.returncode == 1, proc.stdout + proc.stderr
        assert "package not found" in proc.stderr, proc.stderr

        mods = os.path.join(tmp, "mods")
        write(tmp, "mods/aa/module.ski",
              "module aa { export leaf.v; }\n")
        write(tmp, "mods/aa/leaf.ski",
              'package leaf { export let v = 7; }\n')
        module_main = write(
            tmp, "app2/main.ski",
            "import std;\nimport aa;\nstd.console.write_line(str(aa.v));\n")
        proc = subprocess.run(
            [BIN, "-I", mods, module_main],
            text=True,
            encoding="utf-8",
            capture_output=True,
            timeout=10,
        )
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "7\n", repr(proc.stdout)

    # Nested modules are rejected.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "math/module.ski",
              "module math { export add.add; }\n")
        write(tmp, "math/add.ski",
              "package add { export func add(a, b) { return a + b; } }\n")
        write(tmp, "math/sub/module.ski",
              "module sub { export leaf.v; }\n")
        write(tmp, "math/sub/leaf.ski",
              "package leaf { export let v = 1; }\n")
        run_module_error(
            tmp,
            "import @math;\n",
            "nested module manifest is not supported",
        )

    # Module-relative imports may not escape the module root.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "esc/module.ski",
              "module esc { export add.go; }\n")
        write(
            tmp,
            "esc/add.ski",
            "package add {\n"
            "  import ..outside;\n"
            "  export let go = outside.value;\n"
            "}\n",
        )
        write(tmp, "outside.ski",
              'package outside { export let value = 1; }\n')
        run_module_error(
            tmp,
            "import @esc;\n",
            "relative import escapes module root",
        )

    # Canonical identity is derived from the physical file, not the import path.
    with tempfile.TemporaryDirectory() as tmp:
        open(os.path.join(tmp, ".skiroot"), "w", encoding="utf-8").close()
        write(
            tmp,
            "app/aa/bb.ski",
            "package bb {\n"
            "  export struct T { x: int; }\n"
            "  export func describe() { return std.type.package_name(T { x: 1 }); }\n"
            "  export func module_of() {\n"
            "    return std.meta.type_info(T { x: 1 })[\"module\"];\n"
            "  }\n"
            "  import std;\n"
            "}\n",
        )
        main = write(
            tmp,
            "app/main.ski",
            "import std;\n"
            "import aa.bb;\n"
            "std.console.write_line(bb.describe());\n"
            "std.console.write_line(\"[\" + bb.module_of() + \"]\");\n",
        )
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["app.aa.bb", "[]"], proc.stdout

        write(tmp, "math/module.ski",
              "module math {\n"
              "  export add.describe;\n"
              "  export add.module_of;\n"
              "}\n")
        write(
            tmp,
            "math/add.ski",
            "import std;\n"
            "package add {\n"
            "  export struct T { x: int; }\n"
            "  export func describe() { return std.type.package_name(T { x: 1 }); }\n"
            "  export func module_of() {\n"
            "    return std.meta.type_info(T { x: 1 })[\"module\"];\n"
            "  }\n"
            "}\n",
        )
        module_main = write(
            tmp,
            "app/module_main.ski",
            "import std;\n"
            "import @math;\n"
            "std.console.write_line(math.describe());\n"
            "std.console.write_line(math.module_of());\n",
        )
        proc = run_file(module_main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["math.add", "math"], proc.stdout

    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "bcprobe/module.ski",
              "module bcprobe {\n"
              "  export add.add;\n"
              "  export add.make;\n"
              "  export add.classify;\n"
              "}\n")
        write(tmp, "bcprobe/add.ski",
              "package add {\n"
              "  let offset = 0;\n"
              "  func helper(a, b) { return a + b + offset; }\n"
              "  export struct Box[T] {\n"
              "    value: T;\n"
              "    func get(self): T { return self.value; }\n"
              "    func describe(self, prefix = \"box\"): string {\n"
              "      return prefix + str(self.value);\n"
              "    }\n"
              "  }\n"
              "  export func add(a, b) { return helper(a, b); }\n"
              "  export func make(n) { return Box[int] { value: n }; }\n"
              "  export func classify(v) {\n"
              "    return match (v) {\n"
              "      case 1 => \"one\";\n"
              "      case _ => \"other\";\n"
              "    };\n"
              "  }\n"
              "}\n")
        main = write(
            tmp,
            "main.ski",
            "import std;\n"
            "import bcprobe;\n"
            "std.console.write_line(str(bcprobe.add(1, 2)));\n"
            "let box = bcprobe.make(5);\n"
            "std.console.write_line(str(box.get()));\n"
            "std.console.write_line(box.describe());\n"
            "std.console.write_line(bcprobe.classify(1));\n"
            "std.console.write_line(bcprobe.classify(\"s\"));\n",
        )
        expected = ["3", "5", "box5", "one", "other"]
        cache = os.path.join(tmp, "cache")
        env = dict(os.environ, SKIMODCACHE=cache,
                   SKI_BC_CACHE="readwrite", SKI_VM="1")
        proc = run_file(main, env=env)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == expected, proc.stdout
        artifacts = []
        for root, _dirs, files in os.walk(cache):
            for name in files:
                if name.endswith(".skibc"):
                    artifacts.append(os.path.join(root, name))
        assert artifacts, (proc.stderr, env)
        env["SKI_BC_CACHE"] = "read"
        env["SKI_STARTUP_STATS"] = "1"
        proc = run_file(main, env=env)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == expected, proc.stdout
        assert "bc_cache" in proc.stderr, proc.stderr
        env.pop("SKI_STARTUP_STATS", None)
        with open(artifacts[0], "w", encoding="utf-8") as handle:
            handle.write("garbage")
        proc = run_file(main, env=env)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == expected, proc.stdout
        write(tmp, "bcprobe/add.ski",
              "package add {\n"
              "  let offset = 1;\n"
              "  func helper(a, b) { return a + b + offset; }\n"
              "  export struct Box[T] {\n"
              "    value: T;\n"
              "    func get(self): T { return self.value; }\n"
              '    func describe(self, prefix = "box"): string {\n'
              "      return prefix + str(self.value);\n"
              "    }\n"
              "  }\n"
              "  export func add(a, b) { return helper(a, b); }\n"
              "  export func make(n) { return Box[int] { value: n }; }\n"
              "  export func classify(v) {\n"
              "    return match (v) {\n"
              '      case 1 => "one";\n'
              '      case _ => "other";\n'
              "    };\n"
              "  }\n"
              "}\n")
        proc = run_file(main, env=env)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines()[0] == "4", proc.stdout

        # Top-level image failures and sys.exit must stop the entry loop.
        top_level_cases = (
            (
                "image_fail",
                "import std;\n"
                'std.console.write_line("before");\n'
                'std.error.fail!("top boom");\n'
                'std.console.write_line("after");\n',
                "uncaught fail: top boom",
                None,
            ),
            (
                "image_exit",
                "import std;\n"
                'std.console.write_line("before");\n'
                "std.sys.exit(7);\n"
                'std.console.write_line("after");\n',
                None,
                7,
            ),
        )
        native_env = dict(os.environ, SKI_VM="1")
        if all(shutil.which(tool) for tool in ("opt", "llc")):
            native_main = write(
                tmp,
                "native_main.ski",
                "import std;\n"
                "func add(a: int, b: int): int { return a + b; }\n"
                "std.console.write_line(str(add(1, 2)));\n"
                "let counter = 1;\n"
                "func bump(d: int): int { counter += d; return counter; }\n"
                "std.console.write_line(str(bump(2)));\n"
                "func pair(a: int, b: int): int { return a * 10 + b; }\n"
                "func call_pair(n: int): int {\n"
                "  let xs = [n, 2];\n"
                "  return pair(...xs);\n"
                "}\n"
                "std.console.write_line(str(call_pair(4)));\n"
                "let log = 0;\n"
                "func with_defer(ignored: int): int {\n"
                "  defer log = log + 1;\n"
                "  return 0;\n"
                "}\n"
                "func observe(ignored: int): int {\n"
                "  with_defer(0);\n"
                "  return log;\n"
                "}\n"
                "std.console.write_line(str(observe(0)));\n"
                "struct Counter {\n"
                "  n: int;\n"
                "  func bump(&self, d: int): int {\n"
                "    self.n += d;\n"
                "    return self.n;\n"
                "  }\n"
                "}\n"
                "let c = Counter { n: 1 };\n"
                "std.console.write_line(str(c.bump(2)));\n"
                "std.console.write_line(str(c.n));\n"
                "let counters = [Counter { n: 1 }];\n"
                "std.console.write_line(str(counters[0].bump(2)));\n"
                "std.console.write_line(str(counters[0].n));\n"
                "let boxed = {\"k\": Counter { n: 5 }};\n"
                "std.console.write_line(str(boxed[\"k\"].bump(3)));\n"
                "std.console.write_line(str(boxed[\"k\"].n));\n"
                "let ci = 0;\n"
                "counters[ci].bump(4);\n"
                "std.console.write_line(str(counters[0].n));\n"
                "struct Nested {\n"
                "  n: int;\n"
                "  func inner(&self): int { self.n += 1; return self.n; }\n"
                "  func outer(&self): int {\n"
                "    self.inner();\n"
                "    self.inner();\n"
                "    return self.n;\n"
                "  }\n"
                "}\n"
                "let nested = Nested { n: 0 };\n"
                "std.console.write_line(str(nested.outer()));\n"
                "std.console.write_line(str(nested.n));\n"
                "struct SliceBox {\n"
                "  items: list;\n"
                "  func length(self): int { return self.items.length(); }\n"
                "  func slice_range(self, start: int?, stop: int?,\n"
                "                   step: int?): list {\n"
                "    let first = start == null ? 0 : start;\n"
                "    let last = stop == null ? self.items.length() : stop;\n"
                "    return self.items[first:last];\n"
                "  }\n"
                "  func set_slice_range(self, start: int?, stop: int?,\n"
                "                       step: int?, value: list): SliceBox {\n"
                "    let first = start == null ? 0 : start;\n"
                "    let last = stop == null ? self.items.length() : stop;\n"
                "    self.items[first:last] = value;\n"
                "    return self;\n"
                "  }\n"
                "}\n"
                "let sb = SliceBox { items: [Counter { n: 1 }] };\n"
                "std.console.write_line(str(sb[0:1][0].bump(2)));\n"
                "std.console.write_line(str(sb.items[0].n));\n"
                "std.console.write_line(str(sb[0:1].length()));\n"
                "func bump_ref(r: ref Counter): int {\n"
                "  r.*.bump(2);\n"
                "  return r.n;\n"
                "}\n"
                "std.console.write_line(str(bump_ref(ref(Counter { n: 1 }))));\n"
                "let inplace = [3, 1, 2];\n"
                "inplace[0:2].sort_in_place();\n"
                "std.console.write_line(str(inplace));\n"
                "func gen_edge() {\n"
                "  defer std.console.write_line(\"gen defer\");\n"
                "  yield 1;\n"
                "}\n"
                "let ge = gen_edge();\n"
                "std.generator.next(ge);\n"
                "std.generator.close(ge);\n"
                "func gen_fail() {\n"
                "  defer fail!(\"gen fail\");\n"
                "  yield 1;\n"
                "}\n"
                "let gf = gen_fail();\n"
                "std.generator.next(gf);\n"
                "std.generator.close(gf) on error(e) {\n"
                "  std.console.write_line(\"caught \" + std.error.message(e));\n"
                "  std.error.recover!(null);\n"
                "};\n"
                "func gen_body() {\n"
                "  yield 1;\n"
                "  fail!(\"gen body fail\");\n"
                "}\n"
                "let gb = gen_body();\n"
                "std.generator.next(gb);\n"
                "std.generator.next(gb) on error(e) {\n"
                "  std.console.write_line(\"caught \" + std.error.message(e));\n"
                "  std.error.recover!(null);\n"
                "};\n"
                "func gen_nest() {\n"
                "  defer std.console.write_line(\"outer gen defer\");\n"
                "  {\n"
                "    defer std.console.write_line(\"inner gen defer\");\n"
                "    yield 1;\n"
                "  }\n"
                "}\n"
                "let gn = gen_nest();\n"
                "std.generator.next(gn);\n"
                "std.generator.close(gn);\n"
                "func gen_wrap() {\n"
                "  defer fail!(\"wrap boom\");\n"
                "  yield 1;\n"
                "}\n"
                "let gw = gen_wrap();\n"
                "std.console.write_line(\"next \" + str(std.generator.next(gw)));\n"
                "std.console.write_line(\"close \" + str(std.generator.close(gw))) on error(e) {\n"
                "  std.console.write_line(\"caught \" + std.error.message(e));\n"
                "  std.error.recover!(null);\n"
                "};\n"
                "func passthrough(fn) { return fn; }\n"
                "struct DecoBox {\n"
                "  n: int;\n"
                "  @passthrough func bump(&self) { self.n += 1; }\n"
                "}\n"
                "let deco_boxes = [DecoBox { n: 1 }];\n"
                "deco_boxes[0].bump();\n"
                "std.console.write_line(str(deco_boxes[0].n));\n"
                "func first_of([a, b]): int { return a * 10 + b; }\n"
                "std.console.write_line(str(first_of([4, 2])));\n"
                "func sort_first(rows: list): list {\n"
                "  rows[0].sort_in_place();\n"
                "  return rows;\n"
                "}\n"
                "std.console.write_line(str(sort_first([[5, 3]])));\n"
                "struct Race {\n"
                "  n: int = 0;\n"
                "  func slow(&self, gate) {\n"
                "    gate.wait();\n"
                "    self.n = self.n + 1;\n"
                "  }\n"
                "}\n"
                "let ra = Race {};\n"
                "let rb = Race {};\n"
                "func ra_work() { ra.slow(std.task.sleep(2)); }\n"
                "func rb_work() { rb.slow(std.task.sleep(1)); }\n"
                "let rta = launch ra_work();\n"
                "let rtb = launch rb_work();\n"
                "rta.wait();\n"
                "rtb.wait();\n"
                "std.console.write_line(str(ra.n));\n"
                "std.console.write_line(str(rb.n));\n"
                "func run_counter(c: Counter): int {\n"
                "  c.bump(2);\n"
                "  return c.n;\n"
                "}\n"
                "std.console.write_line(str(run_counter(Counter { n: 1 })));\n"
                "func local_struct(ignored: int): int {\n"
                "  struct Point { x: int; y: int; }\n"
                "  let p = Point { x: 3, y: 4 };\n"
                "  return p.x + p.y;\n"
                "}\n"
                "std.console.write_line(str(local_struct(0)));\n"
                "func local_enum(ignored: int): int {\n"
                "  enum Color { Red; Blue; }\n"
                "  let color = Color.Blue;\n"
                "  return match (color) {\n"
                "    case Color.Blue => 1;\n"
                "    case _ => 0;\n"
                "  };\n"
                "}\n"
                "std.console.write_line(str(local_enum(0)));\n"
                "func local_impl(ignored: int): int {\n"
                "  struct Local { x: int; }\n"
                "  impl Local { func get(self): int { return self.x; } }\n"
                "  let v = Local { x: 5 };\n"
                "  return v.get();\n"
                "}\n"
                "std.console.write_line(str(local_impl(0)));\n"
                "func identity[T any](x: T): T { return x; }\n"
                "func bind_probe(n: int): int {\n"
                "  let f = identity[int];\n"
                "  return f(n);\n"
                "}\n"
                "std.console.write_line(str(bind_probe(9)));\n"
                "let shared = [5, 6];\n"
                "func read_shared(ignored: int): int { return shared[0]; }\n"
                "std.console.write_line(str(read_shared(0)));\n",
            )
            native_image = native_image_path(
                os.path.join(tmp, "native.skim"))
            proc = subprocess.run(
                [BIN, "image", "build", native_main, "-o", native_image,
                 "--level=native"],
                text=True, capture_output=True, env=native_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [BIN, "image", "run", native_image],
                text=True, capture_output=True,
                env=dict(native_env, SKI_AOT_DEBUG="1", SKI_JIT="0"),
                timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert "[aot] native" in proc.stderr, proc.stderr
            assert "[aot] native bump" in proc.stderr, proc.stderr
            assert proc.stderr.count("[aot] native") >= 8, proc.stderr
            assert proc.stdout.splitlines() == [
                "3", "3", "42", "1", "3", "3", "3", "3", "8", "8", "7",
                "2", "2", "3", "3", "1", "3", "[1, 3, 2]", "gen defer",
                "caught gen fail", "caught gen body fail", "inner gen defer",
                "outer gen defer", "next {done: false, value: 1}",
                "caught wrap boom", "2", "42", "[[3, 5]]", "1", "1", "3",
                "7", "1", "5", "9", "5"], proc.stdout
            module_native = native_image_path(
                os.path.join(tmp, "module_native.skim"))
            proc = subprocess.run(
                [BIN, "image", "build", main, "-o", module_native,
                 "--level=native"],
                text=True, capture_output=True, env=native_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [BIN, "image", "run", module_native],
                text=True, capture_output=True,
                env=dict(native_env, SKI_AOT_DEBUG="1", SKI_JIT="0"),
                timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert "[aot] native" in proc.stderr, proc.stderr
            assert proc.stdout.splitlines()[0] == "4", proc.stdout

            # A generic-free application runs without any VM Proto entry.
            simple_main = write(
                tmp,
                "simple_native.ski",
                "import std;\n"
                "func add(a: int, b: int): int { return a + b; }\n"
                "std.console.write_line(str(add(1, 2)));\n"
                "func total(...xs: int): int {\n"
                "  let sum = 0;\n"
                "  for x in xs { sum += x; }\n"
                "  return sum;\n"
                "}\n"
                "std.console.write_line(str(total(1, 2, 3)));\n"
                "func inc(a: int, b: int = 1): int { return a + b; }\n"
                "std.console.write_line(str(inc(2)));\n"
                "func tiny(): float { return 1e-8; }\n"
                "std.console.write_line(str(tiny()));\n"
                "std.console.write_line(str(1e3 + 0.5));\n",
            )
            simple_image = native_image_path(
                os.path.join(tmp, "simple_native.skim"))
            proc = subprocess.run(
                [BIN, "image", "build", simple_main, "-o", simple_image,
                 "--level=native"],
                text=True, capture_output=True, env=native_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [BIN, "image", "run", simple_image],
                text=True, capture_output=True,
                env=dict(native_env, SKI_VM_TRACE="1", SKI_JIT="0"),
                timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == "3\n6\n3\n1e-08\n1000.5", proc.stdout
            assert "[vm]" not in proc.stderr, proc.stderr

            # SKI_AOT_STRICT accepts a fully native app (variadic and
            # default-argument bodies included).
            proc = subprocess.run(
                [BIN, "image", "run", simple_image],
                text=True, capture_output=True,
                env=dict(native_env, SKI_AOT_STRICT="1", SKI_JIT="0"),
                timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == "3\n6\n3\n1e-08\n1000.5", proc.stdout

            # Native lowering covers spread method write-back and
            # >64-argument spread calls without a build-time lowering gap.
            shape_args = ", ".join(["1"] * 64 + ["...tail"])
            shape_main = write(
                tmp,
                "native_shapes.ski",
                "import std;\n"
                "struct ShapeBox {\n"
                "  n: int;\n"
                "  func add(&self, d: int): int {\n"
                "    self.n = self.n + d;\n"
                "    return self.n;\n"
                "  }\n"
                "}\n"
                "let box = ShapeBox { n: 1 };\n"
                "let ds = [2];\n"
                "std.console.write_line(str(box.add(...ds)));\n"
                "std.console.write_line(str(box.n));\n"
                "func add_param(b: ShapeBox): int {\n"
                "  let args = [5];\n"
                "  b.add(...args);\n"
                "  return b.n;\n"
                "}\n"
                "std.console.write_line(str(add_param(ShapeBox { n: 10 })));\n"
                "func total(...xs) {\n"
                "  let sum = 0;\n"
                "  for x in xs { sum += x; }\n"
                "  return sum;\n"
                "}\n"
                "let tail = [5, 6];\n"
                "std.console.write_line(str(total(" + shape_args + ")));\n"
                "struct ShapeAcc {\n"
                "  total: int;\n"
                "  func add_all(&self, ...xs): int {\n"
                "    for x in xs { self.total += x; }\n"
                "    return self.total;\n"
                "  }\n"
                "}\n"
                "let acc = ShapeAcc { total: 0 };\n"
                "std.console.write_line(str(acc.add_all(" + shape_args + ")));\n"
                "std.console.write_line(str(acc.total));\n",
            )
            shape_image = native_image_path(
                os.path.join(tmp, "native_shapes.skim"))
            proc = subprocess.run(
                [BIN, "image", "build", shape_main, "-o", shape_image,
                 "--level=native"],
                text=True, capture_output=True, env=native_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [BIN, "image", "run", shape_image],
                text=True, capture_output=True,
                env=dict(native_env, SKI_AOT_STRICT="1", SKI_JIT="0"),
                timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.splitlines() == [
                "3", "3", "15", "75", "75", "75"], proc.stdout
            assert "[aot-strict]" not in proc.stderr, proc.stderr

            # Native top-level entries must propagate failures and sys.exit
            # through the native entry loop without VM fallback.
            for name, source, error_text, exit_code in top_level_cases:
                entry = write(tmp, "native_" + name + ".ski", source)
                entry_image = native_image_path(
                    os.path.join(tmp, "native_" + name + ".skim"))
                proc = subprocess.run(
                    [BIN, "image", "build", entry, "-o", entry_image,
                     "--level=native"],
                    text=True, capture_output=True, env=native_env,
                    timeout=120)
                assert proc.returncode == 0, proc.stderr
                proc = subprocess.run(
                    [os.path.abspath(BIN), "image", "run", entry_image],
                    text=True, capture_output=True,
                    env=dict(native_env, SKI_AOT_STRICT="1", SKI_JIT="0"),
                    cwd=tmp, timeout=60)
                assert proc.stdout == "before\n", (name, proc.stdout)
                assert "[aot-strict]" not in proc.stderr, proc.stderr
                if error_text is not None:
                    assert proc.returncode != 0, (name, proc.returncode)
                    assert error_text in proc.stderr, proc.stderr
                else:
                    assert proc.returncode == exit_code, (
                        name, proc.returncode)

            # Native lowering must update diagnostic locations per
            # instruction, including runtime errors from operations.
            native_location = write(
                tmp,
                "native_location.ski",
                "import std;\n"
                "func inner(): int {\n"
                "  let ok = 1 + 2;\n"
                "  let zero = 0;\n"
                "  return 10 / zero;\n"
                "}\n"
                "func outer(): int {\n"
                "  let v = inner();\n"
                "  return v + 1;\n"
                "}\n"
                "std.console.write_line(str(outer()));\n",
            )
            native_location_image = native_image_path(
                os.path.join(tmp, "native_location.skim"))
            proc = subprocess.run(
                [BIN, "image", "build", native_location, "-o",
                 native_location_image, "--level=native"],
                text=True, capture_output=True, env=native_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [os.path.abspath(BIN), "image", "run",
                 native_location_image],
                text=True, capture_output=True,
                env=dict(native_env, SKI_AOT_STRICT="1", SKI_JIT="0"),
                cwd=tmp, timeout=60)
            assert proc.returncode != 0, proc.stdout
            assert ":5:10: runtime error: division by zero" in proc.stderr, (
                proc.stderr)
            assert "in inner() called from line 8" in proc.stderr, proc.stderr
            assert "in outer() called from line 11" in proc.stderr, proc.stderr
            assert "[aot-strict]" not in proc.stderr, proc.stderr

        # Concurrent writers must all succeed and leave a readable artifact.
        concurrent = os.path.join(tmp, "concurrent")
        env["SKIMODCACHE"] = concurrent
        env["SKI_BC_CACHE"] = "readwrite"
        workers = [
            subprocess.Popen([BIN, main], text=True,
                             stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, env=env)
            for _ in range(4)
        ]
        for worker in workers:
            out, err = worker.communicate(timeout=60)
            assert worker.returncode == 0, err
            assert out.splitlines()[0] == "4", out
        env["SKI_BC_CACHE"] = "read"
        proc = run_file(main, env=env)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines()[0] == "4", proc.stdout

        proc = subprocess.run(
            [os.path.abspath(BIN), "build"], text=True, capture_output=True,
            env=dict(os.environ, SKI_IMAGE_BUILD="1"), cwd=tmp, timeout=30)
        assert proc.returncode == 1, proc.stdout
        assert "native builds are disabled" in proc.stderr, proc.stderr
        image_path = os.path.join(tmp, "app.skim")
        image_env = dict(os.environ, SKI_VM="1")
        proc = subprocess.run(
            [BIN, "image", "build", main, "-o", image_path, "--compress"],
            text=True, capture_output=True, env=image_env, timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert os.path.exists(image_path), proc.stderr
        proc = subprocess.run(
            [BIN, "image", "inspect", image_path],
            text=True, capture_output=True, env=image_env, timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert "compressed: yes" in proc.stdout, proc.stdout
        assert "bcprobe.add" in proc.stdout, proc.stdout
        proc = subprocess.run(
            [BIN, "image", "verify", image_path],
            text=True, capture_output=True, env=image_env, timeout=60)
        assert proc.returncode == 0, proc.stderr
        broken = image_path + ".broken"
        with open(image_path, "rb") as handle:
            data = bytearray(handle.read())
        data[len(data) // 2] ^= 0x40
        with open(broken, "wb") as handle:
            handle.write(data)
        proc = subprocess.run(
            [BIN, "image", "verify", broken],
            text=True, capture_output=True, env=image_env, timeout=60)
        assert proc.returncode != 0, proc.stdout
        isolated = os.path.join(tmp, "isolated")
        os.makedirs(isolated)
        proc = subprocess.run(
            [os.path.abspath(BIN), "image", "run", image_path],
            text=True, capture_output=True, env=image_env, cwd=isolated,
            timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines()[0] == "4", proc.stdout
        # The image and the source tree must agree on the whole output.
        direct = run_file(main, env=dict(os.environ, SKI_VM="1"))
        assert direct.returncode == 0, direct.stderr
        assert direct.stdout.splitlines() == proc.stdout.splitlines()

        stripped_path = os.path.join(tmp, "app_stripped.skim")
        proc = subprocess.run(
            [BIN, "image", "build", main, "-o", stripped_path,
             "--compress", "--strip-source"],
            text=True, capture_output=True, env=image_env, timeout=60)
        assert proc.returncode == 0, proc.stderr
        proc = subprocess.run(
            [BIN, "image", "inspect", stripped_path],
            text=True, capture_output=True, env=image_env, timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert "entry source: stripped" in proc.stdout, proc.stdout
        proc = subprocess.run(
            [os.path.abspath(BIN), "image", "run", stripped_path],
            text=True, capture_output=True, env=image_env, cwd=isolated,
            timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["4", "5", "box5", "one",
                                            "other"], proc.stdout

        for name, source, error_text, exit_code in top_level_cases:
            entry = write(tmp, name + ".ski", source)
            entry_image = os.path.join(tmp, name + ".skim")
            proc = subprocess.run(
                [BIN, "image", "build", entry, "-o", entry_image],
                text=True, capture_output=True, env=image_env, timeout=60)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [os.path.abspath(BIN), "image", "run", entry_image],
                text=True, capture_output=True, env=image_env,
                cwd=isolated, timeout=60)
            assert proc.stdout == "before\n", (name, proc.stdout)
            if error_text is not None:
                assert proc.returncode != 0, (name, proc.returncode)
                assert error_text in proc.stderr, proc.stderr
            else:
                assert proc.returncode == exit_code, (name, proc.returncode)

        # &self write-back through a subscript place survives the image
        # round-trip (the receiver marker is function-level in the Proto).
        inout_entry = write(
            tmp,
            "inout_image.ski",
            "import std;\n"
            "struct Counter {\n"
            "  n: int;\n"
            "  func bump(&self, d: int): int {\n"
            "    self.n += d;\n"
            "    return self.n;\n"
            "  }\n"
            "}\n"
            "let counters = [Counter { n: 1 }];\n"
            "std.console.write_line(str(counters[0].bump(2)));\n"
            "std.console.write_line(str(counters[0].n));\n"
            "let boxed = {\"k\": Counter { n: 5 }};\n"
            "std.console.write_line(str(boxed[\"k\"].bump(3)));\n"
            "std.console.write_line(str(boxed[\"k\"].n));\n"
            "let xs = [3, 1, 2];\n"
            "xs[0:2].sort_in_place();\n"
            "std.console.write_line(str(xs));\n"
            "struct Stale {\n"
            "  n: int = 0;\n"
            "  func boom(&self) {\n"
            "    defer fail!(\"late\");\n"
            "    self.n += 1;\n"
            "  }\n"
            "  func get(self): int { return self.n; }\n"
            "}\n"
            "let bad = Stale {};\n"
            "let stale = [Stale { n: 7 }];\n"
            "(bad.boom()) on error(e) { std.error.recover!(null); };\n"
            "std.console.write_line(str(stale[0].get()));\n"
            "std.console.write_line(str(stale[0].n));\n"
            "std.console.write_line(str(bad.n));\n"
            "func passthrough(fn) { return fn; }\n"
            "struct DecoBox {\n"
            "  n: int;\n"
            "  @passthrough func bump(&self) { self.n += 1; }\n"
            "}\n"
            "let deco_boxes = [DecoBox { n: 1 }];\n"
            "deco_boxes[0].bump();\n"
            "std.console.write_line(str(deco_boxes[0].n));\n"
            "func first_of([a, b]): int { return a * 10 + b; }\n"
            "std.console.write_line(str(first_of([4, 2])));\n",
        )
        inout_image = os.path.join(tmp, "inout_image.skim")
        proc = subprocess.run(
            [BIN, "image", "build", inout_entry, "-o", inout_image],
            text=True, capture_output=True, env=image_env, timeout=60)
        assert proc.returncode == 0, proc.stderr
        proc = subprocess.run(
            [os.path.abspath(BIN), "image", "run", inout_image],
            text=True, capture_output=True, env=image_env, cwd=isolated,
            timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == [
            "3", "3", "8", "8", "[1, 3, 2]", "7", "7", "0", "2",
            "42"], proc.stdout

        # Script arguments reach .skim images (image run and as a script).
        args_entry = write(
            tmp, "args_entry.ski",
            "import std;\n"
            "std.console.write_line(str(std.sys.args()));\n")
        args_image = os.path.join(tmp, "args.skim")
        proc = subprocess.run(
            [BIN, "image", "build", args_entry, "-o", args_image],
            text=True, capture_output=True, env=image_env, timeout=60)
        assert proc.returncode == 0, proc.stderr
        proc = subprocess.run(
            [os.path.abspath(BIN), "image", "run", args_image,
             "one", "two words"],
            text=True, capture_output=True, env=image_env, cwd=isolated,
            timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.strip() == "[one, two words]", proc.stdout
        proc = subprocess.run(
            [os.path.abspath(BIN), args_image, "solo"],
            text=True, capture_output=True, env=image_env, cwd=isolated,
            timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.strip() == "[solo]", proc.stdout

        isolated_bin = os.path.join(isolated, "bin")
        os.makedirs(isolated_bin, exist_ok=True)
        exe_suffix = ".exe" if os.name == "nt" else ""

        def packed_dir(output):
            return output + "-" + platform_tag()

        def packed_executable(output):
            return os.path.join(packed_dir(output),
                                os.path.basename(output) + exe_suffix)

        packed_app = os.path.join(isolated_bin, "app_packed")
        proc = subprocess.run(
            [BIN, "pack", stripped_path, "-o", packed_app,
             "--runtime", os.path.abspath(BIN)],
            text=True, capture_output=True, env=image_env, timeout=120)
        assert proc.returncode == 0, proc.stderr
        assert os.path.isdir(packed_dir(packed_app)), proc.stderr
        if os.name == "nt":
            assert any(name.endswith(".dll")
                       for name in os.listdir(packed_dir(packed_app))), proc.stderr
        else:
            assert any(".so" in name or name.endswith(".dylib")
                       for name in os.listdir(packed_dir(packed_app))), proc.stderr
        proc = subprocess.run(
            [packed_executable(packed_app)], text=True, capture_output=True,
            env=image_env, cwd=isolated, timeout=60)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["4", "5", "box5", "one",
                                            "other"], proc.stdout

        # A standalone runtime next to the CLI is the CLI-free host for
        # packed images; exercise it explicitly when the build provides it.
        standalone = os.path.join(
            os.path.dirname(os.path.abspath(BIN)),
            "ski_bytecode_runtime" + exe_suffix)
        if os.path.exists(standalone):
            packed_standalone = os.path.join(isolated_bin, "app_standalone")
            proc = subprocess.run(
                [BIN, "image", "pack", image_path, "-o", packed_standalone,
                 "--runtime", standalone],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [packed_executable(packed_standalone)], text=True, capture_output=True,
                env=image_env, cwd=isolated, timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.splitlines() == ["4", "5", "box5", "one",
                                                "other"], proc.stdout
            # Command-line arguments reach the standalone runtime.
            packed_args = os.path.join(isolated_bin, "args_standalone")
            proc = subprocess.run(
                [BIN, "image", "pack", args_image, "-o", packed_args,
                 "--runtime", standalone],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [packed_executable(packed_args), "alpha", "b c"], text=True,
                capture_output=True, env=image_env, cwd=isolated, timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == "[alpha, b c]", proc.stdout
            # A bare runtime can load an explicit image.
            proc = subprocess.run(
                [standalone, "--image", args_image, "alpha", "b c"],
                text=True, capture_output=True, env=image_env, cwd=isolated,
                timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == "[alpha, b c]", proc.stdout
            # Source entries can be packed directly with an explicit level.
            packed_direct = os.path.join(isolated_bin, "direct_bytecode")
            proc = subprocess.run(
                [BIN, "image", "pack", args_entry, "-o", packed_direct,
                 "--level=bytecode"],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [packed_executable(packed_direct)], text=True, capture_output=True,
                env=image_env, cwd=isolated, timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == "[]", proc.stdout

        native_runtime = os.path.join(
            os.path.dirname(os.path.abspath(BIN)),
            "ski_native_runtime" + exe_suffix)
        if os.path.exists(native_runtime) and all(
                shutil.which(tool) for tool in ("opt", "llc")):
            native_entry = write(
                tmp,
                "native_runtime_entry.ski",
                "import std;\n"
                "func answer(n: int): int { return n + 1; }\n"
                "std.console.write_line(str(answer(41)));\n",
            )
            native_runtime_image = native_image_path(
                os.path.join(tmp, "native_runtime_entry.skim"))
            proc = subprocess.run(
                [BIN, "image", "build", native_entry, "-o",
                 native_runtime_image, "--level=native"],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [native_runtime, "--image", native_runtime_image],
                text=True, capture_output=True, env=image_env, cwd=isolated,
                timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == "42", proc.stdout
            native_thread_entry = write(
                tmp,
                "native_thread_entry.ski",
                "import std;\n"
                "import std.math;\n"
                "func less_abs(a, b) { return std.math.abs(a) < std.math.abs(b); }\n"
                "func worker(ctx) {\n"
                "  let s = ctx.handles[\"s\"];\n"
                "  let l = ctx.handles[\"l\"];\n"
                "  let h = ctx.payload[\"h\"];\n"
                "  let pushed = std.heap.push(h, 4);\n"
                "  l.lock(func(v) { return v + 5; });\n"
                "  return {\"v\": s.get()[\"n\"], \"h\": std.heap.peek(pushed), "
                "\"l\": l.get()};\n"
                "}\n"
                "let s = std.thread.Shared({\"n\": 7});\n"
                "let l: Locked[int] = std.thread.Locked(1);\n"
                "let h = std.heap.from_list([3, -1, 2], less_abs);\n"
                "let msg = std.thread.Message.from({\"h\": h}, {\"s\": s, \"l\": l});\n"
                "let r1 = std.thread.spawn_function(worker, msg).join();\n"
                "let blob = std.entry.encode(worker);\n"
                "let r2 = std.thread.spawn_entry(blob, msg).join();\n"
                "std.console.write_line("
                "str(r1[\"ok\"]) + \":\" + str(r1[\"value\"][\"v\"]) + \":\" + "
                "str(r1[\"value\"][\"h\"]) + \":\" + str(r1[\"value\"][\"l\"]) + \":\" + "
                "str(r2[\"ok\"]) + \":\" + str(r2[\"value\"][\"v\"]) + \":\" + "
                "str(r2[\"value\"][\"h\"]) + \":\" + str(r2[\"value\"][\"l\"]));\n",
            )
            native_thread_image = native_image_path(
                os.path.join(tmp, "native_thread_entry.skim"))
            proc = subprocess.run(
                [BIN, "image", "build", native_thread_entry, "-o",
                 native_thread_image, "--level=native"],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [native_runtime, "--image", native_thread_image],
                text=True, capture_output=True, env=image_env, cwd=isolated,
                timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == (
                "true:7:-1:6:true:7:-1:11"), proc.stdout
            packed_native = os.path.join(isolated_bin, "app_native_aot")
            # Packing without --runtime selects the sibling native-AOT
            # runtime for an image that carries a native provider.
            proc = subprocess.run(
                [BIN, "image", "pack", native_runtime_image, "-o",
                 packed_native],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [packed_executable(packed_native)], text=True, capture_output=True,
                env=image_env, cwd=isolated, timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == "42", proc.stdout
            # `image pack <entry.ski> --level=native` builds the native
            # image internally and packs the native runtime in one step.
            packed_native_direct = os.path.join(isolated_bin,
                                                "direct_native")
            proc = subprocess.run(
                [BIN, "image", "pack", native_entry, "-o",
                 packed_native_direct, "--level=native"],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [packed_executable(packed_native_direct)], text=True, capture_output=True,
                env=image_env, cwd=isolated, timeout=60)
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.strip() == "42", proc.stdout
            # Explicit native level rejects a bytecode-only image at pack
            # time instead of producing an executable that fails at runtime.
            packed_level_rejected = os.path.join(isolated_bin,
                                                 "level_mismatch")
            proc = subprocess.run(
                [BIN, "image", "pack", image_path, "-o",
                 packed_level_rejected, "--level=native"],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode != 0, proc.stdout
            assert "requires a native image" in proc.stderr, proc.stderr
            # The native runtime refuses a bytecode-only image.
            packed_rejected = os.path.join(isolated_bin,
                                           "bytecode_on_native")
            proc = subprocess.run(
                [BIN, "image", "pack", image_path, "-o", packed_rejected,
                 "--runtime", native_runtime],
                text=True, capture_output=True, env=image_env, timeout=120)
            assert proc.returncode == 0, proc.stderr
            proc = subprocess.run(
                [packed_executable(packed_rejected)], text=True, capture_output=True,
                env=image_env, cwd=isolated, timeout=60)
            assert proc.returncode != 0, proc.stdout
            assert "no native provider" in proc.stderr, proc.stderr

    # Re-exporting an imported binding keeps the original identity.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "origin.ski",
              "package origin {\n"
              "  export struct Item {\n"
              "    value: int;\n"
              "  }\n"
              "  export let answer = 42;\n"
              "}\n")
        write(tmp, "facade.ski",
              "package facade {\n"
              "  import {Item} from origin;\n"
              "  import {answer} from origin;\n"
              "  export Item;\n"
              "  export answer;\n"
              "}\n")
        entry = write(tmp, "main.ski",
                      "import std;\n"
                      "import facade;\n"
                      "let item = facade.Item { value: 7 };\n"
                      "std.console.write_line(str(item.value));\n"
                      "std.console.write_line(str(facade.answer));\n")
        for env_extra in ({}, {"SKI_VM": "1"}, {"SKI_VM": "0"}):
            proc = run_file(entry, env=dict(os.environ, **env_extra))
            assert proc.returncode == 0, proc.stderr
            assert proc.stdout.splitlines() == ["7", "42"], proc.stdout

    check("a generator cannot cross a thread message",
          "import std;\n"
          "func gen() { yield 1; }\n"
          "let g = gen();\n"
          "std.generator.next(g);\n"
          'let msg = std.thread.Message.from({"g": g});\n',
          stderr="Message payload does not support generator")
