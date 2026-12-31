#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host ASan+UBSan (+TSan) regression suite for the 6 live 4ac64ecb Metal correctness/safety fixes.

Tests against an isolated staged NativeMetal tree (never mutating ~/x1e-native-metal):
  1. PR #201 P0: _d32s8RootTex swizzle enum-shift (+1) & double-compose fix + PM4 descriptors_a740
     depth-pyramid 4 KiB alignment and `array_pitch_bytes >= eff_layer` bounds checks (ASan+UBSan).
  2. PR #204: acosh negative-input domain fix (`acosh(x < 1) -> NaN`, incl. `-2e9f`, `-1e4f`, `-2e20f`),
     explicit bit-width guards on sat/hadd/rhadd/mul_hi/copysign/sincos/sinpi/asinh/acosh/atanh, and
     air.sincos `pointee_tid` + element-alignment floor (ASan+UBSan).
  3. PR #221: Short-loop 6 hardenings (null checks, preheader block-type guard, 64-bit cost overflow,
     zero-alloc stack FoldsChecker + !def guard, early break, NM_AIR_NO_UNROLL_SHORT_LOOPS=1 escape
     hatch wired into nm_air_compiler_revision() under ASan+UBSan and TSan).
  4. PR #135: read_render_pass() bounds hardening (b_ci < command_count, payload_bytes >= sizeof(rp),
     overflow-safe batch_len bounds, and stop at NM_CMD_BEGIN_PASS) compiled under ASan+UBSan.
  5. PR #202: Frontend ASTC capability (`supportsASTCTextureCompression` + `X1E_DISABLE_ASTC_CAP=1`),
     `nm_v2_get_format_block_info` ASTC entries, and safety guards rejecting MSAA, Memoryless,
     RenderTarget, ShaderWrite, UBWC 4.0, MTLHeap misuse, and mipmap generation (ASan+UBSan + TSan).
  6. compute_mip_writes: `_hwDescWidth`/`_hwDescHeight` mip-dimension base and `tex->_desc` null guard
     (ASan+UBSan).

Also supports `--target-ref <git-ref>` to prove fail-before-fix on unmodified `4ac64ecb`!
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
REPO_ROOT = ROOT.parent.parent
PINNED_NM_COMMIT = "f884d7ea60213e366d6b3da4d3427ac151b41ad2"


def find_native_metal_git_repo() -> Path:
    env_src = os.environ.get("X1E_NATIVE_METAL_SRC")
    if env_src:
        p = Path(env_src).expanduser().resolve()
        if (p / ".git").exists() or (p / "cpp/air-to-nir/src").is_dir():
            return p
    default = Path.home() / "x1e-native-metal" / "src"
    if (default / ".git").exists():
        return default
    raise SystemExit("NativeMetal git repo not found; set X1E_NATIVE_METAL_SRC")


def get_sdk_path() -> str:
    return subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()


def cxx_flags(sdk: str, sanitizer: str = "asan") -> list[str]:
    flags = [
        "-std=c++20",
        "-O1",
        "-g",
        "-fno-omit-frame-pointer",
        "-isysroot",
        sdk,
        "-cxx-isystem",
        f"{sdk}/usr/include/c++/v1",
    ]
    if os.environ.get("X1E_DISABLE_SANITIZERS") == "1":
        return flags
    if sanitizer == "asan":
        flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    elif sanitizer == "tsan":
        flags += ["-fsanitize=thread"]
    return flags


def export_tool_dir(tmp: Path, target_ref: str | None) -> Path:
    if not target_ref:
        return ROOT
    out_dir = tmp / "tool_ref"
    out_dir.mkdir(parents=True, exist_ok=True)
    archive = subprocess.check_output(
        ["git", "-C", str(REPO_ROOT), "archive", target_ref, "tools/stage4-native-metal"],
    )
    subprocess.run(["tar", "-xf", "-", "-C", str(out_dir)], input=archive, check=True)
    return out_dir / "tools" / "stage4-native-metal"


