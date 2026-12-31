"""在独立构建目录生成 X1E 的 AIR 编译单元，保留上游源文件和缓存格式。"""

import argparse
from pathlib import Path


def replace_once(text, anchor, replacement):
    if text.count(anchor) != 1:
        raise ValueError(f"AIR 源文件版本不匹配，未找到唯一位置 {anchor[:70]!r}")
    return text.replace(anchor, replacement, 1)


def parser_source(text):
    anchor = "void sha256_bytes(const uint8_t *data, size_t len, uint8_t out[32]) {"
    return replace_once(text, anchor, anchor + """
    if (x1e_air::digest(data, len, nullptr, 0, out))
        return;""")


def cache_source(text):
    for marker in ("file_buf.data(), 96, payload.data(), payload.size(), file_sha",
                   "raw_data, 96, raw_data + 128, payload_bytes, calc_sha"):
        text = replace_once(text, "nm::air::sha256_bytes_two_part(" + marker + ")",
                            "x1e_air::digest(" + marker + ")")
    # What narrow_simdgroups and memory_tables change must not come from a cache that was written before it.
    for data, size in (("fe->bitcode_ptr", "fe->bitcode_size"), ("req->bitcode_bytes", "req->bitcode_size")):
        hashing = f"nm::air::sha256_bytes({data}, {size}, payload_hash);"
        text = replace_once(text, hashing, hashing + f"""
        if (memmem({data}, {size}, "air.simdgroup.barrier", 21)) payload_hash[0] ^= 1;
        if (memmem({data}, {size}, "air.indirect_buffer", 19)) payload_hash[0] ^= 2;""")
    # Bounded thread-safe in-process LRU cache of authenticated NMAC v3 shader blobs.
    # Avoids repeated open/fstat/read or cold AIR->NIR->IR3 compiles in sandboxed processes
    # where writable disk cache directories may fail.
    text = replace_once(
        text,
        "#include <map>\n#include <string>",
        "#ifdef __APPLE__\n#include <dispatch/dispatch.h>\n#endif\n#include <list>\n#include <map>\n#include <string>\n#include <unordered_map>",
    )
    text = replace_once(
        text,
        "std::atomic<uint64_t> g_tmp_seq{1};",
        """std::atomic<uint64_t> g_tmp_seq{1};

struct X1EAirMemCache {
    static constexpr size_t kMaxEntries = 1024u;
    static constexpr size_t kMaxTotalBytes = 24u * 1024u * 1024u;
    static constexpr size_t kMaxSingleBytes = 2u * 1024u * 1024u;

    struct Entry {
        std::string key;
        std::shared_ptr<const std::vector<uint8_t>> blob;
    };

    std::mutex mu;
    std::list<Entry> lru;
    std::unordered_map<std::string, std::list<Entry>::iterator> index;
    size_t total_bytes = 0u;

    static std::string make_key(uint32_t chip_id, const char hex[65]) {
        std::string k;
        k.reserve(4u + 64u);
        k.push_back(static_cast<char>(chip_id & 0xFFu));
        k.push_back(static_cast<char>((chip_id >> 8) & 0xFFu));
        k.push_back(static_cast<char>((chip_id >> 16) & 0xFFu));
        k.push_back(static_cast<char>((chip_id >> 24) & 0xFFu));
        k.append(hex, 64u);
        return k;
    }

    std::shared_ptr<const std::vector<uint8_t>> get(uint32_t chip_id, const char hex[65]) {
        const std::string k = make_key(chip_id, hex);
        std::lock_guard<std::mutex> lk(mu);
        auto it = index.find(k);
        if (it == index.end()) return nullptr;
        lru.splice(lru.begin(), lru, it->second);
        return it->second->blob;
    }

    void put(uint32_t chip_id, const char hex[65], const uint8_t *data, size_t size) {
        if (!data || size == 0u || size > kMaxSingleBytes) return;
        std::string k = make_key(chip_id, hex);
        auto blob = std::make_shared<const std::vector<uint8_t>>(data, data + size);
        const size_t sz = blob->size();
        std::lock_guard<std::mutex> lk(mu);
        auto it = index.find(k);
        if (it != index.end()) {
            total_bytes -= it->second->blob->size();
            it->second->blob = std::move(blob);
            total_bytes += sz;
            lru.splice(lru.begin(), lru, it->second);
        } else {
            lru.push_front(Entry{std::move(k), std::move(blob)});
            index.emplace(lru.front().key, lru.begin());
            total_bytes += sz;
        }
        while (lru.size() > kMaxEntries || total_bytes > kMaxTotalBytes) {
            const auto &back = lru.back();
            total_bytes -= back.blob->size();
            index.erase(back.key);
            lru.pop_back();
        }
    }

    void put(uint32_t chip_id, const char hex[65], const std::vector<uint8_t> &bytes) {
        put(chip_id, hex, bytes.data(), bytes.size());
    }

    // Memory-pressure eviction: critical clears all entries; warn evicts the oldest LRU half.
    // All shared_ptr blobs are dropped strictly outside `mu`.
    void trim_for_memory_pressure(bool critical) {
        std::vector<std::shared_ptr<const std::vector<uint8_t>>> to_release;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (lru.empty()) return;
            if (critical) {
                to_release.reserve(lru.size());
                for (auto &e : lru) to_release.push_back(std::move(e.blob));
                lru.clear();
                index.clear();
                total_bytes = 0u;
            } else {
                const size_t target_entries = lru.size() / 2u;
                const size_t target_bytes = total_bytes / 2u;
                while (!lru.empty() && (lru.size() > target_entries || total_bytes > target_bytes)) {
                    auto &back = lru.back();
                    total_bytes -= back.blob->size();
                    index.erase(back.key);
                    to_release.push_back(std::move(back.blob));
                    lru.pop_back();
                }
            }
        }
    }
};

X1EAirMemCache &x1e_air_mem_cache() {
    static auto *cache = []() {
        auto *c = new X1EAirMemCache();
#ifdef __APPLE__
        static dispatch_source_t sAirMemPressureSrc = nullptr;
        sAirMemPressureSrc = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
            DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        if (sAirMemPressureSrc) {
            dispatch_source_set_event_handler(sAirMemPressureSrc, ^{
                const unsigned long flags = dispatch_source_get_data(sAirMemPressureSrc);
                c->trim_for_memory_pressure((flags & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0UL);
            });
            dispatch_resume(sAirMemPressureSrc);
        }
#endif
        return c;
    }();
    return *cache;
}""",
    )
    text = replace_once(
        text,
        """NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader) {
    if (!cache_dir || !cache_dir[0] || !valid_hex_key(key) || !shader ||
        !shader->ir3_bytes || shader->ir3_byte_count == 0) {
        return NM_AIR_CACHE_ERR_INVALID;
    }""",
        """static NmAirCacheStatus encode_cache_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          std::vector<uint8_t> &file_buf) {
    if (!valid_hex_key(key) || !shader ||
        !shader->ir3_bytes || shader->ir3_byte_count == 0) {
        return NM_AIR_CACHE_ERR_INVALID;
    }""",
    )
    text = replace_once(
        text,
        """    std::vector<uint8_t> file_buf;
    file_buf.reserve(128 + payload.size());""",
        """    file_buf.clear();
    file_buf.reserve(128 + payload.size());""",
    )
    text = replace_once(
        text,
        """    // Header must be exactly 128 bytes
    if (file_buf.size() != 128) return NM_AIR_CACHE_ERR_INVALID;
    put_bytes(file_buf, payload.data(), payload.size());

    const bool metal_sandbox = is_metal_sandbox_cache_dir(cache_dir);""",
        """    // Header must be exactly 128 bytes
    if (file_buf.size() != 128) return NM_AIR_CACHE_ERR_INVALID;
    put_bytes(file_buf, payload.data(), payload.size());
    return NM_AIR_CACHE_STORED;
}

NmAirCacheStatus nm_air_cache_encode_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          uint8_t **out_bytes,
                                          size_t *out_size) {
    if (!out_bytes || !out_size) return NM_AIR_CACHE_ERR_INVALID;
    *out_bytes = nullptr;
    *out_size = 0;
    std::vector<uint8_t> file_buf;
    const NmAirCacheStatus st = encode_cache_blob(key, shader, file_buf);
    if (st != NM_AIR_CACHE_STORED) return st;
    auto *copy = static_cast<uint8_t *>(std::malloc(file_buf.size()));
    if (!copy) return NM_AIR_CACHE_ERR_OOM;
    std::memcpy(copy, file_buf.data(), file_buf.size());
    *out_bytes = copy;
    *out_size = file_buf.size();
    return NM_AIR_CACHE_STORED;
}

NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader) {
    if (!cache_dir || !cache_dir[0]) {
        return NM_AIR_CACHE_ERR_INVALID;
    }
    std::vector<uint8_t> file_buf;
    const NmAirCacheStatus enc_st = encode_cache_blob(key, shader, file_buf);
    if (enc_st != NM_AIR_CACHE_STORED) return enc_st;

    const bool metal_sandbox = is_metal_sandbox_cache_dir(cache_dir);""",
    )
    text = replace_once(
        text,
        """    return NM_AIR_CACHE_HIT;
}

NmAirCacheStatus nm_air_cache_load(const char *cache_dir,""",
        """    return NM_AIR_CACHE_HIT;
}

NmAirCacheStatus nm_air_cache_decode_blob(const uint8_t *blob,
                                          size_t blob_size,
                                          uint32_t chip_id,
                                          const NmAirCacheKey *key,
                                          NmAirCompiledShader *out_shader) {
    if (!blob || blob_size < 128 || !valid_hex_key(key) || !out_shader) {
        return NM_AIR_CACHE_ERR_INVALID;
    }
    std::memset(out_shader, 0, sizeof(*out_shader));
    const NmAirCacheStatus st_dec = decode_cache_blob(blob, blob_size, chip_id, key, out_shader);
    if (st_dec == NM_AIR_CACHE_HIT) {
        x1e_air_mem_cache().put(chip_id, key->hex, blob, blob_size);
    }
    return st_dec;
}

NmAirCacheStatus nm_air_cache_load(const char *cache_dir,""",
    )
    # Layer the in-process authenticated-blob RAM cache onto the encode/store and
    # decode/load APIs (":mem:" directory bypasses disk).
    text = replace_once(
        text,
        """    std::vector<uint8_t> file_buf;
    const NmAirCacheStatus enc_st = encode_cache_blob(key, shader, file_buf);
    if (enc_st != NM_AIR_CACHE_STORED) return enc_st;

    const bool metal_sandbox = is_metal_sandbox_cache_dir(cache_dir);""",
        """    std::vector<uint8_t> file_buf;
    const NmAirCacheStatus enc_st = encode_cache_blob(key, shader, file_buf);
    if (enc_st != NM_AIR_CACHE_STORED) return enc_st;

    x1e_air_mem_cache().put(shader->reflection.chip_id, key->hex, file_buf);
    if (std::strcmp(cache_dir, ":mem:") == 0) {
        return NM_AIR_CACHE_STORED;
    }

    const bool metal_sandbox = is_metal_sandbox_cache_dir(cache_dir);""",
    )
    text = replace_once(
        text,
        """    std::memset(out_shader, 0, sizeof(*out_shader));

    const std::string final_path = cache_entry_path(cache_dir, *key);""",
        """    std::memset(out_shader, 0, sizeof(*out_shader));

    if (auto cached = x1e_air_mem_cache().get(chip_id, key->hex)) {
        if (decode_cache_blob(cached->data(), cached->size(), chip_id, key, out_shader) == NM_AIR_CACHE_HIT) {
            return NM_AIR_CACHE_HIT;
        }
        std::memset(out_shader, 0, sizeof(*out_shader));
    }
    if (std::strcmp(cache_dir, ":mem:") == 0) {
        return NM_AIR_CACHE_MISS;
    }

    const std::string final_path = cache_entry_path(cache_dir, *key);""",
    )
    text = replace_once(
        text,
        """    if (got != raw.size()) return NM_AIR_CACHE_ERR_CORRUPT;
    return decode_cache_blob(raw.data(), raw.size(), chip_id, key, out_shader);""",
        """    if (got != raw.size()) return NM_AIR_CACHE_ERR_CORRUPT;
    const NmAirCacheStatus st_dec = decode_cache_blob(raw.data(), raw.size(), chip_id, key, out_shader);
    if (st_dec == NM_AIR_CACHE_HIT) {
        x1e_air_mem_cache().put(chip_id, key->hex, raw);
    }
    return st_dec;""",
    )
    text = replace_once(
        text,
        """            return decode_cache_blob(blob_copy.data(), blob_copy.size(), chip_id, key, out_shader);""",
        """            const NmAirCacheStatus st_dec =
                decode_cache_blob(blob_copy.data(), blob_copy.size(), chip_id, key, out_shader);
            if (st_dec == NM_AIR_CACHE_HIT) {
                x1e_air_mem_cache().put(chip_id, key->hex, blob_copy);
            }
            return st_dec;""",
    )
    return text


