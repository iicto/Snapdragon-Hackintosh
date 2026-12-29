#!/usr/bin/env python3
"""Wrapper around xnulinux-dvm's kc-build.py using our local build/xnu-x1e/segaddrs.json."""
import argparse
import importlib.util
import json
import os
import plistlib
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))
from verify_stage1_kc import find_member_segment_overlaps, format_member_overlaps
DVM = Path(os.environ.get("DVM_DIR", str(Path.home() / "Documents/Github/xnulinux-dvm")))
SEGADDRS_JSON = Path(os.environ.get("SEGADDRS_JSON", str(ROOT / "build/xnu-x1e/segaddrs.json")))

spec = importlib.util.spec_from_file_location("kc_build", DVM / "scripts/kc-build.py")
source = spec.loader.get_data(spec.origin).decode()
source = source[: source.rindex("\nmain()")]

# Wave 3A (k27-kc/0002): 预加载 kc_native 并支持 KC_NATIVE_CONST_TO_TEXT=1 将无重定位
# __DATA_CONST,__const 迁移至 __TEXT,__const；X1E 默认严格为 0（保护 SHENG_AWDL_DC 保 __TEXT 余量）。
def _patch_kc_native_source(native_src):
    if "def kext_section(" in native_src:
        return native_src
    anchor_order = "SEGMENT_ORDER = ['__TEXT', '__TEXT_EXEC', '__DATA_CONST', '__DATA']"
    helper = (
        anchor_order
        + "\nimport os as _x1e_kc_os\n"
        + "CONST_TO_TEXT = _x1e_kc_os.environ.get('KC_NATIVE_CONST_TO_TEXT', '0') == '1'\n\n"
        + "def kext_section(sect):\n"
        + "    seg, name = PLACEMENT[(sect['segment'], sect['name'])]\n"
        + "    if CONST_TO_TEXT and (seg, name) == ('__DATA_CONST', '__const') and not sect['nreloc']:\n"
        + "        return '__TEXT', '__const'\n"
        + "    return seg, name\n"
    )
    if anchor_order in native_src:
        # Must replace existing PLACEMENT lookups BEFORE inserting kext_section(),
        # otherwise kext_section() itself would be rewritten into infinite recursion!
        native_src = native_src.replace(
            "seg, name = PLACEMENT[(sect['segment'], sect['name'])]",
            "seg, name = kext_section(sect)",
        )
        native_src = native_src.replace(anchor_order, helper, 1)
    return native_src


_kc_native_path = DVM / "scripts/kc_native.py"
if _kc_native_path.is_file() and "kc_native" not in sys.modules:
    _kn_spec = importlib.util.spec_from_file_location("kc_native", _kc_native_path)
    _kn_src = _patch_kc_native_source(_kn_spec.loader.get_data(_kn_spec.origin).decode())
    _kn_mod = importlib.util.module_from_spec(_kn_spec)
    sys.modules["kc_native"] = _kn_mod
    exec(compile(_kn_src, _kn_spec.origin, "exec"), _kn_mod.__dict__)

# Wave 3A (k27-kc/0001): 两阶段 Largest-First Best-Fit 原生 kext 空槽分配（默认 best-fit，可设
# KC_NATIVE_PLACEMENT=first-fit 回退），并在链接结束时打印每段 headroom，失败时精确报告 kext 名。
_OLD_ALLOC = """        def allocate(segment, size, align):
            low, high = regions[segment]
            cursor = low
            for start, end in sorted(used):
                if end <= cursor:
                    continue
                if start >= cursor + size:
                    break
                cursor = (max(cursor, end) + align - 1) // align * align
            if cursor + size > high:
                gaps, at = [], low
                for start, end in sorted(used) + [(high, high)]:
                    if start > at:
                        gaps.append(min(start, high) - at)
                    at = max(at, end)
                raise SystemExit(f'no room for a {size:#x}-byte native kext {segment} (largest gap {max(gaps, default=0):#x})')
            used.append((cursor, cursor + size))
            return NEW_BASE + cursor"""

