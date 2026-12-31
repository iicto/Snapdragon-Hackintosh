#!/usr/bin/env python3
"""Host ASan+UBSan, TSan, and Rust cargo test suite for:
  - Native O(1) IOSurface index (`NMV2IoSurfaceIndex`: open-addressing ID hash +
    O(log N) disjoint VA span index + O(1) intrusive LRU + O(1) swap-and-pop)
  - O(K) direct-access lease `IOSurfaceGetSeed()` filter & two-phase lazy volatile query
  - Bounded IOSurface cache expansion (WS 512/512 MiB, client 384/384 MiB, WS RO 2000 ms)
    and `X1E_IOSURFACE_CACHE_CAP` / `X1E_IOSURFACE_CACHE_MAX_MIB` escape hatches
  - Rust FFI `method::BO_IMPORT` in `is_reclaimable_oom` (drain pending destroys & retry once)
  - PR #222 4 live bug fixes:
      1. Small-root byte-budget eviction skips 0-charge large root
      2. Synchronous large eviction + `_evictingLargeIoSurfaceCount` blocks >1 large surface
      3. `maxIdleBytes == 0` inversion fix + per-root `_isLargeIdleRoot`/`_idleChargedBytes` snapshot
      4. `X1E_DISABLE_LARGE_IOSURFACE_REUSE=1` escape hatch
  - PR #203 3 live multi-plane HDR bug fixes:
      1. Exact per-surface `internalRetains` accounting (zero unowned 2-plane leak & PoC-1F)
      2. Plane-aware `_acquireIoSurfaceRootForDevice` + per-plane page-disjoint pinning
      3. `_packA740Descriptor:` fast-path ordering & `_packA740DescriptorForMipLevel:` 540/543 swizzle

Runs in an isolated temporary directory; never mutates the upstream NativeMetal tree.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent


def find_native_metal_src() -> Path:
    env_src = os.environ.get("X1E_NATIVE_METAL_SRC")
    if env_src:
        p = Path(env_src).expanduser().resolve()
        if p.is_dir():
            return p
    default = Path.home() / "x1e-native-metal" / "src"
    if default.is_dir():
        return default
    raise SystemExit("NativeMetal source tree not found; set X1E_NATIVE_METAL_SRC")


def find_cargo() -> str:
    for cand in (
        shutil.which("cargo"),
        str(Path.home() / ".rustup/toolchains/nightly-aarch64-apple-darwin/bin/cargo"),
        "/opt/homebrew/opt/rustup/bin/cargo",
        str(Path.home() / ".cargo/bin/cargo"),
        "/opt/homebrew/bin/cargo",
    ):
        if cand and Path(cand).is_file():
            return cand
    raise SystemExit("cargo not found in PATH or ~/.rustup")


def check_prepared_sources(frontend_mm: Path) -> None:
    fe = frontend_mm.read_text(encoding="utf-8")

    # Verify NativeMetal-depth-frontend.patch applies with 0 fuzz, then photos/frontend.patch
    # ALSO applies with 0 fuzz on top (exact build-bundle-on-mac.sh order).
    depth_patch = ROOT / "NativeMetal-depth-frontend.patch"
    photos_patch = ROOT / "photos" / "frontend.patch"
    subprocess.run(
        ["git", "apply", "--check", "--whitespace=nowarn", str(depth_patch)],
        cwd=frontend_mm.parent,
        check=True,
    )
    subprocess.run(
        ["git", "apply", "--whitespace=nowarn", str(depth_patch)],
        cwd=frontend_mm.parent,
        check=True,
    )
    subprocess.run(
        ["git", "apply", "--check", str(photos_patch)],
        cwd=frontend_mm.parent,
        check=True,
    )

    # PR #203 bug #3: _packA740Descriptor: must run null check + lock-free _cachedA740DescState
    # fast-path BEFORE 540/543 swizzle, and _packA740DescriptorForMipLevel: must also apply it.
    pack_pos = fe.index("- (BOOL)_packA740Descriptor:(uint32_t[16])outDwords {")
    pack_end = fe.index("- (void)dealloc {", pack_pos)
    pack_body = fe[pack_pos:pack_end]
    null_pos = pack_body.index("if (!outDwords || !_desc || _res.gpu_va == 0) return NO;")
    cache_pos = pack_body.index("if (_cachedA740DescState.load(std::memory_order_acquire) == 2u")
    swiz_pos = pack_body.index("nm_v2_apply_raw_two_plane_swizzle(")
    assert null_pos < cache_pos < swiz_pos, (
        "_packA740Descriptor: must check null and _cachedA740DescState BEFORE 540/543 swizzle"
    )

    mip_pos = fe.index("- (BOOL)_packA740DescriptorForMipLevel:(uint32_t)mipLevel outDwords:(uint32_t[16])outDwords {")
    mip_body = fe[mip_pos:pack_pos]
    assert "nm_v2_apply_raw_two_plane_swizzle(" in mip_body, (
        "_packA740DescriptorForMipLevel: must apply 540/543 raw two-plane swizzle"
    )

    # PR #222 invariants present in prepared source.
    assert "_evictingLargeIoSurfaceCount" in fe
    assert "_idleLargeRoot" in fe
    assert "_isLargeIdleRoot" in fe
    assert "_idleChargedBytes" in fe
    assert "X1E_DISABLE_LARGE_IOSURFACE_REUSE" in fe
    assert "struct NMV2IoSurfaceIndex {" in fe
    assert "_countInternalSurfaceRetainsLocked:" in fe
    print("  [PASS] 01_prepared_sources_and_0_fuzz_depth_plus_photos_patches")


def run_rust_bo_import_oom_test(tmp: Path, src: Path, cargo: str) -> Path:
    rust_stage = tmp / "rust-stage"
    subprocess.run(
        [sys.executable, str(ROOT / "prepare-rust-sources.py"), str(src), str(rust_stage)],
        check=True,
    )
    rust_env = dict(os.environ)
    rust_env["PATH"] = f"{Path(cargo).parent}:{rust_env.get('PATH', '')}"
    subprocess.run(
        [
            cargo,
            "test",
            "-p",
            "native-metal-v2-ffi",
            "--features",
            "host-mock",
            "x1e_ffi_bo_import_reclaimable_oom_drains_and_retries",
            "--",
            "--nocapture",
        ],
        cwd=rust_stage / "rust",
        env=rust_env,
        check=True,
    )
    print("  [PASS] 02_rust_bo_import_oom_reclaim_cargo_test")

    # Build static host-mock FFI archive for live Objective-C++ ASan+UBSan and TSan harnesses.
    subprocess.run(
        [
            cargo,
            "build",
            "-p",
            "native-metal-v2-ffi",
            "--features",
            "host-mock",
            "--release",
        ],
        cwd=rust_stage / "rust",
        env=rust_env,
        check=True,
    )
    ffi_a = rust_stage / "target/release/libnative_metal_v2_ffi.a"
    assert ffi_a.is_file(), f"missing built host-mock FFI archive: {ffi_a}"
    return ffi_a


def compile_pm4_and_frontend(
    out_dir: Path,
    src: Path,
    frontend_mm: Path,
    pm4_dir: Path,
    sdk: str,
    sanitizer_flags: list[str],
) -> tuple[Path, list[Path]]:
    out_dir.mkdir(parents=True, exist_ok=True)
    cxx_inc = ["-cxx-isystem", f"{sdk}/usr/include/c++/v1"]
    schema_inc = src / "schema/include"
    pm4_inc = src / "cpp/pm4-a740/include"
    pm4_base = src / "cpp/pm4-a740/src"
    mesa_inc = src / "cpp/pm4-a740/third_party/mesa-registers"
    mesa_gen = mesa_inc / "generated"

    pm4_objs: list[Path] = []
    for fname in (
        "descriptors_a740.cpp",
        "emitter.cpp",
        "gmem_a740.cpp",
        "ib_writer.cpp",
        "sysmem_3d.cpp",
        "ubwc_a740.cpp",
    ):
        unit = pm4_dir / fname if (pm4_dir / fname).is_file() else pm4_base / fname
        obj = out_dir / f"pm4_{fname[:-4]}.o"
        subprocess.run(
            [
                "xcrun",
                "clang++",
                "-std=c++20",
                "-O1",
                "-g",
                *sanitizer_flags,
                "-fno-sanitize-recover=all",
                "-isysroot",
                sdk,
                *cxx_inc,
                f"-I{schema_inc}",
                f"-I{pm4_inc}",
                f"-I{mesa_inc}",
                f"-I{mesa_gen}",
                f"-I{pm4_base}",
                "-c",
                str(unit),
                "-o",
                str(obj),
            ],
            check=True,
        )
        pm4_objs.append(obj)

    fe_obj = out_dir / "NativeAdrenoMetalV2.o"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++20",
            "-O1",
            "-g",
            "-fobjc-arc",
            "-Wno-deprecated-declarations",
            "-DNM_V2_HOST_TEST=1",
            "-DNM_V2_NO_AIR_COMPILER=1",
            *sanitizer_flags,
            "-fno-sanitize-recover=all",
            "-isysroot",
            sdk,
            *cxx_inc,
            f"-I{frontend_mm.parent}",
            f"-I{src / 'objc/NativeAdrenoMetalV2'}",
            f"-I{schema_inc}",
            f"-I{pm4_inc}",
            f"-I{src / 'cpp/air-to-nir/include'}",
            "-c",
            "-x",
            "objective-c++",
            str(frontend_mm),
            "-o",
            str(fe_obj),
        ],
        check=True,
    )
    return fe_obj, pm4_objs


ASAN_HARNESS_MM = r"""// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include "native_metal/command_batch.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

