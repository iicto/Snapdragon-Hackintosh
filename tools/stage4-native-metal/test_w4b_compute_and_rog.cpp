// SPDX-License-Identifier: MIT
// Host unit tests for Wave 4B-1 helpers (compute barrier WG256 policy, RenderBox _RB4 layout, ROG write-to-read tracker).
#include "X1EW4bComputeAndRog.hpp"

#include <cassert>
#include <cstdio>

static void test_compute_wg256_policy() {
    using namespace x1e_w4b;

    ComputeCompileMetrics base_spill{};
    base_spill.has_barrier = true;
    base_spill.pvtmem_bytes = 512u;
    base_spill.spill_ops = 1059u;
    base_spill.max_waves = 8u;
    base_spill.hw_wave_width = 128u;

    assert(shouldTryRoomyWg256(true, true, false, false, false, base_spill));
    // Fixed local size or descriptor override must NOT trigger 256 retry.
    assert(!shouldTryRoomyWg256(true, false, false, false, false, base_spill));
    assert(!shouldTryRoomyWg256(true, true, true, false, false, base_spill));
    assert(!shouldTryRoomyWg256(true, true, false, true, false, base_spill));
    assert(!shouldTryRoomyWg256(true, true, false, false, true, base_spill));
    assert(!shouldTryRoomyWg256(false, true, false, false, false, base_spill));

    ComputeCompileMetrics no_barrier = base_spill;
    no_barrier.has_barrier = false;
    assert(!shouldTryRoomyWg256(true, true, false, false, false, no_barrier));

    ComputeCompileMetrics no_spill = base_spill;
    no_spill.pvtmem_bytes = 0u;
    no_spill.spill_ops = 0u;
    assert(!shouldTryRoomyWg256(true, true, false, false, false, no_spill));

    ComputeCompileMetrics roomy{};
    roomy.has_barrier = true;
    roomy.pvtmem_bytes = 0u;
    roomy.spill_ops = 0u;
    roomy.max_waves = 2u;
    roomy.hw_wave_width = 128u;
    assert(shouldAdoptRoomyWg256(base_spill, roomy));
    assert(!shouldAdoptRoomyWg256(roomy, base_spill));

    ComputeCompileMetrics equal_spill = base_spill;
    assert(!shouldAdoptRoomyWg256(base_spill, equal_spill));

    // Hardware threadgroup max calculation.
    assert(computeHardwareMaxThreads(false, 2u, false) == 1024u);
    assert(computeHardwareMaxThreads(true, 2u, true) == 256u);
    assert(computeHardwareMaxThreads(true, 4u, true) == 512u);
    assert(computeHardwareMaxThreads(true, 8u, true) == 1024u);
    assert(computeHardwareMaxThreads(true, 0u, true) == 256u);
    assert(computeHardwareMaxThreads(true, 1u, false) == 64u);

    // Dispatch classification: over-limit barrier dispatch must force specialization, never blind allow.
    assert(classifyBarrierDispatch(true, 256u, 256ULL) == BarrierDispatchAction::Allow);
    assert(classifyBarrierDispatch(true, 256u, 1024ULL) == BarrierDispatchAction::SpecializeRequired);
    assert(classifyBarrierDispatch(true, 256u, 768ULL) == BarrierDispatchAction::SpecializeRequired);
    assert(classifyBarrierDispatch(true, 256u, 0ULL) == BarrierDispatchAction::RejectInvalid);
    assert(classifyBarrierDispatch(true, 256u, 1025ULL) == BarrierDispatchAction::RejectInvalid);
    assert(classifyBarrierDispatch(false, 256u, 1024ULL) == BarrierDispatchAction::Allow);

    // Nested NoWg256Scope behavior.
    assert(!noWg256Active());
    {
        NoWg256Scope outer;
        assert(noWg256Active());
        {
            NoWg256Scope inner(false);
            assert(noWg256Active());
        }
        assert(noWg256Active());
    }
    assert(!noWg256Active());
    assert(descriptorMaxThreadsActive() == 0u);
    {
        DescriptorMaxThreadsScope douter(1024u);
        assert(descriptorMaxThreadsActive() == 1024u);
        {
            DescriptorMaxThreadsScope dinner(512u);
            assert(descriptorMaxThreadsActive() == 512u);
        }
        assert(descriptorMaxThreadsActive() == 1024u);
    }
    assert(descriptorMaxThreadsActive() == 0u);
}

