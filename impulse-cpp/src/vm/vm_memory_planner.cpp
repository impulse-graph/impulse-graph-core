/**
 * @file vm_memory_planner.cpp
 * @brief Static AOT memory planner (impulse_vm_plan_memory) for ImpulseVM v0.11.0.
 *
 * Computes deterministic, sound upper bounds for caller-owned scratch_buf and
 * result_buf by performing:
 *   1. Per-register scratch-allocation vs. zero-copy tracking (F[0..15], V[0..15]).
 *   2. Per-register static domain cardinality tracking (falling back to max_dom_card
 *      whenever a register's domain cannot be statically proven).
 *   3. Control-flow (back-edge / OP_CALL / morsel) and sliding-compaction headroom
 *      accounting (compact_arena triggers at 50% remaining).
 *   4. Subop-aware OP_COLLECT result buffer sizing.
 */
#include "vm_internal.hpp"
#include "impulse_graph_internal.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>

namespace {

inline bool safe_add(size_t a, size_t b, size_t* out) noexcept {
    if (b > (std::numeric_limits<size_t>::max)() - a) return false;
    *out = a + b;
    return true;
}

inline bool safe_mul(size_t a, size_t b, size_t* out) noexcept {
    if (a != 0u && b > (std::numeric_limits<size_t>::max)() / a) return false;
    *out = a * b;
    return true;
}

inline bool safe_add_inplace(size_t& acc, size_t add) noexcept {
    size_t tmp = 0u;
    if (!safe_add(acc, add, &tmp)) return false;
    acc = tmp;
    return true;
}

inline bool dense_bytes_for(uint64_t card, size_t* out) noexcept {
    if (card > (std::numeric_limits<size_t>::max)() / 8ULL) return false;
    size_t words = (card > 0ULL) ? static_cast<size_t>((card + 63ULL) / 64ULL) : 1u;
    return safe_mul(words, sizeof(uint64_t), out);
}

inline bool f_slot_bound_for(uint64_t card, bool multi_lane, size_t* out) noexcept {
    if (card > (std::numeric_limits<size_t>::max)() / 32ULL) return false;
    const size_t c = static_cast<size_t>(card);
    if (multi_lane) {
        size_t ml = 0u;
        return safe_mul(c, 16u, &ml) && safe_add(ml, 4096u, out);
    }
    size_t dense = 0u, ids = 0u;
    if (!dense_bytes_for(card, &dense) || !safe_mul(c, sizeof(uint32_t), &ids)) return false;
    return safe_add((std::max)(dense, ids), 4096u, out);
}

inline bool v_slot_bound_for(uint64_t card, uint16_t lane_k, uint32_t emb_dim, size_t* out) noexcept {
    if (card > (std::numeric_limits<size_t>::max)() / 32ULL) return false;
    const size_t c = static_cast<size_t>(card);
    if (lane_k > 0u) {
        size_t cells = 0u, bytes = 0u;
        return safe_mul(c, static_cast<size_t>(lane_k), &cells) &&
               safe_mul(cells, 18u, &bytes) &&
               safe_add(bytes, 256u, out);
    }
    if (emb_dim > 0u) {
        size_t ptrs = 0u, elems = 0u, rows = 0u, dense = 0u, tmp = 0u;
        return safe_mul(c, sizeof(double*), &ptrs) &&
               safe_mul(c, static_cast<size_t>(emb_dim), &elems) &&
               safe_mul(elems, sizeof(double), &rows) &&
               dense_bytes_for(card, &dense) &&
               safe_add(ptrs, rows, &tmp) &&
               safe_add_inplace(tmp, dense) &&
               safe_add(tmp, 128u, out);
    }
    size_t data = 0u, dense = 0u, tmp = 0u;
    return safe_mul(c, sizeof(uint64_t), &data) &&
           dense_bytes_for(card, &dense) &&
           safe_add(data, dense, &tmp) &&
           safe_add(tmp, 128u, out);
}

} // namespace

