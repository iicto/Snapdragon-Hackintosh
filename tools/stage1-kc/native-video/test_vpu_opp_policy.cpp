/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 宿主机单测：验证 VPU33 动态 OPP 档位映射、迟滞防抖与 PLL0 校准位保留 */
#include "X1EVpuOppPolicy.h"
#include <cassert>
#include <cstdio>

int main() {
    /* 1. 关闭动态 OPP 时始终返回 HIGH (481 MHz) */
    assert(x1e_vpu_select_target_opp(false, 0u, 0u) == X1E_VPU_OPP_HIGH);
    assert(x1e_vpu_select_target_opp(false, 100000u, 1u) == X1E_VPU_OPP_HIGH);

    /* 2. 各分辨率档位精确验证 */
    const uint32_t mb1080p30 = x1e_vpu_session_mbps(1920u, 1080u, 30u, 8u, false);
    const uint32_t mb1080p60 = x1e_vpu_session_mbps(1920u, 1080u, 60u, 8u, false);
    const uint32_t mb4k30_8  = x1e_vpu_session_mbps(3840u, 2160u, 30u, 8u, false);
    const uint32_t mb4k30_10 = x1e_vpu_session_mbps(3840u, 2160u, 30u, 10u, false);
    const uint32_t mb4k60_8  = x1e_vpu_session_mbps(3840u, 2160u, 60u, 8u, false);
    const uint32_t mb4k30_en = x1e_vpu_session_mbps(3840u, 2160u, 30u, 8u, true);

    assert(x1e_vpu_select_target_opp(true, mb1080p30, 1u) == X1E_VPU_OPP_LOW);
    assert(x1e_vpu_select_target_opp(true, mb1080p60, 1u) == X1E_VPU_OPP_MID);
    assert(x1e_vpu_select_target_opp(true, mb4k30_8, 1u)  == X1E_VPU_OPP_MID);
    assert(x1e_vpu_select_target_opp(true, mb4k30_10, 1u) == X1E_VPU_OPP_HIGH);
    assert(x1e_vpu_select_target_opp(true, mb4k60_8, 1u)  == X1E_VPU_OPP_HIGH);
    assert(x1e_vpu_select_target_opp(true, mb4k30_en, 1u) == X1E_VPU_OPP_HIGH);

    /* 3. 迟滞逻辑：升档立即生效，降档延迟 2 次或 force_immediate 立即降 */
    X1EVpuOppGovernor gov{};
    x1e_vpu_opp_gov_init(&gov, X1E_VPU_OPP_LOW);
    assert(x1e_vpu_opp_gov_step(&gov, true, mb4k60_8, 1u, false) == X1E_VPU_OPP_HIGH);
    gov.current_opp = X1E_VPU_OPP_HIGH;

    assert(x1e_vpu_opp_gov_step(&gov, true, mb1080p30, 1u, false) == X1E_VPU_OPP_HIGH); /* 1st low */
    assert(x1e_vpu_opp_gov_step(&gov, true, mb1080p30, 1u, false) == X1E_VPU_OPP_LOW);  /* 2nd low -> 降档 */
    gov.current_opp = X1E_VPU_OPP_HIGH;
    assert(x1e_vpu_opp_gov_step(&gov, true, 0u, 0u, true) == X1E_VPU_OPP_LOW);          /* 会话关闭立即降 */

    /* 4. PLL0 L_VAL 校准高 16 位保留验证 */
    assert(x1e_vpu_pll_merge_lval(0x5A3C004Bu, 30u) == 0x5A3C001Eu);
    assert(x1e_vpu_pll_merge_lval(0u, 57u) == 0x44440039u);

    /* 5. 表参数与硬件常量对齐 */
    assert(kX1EVpuOppTable[X1E_VPU_OPP_LOW].core_mhz  == 192u && kX1EVpuOppTable[X1E_VPU_OPP_LOW].l_val == 30u);
    assert(kX1EVpuOppTable[X1E_VPU_OPP_MID].core_mhz  == 366u && kX1EVpuOppTable[X1E_VPU_OPP_MID].l_val == 57u);
    assert(kX1EVpuOppTable[X1E_VPU_OPP_HIGH].core_mhz == 481u && kX1EVpuOppTable[X1E_VPU_OPP_HIGH].l_val == 75u);

    std::puts("test_vpu_opp_policy: PASS");
    return 0;
}
