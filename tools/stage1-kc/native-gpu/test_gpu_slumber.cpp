// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "X1EGpuSlumberPolicy.h"
#include <cassert>
#include <cstdio>

using namespace x1e_slumber;

static X1EGpuSlumberInput makeIdleInput()
{
    X1EGpuSlumberInput in{};
    in.slumberEnabled = true;
    in.currentlySlumbering = false;
    in.systemSleeping = false;
    in.displayOff = false;
    in.ringBusy = false;
    in.submitPending = false;
    in.inputActive = false;
    in.swapActive = false;
    in.computeActive = false;
    in.oppLock = -1;
    in.ddrBwFloorIdx = 0;
    in.idleDurationMs = 0;
    in.consecutiveFailures = 0;
    return in;
}

int main()
{
    const X1EGpuSlumberConfig cfg{ 1u, kDefaultIdleThresholdMs };

    // 1. Active rendering / ringBusy / swap / oppLock / DDR floor blocks runtime Slumber.
    {
        auto in = makeIdleInput();
        in.idleDurationMs = 1000;
        in.ringBusy = true;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);

        in = makeIdleInput();
        in.idleDurationMs = 1000;
        in.swapActive = true;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);

        in = makeIdleInput();
        in.idleDurationMs = 1000;
        in.computeActive = true;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);

        in = makeIdleInput();
        in.idleDurationMs = 1000;
        in.oppLock = 1;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);

        in = makeIdleInput();
        in.idleDurationMs = 1000;
        in.ddrBwFloorIdx = kDdrBwFloorBlockIdx;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);
    }

    // 2. Idle < 500 ms holds 300 MHz; >= 500 ms enters Slumber; displayOff enters immediately.
    {
        auto in = makeIdleInput();
        in.idleDurationMs = 499;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);

        in.idleDurationMs = 500;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kEnter);

        in = makeIdleInput();
        in.idleDurationMs = 10;
        in.displayOff = true;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kEnter);
    }

    // 3. Input pre-wake, submit wake, swap wake, compute wake, and DDR floor wake.
    {
        auto in = makeIdleInput();
        in.currentlySlumbering = true;
        in.idleDurationMs = 5000;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);

        in.inputActive = true;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kWake);

        in.inputActive = false;
        in.submitPending = true;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kWake);

        in.submitPending = false;
        in.swapActive = true;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kWake);

        in.swapActive = false;
        in.ddrBwFloorIdx = kDdrBwFloorBlockIdx;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kWake);
    }

    // 4. Timestamp interpolation stays strictly monotonic across slumber and clock skew guard.
    {
        const uint64_t t0 = interpolateAlwaysOnCounter(1000000ULL, 500000ULL, 500000ULL);
        const uint64_t t1 = interpolateAlwaysOnCounter(1000000ULL, 500000ULL, 519200ULL);
        const uint64_t t2 = interpolateAlwaysOnCounter(1000000ULL, 500000ULL, 499999ULL);
        assert(t0 == 1000000ULL);
        assert(t1 == 1019200ULL);
        assert(t2 == 1000000ULL);
    }

    // 5. Three consecutive failures trip circuit breaker; systemSleeping overrides all.
    {
        auto in = makeIdleInput();
        in.currentlySlumbering = true;
        in.consecutiveFailures = 3u;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kWake);

        in.currentlySlumbering = false;
        in.idleDurationMs = 10000;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);

        in.systemSleeping = true;
        in.oppLock = 11;
        in.ddrBwFloorIdx = 10;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kEnter);

        in.currentlySlumbering = true;
        assert(evaluateSlumberAction(cfg, in) == X1EGpuSlumberAction::kNone);
    }

    // 6. Overflow-safe tick-to-ms/us conversion handles skew, zero freq, and large deltas.
    {
        assert(ticksToMs(1000ULL, 1000ULL + 19200000ULL, 19200000ULL) == 1000ULL);
        assert(ticksToMs(1000ULL, 1000ULL + 1574400ULL, 19200000ULL) == 82ULL);
        assert(ticksToUs(1000ULL, 1000ULL + 24000ULL, 24000000ULL) == 1000ULL);
        assert(ticksToMs(2000ULL, 1000ULL, 19200000ULL) == 0ULL);
        assert(ticksToUs(1000ULL, 2000ULL, 0ULL) == 0ULL);
        // Delta above UINT64_MAX / 1000 would overflow naive (delta * 1000) / freq.
        const uint64_t bigDelta = 19200000ULL * 1000000000ULL; // 1e9 seconds
        assert(ticksToMs(0ULL, bigDelta, 19200000ULL) == 1000000000000ULL);
    }

    // 7. Blocker classification identifies exact reason GX did not enter Slumber.
    {
        auto in = makeIdleInput();
        in.idleDurationMs = 1000;
        assert(classifySlumberBlocker(cfg, in) == kBlockNone);

        in.idleDurationMs = 150;
        assert(classifySlumberBlocker(cfg, in) == kBlockIdleWindow);

        in.idleDurationMs = 1000;
        in.ddrBwFloorIdx = kDdrBwFloorBlockIdx;
        assert(classifySlumberBlocker(cfg, in) == kBlockDdrFloor);

        in.swapActive = true;
        assert(classifySlumberBlocker(cfg, in) == kBlockSwap);

        in.inputActive = true;
        assert(classifySlumberBlocker(cfg, in) == kBlockInput);

        in.submitPending = true;
        assert(classifySlumberBlocker(cfg, in) == kBlockSubmit);

        in.ringBusy = true;
        assert(classifySlumberBlocker(cfg, in) == kBlockRingBusy);

        in.oppLock = 4;
        assert(classifySlumberBlocker(cfg, in) == kBlockOppLock);

        in.slumberEnabled = false;
        assert(classifySlumberBlocker(cfg, in) == kBlockDisabled);
    }

    // 8. Adaptive GPU DCVS sleep interval relaxes in Slumber / deep idle while staying 10 ms when active.
    {
        assert(dcvsSleepMs(true, true, 0ULL, true, true) == 500u);
        assert(dcvsSleepMs(true, false, 0ULL, false, false) == 500u);
        assert(dcvsSleepMs(false, true, 0ULL, true, true) == 250u);
        assert(dcvsSleepMs(false, false, 100ULL, true, true) == 10u);
        assert(dcvsSleepMs(false, false, 1000ULL, true, true) == 10u); // Slumber enabled -> keep 10 ms to trip entry promptly
        assert(dcvsSleepMs(false, false, 499ULL, false, true) == 10u);
        assert(dcvsSleepMs(false, false, 500ULL, false, false) == 10u);
        assert(dcvsSleepMs(false, false, 500ULL, false, true) == 50u);
    }

    // 9. Adaptive Slumber hysteresis widens threshold on short naps and recovers on sustained naps.
    {
        SlumberHysteresis h{};
        assert(h.effectiveThresholdMs(500u) == 500u);
        assert(h.shortSleeps == 0u);

        assert(h.recordWake(28u) == true);
        assert(h.effectiveThresholdMs(500u) == 1000u);
        assert(h.recordWake(120u) == true);
        assert(h.effectiveThresholdMs(500u) == 2000u);
        assert(h.recordWake(249u) == true);
        assert(h.effectiveThresholdMs(500u) == 4000u);
        // Capped at shift=3 / 4000 ms even under continued thrashing.
        assert(h.recordWake(10u) == true);
        assert(h.effectiveThresholdMs(500u) == 4000u);
        assert(h.shortSleeps == 4u);

        // Battery base (200 ms) also obeys cap cleanly.
        assert(h.effectiveThresholdMs(200u) == 1600u);
        assert(h.effectiveThresholdMs(10000u) == SlumberHysteresis::kMaxBackoffThresholdMs);

        // Mid-length nap (250..1499 ms) holds current backoff without escalating.
        assert(h.recordWake(600u) == false);
        assert(h.effectiveThresholdMs(500u) == 4000u);

        // Sustained naps (>= 1500 ms) step backoff back down cleanly.
        assert(h.recordWake(1500u) == false);
        assert(h.effectiveThresholdMs(500u) == 2000u);
        assert(h.recordWake(3000u) == false);
        assert(h.effectiveThresholdMs(500u) == 1000u);
        assert(h.recordWake(5000u) == false);
        assert(h.effectiveThresholdMs(500u) == 500u);
        assert(h.recordWake(5000u) == false);
        assert(h.effectiveThresholdMs(500u) == 500u);

        // Reset clears backoff state.
        h.recordWake(50u);
        h.reset();
        assert(h.effectiveThresholdMs(500u) == 500u);
        assert(h.shortSleeps == 0u);
        assert(h.lastSleepMs == 0u);
    }

    std::printf("test_gpu_slumber: ALL PASSED\n");
    return 0;
}
