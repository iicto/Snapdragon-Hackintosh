# SPDX-License-Identifier: MIT
"""Prepare staged pm4-a740 sources with Mode 9 deferred submit-end sync,
Depth+Color FB-fetch barrier fixes, SYSMEM barrier/coalescing guards, and
one-time diagnostic environment configuration (removing hot-path VFS polling)."""

import argparse
from pathlib import Path


def replace_once(source: str, marker: str, replacement: str) -> str:
    count = source.count(marker)
    if count != 1:
        raise ValueError(f"pm4 source mismatch: expected 1 occurrence (found {count}) of {marker[:80]!r}")
    return source.replace(marker, replacement, 1)


def prepare_ib_writer_header(text: str) -> str:
    # Track dirty domains at exact packet emission time in inline emit_pkt7()
    # (moved into ib_writer.hpp by NativeMetal-x1e-fix-depth-mips.patch).
    text = replace_once(
        text,
        """        if (opcode == CP_MEM_WRITE || opcode == CP_REG_TO_MEM || opcode == CP_MEMCPY) {
            dirty_cp_mem_write_ = true;
        } else if (opcode == CP_WAIT_MEM_WRITES) {
            dirty_cp_mem_write_ = false;
        }
        const NmEmitStatus st = claim_ib1_words(1u + count);
        if (st != NM_EMIT_OK) return st;""",
        """        const NmEmitStatus st = claim_ib1_words(1u + count);
        if (st != NM_EMIT_OK) return st;
        if (opcode == CP_MEM_WRITE || opcode == CP_REG_TO_MEM || opcode == CP_MEMCPY ||
            opcode == CP_MEM_TO_MEM) {
            dirty_cp_mem_write_ = true;
        } else if (opcode == CP_WAIT_MEM_WRITES) {
            dirty_cp_mem_write_ = false;
        } else if (opcode == CP_BLIT) {
            // Adreno A7xx A2D CP_BLIT (BLIT_OP_SCALE) writes destination pixels through CCU color
            // cache (Mesa tu_clear_blit.cc:2489-2494, 5882-5886). Mark both dirty_blit_ and
            // dirty_ccu_color_ here so submit-end sync always flushes CCU color before kernel
            // epilogue's CCU_INVALIDATE_COLOR discards dirty lines.
            dirty_blit_ = true;
            dirty_ccu_color_ = true;
            barrier_ccu_flushed_ = false;
            barrier_color_flushed_ = false;
        } else if (opcode == CP_EXEC_CS || opcode == CP_EXEC_CS_INDIRECT) {
            dirty_uche_writes_ = true;
            barrier_uche_flushed_ = false;
        }""",
    )

    # Marking any dirty domain must clear the corresponding barrier_*_flushed_ bit
    # so submit-end sync and follow-up barriers never skip CCU_CLEAN_COLOR /
    # CCU_CLEAN_DEPTH / CCU_RESOLVE_CLEAN / CACHE_CLEAN.
    text = replace_once(
        text,
        """    // X1E_TRACKA_STATE: fine-grained dirty domains & lightweight SYSMEM chain state
    void mark_ccu_color_dirty() { dirty_ccu_color_ = true; }
    void mark_ccu_depth_dirty() { dirty_ccu_depth_ = true; }
    void mark_uche_write_dirty() { dirty_uche_writes_ = true; }
    void mark_blit_dirty() { dirty_blit_ = true; }""",
        """    // Marking any dirty domain clears the matching barrier_*_flushed_ state so
    // submit-end sync and follow-up barriers never elide required CCU/UCHE cleans.
    void mark_ccu_color_dirty() { dirty_ccu_color_ = true; barrier_ccu_flushed_ = false; barrier_color_flushed_ = false; }
    void mark_ccu_depth_dirty() { dirty_ccu_depth_ = true; barrier_ccu_flushed_ = false; }
    void mark_uche_write_dirty() { dirty_uche_writes_ = true; barrier_uche_flushed_ = false; }
    void mark_blit_dirty() { dirty_blit_ = true; barrier_ccu_flushed_ = false; }""",
    )
    return text


