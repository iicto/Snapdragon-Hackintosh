// SPDX-License-Identifier: MIT
// Wave 4B-1 regression probe for Adreno X1-85 NativeAdrenoMetalV2:
//  1) afc8851: variable-workgroup compute shader with barrier + high register pressure
//     (256-thread recompile, over-limit specialization at 1024/768, descriptor maxTotalThreads, perf timing)
//  2) f08e456: RenderBox opaque two-plane '_RB4' (pixel formats 542 / 523) RenderTarget load/blend/store writeback
//  3) b9e4bfa: CoreAnimation rounded-corner ROG fragment texture write-to-read barrier (BGRA8 + RGBA16F, 256x128 + 2400x1500)
//
// Build on macOS (arm64e):
//   clang++ -O2 -std=c++20 -fobjc-arc w4b_regression.mm -framework Foundation -framework Metal \
//     -framework IOSurface -framework IOKit -framework CoreFoundation -o w4b_regression
// Run against isolated bundle (no sudo needed):
//   X1E_BUNDLE_PATH=~/x1e-nm-w4/build-bundle-w4b/NativeAdrenoMetalV2.bundle ./w4b_regression
// Run against installed /Library/GPUBundles/NativeAdrenoMetalV2.bundle:
//   ./w4b_regression
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <simd/simd.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

@protocol X1EAccelDeviceInit <NSObject>
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static id<MTLDevice> openTargetDevice() {
    const char *bundlePath = getenv("X1E_BUNDLE_PATH");
    if (bundlePath && bundlePath[0]) {
        NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
        NSError *err = nil;
        if (!b || ![b loadAndReturnError:&err]) {
            fprintf(stderr, "FAIL: load bundle %s: %s\n", bundlePath,
                    err ? err.localizedDescription.UTF8String : "unknown");
            return nil;
        }
        Class cls = [b principalClass];
        io_iterator_t it = 0;
        if (!cls || IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: principalClass=%p matching IOAccelerator failed\n", (__bridge void *)cls);
            return nil;
        }
        id dev = nil;
        for (io_service_t svc = IOIteratorNext(it); svc != 0; svc = IOIteratorNext(it)) {
            if (!dev) {
                dev = [(id<X1EAccelDeviceInit>)[cls alloc] initWithAcceleratorPort:svc];
            }
            IOObjectRelease(svc);
        }
        IOObjectRelease(it);
        if (!dev) {
            fprintf(stderr, "FAIL: initWithAcceleratorPort returned nil for all IOAccelerator services\n");
            return nil;
        }
        printf("Loaded isolated bundle device: %s (%s)\n",
               ((id<MTLDevice>)dev).name.UTF8String, bundlePath);
        return (id<MTLDevice>)dev;
    }
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (dev) printf("Loaded system Metal device: %s\n", dev.name.UTF8String);
    return dev;
}

// ---------------------------------------------------------------------------
// Test 1: afc8851 compute.threadgroups-and-registers + perf benchmark
// ---------------------------------------------------------------------------
static bool testComputeBarrierWg256(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    NSString *src = @R"metal(
#include <metal_stdlib>
using namespace metal;
#define VALUES(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
                  X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23)