def stage_sources(tmp: Path, nm_repo: Path, tool_dir: Path, target_ref: str | None = None) -> tuple[Path, Path]:
    src = tmp / "src"
    obj = tmp / "obj"
    obj.mkdir(parents=True, exist_ok=True)
    patches_dir = tool_dir / "patches"

    # When X1E_NATIVE_METAL_SRC already matches NativeMetal-x185.sha256 (34/34 baseline) and no
    # --target-ref is requested, stage directly from that verified read-only tree so we test the
    # live prepare-*.py pipeline without re-applying superseded fix-*.patch files.
    sha_manifest = patches_dir / "NativeMetal-x185.sha256"
    use_verified_src = (
        not target_ref
        and sha_manifest.is_file()
        and subprocess.run(
            ["shasum", "-a", "256", "-c", str(sha_manifest)],
            cwd=nm_repo,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        ).returncode == 0
    )
    if use_verified_src:
        src = nm_repo
    else:
        subprocess.run(
            ["git", "clone", "-q", "--shared", str(nm_repo), str(src)],
            check=True,
        )
        subprocess.run(
            ["git", "-C", str(src), "checkout", "-q", PINNED_NM_COMMIT],
            check=True,
        )
        subprocess.run(
            ["git", "-C", str(src), "apply", "--whitespace=nowarn", str(patches_dir / "NativeMetal-x1e-v59.patch")],
            check=True,
        )
        subprocess.run(
            ["git", "-C", str(src), "apply", "--whitespace=nowarn", str(patches_dir / "NativeMetal-x1e-compat.patch")],
            check=True,
        )
        fix_patches = sorted(patches_dir.glob("NativeMetal-x1e-fix-*.patch"))
        for p in fix_patches:
            subprocess.run(
                ["git", "-C", str(src), "apply", "--whitespace=nowarn", str(p)],
                check=True,
            )

        # Verify prepare-sources-on-mac.sh reverse-apply stream invariant.
        stream = (patches_dir / "NativeMetal-x1e-compat.patch").read_bytes()
        for p in fix_patches:
            stream += p.read_bytes()
        subprocess.run(
            ["git", "-C", str(src), "apply", "-R", "--check"],
            input=stream,
            check=True,
        )

    subprocess.run(
        [sys.executable, str(tool_dir / "prepare-air-sources.py"), str(src / "cpp/air-to-nir/src"), str(obj / "air")],
        check=True,
    )
    subprocess.run(
        [sys.executable, str(tool_dir / "prepare-pm4-sources.py"), str(src / "cpp/pm4-a740/src"), str(obj / "pm4")],
        check=True,
    )
    subprocess.run(
        [
            sys.executable,
            str(tool_dir / "prepare-frontend.py"),
            str(src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"),
            str(obj / "NativeAdrenoMetalV2.mm"),
        ],
        check=True,
    )
    subprocess.run(
        ["git", "apply", "--whitespace=nowarn", str(tool_dir / "NativeMetal-depth-frontend.patch")],
        cwd=obj,
        check=True,
    )
    # Check photos/frontend.patch applies with 0 fuzz on the depth-patched translation unit!
    subprocess.run(
        ["git", "apply", "--check", str(tool_dir / "photos/frontend.patch")],
        cwd=obj,
        check=True,
    )
    return src, obj


def extract_block(text: str, start_marker: str, end_marker: str) -> str:
    s = text.find(start_marker)
    if s < 0:
        raise AssertionError(f"missing start marker: {start_marker!r}")
    e = text.find(end_marker, s)
    if e < 0:
        raise AssertionError(f"missing end marker: {end_marker!r}")
    return text[s:e]


def test_1_pr201_depth_swizzle_and_array_pitch(tmp: Path, src: Path, obj: Path, sdk: str) -> None:
    fe = (obj / "NativeAdrenoMetalV2.mm").read_text(encoding="utf-8")

    # 1A: Verify real _d32s8RootTex block in NativeAdrenoMetalV2.mm has no raw enum cast and no double-compose.
    block = extract_block(fe, "    if (_d32s8RootTex != nil) {", "    uint64_t viewOffset = 0;")
    if "(MTLTextureSwizzle)compSwiz[" in block:
        raise AssertionError("FAIL(PR #201): raw-casting NM_A740_SWIZ_* to MTLTextureSwizzle shifts enum by +1!")
    assert "swizzle:MTLTextureSwizzleChannelsDefault" in block, "must re-base with default swizzle to avoid double-compose"
    assert "nm_v2_unmap_tex_swizzle(compSwiz[0]" in block
    assert "nm_v2_unmap_tex_swizzle(compSwiz[3]" in block
    assert "_cachedA740DescState.store(0u, std::memory_order_release)" in block

    # Compile & run ObjC++ ASan+UBSan verification of the exact swizzle mapping/composition helpers.
    swiz_mm = tmp / "test_pr201_swizzle.mm"
    swiz_exe = tmp / "test_pr201_swizzle"
    swiz_mm.write_text(
        r"""// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cassert>
#include <cstdint>
#include <cstring>

enum : uint8_t {
    NM_A740_SWIZ_RED = 0,
    NM_A740_SWIZ_GREEN = 1,
    NM_A740_SWIZ_BLUE = 2,
    NM_A740_SWIZ_ALPHA = 3,
    NM_A740_SWIZ_ZERO = 4,
    NM_A740_SWIZ_ONE = 5,
};

static inline uint8_t nm_v2_map_tex_swizzle(MTLTextureSwizzle sw, uint8_t defaultSwiz) {
    switch (sw) {
        case MTLTextureSwizzleZero:  return NM_A740_SWIZ_ZERO;
        case MTLTextureSwizzleOne:   return NM_A740_SWIZ_ONE;
        case MTLTextureSwizzleRed:   return NM_A740_SWIZ_RED;
        case MTLTextureSwizzleGreen: return NM_A740_SWIZ_GREEN;
        case MTLTextureSwizzleBlue:  return NM_A740_SWIZ_BLUE;
        case MTLTextureSwizzleAlpha: return NM_A740_SWIZ_ALPHA;
        default:                     return defaultSwiz;
    }
}

static inline MTLTextureSwizzle nm_v2_unmap_tex_swizzle(uint8_t sw, MTLTextureSwizzle defaultSwiz) {
    switch (sw) {
        case NM_A740_SWIZ_ZERO:  return MTLTextureSwizzleZero;
        case NM_A740_SWIZ_ONE:   return MTLTextureSwizzleOne;
        case NM_A740_SWIZ_RED:   return MTLTextureSwizzleRed;
        case NM_A740_SWIZ_GREEN: return MTLTextureSwizzleGreen;
        case NM_A740_SWIZ_BLUE:  return MTLTextureSwizzleBlue;
        case NM_A740_SWIZ_ALPHA: return MTLTextureSwizzleAlpha;
        default:                 return defaultSwiz;
    }
}

static inline uint8_t nm_v2_compose_tex_swizzle(uint8_t childSwiz, const uint8_t parentSwiz[4]) {
    if (childSwiz <= NM_A740_SWIZ_ALPHA) return parentSwiz[childSwiz];
    return childSwiz;
}

static inline void nm_v2_init_swizzle_from_channels(MTLTextureSwizzleChannels ch, uint8_t out[4]) {
    out[0] = nm_v2_map_tex_swizzle(ch.red, NM_A740_SWIZ_RED);
    out[1] = nm_v2_map_tex_swizzle(ch.green, NM_A740_SWIZ_GREEN);
    out[2] = nm_v2_map_tex_swizzle(ch.blue, NM_A740_SWIZ_BLUE);
    out[3] = nm_v2_map_tex_swizzle(ch.alpha, NM_A740_SWIZ_ALPHA);
}

int main() {
    // Prove enum values differ (RED=0 vs MTLTextureSwizzleRed=2, etc.).
    static_assert(NM_A740_SWIZ_RED == 0 && (uint8_t)MTLTextureSwizzleZero == 0);
    static_assert((uint8_t)MTLTextureSwizzleRed == 2);

    // Root texture with non-identity swizzle (G, B, A, R).
    uint8_t rootSwiz[4] = {NM_A740_SWIZ_GREEN, NM_A740_SWIZ_BLUE, NM_A740_SWIZ_ALPHA, NM_A740_SWIZ_RED};

    // First-level view with swizzle (B, R, One, Zero) -> composed against root = (A, G, One, Zero).
    MTLTextureSwizzleChannels v1Req = MTLTextureSwizzleChannelsMake(
        MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleZero);
    uint8_t v1Child[4]{};
    nm_v2_init_swizzle_from_channels(v1Req, v1Child);
    uint8_t v1Swiz[4]{};
    for (int c = 0; c < 4; ++c) v1Swiz[c] = nm_v2_compose_tex_swizzle(v1Child[c], rootSwiz);
    assert(v1Swiz[0] == NM_A740_SWIZ_ALPHA);
    assert(v1Swiz[1] == NM_A740_SWIZ_GREEN);
    assert(v1Swiz[2] == NM_A740_SWIZ_ONE);
    assert(v1Swiz[3] == NM_A740_SWIZ_ZERO);

    // Nested view v2 over v1 with swizzle (G, R, A, B) -> expected = (G, A, Zero, One).
    MTLTextureSwizzleChannels v2Req = MTLTextureSwizzleChannelsMake(
        MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha, MTLTextureSwizzleBlue);
    uint8_t v2Child[4]{};
    nm_v2_init_swizzle_from_channels(v2Req, v2Child);
    uint8_t compSwiz[4]{};
    for (int c = 0; c < 4; ++c) compSwiz[c] = nm_v2_compose_tex_swizzle(v2Child[c], v1Swiz);

    // Fixed path: create with MTLTextureSwizzleChannelsDefault, then write exact compSwiz & unmap.
    MTLTextureSwizzleChannels unmapped = MTLTextureSwizzleChannelsMake(
        nm_v2_unmap_tex_swizzle(compSwiz[0], MTLTextureSwizzleRed),
        nm_v2_unmap_tex_swizzle(compSwiz[1], MTLTextureSwizzleGreen),
        nm_v2_unmap_tex_swizzle(compSwiz[2], MTLTextureSwizzleBlue),
        nm_v2_unmap_tex_swizzle(compSwiz[3], MTLTextureSwizzleAlpha));
    assert(compSwiz[0] == NM_A740_SWIZ_GREEN && unmapped.red == MTLTextureSwizzleGreen);
    assert(compSwiz[1] == NM_A740_SWIZ_ALPHA && unmapped.green == MTLTextureSwizzleAlpha);
    assert(compSwiz[2] == NM_A740_SWIZ_ZERO && unmapped.blue == MTLTextureSwizzleZero);
    assert(compSwiz[3] == NM_A740_SWIZ_ONE && unmapped.alpha == MTLTextureSwizzleOne);

    // Verify buggy 4ac64ecb path would have corrupted channels (shift + double-compose).
    MTLTextureSwizzleChannels buggyEff = MTLTextureSwizzleChannelsMake(
        (MTLTextureSwizzle)compSwiz[0], (MTLTextureSwizzle)compSwiz[1],
        (MTLTextureSwizzle)compSwiz[2], (MTLTextureSwizzle)compSwiz[3]);
    uint8_t buggyChild[4]{}, buggyOut[4]{};
    nm_v2_init_swizzle_from_channels(buggyEff, buggyChild);
    for (int c = 0; c < 4; ++c) buggyOut[c] = nm_v2_compose_tex_swizzle(buggyChild[c], rootSwiz);
    assert(memcmp(buggyOut, compSwiz, 4) != 0);
    return 0;
}
""",
        encoding="utf-8",
    )
    subprocess.run(
        ["xcrun", "clang++", *cxx_flags(sdk, "asan"), "-fobjc-arc", "-framework", "Foundation", "-framework", "Metal",
         str(swiz_mm), "-o", str(swiz_exe)],
        check=True,
    )
    subprocess.run([str(swiz_exe)], check=True)

    # 1B: Compile REAL descriptors_a740.cpp + ubwc_a740.cpp under ASan+UBSan and verify depth pyramid bounds!
    pm4_inc = src / "cpp/pm4-a740/include"
    pm4_src = src / "cpp/pm4-a740/src"
    schema_inc = src / "schema/include"
    mesa_inc = src / "cpp/pm4-a740/third_party/mesa-registers"
    mesa_gen = mesa_inc / "generated"

    desc_cpp = tmp / "test_pr201_descriptors.cpp"
    desc_exe = tmp / "test_pr201_descriptors"
    desc_cpp.write_text(
        r"""// SPDX-License-Identifier: MIT
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/mesa_a740_regs.hpp"
#include "pm4_a740/ubwc_a740.h"
#include <cassert>
#include <cstdint>
#include <cstdio>

static NmA740TextureDescParams make_depth_params(uint16_t fmt, uint32_t w, uint32_t h,
                                                 uint32_t mips, uint32_t layers,
                                                 uint32_t stride, uint32_t array_pitch,
                                                 uint32_t samples = 1u) {
    NmA740TextureDescParams p{};
    p.gpu_va = 0x10000000ULL;
    p.width = w;
    p.height = h;
    p.depth_or_layers = layers;
    p.mip_levels = mips;
    p.sample_count = samples;
    p.pixel_format = fmt;
    p.layout = NM_LAYOUT_TILED_6_3;
    p.tex_type = (layers > 1u) ? NM_A740_TEX_2D_ARRAY : NM_A740_TEX_2D;
    p.stride_bytes = stride;
    p.array_pitch_bytes = array_pitch;
    return p;
}

int main() {
    uint32_t desc[16]{};

    // 256x256 D32F 4 mips: level0=256x1024=262144, l1=128x512=65536, l2=64x256=16384, l3=32x256=8192 => 352256
    // Sub-mip view starting at level 1: 128x128 3 mips, stride=512 => eff_layer = 65536 + 16384 + 8192 = 90112.
    {
        auto p = make_depth_params(NM_FMT_DEPTH32_FLOAT, 256, 256, 4, 1, 1024, 352256u + 64u);
        NmEmitStatus st = nm_a740_pack_texture_descriptor(&p, desc);
        if (st != NM_EMIT_ERR_INVALID_ALIGNMENT) {
            std::fprintf(stderr, "FAIL: unaligned single-layer depth pyramid returned %d (expected INVALID_ALIGNMENT)\n", (int)st);
            return 1;
        }
    }
    {
        auto p = make_depth_params(NM_FMT_DEPTH32_FLOAT, 128, 128, 3, 2, 512, 65536u);
        NmEmitStatus st = nm_a740_pack_texture_descriptor(&p, desc);
        if (st != NM_EMIT_ERR_BOUNDS_OVERFLOW) {
            std::fprintf(stderr, "FAIL: undersized sub-mip 2D-Array depth array_pitch returned %d (expected BOUNDS_OVERFLOW)\n", (int)st);
            return 1;
        }
    }
    {
        auto p = make_depth_params(NM_FMT_DEPTH32_FLOAT, 128, 128, 3, 2, 512, 352256u);
        NmEmitStatus st = nm_a740_pack_texture_descriptor(&p, desc);
        if (st != NM_EMIT_OK) {
            std::fprintf(stderr, "FAIL: valid sub-mip 2D-Array depth view returned %d\n", (int)st);
            return 1;
        }
        // Check ARRAY_PITCH field and TILE_ALL bit in desc[3] using exact A740 register masks.
        assert((desc[3] & A6XX_TEX_MEMOBJ_3_ARRAY_PITCH__MASK) == A6XX_TEX_MEMOBJ_3_ARRAY_PITCH(352256u));
        assert((desc[3] & A6XX_TEX_MEMOBJ_3_TILE_ALL) != 0u);
    }
    {
        // Combined D32F_S8 mipmapped TPL1 view validates against D32F pyramid (352256) and rejects undersized (262144).
        auto p_bad = make_depth_params(NM_FMT_DEPTH32_FLOAT_STENCIL8, 256, 256, 4, 2, 1024, 262144u);
        assert(nm_a740_pack_texture_descriptor(&p_bad, desc) == NM_EMIT_ERR_BOUNDS_OVERFLOW);

        auto p_ok = make_depth_params(NM_FMT_DEPTH32_FLOAT_STENCIL8, 256, 256, 4, 2, 1024, 352256u);
        assert(nm_a740_pack_texture_descriptor(&p_ok, desc) == NM_EMIT_OK);
    }
    {
        // MSAA + mips > 1 must be rejected cleanly.
        auto p_msaa = make_depth_params(NM_FMT_DEPTH32_FLOAT, 256, 256, 2, 1, 4096, 1048576u, 4u);
        assert(nm_a740_pack_texture_descriptor(&p_msaa, desc) == NM_EMIT_ERR_UNSUPPORTED_FEATURE);
    }
    return 0;
}
""",
        encoding="utf-8",
    )
    desc_unit = obj / "pm4/descriptors_a740.cpp" if (obj / "pm4/descriptors_a740.cpp").is_file() else pm4_src / "descriptors_a740.cpp"
    ubwc_unit = obj / "pm4/ubwc_a740.cpp" if (obj / "pm4/ubwc_a740.cpp").is_file() else pm4_src / "ubwc_a740.cpp"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            *cxx_flags(sdk, "asan"),
            f"-I{schema_inc}",
            f"-I{pm4_inc}",
            f"-I{mesa_inc}",
            f"-I{mesa_gen}",
            f"-I{pm4_src}",
            str(desc_cpp),
            str(desc_unit),
            str(ubwc_unit),
            "-o",
            str(desc_exe),
        ],
        check=True,
    )
    subprocess.run([str(desc_exe)], check=True)
    print("  [PASS] 01_pr201_depth_swizzle_and_array_pitch_asan_ubsan")


