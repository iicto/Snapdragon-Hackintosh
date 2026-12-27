// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host ASan+UBSan unit tests for Wave 1 (B1) Bluetooth H4 crash detection,
// framing-loss fault latching (protecting bluetoothd pairings), and TX half-frame tracking.

#include "X1EBtH4.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct log_buf {
    size_t host_count;
    size_t uart_count;
    size_t last_uart_len;
};

static int g_checks = 0;
#define CHECK(cond) do { g_checks++; if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

static int emit_host(void *ctx, const uint8_t *d, size_t len)
{
    (void)d; (void)len;
    ((struct log_buf *)ctx)->host_count++;
    return 0;
}

static int emit_uart(void *ctx, const uint8_t *d, size_t len)
{
    (void)d;
    struct log_buf *b = (struct log_buf *)ctx;
    b->uart_count++;
    b->last_uart_len = len;
    return 0;
}

int main(void)
{
    static struct x1e_bt_h4 h4;
    struct log_buf lb;
    const struct x1e_bt_h4_ops ops = {
        .ctx = &lb,
        .emit_to_uart = emit_uart,
        .emit_to_host = emit_host,
    };

    // 1. Hardware Error (0x10) latches rx_fault and is NEVER forwarded to bluetoothd.
    memset(&lb, 0, sizeof(lb));
    x1e_bt_h4_init(&h4, &ops, true, true, false);
    const uint8_t hw_err[4] = { 0x04, 0x10, 0x01, 0x42 };
    CHECK(x1e_bt_h4_event_is_controller_crash(hw_err, sizeof(hw_err)));
    x1e_bt_h4_feed_rx(&h4, hw_err, sizeof(hw_err));
    CHECK(x1e_bt_h4_rx_faulted(&h4));
    CHECK(h4.stats.rx_crash_evts == 1u && h4.stats.rx_faults == 1u);
    CHECK(lb.host_count == 0u);

    // Trailing raw coredump bytes after a latched fault are completely ignored.
    const uint8_t ok_evt[7] = { 0x04, 0x0E, 0x04, 0x01, 0x03, 0x0C, 0x00 };
    x1e_bt_h4_feed_rx(&h4, ok_evt, sizeof(ok_evt));
    CHECK(lb.host_count == 0u);

    // 2. QCA WCN7850 crash vendor event (04 ff .. 01 09) vs benign vendor event (04 ff .. 00 08).
    memset(&lb, 0, sizeof(lb));
    x1e_bt_h4_reset(&h4);
    CHECK(!x1e_bt_h4_rx_faulted(&h4));
    const uint8_t benign_vs[7] = { 0x04, 0xFF, 0x04, 0x00, 0x08, 0x00, 0x00 };
    CHECK(!x1e_bt_h4_event_is_controller_crash(benign_vs, sizeof(benign_vs)));
    x1e_bt_h4_feed_rx(&h4, benign_vs, sizeof(benign_vs));
    CHECK(!x1e_bt_h4_rx_faulted(&h4) && lb.host_count == 1u);

    const uint8_t qca_crash[10] = { 0x04, 0xFF, 0x04, 0x01, 0x09, 0xAB, 0x7F, 0x04, 0x0E, 0x04 };
    CHECK(x1e_bt_h4_event_is_controller_crash(qca_crash, 7u));
    x1e_bt_h4_feed_rx(&h4, qca_crash, sizeof(qca_crash));
    CHECK(x1e_bt_h4_rx_faulted(&h4));
    CHECK(lb.host_count == 1u); // crash event + trailing bytes never forwarded

    // 3. Invalid leading byte (non-H4, non-IBS) latches rx_fault immediately.
    memset(&lb, 0, sizeof(lb));
    x1e_bt_h4_reset(&h4);
    const uint8_t ibs_and_garbage[9] = { 0xFE, 0xFD, 0x77, 0x04, 0x0E, 0x04, 0x01, 0x03, 0x0C };
    x1e_bt_h4_feed_rx(&h4, ibs_and_garbage, sizeof(ibs_and_garbage));
    CHECK(x1e_bt_h4_rx_faulted(&h4));
    CHECK(h4.stats.ibs_stripped == 2u && lb.host_count == 0u);

    // 4. Oversized ACL length (> X1E_BT_H4_FRAME_MAX) latches rx_fault immediately.
    memset(&lb, 0, sizeof(lb));
    x1e_bt_h4_reset(&h4);
    const uint8_t big_acl[5] = { 0x02, 0x01, 0x00, 0x00, 0x0C }; // payload 3072 > 2048
    x1e_bt_h4_feed_rx(&h4, big_acl, sizeof(big_acl));
    CHECK(x1e_bt_h4_rx_faulted(&h4) && lb.host_count == 0u);

    // 5. TX half-frame tracking: true after first byte, false once full frame emitted.
    memset(&lb, 0, sizeof(lb));
    x1e_bt_h4_reset(&h4);
    CHECK(!x1e_bt_h4_tx_in_progress(&h4));
    const uint8_t tx_part1[2] = { 0x01, 0x03 };
    const uint8_t tx_part2[2] = { 0x0C, 0x00 };
    x1e_bt_h4_feed_tx(&h4, tx_part1, sizeof(tx_part1));
    CHECK(x1e_bt_h4_tx_in_progress(&h4) && lb.uart_count == 0u);
    x1e_bt_h4_feed_tx(&h4, tx_part2, sizeof(tx_part2));
    CHECK(!x1e_bt_h4_tx_in_progress(&h4) && lb.uart_count == 1u && lb.last_uart_len == 4u);

    printf("PASS: test_bt_h4_fault (%d checks)\n", g_checks);
    return 0;
}
