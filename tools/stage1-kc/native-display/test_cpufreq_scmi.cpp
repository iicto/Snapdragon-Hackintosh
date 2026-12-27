// Host ASan/UBSan unit tests for X1ECpuFreq.h ARM SCMI Perf protocol parsing.
#include "X1ECpuFreq.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static_assert(x1e_cpufreq::kMsgDescLevels == 0x04u, "SCMI PERFORMANCE_DESCRIBE_LEVELS must be 0x04");
static_assert(x1e_cpufreq::kMsgLimitsSet == 0x05u, "SCMI PERFORMANCE_LIMITS_SET must be 0x05");
static_assert(x1e_cpufreq::kMaxRxWords >= 120u, "XferResult::rx must fit 13+ v4.0 5-word OPPs");
static_assert(sizeof(x1e_cpufreq::ScmiShmem) <= 0x200u, "ScmiShmem must fit in 0x200 shmem window");

static void test_v3_and_v4_describe_levels()
{
    using namespace x1e_cpufreq;

    // 1. SCMI Perf v3.0 (ver = 0x30000): 3 words per entry
    {
        uint32_t rx[1 + 3 * 3] = {};
        rx[0] = (0u << 16) | 3u; // num_rem=0, num_ret=3
        rx[1 + 0 * 3] = 710400u;
        rx[1 + 1 * 3] = 1670400u;
        rx[1 + 2 * 3] = 3417600u;
        uint32_t lvls[8] = {}, khz[8] = {};
        uint32_t ret = 0, rem = 0;
        uint32_t n = parseDescribeLevels(0x30000u, false, rx, 10u, lvls, khz, 8u, &ret, &rem);
        assert(n == 3u && ret == 3u && rem == 0u);
        assert(lvls[0] == 710400u && lvls[1] == 1670400u && lvls[2] == 3417600u);
    }

    // 2. SCMI Perf v4.0 (ver = 0x40000): 5 words per entry, 15 OPPs (76 words > old 32-word cap!)
    {
        uint32_t rx[1 + 15 * 5] = {};
        rx[0] = (2u << 16) | 15u; // num_rem=2, num_ret=15
        for (uint32_t i = 0; i < 15u; ++i) {
            uint32_t base = 1u + i * 5u;
            rx[base + 0] = 100u + i;         // perf_value
            rx[base + 1] = 1000u + i * 10u;  // power_cost
            rx[base + 2] = 0u;               // attributes
            rx[base + 3] = 700000u + i * 200000u; // indicative_freq_khz
            rx[base + 4] = i;                // level_index
        }
        uint32_t lvls[20] = {}, khz[20] = {};
        uint32_t ret = 0, rem = 0;

        // levelIndexing = false -> returns perf_value (e[0])
        uint32_t n0 = parseDescribeLevels(0x40000u, false, rx, 76u, lvls, khz, 20u, &ret, &rem);
        assert(n0 == 15u && ret == 15u && rem == 2u);
        assert(lvls[0] == 100u && lvls[14] == 114u);
        assert(khz[0] == 700000u && khz[14] == 3500000u);

        // levelIndexing = true -> returns level_index (e[4])
        uint32_t n1 = parseDescribeLevels(0x40000u, true, rx, 76u, lvls, khz, 20u, &ret, &rem);
        assert(n1 == 15u && lvls[0] == 0u && lvls[14] == 14u);

        // Truncated packet (missing tail words of last entry) stops safely without OOB
        uint32_t nTrunc = parseDescribeLevels(0x40000u, true, rx, 1u + 3u * 5u + 2u, lvls, khz, 20u, &ret, &rem);
        assert(nTrunc == 3u);
    }

    // 3. Malformed empty / short inputs
    {
        uint32_t lvls[4] = {};
        uint32_t ret = 99u, rem = 99u;
        assert(parseDescribeLevels(0x40000u, false, nullptr, 0u, lvls, nullptr, 4u, &ret, &rem) == 0u);
        assert(ret == 0u && rem == 0u);
        uint32_t rx0[1] = { 0u };
        assert(parseDescribeLevels(0x40000u, false, rx0, 1u, lvls, nullptr, 4u, &ret, &rem) == 0u);
    }
}

int main()
{
    test_v3_and_v4_describe_levels();
    puts("test_cpufreq_scmi: all assertions passed");
    return 0;
}