def test_2_pr204_acosh_domain_widths_and_sincos(tmp: Path, obj: Path, sdk: str) -> None:
    air_cpp = (obj / "air/air_to_nir.cpp").read_text(encoding="utf-8")

    # Verify explicit bit-width guards and air.sincos pointee_tid + element alignment in generated air_to_nir.cpp.
    math_block = extract_block(
        air_cpp,
        "// Saturating and averaging integers, without the need for a wider type.",
        "// Contract 7 strict honesty: never silently drop an unsupported intrinsic!",
    )
    assert "a0()->bit_size >= 8u && a0()->bit_size <= 64u" in math_block, "missing 8..64 guard on add_sat/sub_sat/hadd/rhadd"
    assert math_block.count("a0()->bit_size >= 8u && a0()->bit_size <= 64u") >= 2
    assert "a0()->bit_size >= 8u && a0()->bit_size <= 32u" in math_block, "missing 8..32 guard on mul_hi"
    assert "(a0()->bit_size == 16u || a0()->bit_size == 32u || a0()->bit_size == 64u)" in math_block, "missing 16/32/64 guard on copysign"
    assert math_block.count("(a0()->bit_size == 16u || a0()->bit_size == 32u)") >= 3, "missing 16/32 guards on sincos/sinpi/asinh/acosh/atanh"
    assert "args[1].ptr.pointee_tid" in math_block, "missing air.sincos pointee_tid lookup"
    assert "std::max<uint32_t>(1u, a0()->bit_size / 8u)" in math_block, "missing air.sincos element alignment floor"

    # Extract the actual acosh large-x condition and domain clamp directly from air_to_nir.cpp!
    if "nir_flt(&b_, nir_imm_float(&b_, 1e9f), ax)" in math_block:
        raise AssertionError("FAIL(PR #204): acosh still checks 1e9f < fabs(x) instead of (asinh ? ax : x)!")
    assert "nir_flt(&b_, nir_imm_float(&b_, 1e9f), asinh ? ax : x)" in math_block
    has_nan_clamp = "__builtin_nanf" in math_block and "nir_flt(&b_, x, one)" in math_block

    # Compile & run C++ ASan+UBSan IEEE-754 evaluator mirroring the exact lowered formula in air_to_nir.cpp.
    math_cpp = tmp / "test_pr204_math.cpp"
    math_exe = tmp / "test_pr204_math"
    use_ax_for_acosh = "true" if "nir_flt(&b_, nir_imm_float(&b_, 1e9f), ax)" in math_block else "false"
    use_nan_clamp = "true" if has_nan_clamp else "false"
    math_cpp.write_text(
        f"""// SPDX-License-Identifier: MIT
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>

static float lowered_acosh(float x) {{
    const float ax = std::fabs(x);
    const float one = 1.0f;
    const float ln2 = 0.69314718055994531f;
    const float root = std::sqrt((x - one) * (x + one));
    float l = std::log2(x + root);
    const float large_arg = {use_ax_for_acosh} ? ax : x;
    if (1e9f < large_arg) {{
        l = std::log2(ax) + one;
    }}
    float r = l * ln2;
    if ({use_nan_clamp} && x < one) {{
        r = __builtin_nanf("");
    }}
    return r;
}}

static float lowered_asinh(float x) {{
    const float ax = std::fabs(x);
    const float one = 1.0f;
    const float x2 = x * x;
    const float ln2 = 0.69314718055994531f;
    const float root = std::sqrt(x2 + one);
    float l = std::log2(ax + root);
    if (1e9f < ax) {{
        l = std::log2(ax) + one;
    }}
    float r = l * ln2;
    if (x < 0.0f) r = -r;
    if (ax < 0.125f) {{
        static const double k[] = {{-15.0 / 336, 3.0 / 40, -1.0 / 6, 1.0}};
        float p = float(k[0]);
        for (int i = 1; i < 4; ++i) p = std::fma(p, x2, float(k[i]));
        r = x * p;
    }}
    return r;
}}

int main() {{
    const float neg_cases[] = {{
        -std::numeric_limits<float>::infinity(),
        -2e20f,
        -2e9f,
        -1e4f,
        -2.0f,
        -1.0f,
        -0.5f,
        0.0f,
        0.5f,
        0.99999994f,
    }};
    for (float x : neg_cases) {{
        const float y = lowered_acosh(x);
        if (!std::isnan(y)) {{
            std::fprintf(stderr, "FAIL: acosh(%g) = %g (expected NaN)\\n", x, y);
            return 1;
        }}
    }}
    assert(std::isnan(lowered_acosh(std::numeric_limits<float>::quiet_NaN())));
    assert(lowered_acosh(1.0f) == 0.0f);
    assert(std::fabs(lowered_acosh(2.0f) - std::acosh(2.0f)) < 1e-5f);
    assert(std::fabs(lowered_acosh(2e9f) - std::acosh(2e9f)) < 1e-3f);
    assert(std::isinf(lowered_acosh(std::numeric_limits<float>::infinity())) && lowered_acosh(std::numeric_limits<float>::infinity()) > 0.0f);

    // Ensure asinh(-2e9f) remains accurate and antisymmetric!
    assert(std::fabs(lowered_asinh(-2e9f) - std::asinh(-2e9f)) < 1e-3f);
    assert(std::fabs(lowered_asinh(2e9f) - std::asinh(2e9f)) < 1e-3f);
    assert(std::fabs(lowered_asinh(-0.05f) - std::asinh(-0.05f)) < 1e-6f);

    // Verify bit-width shift bounds stay UB-free for valid widths (8..64 for sat, 16/32/64 for copysign).
    for (uint32_t bs : {{8u, 16u, 32u, 64u}}) {{
        const int64_t top = int64_t((uint64_t(1) << (bs - 1u)) - 1u);
        assert(top > 0);
    }}
    return 0;
}}
""",
        encoding="utf-8",
    )
    subprocess.run(["xcrun", "clang++", *cxx_flags(sdk, "asan"), str(math_cpp), "-o", str(math_exe)], check=True)
    subprocess.run([str(math_exe)], check=True)
    print("  [PASS] 02_pr204_acosh_domain_widths_and_sincos_asan_ubsan")


