/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EStaPsPolicy.h — 主 STA 接口动态 Power Save (PS) 决策策略（opt-in，默认关闭）。
 *
 * 硬红线：
 *   1. boot-arg `x1e-wifi-sta-ps=0` 默认关闭；
 *   2. 严禁触碰 AWDL 虚拟接口 (vdev_type != STATION)；
 *   3. AWDL 活跃、系统睡眠 M3 切换、RDDM 恢复、或高吞吐/关联瞬态期自动抑制 PS；
 *   4. 仅在空闲时长 >= holdoff_ms 后才允许进入 PS，流量突增立即退出。
 */
#ifndef X1E_STA_PS_POLICY_H
#define X1E_STA_PS_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_STA_PS_DEFAULT_HOLDOFF_MS 3000u

typedef struct X1EStaPsInputs {
    bool     enabled;          /* x1e-wifi-sta-ps != 0 */
    bool     is_sta_vdev;      /* 必须为主 STA vdev，严禁为 AWDL */
    bool     sta_associated;   /* 已关联 AP */
    bool     awdl_active;      /* AWDL 在线时抑制 PS */
    bool     m3_or_sleeping;   /* M3 / 深睡流程中抑制 */
    bool     rddm_recovering;  /* RDDM 恢复中抑制 */
    bool     scan_active;      /* 主动扫描中抑制 */
    uint64_t idle_ms;          /* 距离最近一次收发帧的空闲时长 */
    uint32_t holdoff_ms;       /* 允许进入 PS 的最短空闲时长 */
} X1EStaPsInputs;

typedef struct X1EStaPsState {
    bool     in_ps;
    uint64_t enter_count;
    uint64_t exit_count;
    uint64_t suppress_awdl;
    uint64_t suppress_other;
} X1EStaPsState;

static inline bool x1e_sta_ps_should_enable(const X1EStaPsInputs *in, X1EStaPsState *st)
{
    if (!in) return false;
    if (!in->enabled || !in->is_sta_vdev || !in->sta_associated) {
        if (st && st->in_ps) {
            st->in_ps = false;
            st->exit_count++;
        }
        return false;
    }
    if (in->awdl_active) {
        if (st) {
            st->suppress_awdl++;
            if (st->in_ps) { st->in_ps = false; st->exit_count++; }
        }
        return false;
    }
    if (in->m3_or_sleeping || in->rddm_recovering || in->scan_active) {
        if (st) {
            st->suppress_other++;
            if (st->in_ps) { st->in_ps = false; st->exit_count++; }
        }
        return false;
    }
    const uint32_t holdoff = in->holdoff_ms ? in->holdoff_ms : X1E_STA_PS_DEFAULT_HOLDOFF_MS;
    const bool want = (in->idle_ms >= holdoff);
    if (st) {
        if (want && !st->in_ps) {
            st->in_ps = true;
            st->enter_count++;
        } else if (!want && st->in_ps) {
            st->in_ps = false;
            st->exit_count++;
        }
    }
    return want;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_STA_PS_POLICY_H */
