// SPDX-License-Identifier: MIT
// Clean-room ARM SCMI Performance Protocol (0x13) over Qualcomm X1E80100 CPUCP Mailbox.
// Hardware addresses verified from live X1E80100 Linux device tree:
//   cpucp_mbox rx_base = 0x17430000 (0x10000), tx_base = 0x18830000 (0x10000)
//   scmi tx_shmem      = 0x18b4e000 (0x200)
//   TX channel 0 doorbell = tx_base + 0x100 + 0*8 + 0x4 = 0x18830104
//   3 CPU performance domains: 0 (CPUs 0-3), 1 (CPUs 4-7), 2 (CPUs 8-11)
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace x1e_cpufreq {

static constexpr uint64_t kCpucpRxPhys     = 0x17430000ULL;
static constexpr uint64_t kCpucpTxPhys     = 0x18830000ULL;
static constexpr uint64_t kCpucpMboxSize   = 0x00010000ULL;
static constexpr uint64_t kScmiShmemPhys   = 0x18b4e000ULL;
static constexpr uint64_t kScmiShmemSize   = 0x00001000ULL;

static constexpr uint32_t kTxMboxCmd0Off   = 0x104u; // 0x100 + chan(0)*8 + 0x4
static constexpr uint32_t kRxMboxStatOff   = 0x4400u;
static constexpr uint32_t kRxMboxClearOff  = 0x4800u;

// ARM SCMI Shared Memory layout (polling mode, flags=0, 0x200 B window -> 121 payload words)
struct ScmiShmem {
    volatile uint32_t reserved;
    volatile uint32_t channel_status; // bit 0: CHANNEL_FREE, bit 1: CHANNEL_ERROR
    volatile uint32_t reserved1[2];
    volatile uint32_t flags;          // bit 0: INTR_ENABLED (0 = polling)
    volatile uint32_t length;         // 4 (header) + payload bytes
    volatile uint32_t msg_header;
    volatile uint32_t msg_payload[121];
};

static constexpr uint32_t kChanFree          = (1u << 0);
static constexpr uint32_t kChanError         = (1u << 1);

static constexpr uint8_t  kProtoPerf         = 0x13u;
static constexpr uint8_t  kMsgVersion        = 0x00u;
static constexpr uint8_t  kMsgDomAttrs       = 0x03u;
static constexpr uint8_t  kMsgDescLevels     = 0x04u; // ARM DEN0056 PERFORMANCE_DESCRIBE_LEVELS
static constexpr uint8_t  kMsgLimitsSet      = 0x05u; // ARM DEN0056 PERFORMANCE_LIMITS_SET
static constexpr uint8_t  kMsgLevelSet       = 0x07u;
static constexpr uint8_t  kMsgLevelGet       = 0x08u;

static constexpr uint32_t kDomLevelIndexing  = (1u << 25); // SCMI Perf v4.0 level_index_mode
static constexpr uint32_t kMaxRxWords        = 120u;
static constexpr uint32_t kNumDomains        = 3u;

struct XferResult {
    int rc;             // 0 = OK, negative = transport error, >0 = SCMI error (negated)
    int32_t scmiStatus; // 0 = SCMI_SUCCESS
    uint32_t rxWords;   // payload words excluding status
    uint32_t rx[kMaxRxWords];
};

static inline uint32_t perfLevelStrideWords(uint32_t perfVer, uint32_t numRet, uint32_t rxWords)
{
    if (perfVer >= 0x40000u)
        return 5u; // SCMI Perf v4.0: value, power_cost, attributes, indicative_freq_khz, level_index
    if (perfVer != 0u)
        return 3u; // SCMI Perf v1..v3: value, power_cost, attributes
    if (numRet > 0u && rxWords > 1u && ((rxWords - 1u) / numRet) >= 5u)
        return 5u;
    return 3u;
}

static inline uint32_t parseDescribeLevels(uint32_t perfVer, bool levelIndexing,
                                           const uint32_t *rx, uint32_t rxWords,
                                           uint32_t *outLevels, uint32_t *outIndicativeKhz,
                                           uint32_t maxOut, uint32_t *outNumRet,
                                           uint32_t *outNumRem)
{
    if (outNumRet) *outNumRet = 0u;
    if (outNumRem) *outNumRem = 0u;
    if (!rx || rxWords < 1u)
        return 0u;
    const uint32_t numRet = rx[0] & 0xFFFu;
    const uint32_t numRem = (rx[0] >> 16) & 0xFFFFu;
    if (outNumRet) *outNumRet = numRet;
    if (outNumRem) *outNumRem = numRem;
    if (numRet == 0u)
        return 0u;

    const uint32_t stride = perfLevelStrideWords(perfVer, numRet, rxWords);
    uint32_t parsed = 0u;
    for (uint32_t j = 0u; j < numRet && parsed < maxOut; ++j) {
        const uint32_t base = 1u + j * stride;
        if (base + stride > rxWords)
            break;
        const uint32_t levelKey = (stride == 5u && levelIndexing) ? rx[base + 4u] : rx[base + 0u];
        const uint32_t indKhz   = (stride == 5u) ? rx[base + 3u] : 0u;
        if (outLevels)        outLevels[parsed]        = levelKey;
        if (outIndicativeKhz) outIndicativeKhz[parsed] = indKhz;
        ++parsed;
    }
    return parsed;
}

static inline uint32_t makeHeader(uint8_t proto, uint8_t msgId, uint16_t token)
{
    return ((uint32_t)msgId & 0xFFu)
         | (((uint32_t)proto & 0xFFu) << 10)
         | (((uint32_t)token & 0x3FFu) << 18);
}

static inline void scmiDsbSy()
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void scmiDmbSy()
{
#if defined(__aarch64__)
    __asm__ volatile("dmb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void scmiXferInto(volatile uint8_t *txBase, volatile uint8_t *shmemBase,
                                uint8_t proto, uint8_t msgId,
                                const uint32_t *txWords, uint32_t txCount,
                                uint16_t token, void (*delayUs)(uint32_t),
                                XferResult &r)
{
    r.rc = -1;
    r.scmiStatus = 0;
    r.rxWords = 0u;
    if (!txBase || !shmemBase || txCount > 48u)
        return;

    volatile ScmiShmem *shm = reinterpret_cast<volatile ScmiShmem *>(shmemBase);

    // 1. Wait for channel free (up to 5 ms)
    bool freeOk = false;
    for (int i = 0; i < 500; ++i) {
        if (shm->channel_status & kChanFree) {
            freeOk = true;
            break;
        }
        delayUs(10);
    }
    if (!freeOk) {
        r.rc = -2; // channel busy timeout
        return;
    }

    // 2. Populate SCMI shared memory in polling mode (flags = 0)
    const uint32_t expectedHdr = makeHeader(proto, msgId, token);
    shm->channel_status = 0u;
    shm->flags = 0u;
    shm->length = 4u + txCount * 4u;
    shm->msg_header = expectedHdr;
    for (uint32_t i = 0; i < txCount; ++i) {
        shm->msg_payload[i] = txWords[i];
    }
    scmiDsbSy();

    // 3. Ring CPUCP TX channel 0 doorbell
    *reinterpret_cast<volatile uint32_t *>(txBase + kTxMboxCmd0Off) = 0u;
    scmiDsbSy();

    // 4. Poll for completion (CHANNEL_FREE set by CPUCP, up to 10 ms)
    bool doneOk = false;
    for (int i = 0; i < 1000; ++i) {
        uint32_t st = shm->channel_status;
        if (st & kChanFree) {
            doneOk = true;
            if (st & kChanError) {
                r.rc = -4;
                return;
            }
            break;
        }
        delayUs(10);
    }
    if (!doneOk) {
        r.rc = -3; // response timeout
        return;
    }

    scmiDmbSy();
    if ((shm->msg_header & 0x0FFFFFFFu) != (expectedHdr & 0x0FFFFFFFu)) {
        r.rc = -7; // stale or mismatched SCMI header
        return;
    }
    uint32_t len = shm->length;
    if (len < 8u) {
        r.rc = -5;
        return;
    }
    if (len > 0x200u) {
        r.rc = -7; // response length exceeds 0x200 shmem window
        return;
    }
    r.scmiStatus = static_cast<int32_t>(shm->msg_payload[0]);
    uint32_t dataBytes = len - 8u;
    uint32_t words = (dataBytes + 3u) / 4u;
    if (words > kMaxRxWords) words = kMaxRxWords;
    r.rxWords = words;
    for (uint32_t i = 0; i < words; ++i) {
        r.rx[i] = shm->msg_payload[1u + i];
    }
    r.rc = (r.scmiStatus == 0) ? 0 : -6;
}

static inline XferResult scmiXfer(volatile uint8_t *txBase, volatile uint8_t *shmemBase,
                                  uint8_t proto, uint8_t msgId,
                                  const uint32_t *txWords, uint32_t txCount,
                                  uint16_t token, void (*delayUs)(uint32_t))
{
    XferResult r = {};
    scmiXferInto(txBase, shmemBase, proto, msgId, txWords, txCount, token, delayUs, r);
    return r;
}

static inline int perfGetLevel(volatile uint8_t *txBase, volatile uint8_t *shmemBase,
                               uint32_t domain, uint32_t *outLevel, uint16_t token,
                               void (*delayUs)(uint32_t))
{
    uint32_t req[1] = { domain };
    auto r = scmiXfer(txBase, shmemBase, kProtoPerf, kMsgLevelGet, req, 1, token, delayUs);
    if (r.rc == 0 && r.rxWords >= 1u && outLevel)
        *outLevel = r.rx[0];
    return r.rc;
}

static inline int perfSetLevel(volatile uint8_t *txBase, volatile uint8_t *shmemBase,
                               uint32_t domain, uint32_t level, uint16_t token,
                               void (*delayUs)(uint32_t))
{
    uint32_t req[2] = { domain, level };
    auto r = scmiXfer(txBase, shmemBase, kProtoPerf, kMsgLevelSet, req, 2, token, delayUs);
    return r.rc;
}

struct TickReentryGuard {
    volatile uint32_t running = 0u;
    volatile uint32_t repend  = 0u;

    void reset()
    {
        __atomic_store_n(&repend, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&running, 0u, __ATOMIC_SEQ_CST);
    }

    bool tryEnter()
    {
        if (__atomic_exchange_n(&running, 1u, __ATOMIC_SEQ_CST) != 0u) {
            __atomic_store_n(&repend, 1u, __ATOMIC_SEQ_CST);
            if (__atomic_exchange_n(&running, 1u, __ATOMIC_SEQ_CST) != 0u)
                return false;
        }
        __atomic_store_n(&repend, 0u, __ATOMIC_SEQ_CST);
        return true;
    }

    bool leaveAndShouldRepend()
    {
        __atomic_store_n(&running, 0u, __ATOMIC_SEQ_CST);
        return __atomic_exchange_n(&repend, 0u, __ATOMIC_SEQ_CST) != 0u;
    }
};

} // namespace x1e_cpufreq
