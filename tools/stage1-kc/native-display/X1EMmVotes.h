/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EMmVotes.h — 跨 kext 多媒体共享电源引用计数聚合器（mxc.lvl / mmcx.lvl / MM1）。
 *
 * Qualcomm APPS RSC DRV-2 对同一 RPMh 资源按地址覆盖写，不自动跨驱动聚合。
 * 若 Display / Video / Camera / CDSP 各自直写，任意一侧撤票都会拉低其他活跃子系统的电压或总线。
 *
 * 布局存储于 X1EPlatformShared::mmVotesOwner 与 mmVotesWords[32]：
 *   - 3 路共享资源：MXC(0="mxc.lvl"), MMCX(1="mmcx.lvl"), MM1(2="MM1")
 *   - 5 个客户端槽位：DISPLAY(0), VIDEO(1), CAMERA(2), CDSP(3), RESERVED(4)
 *     words[0..14]  : need[r][c] = words[5 * r + c]
 *     words[15..17] : floor[r]   (仅 ARC 轨有效；MMCX 默认 floor=0x140 且硬钳位 >= 0x100)
 *     words[18..20] : sent[r]    (上次成功发送给 DRV-2 的 hlvl 或 BCM 命令字)
 *     words[21]     : sentValid  (bit r = sent[r] 是否有效；系统唤醒时须清零重发)
 *     words[22]     : updates
 *     words[23]     : transactions
 *     words[24]     : lastError
 *     words[25]     : lastTag
 *     words[26]     : invalidations
 *
 * 锁序红线：驱动私有锁 -> mmVotesOwner CAS 锁 -> ops->send 内部获取 X1ERpmhLockGuard。
 */
#ifndef X1E_MM_VOTES_H
#define X1E_MM_VOTES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    X1E_MM_MXC = 0u,
    X1E_MM_MMCX = 1u,
    X1E_MM_MM1 = 2u,
    X1E_MM_RESOURCES = 3u,
    X1E_MM_ALL = (1u << X1E_MM_RESOURCES) - 1u,

    X1E_MM_CLIENT_DISPLAY = 0u,
    X1E_MM_CLIENT_VIDEO = 1u,
    X1E_MM_CLIENT_CAMERA = 2u,
    X1E_MM_CLIENT_CDSP = 3u,
    X1E_MM_CLIENT_RESERVED = 4u,
    X1E_MM_CLIENTS = 5u,

    X1E_MM_WORDS = 32u,
};

enum {
    X1E_MM_TAG_DISPLAY = 0x44495350u, /* "DISP" */
    X1E_MM_TAG_VIDEO   = 0x56494445u, /* "VIDE" */
    X1E_MM_TAG_CAMERA  = 0x43414D31u, /* "CAM1" */
    X1E_MM_TAG_CDSP    = 0x43445350u, /* "CDSP" */
    X1E_MM_TAG_WAKE    = 0x57414B45u, /* "WAKE" */

    X1E_MM_DEFAULT_BOUND_MS   = 5000u,
    /* X1E 2944x1840@90Hz eDP 安全底线：默认 SVS_L1 (0x140)，硬钳位不低于 LOW_SVS (0x100) */
    X1E_MM_MIN_MMCX_FLOOR     = 0x100u,
    X1E_MM_DEFAULT_MMCX_FLOOR = 0x140u,
};

/* BCM 命令字编码（与 Linux bcm-voter.c 对齐）：bit30 COMMIT, bit29 VALID, 27:14 X, 13:0 Y */
#define X1E_MM_BCM_COMMIT 0x40000000u
#define X1E_MM_BCM_VALID  0x20000000u
#define X1E_MM_BCM_ON     (X1E_MM_BCM_COMMIT | X1E_MM_BCM_VALID | 1u)
#define X1E_MM_BCM_OFF    X1E_MM_BCM_COMMIT

static inline uint32_t x1e_mm_bcm_x(uint32_t w) { return (w >> 14) & 0x3FFFu; }
static inline uint32_t x1e_mm_bcm_y(uint32_t w) { return w & 0x3FFFu; }

static inline uint32_t x1e_mm_clamp_mmcx_floor(uint32_t vlvl)
{
    return (vlvl < X1E_MM_MIN_MMCX_FLOOR) ? X1E_MM_MIN_MMCX_FLOOR : vlvl;
}

static inline unsigned x1e_mm_need_index(unsigned r, unsigned c)
{
    return (unsigned)X1E_MM_CLIENTS * r + c;
}

