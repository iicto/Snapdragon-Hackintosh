/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * Clean-room ARM PSCI v1.1 runtime CPU_SUSPEND idle policy for X1E80100.
 *
 * Pure policy logic shared between XNU osfmk/arm64/cpu.c and host ASan/UBSan
 * unit tests. References ARM DEN0022D (PSCI 1.1) and ARM DEN0028C (SMCCC 1.3)
 * specifications only.
 */

#ifndef X1E_PSCI_IDLE_POLICY_H
#define X1E_PSCI_IDLE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ARM PSCI v0.2 / v1.0+ standard SMC function IDs (DEN0022D). */
#define X1E_PSCI_FN_VERSION            0x84000000U
#define X1E_PSCI_FN_FEATURES           0x8400000AU
#define X1E_PSCI_FN_SET_SUSPEND_MODE   0x8400000FU
#define X1E_PSCI_FN_CPU_SUSPEND_64     0xC4000001U

/* ARM PSCI standard 32-bit signed return codes. */
#define X1E_PSCI_RET_SUCCESS           ((int32_t)0)
#define X1E_PSCI_RET_NOT_SUPPORTED     ((int32_t)-1)
#define X1E_PSCI_RET_INVALID_PARAMS    ((int32_t)-2)
#define X1E_PSCI_RET_DENIED            ((int32_t)-3)
#define X1E_PSCI_RET_INVALID_ADDR      ((int32_t)-8)

/* PSCI_SET_SUSPEND_MODE arguments. */
#define X1E_PSCI_SUSPEND_MODE_PC       0U
#define X1E_PSCI_SUSPEND_MODE_OSI      1U

/* PSCI_FEATURES(CPU_SUSPEND) feature flag bits. */
#define X1E_PSCI_FEAT_OSI_BIT          (1U << 0)
#define X1E_PSCI_FEAT_EXT_STATEID_BIT  (1U << 1)

/*
 * StateType powerdown bits across both PSCI 0.2 Original StateID (bit 16)
 * and PSCI 1.0+ Extended StateID (bit 30). Runtime cpu_idle() operates strictly
 * in Standby/Retention mode (both bits MUST be 0) so EL1 state is preserved
 * without requiring a cold-resume trampoline.
 */
#define X1E_PSCI_STATE_TYPE_ORIG_PD    (1U << 16)
#define X1E_PSCI_STATE_TYPE_EXT_PD     (1U << 30)

/* X1E80100 DT retention parameters (measured on Lenovo Yoga Slim 7x). */
#define X1E_PSCI_DEFAULT_CORE_PARAM    0x00000004U /* cpu-sleep-0 (ret) */
#define X1E_PSCI_DEFAULT_CLUSTER_PARAM 0x01000044U /* cluster-sleep-0 (ret) */
#define X1E_PSCI_DEFAULT_DOMAIN_PARAM  0x0200C354U /* domain-sleep-0 (ret) */
#define X1E_PSCI_DEFAULT_MIN_US        600U        /* DT cpu-sleep-0 min-residency-us */
#define X1E_PSCI_DEFAULT_CLUSTER_US    2500U       /* DT cluster-sleep-0 min-residency-us */
#define X1E_PSCI_DEFAULT_DOMAIN_US     9000U       /* DT domain-sleep-0 min-residency-us */
#define X1E_PSCI_CORE_EXIT_US          500U        /* DT cpu-sleep-0 exit-latency-us */
#define X1E_PSCI_CLUSTER_EXIT_US       500U        /* DT cluster-sleep-0 exit-latency-us */
#define X1E_PSCI_DOMAIN_EXIT_US        4000U       /* DT domain-sleep-0 exit-latency-us */
#define X1E_PSCI_MAX_MIN_US            100000U
#define X1E_PSCI_MAX_CONSEC_ERRS       3U
#define X1E_PSCI_DEFAULT_CNTFRQ_HZ     19200000ULL /* X1E80100 architected timer frequency */
#define X1E_PSCI_QUICK_RETURN_US       10U         /* <10 us SMC return with ISR==0 triggers quick-return guard */
#define X1E_PSCI_MAX_QUICK_STREAK      64U         /* Disable tier for this CPU after 64 quick returns */

