/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * Host ASan/UBSan unit tests for X1E80100 runtime PSCI CPU_SUSPEND idle policy.
 */

#include "x1e_psci_idle_policy.h"

#include <assert.h>
#include <stdio.h>

static x1e_psci_decision_in_t
make_base_in(void)
{
	x1e_psci_decision_in_t in{};
	in.mode = X1E_IDLE_MODE_CORE;
	in.psci_ready = true;
	in.osi_active = false;
	in.circuit_tripped = false;
	in.irq_pending = false;
	in.cluster_all_idle = false;
	in.domain_all_idle = false;
	in.rem_ticks = 24000ULL;         /* 1000 us @ 24 MHz */
	in.min_core_ticks = 14400ULL;    /* 600 us @ 24 MHz */
	in.cluster_rem_ticks = 72000ULL; /* 3000 us @ 24 MHz */
	in.min_cluster_ticks = 60000ULL; /* 2500 us @ 24 MHz */
	in.domain_rem_ticks = 240000ULL; /* 10000 us @ 24 MHz */
	in.min_domain_ticks = 216000ULL; /* 9000 us @ 24 MHz */
	in.core_param = X1E_PSCI_DEFAULT_CORE_PARAM;
	in.cluster_param = X1E_PSCI_DEFAULT_CLUSTER_PARAM;
	in.domain_param = X1E_PSCI_DEFAULT_DOMAIN_PARAM;
	return in;
}

static void
test_safe_retention_guard(void)
{
	/* Verify ARM DEN0022D SMC function IDs (0x8400000E is SYSTEM_SUSPEND, not SET_SUSPEND_MODE). */
	assert(X1E_PSCI_FN_VERSION == 0x84000000U);
	assert(X1E_PSCI_FN_FEATURES == 0x8400000AU);
	assert(X1E_PSCI_FN_SET_SUSPEND_MODE == 0x8400000FU);
	assert(X1E_PSCI_FN_SET_SUSPEND_MODE != 0x8400000EU);
	assert(X1E_PSCI_FN_CPU_SUSPEND_64 == 0xC4000001U);

	assert(!x1e_psci_param_is_safe_retention(0U));
	assert(x1e_psci_param_is_safe_retention(0x00000004U));  /* cpu-sleep-0 */
	assert(x1e_psci_param_is_safe_retention(0x01000044U));  /* cluster-sleep-0 */
	assert(x1e_psci_param_is_safe_retention(0x01000054U));  /* cluster-sleep-1 */
	assert(x1e_psci_param_is_safe_retention(0x0200C354U));  /* domain-sleep-0 */

	/* Reject Original StateID Powerdown bit (bit 16) */
	assert(!x1e_psci_param_is_safe_retention(0x00010004U));
	assert(!x1e_psci_param_is_safe_retention(0x01010044U));
	assert(!x1e_psci_param_is_safe_retention(0x0201C354U));

	/* Reject Extended StateID Powerdown bit (bit 30) */
	assert(!x1e_psci_param_is_safe_retention(0x40000004U));
	assert(!x1e_psci_param_is_safe_retention(0x41000044U));
	assert(!x1e_psci_param_is_safe_retention(0x4200C354U));
	assert(!x1e_psci_param_is_safe_retention(0xFFFFFFFFU));
}

static void
test_remaining_and_min_horizons(void)
{
	assert(x1e_psci_remaining_ticks(UINT64_MAX, 1000ULL) == UINT64_MAX);
	assert(x1e_psci_remaining_ticks(1000ULL, 1000ULL) == 0ULL);
	assert(x1e_psci_remaining_ticks(999ULL, 1000ULL) == 0ULL);
	assert(x1e_psci_remaining_ticks(2500ULL, 1000ULL) == 1500ULL);

	const uint64_t all_far[4] = { UINT64_MAX, 100000ULL, 80000ULL, 90000ULL };
	assert(x1e_psci_cluster_min_remaining(all_far, 10000ULL) == 70000ULL);

	const uint64_t one_near[4] = { UINT64_MAX, 100000ULL, 10500ULL, 90000ULL };
	assert(x1e_psci_cluster_min_remaining(one_near, 10000ULL) == 500ULL);

	const uint64_t race_zero[4] = { UINT64_MAX, 100000ULL, 0ULL, 90000ULL };
	assert(x1e_psci_cluster_min_remaining(race_zero, 10000ULL) == 0ULL);

	uint64_t dom_dls[12];
	for (int i = 0; i < 12; i++) {
		dom_dls[i] = 500000ULL;
	}
	dom_dls[7] = 250000ULL;
	assert(x1e_psci_domain_min_remaining(dom_dls, 0xFFFU, 10000ULL) == 240000ULL);
	assert(x1e_psci_domain_min_remaining(dom_dls, 0U, 10000ULL) == 0ULL);
	/* Inactive CPU ignored */
	dom_dls[11] = 0ULL;
	assert(x1e_psci_domain_min_remaining(dom_dls, 0x7FFU, 10000ULL) == 240000ULL);
	/* Active CPU with deadline=0 conservatively returns 0 */
	assert(x1e_psci_domain_min_remaining(dom_dls, 0xFFFU, 10000ULL) == 0ULL);
}

