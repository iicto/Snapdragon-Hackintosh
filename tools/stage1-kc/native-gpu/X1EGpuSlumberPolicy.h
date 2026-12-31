// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGpuSlumberPolicy.h: Clean-room GMU Slumber entry/wake policy & timestamp
// interpolation helpers for Adreno X1-85 (shared with host unit tests).

#ifndef X1E_GPU_SLUMBER_POLICY_H
#define X1E_GPU_SLUMBER_POLICY_H

#include <stdint.h>

namespace x1e_slumber {

struct X1EGpuSlumberConfig {
    uint32_t mode;            // 0 = disabled, 1 = auto runtime slumber
    uint32_t idleThresholdMs; // minimum GPU idle duration before runtime slumber
};

struct X1EGpuSlumberInput {
    bool     slumberEnabled;
    bool     currentlySlumbering;
    bool     systemSleeping;
    bool     displayOff;
    bool     ringBusy;
    bool     submitPending;
    bool     inputActive;
    bool     swapActive;
    bool     computeActive;
    int32_t  oppLock;             // >= 0 locks a fixed OPP (blocks runtime slumber)
    uint32_t ddrBwFloorIdx;       // >= 6 requests GMU DDR bandwidth vote, avoid slumber
    uint64_t idleDurationMs;
    uint32_t consecutiveFailures;
};

enum class X1EGpuSlumberAction : uint32_t {
    kNone  = 0u,
    kEnter = 1u,
    kWake  = 2u,
};

enum SlumberBlockReason : uint32_t {
    kBlockNone       = 0u,
    kBlockDisabled   = 1u,
    kBlockOppLock    = 2u,
    kBlockFailures   = 3u,
    kBlockRingBusy   = 4u,
    kBlockSubmit     = 5u,
    kBlockInput      = 6u,
    kBlockSwap       = 7u,
    kBlockCompute    = 8u,
    kBlockDdrFloor   = 9u,
    kBlockIdleWindow = 10u,
    kBlockCount      = 11u,
};

static constexpr uint32_t kDefaultIdleThresholdMs = 500u;
static constexpr uint32_t kBatteryIdleThresholdMs = 200u;
static constexpr uint32_t kLowPowerIdleThresholdMs = 150u;
static constexpr uint32_t kMinIdleThresholdMs     = 100u;
static constexpr uint32_t kMaxIdleThresholdMs     = 10000u;
static constexpr uint32_t kMaxConsecutiveFailures = 3u;
static constexpr uint32_t kDdrBwFloorBlockIdx     = 6u;

static inline uint32_t sanitizeIdleThresholdMs(uint32_t ms)
{
    if (ms < kMinIdleThresholdMs)
        return kMinIdleThresholdMs;
    if (ms > kMaxIdleThresholdMs)
        return kMaxIdleThresholdMs;
    return ms;
}

// Classifies the primary reason runtime Slumber did not enter on a non-slumbering slice.
static inline SlumberBlockReason classifySlumberBlocker(const X1EGpuSlumberConfig &rawCfg,
                                                        const X1EGpuSlumberInput &in)
{
    if (in.currentlySlumbering || in.systemSleeping)
        return kBlockNone;
    if (!in.slumberEnabled || rawCfg.mode == 0u)
        return kBlockDisabled;
    if (in.oppLock >= 0)
        return kBlockOppLock;
    if (in.consecutiveFailures >= kMaxConsecutiveFailures)
        return kBlockFailures;
    if (in.ringBusy)
        return kBlockRingBusy;
    if (in.submitPending)
        return kBlockSubmit;
    if (in.inputActive)
        return kBlockInput;
    if (in.swapActive)
        return kBlockSwap;
    if (in.computeActive)
        return kBlockCompute;
    if (in.ddrBwFloorIdx >= kDdrBwFloorBlockIdx)
        return kBlockDdrFloor;
    const uint32_t thresholdMs = sanitizeIdleThresholdMs(rawCfg.idleThresholdMs);
    if (!in.displayOff && in.idleDurationMs < thresholdMs)
        return kBlockIdleWindow;
    return kBlockNone;
}

static inline X1EGpuSlumberAction evaluateSlumberAction(const X1EGpuSlumberConfig &rawCfg,
                                                        const X1EGpuSlumberInput &in)
{
    const uint32_t thresholdMs = sanitizeIdleThresholdMs(rawCfg.idleThresholdMs);

    if (in.systemSleeping) {
        return in.currentlySlumbering ? X1EGpuSlumberAction::kNone
                                      : X1EGpuSlumberAction::kEnter;
    }

    const bool runtimeAllowed = in.slumberEnabled &&
                                (rawCfg.mode != 0u) &&
                                (in.oppLock < 0) &&
                                (in.consecutiveFailures < kMaxConsecutiveFailures);
    if (!runtimeAllowed) {
        return in.currentlySlumbering ? X1EGpuSlumberAction::kWake
                                      : X1EGpuSlumberAction::kNone;
    }

    const bool urgentWork = in.submitPending ||
                            in.inputActive ||
                            in.swapActive ||
                            in.computeActive ||
                            (in.ddrBwFloorIdx >= kDdrBwFloorBlockIdx);

    if (in.currentlySlumbering) {
        return urgentWork ? X1EGpuSlumberAction::kWake
                          : X1EGpuSlumberAction::kNone;
    }

    if (in.ringBusy || urgentWork)
        return X1EGpuSlumberAction::kNone;

    if (in.displayOff || in.idleDurationMs >= thresholdMs)
        return X1EGpuSlumberAction::kEnter;

    return X1EGpuSlumberAction::kNone;
}

// Adreno CP_ALWAYS_ON_COUNTER runs off the 19.2 MHz XO clock shared with ARM CNTVCT_EL0.
// When GX is power-collapsed in Slumber, interpolate monotonically without reading GX MMIO.
static inline uint64_t interpolateAlwaysOnCounter(uint64_t savedGpuTicks,
                                                  uint64_t enterCntvct,
                                                  uint64_t nowCntvct)
{
    const uint64_t delta = (nowCntvct > enterCntvct) ? (nowCntvct - enterCntvct) : 0ULL;
    return savedGpuTicks + delta;
}

// Overflow-safe tick delta conversion (avoids (delta * scale) uint64 wraparound).
static inline uint64_t ticksToScaled(uint64_t startTicks, uint64_t endTicks,
                                     uint64_t freqHz, uint64_t scale)
{
    if (endTicks <= startTicks || freqHz == 0ULL)
        return 0ULL;
    const uint64_t delta = endTicks - startTicks;
    return (delta / freqHz) * scale + (((delta % freqHz) * scale) / freqHz);
}

static inline uint64_t ticksToMs(uint64_t startTicks, uint64_t endTicks, uint64_t freqHz)
{
    return ticksToScaled(startTicks, endTicks, freqHz, 1000ULL);
}

static inline uint64_t ticksToUs(uint64_t startTicks, uint64_t endTicks, uint64_t freqHz)
{
    return ticksToScaled(startTicks, endTicks, freqHz, 1000000ULL);
}

// Adaptive GPU DCVS sleep interval: stays at 10 ms (90 Hz aligned) when active or
// approaching Slumber entry, and relaxes cleanly when Slumbering or deeply idle
// (woken immediately via wakeupDcvsThread() on any submit/swap/compute/sleep event).
static inline uint32_t dcvsSleepMs(bool systemSleeping,
                                   bool isSlumbering,
                                   uint64_t idleDurationMs,
                                   bool slumberEnabled,
                                   bool atMinOpp)
{
    if (systemSleeping)
        return 500u;
    if (isSlumbering)
        return 250u;
    if (!slumberEnabled && atMinOpp && idleDurationMs >= 500ULL)
        return 50u;
    return 10u;
}

// Adaptive Slumber hysteresis & short-sleep backoff:
// Waking Adreno X1-85 GX from Slumber runs CM3 warm boot + ME_INIT + preempt prime (~5-7 ms).
// When periodic light activity wakes GX after a short nap (< kShortSleepMs), exponentially widen
// the idle-entry threshold (1x -> 2x -> 4x -> 8x, capped at kMaxBackoffThresholdMs) so GX stops
// thrashing. Sustained deep naps (>= kGoodSleepMs) step the threshold back down cleanly.
struct SlumberHysteresis {
    static constexpr uint64_t kShortSleepMs          = 250u;
    static constexpr uint64_t kGoodSleepMs           = 1500u;
    static constexpr uint32_t kMaxBackoffShift       = 3u;
    static constexpr uint32_t kMaxBackoffThresholdMs = 4000u;

