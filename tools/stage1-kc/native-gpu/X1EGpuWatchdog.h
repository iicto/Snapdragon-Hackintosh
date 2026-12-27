// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGpuWatchdog.h — CP progress-aware software hang watchdog for Adreno X1-85 (A740).
// Pure portable C++17 state machine (zero IOKit dependency, host ASan/UBSan testable).
//
// Reads dual-ring fence progress plus hardware CP_RB_RPTR / CP_IB1_BASE / CP_IB1_REM_SIZE
// (A6xx/A7xx offsets 0x00806 / 0x00928..0x0092A — NEVER A830 offsets 0x00900..0x00902).
// Grants up to maxProgressRetries (default 3) grace resets while CP pointers advance,
// preventing false GPU resets during heavy Compute / WebGL shaders.
#pragma once

#include <stdint.h>

namespace x1e_gpu {

struct CpProgressSnapshot {
    uint32_t fence[2]      = { 0u, 0u };
    uint32_t shadowRptr[2] = { 0u, 0u };
    uint32_t loadedRing    = 0u;
    uint32_t hwRptr        = 0u;
    uint64_t ib1Base       = 0ULL;
    uint32_t ib1Rem        = 0u;
    bool     valid         = false;
};

struct WatchdogConfig {
    uint32_t periodMs           = 250u;
    uint32_t hangMs             = 1000u;
    uint32_t maxProgressRetries = 3u;
};

enum class WatchdogAction : uint8_t {
    Idle = 0,
    ProgressReset,
    ProgressGrace,
    StalledWait,
    TriggerHang,
};

struct CpWatchdogState {
    CpProgressSnapshot prev{};
    uint32_t stalledMs       = 0u;
    uint32_t progressRetries = 0u;

    void reset()
    {
        prev = CpProgressSnapshot{};
        stalledMs = 0u;
        progressRetries = 0u;
    }

    static bool cpStateChanged(const CpProgressSnapshot &a, const CpProgressSnapshot &b)
    {
        return a.shadowRptr[0] != b.shadowRptr[0] ||
               a.shadowRptr[1] != b.shadowRptr[1] ||
               a.loadedRing != b.loadedRing ||
               a.hwRptr != b.hwRptr ||
               a.ib1Base != b.ib1Base ||
               a.ib1Rem != b.ib1Rem;
    }

    WatchdogAction step(bool anyInFlight, const CpProgressSnapshot &cur, const WatchdogConfig &cfg = {})
    {
        if (!anyInFlight || !cur.valid) {
            reset();
            return WatchdogAction::Idle;
        }
        if (!prev.valid) {
            prev = cur;
            stalledMs = 0u;
            progressRetries = 0u;
            return WatchdogAction::ProgressReset;
        }
        const bool fenceAdvanced = (cur.fence[0] != prev.fence[0]) || (cur.fence[1] != prev.fence[1]);
        if (fenceAdvanced) {
            prev = cur;
            stalledMs = 0u;
            progressRetries = 0u;
            return WatchdogAction::ProgressReset;
        }
        if (cpStateChanged(prev, cur) && progressRetries < cfg.maxProgressRetries) {
            prev = cur;
            stalledMs = 0u;
            ++progressRetries;
            return WatchdogAction::ProgressGrace;
        }
        prev = cur;
        const uint32_t stepMs = cfg.periodMs ? cfg.periodMs : 250u;
        stalledMs += stepMs;
        if (stalledMs >= cfg.hangMs) {
            reset();
            return WatchdogAction::TriggerHang;
        }
        return WatchdogAction::StalledWait;
    }
};

} // namespace x1e_gpu
