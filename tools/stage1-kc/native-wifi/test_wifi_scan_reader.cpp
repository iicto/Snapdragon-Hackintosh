// Host ASan/UBSan unit tests for per-thread Apple80211 scan result cursors (WifiScanReader.h).
#include "WifiScanReader.h"

#include <assert.h>
#include <stdio.h>

int main()
{
    using namespace x1e_wifi;

    // 1. 两个并发读取线程互不干扰：Reader B 的 SCAN_REQ 不重置 Reader A 的游标
    {
        ScanReaderTable t{};
        constexpr uint64_t kA = 0x1001ULL;
        constexpr uint64_t kB = 0x2002ULL;

        ScanReader *ra = t.acquire(kA);
        assert(ra && ra->cursor == 0u);
        ra->cursor = 1u;
        assert(t.hasActive());
        assert(t.hasOtherActive(kB));
        assert(!t.hasOtherActive(kA));

        // Reader B 重置自身游标，不应影响 Reader A
        t.resetReader(kB);
        ra = t.acquire(kA);
        assert(ra && ra->cursor == 1u);

        // Reader B 开始独立读取
        ScanReader *rb = t.acquire(kB);
        assert(rb && rb->cursor == 0u);
        rb->cursor = 1u;
        ra->cursor = 2u;
        assert(t.acquire(kB)->cursor == 1u);
        assert(t.acquire(kA)->cursor == 2u);

        // Reader A 读完释放，Reader B 仍继续
        t.release(kA);
        assert(t.hasActive());
        assert(!t.hasOtherActive(kB));
        assert(t.acquire(kB)->cursor == 1u);
        t.release(kB);
        assert(!t.hasActive());
    }

    // 2. 2-tick 标记清除：放弃读取的孤儿线程被自动回收，活跃进展线程保留
    {
        ScanReaderTable t{};
        constexpr uint64_t kA = 0x1001ULL;
        constexpr uint64_t kB = 0x2002ULL;
        t.acquire(kA)->cursor = 1u;
        t.acquire(kB)->cursor = 1u;

        t.sweepStale(); // tick 1: 两者均标 stale
        assert(t.hasActive());
        assert(t.acquire(kA)->cursor == 1u); // A 有进展，清除 stale 标记
        t.sweepStale(); // tick 2: B 被回收，A 再次标 stale
        assert(t.hasActive());
        assert(!t.hasOtherActive(kA));
        t.sweepStale(); // tick 3: A 无进展也被回收
        assert(!t.hasActive());
    }

    // 3. 超过 kScanReadersMax 槽位时优先淘汰 stale，其次淘汰 LRU；clearAll 清空所有槽位
    {
        ScanReaderTable t{};
        for (uint64_t i = 1ULL; i <= kScanReadersMax + 2ULL; ++i) {
            ScanReader *r = t.acquire(0x3000ULL + i);
            assert(r && r->cursor == 0u);
            r->cursor = static_cast<uint32_t>(i);
        }
        assert(t.hasActive());
        // 最老的 0x3001 与 0x3002 应已被淘汰，最新的应保留
        assert(t.acquire(0x3000ULL + kScanReadersMax + 2ULL)->cursor == kScanReadersMax + 2u);
        t.clearAll();
        assert(!t.hasActive());
    }

    puts("test_wifi_scan_reader: all assertions passed");
    return 0;
}
