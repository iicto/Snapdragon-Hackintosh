// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for X1EWifiSleepMask (PCIe DWC iMSI sleep masking).
#include "X1EWifiSleepMask.h"

#include <cstdint>
#include <cstdio>

using namespace x1e_wifi_sleep;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

struct FakeDbi {
    uint32_t enable = 0xffffffffu;
    uint32_t mask = 0u;
    uint32_t status = 0u;
    uint32_t writes = 0u;
    uint32_t barriers = 0u;
    bool unmaskedWhileStatusPending = false;

    bool irqAsserted() const { return (status & enable & ~mask) != 0u; }
};

static uint32_t fakeR32(void *ctx, uint32_t off)
{
    auto *d = static_cast<FakeDbi *>(ctx);
    switch (off) {
    case kDwcMsiEnableOff: return d->enable;
    case kDwcMsiMaskOff:   return d->mask;
    case kDwcMsiStatusOff: return d->status;
    default: return 0u;
    }
}

static void fakeW32(void *ctx, uint32_t off, uint32_t val)
{
    auto *d = static_cast<FakeDbi *>(ctx);
    d->writes++;
    switch (off) {
    case kDwcMsiEnableOff:
        d->enable = val;
        break;
    case kDwcMsiMaskOff:
        d->mask = val;
        if ((d->status & d->enable & ~d->mask) != 0u)
            d->unmaskedWhileStatusPending = true;
        break;
    case kDwcMsiStatusOff:
        d->status &= ~val; // W1C
        break;
    default:
        break;
    }
}

static void fakeBarrier() {}

static void testMaskDrainAndRestore()
{
    FakeDbi dbi;
    dbi.mask = 0x00000010u; // non-zero prior mask must be preserved
    dbi.status = 0x00000005u; // already-asserted level IRQ at sleep entry
    CHECK(dbi.irqAsserted());

    RegOps ops = { &dbi, fakeR32, fakeW32, fakeBarrier };
    State st;
    volatile uint32_t pending = 0u;

    // Enter sleep: masks 0x82C, leaves 0x828 enabled, drains 0x830 into pending, drops IRQ line.
    uint32_t stale = enterSleep(&st, &ops, true, false, &pending);
    CHECK(stale == 0x00000005u);
    CHECK(st.sleeping == 1u && st.maskedBySleep == 1u);
    CHECK(dbi.enable == 0xffffffffu);
    CHECK(dbi.mask == 0xffffffffu);
    CHECK(dbi.status == 0u);
    CHECK(!dbi.irqAsserted());
    CHECK(pending == 0x00000005u);
    CHECK(st.sleepCycles == 1u);

    // Calling enterSleep twice must not clobber savedMask.
    dbi.status = 0x00000002u;
    CHECK(!dbi.irqAsserted());
    uint32_t stale2 = enterSleep(&st, &ops, true, false, &pending);
    CHECK(stale2 == 0x00000002u);
    CHECK(st.savedMask == 0x00000010u);
    CHECK(dbi.status == 0u && pending == 0x00000007u);

    // New MSI arrives during sleep: latched in 0x830, line stays low because 0x82C is masked.
    dbi.status = 0x00000008u;
    CHECK(!dbi.irqAsserted());

    // Exit sleep: drains 0x830 BEFORE unmasking 0x82C, restores savedMask 0x10.
    uint32_t latched = exitSleep(&st, &ops, true, false, &pending);
    CHECK(latched == 0x00000008u);
    CHECK(!dbi.unmaskedWhileStatusPending);
    CHECK(dbi.status == 0u);
    CHECK(dbi.mask == 0x00000010u);
    CHECK(dbi.enable == 0xffffffffu);
    CHECK(pending == 0x0000000fu);
    CHECK(st.sleeping == 0u && st.maskedBySleep == 0u);
    CHECK(st.wakeCycles == 1u && st.drainedBits == 0x0000000fu);

    // Idempotent second exitSleep is a no-op.
    CHECK(exitSleep(&st, &ops, true, false, &pending) == 0u);
    CHECK(st.wakeCycles == 1u);
}

static void testFallbackAndUnattached()
{
    FakeDbi dbi;
    dbi.status = 0x1u;
    RegOps ops = { &dbi, fakeR32, fakeW32, fakeBarrier };
    State st;
    volatile uint32_t pending = 0u;

    // Unattached polling mode must not touch DBI registers.
    CHECK(enterSleep(&st, &ops, false, false, &pending) == 0u);
    CHECK(dbi.writes == 0u && dbi.mask == 0u && dbi.status == 0x1u);
    CHECK(st.sleeping == 1u && st.maskedBySleep == 0u);
    CHECK(exitSleep(&st, &ops, false, false, &pending) == 0u);
    CHECK(dbi.writes == 0u && st.sleeping == 0u);

    // Storm fallback happening during sleep must NOT unmask 0x82C on wake,
    // while still draining 0x830 safely.
    dbi.status = 0x4u;
    CHECK(enterSleep(&st, &ops, true, false, &pending) == 0x4u);
    dbi.status = 0x8u;
    CHECK(exitSleep(&st, &ops, true, true, &pending) == 0x8u);
    CHECK(dbi.mask == 0xffffffffu);
    CHECK(pending == 0xcu);
    CHECK(st.sleeping == 0u && st.maskedBySleep == 0u);

    // Null arguments are ignored cleanly.
    CHECK(enterSleep(nullptr, &ops, true, false, &pending) == 0u);
    CHECK(exitSleep(&st, nullptr, true, false, &pending) == 0u);
}

