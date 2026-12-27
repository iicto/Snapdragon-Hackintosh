/* Host ASan/UBSan unit tests for X1EFastRpcCore.c integer overflow and codec bounds. */
#include "X1EFastRpcCore.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void test_decode_bounds_and_overflow(void) {
    X1EFrpcInBuf out[4];

    /* Truncated 3-byte wire (< 4 byte header) */
    uint8_t tiny[3] = {1, 0, 0};
    assert(x1e_frpc_decode_inbufs(1u, tiny, sizeof(tiny), out, 4u) == -71);

    /* Non-zero sz right at byte 4 where 8-byte alignment pad (4 bytes) exceeds wire_len */
    uint8_t pad_overflow[6] = {1, 0, 0, 0, 0xAA, 0xBB};
    assert(x1e_frpc_decode_inbufs(1u, pad_overflow, sizeof(pad_overflow), out, 4u) == -71);

    /* sz = UINT32_MAX must fail cleanly without wrapping */
    uint8_t max_sz[16];
    memset(max_sz, 0xFF, sizeof(max_sz));
    assert(x1e_frpc_decode_inbufs(1u, max_sz, sizeof(max_sz), out, 4u) == -71);

    /* Valid mixed 0-len and non-0-len round-trip */
    uint8_t p1[3] = {0x11, 0x22, 0x33};
    uint8_t p3[5] = {0x44, 0x55, 0x66, 0x77, 0x88};
    X1EFrpcOutBuf enc[3] = {
        { p1, sizeof(p1) },
        { NULL, 0u },
        { p3, sizeof(p3) },
    };
    uint8_t wire[64];
    uint32_t wlen = x1e_frpc_encode_outbufs(3u, enc, wire, sizeof(wire));
    assert(wlen > 0u && wlen <= sizeof(wire));
    assert(x1e_frpc_decode_inbufs(3u, wire, wlen, out, 4u) == 0);
    assert(out[0].len == 3u && memcmp(out[0].ptr, p1, 3u) == 0);
    assert(out[1].len == 0u);
    assert(out[2].len == 5u && memcmp(out[2].ptr, p3, 5u) == 0);

    /* Every truncated capacity < wlen must safely return 0 */
    for (uint32_t cap = 0u; cap < wlen; ++cap) {
        uint8_t small[64];
        assert(x1e_frpc_encode_outbufs(3u, enc, small, cap) == 0u);
    }
}

static void test_encode_overflow_and_pack_invoke(void) {
    uint8_t buf[32];
    X1EFrpcOutBuf huge[1] = { { buf, UINT32_MAX } };
    assert(x1e_frpc_encode_outbufs(1u, huge, buf, sizeof(buf)) == 0u);

    /* Second buffer after an unaligned offset where pad would exceed dst_cap */
    X1EFrpcOutBuf two[2] = { { buf, 1u }, { buf, 1u } };
    /* First takes 4 (hdr) + 4 (pad) + 1 (data) = 9; second needs 4 (hdr -> pos=13) + 3 (pad -> 16) + 1 = 17 */
    assert(x1e_frpc_encode_outbufs(2u, two, buf, 13u) == 0u);
    assert(x1e_frpc_encode_outbufs(2u, two, buf, 15u) == 0u);
    assert(x1e_frpc_encode_outbufs(2u, two, buf, 16u) == 0u);
    assert(x1e_frpc_encode_outbufs(2u, two, buf, 17u) == 17u);

    /* pack_invoke with huge arg length approaching UINT32_MAX must reject without align_up wrap */
    uint8_t dma[8192];
    X1EFrpcArg args[2] = { { dma, 16u }, { dma, UINT32_MAX - 10u } };
    X1EFrpcLayout layout;
    X1EFrpcMsg msg;
    uint32_t sc = x1e_frpc_scalars(1u, 2u, 0u);
    assert(x1e_frpc_pack_invoke(dma, 0x100000ULL, sizeof(dma), 1, 1, 42ULL, 1u, sc, args, &layout, &msg) == -12);
    /* dma_cap smaller than aligned 4096 metadata page -> -12 */
    assert(x1e_frpc_pack_invoke(dma, 0x100000ULL, 1024u, 1, 1, 42ULL, 1u, 0u, NULL, &layout, &msg) == -12);
    /* Valid invoke */
    X1EFrpcArg ok_args[1] = { { (void *)"hi", 3u } };
    assert(x1e_frpc_pack_invoke(dma, 0x100000ULL, sizeof(dma), 1, 2, 99ULL, 3u,
                                x1e_frpc_scalars(2u, 1u, 0u), ok_args, &layout, &msg) == 0);
    assert(layout.aligned_size == 4096u);
}

int main(void) {
    test_decode_bounds_and_overflow();
    test_encode_overflow_and_pack_invoke();
    printf("test_fastrpc_core: all assertions passed\n");
    return 0;
}