def prepare_emitter(text: str) -> str:
    text = replace_once(
        text,
        "#include <cstring>\n",
        "#include <cstring>\n#include <mutex>\n",
    )

    # Eliminate 2-second hot-path fopen("/Library/GPUBundles/x1e_ws_*") polling
    # and clock_gettime traps across all processes (including sandboxed apps).
    # Read explicit diagnostic env vars once at process init via std::call_once.
    ws_poll_start = "// X1E_WS_GMEM_LIVE_TOGGLE: 2-second cached runtime mode from /Library/GPUBundles/x1e_ws_gmem_mode\n"
    ws_poll_end = """bool pre_vsc_fb_guard_disabled() {
    const uint32_t m = x1e_ws_gmem_live_mode();
    if (m == 1u || m == 2u) return true;
    static const bool disabled = []() {
        const char *env = std::getenv("NM_DISABLE_PRE_VSC_FB_GUARD");
        return env && env[0] == '1';
    }();
    return disabled;
}"""
    i0 = text.find(ws_poll_start)
    i1 = text.find(ws_poll_end)
    if i0 < 0 or i1 < 0 or i1 <= i0 or text.count(ws_poll_start) != 1 or text.count(ws_poll_end) != 1:
        raise ValueError("pm4 source mismatch: could not locate unique VFS polling block")
    old_ws_poll = text[i0 : i1 + len(ws_poll_end)]

    new_ws_poll = """// One-time process-init diagnostic env configuration (zero hot-path VFS polling).
} // anonymous namespace
std::atomic<int> g_x1e_ws_prof_rem{0};
namespace {
std::once_flag g_x1e_diag_once;
uint32_t g_x1e_gmem_mode_val = 9u;     // Validated production modes: 0 (standard GMEM) or 9 (SYSMEM turbo)
uint32_t g_x1e_sysmem_opt_flags_val = 63u; // Production SYSMEM optimization bitmask (all 6 bits enabled)
bool g_x1e_ws_blur_gmem_val = false;   // Opt-in single-tile offscreen blur GMEM (default OFF)
bool g_x1e_disable_submit_end_lazy_sync_val = false;

void x1e_ws_init_diag_env() {
    std::call_once(g_x1e_diag_once, []() {
        if (const char *env = std::getenv("X1E_METAL_GMEM_MODE")) {
            if (env[0] == '0' && env[1] == '\\0') {
                g_x1e_gmem_mode_val = 0u;
            } else if (std::strcmp(env, "gmem") == 0 || std::strcmp(env, "GMEM") == 0) {
                g_x1e_gmem_mode_val = 0u;
            } else {
                g_x1e_gmem_mode_val = 9u;
            }
        }
        if (const char *env = std::getenv("X1E_METAL_SYSMEM_OPT_FLAGS")) {
            if (env[0] != '\\0') {
                g_x1e_sysmem_opt_flags_val = static_cast<uint32_t>(std::strtoul(env, nullptr, 0));
            }
        }
        if (const char *env = std::getenv("X1E_METAL_WS_PROF")) {
            if (env[0] != '\\0') {
                const long n = std::strtol(env, nullptr, 10);
                if (n > 0) {
                    g_x1e_ws_prof_rem.store(static_cast<int>(n > 64 ? 64 : n), std::memory_order_relaxed);
                }
            }
        }
        if (const char *env = std::getenv("NATIVE_METAL_WS_BLUR_GMEM")) {
            g_x1e_ws_blur_gmem_val = (env[0] != '\\0' && env[0] != '0');
        }
        if (const char *env = std::getenv("X1E_DISABLE_SUBMIT_END_LAZY_SYNC")) {
            g_x1e_disable_submit_end_lazy_sync_val = (env[0] != '\\0' && env[0] != '0');
        }
    });
}

bool x1e_ws_blur_gmem_enabled() {
#ifdef X1E_PM4_TEST
    const char *env = std::getenv("NATIVE_METAL_WS_BLUR_GMEM");
    return env && env[0] != '\\0' && env[0] != '0';
#else
    x1e_ws_init_diag_env();
    return g_x1e_ws_blur_gmem_val;
#endif
}

bool x1e_disable_submit_end_lazy_sync() {
#ifdef X1E_PM4_TEST
    const char *env = std::getenv("X1E_DISABLE_SUBMIT_END_LAZY_SYNC");
    return env && env[0] != '\\0' && env[0] != '0';
#else
    x1e_ws_init_diag_env();
    return g_x1e_disable_submit_end_lazy_sync_val;
#endif
}
} // anonymous namespace
uint32_t x1e_ws_gmem_live_mode_impl() {
    x1e_ws_init_diag_env();
    return g_x1e_gmem_mode_val;
}
extern "C" uint32_t x1e_ws_trackA_flags(void) {
    x1e_ws_init_diag_env();
    return g_x1e_sysmem_opt_flags_val;
}
namespace {

bool pre_vsc_fb_guard_disabled() {
    static const bool disabled = []() {
        const char *env = std::getenv("NM_DISABLE_PRE_VSC_FB_GUARD");
        return env && env[0] == '1';
    }();
    return disabled;
}"""

    text = replace_once(text, old_ws_poll, new_ws_poll)

    # Collapse dead intermediate Mode 1..8 branches into the two validated modes:
    # Mode 0 (standard GMEM) and Mode 9 (SYSMEM turbo).
    text = replace_once(
        text,
        "                        if (x1e_ws_gmem_live_mode() >= 8u && pstate.draw_idx == 0u &&\n"
        "                            dst_writer.barrier_rb_to_tpl1_satisfied()) {",
        "                        if (x1e_ws_gmem_live_mode() >= 9u && pstate.draw_idx == 0u &&\n"
        "                            dst_writer.barrier_rb_to_tpl1_satisfied()) {",
    )
    text = replace_once(
        text,
        "            if (cmd.opcode == NM_CMD_BARRIER && cmd.pass_id == 0u && x1e_ws_gmem_live_mode() >= 8u) {",
        "            if (cmd.opcode == NM_CMD_BARRIER && cmd.pass_id == 0u && x1e_ws_gmem_live_mode() >= 9u) {",
    )
    text = replace_once(
        text,
        """                        const uint32_t x1eLiveEarly = x1e_ws_gmem_live_mode();
                        const bool sPreferGmemTiled1xEarly = (x1eLiveEarly == 2u) || sEnvPreferGmemEarly;
                        const bool sPreferSysmem1xA740 = (x1eLiveEarly == 3u) || sEnvPreferSysmemEarly;
                        // X1E_WS_PURE_SYSMEM_MODE4: route all legal 1x passes (incl. scissored & FB-fetch)
                        // straight to SYSMEM + 3 MiB CCU, eliminating GMEM<->SYSMEM CCU mode flushes and
                        // GMEM scratch-IB CPU encoding overhead on multi-window 3K/4K Liquid Glass.
                        if (x1eLiveEarly >= 4u && // X1E_SYSMEM_TURBO_ROUTE""",
        """                        const uint32_t x1eLiveEarly = x1e_ws_gmem_live_mode();
                        const bool sPreferGmemTiled1xEarly = sEnvPreferGmemEarly;
                        const bool sPreferSysmem1xA740 = sEnvPreferSysmemEarly;
                        // Opt-in (default OFF): allow single-tile small offscreen
                        // Clear/DontCare+Store blur RTs (<= 1472x920, no depth, no FB-fetch,
                        // no scissor) to stay in 1-bin GMEM for A/B testing.
                        bool x1eWsBlurGmemKeep = false;
                        if (x1eLiveEarly >= 9u && x1e_ws_blur_gmem_enabled() &&
                            plan.total_tiles == 1u &&
                            (rp.sample_count ? rp.sample_count : 1u) == 1u &&
                            !raster_order_feedback &&
                            !rp.has_depth_stencil &&
                            rp.color_count == 1u &&
                            rp.colors[0].pixel_format != NM_FMT_NONE &&
                            rp.colors[0].va != 0ULL &&
                            rp.colors[0].width <= 1472u && rp.colors[0].height <= 920u &&
                            (rp.colors[0].flags & NM_ATT_FLAG_HAS_RESOLVE_TARGET) == 0u &&
                            (rp.colors[0].load_action == NM_LOAD_ACTION_DONT_CARE ||
                             rp.colors[0].load_action == NM_LOAD_ACTION_CLEAR) &&
                            rp.colors[0].store_action == NM_STORE_ACTION_STORE) {
                            bool blurFbfOrScissor = (scan_pass_fb_fetch_mask(ci, gmem_end_ci) != 0u);
                            if (!blurFbfOrScissor) {
                                for (uint32_t j = ci + 1u; j < gmem_end_ci; ++j) {
                                    const uint32_t op = commands[j].opcode;
                                    if (op == NM_CMD_SET_VIEWPORT_SCISSOR ||
                                        (op == NM_CMD_BARRIER &&
                                         commands[j].inline_args[0] == 1ULL &&
                                         commands[j].inline_args[1] == 0ULL)) {
                                        blurFbfOrScissor = true;
                                        break;
                                    }
                                }
                            }
                            x1eWsBlurGmemKeep = !blurFbfOrScissor;
                        }
                        // Production SYSMEM turbo path (Mode 9): route legal 1x passes
                        // straight to SYSMEM + 3 MiB CCU (Mode 0 falls through to standard GMEM).
                        if (x1eLiveEarly >= 9u && !x1eWsBlurGmemKeep && // X1E_SYSMEM_TURBO_ROUTE""",
    )
    text = replace_once(
        text,
        """                        if (!sPreferGmemTiled1xEarly &&
                            (rp.sample_count ? rp.sample_count : 1u) == 1u &&""",
        """                        if (!sPreferGmemTiled1xEarly && !x1eWsBlurGmemKeep &&
                            (rp.sample_count ? rp.sample_count : 1u) == 1u &&""",
    )
    text = replace_once(
        text,
        "                        const bool sPreferGmemTiled1x = (x1e_ws_gmem_live_mode() == 2u) || sEnvPreferGmemLate;",
        "                        const bool sPreferGmemTiled1x = sEnvPreferGmemLate;",
    )
    text = replace_once(
        text,
        """                        const uint32_t x1eBegMode = x1e_ws_gmem_live_mode();
                        bool need_lazy_flush = false;""",
        """                        bool need_lazy_flush = false;""",
    )
    text = replace_once(
        text,
        """                            const bool ds_blocks = (x1eBegMode >= 8u)
                                ? (rp.has_depth_stencil && sysmem_dirty_has_depth)
                                : rp.has_depth_stencil;""",
        """                            const bool ds_blocks = (rp.has_depth_stencil && sysmem_dirty_has_depth);""",
    )
    text = replace_once(
        text,
        """                    const uint32_t x1eEndMode = x1e_ws_gmem_live_mode();
                    const bool lazy_mode = (x1eEndMode == 6u || x1eEndMode >= 8u);
                    const size_t dirty_cap = (x1eEndMode >= 8u) ? 256u : 48u;
                    const bool depth_ok = (x1eEndMode >= 8u) ? true : !cur_sysmem_pass_has_depth;""",
        """                    const bool lazy_mode = (x1e_ws_gmem_live_mode() >= 9u);
                    constexpr size_t dirty_cap = 256u;
                    constexpr bool depth_ok = true;""",
    )
    text = replace_once(
        text,
        "                    } else if (x1eEndMode >= 5u && !cur_sysmem_pass_has_uav_write &&",
        "                    } else if (lazy_mode && !cur_sysmem_pass_has_uav_write &&",
    )
    text = replace_once(
        text,
        """            case NM_CMD_BARRIER: {
                // X1E_B3_INPASS_AND_R2T_BARRIER
                const uint32_t bMode = x1e_ws_gmem_live_mode();
                if (writer.in_pass()) {
                    if (bMode >= 7u) {
                        st = emit_render_pass_inner_cmd(writer, ci, false, cur_pass_state);
                        if (st != NM_EMIT_OK) return st;
                        break;
                    }
                }
                const bool flush = (cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_FLUSH) != 0;
                const bool inv = (cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE) != 0;
                if (bMode >= 7u && !writer.in_pass() && cmd.pass_id == 0u) {
                    const uint64_t src_s = cmd.inline_args[0];
                    const uint64_t dst_s = cmd.inline_args[1];
                    constexpr uint64_t kRbSrc = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL);
                    constexpr uint64_t kRbDst = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL);
                    constexpr uint64_t kGfxDst = static_cast<uint64_t>(
                        NM_STAGE_VERTEX | NM_STAGE_FRAGMENT | NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL | NM_STAGE_COMPUTE);
                    if (src_s != 0ULL && dst_s != 0ULL && (src_s & ~kRbSrc) == 0ULL) {
                        if ((dst_s & ~kRbDst) == 0ULL) {
                            // Pure SYSMEM RB->RB dependency: coherent in on-chip CCU; BEGIN_PASS
                            // handles any subsequent A2D clear overlap via sysmem_dirty_ranges.
                            break;
                        }
                        if ((dst_s & ~kGfxDst) == 0ULL) {
                            // Pure SYSMEM RB -> TPL1/UCHE dependency: lightweight 1-WFI RB->TPL1
                            // barrier keeping 3 MiB CCU hot (0 CCU_INVALIDATE_COLOR, 0 CACHE_FLUSH7, 0 WMW).
                            const bool clean_d = ((src_s & NM_STAGE_DEPTH_STENCIL) != 0ULL) || sysmem_dirty_has_depth;
                            if (bMode >= 8u) {
                                if (!sysmem_dirty_ranges.empty() || sysmem_dirty_has_depth) {
                                    sysmem_dirty_has_depth = clean_d;
                                    st = flush_sysmem_dirty(false);
                                    if (st != NM_EMIT_OK) return st;
                                } else if (!writer.barrier_rb_to_tpl1_satisfied() || clean_d) {
                                    st = writer.ensure_budget(24, 0, 0, NM_IB_SEG_HAS_POST_BARRIER);
                                    if (st != NM_EMIT_OK) return st;
                                    st = writer.emit_a740_sysmem_rb_to_tpl1_barrier(clean_d, false);
                                    if (st != NM_EMIT_OK) return st;
                                }
                            } else {
                                if (!writer.barrier_rb_to_tpl1_satisfied() || clean_d) {
                                    st = writer.ensure_budget(24, 0, 0, NM_IB_SEG_HAS_POST_BARRIER);
                                    if (st != NM_EMIT_OK) return st;
                                    st = writer.emit_a740_sysmem_rb_to_tpl1_barrier(clean_d, false);
                                    if (st != NM_EMIT_OK) return st;
                                }
                            }
                            break;
                        }
                    }
                }""",
        """            case NM_CMD_BARRIER: {
                // Production Mode 9 SYSMEM barrier fast paths (Mode 0 falls through to standard barrier).
                const bool x1e_turbo = (x1e_ws_gmem_live_mode() >= 9u);
                if (writer.in_pass() && x1e_turbo) {
                    st = emit_render_pass_inner_cmd(writer, ci, false, cur_pass_state);
                    if (st != NM_EMIT_OK) return st;
                    break;
                }
                const bool flush = (cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_FLUSH) != 0;
                const bool inv = (cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE) != 0;
                if (x1e_turbo && !writer.in_pass() && cmd.pass_id == 0u) {
                    const uint64_t src_s = cmd.inline_args[0];
                    const uint64_t dst_s = cmd.inline_args[1];
                    constexpr uint64_t kRbSrc = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL);
                    constexpr uint64_t kRbDst = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL);
                    constexpr uint64_t kGfxDst = static_cast<uint64_t>(
                        NM_STAGE_VERTEX | NM_STAGE_FRAGMENT | NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL | NM_STAGE_COMPUTE);
                    if (src_s != 0ULL && dst_s != 0ULL && (src_s & ~kRbSrc) == 0ULL) {
                        if ((dst_s & ~kRbDst) == 0ULL) {
                            // Pure SYSMEM RB->RB dependency: coherent in on-chip CCU; BEGIN_PASS
                            // handles any subsequent A2D clear overlap via sysmem_dirty_ranges.
                            break;
                        }
                        if ((dst_s & ~kGfxDst) == 0ULL) {
                            // Pure SYSMEM RB -> TPL1/UCHE dependency: lightweight 1-WFI RB->TPL1
                            // barrier keeping 3 MiB CCU hot (0 CCU_INVALIDATE_COLOR, 0 CACHE_FLUSH7, 0 WMW).
                            const bool clean_d = ((src_s & NM_STAGE_DEPTH_STENCIL) != 0ULL) || sysmem_dirty_has_depth;
                            if (!sysmem_dirty_ranges.empty() || sysmem_dirty_has_depth) {
                                sysmem_dirty_has_depth = clean_d;
                                st = flush_sysmem_dirty(false);
                                if (st != NM_EMIT_OK) return st;
                            } else if (!writer.barrier_rb_to_tpl1_satisfied() || clean_d) {
                                st = writer.ensure_budget(24, 0, 0, NM_IB_SEG_HAS_POST_BARRIER);
                                if (st != NM_EMIT_OK) return st;
                                st = writer.emit_a740_sysmem_rb_to_tpl1_barrier(clean_d, false);
                                if (st != NM_EMIT_OK) return st;
                            }
                            break;
                        }
                    }
                }""",
    )

    # Dirty domains for compute (UCHE), A2D blits (CCU color + blit), and CP memory
    # copies (CP_MEM_TO_MEM/CP_MEMCPY/CP_MEM_WRITE) are tracked at packet emission time
    # inside IbWriter::emit_pkt7(), after any mid-command flush or segment split.
    # Adapt cleanly on top of NativeMetal-x1e-fix-cache-tracking.patch so small CP buffer
    # copies do not falsely mark dirty_blit_ while preserving full mid-command flush safety.
    text = replace_once(
        text,
        """    bool np_cs_work = false;
    bool np_blit_write = false;
    for (uint32_t ci = 0; ci < hdr.command_count; ++ci) {""",
        """    for (uint32_t ci = 0; ci < hdr.command_count; ++ci) {""",
    )
    text = replace_once(
        text,
        """        {
            // The previous command may have flushed (and so cleared its own mark) part-way through.
            if (np_cs_work) writer.mark_uche_write_dirty();
            if (np_blit_write) writer.mark_blit_dirty();
            np_cs_work = np_blit_write = false;
            bool defer_gfx_barrier = false;""",
        """        {
            bool defer_gfx_barrier = false;""",
    )
    text = replace_once(
        text,
        """                if (is_cs_work || is_blit_write) writer.invalidate_sysmem_fast_chain();
                np_cs_work = is_cs_work;
                np_blit_write = is_blit_write;
            }""",
        """                if (is_cs_work || is_blit_write) writer.invalidate_sysmem_fast_chain();
            }""",
    )
    text = replace_once(
        text,
        """            if (np_cs_work) writer.mark_uche_write_dirty();
            if (np_blit_write) writer.mark_blit_dirty();
        }
        const auto &cmd_relocs = relocs_by_cmd[ci];""",
        """        }
        const auto &cmd_relocs = relocs_by_cmd[ci];""",
    )

    # Track active SYSMEM pass raster_order_feedback state so pass coalescing never
    # skips emit_sysmem_render_pass_begin_mrt across a non-FBF <-> FBF transition
    # (which would leave GRAS_SC_CNTL.single_prim_mode stuck at NO_FLUSH).
    text = replace_once(
        text,
        """    bool cur_sysmem_coalesce_skip_begin = false;
    NmRenderPassBeginPayload cur_sysmem_active_rp{};
    bool cur_sysmem_active_rp_valid = false;""",
        """    bool cur_sysmem_coalesce_skip_begin = false;
    NmRenderPassBeginPayload cur_sysmem_active_rp{};
    bool cur_sysmem_active_rp_valid = false;
    bool cur_sysmem_active_rp_ro = false;""",
    )

    # Only defer non-pass SYSMEM dirty flush and downgrade NM_CMD_BARRIER to
    # emit_a740_sysmem_rb_to_tpl1_barrier for pure RB->TPL1 reads (COLOR_OUTPUT|DEPTH_STENCIL ->
    # VERTEX|FRAGMENT). Transfer/compute/host/color-write/explicit barriers keep full
    # emit_a740_barrier_ex (preserving CCU_INVALIDATE_COLOR).
    text = replace_once(
        text,
        """            const uint32_t x1eTrackA_np = x1e_ws_trackA_flags();
            if ((x1eTrackA_np & 0x10u) != 0u && cmd.opcode == NM_CMD_BARRIER && !writer.in_pass()) {
                defer_gfx_barrier = true;
            }""",
        """            const uint32_t x1eSysmemOptNp = x1e_ws_trackA_flags();
            if ((x1eSysmemOptNp & 0x10u) != 0u && cmd.opcode == NM_CMD_BARRIER && !writer.in_pass() &&
                cmd.pass_id == 0u) {
                constexpr uint64_t kPureRbSrc = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL);
                constexpr uint64_t kPureTpl1Dst = static_cast<uint64_t>(NM_STAGE_VERTEX | NM_STAGE_FRAGMENT);
                const uint64_t src_b = cmd.inline_args[0];
                const uint64_t dst_b = cmd.inline_args[1];
                if (src_b != 0ULL && dst_b != 0ULL &&
                    (src_b & ~kPureRbSrc) == 0ULL && (dst_b & ~kPureTpl1Dst) == 0ULL) {
                    defer_gfx_barrier = true;
                }
            }""",
    )
    text = replace_once(
        text,
        """                const bool t1_light_np = ((x1eTrackA_np & 0x01u) != 0u) &&
                    (cmd.opcode == NM_CMD_SIGNAL_FENCE || cmd.opcode == NM_CMD_WAIT_FENCE ||
                     cmd.opcode == NM_CMD_PRESENT_SCANOUT);
                const bool t1_skip_ts = ((x1eTrackA_np & 0x01u) != 0u) &&""",
        """                const bool t1_light_np = ((x1eSysmemOptNp & 0x01u) != 0u) &&
                    (cmd.opcode == NM_CMD_SIGNAL_FENCE || cmd.opcode == NM_CMD_WAIT_FENCE ||
                     cmd.opcode == NM_CMD_PRESENT_SCANOUT);
                const bool t1_skip_ts = ((x1eSysmemOptNp & 0x01u) != 0u) &&""",
    )

    # Mode 9 SYSMEM lazy-flush: scan relocs_by_cmd[j] in addition to ic.resource_count
    # so bindless sampled textures and MTLHeap aliased views trigger flush_sysmem_dirty
    # before TPL1 reads.
    text = replace_once(
        text,
        """                                if (!need_lazy_flush && !sysmem_dirty_ranges.empty()) {
                                    for (uint32_t r = 0u; r < ic.resource_count; ++r) {
                                        const auto &rd = resources[ic.resource_start + r];
                                        if (rd.gpu_addr.va == 0ULL) continue;
                                        uint64_t sz = rd.gpu_addr.size_bytes ? rd.gpu_addr.size_bytes : 4096ULL;
                                        uint64_t end = (UINT64_MAX - rd.gpu_addr.va < sz) ? UINT64_MAX : (rd.gpu_addr.va + sz);
                                        if (sysmem_ranges_overlap(rd.gpu_addr.va, end, sysmem_dirty_ranges)) {
                                            need_lazy_flush = true;
                                            fl_why = 3;
                                            break;
                                        }
                                    }
                                }""",
        """                                if (!need_lazy_flush && !sysmem_dirty_ranges.empty()) {
                                    for (uint32_t r = 0u; r < ic.resource_count; ++r) {
                                        const auto &rd = resources[ic.resource_start + r];
                                        if (rd.gpu_addr.va == 0ULL) continue;
                                        uint64_t sz = rd.gpu_addr.size_bytes ? rd.gpu_addr.size_bytes : 4096ULL;
                                        uint64_t end = (UINT64_MAX - rd.gpu_addr.va < sz) ? UINT64_MAX : (rd.gpu_addr.va + sz);
                                        if (sysmem_ranges_overlap(rd.gpu_addr.va, end, sysmem_dirty_ranges)) {
                                            need_lazy_flush = true;
                                            fl_why = 3;
                                            break;
                                        }
                                    }
                                    if (!need_lazy_flush) {
                                        for (const auto &rel : relocs_by_cmd[j]) {
                                            const auto &rd = resources[rel.resource_index];
                                            if (rd.gpu_addr.va == 0ULL) continue;
                                            uint64_t sz = rd.gpu_addr.size_bytes ? rd.gpu_addr.size_bytes : 4096ULL;
                                            uint64_t end = (UINT64_MAX - rd.gpu_addr.va < sz) ? UINT64_MAX : (rd.gpu_addr.va + sz);
                                            if (sysmem_ranges_overlap(rd.gpu_addr.va, end, sysmem_dirty_ranges)) {
                                                need_lazy_flush = true;
                                                fl_why = 3;
                                                break;
                                            }
                                        }
                                    }
                                }""",
    )

    text = replace_once(
        text,
        """                    if (cur_sysmem_coalesce_skip_begin) {
                        // X1E_TRACKA_COALESCE: continuing previous identical-RT SYSMEM pass without HW re-begin!
                        cur_sysmem_coalesce_skip_begin = false;
                        st = emit_metal_default_dynamic_state(writer, rp.render_width, rp.render_height);
                        if (st != NM_EMIT_OK) return st;
                        if (x1e_prof_armed) x1e_prof_coal_p++;
                    } else {
                        const bool was_fast_chain = writer.sysmem_fast_chain();
                        st = emit_sysmem_render_pass_begin_mrt(writer, rp, resolve_colors, resolve_mask, sys_fb_raster_order, sep_stencil_ptr);
                        if (st != NM_EMIT_OK) return st;
                        if (was_fast_chain && writer.sysmem_fast_chain() && x1e_prof_armed) {
                            x1e_prof_fast_p++;
                        }
                    }
                    cur_sysmem_active_rp = rp;
                    cur_sysmem_active_rp_valid = (!rp.has_depth_stencil &&
                                                  (rp.sample_count <= 1u) && (rp.color_count == 1u) &&
                                                  (active_sysmem_resolve_mask == 0u));""",
        """                    if (cur_sysmem_coalesce_skip_begin && (sys_fb_raster_order == cur_sysmem_active_rp_ro)) {
                        // Continuing previous identical-RT SYSMEM pass without HW re-begin.
                        cur_sysmem_coalesce_skip_begin = false;
                        st = emit_metal_default_dynamic_state(writer, rp.render_width, rp.render_height);
                        if (st != NM_EMIT_OK) return st;
                        if (x1e_prof_armed) x1e_prof_coal_p++;
                    } else {
                        cur_sysmem_coalesce_skip_begin = false;
                        const bool was_fast_chain = writer.sysmem_fast_chain();
                        st = emit_sysmem_render_pass_begin_mrt(writer, rp, resolve_colors, resolve_mask, sys_fb_raster_order, sep_stencil_ptr);
                        if (st != NM_EMIT_OK) return st;
                        if (was_fast_chain && writer.sysmem_fast_chain() && x1e_prof_armed) {
                            x1e_prof_fast_p++;
                        }
                    }
                    cur_sysmem_active_rp = rp;
                    cur_sysmem_active_rp_valid = (!rp.has_depth_stencil &&
                                                  (rp.sample_count <= 1u) && (rp.color_count == 1u) &&
                                                  (active_sysmem_resolve_mask == 0u));
                    cur_sysmem_active_rp_ro = sys_fb_raster_order;""",
    )

    text = replace_once(
        text,
        """                                if (!nrp.has_depth_stencil && nrp.color_count == 1u && nrp.sample_count <= 1u &&
                                    nrp.render_width == cur_sysmem_active_rp.render_width &&
                                    nrp.render_height == cur_sysmem_active_rp.render_height &&
                                    na.va == ca.va && na.pixel_format == ca.pixel_format &&
                                    na.layout == ca.layout && na.stride_bytes == ca.stride_bytes &&
                                    na.load_action != NM_LOAD_ACTION_CLEAR &&
                                    (na.flags & NM_ATT_FLAG_HAS_RESOLVE_TARGET) == 0u &&
                                    !writer.would_exceed_current_segment(1024u, 32u, 32u, 0u)) {
                                    coalesce_with_next = true;
                                }
                            }
                        }
                    }
                    if (coalesce_with_next) {
                        cur_sysmem_coalesce_skip_begin = true;
                        for (const auto &pr : cur_sysmem_pass_ranges) {
                            sysmem_dirty_ranges.push_back(pr);
                        }
                        st = writer.end_pass(pass_id);
                        if (st != NM_EMIT_OK) return st;
                        cur_pass_oq = PassOqState{};
                        cur_pass_state = PassInnerState{};
                        break;
                    }
                    cur_sysmem_active_rp_valid = false;""",
        """                                bool next_ro = (nb.inline_args[2] & NM_BEGIN_PASS_FLAG_RASTER_ORDER_FEEDBACK) != 0ULL;
                                if (!next_ro) {
                                    const uint32_t next_pid = static_cast<uint32_t>(nb.inline_args[0]);
                                    uint32_t next_end = hdr.command_count;
                                    for (uint32_t nj = nci + 1u; nj < hdr.command_count; ++nj) {
                                        if (commands[nj].opcode == NM_CMD_BEGIN_PASS) break;
                                        if (commands[nj].opcode == NM_CMD_END_PASS &&
                                            static_cast<uint32_t>(commands[nj].inline_args[0]) == next_pid) {
                                            next_end = nj;
                                            break;
                                        }
                                    }
                                    if (next_end < hdr.command_count && scan_pass_fb_fetch_mask(nci, next_end) != 0u) {
                                        next_ro = true;
                                    }
                                }
                                if (!nrp.has_depth_stencil && nrp.color_count == 1u && nrp.sample_count <= 1u &&
                                    nrp.render_width == cur_sysmem_active_rp.render_width &&
                                    nrp.render_height == cur_sysmem_active_rp.render_height &&
                                    na.va == ca.va && na.pixel_format == ca.pixel_format &&
                                    na.layout == ca.layout && na.stride_bytes == ca.stride_bytes &&
                                    na.load_action != NM_LOAD_ACTION_CLEAR &&
                                    (na.flags & NM_ATT_FLAG_HAS_RESOLVE_TARGET) == 0u &&
                                    (next_ro == cur_sysmem_active_rp_ro) &&
                                    !writer.would_exceed_current_segment(1024u, 32u, 32u, 0u)) {
                                    coalesce_with_next = true;
                                }
                            }
                        }
                    }
                    if (coalesce_with_next) {
                        cur_sysmem_coalesce_skip_begin = true;
                        for (const auto &pr : cur_sysmem_pass_ranges) {
                            sysmem_dirty_ranges.push_back(pr);
                        }
                        st = writer.end_pass(pass_id);
                        if (st != NM_EMIT_OK) return st;
                        cur_pass_oq = PassOqState{};
                        cur_pass_state = PassInnerState{};
                        break;
                    }
                    cur_sysmem_active_rp_valid = false;
                    cur_sysmem_active_rp_ro = false;""",
    )

    # Pure RB->TPL1 guard on the non-pass NM_CMD_BARRIER fallback (adapted to
    # NativeMetal-x1e-fix-cache-tracking.patch's `if (clean_ccu)` anchor).
    text = replace_once(
        text,
        """                if (((x1e_ws_trackA_flags() & 0x10u) != 0u) && !writer.in_pass() &&
                    !writer.dirty_uche_writes() && !writer.dirty_blit() && clean_ccu) {
                    st = writer.emit_a740_sysmem_rb_to_tpl1_barrier(writer.dirty_ccu_depth() || sysmem_dirty_has_depth, false);
                    if (st != NM_EMIT_OK) return st;
                    sysmem_dirty_ranges.clear();
                    sysmem_dirty_has_depth = false;
                } else {
                    if (clean_ccu) {
                        sysmem_dirty_ranges.clear();
                        sysmem_dirty_has_depth = false;
                    }
                    st = writer.emit_a740_barrier_ex(flush, inv, clean_ccu,
                                                      static_cast<uint32_t>(cmd.inline_args[0] & 0xFFFFFFFFu),
                                                      static_cast<uint32_t>(cmd.inline_args[1] & 0xFFFFFFFFu),
                                                      static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu));
                    if (st != NM_EMIT_OK) return st;
                }""",
        """                constexpr uint64_t kPureRbSrc = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL);
                constexpr uint64_t kPureTpl1Dst = static_cast<uint64_t>(NM_STAGE_VERTEX | NM_STAGE_FRAGMENT);
                const bool pure_rb_to_tpl1 =
                    (cmd.pass_id == 0u) &&
                    (cmd.inline_args[0] != 0ULL) && (cmd.inline_args[1] != 0ULL) &&
                    ((cmd.inline_args[0] & ~kPureRbSrc) == 0ULL) &&
                    ((cmd.inline_args[1] & ~kPureTpl1Dst) == 0ULL);
                if (((x1e_ws_trackA_flags() & 0x10u) != 0u) && !writer.in_pass() &&
                    pure_rb_to_tpl1 && !writer.dirty_uche_writes() && !writer.dirty_blit() && clean_ccu) {
                    st = writer.emit_a740_sysmem_rb_to_tpl1_barrier(writer.dirty_ccu_depth() || sysmem_dirty_has_depth, false);
                    if (st != NM_EMIT_OK) return st;
                    sysmem_dirty_ranges.clear();
                    sysmem_dirty_has_depth = false;
                } else {
                    if (clean_ccu) {
                        sysmem_dirty_ranges.clear();
                        sysmem_dirty_has_depth = false;
                    }
                    st = writer.emit_a740_barrier_ex(flush, inv, clean_ccu,
                                                      static_cast<uint32_t>(cmd.inline_args[0] & 0xFFFFFFFFu),
                                                      static_cast<uint32_t>(cmd.inline_args[1] & 0xFFFFFFFFu),
                                                      static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu));
                    if (st != NM_EMIT_OK) return st;
                }""",
    )

    # Defer end-of-batch SYSMEM CCU writeback to writer.finish(out) ->
    # emit_a740_submit_end_sync() when emit_ib1_preamble is active, avoiding redundant
    # CCU_INVALIDATE_COLOR + destructive CACHE_INVALIDATE7 (L2 UCHE wipe) at the end of
    # every Mode 9 submit (kernel X1EAdrenoCp epilogue already invalidates CCU and cleans
    # UCHE). Escape hatch: X1E_DISABLE_SUBMIT_END_LAZY_SYNC=1.
    text = replace_once(
        text,
        """    st = ensure_sysmem_ccu_mode();
    if (st != NM_EMIT_OK) return st;
    if (!sysmem_dirty_ranges.empty() || sysmem_dirty_has_depth) {
        st = flush_sysmem_dirty(true);
        if (st != NM_EMIT_OK) return st;
    }
    st = writer.finish(out);""",
        """    st = ensure_sysmem_ccu_mode();
    if (st != NM_EMIT_OK) return st;
    if (!sysmem_dirty_ranges.empty() || sysmem_dirty_has_depth) {
        const bool use_submit_end_sync =
            limits.emit_ib1_preamble && !x1e_disable_submit_end_lazy_sync();
        if (use_submit_end_sync) {
            if (!sysmem_dirty_ranges.empty()) writer.mark_ccu_color_dirty();
            if (sysmem_dirty_has_depth) writer.mark_ccu_depth_dirty();
            sysmem_dirty_ranges.clear();
            sysmem_dirty_has_depth = false;
        } else {
            st = flush_sysmem_dirty(true);
            if (st != NM_EMIT_OK) return st;
        }
    }
    st = writer.finish(out);""",
    )
    # PR #183 (512c5d5): harden emit_linear_rows_a2d (VA disjoint check, 16384-row vertical strips,
    # uint64_t row counts) and LRZ invalidation (exact per-format span + all 5 blit write paths).
    text = replace_once(
        text,
        """// Copies `rows` rows of `row_bytes` bytes between two linear, 4-byte aligned layouts with the 2D engine, as raw 32-bit
// texels. The engine wants 64-byte aligned bases and pitches. A base can always be rounded down and the rest expressed
// as an x offset; a pitch cannot, but k pitches add up to a multiple of 64 bytes for some k <= 16, so rows y, y + k,
// y + 2k, ... form an aligned surface of their own and k interleaved blits cover the rectangle.
template <typename AttachRefs>
static NmEmitStatus emit_linear_rows_a2d(IbWriter &writer, uint64_t src, uint32_t src_pitch, uint64_t dst,
                                         uint32_t dst_pitch, uint64_t row_bytes, uint32_t rows,
                                         uint32_t bo_refs, uint32_t relocs, AttachRefs attach_refs) {
    constexpr uint32_t kMaxPitch = 0x1FFFC0u;      // TPL1_A2D_SRC_TEXTURE_PITCH: 21 bits
    constexpr uint64_t kStripBytes = 32768u;       // 8192 texels; the 2D engine's x is 14 bits. A multiple of 64.
    enum a3xx_color_swap swap{};
    enum a6xx_2d_ifmt ifmt{};
    bool srgb = false;
    const enum a6xx_format fmt = map_copy_pixel_format(NM_FMT_R32_UINT, swap, ifmt, srgb);
    const auto phase = [](uint32_t pitch) { return pitch & 63u ? 64u / (pitch & (0u - pitch)) : 1u; };
    uint32_t groups = std::max(phase(src_pitch), phase(dst_pitch));
    const bool single = static_cast<uint64_t>(groups) * std::max(src_pitch, dst_pitch) > kMaxPitch;
    if (single || groups > rows) groups = rows;    // One row per blit: its pitch is never applied.
    const bool one_row = groups == rows;
    const uint32_t src_step = one_row ? kStripBytes + 64u : src_pitch * groups;
    const uint32_t dst_step = one_row ? kStripBytes + 64u : dst_pitch * groups;""",
        """static inline bool x1e_blit_va_disjoint(uint64_t a, uint64_t asz, uint64_t b, uint64_t bsz) {
    if (asz == 0ULL || bsz == 0ULL) return true;
    if (a > UINT64_MAX - asz || b > UINT64_MAX - bsz) return false;
    return (a + asz <= b) || (b + bsz <= a);
}

// Copies `rows` rows of `row_bytes` bytes between two non-overlapping linear, 4-byte aligned layouts with the 2D
// engine, as raw 32-bit texels. The engine wants 64-byte aligned bases and pitches. A base can always be rounded
// down and the rest expressed as an x offset; a pitch cannot, but k pitches add up to a multiple of 64 bytes for
// some k <= 16, so rows y, y + k, y + 2k, ... form an aligned surface of their own and k interleaved blits cover
// the rectangle. Vertical strips cap each blit height at 16384 so GRAS_A2D_DEST_BR.y never overflows 14 bits.
template <typename AttachRefs>
static NmEmitStatus emit_linear_rows_a2d(IbWriter &writer, uint64_t src, uint32_t src_pitch, uint64_t dst,
                                         uint32_t dst_pitch, uint64_t row_bytes, uint32_t rows,
                                         uint32_t bo_refs, uint32_t relocs, AttachRefs attach_refs) {
    constexpr uint32_t kMaxPitch = 0x1FFFC0u;      // TPL1_A2D_SRC_TEXTURE_PITCH: 21 bits
    constexpr uint64_t kStripBytes = 32768u;       // 8192 texels; the 2D engine's x is 14 bits. A multiple of 64.
    constexpr uint32_t kMaxStripRows = 16384u;     // The 2D engine's y is 14 bits (GRAS_A2D_DEST_BR.y <= 16383).
    enum a3xx_color_swap swap{};
    enum a6xx_2d_ifmt ifmt{};
    bool srgb = false;
    const enum a6xx_format fmt = map_copy_pixel_format(NM_FMT_R32_UINT, swap, ifmt, srgb);
    const auto phase = [](uint32_t pitch) { return pitch & 63u ? 64u / (pitch & (0u - pitch)) : 1u; };
    uint32_t groups = std::max(phase(src_pitch), phase(dst_pitch));
    const bool single = static_cast<uint64_t>(groups) * std::max(src_pitch, dst_pitch) > kMaxPitch;
    if (single || groups > rows) groups = rows;    // One row per blit: its pitch is never applied.
    const bool one_row = (groups == rows);
    const uint32_t src_step = one_row ? static_cast<uint32_t>(kStripBytes + 64u) : src_pitch * groups;
    const uint32_t dst_step = one_row ? static_cast<uint32_t>(kStripBytes + 64u) : dst_pitch * groups;""",
    )
    text = replace_once(
        text,
        """    bool ready = false;
    for (uint32_t g = 0; g < groups; ++g) {
        const uint32_t height = (rows - g + groups - 1u) / groups;
        for (uint64_t at = 0; at < row_bytes; at += kStripBytes) {
            const uint32_t width = static_cast<uint32_t>(std::min(kStripBytes, row_bytes - at) / 4u);
            const uint64_t from = src + static_cast<uint64_t>(g) * src_pitch + at;
            const uint64_t to = dst + static_cast<uint64_t>(g) * dst_pitch + at;
            const uint64_t from_base = from & ~63ULL, to_base = to & ~63ULL;
            const uint32_t sx = static_cast<uint32_t>(from - from_base) / 4u;
            const uint32_t dx = static_cast<uint32_t>(to - to_base) / 4u;
            const uint32_t seg = writer.segment_count();
            NmEmitStatus st = writer.ensure_budget(72, bo_refs, relocs, NM_IB_SEG_CONTAINS_BLIT);
            if (st != NM_EMIT_OK) return st;
            if (!ready || writer.segment_count() != seg) {
                st = state();
                if (st != NM_EMIT_OK) return st;
                ready = true;
            }
            const auto src_info = TPL1_A2D_SRC_TEXTURE_INFO(
                A7XX, .color_format = fmt, .tile_mode = TILE6_LINEAR, .color_swap = swap, .flags = false,
                .srgb = false, .samples = MSAA_ONE, .unk20 = true, .unk22 = true, );
            const uint32_t src_regs[5] = {
                static_cast<uint32_t>(src_info.value),
                static_cast<uint32_t>(TPL1_A2D_SRC_TEXTURE_SIZE(A7XX, .width = sx + width, .height = height).value),
                static_cast<uint32_t>(from_base & 0xFFFFFFFFu), static_cast<uint32_t>(from_base >> 32u),
                static_cast<uint32_t>(TPL1_A2D_SRC_TEXTURE_PITCH(A7XX, .pitch = src_step).value),
            };
            st = writer.emit_pkt4(src_info.reg, src_regs, 5);
            if (st != NM_EMIT_OK) return st;
            const auto dst_info = A6XX_RB_A2D_DEST_BUFFER_INFO(
                .color_format = fmt, .tile_mode = TILE6_LINEAR, .color_swap = swap, .flags = false,
                .srgb = false, .samples = MSAA_ONE, );
            const uint32_t dst_regs[4] = {
                static_cast<uint32_t>(dst_info.value),
                static_cast<uint32_t>(to_base & 0xFFFFFFFFu), static_cast<uint32_t>(to_base >> 32u),
                static_cast<uint32_t>(A6XX_RB_A2D_DEST_BUFFER_PITCH(.rb_a2d_dest_buffer_pitch = dst_step).value),
            };
            st = writer.emit_pkt4(dst_info.reg, dst_regs, 4);
            if (st != NM_EMIT_OK) return st;
            const auto tl = GRAS_A2D_DEST_TL(A7XX, .x = dx, .y = 0);
            const auto br = GRAS_A2D_DEST_BR(A7XX, .x = dx + width - 1u, .y = height - 1u);
            const uint32_t rect[2] = {static_cast<uint32_t>(tl.value), static_cast<uint32_t>(br.value)};
            st = writer.emit_pkt4(tl.reg, rect, 2);
            if (st != NM_EMIT_OK) return st;
            const auto x0 = GRAS_A2D_SRC_XMIN(A7XX, .gras_a2d_src_xmin = static_cast<int32_t>(sx));
            const auto x1 = GRAS_A2D_SRC_XMAX(A7XX, .gras_a2d_src_xmax = static_cast<int32_t>(sx + width - 1u));
            const auto y0 = GRAS_A2D_SRC_YMIN(A7XX, .gras_a2d_src_ymin = 0);
            const auto y1 = GRAS_A2D_SRC_YMAX(A7XX, .gras_a2d_src_ymax = static_cast<int32_t>(height - 1u));
            const uint32_t window[4] = {static_cast<uint32_t>(x0.value), static_cast<uint32_t>(x1.value),
                                        static_cast<uint32_t>(y0.value), static_cast<uint32_t>(y1.value)};
            st = writer.emit_pkt4(x0.reg, window, 4);
            if (st != NM_EMIT_OK) return st;
            const auto sc_tl = GRAS_A2D_SCISSOR_TL(A7XX, .x = dx, .y = 0);
            const auto sc_br = GRAS_A2D_SCISSOR_BR(A7XX, .x = dx + width - 1u, .y = height - 1u);
            const uint32_t scissor[2] = {static_cast<uint32_t>(sc_tl.value), static_cast<uint32_t>(sc_br.value)};
            st = writer.emit_pkt4(sc_tl.reg, scissor, 2);
            if (st != NM_EMIT_OK) return st;
            const uint32_t blit = static_cast<uint32_t>(CP_BLIT_0(.op = BLIT_OP_SCALE).value);
            st = writer.emit_pkt7(CP_BLIT, &blit, 1);
            if (st != NM_EMIT_OK) return st;
        }
    }""",
        """    bool ready = false;
    for (uint32_t g = 0; g < groups; ++g) {
        const uint32_t total_height = static_cast<uint32_t>(
            (static_cast<uint64_t>(rows - g) + static_cast<uint64_t>(groups) - 1ULL) /
            static_cast<uint64_t>(groups));
        for (uint32_t y_strip = 0; y_strip < total_height; y_strip += kMaxStripRows) {
            const uint32_t height = std::min(kMaxStripRows, total_height - y_strip);
            const uint64_t row_idx = static_cast<uint64_t>(g) + static_cast<uint64_t>(y_strip) * groups;
            for (uint64_t at = 0; at < row_bytes; at += kStripBytes) {
                const uint32_t width = static_cast<uint32_t>(std::min(kStripBytes, row_bytes - at) / 4u);
                const uint64_t from = src + row_idx * src_pitch + at;
                const uint64_t to = dst + row_idx * dst_pitch + at;
                const uint64_t from_base = from & ~63ULL, to_base = to & ~63ULL;
                const uint32_t sx = static_cast<uint32_t>(from - from_base) / 4u;
                const uint32_t dx = static_cast<uint32_t>(to - to_base) / 4u;
                const uint32_t seg = writer.segment_count();
                NmEmitStatus st = writer.ensure_budget(72, bo_refs, relocs, NM_IB_SEG_CONTAINS_BLIT);
                if (st != NM_EMIT_OK) return st;
                if (!ready || writer.segment_count() != seg) {
                    st = state();
                    if (st != NM_EMIT_OK) return st;
                    ready = true;
                }
                const auto src_info = TPL1_A2D_SRC_TEXTURE_INFO(
                    A7XX, .color_format = fmt, .tile_mode = TILE6_LINEAR, .color_swap = swap, .flags = false,
                    .srgb = false, .samples = MSAA_ONE, .unk20 = true, .unk22 = true, );
                const uint32_t src_regs[5] = {
                    static_cast<uint32_t>(src_info.value),
                    static_cast<uint32_t>(TPL1_A2D_SRC_TEXTURE_SIZE(A7XX, .width = sx + width, .height = height).value),
                    static_cast<uint32_t>(from_base & 0xFFFFFFFFu), static_cast<uint32_t>(from_base >> 32u),
                    static_cast<uint32_t>(TPL1_A2D_SRC_TEXTURE_PITCH(A7XX, .pitch = src_step).value),
                };
                st = writer.emit_pkt4(src_info.reg, src_regs, 5);
                if (st != NM_EMIT_OK) return st;
                const auto dst_info = A6XX_RB_A2D_DEST_BUFFER_INFO(
                    .color_format = fmt, .tile_mode = TILE6_LINEAR, .color_swap = swap, .flags = false,
                    .srgb = false, .samples = MSAA_ONE, );
                const uint32_t dst_regs[4] = {
                    static_cast<uint32_t>(dst_info.value),
                    static_cast<uint32_t>(to_base & 0xFFFFFFFFu), static_cast<uint32_t>(to_base >> 32u),
                    static_cast<uint32_t>(A6XX_RB_A2D_DEST_BUFFER_PITCH(.rb_a2d_dest_buffer_pitch = dst_step).value),
                };
                st = writer.emit_pkt4(dst_info.reg, dst_regs, 4);
                if (st != NM_EMIT_OK) return st;
                const auto tl = GRAS_A2D_DEST_TL(A7XX, .x = dx, .y = 0);
                const auto br = GRAS_A2D_DEST_BR(A7XX, .x = dx + width - 1u, .y = height - 1u);
                const uint32_t rect[2] = {static_cast<uint32_t>(tl.value), static_cast<uint32_t>(br.value)};
                st = writer.emit_pkt4(tl.reg, rect, 2);
                if (st != NM_EMIT_OK) return st;
                const auto x0 = GRAS_A2D_SRC_XMIN(A7XX, .gras_a2d_src_xmin = static_cast<int32_t>(sx));
                const auto x1 = GRAS_A2D_SRC_XMAX(A7XX, .gras_a2d_src_xmax = static_cast<int32_t>(sx + width - 1u));
                const auto y0 = GRAS_A2D_SRC_YMIN(A7XX, .gras_a2d_src_ymin = 0);
                const auto y1 = GRAS_A2D_SRC_YMAX(A7XX, .gras_a2d_src_ymax = static_cast<int32_t>(height - 1u));
                const uint32_t window[4] = {static_cast<uint32_t>(x0.value), static_cast<uint32_t>(x1.value),
                                            static_cast<uint32_t>(y0.value), static_cast<uint32_t>(y1.value)};
                st = writer.emit_pkt4(x0.reg, window, 4);
                if (st != NM_EMIT_OK) return st;
                const auto sc_tl = GRAS_A2D_SCISSOR_TL(A7XX, .x = dx, .y = 0);
                const auto sc_br = GRAS_A2D_SCISSOR_BR(A7XX, .x = dx + width - 1u, .y = height - 1u);
                const uint32_t scissor[2] = {static_cast<uint32_t>(sc_tl.value), static_cast<uint32_t>(sc_br.value)};
                st = writer.emit_pkt4(sc_tl.reg, scissor, 2);
                if (st != NM_EMIT_OK) return st;
                const uint32_t blit = static_cast<uint32_t>(CP_BLIT_0(.op = BLIT_OP_SCALE).value);
                st = writer.emit_pkt7(CP_BLIT, &blit, 1);
                if (st != NM_EMIT_OK) return st;
            }
        }
    }""",
    )
    text = replace_once(
        text,
        """                    // One CP_MEM_TO_MEM per 8 bytes keeps the CP busy, and the ring unpreemptable, for 700 ms on a
                    // 2808x1580 BGRA8 upload (11232 bytes per row). Only tiny copies are cheaper on the CP.
                    if (row_bytes * eff_copy_h > 512ULL) {
                        const uint64_t tex0 = cp.tex_va +
                            static_cast<uint64_t>(eff_origin_y) * cp.tex_bytes_per_row + x_off_bytes;
                        st = emit_linear_rows_a2d(
                            writer, b2t ? cp.buf_va : tex0, b2t ? cp.buf_bytes_per_row : cp.tex_bytes_per_row,
                            b2t ? tex0 : cp.buf_va, b2t ? cp.tex_bytes_per_row : cp.buf_bytes_per_row,
                            row_bytes, eff_copy_h, n_bos + 2, n_relocs, attach_cmd_refs);
                        if (st != NM_EMIT_OK) return st;
                        break;
                    }""",
        """                    // One CP_MEM_TO_MEM per 8 bytes keeps the CP busy, and the ring unpreemptable, for 700 ms on a
                    // 2808x1580 BGRA8 upload (11232 bytes per row). Route >512B non-overlapping copies to interleaved
                    // A2D (up to 16 groups + 16384-row vertical strips); overlapping or <=512B stay on CP_MEM_TO_MEM.
                    const uint64_t tex0 = cp.tex_va +
                        static_cast<uint64_t>(eff_origin_y) * cp.tex_bytes_per_row + x_off_bytes;
                    const uint64_t a2d_src = b2t ? cp.buf_va : tex0;
                    const uint64_t a2d_dst = b2t ? tex0 : cp.buf_va;
                    const uint32_t a2d_src_pitch = b2t ? cp.buf_bytes_per_row : cp.tex_bytes_per_row;
                    const uint32_t a2d_dst_pitch = b2t ? cp.tex_bytes_per_row : cp.buf_bytes_per_row;
                    const uint64_t a2d_src_span = (eff_copy_h > 1u)
                        ? (static_cast<uint64_t>(eff_copy_h - 1u) * a2d_src_pitch + row_bytes)
                        : row_bytes;
                    const uint64_t a2d_dst_span = (eff_copy_h > 1u)
                        ? (static_cast<uint64_t>(eff_copy_h - 1u) * a2d_dst_pitch + row_bytes)
                        : row_bytes;
                    if (eff_copy_h > 0u &&
                        row_bytes <= UINT64_MAX / eff_copy_h &&
                        row_bytes * eff_copy_h > 512ULL &&
                        x1e_blit_va_disjoint(a2d_src, a2d_src_span, a2d_dst, a2d_dst_span)) {
                        st = emit_linear_rows_a2d(
                            writer, a2d_src, a2d_src_pitch, a2d_dst, a2d_dst_pitch,
                            row_bytes, eff_copy_h, n_bos + 2, n_relocs, attach_cmd_refs);
                        if (st != NM_EMIT_OK) return st;
                        break;
                    }""",
    )
    text = replace_once(
        text,
        """    // A write that bypasses the depth test makes the coarse depth kept for that surface stale.
    auto invalidate_lrz_write = [&](uint64_t va, uint64_t bytes) {
        if (!limits.lrz_tracker || va == 0ULL) return;
        for (auto &slot : limits.lrz_tracker->slots) {
            const uint64_t span = ((slot.width + 63ULL) & ~63ULL) * ((slot.height + 63ULL) & ~63ULL) * 8ULL;
            if (slot.valid && va < slot.depth_va + span && slot.depth_va < va + std::max<uint64_t>(bytes, 1ULL)) slot.valid = 0u;
        }
    };""",
        """    // Precise per-format depth-plane span so LRZ invalidation never clobbers neighboring MTLHeap surfaces.
    auto lrz_slot_span_bytes = [](const NmPm4LrzSlot &slot) -> uint64_t {
        const uint16_t fmt = static_cast<uint16_t>(slot.pixel_format);
        const uint16_t depth_fmt =
            (fmt == NM_FMT_DEPTH32_FLOAT_STENCIL8)
                ? static_cast<uint16_t>(NM_FMT_DEPTH32_FLOAT)
                : fmt;
        NmA740Tiled63Layout tl{};
        if (nm_a740_compute_tiled63_layout(slot.width, slot.height, depth_fmt, 1u, 1u, &tl) == NM_EMIT_OK &&
            tl.layer_size > 0u) {
            return static_cast<uint64_t>(tl.layer_size);
        }
        uint64_t bpp = 4ULL;
        if (fmt == NM_FMT_DEPTH16_UNORM) {
            bpp = 2ULL;
        } else if (fmt == NM_FMT_STENCIL8) {
            bpp = 1ULL;
        } else if (const uint32_t p = pixel_format_bpp(fmt); p > 0u) {
            bpp = static_cast<uint64_t>(p);
        }
        const uint64_t w_al = (static_cast<uint64_t>(slot.width) + 63ULL) & ~63ULL;
        const uint64_t h_al = (static_cast<uint64_t>(slot.height) + 15ULL) & ~15ULL;
        return std::max<uint64_t>(w_al * h_al * bpp, 4096ULL);
    };
    // A write that bypasses the depth test makes the coarse depth kept for that surface stale.
    auto invalidate_lrz_write = [&](uint64_t va, uint64_t bytes) {
        if (!limits.lrz_tracker || va == 0ULL) return;
        const uint64_t write_len = std::max<uint64_t>(bytes, 1ULL);
        const uint64_t write_end = (UINT64_MAX - va < write_len) ? UINT64_MAX : (va + write_len);
        for (uint32_t si = 0u; si < NM_PM4_LRZ_MAX_SLOTS; ++si) {
            auto &slot = limits.lrz_tracker->slots[si];
            if (!slot.valid) continue;
            const uint64_t span = lrz_slot_span_bytes(slot);
            const uint64_t slot_end = (UINT64_MAX - slot.depth_va < span) ? UINT64_MAX : (slot.depth_va + span);
            if (va < slot_end && slot.depth_va < write_end) {
                slot.valid = 0u;
            }
        }
    };""",
    )
    text = replace_once(
        text,
        """                if (dst_va == 0 || (dst_va & 3u) != 0 || (size_bytes & 3u) != 0 || size_bytes == 0) {
                    return NM_EMIT_ERR_INVALID_ALIGNMENT;
                }
                auto emit_mem_write_span = [&](uint64_t span_va, uint64_t span_bytes) -> NmEmitStatus {""",
        """                if (dst_va == 0 || (dst_va & 3u) != 0 || (size_bytes & 3u) != 0 || size_bytes == 0) {
                    return NM_EMIT_ERR_INVALID_ALIGNMENT;
                }
                invalidate_lrz_write(dst_va, size_bytes);
                auto emit_mem_write_span = [&](uint64_t span_va, uint64_t span_bytes) -> NmEmitStatus {""",
    )
    text = replace_once(
        text,
        """                const uint64_t src_va = cmd.inline_args[0];
                const uint64_t dst_va = cmd.inline_args[1];
                const uint64_t size_bytes = cmd.inline_args[2];
                if (src_va == 0 || dst_va == 0 || (src_va & 3u) != 0 ||""",
        """                const uint64_t src_va = cmd.inline_args[0];
                const uint64_t dst_va = cmd.inline_args[1];
                const uint64_t size_bytes = cmd.inline_args[2];
                invalidate_lrz_write(dst_va, size_bytes);
                if (src_va == 0 || dst_va == 0 || (src_va & 3u) != 0 ||""",
    )
    text = replace_once(
        text,
        """                const uint64_t dst_pixel_va = ubwc_flags ? (dst_va + dst_ubwc.pixel_offset) : dst_va;

                st = writer.ensure_budget(60, n_bos + 1, n_relocs, NM_IB_SEG_CONTAINS_BLIT);""",
        """                const uint64_t dst_pixel_va = ubwc_flags ? (dst_va + dst_ubwc.pixel_offset) : dst_va;
                invalidate_lrz_write(
                    dst_va,
                    std::max<uint64_t>(ubwc_flags ? dst_ubwc.total_bo_bytes : 0ULL,
                                       static_cast<uint64_t>(stride) * height));

                st = writer.ensure_budget(60, n_bos + 1, n_relocs, NM_IB_SEG_CONTAINS_BLIT);""",
    )
    text = replace_once(
        text,
        """                const bool b2t = (cmd.opcode == NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE);
                if (b2t) invalidate_lrz_write(cp.tex_va, static_cast<uint64_t>(cp.tex_bytes_per_row) * cp.tex_height);""",
        """                const bool b2t = (cmd.opcode == NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE);
                if (b2t) {
                    invalidate_lrz_write(
                        cp.tex_va,
                        std::max<uint64_t>(cp.tex_size_bytes,
                                           static_cast<uint64_t>(cp.tex_bytes_per_row) * cp.tex_height));
                }""",
    )
    return text


