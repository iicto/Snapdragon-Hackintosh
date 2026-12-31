#!/usr/bin/env python3
"""Host unit tests for kc_rehash_x1e_uuids.py."""
import struct
import uuid

from kc_rehash_x1e_uuids import (
    CPU_TYPE_ARM64,
    LC_FILESET_ENTRY,
    LC_SEGMENT_64,
    LC_UUID,
    MH_FILESET,
    MH_MAGIC_64,
    rehash_kc_bytes,
)


def _pad8(b: bytes) -> bytes:
    rem = len(b) % 8
    return b + (b"\0" * (8 - rem) if rem else b"")


def _build_synthetic_fileset(members):
    """Build a minimal arm64 MH_FILESET with members = [(name, init_uuid, text_bytes), ...]."""
    top_cmds = bytearray()
    entries_meta = []
    # Reserve placeholder offsets
    for name, _u, _t in members:
        name_b = _pad8(name.encode("utf-8") + b"\0")
        cmdsize = 32 + len(name_b)
        entries_meta.append((name, name_b, cmdsize))
        top_cmds += struct.pack("<IIQQII", LC_FILESET_ENTRY, cmdsize, 0, 0, 32, 0) + name_b

    buf = bytearray(32) + top_cmds
    member_offsets = []
    text_offsets = {}
    uuid_offsets = {}

    for name, init_uuid, text_bytes in members:
        while len(buf) % 8:
            buf.append(0)
        m_off = len(buf)
        member_offsets.append(m_off)
        seg_off_placeholder = m_off + 32 + 24
        t_off = m_off + 32 + 24 + 72
        text_offsets[name] = t_off
        uuid_offsets[name] = m_off + 32 + 8

        m_hdr = struct.pack("<8I", MH_MAGIC_64, CPU_TYPE_ARM64, 0x80000002, 11, 2, 24 + 72, 0, 0)
        u_cmd = struct.pack("<II", LC_UUID, 24) + init_uuid.bytes
        total_sz = 32 + 24 + 72 + len(text_bytes)
        seg_cmd = struct.pack(
            "<II16s4Q4I",
            LC_SEGMENT_64,
            72,
            b"__TEXT".ljust(16, b"\0"),
            0xFFFF0000,
            total_sz,
            m_off,
            total_sz,
            5,
            5,
            0,
            0,
        )
        assert len(buf) + len(m_hdr) + len(u_cmd) == seg_off_placeholder
        buf += m_hdr + u_cmd + seg_cmd + text_bytes

    # Fill top-level header and LC_FILESET_ENTRY fileoffs
    struct.pack_into("<8I", buf, 0, MH_MAGIC_64, CPU_TYPE_ARM64, 0x80000002, MH_FILESET, len(members), len(top_cmds), 0, 0)
    off = 32
    for (_name, _nb, cmdsize), m_off in zip(entries_meta, member_offsets):
        struct.pack_into("<Q", buf, off + 16, m_off)
        off += cmdsize

    return buf, uuid_offsets, text_offsets


def test_rehash_only_updates_x1e_and_is_idempotent():
    apple_k_uuid = uuid.UUID("11111111-1111-4111-8111-111111111111")
    apple_d_uuid = uuid.UUID("22222222-2222-4222-8222-222222222222")
    x1e_a_uuid = uuid.UUID("33333333-3333-5333-8333-333333333333")
    x1e_b_uuid = uuid.UUID("44444444-4444-5444-8444-444444444444")

    data, uoffs, toffs = _build_synthetic_fileset([
        ("com.apple.kernel", apple_k_uuid, b"kernel-text-v1\0\0"),
        ("com.apple.driver.Foo", apple_d_uuid, b"apple-kext-v1\0\0\0"),
        ("com.x1e.driver.Bar", x1e_a_uuid, b"x1e-bar-v1\0\0\0\0\0\0"),
        ("com.x1e.driver.Baz", x1e_b_uuid, b"x1e-baz-v1\0\0\0\0\0\0"),
    ])

    changed, unchanged, skipped = rehash_kc_bytes(data)
    assert not skipped
    assert unchanged == 0
    assert {name for name, _, _ in changed} == {"com.x1e.driver.Bar", "com.x1e.driver.Baz"}

    # Apple members untouched
    assert uuid.UUID(bytes=bytes(data[uoffs["com.apple.kernel"] : uoffs["com.apple.kernel"] + 16])) == apple_k_uuid
    assert uuid.UUID(bytes=bytes(data[uoffs["com.apple.driver.Foo"] : uoffs["com.apple.driver.Foo"] + 16])) == apple_d_uuid

    bar_u1 = uuid.UUID(bytes=bytes(data[uoffs["com.x1e.driver.Bar"] : uoffs["com.x1e.driver.Bar"] + 16]))
    baz_u1 = uuid.UUID(bytes=bytes(data[uoffs["com.x1e.driver.Baz"] : uoffs["com.x1e.driver.Baz"] + 16]))
    assert bar_u1 != x1e_a_uuid
    assert baz_u1 != x1e_b_uuid
    assert bar_u1.version == 5
    assert baz_u1.version == 5

    # Idempotent
    changed2, unchanged2, _ = rehash_kc_bytes(data)
    assert changed2 == []
    assert unchanged2 == 2

    # Mutate 1 byte of Bar -> only Bar's UUID changes
    data[toffs["com.x1e.driver.Bar"]] ^= 0x01
    changed3, unchanged3, _ = rehash_kc_bytes(data)
    assert [name for name, _, _ in changed3] == ["com.x1e.driver.Bar"]
    assert unchanged3 == 1
    bar_u2 = uuid.UUID(bytes=bytes(data[uoffs["com.x1e.driver.Bar"] : uoffs["com.x1e.driver.Bar"] + 16]))
    baz_u2 = uuid.UUID(bytes=bytes(data[uoffs["com.x1e.driver.Baz"] : uoffs["com.x1e.driver.Baz"] + 16]))
    assert bar_u2 != bar_u1
    assert baz_u2 == baz_u1


if __name__ == "__main__":
    test_rehash_only_updates_x1e_and_is_idempotent()
    print("[OK] test_kc_rehash_x1e_uuids passed")