def cache_header_source(text):
    anchor = """NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader);"""
    addition = """

/* Serialize a compiled IR3 shader + reflection into a self-authenticating .nmir3 blob.
 * On NM_AIR_CACHE_STORED, caller owns *out_bytes and frees it with free(). */
NmAirCacheStatus nm_air_cache_encode_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          uint8_t **out_bytes,
                                          size_t *out_size);

/* Decode and SHA-256-validate a serialized .nmir3 blob.
 * On NM_AIR_CACHE_HIT, caller owns out_shader and frees it with nm_air_shader_free(). */
NmAirCacheStatus nm_air_cache_decode_blob(const uint8_t *blob,
                                          size_t blob_size,
                                          uint32_t chip_id,
                                          const NmAirCacheKey *key,
                                          NmAirCompiledShader *out_shader);"""
    return replace_once(text, anchor, anchor + addition)


def dynamic_threadgroup_source(text):
    # Keep the fixed stride for ordinary kernels. Only a scoped specialization
    # supplies a layout, and AIR must account for its own static allocations.
    member = "    std::vector<nir_load_const_instr *> dyn_tg_base_lcs_;"
    text = replace_once(text, member, member + "\n    std::vector<uint32_t> dyn_tg_indices_;")
    push = "                        dyn_tg_base_lcs_.push_back(base_lc);"
    text = replace_once(text, push, push + "\n                        dyn_tg_indices_.push_back(arg.location_index);")
    fallback = "        const uint64_t extra_bytes = (dyn_count - 1ULL) * 4096ULL;"
    begin = "        if (dyn_count >= 2ULL && opts_.bindless && entry_.stage == AirStage::Compute) {"
    assert text.count(begin) == 1 and text.count(fallback) == 1
    offset_table = text[text.index(begin):text.index(fallback)]
    assert "256u + k * 4u" in offset_table
    text = replace_once(text, offset_table, "")
    text = replace_once(text, fallback, """        if (auto *request = x1e_tg::current(); request && entry_.stage == AirStage::Compute) {
            uint32_t offsets[x1e_tg::slots]{}, total = 0;
            if (dyn_count > x1e_tg::slots || dyn_tg_indices_.size() != dyn_count ||
                !x1e_tg::pack(request->layout, static_shared, dyn_tg_indices_.data(),
                              static_cast<uint32_t>(dyn_count), offsets, total)) {
                return fail(NM_AIR_ERR_UNSUPPORTED_OPCODE, "invalid dynamic threadgroup layout");
            }
            for (size_t i = 0; i < dyn_count; ++i)
                dyn_tg_base_lcs_[i]->value[0].u32 = offsets[i];
            b_.shader->info.shared_size = total;
            request->applied = true;
            return true;
        }
""" + fallback)
    return '#include "../X1EThreadgroup.hpp"\n' + text


