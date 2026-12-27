// Host ASan/UBSan unit tests for Wave 3A GPU DCVS thermal-pressure +1 step limit.
#include "X1EGpuDcvsPolicy.h"

#include <assert.h>
#include <stdio.h>

static constexpr uint32_t kOppMHz[14] = {
    0, 315, 390, 550, 687, 730, 800, 900, 1000, 1100, 1170, 1250, 1375, 1500
};

int main()
{
    using namespace x1e_dcvs;
    const X1EDcvsParams p = { 1u, 11u, 5u, 60u, 0u, 0u, 120000000ULL, 80000000ULL, 50000000ULL };

    // 1. Without thermalPressure: >85% busy jumps directly to maxOpp (11)
    {
        X1EDcvsState st = { 3u, false, 0u, 0u, 0ULL, 0ULL, 0ULL, 0ULL, false };
        X1EDcvsSample s = { 10000000ULL, 10000000ULL, 9200000ULL, 0ULL, true, false };
        auto d = x1eDcvsStep(kOppMHz, 14u, p, st, s);
        assert(d.wantOpp == 11u && !d.pressureCapped);
    }

    // 2. Under thermalPressure: >85% busy is clamped to curOpp + 1 (3 -> 4), preventing thermal oscillation
    {
        X1EDcvsState st = { 3u, false, 0u, 0u, 0ULL, 0ULL, 0ULL, 0ULL, false };
        X1EDcvsSample s = { 10000000ULL, 10000000ULL, 9200000ULL, 0ULL, true, true };
        auto d = x1eDcvsStep(kOppMHz, 14u, p, st, s);
        assert(d.wantOpp == 4u && d.pressureCapped);
    }

    // 3. Under thermalPressure: downward step (idle floor) MUST NOT be restricted
    {
        X1EDcvsState st = { 9u, false, 0u, 0u, 0ULL, 0ULL, 0ULL, 0ULL, false };
        X1EDcvsSample s = { 200000000ULL, 10000000ULL, 0ULL, 0ULL, false, true };
        auto d = x1eDcvsStep(kOppMHz, 14u, p, st, s);
        assert(d.wantOpp == 1u && !d.pressureCapped);
    }

    // 4. Boost clamp helper under thermalPressure
    assert(clampBoostUnderThermalPressure(3u, 11u, true) == 4u);
    assert(clampBoostUnderThermalPressure(3u, 11u, false) == 11u);
    assert(clampBoostUnderThermalPressure(8u, 5u, true) == 5u);

    puts("test_gpu_dcvs_wave3: all assertions passed");
    return 0;
}
