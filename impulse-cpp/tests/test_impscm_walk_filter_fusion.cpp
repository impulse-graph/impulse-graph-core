#undef NDEBUG
#include <cassert>

#include "vm/impulse_impscm.hpp"
#include "vm/impulse_vm_isa.hpp"
#include "impulse_graph.h"
#include "impulse_vm.h"

#include <algorithm>
#include <cstdint>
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

static size_t count_opcode_subop(const std::vector<uint64_t>& words, Opcode target, uint8_t target_subop) {
    size_t count = 0;
    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const uint8_t op = IMP_OPCODE(w);
        const uint8_t sub = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        if (static_cast<Opcode>(op) == target && sub == target_subop) {
            ++count;
        }
        i += ((flags & FLAG_EXTENDED) != 0u && i + 1u < words.size()) ? 2u : 1u;
    }
    return count;
}

static std::vector<int64_t> exec_frontier_ids(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap,
    const impulse_vm_param_binding_t* bindings = nullptr,
    uint32_t binding_count = 0
) {
    impulse_vm_validation_t vr = impulse_vm_validate(compiled.impb_bytes.data(), compiled.impb_bytes.size());
    assert(vr.status == IMPULSE_VM_OK);

    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    params.bindings = bindings;
    params.binding_count = binding_count;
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

struct FusionSnapshotGuard {
    std::string path;
    impulse_snapshot_t* snap = nullptr;

    explicit FusionSnapshotGuard(const std::string& filename) : path(filename) {
        // Domain 0: Person (5 nodes: 0..4)
        //   age (I64):    {15, 25, 35, 45, 55}
        //   rating (F64): {1.5, 2.5, 3.5, 4.5, 5.5}
        const int64_t ages[5] = {15LL, 25LL, 35LL, 45LL, 55LL};
        const double ratings[5] = {1.5, 2.5, 3.5, 4.5, 5.5};

        // Domain 1: Item (6 nodes: 0..5)
        //   price (I64):       {10, 20, 30, 40, 50, 60}
        //   opt_tag (nullable I64): values {10, 20, 10, 20, 30, 10}, valid bits = 0b00101011 = 0x2B
        //                           (valid: 0->10, 1->20, 3->20, 5->10; NULL: 2, 4)
        //   dec_price (DEC(10,2)): {1000, 2000, 3000, 4000, 5000, 6000}
        const int64_t prices[6] = {10LL, 20LL, 30LL, 40LL, 50LL, 60LL};
        const int64_t opt_tag_vals[6] = {10LL, 20LL, 10LL, 20LL, 30LL, 10LL};
        std::vector<uint8_t> opt_tag_buf(128u + sizeof(opt_tag_vals), 0u);
        opt_tag_buf[0] = 0x2Bu; // bits 0, 1, 3, 5 valid; bits 2, 4 NULL
        std::memcpy(opt_tag_buf.data() + 128u, opt_tag_vals, sizeof(opt_tag_vals));
        const int64_t dec_prices[6] = {1000LL, 2000LL, 3000LL, 4000LL, 5000LL, 6000LL};

        // Relation 0: BOUGHT (Person -> Item), with both CSR and CSC:
        //   P0 -> I0, I1, I2
        //   P1 -> I1, I2, I3
        //   P2 -> I2, I4
        //   P3 -> I3, I4, I5
        //   P4 -> I0, I5
        // Edges (13 total):
        //   CSR:
        const uint32_t csr_off[6] = {0, 3, 6, 8, 11, 13};
        const uint32_t csr_col[13] = {0, 1, 2, 1, 2, 3, 2, 4, 3, 4, 5, 0, 5};
        //   CSC (Item -> Person):
        //     I0 <- P0, P4
        //     I1 <- P0, P1
        //     I2 <- P0, P1, P2
        //     I3 <- P1, P3
        //     I4 <- P2, P3
        //     I5 <- P3, P4
        const uint32_t csc_off[7] = {0, 2, 4, 7, 9, 11, 13};
        const uint32_t csc_col[13] = {0, 4, 0, 1, 0, 1, 2, 1, 3, 2, 3, 3, 4};

        impulse_writer_t* w = impulse_writer_create(path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        assert(w != nullptr);

        assert(impulse_writer_add_domain(w, 0, 1, "Person") == IMPULSE_OK);
        assert(impulse_writer_set_domain_node_count(w, 0, 5) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "age", 0x04, 1, ages, sizeof(ages), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "rating", 0x07, 1, ratings, sizeof(ratings), nullptr, 0) == IMPULSE_OK);

        assert(impulse_writer_add_domain(w, 1, 1, "Item") == IMPULSE_OK);
        assert(impulse_writer_set_domain_node_count(w, 1, 6) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 1, "price", 0x04, 1, prices, sizeof(prices), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 1, "opt_tag", 0x84, 1, opt_tag_buf.data(), opt_tag_buf.size(), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute_decimal64(
            w, 1, "dec_price", 0x15, 1, 10, 2, dec_prices, sizeof(dec_prices)) == IMPULSE_OK);

        assert(impulse_writer_add_relation_ex(
            w, 0, 1, 0, 4, 4, 5, 13, 0,
            csr_off, sizeof(csr_off), csr_col, sizeof(csr_col),
            csc_off, sizeof(csc_off), csc_col, sizeof(csc_col),
            nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        assert(impulse_writer_set_metadata(w, "relation.0.name", "BOUGHT") == IMPULSE_OK);

        assert(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);

        impulse_status_t st = IMPULSE_OK;
        snap = impulse_snapshot_open(path.c_str(), &st);
        assert(snap != nullptr && st == IMPULSE_OK);
    }

    ~FusionSnapshotGuard() {
        if (snap) impulse_snapshot_close(snap);
        std::remove(path.c_str());
    }
};

// 1. Forward walk + target-node filter (Form 1 + Form 2 + flipped comparison)
void test_forward_walk_filter_fusion(const impulse_snapshot_t* snap) {
    // Seed P0 (0), P1 (1) -> Items {0, 1, 2, 3} with prices {10, 20, 30, 40}.
    // Filter price >= 25 -> expected {2, 3}.
    const std::string form1 =
        "(query "
        "  (let ((src (seed \"Person\" 0 1))) "
        "    (collect :frontier-ids \"res\" "
        "      (node-filter (walk :fwd \"BOUGHT\" src) \"price\" \">=\" 25))))";

    const std::string form2 =
        "(query "
        "  (let ((src (seed \"Person\" 0 1))) "
        "    (collect :frontier-ids \"res\" "
        "      (node-filter (walk :fwd \"BOUGHT\" src) (lambda (u) (>= (attr u \"price\") 25))))))";

    const std::string form2_flipped =
        "(query "
        "  (let ((src (seed \"Person\" 0 1))) "
        "    (collect :frontier-ids \"res\" "
        "      (node-filter (walk :fwd \"BOUGHT\" src) (lambda (u) (<= 25 (attr u \"price\")))))))";

    const std::vector<int64_t> expected = {2, 3};

    for (const std::string& src : {form1, form2, form2_flipped}) {
        auto fused = ImpScmCompiler::compile_with_flags(src, snap, kOPT_DEFAULT);
        auto unfused_no_bit = ImpScmCompiler::compile_with_flags(src, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
        auto unfused_none = ImpScmCompiler::compile_with_flags(src, snap, kOPT_NONE);

        assert(count_opcode(fused.code_words, Opcode::OP_WALK_MORSEL) == 1u);
        assert(count_opcode_subop(fused.code_words, Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD) == 1u);
        assert(count_opcode(fused.code_words, Opcode::OP_WALK) == 0u);
        assert(count_opcode(fused.code_words, Opcode::OP_NODE_FILTER) == 0u);

        assert(exec_frontier_ids(fused, snap) == expected);
        assert(exec_frontier_ids(unfused_no_bit, snap) == expected);
        assert(exec_frontier_ids(unfused_none, snap) == expected);
    }

    // All three forms produce byte-identical fused .impb programs.
    auto r1 = ImpScmCompiler::compile_with_flags(form1, snap, kOPT_DEFAULT);
    auto r2 = ImpScmCompiler::compile_with_flags(form2, snap, kOPT_DEFAULT);
    auto r3 = ImpScmCompiler::compile_with_flags(form2_flipped, snap, kOPT_DEFAULT);
    assert(r1.impb_bytes == r2.impb_bytes);
    assert(r1.impb_bytes == r3.impb_bytes);

    // Verify OP_MORSEL_COMMIT.yield_frontier encodes imm_lo == 1 (Item domain)
    bool found_commit_dom1 = false;
    for (size_t i = 0; i < r1.code_words.size(); ++i) {
        const uint64_t w = r1.code_words[i];
        if (static_cast<Opcode>(IMP_OPCODE(w)) == Opcode::OP_MORSEL_COMMIT &&
            IMP_SUBOP(w) == subop::kMORSEL_COMMIT_YIELD_FRONTIER) {
            assert(IMP_IMM16_LO(w) == 1u);
            found_commit_dom1 = true;
        }
        if ((IMP_FLAGS(w) & FLAG_EXTENDED) != 0u) ++i;
    }
    assert(found_commit_dom1);

    // Chained downstream domain-checked node-filter on fused Item(1) frontier (matching Item 5 >= nPersons=5)
    {
        const std::string chained =
            "(query "
            "  (let ((src (seed \"Person\" 0 1 3))) "
            "    (collect :frontier-ids \"res\" "
            "      (node-filter "
            "        (node-filter (walk :fwd \"BOUGHT\" src) \"price\" \">=\" 25) "
            "        \"price\" \"<=\" 60))))";
        auto fused_c = ImpScmCompiler::compile_with_flags(chained, snap, kOPT_DEFAULT);
        auto unfused_c = ImpScmCompiler::compile_with_flags(chained, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
        assert(count_opcode(fused_c.code_words, Opcode::OP_WALK_MORSEL) == 1u);
        assert(count_opcode(fused_c.code_words, Opcode::OP_NODE_FILTER) == 1u);
        auto out_f = exec_frontier_ids(fused_c, snap);
        auto out_u = exec_frontier_ids(unfused_c, snap);
        assert(out_f == out_u);
        assert(!out_f.empty() && out_f.back() == 5LL);
    }

    std::cout << "  [PASS] forward walk + target-node filter fusion (Form 1, Form 2, flipped, cross-domain chained)\n";
}

// 2. Reverse walk (:rev) + target-node filter
void test_reverse_walk_filter_fusion(const impulse_snapshot_t* snap) {
    // Reverse walk from I2, I5 -> Persons:
    //   I2 <- P0 (15), P1 (25), P2 (35)
    //   I5 <- P3 (45), P4 (55)
    // Filter age > 30 -> expected {2, 3, 4}.
    const std::string src_i64 =
        "(query "
        "  (let ((items (seed \"Item\" 2 5))) "
        "    (collect :frontier-ids \"res\" "
        "      (node-filter (walk :rev \"BOUGHT\" items) (lambda (p) (> (attr p \"age\") 30))))))";

    auto fused = ImpScmCompiler::compile_with_flags(src_i64, snap, kOPT_DEFAULT);
    auto unfused = ImpScmCompiler::compile_with_flags(src_i64, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
    auto unopt = ImpScmCompiler::compile_with_flags(src_i64, snap, kOPT_NONE);

    assert(count_opcode(fused.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    assert(count_opcode_subop(fused.code_words, Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_REV) == 1u);
    assert(count_opcode(fused.code_words, Opcode::OP_WALK) == 0u);
    assert(count_opcode(fused.code_words, Opcode::OP_NODE_FILTER) == 0u);

    const std::vector<int64_t> expected_i64 = {2, 3, 4};
    assert(exec_frontier_ids(fused, snap) == expected_i64);
    assert(exec_frontier_ids(unfused, snap) == expected_i64);
    assert(exec_frontier_ids(unopt, snap) == expected_i64);

    // Also test float target-node attribute on reverse walk: rating >= 3.5 -> {2, 3, 4}
    const std::string src_f64 =
        "(query "
        "  (let ((items (seed \"Item\" 2 5))) "
        "    (collect :frontier-ids \"res\" "
        "      (node-filter (walk :rev \"BOUGHT\" items) (lambda (p) (>= (attr p \"rating\") 3.5))))))";
    auto fused_f64 = ImpScmCompiler::compile_with_flags(src_f64, snap, kOPT_DEFAULT);
    auto unfused_f64 = ImpScmCompiler::compile_with_flags(src_f64, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
    assert(count_opcode_subop(fused_f64.code_words, Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_REV) == 1u);
    assert(exec_frontier_ids(fused_f64, snap) == expected_i64);
    assert(exec_frontier_ids(unfused_f64, snap) == expected_i64);

    std::cout << "  [PASS] reverse walk (:rev) + target-node filter fusion (I64 + F64)\n";
}

// 3. Nullable target-node attribute (= and !=): 3VL NULL exclusion matches unfused
void test_nullable_target_attr_3vl(const impulse_snapshot_t* snap) {
    // Walk from all Persons -> all Items {0, 1, 2, 3, 4, 5}.
    // opt_tag: 0->10, 1->20, 2->NULL, 3->20, 4->NULL, 5->10.
    //   = 10  -> {0, 5}   (NULLs 2, 4 excluded)
    //   != 10 -> {1, 3}   (NULLs 2, 4 excluded under 3VL!)
    const std::string src_eq =
        "(query "
        "  (collect :frontier-ids \"res\" "
        "    (node-filter (walk :fwd \"BOUGHT\" (domain-all \"Person\")) "
        "      (lambda (u) (= (attr u \"opt_tag\") 10)))))";

    const std::string src_ne =
        "(query "
        "  (collect :frontier-ids \"res\" "
        "    (node-filter (walk :fwd \"BOUGHT\" (domain-all \"Person\")) "
        "      (lambda (u) (!= (attr u \"opt_tag\") 10)))))";

    auto fused_eq = ImpScmCompiler::compile_with_flags(src_eq, snap, kOPT_DEFAULT);
    auto unfused_eq = ImpScmCompiler::compile_with_flags(src_eq, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
    auto unopt_eq = ImpScmCompiler::compile_with_flags(src_eq, snap, kOPT_NONE);

    assert(count_opcode(fused_eq.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    assert(count_opcode(fused_eq.code_words, Opcode::OP_WALK) == 0u);
    assert(count_opcode(fused_eq.code_words, Opcode::OP_NODE_FILTER) == 0u);

    const std::vector<int64_t> expected_eq = {0, 5};
    assert(exec_frontier_ids(fused_eq, snap) == expected_eq);
    assert(exec_frontier_ids(unfused_eq, snap) == expected_eq);
    assert(exec_frontier_ids(unopt_eq, snap) == expected_eq);

    auto fused_ne = ImpScmCompiler::compile_with_flags(src_ne, snap, kOPT_DEFAULT);
    auto unfused_ne = ImpScmCompiler::compile_with_flags(src_ne, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
    auto unopt_ne = ImpScmCompiler::compile_with_flags(src_ne, snap, kOPT_NONE);

    assert(count_opcode(fused_ne.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    assert(count_opcode(fused_ne.code_words, Opcode::OP_WALK) == 0u);
    assert(count_opcode(fused_ne.code_words, Opcode::OP_NODE_FILTER) == 0u);

    const std::vector<int64_t> expected_ne = {1, 3};
    assert(exec_frontier_ids(fused_ne, snap) == expected_ne);
    assert(exec_frontier_ids(unfused_ne, snap) == expected_ne);
    assert(exec_frontier_ids(unopt_ne, snap) == expected_ne);

    std::cout << "  [PASS] nullable target-node attribute (= and !=) 3VL NULL exclusion\n";
}

// 4. Interaction with Item 4 Morsel-Block Backward DCE (filter(1 == 0) after fused walk+filter)
void test_morsel_dce_after_fused_walk_filter(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (let ((fused (node-filter (walk :fwd \"BOUGHT\" (domain-all \"Person\")) "
        "                  (lambda (u) (>= (attr u \"price\") 20))))) "
        "    (let ((dead (node-filter fused (lambda (u) (= 1 0))))) "
        "      (collect :frontier-ids \"res\" dead))))";

    auto opt = ImpScmCompiler::compile_with_flags(src, snap, kOPT_DEFAULT);
    auto no_dce = ImpScmCompiler::compile_with_flags(src, snap, kOPT_DEFAULT & ~kOPT_DCE);
    auto unopt = ImpScmCompiler::compile_with_flags(src, snap, kOPT_NONE);

    // Without DCE, the fused morsel block is emitted.
    assert(count_opcode(no_dce.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    // With DCE + Walk+Filter Fusion, the entire dead morsel collapses to 3 words:
    // OP_FSEED.empty -> OP_COLLECT -> OP_HALT.
    assert(count_opcode(opt.code_words, Opcode::OP_WALK_MORSEL) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_END) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_WALK) == 0u);
    assert(opt.code_words.size() == 3u);

    assert(exec_frontier_ids(opt, snap).empty());
    assert(exec_frontier_ids(no_dce, snap).empty());
    assert(exec_frontier_ids(unopt, snap).empty());

    std::cout << "  [PASS] interaction with Item 4 Morsel-Block Backward DCE (collapses to 3 words)\n";
}

// 5. Dynamic parameter $p RHS: fused matches unfused across multiple parameter values
void test_dynamic_param_rhs(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (param $p i64) "
        "  (let ((src (seed \"Person\" 0 1 2))) "
        "    (collect :frontier-ids \"res\" "
        "      (node-filter (walk :fwd \"BOUGHT\" src) (lambda (u) (>= (attr u \"price\") $p))))))";

    auto fused = ImpScmCompiler::compile_with_flags(src, snap, kOPT_DEFAULT);
    auto unfused = ImpScmCompiler::compile_with_flags(src, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
    auto unopt = ImpScmCompiler::compile_with_flags(src, snap, kOPT_NONE);

    assert(count_opcode(fused.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    assert(count_opcode(fused.code_words, Opcode::OP_WALK) == 0u);
    assert(count_opcode(fused.code_words, Opcode::OP_NODE_FILTER) == 0u);

    // Reachable items from P0, P1, P2: {0(10), 1(20), 2(30), 3(40), 4(50)}
    struct Case {
        int64_t p_val;
        std::vector<int64_t> expected;
    };
    const std::vector<Case> cases = {
        {10LL,  {0, 1, 2, 3, 4}},
        {25LL,  {2, 3, 4}},
        {50LL,  {4}},
        {100LL, {}},
    };

    for (const auto& c : cases) {
        impulse_vm_param_binding_t bind{};
        bind.param_id = 0u;
        bind.kind = IMPULSE_VM_PARAM_SCALAR_I64;
        bind.scalar_bits = static_cast<uint64_t>(c.p_val);

        assert(exec_frontier_ids(fused, snap, &bind, 1u) == c.expected);
        assert(exec_frontier_ids(unfused, snap, &bind, 1u) == c.expected);
        assert(exec_frontier_ids(unopt, snap, &bind, 1u) == c.expected);
    }

    std::cout << "  [PASS] dynamic parameter $p RHS parity across multiple values\n";
}

// 6. Graceful fallback when kOPT_WALK_FILTER_FUSION is OFF (and when attribute is DECIMAL)
void test_graceful_fallback(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (let ((src (seed \"Person\" 0 1))) "
        "    (collect :frontier-ids \"res\" "
        "      (node-filter (walk :fwd \"BOUGHT\" src) (lambda (u) (>= (attr u \"price\") 25))))))";

    auto unfused = ImpScmCompiler::compile_with_flags(src, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
    assert(count_opcode(unfused.code_words, Opcode::OP_WALK) == 1u);
    assert(count_opcode(unfused.code_words, Opcode::OP_NODE_FILTER) == 1u);
    assert(count_opcode(unfused.code_words, Opcode::OP_WALK_MORSEL) == 0u);
    assert(exec_frontier_ids(unfused, snap) == (std::vector<int64_t>{2, 3}));

    // Ineligible DECIMAL64 attribute with kOPT_WALK_FILTER_FUSION ON must fall back cleanly
    // without re-evaluating src or rhs.
    const std::string src_dec =
        "(query "
        "  (let ((src (seed \"Person\" 0 1))) "
        "    (collect :frontier-ids \"res\" "
        "      (node-filter (walk :fwd \"BOUGHT\" src) "
        "        (lambda (u) (>= (attr u \"dec_price\") (dec \"25.00\" 10 2)))))))";

    auto dec_on = ImpScmCompiler::compile_with_flags(src_dec, snap, kOPT_DEFAULT);
    auto dec_off = ImpScmCompiler::compile_with_flags(src_dec, snap, kOPT_DEFAULT & ~kOPT_WALK_FILTER_FUSION);
    assert(count_opcode(dec_on.code_words, Opcode::OP_WALK) == 1u);
    assert(count_opcode(dec_on.code_words, Opcode::OP_NODE_FILTER) == 1u);
    assert(count_opcode(dec_on.code_words, Opcode::OP_WALK_MORSEL) == 0u);
    assert(exec_frontier_ids(dec_on, snap) == (std::vector<int64_t>{2, 3}));
    assert(exec_frontier_ids(dec_off, snap) == (std::vector<int64_t>{2, 3}));

    std::cout << "  [PASS] graceful fallback when kOPT_WALK_FILTER_FUSION is OFF or attr is DECIMAL64\n";
}

} // namespace

int main() {
    std::cout << "Running test_impscm_walk_filter_fusion...\n";
    FusionSnapshotGuard g("test_impscm_walk_filter_fusion_fixture.imps");
    test_forward_walk_filter_fusion(g.snap);
    test_reverse_walk_filter_fusion(g.snap);
    test_nullable_target_attr_3vl(g.snap);
    test_morsel_dce_after_fused_walk_filter(g.snap);
    test_dynamic_param_rhs(g.snap);
    test_graceful_fallback(g.snap);
    std::cout << "ALL test_impscm_walk_filter_fusion PASSED!\n";
    return 0;
}
