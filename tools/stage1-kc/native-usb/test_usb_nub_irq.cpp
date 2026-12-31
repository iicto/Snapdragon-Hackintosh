// SPDX-License-Identifier: BSD-2-Clause-Patent
// X1EUsbNubIrq.h 宿主机 ASan/UBSan 单测：验证零轮询单源 Level SPI 契约、风暴熔断与 U3 守护节律。

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "X1EUsbNubIrq.h"

struct FakeTarget {
    int calls = 0;
    int lastSource = -1;
    void *lastRef = nullptr;
};

struct FakeNub {
    int id = 0;
};

using FakeAction = void (*)(FakeTarget *, void *, FakeNub *, int);

static void fakeHandler(FakeTarget *t, void *ref, FakeNub *, int src)
{
    t->calls++;
    t->lastSource = src;
    t->lastRef = ref;
}

static void testNubSourceLifecycle()
{
    x1e_usb_irq::NubSource<FakeAction, FakeTarget, FakeNub> src{};
    FakeTarget tgt{};
    FakeNub nub1{1}, nub2{2};
    int cookie = 42;
    auto noopSleep = [](unsigned) {};

    src.open();
    assert(!src.registered());
    assert(!src.live());
    assert(!src.enable(&nub1));
    assert(src.refused == 1u);

    /* install 后初始保持 disabled，防止未就绪交付 */
    assert(src.install(&tgt, fakeHandler, &cookie, &nub1));
    assert(src.registered());
    assert(!src.live());
    assert(!src.deliver());
    assert(tgt.calls == 0);

    /* 重复 install 必须拒收 */
    assert(!src.install(&tgt, fakeHandler, &cookie, &nub1));

    /* 外部旧 nub 的 enable/disable/remove 全部拦截并计入 stale */
    assert(!src.enable(&nub2));
    assert(src.stale == 1u);
    src.disable(&nub2);
    assert(src.stale == 2u);
    assert(src.remove(&nub2, noopSleep, 10u));
    assert(src.registered());

    /* 正常 enable -> deliver -> disable */
    assert(src.enable(&nub1));
    assert(src.live());
    assert(src.deliver());
    assert(tgt.calls == 1 && tgt.lastSource == 0 && tgt.lastRef == &cookie);
    src.disable(&nub1);
    assert(!src.live());
    assert(!src.deliver());
    assert(tgt.calls == 1);

    /* AppleUSBXHCI 运行期允许 unregister 后再次 register 同一个 source 0 */
    assert(src.remove(&nub1, noopSleep, 10u));
    assert(!src.registered());
    assert(src.install(&tgt, fakeHandler, &cookie, &nub1));
    assert(src.enable(&nub1));
    assert(src.deliver());
    assert(tgt.calls == 2);

    /* close() 后拒绝 enable 与 deliver，且保留 handler 供驱动 stop 时 unregister */
    assert(src.close(noopSleep, 10u));
    assert(!src.live());
    assert(!src.enable(&nub1));
    assert(!src.deliver());
    assert(src.registered());
    assert(src.remove(&nub1, noopSleep, 10u));
    assert(!src.registered());
}

static void testStormGuardAndFallbackPolicy()
{
    x1e_usb_irq::StormGuard g{};
    const uint64_t t0 = 1000000000ULL;
    for (uint32_t i = 0; i < x1e_usb_irq::kRouteIr0StormLimit - 1u; ++i) {
        assert(!g.hit(t0 + i * 1000ULL));
    }
    /* 第 20,000 次在 100ms 窗内触发熔断 */
    assert(g.hit(t0 + 50000000ULL));

    /* 跨过 100ms 新窗口自动重置计数 */
    assert(!g.hit(t0 + x1e_usb_irq::kRouteIr0StormWindowNs + 1ULL));

    /* 策略裁决矩阵：正常 route-ir0 稳态 -> useNativeSpi=true, shouldRunFallbackPoll=false（零轮询） */
    assert(x1e_usb_irq::useNativeSpi(true, true, false, false));
    assert(!x1e_usb_irq::shouldRunFallbackPoll(true, true, false, false, true));

    /* 系统睡眠 -> 两种路径全关 */
    assert(!x1e_usb_irq::useNativeSpi(true, true, false, true));
    assert(!x1e_usb_irq::shouldRunFallbackPoll(true, true, false, true, true));

    /* 逃生舱 wantIrq=0 或 SPI 借用失败或风暴熔断 -> 立即切入 1 ms 降级轮询（前提是 sourceLive） */
    assert(!x1e_usb_irq::useNativeSpi(false, true, false, false));
    assert(x1e_usb_irq::shouldRunFallbackPoll(false, true, false, false, true));
    assert(!x1e_usb_irq::shouldRunFallbackPoll(false, true, false, false, false));
    assert(x1e_usb_irq::shouldRunFallbackPoll(true, false, false, false, true));
    assert(x1e_usb_irq::shouldRunFallbackPoll(true, true, true, false, true));

    /* U3 守护线程休眠间隔验证 */
    assert(x1e_usb_irq::u3GuardianSleepMs(true, true, true, true) == 500u);
    assert(x1e_usb_irq::u3GuardianSleepMs(false, true, false, true) == 5u);
    assert(x1e_usb_irq::u3GuardianSleepMs(false, false, true, true) == 1u);
    assert(x1e_usb_irq::u3GuardianSleepMs(false, true, true, true) == 1u);
    assert(x1e_usb_irq::u3GuardianSleepMs(false, false, false, true) == 1000u);
    assert(x1e_usb_irq::u3GuardianSleepMs(false, false, false, false) == 50u);
}

int main()
{
    testNubSourceLifecycle();
    testStormGuardAndFallbackPolicy();
    printf("test_usb_nub_irq: PASS\n");
    return 0;
}
