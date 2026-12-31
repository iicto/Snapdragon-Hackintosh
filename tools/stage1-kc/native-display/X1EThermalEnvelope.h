// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EThermalEnvelope.h — 4-stage continuous proportional closed-loop thermal envelope
// for X1E80100 (3 homogeneous Oryon clusters + Adreno X1-85 GPU + Lenovo Yoga Slim 7x
// IT8987 EC 6-channel board thermistors). Pure portable C++17 (host-testable).
#pragma once

#include <stdint.h>

namespace x1e_thermal {

enum class Stage : uint8_t {
    Nominal  = 0,
    Fair     = 1,
    Serious  = 2,
    Critical = 3,
};

struct EnvelopeConfig {
    int      fairEnter          = 800;  // 80.0 C
    int      fairRelease        = 770;  // 77.0 C
    int      seriousEnter       = 880;  // 88.0 C
    int      seriousRelease     = 850;  // 85.0 C
    int      criticalEnter      = 950;  // 95.0 C
    int      criticalRelease    = 915;  // 91.5 C
    int      clampEnter         = 1020; // 102.0 C
    int      clampRelease       = 990;  // 99.0 C
    int      relaxDeadbandDeciC = 31;   // > 3.0 C cooling deadband inside active stage
    uint32_t coolDecayDiv       = 4u;   // asymmetric cooling tau (~1.0 s @ 100 ms tick)
    uint32_t releaseHoldTicks   = 2u;   // hold 200 ms after downward clamp before relaxing
    uint32_t maxUpSlewPermille  = 100u; // 10% / 100 ms upward ramp cap
    uint32_t fairHiPermille     = 980u;
    uint32_t fairLoPermille     = 950u;
    uint32_t seriousHiPermille  = 880u;
    uint32_t seriousLoPermille  = 780u;
    uint32_t criticalHiPermille = 650u;
    uint32_t criticalLoPermille = 450u;
};

static inline constexpr EnvelopeConfig cpuConfigForLimitC(int32_t limitC)
{
    EnvelopeConfig cfg{};
    if (limitC < 70) limitC = 70;
    if (limitC > 105) limitC = 105;
    // Scale thresholds around configured critical limitC (default 95 C -> 80/88/95/102 C)
    const int delta = (limitC - 95) * 10;
    cfg.fairEnter       += delta;
    cfg.fairRelease     += delta;
    cfg.seriousEnter    += delta;
    cfg.seriousRelease  += delta;
    cfg.criticalEnter   += delta;
    cfg.criticalRelease += delta;
    cfg.clampEnter      += delta;
    cfg.clampRelease    += delta;
    return cfg;
}

static inline constexpr EnvelopeConfig gpuConfigForLimitC(int32_t limitC)
{
    EnvelopeConfig cfg{};
    if (limitC < 70) limitC = 70;
    if (limitC > 105) limitC = 105;
    const int delta = (limitC - 95) * 10;
    cfg.fairEnter          = 820 + delta;
    cfg.fairRelease        = 780 + delta;
    cfg.seriousEnter       = 900 + delta;
    cfg.seriousRelease     = 860 + delta;
    cfg.criticalEnter      = 960 + delta;
    cfg.criticalRelease    = 920 + delta;
    cfg.clampEnter         = 1030 + delta;
    cfg.clampRelease       = 990 + delta;
    cfg.fairHiPermille     = 920u;
    cfg.fairLoPermille     = 880u;
    cfg.seriousHiPermille  = 820u;
    cfg.seriousLoPermille  = 720u;
    cfg.criticalHiPermille = 580u;
    cfg.criticalLoPermille = 350u;
    return cfg;
}

static inline constexpr uint32_t lerpDownPermille(int tempDeciC, int tStart, int tEnd,
                                                  uint32_t hiPermille, uint32_t loPermille)
{
    if (tempDeciC <= tStart) return hiPermille;
    if (tempDeciC >= tEnd || tEnd <= tStart) return loPermille;
    const uint64_t span = static_cast<uint64_t>(tEnd - tStart);
    const uint64_t pos  = static_cast<uint64_t>(tempDeciC - tStart);
    return hiPermille - static_cast<uint32_t>((static_cast<uint64_t>(hiPermille - loPermille) * pos) / span);
}

static inline constexpr uint32_t rawStagePermille(Stage stage, bool hardClamp,
                                                  int tempDeciC, const EnvelopeConfig &cfg)
{
    switch (stage) {
    case Stage::Nominal:  return 1000u;
    case Stage::Fair:
        return lerpDownPermille(tempDeciC, cfg.fairEnter, cfg.seriousEnter,
                                cfg.fairHiPermille, cfg.fairLoPermille);
    case Stage::Serious:
        return lerpDownPermille(tempDeciC, cfg.seriousEnter, cfg.criticalEnter,
                                cfg.seriousHiPermille, cfg.seriousLoPermille);
    case Stage::Critical:
        if (hardClamp) return 0u;
        return lerpDownPermille(tempDeciC, cfg.criticalEnter, cfg.clampEnter,
                                cfg.criticalHiPermille, cfg.criticalLoPermille);
    }
    return 1000u;
}

static inline constexpr uint32_t stageLoPermille(Stage stage, bool hardClamp, const EnvelopeConfig &cfg)
{
    switch (stage) {
    case Stage::Nominal:  return 1000u;
    case Stage::Fair:     return cfg.fairLoPermille;
    case Stage::Serious:  return cfg.seriousLoPermille;
    case Stage::Critical: return hardClamp ? 0u : cfg.criticalLoPermille;
    }
    return 1000u;
}

static inline constexpr bool belowStageRelease(Stage stage, int controlDeciC, const EnvelopeConfig &cfg)
{
    switch (stage) {
    case Stage::Nominal:  return true;
    case Stage::Fair:     return controlDeciC < cfg.fairRelease;
    case Stage::Serious:  return controlDeciC < cfg.seriousRelease;
    case Stage::Critical: return controlDeciC < cfg.criticalRelease;
    }
    return false;
}

struct DomainEnvelope {
    Stage    stage           = Stage::Nominal;
    bool     hardClamp       = false;
    bool     initialized     = false;
    uint32_t ceilingPermille = 1000u;
    uint32_t holdTicks       = 0u;
    int      controlDeciC    = 0;
    int      anchorDeciC     = 0;
    int      lastTempDeciC   = 0;

