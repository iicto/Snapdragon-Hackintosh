// Wave 5A hardware regression probe for NativeAdrenoMetalV2:
// 1. Fast primary device state cache (normal & NM_V2_DISABLE_FAST_STATE_CACHE=1) + micro-timing
// 2. Compact NMV2DrawTail high-draw-count direct & indexed draw correctness + timing
// 3. PR #17 standalone/separate Depth32Float_Stencil8 stencil-only pass targeting S8 plane
//    without corrupting the D32 depth plane.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <IOKit/IOKitLib.h>
#include <objc/message.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static const char *kShaders = R"(
#include <metal_stdlib>
using namespace metal;

struct VOut {
    float4 pos [[position]];
    float4 col;
};

vertex VOut vs_quad(uint vid [[vertex_id]],
                    constant float4 &rect [[buffer(0)]],
                    constant float4 &color [[buffer(1)]]) {
    float2 uv[6] = {
        float2(0, 0), float2(1, 0), float2(0, 1),
        float2(1, 0), float2(1, 1), float2(0, 1)
    };
    float2 p = mix(rect.xy, rect.zw, uv[vid % 6]);
    VOut o;
    o.pos = float4(p, rect.x * 0.0 + color.a, 1.0);
    o.col = color;
    return o;
}

vertex VOut vs_depth_rect(uint vid [[vertex_id]],
                          constant float4 &params [[buffer(0)]]) {
    // params = (x0, y0, x1, y1), z supplied via buffer(1)
    float2 uv[6] = {
        float2(0, 0), float2(1, 0), float2(0, 1),
        float2(1, 0), float2(1, 1), float2(0, 1)
    };
    float2 p = mix(params.xy, params.zw, uv[vid % 6]);
    VOut o;
    o.pos = float4(p, 0.25, 1.0);
    o.col = float4(0.0, 1.0, 0.0, 1.0);
    return o;
}

vertex VOut vs_depth_probe(uint vid [[vertex_id]],
                           constant float4 &params [[buffer(0)]],
                           constant float &zVal [[buffer(1)]],
                           constant float4 &col [[buffer(2)]]) {
    float2 uv[6] = {
        float2(0, 0), float2(1, 0), float2(0, 1),
        float2(1, 0), float2(1, 1), float2(0, 1)
    };
    float2 p = mix(params.xy, params.zw, uv[vid % 6]);
    VOut o;
    o.pos = float4(p, zVal, 1.0);
    o.col = col;
    return o;
}

fragment float4 fs_col(VOut in [[stage_in]]) {
    return in.col;
}
)";

@protocol X1EAccelDeviceInit <NSObject>
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static id<MTLDevice> loadTargetDevice(void) {
    const char *bundlePath = getenv("X1E_BUNDLE_PATH");
    if (bundlePath && bundlePath[0] != '\0') {
        NSBundle *b = [NSBundle bundleWithPath:@(bundlePath)];
        NSError *err = nil;
        if (!b || ![b loadAndReturnError:&err]) {
            fprintf(stderr, "FAIL: cannot load isolated bundle at %s: %s\n", bundlePath,
                    err ? err.localizedDescription.UTF8String : "unknown");
            exit(1);
        }
        Class cls = [b principalClass];
        io_iterator_t it = 0;
        if (!cls || IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: principalClass=%p matching IOAccelerator failed\n", (__bridge void *)cls);
            exit(1);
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
            fprintf(stderr, "FAIL: could not instantiate isolated device\n");
            exit(1);
        }
        printf("Loaded ISOLATED bundle device: %s (%s)\n",
               ((id<MTLDevice>)dev).name.UTF8String, bundlePath);
        return (id<MTLDevice>)dev;
    }
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
        fprintf(stderr, "FAIL: MTLCreateSystemDefaultDevice() == nil\n");
        exit(1);
    }
    printf("Loaded SYSTEM device: %s\n", dev.name.UTF8String);
    return dev;
}

