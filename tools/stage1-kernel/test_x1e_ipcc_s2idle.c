/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * X1E80100 深睡 IPCC 门铃静默排空与风暴熔断宿主单测（x1e_ipcc.h）。
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "x1e_ipcc.h"

struct ipcc_mock {
	uint32_t pending[8];
	uint32_t count;
	uint32_t idx;
	int wedged;
	uint32_t ops_kind[140]; /* 1 = rd, 2 = wr */
	uint32_t ops_off[140];
	uint32_t ops_val[140];
	uint32_t nops;
};

static uint32_t
mock_rd(void *ctx, uint32_t off)
{
	struct ipcc_mock *m = (struct ipcc_mock *)ctx;
	assert(off == X1E_IPCC_RECV_ID);
	uint32_t val;
	if (m->wedged) {
		val = (3u << 16) | 0u; /* LPASS GLINK */
	} else if (m->idx < m->count) {
		val = m->pending[m->idx];
	} else {
		val = X1E_IPCC_NO_PENDING_IRQ;
	}
	if (m->nops < 140u) {
		m->ops_kind[m->nops] = 1u;
		m->ops_off[m->nops] = off;
		m->ops_val[m->nops] = val;
		m->nops++;
	}
	return val;
}

static void
mock_wr(void *ctx, uint32_t off, uint32_t val)
{
	struct ipcc_mock *m = (struct ipcc_mock *)ctx;
	assert(off == X1E_IPCC_RECV_SIGNAL_CLEAR);
	if (m->nops < 140u) {
		m->ops_kind[m->nops] = 2u;
		m->ops_off[m->nops] = off;
		m->ops_val[m->nops] = val;
		m->nops++;
	}
	if (!m->wedged) {
		assert(m->idx < m->count && m->pending[m->idx] == val);
		m->idx++;
	}
}

int
main(void)
{
	/* 严格核验 X1E80100 物理基址（绝非 SM8750 的 0x00406000）与中断号 */
	assert(X1E_IPCC_PHYS == 0x00408000ULL);
	assert(X1E_IPCC_SIZE == 0x1000u);
	assert(X1E_IPCC_INTID == 261u);
	assert(X1E_IPCC_RECV_ID == 0x10u);
	assert(X1E_IPCC_RECV_SIGNAL_CLEAR == 0x1cu);
	assert(X1E_IPCC_NO_PENDING_IRQ == 0xffffffffu);

	/* 1. 无挂起信号：仅 1 次读，0 次写 */
	{
		struct ipcc_mock m;
		memset(&m, 0, sizeof(m));
		uint32_t n = x1e_ipcc_drain_signals(mock_rd, mock_wr, &m);
		assert(n == 0u);
		assert(m.nops == 1u && m.ops_kind[0] == 1u && m.ops_off[0] == X1E_IPCC_RECV_ID);
	}

	/* 2. 多挂起信号（LPASS GLINK / LPASS SMP2P / AOP QMP）：严格 rd->wr 顺序 */
	{
		struct ipcc_mock m;
		memset(&m, 0, sizeof(m));
		m.pending[0] = (3u << 16) | 0u;
		m.pending[1] = (3u << 16) | 2u;
		m.pending[2] = (0u << 16) | 0u;
		m.count = 3u;
		uint32_t n = x1e_ipcc_drain_signals(mock_rd, mock_wr, &m);
		assert(n == 3u);
		assert(m.idx == 3u);
		assert(m.nops == 7u);
		for (uint32_t i = 0u; i < 3u; i++) {
			assert(m.ops_kind[2u * i] == 1u && m.ops_off[2u * i] == X1E_IPCC_RECV_ID);
			assert(m.ops_kind[2u * i + 1u] == 2u && m.ops_off[2u * i + 1u] == X1E_IPCC_RECV_SIGNAL_CLEAR);
			assert(m.ops_val[2u * i] == m.pending[i] && m.ops_val[2u * i + 1u] == m.pending[i]);
		}
		assert(m.ops_kind[6] == 1u && m.ops_val[6] == X1E_IPCC_NO_PENDING_IRQ);
	}

	/* 3. 卡死寄存器：硬上限 X1E_IPCC_DRAIN_MAX (64) */
	{
		struct ipcc_mock m;
		memset(&m, 0, sizeof(m));
		m.wedged = 1;
		uint32_t n = x1e_ipcc_drain_signals(mock_rd, mock_wr, &m);
		assert(n == X1E_IPCC_DRAIN_MAX);
		assert(m.nops == 2u * X1E_IPCC_DRAIN_MAX);
	}

	/* 4. 连续空读风暴熔断与清零恢复 */
	{
		uint32_t cz = 0u, tot = 0u;
		for (uint32_t i = 0u; i < X1E_IPCC_MAX_CONSEC_ZERO - 1u; i++) {
			assert(!x1e_ipcc_should_disarm(0u, &cz, &tot));
		}
		/* 来了一次真实信号，连续空读清零 */
		assert(!x1e_ipcc_should_disarm(1u, &cz, &tot));
		assert(cz == 0u);
		for (uint32_t i = 0u; i < X1E_IPCC_MAX_CONSEC_ZERO - 1u; i++) {
			assert(!x1e_ipcc_should_disarm(0u, &cz, &tot));
		}
		assert(x1e_ipcc_should_disarm(0u, &cz, &tot));
	}

	/* 5. 单次睡眠总次数上限熔断 */
	{
		uint32_t cz = 0u, tot = 0u;
		for (uint32_t i = 0u; i < X1E_IPCC_MAX_IRQS_PER_SLEEP - 1u; i++) {
			assert(!x1e_ipcc_should_disarm(1u, &cz, &tot));
		}
		assert(x1e_ipcc_should_disarm(1u, &cz, &tot));
	}

	printf("test_x1e_ipcc_s2idle: PASS\n");
	return 0;
}
