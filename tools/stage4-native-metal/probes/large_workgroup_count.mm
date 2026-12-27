// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -O2 -std=c++17 -fobjc-arc large_workgroup_count.mm -framework Foundation -framework Metal \
//     -o large_workgroup_count
//
// Wave 2 B4 regression probe: dispatch > 65535 threadgroups (70000 x 1 x 1) to verify Mesa ir3
// does not truncate workgroup_id multiplication to 16-bit and overwrite index 0..4463.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdint>
#include <cstdio>

static NSString *const kSource = @R"(#include <metal_stdlib>
using namespace metal;
kernel void write_wgid(device uint *out [[buffer(0)]],
                       uint wg [[threadgroup_position_in_grid]],
                       uint tid [[thread_position_in_threadgroup]]) {
    uint idx = wg * 1u + tid;
    out[idx] = wg + 1u;
})";

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::fprintf(stderr, "no MTLDevice\n");
            return 2;
        }
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:kSource options:nil error:&error];
        id<MTLFunction> fn = [lib newFunctionWithName:@"write_wgid"];
        id<MTLComputePipelineState> pso = [device newComputePipelineStateWithFunction:fn error:&error];
        if (!pso) {
            std::fprintf(stderr, "pipeline error: %s\n", error ? error.localizedDescription.UTF8String : "unknown");
            return 2;
        }
        constexpr uint32_t kGroups = 70000u;
        id<MTLBuffer> buf = [device newBufferWithLength:kGroups * sizeof(uint32_t)
                                                options:MTLResourceStorageModeShared];
        auto *ptr = static_cast<uint32_t *>(buf.contents);
        for (uint32_t i = 0; i < kGroups; ++i) ptr[i] = 0u;

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:buf offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(kGroups, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.error) {
            std::fprintf(stderr, "cmdbuf error: %s\n", cb.error.localizedDescription.UTF8String);
            return 2;
        }

        uint32_t bad = 0u;
        for (uint32_t i = 0; i < kGroups; ++i) {
            if (ptr[i] != i + 1u) {
                if (bad < 8u) {
                    std::fprintf(stderr, "mismatch at %u: got %u expected %u\n", i, ptr[i], i + 1u);
                }
                ++bad;
            }
        }
        std::printf("large_workgroup_count (%u groups on %s): bad=%u\n",
                    kGroups, device.name.UTF8String, bad);
        return bad == 0u ? 0 : 1;
    }
}