static inline unsigned x1e_mm_floor_index(unsigned r)
{
    return 15u + r;
}

static inline unsigned x1e_mm_sent_index(unsigned r)
{
    return 18u + r;
}

enum {
    X1E_MM_WORD_FLOOR0        = 15u,
    X1E_MM_WORD_SENT0         = 18u,
    X1E_MM_WORD_SENT_VALID    = 21u,
    X1E_MM_WORD_UPDATES       = 22u,
    X1E_MM_WORD_TRANSACTIONS  = 23u,
    X1E_MM_WORD_LAST_ERROR    = 24u,
    X1E_MM_WORD_LAST_TAG      = 25u,
    X1E_MM_WORD_INVALIDATIONS = 26u,
};

enum {
    X1E_MM_OK          = 0,
    X1E_MM_ERR_ARG     = -2,
    X1E_MM_ERR_NOLEVEL = -3,
    X1E_MM_ERR_NORES   = -4,
    X1E_MM_ERR_SEND    = -5,
    X1E_MM_ERR_BUSY    = -16,
};

typedef struct X1EMmCmd {
    uint32_t addr;
    uint32_t data;
} X1EMmCmd;

typedef struct X1EMmVotesOps {
    void *context;
    uint32_t (*address)(void *context, unsigned resource);
    int (*arc_level)(void *context, unsigned resource, uint32_t vlvl, uint32_t *hlvl);
    int (*send)(void *context, const X1EMmCmd *cmds, unsigned count);
    void (*sleep_ms)(void *context, uint32_t ms);
} X1EMmVotesOps;

typedef struct X1EMmVotes {
    volatile uint32_t *words;
    volatile uint32_t *lock;
    uint32_t tag;
    unsigned client;
    uint32_t bound_ms;
    uint32_t floor[X1E_MM_RESOURCES];
    const X1EMmVotesOps *ops;

    /* 最近一次 update 快照 */
    X1EMmCmd cmds[X1E_MM_RESOURCES];
    unsigned count;
    uint32_t sentMask;
    uint32_t vote[X1E_MM_RESOURCES];
    uint32_t level[X1E_MM_RESOURCES];
    uint32_t others[X1E_MM_RESOURCES];
    int error;

    /* 诊断计数 */
    uint32_t updates;
    uint32_t transactions;
    uint32_t unchanged;
    uint32_t failed;
    uint32_t busy;
    uint32_t waits;
} X1EMmVotes;

static inline uint32_t x1e_mm_load(volatile uint32_t *w)
{
    return __atomic_load_n(w, __ATOMIC_ACQUIRE);
}

static inline void x1e_mm_store(volatile uint32_t *w, uint32_t v)
{
    __atomic_store_n(w, v, __ATOMIC_RELEASE);
}

static inline int x1e_mm_valid(const X1EMmVotes *v)
{
    return v && v->words && v->lock && v->tag != 0u &&
           v->client < X1E_MM_CLIENTS &&
           v->ops && v->ops->address && v->ops->arc_level &&
           v->ops->send && v->ops->sleep_ms;
}

static inline uint32_t x1e_mm_need(const X1EMmVotes *v, unsigned r, unsigned c)
{
    if (!v || !v->words || r >= X1E_MM_RESOURCES || c >= X1E_MM_CLIENTS)
        return 0u;
    return x1e_mm_load(&v->words[x1e_mm_need_index(r, c)]);
}

static inline uint32_t x1e_mm_holders(const X1EMmVotes *v, unsigned r)
{
    uint32_t m = 0u;
    for (unsigned c = 0u; c < X1E_MM_CLIENTS; ++c) {
        if (x1e_mm_need(v, r, c) != 0u)
            m |= (1u << c);
    }
    return m;
}

static inline int x1e_mm_lock_raw(volatile uint32_t *lock,
                                  uint32_t tag,
                                  uint32_t bound_ms,
                                  void (*sleep_ms)(void *, uint32_t),
                                  void *ctx,
                                  uint32_t *waits_out)
{
    if (!lock || !tag || !sleep_ms)
        return X1E_MM_ERR_ARG;
    const uint32_t bound = bound_ms ? bound_ms : (uint32_t)X1E_MM_DEFAULT_BOUND_MS;
    uint32_t waited = 0u;
    for (;;) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(lock, &expected, tag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return X1E_MM_OK;
        if (waited >= bound)
            return X1E_MM_ERR_BUSY;
        if (waited == 0u && waits_out)
            (*waits_out)++;
        sleep_ms(ctx, 1u);
        waited++;
    }
}

