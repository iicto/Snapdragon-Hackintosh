#!/usr/bin/env python3
"""Host unit tests for Wave 3A KC placement (k27-kc/0001 + k27-kc/0002) in kc_build_x1e.py."""
from pathlib import Path
import re


KC_BUILD_X1E = Path(__file__).resolve().parent / "kc_build_x1e.py"


def gaps_of(low, high, taken):
    out, at = [], low
    for start, end in sorted(taken) + [(high, high)]:
        start, end = min(max(start, low), high), min(max(end, low), high)
        if start > at:
            out.append((at, start))
        at = max(at, end)
    return out


def plan_largest_first_best_fit(low, high, taken, reqs):
    """Mirror of k27-kc/0001 two-phase Largest-First Best-Fit."""
    cur = list(taken)
    placed = {}
    for idx, (name, size, align) in sorted(enumerate(reqs), key=lambda item: (-item[1][1], item[0])):
        best = None
        for start, end in gaps_of(low, high, cur):
            at = (start + align - 1) // align * align
            if at + size <= end and (best is None or end - at < best[0]):
                best = (end - at, at)
        if best is None:
            return None
        placed[name] = (best[1], best[1] + size)
        cur.append((best[1], best[1] + size))
    return placed


def plan_online_best_fit(low, high, taken, reqs):
    """Old online Best-Fit (without largest-first sorting)."""
    cur = list(taken)
    placed = {}
    for name, size, align in reqs:
        best = None
        for start, end in gaps_of(low, high, cur):
            at = (start + align - 1) // align * align
            if at + size <= end and (best is None or end - start < best[0]):
                best = (end - start, at)
        if best is None:
            return None
        placed[name] = (best[1], best[1] + size)
        cur.append((best[1], best[1] + size))
    return placed


def test_largest_first_beats_online_best_fit():
    # Two gaps: [0x0, 0x4000) (16 KiB) and [0x5000, 0xA000) (20 KiB).
    # Requests in link order: smallA=12K, smallB=8K, largeC=16K.
    # Online best-fit puts smallA(12K) into 16K gap (4K left), smallB(8K) into 20K (12K left) -> largeC(16K) FAILS!
    # Largest-first puts largeC(16K) into 16K gap, smallA(12K) + smallB(8K) into 20K gap -> ALL SUCCEED!
    taken = [(0x4000, 0x5000)]
    reqs = [("smallA", 0x3000, 0x1000), ("smallB", 0x2000, 0x1000), ("largeC", 0x4000, 0x1000)]
    assert plan_online_best_fit(0x0, 0xA000, taken, reqs) is None
    placed = plan_largest_first_best_fit(0x0, 0xA000, taken, reqs)
    assert placed is not None
    assert placed["largeC"] == (0x0, 0x4000)
    assert placed["smallA"] == (0x5000, 0x8000)
    assert placed["smallB"] == (0x8000, 0xA000)


def test_const_to_text_patch_and_default_off():
    src = KC_BUILD_X1E.read_text()
    # Extract _patch_kc_native_source and execute it on a synthetic kc_native snippet
    m = re.search(r"def _patch_kc_native_source\(.*?\n    return native_src\n", src, re.S)
    assert m is not None, "_patch_kc_native_source missing in kc_build_x1e.py"
    ns = {}
    exec(m.group(0), ns)
    patcher = ns["_patch_kc_native_source"]

    sample_kc_native = """
PLACEMENT = {
    ('__DATA_CONST', '__const'): ('__DATA_CONST', '__const'),
    ('__DATA', '__const'): ('__DATA_CONST', '__const'),
    ('__TEXT', '__text'): ('__TEXT_EXEC', '__text'),
}
SEGMENT_ORDER = ['__TEXT', '__TEXT_EXEC', '__DATA_CONST', '__DATA']
def resolve(sect):
    seg, name = PLACEMENT[(sect['segment'], sect['name'])]
    return seg, name
"""
    patched = patcher(sample_kc_native)
    assert "KC_NATIVE_CONST_TO_TEXT" in patched
    assert "def kext_section(sect):" in patched
    assert "seg, name = kext_section(sect)" in patched

    # Default (env unset): CONST_TO_TEXT MUST be False so X1E's SHENG_AWDL_DC stays in __DATA_CONST
    import os
    old = os.environ.pop("KC_NATIVE_CONST_TO_TEXT", None)
    try:
        mod0 = {}
        exec(patched, mod0)
        assert mod0["CONST_TO_TEXT"] is False
        assert mod0["resolve"]({"segment": "__DATA_CONST", "name": "__const", "nreloc": 0}) == ("__DATA_CONST", "__const")

        os.environ["KC_NATIVE_CONST_TO_TEXT"] = "1"
        mod1 = {}
        exec(patched, mod1)
        assert mod1["CONST_TO_TEXT"] is True
        # Relocation-free __const moves to __TEXT,__const
        assert mod1["resolve"]({"segment": "__DATA_CONST", "name": "__const", "nreloc": 0}) == ("__TEXT", "__const")
        assert mod1["resolve"]({"segment": "__DATA", "name": "__const", "nreloc": 0}) == ("__TEXT", "__const")
        # Relocated __const MUST remain in __DATA_CONST,__const for chained fixups
        assert mod1["resolve"]({"segment": "__DATA_CONST", "name": "__const", "nreloc": 3}) == ("__DATA_CONST", "__const")
    finally:
        if old is None:
            os.environ.pop("KC_NATIVE_CONST_TO_TEXT", None)
        else:
            os.environ["KC_NATIVE_CONST_TO_TEXT"] = old


def test_kc_build_x1e_defaults_and_syntax():
    src = KC_BUILD_X1E.read_text()
    compile(src, str(KC_BUILD_X1E), "exec")
    assert "KC_NATIVE_PLACEMENT', 'best-fit'" in src
    assert "KC_NATIVE_CONST_TO_TEXT', '0'" in src
    assert "native placement ({placement})" in src


if __name__ == "__main__":
    test_largest_first_beats_online_best_fit()
    test_const_to_text_patch_and_default_off()
    test_kc_build_x1e_defaults_and_default_off = None
    test_kc_build_x1e_defaults_and_syntax()
    print("test_kc_placement: all assertions passed")