def prepare_ib_writer(text: str) -> str:
    text = replace_once(
        text,
        """    if (need_ccu_clean) {
        if (need_ccu_color) { NmEmitStatus st = emit_ev(CCU_CLEAN_COLOR); if (st != NM_EMIT_OK) return st; }
        if (need_ccu_depth) { NmEmitStatus st = emit_ev(CCU_CLEAN_DEPTH); if (st != NM_EMIT_OK) return st; }
        if (need_blit) { NmEmitStatus st = emit_ev(CCU_RESOLVE_CLEAN); if (st != NM_EMIT_OK) return st; }""",
        """    if (need_ccu_clean) {
        // Defense-in-depth: any dirty A2D blit requires CCU_CLEAN_COLOR in addition to CCU_RESOLVE_CLEAN.
        if (need_ccu_color || need_blit) { NmEmitStatus st = emit_ev(CCU_CLEAN_COLOR); if (st != NM_EMIT_OK) return st; }
        if (need_ccu_depth) { NmEmitStatus st = emit_ev(CCU_CLEAN_DEPTH); if (st != NM_EMIT_OK) return st; }
        if (need_blit) { NmEmitStatus st = emit_ev(CCU_RESOLVE_CLEAN); if (st != NM_EMIT_OK) return st; }""",
    )

    # Collapse Mode 5/7/8 thresholds into Mode 0 vs Mode 9.
    text = replace_once(
        text,
        "    const bool b4_one_wfi = (x1e_ws_gmem_live_mode() >= 8u);",
        "    const bool b4_one_wfi = (x1e_ws_gmem_live_mode() >= 9u);",
    )

    # Wrap emit_a740_fb_fetch_barrier() in ScopedBarrierEmit and update barrier_color_flushed_
    # / barrier_uche_invalidated_ / barrier_wfi_done_ so an adjacent RB->TPL1 or draw-0
    # FB-fetch check coalesces, while keeping barrier_ccu_flushed_ = false because this
    # barrier does NOT emit CCU_CLEAN_DEPTH (preserving depth flush on Depth+Color passes).
    text = replace_once(
        text,
        """    const uint32_t fbf_m = x1e_ws_gmem_live_mode();
    NmEmitStatus st = emit_ev(CCU_CLEAN_COLOR);
    if (st != NM_EMIT_OK) return st;
    if (fbf_m < 8u) {
        st = emit_ev(CCU_RESOLVE_CLEAN);
        if (st != NM_EMIT_OK) return st;
    }
    if (is_a750()) {
        st = emit_ev(CACHE_CLEAN);
        if (st != NM_EMIT_OK) return st;
    }

    // X1E_MODE7_ONE_WFI: Mesa A7XX tu6_emit_flushes orders CP_EVENT_WRITE7 events in HW
    // and only requires a single trailing CP_WAIT_FOR_IDLE (no mid-barrier WMW+WFI).
    const uint32_t fbf_mode = x1e_ws_gmem_live_mode();
    if (fbf_mode < 7u) {
        st = emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
        st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
    }

    // X1E_SYSMEM_TURBO_FBF: in mode >= 5 keep CCU color lines hot (no CCU_INVALIDATE_COLOR).
    if (fbf_mode < 5u) {
        st = emit_ev(CCU_INVALIDATE_COLOR);
        if (st != NM_EMIT_OK) return st;
    }
    st = emit_ev(CACHE_INVALIDATE7);
    if (st != NM_EMIT_OK) return st;

    return emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);""",
        """    struct ScopedBarrierEmit {
        bool &flag;
        explicit ScopedBarrierEmit(bool &f) : flag(f) { flag = true; }
        ~ScopedBarrierEmit() { flag = false; }
    } scoped_guard(in_barrier_emit_);

    const bool x1e_turbo = (x1e_ws_gmem_live_mode() >= 9u);
    NmEmitStatus st = emit_ev(CCU_CLEAN_COLOR);
    if (st != NM_EMIT_OK) return st;
    if (!x1e_turbo) {
        st = emit_ev(CCU_RESOLVE_CLEAN);
        if (st != NM_EMIT_OK) return st;
    }
    if (is_a750()) {
        st = emit_ev(CACHE_CLEAN);
        if (st != NM_EMIT_OK) return st;
    }
    if (!x1e_turbo) {
        st = emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
        st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
        st = emit_ev(CCU_INVALIDATE_COLOR);
        if (st != NM_EMIT_OK) return st;
    }
    st = emit_ev(CACHE_INVALIDATE7);
    if (st != NM_EMIT_OK) return st;
    st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
    if (st != NM_EMIT_OK) return st;

    dirty_ccu_color_ = false;
    if (!x1e_turbo) dirty_blit_ = false;
    if (is_a750()) dirty_uche_writes_ = false;
    barrier_color_flushed_ = true;
    // Never mark barrier_ccu_flushed_ = true here: emit_a740_fb_fetch_barrier() does not
    // emit CCU_CLEAN_DEPTH, and inside a Depth+Color SYSMEM pass a draw may have dirtied
    // CCU depth before END_PASS calls mark_ccu_depth_dirty(). barrier_rb_to_tpl1_satisfied()
    // checks barrier_color_flushed_ && barrier_uche_invalidated_ && barrier_wfi_done_, so
    // adjacent color RB->TPL1 barriers still coalesce while depth cleans are never dropped.
    barrier_ccu_flushed_ = false;
    barrier_uche_flushed_ = !dirty_uche_writes_;
    barrier_ccu_invalidated_ = !x1e_turbo;
    barrier_uche_invalidated_ = true;
    barrier_cche_invalidated_ = true;
    barrier_wfi_done_ = true;
    return NM_EMIT_OK;""",
    )

    text = replace_once(
        text,
        """    if (x1e_ws_gmem_live_mode() >= 7u && !clean_depth && !clean_blit &&
        barrier_rb_to_tpl1_satisfied()) {""",
        """    if (x1e_ws_gmem_live_mode() >= 9u && !clean_depth && !clean_blit &&
        barrier_rb_to_tpl1_satisfied()) {""",
    )
    text = replace_once(
        text,
        """    if (is_a750()) {
        st = emit_ev(CACHE_CLEAN);
        if (st != NM_EMIT_OK) return st;
    }
    if (x1e_ws_gmem_live_mode() < 7u) {""",
        """    if (is_a750()) {
        st = emit_ev(CACHE_CLEAN);
        if (st != NM_EMIT_OK) return st;
    }
    if (x1e_ws_gmem_live_mode() < 9u) {""",
    )

    # Adapted to post-NativeMetal-x1e-fix-cache-tracking.patch anchor:
    text = replace_once(
        text,
        """    dirty_ccu_color_ = false;
    if (clean_depth) dirty_ccu_depth_ = false;
    if (clean_blit) dirty_blit_ = false;
    barrier_color_flushed_ = true;
    // Shader, depth and blit writes this barrier did not clean are still pending: a later barrier has to do it.
    barrier_ccu_flushed_ = !dirty_ccu_depth_ && !dirty_blit_;
    barrier_uche_flushed_ = !dirty_uche_writes_;""",
        """    dirty_ccu_color_ = false;
    if (clean_depth) dirty_ccu_depth_ = false;
    if (clean_blit) dirty_blit_ = false;
    if (is_a750()) dirty_uche_writes_ = false;
    barrier_color_flushed_ = true;
    // Shader, depth and blit writes this barrier did not clean are still pending;
    // inside an active render pass without clean_depth, keep barrier_ccu_flushed_ false.
    barrier_ccu_flushed_ = (!in_pass() || clean_depth) && !dirty_ccu_depth_ && !dirty_blit_;
    barrier_uche_flushed_ = !dirty_uche_writes_;""",
    )

    # Adapted to post-NativeMetal-x1e-fix-cache-tracking.patch clear barrier anchor:
    text = replace_once(
        text,
        """    NmEmitStatus st = emit_ev(CCU_RESOLVE_CLEAN);
    if (st != NM_EMIT_OK) return st;
    if (clean_depth) {
        st = emit_ev(CCU_CLEAN_DEPTH);
        if (st != NM_EMIT_OK) return st;
    }
    if (x1e_ws_gmem_live_mode() < 7u) {
        st = emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
        st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
    }
    st = emit_ev(CCU_INVALIDATE_COLOR);
    if (st != NM_EMIT_OK) return st;
    if (clean_depth) {
        st = emit_ev(CCU_INVALIDATE_DEPTH);
        if (st != NM_EMIT_OK) return st;
    }
    st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
    if (st != NM_EMIT_OK) return st;

    // Only the clear itself was cleaned: colour rendered earlier and shader writes keep their own state.
    barrier_ccu_flushed_ = false;
    barrier_color_flushed_ = false;
    barrier_uche_flushed_ = !dirty_uche_writes_;
    barrier_ccu_invalidated_ = true;
    barrier_uche_invalidated_ = false;
    barrier_wfi_done_ = true;
    return NM_EMIT_OK;""",
        """    // Mesa tu_cmd_buffer.cc:366-378: invalidating CCU while it still has dirty lines does not
    // work on Adreno A7xx; always emit CCU_CLEAN_COLOR before CCU_INVALIDATE_COLOR when dirty.
    NmEmitStatus st = NM_EMIT_OK;
    if (dirty_ccu_color_ || dirty_blit_ || !barrier_color_flushed_) {
        st = emit_ev(CCU_CLEAN_COLOR);
        if (st != NM_EMIT_OK) return st;
    }
    st = emit_ev(CCU_RESOLVE_CLEAN);
    if (st != NM_EMIT_OK) return st;
    if (clean_depth) {
        st = emit_ev(CCU_CLEAN_DEPTH);
        if (st != NM_EMIT_OK) return st;
    }
    if (x1e_ws_gmem_live_mode() < 9u) {
        st = emit_pkt7(CP_WAIT_MEM_WRITES, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
        st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
        if (st != NM_EMIT_OK) return st;
    }
    st = emit_ev(CCU_INVALIDATE_COLOR);
    if (st != NM_EMIT_OK) return st;
    if (clean_depth) {
        st = emit_ev(CCU_INVALIDATE_DEPTH);
        if (st != NM_EMIT_OK) return st;
    }
    st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
    if (st != NM_EMIT_OK) return st;

    dirty_ccu_color_ = false;
    dirty_blit_ = false;
    if (clean_depth) dirty_ccu_depth_ = false;
    barrier_color_flushed_ = true;
    barrier_ccu_flushed_ = !dirty_ccu_depth_;
    barrier_uche_flushed_ = !dirty_uche_writes_;
    barrier_ccu_invalidated_ = true;
    barrier_uche_invalidated_ = false;
    barrier_wfi_done_ = true;
    return NM_EMIT_OK;""",
    )

    # Only force blit+UCHE publish on NM_IB_SEG_CONTAINS_BLIT segments when CP_BLIT /
    # CP_EXEC_CS was actually emitted or dirty blit/UCHE domains remain, preserving the
    # zero-spurious-CCU path for small CP_MEM_TO_MEM/CP_MEMCPY buffer copies.
    text = replace_once(
        text,
        """        if (!is_a750() && (batch_.segments.back().flags & NM_IB_SEG_CONTAINS_BLIT)) {
            // A readback can be the final command. Publish both blit and UCHE
            // writes before the fence, even after a coalesced barrier.
            reset_barrier_state();
            dirty_blit_ = true;
            dirty_uche_writes_ = true;
            NmEmitStatus st = emit_a740_barrier(true, false, true);
            if (st != NM_EMIT_OK) return st;
        } else if (is_final_segment && !is_a750() && !sDisableFastSync) {""",
        """        const bool seg_contains_blit = !is_a750() &&
            (batch_.segments.back().flags & NM_IB_SEG_CONTAINS_BLIT) != 0u;
        bool publish_work = false;
        if (seg_contains_blit) {
            bool saw_gpu_work = false;
            uint32_t wp = batch_.segments.back().word_offset;
            const uint32_t wend = wp + batch_.segments.back().word_count;
            while (wp < wend) {
                const uint32_t hdr = batch_.words[wp];
                const uint32_t ptype = hdr >> 28u;
                if (ptype == 7u) {
                    const uint32_t op = (hdr >> 16u) & 0x7Fu;
                    if (op == CP_BLIT || op == CP_EXEC_CS || op == CP_EXEC_CS_INDIRECT) {
                        saw_gpu_work = true;
                        break;
                    }
                    wp += 1u + (hdr & 0x7FFFu);
                } else if (ptype == 4u) {
                    wp += 1u + (hdr & 0x7Fu);
                } else {
                    break;
                }
            }
            publish_work = saw_gpu_work || dirty_blit_ || dirty_uche_writes_ ||
                (!dirty_cp_mem_write_ && !dirty_ccu_color_ && !dirty_ccu_depth_);
        }
        if (seg_contains_blit && publish_work) {
            // A readback can be the final command. Publish both blit and UCHE
            // writes before the fence, even after a coalesced barrier.
            reset_barrier_state();
            dirty_blit_ = true;
            dirty_uche_writes_ = true;
            NmEmitStatus st = emit_a740_barrier(true, false, true);
            if (st != NM_EMIT_OK) return st;
        } else if (is_final_segment && !is_a750() && !sDisableFastSync) {""",
    )
    return text


