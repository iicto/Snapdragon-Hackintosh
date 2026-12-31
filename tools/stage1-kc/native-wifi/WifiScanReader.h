// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// WifiScanReader.h: 每调用线程独立的 Apple80211 扫描结果游标表
// 借鉴 onepluspad-2pro-macos PR #1131：解决 airportd、控制中心与系统设置并发读取
// kScanResult 时共用单一全局 gScanCursor 导致的列表错乱、重复条目或提前截断问题。
// 纯 C++17 无外部依赖，可直接进行宿主机 ASan/UBSan 单元测试。

#ifndef X1E_WIFI_SCAN_READER_H
#define X1E_WIFI_SCAN_READER_H

#include <stdint.h>

namespace x1e_wifi {

static constexpr uint32_t kScanReadersMax = 8u;

struct ScanReader {
    uint64_t readerId = 0ULL;
    uint32_t cursor   = 0u;
    uint32_t order    = 0u;
    bool     active   = false;
    bool     stale    = false; // 2-tick 标记清除，防止放弃读取的线程永久占槽
};

struct ScanReaderTable {
    ScanReader slots[kScanReadersMax]{};
    uint32_t   accessOrder = 0u;

    // 清除全部活跃游标（用于 SCANCACHE_CLEAR、断电或彻底重置）
    void clearAll()
    {
        for (uint32_t i = 0u; i < kScanReadersMax; ++i)
            slots[i] = ScanReader{};
    }

    // 仅重置指定线程的游标（用于该线程发起新的 SCAN_REQ，不打断其他并发读取线程）
    void resetReader(uint64_t readerId)
    {
        for (uint32_t i = 0u; i < kScanReadersMax; ++i) {
            if (slots[i].active && slots[i].readerId == readerId) {
                slots[i] = ScanReader{};
                return;
            }
        }
    }

    // 查询是否存在任意活跃读取线程
    bool hasActive() const
    {
        for (uint32_t i = 0u; i < kScanReadersMax; ++i) {
            if (slots[i].active)
                return true;
        }
        return false;
    }

    // 查询是否存在除 readerId 以外的其他活跃读取线程
    bool hasOtherActive(uint64_t readerId) const
    {
        for (uint32_t i = 0u; i < kScanReadersMax; ++i) {
            if (slots[i].active && slots[i].readerId != readerId)
                return true;
        }
        return false;
    }

    // 获取或分配指定线程的游标槽位（满槽时优先淘汰 stale 槽，其次淘汰最久未访问的 LRU 槽）
    ScanReader *acquire(uint64_t readerId)
    {
        int freeIdx = -1;
        int staleIdx = -1;
        int lruIdx = 0;

        for (uint32_t i = 0u; i < kScanReadersMax; ++i) {
            if (slots[i].active && slots[i].readerId == readerId) {
                slots[i].stale = false;
                slots[i].order = ++accessOrder;
                return &slots[i];
            }
            if (!slots[i].active && freeIdx < 0)
                freeIdx = static_cast<int>(i);
            if (slots[i].active && slots[i].stale) {
                if (staleIdx < 0 || slots[i].order < slots[staleIdx].order)
                    staleIdx = static_cast<int>(i);
            }
            if (slots[i].order < slots[lruIdx].order)
                lruIdx = static_cast<int>(i);
        }

        const int target = (freeIdx >= 0) ? freeIdx : ((staleIdx >= 0) ? staleIdx : lruIdx);
        slots[target] = ScanReader{ readerId, 0u, ++accessOrder, true, false };
        return &slots[target];
    }

    // 释放指定线程槽位（读到列表尾或 copyOut 失败时调用，防止空占）
    void release(uint64_t readerId)
    {
        resetReader(readerId);
    }

    // 2-tick 标记清除：第 1 次扫描完成标 stale，第 2 次仍无进展则回收
    void sweepStale()
    {
        for (uint32_t i = 0u; i < kScanReadersMax; ++i) {
            if (!slots[i].active)
                continue;
            if (slots[i].stale)
                slots[i] = ScanReader{};
            else
                slots[i].stale = true;
        }
    }
};

} // namespace x1e_wifi

#endif // X1E_WIFI_SCAN_READER_H
