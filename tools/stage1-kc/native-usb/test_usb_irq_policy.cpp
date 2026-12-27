/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host ASan/UBSan unit tests for X1E80100 DWC3 xHCI native GICv3 level IRQ policy.
 */

#include "X1EUsbIrqPolicy.h"

#include <assert.h>
#include <stdio.h>

static void
test_w1c_preserves_pcd_and_hse(void)
{
	/* USBSTS has EINT (bit 3) + PCD (bit 4) + HSE (bit 2) set simultaneously. */
	const uint32_t usbsts = (1U << 2) | (1U << 3) | (1U << 4);
	const uint32_t iman[3] = { 0x3U, 0x2U, 0x0U };
	const uint32_t erdp[3] = { 0x0U, 0x8U, 0x0U };

	auto ack = x1e_usb_irq_classify(usbsts, iman, erdp);
	/* MUST clear ONLY bit 3 (EINT) — NEVER touch PCD (bit 4) or HSE (bit 2)! */
	assert(ack.w1c_usbsts == X1E_XHCI_USBSTS_EINT_BIT);
	assert(ack.had_eint);
	/* IR[0] has IP=1 -> W1C & deliver; IR[1] has EHB=1 -> deliver only; IR[2] idle */
	assert(ack.w1c_iman_mask == 0x1U);
	assert(ack.deliver_mask == 0x3U);

	/* Idle controller: zero writes, zero delivery */
	const uint32_t idle_iman[3] = { 0x2U, 0x2U, 0x0U };
	const uint32_t idle_erdp[3] = { 0x0U, 0x0U, 0x0U };
	ack = x1e_usb_irq_classify(0x10U /* PCD only, no EINT */, idle_iman, idle_erdp);
	assert(ack.w1c_usbsts == 0U);
	assert(!ack.had_eint);
	assert(ack.w1c_iman_mask == 0U);
	assert(ack.deliver_mask == 0U);
}

static void
test_storm_guard(void)
{
	uint64_t ws = 0ULL;
	uint32_t wc = 0U;

	/* Normal traffic across multiple 100 ms windows never trips */
	for (uint64_t t = 1000ULL; t < 1000000000ULL; t += 1000000ULL) {
		assert(!x1e_usb_irq_storm_check(t, &ws, &wc));
	}

	/* Burst of 50,000 IRQs within 10 ms trips storm fallback on exact 50,000th */
	ws = 0ULL;
	wc = 0U;
	bool tripped = false;
	for (uint32_t i = 1; i <= X1E_XHCI_STORM_LIMIT; i++) {
		tripped = x1e_usb_irq_storm_check(500000000ULL + i * 100ULL, &ws, &wc);
		if (i < X1E_XHCI_STORM_LIMIT) {
			assert(!tripped);
		}
	}
	assert(tripped);
}

static void
test_event_wait_policy(void)
{
	assert(x1e_usb_irq_event_wait_ms(false, true, false) == 0U);
	assert(x1e_usb_irq_event_wait_ms(true, false, false) == 0U);
	assert(x1e_usb_irq_event_wait_ms(true, true, true) == 0U);
	assert(x1e_usb_irq_event_wait_ms(true, true, false) == X1E_XHCI_SAFETY_SWEEP_MS);
}

static void
test_hybrid_port_aware_policy(void)
{
	/* 1. 空口冷启动：前 49 轮保持轮询排空，第 50 轮进入 GICv3 SPI 1000 ms 休眠 */
	uint32_t empty = 0U;
	for (uint32_t i = 0; i < X1E_XHCI_IRQ_REARM_POLLS - 1U; i++) {
		empty = x1e_usb_irq_next_empty_polls(empty, false, false, false);
		assert(x1e_usb_irq_hybrid_wait_ms(true, true, false, false, empty) == 0U);
	}
	empty = x1e_usb_irq_next_empty_polls(empty, false, false, false);
	assert(empty == X1E_XHCI_IRQ_REARM_POLLS);
	assert(x1e_usb_irq_hybrid_wait_ms(true, true, false, false, empty) == X1E_XHCI_SAFETY_SWEEP_MS);

	/* 2. 空口稳态下收到 2.048 s IR[0] MFINDEX Wrap (any_irq=true, conn=false, io=false)：
	 *    绝不退回 1 ms 轮询，直接保持 GICv3 SPI 省电态 */
	empty = x1e_usb_irq_next_empty_polls(empty, false, true, false);
	assert(empty == X1E_XHCI_IRQ_REARM_POLLS);
	assert(x1e_usb_irq_hybrid_wait_ms(true, true, false, false, empty) == X1E_XHCI_SAFETY_SWEEP_MS);

	/* 3. 插入移动硬盘 (has_connected_port=true)：立刻归零并退出 SPI，切回高速轮询服务 IR[1] */
	empty = x1e_usb_irq_next_empty_polls(empty, true, true, false);
	assert(empty == 0U);
	assert(x1e_usb_irq_hybrid_wait_ms(true, true, false, true, empty) == 0U);
	/* 即使外部强行传入满排空计数，只要有设备连接也绝不允许进入 SPI 1000 ms 阻塞 */
	assert(x1e_usb_irq_hybrid_wait_ms(true, true, false, true, X1E_XHCI_IRQ_REARM_POLLS) == 0U);

	/* 4. 拔出硬盘：排空窗口内收到断开善后事件会重置计数继续 1 ms 排空 */
	for (uint32_t i = 0; i < 10U; i++) {
		empty = x1e_usb_irq_next_empty_polls(empty, false, false, false);
		assert(x1e_usb_irq_hybrid_wait_ms(true, true, false, false, empty) == 0U);
	}
	empty = x1e_usb_irq_next_empty_polls(empty, false, true, false);
	assert(empty == 0U);
	/* 连续 50 轮空口零事件后重新武装 GICv3 SPI */
	for (uint32_t i = 0; i < X1E_XHCI_IRQ_REARM_POLLS; i++) {
		empty = x1e_usb_irq_next_empty_polls(empty, false, false, false);
	}
	assert(x1e_usb_irq_hybrid_wait_ms(true, true, false, false, empty) == X1E_XHCI_SAFETY_SWEEP_MS);

	/* 5. 若极端时序下空口状态却收到 IR[1] 传输完成(delivered_io=true)，立刻退回高速轮询 */
	empty = x1e_usb_irq_next_empty_polls(empty, false, true, true);
	assert(empty == 0U);
	assert(x1e_usb_irq_hybrid_wait_ms(true, true, false, false, empty) == 0U);

	/* 6. 开关关闭 / 未 attach / 风暴熔断时一律返回 0 */
	assert(x1e_usb_irq_hybrid_wait_ms(false, true, false, false, X1E_XHCI_IRQ_REARM_POLLS) == 0U);
	assert(x1e_usb_irq_hybrid_wait_ms(true, false, false, false, X1E_XHCI_IRQ_REARM_POLLS) == 0U);
	assert(x1e_usb_irq_hybrid_wait_ms(true, true, true, false, X1E_XHCI_IRQ_REARM_POLLS) == 0U);
}

int
main(void)
{
	test_w1c_preserves_pcd_and_hse();
	test_storm_guard();
	test_event_wait_policy();
	test_hybrid_port_aware_policy();
	printf("test_usb_irq_policy: all assertions passed\n");
	return 0;
}