static int testDrawTailAndFastState(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_col"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) { fprintf(stderr, "FAIL[1] pso: %s\n", err.localizedDescription.UTF8String); return 1; }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

    uint16_t idxData[6] = {0, 1, 2, 3, 4, 5};
    id<MTLBuffer> idxBuf = [dev newBufferWithBytes:idxData length:sizeof(idxData) options:MTLResourceStorageModeShared];

    const int kDraws = 1500;
    double t0 = now_ms();
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    float rect[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
    float colA[4] = {0.2f, 0.4f, 0.8f, 0.5f};
    float colFinal[4] = {0.25f, 0.75f, 0.50f, 1.0f};
    [enc setVertexBytes:rect length:sizeof(rect) atIndex:0];
    for (int i = 0; i < kDraws; i++) {
        [enc setVertexBytes:colA length:sizeof(colA) atIndex:1];
        if ((i & 1) == 0) {
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        } else {
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                            indexCount:6
                             indexType:MTLIndexTypeUInt16
                           indexBuffer:idxBuf
                     indexBufferOffset:0];
        }
    }
    [enc setVertexBytes:colFinal length:sizeof(colFinal) atIndex:1];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                    indexCount:6
                     indexType:MTLIndexTypeUInt16
                   indexBuffer:idxBuf
             indexBufferOffset:0];
    [enc endEncoding];
    double encMs = now_ms() - t0;

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "FAIL[1] cb status=%ld\n", (long)cb.status);
        return 1;
    }

    uint8_t px[4] = {0};
    [rt getBytes:px bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
    // BGRA8: B=128, G=191, R=64, A=255
    if (abs((int)px[0] - 128) > 2 || abs((int)px[1] - 191) > 2 ||
        abs((int)px[2] - 64) > 2 || abs((int)px[3] - 255) > 2) {
        fprintf(stderr, "FAIL[1] pixel mismatch BGRA=(%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
        return 1;
    }
    printf("PASS[1]: NMV2DrawTail & fast-state (%d direct+indexed draws encode=%.2f ms, px=(%u,%u,%u,%u))\n",
           kDraws + 1, encMs, px[0], px[1], px[2], px[3]);
    return 0;
}

static int testD32S8StencilOnlyPreservesDepth(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSError *err = nil;
    MTLTextureDescriptor *ctd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:64 height:64 mipmapped:NO];
    ctd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    ctd.storageMode = MTLStorageModeShared;
    id<MTLTexture> colorTex = [dev newTextureWithDescriptor:ctd];

    MTLTextureDescriptor *dstd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                    width:64 height:64 mipmapped:NO];
    dstd.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    dstd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dstd];

    // PSO for combined D32S8 pass
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_depth_probe"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_col"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> psoDS = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!psoDS) { fprintf(stderr, "FAIL[2] psoDS: %s\n", err.localizedDescription.UTF8String); return 1; }

    // PSO for stencil-only pass targeting D32S8 (PR #17 regression!)
    MTLRenderPipelineDescriptor *rpdS = [MTLRenderPipelineDescriptor new];
    rpdS.vertexFunction = [lib newFunctionWithName:@"vs_depth_probe"];
    rpdS.fragmentFunction = [lib newFunctionWithName:@"fs_col"];
    rpdS.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    rpdS.depthAttachmentPixelFormat = MTLPixelFormatInvalid;
    rpdS.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> psoSOnly = [dev newRenderPipelineStateWithDescriptor:rpdS error:&err];
    if (!psoSOnly) { fprintf(stderr, "FAIL[2] psoSOnly: %s\n", err.localizedDescription.UTF8String); return 1; }

    // Depth-stencil states
    MTLDepthStencilDescriptor *dsdWrite = [MTLDepthStencilDescriptor new];
    dsdWrite.depthCompareFunction = MTLCompareFunctionAlways;
    dsdWrite.depthWriteEnabled = YES;
    MTLStencilDescriptor *stRep = [MTLStencilDescriptor new];
    stRep.stencilCompareFunction = MTLCompareFunctionAlways;
    stRep.depthStencilPassOperation = MTLStencilOperationReplace;
    dsdWrite.frontFaceStencil = stRep;
    dsdWrite.backFaceStencil = stRep;
    id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:dsdWrite];

    MTLDepthStencilDescriptor *dsdStencilOnlyWrite = [MTLDepthStencilDescriptor new];
    dsdStencilOnlyWrite.depthCompareFunction = MTLCompareFunctionAlways;
    dsdStencilOnlyWrite.depthWriteEnabled = NO;
    dsdStencilOnlyWrite.frontFaceStencil = stRep;
    dsdStencilOnlyWrite.backFaceStencil = stRep;
    id<MTLDepthStencilState> dssSOnlyWrite = [dev newDepthStencilStateWithDescriptor:dsdStencilOnlyWrite];

    MTLDepthStencilDescriptor *dsdTest = [MTLDepthStencilDescriptor new];
    dsdTest.depthCompareFunction = MTLCompareFunctionLess;
    dsdTest.depthWriteEnabled = NO;
    MTLStencilDescriptor *stEq = [MTLStencilDescriptor new];
    stEq.stencilCompareFunction = MTLCompareFunctionEqual;
    stEq.depthStencilPassOperation = MTLStencilOperationKeep;
    dsdTest.frontFaceStencil = stEq;
    dsdTest.backFaceStencil = stEq;
    id<MTLDepthStencilState> dssTest = [dev newDepthStencilStateWithDescriptor:dsdTest];

    // Pass 1: Write depth=0.40 everywhere, stencil=0x11 everywhere.
    id<MTLCommandBuffer> cb1 = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dsTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = dsTex;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
        rp.stencilAttachment.clearStencil = 0x11;
        id<MTLRenderCommandEncoder> enc = [cb1 renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:psoDS];
        [enc setDepthStencilState:dssWrite];
        [enc setStencilReferenceValue:0x11];
        float full[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
        float z = 0.40f;
        float col[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        [enc setVertexBytes:full length:sizeof(full) atIndex:0];
        [enc setVertexBytes:&z length:sizeof(z) atIndex:1];
        [enc setVertexBytes:col length:sizeof(col) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
    }
    [cb1 commit];
    [cb1 waitUntilCompleted];
    if (cb1.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "FAIL[2] pass1 status=%ld\n", (long)cb1.status);
        return 1;
    }

    // Pass 2 (PR #17 critical test): STENCIL-ONLY pass on dsTex (depthAttachment = nil).
    // Clear stencil to 0x22, write stencil=0x3C on left half (x in [-1, 0]).
    // Must NOT touch D32 depth plane (still 0.40 everywhere)!
    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.stencilAttachment.texture = dsTex;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
        rp.stencilAttachment.clearStencil = 0x22;
        id<MTLRenderCommandEncoder> enc = [cb2 renderCommandEncoderWithDescriptor:rp];
        if (!enc) {
            fprintf(stderr, "FAIL[2] stencil-only encoder on D32S8 returned nil!\n");
            return 1;
        }
        [enc setRenderPipelineState:psoSOnly];
        [enc setDepthStencilState:dssSOnlyWrite];
        [enc setStencilReferenceValue:0x3C];
        float leftHalf[4] = {-1.0f, -1.0f, 0.0f, 1.0f};
        float z = 0.0f;
        float col[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        [enc setVertexBytes:leftHalf length:sizeof(leftHalf) atIndex:0];
        [enc setVertexBytes:&z length:sizeof(z) atIndex:1];
        [enc setVertexBytes:col length:sizeof(col) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
    }
    [cb2 commit];
    [cb2 waitUntilCompleted];
    if (cb2.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "FAIL[2] pass2 (stencil-only D32S8) status=%ld err=%s\n",
                (long)cb2.status, cb2.error.localizedDescription.UTF8String);
        return 1;
    }

    // Pass 3: Load BOTH depth & stencil from dsTex.
    // Clear color to black.
    // Draw GREEN full-screen at z=0.20 (< 0.40, MUST PASS depth) with stencil==0x3C (left half ONLY -> GREEN).
    // Draw RED full-screen at z=0.80 (> 0.40, MUST FAIL depth if D32 survived) with stencil==0x3C.
    // Draw BLUE full-screen at z=0.20 (< 0.40) with stencil==0x22 (right half ONLY -> BLUE).
    id<MTLCommandBuffer> cb3 = [q commandBuffer];
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.depthAttachment.texture = dsTex;
        rp.depthAttachment.loadAction = MTLLoadActionLoad;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.texture = dsTex;
        rp.stencilAttachment.loadAction = MTLLoadActionLoad;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb3 renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:psoDS];
        [enc setDepthStencilState:dssTest];
        float full[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
        [enc setVertexBytes:full length:sizeof(full) atIndex:0];

        // 1) GREEN @ z=0.20, stencil==0x3C -> left half becomes GREEN
        float zPass = 0.20f;
        float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
        [enc setStencilReferenceValue:0x3C];
        [enc setVertexBytes:&zPass length:sizeof(zPass) atIndex:1];
        [enc setVertexBytes:green length:sizeof(green) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        // 2) RED @ z=0.80, stencil==0x3C -> must be rejected by depth (0.80 > 0.40)
        float zFail = 0.80f;
        float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        [enc setVertexBytes:&zFail length:sizeof(zFail) atIndex:1];
        [enc setVertexBytes:red length:sizeof(red) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        // 3) BLUE @ z=0.20, stencil==0x22 -> right half becomes BLUE
        float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        [enc setStencilReferenceValue:0x22];
        [enc setVertexBytes:&zPass length:sizeof(zPass) atIndex:1];
        [enc setVertexBytes:blue length:sizeof(blue) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
    }
    [cb3 commit];
    [cb3 waitUntilCompleted];
    if (cb3.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "FAIL[2] pass3 status=%ld\n", (long)cb3.status);
        return 1;
    }

    uint8_t leftPx[4] = {0}, rightPx[4] = {0};
    [colorTex getBytes:leftPx bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(16, 32, 1, 1) mipmapLevel:0];
    [colorTex getBytes:rightPx bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(48, 32, 1, 1) mipmapLevel:0];
    // BGRA8: left MUST be GREEN (0, 255, 0, 255), right MUST be BLUE (255, 0, 0, 255)
    BOOL leftOk = (leftPx[0] <= 2 && leftPx[1] >= 253 && leftPx[2] <= 2);
    BOOL rightOk = (rightPx[0] >= 253 && rightPx[1] <= 2 && rightPx[2] <= 2);
    if (!leftOk || !rightOk) {
        fprintf(stderr, "FAIL[2] D32S8 stencil-only corrupted depth or stencil! leftBGRA=(%u,%u,%u,%u) rightBGRA=(%u,%u,%u,%u)\n",
                leftPx[0], leftPx[1], leftPx[2], leftPx[3],
                rightPx[0], rightPx[1], rightPx[2], rightPx[3]);
        return 1;
    }
    printf("PASS[2]: D32S8 stencil-only pass targeted S8 plane cleanly & preserved D32 depth (left=GREEN, right=BLUE)\n");
    return 0;
}

static int testSeparateD32S8StencilPreservesDepth(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
    NSError *err = nil;
    MTLTextureDescriptor *ctd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:64 height:64 mipmapped:NO];
    ctd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    ctd.storageMode = MTLStorageModeShared;
    id<MTLTexture> colorTex = [dev newTextureWithDescriptor:ctd];

    MTLTextureDescriptor *dstd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                    width:64 height:64 mipmapped:NO];
    dstd.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    dstd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dsTexA = [dev newTextureWithDescriptor:dstd];
    id<MTLTexture> dsTexB = [dev newTextureWithDescriptor:dstd];

    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_depth_probe"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_col"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> psoDS = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!psoDS) { fprintf(stderr, "FAIL[3] psoDS: %s\n", err.localizedDescription.UTF8String); return 1; }

    MTLDepthStencilDescriptor *dsdWrite = [MTLDepthStencilDescriptor new];
    dsdWrite.depthCompareFunction = MTLCompareFunctionAlways;
    dsdWrite.depthWriteEnabled = YES;
    MTLStencilDescriptor *stRep = [MTLStencilDescriptor new];
    stRep.stencilCompareFunction = MTLCompareFunctionAlways;
    stRep.depthStencilPassOperation = MTLStencilOperationReplace;
    dsdWrite.frontFaceStencil = stRep;
    dsdWrite.backFaceStencil = stRep;
    id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:dsdWrite];

    MTLDepthStencilDescriptor *dsdTest = [MTLDepthStencilDescriptor new];
    dsdTest.depthCompareFunction = MTLCompareFunctionLess;
    dsdTest.depthWriteEnabled = NO;
    MTLStencilDescriptor *stEq = [MTLStencilDescriptor new];
    stEq.stencilCompareFunction = MTLCompareFunctionEqual;
    stEq.depthStencilPassOperation = MTLStencilOperationKeep;
    dsdTest.frontFaceStencil = stEq;
    dsdTest.backFaceStencil = stEq;
    id<MTLDepthStencilState> dssTest = [dev newDepthStencilStateWithDescriptor:dsdTest];

    // Pass 1: Initialize dsTexB with depth=0.40, stencil=0x11.
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dsTexB;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = dsTexB;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
        rp.stencilAttachment.clearStencil = 0x11;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:psoDS];
        [enc setDepthStencilState:dssWrite];
        [enc setStencilReferenceValue:0x11];
        float full[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
        float z = 0.40f;
        float col[4] = {0, 0, 0, 1};
        [enc setVertexBytes:full length:sizeof(full) atIndex:0];
        [enc setVertexBytes:&z length:sizeof(z) atIndex:1];
        [enc setVertexBytes:col length:sizeof(col) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "FAIL[3] pass1\n"); return 1; }
    }

    // Pass 2 (Separate D+S with distinct D32S8 textures: depth=dsTexA, stencil=dsTexB):
    // Clear dsTexB stencil to 0x22 and write 0x55 on left half while depth targets dsTexA.
    // Without PR #17 X32_Stencil8 retargeting, sepStencilAtt writes to offset 0 of dsTexB (its D32 plane)!
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dsTexA;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.clearDepth = 0.9;
        rp.stencilAttachment.texture = dsTexB;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
        rp.stencilAttachment.clearStencil = 0x22;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) { fprintf(stderr, "FAIL[3] sep D32S8 encoder nil\n"); return 1; }
        [enc setRenderPipelineState:psoDS];
        [enc setDepthStencilState:dssWrite];
        [enc setStencilReferenceValue:0x55];
        float leftHalf[4] = {-1.0f, -1.0f, 0.0f, 1.0f};
        float z = 0.70f;
        float col[4] = {0, 0, 0, 1};
        [enc setVertexBytes:leftHalf length:sizeof(leftHalf) atIndex:0];
        [enc setVertexBytes:&z length:sizeof(z) atIndex:1];
        [enc setVertexBytes:col length:sizeof(col) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "FAIL[3] pass2\n"); return 1; }
    }

    // Pass 3: Verify dsTexB STILL has D32=0.40 everywhere AND S8=0x55 (left) / 0x22 (right).
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colorTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.depthAttachment.texture = dsTexB;
        rp.depthAttachment.loadAction = MTLLoadActionLoad;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.texture = dsTexB;
        rp.stencilAttachment.loadAction = MTLLoadActionLoad;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:psoDS];
        [enc setDepthStencilState:dssTest];
        float full[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
        [enc setVertexBytes:full length:sizeof(full) atIndex:0];

        float zPass = 0.20f, zFail = 0.80f;
        float green[4] = {0, 1, 0, 1}, red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1};
        [enc setStencilReferenceValue:0x55];
        [enc setVertexBytes:&zPass length:sizeof(zPass) atIndex:1];
        [enc setVertexBytes:green length:sizeof(green) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        [enc setVertexBytes:&zFail length:sizeof(zFail) atIndex:1];
        [enc setVertexBytes:red length:sizeof(red) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        [enc setStencilReferenceValue:0x22];
        [enc setVertexBytes:&zPass length:sizeof(zPass) atIndex:1];
        [enc setVertexBytes:blue length:sizeof(blue) atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "FAIL[3] pass3\n"); return 1; }
    }

    uint8_t leftPx[4] = {0}, rightPx[4] = {0};
    [colorTex getBytes:leftPx bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(16, 32, 1, 1) mipmapLevel:0];
    [colorTex getBytes:rightPx bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(48, 32, 1, 1) mipmapLevel:0];
    BOOL leftOk = (leftPx[0] <= 2 && leftPx[1] >= 253 && leftPx[2] <= 2);
    BOOL rightOk = (rightPx[0] >= 253 && rightPx[1] <= 2 && rightPx[2] <= 2);
    if (!leftOk || !rightOk) {
        fprintf(stderr, "FAIL[3] Separate D32S8 corrupted depth or stencil! leftBGRA=(%u,%u,%u,%u) rightBGRA=(%u,%u,%u,%u)\n",
                leftPx[0], leftPx[1], leftPx[2], leftPx[3], rightPx[0], rightPx[1], rightPx[2], rightPx[3]);
        return 1;
    }
    printf("PASS[3]: Separate D32S8 (depth=A, stencil=B) targeted B's S8 plane & preserved B's D32 depth!\n");
    return 0;
}