#define LOAD(n) const uint4 v##n = in[(at * 7 + n) % 64] ^ uint4(seen[(local + n) % size]);
#define LOAD_ALONE(n) const uint4 v##n = in[(at * 7 + n) % 64];
#define ADD(n) sum = sum * 31 + v##n;
kernel void together(device uint4 *in [[buffer(0)]], device uint4 *out [[buffer(1)]],
                     threadgroup uint *seen [[threadgroup(0)]],
                     uint at [[thread_position_in_grid]],
                     uint local [[thread_position_in_threadgroup]],
                     uint size [[threads_per_threadgroup]]) {
    seen[local] = at;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    VALUES(LOAD)
    threadgroup_barrier(mem_flags::mem_threadgroup);
    seen[local] = at ^ 0x5a5a5a5au;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint4 sum = 0;
    VALUES(ADD)
    out[at] = sum + seen[(local + 1) % size];
}
kernel void alone(device uint4 *in [[buffer(0)]], device uint4 *out [[buffer(1)]],
                  uint at [[thread_position_in_grid]]) {
    VALUES(LOAD_ALONE)
    uint4 sum = out[at];
    VALUES(ADD)
    out[at] = sum;
}
)metal";
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "FAIL[1]: library compile: %s\n", err.localizedDescription.UTF8String);
        return false;
    }
    id<MTLFunction> fnAlone = [lib newFunctionWithName:@"alone"];
    id<MTLFunction> fnTogether = [lib newFunctionWithName:@"together"];
    id<MTLComputePipelineState> psoAlone = [device newComputePipelineStateWithFunction:fnAlone error:&err];
    id<MTLComputePipelineState> psoTogether = [device newComputePipelineStateWithFunction:fnTogether error:&err];
    if (!psoAlone || !psoTogether) {
        fprintf(stderr, "FAIL[1]: PSO compile: %s\n", err.localizedDescription.UTF8String);
        return false;
    }

    const uint32_t aloneMax = (uint32_t)psoAlone.maxTotalThreadsPerThreadgroup;
    const uint32_t few = (uint32_t)psoTogether.maxTotalThreadsPerThreadgroup;
    const bool disabled256 = getenv("NM_AIR_DISABLE_BARRIER_WG256") && getenv("NM_AIR_DISABLE_BARRIER_WG256")[0] == '1';
    printf("[1] alone.maxTotalThreads=%u, together.maxTotalThreads=%u (disable256=%d)\n",
           aloneMax, few, disabled256 ? 1 : 0);
    if (aloneMax != 1024u) {
        fprintf(stderr, "FAIL[1]: expected alone.maxTotalThreads==1024, got %u\n", aloneMax);
        return false;
    }
    if (!disabled256 && !(few >= 256u && few < 1024u)) {
        fprintf(stderr, "FAIL[1]: expected together.maxTotalThreads in [256, 1024), got %u\n", few);
        return false;
    }

    std::vector<simd_uint4> values(64);
    for (uint32_t i = 0; i < 64; ++i) values[i] = simd_uint4{1, 3, 5, 7} * (i + 1);
    auto expectedAloneSum = [&](uint32_t at) {
        simd_uint4 all = {0, 0, 0, 0};
        for (uint32_t n = 0; n < 24; ++n) all = all * 31u + values[(at * 7u + n) % 64u];
        return all;
    };
    auto expectedTogetherSum = [&](uint32_t at, uint32_t sz) {
        const uint32_t group = (at / sz) * sz;
        const uint32_t local = at - group;
        simd_uint4 all = {0, 0, 0, 0};
        for (uint32_t n = 0; n < 24; ++n) {
            const uint32_t peer = group + (local + n) % sz;
            all = all * 31u + (values[(at * 7u + n) % 64u] ^ simd_uint4{peer, peer, peer, peer});
        }
        const uint32_t nextPeer = (group + (local + 1u) % sz) ^ 0x5a5a5a5au;
        return all + nextPeer;
    };
    id<MTLBuffer> inBuf = [device newBufferWithBytes:values.data()
                                              length:values.size() * sizeof(simd_uint4)
                                             options:MTLResourceStorageModeShared];

    const std::array<uint32_t, 4> sizes = {few, 1024u, few, 768u};
    std::array<id<MTLBuffer>, 4> outs;
    for (auto &o : outs) {
        o = [device newBufferWithLength:1024 * 2 * sizeof(simd_uint4) options:MTLResourceStorageModeShared];
        memset(o.contents, 0, o.length);
    }

    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoTogether];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setThreadgroupMemoryLength:1024 * 4 atIndex:0];
        for (int i = 0; i < 4; ++i) {
            [enc setBuffer:outs[i] offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(2, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(sizes[i], 1, 1)];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "FAIL[1]: together dispatch status=%ld err=%s\n", (long)cb.status,
                    cb.error ? cb.error.localizedDescription.UTF8String : "none");
            return false;
        }
    }
    for (int i = 0; i < 4; ++i) {
        const auto *gotPtr = (const simd_uint4 *)outs[i].contents;
        for (uint32_t at = 0; at < sizes[i] * 2u; ++at) {
            const simd_uint4 want = expectedTogetherSum(at, sizes[i]);
            if (!simd_equal(gotPtr[at], want)) {
                fprintf(stderr, "FAIL[1]: dispatch %d (size=%u) thread %u got (%u,%u,%u,%u) want (%u,%u,%u,%u)\n",
                        i, sizes[i], at, gotPtr[at].x, gotPtr[at].y, gotPtr[at].z, gotPtr[at].w,
                        want.x, want.y, want.z, want.w);
                return false;
            }
        }
    }

    // Verify alone at 1024 threads.
    id<MTLBuffer> outAlone = [device newBufferWithLength:2048 * sizeof(simd_uint4) options:MTLResourceStorageModeShared];
    memset(outAlone.contents, 0, outAlone.length);
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoAlone];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:outAlone offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(1024, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "FAIL[1]: alone dispatch failed\n");
            return false;
        }
    }
    const auto *alonePtr = (const simd_uint4 *)outAlone.contents;
    for (uint32_t at = 0; at < 2048u; ++at) {
        if (!simd_equal(alonePtr[at], expectedAloneSum(at))) {
            fprintf(stderr, "FAIL[1]: alone thread %u mismatch\n", at);
            return false;
        }
    }

    // Verify descriptor.maxTotalThreadsPerThreadgroup = 1024.
    MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
    desc.computeFunction = fnTogether;
    desc.maxTotalThreadsPerThreadgroup = 1024;
    id<MTLComputePipelineState> psoAsked = [device newComputePipelineStateWithDescriptor:desc
                                                                                 options:MTLPipelineOptionNone
                                                                              reflection:nil
                                                                                   error:&err];
    if (!psoAsked || psoAsked.maxTotalThreadsPerThreadgroup != 1024) {
        fprintf(stderr, "FAIL[1]: descriptor maxTotalThreads=1024 got %lu (err=%s)\n",
                (unsigned long)(psoAsked ? psoAsked.maxTotalThreadsPerThreadgroup : 0),
                err ? err.localizedDescription.UTF8String : "none");
        return false;
    }

    // Warmup 1 dispatch (excludes one-time JIT / WGS-div specialization) then time 40 dispatches.
    id<MTLBuffer> benchOut = [device newBufferWithLength:64 * 256 * sizeof(simd_uint4) options:MTLResourceStorageModeShared];
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoTogether];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:benchOut offset:0 atIndex:1];
        [enc setThreadgroupMemoryLength:256 * 4 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }
    auto t0 = std::chrono::steady_clock::now();
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:psoTogether];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:benchOut offset:0 atIndex:1];
        [enc setThreadgroupMemoryLength:256 * 4 atIndex:0];
        for (int it = 0; it < 40; ++it) {
            [enc dispatchThreadgroups:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }
    auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    printf("PASS[1]: compute.threadgroups-and-registers (few=%u, warm40x64x256=%.2f ms)\n", few, ms);
    return true;
}