static void
test_modes_and_guards(void)
{
	auto in = make_base_in();
	in.mode = X1E_IDLE_MODE_WFI;
	auto d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_WFI && d.power_state == 0U);

	in = make_base_in();
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x4U);

	in.rem_ticks = in.min_core_ticks;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_CORE);
	in.rem_ticks = in.min_core_ticks - 1ULL;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in.rem_ticks = UINT64_MAX;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_CORE);

	in = make_base_in();
	in.irq_pending = true;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.psci_ready = false;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.circuit_tripped = true;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.core_param = 0x40000004U;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.mode = X1E_IDLE_MODE_PROBE_ONCE;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_PROBE_ONCE && d.power_state == 0x4U);
	in.rem_ticks = 100ULL;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in = make_base_in();
	in.mode = 99;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);
}

static void
test_osi_cluster_and_domain_modes(void)
{
	auto in = make_base_in();
	in.mode = X1E_IDLE_MODE_OSI_CLUSTER;
	in.osi_active = true;
	in.cluster_all_idle = true;

	auto d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CLUSTER && d.power_state == 0x01000044U);

	in.cluster_all_idle = false;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x00000004U);

	in.cluster_all_idle = true;
	in.cluster_rem_ticks = in.min_cluster_ticks - 1ULL;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x00000004U);

	in.cluster_rem_ticks = in.min_cluster_ticks + 1000ULL;
	in.osi_active = false;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x00000004U);

	/* Mode 4: 3-tier OSI domain -> cluster -> core -> WFI */
	in = make_base_in();
	in.mode = X1E_IDLE_MODE_OSI_DOMAIN;
	in.osi_active = true;
	in.cluster_all_idle = true;
	in.domain_all_idle = true;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_DOMAIN && d.power_state == 0x0200C354U);

	/* Domain horizon too short -> cleanly demote to cluster */
	in.domain_rem_ticks = in.min_domain_ticks - 1ULL;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CLUSTER && d.power_state == 0x01000044U);

	/* Unsafe domain powerdown param -> cleanly demote to cluster */
	in.domain_rem_ticks = in.min_domain_ticks + 1000ULL;
	in.domain_param = 0x4200C354U;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CLUSTER && d.power_state == 0x01000044U);

	/* Cluster also not all idle -> demote to core */
	in.domain_all_idle = false;
	in.cluster_all_idle = false;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_CORE && d.power_state == 0x00000004U);

	/* Core also too short -> WFI */
	in.rem_ticks = 100ULL;
	d = x1e_psci_decide(&in);
	assert(d.action == X1E_IDLE_ACT_WFI);
}

static void
test_circuit_breaker_and_osi_denied(void)
{
	uint32_t errs = 0U;
	bool tripped = false;

	for (int i = 0; i < 10; i++) {
		assert(x1e_psci_classify_result(true, X1E_PSCI_RET_DENIED, &errs, &tripped) ==
		    X1E_PSCI_RES_OSI_DENIED);
	}
	assert(errs == 0U && !tripped);

	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_INVALID_PARAMS, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(errs == 1U && !tripped);
	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_DENIED, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(errs == 2U && !tripped);
	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_SUCCESS, &errs, &tripped) ==
	    X1E_PSCI_RES_OK);
	assert(errs == 0U && !tripped);

	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_NOT_SUPPORTED, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(!tripped);
	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_NOT_SUPPORTED, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(!tripped);
	assert(x1e_psci_classify_result(false, X1E_PSCI_RET_NOT_SUPPORTED, &errs, &tripped) ==
	    X1E_PSCI_RES_ERROR);
	assert(errs == 3U && tripped);
}

static void
test_version_validation(void)
{
	assert(x1e_psci_version_supports_idle(0x00010001, 0x3));
	assert(x1e_psci_version_supports_idle(0x00010000, 0x0));
	assert(!x1e_psci_version_supports_idle(0x00000002, 0x0));
	assert(!x1e_psci_version_supports_idle(-1, 0x3));
	assert(!x1e_psci_version_supports_idle(0x00010001, -1));
}

