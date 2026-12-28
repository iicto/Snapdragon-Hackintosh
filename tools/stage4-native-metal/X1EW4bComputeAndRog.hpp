// SPDX-License-Identifier: MIT
// Wave 4B-1 helpers:
//  1) Barrier-using variable-workgroup compute register-pressure optimization (TurnipMetal afc8851).
//  2) Ordered fragment write-to-read texture/buffer hazard tracker (TurnipMetal b9e4bfa).
//  3) RenderBox opaque two-plane '_RB4' (pixel formats 542 / 523) layout predicate (TurnipMetal f08e456).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace x1e_w4b {

constexpr uint32_t kMaxThreadsPerThreadgroup = 1024u;
constexpr uint32_t kRoomyBarrierWorkgroupSize = 256u;

// ---------------------------------------------------------------------------
// 1. Compute barrier + spill register optimization policy (afc8851)
// ---------------------------------------------------------------------------

struct ComputeCompileMetrics {
    bool has_barrier = false;
    uint32_t pvtmem_bytes = 0u;
    uint32_t spill_ops = 0u;      // ldp_count + stp_count
    uint32_t max_waves = 0u;
    uint32_t hw_wave_width = 64u; // 64 or 128
};

inline bool hasSpill(const ComputeCompileMetrics &m) {
    return m.pvtmem_bytes > 0u || m.spill_ops > 0u;
}

inline bool shouldTryRoomyWg256(bool is_compute,
                                bool workgroup_size_variable,
                                bool has_local_size_override,
                                bool no_barrier_wg256_flag,
                                bool env_disabled,
                                const ComputeCompileMetrics &base) {
    if (!is_compute || !workgroup_size_variable || has_local_size_override ||
        no_barrier_wg256_flag || env_disabled) {
        return false;
    }
    return base.has_barrier && hasSpill(base);
}

inline bool shouldAdoptRoomyWg256(const ComputeCompileMetrics &base,
                                  const ComputeCompileMetrics &roomy) {
    if (roomy.spill_ops < base.spill_ops) return true;
    if (roomy.spill_ops == base.spill_ops && roomy.pvtmem_bytes < base.pvtmem_bytes) return true;
    // Also adopt if private-memory bytes drop to zero while spill_ops was unpopulated.
    if (base.pvtmem_bytes > 0u && roomy.pvtmem_bytes < base.pvtmem_bytes &&
        roomy.spill_ops <= base.spill_ops) {
        return true;
    }
    return false;
}

inline uint32_t computeHardwareMaxThreads(bool has_barrier,
                                          uint32_t max_waves,
                                          bool double_threadsize) {
    if (!has_barrier) return kMaxThreadsPerThreadgroup;
    if (max_waves > 0u) {
        const uint32_t hw_width = double_threadsize ? 128u : 64u;
        const uint64_t cap = static_cast<uint64_t>(max_waves) * static_cast<uint64_t>(hw_width);
        if (cap >= kMaxThreadsPerThreadgroup) return kMaxThreadsPerThreadgroup;
        return (cap >= 64u) ? static_cast<uint32_t>(cap) : 64u;
    }
    return kRoomyBarrierWorkgroupSize;
}

enum class BarrierDispatchAction : uint8_t {
    Allow = 0,
    SpecializeRequired = 1,
    RejectInvalid = 2,
};

inline BarrierDispatchAction classifyBarrierDispatch(bool has_barrier,
                                                     uint32_t hw_max_threads,
                                                     uint64_t dispatch_threads) {
    if (dispatch_threads == 0ULL || dispatch_threads > kMaxThreadsPerThreadgroup) {
        return BarrierDispatchAction::RejectInvalid;
    }
    if (!has_barrier) return BarrierDispatchAction::Allow;
    if (dispatch_threads <= static_cast<uint64_t>(hw_max_threads)) {
        return BarrierDispatchAction::Allow;
    }
    return BarrierDispatchAction::SpecializeRequired;
}

inline bool &noWg256Slot() {
    static thread_local bool active = false;
    return active;
}

inline bool noWg256Active() { return noWg256Slot(); }

struct NoWg256Scope {
    bool prev;
    explicit NoWg256Scope(bool enable = true) : prev(noWg256Slot()) {
        if (enable) noWg256Slot() = true;
    }
    ~NoWg256Scope() { noWg256Slot() = prev; }
    NoWg256Scope(const NoWg256Scope &) = delete;
    NoWg256Scope &operator=(const NoWg256Scope &) = delete;
};

inline uint32_t &descriptorMaxThreadsSlot() {
    static thread_local uint32_t val = 0u;
    return val;
}

