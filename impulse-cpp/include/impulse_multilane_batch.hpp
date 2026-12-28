#ifndef IMPULSE_MULTILANE_BATCH_HPP
#define IMPULSE_MULTILANE_BATCH_HPP

#include "impulse_vm.h"
#include "vm/impulse_vm_isa.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

namespace impulse::vm {

enum class CounterfactualPolarity : uint8_t {
    BASELINE = 0u,
    NEGATIVE = 1u, // Subtractive / outage: edge_ids are removed in this lane
    POSITIVE = 2u, // Additive / hypothesis: edge_ids are enabled from the candidate-gated pool
};

struct CounterfactualLaneSpec {
    CounterfactualPolarity polarity = CounterfactualPolarity::BASELINE;
    std::vector<uint64_t> seed_nodes;
    std::vector<uint64_t> edge_ids;
    std::string label;
};

struct MultiLaneBatchResult {
    uint16_t domain_id = 0u;
    uint32_t lane_count = 0u;
    uint32_t word_count = 0u;
    uint32_t baseline_count = 0u;
    uint32_t positive_count = 0u;
    uint32_t negative_count = 0u;
    std::vector<uint64_t> baseline_mask_words;
    std::vector<uint64_t> positive_mask_words;
    std::vector<uint64_t> negative_mask_words;
    std::vector<uint64_t> nodes; // sorted unique reached nodes
    std::vector<uint64_t> masks; // flat [nodes.size() * word_count]

    const uint64_t* lane_words_for(uint64_t node_id) const noexcept {
        auto it = std::lower_bound(nodes.begin(), nodes.end(), node_id);
        if (it == nodes.end() || *it != node_id) return nullptr;
        size_t idx = static_cast<size_t>(it - nodes.begin());
        return masks.data() + idx * word_count;
    }

    bool is_reached_in_lane(uint64_t node_id, uint32_t lane_idx) const noexcept {
        if (lane_idx >= lane_count) return false;
        const uint64_t* w = lane_words_for(node_id);
        if (!w) return false;
        return ((w[lane_idx >> 6] >> (lane_idx & 63u)) & 1ULL) != 0ULL;
    }

    std::vector<uint64_t> reached_nodes_for_lane(uint32_t lane_idx) const {
        std::vector<uint64_t> out;
        if (lane_idx >= lane_count) return out;
        const uint32_t wi = lane_idx >> 6;
        const uint64_t bit = 1ULL << (lane_idx & 63u);
        for (size_t i = 0; i < nodes.size(); ++i) {
            if ((masks[i * word_count + wi] & bit) != 0ULL) {
                out.push_back(nodes[i]);
            }
        }
        return out;
    }

    uint32_t total_count_for(uint64_t node_id) const noexcept {
        const uint64_t* w = lane_words_for(node_id);
        if (!w) return 0u;
        uint32_t total = 0u;
        for (uint32_t wi = 0; wi < word_count; ++wi) {
            total += static_cast<uint32_t>(std::popcount(w[wi]));
        }
        return total;
    }

    uint32_t positive_count_for(uint64_t node_id) const noexcept {
        const uint64_t* w = lane_words_for(node_id);
        if (!w) return 0u;
        uint32_t total = 0u;
        for (uint32_t wi = 0; wi < word_count; ++wi) {
            total += static_cast<uint32_t>(std::popcount(w[wi] & positive_mask_words[wi]));
        }
        return total;
    }

    uint32_t negative_count_for(uint64_t node_id) const noexcept {
        const uint64_t* w = lane_words_for(node_id);
        if (!w) return 0u;
        uint32_t total = 0u;
        for (uint32_t wi = 0; wi < word_count; ++wi) {
            total += static_cast<uint32_t>(std::popcount(w[wi] & negative_mask_words[wi]));
        }
        return total;
    }

    std::vector<uint64_t> quorum_nodes(uint32_t min_lanes) const {
        std::vector<uint64_t> out;
        for (size_t i = 0; i < nodes.size(); ++i) {
            uint32_t c = 0u;
            for (uint32_t wi = 0; wi < word_count; ++wi) {
                c += static_cast<uint32_t>(std::popcount(masks[i * word_count + wi]));
            }
            if (c >= min_lanes) out.push_back(nodes[i]);
        }
        return out;
    }

    std::vector<uint64_t> asymmetric_quorum_nodes(uint32_t min_positive, uint32_t max_negative) const {
        std::vector<uint64_t> out;
        for (size_t i = 0; i < nodes.size(); ++i) {
            uint32_t pos = 0u, neg = 0u;
            for (uint32_t wi = 0; wi < word_count; ++wi) {
                uint64_t mw = masks[i * word_count + wi];
                pos += static_cast<uint32_t>(std::popcount(mw & positive_mask_words[wi]));
                neg += static_cast<uint32_t>(std::popcount(mw & negative_mask_words[wi]));
            }
            if (pos >= min_positive && neg <= max_negative) out.push_back(nodes[i]);
        }
        return out;
    }
};

struct VmSnapshotView;

/// Execute an N-lane (including N > 64) asymmetric counterfactual batch over a snapshot relation
/// by chunking into ceil(N / 64) native 64-lane VM invocations (zero ISA changes).
/// walk_subop: 7 = OP_LANE_WALK.fwd_edge_masked (1-hop), 9 = OP_LANE_WALK.both_fixpoint_star_masked.
impulse_vm_status_t execute_multilane_counterfactual_batch(
    const VmSnapshotView& snap,
    uint16_t rel_id,
    uint8_t walk_subop,
    const std::vector<uint64_t>& default_seeds,
    const std::vector<CounterfactualLaneSpec>& lanes,
    MultiLaneBatchResult* out_result,
    size_t scratch_bytes = 2u * 1024u * 1024u);

} // namespace impulse::vm

#endif // IMPULSE_MULTILANE_BATCH_HPP
