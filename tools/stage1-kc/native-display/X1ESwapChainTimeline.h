/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ESwapChainTimeline.h — 显示三缓冲背压与 VBlank/Swap 序列时间线对账器。
 *
 * 针对 Lenovo Yoga Slim 7x (2944x1840 @ 90 Hz OLED, VBlank = 11.11 ms, 3 帧预算 = 33.33 ms)：
 *   - 追踪 submittedSwapID / completedSwapID / activeScanoutSwapID，32 位回绕安全。
 *   - 支持 deferRelbuf 三缓冲背压（opt-in：x1e-defer-relbuf=1 / x1e-swap-timeline=1）。
 *   - 提供 onAbortSwap() 对账 swap_cancel / swap_cancel_all / abort_swap_gated()。
 *   - 与 X1ESurfaceFence（慢帧留旧帧）及 gScan.oldWrites 完全正交并存。
 */
#ifndef X1E_SWAP_CHAIN_TIMELINE_H
#define X1E_SWAP_CHAIN_TIMELINE_H

#include <stdint.h>

namespace x1e_gopswap {

static constexpr uint32_t kSwapWaitNonBlocking    = 1u << 31;
static constexpr uint32_t kSwapWaitModeMask       = ~kSwapWaitNonBlocking;
static constexpr uint32_t kSwapWaitBufferReleased = 0u;
static constexpr uint32_t kSwapWaitCompleted      = 1u;
static constexpr uint32_t kSwapWaitAllCompleted   = 2u;
static constexpr uint32_t kSwapWaitPowerOn        = 3u;
static constexpr uint32_t kSwapWaitPowerOff       = 4u;
static constexpr uint32_t kSwapWaitForVblank      = 1u << 3;

/* 90 Hz OLED: 1 VBlank = 11.111 ms, 3 VBlanks = 33.333 ms */
static constexpr uint32_t kDefaultRefreshHz      = 90u;
static constexpr uint64_t kDefaultInFlightWaitNs = 33333333ULL;

static constexpr uint64_t vblankPeriodNs(uint32_t refreshHz)
{
    const uint32_t hz = (refreshHz >= 30u && refreshHz <= 240u) ? refreshHz : kDefaultRefreshHz;
    return 1000000000ULL / hz;
}

static constexpr uint64_t maxInFlightWaitNs(uint32_t refreshHz)
{
    return 3ULL * vblankPeriodNs(refreshHz);
}

static constexpr bool isPowerWaitOption(uint32_t options)
{
    const uint32_t mode = options & kSwapWaitModeMask;
    return mode == kSwapWaitPowerOn || mode == kSwapWaitPowerOff;
}

static constexpr bool seqAtLeast(uint32_t a, uint32_t b)
{
    return static_cast<int32_t>(a - b) >= 0;
}

static constexpr bool seqAfter(uint32_t a, uint32_t b)
{
    return static_cast<int32_t>(a - b) > 0;
}

enum class WaitVerdict : uint8_t {
    CompleteNow = 0,
    NonBlockingBusy,
    BlockForRetirement,
    DelegatePowerState,
};

struct WaitDecision {
    WaitVerdict verdict           = WaitVerdict::CompleteNow;
    uint64_t    waitBudgetNs      = 0ULL;
    uint64_t    vblankCount       = 0ULL;
    uint64_t    vblankTimestampNs = 0ULL;
};

struct SwapChainTimeline {
    uint32_t submittedSwapID       = 0u;
    uint32_t completedSwapID       = 0u;
    uint32_t activeScanoutSwapID   = 0u;
    uint32_t refreshHz             = kDefaultRefreshHz;
    bool     deferRelbuf           = false;
    uint64_t vblankCount           = 0ULL;
    uint64_t lastVblankTimestampNs = 0ULL;
    uint32_t abortedIDs[4]         = {};
    uint8_t  abortedWrite          = 0u;
    bool     hasSubmitted          = false;
    bool     hasCompleted          = false;
    uint64_t abortReconcileCount   = 0ULL;

    constexpr void reset(uint32_t hz = kDefaultRefreshHz)
    {
        *this = SwapChainTimeline{};
        refreshHz = (hz >= 30u && hz <= 240u) ? hz : kDefaultRefreshHz;
    }

    constexpr void setActiveScanout(uint32_t swapID) { activeScanoutSwapID = swapID; }
    constexpr void setDeferRelbuf(bool enabled) { deferRelbuf = enabled; }

    constexpr bool isAborted(uint32_t swapID) const
    {
        if (!swapID) return false;
        for (uint32_t id : abortedIDs) {
            if (id == swapID) return true;
        }
        return false;
    }