// ---------------------------------------------------------------------------
// Test 2: f08e456 surface.drawing-components-in-planes ('_RB4' 542 & 523)
// ---------------------------------------------------------------------------
static IOSurfaceRef makeTwoPlaneSurface(NSUInteger width, NSUInteger height, uint32_t fourcc,
                                        NSUInteger firstBpe, NSUInteger secondBpe) {
    const NSUInteger firstRow = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, width * firstBpe);
    const NSUInteger secondRow = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, width * secondBpe);
    const NSUInteger secondAt = IOSurfaceAlignProperty(kIOSurfacePlaneOffset, firstRow * height);
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(width),
        (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfacePixelFormat: @(fourcc),
        (id)kIOSurfaceAllocSize: @(secondAt + secondRow * height),
        (id)kIOSurfacePlaneInfo: @[
            @{
                (id)kIOSurfacePlaneWidth: @(width), (id)kIOSurfacePlaneHeight: @(height),
                (id)kIOSurfacePlaneBytesPerElement: @(firstBpe),
                (id)kIOSurfacePlaneBytesPerRow: @(firstRow),
                (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(firstRow * height),
            },
            @{
                (id)kIOSurfacePlaneWidth: @(width), (id)kIOSurfacePlaneHeight: @(height),
                (id)kIOSurfacePlaneBytesPerElement: @(secondBpe),
                (id)kIOSurfacePlaneBytesPerRow: @(secondRow),
                (id)kIOSurfacePlaneOffset: @(secondAt), (id)kIOSurfacePlaneSize: @(secondRow * height),
            },
        ],
    });
}

