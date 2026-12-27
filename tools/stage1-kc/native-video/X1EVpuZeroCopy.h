/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EVpuZeroCopy.h — VPU33 8-bit NV12 外部 IOSurface 零拷贝 SMMU 槽位缓存与准入策略。
 *
 * 2560 MiB SMMU IOVA 窗口划分：
 *   [0x40000000, 0x62000000) : ZeroCopy 外部直出窗口 (544 MiB, 最多 64 槽 LRU)
 *   [0x62000000, 0x80000000) : DecSlot[0] (480 MiB)
 *   [0x80000000, 0x80400000) : UC 区域 (4 MiB)
 *   [0x81000000, 0x99000000) : NonPix 编码槽
 *   [0x99000000, 0xAA000000) : Pix 编码槽
 *   [0xAA000000, 0xE0000000) : DecSlot[1] (864 MiB)
 *
 * 关键红线：
 *   1. 10-bit P010 硬拒绝（仅允许 8-bit 2-plane NV12 '420v'/'420f'），确保 HDR 10-bit 走 copy-fallback。
 *   2. 严格以 retained IOMemoryDescriptor* + offset + bytes 为键，永不用 surfaceId 或首物理页地址做键。
 *   3. 卸载顺序：固件 FBD/STOP 确认离手 -> 清零 L3 PTE -> clean L3 -> smmuTlbiCb() -> 仅在 TLBI 成功时 complete()/release()。
 *      若 TLBI 超时，标记 quarantined=true 并永久保留物理页，严防 DMA UAF！
 */
#ifndef X1E_VPU_ZEROCOPY_H
#define X1E_VPU_ZEROCOPY_H

#include <stdbool.h>
#include <stdint.h>

namespace x1e_vpu33 {
namespace zerocopy {

static constexpr uint32_t kZeroCopyBase  = 0x40000000u;
static constexpr uint32_t kZeroCopyEnd   = 0x62000000u;
static constexpr uint32_t kZeroCopyBytes = kZeroCopyEnd - kZeroCopyBase; /* 544 MiB */
static constexpr uint32_t kMaxSlots      = 64u;

static constexpr uint32_t kFourcc420v = 0x34323076u; /* '420v' 8-bit video range NV12 */
static constexpr uint32_t kFourcc420f = 0x34323066u; /* '420f' 8-bit full range NV12 */

struct Window {
    uint32_t base   = kZeroCopyBase;
    uint32_t size   = kZeroCopyBytes;
    uint32_t stride = 0u;
    uint32_t count  = 0u;