extern "C" {
id<MTLDevice> nm_v2_create_host_test_device(void);
void nm_v2_host_test_iosurface_idle_stats(id<MTLDevice> device,
                                          uint64_t *outIdleHits,
                                          uint64_t *outMisses,
                                          uint64_t *outIdleCount);
void nm_v2_host_test_iosurface_idle_stats_ex(id<MTLDevice> device,
                                             uint64_t *outIdleHits,
                                             uint64_t *outActiveHits,
                                             uint64_t *outMisses,
                                             uint64_t *outEvictions,
                                             uint64_t *outIdleCount,
                                             uint64_t *outIdleBytes,
                                             uint64_t *outPeakIdleBytes);
void nm_v2_host_test_iosurface_large_state(id<MTLDevice> device,
                                           BOOL *outHasIdleLarge,
                                           uint32_t *outIdleLargeId,
                                           uint64_t *outEvictingLargeCount,
                                           uint64_t *outIdleAndEvictingBytes);
void nm_v2_host_test_purge_idle_iosurface_roots(id<MTLDevice> device);
void nm_v2_host_test_reload_iosurface_cache_env(int32_t wsOverrideMode,
                                                uint32_t *outMaxCount,
                                                uint64_t *outMaxBytes,
                                                uint64_t *outHeadroomBytes,
                                                uint64_t *outMaxSingleBytes,
                                                uint64_t *outWsRoTtlNs);
void nm_v2_host_test_set_force_ws_ro_cache(int enabled);
uint32_t nm_v2_host_test_take_volatile_query_count(void);
uint32_t nm_v2_host_test_last_commit_seed_count(void);
BOOL nm_v2_host_test_iosurface_pin_bytes_is_large_eval(uint64_t totalPinBytes,
                                                       uint64_t maxSingleBytes,
                                                       uint64_t maxIdleBytes);
BOOL nm_v2_host_test_large_iosurface_reuse_enabled_eval(const char *env);
BOOL nm_v2_host_test_verify_iosurface_index_invariants(id<MTLDevice> device,
                                                       uint64_t *outLiveCount,
                                                       uint64_t *outDisjointCount,
                                                       uint64_t *outOverlapCount);
BOOL nm_v2_host_test_texture_pack_a740_desc(id<MTLTexture> tex, uint32_t outDwords[16]);
BOOL nm_v2_host_test_texture_pack_a740_mip_desc(id<MTLTexture> tex,
                                                uint32_t mipLevel,
                                                uint32_t outDwords[16]);
BOOL nm_v2_host_test_simulate_evicting_large_blocks_second_large(id<MTLDevice> device);
}

static IOSurfaceRef make_bgra_surf(uint32_t w, uint32_t h) {
    NSDictionary *p = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(w * 4u),
        (id)kIOSurfacePixelFormat: @((uint32_t)0x42475241u),
        (id)kIOSurfaceIsGlobal: @YES,
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)p);
}

static IOSurfaceRef make_2plane_420v() {
    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @256,
        (id)kIOSurfacePlaneHeight: @256,
        (id)kIOSurfacePlaneBytesPerElement: @1,
        (id)kIOSurfacePlaneBytesPerRow: @256,
        (id)kIOSurfacePlaneOffset: @0,
        (id)kIOSurfacePlaneSize: @(65536),
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @128,
        (id)kIOSurfacePlaneHeight: @128,
        (id)kIOSurfacePlaneBytesPerElement: @2,
        (id)kIOSurfacePlaneBytesPerRow: @256,
        (id)kIOSurfacePlaneOffset: @(65536),
        (id)kIOSurfacePlaneSize: @(32768),
    };
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @256,
        (id)kIOSurfaceHeight: @256,
        (id)kIOSurfacePixelFormat: @((uint32_t)0x34323076u), // '420v'
        (id)kIOSurfaceAllocSize: @(65536 + 32768),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static IOSurfaceRef make_2plane_p010() {
    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @256,
        (id)kIOSurfacePlaneHeight: @256,
        (id)kIOSurfacePlaneBytesPerElement: @2,
        (id)kIOSurfacePlaneBytesPerRow: @512,
        (id)kIOSurfacePlaneOffset: @0,
        (id)kIOSurfacePlaneSize: @(131072),
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @128,
        (id)kIOSurfacePlaneHeight: @128,
        (id)kIOSurfacePlaneBytesPerElement: @4,
        (id)kIOSurfacePlaneBytesPerRow: @512,
        (id)kIOSurfacePlaneOffset: @(131072),
        (id)kIOSurfacePlaneSize: @(65536),
    };
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @256,
        (id)kIOSurfaceHeight: @256,
        (id)kIOSurfacePixelFormat: @((uint32_t)0x78343230u), // 'x420'
        (id)kIOSurfaceAllocSize: @(131072 + 65536),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static IOSurfaceRef make_2plane_large() {
    const size_t p0Bytes = 1536u * 1024u * 4u; // 6 MiB (> 4 MiB cap)
    const size_t p1Bytes = 1536u * 1024u * 1u; // 1.5 MiB
    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @1536,
        (id)kIOSurfacePlaneHeight: @1024,
        (id)kIOSurfacePlaneBytesPerElement: @4,
        (id)kIOSurfacePlaneBytesPerRow: @(1536 * 4),
        (id)kIOSurfacePlaneOffset: @0,
        (id)kIOSurfacePlaneSize: @(p0Bytes),
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @1536,
        (id)kIOSurfacePlaneHeight: @1024,
        (id)kIOSurfacePlaneBytesPerElement: @1,
        (id)kIOSurfacePlaneBytesPerRow: @1536,
        (id)kIOSurfacePlaneOffset: @(p0Bytes),
        (id)kIOSurfacePlaneSize: @(p1Bytes),
    };
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @1536,
        (id)kIOSurfaceHeight: @1024,
        (id)kIOSurfacePixelFormat: @((uint32_t)0x62336138u),
        (id)kIOSurfaceAllocSize: @(p0Bytes + p1Bytes),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static MTLTextureDescriptor *make_bgra_desc(uint32_t w, uint32_t h, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:w height:h mipmapped:NO];
    d.usage = usage;
    return d;
}

