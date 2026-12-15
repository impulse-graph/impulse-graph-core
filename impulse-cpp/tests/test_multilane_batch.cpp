#include "impulse_multilane_batch.hpp"
#include "vm/vm_internal.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace impulse::vm;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::abort(); \
    } \
} while (0)

static void test_asymmetric_75_pos_40_neg_115_lanes() {
    // Graph: 4 nodes (0, 1, 2, 3), 3 edges:
    //   e0: 0 -> 1 (baseline edge; tripped in all 40 negative lanes)
    //   e1: 0 -> 2 (baseline edge; tripped in first 10 negative lanes)
    //   e2: 0 -> 3 (candidate-gated edge; enabled in first 60 of 75 positive lanes)
    const uint32_t csr_ro[5] = {0u, 3u, 3u, 3u, 3u};
    const uint32_t csr_ct[3] = {1u, 2u, 3u};

    VmRelView rel{};
    rel.rel_id = 0u;
    rel.src_dom = 0u;
    rel.tgt_dom = 0u;
    rel.edge_idx_width = 4u;
    rel.node_id_width = 4u;
    rel.src_node_width = 4u;
    rel.tgt_node_width = 4u;
    rel.has_csr = true;
    rel.csr_row_off_raw = reinterpret_cast<const uint8_t*>(csr_ro);
    rel.csr_col_idx_raw = reinterpret_cast<const uint8_t*>(csr_ct);
    rel.row_off_len = 5u;
    rel.col_tgt_len = 3u;

    uint64_t dom_cards[1] = {4ULL};
    VmSnapshotView snap{};
    snap.domain_count = 1u;
    snap.domain_cards = dom_cards;
    snap.relation_count = 1u;
    snap.relations = &rel;

    std::vector<CounterfactualLaneSpec> lanes;
    lanes.reserve(115u);
    // 75 positive counterfactual lanes: lanes 0..59 enable candidate edge e2; lanes 60..74 enable none
    for (uint32_t i = 0; i < 75u; ++i) {
        CounterfactualLaneSpec s{};
        s.polarity = CounterfactualPolarity::POSITIVE;
        if (i < 60u) s.edge_ids = {2ULL};
        lanes.push_back(std::move(s));
    }
    // 40 negative counterfactual lanes: all 40 trip e0; first 10 also trip e1
    for (uint32_t i = 0; i < 40u; ++i) {
        CounterfactualLaneSpec s{};
        s.polarity = CounterfactualPolarity::NEGATIVE;
        s.edge_ids = {0ULL};
        if (i < 10u) s.edge_ids.push_back(1ULL);
        lanes.push_back(std::move(s));
    }

    MultiLaneBatchResult res{};
    impulse_vm_status_t st = execute_multilane_counterfactual_batch(
        snap, 0u, /*walk_subop=*/7u, /*default_seeds=*/{0ULL}, lanes, &res);
    CHECK(st == IMPULSE_VM_OK);
    CHECK(res.lane_count == 115u);
    CHECK(res.word_count == 2u);
    CHECK(res.positive_count == 75u);
    CHECK(res.negative_count == 40u);
    CHECK(res.baseline_count == 0u);

    // Node 1: reached in all 75 positive lanes, 0 negative lanes (e0 tripped in all 40)
    CHECK(res.positive_count_for(1ULL) == 75u);
    CHECK(res.negative_count_for(1ULL) == 0u);
    CHECK(res.is_reached_in_lane(1ULL, 0u));
    CHECK(res.is_reached_in_lane(1ULL, 64u));
    CHECK(res.is_reached_in_lane(1ULL, 74u));
    CHECK(!res.is_reached_in_lane(1ULL, 75u));
    CHECK(!res.is_reached_in_lane(1ULL, 114u));

    // Node 2: reached in all 75 positive lanes, and 30 of 40 negative lanes (10..39)
    CHECK(res.positive_count_for(2ULL) == 75u);
    CHECK(res.negative_count_for(2ULL) == 30u);
    CHECK(!res.is_reached_in_lane(2ULL, 75u));  // neg lane 0 trips e1
    CHECK(!res.is_reached_in_lane(2ULL, 84u));  // neg lane 9 trips e1
    CHECK(res.is_reached_in_lane(2ULL, 85u));   // neg lane 10 keeps e1
    CHECK(res.is_reached_in_lane(2ULL, 114u));  // neg lane 39 keeps e1

    // Node 3 (candidate-gated edge e2): reached in 60 positive lanes (0..59), 0 negative lanes
    CHECK(res.positive_count_for(3ULL) == 60u);
    CHECK(res.negative_count_for(3ULL) == 0u);
    CHECK(res.is_reached_in_lane(3ULL, 59u));
    CHECK(!res.is_reached_in_lane(3ULL, 60u));
    CHECK(!res.is_reached_in_lane(3ULL, 114u));

    // Asymmetric quorum: >= 60 positive AND <= 5 negative -> nodes {1, 3}
    auto aq = res.asymmetric_quorum_nodes(60u, 5u);
    CHECK(aq.size() == 2u && aq[0] == 1ULL && aq[1] == 3ULL);

    // Per-lane reached node checks across chunk boundary (lane 64 in chunk 1, lane 114 in chunk 1)
    auto l59 = res.reached_nodes_for_lane(59u);
    CHECK(l59.size() == 3u && l59[0] == 1ULL && l59[1] == 2ULL && l59[2] == 3ULL);
    auto l64 = res.reached_nodes_for_lane(64u);
    CHECK(l64.size() == 2u && l64[0] == 1ULL && l64[1] == 2ULL);
    auto l114 = res.reached_nodes_for_lane(114u);
    CHECK(l114.size() == 1u && l114[0] == 2ULL);
    std::printf("[PASS] test_asymmetric_75_pos_40_neg_115_lanes\n");
}