def prepare_sysmem_3d(text: str) -> str:
    # Note: GRAS_SC_CNTL.single_prim_mode raster_order_feedback fix for Mode 9 is already
    # provided upstream by patches/NativeMetal-x1e-fix-raster-order.patch (#135).

    # Honor NM_EXT2_FLAG_HAS_SAMPLE_MASK + ext2->reserved0 for RB_BLEND_CNTL.sample_mask
    # without changing NmRenderPipelineExt2Payload ABI size (#180).
    old_rb_blend = """    const auto rb_blend = A6XX_RB_BLEND_CNTL(
        .blend_reads_dest = blend_mask,
        .independent_blend = true,
        .dual_color_in_enable = blend_uses_dual_src,
        .alpha_to_coverage = ext2 && ((ext2->ext2_flags & NM_EXT2_FLAG_ALPHA_TO_COVERAGE) != 0u),
        .alpha_to_one = ext2 && ((ext2->ext2_flags & NM_EXT2_FLAG_ALPHA_TO_ONE) != 0u),
        .sample_mask = 0xFFFFu,
    );"""
    new_rb_blend = """#ifndef NM_EXT2_FLAG_HAS_SAMPLE_MASK
#define NM_EXT2_FLAG_HAS_SAMPLE_MASK (1u << 12)
#endif
    const uint32_t hw_sample_mask =
        (ext2 && ((ext2->ext2_flags & NM_EXT2_FLAG_HAS_SAMPLE_MASK) != 0u))
            ? (ext2->reserved0 & 0xFFFFu)
            : 0xFFFFu;
    const auto rb_blend = A6XX_RB_BLEND_CNTL(
        .blend_reads_dest = blend_mask,
        .independent_blend = true,
        .dual_color_in_enable = blend_uses_dual_src,
        .alpha_to_coverage = ext2 && ((ext2->ext2_flags & NM_EXT2_FLAG_ALPHA_TO_COVERAGE) != 0u),
        .alpha_to_one = ext2 && ((ext2->ext2_flags & NM_EXT2_FLAG_ALPHA_TO_ONE) != 0u),
        .sample_mask = hw_sample_mask,
    );"""
    text = replace_once(text, old_rb_blend, new_rb_blend)

    # Collapse Mode 5/8 thresholds into Mode 0 vs Mode 9.
    text = replace_once(
        text,
        "    const uint32_t x1eTurboMode = x1e_ws_gmem_live_mode();",
        "    const bool x1eTurbo = (x1e_ws_gmem_live_mode() >= 9u);",
    )
    text = replace_once(
        text,
        "        ((x1eTrackA & 0x04u) != 0u) && (x1eTurboMode >= 8u) &&",
        "        ((x1eTrackA & 0x04u) != 0u) && x1eTurbo &&",
    )
    text = replace_once(
        text,
        "    if (x1eTurboMode < 5u || !writer.sysmem_ccu_cntl_emitted()) {",
        "    if (!x1eTurbo || !writer.sysmem_ccu_cntl_emitted()) {",
    )
    text = replace_once(
        text,
        "        } else if (x1eTurboMode < 8u || (writer.sysmem_mrt_dirty_mask()",
        "        } else if (!x1eTurbo || (writer.sysmem_mrt_dirty_mask()",
    )
    text = replace_once(
        text,
        "    if (x1eTurboMode >= 8u) {",
        "    if (x1eTurbo) {",
    )
    text = replace_once(
        text,
        "    if (((x1eTrackA & 0x04u) != 0u) && (x1eTurboMode >= 8u) &&",
        "    if (((x1eTrackA & 0x04u) != 0u) && x1eTurbo &&",
    )

    # Mode 9 A2D clear barrier skips CACHE_INVALIDATE7; when raster_order_feedback is
    # active (FB-fetch pass), emit CACHE_INVALIDATE7 + WFI so Draw 0 reads the freshly
    # cleared pixels via TPL1/UCHE. Non-FBF passes emit zero extra packets.
    text = replace_once(
        text,
        """        if (x1eTurboMode >= 5u) {
            NmEmitStatus st_clr = writer.emit_a740_sysmem_clear_barrier(emitted_ds_clear);
            if (st_clr != NM_EMIT_OK) return st_clr;
        } else {""",
        """        if (x1eTurbo) {
            NmEmitStatus st_clr = writer.emit_a740_sysmem_clear_barrier(emitted_ds_clear);
            if (st_clr != NM_EMIT_OK) return st_clr;
            if (raster_order_feedback) {
                st_clr = writer.emit_a740_barrier(false, true, false);
                if (st_clr != NM_EMIT_OK) return st_clr;
            }
        } else {""",
    )
    return text



