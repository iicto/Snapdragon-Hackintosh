/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EGpuAdaptiveCaps.h — 32 GiB UMA 自适应 Adreno X1-85 GPU 内存水位计算。
 *
 * 目标规格（Yoga Slim 7x 32 GiB 物理内存）：
 *   - globalCapBytes    : 12 GiB (严格低于系统可用上限，保留 >= 20 GiB 给 macOS 与应用)
 *   - pagedCapBytes     : 10 GiB
 *   - wsReserveBytes    :  2 GiB (WindowServer 合成预留)
 *   - singleClientBytes :  8..9 GiB (按物理内存自适应，16 GiB 机型保守收缩)
 *
 * 硬红线：彻底剥离 SM8750 Region1 WC，不修改任何 OwnedCoherent / Method 22 属性。
 */
#ifndef X1E_GPU_ADAPTIVE_CAPS_H
#define X1E_GPU_ADAPTIVE_CAPS_H

#include <stdint.h>

namespace x1e_gpu {

static constexpr uint64_t kGpuGiB = 1024ULL * 1024ULL * 1024ULL;

struct GpuAdaptiveCaps {
    uint64_t totalRamBytes     = 0ULL;
    uint64_t globalCapBytes    = 0ULL;
    uint64_t pagedCapBytes     = 0ULL;
    uint64_t wsReserveBytes    = 0ULL;
    uint64_t singleClientBytes = 0ULL;
    uint64_t maxBoBytes        = 0ULL;
};

static inline GpuAdaptiveCaps computeGpuAdaptiveCaps(uint64_t totalRamBytes, bool bigVaSlice)
{
    GpuAdaptiveCaps c{};
    c.totalRamBytes = totalRamBytes;

    if (totalRamBytes >= 30ULL * kGpuGiB) {
        /* 32 GiB UMA (Yoga Slim 7x) */
        c.globalCapBytes    = 12ULL * kGpuGiB;
        c.pagedCapBytes     = 10ULL * kGpuGiB;
        c.wsReserveBytes    = 2ULL * kGpuGiB;
        c.singleClientBytes = bigVaSlice ? (9ULL * kGpuGiB) : (8ULL * kGpuGiB);
        c.maxBoBytes        = bigVaSlice ? (2ULL * kGpuGiB) : (1ULL * kGpuGiB);
    } else if (totalRamBytes >= 14ULL * kGpuGiB) {
        /* 16 GiB UMA 保守水位 */
        c.globalCapBytes    = 6ULL * kGpuGiB;
        c.pagedCapBytes     = 5ULL * kGpuGiB;
        c.wsReserveBytes    = 1ULL * kGpuGiB;
        c.singleClientBytes = 4ULL * kGpuGiB;
        c.maxBoBytes        = 1ULL * kGpuGiB;
    } else {
        /* 低内存兜底 */
        c.globalCapBytes    = 3ULL * kGpuGiB;
        c.pagedCapBytes     = 2ULL * kGpuGiB;
        c.wsReserveBytes    = 1ULL * kGpuGiB;
        c.singleClientBytes = 2ULL * kGpuGiB;
        c.maxBoBytes        = 512ULL * 1024ULL * 1024ULL;
    }
    return c;
}

} /* namespace x1e_gpu */

#endif /* X1E_GPU_ADAPTIVE_CAPS_H */
