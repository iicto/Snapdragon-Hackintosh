// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGpuDcvsPolicy.h: Clean-room pure DCVS decision policy for Adreno X1-85
// (90 Hz frame-budget aware with swap-activity floor & runtime sysctl overrides).

#ifndef X1E_GPU_DCVS_POLICY_H
#define X1E_GPU_DCVS_POLICY_H

#include <stdint.h>

namespace x1e_dcvs {

static constexpr uint32_t kMinSafeOpp  = 1u;
static constexpr uint32_t kMaxSafeOpp  = 11u;
static constexpr uint32_t kMaxTableOpp = 13u;
static constexpr uint32_t kNumOpps     = 14u;

struct X1EDcvsParams {
    uint32_t minOpp;
    uint32_t maxOpp;
    uint32_t wakeOpp;
    uint32_t targetPct;
    uint32_t swapFloorOpp; // 0 = disabled, otherwise 1..11 (e.g. 9 = 1000 MHz)
    uint32_t oppLock;      // 0 = auto, 1..11 = force fixed OPP
    uint64_t swapHoldNs;   // keep swap floor active for this long after last swap (e.g. 120 ms)
    uint64_t idleFloorNs;  // drop to minOpp after this long without work (e.g. 80 ms)
    uint64_t wakeBoostNs;  // wake boost window (e.g. 50 ms)
};

struct X1EDcvsState {
    uint32_t curOpp;
    bool     idle;
    uint32_t downCount;
    uint32_t holdAfterUp;
    uint64_t runNs;
    uint64_t idleSinceNs;
    uint64_t lastSwapNs;
    uint64_t wakeEndNs;
    bool     hasLastSwap;
};

struct X1EDcvsSample {
    uint64_t nowNs;
    uint64_t dtNs;
    uint64_t busyNs;
    uint64_t swapDelta;
    bool     ringBusy;
    bool     thermalPressure = false;
};

struct X1EDcvsDecision {
    uint32_t wantOpp;
    bool     wakeBoosted;
    bool     swapFloorActive;
    bool     locked;
    bool     pressureCapped = false;
};

static inline uint32_t clampBoostUnderThermalPressure(uint32_t curOpp, uint32_t wantOpp,
                                                      bool thermalPressure)
{
    if (thermalPressure && wantOpp > curOpp + 1u)
        return curOpp + 1u;
    return wantOpp;
}

static inline uint32_t clampOpp(uint32_t opp, uint32_t lo, uint32_t hi)
{
    if (opp < lo) return lo;
    if (opp > hi) return hi;
    return opp;
}

static inline uint32_t tableMaxOpp(uint32_t oppCount)
{
    if (oppCount <= kMinSafeOpp)
        return kMinSafeOpp;
    const uint32_t last = oppCount - 1u;
    return (last < kMaxTableOpp) ? last : kMaxTableOpp;
}

static inline uint32_t oppForMHz(const uint32_t *mhzTable, uint32_t count,
                                 uint64_t mhz, uint32_t minOpp, uint32_t maxOpp)
{
    const uint32_t tMax = tableMaxOpp(count);
    uint32_t lo = clampOpp(minOpp, kMinSafeOpp, tMax);
    uint32_t hi = clampOpp(maxOpp, lo, tMax);
    if (hi >= count) hi = count - 1u;
    for (uint32_t i = lo; i <= hi; i++) {
        if (static_cast<uint64_t>(mhzTable[i]) >= mhz)
            return i;
    }
    return hi;
}

static inline X1EDcvsDecision x1eDcvsStep(const uint32_t *mhzTable, uint32_t oppCount,
                                          const X1EDcvsParams &rawParams,
                                          X1EDcvsState &st, const X1EDcvsSample &s)
{
    X1EDcvsDecision out = { st.curOpp, false, false, false };
    if (!s.dtNs || !mhzTable || oppCount <= kMinSafeOpp)
        return out;

    const uint32_t tMax = tableMaxOpp(oppCount);
    const uint32_t minOpp = clampOpp(rawParams.minOpp, kMinSafeOpp, tMax);
    const uint32_t maxOpp = clampOpp(rawParams.maxOpp, minOpp, tMax);
    const uint32_t wakeOpp = clampOpp(rawParams.wakeOpp, minOpp, maxOpp);
    uint32_t targetPct = rawParams.targetPct;
    if (targetPct < 10u) targetPct = 10u;
    if (targetPct > 90u) targetPct = 90u;

    uint32_t cur = clampOpp(st.curOpp, minOpp, maxOpp);

    if (rawParams.oppLock > 0u) {
        const uint32_t lockedOpp = clampOpp(rawParams.oppLock, minOpp, maxOpp);
        st.downCount = 0u;
        st.holdAfterUp = 0u;
        st.idle = false;
        st.idleSinceNs = s.nowNs;
        out.wantOpp = lockedOpp;
        out.locked = true;
        return out;
    }

    if (s.swapDelta > 0ULL) {
        st.lastSwapNs = s.nowNs;
        st.hasLastSwap = true;
    }

    const bool swapActive = (rawParams.swapFloorOpp > 0u) &&
        ((s.swapDelta > 0ULL) ||
         (st.hasLastSwap && s.nowNs >= st.lastSwapNs && (s.nowNs - st.lastSwapNs) <= rawParams.swapHoldNs));

    const uint64_t busyNs = (s.busyNs > s.dtNs) ? s.dtNs : s.busyNs;
    const bool active = (busyNs * 100ULL >= s.dtNs) || s.ringBusy || (s.swapDelta > 0ULL);

    // 借鉴 onepluspad-2pro-macos c457af4：无显示帧超过 70 ms 的纯计算/Metal 负载由 CPU 同步等待，
    // 将目标负载收紧至 45%（BusyAlone）以迅速拉高频率缩短 CPU 等待，恢复屏幕刷新后立即切回原 targetPct 省电。
    static constexpr uint64_t kAloneNs      = 70000000ULL;
    static constexpr uint32_t kBusyAlonePct = 45u;
    const bool noDisplayRecent = !swapActive && (s.swapDelta == 0ULL) &&
        (!st.hasLastSwap || (s.nowNs >= st.lastSwapNs && (s.nowNs - st.lastSwapNs) >= kAloneNs));
    const uint32_t effTargetPct = (active && noDisplayRecent && !s.thermalPressure && targetPct > kBusyAlonePct)
        ? kBusyAlonePct : targetPct;

    const uint32_t curMHz = mhzTable[cur];
    const uint64_t needMHz = (busyNs * static_cast<uint64_t>(curMHz) * 100ULL) /
                             (s.dtNs * static_cast<uint64_t>(effTargetPct));
    st.runNs = (busyNs * 100ULL >= s.dtNs * 95ULL) ? (st.runNs + s.dtNs) : 0ULL;

    uint32_t want = cur;
    bool rested = false;
    if (busyNs * 100ULL > s.dtNs * 85ULL || st.runNs >= 50000000ULL) {
        want = maxOpp;
    } else {
        const uint32_t upOpp = oppForMHz(mhzTable, oppCount, (needMHz * 11ULL) / 10ULL, minOpp, maxOpp);
        if (upOpp > cur) {
            want = upOpp;
        } else if (active) {
            if (cur > minOpp) {
                const uint32_t lowerMHz = mhzTable[cur - 1u];
                if (needMHz * 10ULL <= static_cast<uint64_t>(lowerMHz) * 8ULL) {
                    if (++st.downCount >= 4u + st.holdAfterUp)
                        want = cur - 1u;
                } else {
                    st.downCount = 0u;
                }
            } else {
                st.downCount = 0u;
            }
        } else {
            const uint64_t quietNs = (s.nowNs >= st.idleSinceNs) ? (s.nowNs - st.idleSinceNs) : 0ULL;
            if (quietNs >= rawParams.idleFloorNs) {
                want = minOpp;
                rested = true;
            }
        }
    }

    if (active)
        st.idleSinceNs = s.nowNs;
    if (rested && !swapActive)
        st.idle = true;
    if (active && st.idle) {
        st.idle = false;
        st.wakeEndNs = s.nowNs + rawParams.wakeBoostNs;
        out.wakeBoosted = true;
    }
    if (s.nowNs < st.wakeEndNs && want < wakeOpp)
        want = wakeOpp;

    if (swapActive) {
        const uint32_t swapFloor = clampOpp(rawParams.swapFloorOpp, minOpp, maxOpp);
        if (want < swapFloor) {
            want = swapFloor;
            st.downCount = 0u;
        }
        out.swapFloorActive = true;
    }

    want = clampOpp(want, minOpp, maxOpp);
    if (s.thermalPressure && want > cur + 1u) {
        want = cur + 1u;
        out.pressureCapped = true;
    }
    out.wantOpp = want;
    return out;
}

// Effective mode values mirror x1e_power::EffectiveMode (0=perf, 1=eff, 2=lowpwr)
// to keep X1EGpuDcvsPolicy.h self-contained for standalone host tests.
struct X1EGpuPowerKnobs {
    uint32_t swapFloorOpp;
    uint32_t animFloorOpp;
    uint32_t inputFloorOpp;
    uint32_t maxOppCeiling; // Hard upper OPP ceiling (Low-Power defaults to OPP 3 = 550 MHz)
    int32_t  ddrFloor;
    int32_t  slumberMode;
    uint32_t slumberMs;
    bool     allowMinOpp1;
};

static inline X1EGpuPowerKnobs resolvePowerProfileKnobs(uint32_t effectiveMode,
                                                        uint32_t effMaxOpp,
                                                        int32_t  rtSwapOpp,
                                                        int32_t  rtAnimOpp,
                                                        int32_t  rtDdrFloor,
                                                        int32_t  rtSlumberMode,
                                                        int32_t  rtSlumberMs,
                                                        bool     explicitSlumberMode,
                                                        bool     explicitSlumberMs,
                                                        uint32_t lpmMaxOpp = 3u)
{
    const uint32_t safeSwap = (rtSwapOpp > 0) ? static_cast<uint32_t>(rtSwapOpp) : 0u;
    const uint32_t safeAnim = (rtAnimOpp > 0) ? static_cast<uint32_t>(rtAnimOpp) : 0u;
    const uint32_t baseMs   = (rtSlumberMs >= 100 && rtSlumberMs <= 10000)
        ? static_cast<uint32_t>(rtSlumberMs) : 500u;

    X1EGpuPowerKnobs out{};
    if (effectiveMode == 0u) {
        // AC / Performance: preserve exact mainline tuning.
        out.swapFloorOpp  = safeSwap;
        out.animFloorOpp  = safeAnim;
        out.inputFloorOpp = effMaxOpp;
        out.maxOppCeiling = effMaxOpp;
        out.ddrFloor      = rtDdrFloor;
        out.slumberMode   = rtSlumberMode;
        out.slumberMs     = baseMs;
        out.allowMinOpp1  = (rtSlumberMode > 0);
        return out;
    }

    if (effectiveMode == 1u) {
        // Battery / Efficiency: lower idle/swap/anim floors, release idle DDR floor,
        // and enable runtime GX Slumber with a 200 ms threshold unless explicitly overridden.
        out.swapFloorOpp  = (safeSwap > 2u) ? 2u : safeSwap; // <= 390 MHz
        out.animFloorOpp  = (safeAnim > 4u) ? 4u : safeAnim; // <= 687 MHz
        out.inputFloorOpp = (effMaxOpp > 6u) ? 6u : effMaxOpp; // <= 800 MHz
        out.maxOppCeiling = effMaxOpp;
        out.ddrFloor      = 0;
        out.slumberMode   = explicitSlumberMode ? rtSlumberMode : 1;
        out.slumberMs     = explicitSlumberMs ? baseMs : 200u;
        out.allowMinOpp1  = true;
        return out;
    }

    // Low-Power profile: tightest GPU/DDR floors, hard frequency ceiling (default OPP 3 = 550 MHz,
    // keeping thermal cap strictly lower if active), and 150 ms Slumber entry.
    const uint32_t capOpp = clampOpp(lpmMaxOpp, kMinSafeOpp, effMaxOpp);
    out.maxOppCeiling = capOpp;
    out.swapFloorOpp  = (safeSwap > 1u) ? 1u : safeSwap; // <= 300 MHz
    out.animFloorOpp  = (safeAnim > 2u) ? 2u : safeAnim; // <= 390 MHz
    if (out.swapFloorOpp > capOpp) out.swapFloorOpp = capOpp;
    if (out.animFloorOpp > capOpp) out.animFloorOpp = capOpp;
    out.inputFloorOpp = (capOpp > 4u) ? 4u : capOpp;
    out.ddrFloor      = 0;
    out.slumberMode   = explicitSlumberMode ? rtSlumberMode : 1;
    out.slumberMs     = explicitSlumberMs ? baseMs : 150u;
    out.allowMinOpp1  = true;
    return out;
}

// Wave 1 (C2): Video playback cadence detector (inspired by A830Governor.h).
// Suppresses artificial 800/1100 MHz desktop swap/animation floors during steady
// 24/25/30/50/60 fps video playback (frame spacing 15..50 ms, low GPU busy < 45%)
// while leaving 90 Hz UI animations (< 14 ms) and active user input untouched.
struct X1EVideoCadenceTracker {
    static constexpr uint64_t kMinVideoGapNs = 15000000ULL; // 15 ms (~66 fps upper bound)
    static constexpr uint64_t kMaxVideoGapNs = 50000000ULL; // 50 ms (~20 fps lower bound)
    static constexpr uint64_t kStaleGapNs    = 120000000ULL;
    static constexpr uint32_t kEnterStreak   = 8u;