def math_intrinsics(text):
    # Shaders of the system use these (sincos and sinpi in Core Image and RealityKit, usub.sat in the local correlation of
    # Metal Performance Shaders). Without them the pipeline fails, which Metal Performance Shaders answers with abort().
    anchor = "        // Contract 7 strict honesty: never silently drop an unsupported intrinsic!"
    return replace_once(text, anchor, """        // Saturating and averaging integers, without the need for a wider type.
        const bool llvm_sat = contains(op, ".sat.") && (starts_with(op, "llvm.uadd.") || starts_with(op, "llvm.usub.") ||
                                                        starts_with(op, "llvm.sadd.") || starts_with(op, "llvm.ssub."));
        if ((llvm_sat || starts_with(op, "air.add_sat.") || starts_with(op, "air.sub_sat.")) &&
            a0() && a1() && a0()->bit_size >= 8u && a0()->bit_size <= 64u &&
            a1()->bit_size == a0()->bit_size) {
            nir_def *x = a0(), *y = a1();
            const uint32_t bs = x->bit_size;
            const bool is_signed = llvm_sat ? op[5] == 's' : contains(op, ".s.");
            const bool is_add = contains(op, "add");
            nir_def *r = is_add ? nir_iadd(&b_, x, y) : nir_isub(&b_, x, y);
            if (is_signed) {
                const int64_t top = int64_t((uint64_t(1) << (bs - 1)) - 1);
                nir_def *over = nir_iand(&b_, nir_ixor(&b_, x, r), nir_ixor(&b_, is_add ? y : x, is_add ? r : y));
                nir_def *limit = nir_ixor(&b_, nir_ishr_imm(&b_, x, static_cast<int>(bs - 1)), nir_imm_intN_t(&b_, top, bs));
                out.ssa = nir_bcsel(&b_, nir_ilt(&b_, over, nir_imm_intN_t(&b_, 0, bs)), limit, r);
            } else {
                out.ssa = is_add ? nir_bcsel(&b_, nir_ult(&b_, r, x), nir_imm_intN_t(&b_, -1, bs), r)
                                 : nir_bcsel(&b_, nir_ult(&b_, x, y), nir_imm_intN_t(&b_, 0, bs), r);
            }
            return true;
        }
        if ((starts_with(op, "air.hadd.") || starts_with(op, "air.rhadd.")) &&
            a0() && a1() && a0()->bit_size >= 8u && a0()->bit_size <= 64u &&
            a1()->bit_size == a0()->bit_size) {
            nir_def *x = a0(), *y = a1(), *d = nir_ixor(&b_, x, y);
            nir_def *half = contains(op, ".s.") ? nir_ishr_imm(&b_, d, 1) : nir_ushr_imm(&b_, d, 1);
            out.ssa = starts_with(op, "air.rhadd.") ? nir_isub(&b_, nir_ior(&b_, x, y), half)
                                                    : nir_iadd(&b_, nir_iand(&b_, x, y), half);
            return true;
        }
        if (starts_with(op, "air.mul_hi.") && a0() && a1() &&
            a0()->bit_size >= 8u && a0()->bit_size <= 32u && a1()->bit_size == a0()->bit_size) {
            const bool is_signed = contains(op, ".s.");
            nir_def *x = a0(), *y = a1();
            const uint32_t bs = x->bit_size;
            if (bs == 32) {
                out.ssa = is_signed ? nir_imul_high(&b_, x, y) : nir_umul_high(&b_, x, y);
            } else {
                x = is_signed ? nir_i2i32(&b_, x) : nir_u2u32(&b_, x);
                y = is_signed ? nir_i2i32(&b_, y) : nir_u2u32(&b_, y);
                out.ssa = nir_u2uN(&b_, nir_ushr_imm(&b_, nir_imul(&b_, x, y), static_cast<int>(bs)), bs);
            }
            return true;
        }
        if ((starts_with(op, "air.max3.") || starts_with(op, "air.min3.") || starts_with(op, "air.median3.")) &&
            a0() && a1() && a2()) {
            const bool is_signed = contains(op, ".s.");
            auto hi = [&](nir_def *x, nir_def *y) { return is_signed ? nir_imax(&b_, x, y) : nir_umax(&b_, x, y); };
            auto lo = [&](nir_def *x, nir_def *y) { return is_signed ? nir_imin(&b_, x, y) : nir_umin(&b_, x, y); };
            out.ssa = starts_with(op, "air.max3.")   ? hi(hi(a0(), a1()), a2())
                      : starts_with(op, "air.min3.") ? lo(lo(a0(), a1()), a2())
                                                     : hi(lo(a0(), a1()), lo(hi(a0(), a1()), a2()));
            return true;
        }
        if (starts_with(op, "llvm.copysign.") && a0() && a1() &&
            (a0()->bit_size == 16u || a0()->bit_size == 32u || a0()->bit_size == 64u) &&
            a1()->bit_size == a0()->bit_size) {
            const uint32_t bs = a0()->bit_size;
            const int64_t top = int64_t((uint64_t(1) << (bs - 1)) - 1);
            out.ssa = nir_ior(&b_, nir_iand(&b_, a0(), nir_imm_intN_t(&b_, top, bs)),
                              nir_iand(&b_, a1(), nir_imm_intN_t(&b_, ~top, bs)));
            return true;
        }
        // The sine is the value, the cosine goes through the pointer (scalar & vector safe).
        if (starts_with(op, "air.sincos.") && a0() && args.size() >= 2 && args[1].is_ptr &&
            (a0()->bit_size == 16u || a0()->bit_size == 32u)) {
            out.ssa = nir_fsin(&b_, a0());
            AirVal cosine;
            uint32_t cos_tid = inst.type_id;
            const uint32_t ptid = args[1].ptr.pointee_tid;
            if (ptid != 0u && cur_mod_ && ptid < cur_mod_->types.size()) {
                uint32_t pnc = 0u, pbs = 0u;
                bool pfp = false;
                if (get_vec_info(ptid, pnc, pbs, pfp) &&
                    pnc == a0()->num_components && pbs == a0()->bit_size) {
                    cos_tid = ptid;
                }
            }
            cosine.type_id = cos_tid;
            cosine.ssa = nir_fcos(&b_, a0());
            // Element alignment (bit_size / 8) is conservative for both packed and aligned vectors.
            const uint32_t elem_align = std::max<uint32_t>(1u, a0()->bit_size / 8u);
            return lower_store(args[1].ptr, cosine, elem_align);
        }
        const bool sinpi = starts_with(op, "air.sinpi."), cospi = starts_with(op, "air.cospi."), tanpi = starts_with(op, "air.tanpi.");
        if ((sinpi || cospi || tanpi) && a0() && (a0()->bit_size == 16u || a0()->bit_size == 32u)) {
            const uint32_t bs = a0()->bit_size;
            nir_def *x = bs == 32 ? a0() : nir_f2f32(&b_, a0());
            // Whole turns go first, while they are exact.
            x = nir_fsub(&b_, x, nir_fmul_imm(&b_, nir_fround_even(&b_, nir_fmul_imm(&b_, x, 0.5)), 2.0));
            nir_def *a = nir_fmul_imm(&b_, x, 3.1415926535897932);
            nir_def *r = sinpi ? nir_fsin(&b_, a) : cospi ? nir_fcos(&b_, a) : nir_fdiv(&b_, nir_fsin(&b_, a), nir_fcos(&b_, a));
            out.ssa = bs == 32 ? r : nir_f2fN(&b_, r, bs);
            return true;
        }
        const bool asinh = starts_with(op, "air.asinh."), acosh = starts_with(op, "air.acosh."), atanh = starts_with(op, "air.atanh.");
        if ((asinh || acosh || atanh) && a0() && (a0()->bit_size == 16u || a0()->bit_size == 32u)) {
            const uint32_t bs = a0()->bit_size;
            nir_def *x = bs == 32 ? a0() : nir_f2f32(&b_, a0());
            nir_def *ax = nir_fabs(&b_, x), *one = nir_imm_float(&b_, 1.0f), *x2 = nir_fmul(&b_, x, x);
            const double ln2 = 0.69314718055994531;
            nir_def *r;
            if (atanh) {
                r = nir_fmul_imm(&b_, nir_flog2(&b_, nir_fdiv(&b_, nir_fadd(&b_, one, x), nir_fsub(&b_, one, x))), 0.5 * ln2);
            } else {
                nir_def *root = asinh ? nir_fsqrt(&b_, nir_fadd(&b_, x2, one))
                                      : nir_fsqrt(&b_, nir_fmul(&b_, nir_fsub(&b_, x, one), nir_fadd(&b_, x, one)));
                nir_def *l = nir_flog2(&b_, nir_fadd(&b_, asinh ? ax : x, root));
                // The square would overflow; only use fabs(x) for asinh so acosh(x < 1) stays NaN.
                l = nir_bcsel(&b_, nir_flt(&b_, nir_imm_float(&b_, 1e9f), asinh ? ax : x), nir_fadd(&b_, nir_flog2(&b_, ax), one), l);
                r = nir_fmul_imm(&b_, l, ln2);
                if (asinh) r = nir_bcsel(&b_, nir_flt(&b_, x, nir_imm_float(&b_, 0.0f)), nir_fneg(&b_, r), r);
                else r = nir_bcsel(&b_, nir_flt(&b_, x, one), nir_imm_float(&b_, __builtin_nanf("")), r);
            }
            if (!acosh) {
                // The logarithm of a number close to one loses the digits of a small x.
                static const double sinh_terms[] = {-15.0 / 336, 3.0 / 40, -1.0 / 6, 1}, tanh_terms[] = {1.0 / 7, 1.0 / 5, 1.0 / 3, 1};
                const double *k = asinh ? sinh_terms : tanh_terms;
                nir_def *p = nir_imm_float(&b_, float(k[0]));
                for (int i = 1; i < 4; ++i) p = nir_fmad(&b_, p, x2, nir_imm_float(&b_, float(k[i])));
                r = nir_bcsel(&b_, nir_flt(&b_, ax, nir_imm_float(&b_, 0.125f)), nir_fmul(&b_, x, p), r);
            }
            out.ssa = bs == 32 ? r : nir_f2fN(&b_, r, bs);
            return true;
        }

""" + anchor)