inline uint32_t descriptorMaxThreadsActive() { return descriptorMaxThreadsSlot(); }

struct DescriptorMaxThreadsScope {
    uint32_t prev;
    explicit DescriptorMaxThreadsScope(uint32_t maxThreads) : prev(descriptorMaxThreadsSlot()) {
        descriptorMaxThreadsSlot() = maxThreads;
    }
    ~DescriptorMaxThreadsScope() { descriptorMaxThreadsSlot() = prev; }
    DescriptorMaxThreadsScope(const DescriptorMaxThreadsScope &) = delete;
    DescriptorMaxThreadsScope &operator=(const DescriptorMaxThreadsScope &) = delete;
};

// ---------------------------------------------------------------------------
// 2. RenderBox opaque two-plane '_RB4' (542 / 523) predicate (f08e456)
// ---------------------------------------------------------------------------

constexpr uint32_t kFourCcRB4 = 0x5F524234u; // '_RB4'
constexpr uint64_t kMtlFmtRgb8_444_2P = 542ULL;
constexpr uint64_t kMtlFmtYcbcr8_444_2P_sRGB = 523ULL;

struct Rb4SurfaceSpec {
    uint64_t mtl_pixel_format = 0ULL;
    uint32_t fourcc = 0u;
    size_t plane_count = 0u;
    size_t width = 0u;
    size_t height = 0u;
    size_t plane1_width = 0u;
    size_t plane1_height = 0u;
    size_t plane0_bpe = 0u;
    size_t plane1_bpe = 0u;
};

inline bool isRb4DrawableSurface(const Rb4SurfaceSpec &s) {
    if (s.mtl_pixel_format != kMtlFmtRgb8_444_2P &&
        s.mtl_pixel_format != kMtlFmtYcbcr8_444_2P_sRGB) {
        return false;
    }
    if (s.plane_count != 2u || s.width == 0u || s.height == 0u) return false;
    if (s.plane1_width != s.width || s.plane1_height != s.height) return false;
    if (s.plane0_bpe != 1u || s.plane1_bpe != 2u) return false;
    // RenderBox uses '_RB4' (G in plane 0, B/R in plane 1). Also allow 542 with matching 1/2 BPE geometry.
    return (s.fourcc == kFourCcRB4) || (s.mtl_pixel_format == kMtlFmtRgb8_444_2P);
}

inline bool isRb4CodesSurface(uint64_t mtl_pixel_format, uint32_t fourcc) {
    return (mtl_pixel_format == kMtlFmtRgb8_444_2P) ||
           (mtl_pixel_format == kMtlFmtYcbcr8_444_2P_sRGB && fourcc == kFourCcRB4);
}

// ---------------------------------------------------------------------------
// 3. Ordered fragment write-after-read hazard tracker (b9e4bfa)
// ---------------------------------------------------------------------------

class OrderedFragmentWriteTracker {
public:
    static constexpr size_t kInlineCap = 32u;

    void reset() {
        count_ = 0u;
        overflow_ = false;
        unflushed_writes_ = false;
    }

    void onBarrier() {
        unflushed_writes_ = false;
    }

    bool hasUnflushedWrites() const { return unflushed_writes_; }

    void recordWrite(uint64_t token_id, uint64_t root_token_id = 0ULL) {
        if (token_id == 0ULL && root_token_id == 0ULL) return;
        unflushed_writes_ = true;
        if (token_id != 0ULL) addToken(token_id);
        if (root_token_id != 0ULL && root_token_id != token_id) addToken(root_token_id);
    }

    bool needsBarrierBeforeRead(uint64_t token_id, uint64_t root_token_id = 0ULL) const {
        if (!unflushed_writes_) return false;
        if (overflow_) return true;
        if (token_id == 0ULL && root_token_id == 0ULL) return false;
        for (size_t i = 0u; i < count_; ++i) {
            if ((token_id != 0ULL && written_[i] == token_id) ||
                (root_token_id != 0ULL && written_[i] == root_token_id)) {
                return true;
            }
        }
        return false;
    }

    size_t trackedCount() const { return count_; }
    bool isOverflowed() const { return overflow_; }

private:
    void addToken(uint64_t tok) {
        if (overflow_) return;
        for (size_t i = 0u; i < count_; ++i) {
            if (written_[i] == tok) return;
        }
        if (count_ < kInlineCap) {
            written_[count_++] = tok;
        } else {
            overflow_ = true;
        }
    }

    uint64_t written_[kInlineCap]{};
    size_t count_ = 0u;
    bool overflow_ = false;
    bool unflushed_writes_ = false;
};

} // namespace x1e_w4b