    uint64_t lastSwapNs = 0ULL;
    bool     hasLastSwap = false;
    uint32_t slowStreak = 0u;
    bool     active = false;

    void reset()
    {
        slowStreak = 0u;
        active = false;
    }

    bool observe(uint64_t nowNs, uint64_t swapDelta, uint32_t sampleBusyPct, bool inputActive)
    {
        if (inputActive || sampleBusyPct >= 50u) {
            reset();
            if (swapDelta > 0ULL) {
                lastSwapNs = nowNs;
                hasLastSwap = true;
            }
            return false;
        }
        if (swapDelta > 0ULL) {
            if (hasLastSwap && nowNs >= lastSwapNs) {
                const uint64_t gap = nowNs - lastSwapNs;
                if (swapDelta == 1ULL && gap >= kMinVideoGapNs && gap <= kMaxVideoGapNs) {
                    if (slowStreak < kEnterStreak)
                        slowStreak++;
                } else {
                    // 借鉴 onepluspad-2pro-macos 3b47a26/c457af4：看视频时偶发一帧字幕或状态栏 UI 重绘
                    // 仅对 slowStreak 扣减 2 而非直接归零，避免视频低频被反复打断飙频；连续快速动画会在 4 帧内退出。
                    slowStreak = (slowStreak > 2u) ? (slowStreak - 2u) : 0u;
                    if (slowStreak == 0u)
                        active = false;
                }
            }
            lastSwapNs = nowNs;
            hasLastSwap = true;
        } else if (hasLastSwap && nowNs >= lastSwapNs && (nowNs - lastSwapNs) > kStaleGapNs) {
            reset();
        }
        if (slowStreak >= kEnterStreak && sampleBusyPct < 45u) {
            active = true;
        }
        return active;
    }
};

} // namespace x1e_dcvs

#endif // X1E_GPU_DCVS_POLICY_H