static void testOwnershipAndRadioTeardownGates()
{
    // mode=0 或驱动未就绪时由 PreSleep 提前屏蔽；mode>=1 且驱动就绪时移交 setPowerState(kOff)
    CHECK(shouldMaskInPreSleep(0u, true));
    CHECK(shouldMaskInPreSleep(0u, false));
    CHECK(shouldMaskInPreSleep(1u, false));
    CHECK(shouldMaskInPreSleep(2u, false));
    CHECK(!shouldMaskInPreSleep(1u, true));
    CHECK(!shouldMaskInPreSleep(2u, true));

    // wifiSuspended=true 时 PostWake 不提前解屏，留给 setPowerState(kOn) 在退 ASPM 后执行
    CHECK(shouldUnmaskInPostWake(false));
    CHECK(!shouldUnmaskInPostWake(true));

    // nw_wifi_power(0) 入队瞬间即置 NW_STA_OFF(0)，但 teardownPending!=0 时不得判定完成
    CHECK(!isRadioOffComplete(0u, 0u, 1));
    CHECK(!isRadioOffComplete(6u, 0u, 0));
    CHECK(isRadioOffComplete(0u, 0u, 0));

    // nw_wifi_power(1) 入队瞬间即置 NW_STA_IDLE(1)，必须等 teardownPending==0 才判定完成
    CHECK(!isRadioOnComplete(1u, 0u, 1));
    CHECK(!isRadioOnComplete(0u, 0u, 0));
    CHECK(isRadioOnComplete(1u, 0u, 0));
    CHECK(isRadioOnComplete(6u, 0u, 0));

    // 端到端模拟 mode=2 休眠/唤醒全周期：PreSleep 不屏蔽 -> dev_close/M3 期间 MSI 畅通 ->
    // kOff 停放后屏蔽 0x82C -> PostWake 跳过 -> kOn 退 ASPM 后排空并恢复 0x82C
    FakeDbi dbi;
    dbi.mask = 0x00000020u;
    RegOps ops = { &dbi, fakeR32, fakeW32, fakeBarrier };
    State st;
    volatile uint32_t pending = 0u;
    bool suspended = false;

    // 1. PreSleep (mode=2, ready=true): 不应屏蔽 0x82C
    if (shouldMaskInPreSleep(2u, true))
        (void)enterSleep(&st, &ops, true, false, &pending);
    CHECK(dbi.mask == 0x00000020u && st.maskedBySleep == 0u);

    // 2. kOff 执行 dev_close 期间固件触发 WMI 完成 MSI：必须正常拉高中断线
    dbi.status = 0x00000001u;
    CHECK(dbi.irqAsserted());
    dbi.status = 0u; // ISR 消费

    // 3. dev_close + M3 + worker 停放完成后，kOff 屏蔽 0x82C 并置 suspended
    (void)enterSleep(&st, &ops, true, false, &pending);
    suspended = true;
    CHECK(dbi.mask == 0xffffffffu && st.maskedBySleep == 1u);

    // 4. 休眠期间到达的残余位被锁存在 0x830，中断线维持低电平
    dbi.status = 0x00000004u;
    CHECK(!dbi.irqAsserted());

    // 5. PostWake (suspended=true): 不提前解屏，保持 0x82C 屏蔽直至 kOn 退出 ASPM
    if (shouldUnmaskInPostWake(suspended))
        (void)exitSleep(&st, &ops, true, false, &pending);
    CHECK(dbi.mask == 0xffffffffu && st.maskedBySleep == 1u);

    // 6. kOn 退出 ASPM 后解屏并排空 0x830，恢复原始 mask 0x20
    uint32_t latched = exitSleep(&st, &ops, true, false, &pending);
    suspended = false;
    CHECK(latched == 0x00000004u);
    CHECK(!dbi.unmaskedWhileStatusPending);
    CHECK(dbi.mask == 0x00000020u && st.maskedBySleep == 0u && st.sleeping == 0u);
    CHECK(pending == 0x00000004u);
}

int main()
{
    testMaskDrainAndRestore();
    testFallbackAndUnattached();
    testOwnershipAndRadioTeardownGates();
    if (gFailures != 0) {
        std::fprintf(stderr, "test_wifi_sleep_mask: %d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("test_wifi_sleep_mask: PASS\n");
    return 0;
}
