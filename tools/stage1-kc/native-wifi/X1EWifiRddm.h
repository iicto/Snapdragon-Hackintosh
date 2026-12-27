// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EWifiRddm.h: Pure, host-testable RDDM crash dump decoder, serial-number masker,
// exponential-backoff self-healing state machine, and MHI M3 / ASPM sleep mutual-exclusion
// arbiter for X1EWifi (WCN7850 on X1E80100).
//
// Zero IOKit / XNU dependencies so the entire policy & decoder runs under host ASan/UBSan.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace x1e_wifi_rddm {

static constexpr uint32_t kMaxSegments          = 16u;
static constexpr uint32_t kEntryBytes           = 64u;
static constexpr uint32_t kNameBytes            = 20u;
static constexpr uint32_t kMaxFiles             = 16u;
static constexpr uint32_t kHeaderWords          = 8u;
static constexpr uint32_t kHeaderLimit          = kHeaderWords + 64u * kEntryBytes;
static constexpr uint32_t kReasonBytes          = 200u;
static constexpr uint32_t kMaxStrings           = 4u;
static constexpr uint32_t kStringBytes          = 120u;
static constexpr uint32_t kMinString            = 16u;
static constexpr uint32_t kScratchBytes         = 4096u;

static constexpr uint32_t kMhiStatusSysErrBit   = (1u << 2);
static constexpr uint32_t kMhiStateSysErr       = 0xffu;
static constexpr uint32_t kBhiEeRddm            = 3u;

// Matches NW_WIFI_M3_AWAKE in include/nw_abi.h (0=AWAKE, 1=ENTERING, 2=SUSPENDED, 3=EXITING, 4=ERROR)
static constexpr uint32_t kM3StateAwake         = 0u;

static constexpr uint32_t kBackoffLevels        = 6u;
static constexpr uint64_t kBackoffMs[kBackoffLevels] = {
    1000ULL, 5000ULL, 15000ULL, 30000ULL, 60000ULL, 120000ULL,
};
static constexpr uint32_t kDefaultMaxAttempts   = 6u;
static constexpr uint32_t kMinMaxAttempts       = 1u;
static constexpr uint32_t kMaxMaxAttempts       = 16u;
static constexpr uint64_t kDefaultHealthyMs     = 120000ULL;
static constexpr uint64_t kDefaultStaUpResetMs  = 30000ULL;
static constexpr uint64_t kRecoverTimeoutMs     = 20000ULL;

struct SegmentView {
    const uint8_t *buf = nullptr;
    size_t         len = 0;
};

struct MhiHealth {
    uint32_t mhiStatus       = 0u;
    uint32_t mhiState        = 0u;
    uint32_t bhiEe           = 0u;
    uint32_t bhiErrCode      = 0u;
    uint32_t bhiErrDbg[3]    = {};
    uint32_t bhiSerial       = 0u;
    uint32_t bhieRxVecStatus = 0u;
    uint32_t devFlags        = 0u;
    bool     linkDown        = false;
};

// 断链或 BAR0 全 F 时绝不误判为 RDDM。
static inline bool isMhiGone(const MhiHealth &h)
{
    return h.linkDown || h.mhiStatus == 0xffffffffu;
}

static inline bool isMhiDead(const MhiHealth &h)
{
    if (isMhiGone(h))
        return false;
    const bool sysErr = ((h.mhiStatus & kMhiStatusSysErrBit) != 0u) ||
                        (((h.mhiStatus >> 8) & 0xffu) == kMhiStateSysErr);
    const bool rddm = (h.bhiEe == kBhiEeRddm);
    return sysErr || rddm;
}

