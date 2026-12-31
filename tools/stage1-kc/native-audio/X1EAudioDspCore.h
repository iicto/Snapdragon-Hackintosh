// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAudioDspCore.h — 纯定点零 FPU 低频 Low-Shelf EQ + C1 连续软限幅（Limiter）
//
// 设计目标：
//   - 无浮点 / 无 libm / 无堆分配，可直接安全运行于 macOS XNU arm64 内核态（kext）。
//   - 2ch 兼容路径下为左右低音通道（ch0=LW, ch2=RW）施加 +3.0 dB @ 150 Hz (Q=0.707)
//     二阶 DF2T Low-Shelf 补偿，搭配默认硬件 pa_w=0x0E (0.0 dB) 消除 WSA8845 模拟削波。
//   - 当用户态已握手 4ch DSP（如 x1e-micns-hal, out4ch=1）时，调用方应透明旁路避免双重叠加。
//   - 四通道统一经过 C1 一阶导数连续有理软限幅（0.80 线性拐点，0.98 绝对天花板），
//     并附带 5 ms 启停淡入，消除切歌/启停瞬态爆音。
#pragma once

#include <stdint.h>

#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
namespace x1e_audio {
#endif

// Q28 定点 RBJ Low-Shelf 系数：fs=48000 Hz, fc=150 Hz, Q=0.7071, gain=+3.0 dB
// 极点模长 |r| = 0.987345（严格位于单位圆内）；60Hz:+2.92dB, 100Hz:+2.50dB, 150Hz:+1.50dB, 1kHz:+0.00dB
struct X1ELowShelfBiquad {
    int64_t z1;
    int64_t z2;

#ifdef __cplusplus
    static constexpr int64_t kShift  = 28;
    static constexpr int64_t kHalf   = (1LL << (kShift - 1));
    static constexpr int64_t kFrac   = 4096LL; // 内部 Q12 子精度，舍入噪声底 <-120 dB
    static constexpr int64_t kStateClamp = (1LL << 31);
    static constexpr int64_t kB0     =  269080612LL;
    static constexpr int64_t kB1     = -530016203LL;
    static constexpr int64_t kB2     =  261057040LL;
    static constexpr int64_t kA1     = -530033938LL;
    static constexpr int64_t kA2     =  261684462LL;

    void reset() {
        z1 = 0;
        z2 = 0;
    }

    static inline int64_t roundShift28(int64_t v) {
        return (v >= 0) ? ((v + kHalf) >> kShift) : -(((-v) + kHalf) >> kShift);
    }

    static inline int64_t clampState(int64_t v) {
        if (v > kStateClamp) return kStateClamp;
        if (v < -kStateClamp) return -kStateClamp;
        return v;
    }

    // 输入 16-bit 有符号 PCM（允许上游传入超出 int16 的 int32 累加值），输出经 Q12 精度滤波后的线性结果
    inline int32_t processSample(int32_t sample) {
        const int64_t x = static_cast<int64_t>(sample) * kFrac;
        const int64_t y = clampState(roundShift28(kB0 * x) + z1);
        z1 = clampState(roundShift28(kB1 * x - kA1 * y) + z2);
        z2 = clampState(roundShift28(kB2 * x - kA2 * y));
        const int64_t out = (y >= 0) ? ((y + (kFrac / 2)) / kFrac) : -(((-y) + (kFrac / 2)) / kFrac);
        if (out > 131072LL) return 131072;
        if (out < -131072LL) return -131072;
        return static_cast<int32_t>(out);
    }
#endif
};

#ifdef __cplusplus
// C1 连续平滑软限幅（纯定点整数，严格奇对称、单调递增、零拐点突变）
//   - 线性区：|x| <= 26214 (0.80 * 32767, -1.94 dBFS) 原样直通，零失真
//   - 软膝区：y = T + span * over / (span + over)，天花板 C = 32112 (0.98 * 32767, -0.18 dBFS)
struct X1ESoftLimiter {
    static constexpr int32_t kKnee = 26214; // 0.80 * 32767
    static constexpr int32_t kCeil = 32112; // 0.98 * 32767
    static constexpr int64_t kSpan = kCeil - kKnee; // 5898

    static inline int16_t apply(int32_t x, uint32_t *hitCount = nullptr) {
        const int64_t ax = (x < 0) ? -static_cast<int64_t>(x) : static_cast<int64_t>(x);
        if (ax <= kKnee) return static_cast<int16_t>(x);
        const int64_t over = ax - kKnee;
        int64_t shaped = static_cast<int64_t>(kKnee) + (kSpan * over) / (kSpan + over);
        if (shaped > kCeil) shaped = kCeil;
        if (hitCount) ++(*hitCount);
        return static_cast<int16_t>((x < 0) ? -shaped : shaped);
    }
};

struct X1EAudioDspCore {
    static constexpr uint32_t kFadeFrames = 240u; // 5 ms @ 48 kHz 防爆音淡入

