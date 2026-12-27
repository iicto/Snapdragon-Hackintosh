/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "X1EStaPsPolicy.h"
#include <assert.h>
#include <stdio.h>

int main() {
    X1EStaPsState st{};
    X1EStaPsInputs in{};
    in.enabled = false;
    in.is_sta_vdev = true;
    in.sta_associated = true;
    in.idle_ms = 10000u;

    /* 默认关闭 */
    assert(!x1e_sta_ps_should_enable(&in, &st));

    /* 开启但未过 holdoff */
    in.enabled = true;
    in.idle_ms = 1500u;
    assert(!x1e_sta_ps_should_enable(&in, &st));

    /* 达到 holdoff 进入 PS */
    in.idle_ms = 3500u;
    assert(x1e_sta_ps_should_enable(&in, &st));
    assert(st.in_ps && st.enter_count == 1u);

    /* AWDL 活跃立即抑制并退出 */
    in.awdl_active = true;
    assert(!x1e_sta_ps_should_enable(&in, &st));
    assert(!st.in_ps && st.exit_count == 1u && st.suppress_awdl == 1u);

    /* 严禁触碰 AWDL vdev */
    in.awdl_active = false;
    in.is_sta_vdev = false;
    assert(!x1e_sta_ps_should_enable(&in, &st));

    /* M3 / RDDM / Scan 抑制 */
    in.is_sta_vdev = true;
    in.m3_or_sleeping = true;
    assert(!x1e_sta_ps_should_enable(&in, &st));
    assert(st.suppress_other == 1u);

    in.m3_or_sleeping = false;
    in.rddm_recovering = true;
    assert(!x1e_sta_ps_should_enable(&in, &st));
    assert(st.suppress_other == 2u);

    puts("test_wifi_sta_ps_policy: PASS");
    return 0;
}
