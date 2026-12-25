#!/usr/bin/env python3
"""Native-AOT cross-process IPC smoke/regression test.

Builds a native image and verifies that function/closure transfer uses the
SKNP entry descriptor (no Proto/STTH bytecode payload) across process spawn,
in-process threads, full CLI image runs and the CLI-free native runtime.
"""

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import zlib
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
  y: int = 3;
  tag: int = 7;
  func sum(self): int { return self.x + self.y + self.tag; }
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
    let p = Point { x: n };
    let bumped = p.bump(2);
    let kk = match (ctx.payload["kind"]) {
      case Kind.Num { n } => n;
      default => 0;
    };
    let xs = [1, 2];
    let total = p.sum() + helper() + base + kk + pat(xs) +
                ipc_helper.calc(n);
    return {"v": total, "bumped": bumped, "point": p};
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
let pf = std.process.spawn_function(w, msg);
let rpf = std.process.result(pf, 10000);
std.console.write_line(str(rpf["ok"]) + ":" + str(rpf["value"]["v"]) + ":" +
                       str(rpf["value"]["bumped"]));
let t = std.thread.spawn_entry(blob, msg);
let tr = t.join();
std.console.write_line(str(tr["ok"]) + ":" + str(tr["value"]["v"]) + ":" +
                       str(tr["value"]["bumped"]));
let worker = std.process.spawn_worker(blob);
let rw1 = std.process.worker_call(worker, blob, msg, 10000);
std.console.write_line(str(rw1["ok"]) + ":" + str(rw1["value"]["v"]) + ":" +
                       str(rw1["value"]["bumped"]));
let rw2 = std.process.worker_call(worker, blob, msg, 10000);
std.console.write_line(str(rw2["ok"]) + ":" + str(rw2["value"]["v"]) + ":" +
                       str(rw2["value"]["bumped"]));
let sub1 = std.process.worker_submit(worker, blob, msg);
let sub2 = std.process.worker_submit(worker, blob, msg);
let sr2 = std.process.worker_result(worker, sub2, 10000);
let sr1 = std.process.worker_result(worker, sub1, 10000);
std.console.write_line("SUBMIT=" + str(sr1["ok"]) + ":" +
                       str(sr1["value"]["v"]) + ":" +
                       str(sr2["ok"]) + ":" + str(sr2["value"]["v"]));
func spin_worker(ctx) {
  let i = 0;
  while (true) { i += 1; }
  return i;
}
let spin_blob = std.entry.encode(spin_worker);
let cancel_id = std.process.worker_submit(worker, spin_blob, msg);
let cancel_sent = std.process.worker_cancel(worker, cancel_id);
let cancel_res = std.process.worker_result(worker, cancel_id, 10000);
std.console.write_line("CANCEL=" + str(cancel_sent) + ":" +
                       str(cancel_res["ok"]) + ":" +
                       std.error.kind(cancel_res["error"]));
std.console.write_line(str(std.process.worker_ping(worker, 10000)));
std.console.write_line("DRAIN=" +
                       str(std.process.worker_drain(worker, 10000)));
std.console.write_line(str(std.process.worker_shutdown(worker, 10000)));
func cap_reader(ctx) {
  let h = ctx.handles["input"];
  let data = std.io.read_all(h);
  let kind = h.kind;
  std.io.close(h);
  let out = ctx.handles["output"];
  std.io.write_all(out, std.bytes.from_string("worker:" +
                   std.bytes.to_string(data)));
  std.io.close(out);
  return {"text": std.bytes.to_string(data), "kind": kind};
}
let cap_blob = std.entry.encode(cap_reader);
std.fs.write_text("cap_in.txt", "hello-cap");
let cap_in = std.fs.open("cap_in.txt", std.fs.OpenMode.Read);
let cap_out = std.fs.open("cap_out.txt", std.fs.OpenMode.Write);
let cap_msg = std.thread.Message.from({"v": 1},
                                      {"input": cap_in, "output": cap_out});
let cap_r = std.process.run_entry(cap_blob, cap_msg);
std.io.close(cap_in);
std.io.close(cap_out);
std.console.write_line("CAP=" + str(cap_r["ok"]) + ":" +
                       str(cap_r["value"]["text"]) + ":" +
                       str(cap_r["value"]["kind"]) + ":" +
                       std.fs.read_text("cap_out.txt"));
let cap_worker = std.process.spawn_worker(cap_blob);
std.fs.write_text("cap_in2.txt", "worker-cap");
let cap_in2 = std.fs.open("cap_in2.txt", std.fs.OpenMode.Read);
let cap_out2 = std.fs.open("cap_out2.txt", std.fs.OpenMode.Write);
let cap_msg2 = std.thread.Message.from({"v": 2},
                                       {"input": cap_in2, "output": cap_out2});
let cap_r2 = std.process.worker_call(cap_worker, cap_blob, cap_msg2, 10000);
std.io.close(cap_in2);
std.io.close(cap_out2);
std.console.write_line("CAPW=" + str(cap_r2["ok"]) + ":" +
                       str(cap_r2["value"]["text"]) + ":" +
                       std.fs.read_text("cap_out2.txt"));