def apply_a6_compute_wait_for_me_header(text: str) -> str:
    text = replace_once(
        text,
        """        } else if (opcode == CP_EXEC_CS || opcode == CP_EXEC_CS_INDIRECT) {
            dirty_uche_writes_ = true;
            barrier_uche_flushed_ = false;""",
        """        } else if (opcode == CP_EXEC_CS || opcode == CP_EXEC_CS_INDIRECT) {
            dirty_uche_writes_ = true;
            barrier_uche_flushed_ = false;
        } else if (opcode == CP_WAIT_FOR_IDLE) {
            cs_need_wait_for_me_ = true;
        } else if (opcode == CP_WAIT_FOR_ME) {
            cs_need_wait_for_me_ = false;""",
    )
    text = replace_once(
        text,
        """    [[nodiscard]] bool hw_3d_init_emitted() const { return hw_3d_init_emitted_; }""",
        """    [[nodiscard]] bool hw_3d_init_emitted() const { return hw_3d_init_emitted_; }
    [[nodiscard]] bool cs_need_wait_for_me() const { return cs_need_wait_for_me_; }""",
    )
    text = replace_once(
        text,
        """    bool barrier_wfi_done_ = false;""",
        """    bool barrier_wfi_done_ = false;
    bool cs_need_wait_for_me_ = true;""",
    )
    return text


