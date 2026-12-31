// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for X1EAudioDspCore.h (定点 Low-Shelf EQ + 软限幅 + 淡入防爆音).

#include "X1EAudioDspCore.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace x1e_audio;

static constexpr double kRate = 48000.0;
static constexpr double kPi = 3.14159265358979323846;

// 测量 Q28 Low-Shelf 在指定频率上的稳态 RMS 增益（dB）
static double measureShelfGainDb(double freqHz)
{
    X1ELowShelfBiquad bq{};
    bq.reset();
    constexpr double amp = 4000.0; // 留足余量避开软限幅，纯粹测滤波频响
    constexpr int warmup = 4800;
    constexpr int measure = 9600;
    double inSq = 0.0, outSq = 0.0;
    for (int i = 0; i < warmup + measure; ++i) {
        const double s = amp * std::sin(2.0 * kPi * freqHz * i / kRate);
        const int32_t x = static_cast<int32_t>(std::llround(s));
        const int32_t y = bq.processSample(x);
        if (i >= warmup) {
            inSq += static_cast<double>(x) * x;
            outSq += static_cast<double>(y) * y;
        }
    }
    return 10.0 * std::log10(outSq / inSq);
}

static void testShelfFrequencyResponse()
{
    const double g60   = measureShelfGainDb(60.0);
    const double g100  = measureShelfGainDb(100.0);
    const double g150  = measureShelfGainDb(150.0);
    const double g500  = measureShelfGainDb(500.0);
    const double g1000 = measureShelfGainDb(1000.0);
    const double g4000 = measureShelfGainDb(4000.0);
    // 核对 RBJ 150 Hz +3.0 dB Q=0.7071 理论频响
    assert(g60   > 2.75 && g60   < 3.10);
    assert(g100  > 2.35 && g100  < 2.65);
    assert(g150  > 1.35 && g150  < 1.65);
    assert(g500  > -0.10 && g500 < 0.15);
    assert(std::fabs(g1000) < 0.05);
    assert(std::fabs(g4000) < 0.05);
    printf("PASS shelf freq response: 60Hz=%+.2fdB 100Hz=%+.2fdB 150Hz=%+.2fdB 500Hz=%+.2fdB 1kHz=%+.2fdB 4kHz=%+.2fdB\n",
           g60, g100, g150, g500, g1000, g4000);
}

static void testSoftLimiterProperties()
{
    uint32_t hits = 0;
    // 1. 线性区 [-26214, +26214] 1:1 零失真直通
    for (int32_t x = -X1ESoftLimiter::kKnee; x <= X1ESoftLimiter::kKnee; x += 257) {
        assert(X1ESoftLimiter::apply(x, &hits) == static_cast<int16_t>(x));
    }
    assert(hits == 0);

    // 2. 严格奇对称、单调递增、永不超过天花板 ±32112（且零 UB / 溢出）
    int16_t prev = 0;
    for (int32_t x = 0; x <= 200000; x += 37) {
        const int16_t yp = X1ESoftLimiter::apply(x, &hits);
        const int16_t yn = X1ESoftLimiter::apply(-x, &hits);
        assert(yp == -yn);
        assert(yp >= prev);
        assert(yp <= X1ESoftLimiter::kCeil);
        prev = yp;
    }
    assert(hits > 0);
    // 极端边界：INT32_MIN / INT32_MAX（有理函数整数向下取整，严格贴近且不超过 ±kCeil）
    const int16_t yMax = X1ESoftLimiter::apply(INT32_MAX);
    const int16_t yMin = X1ESoftLimiter::apply(INT32_MIN);
    assert(yMax >= X1ESoftLimiter::kCeil - 1 && yMax <= X1ESoftLimiter::kCeil);
    assert(yMin <= -(X1ESoftLimiter::kCeil - 1) && yMin >= -X1ESoftLimiter::kCeil);

    // 3. C1 拐点连续性：相邻样本输出差 <= 1 LSB（无突变毛刺）
    for (int32_t x = X1ESoftLimiter::kKnee - 50; x <= X1ESoftLimiter::kKnee + 50; ++x) {
        const int32_t y0 = X1ESoftLimiter::apply(x);
        const int32_t y1 = X1ESoftLimiter::apply(x + 1);
        assert(y1 >= y0 && (y1 - y0) <= 1);
    }
    puts("PASS soft limiter linearity, symmetry, monotonicity, ceiling, INT32 extremes, C1 knee");
}

