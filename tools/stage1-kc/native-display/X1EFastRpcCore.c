/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EFastRpcCore.c: Pure-C FastRPC SMQ v2 + Reverse Listener (remotectl +
 * apps_std) implementation for X1E80100 ADSP sensors PD.
 *
 * Adapted from BSD-2-Clause-Patent UniXNU-j716f/package/sensors/J716fFastRpcCore.c,
 * extended with hexagonrpcd / SM8750-compatible apps_std escape (method 31 ->
 * sub-id in inbuf[0]: stat=31, ftrunc=32, frename=33), flen (10), feof (12),
 * fgets (20), fileExists (22), fremove (24 & 25), and mkdir (29).
 */
#include "X1EFastRpcCore.h"

#include <string.h>

static inline uint32_t fr_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint64_t fr_rd64(const uint8_t *p) {
    return (uint64_t)fr_rd32(p) | ((uint64_t)fr_rd32(p + 4) << 32);
}

static inline void fr_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void fr_wr64(uint8_t *p, uint64_t v) {
    fr_wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    fr_wr32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

/* =========================== SMQ v2 invoke packer =========================== */

int x1e_frpc_pack_invoke(uint8_t *dma_va, uint64_t dma_iova, uint32_t dma_cap,
                         int32_t client_id, int32_t tid, uint64_t ctx,
                         uint32_t handle, uint32_t sc,
                         const X1EFrpcArg *args,
                         X1EFrpcLayout *out_layout,
                         X1EFrpcMsg *out_msg) {
    if (!dma_va || !out_layout || !out_msg) return -22;
    const uint32_t in_cnt = x1e_frpc_sc_inbufs(sc);
    const uint32_t out_cnt = x1e_frpc_sc_outbufs(sc);
    const uint32_t n = in_cnt + out_cnt;
    if (n > X1E_FRPC_MAX_ARGS || (n > 0u && !args)) return -22;

    memset(out_layout, 0, sizeof(*out_layout));
    out_layout->in_count = in_cnt;
    out_layout->out_count = out_cnt;
    out_layout->total_count = n;

    /* Metadata layout (matches Linux drivers/misc/fastrpc.c):
     *   rpra[n] (16 B each) + list[n] (8 B each) + pages[n] (16 B each)
     *   + fdlist[16] (128 B) + crclist[64] (256 B) + poll_addr (4 B)
     * Even when n == 0, sends a 4096 B zeroed metadata page (required on SM8750/X1E).
     */
    const uint32_t rpra_off  = 0u;
    const uint32_t list_off  = rpra_off + n * 16u;
    const uint32_t pages_off = list_off + n * 8u;
    const uint32_t metalen   = pages_off + n * 16u + X1E_FRPC_MAX_FDLIST * 8u
                             + X1E_FRPC_MAX_CRCLIST * 4u + 4u;

    uint32_t cur = align_up(metalen, X1E_FRPC_ALIGN);
    if (cur < metalen || cur > dma_cap) return -12;
    for (uint32_t i = 0; i < n; ++i) {
        if (args[i].len > 0u) {
            if (cur > UINT32_MAX - (X1E_FRPC_ALIGN - 1u)) return -12;
            cur = align_up(cur, X1E_FRPC_ALIGN);
            out_layout->arg_off[i] = cur;
            out_layout->arg_len[i] = args[i].len;
            if (args[i].len > dma_cap || cur > dma_cap - args[i].len) return -12;
            cur += args[i].len;
        }
    }
    if (cur > UINT32_MAX - 4095u) return -12;
    const uint32_t aligned_sz = align_up(cur, 4096u);
    if (aligned_sz > dma_cap) return -12;

    memset(dma_va, 0, aligned_sz);
    out_layout->pkt_size = cur;
    out_layout->aligned_size = aligned_sz;

    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t len = args[i].len;
        uint8_t *rpra_p = dma_va + rpra_off + i * 16u;
        uint8_t *list_p = dma_va + list_off + i * 8u;
        uint8_t *page_p = dma_va + pages_off + i * 16u;

        fr_wr64(rpra_p + 8u, len);
        fr_wr32(list_p + 0u, len ? 1u : 0u);
        fr_wr32(list_p + 4u, i);

        if (len > 0u) {
            const uint32_t off = out_layout->arg_off[i];
            const uint64_t arg_iova = dma_iova + off;
            const uint64_t pg_start = arg_iova & ~4095ULL;
            const uint64_t pg_end   = (arg_iova + len - 1ULL) & ~4095ULL;
            const uint64_t pg_size  = (pg_end - pg_start) + 4096ULL;

            fr_wr64(rpra_p + 0u, arg_iova);
            fr_wr64(page_p + 0u, pg_start);
            fr_wr64(page_p + 8u, pg_size);

            if (i < in_cnt && args[i].ptr) {
                memcpy(dma_va + off, args[i].ptr, len);
            }
        }
    }

    out_msg->client_id = client_id;
    out_msg->tid       = tid;
    out_msg->ctx       = ctx;
    out_msg->handle    = handle;
    out_msg->sc        = sc;
    out_msg->addr      = dma_iova;
    out_msg->size      = aligned_sz;
    return 0;
}

