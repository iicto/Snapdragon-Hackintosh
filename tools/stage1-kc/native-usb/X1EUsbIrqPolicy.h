/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Clean-room policy & MMIO classification helpers for native GICv3 level-triggered
 * SPI interrupts (INTIDs 385, 387, 389) on Qualcomm X1E80100 DWC3 xHCI controllers.
 *
 * Pure C/C++ header shared between X1EUsbXhci.cpp and host ASan/UBSan unit tests.
 * References xHCI 1.2 specification (§4.17.5, §5.4.2) and DT hardware bindings only.
 */

#ifndef X1E_USB_IRQ_POLICY_H
#define X1E_USB_IRQ_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified X1E80100 DWC3 xHCI GICv3 Level-High INTIDs (SPI + 32). */
#define X1E_XHCI0_GIC_INTID        385U /* soc@0/usb@a000000 (SPI 353) */
#define X1E_XHCI1_GIC_INTID        387U /* soc@0/usb@a600000 (SPI 355) */
#define X1E_XHCI2_GIC_INTID        389U /* soc@0/usb@a800000 (SPI 357) */

#define X1E_XHCI_USBSTS_EINT_BIT   (1U << 3)
#define X1E_XHCI_IMAN_IP_BIT       (1U << 0)
#define X1E_XHCI_IMAN_IE_BIT       (1U << 1)
#define X1E_XHCI_ERDP_EHB_BIT      (1U << 3)

#define X1E_XHCI_STORM_WINDOW_NS   100000000ULL /* 100 ms */
#define X1E_XHCI_STORM_LIMIT       50000U       /* >= 50k IRQs / 100 ms -> fallback */
#define X1E_XHCI_SAFETY_SWEEP_MS   1000U        /* 1 Hz safety watchdog when IRQ active */
#define X1E_XHCI_IRQ_REARM_POLLS   50U          /* 空口连续静默 50 轮(~50 ms)后再武装 SPI */

typedef struct {
	uint32_t w1c_usbsts;      /* Exact RW1C value to write to USBSTS (ONLY EINT bit 3, never PCD!) */
	uint32_t w1c_iman_mask;   /* Bitmask of interrupters s=0..2 needing IMAN.IP W1C */
	uint32_t deliver_mask;    /* Bitmask of interrupters s=0..2 with pending IP or EHB */
	bool     had_eint;
} x1e_usb_irq_ack_t;

/*
 * Compute exact storm-safe register acknowledgments for a level-triggered DWC3
 * xHCI interrupt. Strictly clears ONLY USBSTS.EINT (bit 3) so RW1C status bits
 * such as PCD (bit 4) or HSE (bit 2) are never silently lost before AppleUSBXHCI
 * observes them.
 */
static inline x1e_usb_irq_ack_t
x1e_usb_irq_classify(uint32_t usbsts, const uint32_t iman[3], const uint32_t erdp_lo[3])
{
	x1e_usb_irq_ack_t ack = { 0U, 0U, 0U, false };

	if ((usbsts & X1E_XHCI_USBSTS_EINT_BIT) != 0U) {
		ack.w1c_usbsts = X1E_XHCI_USBSTS_EINT_BIT;
		ack.had_eint = true;
	}
	for (unsigned int s = 0; s < 3U; s++) {
		bool ip = (iman[s] & X1E_XHCI_IMAN_IP_BIT) != 0U;
		bool ehb = (erdp_lo[s] & X1E_XHCI_ERDP_EHB_BIT) != 0U;
		if (ip) {
			ack.w1c_iman_mask |= (1U << s);
		}
		if (ip || ehb) {
			ack.deliver_mask |= (1U << s);
		}
	}
	return ack;
}

/*
 * Sliding-window interrupt storm guard. Returns true on the call that trips
 * storm fallback (caller should disable the GIC SPI and fall back to polling).
 */
static inline bool
x1e_usb_irq_storm_check(uint64_t now_ns, uint64_t *win_start_ns, uint32_t *win_count)
{
	if (!win_start_ns || !win_count) {
		return false;
	}
	if (*win_start_ns == 0ULL || now_ns < *win_start_ns ||
	    (now_ns - *win_start_ns) >= X1E_XHCI_STORM_WINDOW_NS) {
		*win_start_ns = now_ns;
		*win_count = 1U;
		return false;
	}
	(*win_count)++;
	return *win_count >= X1E_XHCI_STORM_LIMIT;
}

/*
 * Return wait interval in ms when native GICv3 IRQ mode is active (0 = use legacy
 * adaptive pollLoop; >0 = block on thread_wakeup event with safety sweep timeout).
 * Legacy port-unaware helper kept for backward compatibility.
 */
static inline uint32_t
x1e_usb_irq_event_wait_ms(bool want_irq, bool spi_attached, bool storm_fallback)
{
	if (!want_irq || !spi_attached || storm_fallback) {
		return 0U;
	}
	return X1E_XHCI_SAFETY_SWEEP_MS;
}

/*
 * 混合模式空口静默计数器状态转移：
 * - Qualcomm X1E80100 DWC3 单根平台 SPI (385/387/389) 仅连接 IR[0]（命令/端口热插拔/
 *   2.048s MFINDEX Wrap），不响应 AppleUSBXHCI 用于 Bulk/UASP 块传输的 IR[1] 与 Isoch IR[2]。
 * - 一旦检测到端口连接(has_connected_port)或 IR[1] 活跃传输(delivered_io)，立即归零退出
 *   SPI 休眠，交由 250 us / 1 ms 自适应高速轮询服务所有数据端点。
 * - 设备拔出后，在 50 轮排空窗口内若仍有断开善后事件(any_irq_fired)则继续保活排空；
 *   进入纯空口稳态(>= 50 轮)后，每 2.048 s 一次的 IR[0] MFINDEX Wrap 不会打断 SPI 休眠。
 */
static inline uint32_t
x1e_usb_irq_next_empty_polls(uint32_t cur_polls, bool has_connected_port,
                             bool any_irq_fired, bool delivered_io)
{
	if (has_connected_port || delivered_io) {
		return 0U;
	}
	if (cur_polls >= X1E_XHCI_IRQ_REARM_POLLS) {
		return X1E_XHCI_IRQ_REARM_POLLS;
	}
	if (any_irq_fired) {
		return 0U;
	}
	return cur_polls + 1U;
}

/*
 * 端口感知的混合等待策略：仅当控制器处于纯空口稳态(无连接/无挂起 CSC 且已满 50 轮排空)时
 * 才启用 GICv3 SPI + 1000 ms 安全看门狗休眠；有设备接入或排空期返回 0 走高速自适应轮询。
 */
static inline uint32_t
x1e_usb_irq_hybrid_wait_ms(bool want_irq, bool spi_attached, bool storm_fallback,
                           bool has_connected_port, uint32_t empty_idle_polls)
{
	if (!want_irq || !spi_attached || storm_fallback || has_connected_port) {
		return 0U;
	}
	if (empty_idle_polls < X1E_XHCI_IRQ_REARM_POLLS) {
		return 0U;
	}
	return X1E_XHCI_SAFETY_SWEEP_MS;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_USB_IRQ_POLICY_H */