#define X1E_PSCI_TIER_CORE             0U
#define X1E_PSCI_TIER_CLUSTER          1U
#define X1E_PSCI_TIER_DOMAIN           2U
#define X1E_PSCI_TIER_COUNT            3U
#define X1E_PSCI_TIER_MASK(t)          ((uint8_t)(1U << (t)))

/* debug.x1e_cpu_idle_psci operating modes. */
typedef enum {
	X1E_IDLE_MODE_WFI         = 0, /* Pure WFI (safe boot default) */
	X1E_IDLE_MODE_CORE        = 1, /* Per-core retention (cpu-sleep-0) */
	X1E_IDLE_MODE_PROBE_ONCE  = 2, /* Single-shot 1-core probe, auto-clears to 0 */
	X1E_IDLE_MODE_OSI_CLUSTER = 3, /* OSI: cluster-sleep-0 when cluster idle, else core */
	X1E_IDLE_MODE_OSI_DOMAIN  = 4, /* OSI: domain-sleep-0 when all cores idle, else cluster, else core */
} x1e_psci_idle_mode_t;

typedef enum {
	X1E_IDLE_ACT_WFI        = 0,
	X1E_IDLE_ACT_CORE       = 1,
	X1E_IDLE_ACT_PROBE_ONCE = 2,
	X1E_IDLE_ACT_CLUSTER    = 3,
	X1E_IDLE_ACT_DOMAIN     = 4,
} x1e_psci_idle_action_t;

typedef enum {
	X1E_PSCI_RES_OK             = 0,
	X1E_PSCI_RES_OSI_DENIED     = 1, /* Normal OSI race when sibling core woke */
	X1E_PSCI_RES_ERROR          = 2,
} x1e_psci_result_class_t;

typedef struct {
	int      mode;
	bool     psci_ready;
	bool     osi_active;
	bool     circuit_tripped;
	bool     irq_pending;
	bool     cluster_all_idle;
	bool     domain_all_idle;
	uint64_t rem_ticks;
	uint64_t min_core_ticks;
	uint64_t cluster_rem_ticks;
	uint64_t min_cluster_ticks;
	uint64_t domain_rem_ticks;
	uint64_t min_domain_ticks;
	uint32_t core_param;
	uint32_t cluster_param;
	uint32_t domain_param;
	uint8_t  tier_disabled_mask; /* Per-CPU bitmask of X1E_PSCI_TIER_MASK(tier) disabled by quick-return guard */
	uint32_t max_exit_us;        /* Tightest active latency hold (0 or UINT32_MAX = unconstrained) */
} x1e_psci_decision_in_t;

typedef struct {
	x1e_psci_idle_action_t action;
	uint32_t               power_state;
} x1e_psci_decision_t;

/*
 * Check whether an exit-latency hold allows entering a PSCI tier with exit latency `tier_exit_us`.
 * 0 and UINT32_MAX both mean unconstrained so zero-initialized structs remain backward-compatible.
 */
static inline bool
x1e_psci_latency_allows(uint32_t max_exit_us, uint32_t tier_exit_us)
{
	return (max_exit_us == 0U || max_exit_us == UINT32_MAX || max_exit_us >= tier_exit_us);
}

/*
 * Reject zero and reject both Original (bit 16) and Extended (bit 30)
 * Powerdown StateType bits so a power-down state can never be invoked
 * without a cold-resume trampoline.
 */
static inline bool
x1e_psci_param_is_safe_retention(uint32_t param)
{
	if (param == 0U) {
		return false;
	}
	if ((param & (X1E_PSCI_STATE_TYPE_ORIG_PD | X1E_PSCI_STATE_TYPE_EXT_PD)) != 0U) {
		return false;
	}
	return true;
}

static inline uint64_t
x1e_psci_remaining_ticks(uint64_t rtc_pop, uint64_t now)
{
	if (rtc_pop == UINT64_MAX) {
		return UINT64_MAX;
	}
	if (rtc_pop <= now) {
		return 0ULL;
	}
	return rtc_pop - now;
}

static inline uint64_t
x1e_psci_cluster_min_remaining(const uint64_t deadlines[4], uint64_t now)
{
	uint64_t min_rem = UINT64_MAX;
	for (unsigned int i = 0; i < 4U; i++) {
		uint64_t r = x1e_psci_remaining_ticks(deadlines[i], now);
		if (r < min_rem) {
			min_rem = r;
		}
	}
	return min_rem;
}

