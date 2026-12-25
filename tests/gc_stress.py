#!/usr/bin/env python3
"""Run a small GC-stress workload against the VM and optional JIT path."""
import os
import platform
import shutil
import subprocess
import sys
import tempfile

BIN = sys.argv[1]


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

SOURCE = """
import std;
func boom() { std.error.fail!(\"boom\"); }
func make(n) {
  let x = n;
  func f() { return x; }
  return f;
}
func slow_make(v) {
  let t = 0;
  for (let i in std.utils.range(2000)) { t = t + i; }
  return make(v);
}
func slow_true(v) {
  let t = 0;
  for (let i in std.utils.range(2000)) { t = t + i; }
  return true;
}
func slow_key(v) {
  let t = 0;
  for (let i in std.utils.range(2000)) { t = t + i; }
  return v;
}
func slow_cmp(a, b) {
  let t = 0;
  for (let i in std.utils.range(2000)) { t = t + i; }
  if (a < b) { return -1; }
  if (a > b) { return 1; }
  return 0;
}
func make_one(n) { return func(pad) { return n + pad; }; }
func slow_make_one(v) {
  let t = 0;
  for (let i in std.utils.range(2000)) { t = t + i; }
  return make_one(v);
}
func apply_pair(a, b, pad) { return a(pad) + b(pad); }
let i = 0;
let total = 0;
while (i < 2000) {
  let f = make(i);
  total = total + f();
  let v = boom() on error(e) {
    let y = make(i);
    func g() { return y(); }
    total = total + g();
    std.error.recover!(g);
  };
  total = total + v();
  i = i + 1;
}
std.console.write_line(\"loop \" + str(total));

// Builtin accumulators keep user values only in C++ locals while the
// callback runs; they must be registered as GC roots.
let mapped = std.list.map([1, 2, 3], slow_make);
let map_total = 0;
for (let f in mapped) { map_total = map_total + f(); }
std.console.write_line(\"map \" + str(map_total));

let kept = std.list.filter([1, 2, 3], slow_true);
std.console.write_line(\"filter \" + str((kept).length()));

std.console.write_line(\"reduce \" + str(std.list.reduce([1, 2, 3], func(a, b) { return a + b; }, 0)));

let uniq = std.list.unique_by([1, 1, 2, 3], slow_key);
std.console.write_line(\"unique \" + str((uniq).length()));

let sorted = std.list.sort([3, 1, 2], slow_cmp);
std.console.write_line(\"sort \" + str(sorted));

let top = std.list.top_k([5, 4, 3], 2, slow_cmp);
std.console.write_line(\"top \" + str(top));

let groups = std.list.group_by([1, 2, 3], func(v) { return v % 2; });
std.console.write_line(\"groups \" + str((std.dict.keys(groups)).length()));

func stage(n) {
  let x = n;
  return func(f) { return func() { return f() + x; }; };
}
let chain = std.fn.compose(stage(100), stage(200));
let chained = chain(func() { return 1; })();
std.console.write_line(\"compose \" + str(chained));

let captured = std.result.capture(func() {
  let x = 9;
  return func() { return x; };
});
std.console.write_line(\"capture \" + str(std.result.value(captured)()));

// Closure upvalue cells: closed after the creator returns, and open while
// the creator frame is still running.
func make_counter(start) {
  let n = start;
  func step() { n = n + 1; return n; }
  return step;
}
let counter = make_counter(0);
let counter_total = 0;
let k = 0;
while (k < 200) { counter_total = counter_total + counter(); k = k + 1; }
std.console.write_line(\"closure \" + str(counter_total));

func open_cell_total() {
  let n = 0;
  func step() { n = n + 1; return n; }
  let total = 0;
  let i = 0;
  while (i < 100) { total = total + step(); i = i + 1; }
  return total;
}
std.console.write_line(\"open \" + str(open_cell_total()));

func make_many(start) {
  let n = start;
  func bump() { n = n + 1; return n; }
  return bump;
}
let made = 0;
let m = 0;
while (m < 200) {
  let c = make_many(m);
  made = made + c();
  m = m + 1;
}
std.console.write_line(\"make \" + str(made));

// Iterator state keeps the iterable reachable for the loop's lifetime.
func iter_total(n) {
  let xs = [];
  let i = 0;
  while (i < n) { xs = std.list.append(xs, i); i = i + 1; }
  let total = 0;
  for (let x in xs) { total = total + x; }
  for (let k, v in {\"a\": 1, \"b\": 2}) { total = total + (k).length() + v; }
  return total;
}
let iter_sum = 0;
let it = 0;
while (it < 200) { iter_sum = iter_sum + iter_total(4); it = it + 1; }
std.console.write_line(\"iter \" + str(iter_sum));

// Handlers keep the captured error and recover value alive across unwinds.
func handler_fail(n) {
  if (n > 0) { std.error.fail!(\"handler boom\"); }
  return n;
}
func handler_total(n) {
  let total = 0;
  let i = 0;
  while (i < n) {
    total = total + (handler_fail(i) on error(e) { std.error.recover!(1); });
    i = i + 1;
  }
  return total;
}
std.console.write_line(\"handler \" + str(handler_total(50)));

// Deferred assignments capture slots; their cells must stay rooted.
func defer_total(n) {
  let total = 0;
  let i = 0;
  while (i < n) {
    defer total = total + i;
    i = i + 1;
  }
  return total;
}
std.console.write_line(\"defer \" + str(defer_total(50)));

// Lazy iterators and generator parameters live in C++ state until the
// generator runs; they must be registered on the generator value.
func make_adder(n) {
  let x = n + 100;
  return func(v) { return v + x; };
}
let lazy = std.iter.map([1, 2, 3], make_adder(10));
let lazy_total = 0;
std.iter.for_each(lazy, func(v) { lazy_total = lazy_total + v; });
std.console.write_line(\"lazy \" + str(lazy_total));

func gen_echo(v) {
  yield v;
  v = null;
  yield 1;
}
let gen = gen_echo(slow_make(5));
let gen_first = std.generator.next(gen);
std.console.write_line(\"generator \" + str(gen_first[\"value\"]()));
std.generator.next(gen);
std.generator.next(gen);
// Direct AST calls collect arguments into C++ locals. A nested VM/JIT call
// must not clear the scope of an earlier closure argument.
let pair_total = apply_pair(make_one(1), slow_make_one(2), 0);
std.console.write_line(\"pair \" + str(pair_total));

// A member call frees its receiver while the JIT slot is still rooted.
struct Holder {
  f: Callable;
  func run(self, g, pad, churn) { return self.f(pad) + g(pad); }
}
let holder = Holder { f: make_one(3) };
let member_total = holder.run(make_one(4), 0, slow_key(0));
std.console.write_line(\"member \" + str(member_total));

// Native owners hold script values in C++ state.  Their visitors must keep
// captured scopes alive, including when a detached method outlives the
// userdata that created it.
struct NativeBox {
  value: int;
}
func native_payload(n) {
  let r = ref NativeBox { value: n };
  let w: weak NativeBox = r;
  let f = func() { return r.value; };
  return {"max": 1, "watch": w, "f": f};
}
func native_churn() {
  let i = 0;
  while (i < 2000) {
    let junk = func(pad) { return pad + i; };
    i = i + 1;
  }
}

let builder_payload = native_payload(41);
let builder_watch = builder_payload["watch"];
let builder = std.list.builder();
let builder_push = builder.push;
let builder_build = builder.build;
builder_push(builder_payload["f"]);
builder_payload = null;
builder = null;
native_churn();
let builder_line = match (builder_watch) {
  case is weak NativeBox => {
    let revived = std.ref.upgrade(builder_watch);
    "builder " + str(revived != null) + " " +
      str(revived.value) + " " + str(builder_build()[0]());
  }
  default => "builder false";
};
println(builder_line);

let pool_payload = native_payload(7);
let pool_watch = pool_payload["watch"];
let pool = std.db.pool(":memory:", pool_payload);
let pool_acquire = pool.acquire;
let pool_release = pool.release;
let pool_close = pool.close;
pool_payload = null;
pool = null;
native_churn();
let pool_line = match (pool_watch) {
  case is weak NativeBox => {
    let revived = std.ref.upgrade(pool_watch);
    "dbpool " + str(revived != null) + " " + str(revived.value);
  }
  default => "dbpool false";
};
let db = pool_acquire();
println(pool_line + " " + str(db != null));
println("dbquery " +
        str(std.db.query(db, "SELECT 1 AS n")[0]["n"]));
println("dbclose " + str(pool_release(db)) + " " + str(pool_close()));

let churn = slow_true(0);
std.console.write_line(\"churn \" + str(churn));
"""

