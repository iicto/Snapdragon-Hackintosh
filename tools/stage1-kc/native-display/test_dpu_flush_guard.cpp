// Host ASan/UBSan unit test for X1EDpuFlushGuard.h (Surface-X2 rc25/rc26 CTL_0 FLUSH coalescing).
#include "X1EDpuFlushGuard.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

int main()
{
    // 1. Clean idle flip writes exact VIG0|VIG1 bits.
    assert(x1e_dpu::mergeCtl0Flush(0u, 0x3u) == 0x3u);
    assert(!x1e_dpu::hasUnrequestedPending(0u, 0x3u));

    // 2. Flip arriving while DMA_0|DMA_1 + LM_0|LM_1 + CTL(bit17) cursor flush is pending preserves all of them.
    const uint32_t pendingCursor = (1u << 11) | (1u << 12) | (1u << 6) | (1u << 7) | (1u << 17);
    const uint32_t mergedFlip = x1e_dpu::mergeCtl0Flush(pendingCursor, 0x3u);
    assert(mergedFlip == (pendingCursor | 0x3u));
    assert(x1e_dpu::hasUnrequestedPending(pendingCursor, 0x3u));

    // 3. Cursor update arriving while VIG_0|VIG_1 flip is pending preserves VIG bits.
    const uint32_t mergedCursor = x1e_dpu::mergeCtl0Flush(0x3u, (1u << 11) | (1u << 6));
    assert(mergedCursor == (0x3u | (1u << 11) | (1u << 6)));

    // 4. Unknown reserved bits read back from hardware are stripped safely.
    const uint32_t dirtyPending = 0xC0000000u | (1u << 11) | (1u << 29);
    const uint32_t cleaned = x1e_dpu::mergeCtl0Flush(dirtyPending, 0x3u);
    assert((cleaned & 0xC0000000u) == 0u);
    assert(cleaned == ((1u << 11) | (1u << 29) | 0x3u));

    // 5. End-to-end MMIO helper test + statistics tracking.
    std::vector<uint32_t> fakeMdp((x1e_dpu::kCtl0FlushReg / 4u) + 4u, 0u);
    const uint32_t regIdx = x1e_dpu::kCtl0FlushReg / 4u;
    x1e_dpu::FlushCoalesceStats st{};

    // Idle write -> no merge counted.
    uint32_t w1 = x1e_dpu::ctl0FlushMerged(fakeMdp.data(), 0x3u, &st);
    assert(w1 == 0x3u && fakeMdp[regIdx] == 0x3u);
    assert(st.writes == 1u && st.mergedCount == 0u);

    // Cursor flush while flip still pending -> rescues VIG bits.
    uint32_t w2 = x1e_dpu::ctl0FlushMerged(fakeMdp.data(), (1u << 11) | (1u << 6) | (1u << 17), &st);
    assert(w2 == (0x3u | (1u << 11) | (1u << 6) | (1u << 17)));
    assert(st.writes == 2u && st.mergedCount == 1u && st.rescuedVigBits == 1u);

    // Flip while cursor + CTL pending -> rescues cursor & CTL bits.
    fakeMdp[regIdx] = (1u << 12) | (1u << 7) | (1u << 17);
    uint32_t w3 = x1e_dpu::ctl0FlushMerged(fakeMdp.data(), 0x3u, &st);
    assert(w3 == (0x3u | (1u << 12) | (1u << 7) | (1u << 17)));
    assert(st.writes == 3u && st.mergedCount == 2u && st.rescuedCursorBits == 1u && st.rescuedCtlBits == 1u);

    // Null guard.
    assert(x1e_dpu::ctl0FlushMerged(nullptr, 0x3u, &st) == 0u);

    std::printf("test_dpu_flush_guard: ALL PASS (writes=%llu merged=%llu rescued_vig=%llu rescued_cur=%llu rescued_ctl=%llu)\n",
                static_cast<unsigned long long>(st.writes),
                static_cast<unsigned long long>(st.mergedCount),
                static_cast<unsigned long long>(st.rescuedVigBits),
                static_cast<unsigned long long>(st.rescuedCursorBits),
                static_cast<unsigned long long>(st.rescuedCtlBits));
    return 0;
}