namespace detail {

static inline uint32_t getLe32(const uint8_t *at)
{
    return static_cast<uint32_t>(at[0]) |
           (static_cast<uint32_t>(at[1]) << 8) |
           (static_cast<uint32_t>(at[2]) << 16) |
           (static_cast<uint32_t>(at[3]) << 24);
}

static inline uint64_t getLe64(const uint8_t *at)
{
    return static_cast<uint64_t>(getLe32(at)) |
           (static_cast<uint64_t>(getLe32(at + 4)) << 32);
}

static inline char toLowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

static inline bool containsCaseInsensitive(const char *text, const char *word)
{
    if (!text || !word)
        return false;
    for (const char *t = text; *t; ++t) {
        const char *a = t;
        const char *b = word;
        while (*a && *b && toLowerAscii(*a) == toLowerAscii(*b)) {
            ++a;
            ++b;
        }
        if (!*b)
            return true;
    }
    return false;
}

static inline bool isPrintable(uint8_t c)
{
    return c >= 0x20u && c < 0x7fu;
}

static inline bool extractField(const uint8_t *at, uint32_t bytes, char *out)
{
    uint32_t n = 0u;
    for (; n < bytes && at[n] != 0u; ++n) {
        if (!isPrintable(at[n])) {
            out[0] = '\0';
            return false;
        }
        out[n] = static_cast<char>(at[n]);
    }
    out[n] = '\0';
    return n > 0u;
}

static inline uint32_t cleanText(const uint8_t *at, uint32_t bytes, char *out, uint32_t room)
{
    if (!out || room == 0u)
        return 0u;
    uint32_t n = 0u;
    bool prevSpace = true;
    for (uint32_t i = 0u; i < bytes && at[i] != 0u && n + 1u < room; ++i) {
        const uint8_t c = at[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!prevSpace)
                out[n++] = ' ';
            prevSpace = true;
            continue;
        }
        out[n++] = isPrintable(c) ? static_cast<char>(c) : '.';
        prevSpace = false;
    }
    while (n > 0u && out[n - 1u] == ' ')
        --n;
    out[n] = '\0';
    return n;
}

// 强词 2 分、弱词 1 分、含 '%' 格式串强制 0 分过滤。
static inline unsigned errorScore(const char *s)
{
    if (!s)
        return 0u;
    for (const char *t = s; *t; ++t) {
        if (*t == '%')
            return 0u;
    }
    static const char *const kStrong[] = {
        "assert", "fatal", "exception", "abort", "panic", "crash", ".c:", "sfr",
    };
    static const char *const kWeak[] = {
        "error", "err_", "fault", "fail", "watchdog", "wdog", "timeout", "timed out",
    };
    for (const char *w : kStrong) {
        if (containsCaseInsensitive(s, w))
            return 2u;
    }
    for (const char *w : kWeak) {
        if (containsCaseInsensitive(s, w))
            return 1u;
    }
    return 0u;
}

static inline uint64_t totalDumpBytes(const SegmentView *segs, uint32_t segCount)
{
    uint64_t total = 0ULL;
    for (uint32_t i = 0u; i < segCount; ++i) {
        if (segs[i].buf && segs[i].len > 0u)
            total += static_cast<uint64_t>(segs[i].len);
    }
    return total;
}

static inline uint32_t readAcrossSegments(const SegmentView *segs, uint32_t segCount,
                                          uint64_t offset, uint8_t *dst, uint32_t n)
{
    if (!segs || !segCount || !dst || n == 0u)
        return 0u;
    uint64_t cursor = 0ULL;
    uint32_t copied = 0u;
    for (uint32_t s = 0u; s < segCount && copied < n; ++s) {
        const uint64_t slen = (segs[s].buf && segs[s].len > 0u)
                                  ? static_cast<uint64_t>(segs[s].len)
                                  : 0ULL;
        if (slen == 0ULL)
            continue;
        if (offset + copied < cursor + slen) {
            const uint64_t within = (offset + copied) - cursor;
            uint64_t avail = slen - within;
            uint32_t chunk = (avail < static_cast<uint64_t>(n - copied))
                                 ? static_cast<uint32_t>(avail)
                                 : (n - copied);
            memcpy(dst + copied, segs[s].buf + within, chunk);
            copied += chunk;
        }
        cursor += slen;
    }
    return copied;
}

} // namespace detail