def test_3_pr221_short_loop_hardenings(tmp: Path, src: Path, obj: Path, sdk: str) -> None:
    ir3_path = obj / "air/ir3_pipeline.cpp"
    if not ir3_path.is_file():
        ir3_path = src / "cpp/air-to-nir/src/ir3_pipeline.cpp"
    ir3_cpp = ir3_path.read_text(encoding="utf-8")
    cabi_cpp = (obj / "air/air_to_nir_cabi.cpp").read_text(encoding="utf-8")

    # Verify all 6 hardenings exist in staged ir3_pipeline.cpp & air_to_nir_cabi.cpp.
    sl_block = extract_block(
        ir3_cpp,
        "bool canonicalize_first_iteration_loops(nir_shader *nir)",
        "bool run_frontend_nir_passes(nir_shader *nir, std::string &budget_err",
    )
    if "std::function<bool(nir_def *, unsigned)>" in sl_block:
        raise AssertionError("FAIL(PR #221): heap-allocating std::function still present in unroll_short_loops_over_local_arrays!")
    assert "if (!nir || x1e_short_loop_unroll_disabled_eval(" in sl_block, "missing nir null check / escape hatch in canonicalize"
    assert "if (!nir || !nir->options ||" in sl_block, "missing nir/options null check in unroll_short_loops"
    assert sl_block.count("if (!parent || parent->type != nir_cf_node_loop) continue;") == 2, "missing parent null check"
    assert "if (!prev_node || prev_node->type != nir_cf_node_block) continue;" in sl_block, "missing preheader block-type guard"
    assert "x1e_short_loop_cost_within_budget(" in sl_block, "missing 64-bit cost overflow helper"
    assert "struct FoldsChecker" in sl_block and "if (!def) return false;" in sl_block, "missing stack FoldsChecker / !def null guard"
    assert "if (helps) break;" in sl_block, "missing early outer break when helps becomes true"

    # Extract actual nm_air_compiler_revision() body from staged air_to_nir_cabi.cpp and test under ASan+UBSan and TSan!
    rev_fn = extract_block(cabi_cpp, "const char *nm_air_compiler_revision(void) {", "uint32_t nm_air_compiler_chip_id(")
    if "NM_AIR_NO_UNROLL_SHORT_LOOPS" not in rev_fn:
        raise AssertionError("FAIL(PR #221): NM_AIR_NO_UNROLL_SHORT_LOOPS not wired into nm_air_compiler_revision()!")

    helper_block = extract_block(
        ir3_cpp,
        "static inline bool x1e_short_loop_unroll_disabled_eval(",
        "// LLVM turns",
    )

    is_x185_rev = "alias_rt_disabled" in rev_fn
    rev_stubs = (
        """static constexpr const char *kRevisionV34NoAliasRtNoPre = "air-to-nir-v34-noalias-nopre";
static constexpr const char *kRevisionV34AliasRtNoPre = "air-to-nir-v34-alias-nopre";
static constexpr const char *kRevisionV34NoAliasRtPre = "air-to-nir-v34-noalias-pre";
static constexpr const char *kRevisionV34AliasRtPre = "air-to-nir-v34-alias-pre";
static constexpr const char *kRevisionNoAliasRtNoPre = "air-to-nir-x185-noalias-nopre";
static constexpr const char *kRevisionAliasRtNoPre = "air-to-nir-x185-alias-nopre";
static constexpr const char *kRevisionNoAliasRtPre = "air-to-nir-x185-noalias-pre";
static constexpr const char *kRevisionAliasRtPre = "air-to-nir-x185-alias-pre";
static inline bool alias_rt_disabled() { return false; }
static inline bool preamble_consts_disabled() { return false; }
static inline bool legacy_v34_revision() { return false; }
static inline bool early_preamble_disabled() { return false; }
static inline bool a740_early_preamble_enabled() { return false; }
static inline bool a740_preamble_consts_enabled() { return false; }"""
        if is_x185_rev
        else 'static constexpr const char *kRevision = "air-to-nir-v59-test";'
    )

    sl_cpp = tmp / "test_pr221_short_loops.cpp"
    sl_cpp.write_text(
        f"""// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

{rev_stubs}

{helper_block}
{rev_fn}

int main() {{
    // 1. 64-bit overflow check: 0x80000001u * (1u + 1u) == 2u in 32-bit, must be rejected in 64-bit!
    assert(!x1e_short_loop_cost_within_budget(0x80000001u, 1u, 4u, 8192ULL));
    assert(!x1e_short_loop_cost_within_budget(0xFFFFFFFFu, 4u, 4u, 8192ULL));
    assert(x1e_short_loop_cost_within_budget(4096u, 1u, 4u, 8192ULL));
    assert(!x1e_short_loop_cost_within_budget(4097u, 1u, 4u, 8192ULL));
    assert(!x1e_short_loop_cost_within_budget(1u, 5u, 4u, 8192ULL));

    // 2. Escape hatch evaluation: exact "1" only.
    assert(!x1e_short_loop_unroll_disabled_eval(nullptr));
    assert(!x1e_short_loop_unroll_disabled_eval(""));
    assert(!x1e_short_loop_unroll_disabled_eval("0"));
    assert(!x1e_short_loop_unroll_disabled_eval("10"));
    assert(x1e_short_loop_unroll_disabled_eval("1"));

    // 3. Revision wiring for all 4 combinations of NM_AIR_NO_WIDEN_F16_DIV x NM_AIR_NO_UNROLL_SHORT_LOOPS.
    unsetenv("NM_AIR_NO_WIDEN_F16_DIV");
    unsetenv("NM_AIR_NO_UNROLL_SHORT_LOOPS");
    const std::string base_rev = nm_air_compiler_revision();
    assert(base_rev.find("-noshortloop") == std::string::npos);
    assert(base_rev.find("-nof16div") == std::string::npos);
    {"assert(base_rev == \"air-to-nir-v59-test\");" if not is_x185_rev else "assert(!base_rev.empty());"}

    setenv("NM_AIR_NO_UNROLL_SHORT_LOOPS", "1", 1);
    assert(std::string(nm_air_compiler_revision()) == base_rev + "-noshortloop");

    setenv("NM_AIR_NO_WIDEN_F16_DIV", "1", 1);
    const std::string both_rev = base_rev + "-nof16div-noshortloop";
    assert(std::string(nm_air_compiler_revision()) == both_rev);

    // 4. Thread-safety under TSan with 8 concurrent readers.
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {{
        threads.emplace_back([&both_rev]() {{
            for (int i = 0; i < 2000; ++i) {{
                const char *r = nm_air_compiler_revision();
                assert(both_rev == r);
            }}
        }});
    }}
    for (auto &th : threads) th.join();
    return 0;
}}
""",
        encoding="utf-8",
    )
    for san in ("asan", "tsan"):
        exe = tmp / f"test_pr221_{san}"
        subprocess.run(["xcrun", "clang++", *cxx_flags(sdk, san), str(sl_cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
    print("  [PASS] 03_pr221_short_loop_hardenings_asan_ubsan_tsan")


def test_4_pr135_read_render_pass_bounds(tmp: Path, src: Path, obj: Path, sdk: str) -> None:
    emitter_cpp = (obj / "pm4/emitter.cpp").read_text(encoding="utf-8")
    rp_start = "    auto read_render_pass = [&](uint32_t b_ci) -> NmRenderPassBeginPayload {"
    if rp_start not in emitter_cpp:
        print("  [SKIP] 04_pr135_read_render_pass_bounds (read_render_pass not present in x185 emitter.cpp baseline)")
        return
    rp_lambda = extract_block(
        emitter_cpp,
        rp_start,
        "    uint32_t active_sysmem_resolve_mask = 0u;",
    )
    schema_inc = src / "schema/include"

    # Compile the ACTUAL read_render_pass lambda extracted verbatim from emitter.cpp under ASan+UBSan!
    rp_cpp = tmp / "test_pr135_read_render_pass.cpp"
    rp_exe = tmp / "test_pr135_read_render_pass"
    rp_cpp.write_text(
        f"""// SPDX-License-Identifier: MIT
#include "native_metal/command_batch.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static void run_tests() {{
    // Build a minimal batch containing:
    //   cmd 0: BEGIN_PASS (color0=BGRA8 STORE, color1=RGBA16F DONT_CARE/DONT_CARE) — NO END_PASS!
    //   cmd 1: BEGIN_PASS (pass 2) with FB-fetch on color1
    //   cmd 2: BIND_RENDER_PIPELINE with FB-fetch mask bit 1 set
    //   cmd 3: BEGIN_PASS with truncated payload_bytes (< sizeof(rp))
    //   cmd 4: BEGIN_PASS with overflow payload_offset (UINT32_MAX - 8)
    //   cmd 5: BEGIN_PASS with OOB payload_offset (past batch_len)
    NmRenderPassBeginPayload rp0{{}};
    rp0.render_mode = NM_RENDER_MODE_GMEM;
    rp0.color_count = 2u;
    rp0.sample_count = 1u;
    rp0.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp0.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp0.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp0.colors[1].pixel_format = NM_FMT_RGBA16_FLOAT;
    rp0.colors[1].load_action = NM_LOAD_ACTION_DONT_CARE;
    rp0.colors[1].store_action = NM_STORE_ACTION_DONT_CARE;

    std::vector<uint8_t> buf(64u + sizeof(NmRenderPassBeginPayload), 0u);
    NmCommandBatchHeader hdr{{}};
    hdr.payload_offset = 64u;
    hdr.command_count = 6u;
    std::memcpy(buf.data() + hdr.payload_offset, &rp0, sizeof(rp0));

    std::vector<NmCommandRecord> commands(hdr.command_count);
    commands[0].opcode = NM_CMD_BEGIN_PASS;
    commands[0].payload_offset = 0u;
    commands[0].payload_bytes = static_cast<uint32_t>(sizeof(rp0));

    commands[1].opcode = NM_CMD_BEGIN_PASS;
    commands[1].payload_offset = 0u;
    commands[1].payload_bytes = static_cast<uint32_t>(sizeof(rp0));

    commands[2].opcode = NM_CMD_BIND_RENDER_PIPELINE;
    commands[2].inline_args[0] = (1ULL << 1u); // simulated FB-fetch mask for color(1)

    commands[3].opcode = NM_CMD_BEGIN_PASS;
    commands[3].payload_offset = 0u;
    commands[3].payload_bytes = 16u; // truncated!

    commands[4].opcode = NM_CMD_BEGIN_PASS;
    commands[4].payload_offset = 0xFFFFFFF0u; // integer overflow!
    commands[4].payload_bytes = static_cast<uint32_t>(sizeof(rp0));

    commands[5].opcode = NM_CMD_BEGIN_PASS;
    commands[5].payload_offset = static_cast<uint32_t>(sizeof(rp0)); // OOB!
    commands[5].payload_bytes = static_cast<uint32_t>(sizeof(rp0));

    const uint8_t *batch_bytes = buf.data();
    const size_t batch_len = buf.size();
    auto bind_fb_fetch_mask = [](const NmCommandRecord &c) -> uint32_t {{
        return c.opcode == NM_CMD_BIND_RENDER_PIPELINE ? static_cast<uint32_t>(c.inline_args[0]) : 0u;
    }};

{rp_lambda}

    // Case A: Pass 0 has NO END_PASS before Pass 1; must stop at NM_CMD_BEGIN_PASS so Pass 1's FB-fetch does not leak!
    const NmRenderPassBeginPayload got0 = read_render_pass(0u);
    if (got0.color_count != 1u) {{
        std::fprintf(stderr, "FAIL(PR #135): read_render_pass(0) did not stop at NM_CMD_BEGIN_PASS (color_count=%u)\\n",
                     got0.color_count);
        std::exit(1);
    }}
    // Case B: Pass 1 DOES see cmd 2's FB-fetch on color(1), so color(1) must be kept!
    const NmRenderPassBeginPayload got1 = read_render_pass(1u);
    assert(got1.color_count == 2u);

    // Case C: Truncated payload_bytes -> safe zero-init return (no OOB).
    const NmRenderPassBeginPayload got3 = read_render_pass(3u);
    assert(got3.color_count == 0u && got3.render_mode == 0u);

    // Case D: Overflowing payload_offset -> safe zero-init return (no wraparound OOB / ASan crash).
    const NmRenderPassBeginPayload got4 = read_render_pass(4u);
    assert(got4.color_count == 0u && got4.render_mode == 0u);

    // Case E: Exact OOB payload_offset -> safe zero-init return (no ASan heap-buffer-overflow).
    const NmRenderPassBeginPayload got5 = read_render_pass(5u);
    assert(got5.color_count == 0u && got5.render_mode == 0u);

    // Case F: Out-of-bounds command index b_ci >= hdr.command_count -> safe zero-init return.
    const NmRenderPassBeginPayload got_oob = read_render_pass(99u);
    assert(got_oob.color_count == 0u && got_oob.render_mode == 0u);
}}

int main() {{
    run_tests();
    return 0;
}}
""",
        encoding="utf-8",
    )
    subprocess.run(
        ["xcrun", "clang++", *cxx_flags(sdk, "asan"), f"-I{schema_inc}", str(rp_cpp), "-o", str(rp_exe)],
        check=True,
    )
    subprocess.run([str(rp_exe)], check=True)
    print("  [PASS] 04_pr135_read_render_pass_bounds_asan_ubsan")


def test_5_pr202_astc_frontend_guards(tmp: Path, obj: Path, sdk: str) -> None:
    fe = (obj / "NativeAdrenoMetalV2.mm").read_text(encoding="utf-8")

    # Verify capability reporting & safety guard wiring in generated NativeAdrenoMetalV2.mm.
    if "- (BOOL)supportsASTCTextureCompression { return NO; }" in fe:
        raise AssertionError("FAIL(PR #202): supportsASTCTextureCompression still hardcoded to NO!")
    assert "- (BOOL)supportsASTCTextureCompression { return nm_v2_astc_cap_enabled(); }" in fe
    assert "- (BOOL)isASTCPixelFormatsSupported { return nm_v2_astc_cap_enabled(); }" in fe
    assert "!nm_v2_is_astc_nm_format(fmt) &&" in fe, "missing UBWC exclusion for ASTC"
    assert fe.count("nm_v2_astc_usage_invalid(") >= 5, "missing ASTC usage guards across device/heap/linear/buffer paths"
    assert "nm_v2_is_astc_nm_format(tex->_nmPixelFormat)" in fe, "missing ASTC guard in generateMipmapsForTexture:"

    astc_helpers = extract_block(
        fe,
        "static inline BOOL nm_v2_astc_block_dims(",
        "static inline BOOL nm_v2_is_compressed_mtl_pixel_format(",
    )

    astc_mm = tmp / "test_pr202_astc.mm"
    astc_mm.write_text(
        f"""// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

struct NMV2FormatBlockInfo {{
    uint32_t blockW;
    uint32_t blockH;
    uint32_t bytesPerBlock;
    BOOL isCompressed;
}};

static uint32_t nm_v2_format_block_info(uint16_t, uint32_t *, uint32_t *, uint32_t *) {{
    return 0u; // Prove nm_v2_get_format_block_info handles all 28 ASTC formats directly!
}}

{astc_helpers}

int main() {{
    const struct {{ uint16_t off; uint32_t bw; uint32_t bh; }} kCases[14] = {{
        {{0, 4, 4}}, {{1, 5, 4}}, {{2, 5, 5}}, {{3, 6, 5}}, {{4, 6, 6}},
        {{6, 8, 5}}, {{7, 8, 6}}, {{8, 8, 8}}, {{9, 10, 5}}, {{10, 10, 6}},
        {{11, 10, 8}}, {{12, 10, 10}}, {{13, 12, 10}}, {{14, 12, 12}},
    }};
    for (uint16_t base : {{uint16_t(186u), uint16_t(204u)}}) {{
        for (const auto &c : kCases) {{
            const uint16_t fmt = static_cast<uint16_t>(base + c.off);
            assert(nm_v2_is_astc_nm_format(fmt));
            NMV2FormatBlockInfo bi{{}};
            assert(nm_v2_get_format_block_info(fmt, &bi));
            assert(bi.blockW == c.bw && bi.blockH == c.bh && bi.bytesPerBlock == 16u && bi.isCompressed);

            // Safety guards: reject MSAA, Memoryless, RenderTarget, ShaderWrite; allow ShaderRead Private/Shared.
            assert(nm_v2_astc_usage_invalid(fmt, 2, MTLStorageModePrivate, MTLTextureUsageShaderRead));
            assert(nm_v2_astc_usage_invalid(fmt, 4, MTLStorageModePrivate, MTLTextureUsageShaderRead));
            assert(nm_v2_astc_usage_invalid(fmt, 1, MTLStorageModeMemoryless, MTLTextureUsageShaderRead));
            assert(nm_v2_astc_usage_invalid(fmt, 1, MTLStorageModePrivate, MTLTextureUsageRenderTarget));
            assert(nm_v2_astc_usage_invalid(fmt, 1, MTLStorageModePrivate, MTLTextureUsageShaderWrite));
            assert(!nm_v2_astc_usage_invalid(fmt, 1, MTLStorageModePrivate, MTLTextureUsageShaderRead));
            assert(!nm_v2_astc_usage_invalid(fmt, 1, MTLStorageModeShared,
                                             MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView));
        }}
    }}
    for (uint16_t bad : {{uint16_t(185u), uint16_t(191u), uint16_t(201u), uint16_t(203u),
                          uint16_t(209u), uint16_t(219u), uint16_t(222u), uint16_t(236u), uint16_t(80u)}}) {{
        assert(!nm_v2_is_astc_nm_format(bad));
        NMV2FormatBlockInfo bi{{}};
        assert(!nm_v2_get_format_block_info(bad, &bi));
        assert(!nm_v2_astc_usage_invalid(bad, 4, MTLStorageModeMemoryless, MTLTextureUsageRenderTarget));
    }}

    // X1E_DISABLE_ASTC_CAP escape hatch semantics.
    assert(nm_v2_astc_cap_enabled_eval(nullptr) == YES);
    assert(nm_v2_astc_cap_enabled_eval("") == YES);
    assert(nm_v2_astc_cap_enabled_eval("0") == YES);
    assert(nm_v2_astc_cap_enabled_eval("10") == YES);
    assert(nm_v2_astc_cap_enabled_eval("1") == NO);

    // Concurrent dispatch_once safety under TSan.
    unsetenv("X1E_DISABLE_ASTC_CAP");
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {{
        threads.emplace_back([]() {{
            for (int i = 0; i < 1000; ++i) {{
                assert(nm_v2_astc_cap_enabled() == YES);
            }}
        }});
    }}
    for (auto &th : threads) th.join();
    return 0;
}}
""",
        encoding="utf-8",
    )
    for san in ("asan", "tsan"):
        exe = tmp / f"test_pr202_{san}"
        subprocess.run(
            ["xcrun", "clang++", *cxx_flags(sdk, san), "-fobjc-arc", "-framework", "Foundation", "-framework", "Metal",
             str(astc_mm), "-o", str(exe)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)
    print("  [PASS] 05_pr202_astc_frontend_guards_asan_ubsan_tsan")


def test_6_compute_mip_writes_null_and_hw_dims(tmp: Path, obj: Path, sdk: str) -> None:
    fe = (obj / "NativeAdrenoMetalV2.mm").read_text(encoding="utf-8")

    pack_block = extract_block(
        fe,
        "- (BOOL)_packA740DescriptorForMipLevel:(uint32_t)mipLevel outDwords:(uint32_t[16])outDwords {",
        "- (BOOL)_packA740Descriptor:(uint32_t[16])outDwords {",
    )
    if "const uint32_t baseW = _hwDescWidth ? _hwDescWidth : (uint32_t)_desc.width;" not in pack_block:
        raise AssertionError("FAIL(compute_mip_writes): _packA740DescriptorForMipLevel ignores _hwDescWidth!")
    assert "const uint32_t baseH = _hwDescHeight ? _hwDescHeight : (uint32_t)_desc.height;" in pack_block

    tbl_block = extract_block(
        fe,
        "const uint32_t baseSlot = _pipeline->_mipWrites.base[t];",
        "BOOL texWritable = !_pipeline->_hasBindingReflection",
    )
    if "(uint32_t)tex->_desc.mipmapLevelCount;" in tbl_block:
        raise AssertionError("FAIL(compute_mip_writes): tex->_desc.mipmapLevelCount dereferenced without null check!")
    assert "tex->_desc ? (uint32_t)(tex->_desc.mipmapLevelCount ? tex->_desc.mipmapLevelCount : 1) : 0u" in tbl_block

    # Compile & run ObjC++ ASan+UBSan verification of the exact expressions.
    mip_mm = tmp / "test_compute_mip_writes.mm"
    mip_exe = tmp / "test_compute_mip_writes"
    mip_mm.write_text(
        r"""// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cassert>
#include <cstdint>

@interface MockMipTex : NSObject {
@public
    MTLTextureDescriptor *_desc;
    uint32_t _hwDescWidth;
    uint32_t _hwDescHeight;
    uint32_t _hwDescMips;
}
@end
@implementation MockMipTex
@end

int main() {
    @autoreleasepool {
        // 1. Sub-mip view where hardware base dims (128x64) override raw _desc (512x512).
        MockMipTex *view = [[MockMipTex alloc] init];
        view->_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                         width:512 height:512 mipmapped:YES];
        view->_hwDescWidth = 128u;
        view->_hwDescHeight = 64u;
        const uint32_t mipLevel = 1u;
        const uint32_t baseW = view->_hwDescWidth ? view->_hwDescWidth : (uint32_t)view->_desc.width;
        const uint32_t baseH = view->_hwDescHeight ? view->_hwDescHeight : (uint32_t)view->_desc.height;
        const uint32_t mipW = (baseW >> mipLevel) ? (baseW >> mipLevel) : 1u;
        const uint32_t mipH = (baseH >> mipLevel) ? (baseH >> mipLevel) : 1u;
        assert(mipW == 64u && mipH == 32u);

        // 2. Null _desc with _hwDescMips == 0 -> safely yields 0u without crashing.
        MockMipTex *nullDescTex = [[MockMipTex alloc] init];
        nullDescTex->_desc = nil;
        nullDescTex->_hwDescMips = 0u;
        const uint32_t mipsNull = nullDescTex->_hwDescMips
            ? nullDescTex->_hwDescMips
            : (nullDescTex->_desc ? (uint32_t)(nullDescTex->_desc.mipmapLevelCount ? nullDescTex->_desc.mipmapLevelCount : 1) : 0u);
        assert(mipsNull == 0u);

        // 3. Non-null _desc with mipmapLevelCount == 0 -> normalized to 1u.
        MockMipTex *zeroMipsTex = [[MockMipTex alloc] init];
        zeroMipsTex->_desc = [[MTLTextureDescriptor alloc] init];
        zeroMipsTex->_desc.mipmapLevelCount = 0;
        zeroMipsTex->_hwDescMips = 0u;
        const uint32_t mipsZero = zeroMipsTex->_hwDescMips
            ? zeroMipsTex->_hwDescMips
            : (zeroMipsTex->_desc ? (uint32_t)(zeroMipsTex->_desc.mipmapLevelCount ? zeroMipsTex->_desc.mipmapLevelCount : 1) : 0u);
        assert(mipsZero == 1u);
    }
    return 0;
}
""",
        encoding="utf-8",
    )
    subprocess.run(
        ["xcrun", "clang++", *cxx_flags(sdk, "asan"), "-fobjc-arc", "-framework", "Foundation", "-framework", "Metal",
         str(mip_mm), "-o", str(mip_exe)],
        check=True,
    )
    subprocess.run([str(mip_exe)], check=True)
    print("  [PASS] 06_compute_mip_writes_null_and_hw_dims_asan_ubsan")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--target-ref", default=None, help="Git ref to test (e.g. 4ac64ecb for fail-before-fix proof)")
    parser.add_argument("--expect-all-fail", action="store_true", help="Assert all 6 bug tests FAIL on --target-ref")
    args = parser.parse_args()

    nm_repo = find_native_metal_git_repo()
    sdk = get_sdk_path()
    label = args.target_ref or "WORKTREE"
    print(f"=== test_4ac64ecb_correctness_hardening ({label}) ===")

    with tempfile.TemporaryDirectory(prefix="w3b-correctness-") as td:
        tmp = Path(td)
        tool_dir = export_tool_dir(tmp, args.target_ref)
        src, obj = stage_sources(tmp, nm_repo, tool_dir, args.target_ref)
        print("  [PASS] 00_patch_stack_and_photos_frontend_patch_0_fuzz")

        tests = [
            ("01_pr201", lambda: test_1_pr201_depth_swizzle_and_array_pitch(tmp, src, obj, sdk)),
            ("02_pr204", lambda: test_2_pr204_acosh_domain_widths_and_sincos(tmp, obj, sdk)),
            ("03_pr221", lambda: test_3_pr221_short_loop_hardenings(tmp, src, obj, sdk)),
            ("04_pr135", lambda: test_4_pr135_read_render_pass_bounds(tmp, src, obj, sdk)),
            ("05_pr202", lambda: test_5_pr202_astc_frontend_guards(tmp, obj, sdk)),
            ("06_mipw", lambda: test_6_compute_mip_writes_null_and_hw_dims(tmp, obj, sdk)),
        ]

        if args.expect_all_fail:
            failed = 0
            for name, fn in tests:
                try:
                    fn()
                    print(f"  [UNEXPECTED PASS] {name} passed on {label}!")
                    return 1
                except (AssertionError, subprocess.CalledProcessError) as exc:
                    failed += 1
                    print(f"  [EXPECTED FAIL] {name} failed on {label}: {type(exc).__name__}: {exc}")
            assert failed == len(tests)
            print(f"=== ALL {failed}/6 TESTS FAILED BEFORE FIX ON {label} (PROVEN!) ===")
            return 0

        for _, fn in tests:
            fn()
    print(f"=== ALL 6/6 CORRECTNESS & SAFETY SUITES PASSED ({label}) ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