static int testVolatileCoherentZeroRealloc(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    id<MTLBuffer> buf = [dev newBufferWithLength:64 * 1024 options:MTLResourceStorageModeShared];
    if (!buf || !buf.contents) { fprintf(stderr, "FAIL[4] alloc\n"); return 1; }
    memset(buf.contents, 0xA5, 64 * 1024);
    [buf setPurgeableState:MTLPurgeableStateVolatile];
    MTLPurgeableState stEmpty = [buf setPurgeableState:MTLPurgeableStateEmpty];
    MTLPurgeableState stBack = [buf setPurgeableState:MTLPurgeableStateNonVolatile];
    id<MTLBuffer> dst = [dev newBufferWithLength:64 * 1024 options:MTLResourceStorageModeShared];
    memset(dst.contents, 0xFF, 64 * 1024);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromBuffer:buf sourceOffset:0 toBuffer:dst destinationOffset:0 size:64 * 1024];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "FAIL[4] blit\n"); return 1; }
    const uint8_t *p = (const uint8_t *)dst.contents;
    const uint8_t expected = (stBack == MTLPurgeableStateEmpty) ? 0x00u : 0xA5u;
    for (size_t i = 0; i < 64 * 1024; i++) {
        if (p[i] != expected) {
            fprintf(stderr, "FAIL[4] byte mismatch at %zu: got=0x%02x exp=0x%02x (stEmpty=%lu stBack=%lu)\n",
                    i, p[i], expected, (unsigned long)stEmpty, (unsigned long)stBack);
            return 1;
        }
    }
    printf("PASS[4]: Volatile buffer empty->NonVolatile GPU-coherent readback (64 KiB exp=0x%02x, stEmpty=%lu stBack=%lu)\n",
           expected, (unsigned long)stEmpty, (unsigned long)stBack);
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = loadTargetDevice();
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShaders) options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: compile shaders: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        int rc = 0;
        rc |= testDrawTailAndFastState(dev, q, lib);
        rc |= testD32S8StencilOnlyPreservesDepth(dev, q, lib);
        rc |= testSeparateD32S8StencilPreservesDepth(dev, q, lib);
        rc |= testVolatileCoherentZeroRealloc(dev, q);
        if (rc == 0) {
            printf("\n=== Wave 5A Hardware Probe Summary: ALL 4/4 PASS ===\n");
        }
        return rc;
    }
}