def narrow_simdgroups(text):
    # Kernels that reduce through threadgroup memory in steps of threads_per_simdgroup (half a thousand in Metal Performance
    # Shaders and Core Image) know widths up to 32 and leave out the rest of a wider group without an error. Their lanes only
    # meet at simdgroup barriers, so groups of 32 are correct whatever the width of the wave. Kernels with simd_ functions
    # work across the whole wave and keep its width.
    text = replace_once(text, """        std::unordered_set<const AirFunction *> vis{&entry_fn};
        while (!work.empty()) {
            const AirFunction *fn = work.back();""", """        std::unordered_set<const AirFunction *> vis{&entry_fn};
        bool barrier = false, lanes = false;
        while (!work.empty()) {
            const AirFunction *fn = work.back();""")
    return replace_once(text, """                        func_uses_sgm_ = true;
                        return;
                    }
                    if (!callee->is_declaration && vis.insert(callee).second) {
                        work.push_back(callee);
                    }
                }
            }
        }
""", """                        func_uses_sgm_ = true;
                        return;
                    }
                    barrier |= callee->name == "air.simdgroup.barrier";
                    lanes |= starts_with(callee->name, "air.simd_") || starts_with(callee->name, "air.quad_");
                    if (!callee->is_declaration && vis.insert(callee).second) {
                        work.push_back(callee);
                    }
                }
            }
        }
        func_uses_sgm_ = barrier && !lanes && entry_.stage == AirStage::Compute;
""")


def memory_tables(text):
    # Argument buffers hold GPU addresses and resource ids, whether an encoder or the program itself (DXMT) wrote them. Shaders
    # read them from there: nothing fills the slots that the descriptor table sets aside for them, so what came from those was
    # zero, and ids past 31 failed to compile. Function tables stay as they are, their calls are resolved at compile time.
    text = replace_once(text, "class AirToNirLowerer {\n", """static LoweringOptions with_memory_tables(LoweringOptions opts, const AirEntryPointMeta &entry) {
    bool resources = false, functions = false;
    for (const auto &arg : entry.inputs) {
        if (arg.kind != AirArgKind::ArgumentBuffer) continue;
        for (const auto &f : arg.argbuf_fields) {
            functions |= f.kind == AirArgKind::VisibleFunctionTable;
            resources |= f.kind != AirArgKind::Unknown;
        }
    }
    opts.tier2_argbuf |= resources && !functions;
    return opts;
}

class AirToNirLowerer {
""")
    text = replace_once(text, "entry_(entry), opts_(opts),", "entry_(entry), opts_(with_memory_tables(opts, entry)),")
    text = replace_once(text, "    const LoweringOptions &opts_;\n", "    const LoweringOptions opts_;\n")
    # A texture from a fixed place of the table is the same for the whole wave. Any other may differ from lane to lane.
    text = replace_once(text, "    nir_def *make_tex_bindless_handle(const PointerRef &p) {\n", """    bool varies(const PointerRef &p) {
        if (p.kind != PtrKind::GlobalAddr || !p.global_va) return false;
        nir_instr *pack = nir_def_instr(p.global_va);
        if (pack->type != nir_instr_type_alu || nir_instr_as_alu(pack)->op != nir_op_pack_64_2x32) return true;
        nir_instr *load = nir_def_instr(nir_instr_as_alu(pack)->src[0].src.ssa);
        uint64_t at = 0;
        return load->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(load)->intrinsic != nir_intrinsic_load_ubo ||
               !eval_const_u64(nir_instr_as_intrinsic(load)->src[1].ssa, at);
    }

    nir_def *make_tex_bindless_handle(const PointerRef &p) {
""")
    anchor = "            if (!opts_.bindless) tex->texture_index = rtex_ptr.metal_index;\n"
    text = replace_once(text, anchor, anchor + "            tex->texture_non_uniform = varies(rtex_ptr);\n")
    anchor = "                    tex->sampler_index = smp_ptr.metal_index;\n                }\n"
    text = replace_once(text, anchor, anchor + """                tex->texture_non_uniform = varies(stex_ptr);
                tex->sampler_non_uniform = varies(smp_ptr);
""")
    for call, indices in (("_nir_build_bindless_image_store(&b_, h,", "idx"),
                          ("old_scalar = _nir_build_bindless_image_atomic_swap(", "aidx"),
                          ("old_scalar = _nir_build_bindless_image_atomic(", "aidx")):
        text = replace_once(text, call, f"if (varies(tex_ptr)) {indices}.access = ACCESS_NON_UNIFORM;\n                " + call)
    return text