// 对文本中出现的芯片 BHI_SERIAL_NUMBER（8 位大小写十六进制与 >=6 位十进制）全部脱敏为 '-'。
static inline void maskSerial(char *text, uint32_t serial)
{
    if (!serial || !text)
        return;
    char forms[3][12] = {};
    static const char kHexLo[] = "0123456789abcdef";
    static const char kHexHi[] = "0123456789ABCDEF";
    for (unsigned i = 0u; i < 8u; ++i) {
        forms[0][i] = kHexLo[(serial >> (28u - 4u * i)) & 0xfu];
        forms[1][i] = kHexHi[(serial >> (28u - 4u * i)) & 0xfu];
    }
    char rev[12] = {};
    unsigned digits = 0u;
    for (uint32_t v = serial; v != 0u && digits < 10u; v /= 10u)
        rev[digits++] = static_cast<char>('0' + (v % 10u));
    if (digits >= 6u) {
        for (unsigned i = 0u; i < digits; ++i)
            forms[2][i] = rev[digits - 1u - i];
    }
    for (const char *form : forms) {
        const size_t len = strlen(form);
        if (len == 0u)
            continue;
        for (char *t = text; *t; ++t) {
            size_t k = 0u;
            while (k < len && t[k] && t[k] == form[k])
                ++k;
            if (k == len) {
                for (size_t j = 0u; j < len; ++j)
                    t[j] = '-';
            }
        }
    }
}

struct RddmFile {
    uint64_t base   = 0ULL;
    uint64_t phys   = 0ULL;
    uint64_t size   = 0ULL;
    uint64_t offset = 0ULL;
    char     description[kNameBytes + 1] = {};
    char     name[kNameBytes + 1]        = {};
    bool     inDump = false;
};

struct RddmString {
    uint64_t at = 0ULL;
    char     text[kStringBytes + 1] = {};
};

struct DecodeReport {
    uint32_t   word0            = 0u;
    uint32_t   word1            = 0u;
    uint32_t   version          = 0u;
    uint32_t   headerBytes      = 0u;
    uint32_t   entries          = 0u;
    uint32_t   files            = 0u;
    bool       header           = false;
    bool       sizeFirst        = false;
    RddmFile   file[kMaxFiles];
    int        reasonFile       = -1;
    char       reason[kReasonBytes + 1] = {};
    uint32_t   strings          = 0u;
    uint32_t   candidates       = 0u;
    RddmString string[kMaxStrings];
    uint32_t   segmentsTotal    = 0u;
    uint32_t   segmentsWithData = 0u;
    uint64_t   dataEnd          = 0ULL;
    const char *why             = nullptr;
};