static void check_cache_config_matrix(id<MTLDevice> dev) {
    const uint64_t mib = 1024ULL * 1024ULL;
    const uint64_t ms = 1000ULL * 1000ULL;
    uint32_t mc = 0;
    uint64_t mb = 0, hr = 0, msb = 0, wsTtl = 0;

    unsetenv("X1E_IOSURFACE_CACHE_CAP");
    unsetenv("X1E_IOSURFACE_CACHE_MAX_MIB");
    nm_v2_host_test_reload_iosurface_cache_env(1, &mc, &mb, &hr, &msb, &wsTtl);
    assert(mc == 512u && mb == 512ULL * mib && hr == 128ULL * mib && msb == 128ULL * mib && wsTtl == 2000ULL * ms);

    nm_v2_host_test_reload_iosurface_cache_env(0, &mc, &mb, &hr, &msb, &wsTtl);
    assert(mc == 384u && mb == 384ULL * mib && hr == 96ULL * mib && msb == 96ULL * mib && wsTtl == 2000ULL * ms);

    setenv("X1E_IOSURFACE_CACHE_CAP", "legacy", 1);
    nm_v2_host_test_reload_iosurface_cache_env(1, &mc, &mb, &hr, &msb, &wsTtl);
    assert(mc == 256u && mb == 256ULL * mib && hr == 64ULL * mib && msb == 64ULL * mib && wsTtl == 500ULL * ms);

    setenv("X1E_IOSURFACE_CACHE_CAP", "upstream", 1);
    nm_v2_host_test_reload_iosurface_cache_env(1, &mc, &mb, &hr, &msb, &wsTtl);
    assert(mc == 128u && mb == 160ULL * mib && hr == 32ULL * mib && msb == 64ULL * mib && wsTtl == 0ULL);

    setenv("X1E_IOSURFACE_CACHE_CAP", "0", 1);
    setenv("X1E_IOSURFACE_CACHE_MAX_MIB", "0", 1);
    nm_v2_host_test_reload_iosurface_cache_env(0, &mc, &mb, &hr, &msb, &wsTtl);
    assert(mc == 0u && mb == 0ULL && hr == 0ULL && msb == 0ULL);

    // Pure PR #222 maxIdleBytes==0 inversion & escape hatch checks.
    assert(nm_v2_host_test_iosurface_pin_bytes_is_large_eval(16ULL * mib, 0ULL, 0ULL) == NO);
    assert(nm_v2_host_test_iosurface_pin_bytes_is_large_eval(4096ULL, 64ULL * mib, 0ULL) == NO);
    assert(nm_v2_host_test_iosurface_pin_bytes_is_large_eval(96ULL * mib, 96ULL * mib, 384ULL * mib) == NO);
    assert(nm_v2_host_test_iosurface_pin_bytes_is_large_eval(96ULL * mib + 4096ULL, 96ULL * mib, 384ULL * mib) == YES);
    assert(nm_v2_host_test_iosurface_pin_bytes_is_large_eval(512ULL * mib, 96ULL * mib, 384ULL * mib) == YES);
    assert(nm_v2_host_test_iosurface_pin_bytes_is_large_eval(512ULL * mib + 4096ULL, 96ULL * mib, 384ULL * mib) == NO);
    assert(nm_v2_host_test_iosurface_pin_bytes_is_large_eval(UINT64_MAX, 96ULL * mib, 384ULL * mib) == NO);
    assert(nm_v2_host_test_large_iosurface_reuse_enabled_eval(nullptr) == YES);
    assert(nm_v2_host_test_large_iosurface_reuse_enabled_eval("0") == YES);
    assert(nm_v2_host_test_large_iosurface_reuse_enabled_eval("1") == NO);

    // Live maxIdleBytes == 0 test: small surface MUST NOT be misclassified as a 0-charge large root!
    unsetenv("X1E_IOSURFACE_CACHE_CAP");
    setenv("X1E_IOSURFACE_CACHE_MAX_MIB", "0", 1);
    nm_v2_host_test_reload_iosurface_cache_env(0, &mc, &mb, &hr, &msb, &wsTtl);
    assert(mc == 384u && mb == 0ULL && msb == 0ULL);
    nm_v2_host_test_purge_idle_iosurface_roots(dev);
    IOSurfaceRef small0 = make_bgra_surf(256u, 256u);
    assert(small0 != nullptr);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:make_bgra_desc(256u, 256u, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)
                                               iosurface:small0 plane:0];
        assert(t != nil);
    }
    uint64_t h = 0, m = 0, ic = 999;
    BOOL hasLarge = YES;
    nm_v2_host_test_iosurface_idle_stats(dev, &h, &m, &ic);
    nm_v2_host_test_iosurface_large_state(dev, &hasLarge, nullptr, nullptr, nullptr);
    assert(ic == 0ULL && !hasLarge);

    // Dynamic config drift check: insert 1 MiB small root under MAX_MIB=4, then flip MAX_MIB=0
    // and purge -> snapshotted _idleChargedBytes returns idleBytes & idleAndEvictingBytes to 0!
    setenv("X1E_IOSURFACE_CACHE_MAX_MIB", "4", 1);
    nm_v2_host_test_reload_iosurface_cache_env(0, &mc, &mb, &hr, &msb, &wsTtl);
    IOSurfaceRef s1m = make_bgra_surf(512u, 512u);
    assert(s1m != nullptr);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:make_bgra_desc(512u, 512u, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)
                                               iosurface:s1m plane:0];
        assert(t != nil);
    }
    uint64_t idleB = 0, idleEvB = 0;
    nm_v2_host_test_iosurface_idle_stats_ex(dev, nullptr, nullptr, nullptr, nullptr, &ic, &idleB, nullptr);
    assert(ic == 1ULL && idleB == 1ULL * mib);
    setenv("X1E_IOSURFACE_CACHE_MAX_MIB", "0", 1);
    nm_v2_host_test_reload_iosurface_cache_env(0, &mc, &mb, &hr, &msb, &wsTtl);
    nm_v2_host_test_purge_idle_iosurface_roots(dev);
    nm_v2_host_test_iosurface_idle_stats_ex(dev, nullptr, nullptr, nullptr, nullptr, &ic, &idleB, nullptr);
    nm_v2_host_test_iosurface_large_state(dev, &hasLarge, nullptr, nullptr, &idleEvB);
    assert(ic == 0ULL && idleB == 0ULL && idleEvB == 0ULL && !hasLarge);
    assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, nullptr, nullptr, nullptr) == YES);

    CFRelease(s1m);
    CFRelease(small0);
    unsetenv("X1E_IOSURFACE_CACHE_CAP");
    unsetenv("X1E_IOSURFACE_CACHE_MAX_MIB");
    nm_v2_host_test_reload_iosurface_cache_env(0, nullptr, nullptr, nullptr, nullptr, nullptr);
}