void x1e_frpc_unpack_outputs(const uint8_t *dma_va, const X1EFrpcLayout *layout,
                             const X1EFrpcArg *args) {
    if (!dma_va || !layout || !args) return;
    for (uint32_t i = layout->in_count; i < layout->total_count; ++i) {
        if (layout->arg_len[i] > 0u && args[i].ptr) {
            memcpy(args[i].ptr, dma_va + layout->arg_off[i], layout->arg_len[i]);
        }
    }
}

int x1e_frpc_parse_rsp(const uint8_t *buf, uint32_t len, X1EFrpcRsp *out) {
    if (!buf || !out || len < 12u) return -71;
    out->ctx    = fr_rd64(buf + 0u);
    out->retval = (int32_t)fr_rd32(buf + 8u);
    out->pad    = (len >= 16u) ? fr_rd32(buf + 12u) : 0u;
    return 0;
}

/* ==================== Reverse-RPC 8-byte iobuffer codec ==================== */

int x1e_frpc_decode_inbufs(uint32_t n_inbufs, const uint8_t *wire, uint32_t wire_len,
                           X1EFrpcInBuf *out_bufs, uint32_t max_bufs) {
    if (n_inbufs > max_bufs) return -22;
    if (n_inbufs == 0u) return 0;
    if (!wire || !out_bufs) return -22;

    uint32_t pos = 0u;
    for (uint32_t i = 0; i < n_inbufs; ++i) {
        if (pos > wire_len || 4u > wire_len - pos) return -71;
        const uint32_t sz = fr_rd32(wire + pos);
        pos += 4u;
        if (sz > 0u) {
            const uint32_t rem = pos & 7u;
            if (rem) {
                const uint32_t pad = 8u - rem;
                if (pad > wire_len - pos) return -71;
                pos += pad;
            }
            if (sz > wire_len - pos) return -71;
            out_bufs[i].ptr = wire + pos;
            out_bufs[i].len = sz;
            pos += sz;
        } else {
            out_bufs[i].ptr = wire + pos;
            out_bufs[i].len = 0u;
        }
    }
    return 0;
}

uint32_t x1e_frpc_encode_outbufs(uint32_t n_outbufs, const X1EFrpcOutBuf *out_bufs,
                                 uint8_t *dst, uint32_t dst_cap) {
    if (n_outbufs == 0u) return 0u;
    if (!out_bufs || !dst) return 0u;

    uint32_t pos = 0u;
    for (uint32_t i = 0; i < n_outbufs; ++i) {
        if (pos > dst_cap || 4u > dst_cap - pos) return 0u;
        const uint32_t sz = out_bufs[i].len;
        fr_wr32(dst + pos, sz);
        pos += 4u;
        if (sz > 0u) {
            const uint32_t rem = pos & 7u;
            if (rem) {
                const uint32_t pad = 8u - rem;
                if (pad > dst_cap - pos) return 0u;
                memset(dst + pos, 0, pad);
                pos += pad;
            }
            if (sz > dst_cap - pos) return 0u;
            if (out_bufs[i].ptr) memcpy(dst + pos, out_bufs[i].ptr, sz);
            else memset(dst + pos, 0, sz);
            pos += sz;
        }
    }
    return pos;
}

/* ==================== Reverse-RPC remotectl + apps_std ==================== */

#define FRPC_LOCAL_HANDLE_APPS_STD  1u

