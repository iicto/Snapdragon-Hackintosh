/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1E80100 APSS MPROC IPCC 门铃深睡静默排空（GIC SPI 229 / INTID 261）。
 * 硬件基址依据 Linux arch/arm64/boot/dts/qcom/x1e80100.dtsi (ipcc: mailbox@408000)
 * 与实机驱动 X1EBattery / X1ECdspService 核实：0x00408000（绝非 SM8750 的 0x00406000）。
 */
#ifndef _ARM64_X1E_IPCC_H_
#define _ARM64_X1E_IPCC_H_

#include <stdbool.h>
#include <stdint.h>

/* X1E80100 APSS MPROC IPCC 物理基址与中断号 */
#define X1E_IPCC_PHYS                  0x00408000ULL
#define X1E_IPCC_SIZE                  0x1000u
#define X1E_IPCC_INTID                 (32u + 229u)    /* 261: GIC_SPI 229 (0xe5) */

/* Linux drivers/mailbox/qcom-ipcc.c 寄存器偏移 */
#define X1E_IPCC_RECV_ID               0x10u
#define X1E_IPCC_RECV_SIGNAL_CLEAR     0x1cu
#define X1E_IPCC_NO_PENDING_IRQ        (~0u)
#define X1E_IPCC_DRAIN_MAX             64u

/* 深睡期异常风暴熔断上限（防非 MPROC 协议电平卡死） */
#define X1E_IPCC_MAX_CONSEC_ZERO       8u
#define X1E_IPCC_MAX_IRQS_PER_SLEEP    1024u
#define X1E_IPCC_MAX_DEEP_RETRIES      16u

#if defined(__aarch64__) && defined(KERNEL)
static inline void
x1e_ipcc_dsb(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}
#else
static inline void
x1e_ipcc_dsb(void)
{
}
#endif

/*
 * 按 qcom_ipcc_irq_fn 顺序排空挂起门铃：读 RECV_ID -> 写 RECV_SIGNAL_CLEAR -> dsb sy，
 * 遇 0xFFFFFFFF 停止，单次硬上限 X1E_IPCC_DRAIN_MAX (64)。
 */
static inline uint32_t
x1e_ipcc_drain_signals(uint32_t (*rd)(void *, uint32_t),
    void (*wr)(void *, uint32_t, uint32_t), void *ctx)
{
	uint32_t cleared = 0u;
	for (uint32_t i = 0u; i < X1E_IPCC_DRAIN_MAX; i++) {
		uint32_t hwirq = rd(ctx, X1E_IPCC_RECV_ID);
		if (hwirq == X1E_IPCC_NO_PENDING_IRQ) {
			break;
		}
		wr(ctx, X1E_IPCC_RECV_SIGNAL_CLEAR, hwirq);
		x1e_ipcc_dsb();
		cleared++;
	}
	return cleared;
}

/*
 * 跨循环风暴熔断裁决：若连续空读达 X1E_IPCC_MAX_CONSEC_ZERO 或单次睡眠累计中断达
 * X1E_IPCC_MAX_IRQS_PER_SLEEP，返回 true 指示本次睡眠期间在 GICD 临时屏蔽 INTID 261。
 */
static inline bool
x1e_ipcc_should_disarm(uint32_t cleared, uint32_t *consec_zero, uint32_t *total_irqs)
{
	if (total_irqs != NULL) {
		(*total_irqs)++;
	}
	if (consec_zero != NULL) {
		*consec_zero = (cleared == 0u) ? (*consec_zero + 1u) : 0u;
	}
	if (consec_zero != NULL && *consec_zero >= X1E_IPCC_MAX_CONSEC_ZERO) {
		return true;
	}
	return (total_irqs != NULL && *total_irqs >= X1E_IPCC_MAX_IRQS_PER_SLEEP);
}

#endif /* _ARM64_X1E_IPCC_H_ */