def lowering_source(text):
    text = memory_tables(text)
    text = math_intrinsics(text)
    text = narrow_simdgroups(text)
    text = dynamic_threadgroup_source(text)
    # Only compute encoders initialize slot 31 in the local descriptor contract.
    guard = "        if ((p.kind == PtrKind::DeviceBuffer || p.kind == PtrKind::ConstantBuffer ||"
    assert text.count(guard) == 2
    text = text.replace(guard, guard.replace("if ((", "if (entry_.stage == AirStage::Compute && ("))
    # Yoga binds descriptors by fixed slots. Densified scalar slots, inline ST6 UBOS
    # and TP-pointer promotion also require the newer PM4 and frontend wiring.
    for feature in ("can_compact_bindless_slots", "can_promote_argbuf_tp_in_stage", "can_use_direct_st6_ubo"):
        anchor = "    bool " + feature + "() const {"
        text = replace_once(text, anchor, anchor + "\n        return false; // X1E fixed descriptor contract")
    # Keep the upstream three-pass binding. Avoid copying unchanged metadata.
    text = replace_once(text, "            AirArgMeta arg;", "            const AirArgMeta *arg;")
    text = replace_once(text, "        std::vector<ResolvedEntryArg> resolved_args;", """
        std::vector<AirArgMeta> changed;
        changed.reserve(entry_.inputs.size());
        std::vector<ResolvedEntryArg> resolved_args;""")
    text = replace_once(text, "            AirArgMeta arg = raw_arg;", """            const bool needs_copy =
                raw_arg.fc_pred_global_val_id != UINT32_MAX ||
                raw_arg.location_index_global_val_id != UINT32_MAX ||
                raw_arg.array_length_global_val_id != UINT32_MAX ||
                (raw_arg.kind == AirArgKind::Buffer && raw_arg.address_space == 2 &&
                 !(raw_arg.access & NM_AIR_ACCESS_WRITE) && raw_arg.buffer_size == 0u);
            if (needs_copy) changed.push_back(raw_arg);
            const AirArgMeta &arg = needs_copy ? changed.back() : raw_arg;""")
    first = text.index("            if (arg.fc_pred_global_val_id", text.index("const bool needs_copy ="))
    last = text.index("            uint8_t pass = 0u;", first)
    span = text[first:last]
    for field in ("unused", "location_index", "has_location_index", "array_length", "buffer_size"):
        span = span.replace("arg." + field + " = ", "changed.back()." + field + " = ")
    text = text[:first] + span + text[last:]
    text = replace_once(text, "ResolvedEntryArg{std::move(arg), vid, tid, pass}",
                        "ResolvedEntryArg{&arg, vid, tid, pass}")
    text = replace_once(text, "bind_single_entry_arg(ra.arg, ra.tid,", "bind_single_entry_arg(*ra.arg, ra.tid,")
    assert "std::string normalized;" in text and "phase=AIR-entry" in text
    return text


def cabi_source(text):
    assert "fc_cache.map.size() >= 512u" in text
    # B4: Mesa ir3_compiler_create() 对 gen>=5 默认把 max_workgroup_count[0..2] 设为 65535，
    # 会诱发 NIR 将 workgroup_id 乘数降为 16-bit 导致 >65535 threadgroups 派发静默截断覆写。
    # 统一清零全部 6 个 ir3_compiler* 实例，并升级着色器缓存版本号后缀（+wg32）强制失效旧 .nmir3 缓存。
    text = replace_once(
        text,
        "    if (ctx->ir3->gen >= 7) {",
        """    for (struct ir3_compiler *c : {ctx->ir3, ctx->ir3_safe, ctx->ir3_gfx, ctx->ir3_gfx_safe,
                                   ctx->ir3_nosalu, ctx->ir3_nosalu_safe}) {
        if (c) {
            c->nir_options.max_workgroup_count[0] = 0;
            c->nir_options.max_workgroup_count[1] = 0;
            c->nir_options.max_workgroup_count[2] = 0;
        }
    }
    if (ctx->ir3->gen >= 7) {""",
    )
    return replace_once(text, "    return sRev.c_str();", """
    const char *no_sl_env = std::getenv("NM_AIR_NO_UNROLL_SHORT_LOOPS");
    const bool no_short_loop = (no_sl_env && no_sl_env[0] == '1' && no_sl_env[1] == '\\0');
    const char *no_f16_div_env = std::getenv("NM_AIR_NO_WIDEN_F16_DIV");
    const bool no_f16_div = (no_f16_div_env && no_f16_div_env[0] && no_f16_div_env[0] != '0');
    if (!no_f16_div && !no_short_loop) {
        static const std::string kYogaBase = sRev + "+x1e-depth2-ordered-mips+loopfmad1+wg32+w4b-wg256-rog1+pr204-sgm32-mtbl-math+pr184-shared-ro-isam";
        return kYogaBase.c_str();
    }
    static const std::string kYogaVariants[4] = {
        sRev + "+x1e-depth2-ordered-mips+loopfmad1+wg32+w4b-wg256-rog1+pr204-sgm32-mtbl-math+pr184-shared-ro-isam",
        sRev + "+x1e-depth2-ordered-mips+loopfmad1+wg32+w4b-wg256-rog1+pr204-sgm32-mtbl-math+pr184-shared-ro-isam-nof16div",
        sRev + "+x1e-depth2-ordered-mips+loopfmad1+wg32+w4b-wg256-rog1+pr204-sgm32-mtbl-math+pr184-shared-ro-isam-noshortloop",
        sRev + "+x1e-depth2-ordered-mips+loopfmad1+wg32+w4b-wg256-rog1+pr204-sgm32-mtbl-math+pr184-shared-ro-isam-nof16div-noshortloop",
    };
    const unsigned mask = (no_f16_div ? 1u : 0u) | (no_short_loop ? 2u : 0u);
    return kYogaVariants[mask].c_str();""")


