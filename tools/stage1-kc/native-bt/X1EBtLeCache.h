/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EBtLeCache.h — 蓝牙 WCN785x LE 配置零堆分配自愈缓存（<= 4 KiB）。
 *
 * 用途：
 *   - 仅缓存蓝牙主机发给控制器的 LE 随机地址、扫描参数与广播参数/数据/扫描响应；
 *   - 在控制器崩溃/深睡唤醒恢复后，配合 opt-in boot-arg `x1e-bt-le-replay` 顺序回放；
 *   - 若 2.4 GHz Wi-Fi 共存 (coex) 活跃，自动限幅回放的扫描占空比（scan_window <= scan_interval / 4）；
 *   - 严格守卫静态内存占用 <= 4096 字节，零堆分配，不触发内存碎片。
 */
#ifndef X1E_BT_LE_CACHE_H
#define X1E_BT_LE_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_BT_LE_MAX_PAYLOAD 31u

typedef struct X1EBtLeConfigCache {
    bool     has_rand_addr;
    uint8_t  rand_addr[6];

    bool     has_scan_params;
    uint8_t  scan_type;
    uint16_t scan_interval;
    uint16_t scan_window;
    uint8_t  scan_own_addr_type;
    uint8_t  scan_filter_policy;
    bool     scan_enabled;
    uint8_t  scan_filter_dup;

    bool     has_adv_params;
    uint8_t  adv_params[15];

    bool     has_adv_data;
    uint8_t  adv_data_len;
    uint8_t  adv_data[X1E_BT_LE_MAX_PAYLOAD];

    bool     has_scan_rsp;
    uint8_t  scan_rsp_len;
    uint8_t  scan_rsp[X1E_BT_LE_MAX_PAYLOAD];

    bool     adv_enabled;

    uint32_t updates;
    uint32_t replays;
    uint32_t coex_clamps;
} X1EBtLeConfigCache;

/* 硬性保证缓存结构体 <= 4 KiB，零堆分配 */
_Static_assert(sizeof(X1EBtLeConfigCache) <= 4096u, "X1EBtLeConfigCache must fit within 4 KiB");

static inline void x1e_bt_le_cache_reset(X1EBtLeConfigCache *c)
{
    if (c) memset(c, 0, sizeof(*c));
}

static inline void x1e_bt_le_cache_record_cmd(X1EBtLeConfigCache *c,
                                              uint16_t opcode,
                                              const uint8_t *params,
                                              size_t plen)
{
    if (!c || !params) return;
    switch (opcode) {
    case 0x2005u: /* LE Set Random Address */
        if (plen >= 6u) {
            memcpy(c->rand_addr, params, 6u);
            c->has_rand_addr = true;
            c->updates++;
        }
        break;
    case 0x2006u: /* LE Set Advertising Parameters */
        if (plen >= 15u) {
            memcpy(c->adv_params, params, 15u);
            c->has_adv_params = true;
            c->updates++;
        }
        break;
    case 0x2008u: /* LE Set Advertising Data */
        if (plen >= 1u) {
            uint8_t n = params[0];
            if (n > X1E_BT_LE_MAX_PAYLOAD) n = X1E_BT_LE_MAX_PAYLOAD;
            if (plen >= 1u + n) {
                memset(c->adv_data, 0, sizeof(c->adv_data));
                memcpy(c->adv_data, params + 1u, n);
                c->adv_data_len = n;
                c->has_adv_data = true;
                c->updates++;
            }
        }
        break;
    case 0x2009u: /* LE Set Scan Response Data */
        if (plen >= 1u) {
            uint8_t n = params[0];
            if (n > X1E_BT_LE_MAX_PAYLOAD) n = X1E_BT_LE_MAX_PAYLOAD;
            if (plen >= 1u + n) {
                memset(c->scan_rsp, 0, sizeof(c->scan_rsp));
                memcpy(c->scan_rsp, params + 1u, n);
                c->scan_rsp_len = n;
                c->has_scan_rsp = true;
                c->updates++;
            }
        }
        break;
    case 0x200Au: /* LE Set Advertising Enable */
        if (plen >= 1u) {
            c->adv_enabled = (params[0] != 0u);
            c->updates++;
        }
        break;
    case 0x200Bu: /* LE Set Scan Parameters */
        if (plen >= 7u) {
            c->scan_type = params[0];
            c->scan_interval = (uint16_t)(params[1] | ((uint16_t)params[2] << 8));
            c->scan_window = (uint16_t)(params[3] | ((uint16_t)params[4] << 8));
            c->scan_own_addr_type = params[5];
            c->scan_filter_policy = params[6];
            c->has_scan_params = true;
            c->updates++;
        }
        break;
    case 0x200Cu: /* LE Set Scan Enable */
        if (plen >= 2u) {
            c->scan_enabled = (params[0] != 0u);
            c->scan_filter_dup = params[1];
            c->updates++;
        }
        break;
    default:
        break;
    }
}

