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

    // 5. 无显示帧 >70ms 的纯计算负载启用 BusyAlone=45% 迅速拉频，有显示帧时保持 75% 省电
    {
        const X1EDcvsParams p75 = { 1u, 11u, 5u, 75u, 0u, 0u, 120000000ULL, 80000000ULL, 50000000ULL };
        // 50% busy @ OPP 3 (550 MHz): target=75% 时 needMHz=366 不升频；无显示 >70ms 时 target=45% -> needMHz=611*1.1=672 -> 升至 OPP 4 (687 MHz)
        X1EDcvsState stShown = { 3u, false, 0u, 0u, 0ULL, 0ULL, 100000000ULL, 0ULL, true };
        X1EDcvsSample sShown = { 120000000ULL, 10000000ULL, 5000000ULL, 0ULL, true, false };
        auto dShown = x1eDcvsStep(kOppMHz, 14u, p75, stShown, sShown);
        assert(dShown.wantOpp == 3u);

        X1EDcvsState stAlone = { 3u, false, 0u, 0u, 0ULL, 0ULL, 100000000ULL, 0ULL, true };
        X1EDcvsSample sAlone = { 200000000ULL, 10000000ULL, 5000000ULL, 0ULL, true, false };
        auto dAlone = x1eDcvsStep(kOppMHz, 14u, p75, stAlone, sAlone);
        assert(dAlone.wantOpp >= 4u);
    }

    // 6. 视频播放夹杂偶发单帧 UI 重绘不打断视频低频，连续 90Hz 动画 4 帧内退出
    {
        X1EVideoCadenceTracker vt{};
        uint64_t t = 100000000ULL;
        for (int i = 0; i < 10; ++i) {
            t += 33333333ULL; // 30 fps 视频帧
            (void)vt.observe(t, 1ULL, 25u, false);
        }
        assert(vt.active);
        // 插入 1 帧快速 UI 重绘（5 ms 间隔）：不应立即退出视频低频
        t += 5000000ULL;
        assert(vt.observe(t, 1ULL, 30u, false));
        // 紧接着恢复视频帧：继续稳在低频
        t += 33333333ULL;
        assert(vt.observe(t, 1ULL, 25u, false));
        // 连续 4 帧 90 Hz 动画（11 ms 间隔）：快速退出视频态
        for (int i = 0; i < 4; ++i) {
            t += 11111111ULL;
            (void)vt.observe(t, 1ULL, 35u, false);
        }
        assert(!vt.active);
    }

    puts("test_gpu_dcvs_wave3: all assertions passed");
    return 0;
}