_NEW_ALLOC = """        import os as _x1e_os

        def gaps_of(segment, taken):
            low, high = regions[segment]
            out, at = [], low
            for start, end in sorted(taken) + [(high, high)]:
                start, end = min(max(start, low), high), min(max(end, low), high)
                if start > at:
                    out.append((at, start))
                at = max(at, end)
            return out

        def room(segment, taken):
            free = [end - start for start, end in gaps_of(segment, taken)]
            return f'largest gap {max(free, default=0):#x}, {sum(free):#x} free in {len(free)} gaps'

        placement = _x1e_os.environ.get('KC_NATIVE_PLACEMENT', 'best-fit')
        if placement not in ('best-fit', 'first-fit'):
            raise SystemExit(f'KC_NATIVE_PLACEMENT={placement}: best-fit or first-fit')
        plan = {}
        if placement == 'best-fit':
            class Sized(Exception):
                pass

            sizes = {}
            for spec in natives:
                got = sizes[id(spec)] = {}

                def measure(segment, size, align, got=got):
                    got[segment] = (size, align)
                    if len(got) == len(kc_native.SEGMENT_ORDER):
                        raise Sized()
                    return NEW_BASE

                try:
                    kc_native.link(json.loads(Path(spec['objects']).read_text()), lambda name: None, measure, NATIVE_HEADER_RESERVE, 0xd0,
                                   spec['start'], spec['stop'])
                except Sized:
                    pass
                except kc_native.LinkError as problem:
                    raise SystemExit(f'{spec["bundle"]}: {problem}')
            taken = list(used)
            for segment in kc_native.SEGMENT_ORDER:
                for _, spec in sorted(enumerate(natives), key=lambda item: (-sizes[id(item[1])][segment][0], item[0])):
                    size, align = sizes[id(spec)][segment]
                    best = None
                    for start, end in gaps_of(segment, taken):
                        at = (start + align - 1) // align * align
                        if at + size <= end and (best is None or end - at < best[0]):
                            best = (end - at, at)
                    if best is None:
                        raise SystemExit(f'{spec["bundle"]}: no room for its {size:#x}-byte native {segment} ({room(segment, taken)})')
                    plan[(id(spec), segment)] = (best[1], size)
                    taken.append((best[1], best[1] + size))

        def allocate(segment, size, align):
            if (id(current), segment) in plan:
                at, planned = plan[(id(current), segment)]
                if size != planned:
                    raise SystemExit(f'{current["bundle"]}: its {segment} is {size:#x} bytes, the dry link gave {planned:#x}')
                used.append((at, at + size))
                return NEW_BASE + at
            low, high = regions[segment]
            cursor = low
            for start, end in sorted(used):
                if end <= cursor:
                    continue
                if start >= cursor + size:
                    break
                cursor = (max(cursor, end) + align - 1) // align * align
            if cursor + size > high:
                raise SystemExit(f'{current["bundle"]}: no room for its {size:#x}-byte native {segment} ({room(segment, used)})')
            used.append((cursor, cursor + size))
            return NEW_BASE + cursor"""

_OLD_POST_LINK = "        stand_in(kc, image, keep, stand_ins, kext_sites, kext_targets, shift, old_off)"
_NEW_POST_LINK = (
    "        for segment in kc_native.SEGMENT_ORDER:\n"
    "            print(f'native placement ({placement}) {segment}: {room(segment, used)}')\n"
    "        stand_in(kc, image, keep, stand_ins, kext_sites, kext_targets, shift, old_off)"
)

if _OLD_ALLOC in source:
    source = source.replace(_OLD_ALLOC, _NEW_ALLOC, 1)
    if "current = spec" not in source and "        for spec in natives:\n" in source:
        # Ensure `current` is bound for allocate() even on older xnulinux-dvm kc-build.py revisions
        _parts = source.rsplit("        for spec in natives:\n", 1)
        source = _parts[0] + "        for spec in natives:\n            current = spec\n" + _parts[1]
    if _OLD_POST_LINK in source:
        source = source.replace(_OLD_POST_LINK, _NEW_POST_LINK, 1)

module = importlib.util.module_from_spec(spec)
sys.modules["kc_build"] = module
sys.path.insert(0, str(DVM / "scripts"))
exec(compile(source, spec.origin, "exec"), module.__dict__)

layout = json.loads(SEGADDRS_JSON.read_text())
module.DATA_CONST_START = layout["DATA_CONST_START"]
module.DATA_START = layout["DATA_START"]
native_273 = os.environ.get("X1E_KC_PROFILE") == "26C60"