static void test_boundary_129_lanes_three_chunks() {
    // Chain 0 -> 1 -> 2, 129 lanes (3 chunks: 64 + 64 + 1)
    const uint32_t csr_ro[4] = {0u, 1u, 2u, 2u};
    const uint32_t csr_ct[2] = {1u, 2u};

    VmRelView rel{};
    rel.rel_id = 0u;
    rel.src_dom = 0u;
    rel.tgt_dom = 0u;
    rel.edge_idx_width = 4u;
    rel.node_id_width = 4u;
    rel.src_node_width = 4u;
    rel.tgt_node_width = 4u;
    rel.has_csr = true;
    rel.csr_row_off_raw = reinterpret_cast<const uint8_t*>(csr_ro);
    rel.csr_col_idx_raw = reinterpret_cast<const uint8_t*>(csr_ct);
    rel.row_off_len = 4u;
    rel.col_tgt_len = 2u;

    uint64_t dom_cards[1] = {3ULL};
    VmSnapshotView snap{};
    snap.domain_count = 1u;
    snap.domain_cards = dom_cards;
    snap.relation_count = 1u;
    snap.relations = &rel;

    std::vector<CounterfactualLaneSpec> lanes(129u);
    // Lane 0 = baseline; odd lanes trip edge 0; even lanes >= 2 keep all edges
    lanes[0].polarity = CounterfactualPolarity::BASELINE;
    for (uint32_t i = 1; i < 129u; ++i) {
        lanes[i].polarity = CounterfactualPolarity::NEGATIVE;
        if ((i & 1u) == 1u) lanes[i].edge_ids = {0ULL};
    }

    MultiLaneBatchResult res{};
    impulse_vm_status_t st = execute_multilane_counterfactual_batch(
        snap, 0u, 7u, {0ULL}, lanes, &res);
    CHECK(st == IMPULSE_VM_OK);
    CHECK(res.lane_count == 129u);
    CHECK(res.word_count == 3u);
    CHECK(res.baseline_count == 1u);
    CHECK(res.negative_count == 128u);
    // Even lanes (0, 2, ..., 128) = 65 lanes reach node 1
    CHECK(res.total_count_for(1ULL) == 65u);
    CHECK(res.is_reached_in_lane(1ULL, 0u));
    CHECK(!res.is_reached_in_lane(1ULL, 127u));
    CHECK(res.is_reached_in_lane(1ULL, 128u));
    std::printf("[PASS] test_boundary_129_lanes_three_chunks\n");
}