def apply_a6_compute_wait_for_me_ib_writer(text: str) -> str:
    return replace_once(
        text,
        """    sysmem_fast_gras_sc_ = 0u;
    reset_barrier_state();
    current_segment_ib2_dwords_ = 0;""",
        """    sysmem_fast_gras_sc_ = 0u;
    reset_barrier_state();
    cs_need_wait_for_me_ = true;
    current_segment_ib2_dwords_ = 0;""",
    )


def apply_a6_compute_wait_for_me_emitter(text: str) -> str:
    text = replace_once(
        text,
        """                const uint32_t worst_case =
                    36u + (const_vec4s > 0 ? (4u + const_dwords) : 0u) + (cs_instrlen_wa ? 8u : 0u);""",
        """                const uint32_t worst_case =
                    37u + (const_vec4s > 0 ? (4u + const_dwords) : 0u) + (cs_instrlen_wa ? 8u : 0u);""",
    )
    text = replace_once(
        text,
        """                const uint32_t exec_cs[4] = {0, gx, gy, gz};
                st = writer.emit_pkt7(CP_EXEC_CS, exec_cs, 4);""",
        """                if (writer.cs_need_wait_for_me()) {
                    st = writer.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0);
                    if (st != NM_EMIT_OK) return st;
                }
                const uint32_t exec_cs[4] = {0, gx, gy, gz};
                st = writer.emit_pkt7(CP_EXEC_CS, exec_cs, 4);""",
    )
    return text