def page_shift_slot(path):
    # 27.2 与 27.3 的 GOT 位置不同。按所属成员、段和实际指向的符号定位。
    kc = module.fileset_kc.Kernelcache(path.read_bytes())
    kernel = kc.macho("com.apple.kernel")
    targets = {value for name, _, section, _, value in kc.symbols(kernel)
               if name == "_PAGE_SHIFT_CONST" and section and value}
    amfi = kc.macho("com.apple.driver.AppleMobileFileIntegrity")
    const = next(s for s in amfi["segments"] if s["name"] == "__DATA_CONST")
    slots = [site for site, _, target, *_ in kc.chained_sites()
             if target in targets and const["va"] <= site < const["va"] + const["size"]]
    if len(slots) != 1:
        raise SystemExit(f"Expected one AMFI page shift reference, found {len(slots)}")
    return slots[0]


def sandbox_sysctlbyname_slot(path):
    """Locate com.apple.security.sandbox's sole chained pointer to _sysctlbyname (Wave 1 A5)."""
    kc = module.fileset_kc.Kernelcache(path.read_bytes())
    kernel = kc.macho("com.apple.kernel")
    targets = {value for name, kind, section, _, value in kc.symbols(kernel)
               if name in ("_sysctlbyname", "_kernel_sysctlbyname")
               and (kind & 0x0e) == 0x0e and not (kind & 0xe0) and section and value}
    if not targets:
        raise SystemExit("com.apple.kernel does not define _sysctlbyname")
    sandbox = kc.macho("com.apple.security.sandbox")
    ranges = [(s["va"], s["va"] + s["size"]) for s in sandbox["segments"]
              if s["size"] and s["name"] != "__LINKEDIT"]
    slots = [site for site, _, target, *_ in kc.chained_sites()
             if target in targets and any(lo <= site < hi for lo, hi in ranges)]
    if len(slots) != 1:
        raise SystemExit(f"Expected one Sandbox _sysctlbyname pointer, found {len(slots)}")
    print(f"Sandbox _sysctlbyname slot {slots[0]:#x} -> _k27_sandbox_sysctlbyname")
    return slots[0]


_kc_input_path = Path(sys.argv[1])
module.KEPT_POINTER_REBINDS = [
    (page_shift_slot(_kc_input_path), "_k27_amfi_page_shift"),
    (sandbox_sysctlbyname_slot(_kc_input_path), "_k27_sandbox_sysctlbyname"),
]

# Stage 5 W4: clang places some constant u16 tables (Ath12kWifi mac.c switch tables) in __TEXT,__ustring;
# keep them as read-only data instead of letting kc_native drop the section.
module.kc_native.PLACEMENT.setdefault(('__TEXT', '__ustring'), ('__TEXT', '__const'))

natives = {}
orig_link = module.kc_native.link


def recording_link(*args, **kwargs):
    linked = orig_link(*args, **kwargs)
    natives.update(linked["symbols"])
    return linked


# Compact __PRELINK_INFO XML indentation/newlines (OSUnserializeXML ignores inter-tag whitespace)
# so adding USB/HID/network kexts fits comfortably before __DATA without touching xnulinux-dvm.
_orig_plist_dumps = module.plistlib.dumps


def _compact_plist_dumps(value, *args, **kwargs):
    blob = _orig_plist_dumps(value, *args, **kwargs)
    return re.sub(rb">\s+<", b"><", blob)


_orig_stand_in = module.stand_in


def _stand_in_and_iomfb_compat(kc, image, keep, stand_ins, kext_sites, kext_targets, shift, old_off):
    _orig_stand_in(kc, image, keep, stand_ins, kext_sites, kext_targets, shift, old_off)

    compat_va = natives.get("_x1e_iomfb_s_swap_submit_compat")
    if native_273 != (compat_va is None):
        raise SystemExit("IOMFB: display driver does not match KC profile")

    orig_sym = "__ZN29IOMobileFramebufferUserClient13s_swap_submitEPS_PvP25IOExternalMethodArguments"
    orig_s_swap = None
    for kext_name in sorted(keep):
        for symbol, _kind, sect, _desc, value in kc.symbols(kc.macho(kext_name)):
            if symbol == orig_sym and sect and value:
                orig_s_swap = value + shift
                break
        if orig_s_swap is not None:
            break
    if orig_s_swap is None:
        raise SystemExit(f"IOMFB 27.3 compat: cannot find {orig_sym} in kept kexts")

    expected_size = 2096 if native_273 else 1760
    dispatch = []
    for index, (va, target, auth, diversity, addr_div, key) in enumerate(kext_sites):
        if target != orig_s_swap:
            continue
        off = old_off(va - shift)
        fields = struct.unpack_from("<4I", image, off + 8)
        if fields == (0, expected_size, 0, 0):
            dispatch.append((index, off))

    if len(dispatch) != 1:
        raise SystemExit(f"IOMFB: expected one {expected_size}-byte selector 5, got {len(dispatch)}")
    index, off = dispatch[0]
    va, _, auth, diversity, addr_div, key = kext_sites[index]
    if native_273:
        print(f"IOMFB selector 5 at {va:#x}: native 2096 bytes")
        return
    struct.pack_into("<I", image, off + 12, 0xFFFFFFFF)
    kext_sites[index] = (va, compat_va, auth, diversity, addr_div, key)
    print(
        f"Rebound IOMFB selector 5 dispatch at {va:#x} (file {off:#x}): "
        f"{orig_s_swap:#x} -> {compat_va:#x}, checkStructureInputSize 1760 -> 0xffffffff "
        f"(pac=({auth},{diversity:#x},{addr_div},{key}))"
    )


