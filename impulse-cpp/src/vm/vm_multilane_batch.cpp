#include "impulse_multilane_batch.hpp"
#include "vm/vm_internal.hpp"

#include <cstring>

namespace impulse::vm {

namespace {

inline uint64_t pack_ml_word(Opcode op, uint8_t sub, uint8_t flags,
                             uint8_t dst, uint8_t s1, uint8_t s2, uint8_t s3,
                             uint16_t imm_lo, uint16_t imm_hi) noexcept {
    return static_cast<uint64_t>(static_cast<uint8_t>(op))
         | (static_cast<uint64_t>(sub & 0xFu) << 8)
         | (static_cast<uint64_t>(flags & 0xFu) << 12)
         | (static_cast<uint64_t>(s1 & 0xFu) << 16)
         | (static_cast<uint64_t>(dst & 0xFu) << 20)
         | (static_cast<uint64_t>(s3 & 0xFu) << 24)
         | (static_cast<uint64_t>(s2 & 0xFu) << 28)
         | (static_cast<uint64_t>(imm_lo) << 32)
         | (static_cast<uint64_t>(imm_hi) << 48);
}

} // namespace

impulse_vm_status_t execute_multilane_counterfactual_batch(
    const VmSnapshotView& snap,
    uint16_t rel_id,
    uint8_t walk_subop,
    const std::vector<uint64_t>& default_seeds,
    const std::vector<CounterfactualLaneSpec>& lanes,
    MultiLaneBatchResult* out_result,
    size_t scratch_bytes) {
    if (!out_result) return IMPULSE_VM_ERR_INVALID_OPERAND;
    if (rel_id >= snap.relation_count || !snap.relations) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
    if (walk_subop != 7u && walk_subop != 9u) return IMPULSE_VM_ERR_INVALID_OPERAND;

    const VmRelView& rel = snap.relations[rel_id];
    const uint64_t edge_count = rel.col_tgt_len;
    if (edge_count > UINT32_MAX) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;

    const uint32_t n_lanes = static_cast<uint32_t>(lanes.size());
    const uint32_t n_words = (n_lanes == 0u) ? 0u : ((n_lanes + 63u) / 64u);

    MultiLaneBatchResult res{};
    res.domain_id = (walk_subop == 9u) ? rel.src_dom : rel.tgt_dom;
    res.lane_count = n_lanes;
    res.word_count = n_words;
    res.baseline_mask_words.assign(n_words, 0ULL);
    res.positive_mask_words.assign(n_words, 0ULL);
    res.negative_mask_words.assign(n_words, 0ULL);

    if (n_lanes == 0u) {
        *out_result = std::move(res);
        return IMPULSE_VM_OK;
    }

    // Collect the global candidate-gated edge pool (all edges referenced by any POSITIVE lane)
    std::unordered_set<uint64_t> candidate_edges;
    for (uint32_t i = 0; i < n_lanes; ++i) {
        const uint32_t wi = i >> 6;
        const uint64_t bit = 1ULL << (i & 63u);
        switch (lanes[i].polarity) {
            case CounterfactualPolarity::BASELINE:
                res.baseline_count++;
                res.baseline_mask_words[wi] |= bit;
                break;
            case CounterfactualPolarity::POSITIVE:
                res.positive_count++;
                res.positive_mask_words[wi] |= bit;
                for (uint64_t e : lanes[i].edge_ids) {
                    if (e >= edge_count) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                    candidate_edges.insert(e);
                }
                break;
            case CounterfactualPolarity::NEGATIVE:
                res.negative_count++;
                res.negative_mask_words[wi] |= bit;
                for (uint64_t e : lanes[i].edge_ids) {
                    if (e >= edge_count) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                }
                break;
        }
    }

    const uint64_t src_card = (rel.src_dom < snap.domain_count) ? snap.domain_cards[rel.src_dom] : 0ULL;
    const uint64_t prog[2] = {
        pack_ml_word(Opcode::OP_LANE_WALK, walk_subop, 0u, /*dst=*/1u, /*s1=*/0u, /*s2=*/0u, /*s3=*/0u, rel_id, 0u),
        pack_ml_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    };

    std::vector<uint8_t> arena_buf(scratch_bytes + 128u, 0u);
    const uintptr_t raw_addr = reinterpret_cast<uintptr_t>(arena_buf.data());
    uint8_t* const aligned_arena = reinterpret_cast<uint8_t*>((raw_addr + 127u) & ~uintptr_t(127u));
    std::vector<int64_t> chunk_edge_mask(static_cast<size_t>(edge_count), 0LL);
    std::map<uint64_t, std::vector<uint64_t>> merged;

    for (uint32_t chunk = 0; chunk < n_words; ++chunk) {
        const uint32_t lane_base = chunk * 64u;
        const uint32_t k_c = std::min<uint32_t>(64u, n_lanes - lane_base);
        const uint64_t active_mask = (k_c == 64u) ? ~0ULL : ((1ULL << k_c) - 1ULL);

        // 1. Build per-edge 64-bit mask for this chunk
        std::fill(chunk_edge_mask.begin(), chunk_edge_mask.end(), static_cast<int64_t>(active_mask));

        // Clear all bits on candidate-gated edges first, then enable per POSITIVE lane
        for (uint64_t ce : candidate_edges) {
            chunk_edge_mask[static_cast<size_t>(ce)] = 0LL;
        }
        for (uint32_t b = 0; b < k_c; ++b) {
            const auto& spec = lanes[lane_base + b];
            const uint64_t bit = 1ULL << b;
            if (spec.polarity == CounterfactualPolarity::POSITIVE) {
                for (uint64_t e : spec.edge_ids) {
                    chunk_edge_mask[static_cast<size_t>(e)] |= static_cast<int64_t>(bit);
                }
            } else if (spec.polarity == CounterfactualPolarity::NEGATIVE) {
                for (uint64_t e : spec.edge_ids) {
                    chunk_edge_mask[static_cast<size_t>(e)] &= static_cast<int64_t>(~bit);
                }
            }
        }

        // 2. Build chunk multi-lane seed frontier (node -> 64-bit lane mask)
        std::map<uint64_t, uint64_t> seed_map;
        for (uint32_t b = 0; b < k_c; ++b) {
            const auto& spec = lanes[lane_base + b];
            const auto& s_nodes = spec.seed_nodes.empty() ? default_seeds : spec.seed_nodes;
            const uint64_t bit = 1ULL << b;
            for (uint64_t u : s_nodes) {
                if (u >= src_card) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                seed_map[u] |= bit;
            }
        }

        // 3. Re-initialize reusable caller-owned workspace for this chunk
        impulse_vm_workspace_t* ws = nullptr;
        impulse_vm_status_t st = impulse_workspace_init(aligned_arena, scratch_bytes, &ws);
        if (st != IMPULSE_VM_OK) return st;

        // Bind F0 = chunk multi-lane seed frontier
        const uint32_t scnt = static_cast<uint32_t>(seed_map.size());
        uint64_t* s_nodes = (scnt > 0u) ? ws->arena.alloc_array<uint64_t>(scnt, 8) : nullptr;
        uint64_t* s_masks = (scnt > 0u) ? ws->arena.alloc_array<uint64_t>(scnt, 8) : nullptr;
        if (scnt > 0u && (!s_nodes || !s_masks)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        uint32_t idx = 0u;
        for (const auto& kv : seed_map) {
            s_nodes[idx] = kv.first;
            s_masks[idx] = kv.second;
            ++idx;
        }
        const uint8_t alloc_w = (k_c <= 8u) ? 8u : ((k_c <= 16u) ? 16u : ((k_c <= 32u) ? 32u : 64u));
        if (!ws->f_regs[0].init_multi_lane(
                ws->arena, rel.src_dom, src_card, alloc_w, static_cast<uint8_t>(k_c),
                s_nodes, s_masks, scnt, ws->geometry)) {
            return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        }
        ws->set_f_init(0u, true);

        // Bind V0 = zero-copy borrow of chunk_edge_mask
        auto* em_vec = static_cast<VmVector*>(ws->arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if (!em_vec) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        new (em_vec) VmVector();
        em_vec->elem_tag = kVecTagU64;
        em_vec->length = static_cast<uint32_t>(edge_count);
        em_vec->i64_data = chunk_edge_mask.empty() ? nullptr : chunk_edge_mask.data();
        em_vec->valid_bits = nullptr; // all valid
        ws->v_regs[0] = em_vec;

        // 4. Execute native 64-lane OP_LANE_WALK
        st = execute_words_internal(prog, 2u, &snap, *ws, 1000000ULL, 0u, /*already_validated=*/true);
        if (st != IMPULSE_VM_OK) return st;

        // 5. Merge F1 chunk masks into unified multi-word result
        const VmFrontier& out_f = ws->f_regs[1];
        for (uint32_t i = 0; i < out_f.ml_count; ++i) {
            uint64_t m = out_f.ml_masks[i] & active_mask;
            if (m == 0ULL) continue;
            auto& words = merged[out_f.ml_nodes[i]];
            if (words.empty()) words.assign(n_words, 0ULL);
            words[chunk] |= m;
        }
    }

    res.nodes.reserve(merged.size());
    res.masks.reserve(merged.size() * n_words);
    for (const auto& kv : merged) {
        res.nodes.push_back(kv.first);
        res.masks.insert(res.masks.end(), kv.second.begin(), kv.second.end());
    }
    *out_result = std::move(res);
    return IMPULSE_VM_OK;
}

} // namespace impulse::vm