std.console.write_line(str(std.process.worker_shutdown(cap_worker, 10000)));
let cap_bad = std.thread.Locked(0);
let cap_bad_msg = std.thread.Message.from({}, {"m": cap_bad});
func cap_bad_call() {
  return std.process.run_entry(cap_blob, cap_bad_msg);
}
func cap_bad_probe() {
  return cap_bad_call() on error(e) {
    return std.string.contains(str(e), "capability");
  };
}
let cap_bad_tag = cap_bad_probe();
std.console.write_line("CAPBAD=" + str(cap_bad_tag));
func default_entry_one() {
  func same(v: int = 1): int { return v * 10; }
  func entry(ctx) { return same(); }
  return entry;
}
func default_entry_two() {
  func same(v: int = 2): int { return v * 10; }
  func entry(ctx) { return same(); }
  return entry;
}
let default_blob_one = std.entry.encode(default_entry_one());
let default_blob_two = std.entry.encode(default_entry_two());
let default_result_one = std.process.run_entry(
  default_blob_one, std.thread.Message.from({}));
let default_result_two = std.process.run_entry(
  default_blob_two, std.thread.Message.from({}));
std.console.write_line("DEFAULTS=" + str(default_result_one["ok"]) + ":" +
                       str(default_result_one["value"]) + ":" +
                       str(default_result_two["ok"]) + ":" +
                       str(default_result_two["value"]));