static inline void x1e_mm_unlock_raw(volatile uint32_t *lock, uint32_t tag)
{
    uint32_t expected = tag;
    (void)__atomic_compare_exchange_n(lock, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static inline uint32_t x1e_mm_bcm_aggregate(const uint32_t *needs, unsigned n)
{
    uint32_t x = 0u, y = 0u, any = 0u;
    for (unsigned i = 0u; i < n; ++i) {
        if (!needs[i])
            continue;
        any = 1u;
        x += x1e_mm_bcm_x(needs[i]);
        if (x > 0x3FFFu)
            x = 0x3FFFu;
        const uint32_t yi = x1e_mm_bcm_y(needs[i]);
        if (yi > y)
            y = yi;
    }
    if (!any)
        return X1E_MM_BCM_OFF;
    return X1E_MM_BCM_COMMIT | X1E_MM_BCM_VALID | (x << 14) | y;
}

/*
 * 系统深睡唤醒（kIOMessageSystemWillPowerOn）时在唤醒 Audio/VPU 之前调用：
 * 清除 sentValid 缓存位图，强制后续首次投票重新向 DRV-2 下发真实事务。
 */
static inline int x1e_mm_votes_invalidate_sent(volatile uint32_t *words,
                                               volatile uint32_t *lock,
                                               uint32_t tag,
                                               uint32_t bound_ms,
                                               void (*sleep_ms)(void *, uint32_t),
                                               void *ctx)
{
    if (!words || !lock || !tag || !sleep_ms)
        return X1E_MM_ERR_ARG;
    const int rc = x1e_mm_lock_raw(lock, tag, bound_ms, sleep_ms, ctx, NULL);
    if (rc != X1E_MM_OK)
        return rc;
    x1e_mm_store(&words[X1E_MM_WORD_SENT_VALID], 0u);
    x1e_mm_store(&words[X1E_MM_WORD_INVALIDATIONS],
                 x1e_mm_load(&words[X1E_MM_WORD_INVALIDATIONS]) + 1u);
    x1e_mm_unlock_raw(lock, tag);
    return X1E_MM_OK;
}

/*
 * 原子更新当前客户端在 mask 指定资源上的需求，并与其余客户端和 floor 聚合。
 * 仅在聚合结果变化（或首次有需求）时发送单事务；若查表/发送失败，完整回滚当前客户端需求。
 */
static inline int x1e_mm_votes_update(X1EMmVotes *v,
                                      uint32_t mask,
                                      const uint32_t need[X1E_MM_RESOURCES])
{
    if (!x1e_mm_valid(v) || !need || !mask || (mask & ~(uint32_t)X1E_MM_ALL))
        return X1E_MM_ERR_ARG;
    if ((mask & (1u << X1E_MM_MM1)) && need[X1E_MM_MM1] != 0u &&
        (need[X1E_MM_MM1] & 0x90000000u) != 0u)
        return X1E_MM_ERR_ARG;

    v->count = 0u;
    v->sentMask = 0u;
    v->error = X1E_MM_OK;

    int rc = x1e_mm_lock_raw(v->lock, v->tag, v->bound_ms, v->ops->sleep_ms, v->ops->context, &v->waits);
    if (rc != X1E_MM_OK) {
        if (rc == X1E_MM_ERR_BUSY)
            v->busy++;
        v->error = rc;
        return rc;
    }

    volatile uint32_t *w = v->words;
    uint32_t before[X1E_MM_RESOURCES] = {0u, 0u, 0u};
    for (unsigned r = 0u; r < X1E_MM_RESOURCES; ++r) {
        before[r] = x1e_mm_load(&w[x1e_mm_need_index(r, v->client)]);
        if (mask & (1u << r))
            x1e_mm_store(&w[x1e_mm_need_index(r, v->client)], need[r]);
        if ((mask & (1u << r)) && r != X1E_MM_MM1) {
            uint32_t fl = v->floor[r];
            if (r == X1E_MM_MMCX && fl != 0u)
                fl = x1e_mm_clamp_mmcx_floor(fl);
            if (fl > x1e_mm_load(&w[X1E_MM_WORD_FLOOR0 + r]))
                x1e_mm_store(&w[X1E_MM_WORD_FLOOR0 + r], fl);
        }
    }
    /* 始终保证 MMCX floor 不低于安全下限（若已有任一客户端触及 MMCX） */
    if ((mask & (1u << X1E_MM_MMCX)) && x1e_mm_load(&w[x1e_mm_floor_index(X1E_MM_MMCX)]) < X1E_MM_MIN_MMCX_FLOOR) {
        x1e_mm_store(&w[x1e_mm_floor_index(X1E_MM_MMCX)], X1E_MM_DEFAULT_MMCX_FLOOR);
    }

    const uint32_t valid = x1e_mm_load(&w[X1E_MM_WORD_SENT_VALID]);
    for (unsigned r = 0u; r < X1E_MM_RESOURCES && rc == X1E_MM_OK; ++r) {
        if (!(mask & (1u << r)))
            continue;
        uint32_t needs[X1E_MM_CLIENTS];
        uint32_t highest = 0u;
        uint32_t others = 0u;
        for (unsigned c = 0u; c < X1E_MM_CLIENTS; ++c) {
            needs[c] = x1e_mm_load(&w[x1e_mm_need_index(r, c)]);
            if (r == X1E_MM_MM1) {
                if (needs[c] != 0u && c != v->client)
                    others = 1u;
            } else {
                if (needs[c] > highest)
                    highest = needs[c];
                if (c != v->client && needs[c] > others)
                    others = needs[c];
            }
        }
        v->others[r] = others;

        uint32_t level = 0u;
        uint32_t vote = 0u;
        const int needed = (r == X1E_MM_MM1)
            ? (x1e_mm_bcm_aggregate(needs, X1E_MM_CLIENTS) != X1E_MM_BCM_OFF)
            : (highest != 0u);
        if (r == X1E_MM_MM1) {
            vote = level = x1e_mm_bcm_aggregate(needs, X1E_MM_CLIENTS);
        } else {
            const uint32_t fl = x1e_mm_load(&w[X1E_MM_WORD_FLOOR0 + r]);
            vote = (highest > fl) ? highest : fl;
            if (v->ops->arc_level(v->ops->context, r, vote, &level) != 0)
                rc = X1E_MM_ERR_NOLEVEL;
        }
        v->vote[r] = vote;
        v->level[r] = level;
        if (rc != X1E_MM_OK)
            break;

        const int was = (int)((valid >> r) & 1u);
        if (was ? (x1e_mm_load(&w[X1E_MM_WORD_SENT0 + r]) == level) : !needed)
            continue;

        const uint32_t addr = v->ops->address(v->ops->context, r);
        if (addr == 0u) {
            rc = X1E_MM_ERR_NORES;
            break;
        }
        v->cmds[v->count].addr = addr;
        v->cmds[v->count].data = level;
        v->count++;
        v->sentMask |= (1u << r);
    }

    if (rc == X1E_MM_OK && v->count > 0u) {
        x1e_mm_store(&w[X1E_MM_WORD_LAST_TAG], v->tag);
        if (v->ops->send(v->ops->context, v->cmds, v->count) != 0) {
            rc = X1E_MM_ERR_SEND;
        } else {
            unsigned ci = 0u;
            for (unsigned r = 0u; r < X1E_MM_RESOURCES; ++r) {
                if (v->sentMask & (1u << r))
                    x1e_mm_store(&w[X1E_MM_WORD_SENT0 + r], v->cmds[ci++].data);
            }
            x1e_mm_store(&w[X1E_MM_WORD_SENT_VALID], valid | v->sentMask);
            x1e_mm_store(&w[X1E_MM_WORD_TRANSACTIONS],
                         x1e_mm_load(&w[X1E_MM_WORD_TRANSACTIONS]) + 1u);
            v->transactions++;
        }
    }

    if (rc != X1E_MM_OK) {
        for (unsigned r = 0u; r < X1E_MM_RESOURCES; ++r) {
            if (mask & (1u << r))
                x1e_mm_store(&w[x1e_mm_need_index(r, v->client)], before[r]);
        }
        x1e_mm_store(&w[X1E_MM_WORD_LAST_ERROR], (uint32_t)rc);
        v->failed++;
        v->error = rc;
    }

    x1e_mm_store(&w[X1E_MM_WORD_UPDATES], x1e_mm_load(&w[X1E_MM_WORD_UPDATES]) + 1u);
    v->updates++;
    if (rc == X1E_MM_OK && v->count == 0u)
        v->unchanged++;

    x1e_mm_unlock_raw(v->lock, v->tag);
    return rc;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_MM_VOTES_H */
