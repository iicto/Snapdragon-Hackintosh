/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "X1ESwapChainTimeline.h"
#include <assert.h>
#include <stdio.h>

int main() {
    using namespace x1e_gopswap;

    /* 1. 90 Hz OLED 预算 = 33.333 ms */
    assert(vblankPeriodNs(90u) == 11111111ULL);
    assert(maxInFlightWaitNs(90u) == 33333333ULL);

    /* 2. 三缓冲背压与 deferRelbuf */
    SwapChainTimeline tl{};
    tl.reset(90u);
    tl.setDeferRelbuf(true);
    tl.noteSubmit(10u);
    tl.syncCompleted(9u);
    tl.setActiveScanout(10u);

    auto d1 = tl.evaluateWait(10u, kSwapWaitBufferReleased);
    assert(d1.verdict == WaitVerdict::BlockForRetirement);
    assert(d1.waitBudgetNs == 33333333ULL);

    auto d2 = tl.evaluateWait(10u, kSwapWaitBufferReleased | kSwapWaitNonBlocking);
    assert(d2.verdict == WaitVerdict::NonBlockingBusy);

    tl.syncCompleted(10u);
    /* 仍在扫描输出，deferRelbuf=true 时继续背压 */
    auto d3 = tl.evaluateWait(10u, kSwapWaitBufferReleased);
    assert(d3.verdict == WaitVerdict::BlockForRetirement);

    tl.setActiveScanout(11u);
    auto d4 = tl.evaluateWait(10u, kSwapWaitBufferReleased);
    assert(d4.verdict == WaitVerdict::CompleteNow);

    /* 3. abort_swap_gated 对账：防止等待者永久挂死 */
    tl.noteSubmit(11u);
    tl.onAbortSwap(11u, true);
    assert(tl.completedSwapID == 11u);
    assert(tl.evaluateWait(11u, kSwapWaitCompleted).verdict == WaitVerdict::CompleteNow);

    /* 乱序取消 */
    tl.noteSubmit(12u);
    tl.noteSubmit(13u);
    tl.onAbortSwap(13u, true);
    assert(tl.isAborted(13u));
    assert(tl.evaluateWait(13u, kSwapWaitCompleted).verdict == WaitVerdict::CompleteNow);

    /* 4. 32 位回绕安全 */
    tl.reset(90u);
    tl.syncCompleted(UINT32_MAX - 1u);
    tl.noteSubmit(1u);
    assert(tl.inFlightCount() == 3u);
    tl.syncCompleted(1u);
    assert(tl.inFlightCount() == 0u);

    /* 5. 电源等待委托 */
    assert(tl.evaluateWait(0u, kSwapWaitPowerOff).verdict == WaitVerdict::DelegatePowerState);
    assert(tl.evaluateWait(0u, kSwapWaitPowerOn).verdict == WaitVerdict::DelegatePowerState);

    puts("test_swap_chain_timeline: PASS");
    return 0;
}