    uint32_t slotIova(uint32_t slot) const { return base + slot * stride; }
    bool contains(uint32_t iova, uint32_t bytes) const {
        if (!count || !bytes || iova < base) return false;
        const uint64_t end = uint64_t(iova) + uint64_t(bytes);
        return end <= uint64_t(base) + uint64_t(count) * stride;
    }
};

static inline Window deriveWindow(uint32_t bufferBytes,
                                  uint32_t base = kZeroCopyBase,
                                  uint32_t size = kZeroCopyBytes)
{
    Window w{};
    w.base = base;
    w.size = size;
    const uint64_t stride = (uint64_t(bufferBytes) + 4095ULL) & ~4095ULL;
    if (!bufferBytes || !stride || stride > size) return w;
    const uint64_t n = uint64_t(size) / stride;
    w.stride = uint32_t(stride);
    w.count = (n > kMaxSlots) ? kMaxSlots : uint32_t(n);
    return w;
}

/* 8-bit NV12 零拷贝严格准入检查：不满足任一条件即返回 false，由调用方安全回退 copy-fallback */
static inline bool isSurfaceEligible(uint32_t bitDepth,
                                     uint32_t pixelFormat,
                                     uint32_t planeCount,
                                     uint64_t yOffset,
                                     uint64_t yStride,
                                     uint64_t uvOffset,
                                     uint64_t uvStride,
                                     uint64_t allocSize,
                                     uint32_t reqStride,
                                     uint32_t reqUvOffset,
                                     uint32_t reqRawBytes,
                                     uint32_t cropX,
                                     uint32_t cropY)
{
    /* 10-bit P010 硬拒绝，强制保持 copy-fallback */
    if (bitDepth != 8u) return false;
    if (pixelFormat != kFourcc420v && pixelFormat != kFourcc420f) return false;
    if (planeCount != 2u) return false;
    if (cropX != 0u || cropY != 0u) return false;
    if (reqStride == 0u || reqRawBytes == 0u || (reqRawBytes & 4095u) != 0u) return false;
    if ((yOffset & 4095ULL) != 0ULL) return false;
    if (yStride != reqStride || uvStride != reqStride) return false;
    if (uvOffset < yOffset || (uvOffset - yOffset) != reqUvOffset) return false;
    if (allocSize < yOffset || (allocSize - yOffset) < reqRawBytes) return false;
    return true;
}

/* CoreVideo CVPixelBuffer 属性：让 8-bit NV12 表面直接匹配 VPU33 线性 128B 行对齐与 4K 平面基址 */
struct DirectAttributes {
    uint32_t bytesPerRowAlignment = 128u;
    uint32_t planeAlignment       = 4096u;
    uint32_t extendedPixelsBottom = 0u;
    uint32_t extendedPixelsRight  = 0u;
};

static inline DirectAttributes computeDirectAttributes(uint32_t width,
                                                       uint32_t height,
                                                       uint32_t codedWidth,
                                                       uint32_t codedHeight)
{
    DirectAttributes a{};
    const uint32_t wantW = (codedWidth > width) ? codedWidth : width;
    const uint32_t wantH = (codedHeight > height) ? codedHeight : height;
    const uint32_t scanlines = (wantH + 31u) & ~31u;
    const uint32_t activeStride = (width + 127u) & ~127u;
    const uint32_t codedStride = (wantW + 127u) & ~127u;
    a.bytesPerRowAlignment = 128u;
    a.planeAlignment = 4096u;
    a.extendedPixelsBottom = (scanlines > height) ? (scanlines - height) : 0u;
    a.extendedPixelsRight = (codedStride > activeStride) ? (wantW - width) : 0u;
    return a;
}

struct Slot {
    const void *md       = nullptr;
    uint64_t    offset   = 0ULL;
    uint32_t    iova     = 0u;
    uint32_t    bytes    = 0u;
    uint32_t    sessionId = 0u;
    uint32_t    pages    = 0u;
    uint64_t    lastUse  = 0ULL;
    bool        active   = false;
    bool        inFlight = false;
    bool        leaked   = false; /* TLBI 超时被隔离，永不释放物理页 */
    void       *handle   = nullptr;
};

enum class ReserveStatus : uint8_t { Free, Evict, Busy, Full, Quarantined, Invalid };

struct Reserve {
    ReserveStatus status        = ReserveStatus::Invalid;
    int           slot          = -1;
    void         *evictedHandle = nullptr;
    uint32_t      evictedIova   = 0u;
    uint32_t      evictedBytes  = 0u;
};

struct Slots {
    Window   window{};
    Slot     entries[kMaxSlots]{};
    uint64_t clock       = 0ULL;
    uint64_t hits        = 0ULL;
    uint64_t misses      = 0ULL;
    uint64_t evictions   = 0ULL;
    uint64_t tlbFailures = 0ULL;
    uint64_t leakedCount = 0ULL;
    bool     quarantined = false;

    uint32_t activeCount() const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < window.count && i < kMaxSlots; ++i)
            if (entries[i].active) ++n;
        return n;
    }

    bool anyInFlightForSession(uint32_t sid) const {
        for (uint32_t i = 0u; i < window.count && i < kMaxSlots; ++i)
            if (entries[i].active && entries[i].inFlight && (!sid || entries[i].sessionId == sid))
                return true;
        return false;
    }

    bool configure(uint32_t bufferBytes,
                   uint32_t base = kZeroCopyBase,
                   uint32_t size = kZeroCopyBytes)
    {
        if (quarantined || activeCount() != 0u) return false;
        window = deriveWindow(bufferBytes, base, size);
        clock = hits = misses = evictions = 0ULL;
        for (auto &e : entries) e = Slot{};
        return window.count > 0u;
    }