static bool testRenderBoxRb4(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    constexpr NSUInteger width = 37, height = 6;
    constexpr NSUInteger kFmt542 = 542, kFmt523 = 523;
    const float under[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    const float over[4] = {0.1f, 0.05f, 0.2f, 0.4f};
    auto srgbEncode = [](float v) {
        return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
    };

    NSString *src = @R"metal(
#include <metal_stdlib>
using namespace metal;
vertex float4 v(uint id [[vertex_id]]) {
    const float2 p[3] = {{-1.0f, -1.0f}, {3.0f, -1.0f}, {-1.0f, 3.0f}};
    return float4(p[id], 0.0f, 1.0f);
}
fragment float4 f(float4 position [[position]], constant float4 &color [[buffer(0)]]) {
    return color + float4(0.0f, 0.0f, floor(position.x) * 0.002f, 0.0f);
}
fragment float4 sampleBack(float4 position [[position]], texture2d<float> t [[texture(0)]]) {
    return t.read(uint2(position.xy));
}
)metal";
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "FAIL[2]: library: %s\n", err.localizedDescription.UTF8String);
        return false;
    }

    for (NSUInteger tested : {kFmt542, kFmt523}) {
        const MTLPixelFormat format = (MTLPixelFormat)tested;
        IOSurfaceRef surf = makeTwoPlaneSurface(width, height, 0x5F524234u /* '_RB4' */, 1, 2);
        if (!surf) {
            fprintf(stderr, "FAIL[2]: IOSurfaceCreate '_RB4' failed\n");
            return false;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                      width:width
                                                                                     height:height
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> image = [device newTextureWithDescriptor:td iosurface:surf plane:0];
        if (!image) {
            fprintf(stderr, "FAIL[2]: newTextureWithDescriptor iosurface '_RB4' fmt=%lu returned nil\n",
                    (unsigned long)tested);
            CFRelease(surf);
            return false;
        }

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"v"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"f"];
        rpd.colorAttachments[0].pixelFormat = format;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> blend = [device newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!blend) {
            fprintf(stderr, "FAIL[2]: PSO fmt=%lu failed: %s\n", (unsigned long)tested,
                    err ? err.localizedDescription.UTF8String : "none");
            CFRelease(surf);
            return false;
        }

        for (int pass = 0; pass < 2; ++pass) {
            MTLRenderPassDescriptor *onto = [MTLRenderPassDescriptor renderPassDescriptor];
            onto.colorAttachments[0].texture = image;
            onto.colorAttachments[0].loadAction = pass ? MTLLoadActionLoad : MTLLoadActionClear;
            onto.colorAttachments[0].clearColor = MTLClearColorMake(under[0], under[1], under[2], under[3]);
            onto.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:onto];
            [enc setRenderPipelineState:blend];
            [enc setFragmentBytes:over length:sizeof(over) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "FAIL[2]: fmt=%lu pass=%d status=%ld err=%s\n", (unsigned long)tested, pass,
                        (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                CFRelease(surf);
                return false;
            }
        }

        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
        const uint8_t *p0 = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 0);
        const uint8_t *p1 = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 1);
        const size_t bpr0 = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
        const size_t bpr1 = IOSurfaceGetBytesPerRowOfPlane(surf, 1);
        int maxDiff = 0;
        for (size_t y = 0; y < height; ++y) {
            for (size_t x = 0; x < width; ++x) {
                int wanted[3];
                for (int c = 0; c < 3; ++c) {
                    float col = under[c];
                    for (int pass = 0; pass < 2; ++pass) {
                        col = over[c] + (c == 2 ? float(x) * 0.002f : 0.0f) + (1.0f - over[3]) * col;
                    }
                    wanted[c] = (int)lrintf((tested == kFmt523 ? srgbEncode(col) : col) * 255.0f);
                }
                const int seen[3] = {
                    p1[y * bpr1 + x * 2 + 1], // R
                    p0[y * bpr0 + x],         // G
                    p1[y * bpr1 + x * 2],     // B
                };
                for (int c = 0; c < 3; ++c) {
                    const int d = abs(seen[c] - wanted[c]);
                    if (d > maxDiff) maxDiff = d;
                    if (d > 2) {
                        fprintf(stderr, "FAIL[2]: fmt=%lu (%zu,%zu) ch=%d got=%d want=%d\n",
                                (unsigned long)tested, x, y, c, seen[c], wanted[c]);
                        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
                        CFRelease(surf);
                        return false;
                    }
                }
            }
        }
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
        printf("[2] fmt=%lu '_RB4' 2-pass blend writeback maxChannelDiff=%d (<=2 OK)\n",
               (unsigned long)tested, maxDiff);
        CFRelease(surf);
    }
    printf("PASS[2]: surface.drawing-components-in-planes (542 & 523)\n");
    return true;
}