static void test_subop9_fixpoint_islanding_and_heterogeneous_seeds_and_errors() {
    // 4-node undirected chain 0 --(e0)-- 1 --(e1)-- 2 --(e2)-- 3 (with CSC + csc_edge_id)
    const uint32_t csr_ro[5] = {0u, 1u, 2u, 3u, 3u};
    const uint32_t csr_ct[3] = {1u, 2u, 3u};
    const uint32_t csc_ro[5] = {0u, 0u, 1u, 2u, 3u};
    const uint32_t csc_cs[3] = {0u, 1u, 2u};
    const uint32_t csc_eid[3] = {0u, 1u, 2u};

    VmRelView rel{};
    rel.rel_id = 0u;
    rel.src_dom = 0u;
    rel.tgt_dom = 0u;
    rel.edge_idx_width = 4u;
    rel.node_id_width = 4u;
    rel.src_node_width = 4u;
    rel.tgt_node_width = 4u;
    rel.has_csr = true;
    rel.has_csc = true;
    rel.csr_row_off_raw = reinterpret_cast<const uint8_t*>(csr_ro);
    rel.csr_col_idx_raw = reinterpret_cast<const uint8_t*>(csr_ct);
    rel.csc_row_off_raw = reinterpret_cast<const uint8_t*>(csc_ro);
    rel.csc_col_idx_raw = reinterpret_cast<const uint8_t*>(csc_cs);
    rel.csc_edge_id_raw = reinterpret_cast<const uint8_t*>(csc_eid);
    rel.row_off_len = 5u;
    rel.csc_row_off_len = 5u;
    rel.col_tgt_len = 3u;

    uint64_t dom_cards[1] = {4ULL};
    VmSnapshotView snap{};
    snap.domain_count = 1u;
    snap.domain_cards = dom_cards;
    snap.relation_count = 1u;
    snap.relations = &rel;

    // 1. Subop 9 (both_fixpoint_star_masked) across 70 lanes (2 chunks: 64 + 6):
    //    50 positive lanes: lanes 0..39 enable candidate edge e2 (reaching node 3); lanes 40..49 don't
    //    20 negative lanes: trip e1 (isolating {0,1} from {2,3})
    std::vector<CounterfactualLaneSpec> lanes(70u);
    for (uint32_t i = 0; i < 50u; ++i) {
        lanes[i].polarity = CounterfactualPolarity::POSITIVE;
        if (i < 40u) lanes[i].edge_ids = {2ULL};
    }
    for (uint32_t i = 50u; i < 70u; ++i) {
        lanes[i].polarity = CounterfactualPolarity::NEGATIVE;
        lanes[i].edge_ids = {1ULL};
    }
    MultiLaneBatchResult res{};
    CHECK(execute_multilane_counterfactual_batch(snap, 0u, /*walk_subop=*/9u, {0ULL}, lanes, &res) == IMPULSE_VM_OK);
    CHECK(res.lane_count == 70u && res.word_count == 2u);
    CHECK(res.positive_count_for(0ULL) == 50u && res.negative_count_for(0ULL) == 20u);
    CHECK(res.positive_count_for(1ULL) == 50u && res.negative_count_for(1ULL) == 20u);
    CHECK(res.positive_count_for(2ULL) == 50u && res.negative_count_for(2ULL) == 0u); // e1 tripped in all 20 neg lanes
    CHECK(res.positive_count_for(3ULL) == 40u && res.negative_count_for(3ULL) == 0u); // e2 enabled in 40 pos lanes

    // 2. Heterogeneous per-lane seeds across N = 65 lanes (even lanes start at 0, odd lanes start at 2)
    std::vector<CounterfactualLaneSpec> het(65u);
    for (uint32_t i = 0; i < 65u; ++i) {
        het[i].polarity = CounterfactualPolarity::BASELINE;
        het[i].seed_nodes = {(i & 1u) == 0u ? 0ULL : 2ULL};
    }
    MultiLaneBatchResult hres{};
    CHECK(execute_multilane_counterfactual_batch(snap, 0u, 7u, {}, het, &hres) == IMPULSE_VM_OK);
    CHECK(hres.lane_count == 65u && hres.word_count == 2u);
    CHECK(hres.total_count_for(1ULL) == 33u); // even lanes 0,2,...,64 -> 33 lanes reach 1
    CHECK(hres.total_count_for(3ULL) == 32u); // odd lanes 1,3,...,63 -> 32 lanes reach 3
    CHECK(hres.is_reached_in_lane(1ULL, 64u));

    // 3. Boundary lane counts: N = 0, 1, 64, 128
    for (uint32_t n_b : {0u, 1u, 64u, 128u}) {
        std::vector<CounterfactualLaneSpec> bl(n_b);
        MultiLaneBatchResult bres{};
        CHECK(execute_multilane_counterfactual_batch(snap, 0u, 7u, {0ULL}, bl, &bres) == IMPULSE_VM_OK);
        CHECK(bres.lane_count == n_b);
        CHECK(bres.word_count == (n_b == 0u ? 0u : (n_b + 63u) / 64u));
        CHECK(bres.total_count_for(1ULL) == n_b);
    }

    // 4. Negative error paths
    CounterfactualLaneSpec bad_edge{};
    bad_edge.polarity = CounterfactualPolarity::NEGATIVE;
    bad_edge.edge_ids = {99ULL};
    CHECK(execute_multilane_counterfactual_batch(snap, 0u, 7u, {0ULL}, {bad_edge}, &res) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    CHECK(execute_multilane_counterfactual_batch(snap, 0u, 7u, {99ULL}, {CounterfactualLaneSpec{}}, &res) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    CHECK(execute_multilane_counterfactual_batch(snap, 0u, 5u, {0ULL}, {CounterfactualLaneSpec{}}, &res) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(execute_multilane_counterfactual_batch(snap, 9u, 7u, {0ULL}, {CounterfactualLaneSpec{}}, &res) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    std::printf("[PASS] test_subop9_fixpoint_islanding_and_heterogeneous_seeds_and_errors\n");
}

int main() {
    test_asymmetric_75_pos_40_neg_115_lanes();
    test_boundary_129_lanes_three_chunks();
    test_subop9_fixpoint_islanding_and_heterogeneous_seeds_and_errors();
    return 0;
}