def prepare_descriptors_a740(text: str) -> str:
    # PR #201 (5f16a4a): depth pyramid mip validation (samples == 1, mips <= 15,
    # D32F_S8 level-0 validated as D32F, 4 KiB-aligned array_pitch_bytes >= exact pyramid eff_layer).
    return replace_once(
        text,
        """        const bool depth_pyramid =
            params->array_pitch_bytes != 0u &&
            (params->pixel_format == NM_FMT_DEPTH16_UNORM || params->pixel_format == NM_FMT_DEPTH32_FLOAT ||
             params->pixel_format == NM_FMT_STENCIL8 || params->pixel_format == NM_FMT_DEPTH32_FLOAT_STENCIL8);
        if (mips > 1u && !depth_pyramid) {
            return NM_EMIT_FAIL(NM_EMIT_ERR_UNSUPPORTED_FEATURE);
        }
        NmEmitStatus tst = nm_a740_validate_tiled63_surface(
            params->gpu_va, 0u, 0u /* check_size=0 */,
            params->width, params->height, params->stride_bytes,
            params->pixel_format, samples, total_layers, &tiled);
        if (tst != NM_EMIT_OK) {
            return tst;
        }
        pitchalign_rel = tiled.pitchalign_rel;""",
        """        const bool depth_pyramid =
            params->array_pitch_bytes != 0u &&
            samples == 1u &&
            mips <= 15u &&
            (params->pixel_format == NM_FMT_DEPTH16_UNORM || params->pixel_format == NM_FMT_DEPTH32_FLOAT ||
             params->pixel_format == NM_FMT_STENCIL8 || params->pixel_format == NM_FMT_DEPTH32_FLOAT_STENCIL8);
        if (mips > 1u && !depth_pyramid) {
            return NM_EMIT_FAIL(NM_EMIT_ERR_UNSUPPORTED_FEATURE);
        }
        // For mipmapped combined D32F_S8, TPL1 samples the contiguous D32F mip pyramid
        // (with TILE_ALL set below); validate level-0 geometry against D32F and enforce
        // 4 KiB-aligned array_pitch_bytes >= exact pyramid eff_layer.
        const uint16_t tiled_fmt =
            (mips > 1u && params->pixel_format == NM_FMT_DEPTH32_FLOAT_STENCIL8)
                ? static_cast<uint16_t>(NM_FMT_DEPTH32_FLOAT)
                : params->pixel_format;
        NmEmitStatus tst = nm_a740_validate_tiled63_surface(
            params->gpu_va, 0u, 0u /* check_size=0 */,
            params->width, params->height, params->stride_bytes,
            tiled_fmt, samples, total_layers, &tiled);
        if (tst != NM_EMIT_OK) {
            return tst;
        }
        if (mips > 1u) {
            if ((params->array_pitch_bytes & 0xFFFu) != 0u) {
                return NM_EMIT_FAIL(NM_EMIT_ERR_INVALID_ALIGNMENT);
            }
            uint64_t mip_layer = 0ULL;
            for (uint32_t lvl = 0u; lvl < mips; ++lvl) {
                const uint32_t lh = (params->height >> lvl) ? (params->height >> lvl) : 1u;
                const uint32_t raw_p = (params->stride_bytes >> lvl) ? (params->stride_bytes >> lvl) : 1u;
                const uint32_t lp =
                    ((raw_p + tiled.pitch_align_bytes - 1u) / tiled.pitch_align_bytes) *
                    tiled.pitch_align_bytes;
                const uint32_t lh_al =
                    ((lh + tiled.height_align - 1u) / tiled.height_align) *
                    tiled.height_align;
                mip_layer += static_cast<uint64_t>(lh_al) * static_cast<uint64_t>(lp);
            }
            mip_layer = (mip_layer + 4095ULL) & ~4095ULL;
            if (mip_layer == 0ULL || mip_layer > UINT32_MAX ||
                static_cast<uint64_t>(params->array_pitch_bytes) < mip_layer) {
                return NM_EMIT_FAIL(NM_EMIT_ERR_BOUNDS_OVERFLOW);
            }
            tiled.layer_size = params->array_pitch_bytes;
        }
        pitchalign_rel = tiled.pitchalign_rel;""",
    )