// 解析多段 RDDM 转储；调用方提供堆上的 scratch (kScratchBytes) 与 out，绝不占内核栈。
static inline void decodeDump(const SegmentView *segs, uint32_t segCount,
                              uint8_t *scratch, uint32_t serial, DecodeReport &out)
{
    using namespace detail;
    memset(&out, 0, sizeof(out));
    out.reasonFile = -1;
    if (segCount > kMaxSegments)
        segCount = kMaxSegments;
    out.segmentsTotal = segCount;
    if (!segs || segCount == 0u || !scratch) {
        out.why = "no dump segments";
        return;
    }

    const uint64_t total = totalDumpBytes(segs, segCount);
    if (total == 0ULL) {
        out.why = "empty dump";
        return;
    }

    // 1. 扫描各段统计含数据段数及 dataEnd
    uint64_t segBase = 0ULL;
    for (uint32_t s = 0u; s < segCount; ++s) {
        if (!segs[s].buf || segs[s].len == 0u)
            continue;
        bool any = false;
        const size_t slen = segs[s].len;
        for (size_t off = 0u; off < slen; off += kScratchBytes) {
            const size_t n = (slen - off < kScratchBytes) ? (slen - off) : kScratchBytes;
            memcpy(scratch, segs[s].buf + off, n);
            for (size_t i = n; i-- > 0u;) {
                if (scratch[i] != 0u) {
                    any = true;
                    out.dataEnd = segBase + static_cast<uint64_t>(off + i + 1u);
                    break;
                }
            }
        }
        if (any)
            out.segmentsWithData++;
        segBase += static_cast<uint64_t>(slen);
    }
    if (out.dataEnd == 0ULL) {
        out.why = "all-zero dump";
        return;
    }

    // 2. 解析 64B 表头（兼容 {version, headerBytes} 与 {headerBytes, version}）
    const uint32_t headCap = (kScratchBytes < kHeaderLimit) ? kScratchBytes : kHeaderLimit;
    const uint32_t head = readAcrossSegments(segs, segCount, 0ULL, scratch, headCap);
    out.word0 = (head >= 8u) ? getLe32(scratch) : 0u;
    out.word1 = (head >= 8u) ? getLe32(scratch + 4) : 0u;

    auto sizeOk = [&](uint32_t h) -> bool {
        return h >= kHeaderWords + kEntryBytes && h <= kHeaderLimit && h <= head &&
               ((h - kHeaderWords) % kEntryBytes) == 0u;
    };
    if (sizeOk(out.word1)) {
        out.version = out.word0;
        out.headerBytes = out.word1;
    } else if (sizeOk(out.word0)) {
        out.version = out.word1;
        out.headerBytes = out.word0;
        out.sizeFirst = true;
    }

    if (out.headerBytes != 0u) {
        out.entries = (out.headerBytes - kHeaderWords) / kEntryBytes;
        uint64_t offset = out.headerBytes;
        uint32_t named = 0u;
        for (uint32_t i = 0u; i < out.entries && out.files < kMaxFiles; ++i) {
            const uint8_t *e = scratch + kHeaderWords + i * kEntryBytes;
            RddmFile &f = out.file[out.files++];
            f.base = getLe64(e);
            f.phys = getLe64(e + 8);
            f.size = getLe64(e + 16);
            f.offset = offset;
            f.inDump = (f.size <= total) && (offset <= total - f.size);
            (void)extractField(e + 24, kNameBytes, f.description);
            if (extractField(e + 44, kNameBytes, f.name))
                ++named;
            maskSerial(f.description, serial);
            maskSerial(f.name, serial);
            // 防超大 size 整数溢出：若超出 total 则将后续 offset 钳位到 total+1
            offset = (f.size > total || offset > total - f.size) ? (total + 1ULL) : (offset + f.size);
        }
        if (named > 0u) {
            out.header = true;
        } else {
            out.why = "header entries have no filenames";
            out.files = 0u;
        }
    } else {
        out.why = "unrecognized header words";
    }

    // 3. 优先跨段提取名称含 "sfr" 的区段作为固件死因
    if (out.header) {
        for (uint32_t i = 0u; i < out.files; ++i) {
            if (containsCaseInsensitive(out.file[i].name, "sfr") && out.file[i].offset < total) {
                out.reasonFile = static_cast<int>(i);
                const uint32_t want = (out.file[i].size < kReasonBytes)
                                          ? static_cast<uint32_t>(out.file[i].size)
                                          : kReasonBytes;
                const uint32_t got = readAcrossSegments(segs, segCount, out.file[i].offset, scratch, want);
                cleanText(scratch, got, out.reason, sizeof(out.reason));
                maskSerial(out.reason, serial);
                break;
            }
        }
    }
    if (out.reason[0] != '\0')
        return;

    // 4. 无 SFR 时回退扫描第 0 段错误关键词（强词优先于弱词，过滤 '%' 格式串）
    if (!segs[0].buf || segs[0].len == 0u)
        return;
    RddmString weak[kMaxStrings];
    uint32_t weakCount = 0u;
    char run[kStringBytes + 1] = {};
    uint32_t runLength = 0u;
    uint32_t runKept = 0u;
    uint64_t runAt = 0ULL;

    auto finishRun = [&]() {
        if (runLength >= kMinString) {
            run[runKept] = '\0';
            const unsigned score = errorScore(run);
            if (score > 0u)
                out.candidates++;
            RddmString *slot = nullptr;
            if (score == 2u && out.strings < kMaxStrings)
                slot = &out.string[out.strings++];
            else if (score == 1u && weakCount < kMaxStrings)
                slot = &weak[weakCount++];
            if (slot) {
                slot->at = runAt;
                cleanText(reinterpret_cast<const uint8_t *>(run), runKept, slot->text, sizeof(slot->text));
                maskSerial(slot->text, serial);
            }
        }
        runLength = 0u;
        runKept = 0u;
    };

    const size_t from = (out.header && out.headerBytes < segs[0].len)
                            ? static_cast<size_t>(out.headerBytes)
                            : 0u;
    const size_t seg0Len = segs[0].len;
    for (size_t off = from; off < seg0Len; off += kScratchBytes) {
        const size_t n = (seg0Len - off < kScratchBytes) ? (seg0Len - off) : kScratchBytes;
        memcpy(scratch, segs[0].buf + off, n);
        for (size_t i = 0u; i < n; ++i) {
            if (isPrintable(scratch[i])) {
                if (runLength == 0u)
                    runAt = static_cast<uint64_t>(off + i);
                if (runKept < kStringBytes)
                    run[runKept++] = static_cast<char>(scratch[i]);
                ++runLength;
            } else {
                finishRun();
            }
        }
    }
    finishRun();
    for (uint32_t i = 0u; i < weakCount && out.strings < kMaxStrings; ++i)
        out.string[out.strings++] = weak[i];
}

