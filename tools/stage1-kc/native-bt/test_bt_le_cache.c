/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "X1EBtLeCache.h"
#include <assert.h>
#include <stdio.h>

struct Log {
    uint16_t opcodes[16];
    uint16_t scan_win;
    int count;
};

static int capture(void *ctx, uint16_t op, const uint8_t *p, size_t len) {
    struct Log *l = (struct Log *)ctx;
    if (l->count < 16) l->opcodes[l->count++] = op;
    if (op == 0x200Bu && len == 7u) {
        l->scan_win = (uint16_t)(p[3] | ((uint16_t)p[4] << 8));
    }
    return 0;
}

int main(void) {
    X1EBtLeConfigCache c;
    x1e_bt_le_cache_reset(&c);
    assert(sizeof(c) <= 4096u);

    const uint8_t addr[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0xC0 };
    x1e_bt_le_cache_record_cmd(&c, 0x2005u, addr, sizeof(addr));

    /* interval=0x0100 (160ms), window=0x00C0 (120ms, 75% duty) */
    const uint8_t scan_p[7] = { 1, 0x00, 0x01, 0xC0, 0x00, 1, 0 };
    x1e_bt_le_cache_record_cmd(&c, 0x200Bu, scan_p, sizeof(scan_p));
    const uint8_t scan_en[2] = { 1, 1 };
    x1e_bt_le_cache_record_cmd(&c, 0x200Cu, scan_en, sizeof(scan_en));

    const uint8_t adv_data[4] = { 3, 0x02, 0x01, 0x06 };
    x1e_bt_le_cache_record_cmd(&c, 0x2008u, adv_data, sizeof(adv_data));
    const uint8_t adv_en = 1u;
    x1e_bt_le_cache_record_cmd(&c, 0x200Au, &adv_en, 1u);

    /* opt-in 默认关闭时绝不下发 */
    struct Log l0 = {0};
    assert(x1e_bt_le_cache_replay(&c, false, true, capture, &l0) == 0);
    assert(l0.count == 0);

    /* 无 2.4G coex 时保留原窗口 0x00C0 */
    struct Log l1 = {0};
    assert(x1e_bt_le_cache_replay(&c, true, false, capture, &l1) == 5);
    assert(l1.scan_win == 0x00C0u);
    assert(l1.opcodes[0] == 0x2005u);
    assert(c.coex_clamps == 0u);

    /* 2.4G coex 活跃时限幅为 0x0100 / 4 = 0x0040 */
    struct Log l2 = {0};
    assert(x1e_bt_le_cache_replay(&c, true, true, capture, &l2) == 5);
    assert(l2.scan_win == 0x0040u);
    assert(c.coex_clamps == 1u);
    assert(c.replays == 2u);

    puts("test_bt_le_cache: PASS");
    return 0;
}