    X1ELowShelfBiquad wooferShelf[2] = {}; // [0]=左低音, [1]=右低音
    uint32_t fadeRem = 0u;
    uint32_t limiterHits = 0u;
    bool shelfEnabled = true;

    void reset(bool withFade = true) {
        wooferShelf[0].reset();
        wooferShelf[1].reset();
        fadeRem = withFade ? kFadeFrames : 0u;
    }

    // 处理 4ch 交错帧 [LW, LT, RW, RT]（用于 2ch 兼容回退路径）：
    //   - LW/RW: Low-Shelf (+3.0 dB @ 150 Hz) -> 淡入 -> 软限幅
    //   - LT/RT: 淡入 -> 软限幅（不施加低频抬升，保持高音通透）
    void processPeriod4ChStereoFallback(int16_t *dst, uint32_t frames, uint32_t chMask = 0xFu) {
        if (!dst || !frames) return;
        const uint32_t mask = chMask & 0xFu;
        for (uint32_t i = 0; i < frames; ++i) {
            const int32_t inLW = dst[4u * i + 0u];
            const int32_t inLT = dst[4u * i + 1u];
            const int32_t inRW = dst[4u * i + 2u];
            const int32_t inRT = dst[4u * i + 3u];

            int32_t lw = shelfEnabled ? wooferShelf[0].processSample(inLW) : inLW;
            int32_t rw = shelfEnabled ? wooferShelf[1].processSample(inRW) : inRW;
            int32_t lt = inLT;
            int32_t rt = inRT;

            if (fadeRem > 0u) {
                const int32_t gainNum = static_cast<int32_t>(kFadeFrames - fadeRem);
                const int32_t den = static_cast<int32_t>(kFadeFrames);
                lw = static_cast<int32_t>((static_cast<int64_t>(lw) * gainNum) / den);
                lt = static_cast<int32_t>((static_cast<int64_t>(lt) * gainNum) / den);
                rw = static_cast<int32_t>((static_cast<int64_t>(rw) * gainNum) / den);
                rt = static_cast<int32_t>((static_cast<int64_t>(rt) * gainNum) / den);
                --fadeRem;
            }

            dst[4u * i + 0u] = (mask & 1u) ? X1ESoftLimiter::apply(lw, &limiterHits) : 0;
            dst[4u * i + 1u] = (mask & 2u) ? X1ESoftLimiter::apply(lt, &limiterHits) : 0;
            dst[4u * i + 2u] = (mask & 4u) ? X1ESoftLimiter::apply(rw, &limiterHits) : 0;
            dst[4u * i + 3u] = (mask & 8u) ? X1ESoftLimiter::apply(rt, &limiterHits) : 0;
        }
    }

    // 处理 4ch 用户态 DSP 直传路径（out4ch=1，如 x1e-micns-hal）：
    //   - 严禁叠加 Low-Shelf EQ 或 0.80 拐点软限幅，完整保留用户态动态与分频相位；
    //   - 仅执行启停 5 ms 淡入（消除切歌/StopIO->StartIO 瞬态阶跃爆音）
    //     与极端值 ±32112 安全天花板钳位保护（保护 WSA8845）。
    void processPeriod4ChFadeAndGuard(int16_t *dst, uint32_t frames, uint32_t chMask = 0xFu) {
        if (!dst || !frames) return;
        const uint32_t mask = chMask & 0xFu;
        if (fadeRem == 0u && mask == 0xFu) {
            for (uint32_t i = 0; i < frames * 4u; ++i) {
                int32_t v = dst[i];
                if (v > X1ESoftLimiter::kCeil) {
                    dst[i] = static_cast<int16_t>(X1ESoftLimiter::kCeil);
                    ++limiterHits;
                } else if (v < -X1ESoftLimiter::kCeil) {
                    dst[i] = static_cast<int16_t>(-X1ESoftLimiter::kCeil);
                    ++limiterHits;
                }
            }
            return;
        }
        for (uint32_t i = 0; i < frames; ++i) {
            int32_t gainNum = static_cast<int32_t>(kFadeFrames);
            const bool fading = (fadeRem > 0u);
            if (fading) {
                gainNum = static_cast<int32_t>(kFadeFrames - fadeRem);
                --fadeRem;
            }
            for (uint32_t c = 0; c < 4u; ++c) {
                if (!(mask & (1u << c))) {
                    dst[4u * i + c] = 0;
                    continue;
                }
                int32_t v = dst[4u * i + c];
                if (fading) {
                    v = static_cast<int32_t>((static_cast<int64_t>(v) * gainNum) / static_cast<int32_t>(kFadeFrames));
                }
                if (v > X1ESoftLimiter::kCeil) {
                    v = X1ESoftLimiter::kCeil;
                    ++limiterHits;
                } else if (v < -X1ESoftLimiter::kCeil) {
                    v = -X1ESoftLimiter::kCeil;
                    ++limiterHits;
                }
                dst[4u * i + c] = static_cast<int16_t>(v);
            }
        }
    }
};

} // namespace x1e_audio
#endif
