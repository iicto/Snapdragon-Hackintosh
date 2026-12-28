// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host ASan+UBSan 单元测试：验证 Wave 5B 蓝牙 CVSD/SCO 走 HCI 路由、Linear PCM 保留、
// 协商节拍控制、4 槽启动保护与 40 ms 过期丢弃、以及超 MTU/分片场景。
// Compile:
//   cc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined \
//      -Itools/stage1-kc/native-bt tools/stage1-kc/native-bt/test_bt_h4_sco.c \
//      tools/stage1-kc/native-bt/X1EBtH4.c -o /tmp/test_bt_h4_sco && /tmp/test_bt_h4_sco

#include "X1EBtH4.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
#define CHECK(cond) do { g_checks++; if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

struct test_ctx {
    uint64_t now_us;
    uint8_t uart_frames[32][300];
    size_t uart_lens[32];
    size_t uart_count;
    uint8_t host_frames[32][300];
    size_t host_lens[32];
    size_t host_count;
};

static int emit_uart(void *p, const uint8_t *d, size_t n)
{
    struct test_ctx *c = (struct test_ctx *)p;
    CHECK(c->uart_count < 32u && n <= 300u);
    memcpy(c->uart_frames[c->uart_count], d, n);
    c->uart_lens[c->uart_count] = n;
    c->uart_count++;
    return 0;
}

static int emit_host(void *p, const uint8_t *d, size_t n)
{
    struct test_ctx *c = (struct test_ctx *)p;
    CHECK(c->host_count < 32u && n <= 300u);
    memcpy(c->host_frames[c->host_count], d, n);
    c->host_lens[c->host_count] = n;
    c->host_count++;
    return 0;
}

static uint64_t get_now_us(void *p) { return ((struct test_ctx *)p)->now_us; }
static uint64_t get_now_ms(void *p) { return ((struct test_ctx *)p)->now_us / 1000ULL; }

static void init_h4(struct x1e_bt_h4 *h4, struct test_ctx *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->now_us = 1000000ULL;
    const struct x1e_bt_h4_ops ops = {
        .ctx = ctx,
        .emit_to_uart = emit_uart,
        .emit_to_host = emit_host,
        .now_ms = get_now_ms,
        .now_us = get_now_us,
    };
    x1e_bt_h4_init(h4, &ops, true, true, false);
}

static void feed_supp_cmds(struct x1e_bt_h4 *h4, bool has_enhanced)
{
    uint8_t ev[71];
    memset(ev, 0, sizeof(ev));
    ev[0] = 0x04u; ev[1] = 0x0Eu; ev[2] = 0x44u;
    ev[3] = 0x01u; ev[4] = 0x02u; ev[5] = 0x10u; ev[6] = 0x00u;
    if (has_enhanced)
        ev[7u + 29u] = 0x08u;
    x1e_bt_h4_feed_rx(h4, ev, sizeof(ev));
}

static void feed_buf_size(struct x1e_bt_h4 *h4, uint8_t sco_mtu, uint16_t sco_cap)
{
    uint8_t ev[14] = {
        0x04u, 0x0Eu, 0x0Bu, 0x01u, 0x05u, 0x10u, 0x00u,
        0xFDu, 0x03u, sco_mtu, 0x08u, 0x00u,
        (uint8_t)(sco_cap & 0xFFu), (uint8_t)(sco_cap >> 8)
    };
    x1e_bt_h4_feed_rx(h4, ev, sizeof(ev));
}

static void feed_sync_complete(struct x1e_bt_h4 *h4, uint8_t st, uint16_t handle,
                               uint8_t interval, uint16_t tx_len, uint8_t air)
{
    uint8_t ev[20];
    memset(ev, 0, sizeof(ev));
    ev[0] = 0x04u; ev[1] = 0x2Cu; ev[2] = 17u;
    ev[3] = st;
    ev[4] = (uint8_t)(handle & 0xFFu);
    ev[5] = (uint8_t)((handle >> 8) & 0x0Fu);
    ev[13] = interval;
    ev[17] = (uint8_t)(tx_len & 0xFFu);
    ev[18] = (uint8_t)(tx_len >> 8);
    ev[19] = air;
    x1e_bt_h4_feed_rx(h4, ev, sizeof(ev));
}

