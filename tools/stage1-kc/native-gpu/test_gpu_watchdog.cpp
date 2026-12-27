// Host ASan/UBSan unit tests for X1EGpuWatchdog.h (dual-ring CP progress-aware hang detection).
#include "X1EGpuWatchdog.h"

#include <assert.h>
#include <stdio.h>

int main()
{
    using namespace x1e_gpu;
    WatchdogConfig cfg{ 250u, 1000u, 3u };
    CpWatchdogState wd{};

    // Idle resets state
    CpProgressSnapshot s{};
    s.valid = true;
    s.fence[0] = 10u; s.fence[1] = 20u;
    s.hwRptr = 0x100u; s.ib1Base = 0x40000000ULL; s.ib1Rem = 512u;
    assert(wd.step(false, s, cfg) == WatchdogAction::Idle);

    // First active sample initializes baseline
    assert(wd.step(true, s, cfg) == WatchdogAction::ProgressReset);

    // Fence advances -> resets stalledMs and progressRetries
    s.fence[0] = 11u;
    assert(wd.step(true, s, cfg) == WatchdogAction::ProgressReset);
    assert(wd.stalledMs == 0u && wd.progressRetries == 0u);

    // Long compute shader: fence stationary, but ib1Rem / hwRptr advances -> up to 3 grace grants
    s.ib1Rem = 400u;
    assert(wd.step(true, s, cfg) == WatchdogAction::ProgressGrace);
    assert(wd.progressRetries == 1u && wd.stalledMs == 0u);

    s.ib1Rem = 250u;
    assert(wd.step(true, s, cfg) == WatchdogAction::ProgressGrace);
    assert(wd.progressRetries == 2u);

    s.loadedRing = 1u;
    assert(wd.step(true, s, cfg) == WatchdogAction::ProgressGrace);
    assert(wd.progressRetries == 3u);

    // 4th time: retries exhausted even if ib1Rem twitches -> accumulates stalledMs until hangMs (1000ms = 4 ticks)
    s.ib1Rem = 100u;
    assert(wd.step(true, s, cfg) == WatchdogAction::StalledWait);
    assert(wd.stalledMs == 250u);
    assert(wd.step(true, s, cfg) == WatchdogAction::StalledWait);
    assert(wd.stalledMs == 500u);
    assert(wd.step(true, s, cfg) == WatchdogAction::StalledWait);
    assert(wd.stalledMs == 750u);
    assert(wd.step(true, s, cfg) == WatchdogAction::TriggerHang);
    assert(wd.stalledMs == 0u && !wd.prev.valid);

    // Ring1 fence advance resets retries cleanly
    s.fence[1] = 21u;
    assert(wd.step(true, s, cfg) == WatchdogAction::ProgressReset);
    s.ib1Base = 0x50000000ULL;
    assert(wd.step(true, s, cfg) == WatchdogAction::ProgressGrace);
    s.fence[1] = 22u;
    assert(wd.step(true, s, cfg) == WatchdogAction::ProgressReset);
    assert(wd.progressRetries == 0u);

    puts("test_gpu_watchdog: all assertions passed");
    return 0;
}