static int cstr_valid(const X1EFrpcInBuf *b) {
    return b && b->ptr && b->len > 0u && b->ptr[b->len - 1u] == '\0';
}

static uint32_t pack_reply(uint8_t *out_wire, uint32_t cap,
                           uint32_t n_out, const X1EFrpcOutBuf *ob,
                           uint32_t *out_wire_len) {
    if (n_out == 0u) {
        *out_wire_len = 0u;
        return X1E_FRPC_AEE_SUCCESS;
    }
    const uint32_t n = x1e_frpc_encode_outbufs(n_out, ob, out_wire, cap);
    if (n == 0u) {
        *out_wire_len = 0u;
        return X1E_FRPC_AEE_ENOMEMORY;
    }
    *out_wire_len = n;
    return X1E_FRPC_AEE_SUCCESS;
}

static uint32_t handle_stat(const X1EAppsStdOps *ops, uint32_t handle, uint32_t method, uint32_t sc,
                            const char *path, uint8_t *out_wire, uint32_t out_wire_cap, uint32_t *out_wire_len) {
    if (!ops->stat_path) return X1E_FRPC_AEE_EUNSUPPORTED;
    X1EFrpcStat st = {0, 0, 0};
    const int r = ops->stat_path(ops->ctx, path, &st);
    const uint32_t rc = (r == 0) ? X1E_FRPC_AEE_SUCCESS : X1E_FRPC_AEE_ENOENT;
    if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
    if (rc != 0u) return rc;
    uint8_t out0[96];
    memset(out0, 0, sizeof(out0));
    fr_wr64(out0 + 0u,  0ULL);    /* tsz */
    fr_wr64(out0 + 8u,  1ULL);    /* dev */
    fr_wr64(out0 + 16u, st.ino);  /* ino */
    fr_wr32(out0 + 24u, st.mode); /* mode */
    fr_wr32(out0 + 28u, 1u);      /* nlink */
    fr_wr64(out0 + 32u, 0ULL);    /* rdev */
    fr_wr64(out0 + 40u, st.size); /* size */
    X1EFrpcOutBuf ob[1] = { {out0, 96u} };
    return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
}