static void check_pr222_large_surface_fixes(id<MTLDevice> dev) {
    unsetenv("X1E_IOSURFACE_CACHE_CAP");
    setenv("X1E_IOSURFACE_CACHE_MAX_MIB", "4", 1);
    unsetenv("X1E_DISABLE_LARGE_IOSURFACE_REUSE");
    nm_v2_host_test_reload_iosurface_cache_env(0, nullptr, nullptr, nullptr, nullptr, nullptr);
    nm_v2_host_test_purge_idle_iosurface_roots(dev);

    IOSurfaceRef largeA = make_bgra_surf(1536u, 1024u); // 6 MiB (> 4 MiB)
    IOSurfaceRef largeB = make_bgra_surf(2048u, 1024u); // 8 MiB (> 4 MiB)
    assert(largeA && largeB);
    MTLTextureDescriptor *dA = make_bgra_desc(1536u, 1024u, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    MTLTextureDescriptor *dB = make_bgra_desc(2048u, 1024u, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);

    // 1. Single large surface enters large slot with 0 small-byte charge & hits 5/5 times.
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:dA iosurface:largeA plane:0];
        assert(t != nil);
    }
    uint64_t ic = 0, idleB = 999, evLarge = 999;
    BOOL hasLarge = NO;
    uint32_t largeId = 0;
    nm_v2_host_test_iosurface_idle_stats_ex(dev, nullptr, nullptr, nullptr, nullptr, &ic, &idleB, nullptr);
    nm_v2_host_test_iosurface_large_state(dev, &hasLarge, &largeId, &evLarge, nullptr);
    assert(ic == 1ULL && idleB == 0ULL && hasLarge && largeId == IOSurfaceGetID(largeA) && evLarge == 0ULL);
    assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, nullptr, nullptr, nullptr) == YES);

    uint64_t h0 = 0, m0 = 0;
    nm_v2_host_test_iosurface_idle_stats(dev, &h0, &m0, nullptr);
    for (int i = 0; i < 5; ++i) {
        @autoreleasepool {
            id<MTLTexture> t = [dev newTextureWithDescriptor:dA iosurface:largeA plane:0];
            assert(t != nil);
        }
    }
    uint64_t h1 = 0, m1 = 0;
    nm_v2_host_test_iosurface_idle_stats(dev, &h1, &m1, nullptr);
    assert((h1 - h0) == 5ULL && m1 == m0);

    // 2. PR #222 Bug #1: Small-root byte pressure (6 x 1 MiB > 4 MiB) MUST skip 0-charge largeA!
    std::vector<IOSurfaceRef> smalls;
    MTLTextureDescriptor *dS = make_bgra_desc(512u, 512u, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    for (int i = 0; i < 6; ++i) {
        IOSurfaceRef s = make_bgra_surf(512u, 512u);
        assert(s != nullptr);
        smalls.push_back(s);
        @autoreleasepool {
            id<MTLTexture> t = [dev newTextureWithDescriptor:dS iosurface:s plane:0];
            assert(t != nil);
        }
    }
    uint64_t hBefore = 0, mBefore = 0;
    nm_v2_host_test_iosurface_idle_stats(dev, &hBefore, &mBefore, nullptr);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:dA iosurface:largeA plane:0];
        assert(t != nil);
    }
    uint64_t hAfter = 0, mAfter = 0;
    nm_v2_host_test_iosurface_idle_stats(dev, &hAfter, &mAfter, nullptr);
    assert((hAfter - hBefore) == 1ULL && mAfter == mBefore);
    assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, nullptr, nullptr, nullptr) == YES);
    for (IOSurfaceRef s : smalls) CFRelease(s);

    // 3. PR #222 Bug #2: Synchronous large replacement + _evictingLargeIoSurfaceCount blocks >1 large.
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:dB iosurface:largeB plane:0];
        assert(t != nil);
    }
    nm_v2_host_test_iosurface_large_state(dev, &hasLarge, &largeId, &evLarge, nullptr);
    assert(hasLarge && largeId == IOSurfaceGetID(largeB) && evLarge == 0ULL);

    // 4. 200 ms large TTL expiry while small surface remains cached.
    IOSurfaceRef smallKeep = make_bgra_surf(256u, 256u);
    assert(smallKeep != nullptr);
    MTLTextureDescriptor *dKeep = make_bgra_desc(256u, 256u, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:dKeep iosurface:smallKeep plane:0];
        assert(t != nil);
    }
    usleep(280000);
    nm_v2_host_test_iosurface_idle_stats(dev, &hBefore, nullptr, nullptr);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:dKeep iosurface:smallKeep plane:0];
        assert(t != nil);
    }
    nm_v2_host_test_iosurface_idle_stats(dev, &hAfter, nullptr, nullptr);
    nm_v2_host_test_iosurface_large_state(dev, &hasLarge, nullptr, &evLarge, nullptr);
    assert((hAfter - hBefore) == 1ULL && !hasLarge && evLarge == 0ULL);
    CFRelease(smallKeep);

    // In-flight large eviction blocks a second large root until BO_FREE completes.
    assert(nm_v2_host_test_simulate_evicting_large_blocks_second_large(dev) == YES);

    // 5. Dual-plane large IOSurface + PR #203 internalRetains zero-leak.
    nm_v2_host_test_purge_idle_iosurface_roots(dev);
    MTLTextureDescriptor *dP0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm
                                                                                   width:1536 height:1024 mipmapped:NO];
    dP0.usage = MTLTextureUsageShaderRead;
    MTLTextureDescriptor *dP1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                   width:1536 height:1024 mipmapped:NO];
    dP1.usage = MTLTextureUsageShaderRead;
    IOSurfaceRef s2Owned = make_2plane_large();
    assert(s2Owned != nullptr);
    @autoreleasepool {
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:dP0 iosurface:s2Owned plane:0];
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:dP1 iosurface:s2Owned plane:1];
        assert(t0 != nil && t1 != nil);
    }
    nm_v2_host_test_iosurface_idle_stats(dev, &h0, nullptr, nullptr);
    for (int f = 0; f < 3; ++f) {
        @autoreleasepool {
            id<MTLTexture> t0 = [dev newTextureWithDescriptor:dP0 iosurface:s2Owned plane:0];
            id<MTLTexture> t1 = [dev newTextureWithDescriptor:dP1 iosurface:s2Owned plane:1];
            assert(t0 != nil && t1 != nil);
        }
    }
    nm_v2_host_test_iosurface_idle_stats(dev, &h1, nullptr, nullptr);
    assert((h1 - h0) == 6ULL);
    CFRelease(s2Owned);

    nm_v2_host_test_purge_idle_iosurface_roots(dev);
    IOSurfaceRef s2Dead = make_2plane_large();
    assert(s2Dead != nullptr);
    @autoreleasepool {
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:dP0 iosurface:s2Dead plane:0];
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:dP1 iosurface:s2Dead plane:1];
        assert(t0 != nil && t1 != nil);
        CFRelease(s2Dead);
        s2Dead = nullptr;
        t0 = nil;
        t1 = nil;
    }
    nm_v2_host_test_iosurface_idle_stats_ex(dev, nullptr, nullptr, nullptr, nullptr, &ic, &idleB, nullptr);
    nm_v2_host_test_iosurface_large_state(dev, &hasLarge, nullptr, &evLarge, nullptr);
    assert(ic == 0ULL && idleB == 0ULL && !hasLarge && evLarge == 0ULL);

    // 6. PR #222 Bug #4: X1E_DISABLE_LARGE_IOSURFACE_REUSE=1 escape hatch.
    setenv("X1E_DISABLE_LARGE_IOSURFACE_REUSE", "1", 1);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:dA iosurface:largeA plane:0];
        assert(t != nil);
    }
    nm_v2_host_test_iosurface_idle_stats(dev, nullptr, nullptr, &ic);
    nm_v2_host_test_iosurface_large_state(dev, &hasLarge, nullptr, nullptr, nullptr);
    assert(ic == 0ULL && !hasLarge);
    // Small surface still caches when large reuse is disabled.
    IOSurfaceRef sSmall = make_bgra_surf(256u, 256u);
    assert(sSmall != nullptr);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:dKeep iosurface:sSmall plane:0];
        assert(t != nil);
    }
    nm_v2_host_test_iosurface_idle_stats(dev, nullptr, nullptr, &ic);
    assert(ic == 1ULL);
    unsetenv("X1E_DISABLE_LARGE_IOSURFACE_REUSE");
    CFRelease(sSmall);

    nm_v2_host_test_purge_idle_iosurface_roots(dev);
    CFRelease(largeA);
    CFRelease(largeB);
    unsetenv("X1E_IOSURFACE_CACHE_MAX_MIB");
    nm_v2_host_test_reload_iosurface_cache_env(0, nullptr, nullptr, nullptr, nullptr, nullptr);
}