// 1. Enhanced Setup/Accept 强制 HCI 路径同时保留 Linear PCM (0x04) 采样格式
static void test_force_hci_preserves_pcm(void)
{
    static struct x1e_bt_h4 h4;
    struct test_ctx ctx;
    const size_t bases[2] = { 0u, 4u };
    for (size_t bi = 0; bi < 2u; bi++) {
        const size_t base = bases[bi];
        init_h4(&h4, &ctx);
        uint8_t cmd[4 + 63];
        memset(cmd, 0, sizeof(cmd));
        cmd[0] = 0x01u;
        cmd[1] = base ? 0x3Eu : 0x3Du;
        cmd[2] = 0x04u;
        cmd[3] = (uint8_t)(59u + base);
        uint8_t *p = cmd + 4u + base;
        p[10] = p[15] = 0x02u; // CVSD
        p[32] = p[37] = 0x04u; // Linear PCM
        p[42] = p[44] = 16u;
        p[46] = 2u; p[47] = 3u;
        p[48] = 1u; p[49] = 2u;
        p[50] = 1u; p[51] = 2u; // offload PCM paths
        p[52] = p[53] = 16u;    // transport units

        x1e_bt_h4_feed_tx(&h4, cmd, 4u + 59u + base);
        CHECK(ctx.uart_count == 1u && ctx.uart_lens[0] == 4u + 59u + base);
        const uint8_t *outp = ctx.uart_frames[0] + 4u + base;
        // HCI 路径与 transport unit 必须清零，但 Linear PCM 格式与 MSB 完整保留
        CHECK(outp[50] == 0u && outp[51] == 0u && outp[52] == 0u && outp[53] == 0u);
        CHECK(outp[46] == 2u && outp[47] == 3u && outp[48] == 1u && outp[49] == 2u);
        CHECK(h4.sco.forced_hci_path == 1u && h4.sco.in_codec == 4u && h4.sco.out_codec == 4u);
    }

    // 方向独立：输入 Linear PCM，输出 Transparent (0x03) -> 仅清零输出 PCM 格式
    init_h4(&h4, &ctx);
    uint8_t cmd[63];
    memset(cmd, 0, sizeof(cmd));
    cmd[0] = 0x01u; cmd[1] = 0x3Du; cmd[2] = 0x04u; cmd[3] = 59u;
    uint8_t *p = cmd + 4u;
    p[32] = 0x04u; p[37] = 0x03u;
    p[46] = 2u; p[47] = 3u; p[48] = 1u; p[49] = 2u;
    p[50] = 1u; p[51] = 2u; p[52] = 16u; p[53] = 16u;
    x1e_bt_h4_feed_tx(&h4, cmd, sizeof(cmd));
    const uint8_t *outp = ctx.uart_frames[0] + 4u;
    CHECK(outp[50] == 0u && outp[51] == 0u && outp[52] == 0u && outp[53] == 0u);
    CHECK(outp[46] == 2u && outp[48] == 1u);
    CHECK(outp[47] == 0u && outp[49] == 0u);
}