static inline uint64_t
x1e_psci_domain_min_remaining(const uint64_t deadlines[12], uint32_t active_mask, uint64_t now)
{
	if (active_mask == 0U) {
		return 0ULL;
	}
	uint64_t min_rem = UINT64_MAX;
	for (unsigned int i = 0; i < 12U; i++) {
		if ((active_mask & (1U << i)) == 0U) {
			continue;
		}
		uint64_t r = x1e_psci_remaining_ticks(deadlines[i], now);
		if (r < min_rem) {
			min_rem = r;
		}
	}
	return min_rem;
}

static inline x1e_psci_decision_t
x1e_psci_decide(const x1e_psci_decision_in_t *in)
{
	x1e_psci_decision_t out = { X1E_IDLE_ACT_WFI, 0U };

	if (!in || in->irq_pending || !in->psci_ready || in->circuit_tripped) {
		return out;
	}
	if (in->mode == X1E_IDLE_MODE_WFI) {
		return out;
	}
	if (!x1e_psci_param_is_safe_retention(in->core_param)) {
		return out;
	}

	if (in->mode == X1E_IDLE_MODE_PROBE_ONCE) {
		if (x1e_psci_latency_allows(in->max_exit_us, X1E_PSCI_CORE_EXIT_US) &&
		    in->rem_ticks >= in->min_core_ticks) {
			out.action = X1E_IDLE_ACT_PROBE_ONCE;
			out.power_state = in->core_param;
		}
		return out;
	}

	if (in->mode == X1E_IDLE_MODE_OSI_DOMAIN) {
		if (in->osi_active &&
		    (in->tier_disabled_mask & X1E_PSCI_TIER_MASK(X1E_PSCI_TIER_DOMAIN)) == 0U &&
		    x1e_psci_latency_allows(in->max_exit_us, X1E_PSCI_DOMAIN_EXIT_US) &&
		    in->domain_all_idle &&
		    in->domain_rem_ticks >= in->min_domain_ticks &&
		    x1e_psci_param_is_safe_retention(in->domain_param)) {
			out.action = X1E_IDLE_ACT_DOMAIN;
			out.power_state = in->domain_param;
			return out;
		}
		/* Fall through to OSI cluster/core selection. */
	}

	if (in->mode == X1E_IDLE_MODE_OSI_CLUSTER || in->mode == X1E_IDLE_MODE_OSI_DOMAIN) {
		if (in->osi_active &&
		    (in->tier_disabled_mask & X1E_PSCI_TIER_MASK(X1E_PSCI_TIER_CLUSTER)) == 0U &&
		    x1e_psci_latency_allows(in->max_exit_us, X1E_PSCI_CLUSTER_EXIT_US) &&
		    in->cluster_all_idle &&
		    in->cluster_rem_ticks >= in->min_cluster_ticks &&
		    x1e_psci_param_is_safe_retention(in->cluster_param)) {
			out.action = X1E_IDLE_ACT_CLUSTER;
			out.power_state = in->cluster_param;
			return out;
		}
		if ((in->tier_disabled_mask & X1E_PSCI_TIER_MASK(X1E_PSCI_TIER_CORE)) == 0U &&
		    x1e_psci_latency_allows(in->max_exit_us, X1E_PSCI_CORE_EXIT_US) &&
		    in->rem_ticks >= in->min_core_ticks) {
			out.action = X1E_IDLE_ACT_CORE;
			out.power_state = in->core_param;
		}
		return out;
	}

	if (in->mode == X1E_IDLE_MODE_CORE) {
		if ((in->tier_disabled_mask & X1E_PSCI_TIER_MASK(X1E_PSCI_TIER_CORE)) == 0U &&
		    x1e_psci_latency_allows(in->max_exit_us, X1E_PSCI_CORE_EXIT_US) &&
		    in->rem_ticks >= in->min_core_ticks) {
			out.action = X1E_IDLE_ACT_CORE;
			out.power_state = in->core_param;
		}
		return out;
	}

	return out;
}