// =========================================================================
// 退避自愈状态机 + MHI M3 / PCIe4 ASPM 严格互斥裁决
// =========================================================================

enum class State : uint32_t {
    Idle         = 0u,
    Dumping      = 1u,
    BackoffWait  = 2u,
    Recovering   = 3u,
    HealthyWatch = 4u,
    Capped       = 5u,
};

static inline const char *stateName(State st)
{
    switch (st) {
    case State::Idle:         return "IDLE";
    case State::Dumping:      return "DUMPING";
    case State::BackoffWait:  return "BACKOFF";
    case State::Recovering:   return "RECOVERING";
    case State::HealthyWatch: return "HEALTHY_WATCH";
    case State::Capped:       return "CAPPED";
    }
    return "UNKNOWN";
}

// 铁律 1：M3 过渡/休眠、ASPM 激活、worker 停放或链路断开时严禁读 BAR0 或推进恢复。
static inline bool shouldAllowMhiHealthCheck(uint32_t m3State, bool wifiSuspended,
                                             bool parkRequested, bool aspmActive,
                                             bool linkActive)
{
    return (m3State == kM3StateAwake) && !wifiSuspended && !parkRequested &&
           !aspmActive && linkActive;
}

static inline bool shouldRunRecoveryStep(uint32_t m3State, bool wifiSuspended,
                                         bool parkRequested, bool aspmActive,
                                         bool linkActive)
{
    return shouldAllowMhiHealthCheck(m3State, wifiSuspended, parkRequested, aspmActive, linkActive);
}

// 铁律 2 & 3：正常态（Idle / HealthyWatch）绝不阻拦 MHI M3 + ASPM 快醒；
// 带病态（Dumping / BackoffWait / Recovering / Capped）显式跳过 M3 与 ASPM，防止 2.5s 阻塞误取消整机睡眠。
static inline bool rddmBlocksM3(State st)
{
    return st == State::Dumping || st == State::BackoffWait ||
           st == State::Recovering || st == State::Capped;
}

static inline bool shouldWaitBeforeSleepPark(State st)
{
    return st == State::Dumping || st == State::Recovering;
}

