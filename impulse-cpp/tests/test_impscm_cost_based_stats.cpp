#undef NDEBUG
#include <cassert>

#include "vm/impulse_impscm.hpp"
#include "vm/impulse_vm_isa.hpp"
#include "impulse_graph.h"
#include "impulse_index.h"
#include "impulse_vm.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using namespace impulse::compiler;
using namespace impulse::vm;

namespace {

struct AlignedWorkspace {
    void* buf = nullptr;
    impulse_vm_workspace_t* ws = nullptr;
    explicit AlignedWorkspace(size_t bytes = 4 * 1024 * 1024) {
        size_t aligned = ((bytes + 127) / 128) * 128;
#if defined(_MSC_VER)
        buf = _aligned_malloc(aligned, 128);
#else
        if (posix_memalign(&buf, 128, aligned) != 0) buf = nullptr;
#endif
        assert(buf != nullptr);
        std::memset(buf, 0, aligned);
        impulse_vm_status_t rc = impulse_workspace_init(buf, aligned, &ws);
        assert(rc == IMPULSE_VM_OK && ws != nullptr);
    }
    ~AlignedWorkspace() {
        if (buf) {
#if defined(_MSC_VER)
            _aligned_free(buf);
#else
            std::free(buf);
#endif
        }
    }
};

static size_t count_opcode(const std::vector<uint64_t>& words, Opcode target) {
    size_t count = 0;
    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const uint8_t op = IMP_OPCODE(w);
        const uint8_t flags = IMP_FLAGS(w);
        if (static_cast<Opcode>(op) == target) {
            ++count;
        }
        i += ((flags & FLAG_EXTENDED) != 0u && i + 1u < words.size()) ? 2u : 1u;
    }
    return count;
}

static std::vector<uint16_t> collect_opcode_attr_ids(const std::vector<uint64_t>& words, Opcode target) {
    std::vector<uint16_t> attr_ids;
    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const uint8_t op = IMP_OPCODE(w);
        const uint8_t flags = IMP_FLAGS(w);
        if (static_cast<Opcode>(op) == target) {
            const uint32_t imm = IMP_IMM32(w);
            attr_ids.push_back(static_cast<uint16_t>((imm >> 16) & 0xFFFFu));
        }
        i += ((flags & FLAG_EXTENDED) != 0u && i + 1u < words.size()) ? 2u : 1u;
    }
    return attr_ids;
}

static std::vector<int64_t> exec_frontier_ids(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap
) {
    impulse_vm_validation_t vr = impulse_vm_validate(compiled.impb_bytes.data(), compiled.impb_bytes.size());
    assert(vr.status == IMPULSE_VM_OK);

    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, aw.ws, nullptr, 0, &out_bytes);
    assert(rc == IMPULSE_VM_OK);

    impulse_vm_output_view_t view{};
    assert(impulse_vm_get_output(aw.ws, 0, &view) != 0);
    if (view.length == 0) return {};
    assert(view.i64_data != nullptr);
    std::vector<int64_t> out(view.i64_data, view.i64_data + view.length);
    std::sort(out.begin(), out.end());
    return out;
}

struct StatsSnapshotGuard {
    std::string path;
    impulse_snapshot_t* snap = nullptr;

