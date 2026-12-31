#!/usr/bin/env python3
"""Recompute LC_UUID for com.x1e.* MH_FILESET members from their section contents.

Why this exists:
macOS logd caches os_log / IOLog format strings under /var/db/uuidtext/<AA>/<UUID> keyed strictly
by each kext's LC_UUID. When native X1E kexts keep a static LC_UUID across rebuilds (derived only
from the bundle identifier), any code or __cstring shift causes /usr/bin/log to decode new log
entries against the stale format-string table, producing `<compose failure [UUID]>` and
`decode: mismatch` lines.

This tool hashes each com.x1e.* member's non-__LINKEDIT LC_SEGMENT_64 payloads (plus bundle name
and segment layout) and rewrites only its 16-byte LC_UUID payload to a deterministic UUIDv5.
Apple kexts and com.apple.kernel are never touched. Idempotent.

Usage: kc_rehash_x1e_uuids.py <kc.macho>
"""
import hashlib
import struct
import sys
import uuid
from pathlib import Path

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
MH_FILESET = 12
LC_SEGMENT_64 = 0x19
LC_UUID = 0x1B
LC_FILESET_ENTRY = 0x80000035
TARGET_PREFIX = "com.x1e."


def iter_fileset_entries(data: bytes):
    ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
    off, end = 32, 32 + sizeofcmds
    if end > len(data):
        raise ValueError("top-level load commands exceed file size")
    for _ in range(ncmds):
        if off + 8 > end:
            raise ValueError("truncated top-level load command")
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > end:
            raise ValueError(f"invalid top-level cmdsize={cmdsize} at {off:#x}")
        if cmd == LC_FILESET_ENTRY:
            if cmdsize < 32:
                raise ValueError(f"truncated LC_FILESET_ENTRY at {off:#x}")
            _vmaddr, fileoff, name_off = struct.unpack_from("<QQI", data, off + 8)
            raw_name = data[off + name_off : off + cmdsize].split(b"\0", 1)[0]
            yield raw_name.decode("utf-8", errors="strict"), fileoff
        off += cmdsize


def compute_member_uuid(data: bytes, name: str, fileoff: int):
    if fileoff + 32 > len(data):
        raise ValueError(f"{name}: member header out of bounds")
    magic, cputype, _cpusubtype, _filetype, ncmds, sizeofcmds, _flags, _reserved = struct.unpack_from(
        "<8I", data, fileoff
    )
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise ValueError(f"{name}: not an arm64 Mach-O header")
    off, end = fileoff + 32, fileoff + 32 + sizeofcmds
    if end > len(data):
        raise ValueError(f"{name}: load commands exceed file size")

    hasher = hashlib.sha256()
    hasher.update(name.encode("utf-8"))
    hasher.update(b"\0")
    uuid_off = None
    segments = []

    for _ in range(ncmds):
        if off + 8 > end:
            raise ValueError(f"{name}: truncated load command")
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > end:
            raise ValueError(f"{name}: invalid cmdsize={cmdsize} at {off:#x}")
        if cmd == LC_UUID:
            if cmdsize != 24:
                raise ValueError(f"{name}: unexpected LC_UUID size={cmdsize}")
            uuid_off = off + 8
        elif cmd == LC_SEGMENT_64:
            if cmdsize < 72:
                raise ValueError(f"{name}: truncated LC_SEGMENT_64")
            segname_raw = data[off + 8 : off + 24].split(b"\0", 1)[0]
            vmaddr, vmsize, seg_fileoff, seg_filesize = struct.unpack_from("<4Q", data, off + 24)
            if segname_raw != b"__LINKEDIT" and seg_filesize > 0:
                if seg_fileoff + seg_filesize > len(data):
                    raise ValueError(f"{name}: segment {segname_raw!r} exceeds file size")
                segments.append((segname_raw, vmaddr, vmsize, seg_fileoff, seg_filesize))
        off += cmdsize

    if uuid_off is None:
        return None, None
    uuid_end = uuid_off + 16
    for segname_raw, vmaddr, vmsize, seg_fileoff, seg_filesize in segments:
        seg_end = seg_fileoff + seg_filesize
        hasher.update(segname_raw)
        hasher.update(struct.pack("<QQQ", vmaddr, vmsize, seg_filesize))
        # Real MH_FILESET __TEXT segments cover the member Mach-O header (including LC_UUID);
        # zero out those 16 bytes during hashing so rewriting LC_UUID stays idempotent.
        if seg_fileoff < uuid_end and uuid_off < seg_end:
            z0 = max(seg_fileoff, uuid_off)
            z1 = min(seg_end, uuid_end)
            if z0 > seg_fileoff:
                hasher.update(data[seg_fileoff:z0])
            hasher.update(b"\0" * (z1 - z0))
            if seg_end > z1:
                hasher.update(data[z1:seg_end])
        else:
            hasher.update(data[seg_fileoff:seg_end])
    new_uuid = uuid.uuid5(uuid.NAMESPACE_OID, f"com.x1e.kc-member:{name}:{hasher.hexdigest()}")
    return uuid_off, new_uuid


def rehash_kc_bytes(data: bytearray, prefix: str = TARGET_PREFIX):
    if len(data) < 32:
        raise ValueError("file too small to be MH_FILESET")
    magic, cputype, _cpusubtype, filetype = struct.unpack_from("<4I", data, 0)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64 or filetype != MH_FILESET:
        raise ValueError("not an arm64 MH_FILESET")

    changed = []
    unchanged = 0
    skipped_no_uuid = []
    for name, fileoff in iter_fileset_entries(data):
        if not name.startswith(prefix):
            continue
        uuid_off, new_uuid = compute_member_uuid(data, name, fileoff)
        if uuid_off is None:
            skipped_no_uuid.append(name)
            continue
        old_bytes = bytes(data[uuid_off : uuid_off + 16])
        if old_bytes == new_uuid.bytes:
            unchanged += 1
            continue
        data[uuid_off : uuid_off + 16] = new_uuid.bytes
        changed.append((name, str(uuid.UUID(bytes=old_bytes)).upper(), str(new_uuid).upper()))
    return changed, unchanged, skipped_no_uuid


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = Path(sys.argv[1])
    data = bytearray(path.read_bytes())
    changed, unchanged, skipped = rehash_kc_bytes(data)
    if skipped:
        print(f"kc_rehash_x1e_uuids: skipped {len(skipped)} member(s) without LC_UUID: {', '.join(skipped)}")
    if not changed:
        print(f"kc_rehash_x1e_uuids: {unchanged} com.x1e.* UUID(s) already up to date")
        return
    path.write_bytes(data)
    for name, old_u, new_u in changed:
        print(f"kc_rehash_x1e_uuids: {name}: {old_u} -> {new_u}")
    print(f"kc_rehash_x1e_uuids: updated {len(changed)} com.x1e.* UUID(s), {unchanged} unchanged")


if __name__ == "__main__":
    main()