static void test_rb4_predicate() {
    using namespace x1e_w4b;

    Rb4SurfaceSpec s{};
    s.mtl_pixel_format = kMtlFmtRgb8_444_2P;
    s.fourcc = kFourCcRB4;
    s.plane_count = 2u;
    s.width = 37u;
    s.height = 6u;
    s.plane1_width = 37u;
    s.plane1_height = 6u;
    s.plane0_bpe = 1u;
    s.plane1_bpe = 2u;
    assert(isRb4DrawableSurface(s));
    assert(isRb4CodesSurface(kMtlFmtRgb8_444_2P, kFourCcRB4));

    s.mtl_pixel_format = kMtlFmtYcbcr8_444_2P_sRGB;
    assert(isRb4DrawableSurface(s));
    assert(isRb4CodesSurface(kMtlFmtYcbcr8_444_2P_sRGB, kFourCcRB4));

    // Non-_RB4 523 stays YCbCr (not codes), and subsampled 4:2:0 is rejected for _RB4 draw.
    assert(!isRb4CodesSurface(kMtlFmtYcbcr8_444_2P_sRGB, 0x34323076u /* '420v' */));
    s.fourcc = 0x34323076u;
    assert(!isRb4DrawableSurface(s));
    s.fourcc = kFourCcRB4;
    s.plane1_width = 19u;
    assert(!isRb4DrawableSurface(s));
}

static void test_ordered_fragment_write_tracker() {
    using namespace x1e_w4b;

    OrderedFragmentWriteTracker tr;
    assert(!tr.hasUnflushedWrites());
    assert(!tr.needsBarrierBeforeRead(100ULL));

    // Draw 2 ('copy' ROG) writes texture token 100 (root 50).
    tr.recordWrite(100ULL, 50ULL);
    assert(tr.hasUnflushedWrites());
    assert(!tr.needsBarrierBeforeRead(200ULL));
    assert(tr.needsBarrierBeforeRead(100ULL));
    assert(tr.needsBarrierBeforeRead(999ULL, 50ULL)); // sub-view sharing root token

    // Barrier emitted once -> clears unflushed flag ("once for each write").
    tr.onBarrier();
    assert(!tr.hasUnflushedWrites());
    assert(!tr.needsBarrierBeforeRead(100ULL));

    // Second ordered write to texture 200 re-arms barrier for both previously/newly written tokens.
    tr.recordWrite(200ULL);
    assert(tr.hasUnflushedWrites());
    assert(tr.needsBarrierBeforeRead(200ULL));
    assert(tr.needsBarrierBeforeRead(100ULL));

    // Overflow beyond inline cap safely becomes conservative.
    for (uint64_t tok = 1000ULL; tok < 1040ULL; ++tok) {
        tr.recordWrite(tok);
    }
    assert(tr.isOverflowed());
    assert(tr.needsBarrierBeforeRead(77777ULL));

    // Reset clears everything at pass end.
    tr.reset();
    assert(!tr.hasUnflushedWrites());
    assert(!tr.isOverflowed());
    assert(tr.trackedCount() == 0u);
    assert(!tr.needsBarrierBeforeRead(100ULL));
}

int main() {
    test_compute_wg256_policy();
    test_rb4_predicate();
    test_ordered_fragment_write_tracker();
    std::printf("test_w4b_compute_and_rog: ALL PASS\n");
    return 0;
}