    constexpr void noteVblank(uint64_t timestampNs)
    {
        ++vblankCount;
        lastVblankTimestampNs = timestampNs;
    }

    constexpr void noteSubmit(uint32_t swapID)
    {
        if (!swapID) return;
        for (uint32_t &id : abortedIDs) {
            if (id == swapID) id = 0u;
        }
        if (!hasSubmitted || seqAfter(swapID, submittedSwapID)) {
            submittedSwapID = swapID;
            hasSubmitted = true;
        }
    }

    constexpr void syncCompleted(uint32_t completedID)
    {
        if (!completedID) return;
        if (!hasCompleted || seqAfter(completedID, completedSwapID)) {
            completedSwapID = completedID;
            hasCompleted = true;
        }
        if (!hasSubmitted || seqAfter(completedSwapID, submittedSwapID)) {
            submittedSwapID = completedSwapID;
            hasSubmitted = true;
        }
        for (uint32_t &id : abortedIDs) {
            if (id && seqAtLeast(completedSwapID, id)) id = 0u;
        }
    }

    constexpr void reconcileIdleQueue()
    {
        if (hasSubmitted && (!hasCompleted || seqAfter(submittedSwapID, completedSwapID))) {
            completedSwapID = submittedSwapID;
            hasCompleted = true;
        }
        for (uint32_t &id : abortedIDs) id = 0u;
    }

    /* 处理 abort_swap_gated() / swap_cancel / swap_cancel_all，防止等待者永久挂死 */
    constexpr void onAbortSwap(uint32_t abortedID, bool queueStillActive)
    {
        ++abortReconcileCount;
        if (!queueStillActive) {
            if (hasSubmitted) reconcileIdleQueue();
            else if (abortedID) syncCompleted(abortedID);
            return;
        }
        if (!abortedID) return;
        const uint32_t nextAfterCompleted =
            hasCompleted ? (completedSwapID == UINT32_MAX ? 1u : completedSwapID + 1u) : 0u;
        if (hasCompleted && abortedID == nextAfterCompleted) {
            syncCompleted(abortedID);
            return;
        }
        if (!isAborted(abortedID)) {
            abortedIDs[abortedWrite & 3u] = abortedID;
            abortedWrite = static_cast<uint8_t>((abortedWrite + 1u) & 3u);
        }
    }

    constexpr uint32_t inFlightCount() const
    {
        if (!hasSubmitted) return 0u;
        if (!hasCompleted) return 1u;
        const int32_t diff = static_cast<int32_t>(submittedSwapID - completedSwapID);
        return (diff > 0) ? static_cast<uint32_t>(diff) : 0u;
    }

    constexpr WaitDecision evaluateWait(uint32_t targetSwapID, uint32_t options) const
    {
        WaitDecision d{};
        d.vblankCount = vblankCount;
        d.vblankTimestampNs = lastVblankTimestampNs;
        d.waitBudgetNs = maxInFlightWaitNs(refreshHz);

        if (isPowerWaitOption(options)) {
            d.verdict = WaitVerdict::DelegatePowerState;
            d.waitBudgetNs = 0ULL;
            return d;
        }
        const bool nonBlocking = (options & kSwapWaitNonBlocking) != 0u;
        const uint32_t mode = options & kSwapWaitModeMask;
        const bool waitAll = (mode == kSwapWaitAllCompleted);
        const bool waitReleased = (mode == kSwapWaitBufferReleased);

        if (!hasSubmitted || (targetSwapID && isAborted(targetSwapID))) {
            d.verdict = WaitVerdict::CompleteNow;
            d.waitBudgetNs = 0ULL;
            return d;
        }

        const uint32_t effectiveTarget =
            (waitAll || targetSwapID == 0u) ? submittedSwapID : targetSwapID;
        const bool retired = hasCompleted && seqAtLeast(completedSwapID, effectiveTarget);
        const bool scanoutFree = !deferRelbuf || !waitReleased ||
                                 (activeScanoutSwapID == 0u || activeScanoutSwapID != effectiveTarget);

        if (retired && scanoutFree) {
            d.verdict = WaitVerdict::CompleteNow;
            d.waitBudgetNs = 0ULL;
            return d;
        }
        d.verdict = nonBlocking ? WaitVerdict::NonBlockingBusy : WaitVerdict::BlockForRetirement;
        return d;
    }
};

} /* namespace x1e_gopswap */

#endif /* X1E_SWAP_CHAIN_TIMELINE_H */
