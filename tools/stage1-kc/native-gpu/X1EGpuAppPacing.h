// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGpuAppPacing.h: Wave 5B 合成器优先（WindowServer 独占 Ring 0 豁免）的
// 全局非合成器 App GPU 在途作业限流与温和背压策略。
// 纯 C++ 零 XNU 依赖头文件，支持主机端 ASan/UBSan 单元测试直接验证。

#ifndef X1E_GPU_APP_PACING_H
#define X1E_GPU_APP_PACING_H

#include <stdint.h>

namespace x1e_gpu {

// 默认允许最多 2 个非合成器 App 作业同时在 Ring 1 在途，超过后温和背压等待最老作业完成。
static constexpr uint32_t kDefaultAppInflightCap = 2u;
static constexpr uint32_t kMaxAppInflightCap     = 64u;
static constexpr uint32_t kDefaultAppPaceMs      = 4u;

inline uint32_t clampAppInflightCap(uint32_t cap)
{
    return (cap > kMaxAppInflightCap) ? kMaxAppInflightCap : cap;
}

inline bool isValidAppPaceMs(uint32_t ms)
{
    return ms == 4u || ms == 8u || ms == 16u || ms == 40u;
}

// 若临时诊断租约有效（leaseActive），优先尊重租约深度；否则使用持久化全局 App 在途上限。
inline uint32_t effectiveR1DepthLimit(uint32_t persistentCap, bool leaseActive, uint32_t leaseDepth)
{
    return clampAppInflightCap(leaseActive ? leaseDepth : persistentCap);
}

// 若临时诊断租约有效，优先尊重租约背压窗口；否则使用持久化背压时间窗口。
inline uint32_t effectiveR1PaceMs(uint32_t persistentMs, bool leaseActive, uint32_t leaseMs)
{
    const uint32_t chosen = leaseActive ? leaseMs : persistentMs;
    return isValidAppPaceMs(chosen) ? chosen : kDefaultAppPaceMs;
}

// 判定本次提交是否需要对非合成器生产者执行无锁温和背压：
// - WindowServer 永远豁免（isWindowServer == true）
// - 仅在双环合成器隔离模式 (preemptMode == 3) 且落入 Ring 1 时生效
// - 已触发跨环 RAW 依赖等待 (hadRawWait) 时不再叠加二次等待
// - depth 为本次入队后的 Ring 1 待完成深度，严格超过 limit 时触发等待最老作业完成
inline bool shouldPaceAppSubmit(bool isWindowServer,
                                uint32_t preemptMode,
                                uint32_t ring,
                                uint32_t depth,
                                uint32_t limit,
                                bool hadRawWait)
{
    if (isWindowServer || hadRawWait)
        return false;
    if (preemptMode != 3u || ring != 1u || limit == 0u)
        return false;
    return depth > limit;
}

} // namespace x1e_gpu

#endif // X1E_GPU_APP_PACING_H