// 铁律 4：M3 退出后未能回到 M0 且寄存器已报 SYS_ERR/RDDM，立即交由 B6 状态机冷恢复。
static inline bool shouldRecoverAfterM3WakeFailure(bool m3ExitedToM0, const MhiHealth &h)
{
    return !m3ExitedToM0 && isMhiDead(h);
}

static inline uint64_t backoffDelayForAttempt(uint32_t attemptIndex)
{
    if (attemptIndex >= kBackoffLevels)
        return kBackoffMs[kBackoffLevels - 1u];
    return kBackoffMs[attemptIndex];
}

enum class TickAction : uint32_t {
    None              = 0u,
    Recovered         = 1u,
    AbortStuckPowerUp = 2u,
    HealthyReset      = 3u,
};

struct RecoveryMachine {
    bool     enabled            = true;
    uint32_t maxAttempts        = kDefaultMaxAttempts;
    uint64_t healthyResetMs     = kDefaultHealthyMs;
    uint64_t staUpResetMs       = kDefaultStaUpResetMs;
    uint64_t recoverTimeoutMs   = kRecoverTimeoutMs;

    State    state              = State::Idle;
    uint32_t crashes            = 0u;
    uint32_t recOk              = 0u;
    uint32_t recFail            = 0u;
    uint32_t consecAttempts     = 0u;
    uint64_t nextRetryMs        = 0ULL;
    uint64_t lastBackoffMs      = 0ULL;
    uint64_t remainingBackoffMs = 0ULL;
    uint64_t recoverStartedMs   = 0ULL;
    uint64_t recoveredAtMs      = 0ULL;
    uint64_t staUpSinceMs       = 0ULL;
    bool     sleepFrozen        = false;

    void configure(bool enableRecover, uint32_t maxAtt, uint32_t healthySec)
    {
        enabled = enableRecover;
        if (maxAtt < kMinMaxAttempts) maxAtt = kMinMaxAttempts;
        if (maxAtt > kMaxMaxAttempts) maxAtt = kMaxMaxAttempts;
        maxAttempts = maxAtt;
        if (healthySec < 10u) healthySec = 10u;
        if (healthySec > 3600u) healthySec = 3600u;
        healthyResetMs = static_cast<uint64_t>(healthySec) * 1000ULL;
        staUpResetMs = (healthyResetMs < kDefaultStaUpResetMs) ? healthyResetMs : kDefaultStaUpResetMs;
    }

    // Phase 1：收到崩溃取证。保留 HealthyWatch 中尚未归零的 consecAttempts，防闪崩锁在 1 s。
    void onCrashDump(uint64_t /*nowMs*/)
    {
        crashes++;
        recoveredAtMs = 0ULL;
        staUpSinceMs = 0ULL;
        sleepFrozen = false;
        state = State::Dumping;
    }

    // Phase 1 断电完成后的统一调度裁决：返回 true 表示排入 BackoffWait，false 表示进入 Capped。
    bool scheduleNextBackoff(uint64_t nowMs)
    {
        if (!enabled || consecAttempts >= maxAttempts) {
            state = State::Capped;
            nextRetryMs = 0ULL;
            lastBackoffMs = 0ULL;
            remainingBackoffMs = 0ULL;
            return false;
        }
        const uint64_t delay = backoffDelayForAttempt(consecAttempts);
        consecAttempts++;
        lastBackoffMs = delay;
        remainingBackoffMs = delay;
        nextRetryMs = nowMs + delay;
        state = State::BackoffWait;
        return true;
    }

    bool onPowerDownDeferred(uint64_t nowMs)
    {
        return scheduleNextBackoff(nowMs);
    }

    bool shouldStartPowerUp(uint64_t nowMs, bool gateAllowed) const
    {
        return gateAllowed && enabled && !sleepFrozen &&
               state == State::BackoffWait && nowMs >= nextRetryMs;
    }

    uint64_t remainingWaitMs(uint64_t nowMs) const
    {
        if (state != State::BackoffWait || sleepFrozen)
            return 0ULL;
        return (nextRetryMs > nowMs) ? (nextRetryMs - nowMs) : 0ULL;
    }

