#!/usr/bin/env python3
"""Declaration-only include files."""
import glob
import os
import subprocess
import tempfile

from harness import *  # noqa: F401,F403


def write(tmp, rel, text):
    path = os.path.join(tmp, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(text)
    return path


def run_cases():
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "shared/dep.ski",
              "package dep {\n"
              "  export func twice(x) { return x * 2; }\n"
              "}\n")
        write(tmp, "shared/helpers.ski",
              "import std;\n"
              "import .dep;\n"
              "let header_value = 5;\n"
              "func greet(name) {\n"
              '  return "hi " + name + " " + str(dep.twice(header_value));\n'
              "}\n")
        write(tmp, "pkg.ski",
              "package pkg {\n"
              '  include "shared/helpers.ski";\n'
              '  export func inside() { return greet("pkg"); }\n'
              "}\n")
        main = write(tmp, "main.ski",
                     "import std;\n"
                     "import pkg;\n"
                     'include "shared/helpers.ski";\n'
                     'include "shared/helpers.ski";\n'
                     'std.console.write_line(greet("main"));\n'
                     "std.console.write_line(str(header_value));\n"
                     "std.console.write_line(pkg.inside());\n")
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == [
            "hi main 10", "5", "hi pkg 10"], proc.stdout

    # Included declarations inherit the includer's package/module identity.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "shared/types.ski",
              "import std;\n"
              "struct T { x: int; }\n"
              "func describe() {\n"
              "  return std.type.package_name(T { x: 1 }) + \"|\" +\n"
              "         std.type.module_name(T { x: 1 });\n"
              "}\n")
        write(tmp, "pkg.ski",
              "package pkg {\n"
              '  include "shared/types.ski";\n'
              "  export func info() { return describe(); }\n"
              "}\n")
        write(tmp, "shared/main_types.ski",
              "import std;\n"
              "struct M { x: int; }\n"
              "func describe_main() {\n"
              "  return std.type.package_name(M { x: 1 }) + \"|\" +\n"
              "         std.type.module_name(M { x: 1 });\n"
              "}\n")
        main = write(tmp, "main.ski",
                     "import std;\n"
                     "import pkg;\n"
                     'include "shared/main_types.ski";\n'
                     "std.console.write_line(describe_main());\n"
                     "std.console.write_line(pkg.info());\n")
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout.splitlines() == ["main|", "pkg|"], proc.stdout

    # Package/module declarations and executable statements are rejected.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "bad_exec.ski", 'import std;\nstd.console.write_line("nope");\n')
        main = write(tmp, "main_exec.ski",
                     'include "bad_exec.ski";\n')
        proc = run_file(main)
        assert proc.returncode == 1, proc.stdout
        assert "include file may only contain declarations" in proc.stderr, (
            proc.stderr)

        write(tmp, "bad_pkg.ski",
              "package bad { export func f() { return 1; } }\n")
        main = write(tmp, "main_pkg.ski", 'include "bad_pkg.ski";\n')
        proc = run_file(main)
        assert proc.returncode == 1, proc.stdout
        assert "include file may only contain declarations" in proc.stderr, (
            proc.stderr)

        write(tmp, "ok.ski", "func ok() { return 1; }\n")
        main = write(tmp, "main_func.ski",
                     'import std;\nfunc outer() {\n  include "ok.ski";\n  return 1;\n}\n'
                     "std.console.write_line(str(outer()));\n")
        proc = run_file(main)
        assert proc.returncode == 1, proc.stdout
        assert "include is only allowed at declaration level" in proc.stderr, (
            proc.stderr)

    # include-once, cycles and missing files.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "a.ski", 'include "b.ski";\n')
        write(tmp, "b.ski", 'include "a.ski";\n')
        main = write(tmp, "main_cycle.ski", 'include "a.ski";\n')
        proc = run_file(main)
        assert proc.returncode == 1, proc.stdout
        assert "cyclic include" in proc.stderr, proc.stderr

        main = write(tmp, "main_missing.ski",
                     'include "missing.ski";\n')
        proc = run_file(main)
        assert proc.returncode == 1, proc.stdout
        assert "include file not found" in proc.stderr, proc.stderr

    # Paths may use .. and absolute locations.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "shared/value.ski", "let shared_value = 9;\n")
        main = write(tmp, "app/main.ski",
                     'import std;\ninclude "../shared/value.ski";\n'
                     "std.console.write_line(str(shared_value));\n")
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "9\n", repr(proc.stdout)

    # Embedded package includes splice declarations into the same package.
    with tempfile.TemporaryDirectory() as tmp:
        main = write(tmp, "embedded_include.ski",
                     "import std;\n"
                     "import std.linalg;\n"
                     "import std.nn;\n"
                     "std.nn.sigmoid(std.linalg.identity(2));\n")
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr

    # A struct declared in an include fragment belongs to the including
    # package, so an outer impl and literal still resolve it.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "frag.ski", "struct Box { x: int = 3; }\n")
        write(tmp, "box.ski",
              "package box {\n"
              '  include "frag.ski";\n'
              "  impl Box {\n"
              "    func twice(self): int { return self.x * 2; }\n"
              "  }\n"
              "  export func use(): int {\n"
              "    let b = Box {};\n"
              "    return b.twice();\n"
              "  }\n"
              "}\n")
        main = write(tmp, "main_box.ski",
                     "import std;\n"
                     "import box;\n"
                     "std.console.write_line(str(box.use()));\n")
        proc = run_file(main)
        assert proc.returncode == 0, proc.stderr
        assert proc.stdout == "6\n", repr(proc.stdout)

    # Included declarations are recorded into bytecode and native images and
    # remain usable when the image runs without the source tree.
    with tempfile.TemporaryDirectory() as tmp:
        write(tmp, "shared/helper.ski",
              "func included_add(a, b) { return a + b; }\n")
        main = write(tmp, "main_image.ski",
                     "import std;\n"
                     'include "shared/helper.ski";\n'
                     "std.console.write_line(str(included_add(20, 22)));\n")
        isolated = os.path.join(tmp, "isolated")
        os.makedirs(isolated)
        for level in ("bytecode", "native"):
            base = os.path.join(tmp, f"inc_{level}")
            built = subprocess.run(
                [BIN, "image", "build", f"--level={level}", main, "-o", base],
                text=True, capture_output=True, timeout=60)
            assert built.returncode == 0, built.stderr
            images = sorted(glob.glob(base + "*.skim"))
            assert len(images) == 1, images
            ran = subprocess.run(
                [os.path.abspath(BIN), "image", "run", images[0]],
                text=True, capture_output=True, cwd=isolated, timeout=60)
            assert ran.returncode == 0, ran.stderr
            assert ran.stdout.strip() == "42", (level, ran.stdout)

