// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for Wave 2 A6 mid-submission IB1LIST preemption policy & ring budget.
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

static void testMidPreemptGate()
{
    // 桌面环 (ring == 0) 永不发射 IB1LIST_START/END，防止低优负载打断 WindowServer 合成。
    CHECK(!allowMidSubmissionPreempt(true, 0u, true));
    CHECK(!allowMidSubmissionPreempt(true, 0u, false));
    CHECK(!allowMidSubmissionPreempt(false, 0u, true));

    // 非桌面环 (ring == 1) 仅当双环抢占启用且 ib1list 开关打开时放行。
    CHECK(allowMidSubmissionPreempt(true, 1u, true));
    CHECK(!allowMidSubmissionPreempt(true, 1u, false));
    CHECK(!allowMidSubmissionPreempt(false, 1u, true));
    CHECK(!allowMidSubmissionPreempt(false, 1u, false));

    // A6 marker 值与 adreno_pm4.xml A6XX-A7XX RM6_IB1LIST_START/END 对齐且不包含 IFPC bit 8。
    CHECK(kCpSetMarkerIb1ListStart == 0x0Du);
    CHECK(kCpSetMarkerIb1ListEnd == 0x0Eu);
    CHECK((kCpSetMarkerIb1ListStart & 0x100u) == 0u);
    CHECK((kCpSetMarkerIb1ListEnd & 0x100u) == 0u);
}

static void testRingBudgetExactAndSlack()
{
    // 非抢占：prologue(11) + count*4 + epilogue(10) = 21 + 4*count <= 28 + 4*count
    CHECK(ringSubmitBudgetDwords(false, 1u) == 32ULL);
    CHECK(ringSubmitBudgetDwords(false, 4u) == 44ULL);

    // 抢占：prologue(7+17+4=28) + start(2) + count*4 + (count-1)*8 + end(2) + epilogue(34)
    //      = 66 + 4*count + 8*(count-1)
    for (uint32_t count = 1u; count <= 64u; ++count) {
        const uint64_t actual = 28ULL + 2ULL + static_cast<uint64_t>(count) * 4ULL +
                                (count > 1u ? static_cast<uint64_t>(count - 1u) * 8ULL : 0ULL) +
                                2ULL + 34ULL;
        const uint64_t budget = ringSubmitBudgetDwords(true, count);
        CHECK(budget >= actual);
        CHECK(budget - actual == 10ULL);
    }

    // 与单段 IB 1024-dword (4 KiB) 环上界兼容检查
    CHECK(ringSubmitBudgetDwords(true, 1u) == 80ULL);
    CHECK(ringSubmitBudgetDwords(true, 2u) == 92ULL);
    CHECK(ringSubmitBudgetDwords(true, 3u) == 104ULL);
}

static void testPreemptRingRoutingInvariant()
{
    // mode 3 下仅 WindowServer (priority 5) 进 Ring 0，其余全部进 Ring 1 接受中段抢占。
    CHECK(priorityToRing(3u, 5) == 0u);
    CHECK(priorityToRing(3u, 0) == 1u);
    CHECK(priorityToRing(3u, 1) == 1u);
    CHECK(priorityToRing(3u, 2) == 1u);
    CHECK(priorityToRing(3u, 3) == 1u);
    CHECK(priorityToRing(3u, 4) == 1u);
    CHECK(priorityToRing(3u, -1) == 1u);
}

int main()
{
    testMidPreemptGate();
    testRingBudgetExactAndSlack();
    testPreemptRingRoutingInvariant();
    if (gFailures != 0) {
        std::fprintf(stderr, "test_gpu_preempt_a6 FAILED (%d failures)\n", gFailures);
        return 1;
    }
    std::printf("test_gpu_preempt_a6 PASS\n");
    return 0;
}
