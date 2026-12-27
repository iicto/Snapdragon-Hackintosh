/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 宿主机单测：验证 X1EMmVotes 多客户端聚合、MMCX 底线、CDSP 保活、失败回滚与醒后重发 */
#include "X1EMmVotes.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

struct MockRpmh {
    bool failSend = false;
    bool missingMm1 = false;
    uint32_t sleptMs = 0;
    std::vector<std::vector<X1EMmCmd>> txLog;

    static uint32_t addrFn(void *ctx, unsigned r) {
        auto *m = static_cast<MockRpmh *>(ctx);
        if (r == X1E_MM_MXC)  return 0x30010u;
        if (r == X1E_MM_MMCX) return 0x30020u;
        if (r == X1E_MM_MM1)  return m->missingMm1 ? 0u : 0x30030u;
        return 0u;
    }

    static int arcLevelFn(void *, unsigned, uint32_t vlvl, uint32_t *hlvl) {
        /* 模拟 cmd-db ARC 表: 0->0, 0x100->3, 0x140->5, 0x180->7, 0x1C0->9 */
        if (vlvl == 0u)          *hlvl = 0u;
        else if (vlvl <= 0x100u) *hlvl = 3u;
        else if (vlvl <= 0x140u) *hlvl = 5u;
        else if (vlvl <= 0x180u) *hlvl = 7u;
        else if (vlvl <= 0x1C0u) *hlvl = 9u;
        else return -1;
        return 0;
    }

    static int sendFn(void *ctx, const X1EMmCmd *cmds, unsigned count) {
        auto *m = static_cast<MockRpmh *>(ctx);
        if (m->failSend) return -5;
        std::vector<X1EMmCmd> tx(cmds, cmds + count);
        m->txLog.push_back(tx);
        return 0;
    }

    static void sleepFn(void *ctx, uint32_t ms) {
        static_cast<MockRpmh *>(ctx)->sleptMs += ms;
    }
};

static X1EMmVotes makeClient(volatile uint32_t *words, volatile uint32_t *lock,
                             const X1EMmVotesOps *ops, unsigned client, uint32_t tag,
                             uint32_t mmcxFloor = X1E_MM_DEFAULT_MMCX_FLOOR) {
    X1EMmVotes v{};
    v.words = words;
    v.lock = lock;
    v.tag = tag;
    v.client = client;
    v.floor[X1E_MM_MMCX] = mmcxFloor;
    v.ops = ops;
    return v;
}

