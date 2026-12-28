/**
 * @file p3_helpers.hpp
 * @brief Shared Pillar 3 (0x30..0x3B) zero-malloc helpers and lexical morsel engine.
 *
 * All temporary buffers are carved from ws.arena (zero heap allocation).
 * Coarse kernels are marked IMPULSE_VM_NOINLINE to keep the main dispatch loop L1i-resident.
 */
#pragma once
#include "vm_simd_kernels.hpp"
#include "vm_decimal64.hpp"
#include "p2_helpers.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace impulse::vm {

inline const VmRelView* p3_get_rel(const VmSnapshotView* snap,
                                    impulse_vm_workspace_t& ws,
                                    uint16_t rid) noexcept {
    if (!snap) { ws.status = IMPULSE_VM_ERR_NULL_SNAPSHOT; return nullptr; }
    if (rid >= snap->relation_count) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; return nullptr; }
    return &snap->relations[rid];
}

inline const VmFrontier* p3_get_f1bit(impulse_vm_workspace_t& ws, uint8_t reg) noexcept {
    if (!ws.is_f_init(reg) || ws.f_regs[reg].multi_lane) {
        ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH;
        return nullptr;
    }
    return &ws.f_regs[reg];
}

inline const VmVector* p3_find_node_attr(const VmSnapshotView* snap, uint16_t dom, uint16_t attr) noexcept {
    if (!snap) return nullptr;
    for (uint32_t i = 0; i < snap->node_attr_count; ++i) {
        if (snap->node_attrs[i].dom_id == dom && snap->node_attrs[i].attr_id == attr) {
            return snap->node_attrs[i].vec;
        }
    }
    return nullptr;
}

inline const VmVector* p3_find_edge_attr(const VmRelView& rel, uint32_t attr_id) noexcept {
    for (uint32_t i = 0; i < rel.edge_attr_count; ++i) {
        if (rel.edge_attr_ids[i] == attr_id) return rel.edge_attrs[i];
    }
    return nullptr;
}

inline bool p3_has_key_catalog(const VmSnapshotView* snap, uint16_t dom) noexcept {
    if (!snap) return false;
    for (uint32_t i = 0; i < snap->key_catalog_count; ++i) {
        if (snap->key_catalogs[i].dom_id == dom) return true;
    }
    return false;
}

inline bool p3_has_index(const VmSnapshotView* snap, uint16_t dom, uint16_t attr) noexcept {
    if (!snap) return false;
    for (uint32_t i = 0; i < snap->index_count; ++i) {
        if (snap->indexes[i].dom_id == dom && snap->indexes[i].attr_id == attr) return true;
    }
    return false;
}

inline const VmIndexEntry* p3_find_index(const VmSnapshotView* snap,
                                         uint16_t dom,
                                         uint16_t attr,
                                         uint8_t index_type) noexcept {
    if (!snap) return nullptr;
    for (uint32_t i = 0; i < snap->index_count; ++i) {
        const auto& ie = snap->indexes[i];
        if (ie.dom_id == dom && ie.attr_id == attr && ie.index_type == index_type &&
            ie.data_ptr != nullptr && ie.data_bytes > 0u) {
            return &ie;
        }
    }
    return nullptr;
}

inline bool p3_sorted_contains(const uint32_t* arr, uint32_t len, uint32_t x) noexcept {
    return len > 0u && arr != nullptr && std::binary_search(arr, arr + len, x);
}

inline bool p3_fwd_step(VmArena& arena,
                        const VmRelView& rel,
                        const uint32_t* src, uint32_t src_len,
                        const uint32_t* excl1, uint32_t excl1_len,
                        const uint32_t* excl2, uint32_t excl2_len,
                        uint32_t** out_ptr, uint32_t* out_len,
                        impulse_vm_status_t* err_out = nullptr) noexcept {
    size_t cap = 0u;
    for (uint32_t i = 0; i < src_len; ++i) {
        auto er = rel.csr_range(src[i]);
        if (!er.valid) {
            if (err_out) *err_out = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            return false;
        }
        cap += static_cast<size_t>(er.count());
    }
    if (cap == 0u) { *out_ptr = nullptr; *out_len = 0u; return true; }
    uint32_t* buf = arena.alloc_array<uint32_t>(cap, 8);
    if (!buf) {
        if (err_out) *err_out = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        return false;
    }
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < src_len; ++i) {
        auto er = rel.csr_range(src[i]);
        for (uint64_t e = er.begin; e < er.end; ++e) {
            uint32_t v = static_cast<uint32_t>(rel.csr_col_tgt(e));
            if (!p3_sorted_contains(excl1, excl1_len, v) && !p3_sorted_contains(excl2, excl2_len, v)) {
                buf[cnt++] = v;
            }
        }
    }
    *out_len = p2_dedupe_sorted_inplace(buf, cnt);
    *out_ptr = buf;
    return true;
}

inline bool p3_rev_step(VmArena& arena,
                        const VmRelView& rel,
                        const uint32_t* tgt, uint32_t tgt_len,
                        const uint32_t* excl1, uint32_t excl1_len,
                        const uint32_t* excl2, uint32_t excl2_len,
                        uint32_t** out_ptr, uint32_t* out_len,
                        impulse_vm_status_t* err_out = nullptr) noexcept {
    size_t cap = 0u;
    for (uint32_t i = 0; i < tgt_len; ++i) {
        auto er = rel.csc_range(tgt[i]);
        if (!er.valid) {
            if (err_out) *err_out = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            return false;
        }
        cap += static_cast<size_t>(er.count());
    }
    if (cap == 0u) { *out_ptr = nullptr; *out_len = 0u; return true; }
    uint32_t* buf = arena.alloc_array<uint32_t>(cap, 8);
    if (!buf) {
        if (err_out) *err_out = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        return false;
    }
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < tgt_len; ++i) {
        auto er = rel.csc_range(tgt[i]);
        for (uint64_t p = er.begin; p < er.end; ++p) {
            uint32_t u = static_cast<uint32_t>(rel.csc_col_src(p));
            if (!p3_sorted_contains(excl1, excl1_len, u) && !p3_sorted_contains(excl2, excl2_len, u)) {
                buf[cnt++] = u;
            }
        }
    }
    *out_len = p2_dedupe_sorted_inplace(buf, cnt);
    *out_ptr = buf;
    return true;
}

inline bool p3_union_sorted(VmArena& arena,
                            const uint32_t* a, uint32_t na,
                            const uint32_t* b, uint32_t nb,
                            uint32_t** out_ptr, uint32_t* out_len) noexcept {
    size_t cap = static_cast<size_t>(na) + static_cast<size_t>(nb);
    if (cap == 0u) { *out_ptr = nullptr; *out_len = 0u; return true; }
    uint32_t* out = arena.alloc_array<uint32_t>(cap, 8);
    if (!out) return false;
    uint32_t i = 0u, j = 0u, k = 0u;
    while (i < na && j < nb) {
        if (a[i] < b[j]) out[k++] = a[i++];
        else if (b[j] < a[i]) out[k++] = b[j++];
        else { out[k++] = a[i++]; ++j; }
    }
    while (i < na) out[k++] = a[i++];
    while (j < nb) out[k++] = b[j++];
    *out_ptr = out;
    *out_len = k;
    return true;
}

inline bool p3_eval_edge_pred(const VmVector& col, uint32_t e, uint8_t cmp_op,
                              bool rhs_valid, uint64_t rhs_bits, uint8_t rhs_ty) noexcept {
    if (e >= col.length) return (cmp_op == 7u);
    if (col.elem_tag == kVecTagLaneState) {
        if (cmp_op == 6u) return false;
        if (cmp_op == 7u) return true;
        return false;
    }
    if (cmp_op == 6u) return col.is_valid_at(e);
    if (cmp_op == 7u) return !col.is_valid_at(e);
    if (!rhs_valid || !col.is_valid_at(e)) return false;
    if (col.elem_tag == kVecTagF64) {
        double lv = col.read_f64_at(e);
        double rv = (rhs_ty == static_cast<uint8_t>(ScalarType::SCALAR_I64))
            ? static_cast<double>(static_cast<int64_t>(rhs_bits))
            : (rhs_ty == static_cast<uint8_t>(ScalarType::SCALAR_U64))
            ? static_cast<double>(rhs_bits)
            : p1_bits_to_f64(rhs_bits);
        if (std::isnan(lv) || std::isnan(rv)) return false;
        switch (cmp_op) {
            case 0: return lv == rv;
            case 1: return lv != rv;
            case 2: return lv <  rv;
            case 3: return lv <= rv;
            case 4: return lv >  rv;
            case 5: return lv >= rv;
            default: return false;
        }
    } else if (col.elem_tag == kVecTagI64) {
        int64_t lv = col.read_i64_at(e);
        int64_t rv = static_cast<int64_t>(rhs_bits);
        switch (cmp_op) {
            case 0: return lv == rv;
            case 1: return lv != rv;
            case 2: return lv <  rv;
            case 3: return lv <= rv;
            case 4: return lv >  rv;
            case 5: return lv >= rv;
            default: return false;
        }
    } else if (col.elem_tag == kVecTagU64) {
        uint64_t lv = static_cast<uint64_t>(col.read_i64_at(e));
        uint64_t rv = rhs_bits;
        switch (cmp_op) {
            case 0: return lv == rv;
            case 1: return lv != rv;
            case 2: return lv <  rv;
            case 3: return lv <= rv;
            case 4: return lv >  rv;
            case 5: return lv >= rv;
            default: return false;
        }
    }
    return false;
}

