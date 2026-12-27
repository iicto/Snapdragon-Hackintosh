/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EVpuOppPolicy.h — Qualcomm VPU33 (Iris) 三档动态 OPP 决策策略（192 / 366 / 481 MHz）。
 *
 * 与 x1e80100.dtsi 和 X1EVpu33Engine.h Lucid OLE PLL0 表严格对齐：
 *   OPP 0 (LOW)  : PLL0 =  576 MHz (L=30, alpha=0x0000) -> MVS0 = 192 MHz, MMCX=0x140*, MXC=0x100
 *   OPP 1 (MID)  : PLL0 = 1098 MHz (L=57, alpha=0x3000) -> MVS0 = 366 MHz, MMCX=0x140,  MXC=0x140
 *   OPP 2 (HIGH) : PLL0 = 1443 MHz (L=75, alpha=0x2800) -> MVS0 = 481 MHz, MMCX=0x180,  MXC=0x180
 *   (* 注：Display 2944x1840@90Hz eDP 由 X1EMmVotes MMCX floor=0x140 兜底保护)
 *
 * 默认 opt-in 关闭（x1e-vpu-opp=0 -> 恒定 OPP 2 = 481 MHz）；开启后升档立即生效、降档带迟滞。
 */
#ifndef X1E_VPU_OPP_POLICY_H
#define X1E_VPU_OPP_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    X1E_VPU_OPP_LOW   = 0u, /* 192 MHz */
    X1E_VPU_OPP_MID   = 1u, /* 366 MHz */
    X1E_VPU_OPP_HIGH  = 2u, /* 481 MHz */
    X1E_VPU_OPP_COUNT = 3u,
};

typedef struct X1EVpuOppLevel {
    uint32_t pll_hz;
    uint32_t core_mhz;
    uint32_t l_val;
    uint32_t alpha;
    uint32_t mxc_vlvl;
    uint32_t mmcx_vlvl;
} X1EVpuOppLevel;

static const X1EVpuOppLevel kX1EVpuOppTable[X1E_VPU_OPP_COUNT] = {
    /* LOW  192 MHz */ {  576000000u, 192u, 30u, 0x0000u, 0x100u, 0x100u },
    /* MID  366 MHz */ { 1098000000u, 366u, 57u, 0x3000u, 0x140u, 0x140u },
    /* HIGH 481 MHz */ { 1443000000u, 481u, 75u, 0x2800u, 0x180u, 0x180u },
};

/* 阈值（按加权宏块吞吐量 MB/s）：
 *   1080p30 8-bit dec = 120*68*30 = 244,800 -> LOW (192 MHz)
 *   1080p60 8-bit dec = 489,600 / 4K30 8-bit dec = 240*135*30 = 972,000 -> MID (366 MHz)
 *   4K60 / 4K 10-bit (1.25x) / 多路 / 4K 编码 -> HIGH (481 MHz)
 */
#define X1E_VPU_OPP_LOW_MAX_MBPS  260000u
#define X1E_VPU_OPP_MID_MAX_MBPS 1100000u
#define X1E_VPU_OPP_DOWN_HYST    2u

static inline uint32_t x1e_vpu_session_mbps(uint32_t width,
                                            uint32_t height,
                                            uint32_t fps,
                                            uint32_t bit_depth,
                                            bool is_encode)
{
    if (width == 0u || height == 0u)
        return 0u;
    const uint32_t eff_fps = (fps == 0u) ? 30u : ((fps > 240u) ? 240u : fps);
    const uint64_t mb_w = (uint64_t)(width + 15u) / 16u;
    const uint64_t mb_h = (uint64_t)(height + 15u) / 16u;
    uint64_t mbps = mb_w * mb_h * eff_fps;
    if (bit_depth >= 10u)
        mbps = (mbps * 5u) / 4u; /* 10-bit 1.25x */
    if (is_encode)
        mbps = (mbps * 13u) / 10u; /* 编码 1.30x */
    return (mbps > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)mbps;
}

static inline uint32_t x1e_vpu_select_target_opp(bool dynamic_enabled,
                                                 uint32_t total_mbps,
                                                 uint32_t active_sessions)
{
    if (!dynamic_enabled)
        return X1E_VPU_OPP_HIGH;
    if (active_sessions == 0u || total_mbps <= X1E_VPU_OPP_LOW_MAX_MBPS)
        return X1E_VPU_OPP_LOW;
    if (total_mbps <= X1E_VPU_OPP_MID_MAX_MBPS)
        return X1E_VPU_OPP_MID;
    return X1E_VPU_OPP_HIGH;
}

typedef struct X1EVpuOppGovernor {
    uint32_t current_opp;
    uint32_t down_streak;
} X1EVpuOppGovernor;

static inline void x1e_vpu_opp_gov_init(X1EVpuOppGovernor *gov, uint32_t initial_opp)
{
    if (!gov) return;
    gov->current_opp = (initial_opp < X1E_VPU_OPP_COUNT) ? initial_opp : X1E_VPU_OPP_HIGH;
    gov->down_streak = 0u;
}

/*
 * 评估下一目标 OPP：
 *   - 升档立即生效并清零 down_streak；
 *   - 降档在 force_immediate=true（如会话关闭）时立即生效，否则需连续 X1E_VPU_OPP_DOWN_HYST 次低于阈值。
 */
static inline uint32_t x1e_vpu_opp_gov_step(X1EVpuOppGovernor *gov,
                                            bool dynamic_enabled,
                                            uint32_t total_mbps,
                                            uint32_t active_sessions,
                                            bool force_immediate)
{
    const uint32_t raw = x1e_vpu_select_target_opp(dynamic_enabled, total_mbps, active_sessions);
    if (!gov)
        return raw;
    if (raw >= gov->current_opp) {
        gov->down_streak = 0u;
        return raw;
    }
    if (force_immediate) {
        gov->down_streak = 0u;
        return raw;
    }
    gov->down_streak++;
    if (gov->down_streak >= X1E_VPU_OPP_DOWN_HYST) {
        gov->down_streak = 0u;
        return raw;
    }
    return gov->current_opp;
}

/* 保留 Lucid OLE PLL0 L_VAL 高 16 位校准域，仅更新低 16 位倍频 L 值 */
static inline uint32_t x1e_vpu_pll_merge_lval(uint32_t existing_l_reg, uint32_t new_l)
{
    const uint32_t cal = existing_l_reg & 0xFFFF0000u;
    const uint32_t eff_cal = (cal != 0u) ? cal : ((0x44u << 16) | (0x44u << 24));
    return eff_cal | (new_l & 0xFFFFu);
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_VPU_OPP_POLICY_H */