static void testPeriodProcessingNoClipNoPopAndIsolation()
{
    X1EAudioDspCore dsp;
    dsp.reset(true);
    constexpr uint32_t kPeriod = 480u;
    std::vector<int16_t> buf(kPeriod * 4u, 0);

    // 1. 启流满幅直流阶跃（模拟切歌瞬态）：淡入第 1 帧必须为 0，逐帧平滑上升无爆音阶跃
    for (uint32_t i = 0; i < kPeriod; ++i) {
        buf[4u * i + 0u] = 32767;
        buf[4u * i + 1u] = 32767;
        buf[4u * i + 2u] = -32768;
        buf[4u * i + 3u] = -32768;
    }
    dsp.processPeriod4ChStereoFallback(buf.data(), kPeriod, 0xFu);
    assert(buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0);
    int32_t maxStep = 0;
    for (uint32_t i = 1; i < kPeriod; ++i) {
        for (uint32_t c = 0; c < 4u; ++c) {
            const int32_t v = buf[4u * i + c];
            assert(v >= -X1ESoftLimiter::kCeil && v <= X1ESoftLimiter::kCeil);
            const int32_t step = std::abs(v - buf[4u * (i - 1) + c]);
            if (step > maxStep) maxStep = step;
        }
    }
    assert(maxStep < 500); // 5ms 淡入下最大相邻采样阶跃远小于满幅阶跃

    // 2. 低频满幅正弦（80Hz ±32767）持续 10 个周期：验证低音触发限幅且绝不削波回绕
    dsp.limiterHits = 0;
    int32_t globalPeak = 0;
    for (uint32_t p = 0; p < 10; ++p) {
        for (uint32_t i = 0; i < kPeriod; ++i) {
            const uint32_t idx = p * kPeriod + i;
            const int16_t s = static_cast<int16_t>(std::llround(32767.0 * std::sin(2.0 * kPi * 80.0 * idx / kRate)));
            buf[4u * i + 0u] = s;
            buf[4u * i + 1u] = s;
            buf[4u * i + 2u] = s;
            buf[4u * i + 3u] = s;
        }
        dsp.processPeriod4ChStereoFallback(buf.data(), kPeriod, 0xFu);
        for (int16_t v : buf) {
            const int32_t av = std::abs(static_cast<int32_t>(v));
            assert(av <= X1ESoftLimiter::kCeil);
            if (av > globalPeak) globalPeak = av;
        }
    }
    assert(dsp.limiterHits > 0);
    // 80Hz 满幅 +2.77dB 约 45055，经平滑软膝曲线压缩至 ~30706（低于天花板 32112 且不削成平顶方波）
    assert(globalPeak > 30000 && globalPeak <= X1ESoftLimiter::kCeil);

    // 3. 高音/低音通道隔离 + chMask 门控：80Hz 低电平正弦下 LW/RW 增益 > LT/RT
    dsp.reset(false);
    double wSq = 0.0, tSq = 0.0;
    for (uint32_t p = 0; p < 12; ++p) {
        for (uint32_t i = 0; i < kPeriod; ++i) {
            const uint32_t idx = p * kPeriod + i;
            const int16_t s = static_cast<int16_t>(std::llround(4000.0 * std::sin(2.0 * kPi * 80.0 * idx / kRate)));
            buf[4u * i + 0u] = s;
            buf[4u * i + 1u] = s;
            buf[4u * i + 2u] = s;
            buf[4u * i + 3u] = s;
        }
        dsp.processPeriod4ChStereoFallback(buf.data(), kPeriod, 0xFu);
        if (p >= 6) {
            for (uint32_t i = 0; i < kPeriod; ++i) {
                wSq += static_cast<double>(buf[4u * i + 0u]) * buf[4u * i + 0u];
                tSq += static_cast<double>(buf[4u * i + 1u]) * buf[4u * i + 1u];
            }
        }
    }
    const double wtRatioDb = 10.0 * std::log10(wSq / tSq);
    assert(wtRatioDb > 2.6 && wtRatioDb < 3.0);

    // chMask 静音 LW/RT 后必须输出精确 0
    for (auto &v : buf) v = 12000;
    dsp.processPeriod4ChStereoFallback(buf.data(), kPeriod, 0x6u); // 仅保留 LT(1), RW(2)
    for (uint32_t i = 0; i < kPeriod; ++i) {
        assert(buf[4u * i + 0u] == 0);
        assert(buf[4u * i + 3u] == 0);
    }

    // 4. 静音归零：连续静音后滤波状态不应产生残留直流或极限环大幅振荡
    dsp.reset(false);
    for (uint32_t p = 0; p < 20; ++p) {
        std::fill(buf.begin(), buf.end(), 0);
        dsp.processPeriod4ChStereoFallback(buf.data(), kPeriod, 0xFu);
        for (int16_t v : buf) assert(v == 0);
    }
    printf("PASS period DSP: fade-in maxStep=%d, limiterHits=%u, peak=%d, W/T@80Hz=%+.2fdB, chMask & zero-noise OK\n",
           maxStep, dsp.limiterHits, globalPeak, wtRatioDb);
}

