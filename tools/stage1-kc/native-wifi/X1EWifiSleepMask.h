// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EWifiSleepMask.h: Pure testable state machine for masking PCIe DWC internal-MSI
// group 0 (0x82C) during system s2idle sleep so level-triggered INTID 173 (SPI 141)
// does not wake the SoC every ~80 ms, while preserving latched 0x830 status bits.
#pragma once

#include <stdint.h>

namespace x1e_wifi_sleep {

static constexpr uint32_t kDwcMsiEnableOff = 0x828u;
static constexpr uint32_t kDwcMsiMaskOff   = 0x82Cu;
static constexpr uint32_t kDwcMsiStatusOff = 0x830u;

struct RegOps {
    void *ctx;
    uint32_t (*r32)(void *ctx, uint32_t off);
    void (*w32)(void *ctx, uint32_t off, uint32_t val);
    void (*barrier)(void);
};

struct State {
    volatile uint32_t sleeping = 0u;
    volatile uint32_t maskedBySleep = 0u;
    volatile uint32_t sleepCycles = 0u;
    volatile uint32_t wakeCycles = 0u;
    volatile uint32_t drainedBits = 0u;
    uint32_t savedMask = 0u;
};

// 休眠掩码所有权判定：
// - sleepMode >= 1 且驱动就绪时，IOPMrootDomain 将在 kIOMessageSystemWillSleep 之后继续调用
//   X1EWifi::setPowerState(kOff) 执行 dev_close(primary) 与 MHI M3，期间必须保持 PCIe4 MSI
//   畅通以接收固件 WMI 完成中断，改由 setPowerState(kOff) 在 worker 停放后再屏蔽 0x82C。
// - sleepMode == 0（legacy 模式）或驱动未就绪时，setPowerState(kOff) 为空操作，仍由 PreSleep
//   提前屏蔽 0x82C 以阻止 s2idle 期间 INTID 173 (SPI 141) 唤醒风暴。
static inline bool shouldMaskInPreSleep(uint32_t sleepMode, bool driverReady)
{
    return (sleepMode == 0u) || !driverReady;
}

// 唤醒解屏所有权判定：
// - 若本次睡眠由 setPowerState(kOff) 接管（wifiSuspended == true），此时 PCIe4 仍处于
//   ASPM L1/L1SS 与 GIC SPI 141 屏蔽态，必须交由 setPowerState(kOn) 按严格逆序
//   （退 ASPM -> 解屏 0x82C -> 启 SPI 141 -> 退停放 -> 退 M3）恢复。
// - 若 wifiSuspended == false（如 mode == 0 或睡眠被提前取消），由 PostWake 负责解屏。
static inline bool shouldUnmaskInPostWake(bool wifiSuspended)
{
    return !wifiSuspended;
}

// 关/开射频完成判定：nw_wifi_power() 在入队瞬间即改写 status.state，必须同步等待
// nw_wifi_teardown_pending() == 0 确认 worker 已完整跑完 dev_close / dev_open。
static inline bool isRadioOffComplete(uint32_t staState, uint32_t staOffValue, int teardownPending)
{
    return (staState == staOffValue) && (teardownPending == 0);
}

static inline bool isRadioOnComplete(uint32_t staState, uint32_t staOffValue, int teardownPending)
{
    return (staState != staOffValue) && (teardownPending == 0);
}

// Enter sleep: mask DWC iMSI group 0 (0x82C) while leaving enable (0x828) intact,
// then drain any already-latched 0x830 status bits into *pendingOut and W1C them
// so the level-triggered SPI 141 / INTID 173 line drops low before WFI.
static inline uint32_t enterSleep(State *st, const RegOps *ops, bool msiAttached,
                                  bool stormFallback, volatile uint32_t *pendingOut)
{
    if (!st || !ops || !ops->r32 || !ops->w32)
        return 0u;
    __atomic_store_n(&st->sleeping, 1u, __ATOMIC_RELEASE);
    if (!msiAttached || stormFallback)
        return 0u;
    if (!__atomic_load_n(&st->maskedBySleep, __ATOMIC_ACQUIRE)) {
        st->savedMask = ops->r32(ops->ctx, kDwcMsiMaskOff);
        __atomic_store_n(&st->maskedBySleep, 1u, __ATOMIC_RELEASE);
    }
    ops->w32(ops->ctx, kDwcMsiMaskOff, 0xffffffffu);
    if (ops->barrier)
        ops->barrier();
    const uint32_t stale = ops->r32(ops->ctx, kDwcMsiStatusOff);
    if (stale) {
        if (pendingOut)
            __atomic_fetch_or(pendingOut, stale, __ATOMIC_RELEASE);
        ops->w32(ops->ctx, kDwcMsiStatusOff, stale);
        if (ops->barrier)
            ops->barrier();
        __atomic_fetch_or(&st->drainedBits, stale, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&st->sleepCycles, 1u, __ATOMIC_RELAXED);
    return stale;
}

// Exit sleep: drain any status bits latched while masked (without losing them),
// clear them via W1C before unmasking 0x82C, restore savedMask if MSI is still
// active, and clear sleeping.
static inline uint32_t exitSleep(State *st, const RegOps *ops, bool msiAttached,
                                 bool stormFallback, volatile uint32_t *pendingOut)
{
    if (!st || !ops || !ops->r32 || !ops->w32)
        return 0u;
    const bool wasMasked = __atomic_exchange_n(&st->maskedBySleep, 0u, __ATOMIC_ACQ_REL) != 0u;
    uint32_t latched = 0u;
    if (wasMasked) {
        latched = ops->r32(ops->ctx, kDwcMsiStatusOff);
        if (latched) {
            if (pendingOut)
                __atomic_fetch_or(pendingOut, latched, __ATOMIC_RELEASE);
            ops->w32(ops->ctx, kDwcMsiStatusOff, latched);
            if (ops->barrier)
                ops->barrier();
            __atomic_fetch_or(&st->drainedBits, latched, __ATOMIC_RELAXED);
        }
        if (msiAttached && !stormFallback) {
            ops->w32(ops->ctx, kDwcMsiMaskOff, st->savedMask);
            if (ops->barrier)
                ops->barrier();
        }
        __atomic_add_fetch(&st->wakeCycles, 1u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&st->sleeping, 0u, __ATOMIC_RELEASE);
    return latched;
}

} // namespace x1e_wifi_sleep