    uint32_t backoffShift = 0u;
    uint32_t shortSleeps  = 0u;
    uint64_t lastSleepMs  = 0ULL;

    void reset()
    {
        backoffShift = 0u;
        shortSleeps = 0u;
        lastSleepMs = 0ULL;
    }

    uint32_t effectiveThresholdMs(uint32_t baseThresholdMs) const
    {
        const uint32_t base = sanitizeIdleThresholdMs(baseThresholdMs);
        const uint64_t scaled = static_cast<uint64_t>(base) << backoffShift;
        if (scaled > kMaxBackoffThresholdMs)
            return kMaxBackoffThresholdMs;
        return static_cast<uint32_t>(scaled);
    }

    // Returns true if the wake qualified as a short-sleep thrash event.
    bool recordWake(uint64_t sleepDurationMs)
    {
        lastSleepMs = sleepDurationMs;
        if (sleepDurationMs < kShortSleepMs) {
            shortSleeps++;
            if (backoffShift < kMaxBackoffShift)
                backoffShift++;
            return true;
        }
        if (sleepDurationMs >= kGoodSleepMs && backoffShift > 0u) {
            backoffShift--;
        }
        return false;
    }
};

} // namespace x1e_slumber

#endif // X1E_GPU_SLUMBER_POLICY_H
