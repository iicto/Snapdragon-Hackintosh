// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EDpuFlushGuard.h: Surface-X2 rc25/rc26 style CTL_0 FLUSH coalescing & self-healing guard.
//
// Prevents overlapping DPU CTL_0 FLUSH writes (e.g., VIG0/VIG1 display flip vs DMA0/DMA1 hardware
// cursor vs CTL_LAYER/LM0/LM1/PCC updates) from clobbering still-pending flush bits on overwrite-style
// CTL hardware before the next VSYNC latches them.
//
// Panel-refresh agnostic (works identically at 60 Hz and Yoga Slim 7x's 90 Hz ceiling).

#ifndef X1E_DPU_FLUSH_GUARD_H
#define X1E_DPU_FLUSH_GUARD_H

#include <stdint.h>

namespace x1e_dpu {

static constexpr uint32_t kCtl0Offset = 0x15000u;
static constexpr uint32_t kCtlFlushOffset = 0x18u;
static constexpr uint32_t kCtl0FlushReg = kCtl0Offset + kCtlFlushOffset;

// Valid QCOM DPU CTL_0 FLUSH bits that may stay pending across concurrent flip / cursor / mixer updates:
//   BIT(0..1):   VIG_0, VIG_1
//   BIT(2):      RGB_0 (boot/legacy pipe if armed)
//   BIT(6..7):   LM_0, LM_1
//   BIT(11..12): DMA_0, DMA_1 (hardware cursor split halves)
//   BIT(17):     CTL (double-buffered CTL_LAYER / FETCH_PIPE_ACTIVE)
//   BIT(28..29): DSPP_0 / DSPP_1 PCC colour correction (if staged)
static constexpr uint32_t kCtl0FlushKnownMask =
    (1u << 0) | (1u << 1) | (1u << 2) |
    (1u << 6) | (1u << 7) |
    (1u << 11) | (1u << 12) |
    (1u << 17) |
    (1u << 28) | (1u << 29);

static constexpr uint32_t kCtl0FlushVigMask = (1u << 0) | (1u << 1);
static constexpr uint32_t kCtl0FlushCursorMask = (1u << 11) | (1u << 12);

struct FlushCoalesceStats {
    uint64_t writes;
    uint64_t mergedCount;
    uint64_t rescuedCursorBits;
    uint64_t rescuedVigBits;
    uint64_t rescuedCtlBits;
    uint32_t lastPending;
    uint32_t lastWritten;
};

static inline uint32_t mergeCtl0Flush(uint32_t pendingRaw, uint32_t requested)
{
    const uint32_t pendingSafe = pendingRaw & kCtl0FlushKnownMask;
    const uint32_t reqSafe = requested & kCtl0FlushKnownMask;
    return pendingSafe | reqSafe;
}

static inline bool hasUnrequestedPending(uint32_t pendingRaw, uint32_t requested)
{
    const uint32_t pendingSafe = pendingRaw & kCtl0FlushKnownMask;
    const uint32_t reqSafe = requested & kCtl0FlushKnownMask;
    return (pendingSafe & ~reqSafe) != 0u;
}

static inline uint32_t recordFlushCoalesce(FlushCoalesceStats *stats,
                                           uint32_t pendingRaw,
                                           uint32_t requested)
{
    const uint32_t pendingSafe = pendingRaw & kCtl0FlushKnownMask;
    const uint32_t reqSafe = requested & kCtl0FlushKnownMask;
    const uint32_t rescued = pendingSafe & ~reqSafe;
    const uint32_t combined = pendingSafe | reqSafe;
    if (stats) {
        stats->writes++;
        if (rescued != 0u) {
            stats->mergedCount++;
            if (rescued & kCtl0FlushCursorMask)
                stats->rescuedCursorBits++;
            if (rescued & kCtl0FlushVigMask)
                stats->rescuedVigBits++;
            if (rescued & (1u << 17))
                stats->rescuedCtlBits++;
        }
        stats->lastPending = pendingSafe;
        stats->lastWritten = combined;
    }
    return combined;
}

#if defined(__aarch64__) || defined(__arm64__)
static inline void dpuFlushBarrier()
{
    __asm__ volatile("dsb sy" ::: "memory");
}
#else
static inline void dpuFlushBarrier()
{
}
#endif

static inline uint32_t ctl0FlushMerged(volatile uint32_t *mdp,
                                       uint32_t requested,
                                       FlushCoalesceStats *stats = nullptr)
{
    if (!mdp)
        return 0u;
    const uint32_t idx = kCtl0FlushReg / 4u;
    const uint32_t pending = mdp[idx];
    const uint32_t combined = recordFlushCoalesce(stats, pending, requested);
    mdp[idx] = combined;
    dpuFlushBarrier();
    return combined;
}

} // namespace x1e_dpu

#endif // X1E_DPU_FLUSH_GUARD_H