static void
test_launchd_boot_gate(void)
{
	/* Before bsdinit_task() opens launchd gate, every boot-arg mode holds WFI. */
	assert(x1e_psci_boot_mode_for_stage(X1E_IDLE_MODE_WFI, false) == X1E_IDLE_MODE_WFI);
	assert(x1e_psci_boot_mode_for_stage(X1E_IDLE_MODE_CORE, false) == X1E_IDLE_MODE_WFI);
	assert(x1e_psci_boot_mode_for_stage(X1E_IDLE_MODE_OSI_CLUSTER, false) == X1E_IDLE_MODE_WFI);
	assert(x1e_psci_boot_mode_for_stage(X1E_IDLE_MODE_OSI_DOMAIN, false) == X1E_IDLE_MODE_WFI);

	/* Once launchd gate opens, valid modes activate and out-of-range values stay WFI. */
	assert(x1e_psci_boot_mode_for_stage(X1E_IDLE_MODE_WFI, true) == X1E_IDLE_MODE_WFI);
	assert(x1e_psci_boot_mode_for_stage(X1E_IDLE_MODE_CORE, true) == X1E_IDLE_MODE_CORE);
	assert(x1e_psci_boot_mode_for_stage(X1E_IDLE_MODE_OSI_CLUSTER, true) == X1E_IDLE_MODE_OSI_CLUSTER);
	assert(x1e_psci_boot_mode_for_stage(X1E_IDLE_MODE_OSI_DOMAIN, true) == X1E_IDLE_MODE_OSI_DOMAIN);
	assert(x1e_psci_boot_mode_for_stage(-1, true) == X1E_IDLE_MODE_WFI);
	assert(x1e_psci_boot_mode_for_stage(99, true) == X1E_IDLE_MODE_WFI);
}

static void
test_quick_return_and_residency_gate(void)
{
	/* 19.2 MHz and 0-Hz fallback tick conversion */
	assert(x1e_psci_us_to_cnt_ticks(10U, 19200000ULL) == 192ULL);
	assert(x1e_psci_us_to_cnt_ticks(10U, 0ULL) == 192ULL);
	assert(x1e_psci_us_to_cnt_ticks(600U, 19200000ULL) == 11520ULL);
	assert(x1e_psci_us_to_cnt_ticks(2500U, 19200000ULL) == 48000ULL);
	assert(x1e_psci_us_to_cnt_ticks(9000U, 19200000ULL) == 172800ULL);

	const uint64_t quick_cnt = x1e_psci_us_to_cnt_ticks(X1E_PSCI_QUICK_RETURN_US, 19200000ULL);
	const uint64_t res_cnt = x1e_psci_us_to_cnt_ticks(X1E_PSCI_DEFAULT_CLUSTER_US, 19200000ULL);
	uint32_t streak = 0U;
	uint8_t dis_mask = 0U;
	bool should_wfi = false;
	bool newly_dis = false;

	/* Pending IRQ exempts quick return from incrementing streak or triggering WFI */
	assert(!x1e_psci_eval_quick_return(10ULL, quick_cnt, res_cnt, true, true,
	    &streak, &dis_mask, X1E_PSCI_TIER_CLUSTER, &should_wfi, &newly_dis));
	assert(streak == 0U && dis_mask == 0U && !should_wfi && !newly_dis);

	/* 63 quick returns with ISR==0 trigger immediate WFI fallback but do not disable tier yet */
	for (uint32_t i = 0; i < 63U; i++) {
		assert(x1e_psci_eval_quick_return(quick_cnt - 1ULL, quick_cnt, res_cnt, false, true,
		    &streak, &dis_mask, X1E_PSCI_TIER_CLUSTER, &should_wfi, &newly_dis));
		assert(should_wfi && !newly_dis && dis_mask == 0U);
	}
	assert(streak == 63U);

	/* quick_cnt <= slept < res_cnt MUST NOT reset streak (anti-jitter residency gate) */
	assert(!x1e_psci_eval_quick_return(res_cnt - 1ULL, quick_cnt, res_cnt, false, true,
	    &streak, &dis_mask, X1E_PSCI_TIER_CLUSTER, &should_wfi, &newly_dis));
	assert(streak == 63U && !should_wfi && dis_mask == 0U);

	/* 64th quick return disables cluster tier on this CPU */
	assert(x1e_psci_eval_quick_return(0ULL, quick_cnt, res_cnt, false, true,
	    &streak, &dis_mask, X1E_PSCI_TIER_CLUSTER, &should_wfi, &newly_dis));
	assert(streak == 64U && should_wfi && newly_dis);
	assert(dis_mask == X1E_PSCI_TIER_MASK(X1E_PSCI_TIER_CLUSTER));

	/* quick_wfi_en == false suppresses WFI request while still tracking streak */
	uint32_t s2 = 0U;
	uint8_t d2 = 0U;
	assert(x1e_psci_eval_quick_return(5ULL, quick_cnt, res_cnt, false, false,
	    &s2, &d2, X1E_PSCI_TIER_CORE, &should_wfi, &newly_dis));
	assert(s2 == 1U && !should_wfi);

	/* slept >= res_cnt resets streak */
	assert(!x1e_psci_eval_quick_return(res_cnt, quick_cnt, res_cnt, false, true,
	    &s2, &d2, X1E_PSCI_TIER_CORE, &should_wfi, &newly_dis));
	assert(s2 == 0U && !should_wfi);

	/* Verify progressive tier demotion in x1e_psci_decide: domain -> cluster -> core -> WFI */
	auto in = make_base_in();
	in.mode = X1E_IDLE_MODE_OSI_DOMAIN;
	in.osi_active = true;
	in.cluster_all_idle = true;
	in.domain_all_idle = true;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_DOMAIN);

	in.tier_disabled_mask = X1E_PSCI_TIER_MASK(X1E_PSCI_TIER_DOMAIN);
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_CLUSTER);

	in.tier_disabled_mask |= X1E_PSCI_TIER_MASK(X1E_PSCI_TIER_CLUSTER);
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_CORE);

	in.tier_disabled_mask |= X1E_PSCI_TIER_MASK(X1E_PSCI_TIER_CORE);
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);
}