/*
 * Defer boot-arg runtime PSCI CPU_SUSPEND activation until bsdinit_task()
 * right before launchd starts so secondary cores never enter PSCI idle
 * within milliseconds of SMP bring-up (matching SM8750 / Linux 30 ms+ guard).
 * Note: X1E80100 PSCI_SET_SUSPEND_MODE(OSI) stays in EARLY_BOOT single-core
 * setup (0045) because X1E firmware returns DENIED once secondaries are up.
 */
static inline int
x1e_psci_boot_mode_for_stage(int requested_mode, bool launchd_ready)
{
	if (!launchd_ready) {
		return X1E_IDLE_MODE_WFI;
	}
	if (requested_mode < X1E_IDLE_MODE_WFI || requested_mode > X1E_IDLE_MODE_OSI_DOMAIN) {
		return X1E_IDLE_MODE_WFI;
	}
	return requested_mode;
}

static inline x1e_psci_result_class_t
x1e_psci_classify_result(bool is_coordinated, int32_t rc,
    uint32_t *consec_errs, bool *circuit_tripped)
{
	if (rc == X1E_PSCI_RET_SUCCESS) {
		if (consec_errs) {
			*consec_errs = 0U;
		}
		return X1E_PSCI_RES_OK;
	}

	if (is_coordinated && rc == X1E_PSCI_RET_DENIED) {
		/* Normal OSI wake-up race: sibling exited before cluster/domain committed. */
		return X1E_PSCI_RES_OSI_DENIED;
	}

	if (consec_errs) {
		(*consec_errs)++;
		if (*consec_errs >= X1E_PSCI_MAX_CONSEC_ERRS && circuit_tripped) {
			*circuit_tripped = true;
		}
	}
	return X1E_PSCI_RES_ERROR;
}

static inline bool
x1e_psci_version_supports_idle(int32_t psci_ver_raw, int32_t cpu_suspend_feat)
{
	if (psci_ver_raw < 0) {
		return false;
	}
	uint32_t ver = (uint32_t)psci_ver_raw;
	uint32_t major = (ver >> 16) & 0xFFFFU;
	if (major < 1U) {
		return false;
	}
	return cpu_suspend_feat >= 0;
}

static inline uint64_t
x1e_psci_us_to_cnt_ticks(uint32_t us, uint64_t cntfrq_hz)
{
	uint64_t freq = (cntfrq_hz != 0ULL) ? cntfrq_hz : X1E_PSCI_DEFAULT_CNTFRQ_HZ;
	return ((uint64_t)us * freq) / 1000000ULL;
}

/*
 * Evaluate a successful PSCI CPU_SUSPEND return against the quick-return and
 * target-residency gate (ported from k273/0015):
 * - If slept_cnt < quick_cnt with no pending IRQ/FIQ/SError, increment *streak,
 *   disable this tier on the current CPU once streak reaches 64, and request an
 *   immediate WFI fallback when quick_wfi_en is set so the core does not spin.
 * - Otherwise, reset *streak ONLY when slept_cnt >= target_residency_cnt so
 *   intermittent short sleeps cannot continually reset a broken tier's counter.
 * Returns true iff this return was classified as a quick return.
 */
static inline bool
x1e_psci_eval_quick_return(uint64_t slept_cnt, uint64_t quick_cnt,
    uint64_t target_residency_cnt, bool irq_pending, bool quick_wfi_en,
    uint32_t *streak, uint8_t *disabled_mask, uint8_t tier,
    bool *should_wfi, bool *newly_disabled)
{
	if (should_wfi) {
		*should_wfi = false;
	}
	if (newly_disabled) {
		*newly_disabled = false;
	}
	if (slept_cnt < quick_cnt && !irq_pending) {
		if (streak) {
			uint32_t s = ++(*streak);
			if (s >= X1E_PSCI_MAX_QUICK_STREAK && disabled_mask && tier < X1E_PSCI_TIER_COUNT) {
				uint8_t bit = X1E_PSCI_TIER_MASK(tier);
				if ((*disabled_mask & bit) == 0U) {
					*disabled_mask |= bit;
					if (newly_disabled) {
						*newly_disabled = true;
					}
				}
			}
		}
		if (should_wfi) {
			*should_wfi = quick_wfi_en;
		}
		return true;
	}
	if (streak && slept_cnt >= target_residency_cnt) {
		*streak = 0U;
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_PSCI_IDLE_POLICY_H */
