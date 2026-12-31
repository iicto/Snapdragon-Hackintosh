// Host ASan/UBSan unit tests for X1EThermalEnvelope.h (4-stage envelope, 3-cluster coupling,
// YogaEC board thermal loop, and safe IOPMrootDomain <100 pressure mapping).
#include "X1EThermalEnvelope.h"

#include <assert.h>
#include <stdio.h>

static constexpr uint32_t kOppKhz[13] = {
    710400, 940800, 1171200, 1401600, 1670400, 1900800, 2131200,
    2361600, 2592000, 2822400, 3052800, 3244800, 3417600
};

int main()
{
    using namespace x1e_thermal;

    // 1. Safe IOPMrootDomain levels MUST strictly stay < 100
    static_assert(iopmWarningLevelForStage(Stage::Nominal) == 0u, "");
    static_assert(iopmWarningLevelForStage(Stage::Fair) == 5u, "");
    static_assert(iopmWarningLevelForStage(Stage::Serious) == 5u, "");
    static_assert(iopmWarningLevelForStage(Stage::Critical) == 10u, "");
    static_assert(iopmWarningLevelForStage(Stage::Critical) < 100u, "IOPM >=100 forces thermal sleep!");

    // 2. Heating is 0-latency; cooling obeys asymmetric decay + hold + 3.1 C deadband + 100 permille/tick slew
    const auto cfg = cpuConfigForLimitC(95);
    DomainEnvelope env{};
    env.update(650, cfg);
    assert(env.stage == Stage::Nominal && env.ceilingPermille == 1000u);

    // Jump straight to 96.0 C -> instant Critical clamp
    env.update(960, cfg);
    assert(env.stage == Stage::Critical && !env.hardClamp);
    const uint32_t critPerm = env.ceilingPermille;
    assert(critPerm <= cfg.criticalHiPermille && critPerm >= cfg.criticalLoPermille);

    // Small ripple (-2.0 C to 94.0 C) must NOT chatter ceiling upward
    for (int i = 0; i < 6; ++i) env.update(940, cfg);
    assert(env.stage == Stage::Critical && env.ceilingPermille == critPerm);

    // Cool down to 60.0 C -> gradual bounded slew (<= 100 permille/tick) back to Nominal
    uint32_t prevPerm = env.ceilingPermille;
    for (int tick = 0; tick < 60; ++tick) {
        env.update(600, cfg);
        assert(env.ceilingPermille >= prevPerm);
        assert(env.ceilingPermille - prevPerm <= cfg.maxUpSlewPermille);
        prevPerm = env.ceilingPermille;
    }
    assert(env.stage == Stage::Nominal && env.ceilingPermille == 1000u);

    // 3. 3-cluster coupling: when cluster 2 hits Critical, clusters 0 & 1 share its tight ceiling
    DomainEnvelope c0{}, c1{}, c2{};
    c0.update(700, cfg);
    c1.update(820, cfg);
    c2.update(980, cfg);
    assert(c0.stage == Stage::Nominal && c1.stage == Stage::Fair && c2.stage == Stage::Critical);
    assert(packageCoupledPermille3(c0, c1, c2) == c2.ceilingPermille);
    assert(packageCoupledPermille3(c1, c2, c0) == c2.ceilingPermille);
    assert(levelForPermille(kOppKhz, 13u, c2.ceilingPermille, false) < 8u);
    assert(levelForPermille(kOppKhz, 13u, 0u, true) == 0u);

    // 4. YogaEC 6-channel board loop: reject invalid 0/0xFF, enforce 2-stage hysteresis
    BoardThermalState b{};
    const uint8_t bogus[6] = { 0, 255, 0, 255, 1, 200 };
    b.update(bogus);
    assert(!b.valid && b.stage == 0u);

    const uint8_t cool[6] = { 35, 36, 34, 33, 35, 34 };
    b.update(cool);
    assert(b.valid && b.stage == 0u && b.cpuCeilingPermille() == 1000u && b.gpuMaxOppCap() == 13);

    const uint8_t lightWarm[6] = { 51, 52, 50, 46, 45, 44 };
    b.update(lightWarm);
    assert(b.stage == 0u && b.cpuCeilingPermille() == 1000u && b.gpuMaxOppCap() == 13);

    const uint8_t warm[6] = { 55, 56, 53, 49, 48, 47 };
    b.update(warm);
    assert(b.stage == 1u && b.cpuCeilingPermille() == 880u && b.gpuMaxOppCap() == 9);
    // Inside hysteresis band (52 C >= 50 C release) -> stays stage 1
    const uint8_t warmHold[6] = { 52, 53, 50, 48, 46, 45 };
    b.update(warmHold);
    assert(b.stage == 1u);

    const uint8_t hot[6] = { 63, 67, 60, 54, 52, 50 };
    b.update(hot);
    assert(b.stage == 2u && b.cpuCeilingPermille() == 700u && b.gpuMaxOppCap() == 6);

    // Drop below stage 1 release -> returns to stage 0
    b.update(cool);
    assert(b.stage == 0u);

    puts("test_thermal_envelope: all assertions passed");
    return 0;
}