    void onPowerUpBegin(uint64_t nowMs)
    {
        state = State::Recovering;
        recoverStartedMs = nowMs;
        remainingBackoffMs = 0ULL;
    }

    // ath12k_hif_power_up 立即返回结果：非 0 立刻记失败并进入下一档退避或 Capped。
    bool onPowerUpImmediateResult(int rc, uint64_t nowMs)
    {
        if (rc == 0)
            return true;
        recFail++;
        return scheduleNextBackoff(nowMs);
    }

    TickAction tick(uint64_t nowMs, bool crashFlushActive, bool staUp)
    {
        if (state == State::Recovering) {
            if (!crashFlushActive) {
                recOk++;
                recoveredAtMs = nowMs;
                staUpSinceMs = staUp ? nowMs : 0ULL;
                state = State::HealthyWatch;
                return TickAction::Recovered;
            }
            if (nowMs >= recoverStartedMs + recoverTimeoutMs) {
                recFail++;
                (void)scheduleNextBackoff(nowMs);
                return TickAction::AbortStuckPowerUp;
            }
            return TickAction::None;
        }
        if (state == State::HealthyWatch) {
            if (staUp) {
                if (staUpSinceMs == 0ULL)
                    staUpSinceMs = nowMs;
            } else {
                staUpSinceMs = 0ULL;
            }
            const bool elapsedHealthy = (nowMs >= recoveredAtMs) &&
                                        (nowMs - recoveredAtMs >= healthyResetMs);
            const bool elapsedStaUp = staUp && (staUpSinceMs != 0ULL) &&
                                      (nowMs >= staUpSinceMs) &&
                                      (nowMs - staUpSinceMs >= staUpResetMs);
            if (elapsedHealthy || elapsedStaUp) {
                consecAttempts = 0u;
                recoveredAtMs = 0ULL;
                staUpSinceMs = 0ULL;
                lastBackoffMs = 0ULL;
                state = State::Idle;
                return TickAction::HealthyReset;
            }
        }
        return TickAction::None;
    }

    // 带病入睡时冻结倒计时，避免睡眠耗时直接消耗退避窗口。
    void onSystemSleepFreeze(uint64_t nowMs)
    {
        if (state == State::BackoffWait) {
            remainingBackoffMs = (nextRetryMs > nowMs) ? (nextRetryMs - nowMs) : 0ULL;
            sleepFrozen = true;
        } else if (state == State::Capped) {
            sleepFrozen = true;
        }
    }

    // 唤醒是全新开始：清零连续计数与熔断，允许立刻重新冷恢复。
    bool onSystemWakeReset(uint64_t nowMs)
    {
        const bool wasBlocked = (state == State::BackoffWait || state == State::Capped);
        sleepFrozen = false;
        if (!wasBlocked)
            return false;
        consecAttempts = 0u;
        remainingBackoffMs = 0ULL;
        lastBackoffMs = 0ULL;
        if (enabled) {
            state = State::BackoffWait;
            nextRetryMs = nowMs;
            return true;
        }
        return false;
    }

    // 用户手动打开 Wi-Fi（X1E_POWER_TURN_ON）解除熔断并立即触发恢复。
    bool onUserPowerOnReset(uint64_t nowMs)
    {
        if (state != State::Capped && state != State::BackoffWait)
            return false;
        sleepFrozen = false;
        consecAttempts = 0u;
        remainingBackoffMs = 0ULL;
        lastBackoffMs = 0ULL;
        if (enabled) {
            state = State::BackoffWait;
            nextRetryMs = nowMs;
            return true;
        }
        return false;
    }

    uint64_t healthyElapsedMs(uint64_t nowMs) const
    {
        if (state != State::HealthyWatch || nowMs < recoveredAtMs)
            return 0ULL;
        return nowMs - recoveredAtMs;
    }
};

} // namespace x1e_wifi_rddm