func noisy(ctx) {
  std.console.write_line("worker-stdout-noise");
  return {"v": 9};
}
let noisy_blob = std.entry.encode(noisy);
let rn = std.process.run_entry(noisy_blob, msg);
std.console.write_line("NOISY=" + str(rn["ok"]) + ":" + str(rn["value"]["v"]));
func broken(ctx) { return missing_native_entry(); }
let bad_blob = std.entry.encode(broken);
let rb = std.process.run_entry(bad_blob, msg);
let pb = std.process.spawn_entry(bad_blob, msg);
let rpb = std.process.result(pb, 10000);
std.console.write_line(str(rb["ok"]) + ":" + str(rpb["ok"]));
"""

EXPECTED = (("true:198:7\n" * 7) +
            "SUBMIT=true:198:true:198\n" +
            "CANCEL=true:false:canceled\n" +
            "true\nDRAIN=true\ntrue\n" +
            "CAP=true:hello-cap:file:worker:hello-cap\n" +
            "CAPW=true:worker-cap:worker:worker-cap\n" +
            "true\nCAPBAD=1\n" +
            "DEFAULTS=true:10:true:20\n" +
            "NOISY=true:9\n" + "false:false\n")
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


def _u32(data, pos):
    return struct.unpack_from("<I", data, pos)[0], pos + 4


def _frame(frame_type, request_id, meta, body=b""):
    header = (
        b"SKNP"
        + struct.pack("<HHBBHI", 1, 0, frame_type, 0, 32, request_id)
        + struct.pack("<IIQ", len(meta), zlib.crc32(meta) & 0xFFFFFFFF,
                      len(body))
    )
    return header + meta + body


def _read_exact(stream, count):
    chunks = []
    total = 0
    while total < count:
        chunk = stream.read(count - total)
        if not chunk:
            raise EOFError("short protocol read")
        chunks.append(chunk)
        total += len(chunk)
    return b"".join(chunks)


def _read_frame(stream):
    header = _read_exact(stream, 32)
    if header[:4] != b"SKNP":
        raise ValueError("bad frame magic")
    meta_len = struct.unpack_from("<I", header, 16)[0]
    body_len = struct.unpack_from("<Q", header, 24)[0]
    meta = _read_exact(stream, meta_len)
    body = _read_exact(stream, body_len)
    frame_type = header[8]
    request_id = struct.unpack_from("<I", header, 12)[0]
    return frame_type, request_id, meta, body


def _read_frame_timeout(stream, timeout, label):
    result = {}

    def reader():
        try:
            result["frame"] = _read_frame(stream)
        except BaseException as exc:
            result["error"] = exc

    thread = threading.Thread(target=reader, daemon=True)
    thread.start()
    thread.join(timeout)
    if thread.is_alive():
        raise TimeoutError(f"{label}: timed out waiting for worker frame")
    if "error" in result:
        raise result["error"]
    return result["frame"]


def _read_u32(data, pos):
    return struct.unpack_from("<I", data, pos)[0], pos + 4


def _parse_provider_ref(data, pos):
    provider_id = data[pos:pos + 32]
    pos += 32
    kind = data[pos]
    pos += 1
    length, pos = _read_u32(data, pos)
    path = data[pos:pos + length]
    pos += length
    has_hash = data[pos] != 0
    pos += 1
    digest = data[pos:pos + 32] if has_hash else b""
    if has_hash:
        pos += 32
    runtime_abi, pos = _read_u32(data, pos)
    helper_version, pos = _read_u32(data, pos)
    length, pos = _read_u32(data, pos)
    platform = data[pos:pos + length]
    pos += length
    return (provider_id, kind, path, has_hash, digest, runtime_abi,
            helper_version, platform), pos


def _encode_provider_ref(provider):
    (provider_id, kind, path, has_hash, digest, runtime_abi,
     helper_version, platform) = provider
    out = bytearray(provider_id)
    out.append(kind)
    out += struct.pack("<I", len(path))
    out += path
    out.append(1 if has_hash else 0)
    if has_hash:
        out += digest
    out += struct.pack("<II", runtime_abi, helper_version)
    out += struct.pack("<I", len(platform))
    out += platform
    return bytes(out)


def _skip_wire(data, pos):
    tag = data[pos]
    pos += 1
    if tag in (0, 1, 2):
        return pos
    if tag in (3, 4):
        return pos + 8
    if tag == 5:
        return pos + 4
    if tag == 6:
        return pos + 1
    if tag in (7, 8):
        return pos + 16
    if tag in (9, 11, 12):
        count, pos = _read_u32(data, pos)
        for _ in range(count):
            pos = _skip_wire(data, pos)
        return pos
    if tag == 10:
        count, pos = _read_u32(data, pos)
        for _ in range(count):
            pos = _skip_wire(data, pos)
            pos = _skip_wire(data, pos)
        return pos
    if tag in (13, 14):
        pos += 8
        count, pos = _read_u32(data, pos)
        for _ in range(count):
            length, pos = _read_u32(data, pos)
            pos += length
            pos = _skip_wire(data, pos)
        return pos
    if tag == 15:
        pos += 20
        count, pos = _read_u32(data, pos)
        for _ in range(count):
            length, pos = _read_u32(data, pos)
            pos += length
        count, pos = _read_u32(data, pos)
        for _ in range(count):
            pos = _skip_wire(data, pos)
        return pos
    if tag == 16:
        return pos + 4
    if tag == 17:
        count, pos = _read_u32(data, pos)
        for _ in range(count):
            length, pos = _read_u32(data, pos)
            pos += length
            pos = _skip_wire(data, pos)
        return pos
    if tag == 20:
        return pos + 4
    if tag == 21:
        pos += 4
        return _skip_wire(data, pos)
    raise ValueError(f"unsupported wire tag {tag}")


def _read_string(data, pos):
    length, pos = _read_u32(data, pos)
    return data[pos:pos + length], pos + length


def _skip_type_node(data, pos):
    present = data[pos]
    pos += 1
    if not present:
        return pos
    pos += 4  # kind
    _, pos = _read_string(data, pos)  # name
    _, pos = _read_string(data, pos)  # source
    pos += 1  # nullable
    pos += 4  # optional_params
    pos += 1  # variadic
    count, pos = _read_u32(data, pos)
    for _ in range(count):
        pos = _skip_type_node(data, pos)
    return _skip_type_node(data, pos)


def _skip_type_value(data, pos):
    present = data[pos]
    pos += 1
    if not present:
        return pos
    pos += 1  # constraint kind
    _, pos = _read_string(data, pos)  # name
    _, pos = _read_string(data, pos)  # source
    pos += 1  # nullable
    pos += 4  # arity
    _, pos = _read_string(data, pos)  # display
    return _skip_type_node(data, pos)


def _skip_function_ref(data, pos):
    pos += 4 + 16  # CodeRef
    count, pos = _read_u32(data, pos)
    for _ in range(count):
        _, pos = _read_string(data, pos)
    count, pos = _read_u32(data, pos)
    for _ in range(count):
        pos = _skip_wire(data, pos)
    return pos


def _parse_type_fields(data, pos):
    fields = []
    count, pos = _read_u32(data, pos)
    for _ in range(count):
        name, pos = _read_string(data, pos)
        pos = _skip_type_value(data, pos)
        flags = data[pos]
        pos += 1
        if flags & 8:
            pos = _skip_function_ref(data, pos)
        fields.append({"name": name, "flags": flags})
    return fields, pos


def _parse_type_desc(data, pos):
    start = pos
    kind = data[pos]
    pos += 1
    if kind == 0:
        provider_index, pos = _read_u32(data, pos)
        ref_code_id = data[pos:pos + 16]
        pos += 16
        type_id = data[pos:pos + 16]
        pos += 16
        return pos, {
            "kind": kind, "provider_index": provider_index,
            "ref_code_id": ref_code_id, "type_id": type_id,
            "start": start, "end": pos,
        }
    if kind not in (1, 2):
        raise ValueError(f"unsupported type descriptor kind {kind}")
    source, pos = _read_string(data, pos)
    package, pos = _read_string(data, pos)
    module, pos = _read_string(data, pos)
    name, pos = _read_string(data, pos)
    is_enum = data[pos]
    exported = data[pos + 1]
    pos += 2
    generics = []
    for _ in range(3):
        count, pos = _read_u32(data, pos)
        values = []
        for _ in range(count):
            value, pos = _read_string(data, pos)
            values.append(value)
        generics.append(values)
    fields, pos = _parse_type_fields(data, pos)
    variant_count, pos = _read_u32(data, pos)
    variants = []
    for _ in range(variant_count):
        variant_name, pos = _read_string(data, pos)
        variant_fields, pos = _parse_type_fields(data, pos)
        variants.append({"name": variant_name, "fields": variant_fields})
    method_count, pos = _read_u32(data, pos)
    methods = []
    for _ in range(method_count):
        method_name, pos = _read_string(data, pos)
        pos = _skip_function_ref(data, pos)
        methods.append(method_name)
    return pos, {
        "kind": kind, "source": source, "package": package,
        "module": module, "name": name, "is_enum": bool(is_enum),
        "exported": bool(exported), "generics": generics,
        "fields": fields, "variants": variants, "methods": methods,
        "start": start, "end": pos,
    }


def _parse_entry_descriptor(blob):
    if blob[:4] != b"SKNP" or blob[8] != 12:
        raise ValueError("entry blob is not a SKNP EntryDescriptor")
    meta_len = struct.unpack_from("<I", blob, 16)[0]
    meta = blob[32:32 + meta_len]
    pos = 0
    provider_count, pos = _read_u32(meta, pos)
    providers = []
    for _ in range(provider_count):
        provider, pos = _parse_provider_ref(meta, pos)
        providers.append(provider)
    provider_index, pos = _read_u32(meta, pos)
    code_id = meta[pos:pos + 16]
    pos += 16
    upvalue_count, pos = _read_u32(meta, pos)
    upvalue_names = []
    for _ in range(upvalue_count):
        length, pos = _read_u32(meta, pos)
        upvalue_names.append(meta[pos:pos + length])
        pos += length
    capture_count, pos = _read_u32(meta, pos)
    captures = []
    for _ in range(capture_count):
        start = pos
        pos = _skip_wire(meta, pos)
        captures.append(meta[start:pos])
    type_count, pos = _read_u32(meta, pos)
    types = []
    for _ in range(type_count):
        pos, type_desc = _parse_type_desc(meta, pos)
        types.append(type_desc)
    return providers, provider_index, code_id, upvalue_names, captures, types


def _provider_type_desc(provider_index, type_id, ref_code_id=None):
    if ref_code_id is None:
        ref_code_id = type_id
    return (bytes([0]) + struct.pack("<I", provider_index) +
            ref_code_id + type_id)


def _retarget_provider_types(blobs, provider_index):
    result = []
    for blob in blobs:
        if blob and blob[0] == 0:
            result.append(bytes([0]) + struct.pack("<I", provider_index) +
                          blob[5:])
        else:
            result.append(blob)
    return result

def _hello_meta(providers):
    out = bytearray()
    out += struct.pack("<HHI", 1, 0, 1 | 2 | 4 | 8 | 16 | 32)
    limits = [16 * 1024 * 1024, 64 * 1024 * 1024, 64, 1000000, 1024,
              65536, 65536, 65536, 65536, 65536]
    for value in limits:
        out += struct.pack("<I", value)
    out += struct.pack("<I", len(providers))
    for provider in providers:
        out += _encode_provider_ref(provider)
    return bytes(out)


def _invoke_meta(provider_index, code_id, upvalue_names, captures,
                 null_message=True, handles=(), type_blobs=()):
    out = bytearray()
    out += struct.pack("<I", provider_index)
    out += code_id
    out += struct.pack("<I", len(upvalue_names))
    for name in upvalue_names:
        out += struct.pack("<I", len(name))
        out += name
    out += struct.pack("<I", len(captures))
    for capture in captures:
        out += capture
    # args: one null payload placeholder for the Message
    out += struct.pack("<I", 1 if null_message else 0)
    if null_message:
        out += b"\x00"
    out += struct.pack("<I", len(type_blobs))
    for blob in type_blobs:
        out += blob
    out += struct.pack("<II", 0, 0)  # globals, modules
    out += struct.pack("<I", len(handles))
    for kind, _name in handles:
        out += struct.pack("<I", kind)
    if handles:
        out += struct.pack("<I", len(handles))
        for _kind, name in handles:
            encoded = name.encode("utf-8")
            out += struct.pack("<I", len(encoded))
            out += encoded
    return bytes(out)


def _expect_worker_rejects(binary, cwd, providers, env_extra, label):
    proc = subprocess.Popen(
        [str(binary), "--ipc-native-worker"], cwd=cwd,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, env=env_extra)
    try:
        proc.stdin.write(_frame(1, 0, _hello_meta(providers)))
        proc.stdin.flush()
        frame_type, request_id, _, _ = _read_frame(proc.stdout)
        if frame_type != 5 or request_id != 0:
            return f"{label}: expected ERROR frame, got {frame_type}/{request_id}"
        rc = proc.wait(timeout=TIMEOUT)
        if rc == 0:
            return f"{label}: worker accepted invalid provider"
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    return None


def _run_direct_worker_test(binary, image):
    temp = image.parent
    simple = temp / "simple_worker.ski"
    simple.write_text(
        "import std;\n"
        "struct SP {\n"
        "  x: int;\n"
        "  y: int = 2;\n"
        "  func sum(self): int { return self.x + self.y; }\n"
        "}\n"
        "func ping(ctx) { let p = SP { x: 40 }; return p.sum(); }\n"
        "func spin(ctx) { let i = 0; while (true) { i += 1; } return i; }\n"
        "let blob = std.entry.encode(ping);\n"
        'std.fs.write_bytes("simple.bin", blob);\n'
        "let spin_blob = std.entry.encode(spin);\n"
        'std.fs.write_bytes("spin.bin", spin_blob);\n',
        encoding="utf-8")
    built = run([binary, "image", "build", "--level=native",
                 "simple_worker.ski", "-o", "simple_app"], temp)
    if built.returncode != 0:
        return f"simple worker image build failed: {built.stderr[-1000:]!r}"
    simple_image = sorted(temp.glob("simple_app*.skim"))[0]
    produced = run([binary, "image", "run", simple_image], temp)
    if (produced.returncode != 0 or not (temp / "simple.bin").exists() or
            not (temp / "spin.bin").exists()):
        return f"simple worker image run failed: {produced.stderr[-1000:]!r}"
    providers, provider_index, code_id, upvalue_names, captures, \
        type_descs = _parse_entry_descriptor(
            (temp / "simple.bin").read_bytes())
    if captures or upvalue_names:
        return "simple worker entry unexpectedly captured values"
    if not type_descs or any(desc["kind"] != 0 for desc in type_descs):
        return "simple worker entry types are not provider type refs"
    # Re-slice the exact serialized type descriptors from the entry frame.
    blob_bytes = (temp / "simple.bin").read_bytes()
    meta_len = struct.unpack_from("<I", blob_bytes, 16)[0]
    meta = blob_bytes[32:32 + meta_len]
    type_blobs = [meta[desc["start"]:desc["end"]] for desc in type_descs]
    hello = _frame(1, 0, _hello_meta(providers))
    invoke1 = _frame(3, 7, _invoke_meta(provider_index, code_id,
                                        upvalue_names, captures,
                                        type_blobs=type_blobs))
    invoke2 = _frame(3, 9, _invoke_meta(provider_index, code_id,
                                        upvalue_names, captures,
                                        type_blobs=type_blobs))
    ping = _frame(10, 8, b"")
    shutdown = _frame(8, 10, b"")

    proc = subprocess.Popen(
        [str(binary), "--ipc-native-worker"], cwd=temp,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE)
    try:
        proc.stdin.write(hello)
        proc.stdin.flush()
        frame_type, request_id, ack_meta, _ = _read_frame(proc.stdout)
        if frame_type != 2 or request_id != 0:
            return f"worker HELLO_ACK mismatch: {frame_type}/{request_id}"
        ack_caps = struct.unpack_from("<I", ack_meta, 4)[0]
        if (ack_caps & 2) != 0:
            return ("direct worker without a side channel advertised "
                    "handle-pass capability")
        proc.stdin.write(invoke1)
        proc.stdin.flush()
        frame_type, request_id, _, _ = _read_frame(proc.stdout)
        if frame_type != 4 or request_id != 7:
            return f"worker first INVOKE mismatch: {frame_type}/{request_id}"
        proc.stdin.write(ping)
        proc.stdin.flush()
        frame_type, request_id, _, _ = _read_frame(proc.stdout)
        if frame_type != 11 or request_id != 8:
            return f"worker PING mismatch: {frame_type}/{request_id}"
        proc.stdin.write(invoke2)
        proc.stdin.flush()
        frame_type, request_id, _, _ = _read_frame(proc.stdout)
        if frame_type != 4 or request_id != 9:
            return f"worker second INVOKE mismatch: {frame_type}/{request_id}"
        handle_invoke = _frame(
            3, 12,
            _invoke_meta(provider_index, code_id, upvalue_names, captures,
                         handles=((2, "input"),)))
        proc.stdin.write(handle_invoke)
        proc.stdin.flush()
        frame_type, request_id, meta, _ = _read_frame(proc.stdout)
        error_code = (struct.unpack_from("<I", meta, 0)[0]
                      if len(meta) >= 4 else None)
        if frame_type != 5 or request_id != 12 or error_code != 9:
            return (f"unnegotiated handle INVOKE mismatch: "
                    f"{frame_type}/{request_id}/code={error_code}")
        missing_id = bytes([0xA5]) * 16
        missing_type = _provider_type_desc(0, missing_id)
        missing_invoke = _frame(
            3, 14, _invoke_meta(provider_index, code_id, upvalue_names,
                                captures, type_blobs=(missing_type,)))
        proc.stdin.write(missing_invoke)
        proc.stdin.flush()
        frame_type, request_id, meta, _ = _read_frame(proc.stdout)
        error_code = (struct.unpack_from("<I", meta, 0)[0]
                      if len(meta) >= 4 else None)
        if (frame_type != 5 or request_id != 14 or error_code != 4 or
                b"manifest" not in meta):
            return (f"missing provider type mismatch: "
                    f"{frame_type}/{request_id}/code={error_code}/meta={meta!r}")
        conflict_id = bytes([0x5A]) * 16
        conflict_type = _provider_type_desc(
            0, conflict_id, bytes([0x5B]) * 16)
        conflict_invoke = _frame(
            3, 15, _invoke_meta(provider_index, code_id, upvalue_names,
                                captures, type_blobs=(conflict_type,)))
        proc.stdin.write(conflict_invoke)
        proc.stdin.flush()
        frame_type, request_id, meta, _ = _read_frame(proc.stdout)
        error_code = (struct.unpack_from("<I", meta, 0)[0]
                      if len(meta) >= 4 else None)
        if (frame_type != 5 or request_id != 15 or error_code != 4 or
                b"conflict" not in meta):
            return (f"conflicting provider type mismatch: "
                    f"{frame_type}/{request_id}/code={error_code}/meta={meta!r}")
        proc.stdin.write(shutdown)
        proc.stdin.flush()
        frame_type, request_id, _, _ = _read_frame(proc.stdout)
        if frame_type != 9 or request_id != 10:
            return f"worker SHUTDOWN mismatch: {frame_type}/{request_id}"
        proc.stdin.close()
        rc = proc.wait(timeout=TIMEOUT)
        if rc != 0:
            return f"worker exited with {rc}: {proc.stderr.read()!r}"
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    failures = []
    # Multiplexed requests and real cooperative CANCEL: an infinite native
    # loop must not block PING, and CANCEL must unwind it while keeping the
    # worker reusable for later requests.
    spin_providers, spin_index, spin_code_id, spin_upvalues, spin_captures, \
        spin_types = _parse_entry_descriptor(
            (temp / "spin.bin").read_bytes())
    proc_cancel = subprocess.Popen(
        [str(binary), "--ipc-native-worker"], cwd=temp,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE)
    try:
        proc_cancel.stdin.write(_frame(1, 0, _hello_meta(spin_providers)))
        proc_cancel.stdin.flush()
        frame_type, request_id, meta, _ = _read_frame_timeout(
            proc_cancel.stdout, 10, "cancel-worker HELLO_ACK")
        if frame_type != 2 or request_id != 0:
            failures.append(
                f"cancel-worker HELLO_ACK mismatch: {frame_type}/{request_id}")
        else:
            ack_caps = struct.unpack_from("<I", meta, 4)[0]
            if (ack_caps & 16) == 0:
                failures.append("cancel-worker did not negotiate CANCEL")
            spin_invoke = _frame(
                3, 21, _invoke_meta(spin_index, spin_code_id,
                                    spin_upvalues, spin_captures))
            ping = _frame(10, 22, b"")
            proc_cancel.stdin.write(spin_invoke + ping)
            proc_cancel.stdin.flush()
            frame_type, request_id, _, _ = _read_frame_timeout(
                proc_cancel.stdout, 10, "concurrent PING")
            if frame_type != 11 or request_id != 22:
                failures.append(
                    f"concurrent PING mismatch: {frame_type}/{request_id}")
            proc_cancel.stdin.write(_frame(6, 21, b""))
            proc_cancel.stdin.flush()
            frame_type, request_id, meta, _ = _read_frame_timeout(
                proc_cancel.stdout, 10, "CANCEL response")
            cancel_code = (struct.unpack_from("<I", meta, 0)[0]
                           if len(meta) >= 4 else None)
            if (frame_type != 5 or request_id != 21 or
                    cancel_code != 11):
                failures.append(
                    f"CANCEL response mismatch: {frame_type}/{request_id}/"
                    f"code={cancel_code}")
            proc_cancel.stdin.write(invoke1)
            proc_cancel.stdin.flush()
            frame_type, request_id, _, _ = _read_frame_timeout(
                proc_cancel.stdout, 10, "post-cancel INVOKE")
            if frame_type != 4 or request_id != 7:
                failures.append(
                    f"post-cancel INVOKE mismatch: {frame_type}/{request_id}")
            proc_cancel.stdin.write(_frame(8, 25, b""))
            proc_cancel.stdin.flush()
            frame_type, request_id, _, _ = _read_frame_timeout(
                proc_cancel.stdout, 10, "post-cancel SHUTDOWN")
            if frame_type != 9 or request_id != 25:
                failures.append(
                    f"post-cancel SHUTDOWN mismatch: "
                    f"{frame_type}/{request_id}")
            proc_cancel.stdin.close()
            rc = proc_cancel.wait(timeout=TIMEOUT)
            if rc != 0:
                failures.append(
                    f"cancel-worker exited with {rc}: "
                    f"{proc_cancel.stderr.read()!r}")
    finally:
        if proc_cancel.poll() is None:
            proc_cancel.kill()
            proc_cancel.wait()

    # Cumulative worker budgets are enforced before execution / result write
    # and surface as protocol ERROR(BudgetExceeded).
    budget_env = dict(os.environ)
    budget_env["SKI_IPC_WORKER_MAX_REQUESTS"] = "1"
    budget_proc = subprocess.Popen(
        [str(binary), "--ipc-native-worker"], cwd=temp,
        env=budget_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE)
    try:
        budget_proc.stdin.write(hello)
        budget_proc.stdin.flush()
        frame_type, request_id, _, _ = _read_frame_timeout(
            budget_proc.stdout, 10, "budget worker HELLO_ACK")
        if frame_type != 2 or request_id != 0:
            failures.append(
                f"budget-worker HELLO_ACK mismatch: {frame_type}/{request_id}")
        else:
            first_invoke = _frame(3, 31, _invoke_meta(
                provider_index, code_id, upvalue_names, captures))
            second_invoke = _frame(3, 32, _invoke_meta(
                provider_index, code_id, upvalue_names, captures))
            budget_proc.stdin.write(first_invoke)
            budget_proc.stdin.flush()
            frame_type, request_id, _, _ = _read_frame_timeout(
                budget_proc.stdout, 10, "budget worker first RESULT")
            if frame_type != 4 or request_id != 31:
                failures.append(
                    f"budget-worker first INVOKE mismatch: "
                    f"{frame_type}/{request_id}")
            budget_proc.stdin.write(second_invoke)
            budget_proc.stdin.flush()
            frame_type, request_id, meta, _ = _read_frame_timeout(
                budget_proc.stdout, 10, "budget worker over-budget ERROR")
            code = (struct.unpack_from("<I", meta, 0)[0]
                    if len(meta) >= 4 else None)
            if frame_type != 5 or request_id != 32 or code != 3:
                failures.append(
                    f"budget-worker request budget mismatch: "
                    f"{frame_type}/{request_id}/code={code}")
            budget_proc.stdin.write(_frame(8, 33, b""))
            budget_proc.stdin.flush()
            frame_type, request_id, _, _ = _read_frame_timeout(
                budget_proc.stdout, 10, "budget worker SHUTDOWN")
            if frame_type != 9 or request_id != 33:
                failures.append(
                    f"budget-worker SHUTDOWN mismatch: "
                    f"{frame_type}/{request_id}")
            budget_proc.stdin.close()
            rc = budget_proc.wait(timeout=TIMEOUT)
            if rc != 0:
                failures.append(
                    f"budget-worker exited with {rc}: "
                    f"{budget_proc.stderr.read()!r}")
    finally:
        if budget_proc.poll() is None:
            budget_proc.kill()
            budget_proc.wait()

    output_env = dict(os.environ)
    output_env["SKI_IPC_WORKER_MAX_OUTPUT_BYTES"] = "1"
    output_proc = subprocess.Popen(
        [str(binary), "--ipc-native-worker"], cwd=temp,
        env=output_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE)
    try:
        output_proc.stdin.write(hello)
        output_proc.stdin.flush()
        frame_type, request_id, _, _ = _read_frame_timeout(
            output_proc.stdout, 10, "output-budget HELLO_ACK")
        if frame_type != 2 or request_id != 0:
            failures.append(
                f"output-budget HELLO_ACK mismatch: {frame_type}/{request_id}")
        else:
            output_proc.stdin.write(_frame(
                3, 41, _invoke_meta(provider_index, code_id, upvalue_names,
                                    captures)))
            output_proc.stdin.flush()
            frame_type, request_id, meta, _ = _read_frame_timeout(
                output_proc.stdout, 10, "output-budget ERROR")
            code = (struct.unpack_from("<I", meta, 0)[0]
                    if len(meta) >= 4 else None)
            if frame_type != 5 or request_id != 41 or code != 3:
                failures.append(
                    f"output-budget ERROR mismatch: "
                    f"{frame_type}/{request_id}/code={code}")
            output_proc.stdin.write(_frame(8, 42, b""))
            output_proc.stdin.flush()
            frame_type, request_id, _, _ = _read_frame_timeout(
                output_proc.stdout, 10, "output-budget SHUTDOWN")
            if frame_type != 9 or request_id != 42:
                failures.append(
                    f"output-budget SHUTDOWN mismatch: "
                    f"{frame_type}/{request_id}")
            output_proc.stdin.close()
            rc = output_proc.wait(timeout=TIMEOUT)
            if rc != 0:
                failures.append(
                    f"output-budget exited with {rc}: "
                    f"{output_proc.stderr.read()!r}")
    finally:
        if output_proc.poll() is None:
            output_proc.kill()
            output_proc.wait()

    # Multi-provider bundle: duplicate the same provider artifact and route
    # the entry through provider index 1.
    multi_hello = _frame(1, 0, _hello_meta(providers + providers))
    multi_types = _retarget_provider_types(type_blobs, 1)
    multi_invoke = _frame(3, 77, _invoke_meta(1, code_id,
                                               upvalue_names, captures,
                                               type_blobs=multi_types))
    multi_shutdown = _frame(8, 78, b"")
    multi = subprocess.Popen(
        [str(binary), "--ipc-native-worker"], cwd=temp,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE)
    try:
        multi.stdin.write(multi_hello)
        multi.stdin.flush()
        frame_type, request_id, _, _ = _read_frame(multi.stdout)
        if frame_type != 2 or request_id != 0:
            failures.append(
                f"multi-provider HELLO_ACK mismatch: "
                f"{frame_type}/{request_id}")
        else:
            multi.stdin.write(multi_invoke)
            multi.stdin.flush()
            frame_type, request_id, _, _ = _read_frame(multi.stdout)
            if frame_type != 4 or request_id != 77:
                failures.append(
                    f"multi-provider INVOKE mismatch: "
                    f"{frame_type}/{request_id}")
            multi.stdin.write(multi_shutdown)
            multi.stdin.flush()
            frame_type, request_id, _, _ = _read_frame(multi.stdout)
            if frame_type != 9 or request_id != 78:
                failures.append(
                    f"multi-provider SHUTDOWN mismatch: "
                    f"{frame_type}/{request_id}")
            multi.stdin.close()
            rc = multi.wait(timeout=TIMEOUT)
            if rc != 0:
                failures.append(
                    f"multi-provider worker exited with {rc}: "
                    f"{multi.stderr.read()!r}")
    finally:
        if multi.poll() is None:
            multi.kill()
            multi.wait()

    provider = providers[0]
    if provider[1] != 1:
        failures.append(f"expected File provider, got kind {provider[1]}")
    else:
        bad_hash = list(provider)
        bad_hash[4] = bytes([bad_hash[4][0] ^ 0xFF]) + bad_hash[4][1:]
        missing_hash = list(provider)
        missing_hash[3] = False
        missing_hash[4] = b""
        bad_abi = list(provider)
        bad_abi[5] ^= 1
        bad_helper = list(provider)
        bad_helper[6] += 1
        bad_platform = list(provider)
        bad_platform[7] = b"other-platform"
        for label, bad, env in [
            ("bad-hash", bad_hash, None),
            ("missing-hash", missing_hash, None),
            ("bad-abi", bad_abi, None),
            ("bad-helper", bad_helper, None),
            ("bad-platform", bad_platform, None),
            ("file-policy-disabled", provider,
             {"SKI_IPC_ALLOW_FILE_PROVIDERS": "0"}),
            ("file-path-policy", provider,
             {"SKI_IPC_ALLOWED_PROVIDER_PATHS": "/nonexistent/provider"}),
        ]:
            env_extra = dict(os.environ)
            if env:
                env_extra.update(env)
            failure = _expect_worker_rejects(
                binary, temp, [tuple(bad)], env_extra, label)
            if failure:
                failures.append(failure)
    return "; ".join(failures) if failures else None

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
                failures.append(
                    "SKNP entry descriptor still contains SKPR/STTH payload")
            _, _, _, _, _, entry_types = _parse_entry_descriptor(blob)
            if (not entry_types or
                    any(desc["kind"] != 0 for desc in entry_types)):
                failures.append(
                    "native entry types were not encoded as ProviderTypeRef")

        native = (Path(args.native_runtime).resolve()
                  if args.native_runtime else binary.parent / "ski_native_runtime")
        if native.exists():
            proc = run([native, "--image", image], temp)
            check("native-runtime-image", proc)
            nm = shutil.which("nm")
            if nm:
                symbols = subprocess.run(
                    [nm, "-C", str(native)], capture_output=True,
                    text=True, timeout=TIMEOUT).stdout
                for forbidden in ("ski_vm_decode_proto_payload(",
                               "ski_vm_encode_proto_payload(",
                               "anonymous namespace)::read_proto(",
                               "anonymous namespace)::write_proto("):
                    if forbidden in symbols:
                        failures.append(
                            f"native runtime still links SKPR/STTH symbol: "
                            f"{forbidden}")
        else:
            print(f"native runtime unavailable; skipped: {native}",
                  file=sys.stderr)

        direct = _run_direct_worker_test(binary, image)
        if direct:
            failures.append(f"direct-worker: {direct}")

        bytecode_runtime = binary.parent / (
            "ski_bytecode_runtime.exe" if os.name == "nt"
            else "ski_bytecode_runtime")
        if bytecode_runtime.exists():
            bytecode_script = temp / "bytecode_compat.ski"
            bytecode_script.write_text(
                "import std;\n"
                "func make(k: int) {\n"
                "  func helper(v: int = 2): int { return v * k; }\n"
                "  func worker(ctx) {\n"
                "    let xs = [1, 2];\n"
                "    return {\"v\": ctx.payload[\"n\"] + helper() + "
                "xs[0] + xs[1]};\n"
                "  }\n"
                "  return worker;\n"
                "}\n"
                "let w = make(5);\n"
                "let msg = std.thread.Message.from({\"n\": 7});\n"
                "let blob = std.entry.encode(w);\n"
                "let r = std.process.run_entry(blob, msg);\n"
                "std.console.write_line(\"RUN=\" + str(r[\"ok\"]) + "
                "\":\" + str(r[\"value\"][\"v\"]));\n"
                "let p = std.process.spawn_entry(blob, msg);\n"
                "let rp = std.process.result(p, 10000);\n"
                "std.console.write_line(\"SPAWN=\" + str(rp[\"ok\"]) + "
                "\":\" + str(rp[\"value\"][\"v\"]));\n"
                "let rf = std.process.run_function(w, msg);\n"
                "std.console.write_line(\"FUNC=\" + str(rf[\"ok\"]) + "
                "\":\" + str(rf[\"value\"][\"v\"]));\n"
                "let t = std.thread.spawn_entry(blob, msg);\n"
                "let rt = t.join();\n"
                "std.console.write_line(\"THREAD=\" + str(rt[\"ok\"]) + "
                "\":\" + str(rt[\"value\"][\"v\"]));\n",
                encoding="utf-8")
            bc_built = run([binary, "image", "build", "--level=bytecode",
                            bytecode_script.name, "-o", "bytecode_app"], temp)
            bc_images = sorted(temp.glob("bytecode_app*.skim"))
            bc_expected = ("RUN=true:20\nSPAWN=true:20\n"
                           "FUNC=true:20\nTHREAD=true:20\n")
            if bc_built.returncode != 0 or not bc_images:
                failures.append(
                    f"bytecode-compat build failed: "
                    f"{bc_built.stderr[-1000:]!r}")
            else:
                bc_image = bc_images[0]
                bc_cli = run([binary, "image", "run", bc_image], temp)
                if bc_cli.returncode != 0 or bc_cli.stdout != bc_expected:
                    failures.append(
                        f"bytecode-compat CLI: rc={bc_cli.returncode} "
                        f"out={bc_cli.stdout!r} err={bc_cli.stderr[-1000:]!r}")
                bc_host = run([bytecode_runtime, "--image", bc_image], temp)
                if bc_host.returncode != 0 or bc_host.stdout != bc_expected:
                    failures.append(
                        f"bytecode-compat standalone: rc={bc_host.returncode} "
                        f"out={bc_host.stdout!r} err={bc_host.stderr[-1000:]!r}")
                for env_key in ("SKI_IPC_NATIVE_ONLY",
                                "SKI_IPC_BYTECODE_FALLBACK",
                                "SKI_IPC_PROTO_FALLBACK"):
                    bc_strict = run(
                        [bytecode_runtime, "--image", bc_image], temp,
                        env={env_key: "1" if env_key == "SKI_IPC_NATIVE_ONLY"
                             else "0"})
                    if (bc_strict.returncode == 0 or
                            "ipc.native_code_unavailable" not in
                            bc_strict.stderr):
                        failures.append(
                            f"bytecode-compat {env_key}: "
                            f"rc={bc_strict.returncode} "
                            f"err={bc_strict.stderr[-1000:]!r}")

        strict_script = temp / "strict_source.ski"
        strict_script.write_text(
            "import std;\n"
            "func worker(ctx) { return ctx.payload[\"n\"] + 1; }\n"
            "let blob = std.entry.encode(worker);\n"
            "let r = std.process.run_entry(blob, "
            "std.thread.Message.from({\"n\": 1}));\n"
            "std.console.write_line(str(r[\"ok\"]));\n",
            encoding="utf-8")
        strict = run([binary, strict_script.name], temp,
                     env={"SKI_IPC_NATIVE_ONLY": "1"})
        if (strict.returncode == 0 or
                "ipc.native_code_unavailable" not in strict.stderr):
            failures.append(
                f"strict-bytecode-fallback: rc={strict.returncode} "
                f"err={strict.stderr[-1000:]!r}")

    if failures:
        for failure in failures:
            print(f"native ipc: {failure}", file=sys.stderr)
        return 1
    print("native ipc: passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
