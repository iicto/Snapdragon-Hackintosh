// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for X1EWifiRddm (RDDM multi-segment decode, serial masking,
// exponential backoff + cap + healthy reset, MHI M3 / ASPM sleep mutual exclusion).
#include "X1EWifiRddm.h"
#include "X1EWifiSleepMask.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace x1e_wifi_rddm;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

static void putLe32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

static void putLe64(uint8_t *p, uint64_t v)
{
    putLe32(p, static_cast<uint32_t>(v));
    putLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

static void writeEntry(uint8_t *e, uint64_t base, uint64_t phys, uint64_t size,
                       const char *desc, const char *name)
{
    std::memset(e, 0, kEntryBytes);
    putLe64(e + 0, base);
    putLe64(e + 8, phys);
    putLe64(e + 16, size);
    if (desc) std::strncpy(reinterpret_cast<char *>(e + 24), desc, kNameBytes);
    if (name) std::strncpy(reinterpret_cast<char *>(e + 44), name, kNameBytes);
}

static void testDecodeSfrCrossSegmentAndMask()
{
    constexpr size_t kSegLen = 512u * 1024u;
    std::vector<uint8_t> seg0(kSegLen, 0u);
    std::vector<uint8_t> seg1(kSegLen, 0u);
    std::vector<uint8_t> scratch(kScratchBytes, 0u);

    // 2 个文件：文件 0 占到距离 seg0 末尾仅 12 字节，Q6-SFR.bin 跨越 seg0 -> seg1 边界
    const uint32_t hdrBytes = kHeaderWords + 2u * kEntryBytes; // 136
    const uint64_t file0Size = kSegLen - hdrBytes - 12u;
    const uint32_t serial = 0x1a2b3c4du; // decimal 439041101 (>= 6 digits)
    const char *sfrText =
        "fatal crash sn=1a2b3c4d upper=1A2B3C4D dec=439041101 at wlan_mac.c:421\n"
        "extra line with spaces   and tail";
    const size_t sfrLen = std::strlen(sfrText) + 1u;

    putLe32(seg0.data() + 0, 1u);       // version
    putLe32(seg0.data() + 4, hdrBytes); // headerBytes
    writeEntry(seg0.data() + 8, 0x1000, 0x2000, file0Size, "RAM", "Q6-RAM.bin");
    writeEntry(seg0.data() + 8 + 64, 0x3000, 0x4000, sfrLen, "SFR 1a2b3c4d", "Q6-SFR.bin");

    // 把 sfrText 写入跨段边界（前 12 字节在 seg0 尾部，剩余在 seg1 开头）
    std::memcpy(seg0.data() + kSegLen - 12u, sfrText, 12u);
    std::memcpy(seg1.data(), sfrText + 12u, sfrLen - 12u);

    SegmentView segs[2] = { {seg0.data(), seg0.size()}, {seg1.data(), seg1.size()} };
    DecodeReport rep;
    decodeDump(segs, 2u, scratch.data(), serial, rep);

    CHECK(rep.header);
    CHECK(!rep.sizeFirst);
    CHECK(rep.version == 1u);
    CHECK(rep.headerBytes == hdrBytes);
    CHECK(rep.files == 2u);
    CHECK(rep.segmentsWithData == 2u);
    CHECK(rep.reasonFile == 1);
    CHECK(std::strstr(rep.file[1].description, "--------") != nullptr);
    CHECK(std::strstr(rep.reason, "1a2b3c4d") == nullptr);
    CHECK(std::strstr(rep.reason, "1A2B3C4D") == nullptr);
    CHECK(std::strstr(rep.reason, "439041101") == nullptr);
    CHECK(std::strstr(rep.reason, "wlan_mac.c:421") != nullptr);
    CHECK(std::strstr(rep.reason, "sn=-------- upper=-------- dec=---------") != nullptr);

    // 反转表头 {headerBytes, version} + 超过 200 字符截断检查
    putLe32(seg0.data() + 0, hdrBytes);
    putLe32(seg0.data() + 4, 2u);
    std::string longSfr(260u, 'A');
    std::memcpy(seg0.data() + kSegLen - 12u, longSfr.data(), 12u);
    std::memcpy(seg1.data(), longSfr.data() + 12u, longSfr.size() - 12u);
    writeEntry(seg0.data() + 8 + 64, 0x3000, 0x4000, longSfr.size(), "SFR", "Q6-SFR.bin");
    decodeDump(segs, 2u, scratch.data(), 0u, rep);
    CHECK(rep.header);
    CHECK(rep.sizeFirst);
    CHECK(rep.version == 2u);
    CHECK(std::strlen(rep.reason) == kReasonBytes);
}

static void testDecodeFallbackErrorsAndEdgeCases()
{
    std::vector<uint8_t> seg0(8192u, 0u);
    std::vector<uint8_t> scratch(kScratchBytes, 0u);
    SegmentView segs[1] = { {seg0.data(), seg0.size()} };
    DecodeReport rep;

    // 1. 全零转储
    decodeDump(segs, 1u, scratch.data(), 0x12345678u, rep);
    CHECK(!rep.header);
    CHECK(rep.dataEnd == 0ULL);
    CHECK(rep.segmentsWithData == 0u);

    // 2. 无表头、无 SFR，验证强词优先于弱词且 '%' 格式串被 100% 过滤
    const char *fmtStr = "fatal assert failed at %s:%d code=%u";
    const char *weak1 = "watchdog timeout expired on core 0";
    const char *strong1 = "assert in wal_peer.c:889 sn=12345678";
    const char *weak2 = "err_queue_full dropped frame";
    std::memcpy(seg0.data() + 64u, fmtStr, std::strlen(fmtStr));
    std::memcpy(seg0.data() + 200u, weak1, std::strlen(weak1));
    std::memcpy(seg0.data() + 400u, strong1, std::strlen(strong1));
    std::memcpy(seg0.data() + 600u, weak2, std::strlen(weak2));

    decodeDump(segs, 1u, scratch.data(), 0x12345678u, rep);
    CHECK(!rep.header);
    CHECK(rep.reason[0] == '\0');
    CHECK(rep.strings == 3u);
    // 强词必须排在第 0 条
    CHECK(std::strstr(rep.string[0].text, "wal_peer.c:889") != nullptr);
    CHECK(std::strstr(rep.string[0].text, "12345678") == nullptr);
    CHECK(std::strstr(rep.string[0].text, "--------") != nullptr);
    // 格式串绝不可出现
    for (uint32_t i = 0u; i < rep.strings; ++i)
        CHECK(std::strchr(rep.string[i].text, '%') == nullptr);

    // 3. 畸形表头：无文件名与超大 size 防整数溢出
    std::fill(seg0.begin(), seg0.end(), 0u);
    putLe32(seg0.data() + 0, 1u);
    putLe32(seg0.data() + 4, kHeaderWords + 2u * kEntryBytes);
    writeEntry(seg0.data() + 8, 0, 0, UINT64_MAX - 10ULL, "HUGE", "huge.bin");
    writeEntry(seg0.data() + 8 + 64, 0, 0, 100ULL, "NEXT", "Q6-SFR.bin");
    decodeDump(segs, 1u, scratch.data(), 0u, rep);
    CHECK(rep.header);
    CHECK(!rep.file[0].inDump);
    CHECK(!rep.file[1].inDump);
    CHECK(rep.reasonFile == -1);

    // 无文件名表头必须被拒
    std::fill(seg0.begin(), seg0.end(), 0u);
    putLe32(seg0.data() + 0, 1u);
    putLe32(seg0.data() + 4, kHeaderWords + kEntryBytes);
    writeEntry(seg0.data() + 8, 0, 0, 64, "DESC", "");
    decodeDump(segs, 1u, scratch.data(), 0u, rep);
    CHECK(!rep.header);
    CHECK(rep.files == 0u);
}

static void testBackoffCapHealthyResetAndWake()
{
    RecoveryMachine m;
    m.configure(true, 6u, 120u);

    uint64_t t = 10000ULL;
    const uint64_t expected[6] = {1000ULL, 5000ULL, 15000ULL, 30000ULL, 60000ULL, 120000ULL};

    // 第 1 次崩溃 -> Phase 1 断电 -> 进入第 0 档 1s 退避
    m.onCrashDump(t);
    CHECK(m.state == State::Dumping);
    CHECK(m.onPowerDownDeferred(t));
    CHECK(m.state == State::BackoffWait);
    CHECK(m.consecAttempts == 1u);
    CHECK(m.lastBackoffMs == expected[0]);
    CHECK(!m.shouldStartPowerUp(t + expected[0] - 1ULL, true));
    CHECK(m.shouldStartPowerUp(t + expected[0], true));

    // 连续 5 次 power_up 立即失败 -> 精确走完 5/15/30/60/120 s，第 6 次失败后触发 Capped
    for (uint32_t i = 1u; i < 6u; ++i) {
        t = m.nextRetryMs;
        CHECK(m.shouldStartPowerUp(t, true));
        m.onPowerUpBegin(t);
        CHECK(m.state == State::Recovering);
        CHECK(m.onPowerUpImmediateResult(-5, t));
        CHECK(m.state == State::BackoffWait);
        CHECK(m.consecAttempts == i + 1u);
        CHECK(m.lastBackoffMs == expected[i]);
    }
    // 第 6 次执行也失败 -> 进入 Capped 熔断
    t = m.nextRetryMs;
    m.onPowerUpBegin(t);
    CHECK(!m.onPowerUpImmediateResult(-5, t));
    CHECK(m.state == State::Capped);
    CHECK(m.recFail == 6u);
    CHECK(!m.shouldStartPowerUp(t + 999999ULL, true));

    // 用户重开 Wi-Fi 解除熔断并归零计数
    t += 5000ULL;
    CHECK(m.onUserPowerOnReset(t));
    CHECK(m.state == State::BackoffWait);
    CHECK(m.consecAttempts == 0u);
    CHECK(m.shouldStartPowerUp(t, true));

    // 本次上电成功，但 QMI FW_READY 卡死 20 s -> AbortStuckPowerUp
    m.onPowerUpBegin(t);
    CHECK(m.onPowerUpImmediateResult(0, t));
    CHECK(m.tick(t + 19999ULL, true, false) == TickAction::None);
    CHECK(m.tick(t + 20000ULL, true, false) == TickAction::AbortStuckPowerUp);
    CHECK(m.state == State::BackoffWait);
    CHECK(m.consecAttempts == 1u);
    CHECK(m.lastBackoffMs == 1000ULL);

    // 再次上电成功且 CRASH_FLUSH 清除 -> HealthyWatch；30 s 内闪崩必须延续 consecAttempts
    t = m.nextRetryMs;
    m.onPowerUpBegin(t);
    CHECK(m.onPowerUpImmediateResult(0, t));
    CHECK(m.tick(t + 500ULL, false, false) == TickAction::Recovered);
    CHECK(m.state == State::HealthyWatch);
    CHECK(m.consecAttempts == 1u);

    // 仅运行 10 s（未达 120 s 健康窗且未连 STA）即再次崩溃 -> 退避跳到第 1 档 5000 ms，绝不锁在 1000 ms
    t += 10500ULL;
    m.onCrashDump(t);
    CHECK(m.onPowerDownDeferred(t));
    CHECK(m.consecAttempts == 2u);
    CHECK(m.lastBackoffMs == 5000ULL);

    // 恢复后连上 STA 满 30 s -> 健康归零
    t = m.nextRetryMs;
    m.onPowerUpBegin(t);
    CHECK(m.onPowerUpImmediateResult(0, t));
    CHECK(m.tick(t + 100ULL, false, true) == TickAction::Recovered);
    CHECK(m.tick(t + 100ULL + 29999ULL, false, true) == TickAction::None);
    CHECK(m.tick(t + 100ULL + 30000ULL, false, true) == TickAction::HealthyReset);
    CHECK(m.state == State::Idle);
    CHECK(m.consecAttempts == 0u);

    // 归零后再崩回到 1000 ms
    t += 40000ULL;
    m.onCrashDump(t);
    CHECK(m.onPowerDownDeferred(t));
    CHECK(m.lastBackoffMs == 1000ULL);
}

static void testM3AspmMutualExclusionAndLinkProtection()
{
    // 1. 正常态（Idle / HealthyWatch）绝不阻拦 MHI M3 + ASPM，PreSleep/PostWake 语义零变更
    CHECK(!rddmBlocksM3(State::Idle));
    CHECK(!rddmBlocksM3(State::HealthyWatch));
    CHECK(!x1e_wifi_sleep::shouldMaskInPreSleep(2u, true));
    CHECK(!x1e_wifi_sleep::shouldUnmaskInPostWake(true));

    // 2. 带病态显式阻拦 M3
    CHECK(rddmBlocksM3(State::Dumping));
    CHECK(rddmBlocksM3(State::BackoffWait));
    CHECK(rddmBlocksM3(State::Recovering));
    CHECK(rddmBlocksM3(State::Capped));
    CHECK(shouldWaitBeforeSleepPark(State::Dumping));
    CHECK(shouldWaitBeforeSleepPark(State::Recovering));
    CHECK(!shouldWaitBeforeSleepPark(State::BackoffWait));
    CHECK(!shouldWaitBeforeSleepPark(State::Capped));

    // 3. M3 / ASPM / park / link 任一非清醒激活态，严禁读 BAR0 健康寄存器或跑恢复
    CHECK(shouldAllowMhiHealthCheck(0u, false, false, false, true));
    CHECK(!shouldAllowMhiHealthCheck(1u, false, false, false, true)); // M3_ENTERING
    CHECK(!shouldAllowMhiHealthCheck(2u, false, false, false, true)); // M3_SUSPENDED
    CHECK(!shouldAllowMhiHealthCheck(3u, false, false, false, true)); // M3_EXITING
    CHECK(!shouldAllowMhiHealthCheck(4u, false, false, false, true)); // M3_ERROR
    CHECK(!shouldAllowMhiHealthCheck(0u, true,  false, false, true)); // wifiSuspended
    CHECK(!shouldAllowMhiHealthCheck(0u, false, true,  false, true)); // parkRequested
    CHECK(!shouldAllowMhiHealthCheck(0u, false, false, true,  true)); // aspmActive
    CHECK(!shouldAllowMhiHealthCheck(0u, false, false, false, false)); // linkDown

    // 4. 带病入睡冻结倒计时，醒后清零重启
    RecoveryMachine m;
    m.onCrashDump(1000ULL);
    CHECK(m.onPowerDownDeferred(1000ULL)); // nextRetryMs = 2000
    m.onSystemSleepFreeze(1400ULL);
    CHECK(m.sleepFrozen);
    CHECK(m.remainingBackoffMs == 600ULL);
    CHECK(!m.shouldStartPowerUp(99999ULL, true));
    CHECK(m.onSystemWakeReset(50000ULL));
    CHECK(!m.sleepFrozen);
    CHECK(m.consecAttempts == 0u);
    CHECK(m.shouldStartPowerUp(50000ULL, true));

    // 5. 断链与 0xffffffff 保护 + M3 异常唤醒交接
    MhiHealth gone1{};
    gone1.mhiStatus = 0xffffffffu;
    gone1.bhiEe = kBhiEeRddm;
    CHECK(isMhiGone(gone1));
    CHECK(!isMhiDead(gone1));
    CHECK(!shouldRecoverAfterM3WakeFailure(false, gone1));

    MhiHealth gone2{};
    gone2.mhiStatus = kMhiStatusSysErrBit;
    gone2.linkDown = true;
    CHECK(isMhiGone(gone2));
    CHECK(!isMhiDead(gone2));

    MhiHealth dead{};
    dead.mhiStatus = (kMhiStateSysErr << 8) | kMhiStatusSysErrBit;
    dead.bhiEe = kBhiEeRddm;
    CHECK(!isMhiGone(dead));
    CHECK(isMhiDead(dead));
    CHECK(!shouldRecoverAfterM3WakeFailure(true, dead));  // M3 已正常回 M0 不触发
    CHECK(shouldRecoverAfterM3WakeFailure(false, dead));  // M3 失败且芯片已死立即交接
}

int main()
{
    testDecodeSfrCrossSegmentAndMask();
    testDecodeFallbackErrorsAndEdgeCases();
    testBackoffCapHealthyResetAndWake();
    testM3AspmMutualExclusionAndLinkProtection();
    if (gFailures != 0) {
        std::fprintf(stderr, "test_wifi_rddm FAILED (%d failures)\n", gFailures);
        return 1;
    }
    std::printf("test_wifi_rddm PASS\n");
    return 0;
}