// 2. legacy 0x0428 CVSD 扩展为 0x043d，并在 CS/CC 返回时仅还原 opcode 0x0428（支持逐字节分片）
static void test_legacy_cvsd_expand_and_restore(void)
{
    static struct x1e_bt_h4 h4;
    struct test_ctx ctx;
    init_h4(&h4, &ctx);
    feed_supp_cmds(&h4, true);
    CHECK(h4.sco.enhanced == 2u);

    const uint8_t legacy[21] = {
        0x01u, 0x28u, 0x04u, 17u,
        0x0Cu, 0x00u,             // ACL handle 0x000C
        0x40u, 0x1Fu, 0x00u, 0x00u, // 8000 B/s TX
        0x40u, 0x1Fu, 0x00u, 0x00u, // 8000 B/s RX
        0x0Du, 0x00u,             // max latency 13 ms
        0x60u, 0x00u,             // voice_setting 0x0060 (16-bit Linear PCM / CVSD)
        0x02u,                    // retransmission effort
        0x38u, 0x03u              // packet type mask
    };
    x1e_bt_h4_feed_tx(&h4, legacy, sizeof(legacy));
    CHECK(ctx.uart_count == 1u && ctx.uart_lens[0] == 63u);
    CHECK(ctx.uart_frames[0][1] == 0x3Du && ctx.uart_frames[0][2] == 0x04u && ctx.uart_frames[0][3] == 59u);
    const uint8_t *ep = ctx.uart_frames[0] + 4u;
    CHECK(ep[0] == 0x0Cu && ep[1] == 0x00u);
    CHECK(ep[10] == 2u && ep[15] == 2u && ep[32] == 4u && ep[37] == 4u);
    CHECK(ep[50] == 0u && ep[51] == 0u && ep[52] == 0u && ep[53] == 0u);
    CHECK(ep[54] == 0x0Du && ep[56] == 0x38u && ep[57] == 0x03u && ep[58] == 0x02u);
    CHECK(h4.sco.translated_setup && h4.sco.expanded_cvsd == 1u && h4.sco.input_rate == 16000u);

    // 逐字节喂入 Command Status (0x0F, op=0x043d, st=0x00) -> 仅还原 opcode 为 0x0428，保留真实 status
    ctx.host_count = 0u;
    const uint8_t cs_ev[7] = { 0x04u, 0x0Fu, 0x04u, 0x00u, 0x01u, 0x3Du, 0x04u };
    for (size_t i = 0; i < sizeof(cs_ev); i++)
        x1e_bt_h4_feed_rx(&h4, cs_ev + i, 1u);
    CHECK(ctx.host_count == 1u && ctx.host_lens[0] == 7u);
    CHECK(ctx.host_frames[0][3] == 0x00u && ctx.host_frames[0][4] == 0x01u);
    CHECK(ctx.host_frames[0][5] == 0x28u && ctx.host_frames[0][6] == 0x04u);
    CHECK(!h4.sco.translated_setup && h4.sco.cs == 0x00u);

    // 非 CVSD voice setting (0x0003 Transparent mSBC) 严禁扩展，必须原样透传
    uint8_t msbc[21];
    memcpy(msbc, legacy, sizeof(msbc));
    msbc[4u + 12u] = 0x03u;
    x1e_bt_h4_feed_tx(&h4, msbc, sizeof(msbc));
    CHECK(ctx.uart_count == 2u && ctx.uart_lens[1] == 21u && ctx.uart_frames[1][1] == 0x28u);
    CHECK(!h4.sco.translated_setup && h4.sco.expanded_cvsd == 1u);

    // 控制器不支持 Enhanced Setup 时，0x0428 原样透传
    init_h4(&h4, &ctx);
    feed_supp_cmds(&h4, false);
    CHECK(h4.sco.enhanced == 1u);
    x1e_bt_h4_feed_tx(&h4, legacy, sizeof(legacy));
    CHECK(ctx.uart_count == 1u && ctx.uart_lens[0] == 21u && ctx.uart_frames[0][1] == 0x28u);
}

