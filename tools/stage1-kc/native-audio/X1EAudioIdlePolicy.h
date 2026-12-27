/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioIdlePolicy.h: Clean-room idle wait-step policy for X1EAudioEngine
 * (eliminates ~290/s 3 ms idle poll wakeups when speaker & mic are stopped).
 */

#ifndef X1E_AUDIO_IDLE_POLICY_H
#define X1E_AUDIO_IDLE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_AUDIO_ACTIVE_POLL_STEP_MS 3U
#define X1E_AUDIO_IDLE_POLL_STEP_MS   100U

/*
 * Compute the sleep slice (ms) for popAnswer().
 *   - While audio output/input is streaming or during synchronous GPR command
 *     waits (is_sync_cmd), keep the 3 ms cap for low-latency PCM periods and
 *     bring-up replies.
 *   - While completely idle (!active_stream && !is_sync_cmd), allow sleeping
 *     up to 100 ms per slice (woken immediately via IOLockWakeup on CoreAudio
 *     StartOutput/StartInput or incoming GLINK packets), eliminating the ~290/s
 *     2-5 ms timer deadlines that fragment PSCI cluster/domain idle horizons.
 */
static inline uint32_t
x1e_audio_pop_sleep_step_ms(uint64_t remaining_ms, bool active_stream, bool is_sync_cmd)
{
	if (remaining_ms == 0ULL) {
		return 0U;
	}
	uint32_t cap = (active_stream || is_sync_cmd)
	    ? X1E_AUDIO_ACTIVE_POLL_STEP_MS
	    : X1E_AUDIO_IDLE_POLL_STEP_MS;
	return (remaining_ms > (uint64_t)cap) ? cap : (uint32_t)remaining_ms;
}

/*
 * Wave 3B-2: opt-in 运行期空闲自动断电策略（boot-arg: x1e-audio-idle-pd-ms）。
 * 默认 0 = 关闭；有效范围 [5000, 60000] ms。熔断阈值：连续失败 3 次后禁用自动断电。
 * 锁序红线：外部调用 setWsaRailsPower / releasePrm / bringUpPrm 时严禁持有 X1ERpmhLockGuard 或 gEng.lock。
 */
#define X1E_AUDIO_IDLE_PD_MIN_MS     5000U
#define X1E_AUDIO_IDLE_PD_MAX_MS     60000U
#define X1E_AUDIO_IDLE_PD_MAX_FAILS  3U

static inline uint32_t
x1e_audio_idle_pd_clamp_ms(uint32_t raw_ms)
{
	if (raw_ms == 0U) {
		return 0U;
	}
	if (raw_ms < X1E_AUDIO_IDLE_PD_MIN_MS) {
		return X1E_AUDIO_IDLE_PD_MIN_MS;
	}
	if (raw_ms > X1E_AUDIO_IDLE_PD_MAX_MS) {
		return X1E_AUDIO_IDLE_PD_MAX_MS;
	}
	return raw_ms;
}

static inline bool
x1e_audio_idle_pd_should_power_down(uint32_t cfg_timeout_ms,
                                    uint64_t idle_elapsed_ms,
                                    bool active_stream,
                                    bool system_sleeping,
                                    bool already_powered_down,
                                    uint32_t consecutive_fails)
{
	if (cfg_timeout_ms == 0U || already_powered_down || active_stream || system_sleeping) {
		return false;
	}
	if (consecutive_fails >= X1E_AUDIO_IDLE_PD_MAX_FAILS) {
		return false;
	}
	return idle_elapsed_ms >= (uint64_t)x1e_audio_idle_pd_clamp_ms(cfg_timeout_ms);
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_AUDIO_IDLE_POLICY_H */
