#!/usr/bin/env python3
"""Build or inspect a single-file LAVUPD01 (.upd) update blob for Lavender XNU.

Flash layout on the device's SYSTEM partition (/dev/block/by-name/system):
  Offset 16 MiB (bs=1M seek=16, i.e., sector 32768) — well past the 4 MiB
  SANTONILOG1 console log ring at sectors 0..8192.

On the next boot with an updater-enabled iosboot.img (patch 0734), XNU reads
the LAVUPD01 header at SYSTEM + 16 MiB, verifies its IEEE CRC-32, applies all
MKDIR / WRITE / DELETE entries to the mounted R/W iOS HFSX root before launchd
starts, and overwrites the magic to LAVDONE1 so it only runs once.
"""

import argparse
import os
import struct
import sys
import zlib

MAGIC_PENDING = b"LAVUPD01"
MAGIC_DONE = b"LAVDONE1"
HEADER_SIZE = 64
SECTOR_SIZE = 512
MAX_TOTAL_BYTES = 16 * 1024 * 1024

OP_MKDIR = 1
OP_WRITE = 2
OP_DELETE = 3

OP_NAMES = {OP_MKDIR: "MKDIR", OP_WRITE: "WRITE", OP_DELETE: "DELETE"}


def _parse_int(s: str) -> int:
    return int(s, 0)


def _parse_mode(s: str) -> int:
    return int(s, 8) if s.startswith("0") and len(s) > 1 and not s.startswith(("0x", "0X")) else int(s, 0)


def build_upd(entries):
    """entries: list of (op, path_str, uid, gid, mode, data_bytes)"""
    body = bytearray()
    for op, path, uid, gid, mode, data in entries:
        if not path.startswith("/"):
            raise ValueError(f"path must be absolute: {path!r}")
        path_b = path.encode("utf-8")
        if len(path_b) == 0 or len(path_b) >= 512:
            raise ValueError(f"invalid path length for {path!r}")
        rec = struct.pack("<6I", op, mode, uid, gid, len(path_b), len(data))
        body.extend(rec)
        body.extend(path_b)
        body.extend(data)
        pad = (-len(body)) & 3
        if pad:
            body.extend(b"\x00" * pad)

    total_bytes = HEADER_SIZE + len(body)
    if total_bytes > MAX_TOTAL_BYTES:
        raise ValueError(f"upd payload too large: {total_bytes} > {MAX_TOTAL_BYTES}")

    crc = zlib.crc32(body) & 0xFFFFFFFF
    hdr = struct.pack("<8s4I40s", MAGIC_PENDING, 1, len(entries), total_bytes, crc, b"\x00" * 40)
    assert len(hdr) == HEADER_SIZE
    blob = bytearray(hdr)
    blob.extend(body)
    # Pad to 512-byte eMMC sector boundary for clean dd
    sec_pad = (-len(blob)) & (SECTOR_SIZE - 1)
    if sec_pad:
        blob.extend(b"\x00" * sec_pad)
    return bytes(blob)


def inspect_upd(path: str):
    raw = open(path, "rb").read()
    if len(raw) < HEADER_SIZE:
        raise SystemExit(f"error: {path} too small ({len(raw)} bytes)")
    magic, version, count, total_bytes, crc, _ = struct.unpack("<8s4I40s", raw[:HEADER_SIZE])
    if magic not in (MAGIC_PENDING, MAGIC_DONE):
        raise SystemExit(f"error: bad magic {magic!r}")
    body = raw[HEADER_SIZE:total_bytes]
    calc_crc = zlib.crc32(body) & 0xFFFFFFFF
    print(f"{path}: magic={magic.decode()} v{version} entries={count} total={total_bytes}B (padded={len(raw)}B) crc=0x{crc:08x} ({'OK' if calc_crc == crc else 'MISMATCH'})")
    off = 0
    for i in range(count):
        op, mode, uid, gid, plen, dlen = struct.unpack_from("<6I", body, off)
        off += 24
        epath = body[off:off + plen].decode("utf-8", "replace")
        off += plen + dlen
        off = (off + 3) & ~3
        print(f"  [{i+1}] {OP_NAMES.get(op, op):6s} {epath} (uid={uid} gid={gid} mode={mode:04o} bytes={dlen})")
    if calc_crc != crc:
        raise SystemExit(1)


def main():
    ap = argparse.ArgumentParser(description="Build or inspect a Lavender LAVUPD01 .upd blob")
    ap.add_argument("-o", "--output", help="Output .upd file path")
    ap.add_argument("--inspect", metavar="FILE", help="Inspect and verify an existing .upd file")
    ap.add_argument("--mkdir", action="append", default=[], metavar="DEST:UID:GID:MODE",
                    help="Create directory (and parents) with uid/gid/octal mode, e.g. /private/var/mobile/Media/PhotoData:501:501:0755")
    ap.add_argument("--write", action="append", default=[], metavar="SRC:DEST:UID:GID:MODE",
                    help="Write local file SRC to iOS path DEST with uid/gid/octal mode")
    ap.add_argument("--delete", action="append", default=[], metavar="DEST",
                    help="Delete file or empty directory on iOS root")
    args = ap.parse_args()

    if args.inspect:
        inspect_upd(args.inspect)
        return

    if not args.output:
        ap.error("--output is required when building a .upd")

    entries = []
    for spec in args.mkdir:
        dest, uid_s, gid_s, mode_s = spec.split(":", 3)
        entries.append((OP_MKDIR, dest, _parse_int(uid_s), _parse_int(gid_s), _parse_mode(mode_s), b""))
    for spec in args.write:
        src, dest, uid_s, gid_s, mode_s = spec.split(":", 4)
        data = open(src, "rb").read()
        entries.append((OP_WRITE, dest, _parse_int(uid_s), _parse_int(gid_s), _parse_mode(mode_s), data))
    for dest in args.delete:
        entries.append((OP_DELETE, dest, 0, 0, 0, b""))

    blob = build_upd(entries)
    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, "wb") as f:
        f.write(blob)
    inspect_upd(args.output)


if __name__ == "__main__":
    main()
