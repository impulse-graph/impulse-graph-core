#undef NDEBUG
#include <cassert>

#include "vm/impulse_impscm.hpp"
#include "vm/impulse_vm_isa.hpp"
#include "impulse_graph.h"
#include "impulse_index.h"
#include "impulse_vm.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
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

static size_t count_opcode_subop(const std::vector<uint64_t>& words, Opcode target, uint8_t sub) {
    size_t count = 0;
    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const uint8_t op = IMP_OPCODE(w);
        const uint8_t s = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        if (static_cast<Opcode>(op) == target && s == sub) {
            ++count;
        }
        i += ((flags & FLAG_EXTENDED) != 0u && i + 1u < words.size()) ? 2u : 1u;
    }
    return count;
}

static std::vector<int64_t> exec_frontier_ids(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap,
    const std::vector<impulse_vm_param_binding_t>& bindings = {}
) {
    impulse_vm_validation_t vr = impulse_vm_validate(compiled.impb_bytes.data(), compiled.impb_bytes.size());
    assert(vr.status == IMPULSE_VM_OK);

    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    if (!bindings.empty()) {
        params.bindings = bindings.data();
        params.binding_count = static_cast<uint32_t>(bindings.size());
    }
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

struct ConjSnapshotGuard {
    std::string path;
    impulse_snapshot_t* snap = nullptr;

    explicit ConjSnapshotGuard(const std::string& filename) : path(filename) {
        // 8 nodes (IDs 0..7) in domain "Node":
        //   idx_a   (i64, Permutation 0x01): [ 5, 10, 15, 20, 25, 30, 35, 40]
        //   idx_b   (i64, ZoneMap 0x02):     [100, 200, 300, 400, 100, 200, 300, 400]
        //   unidx_c (i64, no index):         [ 5,  2, 15,  4,  5,  6, 35,  8]
        //   null_d  (nullable i64, 0x84):    [50, 50, NULL(raw 50), 10, 50, NULL(raw 20), 50, 30]
        const int64_t idx_a_vals[8]   = {5, 10, 15, 20, 25, 30, 35, 40};
        const int64_t idx_b_vals[8]   = {100, 200, 300, 400, 100, 200, 300, 400};
        const int64_t unidx_c_vals[8] = {5, 2, 15, 4, 5, 6, 35, 8};
        const int64_t null_d_vals[8]  = {50, 50, 50, 10, 50, 20, 50, 30};
        std::vector<uint8_t> null_d_payload(128u + sizeof(null_d_vals), 0u);
        null_d_payload[0] = static_cast<uint8_t>(0b11011011u); // nodes 2 and 5 are NULL
        std::memcpy(null_d_payload.data() + 128u, null_d_vals, sizeof(null_d_vals));

        // Relation "LINK": 0->1, 1->2, 2->3, 3->4, 4->5, 5->6, 6->7, 7->0
        const uint32_t row_offsets[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
        const uint32_t col_indices[8] = {1, 2, 3, 4, 5, 6, 7, 0};

        impulse_writer_t* w = impulse_writer_create(path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        assert(w != nullptr);
        assert(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
        assert(impulse_writer_set_domain_node_count(w, 0, 8) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "idx_a", 0x04, 1, idx_a_vals, sizeof(idx_a_vals), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "idx_b", 0x04, 1, idx_b_vals, sizeof(idx_b_vals), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "unidx_c", 0x04, 1, unidx_c_vals, sizeof(unidx_c_vals), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "null_d", 0x84, 1, null_d_payload.data(), null_d_payload.size(), nullptr, 0) == IMPULSE_OK);

        void* perm_a = nullptr;
        size_t perm_a_sz = 0;
        assert(impulse_index_build_permutation(idx_a_vals, 8, 0x04, &perm_a, &perm_a_sz) == IMPULSE_OK);
        assert(impulse_writer_add_index(w, 0, 0xFFFFu, 0, 1u, "idx_a_perm", perm_a, perm_a_sz, 0ULL) == IMPULSE_OK);
        impulse_index_free(perm_a);

        void* zm_b = nullptr;
        size_t zm_b_sz = 0;
        assert(impulse_index_build_zone_map(idx_b_vals, 8, 0x04, &zm_b, &zm_b_sz) == IMPULSE_OK);
        assert(impulse_writer_add_index(w, 0, 0xFFFFu, 1, 2u, "idx_b_zm", zm_b, zm_b_sz, 0ULL) == IMPULSE_OK);
        impulse_index_free(zm_b);

        assert(impulse_writer_add_relation(
            w, 0, 0, 0, 8, 8, 0,
            row_offsets, sizeof(row_offsets),
            col_indices, sizeof(col_indices)) == IMPULSE_OK);
        assert(impulse_writer_set_metadata(w, "relation.0.name", "LINK") == IMPULSE_OK);

        assert(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);

        impulse_status_t st = IMPULSE_OK;
        snap = impulse_snapshot_open(path.c_str(), &st);
        assert(snap != nullptr && st == IMPULSE_OK);
    }

    ~ConjSnapshotGuard() {
        if (snap) impulse_snapshot_close(snap);
        std::remove(path.c_str());
    }
};

// 1. Mixed indexed + unindexed: OP_INDEX_SCAN + OP_NODE_FILTER, no OP_INIT_DOMAIN_SPAN, no OP_LOAD_COLUMN
void test_mixed_indexed_and_unindexed(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (collect :frontier-ids \"ids\" "
        "    (node-filter (domain-all \"Node\") "
        "      (lambda (u) (and (>= (attr u \"idx_a\") 15) (< (attr u \"unidx_c\") 10))))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_NODE_FILTER) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

    auto u_ids = exec_frontier_ids(unopt, snap);
    auto o_ids = exec_frontier_ids(opt, snap);
    assert(u_ids == o_ids);
    // idx_a >= 15 => nodes 2,3,4,5,6,7; unidx_c < 10 => nodes 3(4),4(5),5(6),7(8)
    const std::vector<int64_t> expected = {3, 4, 5, 7};
    assert(o_ids == expected);

    std::cout << "  [PASS] mixed indexed + unindexed (OP_INDEX_SCAN + OP_NODE_FILTER, no scan/load)\n";
}

// 2. 3-way & nested `and`: BETWEEN + unindexed residual -> OP_INDEX_SCAN.between_cc + OP_NODE_FILTER
void test_three_way_and_nested_between(const impulse_snapshot_t* snap) {
    const std::string src_3way =
        "(query "
        "  (collect :frontier-ids \"ids\" "
        "    (node-filter (domain-all \"Node\") "
        "      (lambda (u) (and (>= (attr u \"idx_a\") 10) (<= (attr u \"idx_a\") 30) (>= (attr u \"unidx_c\") 5))))))";

    const std::string src_nested =
        "(query "
        "  (collect :frontier-ids \"ids\" "
        "    (node-filter (domain-all \"Node\") "
        "      (lambda (u) (and (and (>= (attr u \"idx_a\") 10) (<= (attr u \"idx_a\") 30)) (>= (attr u \"unidx_c\") 5))))))";

    for (const std::string& src : {src_3way, src_nested}) {
        auto unopt = ImpScmCompiler::compile(src, snap, false);
        auto opt = ImpScmCompiler::compile(src, snap, true);

        assert(count_opcode_subop(opt.code_words, Opcode::OP_INDEX_SCAN, subop::kINDEX_SCAN_BETWEEN_CC) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_NODE_FILTER) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
        assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

        auto u_ids = exec_frontier_ids(unopt, snap);
        auto o_ids = exec_frontier_ids(opt, snap);
        assert(u_ids == o_ids);
        // idx_a in [10, 30] => nodes 1,2,3,4,5; unidx_c >= 5 => nodes 2(15),4(5),5(6)
        const std::vector<int64_t> expected = {2, 4, 5};
        assert(o_ids == expected);
    }

    std::cout << "  [PASS] 3-way & nested `and` (BETWEEN_CC + OP_NODE_FILTER residual)\n";
}

// 3. Multi-index intersection: 2x OP_INDEX_SCAN + OP_SET_OP.intersect
void test_multi_index_intersection(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (collect :frontier-ids \"ids\" "
        "    (node-filter (domain-all \"Node\") "
        "      (lambda (u) (and (>= (attr u \"idx_a\") 15) (= (attr u \"idx_b\") 300))))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 2u);
    assert(count_opcode_subop(opt.code_words, Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

    auto u_ids = exec_frontier_ids(unopt, snap);
    auto o_ids = exec_frontier_ids(opt, snap);
    assert(u_ids == o_ids);
    // idx_a >= 15 => 2..7; idx_b == 300 => 2, 6
    const std::vector<int64_t> expected = {2, 6};
    assert(o_ids == expected);

    std::cout << "  [PASS] multi-index intersection (2x OP_INDEX_SCAN + OP_SET_OP.intersect)\n";
}

// 4. Non-domain-all frontier with (and ...) -> chained OP_NODE_FILTER without OP_LOAD_COLUMN
void test_non_domain_all_chained_node_filter(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (let ((seed (node-filter (domain-all \"Node\") (lambda (x) (< (attr x \"idx_a\") 35))))) "
        "    (collect :frontier-ids \"ids\" "
        "      (node-filter seed "
        "        (lambda (u) (and (>= (attr u \"idx_a\") 10) (>= (attr u \"unidx_c\") 5)))))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    // Outer seed uses OP_INDEX_SCAN; inner filter on non-domain-all `seed` chains 2x OP_NODE_FILTER.
    assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_NODE_FILTER) == 2u);
    assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

    auto u_ids = exec_frontier_ids(unopt, snap);
    auto o_ids = exec_frontier_ids(opt, snap);
    assert(u_ids == o_ids);
    // idx_a < 35 => 0..5; idx_a >= 10 => 1..5; unidx_c >= 5 => 2, 4, 5
    const std::vector<int64_t> expected = {2, 4, 5};
    assert(o_ids == expected);

    std::cout << "  [PASS] non-domain-all frontier chained OP_NODE_FILTER (no OP_LOAD_COLUMN)\n";
}

// 5. Mixed indexed + complex general-vector predicate (or / cross-attr comparison)
void test_mixed_indexed_and_general_vector(const impulse_snapshot_t* snap) {
    // 5a: indexed + `or`
    {
        const std::string src =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 15) "
            "                       (or (= (attr u \"unidx_c\") 4) (= (attr u \"unidx_c\") 35)))))))";

        auto unopt = ImpScmCompiler::compile(src, snap, false);
        auto opt = ImpScmCompiler::compile(src, snap, true);

        assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(count_opcode_subop(opt.code_words, Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);

        auto u_ids = exec_frontier_ids(unopt, snap);
        auto o_ids = exec_frontier_ids(opt, snap);
        assert(u_ids == o_ids);
        // idx_a >= 15 => 2..7; unidx_c in {4, 35} => 3, 6
        const std::vector<int64_t> expected = {3, 6};
        assert(o_ids == expected);
    }

    // 5b: indexed + cross-attribute comparison (= (attr u "idx_a") (attr u "unidx_c"))
    // Exercises match_attr_cmp guard against lam_var in RHS!
    {
        const std::string src =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 10) "
            "                       (= (attr u \"idx_a\") (attr u \"unidx_c\")))))))";

        auto unopt = ImpScmCompiler::compile(src, snap, false);
        auto opt = ImpScmCompiler::compile(src, snap, true);

        assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(count_opcode_subop(opt.code_words, Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT) == 1u);

        auto u_ids = exec_frontier_ids(unopt, snap);
        auto o_ids = exec_frontier_ids(opt, snap);
        assert(u_ids == o_ids);
        // idx_a >= 10 => 1..7; idx_a == unidx_c => node 2 (15==15), node 6 (35==35)
        const std::vector<int64_t> expected = {2, 6};
        assert(o_ids == expected);
    }

    std::cout << "  [PASS] mixed indexed + general vector (`or` and cross-attr comparison)\n";
}

// 6. Constant-false conjunct -> empty frontier with OP_INDEX_SCAN eliminated by DCE
void test_constant_false_conjunct(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (collect :frontier-ids \"ids\" "
        "    (node-filter (domain-all \"Node\") "
        "      (lambda (u) (and (>= (attr u \"idx_a\") 10) (= 1 0))))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

    auto u_ids = exec_frontier_ids(unopt, snap);
    auto o_ids = exec_frontier_ids(opt, snap);
    assert(u_ids.empty());
    assert(o_ids.empty());

    std::cout << "  [PASS] constant-false conjunct (empty frontier, OP_INDEX_SCAN eliminated by DCE)\n";
}

// 7. Nullable column 3VL NULL exclusion + `!=` parity with opt=false
void test_nullable_3vl_exclusion_and_ne(const impulse_snapshot_t* snap) {
    // 7a: (= (attr u "null_d") 50) — node 2 has raw payload 50 but validity bit = 0 (NULL)
    {
        const std::string src =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 10) (= (attr u \"null_d\") 50))))))";

        auto unopt = ImpScmCompiler::compile(src, snap, false);
        auto opt = ImpScmCompiler::compile(src, snap, true);

        assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_NODE_FILTER) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
        assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

        auto u_ids = exec_frontier_ids(unopt, snap);
        auto o_ids = exec_frontier_ids(opt, snap);
        assert(u_ids == o_ids);
        // idx_a >= 10 => 1..7; null_d == 50 excluding NULL node 2 => 1, 4, 6
        const std::vector<int64_t> expected = {1, 4, 6};
        assert(o_ids == expected);
    }

    // 7b: (!= (attr u "null_d") 50) — node 5 has raw payload 20 != 50 but validity bit = 0 (NULL)
    {
        const std::string src =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 10) (!= (attr u \"null_d\") 50))))))";

        auto unopt = ImpScmCompiler::compile(src, snap, false);
        auto opt = ImpScmCompiler::compile(src, snap, true);

        assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_NODE_FILTER) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
        assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

        auto u_ids = exec_frontier_ids(unopt, snap);
        auto o_ids = exec_frontier_ids(opt, snap);
        assert(u_ids == o_ids);
        // idx_a >= 10 => 1..7; null_d != 50 excluding NULL nodes 2 & 5 => 3(10), 7(30)
        const std::vector<int64_t> expected = {3, 7};
        assert(o_ids == expected);
    }

    // 7c: null literal as sole residual general conjunct — opt=true and opt=false both return {}
    {
        const std::string src =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 10) null)))))";

        auto unopt = ImpScmCompiler::compile(src, snap, false);
        auto opt = ImpScmCompiler::compile(src, snap, true);

        assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 0u);
        assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);

        auto u_ids = exec_frontier_ids(unopt, snap);
        auto o_ids = exec_frontier_ids(opt, snap);
        assert(u_ids.empty());
        assert(o_ids.empty());
    }

    std::cout << "  [PASS] nullable 3VL NULL exclusion & != parity\n";
}

// 8. Flipped comparisons: (and (<= 10 (attr u "idx_a")) (>= 30 (attr u "idx_a"))) -> BETWEEN_CC
void test_flipped_comparisons(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (collect :frontier-ids \"ids\" "
        "    (node-filter (domain-all \"Node\") "
        "      (lambda (u) (and (<= 10 (attr u \"idx_a\")) (>= 30 (attr u \"idx_a\")))))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    assert(count_opcode_subop(opt.code_words, Opcode::OP_INDEX_SCAN, subop::kINDEX_SCAN_BETWEEN_CC) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

    auto u_ids = exec_frontier_ids(unopt, snap);
    auto o_ids = exec_frontier_ids(opt, snap);
    assert(u_ids == o_ids);
    const std::vector<int64_t> expected = {1, 2, 3, 4, 5};
    assert(o_ids == expected);

    std::cout << "  [PASS] flipped comparisons (<= 10 (attr u \"idx_a\")) & (>= 30 (attr u \"idx_a\")) -> BETWEEN_CC\n";
}

// 9. Mixed indexed + non-const SCALAR_BOOL and const-folded SCALAR_BOOL `and`
void test_mixed_indexed_and_scalar_bool(const impulse_snapshot_t* snap) {
    // 9a: non-const SCALAR_BOOL (> $p 5)
    {
        const std::string src =
            "(query "
            "  (param $p i64) "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 10) (> $p 5))))))";

        auto unopt = ImpScmCompiler::compile(src, snap, false);
        auto opt = ImpScmCompiler::compile(src, snap, true);

        assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(count_opcode_subop(opt.code_words, Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_BOOL_3VL) == 1u);
        assert(count_opcode_subop(opt.code_words, Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT) == 1u);

        impulse_vm_param_binding_t b_true{};
        b_true.param_id = 0u;
        b_true.kind = IMPULSE_VM_PARAM_SCALAR_I64;
        b_true.scalar_bits = 10ULL;

        auto u_true = exec_frontier_ids(unopt, snap, {b_true});
        auto o_true = exec_frontier_ids(opt, snap, {b_true});
        assert(u_true == o_true);
        const std::vector<int64_t> expected_true = {1, 2, 3, 4, 5, 6, 7};
        assert(o_true == expected_true);

        impulse_vm_param_binding_t b_false{};
        b_false.param_id = 0u;
        b_false.kind = IMPULSE_VM_PARAM_SCALAR_I64;
        b_false.scalar_bits = 3ULL;

        auto u_false = exec_frontier_ids(unopt, snap, {b_false});
        auto o_false = exec_frontier_ids(opt, snap, {b_false});
        assert(u_false.empty());
        assert(o_false.empty());
    }

    // 9b: const-folded multi-scalar `and`: (and (>= (attr u "idx_a") 10) (= 1 0) (= 2 2))
    {
        const std::string src =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 10) (= 1 0) (= 2 2))))))";

        auto unopt = ImpScmCompiler::compile(src, snap, false);
        auto opt = ImpScmCompiler::compile(src, snap, true);

        assert(count_opcode(opt.code_words, Opcode::OP_INDEX_SCAN) == 0u);
        assert(count_opcode(opt.code_words, Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
        assert(count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN) == 0u);

        auto u_ids = exec_frontier_ids(unopt, snap);
        auto o_ids = exec_frontier_ids(opt, snap);
        assert(u_ids.empty());
        assert(o_ids.empty());
    }

    std::cout << "  [PASS] mixed indexed + non-const SCALAR_BOOL & const-folded SCALAR_BOOL `and`\n";
}

} // namespace

int main() {
    std::cout << "=== ImpScheme Conjunctive Filter Splitting Tests ===\n";
    ConjSnapshotGuard guard("test_impscm_conjunctive_filter.imps");

    test_mixed_indexed_and_unindexed(guard.snap);
    test_three_way_and_nested_between(guard.snap);
    test_multi_index_intersection(guard.snap);
    test_non_domain_all_chained_node_filter(guard.snap);
    test_mixed_indexed_and_general_vector(guard.snap);
    test_constant_false_conjunct(guard.snap);
    test_nullable_3vl_exclusion_and_ne(guard.snap);
    test_flipped_comparisons(guard.snap);
    test_mixed_indexed_and_scalar_bool(guard.snap);

    std::cout << "ALL CONJUNCTIVE FILTER SPLITTING TESTS PASSED!\n";
    return 0;
}
