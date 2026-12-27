/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 宿主机单测：验证 VPU33 8-bit NV12 零拷贝准入、10-bit 硬拒绝、LRU 淘汰与 TLBI 超时 quarantine */
#include "X1EVpuZeroCopy.h"
#include <cassert>
#include <cstdio>

using namespace x1e_vpu33::zerocopy;

int main() {
    /* 1. 窗口推导：4K 8-bit NV12 (3840x2176 * 1.5 = 12,533,760 B -> 12,533,760 对齐 4K) */
    const uint32_t frame4k = 3840u * 2176u * 3u / 2u; /* 12,533,760 B = 3060 pages */
    Window w4k = deriveWindow(frame4k);
    assert(w4k.base == kZeroCopyBase && w4k.size == kZeroCopyBytes);
    assert(w4k.count >= 45u && w4k.count <= kMaxSlots); /* 544 MiB / 11.95 MiB = 45 slots */
    assert(w4k.contains(w4k.slotIova(0), frame4k));
    assert(w4k.contains(w4k.slotIova(w4k.count - 1u), frame4k));
    assert(!w4k.contains(kZeroCopyEnd, 4096u));

    /* 2. 准入检查：8-bit NV12 通过，10-bit P010 硬拒绝，非对齐 pitch / 非 0 crop 硬拒绝 */
    const uint32_t reqStride = 3840u;
    const uint32_t reqUvOff = 3840u * 2176u;
    assert(isSurfaceEligible(8u, kFourcc420v, 2u, 0u, reqStride, reqUvOff, reqStride, frame4k, reqStride, reqUvOff, frame4k, 0u, 0u));
    assert(isSurfaceEligible(8u, kFourcc420f, 2u, 4096u, reqStride, 4096u + reqUvOff, reqStride, 4096u + frame4k, reqStride, reqUvOff, frame4k, 0u, 0u));
    /* 10-bit 硬拒绝 */
    assert(!isSurfaceEligible(10u, kFourcc420v, 2u, 0u, reqStride, reqUvOff, reqStride, frame4k, reqStride, reqUvOff, frame4k, 0u, 0u));
    assert(!isSurfaceEligible(10u, 0x78343230u /* 'x420' */, 2u, 0u, reqStride, reqUvOff, reqStride, frame4k, reqStride, reqUvOff, frame4k, 0u, 0u));
    /* 非对齐 offset / 错误 stride / 非 0 crop 拒绝 */
    assert(!isSurfaceEligible(8u, kFourcc420v, 2u, 64u, reqStride, 64u + reqUvOff, reqStride, 64u + frame4k, reqStride, reqUvOff, frame4k, 0u, 0u));
    assert(!isSurfaceEligible(8u, kFourcc420v, 2u, 0u, reqStride + 128u, reqUvOff, reqStride + 128u, frame4k + 1048576u, reqStride, reqUvOff, frame4k, 0u, 0u));
    assert(!isSurfaceEligible(8u, kFourcc420v, 2u, 0u, reqStride, reqUvOff, reqStride, frame4k, reqStride, reqUvOff, frame4k, 8u, 0u));

    /* 3. CoreVideo 属性：1080p -> 1088 补 8 行，4K -> 2176 补 16 行 */
    DirectAttributes a1080 = computeDirectAttributes(1920u, 1080u, 1920u, 1088u);
    assert(a1080.bytesPerRowAlignment == 128u && a1080.planeAlignment == 4096u && a1080.extendedPixelsBottom == 8u);
    DirectAttributes a4k = computeDirectAttributes(3840u, 2160u, 3840u, 2176u);
    assert(a4k.extendedPixelsBottom == 16u && a4k.extendedPixelsRight == 0u);

    /* 4. LRU 槽位命中、淘汰与 TLBI 超时 quarantine */
    Slots slots{};
    const uint32_t smallFrame = 16u * 1024u * 1024u;
    assert(slots.configure(smallFrame, kZeroCopyBase, 32u * 1024u * 1024u)); /* 恰好 2 槽 */
    assert(slots.window.count == 2u);

    int dummyMd1 = 1, dummyMd2 = 2, dummyMd3 = 3;
    Reserve r1 = slots.planBind(&dummyMd1, smallFrame, 10u);
    assert(r1.status == ReserveStatus::Free && r1.slot == 0);
    slots.commit(0u, &dummyMd1, 0u, smallFrame, &dummyMd1, 10u, false);

    /* 仍在 inFlight 时同 md 命中返回 -2 (冲突) */
    uint32_t hitIova = 0u;
    assert(slots.tryHit(&dummyMd1, 0u, smallFrame, &hitIova, 10u) == -2);
    assert(slots.releaseInFlight(0u));
    assert(slots.tryHit(&dummyMd1, 0u, smallFrame, &hitIova, 10u) == 0 && hitIova == kZeroCopyBase);
    assert(slots.releaseInFlight(0u));

    /* 占满槽 1，再绑定 md3 应淘汰最老的槽 0 */
    Reserve r2 = slots.planBind(&dummyMd2, smallFrame, 10u);
    assert(r2.status == ReserveStatus::Free && r2.slot == 1);
    slots.commit(1u, &dummyMd2, 0u, smallFrame, &dummyMd2, 10u, false);
    assert(slots.releaseInFlight(1u));

    /* 刷新槽 1 使槽 0 成为 LRU */
    assert(slots.tryHit(&dummyMd2, 0u, smallFrame, &hitIova, 10u) == 1);
    assert(slots.releaseInFlight(1u));
    Reserve r3 = slots.planBind(&dummyMd3, smallFrame, 10u);
    assert(r3.status == ReserveStatus::Evict && r3.slot == 0 && r3.evictedHandle == &dummyMd1);
    slots.commit(0u, &dummyMd3, 0u, smallFrame, &dummyMd3, 10u, true);
    assert(slots.evictions == 1u);

    /* 模拟 TLBI 超时 -> quarantine 锁死，永久拒绝新绑定，保护 leaked 物理页不被释放 */
    slots.markTlbFailureQuarantine(0u);
    assert(slots.quarantined && slots.leakedCount == 1u && slots.entries[0].leaked);
    assert(slots.planBind(&dummyMd1, smallFrame, 10u).status == ReserveStatus::Quarantined);
    assert(slots.tryHit(&dummyMd2, 0u, smallFrame, &hitIova, 10u) == -1);
    slots.clearSlot(0u); /* leaked 槽不得被清零 */
    assert(slots.entries[0].leaked && slots.entries[0].handle == &dummyMd3);

    std::puts("test_vpu_zerocopy: PASS");
    return 0;
}