static void
test_scm_exit_latency_hold(void)
{
	/* Unconstrained values (0 for zero-init backward compat, UINT32_MAX when no holds active). */
	assert(x1e_psci_latency_allows(0U, X1E_PSCI_CORE_EXIT_US));
	assert(x1e_psci_latency_allows(UINT32_MAX, X1E_PSCI_DOMAIN_EXIT_US));

	/* SCM/PAS secure-call hold passes 1 us: blocks every PSCI retention tier and forces WFI. */
	assert(!x1e_psci_latency_allows(1U, X1E_PSCI_CORE_EXIT_US));
	assert(!x1e_psci_latency_allows(1U, X1E_PSCI_CLUSTER_EXIT_US));
	assert(!x1e_psci_latency_allows(1U, X1E_PSCI_DOMAIN_EXIT_US));
	assert(!x1e_psci_latency_allows(499U, X1E_PSCI_CORE_EXIT_US));
	assert(x1e_psci_latency_allows(500U, X1E_PSCI_CORE_EXIT_US));
	assert(x1e_psci_latency_allows(500U, X1E_PSCI_CLUSTER_EXIT_US));
	assert(!x1e_psci_latency_allows(3999U, X1E_PSCI_DOMAIN_EXIT_US));
	assert(x1e_psci_latency_allows(4000U, X1E_PSCI_DOMAIN_EXIT_US));

	auto in = make_base_in();
	in.mode = X1E_IDLE_MODE_OSI_DOMAIN;
	in.osi_active = true;
	in.cluster_all_idle = true;
	in.domain_all_idle = true;

	/* Unconstrained -> domain */
	in.max_exit_us = UINT32_MAX;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_DOMAIN);

	/* DMA-style 2000 us hold -> demotes domain (4000 us) to cluster (500 us) */
	in.max_exit_us = 2000U;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_CLUSTER);

	/* 2000 us hold with cluster not all idle -> core (500 us) */
	in.cluster_all_idle = false;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_CORE);

	/* SCM 1 us hold -> forces WFI across domain/cluster/core/probe modes */
	in.cluster_all_idle = true;
	in.max_exit_us = 1U;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in.mode = X1E_IDLE_MODE_OSI_CLUSTER;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in.mode = X1E_IDLE_MODE_CORE;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);

	in.mode = X1E_IDLE_MODE_PROBE_ONCE;
	assert(x1e_psci_decide(&in).action == X1E_IDLE_ACT_WFI);
}

int
main(void)
{
	test_safe_retention_guard();
	test_remaining_and_min_horizons();
	test_modes_and_guards();
	test_osi_cluster_and_domain_modes();
	test_circuit_breaker_and_osi_denied();
	test_version_validation();
	test_launchd_boot_gate();
	test_quick_return_and_residency_gate();
	test_scm_exit_latency_hold();
	printf("test_psci_idle_policy: all assertions passed\n");
	return 0;
}