// 3. SCO 3.75 ms 节拍发送 + 4 槽启动留 1 槽保护 + 40 ms 超时丢弃 + 收到 RX 立即解冻
static void test_sco_pacing_startup_guard_and_expire(void)
{
    static struct x1e_bt_h4 h4;
    struct test_ctx ctx;
    init_h4(&h4, &ctx);
    feed_supp_cmds(&h4, true);
    feed_buf_size(&h4, 60u, 4u);
    CHECK(h4.sco.sco_mtu == 60u && h4.sco.capacity == 4u);

    const uint8_t legacy[21] = {
        0x01u, 0x28u, 0x04u, 17u,
        0x0Cu, 0x00u,
        0x40u, 0x1Fu, 0x00u, 0x00u,
        0x40u, 0x1Fu, 0x00u, 0x00u,
        0x0Du, 0x00u, 0x60u, 0x00u, 0x02u, 0x38u, 0x03u
    };
    x1e_bt_h4_feed_tx(&h4, legacy, sizeof(legacy));
    const uint8_t cs_ev[7] = { 0x04u, 0x0Fu, 0x04u, 0x00u, 0x01u, 0x3Du, 0x04u };
    x1e_bt_h4_feed_rx(&h4, cs_ev, sizeof(cs_ev));
    feed_sync_complete(&h4, 0x00u, 0x002Au, 12u, 60u, 0x02u);
    CHECK(h4.sco.completed == 1u && h4.sco.handle == 0x002Au && h4.sco.air == 0x02u);

    ctx.uart_count = 0u;
    uint8_t voice[64];
    memset(voice, 0x5Au, sizeof(voice));
    voice[0] = 0x03u; voice[1] = 0x2Au; voice[2] = 0x00u; voice[3] = 60u;

    // 突发灌入 4 帧语音（模拟单次 tty 写入）：
    // 第 1 帧立即发出（step = 60 * 1e6 / 16000 = 3750 us），其余 3 帧留在 SCO 队列
    for (int i = 0; i < 4; i++)
        x1e_bt_h4_feed_tx(&h4, voice, sizeof(voice));
    CHECK(ctx.uart_count == 1u && h4.sco.link_tx == 1u && h4.sco.q_count == 3u);

    // 即使 SCO 排队等待中，HCI 控制命令 (如 Disconnect 0x0406) 依然立即直通绝不饿死！
    const uint8_t disc_cmd[7] = { 0x01u, 0x06u, 0x04u, 0x03u, 0x2Au, 0x00u, 0x13u };
    x1e_bt_h4_feed_tx(&h4, disc_cmd, sizeof(disc_cmd));
    CHECK(ctx.uart_count == 2u && ctx.uart_frames[1][0] == 0x01u && ctx.uart_frames[1][1] == 0x06u);

    // 推进 3750 us -> 发出第 2 帧；再推 3750 us -> 发出第 3 帧
    ctx.now_us += 3750ULL;
    CHECK(x1e_bt_h4_sco_service(&h4) > 0u);
    CHECK(h4.sco.link_tx == 2u && h4.sco.q_count == 2u);
    ctx.now_us += 3750ULL;
    CHECK(x1e_bt_h4_sco_service(&h4) > 0u);
    CHECK(h4.sco.link_tx == 3u && h4.sco.q_count == 1u);

    // 推进 3750 us 到第 4 帧发送窗口：因 4 槽 CVSD 已发 3 帧且 0 RX / 0 completions，必须留 1 槽等待
    ctx.now_us += 3750ULL;
    const uint32_t w1 = x1e_bt_h4_sco_service(&h4);
    CHECK(w1 > 0u && h4.sco.link_tx == 3u && h4.sco.q_count == 1u && h4.sco.dropped == 0u);

    // 推进 40 ms 仍无 RX -> 过期丢弃过期语音帧，清空阻塞
    ctx.now_us += 40000ULL;
    CHECK(x1e_bt_h4_sco_service(&h4) == 0u);
    CHECK(h4.sco.link_tx == 3u && h4.sco.q_count == 0u && h4.sco.dropped == 1u && h4.sco.guard_reported);

    // 收到 1 帧 RX SCO 后，后续语音帧立即放行！
    x1e_bt_h4_feed_rx(&h4, voice, sizeof(voice));
    CHECK(h4.sco.rx == 1u && h4.sco.link_rx == 1u);
    x1e_bt_h4_feed_tx(&h4, voice, sizeof(voice));
    CHECK(h4.sco.link_tx == 4u && h4.sco.q_count == 0u);

    // 超 MTU (61 > 60) 或 0 长度 SCO 帧直接丢弃计数
    uint8_t bad_sco[65];
    memset(bad_sco, 0, sizeof(bad_sco));
    bad_sco[0] = 0x03u; bad_sco[1] = 0x2Au; bad_sco[2] = 0x00u; bad_sco[3] = 61u;
    x1e_bt_h4_feed_tx(&h4, bad_sco, sizeof(bad_sco));
    CHECK(h4.sco.dropped == 2u && h4.sco.link_tx == 4u);

    // 断开连接事件重置 handle 与队列
    const uint8_t disc_ev[7] = { 0x04u, 0x05u, 0x04u, 0x00u, 0x2Au, 0x00u, 0x13u };
    x1e_bt_h4_feed_rx(&h4, disc_ev, sizeof(disc_ev));
    CHECK(h4.sco.disconnected == 1u && h4.sco.handle == 0xFFFFu && h4.sco.reason == 0x13u);
}

int main(void)
{
    test_force_hci_preserves_pcm();
    test_legacy_cvsd_expand_and_restore();
    test_sco_pacing_startup_guard_and_expire();
    printf("PASS: test_bt_h4_sco (%d checks)\n", g_checks);
    return 0;
}