def bitcode_reader_source(text):
    fn_anchor = "    bool parse_module_block(unsigned abbrev_w, size_t end_pos, std::string &err) {"
    sw_anchor = """                    case BLK_FUNCTION:
                        return parse_function_block(saw, sub_end, e);
                    default:
                        // PARAMATTR, PARAMATTR_GROUP, VALUE_SYMTAB, METADATA_ATTACHMENT, USELIST
                        return true;"""
    vst_helper = """    bool parse_value_symtab_block(unsigned abbrev_w, size_t end_pos, std::string &err) {
        return walk_block(
            BLK_VALUE_SYMTAB, abbrev_w, end_pos,
            [&](uint32_t, unsigned, size_t, std::string &) { return true; },
            [&](const Record &rec, std::string &) {
                // LLVM Bitcode v1 module VALUE_SYMTAB (LLVMBitCodes.h):
                //   VST_CODE_ENTRY   (1): [valueid, namechar x N] or blob
                //   VST_CODE_FNENTRY (3): [valueid, offset, namechar x N] or blob
                size_t name_start = 0;
                if (rec.code == 1) {
                    if (rec.vals.empty()) return true;
                    name_start = 1;
                } else if (rec.code == 3) {
                    if (rec.vals.size() < 2) return true;
                    name_start = 2;
                } else {
                    return true;
                }
                const uint64_t vid = rec.vals[0];
                if (vid >= mod_.values.size()) return true;
                std::string name;
                if (rec.blob_ptr && rec.blob_len > 0) {
                    name.assign(reinterpret_cast<const char *>(rec.blob_ptr), rec.blob_len);
                } else if (rec.vals.size() > name_start) {
                    name.reserve(rec.vals.size() - name_start);
                    for (size_t i = name_start; i < rec.vals.size(); ++i) {
                        name.push_back(static_cast<char>(rec.vals[i] & 0xFFu));
                    }
                }
                if (name.empty()) return true;
                const AirValueRef &ref = mod_.values[static_cast<size_t>(vid)];
                if (ref.kind == ValueKind::Function && ref.index < mod_.functions.size()) {
                    if (mod_.functions[ref.index].name.empty()) {
                        mod_.functions[ref.index].name = std::move(name);
                    }
                } else if (ref.kind == ValueKind::GlobalVar && ref.index < mod_.globals.size()) {
                    if (mod_.globals[ref.index].name.empty()) {
                        mod_.globals[ref.index].name = std::move(name);
                    }
                }
                return true;
            },
            err);
    }

"""
    # FUNC_CODE_DEBUG_LOC is 35. ANGLE's shaders come with debug locations.
    text = replace_once(text, "if (rec.code == 32 || rec.code == 33 ||", "if (rec.code == 32 || rec.code == 33 || rec.code == 35 ||")
    existing_hdr = "    bool parse_value_symtab_block(unsigned abbrev_w, size_t end_pos, std::string &err) {"
    if existing_hdr in text:
        # PR #106 源码树已含不带 Blob 支持的旧版 parse_value_symtab_block，升级为 PR #125 完整版
        start = text.index(existing_hdr)
        end = text.index(fn_anchor, start)
        return text[:start] + vst_helper + text[end:]
    sw_repl = """                    case BLK_FUNCTION:
                        return parse_function_block(saw, sub_end, e);
                    case BLK_VALUE_SYMTAB:
                        return parse_value_symtab_block(saw, sub_end, e);
                    default:
                        // PARAMATTR, PARAMATTR_GROUP, METADATA_ATTACHMENT, USELIST
                        return true;"""
    text = replace_once(text, fn_anchor, vst_helper + fn_anchor)
    text = replace_once(text, sw_anchor, sw_repl)
    return text


