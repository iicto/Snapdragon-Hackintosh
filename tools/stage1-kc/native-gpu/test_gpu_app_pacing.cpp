// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan 单元测试：验证 Wave 5B GPU 合成器优先全局 App 在途限流策略。

#include "X1EGpuAppPacing.h"
#include "X1EAdrenoPreempt.h"

#include <cstdint>
#include <cstdio>

using namespace x1e_gpu;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

static void testDefaultsAndClamp()
{
    CHECK(kDefaultAppInflightCap == 2u);
    CHECK(kDefaultAppPaceMs == 4u);
    CHECK(clampAppInflightCap(0u) == 0u);
    CHECK(clampAppInflightCap(2u) == 2u);
    CHECK(clampAppInflightCap(64u) == 64u);
    CHECK(clampAppInflightCap(999u) == 64u);

    CHECK(isValidAppPaceMs(4u));
    CHECK(isValidAppPaceMs(8u));
    CHECK(isValidAppPaceMs(16u));
    CHECK(isValidAppPaceMs(40u));
    CHECK(!isValidAppPaceMs(0u));
    CHECK(!isValidAppPaceMs(12u));
}

static void testLeaseOverrideSemantics()
{
    // 无临时租约时沿用持久化常驻上限
    CHECK(effectiveR1DepthLimit(2u, false, 0u) == 2u);
    CHECK(effectiveR1DepthLimit(0u, false, 5u) == 0u);
    CHECK(effectiveR1PaceMs(8u, false, 40u) == 8u);

    // 临时诊断租约生效时覆盖常驻值（包括租约显式设为 0 暂时关闭）
    CHECK(effectiveR1DepthLimit(2u, true, 0u) == 0u);
    CHECK(effectiveR1DepthLimit(2u, true, 6u) == 6u);
    CHECK(effectiveR1DepthLimit(2u, true, 100u) == 64u);
    CHECK(effectiveR1PaceMs(4u, true, 16u) == 16u);
    CHECK(effectiveR1PaceMs(4u, true, 99u) == kDefaultAppPaceMs);
}

static void testCompositorPriorityAndBackpressure()
{
    // WindowServer 无论深度多大均无条件豁免
    CHECK(!shouldPaceAppSubmit(true, 3u, 0u, 32u, 2u, false));
    CHECK(!shouldPaceAppSubmit(true, 3u, 1u, 32u, 2u, false));

    // 普通 App：前 2 个在途作业直通，第 3 个起触发温和背压
    CHECK(!shouldPaceAppSubmit(false, 3u, 1u, 1u, 2u, false));
    CHECK(!shouldPaceAppSubmit(false, 3u, 1u, 2u, 2u, false));
    CHECK(shouldPaceAppSubmit(false, 3u, 1u, 3u, 2u, false));
    CHECK(shouldPaceAppSubmit(false, 3u, 1u, 10u, 2u, false));

    // cap=0 立即停用背压
    CHECK(!shouldPaceAppSubmit(false, 3u, 1u, 10u, 0u, false));

    // 已做过跨环 RAW 依赖等待的不重复背压
    CHECK(!shouldPaceAppSubmit(false, 3u, 1u, 5u, 2u, true));

    // 非 mode 3 或 Ring 0 提交不触发 Ring 1 背压
    CHECK(!shouldPaceAppSubmit(false, 2u, 1u, 5u, 2u, false));
    CHECK(!shouldPaceAppSubmit(false, 0u, 0u, 5u, 2u, false));
    CHECK(!shouldPaceAppSubmit(false, 3u, 0u, 5u, 2u, false));
}

static void testDualRingInflightIntegration()
{
    DualRingFenceState dr;
    dr.reset(0u);

    // 2 个普通 App 作业进入 Ring 1 -> depth=1, 2 均不触发背压
    dr.onSubmit(1u, 1u);
    uint32_t oldest = 0u;
    CHECK(dr.pendingDepth(1u, &oldest) == 1u && oldest == 1u);
    CHECK(!shouldPaceAppSubmit(false, 3u, 1u, 1u, 2u, false));

    dr.onSubmit(1u, 2u);
    CHECK(dr.pendingDepth(1u, &oldest) == 2u && oldest == 1u);
    CHECK(!shouldPaceAppSubmit(false, 3u, 1u, 2u, 2u, false));

    // WindowServer 进入 Ring 0 -> 独立且豁免
    dr.onSubmit(0u, 3u);
    CHECK(dr.pendingDepth(0u) == 1u);
    CHECK(!shouldPaceAppSubmit(true, 3u, 0u, 1u, 2u, false));

    // 第 3 个 App 作业进入 Ring 1 -> depth=3 > 2，背压目标锁定最老 App fence=1
    dr.onSubmit(1u, 4u);
    const uint32_t depth3 = dr.pendingDepth(1u, &oldest);
    CHECK(depth3 == 3u && oldest == 1u);
    CHECK(shouldPaceAppSubmit(false, 3u, 1u, depth3, 2u, false));

    // 完成后退休 fence=1 -> 深度回落至 2，oldest 前进至 fence=2
    dr.retireUpTo(1u, 1u);
    const uint32_t depthAfter = dr.pendingDepth(1u, &oldest);
    CHECK(depthAfter == 2u && oldest == 2u);
    CHECK(!shouldPaceAppSubmit(false, 3u, 1u, depthAfter, 2u, false));
}

int main()
{
    testDefaultsAndClamp();
    testLeaseOverrideSemantics();
    testCompositorPriorityAndBackpressure();
    testDualRingInflightIntegration();
    if (gFailures != 0) {
        std::fprintf(stderr, "test_gpu_app_pacing FAILED (%d failures)\n", gFailures);
        return 1;
    }
    std::printf("test_gpu_app_pacing PASS\n");
    return 0;
}