int main() {
    volatile uint32_t words[X1E_MM_WORDS] = {};
    volatile uint32_t lock = 0u;
    MockRpmh mock{};
    X1EMmVotesOps ops{&mock, MockRpmh::addrFn, MockRpmh::arcLevelFn, MockRpmh::sendFn, MockRpmh::sleepFn};

    auto disp = makeClient(words, &lock, &ops, X1E_MM_CLIENT_DISPLAY, X1E_MM_TAG_DISPLAY, 0x050u /* 测试下限钳位 */);
    auto vid  = makeClient(words, &lock, &ops, X1E_MM_CLIENT_VIDEO,   X1E_MM_TAG_VIDEO);
    auto cam  = makeClient(words, &lock, &ops, X1E_MM_CLIENT_CAMERA,  X1E_MM_TAG_CAMERA);
    auto cdsp = makeClient(words, &lock, &ops, X1E_MM_CLIENT_CDSP,    X1E_MM_TAG_CDSP);

    /* 1. CDSP 占独立槽位保活 MXC=0x1C0 (hlvl=9) */
    uint32_t cdspNeed[3] = {0x1C0u, 0u, 0u};
    assert(x1e_mm_votes_update(&cdsp, (1u << X1E_MM_MXC), cdspNeed) == X1E_MM_OK);
    assert(mock.txLog.size() == 1u && mock.txLog.back().size() == 1u);
    assert(mock.txLog.back()[0].addr == 0x30010u && mock.txLog.back()[0].data == 9u);

    /* 2. Video 请求 MXC=0x180, MMCX=0x180, MM1=(x=100,y=200)；MXC 已由 CDSP 保持 9，只需发 MMCX+MM1 */
    uint32_t vidNeed[3] = {0x180u, 0x180u, X1E_MM_BCM_COMMIT | X1E_MM_BCM_VALID | (100u << 14) | 200u};
    assert(x1e_mm_votes_update(&vid, X1E_MM_ALL, vidNeed) == X1E_MM_OK);
    assert(mock.txLog.size() == 2u && mock.txLog.back().size() == 2u);
    assert(mock.txLog.back()[0].addr == 0x30020u && mock.txLog.back()[0].data == 7u);
    assert(mock.txLog.back()[1].addr == 0x30030u && x1e_mm_bcm_x(mock.txLog.back()[1].data) == 100u);
    assert(x1e_mm_bcm_y(mock.txLog.back()[1].data) == 200u);

    /* 3. Camera 加入 MM1=(x=50,y=300)，应聚合为 x=150 (sum), y=300 (max) */
    uint32_t camNeed[3] = {0x140u, 0x140u, X1E_MM_BCM_COMMIT | X1E_MM_BCM_VALID | (50u << 14) | 300u};
    assert(x1e_mm_votes_update(&cam, X1E_MM_ALL, camNeed) == X1E_MM_OK);
    assert(mock.txLog.size() == 3u && mock.txLog.back().size() == 1u);
    assert(mock.txLog.back()[0].addr == 0x30030u);
    assert(x1e_mm_bcm_x(mock.txLog.back()[0].data) == 150u && x1e_mm_bcm_y(mock.txLog.back()[0].data) == 300u);

    /* 4. Video 撤票：CDSP 仍保活 MXC=9，Camera 仍保活 MMCX=5 & MM1=(50,300) */
    uint32_t zeroNeed[3] = {0u, 0u, 0u};
    assert(x1e_mm_votes_update(&vid, X1E_MM_ALL, zeroNeed) == X1E_MM_OK);
    assert(mock.txLog.size() == 4u && mock.txLog.back().size() == 2u);
    assert(mock.txLog.back()[0].addr == 0x30020u && mock.txLog.back()[0].data == 5u);
    assert(mock.txLog.back()[1].addr == 0x30030u && x1e_mm_bcm_x(mock.txLog.back()[1].data) == 50u);

    /* 5. Camera 撤票：MMCX 必须受 Display floor 0x140 (hlvl=5) 保护不会降到 0；MM1 关闭 */
    assert(x1e_mm_votes_update(&cam, X1E_MM_ALL, zeroNeed) == X1E_MM_OK);
    assert(mock.txLog.size() == 5u && mock.txLog.back().size() == 1u);
    assert(mock.txLog.back()[0].addr == 0x30030u && mock.txLog.back()[0].data == X1E_MM_BCM_OFF);
    assert(words[x1e_mm_sent_index(X1E_MM_MMCX)] == 5u); /* MMCX 维持 SVS_L1 防黑屏 */

    /* 6. Display floor 钳位验证（传入 0x050 不得破坏已声明的 0x140，且 clamp(0x050)==0x100） */
    assert(x1e_mm_clamp_mmcx_floor(0x050u) == X1E_MM_MIN_MMCX_FLOOR);
    assert(x1e_mm_clamp_mmcx_floor(0x140u) == 0x140u);
    uint32_t dispNeed[3] = {0u, 0x100u, 0u};
    assert(x1e_mm_votes_update(&disp, (1u << X1E_MM_MMCX), dispNeed) == X1E_MM_OK);
    assert(disp.unchanged == 1u && mock.txLog.size() == 5u);

    /* 7. 发送失败必须原子回滚 need[] 与 sent[] */
    mock.failSend = true;
    assert(x1e_mm_votes_update(&vid, X1E_MM_ALL, vidNeed) == X1E_MM_ERR_SEND);
    assert(x1e_mm_need(&vid, X1E_MM_MMCX, X1E_MM_CLIENT_VIDEO) == 0u);
    assert(x1e_mm_need(&vid, X1E_MM_MM1, X1E_MM_CLIENT_VIDEO) == 0u);
    assert(words[x1e_mm_sent_index(X1E_MM_MMCX)] == 5u);
    mock.failSend = false;

    /* 8. 深睡醒后 invalidate_sent：清零 sentValid，下次即使同档也必须重新发送 */
    assert(x1e_mm_votes_invalidate_sent(words, &lock, X1E_MM_TAG_WAKE, 100u, MockRpmh::sleepFn, &mock) == X1E_MM_OK);
    assert(words[X1E_MM_WORD_SENT_VALID] == 0u && words[X1E_MM_WORD_INVALIDATIONS] == 1u);
    assert(x1e_mm_votes_update(&cdsp, (1u << X1E_MM_MXC), cdspNeed) == X1E_MM_OK);
    assert(mock.txLog.size() == 6u && mock.txLog.back()[0].addr == 0x30010u && mock.txLog.back()[0].data == 9u);

    /* 9. 锁被占用超时返回 X1E_MM_ERR_BUSY */
    lock = 0xDEADBEEFu;
    vid.bound_ms = 5u;
    assert(x1e_mm_votes_update(&vid, X1E_MM_ALL, vidNeed) == X1E_MM_ERR_BUSY);
    assert(vid.busy == 1u && mock.sleptMs == 5u);
    lock = 0u;

    std::puts("test_mm_votes: PASS");
    return 0;
}