inline uint64_t p3_splitmix_sample(uint64_t seed, uint64_t u, uint64_t j) noexcept {
    uint64_t z = seed ^ (u * 0x9E3779B97F4A7C15ULL) ^ (j * 0xBF58476D1CE4E5B9ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

struct VmMorselItem {
    uint64_t m0;
    uint64_t m1;
    uint64_t m2;
    uint64_t m3;
};

struct VmMorselAccF {
    uint32_t* data = nullptr;
    uint32_t  len  = 0;
    uint32_t  cap  = 0;

    bool push(VmArena& arena, uint32_t v) noexcept {
        if (len == cap) {
            uint32_t next_cap = (cap == 0u) ? 32u : (cap * 2u);
            uint32_t* nd = arena.alloc_array<uint32_t>(next_cap, 8);
            if (!nd) return false;
            if (len > 0u) std::memcpy(nd, data, static_cast<size_t>(len) * sizeof(uint32_t));
            data = nd;
            cap = next_cap;
        }
        data[len++] = v;
        return true;
    }
};

struct VmMorselAccMl {
    uint64_t* nodes = nullptr;
    uint64_t* masks = nullptr;
    uint32_t  len   = 0;
    uint32_t  cap   = 0;

    bool or_entry(VmArena& arena, uint64_t u, uint64_t m) noexcept {
        for (uint32_t i = 0; i < len; ++i) {
            if (nodes[i] == u) { masks[i] |= m; return true; }
        }
        if (len == cap) {
            uint32_t next_cap = (cap == 0u) ? 32u : (cap * 2u);
            uint64_t* nn = arena.alloc_array<uint64_t>(next_cap, 8);
            uint64_t* nm = arena.alloc_array<uint64_t>(next_cap, 8);
            if (!nn || !nm) return false;
            if (len > 0u) {
                std::memcpy(nn, nodes, static_cast<size_t>(len) * sizeof(uint64_t));
                std::memcpy(nm, masks, static_cast<size_t>(len) * sizeof(uint64_t));
            }
            nodes = nn;
            masks = nm;
            cap = next_cap;
        }
        nodes[len] = u;
        masks[len] = m;
        ++len;
        return true;
    }
};

enum class VmMorselWalkMode : uint8_t {
    kFwdCsr = 0u,
    kRevCsc = 1u,
    kCooFwd = 2u,
    kCooRev = 3u,
};

struct VmMorselWalkStream {
    VmMorselWalkMode  mode = VmMorselWalkMode::kFwdCsr;
    const VmRelView*  rel = nullptr;
    bool              multi_lane = false;
    // 1-bit source IDs (when !multi_lane && mode != kCoo*)
    const uint32_t*   src_ids = nullptr;
    uint32_t          src_len = 0u;
    // Multi-lane source nodes + masks (when multi_lane && mode != kCoo*)
    const uint64_t*   ml_nodes = nullptr;
    const uint64_t*   ml_masks = nullptr;
    uint32_t          ml_count = 0u;
    // COO dense lane lookup table (when mode == kCooFwd || kCooRev)
    const uint64_t*   coo_src_lanes = nullptr;
    uint32_t          coo_n_in = 0u;
    // Optional sorted exclusion frontier
    const uint32_t*   s_excl = nullptr;
    uint32_t          s_excl_len = 0u;
};

IMPULSE_VM_NOINLINE inline void p3_run_morsel_block(
    impulse_vm_workspace_t& ws,
    const VmSnapshotView& view,
    const uint64_t* program,
    size_t word_count,
    uint32_t hdr_pc,
    uint32_t end_pc,
    uint16_t default_dom,
    bool is_filter,
    const VmMorselItem* items,
    uint32_t total,
    uint64_t& steps,
    uint64_t max_steps,
    const VmMorselWalkStream* walk_stream = nullptr
) noexcept {
    if (end_pc <= hdr_pc || static_cast<size_t>(end_pc) >= word_count) {
        ws.status = IMPULSE_VM_ERR_VALIDATION_FAILED;
        return;
    }
    VmMorselAccF  acc_f[8]{};
    uint64_t*      acc_f_bits[8]{};
    uint32_t       acc_f_bit_cap[8]{};
    VmMorselAccMl acc_ml[8]{};
    uint64_t*      acc_ml_dense[8]{};
    uint32_t       acc_ml_dense_cap[8]{};
    double*   acc_vf64[8]{};
    uint8_t*  acc_vf64_valid[8]{};
    uint32_t  acc_vf64_len[8]{};
    bool      has_vf64[8]{};
    int64_t*  acc_vu64[8]{};
    uint8_t*  acc_vu64_valid[8]{};
    uint32_t  acc_vu64_len[8]{};
    bool      has_vu64[8]{};
    int64_t*  acc_vi64[8]{};
    uint8_t*  acc_vi64_valid[8]{};
    uint32_t  acc_vi64_len[8]{};
    bool      has_vi64[8]{};
    uint64_t  acc_rcnt[8]{};

    int32_t committed_f_dom[8];
    int32_t committed_ml_dom[8];
    bool    committed_vf64[8]{};
    bool    committed_vu64[8]{};
    bool    committed_vi64[8]{};
    bool    committed_rcnt[8]{};
    bool    need_f_accum[8]{};
    bool    need_ml_accum[8]{};
    bool    need_vf64_accum[8]{};
    bool    need_vf64_zero[8]{};
    bool    need_vu64_accum[8]{};
    bool    need_vi64_accum[8]{};
    bool    need_rcnt_accum[8]{};
    bool    has_vf64_minmax[8]{};
    for (int d = 0; d < 8; ++d) {
        committed_f_dom[d]  = -1;
        committed_ml_dom[d] = -1;
        need_f_accum[d]     = true;
        need_ml_accum[d]    = true;
        need_vf64_accum[d]  = true;
        need_vu64_accum[d]  = true;
        need_vi64_accum[d]  = true;
        need_rcnt_accum[d]  = true;
    }

    // Pre-scan OP_MORSEL_COMMIT instructions first (validates c_dst < 8 and determines which sinks need snapshotting)
    for (uint32_t p = hdr_pc + 1u; p < end_pc; ++p) {
        uint64_t cw = program[p];
        if (IMP_OPCODE(cw) == static_cast<uint8_t>(Opcode::OP_MORSEL_COMMIT)) {
            uint8_t c_sub   = IMP_SUBOP(cw);
            uint8_t c_flags = IMP_FLAGS(cw);
            uint8_t c_dst   = IMP_DST(cw);
            if (c_dst >= 8u) {
                ws.status = IMPULSE_VM_ERR_VALIDATION_FAILED;
                return;
            }
            uint16_t c_lo   = IMP_IMM16_LO(cw);
            bool c_accum    = (c_flags & FLAG_ACCUM) != 0u;
            uint16_t dom    = (c_lo == 0xFFFFu) ? default_dom : c_lo;
            switch (c_sub) {
                case 0:
                    committed_f_dom[c_dst] = static_cast<int32_t>(dom);
                    if (!c_accum) need_f_accum[c_dst] = false;
                    break;
                case 1:
                    committed_ml_dom[c_dst] = static_cast<int32_t>(dom);
                    if (!c_accum) need_ml_accum[c_dst] = false;
                    break;
                case 2:
                    committed_vf64[c_dst] = true;
                    if (!c_accum) { need_vf64_accum[c_dst] = false; need_vf64_zero[c_dst] = true; }
                    break;
                case 3:
                case 4:
                    committed_vf64[c_dst] = true;
                    has_vf64_minmax[c_dst] = true;
                    if (!c_accum) { need_vf64_accum[c_dst] = false; need_vf64_zero[c_dst] = false; }
                    break;
                case 5:
                case 6:
                case 7:
                    committed_vu64[c_dst] = true;
                    if (!c_accum) need_vu64_accum[c_dst] = false;
                    break;
                case 8:
                    committed_rcnt[c_dst] = true;
                    if (!c_accum) need_rcnt_accum[c_dst] = false;
                    break;
                case 9:
                    committed_vi64[c_dst] = true;
                    if (!c_accum) need_vi64_accum[c_dst] = false;
                    break;
                default: break;
            }
        }
    }

    // Snapshot only the pre-existing outer registers 0..7 that are targeted by commit sinks
    bool can_rewind_chunks = true;
    for (uint8_t d = 0; d < 8; ++d) {
        if (committed_f_dom[d] >= 0) {
            uint16_t dom = static_cast<uint16_t>(committed_f_dom[d]);
            uint64_t dcard = (dom < view.domain_count) ? view.domain_cards[dom] : 0ULL;
            if (dcard > 0ULL && dcard <= (1ULL << 30)) {
                size_t bw = (static_cast<size_t>(dcard) + 63u) >> 6;
                uint64_t* bits = ws.arena.alloc_array<uint64_t>(bw, 64);
                if (bits) {
                    std::memset(bits, 0, bw * sizeof(uint64_t));
                    acc_f_bits[d] = bits;
                    acc_f_bit_cap[d] = static_cast<uint32_t>(dcard);
                } else {
                    can_rewind_chunks = false;
                }
            } else {
                can_rewind_chunks = false;
            }
            if (need_f_accum[d] && ws.is_f_init(d) && !ws.f_regs[d].multi_lane) {
                const uint32_t* ids = nullptr;
                uint32_t n = 0u;
                if (!ws.f_regs[d].materialize_1bit(ws.arena, &ids, &n)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                for (uint32_t i = 0; i < n; ++i) {
                    uint32_t id = ids[i];
                    if (acc_f_bits[d] && id < acc_f_bit_cap[d]) {
                        acc_f_bits[d][id >> 6] |= (1ULL << (id & 63u));
                    } else {
                        can_rewind_chunks = false;
                        if (!acc_f[d].push(ws.arena, id)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                    }
                }
            }
        }
        if (committed_ml_dom[d] >= 0) {
            uint16_t dom = static_cast<uint16_t>(committed_ml_dom[d]);
            uint64_t dcard = (dom < view.domain_count) ? view.domain_cards[dom] : 0ULL;
            if (dcard > 0ULL && dcard <= (1ULL << 30)) {
                uint64_t* dense = ws.arena.alloc_array<uint64_t>(static_cast<size_t>(dcard), 64);
                if (dense) {
                    std::memset(dense, 0, static_cast<size_t>(dcard) * sizeof(uint64_t));
                    acc_ml_dense[d] = dense;
                    acc_ml_dense_cap[d] = static_cast<uint32_t>(dcard);
                } else {
                    can_rewind_chunks = false;
                }
            } else {
                can_rewind_chunks = false;
            }
            if (need_ml_accum[d] && ws.is_f_init(d) && ws.f_regs[d].multi_lane) {
                for (uint32_t k = 0; k < ws.f_regs[d].ml_count; ++k) {
                    uint64_t node = ws.f_regs[d].ml_nodes[k];
                    uint64_t mask = ws.f_regs[d].ml_masks[k];
                    if (acc_ml_dense[d] && node < acc_ml_dense_cap[d]) {
                        acc_ml_dense[d][node] |= mask;
                    } else {
                        can_rewind_chunks = false;
                        if (!acc_ml[d].or_entry(ws.arena, node, mask)) {
                            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return;
                        }
                    }
                }
            }
        }
        const VmVector* vd = ws.v_regs[d];
        if (committed_vf64[d] && vd && vd->elem_tag == kVecTagF64) {
            has_vf64[d] = true;
            acc_vf64_len[d] = vd->length;
            if (vd->length > 0u) {
                acc_vf64[d] = ws.arena.alloc_array<double>(vd->length, 8);
                if (!acc_vf64[d]) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                if (need_vf64_accum[d]) {
                    acc_vf64_valid[d] = ws.arena.alloc_array<uint8_t>(vd->length, 8);
                    if (!acc_vf64_valid[d]) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                    if (vd->f64_data != nullptr && !vd->f64_nan_as_null) {
                        std::memcpy(acc_vf64[d], vd->f64_data, static_cast<size_t>(vd->length) * sizeof(double));
                    } else {
                        for (uint32_t i = 0; i < vd->length; ++i) acc_vf64[d][i] = vd->read_f64_at(i);
                    }
                    for (uint32_t i = 0; i < vd->length; ++i) acc_vf64_valid[d][i] = vd->is_valid_at(i) ? 1u : 0u;
                } else if (need_vf64_zero[d] && !has_vf64_minmax[d]) {
                    std::memset(acc_vf64[d], 0, static_cast<size_t>(vd->length) * sizeof(double));
                    acc_vf64_valid[d] = nullptr; // All valid; IEEE NaN sticky and canonicalized at commit
                } else {
                    acc_vf64_valid[d] = ws.arena.alloc_array<uint8_t>(vd->length, 8);
                    if (!acc_vf64_valid[d]) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                    std::memset(acc_vf64[d], 0, static_cast<size_t>(vd->length) * sizeof(double));
                    std::memset(acc_vf64_valid[d], need_vf64_zero[d] ? 1 : 0, vd->length);
                }
            }
        }
        if (committed_vu64[d] && vd && (vd->elem_tag == kVecTagU64 || vd->elem_tag == kVecTagI64)) {
            has_vu64[d] = true;
            acc_vu64_len[d] = vd->length;
            if (vd->length > 0u) {
                acc_vu64[d] = ws.arena.alloc_array<int64_t>(vd->length, 8);
                acc_vu64_valid[d] = ws.arena.alloc_array<uint8_t>(vd->length, 8);
                if (!acc_vu64[d] || !acc_vu64_valid[d]) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                if (need_vu64_accum[d]) {
                    if (vd->i64_data != nullptr) {
                        std::memcpy(acc_vu64[d], vd->i64_data, static_cast<size_t>(vd->length) * sizeof(int64_t));
                    } else {
                        for (uint32_t i = 0; i < vd->length; ++i) acc_vu64[d][i] = vd->read_i64_at(i);
                    }
                    for (uint32_t i = 0; i < vd->length; ++i) acc_vu64_valid[d][i] = vd->is_valid_at(i) ? 1u : 0u;
                } else {
                    std::memset(acc_vu64[d], 0, static_cast<size_t>(vd->length) * sizeof(int64_t));
                    std::memset(acc_vu64_valid[d], 0, vd->length);
                }
            }
        }
        if (committed_vi64[d] && vd && vd->elem_tag == kVecTagI64) {
            has_vi64[d] = true;
            acc_vi64_len[d] = vd->length;
            if (vd->length > 0u) {
                acc_vi64[d] = ws.arena.alloc_array<int64_t>(vd->length, 8);
                acc_vi64_valid[d] = ws.arena.alloc_array<uint8_t>(vd->length, 8);
                if (!acc_vi64[d] || !acc_vi64_valid[d]) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                if (need_vi64_accum[d]) {
                    if (vd->i64_data != nullptr) {
                        std::memcpy(acc_vi64[d], vd->i64_data, static_cast<size_t>(vd->length) * sizeof(int64_t));
                    } else {
                        for (uint32_t i = 0; i < vd->length; ++i) acc_vi64[d][i] = vd->read_i64_at(i);
                    }
                    for (uint32_t i = 0; i < vd->length; ++i) acc_vi64_valid[d][i] = vd->is_valid_at(i) ? 1u : 0u;
                } else {
                    std::memset(acc_vi64[d], 0, static_cast<size_t>(vd->length) * sizeof(int64_t));
                    std::memset(acc_vi64_valid[d], 1, vd->length);
                }
            }
        }
        acc_rcnt[d] = (committed_rcnt[d] && need_rcnt_accum[d] && ws.is_r_valid(d)) ? ws.read_r_raw(d) : 0ULL;
    }

    uint32_t m_max = (ws.geometry.morsel_max > 0u) ? ws.geometry.morsel_max : 1u;
    uint32_t* mf0_ids = nullptr;
    int64_t* m0 = nullptr;
    int64_t* m1 = nullptr;
    int64_t* m2 = nullptr;
    int64_t* m3 = nullptr;
    VmVector* v8 = nullptr;
    VmVector* v9 = nullptr;
    VmVector* v10 = nullptr;
    VmVector* v11 = nullptr;
    bool hoisted_bufs = false;

    auto ensure_morsel_bufs = [&](uint32_t cap) noexcept -> bool {
        if (hoisted_bufs) return true;
        mf0_ids = ws.arena.alloc_array<uint32_t>(cap, 64);
        m0 = ws.arena.alloc_array<int64_t>(cap, 64);
        m1 = is_filter ? nullptr : ws.arena.alloc_array<int64_t>(cap, 64);
        m2 = is_filter ? nullptr : ws.arena.alloc_array<int64_t>(cap, 64);
        m3 = ws.arena.alloc_array<int64_t>(cap, 64);
        v8  = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        v9  = is_filter ? nullptr : static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        v10 = is_filter ? nullptr : static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        v11 = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if (!mf0_ids || !m0 || !m3 || !v8 || !v11 || (!is_filter && (!m1 || !m2 || !v9 || !v10))) {
            return false;
        }
        for (uint32_t i = 0; i < cap; ++i) mf0_ids[i] = i;
        hoisted_bufs = true;
        return true;
    };

    uint32_t cursor = 0u;
    uint32_t csr_src_idx = 0u;
    uint64_t csr_edge_idx = 0ULL;
    uint64_t csr_edge_end = 0ULL;
    uint32_t csr_cur_u = 0u;
    uint64_t csr_cur_lm = 1ULL;
    uint64_t coo_idx = 0ULL;

    while (ws.status == IMPULSE_VM_OK) {
        uint32_t len = 0u;
        if (walk_stream != nullptr) {
            const VmRelView& rel = *walk_stream->rel;
            const uint32_t* s_excl = walk_stream->s_excl;
            const uint32_t s_excl_len = walk_stream->s_excl_len;
            if (walk_stream->mode == VmMorselWalkMode::kFwdCsr) {
                const uint32_t s_len = walk_stream->multi_lane ? walk_stream->ml_count : walk_stream->src_len;
                while (len < m_max) {
                    while (csr_edge_idx >= csr_edge_end) {
                        if (csr_src_idx >= s_len) goto stream_chunk_ready;
                        if (walk_stream->multi_lane) {
                            csr_cur_lm = walk_stream->ml_masks[csr_src_idx];
                            uint64_t u64 = walk_stream->ml_nodes[csr_src_idx];
                            ++csr_src_idx;
                            if (csr_cur_lm == 0ULL) {
                                csr_edge_idx = 0u;
                                csr_edge_end = 0u;
                                continue;
                            }
                            auto er = rel.csr_range(u64);
                            if (!er.valid) {
                                ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                                goto stream_chunk_ready;
                            }
                            if (er.empty()) {
                                csr_edge_idx = 0ULL;
                                csr_edge_end = 0ULL;
                                continue;
                            }
                            csr_cur_u = static_cast<uint32_t>(u64);
                            csr_edge_idx = er.begin;
                            csr_edge_end = er.end;
                        } else {
                            csr_cur_u = walk_stream->src_ids[csr_src_idx++];
                            csr_cur_lm = 1ULL;
                            auto er = rel.csr_range(csr_cur_u);
                            if (!er.valid) {
                                ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                                goto stream_chunk_ready;
                            }
                            csr_edge_idx = er.begin;
                            csr_edge_end = er.end;
                        }
                    }
                    if (!hoisted_bufs) {
                        if (!ensure_morsel_bufs(m_max)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    }
                    while (csr_edge_idx < csr_edge_end && len < m_max) {
                        uint64_t e = csr_edge_idx++;
                        uint32_t v = static_cast<uint32_t>(rel.csr_col_tgt(e));
                        if (s_excl_len == 0u || !p3_sorted_contains(s_excl, s_excl_len, v)) {
                            m0[len] = static_cast<int64_t>(csr_cur_u);
                            m1[len] = static_cast<int64_t>(v);
                            m2[len] = static_cast<int64_t>(e);
                            m3[len] = static_cast<int64_t>(csr_cur_lm);
                            ++len;
                        }
                    }
                }
            } else if (walk_stream->mode == VmMorselWalkMode::kRevCsc) {
                const uint32_t s_len = walk_stream->multi_lane ? walk_stream->ml_count : walk_stream->src_len;
                while (len < m_max) {
                    while (csr_edge_idx >= csr_edge_end) {
                        if (csr_src_idx >= s_len) goto stream_chunk_ready;
                        if (walk_stream->multi_lane) {
                            csr_cur_lm = walk_stream->ml_masks[csr_src_idx];
                            uint64_t u64 = walk_stream->ml_nodes[csr_src_idx];
                            ++csr_src_idx;
                            if (csr_cur_lm == 0ULL) {
                                csr_edge_idx = 0ULL;
                                csr_edge_end = 0ULL;
                                continue;
                            }
                            auto er = rel.csc_range(u64);
                            if (!er.valid) {
                                ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                                goto stream_chunk_ready;
                            }
                            if (er.empty()) {
                                csr_edge_idx = 0ULL;
                                csr_edge_end = 0ULL;
                                continue;
                            }
                            csr_cur_u = static_cast<uint32_t>(u64);
                            csr_edge_idx = er.begin;
                            csr_edge_end = er.end;
                        } else {
                            csr_cur_u = walk_stream->src_ids[csr_src_idx++];
                            csr_cur_lm = 1ULL;
                            auto er = rel.csc_range(csr_cur_u);
                            if (!er.valid) {
                                ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                                goto stream_chunk_ready;
                            }
                            csr_edge_idx = er.begin;
                            csr_edge_end = er.end;
                        }
                    }
                    if (!hoisted_bufs) {
                        if (!ensure_morsel_bufs(m_max)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    }
                    while (csr_edge_idx < csr_edge_end && len < m_max) {
                        uint64_t p = csr_edge_idx++;
                        uint32_t u = static_cast<uint32_t>(rel.csc_col_src(p));
                        if (s_excl_len == 0u || !p3_sorted_contains(s_excl, s_excl_len, u)) {
                            m0[len] = static_cast<int64_t>(u);
                            m1[len] = static_cast<int64_t>(csr_cur_u);
                            m2[len] = static_cast<int64_t>(rel.csc_edge_id(p));
                            m3[len] = static_cast<int64_t>(csr_cur_lm);
                            ++len;
                        }
                    }
                }
            } else {
                const bool coo_rev = (walk_stream->mode == VmMorselWalkMode::kCooRev);
                const uint64_t m = rel.coo_edge_count;
                const uint64_t* src_lanes = walk_stream->coo_src_lanes;
                const uint32_t n_in = walk_stream->coo_n_in;
                while (coo_idx < m && len < m_max) {
                    const uint64_t i = coo_idx++;
                    const uint64_t u = rel.coo_src(i);
                    const uint64_t v = rel.coo_tgt(i);
                    const uint64_t key = coo_rev ? v : u;
                    const uint64_t lm = (key < n_in && src_lanes) ? src_lanes[key] : 0ULL;
                    if (lm == 0ULL) continue;
                    const uint32_t chk = static_cast<uint32_t>(coo_rev ? u : v);
                    if (s_excl_len != 0u && p3_sorted_contains(s_excl, s_excl_len, chk)) continue;
                    if (!hoisted_bufs) {
                        if (!ensure_morsel_bufs(m_max)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    }
                    m0[len] = static_cast<int64_t>(u);
                    m1[len] = static_cast<int64_t>(v);
                    m2[len] = static_cast<int64_t>(rel.coo_edge_id(i));
                    m3[len] = static_cast<int64_t>(lm);
                    ++len;
                }
            }
        stream_chunk_ready:
            if (ws.status != IMPULSE_VM_OK || len == 0u) break;
        } else {
            if (cursor >= total) break;
            len = (total - cursor < m_max) ? (total - cursor) : m_max;
            uint32_t alloc_cap = (total < m_max) ? total : m_max;
            if (!ensure_morsel_bufs(alloc_cap)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
            for (uint32_t i = 0; i < len; ++i) {
                m0[i] = static_cast<int64_t>(items[cursor + i].m0);
                if (!is_filter) {
                    m1[i] = static_cast<int64_t>(items[cursor + i].m1);
                    m2[i] = static_cast<int64_t>(items[cursor + i].m2);
                }
                m3[i] = static_cast<int64_t>(items[cursor + i].m3);
            }
            cursor += len;
        }

        if (steps >= max_steps) {
            ws.status = IMPULSE_VM_ERR_GAS_EXHAUSTED;
            break;
        }
        ++steps;
        if (ws.gas_remaining > 0ULL) --ws.gas_remaining;

        const size_t chunk_mark = ws.arena.pos;

        // Clear morsel-private scratch registers F9..F15 and V12..V15 at each chunk boundary
        // so rewound arena pointers from a prior chunk cannot dangle into the next chunk.
        for (uint8_t k = 9u; k < 16u; ++k) ws.set_f_init(k, false);
        for (uint8_t k = 12u; k < 16u; ++k) ws.v_regs[k] = nullptr;

        ws.f_regs[8].reset_empty(0xFFFFu, len);
        ws.f_regs[8].nodes = mf0_ids;
        ws.f_regs[8].node_count = len;
        ws.f_regs[8].tier = compute_tier(kGeomP0, len, len, false);
        ws.f_regs[8].cached_card = static_cast<int64_t>(len);
        ws.set_f_init(8, true);
        new (v8)  VmVector(); v8->elem_tag = kVecTagU64;  v8->length = len;  v8->i64_data = m0;
        new (v11) VmVector(); v11->elem_tag = kVecTagU64; v11->length = len; v11->i64_data = m3;
        ws.v_regs[8]  = v8;
        ws.v_regs[11] = v11;
        if (!is_filter) {
            new (v9)  VmVector(); v9->elem_tag = kVecTagU64;  v9->length = len;  v9->i64_data = m1;
            new (v10) VmVector(); v10->elem_tag = kVecTagU64; v10->length = len; v10->i64_data = m2;
            ws.v_regs[9]  = v9;
            ws.v_regs[10] = v10;
        } else {
            ws.v_regs[9]  = nullptr;
            ws.v_regs[10] = nullptr;
        }

        VmVector* morsel_spills[16]{};
        ws.state.pc = hdr_pc + 1u;

        while (ws.state.pc < end_pc && ws.status == IMPULSE_VM_OK) {
            uint64_t bw = program[ws.state.pc];
            uint8_t op    = IMP_OPCODE(bw);
            uint8_t subop = IMP_SUBOP(bw);
            uint8_t flags = IMP_FLAGS(bw);
            uint8_t s1    = IMP_S1(bw);
            uint8_t dst   = IMP_DST(bw);
            uint8_t s3    = IMP_S3(bw);
            uint8_t s2    = IMP_S2(bw);
            int32_t imm32_s = IMP_IMM32_S(bw);
            uint16_t imm_lo = IMP_IMM16_LO(bw);
            uint16_t imm_hi = IMP_IMM16_HI(bw);
            bool masked = (flags & FLAG_MASKED_S3) != 0u;
            bool scalar = (flags & FLAG_SCALAR_RHS) != 0u;

            const VmFrontier* active_mask = nullptr;
            bool use_sparse_mask = false;
            const uint32_t* mask_ids = nullptr;
            uint32_t mask_cnt = 0u;
            if (masked) {
                active_mask = p3_get_f1bit(ws, s3);
                if (!active_mask) break;
                if (active_mask->tier == kTierEmpty) {
                    use_sparse_mask = true;
                    mask_ids = nullptr;
                    mask_cnt = 0u;
                } else if (active_mask->tier != kTierAllSpan) {
                    use_sparse_mask = true;
                    if (!active_mask->materialize_1bit(ws.arena, &mask_ids, &mask_cnt)) {
                        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        break;
                    }
                }
            }
            auto for_each_lane = [&](auto&& fn) noexcept {
                if (use_sparse_mask) {
                    for (uint32_t k = 0; k < mask_cnt; ++k) {
                        uint32_t i = mask_ids[k];
                        if (i < len) fn(i);
                    }
                } else {
                    for (uint32_t i = 0; i < len; ++i) fn(i);
                }
            };

#ifdef IMPULSE_VM_OPCODE_PROFILE
            uint64_t m_prof_t0 = (op >= 0x20u && op < 128u) ? vm_profile_now_ns() : 0ULL;
            if (op < 0x20u) ws.op_stats[op].calls += 1ULL;
#endif
            switch (static_cast<Opcode>(op)) {
                case Opcode::OP_NOP:
                    ws.state.pc += 1u;
                    break;
                case Opcode::OP_SPILL:
                    if (subop != 2u || imm_lo >= 16u) { ws.status = IMPULSE_VM_ERR_STACK_OVERFLOW; break; }
                    morsel_spills[imm_lo] = ws.v_regs[s1];
                    ws.state.pc += 1u;
                    break;
                case Opcode::OP_RELOAD:
                    if (subop != 2u || imm_lo >= 16u) { ws.status = IMPULSE_VM_ERR_STACK_OVERFLOW; break; }
                    if (!morsel_spills[imm_lo]) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                    ws.v_regs[dst] = morsel_spills[imm_lo];
                    ws.state.pc += 1u;
                    break;
                case Opcode::OP_JMP: {
                    int64_t tgt = static_cast<int64_t>(ws.state.pc) + imm32_s;
                    if (tgt <= static_cast<int64_t>(hdr_pc) || tgt > static_cast<int64_t>(end_pc)) {
                        ws.status = IMPULSE_VM_ERR_VALIDATION_FAILED; break;
                    }
                    ws.state.pc = static_cast<uint32_t>(tgt);
                    break;
                }
                case Opcode::OP_JCC: {
                    bool take = false;
                    if (subop == 6u) take = ws.is_r_valid(s1) && ws.read_r_raw(s1) != 0ULL;
                    else if (subop == 7u) take = !ws.is_r_valid(s1) || ws.read_r_raw(s1) == 0ULL;
                    else if (subop == 8u) take = !ws.is_f_init(s1) || ws.f_regs[s1].is_empty();
                    else if (subop == 9u) take = ws.is_f_init(s1) && !ws.f_regs[s1].is_empty();
                    if (take) {
                        int64_t tgt = static_cast<int64_t>(ws.state.pc) + imm32_s;
                        if (tgt <= static_cast<int64_t>(hdr_pc) || tgt > static_cast<int64_t>(end_pc)) {
                            ws.status = IMPULSE_VM_ERR_VALIDATION_FAILED; break;
                        }
                        ws.state.pc = static_cast<uint32_t>(tgt);
                    } else {
                        ws.state.pc += 1u;
                    }
                    break;
                }
                case Opcode::OP_MOV:
                    if (subop == 1u) {
                        if (!ws.is_f_init(s1)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                        if (!ws.f_regs[dst].copy_from(ws.arena, ws.f_regs[s1])) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                        ws.set_f_init(dst, true);
                        ws.state.pc += 1u;
                    } else if (subop == 2u) {
                        if (!ws.v_regs[s1]) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                        ws.v_regs[dst] = ws.v_regs[s1];
                        ws.state.pc += 1u;
                    } else if (subop == 4u) { // CLEAR_F
                        ws.f_regs[dst].reset_empty(0u, 0u);
                        ws.set_f_init(dst, false);
                        ws.state.pc += 1u;
                    } else if (subop == 5u) { // CLEAR_V
                        ws.v_regs[dst] = nullptr;
                        ws.state.pc += 1u;
                    } else {
                        ws.status = IMPULSE_VM_ERR_INVALID_OPCODE;
                    }
                    break;
                case Opcode::OP_SWAP:
                    if (subop == 1u) {
                        bool id = ws.is_f_init(dst), is = ws.is_f_init(s1);
                        VmFrontier t = ws.f_regs[dst]; ws.f_regs[dst] = ws.f_regs[s1]; ws.f_regs[s1] = t;
                        ws.set_f_init(dst, is); ws.set_f_init(s1, id);
                        ws.state.pc += 1u;
                    } else if (subop == 2u) {
                        VmVector* t = ws.v_regs[dst]; ws.v_regs[dst] = ws.v_regs[s1]; ws.v_regs[s1] = t;
                        ws.state.pc += 1u;
                    } else {
                        ws.status = IMPULSE_VM_ERR_INVALID_OPCODE;
                    }
                    break;
                case Opcode::OP_SET_OP: {
                    const VmFrontier* fa = p3_get_f1bit(ws, s1);
                    const VmFrontier* fb = p3_get_f1bit(ws, s2);
                    if (!fa || !fb) break;
                    uint32_t* out = ws.arena.alloc_array<uint32_t>(len, 8);
                    if (!out) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    uint32_t cnt = 0u;
                    for (uint32_t i = 0; i < len; ++i) {
                        bool a = fa->contains_1bit(i), b = fb->contains_1bit(i);
                        bool r = (subop == 0u) ? (a || b) : (subop == 1u) ? (a && b) : (subop == 2u) ? (a && !b) : (subop == 3u) ? (a != b) : false;
                        if (r) out[cnt++] = i;
                    }
                    if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, 0xFFFFu, len, out, cnt, kGeomP0, true)) {
                        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break;
                    }
                    ws.set_f_init(dst, true);
                    ws.state.pc += 1u;
                    break;
                }
                case Opcode::OP_SET_COMPLEMENT: {
                    const VmFrontier* fa = p3_get_f1bit(ws, s1);
                    if (!fa) break;
                    uint32_t* out = ws.arena.alloc_array<uint32_t>(len, 8);
                    if (!out) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    uint32_t cnt = 0u;
                    for (uint32_t i = 0; i < len; ++i) {
                        if (!fa->contains_1bit(i)) out[cnt++] = i;
                    }
                    if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, 0xFFFFu, len, out, cnt, kGeomP0, true)) {
                        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break;
                    }
                    ws.set_f_init(dst, true);
                    ws.state.pc += 1u;
                    break;
                }
                case Opcode::OP_GATHER_NODE_ATTR:
                case Opcode::OP_GATHER_EDGE_ATTR: {
                    if (subop != 0u) {
                        vm_exec_morsel_p4_op(ws, &view, bw);
                        break;
                    }
                    const VmVector* idx_vec = ws.v_regs[s1];
                    if (!idx_vec || idx_vec->elem_tag != kVecTagU64) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                    if (idx_vec->length < len) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break; }
                    const VmVector* col = nullptr;
                    if (op == static_cast<uint8_t>(Opcode::OP_GATHER_NODE_ATTR)) {
                        col = p3_find_node_attr(&view, imm_lo, imm_hi);
                    } else {
                        if (imm_lo >= view.relation_count) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break; }
                        col = p3_find_edge_attr(view.relations[imm_lo], imm_hi);
                    }
                    if (!col) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break; }
                    if (col->elem_tag == kVecTagEmb) {
                        vm_exec_morsel_p4_op(ws, &view, bw);
                        break;
                    }
                    // Fast path: unmasked, all-valid u64 index vector (M0/M1/M2) into f64 column
                    if (!use_sparse_mask && col->elem_tag == kVecTagF64 && col->f64_data != nullptr && !col->f64_nan_as_null &&
                        col->valid_ro_bytes == nullptr && idx_vec->i64_data != nullptr &&
                        idx_vec->valid_bits == nullptr && idx_vec->valid_ro_bytes == nullptr) {
                        size_t vwords = (static_cast<size_t>(len) + 63u) >> 6;
                        if (vwords == 0u) vwords = 1u;
                        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
                        double* out = ws.arena.alloc_array<double>(len, 8);
                        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                        if (!vbits || !out || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                        const int64_t* __restrict idxs = idx_vec->i64_data;
                        const double* __restrict src_col = col->f64_data;
                        const uint64_t col_len = col->length;
                        bool oob = false;
                        if (col->valid_bits == nullptr) {
                            uint32_t i = 0u;
                            for (; i + 4u <= len; i += 4u) {
                                uint64_t id0 = static_cast<uint64_t>(idxs[i + 0u]);
                                uint64_t id1 = static_cast<uint64_t>(idxs[i + 1u]);
                                uint64_t id2 = static_cast<uint64_t>(idxs[i + 2u]);
                                uint64_t id3 = static_cast<uint64_t>(idxs[i + 3u]);
                                if (id0 >= col_len || id1 >= col_len || id2 >= col_len || id3 >= col_len) { oob = true; break; }
                                out[i + 0u] = src_col[id0];
                                out[i + 1u] = src_col[id1];
                                out[i + 2u] = src_col[id2];
                                out[i + 3u] = src_col[id3];
                            }
                            if (!oob) {
                                for (; i < len; ++i) {
                                    uint64_t id = static_cast<uint64_t>(idxs[i]);
                                    if (id >= col_len) { oob = true; break; }
                                    out[i] = src_col[id];
                                }
                            }
                            if (oob) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break; }
                            std::memset(vbits, 0xFF, vwords * sizeof(uint64_t));
                            if (len & 63u) vbits[vwords - 1u] = (1ULL << (len & 63u)) - 1ULL;
                        } else {
                            std::memset(vbits, 0, vwords * sizeof(uint64_t));
                            for (uint32_t i = 0; i < len; ++i) {
                                uint64_t id = static_cast<uint64_t>(idxs[i]);
                                if (id >= col_len) { oob = true; break; }
                                if (col->is_valid_at(static_cast<uint32_t>(id))) {
                                    out[i] = src_col[id];
                                    vbits[i >> 6] |= (1ULL << (i & 63u));
                                }
                            }
                            if (oob) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break; }
                        }
                        new (ov) VmVector();
                        ov->elem_tag = kVecTagF64; ov->length = len; ov->f64_data = out; ov->valid_bits = vbits;
                        ws.v_regs[dst] = ov;
                        ws.state.pc += 1u;
                        break;
                    }
                    bool oob = false;
                    for_each_lane([&](uint32_t i) {
                        if (!oob && idx_vec->is_valid_at(i)) {
                            uint64_t id = static_cast<uint64_t>(idx_vec->read_i64_at(i));
                            if (id >= col->length) oob = true;
                        }
                    });
                    if (oob) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break; }
                    size_t vwords = (static_cast<size_t>(len) + 63u) >> 6;
                    if (vwords == 0u) vwords = 1u;
                    uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
                    auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                    if (!vbits || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    std::memset(vbits, 0, vwords * sizeof(uint64_t));
                    new (ov) VmVector();
                    ov->elem_tag = col->elem_tag;
                    ov->length = len;
                    ov->valid_bits = vbits;
                    if (col->elem_tag == kVecTagF64) {
                        ov->f64_data = ws.arena.alloc_array<double>(len, 8);
                        if (!ov->f64_data) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                        for_each_lane([&](uint32_t i) {
                            if (!idx_vec->is_valid_at(i)) return;
                            uint32_t id = static_cast<uint32_t>(idx_vec->read_i64_at(i));
                            if (col->is_valid_at(id)) {
                                ov->f64_data[i] = col->read_f64_at(id);
                                vbits[i >> 6] |= (1ULL << (i & 63u));
                            }
                        });
                    } else if (col->elem_tag == kVecTagI64 || col->elem_tag == kVecTagU64) {
                        ov->i64_data = ws.arena.alloc_array<int64_t>(len, 8);
                        if (!ov->i64_data) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                        for_each_lane([&](uint32_t i) {
                            if (!idx_vec->is_valid_at(i)) return;
                            uint32_t id = static_cast<uint32_t>(idx_vec->read_i64_at(i));
                            if (col->is_valid_at(id)) {
                                ov->i64_data[i] = col->read_i64_at(id);
                                vbits[i >> 6] |= (1ULL << (i & 63u));
                            }
                        });
                    } else if (col->elem_tag == kVecTagStr) {
                        ov->str_data = ws.arena.alloc_array<VmStrSlice>(len, alignof(VmStrSlice));
                        if (!ov->str_data) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                        std::memset(ov->str_data, 0, static_cast<size_t>(len) * sizeof(VmStrSlice));
                        for_each_lane([&](uint32_t i) {
                            if (!idx_vec->is_valid_at(i)) return;
                            uint32_t id = static_cast<uint32_t>(idx_vec->read_i64_at(i));
                            if (col->is_valid_at(id)) {
                                ov->str_data[i] = col->read_str_at(id);
                                vbits[i >> 6] |= (1ULL << (i & 63u));
                            }
                        });
                    } else if (col->elem_tag == kVecTagBool3vl) {
                        ov->bool_data_bits = ws.arena.alloc_array<uint64_t>(vwords, 8);
                        if (!ov->bool_data_bits) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                        std::memset(ov->bool_data_bits, 0, vwords * sizeof(uint64_t));
                        for_each_lane([&](uint32_t i) {
                            if (!idx_vec->is_valid_at(i)) return;
                            uint32_t id = static_cast<uint32_t>(idx_vec->read_i64_at(i));
                            if (col->is_valid_at(id)) {
                                uint64_t bit = 1ULL << (i & 63u);
                                vbits[i >> 6] |= bit;
                                if (col->bool_data_at(id)) ov->bool_data_bits[i >> 6] |= bit;
                            }
                        });
                    } else {
                        ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                        break;
                    }
                    ws.v_regs[dst] = ov;
                    ws.state.pc += 1u;
                    break;
                }
                case Opcode::OP_COALESCE: {
                    vm_exec_morsel_p4_op(ws, &view, bw);
                    break;
                }
                case Opcode::OP_VEC_MATH_ARITH: {
                    const VmVector* lhs = ws.v_regs[s1];
                    if (!p2_is_numeric_vec(lhs)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                    const bool is_binary = (subop <= 7u);
                    const VmVector* rv = (is_binary && !scalar) ? ws.v_regs[s2] : nullptr;
                    if (is_binary && !scalar && !p2_is_numeric_vec(rv)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                    size_t vwords = (static_cast<size_t>(len) + 63u) >> 6;
                    if (vwords == 0u) vwords = 1u;
                    uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
                    double* out = ws.arena.alloc_array<double>(len, 8);
                    auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                    if (!vbits || !out || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    const bool r_sc_v = is_binary && scalar && ws.is_r_valid(s2);
                    double r_sc = r_sc_v ? p1_bits_to_f64(ws.read_r_raw(s2)) : std::numeric_limits<double>::quiet_NaN();
                    bool r_sc_ok = (r_sc_v && !std::isnan(r_sc));
                    if (!use_sparse_mask && lhs->elem_tag == kVecTagF64 && lhs->length >= len &&
                        (subop <= 3u || subop == 8u || subop == 9u || subop == 10u) &&
                        lhs->f64_data != nullptr && !lhs->f64_nan_as_null && lhs->valid_ro_bytes == nullptr &&
                        (!is_binary || scalar || (rv && rv->elem_tag == kVecTagF64 && rv->f64_data != nullptr && !rv->f64_nan_as_null && rv->valid_ro_bytes == nullptr && rv->length >= len))) {
                        if (!is_binary) {
                            simd::f64_arith_unary_valid(subop, lhs->f64_data, lhs->valid_bits, out, vbits, len);
                        } else if (scalar) {
                            if (r_sc_ok) {
                                simd::f64_arith_scalar_valid(subop, lhs->f64_data, r_sc, lhs->valid_bits, out, vbits, len);
                            } else {
                                std::memset(vbits, 0, vwords * sizeof(uint64_t));
                            }
                        } else {
                            simd::f64_arith_vec_valid(subop, lhs->f64_data, rv->f64_data, lhs->valid_bits, rv->valid_bits, out, vbits, len);
                        }
                    } else {
                        std::memset(vbits, 0, vwords * sizeof(uint64_t));
                        for_each_lane([&](uint32_t i) {
                            if (i >= lhs->length || !lhs->is_valid_at(i)) return;
                            double x = p2_read_numeric_as_f64(*lhs, i);
                            if (std::isnan(x)) return;
                            double r = std::numeric_limits<double>::quiet_NaN();
                            if (!is_binary) {
                                switch (subop) {
                                    case 8u:  r = -x; break;
                                    case 9u:  r = std::fabs(x); break;
                                    case 10u: r = (x < 0.0) ? std::numeric_limits<double>::quiet_NaN() : std::sqrt(x); break;
                                    case 11u: r = (x <= 0.0) ? std::numeric_limits<double>::quiet_NaN() : (1.0 / std::sqrt(x)); break;
                                    case 12u: r = std::floor(x); break;
                                    case 13u: r = std::ceil(x); break;
                                    case 14u: r = (x >= 0.0) ? std::floor(x) : std::ceil(x); break;
                                    case 15u: {
                                        if (!std::isfinite(x) || x == 0.0) {
                                            r = x;
                                        } else if (x > 0.0) {
                                            double fl = std::floor(x);
                                            r = (x - fl >= 0.5) ? (fl + 1.0) : fl;
                                        } else {
                                            double cl = std::ceil(x);
                                            r = (cl - x >= 0.5) ? (cl - 1.0) : cl;
                                        }
                                        break;
                                    }
                                    default: break;
                                }
                            } else {
                                bool has_y = scalar ? r_sc_ok : (rv && i < rv->length && rv->is_valid_at(i));
                                if (!has_y) return;
                                double y = scalar ? r_sc : p2_read_numeric_as_f64(*rv, i);
                                if (std::isnan(y)) return;
                                switch (subop) {
                                    case 0u: r = x + y; break;
                                    case 1u: r = x - y; break;
                                    case 2u: r = x * y; break;
                                    case 3u: r = (y == 0.0) ? std::numeric_limits<double>::quiet_NaN() : (x / y); break;
                                    case 4u: r = (y == 0.0) ? std::numeric_limits<double>::quiet_NaN() : std::fmod(x, y); break;
                                    case 5u: r = p1_ieee_min_f64(x, y); break;
                                    case 6u: r = p1_ieee_max_f64(x, y); break;
                                    case 7u: r = std::copysign(x, y); break;
                                    default: break;
                                }
                            }
                            if (!std::isnan(r)) {
                                out[i] = r;
                                vbits[i >> 6] |= (1ULL << (i & 63u));
                            }
                        });
                    }
                    new (ov) VmVector();
                    ov->elem_tag = kVecTagF64; ov->length = len; ov->f64_data = out; ov->valid_bits = vbits;
                    ws.v_regs[dst] = ov;
                    ws.state.pc += 1u;
                    break;
                }
                case Opcode::OP_VEC_CMP: {
                    const VmVector* lhs = ws.v_regs[s1];
                    if (subop >= 6u) {
                        vm_exec_morsel_p4_op(ws, &view, bw);
                        break;
                    }
                    if (lhs && (lhs->elem_tag == kVecTagI64 || lhs->elem_tag == kVecTagU64)) {
                        const VmVector* rv = scalar ? nullptr : ws.v_regs[s2];
                        if (!use_sparse_mask && subop <= 5u && lhs->length >= len && lhs->i64_data != nullptr && lhs->valid_ro_bytes == nullptr &&
                            (scalar || (rv && (rv->elem_tag == kVecTagI64 || rv->elem_tag == kVecTagU64) && rv->i64_data != nullptr && rv->valid_ro_bytes == nullptr && rv->length >= len))) {
                            size_t vwords = (static_cast<size_t>(len) + 63u) >> 6;
                            if (vwords == 0u) vwords = 1u;
                            uint64_t* valid = ws.arena.alloc_array<uint64_t>(vwords, 8);
                            uint64_t* data  = ws.arena.alloc_array<uint64_t>(vwords, 8);
                            auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                            if (!valid || !data || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                            bool is_u = (lhs->elem_tag == kVecTagU64);
                            bool r_sc_ok = scalar && ws.is_r_valid(s2);
                            int64_t r_sc = static_cast<int64_t>(ws.read_r_raw(s2));
                            simd::i64_cmp_words(subop, is_u, lhs->i64_data, rv ? rv->i64_data : nullptr,
                                                scalar, r_sc, r_sc_ok,
                                                lhs->valid_bits, rv ? rv->valid_bits : nullptr,
                                                valid, data, len);
                            new (ov) VmVector();
                            ov->elem_tag = kVecTagBool3vl; ov->length = len; ov->valid_bits = valid; ov->bool_data_bits = data;
                            ws.v_regs[dst] = ov;
                            ws.state.pc += 1u;
                            break;
                        }
                        vm_exec_morsel_p4_op(ws, &view, bw);
                        break;
                    }
                    if (!lhs || lhs->elem_tag != kVecTagF64) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                    const VmVector* rv = scalar ? nullptr : ws.v_regs[s2];
                    if (!scalar && !p2_is_numeric_vec(rv)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                    size_t vwords = (static_cast<size_t>(len) + 63u) >> 6;
                    if (vwords == 0u) vwords = 1u;
                    uint64_t* valid = ws.arena.alloc_array<uint64_t>(vwords, 8);
                    uint64_t* data  = ws.arena.alloc_array<uint64_t>(vwords, 8);
                    auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                    if (!valid || !data || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    bool r_sc_ok = scalar && ws.is_r_valid(s2);
                    double r_sc = r_sc_ok ? p1_bits_to_f64(ws.read_r_raw(s2)) : std::numeric_limits<double>::quiet_NaN();
                    if (!use_sparse_mask && subop <= 5u && lhs->length >= len && lhs->f64_data != nullptr && !lhs->f64_nan_as_null && lhs->valid_ro_bytes == nullptr &&
                        (scalar || (rv && rv->elem_tag == kVecTagF64 && rv->f64_data != nullptr && !rv->f64_nan_as_null && rv->valid_ro_bytes == nullptr && rv->length >= len))) {
                        simd::f64_cmp_words(subop, lhs->f64_data, rv ? rv->f64_data : nullptr,
                                            scalar, r_sc, r_sc_ok,
                                            lhs->valid_bits, rv ? rv->valid_bits : nullptr,
                                            valid, data, len);
                    } else {
                        std::memset(valid, 0, vwords * sizeof(uint64_t));
                        std::memset(data, 0, vwords * sizeof(uint64_t));
                        for_each_lane([&](uint32_t i) {
                            if (i >= lhs->length || !lhs->is_valid_at(i)) return;
                            bool has_y = scalar ? r_sc_ok : (rv && i < rv->length && rv->is_valid_at(i));
                            if (!has_y) return;
                            double x = lhs->read_f64_at(i);
                            double y = scalar ? r_sc : p2_read_numeric_as_f64(*rv, i);
                            if (std::isnan(x) || std::isnan(y)) return;
                            bool res = false;
                            if (subop == 0u) res = (x == y);
                            else if (subop == 1u) res = (x != y);
                            else if (subop == 2u) res = (x <  y);
                            else if (subop == 3u) res = (x <= y);
                            else if (subop == 4u) res = (x >  y);
                            else if (subop == 5u) res = (x >= y);
                            uint64_t bit = 1ULL << (i & 63u);
                            valid[i >> 6] |= bit;
                            if (res) data[i >> 6] |= bit;
                        });
                    }
                    new (ov) VmVector();
                    ov->elem_tag = kVecTagBool3vl; ov->length = len; ov->valid_bits = valid; ov->bool_data_bits = data;
                    ws.v_regs[dst] = ov;
                    ws.state.pc += 1u;
                    break;
                }
                case Opcode::OP_SET_CONVERT: {
                    if (subop != 2u) {
                        vm_exec_morsel_p4_op(ws, &view, bw);
                        break;
                    }
                    const VmVector* bv = ws.v_regs[s1];
                    if (!bv || bv->elem_tag != kVecTagBool3vl) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                    const uint32_t lim = (bv->length < len) ? bv->length : len;
                    uint32_t* tmp = (lim > 0u) ? ws.arena.alloc_array<uint32_t>(lim, 8) : nullptr;
                    if (lim > 0u && !tmp) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break; }
                    uint32_t cnt = 0u;
                    if (lim > 0u) {
                        if (bv->bool_data_bits != nullptr && bv->valid_ro_bytes == nullptr) {
                            cnt = simd::b2f_extract_words(bv->valid_bits, bv->bool_data_bits, lim, tmp);
                        } else {
                            for (uint32_t i = 0; i < lim; ++i) {
                                if (bv->is_valid_at(i) && bv->bool_data_at(i)) tmp[cnt++] = i;
                            }
                        }
                    }
                    if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, 0xFFFFu, len, tmp, cnt, kGeomP0, true)) {
                        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break;
                    }
                    ws.set_f_init(dst, true);
                    ws.state.pc += 1u;
                    break;
                }
                case Opcode::OP_MORSEL_COMMIT: {
                    const VmFrontier* cmask = masked ? active_mask
                        : ((ws.is_f_init(8) && !ws.f_regs[8].multi_lane) ? &ws.f_regs[8] : nullptr);
                    const uint32_t* cm_ids = nullptr;
                    uint32_t cm_len = 0u;
                    if (cmask && !cmask->materialize_1bit(ws.arena, &cm_ids, &cm_len)) {
                        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break;
                    }
                    const bool full_dense_mask = (!masked && cm_len == len &&
                        (len == 0u || (cm_ids != nullptr && cm_ids[len - 1u] == len - 1u)));
                    switch (subop) {
                        case 0: { // .yield_frontier
                            const VmVector* ids = ws.v_regs[s1];
                            if (!ids || ids->elem_tag != kVecTagU64) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break; }
                            uint64_t* __restrict fbits = acc_f_bits[dst];
                            uint32_t fcap = acc_f_bit_cap[dst];
                            if (full_dense_mask && fbits && ids->i64_data != nullptr &&
                                ids->valid_bits == nullptr && ids->valid_ro_bytes == nullptr && ids->length >= len) {
                                const int64_t* __restrict id_arr = ids->i64_data;
                                for (uint32_t i = 0; i < len; ++i) {
                                    uint32_t id = static_cast<uint32_t>(id_arr[i]);
                                    if (id < fcap) {
                                        uint64_t bit = 1ULL << (id & 63u);
                                        uint32_t wi = id >> 6;
                                        if ((fbits[wi] & bit) == 0ULL) fbits[wi] |= bit;
                                    } else {
                                        can_rewind_chunks = false;
                                        if (!acc_f[dst].push(ws.arena, id)) {
                                            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break;
                                        }
                                    }
                                }
                            } else {
                                for (uint32_t k = 0; k < cm_len; ++k) {
                                    uint32_t i = cm_ids[k];
                                    if (i < ids->length && ids->is_valid_at(i)) {
                                        uint32_t id = static_cast<uint32_t>(ids->read_i64_at(i));
                                        if (fbits && id < fcap) {
                                            uint64_t bit = 1ULL << (id & 63u);
                                            uint32_t wi = id >> 6;
                                            if ((fbits[wi] & bit) == 0ULL) fbits[wi] |= bit;
                                        } else {
                                            can_rewind_chunks = false;
                                            if (!acc_f[dst].push(ws.arena, id)) {
                                                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break;
                                            }
                                        }
                                    }
                                }
                            }
                            if (ws.status == IMPULSE_VM_OK) ws.state.pc += 1u;
                            break;
                        }
                        case 1: { // .yield_lane_or
                            const VmVector* ids = ws.v_regs[s1];
                            const VmVector* lms = scalar ? nullptr : ws.v_regs[s2];
                            if (!ids || ids->elem_tag != kVecTagU64 ||
                                (!scalar && (!lms || (lms->elem_tag != kVecTagU64 && lms->elem_tag != kVecTagI64)))) {
                                ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break;
                            }
                            bool r_ok = scalar && ws.is_r_valid(s2);
                            uint64_t r_val = r_ok ? ws.read_r_raw(s2) : 0ULL;
                            uint64_t* __restrict dense = acc_ml_dense[dst];
                            const uint32_t dcap = acc_ml_dense_cap[dst];
                            if (full_dense_mask && dense && !scalar &&
                                ids->i64_data != nullptr && lms->i64_data != nullptr &&
                                ids->valid_bits == nullptr && ids->valid_ro_bytes == nullptr &&
                                lms->valid_bits == nullptr && lms->valid_ro_bytes == nullptr &&
                                ids->length >= len && lms->length >= len) {
                                const int64_t* __restrict id_arr = ids->i64_data;
                                const int64_t* __restrict lm_arr = lms->i64_data;
                                for (uint32_t i = 0; i < len; ++i) {
                                    uint64_t lm = static_cast<uint64_t>(lm_arr[i]);
                                    if (lm != 0ULL) {
                                        uint64_t tgt = static_cast<uint64_t>(id_arr[i]);
                                        if (IMPULSE_VM_LIKELY(tgt < dcap)) {
                                            dense[tgt] |= lm;
                                        } else {
                                            can_rewind_chunks = false;
                                            if (!acc_ml[dst].or_entry(ws.arena, tgt, lm)) {
                                                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break;
                                            }
                                        }
                                    }
                                }
                            } else {
                                for (uint32_t k = 0; k < cm_len; ++k) {
                                    uint32_t i = cm_ids[k];
                                    if (i >= ids->length || !ids->is_valid_at(i)) continue;
                                    bool has_lm = scalar ? r_ok : (i < lms->length && lms->is_valid_at(i));
                                    if (!has_lm) continue;
                                    uint64_t lm = scalar ? r_val : static_cast<uint64_t>(lms->read_i64_at(i));
                                    if (lm != 0ULL) {
                                        uint64_t tgt = static_cast<uint64_t>(ids->read_i64_at(i));
                                        if (dense && tgt < dcap) {
                                            dense[tgt] |= lm;
                                        } else {
                                            can_rewind_chunks = false;
                                            if (!acc_ml[dst].or_entry(ws.arena, tgt, lm)) {
                                                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; break;
                                            }
                                        }
                                    }
                                }
                            }
                            if (ws.status == IMPULSE_VM_OK) ws.state.pc += 1u;
                            break;
                        }
                        case 2: case 3: case 4: { // .scatter_add / min / max
                            const VmVector* ids = ws.v_regs[s1];
                            if (!ids || ids->elem_tag != kVecTagU64 || !has_vf64[dst]) {
                                ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break;
                            }
                            const VmVector* vals = scalar ? nullptr : ws.v_regs[s2];
                            bool r_ok = scalar && ws.is_r_valid(s2);
                            double r_val = r_ok ? p1_bits_to_f64(ws.read_r_raw(s2)) : std::numeric_limits<double>::quiet_NaN();
                            // Fast path: non-accum scatter_add with all-valid dense sink (1 L2 write per edge!)
                            if (subop == 2u && !scalar && acc_vf64_valid[dst] == nullptr &&
                                vals && vals->elem_tag == kVecTagF64 && vals->f64_data != nullptr && vals->valid_ro_bytes == nullptr &&
                                ids->i64_data != nullptr && ids->valid_bits == nullptr && ids->valid_ro_bytes == nullptr &&
                                ids->length >= len && vals->length >= len) {
                                double* __restrict dst_arr = acc_vf64[dst];
                                const uint32_t dst_len = acc_vf64_len[dst];
                                const int64_t* __restrict id_arr = ids->i64_data;
                                const double* __restrict val_arr = vals->f64_data;
                                const uint64_t* val_bits = vals->valid_bits;
                                const uint32_t min_len = (ids->length < vals->length) ? ids->length : vals->length;
                                for (uint32_t k = 0; k < cm_len; ++k) {
                                    uint32_t i = cm_ids[k];
                                    if (IMPULSE_VM_UNLIKELY(i >= min_len)) continue;
                                    if (val_bits && (((val_bits[i >> 6] >> (i & 63u)) & 1ULL) == 0ULL)) continue;
                                    double v = val_arr[i];
                                    if (IMPULSE_VM_UNLIKELY(!(v == v))) continue;
                                    uint64_t tgt64 = static_cast<uint64_t>(id_arr[i]);
                                    if (IMPULSE_VM_UNLIKELY(tgt64 >= dst_len)) {
                                        ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break;
                                    }
                                    // Keep IEEE NaN sticky in dst_arr[tgt64]; canonicalize NaN -> NULL once at morsel commit
                                    dst_arr[tgt64] = dst_arr[tgt64] + v;
                                }
                                if (ws.status == IMPULSE_VM_OK) ws.state.pc += 1u;
                                break;
                            }
                            for (uint32_t k = 0; k < cm_len; ++k) {
                                uint32_t i = cm_ids[k];
                                if (i >= ids->length || !ids->is_valid_at(i)) continue;
                                bool has_v = scalar ? (r_ok && !std::isnan(r_val))
                                                    : (vals && vals->elem_tag == kVecTagF64 && i < vals->length && vals->is_valid_at(i));
                                if (!has_v) continue;
                                double v = scalar ? r_val : vals->read_f64_at(i);
                                if (std::isnan(v)) continue;
                                uint64_t tgt64 = static_cast<uint64_t>(ids->read_i64_at(i));
                                if (tgt64 >= acc_vf64_len[dst]) {
                                    ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break;
                                }
                                uint32_t ti = static_cast<uint32_t>(tgt64);
                                if (subop == 2u) {
                                    if (acc_vf64_valid[dst] == nullptr) {
                                        acc_vf64[dst][ti] += v;
                                    } else {
                                        double prev = acc_vf64_valid[dst][ti] ? acc_vf64[dst][ti] : 0.0;
                                        acc_vf64[dst][ti] = prev + v;
                                        acc_vf64_valid[dst][ti] = 1u;
                                    }
                                } else if (subop == 3u) {
                                    acc_vf64[dst][ti] = acc_vf64_valid[dst][ti] ? p1_ieee_min_f64(acc_vf64[dst][ti], v) : v;
                                    acc_vf64_valid[dst][ti] = 1u;
                                } else {
                                    acc_vf64[dst][ti] = acc_vf64_valid[dst][ti] ? p1_ieee_max_f64(acc_vf64[dst][ti], v) : v;
                                    acc_vf64_valid[dst][ti] = 1u;
                                }
                            }
                            if (ws.status == IMPULSE_VM_OK) ws.state.pc += 1u;
                            break;
                        }
                        case 5: case 6: case 7: { // .scatter_min_src / argmin / argmax
                            const VmVector* ids = ws.v_regs[s1];
                            if (!ids || ids->elem_tag != kVecTagU64 || !has_vu64[dst]) {
                                ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break;
                            }
                            const VmVector* vals = scalar ? nullptr : ws.v_regs[s2];
                            for (uint32_t k = 0; k < cm_len; ++k) {
                                uint32_t i = cm_ids[k];
                                if (i >= ids->length || !ids->is_valid_at(i)) continue;
                                bool has_v = scalar ? ws.is_r_valid(s2)
                                                    : (vals && (vals->elem_tag == kVecTagU64 || vals->elem_tag == kVecTagI64) && i < vals->length && vals->is_valid_at(i));
                                if (!has_v) continue;
                                uint64_t v = scalar ? ws.read_r_raw(s2) : static_cast<uint64_t>(vals->read_i64_at(i));
                                uint64_t tgt64 = static_cast<uint64_t>(ids->read_i64_at(i));
                                if (tgt64 >= acc_vu64_len[dst]) {
                                    ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break;
                                }
                                uint32_t ti = static_cast<uint32_t>(tgt64);
                                if (!acc_vu64_valid[dst][ti]) {
                                    acc_vu64[dst][ti] = static_cast<int64_t>(v);
                                    acc_vu64_valid[dst][ti] = 1u;
                                } else if (subop == 5u || subop == 6u) {
                                    if (v < static_cast<uint64_t>(acc_vu64[dst][ti])) acc_vu64[dst][ti] = static_cast<int64_t>(v);
                                } else {
                                    if (v > static_cast<uint64_t>(acc_vu64[dst][ti])) acc_vu64[dst][ti] = static_cast<int64_t>(v);
                                }
                            }
                            if (ws.status == IMPULSE_VM_OK) ws.state.pc += 1u;
                            break;
                        }
                        case 8: // .count_add_r
                            acc_rcnt[dst] += static_cast<uint64_t>(cm_len);
                            ws.state.pc += 1u;
                            break;
                        case 9: { // .scatter_add_chk
                            const VmVector* ids = ws.v_regs[s1];
                            const VmVector* vals = scalar ? nullptr : ws.v_regs[s2];
                            if (!ids || ids->elem_tag != kVecTagU64 || !has_vi64[dst] ||
                                (!scalar && (!vals || vals->elem_tag != kVecTagI64))) {
                                ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; break;
                            }
                            const bool r_ok = scalar && ws.is_r_valid(s2);
                            const int64_t r_val = r_ok ? static_cast<int64_t>(ws.read_r_raw(s2)) : 0LL;
                            for (uint32_t k = 0; k < cm_len; ++k) {
                                uint32_t i = cm_ids[k];
                                if (i >= ids->length || !ids->is_valid_at(i)) continue;
                                bool has_v = scalar ? r_ok : (i < vals->length && vals->is_valid_at(i));
                                if (!has_v) continue;
                                int64_t v = scalar ? r_val : vals->read_i64_at(i);
                                int64_t tgt_s = ids->read_i64_at(i);
                                if (tgt_s < 0 || static_cast<uint64_t>(tgt_s) >= acc_vi64_len[dst]) {
                                    ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; break;
                                }
                                uint32_t ti = static_cast<uint32_t>(tgt_s);
                                int64_t prev = acc_vi64_valid[dst][ti] ? acc_vi64[dst][ti] : 0LL;
                                int64_t sum = 0LL;
                                impulse_vm_status_t st = dec_add_chk(prev, v, &sum);
                                if (st != IMPULSE_VM_OK) { ws.status = st; break; }
                                acc_vi64[dst][ti] = sum;
                                acc_vi64_valid[dst][ti] = 1u;
                            }
                            if (ws.status == IMPULSE_VM_OK) ws.state.pc += 1u;
                            break;
                        }
                        default:
                            ws.status = IMPULSE_VM_ERR_INVALID_OPCODE;
                            break;
                    }
                    break;
                }
                case Opcode::OP_GATHER_VEC:
                case Opcode::OP_VEC_3VL_OP:
                case Opcode::OP_VEC_STR_PRED:
                case Opcode::OP_VEC_MATH_EXP_LOG:
                case Opcode::OP_VEC_MATH_TRIG_HYP:
                case Opcode::OP_VEC_MATH_ACT:
                case Opcode::OP_VEC_INT_BITWISE:
                case Opcode::OP_VEC_TERNARY:
                case Opcode::OP_VEC_BLEND:
                case Opcode::OP_VEC_POINT:
                case Opcode::OP_VEC_DECIMAL_ALU:
                case Opcode::OP_VEC_LUT2D:
                case Opcode::OP_VECTOR_RERANK:
                    vm_exec_morsel_p4_op(ws, &view, bw, program, word_count);
                    break;
                default:
                    ws.status = IMPULSE_VM_ERR_INVALID_OPCODE;
                    break;
            }
#ifdef IMPULSE_VM_OPCODE_PROFILE
            if (op >= 0x20u && op < 128u) {
                vm_profile_record(ws, op, vm_profile_now_ns() - m_prof_t0);
            }
#endif
        }
        if (can_rewind_chunks) {
            ws.arena.pos = chunk_mark;
        }
    }

    // Clean up morsel-private registers 8..15
    for (uint8_t k = 8u; k < 16u; ++k) {
        ws.f_regs[k].reset_empty(0u, 0u);
        ws.set_f_init(k, false);
        ws.v_regs[k] = nullptr;
    }

    if (ws.status == IMPULSE_VM_OK) {
        for (uint8_t d = 0; d < 8; ++d) {
            if ((committed_f_dom[d] >= 0 && static_cast<uint32_t>(committed_f_dom[d]) >= view.domain_count) ||
                (committed_ml_dom[d] >= 0 && static_cast<uint32_t>(committed_ml_dom[d]) >= view.domain_count)) {
                ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                return;
            }
        }
        // Stage all commit allocations before mutating outer registers 0..7 (atomic on arena OOM)
        VmFrontier staged_f[8]{};
        bool        staged_f_set[8]{};
        VmVector*  staged_v[8]{};
        bool        staged_v_set[8]{};
        bool any_non_empty = false;
        for (uint8_t d = 0; d < 8; ++d) {
            if (committed_f_dom[d] >= 0) {
                uint16_t dom = static_cast<uint16_t>(committed_f_dom[d]);
                uint64_t dcard = view.domain_cards[dom];
                if (acc_f_bits[d] && acc_f[d].len == 0u) {
                    size_t bw = (static_cast<size_t>(acc_f_bit_cap[d]) + 63u) >> 6;
                    uint32_t uniq = 0u;
                    for (size_t wi = 0; wi < bw; ++wi) uniq += static_cast<uint32_t>(std::popcount(acc_f_bits[d][wi]));
                    uint32_t* out_ids = (uniq > 0u) ? ws.arena.alloc_array<uint32_t>(uniq, 8) : nullptr;
                    if (uniq > 0u && !out_ids) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                    uint32_t k = 0u;
                    for (size_t wi = 0; wi < bw; ++wi) {
                        uint64_t word = acc_f_bits[d][wi];
                        uint32_t base = static_cast<uint32_t>(wi << 6);
                        while (word != 0ULL) {
                            uint32_t b = static_cast<uint32_t>(std::countr_zero(word));
                            out_ids[k++] = base + b;
                            word &= (word - 1ULL);
                        }
                    }
                    if (uniq > 0u) any_non_empty = true;
                    staged_f[d].reset_empty(dom, dcard);
                    if (uniq > 0u) {
                        staged_f[d].nodes = out_ids;
                        staged_f[d].node_count = uniq;
                        staged_f[d].tier = compute_tier(ws.geometry, dcard, uniq, false);
                        staged_f[d].cached_card = (staged_f[d].tier == kTier0Inline || staged_f[d].tier == kTierAllSpan)
                            ? static_cast<int64_t>(uniq) : -1;
                    }
                    staged_f_set[d] = true;
                } else {
                    if (acc_f_bits[d]) {
                        size_t bw = (static_cast<size_t>(acc_f_bit_cap[d]) + 63u) >> 6;
                        for (size_t wi = 0; wi < bw; ++wi) {
                            uint64_t word = acc_f_bits[d][wi];
                            uint32_t base = static_cast<uint32_t>(wi << 6);
                            while (word != 0ULL) {
                                uint32_t b = static_cast<uint32_t>(std::countr_zero(word));
                                if (!acc_f[d].push(ws.arena, base + b)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                                word &= (word - 1ULL);
                            }
                        }
                    }
                    uint32_t uniq = p2_dedupe_sorted_inplace(acc_f[d].data, acc_f[d].len);
                    if (uniq > 0u) any_non_empty = true;
                    if (!staged_f[d].init_from_sorted_ids(ws.arena, dom, dcard, acc_f[d].data, uniq, ws.geometry, false)) {
                        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return;
                    }
                    staged_f_set[d] = true;
                }
            }
            if (committed_ml_dom[d] >= 0) {
                uint16_t dom = static_cast<uint16_t>(committed_ml_dom[d]);
                uint64_t dcard = view.domain_cards[dom];
                if (acc_ml_dense[d] && acc_ml[d].len == 0u) {
                    const uint32_t dcap = acc_ml_dense_cap[d];
                    const uint64_t* dense = acc_ml_dense[d];
                    uint32_t cnt = 0u;
                    for (uint32_t i = 0; i < dcap; ++i) {
                        if (dense[i] != 0ULL) ++cnt;
                    }
                    if (cnt > 0u) any_non_empty = true;
                    uint64_t* ns = (cnt > 0u) ? ws.arena.alloc_array<uint64_t>(cnt, 8) : nullptr;
                    uint64_t* ms = (cnt > 0u) ? ws.arena.alloc_array<uint64_t>(cnt, 8) : nullptr;
                    if (cnt > 0u && (!ns || !ms)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                    uint32_t pos = 0u;
                    for (uint32_t i = 0; i < dcap; ++i) {
                        uint64_t m = dense[i];
                        if (m != 0ULL) {
                            ns[pos] = i;
                            ms[pos] = m;
                            ++pos;
                        }
                    }
                    if (!staged_f[d].init_multi_lane(ws.arena, dom, dcard, 64u, 64u, ns, ms, cnt, ws.geometry)) {
                        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return;
                    }
                    staged_f_set[d] = true;
                } else {
                    if (acc_ml_dense[d]) {
                        const uint32_t dcap = acc_ml_dense_cap[d];
                        const uint64_t* dense = acc_ml_dense[d];
                        for (uint32_t i = 0; i < dcap; ++i) {
                            if (dense[i] != 0ULL) {
                                if (!acc_ml[d].or_entry(ws.arena, i, dense[i])) {
                                    ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return;
                                }
                            }
                        }
                    }
                    uint32_t cnt = acc_ml[d].len;
                    if (cnt > 0u) any_non_empty = true;
                    uint32_t* perm = (cnt > 0u) ? ws.arena.alloc_array<uint32_t>(cnt, 8) : nullptr;
                    uint64_t* ns   = (cnt > 0u) ? ws.arena.alloc_array<uint64_t>(cnt, 8) : nullptr;
                    uint64_t* ms   = (cnt > 0u) ? ws.arena.alloc_array<uint64_t>(cnt, 8) : nullptr;
                    if (cnt > 0u && (!perm || !ns || !ms)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                    for (uint32_t i = 0; i < cnt; ++i) perm[i] = i;
                    std::sort(perm, perm + cnt, [&](uint32_t a, uint32_t b) { return acc_ml[d].nodes[a] < acc_ml[d].nodes[b]; });
                    for (uint32_t i = 0; i < cnt; ++i) { ns[i] = acc_ml[d].nodes[perm[i]]; ms[i] = acc_ml[d].masks[perm[i]]; }
                    if (!staged_f[d].init_multi_lane(ws.arena, dom, dcard, 64u, 64u, ns, ms, cnt, ws.geometry)) {
                        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return;
                    }
                    staged_f_set[d] = true;
                }
            }
            if (committed_vf64[d] && has_vf64[d]) {
                uint32_t n = acc_vf64_len[d];
                size_t vwords = (n > 0u) ? ((static_cast<size_t>(n) + 63u) >> 6) : 1u;
                uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
                auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                if (!vbits || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                std::memset(vbits, 0, vwords * sizeof(uint64_t));
                if (acc_vf64_valid[d] == nullptr) {
                    for (uint32_t i = 0; i < n; ++i) {
                        if (std::isnan(acc_vf64[d][i])) {
                            acc_vf64[d][i] = 0.0;
                        } else {
                            vbits[i >> 6] |= (1ULL << (i & 63u));
                            if (acc_vf64[d][i] != 0.0) any_non_empty = true;
                        }
                    }
                } else {
                    for (uint32_t i = 0; i < n; ++i) {
                        if (acc_vf64_valid[d][i]) {
                            if (std::isnan(acc_vf64[d][i])) {
                                acc_vf64[d][i] = 0.0;
                            } else {
                                vbits[i >> 6] |= (1ULL << (i & 63u));
                                if (acc_vf64[d][i] != 0.0) any_non_empty = true;
                            }
                        }
                    }
                }
                new (ov) VmVector();
                ov->elem_tag = kVecTagF64; ov->length = n; ov->f64_data = acc_vf64[d]; ov->valid_bits = vbits;
                staged_v[d] = ov;
                staged_v_set[d] = true;
            }
            if (committed_vu64[d] && has_vu64[d]) {
                uint32_t n = acc_vu64_len[d];
                size_t vwords = (n > 0u) ? ((static_cast<size_t>(n) + 63u) >> 6) : 1u;
                uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
                auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                if (!vbits || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                std::memset(vbits, 0, vwords * sizeof(uint64_t));
                for (uint32_t i = 0; i < n; ++i) {
                    if (acc_vu64_valid[d][i]) {
                        vbits[i >> 6] |= (1ULL << (i & 63u));
                        any_non_empty = true;
                    }
                }
                new (ov) VmVector();
                ov->elem_tag = kVecTagU64; ov->length = n; ov->i64_data = acc_vu64[d]; ov->valid_bits = vbits;
                staged_v[d] = ov;
                staged_v_set[d] = true;
            }
            if (committed_vi64[d] && has_vi64[d]) {
                uint32_t n = acc_vi64_len[d];
                size_t vwords = (n > 0u) ? ((static_cast<size_t>(n) + 63u) >> 6) : 1u;
                uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
                auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                if (!vbits || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; return; }
                std::memset(vbits, 0, vwords * sizeof(uint64_t));
                for (uint32_t i = 0; i < n; ++i) {
                    if (acc_vi64_valid[d][i]) {
                        vbits[i >> 6] |= (1ULL << (i & 63u));
                        if (acc_vi64[d][i] != 0LL) any_non_empty = true;
                    }
                }
                new (ov) VmVector();
                ov->elem_tag = kVecTagI64; ov->length = n; ov->i64_data = acc_vi64[d]; ov->valid_bits = vbits;
                staged_v[d] = ov;
                staged_v_set[d] = true;
            }
            if (committed_rcnt[d] && acc_rcnt[d] != 0ULL) {
                any_non_empty = true;
            }
        }
        for (uint8_t d = 0; d < 8; ++d) {
            if (staged_f_set[d]) { ws.f_regs[d] = staged_f[d]; ws.set_f_init(d, true); }
            if (staged_v_set[d]) { ws.v_regs[d] = staged_v[d]; }
            if (committed_rcnt[d]) { ws.write_r(d, static_cast<uint8_t>(ScalarType::SCALAR_U64), acc_rcnt[d]); }
        }
        ws.set_zf(!any_non_empty);
        ws.state.pc = end_pc + 1u;
    }
}

} // namespace impulse::vm