extern "C" IMPULSE_API impulse_vm_status_t impulse_vm_plan_memory(
    const void* impb_bytes,
    size_t impb_len,
    const impulse_snapshot_t* snapshot,
    uint16_t max_dop,
    impulse_vm_memory_plan_t* out_plan
) {
    using namespace impulse::vm;
    if (!impb_bytes || !out_plan || impb_len < sizeof(impulse_impb_header_t)) {
        impulse_set_last_error("impulse_vm_plan_memory: invalid impb_bytes, impb_len, or NULL out_plan");
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }

    impulse_vm_validation_t vr = impulse_vm_validate(impb_bytes, impb_len);
    if (vr.status != IMPULSE_VM_OK) {
        impulse_set_last_error(std::string("impulse_vm_plan_memory: bytecode validation failed (") +
                               impulse_vm_status_string(vr.status) + ") at PC=" +
                               std::to_string(vr.bad_pc));
        return vr.status;
    }

    impulse_impb_header_t hdr{};
    std::memcpy(&hdr, impb_bytes, sizeof(hdr));

    const uint16_t dop = (max_dop == 0u) ? 1u : max_dop;
    const size_t ws_header = (sizeof(impulse_vm_workspace_t) + 127u) & ~size_t(127u);

    uint64_t max_dom_card = 64ULL;
    if (snapshot != nullptr) {
        for (const auto& dom : snapshot->domains) {
            if (dom.node_count > max_dom_card) {
                max_dom_card = dom.node_count;
            }
        }
    }
    if (max_dom_card > (std::numeric_limits<size_t>::max)() / 32ULL) {
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }

    auto lookup_dom_card = [&](uint16_t dom_id, bool* found) noexcept -> uint64_t {
        if (snapshot != nullptr) {
            if (dom_id < snapshot->domains.size() && snapshot->domains[dom_id].domain_id == dom_id) {
                if (found) *found = true;
                return snapshot->domains[dom_id].node_count;
            }
            for (const auto& dom : snapshot->domains) {
                if (dom.domain_id == dom_id) {
                    if (found) *found = true;
                    return dom.node_count;
                }
            }
        }
        if (found) *found = false;
        return max_dom_card;
    };

    auto lookup_rel = [&](uint16_t rel_id) noexcept -> const decltype(snapshot->relations)::value_type* {
        if (snapshot != nullptr && rel_id < snapshot->relations.size()) {
            return &snapshot->relations[rel_id];
        }
        return nullptr;
    };

    uint32_t max_emb_dim = 0u;
    if (snapshot != nullptr) {
        for (const auto& dom_attrs : snapshot->domain_attributes) {
            for (const auto& attr : dom_attrs) {
                if (attr.dimension > max_emb_dim) {
                    max_emb_dim = attr.dimension;
                }
            }
        }
    }
    auto lookup_emb_dim = [&](uint16_t dom_id, uint16_t attr_idx) noexcept -> uint32_t {
        if (snapshot != nullptr && dom_id < snapshot->domain_attributes.size()) {
            const auto& attrs = snapshot->domain_attributes[dom_id];
            if (attr_idx < attrs.size() && attrs[attr_idx].dimension > 0u) {
                return attrs[attr_idx].dimension;
            }
        }
        return max_emb_dim;
    };

    const auto* code_ptr = static_cast<const uint8_t*>(impb_bytes) + sizeof(hdr);
    const size_t n = hdr.code_word_count;

    // Per-register dataflow tracking (iterated to monotone fixpoint for loops/MOV/SWAP/SPILL/RELOAD)
    std::array<bool, 16>     f_used{};
    std::array<bool, 16>     f_scratch{};
    std::array<bool, 16>     f_multilane{};
    std::array<bool, 16>     f_dom_known{};
    std::array<uint64_t, 16> f_dom_card{};

    std::array<bool, 16>     v_used{};
    std::array<bool, 16>     v_scratch{};
    std::array<uint16_t, 16> v_lane_k{};
    std::array<uint32_t, 16> v_emb_dim{};
    std::array<bool, 16>     v_dom_known{};
    std::array<uint64_t, 16> v_dom_card{};

    constexpr size_t kTrackedSpills = kTotalSpillSlots;
    std::array<bool, kTrackedSpills>     spill_f{};
    std::array<bool, kTrackedSpills>     spill_f_scratch{};
    std::array<bool, kTrackedSpills>     spill_multilane{};
    std::array<bool, kTrackedSpills>     spill_v{};
    std::array<bool, kTrackedSpills>     spill_v_scratch{};
    std::array<uint16_t, kTrackedSpills> spill_lane_k{};
    std::array<uint32_t, kTrackedSpills> spill_emb_dim{};
    std::array<bool, kTrackedSpills>     spill_dom_known{};
    std::array<uint64_t, kTrackedSpills> spill_dom_card{};
    uint32_t max_spill_slots = 0u;

    bool has_back_edge   = false;
    bool has_call        = false;
    bool has_full16_call = false;
    bool has_morsel      = false;

    auto eff_f_card = [&](uint8_t r) noexcept -> uint64_t {
        return f_dom_known[r] ? f_dom_card[r] : max_dom_card;
    };
    auto eff_v_card = [&](uint8_t r) noexcept -> uint64_t {
        return v_dom_known[r] ? v_dom_card[r] : max_dom_card;
    };

    auto mark_f_card = [&](uint8_t dst, uint64_t card, bool known, bool& changed) noexcept {
        if (!f_used[dst]) { f_used[dst] = true; changed = true; }
        if (known) {
            if (!f_dom_known[dst]) {
                f_dom_known[dst] = true;
                f_dom_card[dst] = card;
                changed = true;
            } else if (card > f_dom_card[dst]) {
                f_dom_card[dst] = card;
                changed = true;
            }
        } else {
            if (!f_dom_known[dst] || f_dom_card[dst] < max_dom_card) {
                f_dom_known[dst] = true;
                f_dom_card[dst] = max_dom_card;
                changed = true;
            }
        }
    };

    auto mark_v_card = [&](uint8_t dst, uint64_t card, bool known, bool& changed) noexcept {
        if (!v_used[dst]) { v_used[dst] = true; changed = true; }
        if (known) {
            if (!v_dom_known[dst]) {
                v_dom_known[dst] = true;
                v_dom_card[dst] = card;
                changed = true;
            } else if (card > v_dom_card[dst]) {
                v_dom_card[dst] = card;
                changed = true;
            }
        } else {
            if (!v_dom_known[dst] || v_dom_card[dst] < max_dom_card) {
                v_dom_known[dst] = true;
                v_dom_card[dst] = max_dom_card;
                changed = true;
            }
        }
    };

    auto set_flag = [](bool& target, bool val, bool& changed) noexcept {
        if (val && !target) { target = true; changed = true; }
    };

    // Pass 1: Monotone dataflow fixpoint over bytecode (skipping FLAG_EXTENDED payloads)
    for (int iter = 0; iter < 16; ++iter) {
        bool changed = false;
        size_t morsel_end_pc = 0u;
        uint64_t morsel_out_card = max_dom_card;
        bool morsel_out_known = false;

        for (size_t pc = 0; pc < n; ) {
            uint64_t w = 0ULL;
            std::memcpy(&w, code_ptr + pc * sizeof(uint64_t), sizeof(uint64_t));
            const uint8_t  op     = IMP_OPCODE(w);
            const uint8_t  subop  = IMP_SUBOP(w);
            const uint8_t  flags  = IMP_FLAGS(w);
            const uint8_t  s1     = IMP_S1(w);
            const uint8_t  dst    = IMP_DST(w);
            const uint8_t  s3     = IMP_S3(w);
            const uint8_t  s2     = IMP_S2(w);
            const uint16_t imm_lo = IMP_IMM16_LO(w);
            const uint16_t imm_hi = IMP_IMM16_HI(w);
            const bool     ext    = (flags & FLAG_EXTENDED) != 0u;
            const bool     in_morsel = (pc < morsel_end_pc);

            switch (static_cast<Opcode>(op)) {
                case Opcode::OP_LOAD_CONST_POOL:
                    if (subop == subop::kLOAD_CONST_POOL_VEC) {
                        // Zero-copy pointer to decoded const pool vector
                        mark_v_card(dst, max_dom_card, false, changed);
                    } else if (subop == subop::kLOAD_CONST_POOL_FRONTIER) {
                        bool known = false;
                        uint64_t dc = lookup_dom_card(imm_hi, &known);
                        mark_f_card(dst, dc, known, changed);
                        set_flag(f_scratch[dst], true, changed);
                    }
                    break;

                case Opcode::OP_LOAD_PARAM:
                    if (subop == subop::kLOAD_PARAM_FRONTIER) {
                        bool known = false;
                        uint64_t dc = lookup_dom_card(imm_hi, &known);
                        mark_f_card(dst, dc, known, changed);
                        set_flag(f_scratch[dst], true, changed);
                    } else if (subop == subop::kLOAD_PARAM_VEC) {
                        // Zero-copy pointer to param vector (Option B mmap f32 / borrowed f64).
                        // Reserve scratch headroom for worst-case non-borrowed param copies.
                        mark_v_card(dst, max_dom_card, false, changed);
                        set_flag(v_scratch[dst], true, changed);
                    }
                    break;

                case Opcode::OP_MOV:
                    if (subop == subop::kMOV_F) {
                        mark_f_card(dst, eff_f_card(s1), f_dom_known[s1], changed);
                        set_flag(f_scratch[dst], f_scratch[s1], changed);
                        set_flag(f_multilane[dst], f_multilane[s1], changed);
                    } else if (subop == subop::kMOV_V) {
                        mark_v_card(dst, eff_v_card(s1), v_dom_known[s1], changed);
                        set_flag(v_scratch[dst], v_scratch[s1], changed);
                        if (v_lane_k[s1] > v_lane_k[dst]) { v_lane_k[dst] = v_lane_k[s1]; changed = true; }
                        if (v_emb_dim[s1] > v_emb_dim[dst]) { v_emb_dim[dst] = v_emb_dim[s1]; changed = true; }
                    } else if (subop == subop::kMOV_CLEAR_F) {
                        set_flag(f_used[dst], true, changed);
                    } else if (subop == subop::kMOV_CLEAR_V) {
                        set_flag(v_used[dst], true, changed);
                    }
                    break;

                case Opcode::OP_SWAP:
                    if (subop == subop::kSWAP_F) {
                        uint64_t c0 = eff_f_card(dst), c1 = eff_f_card(s1);
                        bool k0 = f_dom_known[dst], k1 = f_dom_known[s1];
                        bool sc = f_scratch[dst] || f_scratch[s1];
                        bool ml = f_multilane[dst] || f_multilane[s1];
                        mark_f_card(dst, c1, k1, changed);
                        mark_f_card(s1, c0, k0, changed);
                        set_flag(f_scratch[dst], sc, changed);
                        set_flag(f_scratch[s1], sc, changed);
                        set_flag(f_multilane[dst], ml, changed);
                        set_flag(f_multilane[s1], ml, changed);
                    } else if (subop == subop::kSWAP_V) {
                        uint64_t c0 = eff_v_card(dst), c1 = eff_v_card(s1);
                        bool k0 = v_dom_known[dst], k1 = v_dom_known[s1];
                        bool sc = v_scratch[dst] || v_scratch[s1];
                        uint16_t lk = (std::max)(v_lane_k[dst], v_lane_k[s1]);
                        mark_v_card(dst, c1, k1, changed);
                        mark_v_card(s1, c0, k0, changed);
                        set_flag(v_scratch[dst], sc, changed);
                        set_flag(v_scratch[s1], sc, changed);
                        if (lk > v_lane_k[dst]) { v_lane_k[dst] = lk; changed = true; }
                        if (lk > v_lane_k[s1]) { v_lane_k[s1] = lk; changed = true; }
                        uint32_t ed = (std::max)(v_emb_dim[dst], v_emb_dim[s1]);
                        if (ed > v_emb_dim[dst]) { v_emb_dim[dst] = ed; changed = true; }
                        if (ed > v_emb_dim[s1]) { v_emb_dim[s1] = ed; changed = true; }
                    }
                    break;

                case Opcode::OP_SPILL: {
                    uint32_t slot = imm_lo;
                    if (slot + 1u > max_spill_slots) max_spill_slots = slot + 1u;
                    if (slot < kTrackedSpills) {
                        if (subop == subop::kSPILL_F) {
                            set_flag(spill_f[slot], true, changed);
                            set_flag(spill_f_scratch[slot], f_scratch[s1], changed);
                            set_flag(spill_multilane[slot], f_multilane[s1], changed);
                            uint64_t c = eff_f_card(s1);
                            if (!spill_dom_known[slot] || c > spill_dom_card[slot]) {
                                spill_dom_known[slot] = true;
                                spill_dom_card[slot] = c;
                                changed = true;
                            }
                        } else if (subop == subop::kSPILL_V) {
                            set_flag(spill_v[slot], true, changed);
                            set_flag(spill_v_scratch[slot], v_scratch[s1], changed);
                            if (v_lane_k[s1] > spill_lane_k[slot]) {
                                spill_lane_k[slot] = v_lane_k[s1];
                                changed = true;
                            }
                            if (v_emb_dim[s1] > spill_emb_dim[slot]) {
                                spill_emb_dim[slot] = v_emb_dim[s1];
                                changed = true;
                            }
                            uint64_t c = eff_v_card(s1);
                            if (!spill_dom_known[slot] || c > spill_dom_card[slot]) {
                                spill_dom_known[slot] = true;
                                spill_dom_card[slot] = c;
                                changed = true;
                            }
                        }
                    }
                    break;
                }

                case Opcode::OP_RELOAD: {
                    uint32_t slot = imm_lo;
                    if (slot < kTrackedSpills) {
                        uint64_t sc = spill_dom_known[slot] ? spill_dom_card[slot] : max_dom_card;
                        if (subop == subop::kRELOAD_F) {
                            mark_f_card(dst, sc, spill_dom_known[slot], changed);
                            set_flag(f_scratch[dst], spill_f_scratch[slot] || !spill_f[slot], changed);
                            set_flag(f_multilane[dst], spill_multilane[slot], changed);
                        } else if (subop == subop::kRELOAD_V) {
                            mark_v_card(dst, sc, spill_dom_known[slot], changed);
                            set_flag(v_scratch[dst], spill_v_scratch[slot] || !spill_v[slot], changed);
                            if (spill_lane_k[slot] > v_lane_k[dst]) {
                                v_lane_k[dst] = spill_lane_k[slot];
                                changed = true;
                            }
                            if (spill_emb_dim[slot] > v_emb_dim[dst]) {
                                v_emb_dim[dst] = spill_emb_dim[slot];
                                changed = true;
                            }
                        }
                    } else {
                        if (subop == subop::kRELOAD_F) {
                            mark_f_card(dst, max_dom_card, false, changed);
                            set_flag(f_scratch[dst], true, changed);
                        } else if (subop == subop::kRELOAD_V) {
                            mark_v_card(dst, max_dom_card, false, changed);
                            set_flag(v_scratch[dst], true, changed);
                        }
                    }
                    break;
                }

                case Opcode::OP_JMP:
                case Opcode::OP_JCC:
                case Opcode::OP_LOOP_DECR:
                    if (IMP_IMM32_S(w) <= 0) {
                        has_back_edge = true;
                    }
                    break;

                case Opcode::OP_CALL:
                    has_call = true;
                    if (subop == 1u) has_full16_call = true;
                    break;

                case Opcode::OP_FSEED:
                    if (subop <= 2u) {
                        bool known = false;
                        uint64_t dc = lookup_dom_card(imm_hi, &known);
                        mark_f_card(dst, dc, known, changed);
                        if (subop != subop::kFSEED_EMPTY) {
                            set_flag(f_scratch[dst], true, changed);
                        }
                    } else {
                        set_flag(f_used[dst], true, changed);
                        set_flag(f_scratch[dst], true, changed);
                    }
                    break;

                case Opcode::OP_INIT_DOMAIN_SPAN: {
                    // Strictly zero-copy (kTierAllSpan)
                    bool known = false;
                    uint64_t dc = lookup_dom_card(imm_lo, &known);
                    mark_f_card(dst, dc, known, changed);
                    break;
                }

                case Opcode::OP_SET_OP: {
                    bool k = f_dom_known[s1] && f_dom_known[s2];
                    uint64_t c = (std::max)(eff_f_card(s1), eff_f_card(s2));
                    mark_f_card(dst, c, k, changed);
                    set_flag(f_scratch[dst], true, changed);
                    set_flag(f_multilane[dst], f_multilane[s1] || f_multilane[s2], changed);
                    break;
                }

                case Opcode::OP_SET_COMPLEMENT:
                    mark_f_card(dst, eff_f_card(s1), f_dom_known[s1], changed);
                    set_flag(f_scratch[dst], true, changed);
                    break;

                case Opcode::OP_SET_CONVERT:
                    if (subop == subop::kSET_CONVERT_F2V_IDS || subop == subop::kSET_CONVERT_F2B) {
                        mark_v_card(dst, eff_f_card(s1), f_dom_known[s1], changed);
                        set_flag(v_scratch[dst], true, changed);
                    } else {
                        bool known = false;
                        uint64_t dc = lookup_dom_card(imm_lo, &known);
                        mark_f_card(dst, dc, known, changed);
                        set_flag(f_scratch[dst], true, changed);
                    }
                    break;

                case Opcode::OP_WALK: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool known = false;
                    uint64_t out_c = max_dom_card;
                    if (rel != nullptr) {
                        bool is_rev = (subop == 1u || subop == 5u || subop == 6u || subop == 9u);
                        if (subop == 2u) {
                            bool k1 = false, k2 = false;
                            uint64_t c1 = lookup_dom_card(rel->src_domain_id, &k1);
                            uint64_t c2 = lookup_dom_card(rel->tgt_domain_id, &k2);
                            out_c = (std::max)(c1, c2);
                            known = k1 && k2;
                        } else {
                            out_c = lookup_dom_card(is_rev ? rel->src_domain_id : rel->tgt_domain_id, &known);
                        }
                    }
                    mark_f_card(dst, out_c, known, changed);
                    set_flag(f_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_WALK_FILTERED: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool known = false;
                    uint64_t out_c = max_dom_card;
                    if (rel != nullptr) {
                        bool is_rev = (subop >= 8u);
                        out_c = lookup_dom_card(is_rev ? rel->src_domain_id : rel->tgt_domain_id, &known);
                    }
                    mark_f_card(dst, out_c, known, changed);
                    set_flag(f_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_DEGREE:
                    if (subop == subop::kDEGREE_VEC_FWD_V || subop == subop::kDEGREE_VEC_REV_V) {
                        const auto* rel = lookup_rel(imm_lo);
                        bool known = false;
                        uint64_t out_c = max_dom_card;
                        if (rel != nullptr) {
                            uint16_t d = (subop == subop::kDEGREE_VEC_REV_V) ? rel->tgt_domain_id : rel->src_domain_id;
                            out_c = lookup_dom_card(d, &known);
                        }
                        mark_v_card(dst, out_c, known, changed);
                        set_flag(v_scratch[dst], true, changed);
                    }
                    break;

                case Opcode::OP_SPMV: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool known = false;
                    uint64_t out_c = max_dom_card;
                    if (rel != nullptr) {
                        bool is_rev = (subop == 1u || subop == 3u || subop == 10u || subop == 12u);
                        out_c = lookup_dom_card(is_rev ? rel->src_domain_id : rel->tgt_domain_id, &known);
                    }
                    mark_v_card(dst, out_c, known, changed);
                    set_flag(v_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_WALK_MORSEL: {
                    has_morsel = true;
                    morsel_end_pc = pc + static_cast<size_t>(imm_hi);
                    const auto* rel = lookup_rel(imm_lo);
                    if (rel != nullptr) {
                        bool is_rev = (subop == 1u || subop == 3u);
                        morsel_out_card = lookup_dom_card(is_rev ? rel->src_domain_id : rel->tgt_domain_id, &morsel_out_known);
                    } else {
                        morsel_out_card = max_dom_card;
                        morsel_out_known = false;
                    }
                    // Morsel-local registers V8..V11 hold up to kMorselMax items
                    for (uint8_t mr = 8u; mr <= 11u; ++mr) {
                        mark_v_card(mr, static_cast<uint64_t>(kMorselMax), true, changed);
                        set_flag(v_scratch[mr], true, changed);
                    }
                    break;
                }

                case Opcode::OP_FILTER_MORSEL:
                    has_morsel = true;
                    morsel_end_pc = pc + static_cast<size_t>(imm_hi);
                    morsel_out_card = eff_f_card(s1);
                    morsel_out_known = f_dom_known[s1];
                    mark_v_card(8u, static_cast<uint64_t>(kMorselMax), true, changed);
                    set_flag(v_scratch[8u], true, changed);
                    break;

                case Opcode::OP_MORSEL_COMMIT: {
                    bool known = morsel_out_known;
                    uint64_t dc = morsel_out_card;
                    if (imm_lo != 0xFFFFu) {
                        dc = lookup_dom_card(imm_lo, &known);
                    }
                    if (subop == 0u || subop == 1u) {
                        mark_f_card(dst, dc, known, changed);
                        set_flag(f_scratch[dst], true, changed);
                        if (subop == 1u) set_flag(f_multilane[dst], true, changed);
                    } else if ((subop >= 2u && subop <= 7u) || subop == 9u) {
                        mark_v_card(dst, dc, known, changed);
                        set_flag(v_scratch[dst], true, changed);
                    }
                    break;
                }

                case Opcode::OP_MORSEL_END:
                    morsel_end_pc = 0u;
                    break;

                case Opcode::OP_SAMPLE_NEIGHBORS: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool known = false;
                    uint64_t c = max_dom_card;
                    if (rel != nullptr) {
                        c = lookup_dom_card(rel->tgt_domain_id, &known);
                    }
                    if (subop == subop::kSAMPLE_NEIGHBORS_FRONTIER_WOR) {
                        mark_f_card(dst, c, known, changed);
                        set_flag(f_scratch[dst], true, changed);
                    } else {
                        uint64_t k = (subop == subop::kSAMPLE_NEIGHBORS_VEC_WR && imm_hi > 0u) ? static_cast<uint64_t>(imm_hi) : 1ULL;
                        uint64_t src_c = (rel != nullptr) ? lookup_dom_card(rel->src_domain_id, &known) : max_dom_card;
                        uint64_t out_len = (src_c <= (std::numeric_limits<uint64_t>::max)() / k) ? (src_c * k) : max_dom_card;
                        mark_v_card(dst, (std::max)(c, out_len), known, changed);
                        set_flag(v_scratch[dst], true, changed);
                    }
                    break;
                }

                case Opcode::OP_GRAPH_KERNEL: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool known = false;
                    uint64_t c = (rel != nullptr) ? lookup_dom_card(rel->src_domain_id, &known) : max_dom_card;
                    if (subop == 0u || subop == 1u || subop == 4u || (subop >= 5u && subop <= 11u) || (subop >= 13u && subop <= 15u)) {
                        mark_v_card(dst, c, known, changed);
                        set_flag(v_scratch[dst], true, changed);
                    } else if (subop == 2u) {
                        mark_f_card(dst, c, known, changed);
                        set_flag(f_scratch[dst], true, changed);
                    }
                    break;
                }

                case Opcode::OP_LOAD_COLUMN: {
                    // Strictly zero-copy shallow wrapper (sizeof(VmVector))
                    bool known = false;
                    uint64_t c = max_dom_card;
                    if (subop == 0u) {
                        c = lookup_dom_card(imm_lo, &known);
                    } else if (subop == 1u) {
                        const auto* rel = lookup_rel(imm_lo);
                        if (rel != nullptr) {
                            c = rel->edge_count;
                            known = true;
                        }
                    }
                    mark_v_card(dst, c, known, changed);
                    break;
                }

                case Opcode::OP_GATHER_NODE_ATTR:
                    if (subop == 0u) {
                        uint64_t c = (in_morsel && dst >= 8u) ? static_cast<uint64_t>(kMorselMax) : eff_v_card(s1);
                        bool k = (in_morsel && dst >= 8u) ? true : v_dom_known[s1];
                        mark_v_card(dst, c, k, changed);
                        set_flag(v_scratch[dst], true, changed);
                    } else if (subop == 1u) {
                        bool known = false;
                        uint64_t dc = lookup_dom_card(imm_lo, &known);
                        mark_v_card(dst, dc, known, changed);
                        set_flag(v_scratch[dst], true, changed);
                    }
                    break;

                case Opcode::OP_GATHER_EDGE_ATTR:
                    if (subop == 0u) {
                        if (in_morsel && dst >= 8u) {
                            mark_v_card(dst, static_cast<uint64_t>(kMorselMax), true, changed);
                        } else {
                            mark_v_card(dst, eff_v_card(s1), v_dom_known[s1], changed);
                        }
                        set_flag(v_scratch[dst], true, changed);
                    }
                    break;

                case Opcode::OP_GATHER_VEC:
                    if (in_morsel && dst >= 8u) {
                        mark_v_card(dst, static_cast<uint64_t>(kMorselMax), true, changed);
                    } else {
                        mark_v_card(dst, eff_v_card(s2), v_dom_known[s2], changed);
                    }
                    set_flag(v_scratch[dst], true, changed);
                    break;

                case Opcode::OP_NODE_FILTER: {
                    bool known = f_dom_known[s1];
                    uint64_t c = eff_f_card(s1);
                    if (!known) {
                        c = lookup_dom_card(imm_lo, &known);
                    }
                    mark_f_card(dst, c, known, changed);
                    set_flag(f_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_VEC_CMP:
                case Opcode::OP_VEC_3VL_OP:
                case Opcode::OP_VEC_STR_PRED:
                case Opcode::OP_VEC_MATH_ARITH:
                case Opcode::OP_VEC_MATH_EXP_LOG:
                case Opcode::OP_VEC_MATH_TRIG_HYP:
                case Opcode::OP_VEC_MATH_ACT:
                case Opcode::OP_VEC_INT_BITWISE:
                case Opcode::OP_VEC_TERNARY:
                case Opcode::OP_VEC_BLEND:
                case Opcode::OP_COALESCE:
                case Opcode::OP_VEC_DECIMAL_ALU: {
                    if (in_morsel && dst >= 8u) {
                        mark_v_card(dst, static_cast<uint64_t>(kMorselMax), true, changed);
                    } else {
                        bool known = v_dom_known[s1];
                        uint64_t c = eff_v_card(s1);
                        if (op == static_cast<uint8_t>(Opcode::OP_VEC_TERNARY) ||
                            op == static_cast<uint8_t>(Opcode::OP_VEC_BLEND)) {
                            if ((flags & FLAG_SCALAR_RHS) == 0u) {
                                known = known && v_dom_known[s2];
                                c = (std::max)(c, eff_v_card(s2));
                            }
                            const bool s3_is_vec = (op == static_cast<uint8_t>(Opcode::OP_VEC_TERNARY))
                                ? ((subop & 1u) == 0u && subop <= 6u)
                                : ((subop & 1u) == 0u);
                            if (s3_is_vec) {
                                known = known && v_dom_known[s3];
                                c = (std::max)(c, eff_v_card(s3));
                            }
                        }
                        mark_v_card(dst, c, known, changed);
                    }
                    set_flag(v_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_VEC_INIT: {
                    bool dom_mode = (subop & 8u) != 0u;
                    bool known = true;
                    uint64_t len = dom_mode ? lookup_dom_card(imm_lo, &known) : static_cast<uint64_t>(imm_lo);
                    mark_v_card(dst, len, known, changed);
                    set_flag(v_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_VEC_POINT:
                    if (subop == 1u) { // VEC_SET
                        set_flag(v_used[dst], true, changed);
                        set_flag(v_scratch[dst], true, changed);
                    } else if (subop >= 2u) { // casts
                        if (in_morsel && dst >= 8u) {
                            mark_v_card(dst, static_cast<uint64_t>(kMorselMax), true, changed);
                        } else {
                            mark_v_card(dst, eff_v_card(s1), v_dom_known[s1], changed);
                        }
                        set_flag(v_scratch[dst], true, changed);
                    }
                    break;

                case Opcode::OP_TOP_K: {
                    uint64_t c = (imm_lo > 0u) ? (std::min)(static_cast<uint64_t>(imm_lo), eff_v_card(s1)) : eff_v_card(s1);
                    mark_v_card(dst, c, true, changed);
                    set_flag(v_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_INDEX_SCAN: {
                    bool known = false;
                    uint64_t dc = lookup_dom_card(imm_lo, &known);
                    mark_f_card(dst, dc, known, changed);
                    set_flag(f_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_MAP_KEYS_TO_DENSE: {
                    if (subop == 0u || subop == 3u) {
                        bool known = false;
                        uint64_t dc = lookup_dom_card(imm_lo, &known);
                        mark_f_card(dst, dc, known, changed);
                        set_flag(f_scratch[dst], true, changed);
                    } else if (subop == 1u || subop == 4u) {
                        mark_v_card(dst, eff_v_card(s1), v_dom_known[s1], changed);
                        set_flag(v_scratch[dst], true, changed);
                    }
                    break;
                }

                case Opcode::OP_MAP_DENSE_TO_KEYS: {
                    bool known = false;
                    uint64_t dc = lookup_dom_card(imm_lo, &known);
                    mark_v_card(dst, dc, known, changed);
                    set_flag(v_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_LANE_INIT_SEEDS:
                case Opcode::OP_LANE_INIT_GROUPS: {
                    bool known = false;
                    uint64_t dc = lookup_dom_card(imm_hi, &known);
                    if (!known) dc = lookup_dom_card(imm_lo, &known);
                    mark_f_card(dst, dc, known, changed);
                    set_flag(f_scratch[dst], true, changed);
                    set_flag(f_multilane[dst], true, changed);
                    break;
                }

                case Opcode::OP_LANE_WALK: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool known = false;
                    uint64_t out_c = max_dom_card;
                    if (rel != nullptr) {
                        bool is_rev = (subop == 1u || subop == 5u || subop == 6u || subop == 9u);
                        out_c = lookup_dom_card(is_rev ? rel->src_domain_id : rel->tgt_domain_id, &known);
                    }
                    mark_f_card(dst, out_c, known, changed);
                    set_flag(f_scratch[dst], true, changed);
                    set_flag(f_multilane[dst], true, changed);
                    break;
                }

                case Opcode::OP_LANE_BITWISE: {
                    bool k = f_dom_known[s1] && f_dom_known[s2];
                    uint64_t c = (std::max)(eff_f_card(s1), eff_f_card(s2));
                    mark_f_card(dst, c, k, changed);
                    set_flag(f_scratch[dst], true, changed);
                    set_flag(f_multilane[dst], true, changed);
                    break;
                }

                case Opcode::OP_LANE_FILTER_QUORUM:
                case Opcode::OP_LANE_REDUCE_AND:
                    mark_f_card(dst, eff_f_card(s1), f_dom_known[s1], changed);
                    set_flag(f_scratch[dst], true, changed);
                    if (op == static_cast<uint8_t>(Opcode::OP_LANE_FILTER_QUORUM)) {
                        set_flag(f_multilane[dst], true, changed);
                    }
                    break;

                case Opcode::OP_LANE_REDUCE_ATTR:
                    mark_v_card(dst, eff_f_card(s1), f_dom_known[s1], changed);
                    set_flag(v_scratch[dst], true, changed);
                    break;

                case Opcode::OP_VECTOR_ANN_SEARCH: {
                    bool known = false;
                    uint64_t dc = lookup_dom_card(imm_lo, &known);
                    mark_v_card(dst, dc, known, changed);
                    set_flag(v_scratch[dst], true, changed);
                    break;
                }

                case Opcode::OP_VECTOR_RERANK:
                    if (in_morsel && dst >= 8u) {
                        mark_v_card(dst, static_cast<uint64_t>(kMorselMax), true, changed);
                    } else {
                        mark_v_card(dst, eff_v_card(s1), v_dom_known[s1], changed);
                    }
                    set_flag(v_scratch[dst], true, changed);
                    break;

                case Opcode::OP_LANE_STATE_INIT: {
                    bool known = false;
                    uint64_t dc = lookup_dom_card(imm_lo, &known);
                    uint16_t lk = (imm_hi > 0u) ? imm_hi : 64u;
                    mark_v_card(dst, dc, known, changed);
                    set_flag(v_scratch[dst], true, changed);
                    if (lk > v_lane_k[dst]) { v_lane_k[dst] = lk; changed = true; }
                    break;
                }

                case Opcode::OP_LANE_STATE_WALK: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool known = false;
                    uint64_t out_c = max_dom_card;
                    if (rel != nullptr) {
                        bool is_rev = (subop == 1u || subop == 3u || subop == 5u || subop == 7u || subop == 9u);
                        out_c = lookup_dom_card(is_rev ? rel->src_domain_id : rel->tgt_domain_id, &known);
                    }
                    uint16_t lk = (v_lane_k[s1] > 0u) ? v_lane_k[s1] : 64u;
                    mark_v_card(dst, out_c, known, changed);
                    set_flag(v_scratch[dst], true, changed);
                    if (lk > v_lane_k[dst]) { v_lane_k[dst] = lk; changed = true; }
                    break;
                }

                case Opcode::OP_LANE_STATE_OP: {
                    if (subop == 3u || subop == 4u) {
                        mark_f_card(dst, eff_v_card(s1), v_dom_known[s1], changed);
                        set_flag(f_scratch[dst], true, changed);
                        if (subop == 3u) set_flag(f_multilane[dst], true, changed);
                    } else {
                        uint16_t lk = (v_lane_k[s1] > 0u) ? v_lane_k[s1] : 64u;
                        mark_v_card(dst, eff_v_card(s1), v_dom_known[s1], changed);
                        set_flag(v_scratch[dst], true, changed);
                        if (lk > v_lane_k[dst]) { v_lane_k[dst] = lk; changed = true; }
                    }
                    break;
                }

                case Opcode::OP_LANE_STATE_REDUCE:
                    mark_v_card(dst, eff_v_card(s1), v_dom_known[s1], changed);
                    set_flag(v_scratch[dst], true, changed);
                    break;

                case Opcode::OP_VECTOR_POOL: {
                    bool known = false;
                    uint64_t c = (subop == 3u) ? eff_v_card(s1) : lookup_dom_card(imm_lo, &known);
                    if (subop == 3u) known = v_dom_known[s1];
                    uint32_t edim = (subop == 3u) ? v_emb_dim[s1] : lookup_emb_dim(imm_lo, imm_hi);
                    mark_v_card(dst, c, known, changed);
                    set_flag(v_scratch[dst], true, changed);
                    if (edim > v_emb_dim[dst]) { v_emb_dim[dst] = edim; changed = true; }
                    break;
                }

                default:
                    break;
            }
            pc += ext ? 2u : 1u;
        }
        if (!changed) break;
    }

    // Pass 2: Compute transient peaks, straight-line non-rewound sum, param arena bytes,
    //         output arena bytes, and subop-aware max_result bytes.
    size_t single_inst_peak         = 0u;
    size_t straight_non_rewound_sum = 0u;
    size_t max_rewound_transient    = 0u;
    size_t param_arena_bytes        = 0u;
    size_t output_arena_live_bytes  = 0u;
    size_t max_result               = 0u;
    bool   any_collect              = false;

    {
        size_t morsel_end_pc = 0u;
        uint64_t morsel_out_card = max_dom_card;

        for (size_t pc = 0; pc < n; ) {
            uint64_t w = 0ULL;
            std::memcpy(&w, code_ptr + pc * sizeof(uint64_t), sizeof(uint64_t));
            const uint8_t  op     = IMP_OPCODE(w);
            const uint8_t  subop  = IMP_SUBOP(w);
            const uint8_t  flags  = IMP_FLAGS(w);
            const uint8_t  s1     = IMP_S1(w);
            const uint8_t  dst    = IMP_DST(w);
            const uint8_t  s3     = IMP_S3(w);
            const uint16_t imm_lo = IMP_IMM16_LO(w);
            const uint16_t imm_hi = IMP_IMM16_HI(w);
            const bool     ext    = (flags & FLAG_EXTENDED) != 0u;
            const bool     in_morsel = (pc < morsel_end_pc);

            size_t inst_persist = 0u;
            size_t inst_rewound = 0u;
            size_t inst_non_rewound_tmp = 0u;

            switch (static_cast<Opcode>(op)) {
                case Opcode::OP_LOAD_COLUMN:
                    inst_persist = sizeof(VmVector) + 64u;
                    break;

                case Opcode::OP_LOAD_CONST_POOL:
                    if (subop == 1u) {
                        if (!f_slot_bound_for(eff_f_card(dst), false, &inst_persist)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    }
                    break;

                case Opcode::OP_LOAD_PARAM:
                    if (subop == subop::kLOAD_PARAM_FRONTIER) {
                        uint64_t dc = lookup_dom_card(imm_hi, nullptr);
                        size_t fb = 0u, pb = 0u;
                        if (!f_slot_bound_for(dc, false, &fb) || !safe_mul(static_cast<size_t>(dc), 8u, &pb)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                        if (!safe_add_inplace(param_arena_bytes, pb + 128u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        inst_persist = fb;
                    } else if (subop == subop::kLOAD_PARAM_VEC) {
                        size_t vb = 0u;
                        if (!v_slot_bound_for(max_dom_card, 0u, 0u, &vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        if (!safe_add_inplace(param_arena_bytes, vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        inst_persist = sizeof(VmVector) + 64u;
                    }
                    break;

                case Opcode::OP_FSEED:
                    if (subop != subop::kFSEED_EMPTY) {
                        size_t fb = 0u;
                        if (!f_slot_bound_for(eff_f_card(dst), false, &fb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        inst_persist = fb;
                        inst_non_rewound_tmp = fb;
                    }
                    break;

                case Opcode::OP_SET_OP:
                case Opcode::OP_SET_COMPLEMENT: {
                    size_t fb = 0u, mat = 0u;
                    uint64_t c = eff_f_card(dst);
                    if (!f_slot_bound_for(c, f_multilane[dst], &fb) || !safe_mul(static_cast<size_t>(c), 8u, &mat)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    inst_persist = fb;
                    inst_non_rewound_tmp = mat;
                    break;
                }

                case Opcode::OP_SET_CONVERT:
                    if (subop == subop::kSET_CONVERT_F2V_IDS || subop == subop::kSET_CONVERT_F2B) {
                        size_t vb = 0u, mat = 0u;
                        uint64_t c = eff_v_card(dst);
                        if (!v_slot_bound_for(c, 0u, 0u, &vb) || !safe_mul(static_cast<size_t>(c), 4u, &mat)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                        inst_persist = vb;
                        inst_non_rewound_tmp = mat;
                    } else {
                        size_t fb = 0u;
                        if (!f_slot_bound_for(eff_f_card(dst), false, &fb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        inst_persist = fb;
                    }
                    break;

                case Opcode::OP_WALK:
                case Opcode::OP_WALK_FILTERED: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool is_rev = (op == static_cast<uint8_t>(Opcode::OP_WALK))
                        ? (subop == 1u || subop == 5u || subop == 6u || subop == 9u)
                        : (subop >= 8u);
                    uint64_t in_c  = (rel != nullptr) ? lookup_dom_card(is_rev ? rel->tgt_domain_id : rel->src_domain_id, nullptr) : max_dom_card;
                    uint64_t out_c = eff_f_card(dst);
                    size_t fb = 0u, in_mat = 0u, out_tmp = 0u, out_dense = 0u;
                    if (!f_slot_bound_for(out_c, false, &fb) ||
                        !safe_mul(static_cast<size_t>(in_c), 4u, &in_mat) ||
                        !safe_mul(static_cast<size_t>(out_c), 8u, &out_tmp) ||
                        !dense_bytes_for(out_c, &out_dense)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    inst_persist = fb;
                    if (!safe_add_inplace(inst_non_rewound_tmp, in_mat) ||
                        !safe_add_inplace(inst_non_rewound_tmp, out_tmp) ||
                        !safe_add_inplace(inst_non_rewound_tmp, out_dense) ||
                        !safe_add_inplace(inst_non_rewound_tmp, 256u)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    break;
                }

                case Opcode::OP_DEGREE:
                    if (subop == subop::kDEGREE_VEC_FWD_V || subop == subop::kDEGREE_VEC_REV_V) {
                        size_t vb = 0u;
                        if (!v_slot_bound_for(eff_v_card(dst), 0u, 0u, &vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        inst_persist = vb;
                    }
                    break;

                case Opcode::OP_SPMV: {
                    const auto* rel = lookup_rel(imm_lo);
                    bool is_rev = (subop == 1u || subop == 3u || subop == 10u || subop == 12u);
                    uint64_t in_c  = (rel != nullptr) ? lookup_dom_card(is_rev ? rel->tgt_domain_id : rel->src_domain_id, nullptr) : max_dom_card;
                    uint64_t out_c = eff_v_card(dst);
                    size_t vb = 0u, out_dense = 0u, in_mat = 0u;
                    if (!v_slot_bound_for(out_c, 0u, 0u, &vb) ||
                        !dense_bytes_for(out_c, &out_dense) ||
                        !safe_mul(static_cast<size_t>(in_c), 4u, &in_mat)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    inst_persist = vb;

                    // OP_SPMV rewinds ws.arena.pos = tmp_arena_mark after finishing transient work
                    size_t spmv_tmp = static_cast<size_t>(dop) * 32768u;
                    if (subop >= 9u && subop <= 12u) {
                        // Fixpoint scratch: F_cur(4B) + F_next(4B) + src_ids(4B) + delta_val(8B) + in_next(1b)
                        size_t fp_a = 0u, fp_tot = 0u;
                        if (!safe_mul(static_cast<size_t>(out_c), 20u, &fp_a) ||
                            !safe_add(fp_a, out_dense, &fp_tot) ||
                            !safe_add(fp_tot, 256u, &fp_tot)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                        spmv_tmp = (std::max)(spmv_tmp, fp_tot);
                    } else if (subop >= 13u && subop <= 15u) {
                        // 1-pass DAG sweep: src_ids(4B if AllSpan) + active(1b) bitset
                        size_t dag_tot = 0u;
                        if (!safe_add(in_mat, out_dense, &dag_tot) ||
                            !safe_add(dag_tot, 256u, &dag_tot)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                        spmv_tmp = (std::max)(spmv_tmp, dag_tot);
                    } else {
                        // Standard SpMV: src_ids(4B) + optional rhs_snap(9B)
                        size_t rhs_snap = 0u, std_tot = 0u;
                        if (!safe_mul(static_cast<size_t>(in_c), 9u, &rhs_snap) ||
                            !safe_add(in_mat, rhs_snap, &std_tot) ||
                            !safe_add(std_tot, 256u, &std_tot)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                        spmv_tmp = (std::max)(spmv_tmp, std_tot);
                    }
                    inst_rewound = spmv_tmp;
                    break;
                }

                case Opcode::OP_WALK_MORSEL: {
                    morsel_end_pc = pc + static_cast<size_t>(imm_hi);
                    const auto* rel = lookup_rel(imm_lo);
                    bool is_coo = (subop == 2u || subop == 3u);
                    bool is_rev = (subop == 1u || subop == 3u);
                    uint64_t in_c = (rel != nullptr) ? lookup_dom_card(is_rev ? rel->tgt_domain_id : rel->src_domain_id, nullptr) : max_dom_card;
                    morsel_out_card = (rel != nullptr) ? lookup_dom_card(is_rev ? rel->src_domain_id : rel->tgt_domain_id, nullptr) : max_dom_card;

                    size_t tmp = static_cast<size_t>(dop) * 32768u;
                    size_t in_buf = 0u;
                    if (!safe_mul(static_cast<size_t>(in_c), 8u, &in_buf) || !safe_add_inplace(tmp, in_buf)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    if ((is_coo || is_rev) && rel != nullptr) {
                        size_t items_bytes = 0u;
                        if (!safe_mul(static_cast<size_t>(rel->edge_count), 32u, &items_bytes) ||
                            !safe_add_inplace(tmp, items_bytes)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    }
                    inst_non_rewound_tmp = tmp;
                    break;
                }

                case Opcode::OP_FILTER_MORSEL:
                    morsel_end_pc = pc + static_cast<size_t>(imm_hi);
                    morsel_out_card = eff_f_card(s1);
                    inst_non_rewound_tmp = static_cast<size_t>(dop) * 32768u;
                    break;

                case Opcode::OP_MORSEL_COMMIT: {
                    uint64_t dc = (imm_lo != 0xFFFFu) ? lookup_dom_card(imm_lo, nullptr) : morsel_out_card;
                    size_t acc = 0u, dense = 0u;
                    if (!safe_mul(static_cast<size_t>(dc), 9u, &acc) || !dense_bytes_for(dc, &dense)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    inst_non_rewound_tmp = static_cast<size_t>(dop) * 32768u;
                    if (!safe_add_inplace(inst_non_rewound_tmp, acc) || !safe_add_inplace(inst_non_rewound_tmp, dense)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    if (subop == 0u || subop == 1u) {
                        if (!f_slot_bound_for(dc, subop == 1u, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    } else if ((subop >= 2u && subop <= 7u) || subop == 9u) {
                        if (!v_slot_bound_for(dc, 0u, 0u, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    break;
                }

                case Opcode::OP_MORSEL_END:
                    morsel_end_pc = 0u;
                    break;

                case Opcode::OP_GRAPH_KERNEL: {
                    const auto* rel = lookup_rel(imm_lo);
                    uint64_t c = (rel != nullptr) ? lookup_dom_card(rel->src_domain_id, nullptr) : max_dom_card;
                    const size_t e_cnt = (rel != nullptr) ? static_cast<size_t>(rel->edge_count) : 0u;
                    if (subop >= 5u && subop <= 15u) {
                        if (subop != 12u && !v_slot_bound_for(c, 0u, 0u, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        // Fixed O(V) scratch (<= 32 * V B); subop 11 (LPA) also allocates 4 * max_deg <= 4 * E for multigraphs
                        size_t p0_tmp = 0u;
                        if (!safe_mul(static_cast<size_t>(c) + 64u, 32u, &p0_tmp)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        if (subop == 11u && e_cnt > 0u) {
                            size_t lpa_nbr = 0u;
                            if (!safe_mul(e_cnt, 4u, &lpa_nbr) || !safe_add_inplace(p0_tmp, lpa_nbr)) {
                                return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                            }
                        }
                        inst_rewound = p0_tmp;
                        break;
                    }
                    if (subop == 0u || subop == 1u || subop == 4u) {
                        if (!v_slot_bound_for(c, 0u, 0u, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    } else if (subop == 2u) {
                        if (!f_slot_bound_for(c, false, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    if (subop == 0u) {
                        // Afforest CC uses strictly 4 * V bytes of rewound parent[] scratch
                        if (!safe_mul(static_cast<size_t>(c) + 16u, 4u, &inst_rewound)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                        break;
                    }
                    // Undirected symmetric adjacency buffer (8 * E + 4 * (V + 1)) + per-subop transient arrays
                    size_t sym_off = 0u, sym_adj = 0u, tmp_total = 0u;
                    if (!safe_mul(static_cast<size_t>(c) + 1u, 4u, &sym_off)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    if (!safe_mul(e_cnt, 8u, &sym_adj)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    if (!safe_add(sym_off, sym_adj, &tmp_total)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    if (subop == 1u) {
                        // kcore_nums: cur/adj_len/deg/core/removed/bin/pos/vert <= 36 * V + 64 B
                        size_t extra = 0u;
                        if (!safe_mul(static_cast<size_t>(c) + 16u, 36u, &extra) ||
                            !safe_add_inplace(tmp_total, extra)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    } else if (subop == 2u) {
                        // kcore_frontier: cur/adj_len/deg/queue/removed/surv <= 28 * V + 64 B
                        size_t extra = 0u;
                        if (!safe_mul(static_cast<size_t>(c) + 16u, 28u, &extra) ||
                            !safe_add_inplace(tmp_total, extra)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    } else if (subop == 3u || subop == 4u) {
                        // tri_count: cur/adj_len/tri_u + dop * bitset <= 24 * V + 64 + dop * ceil(V/8)
                        size_t tri_a = 0u, tri_b = 0u;
                        if (!safe_mul(static_cast<size_t>(c) + 16u, 24u, &tri_a) ||
                            !safe_mul(static_cast<size_t>(dop), (static_cast<size_t>(c) + 7u) / 8u, &tri_b) ||
                            !safe_add_inplace(tmp_total, tri_a) ||
                            !safe_add_inplace(tmp_total, tri_b)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    }
                    inst_rewound = tmp_total;
                    break;
                }

                case Opcode::OP_GATHER_NODE_ATTR:
                case Opcode::OP_GATHER_EDGE_ATTR:
                case Opcode::OP_GATHER_VEC: {
                    if (op == static_cast<uint8_t>(Opcode::OP_GATHER_NODE_ATTR) && subop == 2u) break;
                    if (op == static_cast<uint8_t>(Opcode::OP_GATHER_EDGE_ATTR) && subop != 0u) break;
                    uint64_t c = (in_morsel && dst >= 8u) ? static_cast<uint64_t>(kMorselMax) : eff_v_card(dst);
                    size_t vb = 0u, idx_tmp = 0u;
                    if (!v_slot_bound_for(c, 0u, 0u, &vb) || !safe_mul(static_cast<size_t>(c), 5u, &idx_tmp)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    inst_persist = vb;
                    inst_non_rewound_tmp = idx_tmp + 256u;
                    break;
                }

                case Opcode::OP_NODE_FILTER: {
                    uint64_t c = eff_f_card(dst);
                    size_t fb = 0u, mat = 0u;
                    if (!f_slot_bound_for(c, false, &fb) || !safe_mul(static_cast<size_t>(c), 4u, &mat)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    inst_persist = fb;
                    inst_non_rewound_tmp = mat;
                    break;
                }

                case Opcode::OP_VEC_CMP:
                case Opcode::OP_VEC_3VL_OP:
                case Opcode::OP_VEC_STR_PRED:
                case Opcode::OP_VEC_MATH_ARITH:
                case Opcode::OP_VEC_MATH_EXP_LOG:
                case Opcode::OP_VEC_MATH_TRIG_HYP:
                case Opcode::OP_VEC_MATH_ACT:
                case Opcode::OP_VEC_INT_BITWISE:
                case Opcode::OP_VEC_TERNARY:
                case Opcode::OP_VEC_BLEND:
                case Opcode::OP_COALESCE:
                case Opcode::OP_VEC_DECIMAL_ALU:
                case Opcode::OP_VEC_INIT:
                case Opcode::OP_TOP_K:
                case Opcode::OP_MAP_DENSE_TO_KEYS:
                case Opcode::OP_LANE_REDUCE_ATTR:
                case Opcode::OP_VECTOR_ANN_SEARCH:
                case Opcode::OP_VECTOR_RERANK:
                case Opcode::OP_LANE_STATE_REDUCE: {
                    uint64_t c = (in_morsel && dst >= 8u) ? static_cast<uint64_t>(kMorselMax) : eff_v_card(dst);
                    if (!v_slot_bound_for(c, 0u, 0u, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    break;
                }

                case Opcode::OP_VECTOR_POOL: {
                    if (!v_slot_bound_for(eff_v_card(dst), 0u, v_emb_dim[dst], &inst_persist)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    break;
                }

                case Opcode::OP_VEC_POINT:
                    if (subop >= 1u) {
                        uint64_t c = (in_morsel && dst >= 8u) ? static_cast<uint64_t>(kMorselMax) : eff_v_card(dst);
                        if (!v_slot_bound_for(c, 0u, 0u, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    break;

                case Opcode::OP_MAP_KEYS_TO_DENSE:
                    if (subop == 0u || subop == 3u) {
                        if (!f_slot_bound_for(eff_f_card(dst), false, &inst_persist)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    } else if (subop == 1u || subop == 4u) {
                        if (!v_slot_bound_for(eff_v_card(dst), 0u, 0u, &inst_persist)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    }
                    break;

                case Opcode::OP_INDEX_SCAN:
                case Opcode::OP_LANE_INIT_SEEDS:
                case Opcode::OP_LANE_INIT_GROUPS:
                case Opcode::OP_LANE_WALK:
                case Opcode::OP_LANE_BITWISE:
                case Opcode::OP_LANE_FILTER_QUORUM:
                case Opcode::OP_LANE_REDUCE_AND:
                    if (!f_slot_bound_for(eff_f_card(dst), f_multilane[dst], &inst_persist)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    break;

                case Opcode::OP_LANE_STATE_INIT:
                case Opcode::OP_LANE_STATE_WALK:
                    if (!v_slot_bound_for(eff_v_card(dst), v_lane_k[dst], 0u, &inst_persist)) {
                        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    break;

                case Opcode::OP_LANE_STATE_OP:
                    if (subop == 3u || subop == 4u) {
                        if (!f_slot_bound_for(eff_f_card(dst), f_multilane[dst], &inst_persist)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    } else {
                        if (!v_slot_bound_for(eff_v_card(dst), v_lane_k[dst], 0u, &inst_persist)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    }
                    break;

                case Opcode::OP_SAMPLE_NEIGHBORS:
                    if (subop == subop::kSAMPLE_NEIGHBORS_FRONTIER_WOR) {
                        if (!f_slot_bound_for(eff_f_card(dst), false, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    } else {
                        if (!v_slot_bound_for(eff_v_card(dst), 0u, 0u, &inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    }
                    break;

                case Opcode::OP_COLLECT: {
                    any_collect = true;
                    if (subop == subop::kCOLLECT_SCALAR) {
                        // 8B slot header + 8B valid_bits + 8B scalar payload -> 128B aligned
                        if (!safe_add_inplace(max_result, 128u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        inst_persist = 256u;
                        if (!safe_add_inplace(output_arena_live_bytes, 256u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    } else if (subop == subop::kCOLLECT_FRONTIER_BITSET) {
                        uint64_t c = eff_f_card(s1);
                        size_t dense = 0u, mat = 0u, res = 0u;
                        if (!dense_bytes_for(c, &dense) ||
                            !safe_mul(dense, 2u, &res) ||
                            !safe_add_inplace(res, 128u) ||
                            !safe_mul(static_cast<size_t>(c), 4u, &mat)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                        if (!safe_add_inplace(max_result, res)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        inst_persist = res + 128u;
                        inst_non_rewound_tmp = mat;
                        if (!safe_add_inplace(output_arena_live_bytes, inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    } else if (subop == subop::kCOLLECT_FRONTIER_IDS) {
                        uint64_t c = eff_f_card(s1);
                        size_t vb = 0u, mat = 0u;
                        if (!v_slot_bound_for(c, 0u, 0u, &vb) || !safe_mul(static_cast<size_t>(c), 4u, &mat)) {
                            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                        if (!safe_add_inplace(max_result, vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        inst_persist = vb;
                        inst_non_rewound_tmp = mat;
                        if (!safe_add_inplace(output_arena_live_bytes, vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    } else {
                        // kCOLLECT_VEC (2) / kCOLLECT_TABLE_COL (4)
                        const bool masked = (flags & FLAG_MASKED_S3) != 0u;
                        uint64_t c = masked ? eff_f_card(s3) : eff_v_card(s1);
                        size_t vb = 0u;
                        if (!v_slot_bound_for(c, v_lane_k[s1], v_emb_dim[s1], &vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        if (!safe_add_inplace(max_result, vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        if (masked) {
                            size_t mat = 0u;
                            if (!safe_mul(static_cast<size_t>(c), 4u, &mat)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                            inst_persist = vb;
                            inst_non_rewound_tmp = mat;
                            if (!safe_add_inplace(output_arena_live_bytes, vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        } else {
                            // Unmasked collect shallow-copies the VmVector header
                            inst_persist = sizeof(VmVector) + 64u;
                            if (!safe_add_inplace(output_arena_live_bytes, inst_persist)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        }
                    }
                    break;
                }

                default:
                    break;
            }

            size_t inst_peak = 0u;
            if (!safe_add(inst_persist, inst_non_rewound_tmp, &inst_peak) ||
                !safe_add_inplace(inst_peak, inst_rewound)) {
                return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            }
            if (inst_peak > single_inst_peak) {
                single_inst_peak = inst_peak;
            }
            if (inst_rewound > max_rewound_transient) {
                max_rewound_transient = inst_rewound;
            }
            if (!in_morsel) {
                if (!safe_add_inplace(straight_non_rewound_sum, inst_persist) ||
                    !safe_add_inplace(straight_non_rewound_sum, inst_non_rewound_tmp)) {
                    return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                }
            }

            pc += ext ? 2u : 1u;
        }
    }

    if (any_collect) {
        if (!safe_add_inplace(max_result, 64u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }

    // Compute live working set (registers + spills + collected outputs)
    size_t live_bytes = 0u;
    size_t spill_live_bytes = 0u;
    bool any_multilane = false;
    uint16_t max_lane_k = 0u;
    uint32_t max_prog_emb_dim = 0u;
    for (uint8_t r = 0u; r < 16u; ++r) {
        if (f_multilane[r]) any_multilane = true;
        if (v_lane_k[r] > max_lane_k) max_lane_k = v_lane_k[r];
        if (v_emb_dim[r] > max_prog_emb_dim) max_prog_emb_dim = v_emb_dim[r];
    }
    const uint32_t tracked_lim = (std::min)(max_spill_slots, static_cast<uint32_t>(kTrackedSpills));
    for (uint32_t s = 0u; s < tracked_lim; ++s) {
        if (spill_multilane[s]) any_multilane = true;
        if (spill_lane_k[s] > max_lane_k) max_lane_k = spill_lane_k[s];
        if (spill_emb_dim[s] > max_prog_emb_dim) max_prog_emb_dim = spill_emb_dim[s];
    }

    if (has_call) {
        // Conservative fallback when OP_CALL sliding/full16 frames are present:
        // account for 16 active regs + up to kMaxCallDepth saved register frames + spills.
        const size_t saved_per_frame = has_full16_call ? 16u : 8u;
        const size_t total_reg_slots = 16u + static_cast<size_t>(kMaxCallDepth) * saved_per_frame;
        size_t f_max = 0u, v_max = 0u, f_tot = 0u, v_tot = 0u, spill_bound = 0u;
        if (!f_slot_bound_for(max_dom_card, any_multilane, &f_max) ||
            !v_slot_bound_for(max_dom_card, max_lane_k, max_prog_emb_dim, &v_max) ||
            !safe_mul(total_reg_slots, f_max, &f_tot) ||
            !safe_mul(total_reg_slots, v_max, &v_tot) ||
            !safe_mul(static_cast<size_t>(max_spill_slots), (std::max)(f_max, v_max), &spill_bound) ||
            !safe_add_inplace(live_bytes, f_tot) ||
            !safe_add_inplace(live_bytes, v_tot) ||
            !safe_add_inplace(live_bytes, spill_bound) ||
            !safe_add_inplace(live_bytes, output_arena_live_bytes)) {
            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        }
        spill_live_bytes = spill_bound;
    } else {
        for (uint8_t r = 0u; r < 16u; ++r) {
            if (f_scratch[r]) {
                size_t fb = 0u;
                if (!f_slot_bound_for(eff_f_card(r), f_multilane[r], &fb) ||
                    !safe_add_inplace(live_bytes, fb)) {
                    return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                }
            } else if (f_used[r]) {
                if (!safe_add_inplace(live_bytes, 128u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            }
            if (v_scratch[r]) {
                size_t vb = 0u;
                if (!v_slot_bound_for(eff_v_card(r), v_lane_k[r], v_emb_dim[r], &vb) ||
                    !safe_add_inplace(live_bytes, vb)) {
                    return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                }
            } else if (v_used[r]) {
                if (!safe_add_inplace(live_bytes, sizeof(VmVector) + 64u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            }
        }
        const uint32_t lim = tracked_lim;
        for (uint32_t s = 0u; s < lim; ++s) {
            if (!spill_f[s] && !spill_v[s]) continue;
            uint64_t sc = spill_dom_known[s] ? spill_dom_card[s] : max_dom_card;
            size_t sb = 0u;
            if (spill_f[s]) {
                size_t fb = 0u;
                if (!f_slot_bound_for(sc, spill_multilane[s], &fb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                sb = (std::max)(sb, fb);
            }
            if (spill_v[s]) {
                size_t vb = 0u;
                if (!v_slot_bound_for(sc, spill_lane_k[s], spill_emb_dim[s], &vb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                sb = (std::max)(sb, vb);
            }
            if (!safe_add_inplace(spill_live_bytes, sb)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        }
        if (max_spill_slots > kTrackedSpills) {
            size_t f_max = 0u, v_max = 0u, extra = 0u;
            if (!f_slot_bound_for(max_dom_card, any_multilane, &f_max) ||
                !v_slot_bound_for(max_dom_card, max_lane_k, max_prog_emb_dim, &v_max) ||
                !safe_mul(static_cast<size_t>(max_spill_slots - kTrackedSpills), (std::max)(f_max, v_max), &extra) ||
                !safe_add_inplace(spill_live_bytes, extra)) {
                return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            }
        }
        if (!safe_add_inplace(live_bytes, spill_live_bytes) ||
            !safe_add_inplace(live_bytes, output_arena_live_bytes)) {
            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        }
    }

    // Compaction-safe bound: compact_arena() triggers at pos > (A + L)/2, so A >= L + 2*T
    // guarantees every instruction completes without BUFFER_OVERFLOW even across infinite loops.
    size_t two_peak = 0u, exec_compact = 0u;
    if (!safe_mul(single_inst_peak, 2u, &two_peak) ||
        !safe_add(live_bytes, two_peak, &exec_compact) ||
        !safe_add_inplace(exec_compact, 65536u)) {
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }

    size_t exec_arena = exec_compact;
    if (!has_back_edge && !has_call && !has_morsel) {
        // Straight-line no-compaction bound: every instruction runs at most once.
        size_t exec_straight = 0u;
        if (safe_add(straight_non_rewound_sum, max_rewound_transient, &exec_straight) &&
            safe_add_inplace(exec_straight, spill_live_bytes) &&
            safe_add_inplace(exec_straight, 65536u)) {
            exec_arena = (std::min)(exec_compact, exec_straight);
        }
    }

    size_t morsel_tls = has_morsel ? (static_cast<size_t>(dop) * 136192u) : 0u;
    size_t code_bytes = 0u, cp_bytes = 0u, prog_bytes = 0u;
    size_t min_scratch = 0u, guaranteed = 0u;
    if (!safe_mul(n, sizeof(uint64_t), &code_bytes) ||
        !safe_mul(static_cast<size_t>(hdr.const_pool_bytes), 2u, &cp_bytes) ||
        !safe_add(code_bytes, cp_bytes, &prog_bytes) ||
        !safe_add_inplace(prog_bytes, 256u) ||
        !safe_add_inplace(prog_bytes, param_arena_bytes) ||
        !safe_add(ws_header, morsel_tls, &min_scratch) ||
        !safe_add_inplace(min_scratch, prog_bytes) ||
        !safe_add_inplace(min_scratch, 65536u) ||
        !safe_add(ws_header, morsel_tls, &guaranteed) ||
        !safe_add_inplace(guaranteed, prog_bytes) ||
        !safe_add_inplace(guaranteed, exec_arena) ||
        min_scratch > (std::numeric_limits<size_t>::max)() - 127u ||
        guaranteed > (std::numeric_limits<size_t>::max)() - 127u ||
        max_result > (std::numeric_limits<size_t>::max)() - 63u) {
        impulse_set_last_error("impulse_vm_plan_memory: memory plan size overflow");
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }
    if (guaranteed < min_scratch) {
        guaranteed = min_scratch;
    }

    out_plan->min_scratch_bytes        = (min_scratch + 127u) & ~size_t(127u);
    out_plan->guaranteed_scratch_bytes = (guaranteed + 127u) & ~size_t(127u);
    out_plan->max_result_bytes         = (max_result + 63u) & ~size_t(63u);
    impulse_clear_last_error_fast();
    return IMPULSE_VM_OK;
}