def _parse_kc_build_cli(argv):
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("kc", type=Path)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--keep", nargs="*", default=[])
    parser.add_argument("--native", nargs="*", default=[])
    parser.add_argument("--check", action="store_true")
    args, _ = parser.parse_known_args(argv)
    return args


def precheck_kernel_vs_kept_kexts(cli_args):
    """Abort before kc-build.py overwrites image bytes or runs relocate_text if kernel segments overlap any kept kext."""
    kc = module.fileset_kc.Kernelcache(cli_args.kc.read_bytes())
    kernel = module.Macho(cli_args.kernel.read_bytes())
    shift = module.NEW_BASE - kc.base

    prelink = next(s for s in kc.segments if s["name"] == "__PRELINK_INFO")
    section = prelink["sections"][0]
    plist = plistlib.loads(kc.data[section["fileoff"] : section["fileoff"] + section["size"]].split(b"\0", 1)[0])
    native_specs = [json.loads(Path(p).read_text()) for p in cli_args.native]
    roots = list(cli_args.keep) + [lib for spec in native_specs for lib in spec.get("libraries", {})]
    stand_ins = {
        name
        for spec in native_specs
        if "objects" in spec
        for name in spec.get("stands_in_for", [])
    }
    keep = module.dependency_closure(plist["_PrelinkInfoDictionary"], roots, stand_ins) & set(kc.entries)

    spans = []
    for seg in kernel.segments:
        if seg["name"] in ("__LINKEDIT", "__LINKINFO") or not seg["size"]:
            continue
        spans.append((seg["va"], seg["va"] + seg["size"], "com.apple.kernel", seg["name"]))
    for name in sorted(keep):
        for seg in kc.macho(name)["segments"]:
            if seg["name"] == "__LINKEDIT" or not seg["size"]:
                continue
            va = seg["va"] + shift
            spans.append((va, va + seg["size"], name, seg["name"]))

    spans.sort()
    overlaps = []
    active = None
    for span in spans:
        if active is not None and active[1] > span[0]:
            overlaps.append((active, span))
        if active is None or span[1] > active[1]:
            active = span
    if overlaps:
        raise SystemExit(
            f"ERROR: pre-assembly segment overlap detected (would overwrite kept kext & corrupt XNU): "
            f"{format_member_overlaps(overlaps)}"
        )


module.plistlib.dumps = _compact_plist_dumps
module.kc_native.link = recording_link
module.stand_in = _stand_in_and_iomfb_compat
cli_args = _parse_kc_build_cli(sys.argv[1:])
precheck_kernel_vs_kept_kexts(cli_args)
module.main()
if not cli_args.check:
    output = cli_args.output
    try:
        overlaps, n_member_segs = find_member_segment_overlaps(output.read_bytes())
    except ValueError as err:
        output.unlink(missing_ok=True)
        output.with_suffix(".natives.json").unlink(missing_ok=True)
        raise SystemExit(f"ERROR: invalid assembled KC {output} (removed): {err}")
    if overlaps:
        output.unlink(missing_ok=True)
        output.with_suffix(".natives.json").unlink(missing_ok=True)
        raise SystemExit(
            f"ERROR: assembled KC member segments overlap (removed {output}): {format_member_overlaps(overlaps)}"
        )
    print(f"[OK] kc_build_x1e: verified {n_member_segs} non-overlapping member segments in {output.name}")
    output.with_suffix(".natives.json").write_text(json.dumps(natives, indent=2) + "\n")
    print(f"Wrote native kext symbol map: {output.with_suffix('.natives.json')}")