    constexpr void reset() { *this = DomainEnvelope{}; }

    constexpr void update(int tempDeciC, const EnvelopeConfig &cfg = {}, bool allowRelax = true)
    {
        lastTempDeciC = tempDeciC;
        if (!initialized) {
            initialized = true;
            controlDeciC = tempDeciC;
            if (controlDeciC >= cfg.criticalEnter)      stage = Stage::Critical;
            else if (controlDeciC >= cfg.seriousEnter)  stage = Stage::Serious;
            else if (controlDeciC >= cfg.fairEnter)     stage = Stage::Fair;
            else                                        stage = Stage::Nominal;
            hardClamp = (controlDeciC >= cfg.clampEnter);
            ceilingPermille = rawStagePermille(stage, hardClamp, controlDeciC, cfg);
            anchorDeciC = controlDeciC;
            holdTicks = (stage > Stage::Nominal) ? cfg.releaseHoldTicks : 0u;
            return;
        }

        // Instant attack on heating; damped exponential decay on cooling (~1.0 s tau at 100 ms ticks)
        if (tempDeciC >= controlDeciC || cfg.coolDecayDiv <= 1u) {
            controlDeciC = tempDeciC;
        } else {
            const int delta = controlDeciC - tempDeciC;
            const int step = (delta + static_cast<int>(cfg.coolDecayDiv) - 1) / static_cast<int>(cfg.coolDecayDiv);
            controlDeciC -= (step > 0 ? step : 1);
        }

        Stage next = stage;
        if (controlDeciC >= cfg.criticalEnter)                     next = Stage::Critical;
        else if (controlDeciC >= cfg.seriousEnter && next < Stage::Serious) next = Stage::Serious;
        else if (controlDeciC >= cfg.fairEnter && next < Stage::Fair)       next = Stage::Fair;

        bool nextClamp = hardClamp;
        if (controlDeciC >= cfg.clampEnter) nextClamp = true;

        const bool escalated = (next > stage) || (nextClamp && !hardClamp);
        const uint32_t curRaw = rawStagePermille(next, nextClamp, controlDeciC, cfg);

        // Zero-latency downward clamp
        if (escalated || curRaw < ceilingPermille) {
            stage = next;
            hardClamp = nextClamp;
            if (allowRelax || curRaw < ceilingPermille) ceilingPermille = curRaw;
            anchorDeciC = controlDeciC;
            holdTicks = cfg.releaseHoldTicks;
            return;
        }
        if (!allowRelax) return;
        if (curRaw == ceilingPermille && !hardClamp && !belowStageRelease(stage, controlDeciC, cfg)) {
            if (controlDeciC > anchorDeciC) anchorDeciC = controlDeciC;
            return;
        }

        if (holdTicks > 0u) {
            --holdTicks;
            return;
        }

        uint32_t slewBudget = cfg.maxUpSlewPermille ? cfg.maxUpSlewPermille : 1000u;

        if (hardClamp && controlDeciC < cfg.clampRelease) {
            hardClamp = false;
            if (ceilingPermille < cfg.criticalLoPermille) {
                const uint32_t jump = cfg.criticalLoPermille - ceilingPermille;
                ceilingPermille = cfg.criticalLoPermille;
                slewBudget = (slewBudget > jump) ? (slewBudget - jump) : 0u;
            }
        }
        if (hardClamp) return;

        const uint32_t stageRaw = rawStagePermille(stage, false, controlDeciC, cfg);
        const bool canRelaxInStage =
            (anchorDeciC - controlDeciC) >= cfg.relaxDeadbandDeciC ||
            belowStageRelease(stage, controlDeciC, cfg) ||
            ceilingPermille < stageLoPermille(stage, false, cfg);
        if (canRelaxInStage && stageRaw > ceilingPermille && slewBudget > 0u) {
            const uint32_t gap = stageRaw - ceilingPermille;
            const uint32_t step = gap < slewBudget ? gap : slewBudget;
            ceilingPermille += step;
            slewBudget -= step;
            if (ceilingPermille >= stageRaw && !belowStageRelease(stage, controlDeciC, cfg))
                anchorDeciC = controlDeciC;
        } else if (!canRelaxInStage && controlDeciC > anchorDeciC) {
            anchorDeciC = controlDeciC;
        }

        Stage down = stage;
        if (stage == Stage::Critical && controlDeciC < cfg.criticalRelease &&
            ceilingPermille >= cfg.criticalHiPermille) {
            down = Stage::Serious;
        } else if (stage == Stage::Serious && controlDeciC < cfg.seriousRelease &&
                   ceilingPermille >= cfg.seriousHiPermille) {
            down = Stage::Fair;
        } else if (stage == Stage::Fair && controlDeciC < cfg.fairRelease &&
                   ceilingPermille >= cfg.fairHiPermille) {
            down = Stage::Nominal;
        }

        if (down != stage) {
            stage = down;
            const uint32_t downRaw = rawStagePermille(stage, false, controlDeciC, cfg);
            if (downRaw > ceilingPermille && slewBudget > 0u) {
                const uint32_t gap = downRaw - ceilingPermille;
                const uint32_t step = gap < slewBudget ? gap : slewBudget;
                ceilingPermille += step;
            }
            if (ceilingPermille >= downRaw)
                anchorDeciC = controlDeciC;
        }
    }
};

// 3-cluster Oryon package coupling: if any cluster hits Critical, all 3 share the tightest ceiling.
static inline constexpr uint32_t packageCoupledPermille3(const DomainEnvelope &own,
                                                         const DomainEnvelope &peerA,
                                                         const DomainEnvelope &peerB)
{
    uint32_t p = own.ceilingPermille;
    if (peerA.stage >= Stage::Critical && peerA.ceilingPermille < p) p = peerA.ceilingPermille;
    if (peerB.stage >= Stage::Critical && peerB.ceilingPermille < p) p = peerB.ceilingPermille;
    return p;
}

static inline uint32_t levelForPermille(const uint32_t *oppKhz, uint32_t count,
                                        uint32_t permille, bool hardClamp)
{
    if (!oppKhz || count == 0u) return 0u;
    if (permille >= 1000u && !hardClamp) return count - 1u;
    if (hardClamp || permille == 0u) return 0u;
    const uint32_t minKhz = oppKhz[0];
    const uint32_t maxKhz = oppKhz[count - 1u];
    uint32_t capKhz = static_cast<uint32_t>((static_cast<uint64_t>(maxKhz) * permille) / 1000u);
    if (capKhz < minKhz) capKhz = minKhz;
    uint32_t best = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (oppKhz[i] <= capKhz) best = i;
        else break;
    }
    return best;
}