uint32_t x1e_frpc_dispatch_reverse(const X1EAppsStdOps *ops,
                                   uint32_t handle, uint32_t sc,
                                   const uint8_t *in_wire, uint32_t in_wire_len,
                                   uint8_t *out_wire, uint32_t out_wire_cap,
                                   uint32_t *out_wire_len) {
    if (!out_wire_len) return X1E_FRPC_AEE_EBADPARM;
    *out_wire_len = 0u;

    const uint32_t method  = x1e_frpc_sc_method(sc);
    const uint32_t n_in    = x1e_frpc_sc_inbufs(sc);
    const uint32_t n_out   = x1e_frpc_sc_outbufs(sc);
    X1EFrpcInBuf ib[X1E_FRPC_MAX_ARGS];
    memset(ib, 0, sizeof(ib));
    if (n_in > X1E_FRPC_MAX_ARGS ||
        x1e_frpc_decode_inbufs(n_in, in_wire, in_wire_len, ib, X1E_FRPC_MAX_ARGS) != 0) {
        return X1E_FRPC_AEE_EBADPARM;
    }

    /* ---- Handle 0: remotectl (open/close local interfaces) ---- */
    if (handle == X1E_FRPC_HANDLE_REMOTECTL) {
        if (method == 0u && n_in >= 2u && ib[0].len >= 8u && cstr_valid(&ib[1])) {
            const char *name = (const char *)ib[1].ptr;
            const uint32_t dlerr_cap = fr_rd32(ib[0].ptr + 4u);
            uint32_t out_handle = 0u;
            uint32_t dl_ret = 0u;
            uint32_t rc = X1E_FRPC_AEE_SUCCESS;
            if (strcmp(name, "apps_std") == 0) {
                out_handle = FRPC_LOCAL_HANDLE_APPS_STD;
                dl_ret = 0u;
            } else {
                out_handle = 0u;
                dl_ret = X1E_FRPC_AEE_EUNSUPPORTED;
                rc = X1E_FRPC_AEE_EUNSUPPORTED;
            }
            if (ops && ops->log_call) ops->log_call(ops->ctx, handle, method, dlerr_cap, name, rc);
            if (n_out >= 2u) {
                const uint32_t hdr = (dlerr_cap > 0u) ? 24u : 20u;
                if (dlerr_cap > out_wire_cap || hdr > out_wire_cap - dlerr_cap) {
                    return X1E_FRPC_AEE_ENOMEMORY;
                }
                fr_wr32(out_wire + 0u,  8u);
                fr_wr32(out_wire + 4u,  0u);
                fr_wr32(out_wire + 8u,  out_handle);
                fr_wr32(out_wire + 12u, dl_ret);
                fr_wr32(out_wire + 16u, dlerr_cap);
                if (dlerr_cap > 0u) {
                    fr_wr32(out_wire + 20u, 0u);
                    memset(out_wire + 24u, 0, dlerr_cap);
                }
                *out_wire_len = hdr + dlerr_cap;
            }
            return rc;
        }
        if (method == 1u) {
            const uint32_t dlerr_cap = (n_in >= 1u && ib[0].len >= 8u)
                                           ? fr_rd32(ib[0].ptr + 4u)
                                           : ((n_in >= 1u && ib[0].len >= 4u) ? fr_rd32(ib[0].ptr) : 0u);
            if (n_out >= 2u) {
                if (dlerr_cap > out_wire_cap || 16u > out_wire_cap - dlerr_cap) {
                    return X1E_FRPC_AEE_ENOMEMORY;
                }
                fr_wr32(out_wire + 0u,  4u);
                fr_wr32(out_wire + 4u,  0u);
                fr_wr32(out_wire + 8u,  0u);
                fr_wr32(out_wire + 12u, dlerr_cap);
                if (dlerr_cap > 0u) memset(out_wire + 16u, 0, dlerr_cap);
                *out_wire_len = 16u + dlerr_cap;
            }
            return X1E_FRPC_AEE_SUCCESS;
        }
        return X1E_FRPC_AEE_EUNSUPPORTED;
    }

    /* ---- Handle 1: apps_std ---- */
    if (handle != FRPC_LOCAL_HANDLE_APPS_STD || !ops) {
        const char *tag = (n_in >= 2u && cstr_valid(&ib[1])) ? (const char *)ib[1].ptr : "unknown_handle";
        if (ops && ops->log_call) ops->log_call(ops->ctx, handle, method, sc, tag, X1E_FRPC_AEE_EUNSUPPORTED);
        return X1E_FRPC_AEE_EUNSUPPORTED;
    }

    switch (method) {
    case 0u: { /* apps_std_fopen(path, mode -> fd) */
        if (n_in < 3u || !cstr_valid(&ib[1]) || !cstr_valid(&ib[2]) || !ops->open_file) {
            return X1E_FRPC_AEE_EBADPARM;
        }
        const char *path = (const char *)ib[1].ptr;
        const char *mode = (const char *)ib[2].ptr;
        const int fd = ops->open_file(ops->ctx, path, mode);
        const uint32_t rc = (fd >= 0) ? X1E_FRPC_AEE_SUCCESS : X1E_FRPC_AEE_ENOENT;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
        if (rc != 0u) return rc;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)fd);
        X1EFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 2u: { /* apps_std_fflush(fd) */
        if (n_out > 0u) {
            uint8_t z[4] = {0};
            X1EFrpcOutBuf ob[1] = { {z, 0u} };
            (void)pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
        }
        return X1E_FRPC_AEE_SUCCESS;
    }
    case 3u: { /* apps_std_fclose(fd) */
        if (n_in < 1u || ib[0].len < 4u || !ops->close_file) return X1E_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr);
        return ops->close_file(ops->ctx, fd) == 0 ? X1E_FRPC_AEE_SUCCESS : X1E_FRPC_AEE_EFAILED;
    }
    case 4u: { /* apps_std_fread(fd, buf_size -> {written, is_eof}, data[buf_size]) */
        if (n_in < 1u || ib[0].len < 8u || !ops->read_file) return X1E_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        const uint32_t want = fr_rd32(ib[0].ptr + 4u);
        const uint32_t data_off = 24u;
        if (want > out_wire_cap || data_off > out_wire_cap - want) return X1E_FRPC_AEE_ENOMEMORY;
        uint32_t got = 0u;
        int eof = 0;
        if (ops->read_file(ops->ctx, fd, out_wire + data_off, want, &got, &eof) != 0) {
            return X1E_FRPC_AEE_EFAILED;
        }
        if (got < want) memset(out_wire + data_off + got, 0, want - got);
        fr_wr32(out_wire + 0u,  8u);
        fr_wr32(out_wire + 4u,  0u);
        fr_wr32(out_wire + 8u,  got);
        fr_wr32(out_wire + 12u, eof ? 1u : 0u);
        fr_wr32(out_wire + 16u, want);
        fr_wr32(out_wire + 20u, 0u);
        *out_wire_len = data_off + want;
        return X1E_FRPC_AEE_SUCCESS;
    }
    case 5u: { /* apps_std_fwrite(fd, data -> {written, is_eof}) */
        if (n_in < 2u || ib[0].len < 4u || !ops->write_file) return X1E_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        uint32_t wr = 0u;
        if (ops->write_file(ops->ctx, fd, ib[1].ptr, ib[1].len, &wr) != 0) {
            return X1E_FRPC_AEE_EFAILED;
        }
        uint8_t out0[8];
        fr_wr32(out0 + 0u, wr);
        fr_wr32(out0 + 4u, 0u);
        X1EFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 8u: { /* apps_std_ftell(fd -> pos) */
        if (n_in < 1u || ib[0].len < 4u || !ops->tell_file) return X1E_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        int32_t pos = 0;
        if (ops->tell_file(ops->ctx, fd, &pos) != 0) return X1E_FRPC_AEE_EFAILED;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)pos);
        X1EFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 9u: { /* apps_std_fseek(fd, offset, whence) */
        if (n_in < 1u || ib[0].len < 12u || !ops->seek_file) return X1E_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        const int32_t off = (int32_t)fr_rd32(ib[0].ptr + 4u);
        const uint32_t whence = fr_rd32(ib[0].ptr + 8u);
        return ops->seek_file(ops->ctx, fd, off, whence) == 0
                   ? X1E_FRPC_AEE_SUCCESS
                   : X1E_FRPC_AEE_EFAILED;
    }
    case 10u: { /* apps_std_flen(fd -> u64 len) — Hexagon IDL standard ID 10 */
        if (n_in < 1u || ib[0].len < 4u || !ops->len_file) return X1E_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        uint64_t flen = 0ULL;
        if (ops->len_file(ops->ctx, fd, &flen) != 0) return X1E_FRPC_AEE_EFAILED;
        uint8_t out0[8];
        fr_wr64(out0, flen);
        X1EFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 12u: { /* apps_std_feof(fd -> u32 eof) or legacy flen if out size expects 8 */
        if (n_in < 1u || ib[0].len < 4u) return X1E_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        int eof = 0;
        if (ops->eof_file && ops->eof_file(ops->ctx, fd, &eof) == 0) {
            uint8_t out0[4];
            fr_wr32(out0, eof ? 1u : 0u);
            X1EFrpcOutBuf ob[1] = { {out0, 4u} };
            return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
        }
        return X1E_FRPC_AEE_EFAILED;
    }
    case 15u: { /* apps_std_print_string(str) */
        const char *str = (n_in >= 2u && cstr_valid(&ib[1])) ? (const char *)ib[1].ptr : "";
        if (ops->log_call) ops->log_call(ops->ctx, handle, 15u, sc, str, X1E_FRPC_AEE_SUCCESS);
        return X1E_FRPC_AEE_SUCCESS;
    }
    case 16u: { /* apps_std_getenv(name -> valLenReq, val[valLen]) */
        if (n_in < 2u || ib[0].len < 8u || !cstr_valid(&ib[1])) return X1E_FRPC_AEE_EBADPARM;
        const uint32_t val_cap = fr_rd32(ib[0].ptr + 4u);
        const char *name = (const char *)ib[1].ptr;
        const char *val_str = NULL;
        if (strcmp(name, "ADSP_LIBRARY_PATH") == 0 || strcmp(name, "DSP_LIBRARY_PATH") == 0) {
            val_str = "/usr/local/lib/dsp;/private/var/firmware/qcom/x1e80100/LENOVO/83ED/dsp";
        }
        if (!val_str) {
            if (ops->log_call) ops->log_call(ops->ctx, handle, 16u, sc, name, X1E_FRPC_AEE_ENOENT);
            return X1E_FRPC_AEE_ENOENT;
        }
        const uint32_t need = (uint32_t)strlen(val_str) + 1u;
        if (val_cap > out_wire_cap || 16u > out_wire_cap - val_cap) return X1E_FRPC_AEE_ENOMEMORY;
        if (ops->log_call) ops->log_call(ops->ctx, handle, 16u, sc, name, X1E_FRPC_AEE_SUCCESS);
        fr_wr32(out_wire + 0u, 4u);
        fr_wr32(out_wire + 4u, 0u);
        fr_wr32(out_wire + 8u, need);
        fr_wr32(out_wire + 12u, val_cap);
        if (val_cap > 0u) {
            memset(out_wire + 16u, 0, val_cap);
            const uint32_t cpy = (need <= val_cap) ? need : (val_cap - 1u);
            if (cpy > 0u) memcpy(out_wire + 16u, val_str, cpy);
        }
        *out_wire_len = 16u + val_cap;
        return X1E_FRPC_AEE_SUCCESS;
    }
    case 19u: { /* apps_std_fopen_with_env(env, delim, name, mode -> fd) */
        if (n_in < 5u || !cstr_valid(&ib[3]) || !cstr_valid(&ib[4]) || !ops->open_file) {
            return X1E_FRPC_AEE_EBADPARM;
        }
        const char *name = (const char *)ib[3].ptr;
        const char *mode = (const char *)ib[4].ptr;
        const int fd = ops->open_file(ops->ctx, name, mode);
        const uint32_t rc = (fd >= 0) ? X1E_FRPC_AEE_SUCCESS : X1E_FRPC_AEE_ENOENT;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, name, rc);
        if (rc != 0u) return rc;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)fd);
        X1EFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 20u: { /* apps_std_fgets(fd, buf_size -> {eof}, line[buf_size]) */
        if (n_in < 1u || ib[0].len < 8u || !ops->read_file) return X1E_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        const uint32_t want = fr_rd32(ib[0].ptr + 4u);
        if (want == 0u) return X1E_FRPC_AEE_EBADPARM;
        const uint32_t data_off = 20u; /* [u32 4][pad 4][u32 eof](12) + [u32 want](16) + [pad 4](20) */
        if (want > out_wire_cap || data_off > out_wire_cap - want) return X1E_FRPC_AEE_ENOMEMORY;
        uint8_t *dst = out_wire + data_off;
        memset(dst, 0, want);
        uint32_t pos = 0u;
        int eof = 0;
        while (pos + 1u < want) {
            uint32_t got = 0u;
            uint8_t ch = 0u;
            if (ops->read_file(ops->ctx, fd, &ch, 1u, &got, &eof) != 0) return X1E_FRPC_AEE_EFAILED;
            if (got == 0u) { eof = 1; break; }
            dst[pos++] = ch;
            if (ch == '\n') break;
        }
        dst[pos] = '\0';
        fr_wr32(out_wire + 0u, 4u);
        fr_wr32(out_wire + 4u, 0u);
        fr_wr32(out_wire + 8u, (pos == 0u && eof) ? 1u : 0u);
        fr_wr32(out_wire + 12u, want);
        fr_wr32(out_wire + 16u, 0u);
        *out_wire_len = data_off + want;
        return X1E_FRPC_AEE_SUCCESS;
    }
    case 22u: { /* apps_std_fileExists(path -> u8 exists) */
        if (n_in < 2u || !cstr_valid(&ib[1]) || !ops->stat_path) return X1E_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        X1EFrpcStat st = {0, 0, 0};
        const uint8_t exists = (ops->stat_path(ops->ctx, path, &st) == 0) ? 1u : 0u;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, exists ? 0u : X1E_FRPC_AEE_ENOENT);
        uint8_t out0[4] = {exists, 0, 0, 0};
        X1EFrpcOutBuf ob[1] = { {out0, 1u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 24u:
    case 25u: { /* apps_std_fremove(path) */
        if (n_in < 2u || !cstr_valid(&ib[1])) return X1E_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, 0u);
        if (ops->remove_path) (void)ops->remove_path(ops->ctx, path);
        return X1E_FRPC_AEE_SUCCESS;
    }
    case 26u: { /* apps_std_opendir(path -> u64 dir) */
        if (n_in < 2u || !cstr_valid(&ib[1]) || !ops->open_dir) return X1E_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        const int dd = ops->open_dir(ops->ctx, path);
        const uint32_t rc = (dd >= 0) ? X1E_FRPC_AEE_SUCCESS : X1E_FRPC_AEE_ENOENT;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
        if (rc != 0u) return rc;
        uint8_t out0[8];
        fr_wr64(out0, (uint64_t)(uint32_t)dd);
        X1EFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 27u: { /* apps_std_closedir(u64 dir) */
        if (n_in < 1u || ib[0].len < 8u || !ops->close_dir) return X1E_FRPC_AEE_EBADPARM;
        const int dd = (int)(uint32_t)fr_rd64(ib[0].ptr);
        return ops->close_dir(ops->ctx, dd) == 0 ? X1E_FRPC_AEE_SUCCESS : X1E_FRPC_AEE_EFAILED;
    }
    case 28u: { /* apps_std_readdir(u64 dir -> {u32 ino, char name[255], u32 is_eof}) = 264 B */
        if (n_in < 1u || ib[0].len < 8u || !ops->read_dir) return X1E_FRPC_AEE_EBADPARM;
        const int dd = (int)(uint32_t)fr_rd64(ib[0].ptr);
        uint8_t out0[264];
        memset(out0, 0, sizeof(out0));
        uint32_t ino = 0u;
        int eof = 1;
        if (ops->read_dir(ops->ctx, dd, (char *)(out0 + 4u), 255u, &ino, &eof) != 0) {
            return X1E_FRPC_AEE_EFAILED;
        }
        fr_wr32(out0 + 0u, ino);
        fr_wr32(out0 + 260u, eof ? 1u : 0u);
        X1EFrpcOutBuf ob[1] = { {out0, 264u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 29u: { /* apps_std_mkdir(path, mode) */
        const char *path = (n_in >= 2u && cstr_valid(&ib[1])) ? (const char *)ib[1].ptr : "mkdir";
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, 0u);
        return X1E_FRPC_AEE_SUCCESS;
    }
    case 31u: {
        /* Hexagon QAIC escape: method == 31 encodes real method ID in ib[0][0..3]:
         *   31 = apps_std_stat(path -> 96 B STAT)
         *   32 = apps_std_ftrunc(fd, pos)
         *   33 = apps_std_frename(old, new)
         * Also tolerate direct stat where ib[0] is length and ib[1] is path.
         */
        uint32_t sub = 31u;
        if (n_in >= 1u && ib[0].len >= 4u) {
            const uint32_t w0 = fr_rd32(ib[0].ptr);
            if (w0 >= 31u && w0 <= 40u) sub = w0;
        }
        if (sub == 31u) {
            if (n_in < 2u || !cstr_valid(&ib[1])) return X1E_FRPC_AEE_EBADPARM;
            return handle_stat(ops, handle, 31u, sc, (const char *)ib[1].ptr,
                               out_wire, out_wire_cap, out_wire_len);
        }
        if (sub == 32u) { /* apps_std_ftrunc */
            if (ops->log_call) ops->log_call(ops->ctx, handle, 32u, sc, "ftrunc", 0u);
            return X1E_FRPC_AEE_SUCCESS;
        }
        if (sub == 33u) { /* apps_std_frename(old, new) */
            if (n_in < 3u || !cstr_valid(&ib[1]) || !cstr_valid(&ib[2])) return X1E_FRPC_AEE_EBADPARM;
            const char *oldp = (const char *)ib[1].ptr;
            const char *newp = (const char *)ib[2].ptr;
            if (ops->log_call) ops->log_call(ops->ctx, handle, 33u, sc, oldp, 0u);
            if (ops->rename_path) (void)ops->rename_path(ops->ctx, oldp, newp);
            return X1E_FRPC_AEE_SUCCESS;
        }
        if (ops->log_call) ops->log_call(ops->ctx, handle, sub, sc, "escape_unhandled", X1E_FRPC_AEE_EUNSUPPORTED);
        return X1E_FRPC_AEE_EUNSUPPORTED;
    }
    default:
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, "unhandled_method", X1E_FRPC_AEE_EUNSUPPORTED);
        return X1E_FRPC_AEE_EUNSUPPORTED;
    }
}
