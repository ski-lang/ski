#!/usr/bin/env python3
"""Validate the public API contract registry for core std modules.

The registry lives in docs/std-api-contracts.md.  This checker derives the
public API inventory from docs/stdlib.md and lib/std/ipc.ski, verifies that
every core API is registered, that every missing static signature has an
explicit `any:` exception with a reason, and that the documented contract
classes are defined.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STDLIB = ROOT / "docs" / "stdlib.md"
CONTRACTS = ROOT / "docs" / "std-api-contracts.md"
IPC_SOURCE = ROOT / "lib" / "std" / "ipc.ski"
TYPECHECK_FILES = sorted(
    (ROOT / "src" / "interpreter").glob("typecheck_builtin*.cpp"))
BUILTIN_REGISTRY = ROOT / "src" / "interpreter" / "builtin_registry.cpp"
TEST_MODULE = ROOT / "tests" / "cases" / "api_contracts.py"
TEST_RUNNER = ROOT / "tests" / "test_ski.py"

CORE_MODULES = (
    "io", "fs", "process", "ipc", "net", "task", "thread",
    "list", "dict", "string", "bytes",
)

NON_FUNCTION_VALUES = {
    "std.io.stdin", "std.io.stdout", "std.io.stderr",
}

IPC_NATIVE_METHODS = (
    "std.ipc.SharedState.load",
    "std.ipc.SharedState.store",
    "std.ipc.SharedState.fetch_add",
    "std.ipc.SharedState.compare_exchange",
    "std.ipc.SharedState.slots",
    "std.ipc.SharedState.close",
    "std.ipc.Lock.release",
)

ANY_EXCEPTIONS = {
    "std.bytes.builder":
        "opaque mutable builder handle; method surface is runtime checked",
    "std.dict.get":
        "returns V, null, or the caller fallback; fallback type is dynamic",
    "std.list.builder":
        "opaque mutable builder handle; method surface is runtime checked",
    "std.net.connection_registry":
        "returns an internal native registry userdata without a public named type",
    "std.string.builder":
        "opaque mutable builder handle; method surface is runtime checked",
    "std.string.substr":
        "gradual union inference compatibility with existing seed frontend scripts",
    "std.task.scope":
        "callback callability diagnostic is intentionally runtime-validated for compatibility",
}

CONTRACT_CLASSES = {
    "io-read": "timeout_ms=0 blocks until data/EOF; negative/non-int timeout is rejected; options must be dict; EOF returns null; IO errors throw io.*; stream is borrowed, no close",
    "io-write": "timeout_ms=0 blocks; negative/non-int timeout is rejected; options must be dict; returns written byte count; write_all throws io.short_write; stream is borrowed",
    "io-stream": "stream operations validate options; close is idempotent and returns bool; stdio streams reject close with io.not_closable; seek/tell require seekable stream; buffered/select follow stream ownership rules",
    "fs-read": "path must be string; options validate encoding/errors/timeout_ms and reject unknown keys with fs.invalid_option; sync and *_async return the same value; failures throw fs.*",
    "fs-write": "path/data types are checked; options validate encoding/errors/timeout_ms and reject unknown keys with fs.invalid_option; returns written byte count; failures throw fs.*",
    "fs-op": "path arguments are checked; options validate allowed keys and reject unknown keys with fs.invalid_option; async variants return the same value type; failures throw fs.*; open returns an owned file handle",
    "process-spawn": "command/options are validated; spawn_command/spawn_pipe return process handles with documented stdin/stdout ownership; process_io borrows stdio and exposes only public write/flush/read_line/read_exact/close",
    "process-query": "wait/kill/close/pid/query operations validate target/options; wait timeout throws without killing the process unless terminate_on_timeout is true; close does not kill the process",
    "process-worker": "worker handles are owned by caller; timeouts follow timeout_ms=0 wait semantics; worker failures return structured errors",
    "net-tcp": "host/port/family/timeout arguments are validated; timeout_ms=0 means no timeout; returns socket/bytes/int as documented; network errors throw runtime errors; close is separate",
    "net-udp": "address/family/timeout arguments are validated; timeout_ms=0 means no timeout; datagrams are dict<string, any> with data/address/port; errors throw",
    "net-address": "resolve/local_addr/peer_addr return documented dict/list shapes; family conversion rejects invalid strings; timeout_ms=0 means no timeout",
    "net-close": "close accepts any socket capability handle and is idempotent; it returns null",
    "task-control": "launch/sleep/yield/scope/detach/cancel/done/in_fiber operate on task handles; timeout_ms=0 means no timeout; wait/cancel/detach return documented values",
    "task-result": "wait/try_wait/catch/timeout/select follow task result rules; try_* return result; wait timeout does not cancel the task; select timeout returns {index:-1, timeout:true}",
    "task-limit": "rate_limit/acquire/bounded_parallel_map validate numeric/int options and return documented limiter/result values; errors throw",
    "thread-spawn": "thread/worker handles and messages are typed userdata; options are dicts; spawn/pool functions return handles; debug_counts returns a stats dict",
    "thread-sync": "Channel/Shared/Locked/Message operations validate receiver and message types; select timeout_ms=0 means no timeout; try_broadcast returns {sent, full, closed}; broadcast returns null",
    "data-pure": "pure value/COW API; validates receiver/argument types and indices; no timeout/handle ownership; failures throw runtime errors; methods return updated or new values",
    "ipc-script": "script package APIs validate arguments and protocol names; frame limits and timeout_ms=0 semantics match stdlib; errors use ipc.* or documented runtime errors; Channel owns child process only when spawned",
    "ipc-channel": "send/receive/close/reconnect operate on Channel; close is idempotent and releases owned child process; connect closes its borrowed transport stream; receive timeout does not discard partial frame bytes",
    "ipc-shared-value": "shared value operations are lock-protected; get/lock/set preserve data-only values; close/release follow underlying lock and file ownership",
    "ipc-shared-state": "slot names must be strings; store/fetch_add/compare_exchange use atomic cross-process operations; close is idempotent; closed handles reject operations",
    "ipc-lock": "lock returns a guard with held/release; timeout_ms=0 waits indefinitely; release is idempotent",
    "type": "public exported script type; methods are documented under their owning module",
}


def read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except OSError:
        return ""


def function_list_inventory():
    text = read(STDLIB)
    start = text.find("当前提供的函数：")
    if start < 0:
        return set()
    entries = re.findall(
        r"^std\.([a-z0-9_]+)\.([A-Za-z0-9_.]+)\s*$", text[start:], re.M)
    return {
        f"std.{module}.{api}"
        for module, api in entries
        if module in CORE_MODULES and f"std.{module}.{api}" not in NON_FUNCTION_VALUES
    }


def ipc_inventory():
    text = read(IPC_SOURCE)
    funcs = re.findall(r"^\s*export\s+func\s+([A-Za-z0-9_]+)\s*\(", text, re.M)
    structs = re.findall(r"^\s*export\s+struct\s+([A-Za-z0-9_]+)", text, re.M)
    methods = {}
    for match in re.finditer(r"^\s*impl\s+([A-Za-z0-9_]+)\s*\{", text, re.M):
        owner = match.group(1)
        depth = 0
        end = match.end() - 1
        for index in range(end, len(text)):
            char = text[index]
            if char == "{":
                depth += 1
            elif char == "}":
                depth -= 1
                if depth == 0:
                    end = index
                    break
        block = text[match.end():end]
        methods.setdefault(owner, set()).update(
            re.findall(r"^\s*func\s+([A-Za-z0-9_]+)\s*\(", block, re.M))
    inventory = {f"std.ipc.{name}" for name in funcs}
    inventory.update(f"std.ipc.{name}" for name in structs)
    for owner, names in methods.items():
        if owner in structs:
            inventory.update(f"std.ipc.{owner}.{name}" for name in names)
    inventory.update(IPC_NATIVE_METHODS)
    return inventory


def build_inventory():
    native = function_list_inventory()
    script = ipc_inventory()
    return native, script


def static_signature_paths():
    text = "\n".join(read(path) for path in TYPECHECK_FILES)
    paths = set(re.findall(r'"(std\.[A-Za-z0-9_]+\.[A-Za-z0-9_.]+)"', text))
    registry = read(BUILTIN_REGISTRY)
    module_map = {
        m.group(1): m.group(2)
        for m in re.finditer(r'\{"(_[a-z0-9_]+)",\s*"([^"]+)"\}', registry)
    }
    for match in re.finditer(
            r'\{\s*(B_[a-z0-9_]+)\s*,\s*"([a-z0-9_]+)"\s*,\s*'
            r'"([A-Za-z0-9_]+)"\s*,\s*(&[A-Za-z0-9_]+|nullptr)', registry):
        _bid, module, name, signature = match.groups()
        if signature != "nullptr" and module in module_map:
            paths.add(module_map[module] + "." + name)
    return paths


def contract_class(api: str) -> str:
    parts = api.split(".")
    module = parts[1]
    name = ".".join(parts[2:])
    if module == "io":
        if name.startswith("read") or name == "eof":
            return "io-read"
        if name.startswith("write"):
            return "io-write"
        return "io-stream"
    if module == "fs":
        if name.startswith("read"):
            return "fs-read"
        if name.startswith(("write", "append")):
            return "fs-write"
        return "fs-op"
    if module == "process":
        if name.startswith("worker"):
            return "process-worker"
        if name in ("wait", "kill", "close", "pid", "rss", "children",
                    "tree_rss", "result"):
            return "process-query"
        if name.startswith(("spawn", "run", "command")):
            return "process-spawn"
        return "process-query"
    if module == "net":
        if name == "close":
            return "net-close"
        if name.startswith("udp"):
            return "net-udp"
        if name.startswith("tcp"):
            return "net-tcp"
        return "net-address"
    if module == "task":
        if name.startswith(("try_", "wait", "catch", "timeout", "retry",
                            "select")):
            return "task-result"
        if name in ("rate_limit", "acquire", "bounded_parallel_map"):
            return "task-limit"
        return "task-control"
    if module == "thread":
        if name.startswith(("pool", "spawn", "debug_counts")):
            return "thread-spawn"
        return "thread-sync"
    if module == "ipc":
        if name.startswith("Channel"):
            return "ipc-channel"
        if name.startswith("SharedValue"):
            return "ipc-shared-value"
        if name.startswith("SharedState"):
            return "ipc-shared-state"
        if name.startswith("Lock"):
            return "ipc-lock"
        if name in ("Channel", "SharedValue"):
            return "type"
        return "ipc-script"
    if module in ("list", "dict", "string", "bytes"):
        return "data-pure"
    return "data-pure"


def expected_status(api: str, native: set[str], script: set[str],
                    static_paths: set[str]):
    if api in script:
        return "inferred", "script package inference / runtime validated"
    if api in static_paths:
        return "static", "typecheck_builtin_types / builtin spec"
    reason = ANY_EXCEPTIONS.get(api)
    if not reason:
        raise KeyError(f"missing static signature exception for {api}")
    return "any", reason


def expected_rows():
    native, script = build_inventory()
    static_paths = static_signature_paths()
    rows = []
    for api in sorted(native | script):
        status, note = expected_status(api, native, script, static_paths)
        rows.append({
            "api": api,
            "contract": contract_class(api),
            "status": status,
            "note": note,
            "kind": "native" if api in native else "script",
        })
    return rows


def render_doc(rows):
    lines = []
    lines.append("# 核心标准库 API 契约")
    lines.append("")
    lines.append("本文件是 P3 引入的公开 API 契约登记表，覆盖以下核心模块：")
    lines.append("")
    lines.append("```text")
    lines.append("std.io / std.fs / std.process / std.ipc / std.net")
    lines.append("std.task / std.thread / std.list / std.dict / std.string / std.bytes")
    lines.append("```")
    lines.append("")
    lines.append("## 全局契约")
    lines.append("")
    lines.append("- `timeout_ms`：必须是整数且 `>= 0`；`0` 表示不设置超时/无限等待，"
                 "正数表示本次调用的总超时；负数或非整数在参数校验阶段报错，"
                 "保持各模块既有错误 kind 与文本。")
    lines.append("- `options`：必须是 dict；模块实现自己的允许 key 校验；"
                 "`std.fs` / `std.ipc` 等使用 `*.invalid_option` 拒绝未知 key，"
                 "`std.io` 为兼容旧调用保留未知 key 忽略行为（在下方契约中记录）。")
    lines.append("- 同步 API 失败抛错；`try_*` 返回 `result`；`*_async` 返回与同步版本"
                 "相同值类型或 task 形式，按模块文档使用 `await` / `launch` / `wait`。")
    lines.append("- 资源所有权：`open` / `spawn` 返回的资源由调用方 `close`；"
                 "借用句柄不取得进程生命周期；`close` 幂等性按各契约类说明。")
    lines.append("- 错误 kind 和消息文本是兼容性契约：只允许新增更具体的 kind，"
                 "不得静默改变既有错误路径的恢复语义。")
    lines.append("")
    lines.append("## 契约类")
    lines.append("")
    lines.append("| 契约类 | 规则 |")
    lines.append("| --- | --- |")
    for name in sorted(CONTRACT_CLASSES):
        lines.append(f"| `{name}` | {CONTRACT_CLASSES[name]} |")
    lines.append("")
    lines.append("## API 登记表")
    lines.append("")
    lines.append("| API | 契约 | 静态签名 | 说明 |")
    lines.append("| --- | --- | --- | --- |")
    for row in rows:
        if row["status"] == "any":
            status = f"any: {row['note']}"
        elif row["status"] == "static":
            status = "static"
        else:
            status = "inferred"
        lines.append(
            f"| `{row['api']}` | `{row['contract']}` | {status} | {row['note']} |")
    lines.append("")
    lines.append("## 回归测试")
    lines.append("")
    lines.append("契约回归位于 `tests/cases/api_contracts.py`，覆盖：")
    lines.append("")
    lines.append("- `timeout_ms` 负数/类型错误与 `0` 语义；")
    lines.append("- options 类型错误、未知 key 拒绝与兼容忽略路径；")
    lines.append("- `close` 幂等性、标准流不可关闭、`ipc.connect` 借用流关闭语义；")
    lines.append("- `try_*` / `*_async` / `result` 返回约定和 handle 所有权路径。")
    lines.append("")
    lines.append("运行：")
    lines.append("")
    lines.append("```text")
    lines.append("python3 tools/check_api_contracts.py")
    lines.append("```")
    lines.append("")
    return "\n".join(lines)


def parse_doc(text):
    classes = {}
    rows = {}
    in_classes = False
    in_rows = False
    for line in text.splitlines():
        if line.startswith("## 契约类"):
            in_classes = True
            in_rows = False
            continue
        if line.startswith("## API 登记表"):
            in_classes = False
            in_rows = True
            continue
        if line.startswith("## "):
            in_classes = False
            in_rows = False
            continue
        if not line.lstrip().startswith("|"):
            continue
        cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
        if len(cells) < 2 or cells[0] in ("契约类", "---"):
            continue
        if in_classes:
            match = re.fullmatch(r"`([a-z0-9-]+)`", cells[0])
            if match:
                classes[match.group(1)] = cells[1]
        elif in_rows:
            if len(cells) < 4 or cells[0] == "API" or cells[0] == "---":
                continue
            match = re.fullmatch(r"`(std\.[A-Za-z0-9_.]+)`", cells[0])
            if not match:
                continue
            api = match.group(1)
            if api in rows:
                raise ValueError(f"duplicate API contract row {api}")
            rows[api] = {
                "contract": cells[1].strip("`"),
                "status": cells[2],
                "note": cells[3],
            }
    return classes, rows


def validate(rows_expected, classes, rows, errors):
    expected = {row["api"]: row for row in rows_expected}
    for api in sorted(set(expected) - set(rows)):
        errors.append(f"contract registry missing API {api}")
    for api in sorted(set(rows) - set(expected)):
        errors.append(f"contract registry has unknown API {api}")
    for api in sorted(set(rows) & set(expected)):
        row = rows[api]
        want = expected[api]
        if row["contract"] != want["contract"]:
            errors.append(
                f"{api}: contract class is {row['contract']}, expected "
                f"{want['contract']}")
        if row["contract"] not in classes:
            errors.append(f"{api}: contract class {row['contract']} is undefined")
        status = row["status"]
        if want["kind"] == "native":
            if want["status"] == "static":
                if not status.startswith("static"):
                    errors.append(f"{api}: expected static signature status")
            else:
                if not status.startswith("any:"):
                    errors.append(
                        f"{api}: missing static signature needs explicit any: "
                        "exception")
                elif not status.split(":", 1)[1].strip():
                    errors.append(f"{api}: any exception has no reason")
        else:
            if not (status.startswith("inferred") or status.startswith("any:")):
                errors.append(
                    f"{api}: script API status must be inferred or any: reason")
    for name in sorted(classes):
        if name not in CONTRACT_CLASSES:
            errors.append(f"contract class {name} is not recognized")
    for name in sorted(CONTRACT_CLASSES):
        if name not in classes:
            errors.append(f"contract class {name} missing from docs")

    total = len(expected)
    registered = len(set(rows) & set(expected))
    coverage = registered / total if total else 0.0
    if coverage < 0.9:
        errors.append(
            f"core contract coverage {coverage:.1%} is below 90%")
    native_expected = [row for row in rows_expected if row["kind"] == "native"]
    native_static = sum(
        1 for row in native_expected
        if row["api"] in rows and rows[row["api"]]["status"].startswith("static"))
    native_coverage = native_static / len(native_expected) if native_expected else 1.0
    if native_coverage < 0.9:
        errors.append(
            f"native static signature coverage {native_coverage:.1%} is below 90%")
    return coverage, native_coverage


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write", action="store_true",
                        help="regenerate docs/std-api-contracts.md")
    args = parser.parse_args()
    rows_expected = expected_rows()
    if args.write:
        CONTRACTS.write_text(render_doc(rows_expected), encoding="utf-8")
        print(f"wrote {CONTRACTS.relative_to(ROOT)} with {len(rows_expected)} APIs")
        return 0
    errors = []
    text = read(CONTRACTS)
    if not text:
        errors.append(f"cannot read {CONTRACTS}")
    classes, rows = parse_doc(text)
    coverage, native_coverage = validate(rows_expected, classes, rows, errors)
    if not TEST_MODULE.exists():
        errors.append("missing tests/cases/api_contracts.py")
    else:
        runner = read(TEST_RUNNER)
        if "api_contracts" not in runner:
            errors.append("tests/cases/api_contracts.py is not registered in tests/test_ski.py")
    if errors:
        for message in errors:
            print(f"api contracts: {message}", file=sys.stderr)
        return 1
    print(f"api contracts: {len(rows_expected)} core APIs registered "
          f"({coverage:.1%}); native static signatures {native_coverage:.1%}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