EXPECTED = [
    "loop 5997000",
    "map 6",
    "filter 3",
    "reduce 6",
    "unique 3",
    "sort [1, 2, 3]",
    "top [3, 4]",
    "groups 2",
    "compose 301",
    "capture 9",
    "closure 20100",
    "open 5050",
    "make 20100",
    "iter 2200",
    "handler 49",
    "defer 1275",
    "lazy 336",
    "generator 5",
    "pair 3",
    "member 7",
    "builder true 41 41",
    "dbpool true 7 true",
    "dbquery 1",
    "dbclose true true",
    "churn true",
]


def run(extra, args=()):
    env = os.environ.copy()
    env["SKI_VM"] = "1"
    env["SKI_GC_STRESS"] = "1"
    env["SKI_GC_VERIFY_ROOTS"] = "1"
    env["SKI_TEST_TIMEOUT"] = "180"
    env.update(extra)
    return subprocess.run(
        [BIN, *args],
        input=SOURCE,
        text=True,
        encoding="utf-8",
        capture_output=True,
        env=env,
        timeout=180,
    )


def check(proc, label):
    if proc.returncode != 0:
        sys.stderr.write(f"{label}: exit {proc.returncode}\n{proc.stderr}")
        return False
    missing = [line for line in EXPECTED if line not in proc.stdout]
    if missing:
        sys.stderr.write(
            f"{label}: missing {missing}\nstdout:\n{proc.stdout}\n"
            f"stderr:\n{proc.stderr}\n")
        return False
    return True