static void check_pr203_multiplane_and_swizzle(id<MTLDevice> dev) {
    nm_v2_host_test_purge_idle_iosurface_roots(dev);
    IOSurfaceRef surf420 = make_2plane_420v();
    IOSurfaceRef surfP010 = make_2plane_p010();
    assert(surf420 && surfP010);

    MTLTextureDescriptor *dY = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                  width:256 height:256 mipmapped:NO];
    dY.usage = MTLTextureUsageShaderRead;
    MTLTextureDescriptor *dUV = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                   width:128 height:128 mipmapped:NO];
    dUV.usage = MTLTextureUsageShaderRead;

    // 1. Owned 2-plane 420v: plane 0 & plane 1 pin page-disjointly (bufferOffset==0 on both!)
    //    and stay cached together with 0 mutual evictions across 8 frames (16 hits).
    uint64_t h0 = 0, ev0 = 0;
    nm_v2_host_test_iosurface_idle_stats_ex(dev, &h0, nullptr, nullptr, &ev0, nullptr, nullptr, nullptr);
    @autoreleasepool {
        id<MTLTexture> tY = [dev newTextureWithDescriptor:dY iosurface:surf420 plane:0];
        id<MTLTexture> tUV = [dev newTextureWithDescriptor:dUV iosurface:surf420 plane:1];
        assert(tY != nil && tUV != nil);
        assert([tY bufferOffset] == 0u && [tUV bufferOffset] == 0u);
    }
    uint64_t ic = 0, ev1 = 0;
    nm_v2_host_test_iosurface_idle_stats_ex(dev, nullptr, nullptr, nullptr, &ev1, &ic, nullptr, nullptr);
    assert(ic == 2ULL && ev1 == ev0);
    for (int f = 0; f < 8; ++f) {
        @autoreleasepool {
            id<MTLTexture> tY = [dev newTextureWithDescriptor:dY iosurface:surf420 plane:0];
            id<MTLTexture> tUV = [dev newTextureWithDescriptor:dUV iosurface:surf420 plane:1];
            assert(tY != nil && tUV != nil);
        }
    }
    uint64_t h1 = 0;
    nm_v2_host_test_iosurface_idle_stats_ex(dev, &h1, nullptr, nullptr, &ev1, nullptr, nullptr, nullptr);
    assert((h1 - h0) == 16ULL && ev1 == ev0);

    // 2. PR #203 Bug #1: Unowned 2-plane 420v dropped before texture dealloc -> 0 leaked roots!
    nm_v2_host_test_purge_idle_iosurface_roots(dev);
    IOSurfaceRef dead420 = make_2plane_420v();
    assert(dead420 != nullptr);
    @autoreleasepool {
        id<MTLTexture> tY = [dev newTextureWithDescriptor:dY iosurface:dead420 plane:0];
        id<MTLTexture> tUV = [dev newTextureWithDescriptor:dUV iosurface:dead420 plane:1];
        assert(tY != nil && tUV != nil);
        CFRelease(dead420);
        dead420 = nullptr;
        tY = nil;
        tUV = nil;
    }
    nm_v2_host_test_iosurface_idle_stats(dev, nullptr, nullptr, &ic);
    assert(ic == 0ULL);

    // 3. PoC-1F tight-budget (cap=8): dead 2-plane surfaces (both early-drop & late-drop) must
    //    NEVER evict 4 live 1-plane surfaces (4/4 hits, 0 misses).
    setenv("X1E_IOSURFACE_CACHE_CAP", "8", 1);
    nm_v2_host_test_reload_iosurface_cache_env(0, nullptr, nullptr, nullptr, nullptr, nullptr);
    MTLTextureDescriptor *d1 = make_bgra_desc(64u, 64u, MTLTextureUsageShaderRead);
    IOSurfaceRef liveA[4] = {}, liveB[4] = {};
    for (int i = 0; i < 4; ++i) {
        liveA[i] = make_bgra_surf(64u, 64u);
        liveB[i] = make_bgra_surf(64u, 64u);
        assert(liveA[i] && liveB[i]);
    }
    for (int variant = 0; variant < 2; ++variant) {
        nm_v2_host_test_purge_idle_iosurface_roots(dev);
        for (int i = 0; i < 4; ++i) {
            @autoreleasepool {
                id<MTLTexture> t = [dev newTextureWithDescriptor:d1 iosurface:liveA[i] plane:0];
                assert(t != nil);
            }
        }
        IOSurfaceRef lateDead[2] = {};
        for (int i = 0; i < 2; ++i) {
            IOSurfaceRef s2 = make_2plane_420v();
            assert(s2 != nullptr);
            @autoreleasepool {
                id<MTLTexture> tY = [dev newTextureWithDescriptor:dY iosurface:s2 plane:0];
                id<MTLTexture> tUV = [dev newTextureWithDescriptor:dUV iosurface:s2 plane:1];
                assert(tY != nil && tUV != nil);
                if (variant == 0) { CFRelease(s2); s2 = nullptr; }
            }
            if (variant == 1) lateDead[i] = s2;
        }
        if (variant == 1) {
            for (int i = 0; i < 2; ++i) { CFRelease(lateDead[i]); lateDead[i] = nullptr; }
        }
        for (int i = 0; i < 4; ++i) {
            @autoreleasepool {
                id<MTLTexture> t = [dev newTextureWithDescriptor:d1 iosurface:liveB[i] plane:0];
                assert(t != nil);
            }
        }
        uint64_t ph0 = 0, pm0 = 0, ph1 = 0, pm1 = 0;
        nm_v2_host_test_iosurface_idle_stats(dev, &ph0, &pm0, nullptr);
        for (int i = 0; i < 4; ++i) {
            @autoreleasepool {
                id<MTLTexture> t = [dev newTextureWithDescriptor:d1 iosurface:liveA[i] plane:0];
                assert(t != nil);
            }
        }
        nm_v2_host_test_iosurface_idle_stats(dev, &ph1, &pm1, nullptr);
        assert((ph1 - ph0) == 4ULL && (pm1 - pm0) == 0ULL);
        assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, nullptr, nullptr, nullptr) == YES);
    }
    for (int i = 0; i < 4; ++i) { CFRelease(liveA[i]); CFRelease(liveB[i]); }
    unsetenv("X1E_IOSURFACE_CACHE_CAP");
    nm_v2_host_test_reload_iosurface_cache_env(0, nullptr, nullptr, nullptr, nullptr, nullptr);

    // 4. PR #203 Bug #3: Format 540 (420v) & 543 (P010) A740 descriptor swizzle = (Z=2, X=0, Y=1, W=3)
    //    and cached fast-path returns bit-identical 16 dwords.
    for (int kind = 0; kind < 2; ++kind) {
        IOSurfaceRef s = (kind == 0) ? surf420 : surfP010;
        const MTLPixelFormat pf = (kind == 0) ? (MTLPixelFormat)540 : (MTLPixelFormat)543;
        MTLTextureDescriptor *dRaw = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf
                                                                                        width:256 height:256 mipmapped:NO];
        dRaw.usage = MTLTextureUsageShaderRead;
        @autoreleasepool {
            id<MTLTexture> t = [dev newTextureWithDescriptor:dRaw iosurface:s plane:0];
            assert(t != nil);
            uint32_t dw0[16]{}, dw1[16]{}, dwMip[16]{};
            assert(nm_v2_host_test_texture_pack_a740_desc(t, dw0) == YES);
            assert(nm_v2_host_test_texture_pack_a740_desc(t, dw1) == YES);
            assert(nm_v2_host_test_texture_pack_a740_mip_desc(t, 0u, dwMip) == YES);
            assert(std::memcmp(dw0, dw1, sizeof(dw0)) == 0);
            assert(std::memcmp(dw0, dwMip, sizeof(dw0)) == 0);
            // A6XX_TEX_MEMOBJ_0 swizzle fields: X=[4..6], Y=[7..9], Z=[10..12], W=[13..15]
            const uint32_t sx = (dw0[0] >> 4u) & 0x7u;
            const uint32_t sy = (dw0[0] >> 7u) & 0x7u;
            const uint32_t sz = (dw0[0] >> 10u) & 0x7u;
            const uint32_t sw = (dw0[0] >> 13u) & 0x7u;
            assert(sx == 2u && sy == 0u && sz == 1u && sw == 3u);
        }
    }

    nm_v2_host_test_purge_idle_iosurface_roots(dev);
    CFRelease(surf420);
    CFRelease(surfP010);
}

