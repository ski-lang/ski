#!/usr/bin/env python3
"""Native-AOT cross-process IPC smoke/regression test.

Builds a native image and verifies that function/closure transfer uses the
SKNP entry descriptor (no Proto/STTH bytecode payload) across process spawn,
in-process threads, full CLI image runs and the CLI-free native runtime.
"""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HELPER_PROGRAM = """package ipc_helper {
  let base = 10;
  func inner(x) { return x + base; }
  export func calc(x) { return inner(x) * 2; }
}
"""

PROGRAM = """import std;
import ipc_helper;
struct Point {
  x: int;
  y: int;
  func sum(self): int { return self.x + self.y; }
  func bump(&self, d: int): int { self.x += d; return self.x; }
}
enum Kind { Num { n: int; } Empty; }
let base = 10;
func make_worker(k: int) {
  func pat([a, b], v: int = 2): int {
    return a * 100 + b * 10 + v + k;
  }
  func helper(v: int = 2): int { return v * k; }
  func worker(ctx) {
    let n = ctx.payload["n"];
    let p = Point { x: n, y: 3 };
    let bumped = p.bump(2);
    let kk = match (ctx.payload["kind"]) {
      case Kind.Num { n } => n;
      default => 0;
    };
    let xs = [1, 2];
    let total = p.sum() + helper() + base + kk + pat(xs) +
                ipc_helper.calc(n);
    return {"v": total, "bumped": bumped};
  }
  return worker;
}
let w = make_worker(4);
let msg = std.thread.Message.from({"n": 5, "kind": Kind.Num { n: 7 }});
let blob = std.entry.encode(w);
std.fs.write_bytes("blob.bin", blob);
let r = std.process.run_entry(blob, msg);
std.console.write_line(str(r["ok"]) + ":" + str(r["value"]["v"]) + ":" +
                      str(r["value"]["bumped"]));
let p = std.process.spawn_entry(blob, msg);
let r2 = std.process.result(p, 10000);
std.console.write_line(str(r2["ok"]) + ":" + str(r2["value"]["v"]) + ":" +
                       str(r2["value"]["bumped"]));
let rf = std.process.run_function(w, msg);
std.console.write_line(str(rf["ok"]) + ":" + str(rf["value"]["v"]) + ":" +
                       str(rf["value"]["bumped"]));
let t = std.thread.spawn_entry(blob, msg);
let tr = t.join();
std.console.write_line(str(tr["ok"]) + ":" + str(tr["value"]["v"]) + ":" +
                       str(tr["value"]["bumped"]));
"""

EXPECTED = ("true:191:7\n" * 4)
TIMEOUT = 120


def run(command, cwd, env=None):
    merged = dict(os.environ)
    merged["SKI_VM"] = "1"
    merged["SKI_PACKAGE_PATH"] = os.pathsep.join(
        [str(Path(__file__).resolve().parent.parent / "extras"),
         str(Path(__file__).resolve().parent.parent / "examples")])
    if env:
        merged.update(env)
    return subprocess.run(
        [str(part) for part in command],
        cwd=cwd,
        env=merged,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
        timeout=TIMEOUT,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--native-runtime")
    args = parser.parse_args()
    binary = Path(args.binary).resolve()
    if not binary.exists():
        print(f"missing binary: {binary}", file=sys.stderr)
        return 2

    failures = []

    def check(label, proc):
        if proc.returncode != 0 or proc.stdout != EXPECTED:
            failures.append(
                f"{label}: rc={proc.returncode} out={proc.stdout!r} "
                f"err={proc.stderr[-2000:]!r}")

    with tempfile.TemporaryDirectory(prefix="ski-native-ipc-") as raw:
        temp = Path(raw)
        script = temp / "program.ski"
        script.write_text(PROGRAM, encoding="utf-8")
        (temp / "ipc_helper.ski").write_text(HELPER_PROGRAM,
                                              encoding="utf-8")
        image_base = temp / "app"
        built = run([binary, "image", "build", "--level=native",
                     "program.ski", "-o", image_base], temp)
        if built.returncode != 0:
            print(f"native image build failed: rc={built.returncode} "
                  f"err={built.stderr[-2000:]!r}", file=sys.stderr)
            return 1
        images = sorted(temp.glob("*.skim"))
        if not images:
            print("native image build produced no .skim", file=sys.stderr)
            return 1
        image = images[0]

        proc = run([binary, "image", "run", image], temp)
        check("cli-image-run", proc)
        blob_path = temp / "blob.bin"
        if not blob_path.exists():
            failures.append("blob.bin was not written")
        else:
            blob = blob_path.read_bytes()
            if len(blob) < 32 or blob[:4] != b"SKNP" or blob[8] != 12:
                failures.append(
                    "entry descriptor is not a SKNP EntryDescriptor frame")
            if b"STTH" in blob:
                failures.append("entry descriptor still contains STTH Proto bytes")

        native = (Path(args.native_runtime).resolve()
                  if args.native_runtime else binary.parent / "ski_native_runtime")
        if native.exists():
            proc = run([native, "--image", image], temp)
            check("native-runtime-image", proc)
        else:
            print(f"native runtime unavailable; skipped: {native}",
                  file=sys.stderr)

    if failures:
        for failure in failures:
            print(f"native ipc: {failure}", file=sys.stderr)
        return 1
    print("native ipc: passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
