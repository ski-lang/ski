#!/usr/bin/env python3
"""Generate deterministic legacy bytecode compatibility fixtures.

These fixtures intentionally use the pre-extension positional v10 .skim and
v2 .skie headers (no BCX1 header extension block) and a stale std fingerprint.
They lock in the v0.3.0 compatibility baseline: future runtimes must keep
decoding them (std fingerprint is diagnostic metadata for shipped images).
"""
import hashlib
import pathlib
import struct

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "tests" / "fixtures" / "bytecode"
LEGACY_STD = 0x12345678
PROTO_ABI = 3010


def u16(v):
    return struct.pack("<H", v)


def u32(v):
    return struct.pack("<I", v)


def u64(v):
    return struct.pack("<Q", v)


def s(text):
    data = text.encode("utf-8")
    return u32(len(data)) + data


def sealed(body):
    return body + hashlib.sha256(body).digest()


def build_skim_v10():
    body = bytearray()
    body += b"SKIIMG"
    body += u16(10)
    body += u32(0)  # header_size placeholder
    body += u32(0)  # flags
    body += u32(0)  # runtime_abi_hash
    body += u32(PROTO_ABI)
    body += u32(0)  # typecheck_mode
    body += u64(0)  # build_id
    body += u32(LEGACY_STD)
    body += u32(0)  # compiler_hash
    body += s("")  # platform_key
    body += s("")  # source_name
    body += s("")  # source
    body += u32(0)  # line_count
    body += u32(0)  # entry_ir_count
    body += u32(0)  # entry_code_count
    body += s("")  # native_provider
    body += u32(0)  # module_count
    body[8:12] = u32(len(body))
    return sealed(bytes(body))


def build_skie_v2():
    body = bytearray()
    body += b"SKIEMB"
    body += u16(2)
    body += u32(0)  # header_size placeholder
    body += u32(0)  # flags
    body += u32(0)  # runtime_abi_hash
    body += u32(PROTO_ABI)
    body += u32(LEGACY_STD)
    body += bytes([1])  # profile = app
    body += u32(0)  # typecheck_mode
    body += u64(0)  # build_id
    body += s("")  # source_name
    body += s("")  # entry_name
    body += u32(0)  # line_count
    body += u32(0)  # entry_ir_count
    body += u32(0)  # module_count
    body[8:12] = u32(len(body))
    return sealed(bytes(body))


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "legacy_skim_v10.skim").write_bytes(build_skim_v10())
    (OUT / "legacy_skie_v2.skie").write_bytes(build_skie_v2())
    print("wrote fixtures to", OUT)


if __name__ == "__main__":
    main()