// ---------------------------------------------------------------------------
// Test 3: b9e4bfa blend.copied-while-drawn (ROG texture write -> read)
// ---------------------------------------------------------------------------
static bool testRogCopiedWhileDrawn(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    NSString *src = @R"metal(
#include <metal_stdlib>
using namespace metal;
vertex float4 v(uint id [[vertex_id]], constant float2 *corners [[buffer(0)]], constant float2 &extent [[buffer(1)]]) {
    float2 p = corners[id] / extent * 2.0f - 1.0f;
    return float4(p.x, -p.y, 0.0f, 1.0f);
}
float4 painted(uint2 at) {
    return float4(at.x % 251, at.y % 241, (at.x + at.y) % 239, 255) / 255.0f;
}
fragment float4 paint(float4 position [[position]]) { return painted(uint2(position.xy)); }
fragment float4 cover(float4 position [[position]]) { return float4(1.0f); }
fragment void copyFn(float4 position [[position]], float4 below [[color(0)]],
                     texture2d<float, access::write> to [[texture(3), raster_order_group(0)]],
                     constant int2 &by [[buffer(0)]]) {
    to.write(below, uint2(int2(position.xy) + by));
}
fragment float4 backFn(float4 position [[position]], float4 below [[color(0)]],
                       texture2d<float> from [[texture(3)]], constant int2 &by [[buffer(0)]]) {
    return mix(below, from.read(uint2(int2(position.xy) + by)), 0.5f);
}
fragment float4 showFn(float4 position [[position]], texture2d<float> from [[texture(0)]]) {
    return from.read(uint2(position.xy));
}
)metal";
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "FAIL[3]: library: %s\n", err.localizedDescription.UTF8String);
        return false;
    }
    auto makePso = [&](NSString *name, MTLPixelFormat fmt) -> id<MTLRenderPipelineState> {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"v"];
        d.fragmentFunction = [lib newFunctionWithName:name];
        d.colorAttachments[0].pixelFormat = fmt;
        return [device newRenderPipelineStateWithDescriptor:d error:&err];
    };
    struct Scene { NSUInteger w, h; float l, t, r, b; int x, y; };
    const Scene scenes[] = {
        {256, 128, 5, 3, 151, 61, 0, 0},
        {256, 128, 37, 18, 202, 111, -30, -11},
        {2400, 1500, 33, 21, 2303, 1407, 0, 0},
        {2400, 1500, 415, 301, 1933, 702, 7, 5},
    };
    auto makeTex = [&](MTLPixelFormat fmt, NSUInteger w, NSUInteger h, MTLTextureUsage u) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
        d.usage = u;
        d.storageMode = MTLStorageModeShared;
        return [device newTextureWithDescriptor:d];
    };
    auto makePass = [](id<MTLTexture> tex, bool clear, MTLClearColor cc = MTLClearColorMake(0, 0, 0, 0)) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionDontCare;
        rp.colorAttachments[0].clearColor = cc;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        return rp;
    };

    for (MTLPixelFormat fmt : {MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA16Float}) {
        id<MTLRenderPipelineState> paint = makePso(@"paint", fmt);
        id<MTLRenderPipelineState> copyP = makePso(@"copyFn", fmt);
        id<MTLRenderPipelineState> cover = makePso(@"cover", fmt);
        id<MTLRenderPipelineState> backP = makePso(@"backFn", fmt);
        id<MTLRenderPipelineState> showP = makePso(@"showFn", MTLPixelFormatRGBA32Float);
        id<MTLRenderPipelineState> showPic = makePso(@"showFn", MTLPixelFormatRGBA32Float);
        if (!paint || !copyP || !cover || !backP || !showP) {
            fprintf(stderr, "FAIL[3]: PSO create failed: %s\n", err ? err.localizedDescription.UTF8String : "none");
            return false;
        }
        for (const Scene &sc : scenes) {
            for (bool cleared : {false, true}) {
                id<MTLTexture> picture = makeTex(fmt, sc.w, sc.h, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
                id<MTLTexture> copied = makeTex(fmt, sc.w, sc.h, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
                id<MTLTexture> shownCopied = makeTex(MTLPixelFormatRGBA32Float, sc.w, sc.h, MTLTextureUsageRenderTarget);
                id<MTLTexture> shownPic = makeTex(MTLPixelFormatRGBA32Float, sc.w, sc.h, MTLTextureUsageRenderTarget);
                const float extent[2] = {(float)sc.w, (float)sc.h};
                auto drawRect = [&](id<MTLRenderCommandEncoder> enc, id<MTLRenderPipelineState> pso,
                                    float x0, float y0, float x1, float y1) {
                    const float corners[8] = {x0, y0, x1, y0, x0, y1, x1, y1};
                    [enc setRenderPipelineState:pso];
                    [enc setVertexBytes:corners length:sizeof(corners) atIndex:0];
                    [enc setVertexBytes:extent length:sizeof(extent) atIndex:1];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                };
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                if (cleared) {
                    id<MTLRenderCommandEncoder> clr = [cb renderCommandEncoderWithDescriptor:makePass(copied, true, MTLClearColorMake(0, 1, 0, 1))];
                    [clr endEncoding];
                }
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:makePass(picture, false)];
                drawRect(enc, paint, 0, 0, extent[0], extent[1]);
                const int32_t by[2] = {sc.x, sc.y};
                [enc setFragmentBytes:by length:sizeof(by) atIndex:0];
                [enc setFragmentTexture:copied atIndex:3];
                drawRect(enc, copyP, sc.l, sc.t, sc.r, sc.b);
                drawRect(enc, cover, sc.l, sc.t, sc.r, sc.b);
                drawRect(enc, backP, sc.l, sc.t, sc.r, sc.b);
                [enc endEncoding];

                enc = [cb renderCommandEncoderWithDescriptor:makePass(shownCopied, false)];
                [enc setFragmentTexture:copied atIndex:0];
                drawRect(enc, showP, 0, 0, extent[0], extent[1]);
                [enc endEncoding];

                enc = [cb renderCommandEncoderWithDescriptor:makePass(shownPic, false)];
                [enc setFragmentTexture:picture atIndex:0];
                drawRect(enc, showPic, 0, 0, extent[0], extent[1]);
                [enc endEncoding];

                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) {
                    fprintf(stderr, "FAIL[3]: status=%ld err=%s\n", (long)cb.status,
                            cb.error ? cb.error.localizedDescription.UTF8String : "none");
                    return false;
                }

                std::vector<simd_float4> drawn(sc.w * sc.h), kept(sc.w * sc.h);
                [shownPic getBytes:drawn.data() bytesPerRow:sc.w * 16 fromRegion:MTLRegionMake2D(0, 0, sc.w, sc.h) mipmapLevel:0];
                [shownCopied getBytes:kept.data() bytesPerRow:sc.w * 16 fromRegion:MTLRegionMake2D(0, 0, sc.w, sc.h) mipmapLevel:0];
                size_t wrong = 0, lost = 0;
                for (int y = 0; y < (int)sc.h; ++y) {
                    for (int x = 0; x < (int)sc.w; ++x) {
                        const bool inside = (x + 0.5f > sc.l && x + 0.5f < sc.r && y + 0.5f > sc.t && y + 0.5f < sc.b);
                        const simd_float4 p = {(x % 251) / 255.0f, (y % 241) / 255.0f, ((x + y) % 239) / 255.0f, 1.0f};
                        const simd_float4 want = inside ? simd_float4{(1.0f + p.x) * 0.5f, (1.0f + p.y) * 0.5f, (1.0f + p.z) * 0.5f, 1.0f} : p;
                        const simd_float4 got = drawn[(size_t)y * sc.w + (size_t)x];
                        if (fabsf(got.x - want.x) > 0.006f || fabsf(got.y - want.y) > 0.006f || fabsf(got.z - want.z) > 0.006f) {
                            if (!wrong) {
                                fprintf(stderr, "FAIL[3]: fmt=%lu %lux%lu cleared=%d (%d,%d) got=(%.3f,%.3f,%.3f) want=(%.3f,%.3f,%.3f)\n",
                                        (unsigned long)fmt, (unsigned long)sc.w, (unsigned long)sc.h, cleared ? 1 : 0,
                                        x, y, got.x, got.y, got.z, want.x, want.y, want.z);
                            }
                            ++wrong;
                        }
                        if (inside) {
                            const simd_float4 k = kept[(size_t)(y + sc.y) * sc.w + (size_t)(x + sc.x)];
                            if (fabsf(k.x - p.x) > 0.004f || fabsf(k.y - p.y) > 0.004f || fabsf(k.z - p.z) > 0.004f) {
                                ++lost;
                            }
                        }
                    }
                }
                if (wrong || lost) {
                    fprintf(stderr, "FAIL[3]: fmt=%lu %lux%lu cleared=%d wrong=%zu lost=%zu\n",
                            (unsigned long)fmt, (unsigned long)sc.w, (unsigned long)sc.h, cleared ? 1 : 0, wrong, lost);
                    return false;
                }
            }
        }
    }
    printf("PASS[3]: blend.copied-while-drawn (16/16 scenes: BGRA8 & RGBA16F, 256x128 & 2400x1500, new & cleared)\n");
    return true;
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    if (getenv("WS")) setprogname("WindowServer");
    @autoreleasepool {
        id<MTLDevice> device = openTargetDevice();
        if (!device) return 2;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue) {
            fprintf(stderr, "FAIL: newCommandQueue returned nil\n");
            return 2;
        }
        bool ok = true;
        ok = testComputeBarrierWg256(device, queue) && ok;
        ok = testRenderBoxRb4(device, queue) && ok;
        ok = testRogCopiedWhileDrawn(device, queue) && ok;
        printf("\n=== Wave 4B-1 Hardware Probe Summary: %s ===\n", ok ? "ALL 3/3 PASS" : "FAILED");
        return ok ? 0 : 1;
    }
}
