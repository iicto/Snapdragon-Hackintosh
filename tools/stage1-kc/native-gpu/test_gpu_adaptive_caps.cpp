/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "X1EGpuAdaptiveCaps.h"
#include <assert.h>
#include <stdio.h>

int main() {
    using namespace x1e_gpu;

    /* 32 GiB Yoga Slim 7x */
    auto c32 = computeGpuAdaptiveCaps(32ULL * kGpuGiB, true);
    assert(c32.globalCapBytes == 12ULL * kGpuGiB);
    assert(c32.pagedCapBytes == 10ULL * kGpuGiB);
    assert(c32.wsReserveBytes == 2ULL * kGpuGiB);
    assert(c32.singleClientBytes == 9ULL * kGpuGiB);
    assert(c32.maxBoBytes == 2ULL * kGpuGiB);

    auto c32Std = computeGpuAdaptiveCaps(32ULL * kGpuGiB, false);
    assert(c32Std.singleClientBytes == 8ULL * kGpuGiB);
    assert(c32Std.maxBoBytes == 1ULL * kGpuGiB);

    /* 16 GiB 保守水位 */
    auto c16 = computeGpuAdaptiveCaps(16ULL * kGpuGiB, true);
    assert(c16.globalCapBytes == 6ULL * kGpuGiB);
    assert(c16.pagedCapBytes == 5ULL * kGpuGiB);
    assert(c16.wsReserveBytes == 1ULL * kGpuGiB);
    assert(c16.singleClientBytes == 4ULL * kGpuGiB);

    /* 8 GiB 兜底 */
    auto c8 = computeGpuAdaptiveCaps(8ULL * kGpuGiB, false);
    assert(c8.globalCapBytes == 3ULL * kGpuGiB);
    assert(c8.maxBoBytes == 512ULL * 1024ULL * 1024ULL);

    puts("test_gpu_adaptive_caps: PASS");
    return 0;
}