    /* 命中返回 slot >= 0；冲突(inFlight)返回 -2；未命中返回 -1 */
    int tryHit(const void *md, uint64_t offset, uint32_t bytes, uint32_t *outIova, uint32_t sid = 0u)
    {
        if (outIova) *outIova = 0u;
        if (quarantined || !md || !bytes || !window.count) return -1;
        for (uint32_t i = 0u; i < window.count; ++i) {
            Slot &e = entries[i];
            if (!e.active || e.leaked || e.md != md || e.offset != offset || e.bytes != bytes) continue;
            if (sid && e.sessionId != sid) continue;
            if (e.inFlight) return -2;
            e.inFlight = true;
            e.lastUse = ++clock;
            ++hits;
            if (outIova) *outIova = e.iova;
            return int(i);
        }
        return -1;
    }

    Reserve planBind(const void *md, uint32_t bytes, uint32_t sid = 0u) const
    {
        Reserve r{};
        if (quarantined) { r.status = ReserveStatus::Quarantined; return r; }
        if (!md || !bytes || (bytes & 4095u) || !window.count || bytes > window.stride) return r;
        for (uint32_t i = 0u; i < window.count; ++i) {
            const Slot &e = entries[i];
            if (!e.active || e.leaked || e.md != md || (sid && e.sessionId != sid)) continue;
            if (e.inFlight) { r.status = ReserveStatus::Busy; return r; }
            r.status = ReserveStatus::Evict;
            r.slot = int(i);
            r.evictedHandle = e.handle;
            r.evictedIova = e.iova;
            r.evictedBytes = e.bytes;
            return r;
        }
        for (uint32_t i = 0u; i < window.count; ++i) {
            if (!entries[i].active && !entries[i].leaked) {
                r.status = ReserveStatus::Free;
                r.slot = int(i);
                return r;
            }
        }
        int victim = -1;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0u; i < window.count; ++i) {
            if (!entries[i].inFlight && !entries[i].leaked && entries[i].lastUse < oldest) {
                oldest = entries[i].lastUse;
                victim = int(i);
            }
        }
        if (victim < 0) { r.status = ReserveStatus::Full; return r; }
        r.status = ReserveStatus::Evict;
        r.slot = victim;
        r.evictedHandle = entries[victim].handle;
        r.evictedIova = entries[victim].iova;
        r.evictedBytes = entries[victim].bytes;
        return r;
    }

    void commit(uint32_t slot, const void *md, uint64_t offset, uint32_t bytes,
                void *handle, uint32_t sid = 0u, bool wasEvict = false)
    {
        if (slot >= window.count) return;
        Slot &e = entries[slot];
        e.md = md;
        e.offset = offset;
        e.iova = window.slotIova(slot);
        e.bytes = bytes;
        e.sessionId = sid;
        e.pages = bytes >> 12;
        e.lastUse = ++clock;
        e.active = true;
        e.inFlight = true;
        e.leaked = false;
        e.handle = handle;
        ++misses;
        if (wasEvict) ++evictions;
    }

    bool releaseInFlight(uint32_t slot)
    {
        if (slot >= window.count || !entries[slot].active || !entries[slot].inFlight) return false;
        entries[slot].inFlight = false;
        return true;
    }

    void markTlbFailureQuarantine(uint32_t slot)
    {
        ++tlbFailures;
        quarantined = true;
        if (slot < kMaxSlots && entries[slot].active && !entries[slot].leaked) {
            entries[slot].leaked = true;
            entries[slot].inFlight = false;
            ++leakedCount;
        }
    }

    void clearSlot(uint32_t slot)
    {
        if (slot < kMaxSlots && !entries[slot].leaked)
            entries[slot] = Slot{};
    }

    void markSessionIdle(uint32_t sid)
    {
        for (uint32_t i = 0u; i < window.count && i < kMaxSlots; ++i)
            if (!sid || entries[i].sessionId == sid) entries[i].inFlight = false;
    }
};

} /* namespace zerocopy */
} /* namespace x1e_vpu33 */

#endif /* X1E_VPU_ZEROCOPY_H */
