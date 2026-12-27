/*
 * Host ASan/UBSan unit test for 0067-x1e-arm64-el0-mrs-timebase-emul.patch:
 * verifies the AArch64 MRS encoding matcher for CNTPCT_EL0, CNTVCT_EL0,
 * CNTPCTSS_EL0, and CNTVCTSS_EL0 across all destination registers x0..x30/xzr
 * and rejects adjacent non-timer system registers or MSR writes.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

static bool
x1e_is_emulatable_timer_mrs(uint32_t instr, uint32_t *out_rt)
{
	uint32_t masked = instr & 0xFFFFFFE0u;
	if (masked == 0xD53BE020u || /* MRS Xt, CNTPCT_EL0   (op0=3,op1=3,CRn=14,CRm=0,op2=1) */
	    masked == 0xD53BE040u || /* MRS Xt, CNTVCT_EL0   (op0=3,op1=3,CRn=14,CRm=0,op2=2) */
	    masked == 0xD53BE0A0u || /* MRS Xt, CNTPCTSS_EL0 (op0=3,op1=3,CRn=14,CRm=0,op2=5) */
	    masked == 0xD53BE0C0u) { /* MRS Xt, CNTVCTSS_EL0 (op0=3,op1=3,CRn=14,CRm=0,op2=6) */
		if (out_rt) {
			*out_rt = instr & 0x1Fu;
		}
		return true;
	}
	return false;
}

static uint32_t
encode_mrs(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
	/* AArch64 MRS encoding: 1101 0101 0011 op0[1:0] op1[2:0] CRn[3:0] CRm[3:0] op2[2:0] Rt[4:0] */
	return 0xD5200000u | ((op0 & 3u) << 19) | ((op1 & 7u) << 16) |
	       ((crn & 15u) << 12) | ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}

int
main(void)
{
	const uint32_t timer_op2s[4] = { 1u, 2u, 5u, 6u };
	for (int i = 0; i < 4; i++) {
		for (uint32_t rt = 0; rt < 32u; rt++) {
			uint32_t insn = encode_mrs(3u, 3u, 14u, 0u, timer_op2s[i], rt);
			uint32_t got_rt = 99u;
			assert(x1e_is_emulatable_timer_mrs(insn, &got_rt));
			assert(got_rt == rt);
		}
	}

	/* Adjacent timer/control registers MUST NOT match */
	assert(!x1e_is_emulatable_timer_mrs(encode_mrs(3u, 3u, 14u, 0u, 0u, 0u), NULL)); /* CNTFRQ_EL0 */
	assert(!x1e_is_emulatable_timer_mrs(encode_mrs(3u, 3u, 14u, 0u, 3u, 0u), NULL));
	assert(!x1e_is_emulatable_timer_mrs(encode_mrs(3u, 3u, 14u, 0u, 4u, 0u), NULL));
	assert(!x1e_is_emulatable_timer_mrs(encode_mrs(3u, 3u, 14u, 0u, 7u, 0u), NULL));
	assert(!x1e_is_emulatable_timer_mrs(encode_mrs(3u, 3u, 14u, 2u, 1u, 0u), NULL)); /* CNTP_CTL_EL0 */
	assert(!x1e_is_emulatable_timer_mrs(encode_mrs(3u, 0u, 14u, 0u, 2u, 0u), NULL)); /* wrong op1 */
	/* MSR (write, bit 21 cleared) MUST NOT match */
	assert(!x1e_is_emulatable_timer_mrs(0xD51BE040u, NULL));
	assert(!x1e_is_emulatable_timer_mrs(0u, NULL));
	assert(!x1e_is_emulatable_timer_mrs(0xFFFFFFFFu, NULL));

	printf("test_el0_mrs_emul: all assertions passed\n");
	return 0;
}