    StatsSnapshotGuard(
        const std::string& filename,
        const std::vector<std::pair<std::string, std::string>>& extra_metadata
    ) : path(filename) {
        // 51 nodes (IDs 0..50) in domain "Node":
        //   attr 0: idx_a   (i64, Permutation index): values 0..50
        //   attr 1: idx_b   (i64, ZoneMap index):     values 0..100 step 2
        //   attr 2: unidx_c (i64, no index):          values 0..100 step 2
        //   attr 3: unidx_d (i64, no index):          values 0..50
        constexpr size_t N = 51;
        int64_t idx_a_vals[N];
        int64_t idx_b_vals[N];
        int64_t unidx_c_vals[N];
        int64_t unidx_d_vals[N];
        uint32_t row_offsets[N + 1];
        uint32_t col_indices[N];
        for (size_t i = 0; i < N; ++i) {
            idx_a_vals[i] = static_cast<int64_t>(i);
            idx_b_vals[i] = static_cast<int64_t>(i * 2);
            unidx_c_vals[i] = static_cast<int64_t>(i * 2);
            unidx_d_vals[i] = static_cast<int64_t>(i);
            row_offsets[i] = static_cast<uint32_t>(i);
            col_indices[i] = static_cast<uint32_t>((i + 1) % N);
        }
        row_offsets[N] = static_cast<uint32_t>(N);

        impulse_writer_t* w = impulse_writer_create(path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        assert(w != nullptr);
        assert(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
        assert(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "idx_a", 0x04, 1, idx_a_vals, sizeof(idx_a_vals), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "idx_b", 0x04, 1, idx_b_vals, sizeof(idx_b_vals), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "unidx_c", 0x04, 1, unidx_c_vals, sizeof(unidx_c_vals), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "unidx_d", 0x04, 1, unidx_d_vals, sizeof(unidx_d_vals), nullptr, 0) == IMPULSE_OK);

        void* perm_a = nullptr;
        size_t perm_a_sz = 0;
        assert(impulse_index_build_permutation(idx_a_vals, N, 0x04, &perm_a, &perm_a_sz) == IMPULSE_OK);
        assert(impulse_writer_add_index(w, 0, 0xFFFFu, 0, 1u, "idx_a_perm", perm_a, perm_a_sz, 0ULL) == IMPULSE_OK);
        impulse_index_free(perm_a);

        void* zm_b = nullptr;
        size_t zm_b_sz = 0;
        assert(impulse_index_build_zone_map(idx_b_vals, N, 0x04, &zm_b, &zm_b_sz) == IMPULSE_OK);
        assert(impulse_writer_add_index(w, 0, 0xFFFFu, 1, 2u, "idx_b_zm", zm_b, zm_b_sz, 0ULL) == IMPULSE_OK);
        impulse_index_free(zm_b);

        assert(impulse_writer_add_relation(
            w, 0, 0, 0, N, N, 0,
            row_offsets, sizeof(row_offsets),
            col_indices, sizeof(col_indices)) == IMPULSE_OK);
        assert(impulse_writer_set_metadata(w, "relation.0.name", "LINK") == IMPULSE_OK);

        for (const auto& kv : extra_metadata) {
            assert(impulse_writer_set_metadata(w, kv.first.c_str(), kv.second.c_str()) == IMPULSE_OK);
        }

        assert(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);

        impulse_status_t st = IMPULSE_OK;
        snap = impulse_snapshot_open(path.c_str(), &st);
        assert(snap != nullptr && st == IMPULSE_OK);
    }

    ~StatsSnapshotGuard() {
        if (snap) impulse_snapshot_close(snap);
        std::remove(path.c_str());
    }
};

// 1. High-selectivity (sel=0.90 > 0.50) skips OP_INDEX_SCAN with kOPT_DEFAULT,
//    low-selectivity (sel=0.10 <= 0.50) keeps OP_INDEX_SCAN,
//    and disabling kOPT_COST_BASED_PLANNING restores OP_INDEX_SCAN; exact execution parity.
void test_high_vs_low_selectivity_index_skip() {
    StatsSnapshotGuard sg("test_cost_stats_sel.imps", {
        {"impulse.stats.attr.0.0", R"({"min": 0, "max": 50, "ndv": 51, "count": 51, "null_count": 0})"},
        {"impulse.stats.attr.0.1", R"({"min": 0, "max": 100, "ndv": 51})"},
    });

    // Single predicate: idx_a >= 5 -> sel = (50 - 5) / 50 = 0.90 > 0.50 -> skip OP_INDEX_SCAN
    const std::string q_high =
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") \"idx_a\" \">=\" 5)))";

    auto c_def = ImpScmCompiler::compile_with_flags(q_high, sg.snap, kOPT_DEFAULT);
    auto c_nocost = ImpScmCompiler::compile_with_flags(q_high, sg.snap, kOPT_DEFAULT & ~kOPT_COST_BASED_PLANNING);
    auto c_none = ImpScmCompiler::compile_with_flags(q_high, sg.snap, kOPT_NONE);

    assert(count_opcode(c_def.code_words, Opcode::OP_INDEX_SCAN) == 0u);
    assert(count_opcode(c_def.code_words, Opcode::OP_NODE_FILTER) == 1u);
    assert(count_opcode(c_nocost.code_words, Opcode::OP_INDEX_SCAN) == 1u);
    assert(count_opcode(c_nocost.code_words, Opcode::OP_NODE_FILTER) == 0u);

    auto r_def = exec_frontier_ids(c_def, sg.snap);
    auto r_nocost = exec_frontier_ids(c_nocost, sg.snap);
    auto r_none = exec_frontier_ids(c_none, sg.snap);
    assert(r_def == r_nocost);
    assert(r_def == r_none);
    assert(r_def.size() == 46u); // 5..50 inclusive

    // Low selectivity: idx_a >= 45 -> sel = (50 - 45) / 50 = 0.10 <= 0.50 -> keep OP_INDEX_SCAN
    const std::string q_low =
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") \"idx_a\" \">=\" 45)))";
    auto l_def = ImpScmCompiler::compile_with_flags(q_low, sg.snap, kOPT_DEFAULT);
    auto l_nocost = ImpScmCompiler::compile_with_flags(q_low, sg.snap, kOPT_DEFAULT & ~kOPT_COST_BASED_PLANNING);
    assert(count_opcode(l_def.code_words, Opcode::OP_INDEX_SCAN) == 1u);
    assert(count_opcode(l_def.code_words, Opcode::OP_NODE_FILTER) == 0u);
    assert(l_def.impb_bytes == l_nocost.impb_bytes);
    assert(exec_frontier_ids(l_def, sg.snap).size() == 6u); // 45..50 inclusive

    // Conjunctive BETWEEN high-selectivity: idx_b in [5, 95] -> sel = 0.90 > 0.50 -> skips OP_INDEX_SCAN
    const std::string q_bet_high =
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") "
        "    (lambda (u) (and (>= (attr u \"idx_b\") 5) (<= (attr u \"idx_b\") 95))))))";
    auto bh_def = ImpScmCompiler::compile_with_flags(q_bet_high, sg.snap, kOPT_DEFAULT);
    auto bh_nocost = ImpScmCompiler::compile_with_flags(q_bet_high, sg.snap, kOPT_DEFAULT & ~kOPT_COST_BASED_PLANNING);
    assert(count_opcode(bh_def.code_words, Opcode::OP_INDEX_SCAN) == 0u);
    assert(count_opcode(bh_def.code_words, Opcode::OP_NODE_FILTER) == 2u);
    assert(count_opcode(bh_nocost.code_words, Opcode::OP_INDEX_SCAN) == 1u);
    assert(exec_frontier_ids(bh_def, sg.snap) == exec_frontier_ids(bh_nocost, sg.snap));

    // Conjunctive BETWEEN low-selectivity: idx_b in [10, 20] -> sel = 0.10 <= 0.50 -> keeps OP_INDEX_SCAN
    const std::string q_bet_low =
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") "
        "    (lambda (u) (and (>= (attr u \"idx_b\") 10) (<= (attr u \"idx_b\") 20))))))";
    auto bl_def = ImpScmCompiler::compile_with_flags(q_bet_low, sg.snap, kOPT_DEFAULT);
    auto bl_nocost = ImpScmCompiler::compile_with_flags(q_bet_low, sg.snap, kOPT_DEFAULT & ~kOPT_COST_BASED_PLANNING);
    assert(count_opcode(bl_def.code_words, Opcode::OP_INDEX_SCAN) == 1u);
    assert(bl_def.impb_bytes == bl_nocost.impb_bytes);
    assert(exec_frontier_ids(bl_def, sg.snap) == exec_frontier_ids(bl_nocost, sg.snap));

    std::cout << "  [PASS] high vs low selectivity OP_INDEX_SCAN gating (single + BETWEEN)\n";
}

// 2. Conjunct reordering: selective OP_NODE_FILTER (sel=0.01) ordered before unselective (sel=0.90)
//    when kOPT_COST_BASED_PLANNING is ON; exact execution parity.
void test_conjunct_reordering() {
    StatsSnapshotGuard sg("test_cost_stats_reorder.imps", {
        // attr 0 (idx_a): min=0, max=50, ndv=51
        {"impulse.stats.attr.0.0", R"({"min": 0, "max": 50, "ndv": 51})"},
        // attr 1 (idx_b): min=0, max=100, ndv=100
        {"impulse.stats.attr.0.1", R"({"min": 0, "max": 100, "ndv": 100})"},
        // attr 2 (unidx_c): min=0, max=100 -> >= 10 has sel = 0.90
        {"impulse.stats.attr.0.2", R"({"min": 0, "max": 100, "ndv": 51})"},
        // attr 3 (unidx_d): min=0, max=50, ndv=100 -> = 20 has sel = 0.01
        {"impulse.stats.attr.0.3", R"({"min": 0, "max": 50, "ndv": 100})"},
    });

    // Unselective (unidx_c >= 10, attr_id=2, sel=0.90) written BEFORE selective (unidx_d = 20, attr_id=3, sel=0.01)
    const std::string q_res =
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") "
        "    (lambda (u) (and (>= (attr u \"unidx_c\") 10) (= (attr u \"unidx_d\") 20))))))";

    auto c_def = ImpScmCompiler::compile_with_flags(q_res, sg.snap, kOPT_DEFAULT);
    auto c_nocost = ImpScmCompiler::compile_with_flags(q_res, sg.snap, kOPT_DEFAULT & ~kOPT_COST_BASED_PLANNING);
    auto c_none = ImpScmCompiler::compile_with_flags(q_res, sg.snap, kOPT_NONE);

    auto def_attrs = collect_opcode_attr_ids(c_def.code_words, Opcode::OP_NODE_FILTER);
    auto nocost_attrs = collect_opcode_attr_ids(c_nocost.code_words, Opcode::OP_NODE_FILTER);

    assert(def_attrs.size() == 2u);
    assert(nocost_attrs.size() == 2u);
    // With cost-based planning ON: selective attr 3 (sel=0.01) comes before attr 2 (sel=0.90)
    assert(def_attrs[0] == 3u && def_attrs[1] == 2u);
    // With cost-based planning OFF: original left-to-right order attr 2 then attr 3
    assert(nocost_attrs[0] == 2u && nocost_attrs[1] == 3u);

    auto r_def = exec_frontier_ids(c_def, sg.snap);
    auto r_nocost = exec_frontier_ids(c_nocost, sg.snap);
    auto r_none = exec_frontier_ids(c_none, sg.snap);
    assert(r_def == r_nocost);
    assert(r_def == r_none);
    const std::vector<int64_t> expected = {20};
    assert(r_def == expected);

    // Also test IndexPlan reordering: idx_a >= 30 (attr_id=0, sel=0.40) before idx_b = 40 (attr_id=1, sel=0.01)
    const std::string q_idx =
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") "
        "    (lambda (u) (and (>= (attr u \"idx_a\") 30) (= (attr u \"idx_b\") 60))))))";
    auto ix_def = ImpScmCompiler::compile_with_flags(q_idx, sg.snap, kOPT_DEFAULT);
    auto ix_nocost = ImpScmCompiler::compile_with_flags(q_idx, sg.snap, kOPT_DEFAULT & ~kOPT_COST_BASED_PLANNING);
    auto ix_def_attrs = collect_opcode_attr_ids(ix_def.code_words, Opcode::OP_INDEX_SCAN);
    auto ix_nocost_attrs = collect_opcode_attr_ids(ix_nocost.code_words, Opcode::OP_INDEX_SCAN);
    assert(ix_def_attrs.size() == 2u && ix_nocost_attrs.size() == 2u);
    assert(ix_def_attrs[0] == 1u && ix_def_attrs[1] == 0u);
    assert(ix_nocost_attrs[0] == 0u && ix_nocost_attrs[1] == 1u);
    assert(exec_frontier_ids(ix_def, sg.snap) == exec_frontier_ids(ix_nocost, sg.snap));

    std::cout << "  [PASS] conjunct reordering (residual OP_NODE_FILTER + OP_INDEX_SCAN)\n";
}

// 3. Missing / malformed stats ("{bad", min > max, ndv = 0) -> graceful fallback
//    with byte-exact parity to kOPT_DEFAULT & ~kOPT_COST_BASED_PLANNING.
void test_missing_and_malformed_stats() {
    StatsSnapshotGuard sg("test_cost_stats_malformed.imps", {
        {"impulse.stats.attr.0.0", "{bad"},
        {"impulse.stats.attr.0.1", R"({"min": 100, "max": 50})"},
        {"impulse.stats.attr.0.2", R"({"ndv": 0})"},
        // attr 3 intentionally has no metadata entry at all
    });

    const std::vector<std::string> queries = {
        "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Node\") \"idx_a\" \">=\" 5)))",
        "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Node\") \"idx_b\" \">=\" 10)))",
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") "
        "    (lambda (u) (and (>= (attr u \"idx_a\") 5) (= (attr u \"unidx_c\") 20) (>= (attr u \"unidx_d\") 10))))))",
    };

    for (const auto& q : queries) {
        auto c_def = ImpScmCompiler::compile_with_flags(q, sg.snap, kOPT_DEFAULT);
        auto c_nocost = ImpScmCompiler::compile_with_flags(q, sg.snap, kOPT_DEFAULT & ~kOPT_COST_BASED_PLANNING);
        assert(c_def.impb_bytes == c_nocost.impb_bytes);
        assert(exec_frontier_ids(c_def, sg.snap) == exec_frontier_ids(c_nocost, sg.snap));
    }

    std::cout << "  [PASS] missing & malformed stats graceful fallback (byte-exact parity)\n";
}

// 4. Poisoned / adversarial stats (min=1000, max=2000, ndv=50000 on data 0..50,
//    and min=0, max=10, count=0 on populated data) -> 100% identical execution results to kOPT_NONE.
void test_poisoned_adversarial_stats() {
    StatsSnapshotGuard sg("test_cost_stats_poisoned.imps", {
        {"impulse.stats.attr.0.0", R"({"min": 1000, "max": 2000, "ndv": 50000})"},
        {"impulse.stats.attr.0.1", R"({"min": 0, "max": 10, "count": 0, "ndv": 1})"},
        {"impulse.stats.attr.0.2", R"({"min": 1000, "max": 2000, "ndv": 50000})"},
        {"impulse.stats.attr.0.3", R"({"min": 0, "max": 10, "count": 0, "ndv": 1})"},
    });

    const std::vector<std::string> queries = {
        // Claims idx_a in [1000, 2000], yet actual data is 0..50: must NOT fold to empty!
        "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Node\") \"idx_a\" \"<\" 25)))",
        "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Node\") \"idx_a\" \">=\" 10)))",
        // Claims idx_b has count=0 and max=10, yet actual data is 0..100 step 2: must NOT fold!
        "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Node\") \"idx_b\" \">\" 50)))",
        // Conjunctive mixes over poisoned stats (kept <=3 conjuncts so kOPT_NONE fits V0..V7)
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") "
        "    (lambda (u) (and (>= (attr u \"idx_a\") 10) (<= (attr u \"idx_a\") 40) (< (attr u \"unidx_c\") 70))))))",
        "(query (collect :frontier-ids \"ids\" "
        "  (node-filter (domain-all \"Node\") "
        "    (lambda (u) (and (>= (attr u \"idx_b\") 30) (> (attr u \"unidx_d\") 15))))))",
    };

    for (const auto& q : queries) {
        auto c_def = ImpScmCompiler::compile_with_flags(q, sg.snap, kOPT_DEFAULT);
        auto c_none = ImpScmCompiler::compile_with_flags(q, sg.snap, kOPT_NONE);
        auto r_def = exec_frontier_ids(c_def, sg.snap);
        auto r_none = exec_frontier_ids(c_none, sg.snap);
        assert(r_def == r_none);
        assert(!r_def.empty());
    }

    std::cout << "  [PASS] poisoned/adversarial stats preserve 100% execution parity with kOPT_NONE\n";
}

} // namespace

int main() {
    std::cout << "[test_impscm_cost_based_stats] Running advisory cost-based stats tests...\n";
    test_high_vs_low_selectivity_index_skip();
    test_conjunct_reordering();
    test_missing_and_malformed_stats();
    test_poisoned_adversarial_stats();
    std::cout << "[test_impscm_cost_based_stats] ALL PASSED\n";
    return 0;
}