static void check_o1_index_lazy_volatile_seed_filter_and_ws_ro(id<MTLDevice> dev) {
    nm_v2_host_test_purge_idle_iosurface_roots(dev);

    // 1. O(1) index + O(log N) disjoint spans + O(1) intrusive LRU at N = 320 (> old 32/128 cap).
    constexpr int kN = 320;
    std::vector<IOSurfaceRef> surfs;
    surfs.reserve(kN);
    MTLTextureDescriptor *td = make_bgra_desc(64u, 64u, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    (void)nm_v2_host_test_take_volatile_query_count();
    for (int i = 0; i < kN; ++i) {
        IOSurfaceRef s = make_bgra_surf(64u, 64u);
        assert(s != nullptr);
        surfs.push_back(s);
        @autoreleasepool {
            id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:s plane:0];
            assert(t != nil);
        }
    }
    // Fresh misses MUST perform 0 lazy volatile queries inside _acquireIoSurfaceRootForDevice!
    assert(nm_v2_host_test_take_volatile_query_count() == 0u);
    uint64_t live = 0, disj = 0, ovl = 0;
    assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, &live, &disj, &ovl) == YES);
    assert(live == (uint64_t)kN && disj == (uint64_t)kN && ovl == 0ULL);

    // Active hit MUST also perform 0 lazy volatile queries; idle hit performs exactly 1.
    @autoreleasepool {
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td iosurface:surfs[0] plane:0];
        assert(t1 != nil);
        assert(nm_v2_host_test_take_volatile_query_count() == 1u); // idle hit queried once
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:td iosurface:surfs[0] plane:0];
        assert(t2 != nil);
        assert(nm_v2_host_test_take_volatile_query_count() == 0u); // active hit skipped!
    }

    // Reverse sweep hits all 320 surfaces in Idle LRU with 0 misses.
    uint64_t h0 = 0, m0 = 0;
    nm_v2_host_test_iosurface_idle_stats(dev, &h0, &m0, nullptr);
    for (int i = kN - 1; i >= 0; --i) {
        @autoreleasepool {
            id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:surfs[(size_t)i] plane:0];
            assert(t != nil);
        }
    }
    uint64_t h1 = 0, m1 = 0;
    nm_v2_host_test_iosurface_idle_stats(dev, &h1, &m1, nullptr);
    assert((h1 - h0) == (uint64_t)kN && m1 == m0);
    assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, &live, &disj, &ovl) == YES);

    // 2. O(K) direct-access lease IOSurfaceGetSeed() filter: with 320 live/idle roots present,
    //    a command buffer touching only 1 IOSurface commits with seedCount == 1 (NOT 320!).
    {
        id<MTLCommandQueue> q = [dev newCommandQueue];
        assert(q != nil);
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td iosurface:surfs[0] plane:0];
        assert(t0 != nil);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = t0;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusCompleted);
        assert(nm_v2_host_test_last_commit_seed_count() == 1u);
    }

    for (IOSurfaceRef s : surfs) CFRelease(s);
    nm_v2_host_test_purge_idle_iosurface_roots(dev);

    // 3. WS RO short-TTL (2000 ms): unowned small RO surface stays cached when WS RO cache is on,
    //    while unowned RW surface and unowned large RO surface do NOT enter Idle LRU!
    nm_v2_host_test_set_force_ws_ro_cache(1);
    setenv("X1E_IOSURFACE_CACHE_MAX_MIB", "4", 1);
    nm_v2_host_test_reload_iosurface_cache_env(1, nullptr, nullptr, nullptr, nullptr, nullptr);
    IOSurfaceRef wsRo = make_bgra_surf(64u, 64u);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:make_bgra_desc(64u, 64u, MTLTextureUsageShaderRead)
                                               iosurface:wsRo plane:0];
        assert(t != nil);
        CFRelease(wsRo);
        wsRo = nullptr;
        t = nil;
    }
    uint64_t ic = 0;
    nm_v2_host_test_iosurface_idle_stats(dev, nullptr, nullptr, &ic);
    assert(ic == 1ULL);
    nm_v2_host_test_purge_idle_iosurface_roots(dev);

    IOSurfaceRef wsRw = make_bgra_surf(64u, 64u);
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:make_bgra_desc(64u, 64u, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)
                                               iosurface:wsRw plane:0];
        assert(t != nil);
        CFRelease(wsRw);
        wsRw = nullptr;
        t = nil;
    }
    nm_v2_host_test_iosurface_idle_stats(dev, nullptr, nullptr, &ic);
    assert(ic == 0ULL);

    IOSurfaceRef wsLargeRo = make_bgra_surf(1536u, 1024u); // 6 MiB (> 4 MiB)
    @autoreleasepool {
        id<MTLTexture> t = [dev newTextureWithDescriptor:make_bgra_desc(1536u, 1024u, MTLTextureUsageShaderRead)
                                               iosurface:wsLargeRo plane:0];
        assert(t != nil);
        CFRelease(wsLargeRo);
        wsLargeRo = nullptr;
        t = nil;
    }
    nm_v2_host_test_iosurface_idle_stats(dev, nullptr, nullptr, &ic);
    assert(ic == 0ULL);

    nm_v2_host_test_set_force_ws_ro_cache(0);
    unsetenv("X1E_IOSURFACE_CACHE_MAX_MIB");
    nm_v2_host_test_reload_iosurface_cache_env(0, nullptr, nullptr, nullptr, nullptr, nullptr);
    nm_v2_host_test_purge_idle_iosurface_roots(dev);
}

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = nm_v2_create_host_test_device();
        assert(dev != nil);
        check_cache_config_matrix(dev);
        check_pr222_large_surface_fixes(dev);
        check_pr203_multiplane_and_swizzle(dev);
        check_o1_index_lazy_volatile_seed_filter_and_ws_ro(dev);
        assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, nullptr, nullptr, nullptr) == YES);
        dev = nil;
    }
    std::printf("  [PASS] 03_iosurface_index_and_pr222_203_asan_ubsan\n");
    return 0;
}
"""


TSAN_HARNESS_MM = r"""// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