def ir3_pipeline_source(text):
    """Per-SSBO-binding read-only analysis for TPL1 isam.v caching in shared-memory shaders (#184).

    Previously promote_readonly_ssbo_can_reorder() throttled ALL 32-bit read-only SSBO loads to
    scalar (eff_max_comp=1) whenever nir->info.shared_size > 0 or shared memory intrinsics were
    present, stripping TPL1 isam.v L1 caching from strictly read-only `device const` inputs in
    Skia Graphite, WebGPU, and tiled SGEMM compute kernels.

    Replace that blanket throttle with per-binding static write/atomic/barrier safety:
    only keep the shared-memory throttle when X1E_DISABLE_SHARED_RO_ISAM=1 is set, when a
    device-scope SSBO/global barrier or global/unknown-slot write exists, or when the load's
    SSBO binding slot is non-constant or written/atomically-modified anywhere in the shader.
    """
    helper_anchor = "void promote_readonly_ssbo_can_reorder(nir_shader *nir, bool post_unroll = false) {"
    helper_code = """struct X1ERoSsboBindingAnalysis {
    uint64_t written_ssbo_slots = 0ULL;
    bool has_any_write = false;
    bool has_device_barrier = false;
    bool has_global_or_unknown_store = false;
    bool uses_shared_mem = false;
};

static inline bool x1e_disable_shared_ro_isam(const char *env) {
    return env && env[0] == '1' && env[1] == '\\0';
}

static inline bool x1e_shared_ro_ssbo_slot_safe(const X1ERoSsboBindingAnalysis &a,
                                                bool has_const_slot,
                                                uint32_t slot,
                                                bool disable_shared_ro_isam) {
    if (disable_shared_ro_isam) return false;
    if (a.has_device_barrier || a.has_global_or_unknown_store) return false;
    if (!has_const_slot || slot >= 64u) return false;
    return (a.written_ssbo_slots & (1ULL << slot)) == 0ULL;
}

"""
    text = replace_once(text, helper_anchor, helper_code + helper_anchor)

    old_promote_body = """    if (has_any_write &&
        (!allow_disjoint_ro_isam || has_device_barrier || has_global_or_unknown_store)) {
        return;
    }

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_ssbo) continue;
                const enum gl_access_qualifier acc = nir_intrinsic_access(intr);
                // Respect the compiler's explicit LSU route and volatile accesses.
                if (acc & (ACCESS_COHERENT | ACCESS_VOLATILE)) continue;
                if (!(acc & ACCESS_CAN_REORDER) && ((acc & ACCESS_NON_WRITEABLE) || allow_unwritten_ro_isam)) {
                    if (has_any_write || !(acc & ACCESS_NON_WRITEABLE)) {
                        uint32_t slot = 0u;
                        if (!extract_const_ssbo_slot(intr->src[0], slot) ||
                            (written_ssbo_slots & (1ULL << slot)) != 0ULL) {
                            continue;
                        }
                        uint32_t eff_max_comp = 1u;
                        if (has_env_maxc) {
                            eff_max_comp = max_isam_comp_env;
                        } else if (intr->def.bit_size <= 16u) {
                            eff_max_comp = (allow_fp16_outside_loop || block_is_inside_any_loop(block)) ? 4u : 1u;
                        } else if (intr->def.bit_size == 32u) {
                            if (allow_fp32_noshared && !uses_shared_mem &&
                                fp32_vec4_ro_loads <= fp32_vec4_max_loads) {
                                eff_max_comp = 4u;
                            } else if (post_unroll && allow_fp32_loop_noshared && !uses_shared_mem &&
                                       ((block_is_inside_any_loop(block) && fp32_vec4_ro_loads <= 8u) ||
                                        (allow_fp32_small_vec4 && fp32_vec4_ro_loads <= 2u))) {
                                eff_max_comp = 4u;
                            } else if (allow_wg_inv_isam &&
                                       nir->info.stage == MESA_SHADER_COMPUTE &&
                                       shader_uses_wg_xy &&
                                       !block_is_inside_any_loop(block)) {
                                std::unordered_set<uint64_t> wg_vis;
                                eff_max_comp = def_depends_on_workgroup_xy(intr->src[1].ssa, 1u, wg_vis, 0)
                                    ? (uses_shared_mem ? 1u : fp32_max_comp_env)
                                    : 4u;
                            } else {
                                eff_max_comp = uses_shared_mem ? 1u : fp32_max_comp_env;
                            }
                        } else {
                            eff_max_comp = fp32_max_comp_env;
                        }
                        if (intr->def.num_components > eff_max_comp) {
                            continue;
                        }
                    }
                    nir_intrinsic_set_access(intr, static_cast<enum gl_access_qualifier>(acc | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER));
                }
            }
        }
    }"""

    new_promote_body = """    if (has_any_write &&
        (!allow_disjoint_ro_isam || has_device_barrier || has_global_or_unknown_store)) {
        return;
    }

    const bool disable_shared_ro_isam =
        x1e_disable_shared_ro_isam(std::getenv("X1E_DISABLE_SHARED_RO_ISAM"));
    const X1ERoSsboBindingAnalysis ro_analysis{
        written_ssbo_slots,
        has_any_write,
        has_device_barrier,
        has_global_or_unknown_store,
        uses_shared_mem,
    };

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_ssbo) continue;
                const enum gl_access_qualifier acc = nir_intrinsic_access(intr);
                // Respect the compiler's explicit LSU route and volatile accesses.
                if (acc & (ACCESS_COHERENT | ACCESS_VOLATILE)) continue;
                if (!(acc & ACCESS_CAN_REORDER) && ((acc & ACCESS_NON_WRITEABLE) || allow_unwritten_ro_isam)) {
                    if (has_any_write || !(acc & ACCESS_NON_WRITEABLE)) {
                        uint32_t slot = 0u;
                        const bool has_const_slot = extract_const_ssbo_slot(intr->src[0], slot);
                        if (!has_const_slot ||
                            (written_ssbo_slots & (1ULL << slot)) != 0ULL) {
                            continue;
                        }
                        const bool shared_mem_blocks_isam =
                            uses_shared_mem &&
                            !x1e_shared_ro_ssbo_slot_safe(
                                ro_analysis, has_const_slot, slot, disable_shared_ro_isam);
                        uint32_t eff_max_comp = 1u;
                        if (has_env_maxc) {
                            eff_max_comp = max_isam_comp_env;
                        } else if (intr->def.bit_size <= 16u) {
                            eff_max_comp = (allow_fp16_outside_loop || block_is_inside_any_loop(block)) ? 4u : 1u;
                        } else if (intr->def.bit_size == 32u) {
                            if (allow_fp32_noshared && !shared_mem_blocks_isam &&
                                fp32_vec4_ro_loads <= fp32_vec4_max_loads) {
                                eff_max_comp = 4u;
                            } else if (post_unroll && allow_fp32_loop_noshared && !shared_mem_blocks_isam &&
                                       ((block_is_inside_any_loop(block) && fp32_vec4_ro_loads <= 8u) ||
                                        (allow_fp32_small_vec4 && fp32_vec4_ro_loads <= 2u))) {
                                eff_max_comp = 4u;
                            } else if (allow_wg_inv_isam &&
                                       nir->info.stage == MESA_SHADER_COMPUTE &&
                                       shader_uses_wg_xy &&
                                       !block_is_inside_any_loop(block)) {
                                std::unordered_set<uint64_t> wg_vis;
                                eff_max_comp = def_depends_on_workgroup_xy(intr->src[1].ssa, 1u, wg_vis, 0)
                                    ? (shared_mem_blocks_isam ? 1u : fp32_max_comp_env)
                                    : 4u;
                            } else {
                                eff_max_comp = shared_mem_blocks_isam ? 1u : fp32_max_comp_env;
                            }
                        } else {
                            eff_max_comp = fp32_max_comp_env;
                        }
                        if (intr->def.num_components > eff_max_comp) {
                            continue;
                        }
                    }
                    nir_intrinsic_set_access(intr, static_cast<enum gl_access_qualifier>(acc | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER));
                }
            }
        }
    }"""

    text = replace_once(text, old_promote_body, new_promote_body)
    # Both FTZ passes widen the runtime divisor. Preserve the local explicit opt-out.
    text = replace_once(text, "            promote_fp16_subnormal_chains(s);", '''
            // Both FTZ passes widen the runtime divisor. Preserve the local explicit opt-out.
            const char *opt_out = std::getenv("NM_AIR_NO_WIDEN_F16_DIV");
            if (!opt_out || !opt_out[0] || opt_out[0] == '0')
                promote_fp16_subnormal_chains(s);''')
    # PR #221 (5f16a4a): short-loop unroll 6 hardenings (escape hatch, null checks,
    # preheader block-type guard, 64-bit cost overflow, stack FoldsChecker, early break).
    text = replace_once(
        text,
        """// LLVM turns `for (i = 0; i < 2; i++)` into a loop driven by a boolean phi that is one constant on the first
// iteration and the other one afterwards. nir_loop_analyze only understands comparisons with a counter, so such a loop
// has no known trip count and is never unrolled. Give it a counter.
bool canonicalize_first_iteration_loops(nir_shader *nir) {
    bool progress = false;
    nir_foreach_function_impl(impl, nir) {
        bool impl_progress = false;
        nir_foreach_block(header, impl) {
            nir_cf_node *parent = header->cf_node.parent;
            if (parent->type != nir_cf_node_loop) continue;
            nir_loop *loop = nir_cf_node_as_loop(parent);
            if (nir_loop_first_block(loop) != header || nir_loop_has_continue_construct(loop)) continue;
            nir_block *preheader = nir_cf_node_as_block(nir_cf_node_prev(&loop->cf_node));""",
        """static inline bool x1e_short_loop_unroll_disabled_eval(const char *env) {
    return env && env[0] == '1' && env[1] == '\\0';
}

static inline bool x1e_short_loop_cost_within_budget(uint32_t instr_cost,
                                                     uint32_t max_trip_count,
                                                     uint32_t max_trips,
                                                     uint64_t max_cost) {
    if (max_trip_count > max_trips) return false;
    return static_cast<uint64_t>(instr_cost) * (static_cast<uint64_t>(max_trip_count) + 1ULL) <= max_cost;
}

// LLVM turns `for (i = 0; i < 2; i++)` into a loop driven by a boolean phi that is one constant on the first
// iteration and the other one afterwards. nir_loop_analyze only understands comparisons with a counter, so such a loop
// has no known trip count and is never unrolled. Give it a counter.
bool canonicalize_first_iteration_loops(nir_shader *nir) {
    if (!nir || x1e_short_loop_unroll_disabled_eval(std::getenv("NM_AIR_NO_UNROLL_SHORT_LOOPS"))) {
        return false;
    }
    bool progress = false;
    nir_foreach_function_impl(impl, nir) {
        bool impl_progress = false;
        nir_foreach_block(header, impl) {
            nir_cf_node *parent = header->cf_node.parent;
            if (!parent || parent->type != nir_cf_node_loop) continue;
            nir_loop *loop = nir_cf_node_as_loop(parent);
            if (nir_loop_first_block(loop) != header || nir_loop_has_continue_construct(loop)) continue;
            nir_cf_node *prev_node = nir_cf_node_prev(&loop->cf_node);
            if (!prev_node || prev_node->type != nir_cf_node_block) continue;
            nir_block *preheader = nir_cf_node_as_block(prev_node);""",
    )
    text = replace_once(
        text,
        """void unroll_short_loops_over_local_arrays(nir_shader *nir) {
    constexpr unsigned kMaxTrips = 4u;
    constexpr unsigned kMaxCost = 8192u;
    nir_foreach_function_impl(impl, nir) {
        nir_metadata_require(impl, nir_metadata_loop_analysis, nir->options->force_indirect_unrolling,
                             nir->options->force_indirect_unrolling_sampler);
        nir_foreach_block(header, impl) {
            nir_cf_node *parent = header->cf_node.parent;
            if (parent->type != nir_cf_node_loop) continue;
            nir_loop *loop = nir_cf_node_as_loop(parent);
            const nir_loop_info *info = loop->info;
            if (nir_loop_first_block(loop) != header || loop->control != nir_loop_control_none || !info ||
                !info->exact_trip_count_known || info->max_trip_count > kMaxTrips ||
                info->instr_cost * (info->max_trip_count + 1u) > kMaxCost)
                continue;

            // Made of constants and of header phis that start at a constant and are updated with constants.
            std::function<bool(nir_def *, unsigned)> folds = [&](nir_def *def, unsigned depth) -> bool {
                if (nir_def_is_const(def)) return true;
                if (depth == 0u) return false;
                nir_instr *instr = nir_def_instr(def);
                if (instr->type == nir_instr_type_phi) {
                    if (instr->block != header) return false;
                    nir_foreach_phi_src(src, nir_instr_as_phi(instr)) {
                        if (nir_src_is_const(src->src)) continue;
                        nir_instr *update = nir_def_instr(src->src.ssa);
                        if (update->type != nir_instr_type_alu) return false;
                        nir_alu_instr *alu = nir_instr_as_alu(update);
                        for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; ++i)
                            if (alu->src[i].src.ssa != def && !nir_src_is_const(alu->src[i].src)) return false;
                    }
                    return true;
                }
                if (instr->type != nir_instr_type_alu) return false;
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; ++i)
                    if (!folds(alu->src[i].src.ssa, depth - 1u)) return false;
                return true;
            };
            bool helps = false;
            nir_foreach_block_in_cf_node(block, &loop->cf_node) {
                nir_foreach_instr(instr, block) {
                    if (instr->type != nir_instr_type_deref) continue;
                    nir_deref_instr *deref = nir_instr_as_deref(instr);
                    helps |= deref->deref_type == nir_deref_type_array &&
                             nir_deref_mode_is(deref, nir_var_function_temp) &&
                             !nir_src_is_const(deref->arr.index) && folds(deref->arr.index.ssa, 8u);
                }
            }
            if (helps) loop->control = nir_loop_control_unroll;""",
        """void unroll_short_loops_over_local_arrays(nir_shader *nir) {
    if (!nir || !nir->options ||
        x1e_short_loop_unroll_disabled_eval(std::getenv("NM_AIR_NO_UNROLL_SHORT_LOOPS"))) {
        return;
    }
    constexpr uint32_t kMaxTrips = 4u;
    constexpr uint64_t kMaxCost = 8192ULL;
    nir_foreach_function_impl(impl, nir) {
        nir_metadata_require(impl, nir_metadata_loop_analysis, nir->options->force_indirect_unrolling,
                             nir->options->force_indirect_unrolling_sampler);
        nir_foreach_block(header, impl) {
            nir_cf_node *parent = header->cf_node.parent;
            if (!parent || parent->type != nir_cf_node_loop) continue;
            nir_loop *loop = nir_cf_node_as_loop(parent);
            const nir_loop_info *info = loop->info;
            if (nir_loop_first_block(loop) != header || loop->control != nir_loop_control_none || !info ||
                !info->exact_trip_count_known ||
                !x1e_short_loop_cost_within_budget(info->instr_cost, info->max_trip_count, kMaxTrips, kMaxCost))
                continue;

            // Made of constants and of header phis that start at a constant and are updated with constants.
            struct FoldsChecker {
                nir_block *header;
                bool check(nir_def *def, unsigned depth) const {
                    if (!def) return false;
                    if (nir_def_is_const(def)) return true;
                    if (depth == 0u) return false;
                    nir_instr *instr = nir_def_instr(def);
                    if (instr->type == nir_instr_type_phi) {
                        if (instr->block != header) return false;
                        nir_foreach_phi_src(src, nir_instr_as_phi(instr)) {
                            if (nir_src_is_const(src->src)) continue;
                            if (!src->src.ssa) return false;
                            nir_instr *update = nir_def_instr(src->src.ssa);
                            if (update->type != nir_instr_type_alu) return false;
                            nir_alu_instr *alu = nir_instr_as_alu(update);
                            for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; ++i)
                                if (alu->src[i].src.ssa != def && !nir_src_is_const(alu->src[i].src)) return false;
                        }
                        return true;
                    }
                    if (instr->type != nir_instr_type_alu) return false;
                    nir_alu_instr *alu = nir_instr_as_alu(instr);
                    for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; ++i)
                        if (!check(alu->src[i].src.ssa, depth - 1u)) return false;
                    return true;
                }
            } folds{header};
            bool helps = false;
            nir_foreach_block_in_cf_node(block, &loop->cf_node) {
                if (helps) break;
                nir_foreach_instr(instr, block) {
                    if (instr->type != nir_instr_type_deref) continue;
                    nir_deref_instr *deref = nir_instr_as_deref(instr);
                    if (deref->deref_type == nir_deref_type_array &&
                        nir_deref_mode_is(deref, nir_var_function_temp) &&
                        !nir_src_is_const(deref->arr.index) &&
                        folds.check(deref->arr.index.ssa, 8u)) {
                        helps = true;
                        break;
                    }
                }
            }
            if (helps) loop->control = nir_loop_control_unroll;""",
    )
    return text