/* 2.4 GHz Wi-Fi 共存活跃时，对回放的扫描窗口自动限幅至 <= interval / 4（下限 0x0010 = 10 ms） */
static inline uint16_t x1e_bt_le_clamp_scan_window(X1EBtLeConfigCache *c,
                                                   uint16_t interval,
                                                   uint16_t window,
                                                   bool coex_24g_active)
{
    if (!coex_24g_active || interval == 0u) return window;
    uint16_t cap = (uint16_t)(interval / 4u);
    if (cap < 0x0010u) cap = 0x0010u;
    if (cap > interval) cap = interval;
    if (window > cap) {
        if (c) c->coex_clamps++;
        return cap;
    }
    return window;
}

typedef int (*x1e_bt_le_replay_emit_fn)(void *ctx, uint16_t opcode, const uint8_t *params, size_t plen);

/* 仅在 replay_enabled=true 时顺序回放；返回成功下发的命令数 */
static inline int x1e_bt_le_cache_replay(X1EBtLeConfigCache *c,
                                         bool replay_enabled,
                                         bool coex_24g_active,
                                         x1e_bt_le_replay_emit_fn emit,
                                         void *ctx)
{
    if (!c || !replay_enabled || !emit) return 0;
    int sent = 0;

    if (c->has_rand_addr) {
        if (emit(ctx, 0x2005u, c->rand_addr, 6u) == 0) sent++;
    }
    if (c->has_adv_params) {
        if (emit(ctx, 0x2006u, c->adv_params, 15u) == 0) sent++;
    }
    if (c->has_adv_data) {
        uint8_t buf[32];
        memset(buf, 0, sizeof(buf));
        buf[0] = c->adv_data_len;
        memcpy(buf + 1u, c->adv_data, c->adv_data_len);
        if (emit(ctx, 0x2008u, buf, sizeof(buf)) == 0) sent++;
    }
    if (c->has_scan_rsp) {
        uint8_t buf[32];
        memset(buf, 0, sizeof(buf));
        buf[0] = c->scan_rsp_len;
        memcpy(buf + 1u, c->scan_rsp, c->scan_rsp_len);
        if (emit(ctx, 0x2009u, buf, sizeof(buf)) == 0) sent++;
    }
    if (c->has_scan_params) {
        uint16_t eff_win = x1e_bt_le_clamp_scan_window(c, c->scan_interval, c->scan_window, coex_24g_active);
        uint8_t buf[7];
        buf[0] = c->scan_type;
        buf[1] = (uint8_t)(c->scan_interval & 0xFFu);
        buf[2] = (uint8_t)(c->scan_interval >> 8);
        buf[3] = (uint8_t)(eff_win & 0xFFu);
        buf[4] = (uint8_t)(eff_win >> 8);
        buf[5] = c->scan_own_addr_type;
        buf[6] = c->scan_filter_policy;
        if (emit(ctx, 0x200Bu, buf, sizeof(buf)) == 0) sent++;
    }
    if (c->scan_enabled) {
        uint8_t buf[2] = { 1u, c->scan_filter_dup };
        if (emit(ctx, 0x200Cu, buf, sizeof(buf)) == 0) sent++;
    }
    if (c->adv_enabled) {
        uint8_t en = 1u;
        if (emit(ctx, 0x200Au, &en, 1u) == 0) sent++;
    }
    if (sent > 0) c->replays++;
    return sent;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_BT_LE_CACHE_H */