CELL_SOURCE = """
import std;
let xs = std.utils.range(0, 30000);
let total = 0;
for (let x in xs) {
  let f = func() { return f; };
  total = total + 1;
}
println(str(total));
"""


def check_cell_lifetime():
    ok = True
    cases = [
        ("vm", {"SKI_JIT": "0"}, ["--vm"]),
        ("jit", {"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "1"}, []),
        ("ast", {"SKI_JIT": "0"}, ["--no-vm"]),
    ]
    for label, extra, args in cases:
        env = os.environ.copy()
        env["SKI_GC_STATS"] = "1"
        env.update(extra)
        proc = subprocess.run(
            [BIN, *args],
            input=CELL_SOURCE,
            text=True,
            encoding="utf-8",
            capture_output=True,
            env=env,
            timeout=120,
        )
        if proc.returncode != 0:
            sys.stderr.write(f"cell-{label}: exit {proc.returncode}\n{proc.stderr}")
            ok = False
            continue
        lines = [line for line in proc.stderr.splitlines()
                 if line.startswith("[gc]")]
        if not lines:
            sys.stderr.write(f"cell-{label}: no [gc] stats\n{proc.stderr}")
            ok = False
            continue
        fields = {}
        for token in lines[-1].split()[1:]:
            key, _, value = token.partition("=")
            fields[key] = value
        try:
            live = int(fields["live"])
            live_cells = int(fields["live_cells"])
            live_funcs = int(fields["live_funcs"])
        except (KeyError, ValueError):
            sys.stderr.write(f"cell-{label}: bad stats line {lines[-1]}\n")
            ok = False
            continue
        if live > 64 or live_cells > 1024 or live_funcs > 1024:
            sys.stderr.write(
                f"cell-{label}: retained objects live={live} "
                f"live_cells={live_cells} live_funcs={live_funcs}\n")
            ok = False
    return ok


REF_SOURCE = """
import std;
struct Node { next: ref Node? = null; }
let i = 0;
while (i < 20000) {
  let n = ref Node {};
  n.next = n;
  i = i + 1;
}
println("done");
"""


def check_ref_lifetime():
    ok = True
    cases = [
        ("vm", {"SKI_JIT": "0"}, ["--vm"]),
        ("jit", {"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "1"}, []),
        ("ast", {"SKI_JIT": "0"}, ["--no-vm"]),
    ]
    for label, extra, args in cases:
        env = os.environ.copy()
        env["SKI_GC_STATS"] = "1"
        env.update(extra)
        proc = subprocess.run(
            [BIN, *args],
            input=REF_SOURCE,
            text=True,
            encoding="utf-8",
            capture_output=True,
            env=env,
            timeout=120,
        )
        if proc.returncode != 0 or "done" not in proc.stdout:
            sys.stderr.write(f"ref-{label}: exit {proc.returncode}\n{proc.stderr}")
            ok = False
            continue
        lines = [line for line in proc.stderr.splitlines()
                 if line.startswith("[gc]")]
        if not lines:
            sys.stderr.write(f"ref-{label}: no [gc] stats\n{proc.stderr}")
            ok = False
            continue
        fields = {}
        for token in lines[-1].split()[1:]:
            key, _, value = token.partition("=")
            fields[key] = value
        try:
            live_refs = int(fields["live_refs"])
        except (KeyError, ValueError):
            sys.stderr.write(f"ref-{label}: bad stats line {lines[-1]}\n")
            ok = False
            continue
        if live_refs > 64:
            sys.stderr.write(
                f"ref-{label}: retained refs live_refs={live_refs}\n")
            ok = False
    return ok


LIVE_GRAPH_SOURCE = """
import std;
import std.dict_key;
struct User { id: int; cache: list[int]; }
impl User {
  func dict_hash(self) { return self.id; }
  func key_eq(self, other) { return self.id == other.id; }
}
let d = {};
let i = 0;
while (i < 3000) { d[User { id: i, cache: [] }] = i; i = i + 1; }
let s = 0;
i = 0;
while (i < 30000) {
  s = s + d[User { id: i % 3000, cache: [i] }];
  i = i + 1;
}
std.console.write(s);
"""


def check_live_graph_budget():
    """A large live root graph must not be scanned every base scope budget."""
    env = os.environ.copy()
    env.pop("SKI_GC_SCOPE_BUDGET", None)
    env.pop("SKI_GC_CELL_BUDGET", None)
    env.pop("SKI_GC_STRESS", None)
    env["SKI_GC_STATS"] = "1"
    env["SKI_VM"] = "1"
    env["SKI_JIT"] = "0"
    proc = subprocess.run(
        [BIN],
        input=LIVE_GRAPH_SOURCE,
        text=True,
        encoding="utf-8",
        capture_output=True,
        env=env,
        timeout=120,
    )
    if proc.returncode != 0 or "44985000" not in proc.stdout:
        sys.stderr.write(
            f"live-graph: exit {proc.returncode} stdout={proc.stdout!r}\n"
            f"{proc.stderr}")
        return False
    max_budget = 0
    saw_gc = False
    for line in proc.stderr.splitlines():
        if not line.startswith("[gc]"):
            continue
        saw_gc = True
        for token in line.split()[1:]:
            key, _, value = token.partition("=")
            if key == "budget":
                try:
                    max_budget = max(max_budget, int(value))
                except ValueError:
                    pass
    if not saw_gc:
        sys.stderr.write(f"live-graph: no [gc] stats\n{proc.stderr}")
        return False
    if max_budget <= 8192:
        sys.stderr.write(
            f"live-graph: GC budget never grew (max={max_budget})\n")
        return False
    return True


def check_native_stress():
    if not all(shutil.which(tool) for tool in ("opt", "llc")):
        return True
    with tempfile.TemporaryDirectory() as tmp:
        source = os.path.join(tmp, "native_gc_stress.ski")
        image = os.path.join(
            tmp, "native_gc_stress-" + platform_tag() + ".skim")
        with open(source, "w", encoding="utf-8") as handle:
            handle.write(SOURCE)
        build_env = os.environ.copy()
        build_env["SKI_VM"] = "1"
        build = subprocess.run(
            [BIN, "image", "build", source, "-o", image, "--level=native"],
            text=True,
            encoding="utf-8",
            capture_output=True,
            env=build_env,
            timeout=180,
        )
        if build.returncode != 0:
            sys.stderr.write(
                f"native-stress build: exit {build.returncode}\n"
                f"{build.stderr}")
            return False
        run_env = os.environ.copy()
        run_env.update({
            "SKI_VM": "1",
            "SKI_JIT": "0",
            "SKI_AOT_STRICT": "1",
            "SKI_GC_STRESS": "1",
            "SKI_GC_VERIFY_ROOTS": "1",
            "SKI_GC_STATS": "1",
            "SKI_TEST_TIMEOUT": "180",
        })
        proc = subprocess.run(
            [BIN, "image", "run", image],
            text=True,
            encoding="utf-8",
            capture_output=True,
            env=run_env,
            timeout=180,
        )
        if not check(proc, "native-stress"):
            return False
        if "[gc] n=" not in proc.stderr:
            sys.stderr.write("native-stress: GC stress did not collect\n")
            return False
        return True


proc = run({"SKI_JIT": "0"})
ok = check(proc, "vm-stress")
proc = run({"SKI_JIT": "1", "SKI_JIT_THRESHOLD": "1"})
ok = check(proc, "jit-stress") and ok
proc = run({"SKI_JIT": "0"}, ["--no-vm"])
ok = check(proc, "ast-stress") and ok
ok = check_cell_lifetime() and ok
ok = check_ref_lifetime() and ok
ok = check_live_graph_budget() and ok
ok = check_native_stress() and ok
sys.exit(0 if ok else 1)