def prepare(src_dir: Path, out_dir: Path) -> None:
    if src_dir.resolve() == out_dir.resolve():
        raise ValueError("Please use a separate output directory")
    out_dir.mkdir(parents=True, exist_ok=True)
    # Stage patched pm4_a740/ib_writer.hpp so -I<out_dir> overrides read-only include/ cleanly.
    ib_hdr_in = src_dir.parent / "include" / "pm4_a740" / "ib_writer.hpp"
    if ib_hdr_in.is_file():
        pm4_inc_out = out_dir / "pm4_a740"
        pm4_inc_out.mkdir(parents=True, exist_ok=True)
        (pm4_inc_out / "ib_writer.hpp").write_text(
            apply_a6_compute_wait_for_me_header(prepare_ib_writer_header(ib_hdr_in.read_text(encoding="utf-8"))),
            encoding="utf-8",
        )
    for name, transform in (
        ("descriptors_a740.cpp", prepare_descriptors_a740),
        ("emitter.cpp", lambda s: apply_a6_compute_wait_for_me_emitter(prepare_emitter(s))),
        ("ib_writer.cpp", lambda s: apply_a6_compute_wait_for_me_ib_writer(prepare_ib_writer(s))),
        ("sysmem_3d.cpp", prepare_sysmem_3d),
    ):
        text = transform((src_dir / name).read_text(encoding="utf-8"))
        (out_dir / name).write_text(text, encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("src_dir", type=Path)
    parser.add_argument("out_dir", type=Path)
    args = parser.parse_args()
    prepare(args.src_dir, args.out_dir)
