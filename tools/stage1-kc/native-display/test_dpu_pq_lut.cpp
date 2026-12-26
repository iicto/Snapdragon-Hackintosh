// SPDX-License-Identifier: MIT
#include "X1EDpuPqLut.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <unordered_map>

static double exactPqInv(double y)
{
    if (y <= 0.0) return 0.0;
    if (y >= 1.0) return 1.0;
    constexpr double m1 = 2610.0 / 16384.0;
    constexpr double m2 = (2523.0 / 4096.0) * 128.0;
    constexpr double c1 = 3424.0 / 4096.0;
    constexpr double c2 = (2413.0 / 4096.0) * 32.0;
    constexpr double c3 = (2392.0 / 4096.0) * 32.0;
    const double ym1 = pow(y, m1);
    return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

int main()
{
    using namespace x1e_pq_lut;

    // 1. Accuracy & monotonicity across all 1024 codes and multiple target nits
    const uint32_t peaks[] = { 100u, 200u, 400u, 500u, 600u, 750u, 993u, 10000u };
    int worstErr = 0;
    for (uint32_t peak : peaks) {
        uint16_t prev = 0u;
        for (uint32_t k = 0u; k < 1024u; ++k) {
            const uint16_t got = gammaToPqCode10(k, peak, 220u);
            const double y = (static_cast<double>(peak) / 10000.0) *
                             pow(static_cast<double>(k) / 1023.0, 2.2);
            const int exact = static_cast<int>(llround(exactPqInv(y) * 1023.0));
            const int err = abs(static_cast<int>(got) - exact);
            if (err > worstErr) worstErr = err;
            assert(got >= prev);
            assert(err <= 1);
            prev = got;
        }
        assert(gammaToPqCode10(0u, peak, 220u) == 0u);
    }
    printf("Accuracy verified: worst error = %d LSB across all 1024 codes (100..10000 nits)\n", worstErr);
    printf("Sample @993 nits: k=0->%u k=16->%u k=128->%u k=512->%u k=1023->%u\n",
           gammaToPqCode10(0, 993), gammaToPqCode10(16, 993),
           gammaToPqCode10(128, 993), gammaToPqCode10(512, 993),
           gammaToPqCode10(1023, 993));

    // 2. MMIO register sequence check
    std::unordered_map<uint32_t, uint32_t> regs;
    uint32_t c0Writes = 0, c1Writes = 0, c2Writes = 0;
    auto rd = [&](uint32_t off) -> uint32_t { return regs[off]; };
    auto wr = [&](uint32_t off, uint32_t val) {
        regs[off] = val;
        if (off == kDspp0GcOff + kGcC0Off || off == kDspp1GcOff + kGcC0Off) c0Writes++;
        if (off == kDspp0GcOff + kGcC1Off || off == kDspp1GcOff + kGcC1Off) c1Writes++;
        if (off == kDspp0GcOff + kGcC2Off || off == kDspp1GcOff + kGcC2Off) c2Writes++;
    };

    applyDsppPqLut(rd, wr, 993u, 220u);
    assert(c0Writes == 1024u && c1Writes == 1024u && c2Writes == 1024u);
    assert(regs[kDspp0GcOff + kGcOpModeOff] == kGcOpEnable10Bit);
    assert(regs[kDspp1GcOff + kGcOpModeOff] == kGcOpEnable10Bit);
    assert(regs[kDspp0GcOff + kGcLutSwapOff] == 1u);
    assert(regs[kDspp1GcOff + kGcLutSwapOff] == 1u);
    assert((regs[kCtl0Off + kCtlDspp0FlushOff] & kDsppGcFlushBit) == kDsppGcFlushBit);
    assert((regs[kCtl0Off + kCtlDspp1FlushOff] & kDsppGcFlushBit) == kDsppGcFlushBit);
    assert((regs[kCtl0Off + kCtlFlushOff] & kCtlFlushDsppBit) == kCtlFlushDsppBit);

    // 3. Bypass check
    applyDsppPqLut(rd, wr, 0u);
    assert(regs[kDspp0GcOff + kGcOpModeOff] == 0u);
    assert(regs[kDspp1GcOff + kGcOpModeOff] == 0u);

    printf("ALL X1EDpuPqLut UNIT TESTS PASSED\n");
    return 0;
}