def prepare(source, output):
    if source.resolve() == output.resolve():
        raise ValueError("请使用独立输出目录")
    output.mkdir(parents=True, exist_ok=True)
    for name, transform in (("air_to_nir.cpp", lowering_source),
                            ("air_to_nir_cabi.cpp", cabi_source),
                            ("air_cache.cpp", cache_source),
                            ("mtlb_parser.cpp", parser_source),
                            ("bitcode_reader.cpp", bitcode_reader_source)):
        text = transform((source / name).read_text())
        if name not in ("air_to_nir.cpp", "bitcode_reader.cpp"):
            text = replace_once(text, '#include "air_to_nir/mtlb_parser.hpp"',
                                '#include "air_to_nir/mtlb_parser.hpp"\n#include "X1EAirDigest.hpp"')
        (output / name).write_text(text)
    pipeline = ir3_pipeline_source((source / "ir3_pipeline.cpp").read_text())
    (output / "ir3_pipeline.cpp").write_text(pipeline)
    header_in = source.parent / "include" / "air_to_nir" / "air_cache_cabi.h"
    if header_in.is_file():
        header_out = output / "air_to_nir" / "air_cache_cabi.h"
        header_out.parent.mkdir(parents=True, exist_ok=True)
        header_out.write_text(cache_header_source(header_in.read_text()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)
