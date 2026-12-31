// SPDX-License-Identifier: BSD-2-Clause-Patent
// X1EUsbNubIrq.h: X1E80100 DWC3 xHCI route-ir0 零轮询单源 Level SPI 中断契约与风暴保护。
// 纯 C++ 头文件（零 IOKit 依赖），供 X1EUsbXhci.cpp 与宿主机 ASan/UBSan 单测共用。
#pragma once

#include <stdbool.h>
#include <stdint.h>

namespace x1e_usb_irq {

// 借鉴 onepluspad-2pro-macos NubInterrupt.h：无锁原子在途计数，确保 unregister/free 严格排空。
template <class Action, class Target, class Nub>
struct NubSource {
    Action action = nullptr;
    Target *target = nullptr;
    void *refCon = nullptr;
    Nub *nub = nullptr;
    volatile uint32_t enabled = 0;
    volatile uint32_t inFlight = 0;
    volatile uint32_t closed = 0;
    volatile uint64_t registers = 0;
    volatile uint64_t unregisters = 0;
    volatile uint64_t enables = 0;
    volatile uint64_t disables = 0;
    volatile uint64_t refused = 0;
    volatile uint64_t delivered = 0;
    volatile uint64_t stale = 0;

    bool registered() const
    {
        return __atomic_load_n(&action, __ATOMIC_ACQUIRE) != nullptr;
    }

    bool foreign(const Nub *n)
    {
        if (!registered() || nub == n)
            return false;
        __atomic_add_fetch(&stale, 1ULL, __ATOMIC_RELAXED);
        return true;
    }

    bool live() const
    {
        return !__atomic_load_n(&closed, __ATOMIC_SEQ_CST) &&
               __atomic_load_n(&enabled, __ATOMIC_SEQ_CST) != 0u &&
               registered();
    }

    bool install(Target *t, Action a, void *r, Nub *n)
    {
        if (!a || registered())
            return false;
        __atomic_store_n(&enabled, 0u, __ATOMIC_SEQ_CST);
        target = t;
        refCon = r;
        nub = n;
        __atomic_store_n(&action, a, __ATOMIC_RELEASE);
        __atomic_add_fetch(&registers, 1ULL, __ATOMIC_RELAXED);
        return true;
    }

    template <class SleepFn>
    bool quiesce(SleepFn waitMs, unsigned budgetMs)
    {
        __atomic_store_n(&enabled, 0u, __ATOMIC_SEQ_CST);
        for (unsigned i = 0; i < budgetMs && __atomic_load_n(&inFlight, __ATOMIC_SEQ_CST) != 0u; ++i)
            waitMs(1u);
        return __atomic_load_n(&inFlight, __ATOMIC_SEQ_CST) == 0u;
    }

    template <class SleepFn>
    bool remove(const Nub *n, SleepFn waitMs, unsigned budgetMs)
    {
        if (foreign(n))
            return true;
        const bool idle = quiesce(waitMs, budgetMs);
        __atomic_store_n(&action, Action(nullptr), __ATOMIC_RELEASE);
        target = nullptr;
        refCon = nullptr;
        __atomic_add_fetch(&unregisters, 1ULL, __ATOMIC_RELAXED);
        return idle;
    }

    bool enable(const Nub *n)
    {
        __atomic_add_fetch(&enables, 1ULL, __ATOMIC_RELAXED);
        if (__atomic_load_n(&closed, __ATOMIC_SEQ_CST) || !registered() || foreign(n)) {
            __atomic_add_fetch(&refused, 1ULL, __ATOMIC_RELAXED);
            return false;
        }
        __atomic_store_n(&enabled, 1u, __ATOMIC_SEQ_CST);
        return true;
    }

    void disable(const Nub *n)
    {
        if (foreign(n))
            return;
        __atomic_add_fetch(&disables, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&enabled, 0u, __ATOMIC_SEQ_CST);
    }

    bool deliver()
    {
        __atomic_add_fetch(&inFlight, 1u, __ATOMIC_SEQ_CST);
        const Action a = live() ? __atomic_load_n(&action, __ATOMIC_ACQUIRE) : nullptr;
        if (a) {
            a(target, refCon, nub, 0);
            __atomic_add_fetch(&delivered, 1ULL, __ATOMIC_RELAXED);
        }
        __atomic_sub_fetch(&inFlight, 1u, __ATOMIC_SEQ_CST);
        return a != nullptr;
    }

    void open()
    {
        __atomic_store_n(&enabled, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&action, Action(nullptr), __ATOMIC_RELEASE);
        target = nullptr;
        refCon = nullptr;
        nub = nullptr;
        __atomic_store_n(&closed, 0u, __ATOMIC_SEQ_CST);
    }

    template <class SleepFn>
    bool close(SleepFn waitMs, unsigned budgetMs)
    {
        __atomic_store_n(&closed, 1u, __ATOMIC_SEQ_CST);
        return quiesce(waitMs, budgetMs);
    }
};

// route-ir0 模式下原生 Level SPI 中断风暴熔断器（100 ms 内达到 20,000 次即熔断切入 1 ms 降级轮询）
static constexpr uint64_t kRouteIr0StormWindowNs = 100000000ULL;
static constexpr uint32_t kRouteIr0StormLimit = 20000u;

struct StormGuard {
    uint64_t winStartNs = 0ULL;
    uint32_t winCount = 0u;

    bool hit(uint64_t nowNs)
    {
        if (winStartNs == 0ULL || nowNs < winStartNs || (nowNs - winStartNs) >= kRouteIr0StormWindowNs) {
            winStartNs = nowNs;
            winCount = 1u;
            return false;
        }
        ++winCount;
        return winCount >= kRouteIr0StormLimit;
    }
};

// 裁决 route-ir0 模式下是否使用原生 Level SPI 直通（不唤醒降级轮询线程）
static inline bool useNativeSpi(bool wantIrq, bool spiAttached, bool stormFallback, bool sysSleeping)
{
    return wantIrq && spiAttached && !stormFallback && !sysSleeping;
}

// 裁决 route-ir0 模式下后台线程是否应执行 1 ms 降级轮询（正常 SPI 稳态下永远返回 false = 零轮询）
static inline bool shouldRunFallbackPoll(bool wantIrq, bool spiAttached, bool stormFallback,
                                         bool sysSleeping, bool sourceLive)
{
    if (sysSleeping || !sourceLive)
        return false;
    return !wantIrq || !spiAttached || stormFallback;
}

// 裁决 route-ir0 模式下 U3 守护线程等待间隔（ms）：
// - 系统睡眠：500 ms
// - 近期（<=2s）有 USB 中断或 PORTSC 活动：1 ms 极速守护（确保 USB3 Address Device 后 1 ms 内 U3 立即拉回 U0）
// - 仅 USB2 Resume 倒计时：5 ms 速扫
// - 稳态零事件：1000 ms（保持零隐性轮询唤醒）
static inline uint32_t u3GuardianSleepMs(bool sysSleeping, bool anyUsb2Resuming,
                                         bool recentPortScWrite, bool routeIr0)
{
    if (sysSleeping)
        return 500u;
    if (recentPortScWrite)
        return 1u;
    if (anyUsb2Resuming)
        return 5u;
    return routeIr0 ? 1000u : 50u;
}

} // namespace x1e_usb_irq