static void testOut4ChFadeAndGuard()
{
    X1EAudioDspCore dsp;
    dsp.reset(true);
    constexpr uint32_t kPeriod = 480u;
    std::vector<int16_t> buf(kPeriod * 4u, 0);

    // 1. 启流 5ms 淡入防爆音：满幅直流阶跃起始帧必须为 0，逐帧平滑至不超过 ±kCeil
    for (uint32_t i = 0; i < kPeriod; ++i) {
        buf[4u * i + 0u] = 32767;
        buf[4u * i + 1u] = 28000; // 高于 0.80 拐点但不超 0.98 天花板：淡入完成后必须 1:1 保留
        buf[4u * i + 2u] = -32768;
        buf[4u * i + 3u] = -28000;
    }
    dsp.processPeriod4ChFadeAndGuard(buf.data(), kPeriod, 0xFu);
    assert(buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0);
    int32_t maxStep = 0;
    for (uint32_t i = 1; i < kPeriod; ++i) {
        for (uint32_t c = 0; c < 4u; ++c) {
            const int32_t v = buf[4u * i + c];
            assert(v >= -X1ESoftLimiter::kCeil && v <= X1ESoftLimiter::kCeil);
            const int32_t step = std::abs(v - buf[4u * (i - 1) + c]);
            if (step > maxStep) maxStep = step;
        }
    }
    assert(maxStep < 200);
    // 淡入结束后的稳态样本：±28000 未被软限幅压缩，±32767/-32768 被钳在 ±32112
    assert(buf[4u * (kPeriod - 1) + 0u] == X1ESoftLimiter::kCeil);
    assert(buf[4u * (kPeriod - 1) + 1u] == 28000);
    assert(buf[4u * (kPeriod - 1) + 2u] == -X1ESoftLimiter::kCeil);
    assert(buf[4u * (kPeriod - 1) + 3u] == -28000);
    assert(dsp.limiterHits > 0);

    // 2. 稳态无淡入直通：[-32112, +32112] 范围内全部 1:1 零改动，不叠加 Shelf EQ
    dsp.limiterHits = 0;
    for (uint32_t i = 0; i < kPeriod; ++i) {
        const int16_t s = static_cast<int16_t>((i % 2u == 0u) ? 31000 : -31000);
        buf[4u * i + 0u] = s;
        buf[4u * i + 1u] = s;
        buf[4u * i + 2u] = s;
        buf[4u * i + 3u] = s;
    }
    std::vector<int16_t> orig = buf;
    dsp.processPeriod4ChFadeAndGuard(buf.data(), kPeriod, 0xFu);
    assert(buf == orig && dsp.limiterHits == 0);

    // 3. chMask 门控 + 极端值钳位
    for (uint32_t i = 0; i < kPeriod; ++i) {
        buf[4u * i + 0u] = 32767;
        buf[4u * i + 1u] = -32768;
        buf[4u * i + 2u] = 20000;
        buf[4u * i + 3u] = -20000;
    }
    dsp.processPeriod4ChFadeAndGuard(buf.data(), kPeriod, 0x5u); // 仅保留 LW/RW
    for (uint32_t i = 0; i < kPeriod; ++i) {
        assert(buf[4u * i + 0u] == X1ESoftLimiter::kCeil);
        assert(buf[4u * i + 1u] == 0);
        assert(buf[4u * i + 2u] == 20000);
        assert(buf[4u * i + 3u] == 0);
    }
    printf("PASS out4ch fade+guard: fade maxStep=%d, passthrough 1:1, clamp ±%d & chMask OK\n",
           maxStep, X1ESoftLimiter::kCeil);
}

int main()
{
    testShelfFrequencyResponse();
    testSoftLimiterProperties();
    testPeriodProcessingNoClipNoPopAndIsolation();
    testOut4ChFadeAndGuard();
    puts("test_audio_dsp_core: ALL PASS");
    return 0;
}