// Yoga Slim 7x IT8987 EC 6-channel board skin/chassis thermal loop (0x29..0x2e).
// 适度放宽日常轻载门槛（ec0 54/50 C、max 58/54 C），避免风扇 0 RPM、SoC 仅 ~57-62 C 时提前触发 thr=1 压制流畅度。
struct BoardThermalConfig {
    uint8_t stage1Ec0Enter   = 54u;
    uint8_t stage1Ec0Release = 50u;
    uint8_t stage1MaxEnter   = 58u;
    uint8_t stage1MaxRelease = 54u;
    uint8_t stage2Ec0Enter   = 62u;
    uint8_t stage2Ec0Release = 58u;
    uint8_t stage2MaxEnter   = 66u;
    uint8_t stage2MaxRelease = 62u;
};

struct BoardThermalState {
    uint8_t stage    = 0u; // 0=normal, 1=warm chassis, 2=hot chassis
    uint8_t lastEc0  = 0u;
    uint8_t lastMax  = 0u;
    bool    valid    = false;

    void update(const uint8_t temps[6], const BoardThermalConfig &cfg = {})
    {
        uint8_t maxV = 0u;
        bool any = false;
        for (int i = 0; i < 6; ++i) {
            if (temps[i] >= 5u && temps[i] <= 100u) {
                any = true;
                if (temps[i] > maxV) maxV = temps[i];
            }
        }
        if (!any) return;
        const uint8_t ec0 = (temps[0] >= 5u && temps[0] <= 100u) ? temps[0] : maxV;
        valid = true;
        lastEc0 = ec0;
        lastMax = maxV;

        if (ec0 >= cfg.stage2Ec0Enter || maxV >= cfg.stage2MaxEnter) {
            stage = 2u;
        } else if (stage == 2u) {
            if (ec0 < cfg.stage2Ec0Release && maxV < cfg.stage2MaxRelease) {
                stage = (ec0 >= cfg.stage1Ec0Enter || maxV >= cfg.stage1MaxEnter) ? 1u : 0u;
            }
        } else if (ec0 >= cfg.stage1Ec0Enter || maxV >= cfg.stage1MaxEnter) {
            stage = 1u;
        } else if (stage == 1u && ec0 < cfg.stage1Ec0Release && maxV < cfg.stage1MaxRelease) {
            stage = 0u;
        }
    }

    uint32_t cpuCeilingPermille() const
    {
        if (stage >= 2u) return 700u;
        if (stage == 1u) return 880u;
        return 1000u;
    }

    int32_t gpuMaxOppCap() const
    {
        if (stage >= 2u) return 6;  // 800 MHz
        if (stage == 1u) return 9;  // 1100 MHz
        return 13;
    }
};

// Safe IOPMrootDomain thermal warning level: STRICTLY < 100 (0 / 5 / 10).
// XNU IOPMrootDomain.cpp treats >= 100 as forced thermal sleep / wake refusal!
static inline constexpr uint32_t iopmWarningLevelForStage(Stage s)
{
    switch (s) {
    case Stage::Nominal:  return 0u;
    case Stage::Fair:     return 5u;
    case Stage::Serious:  return 5u;
    case Stage::Critical: return 10u;
    }
    return 0u;
}

static inline constexpr uint32_t cpuSpeedPercentFromPermille(uint32_t permille)
{
    uint32_t pct = (permille + 5u) / 10u;
    if (pct < 15u) pct = 15u;
    if (pct > 100u) pct = 100u;
    return pct;
}

} // namespace x1e_thermal