extern "C" {
id<MTLDevice> nm_v2_create_host_test_device(void);
BOOL nm_v2_host_test_verify_iosurface_index_invariants(id<MTLDevice> device,
                                                       uint64_t *outLiveCount,
                                                       uint64_t *outDisjointCount,
                                                       uint64_t *outOverlapCount);
BOOL nm_v2_host_test_texture_pack_a740_desc(id<MTLTexture> tex, uint32_t outDwords[16]);
}

static IOSurfaceRef make_bgra(uint32_t w, uint32_t h) {
    NSDictionary *p = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(w * 4u),
        (id)kIOSurfacePixelFormat: @((uint32_t)0x42475241u),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)p);
}

static IOSurfaceRef make_2plane_large() {
    const size_t p0Bytes = 1536u * 1024u * 4u; // 6 MiB (> 4 MiB cap)
    const size_t p1Bytes = 1536u * 1024u * 1u; // 1.5 MiB
    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @1536,
        (id)kIOSurfacePlaneHeight: @1024,
        (id)kIOSurfacePlaneBytesPerElement: @4,
        (id)kIOSurfacePlaneBytesPerRow: @(1536 * 4),
        (id)kIOSurfacePlaneOffset: @0,
        (id)kIOSurfacePlaneSize: @(p0Bytes),
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @1536,
        (id)kIOSurfacePlaneHeight: @1024,
        (id)kIOSurfacePlaneBytesPerElement: @1,
        (id)kIOSurfacePlaneBytesPerRow: @1536,
        (id)kIOSurfacePlaneOffset: @(p0Bytes),
        (id)kIOSurfacePlaneSize: @(p1Bytes),
    };
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @1536,
        (id)kIOSurfaceHeight: @1024,
        (id)kIOSurfacePixelFormat: @((uint32_t)0x62336138u),
        (id)kIOSurfaceAllocSize: @(p0Bytes + p1Bytes),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static IOSurfaceRef make_2plane_420v() {
    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @256,
        (id)kIOSurfacePlaneHeight: @256,
        (id)kIOSurfacePlaneBytesPerElement: @1,
        (id)kIOSurfacePlaneBytesPerRow: @256,
        (id)kIOSurfacePlaneOffset: @0,
        (id)kIOSurfacePlaneSize: @(65536),
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @128,
        (id)kIOSurfacePlaneHeight: @128,
        (id)kIOSurfacePlaneBytesPerElement: @2,
        (id)kIOSurfacePlaneBytesPerRow: @256,
        (id)kIOSurfacePlaneOffset: @(65536),
        (id)kIOSurfacePlaneSize: @(32768),
    };
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @256,
        (id)kIOSurfaceHeight: @256,
        (id)kIOSurfacePixelFormat: @((uint32_t)0x34323076u),
        (id)kIOSurfaceAllocSize: @(65536 + 32768),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = nm_v2_create_host_test_device();
        assert(dev != nil);

        std::vector<IOSurfaceRef> smalls, larges, duals, yuvs;
        for (int i = 0; i < 16; ++i) smalls.push_back(make_bgra(512u, 256u));   // 512 KiB
        for (int i = 0; i < 4; ++i) larges.push_back(make_bgra(1536u, 1024u)); // 6 MiB (> 4 MiB)
        for (int i = 0; i < 3; ++i) duals.push_back(make_2plane_large());
        for (int i = 0; i < 4; ++i) yuvs.push_back(make_2plane_420v());
        for (IOSurfaceRef s : smalls) assert(s != nullptr);
        for (IOSurfaceRef s : larges) assert(s != nullptr);
        for (IOSurfaceRef s : duals) assert(s != nullptr);
        for (IOSurfaceRef s : yuvs) assert(s != nullptr);

        // Shared 540 texture packed concurrently by all 16 threads to stress lock-free descriptor cache.
        MTLTextureDescriptor *d540 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)540
                                                                                        width:256 height:256 mipmapped:NO];
        d540.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> shared540 = [dev newTextureWithDescriptor:d540 iosurface:yuvs[0] plane:0];
        assert(shared540 != nil);

        constexpr int kThreads = 16;
        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int tid = 0; tid < kThreads; ++tid) {
            workers.emplace_back([&, tid]() {
                @autoreleasepool {
                    MTLTextureDescriptor *dS = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                  width:512 height:256 mipmapped:NO];
                    dS.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                    MTLTextureDescriptor *dL = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                  width:1536 height:1024 mipmapped:NO];
                    dL.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                    MTLTextureDescriptor *dP0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm
                                                                                                   width:1536 height:1024 mipmapped:NO];
                    dP0.usage = MTLTextureUsageShaderRead;
                    MTLTextureDescriptor *dP1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                                   width:1536 height:1024 mipmapped:NO];
                    dP1.usage = MTLTextureUsageShaderRead;
                    MTLTextureDescriptor *dY = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                                  width:256 height:256 mipmapped:NO];
                    dY.usage = MTLTextureUsageShaderRead;
                    MTLTextureDescriptor *dUV = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                                   width:128 height:128 mipmapped:NO];
                    dUV.usage = MTLTextureUsageShaderRead;

                    for (int iter = 0; iter < 24; ++iter) {
                        @autoreleasepool {
                            uint32_t dw[16]{};
                            assert(nm_v2_host_test_texture_pack_a740_desc(shared540, dw) == YES);
                            assert(((dw[0] >> 4u) & 0x7u) == 2u && ((dw[0] >> 7u) & 0x7u) == 0u);

                            const int mode = (tid + iter) % 4;
                            if (mode == 0) {
                                IOSurfaceRef s = larges[(size_t)((tid + iter) % larges.size())];
                                id<MTLTexture> t = [dev newTextureWithDescriptor:dL iosurface:s plane:0];
                                assert(t != nil);
                            } else if (mode == 1) {
                                IOSurfaceRef s = smalls[(size_t)((tid * 5 + iter) % smalls.size())];
                                id<MTLTexture> t = [dev newTextureWithDescriptor:dS iosurface:s plane:0];
                                assert(t != nil);
                            } else if (mode == 2) {
                                IOSurfaceRef s = duals[(size_t)((tid + iter) % duals.size())];
                                id<MTLTexture> t0 = [dev newTextureWithDescriptor:dP0 iosurface:s plane:0];
                                id<MTLTexture> t1 = [dev newTextureWithDescriptor:dP1 iosurface:s plane:1];
                                assert(t0 != nil && t1 != nil);
                            } else {
                                IOSurfaceRef s = yuvs[(size_t)(1 + ((tid + iter) % (yuvs.size() - 1)))];
                                id<MTLTexture> tY = [dev newTextureWithDescriptor:dY iosurface:s plane:0];
                                id<MTLTexture> tUV = [dev newTextureWithDescriptor:dUV iosurface:s plane:1];
                                assert(tY != nil && tUV != nil);
                            }
                        }
                        if ((iter % 8) == 0) {
                            assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, nullptr, nullptr, nullptr) == YES);
                        }
                    }
                    // Stress ephemeral unowned dual-plane large drops under 16-thread contention.
                    if (tid < 4) {
                        for (int k = 0; k < 3; ++k) {
                            IOSurfaceRef ephem = make_2plane_large();
                            assert(ephem != nullptr);
                            @autoreleasepool {
                                id<MTLTexture> t0 = [dev newTextureWithDescriptor:dP0 iosurface:ephem plane:0];
                                id<MTLTexture> t1 = [dev newTextureWithDescriptor:dP1 iosurface:ephem plane:1];
                                assert(t0 != nil && t1 != nil);
                                CFRelease(ephem);
                                ephem = nullptr;
                                t0 = nil;
                                t1 = nil;
                            }
                        }
                    }
                }
            });
        }
        for (auto &w : workers) w.join();

        shared540 = nil;
        uint64_t live = 0, disj = 0, ovl = 0;
        assert(nm_v2_host_test_verify_iosurface_index_invariants(dev, &live, &disj, &ovl) == YES);
        for (IOSurfaceRef s : smalls) CFRelease(s);
        for (IOSurfaceRef s : larges) CFRelease(s);
        for (IOSurfaceRef s : duals) CFRelease(s);
        for (IOSurfaceRef s : yuvs) CFRelease(s);
        dev = nil;
    }
    std::printf("  [PASS] 04_16thread_large_dual_plane_concurrency_tsan\n");
    return 0;
}
"""


def main() -> None:
    print("=== IOSurface O(1) Index + PR #222/#203 + BO_IMPORT OOM Host Suite ===")
    src = find_native_metal_src()
    cargo = find_cargo()
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    cxx_inc = ["-cxx-isystem", f"{sdk}/usr/include/c++/v1"]

    with tempfile.TemporaryDirectory(prefix="nm-iosurf-test-") as td:
        tmp = Path(td)
        fe_dir = tmp / "fe"
        pm4_dir = tmp / "pm4"
        fe_dir.mkdir()
        pm4_dir.mkdir()

        frontend_mm = fe_dir / "NativeAdrenoMetalV2.mm"
        subprocess.run(
            [
                sys.executable,
                str(ROOT / "prepare-frontend.py"),
                str(src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"),
                str(frontend_mm),
            ],
            check=True,
        )
        for hdr in (
            "X1EAirDigest.hpp",
            "X1EPerfHelpers.hpp",
            "X1EMetalPackCache.hpp",
            "X1EAirCompilerPool.hpp",
            "X1ENpuOffload.hpp",
            "X1EMpsGraphNpuCompiler.hpp",
            "X1EMpsGraphNpuProfile.hpp",
            "X1ESurfaceFence.hpp",
            "X1EThreadgroup.hpp",
            "X1EMipWrite.hpp",
            "X1EFreeWakeup.hpp",
            "X1EW4bComputeAndRog.hpp",
        ):
            shutil.copy2(ROOT / hdr, fe_dir / hdr)

        subprocess.run(
            [
                sys.executable,
                str(ROOT / "prepare-pm4-sources.py"),
                str(src / "cpp/pm4-a740/src"),
                str(pm4_dir),
            ],
            check=True,
        )

        # 1. Static checks + 0-fuzz depth & photos patches
        check_prepared_sources(frontend_mm)

        # 2. Rust BO_IMPORT OOM reclaim cargo test + build host-mock FFI archive
        ffi_a = run_rust_bo_import_oom_test(tmp, src, cargo)

        link_flags = [
            "-lobjc",
            "-framework",
            "Foundation",
            "-framework",
            "Metal",
            "-framework",
            "IOSurface",
            "-framework",
            "IOKit",
            f"-F{sdk}/System/Library/PrivateFrameworks",
            "-framework",
            "IOGPU",
        ]

        # 3. ASan+UBSan live E2E test
        asan_dir = tmp / "asan"
        asan_fe_obj, asan_pm4_objs = compile_pm4_and_frontend(
            asan_dir, src, frontend_mm, pm4_dir, sdk, ["-fsanitize=address,undefined"]
        )
        asan_mm = asan_dir / "test_asan.mm"
        asan_mm.write_text(ASAN_HARNESS_MM, encoding="utf-8")
        asan_exe = asan_dir / "test_iosurface_asan"
        subprocess.run(
            [
                "xcrun",
                "clang++",
                "-std=c++20",
                "-O1",
                "-g",
                "-fobjc-arc",
                "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all",
                "-isysroot",
                sdk,
                *cxx_inc,
                f"-I{src / 'schema/include'}",
                str(asan_fe_obj),
                str(asan_mm),
                *[str(o) for o in asan_pm4_objs],
                str(ffi_a),
                *link_flags,
                "-o",
                str(asan_exe),
            ],
            check=True,
        )
        subprocess.run([str(asan_exe)], check=True)

        # 4. TSan 16-thread concurrency stress test
        tsan_dir = tmp / "tsan"
        tsan_fe_obj, tsan_pm4_objs = compile_pm4_and_frontend(
            tsan_dir, src, frontend_mm, pm4_dir, sdk, ["-fsanitize=thread"]
        )
        tsan_mm = tsan_dir / "test_tsan.mm"
        tsan_mm.write_text(TSAN_HARNESS_MM, encoding="utf-8")
        tsan_exe = tsan_dir / "test_iosurface_tsan"
        subprocess.run(
            [
                "xcrun",
                "clang++",
                "-std=c++20",
                "-O1",
                "-g",
                "-fobjc-arc",
                "-fsanitize=thread",
                "-fno-sanitize-recover=all",
                "-isysroot",
                sdk,
                *cxx_inc,
                str(tsan_fe_obj),
                str(tsan_mm),
                *[str(o) for o in tsan_pm4_objs],
                str(ffi_a),
                *link_flags,
                "-o",
                str(tsan_exe),
            ],
            check=True,
        )
        subprocess.run(
            [str(tsan_exe)],
            env=dict(os.environ, X1E_IOSURFACE_CACHE_MAX_MIB="4"),
            check=True,
        )

    print("ALL IOSURFACE INDEX + PR #222/#203 + BO_IMPORT TESTS PASSED!")


if __name__ == "__main__":
    main()
