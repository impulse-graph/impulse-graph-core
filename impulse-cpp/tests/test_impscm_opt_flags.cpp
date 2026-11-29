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
#include <stdexcept>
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

static uint8_t max_dst_r_in_words(const std::vector<uint64_t>& words) {
    uint8_t max_r = 0;
    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const auto op = static_cast<Opcode>(IMP_OPCODE(w));
        const uint8_t flags = IMP_FLAGS(w);
        if (op == Opcode::OP_LOAD_CONST || op == Opcode::OP_SCALAR_INT_ALU) {
            const uint8_t dst = IMP_DST(w);
            if (dst > max_r) max_r = dst;
        }
        i += ((flags & FLAG_EXTENDED) != 0u && i + 1u < words.size()) ? 2u : 1u;
    }
    return max_r;
}

static std::vector<int64_t> exec_frontier_ids_bytes(
    const uint8_t* impb_bytes,
    size_t impb_len,
    const impulse_snapshot_t* snap
) {
    impulse_vm_validation_t vr = impulse_vm_validate(impb_bytes, impb_len);
    assert(vr.status == IMPULSE_VM_OK);

    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        impb_bytes, impb_len,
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

static int64_t exec_scalar_i64(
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
    assert(view.length == 1 && view.i64_data != nullptr);
    return view.i64_data[0];
}

struct OptFlagsSnapshotGuard {
    std::string path;
    impulse_snapshot_t* snap = nullptr;

    explicit OptFlagsSnapshotGuard(const std::string& filename) : path(filename) {
        const int64_t idx_a_vals[8]   = {5, 10, 15, 20, 25, 30, 35, 40};
        const int64_t unidx_c_vals[8] = {5,  2, 15,  4,  5,  6, 35,  8};
        const uint32_t row_offsets[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
        const uint32_t col_indices[8] = {1, 2, 3, 4, 5, 6, 7, 0};

        impulse_writer_t* w = impulse_writer_create(path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        assert(w != nullptr);
        assert(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
        assert(impulse_writer_set_domain_node_count(w, 0, 8) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "idx_a", 0x04, 1, idx_a_vals, sizeof(idx_a_vals), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "unidx_c", 0x04, 1, unidx_c_vals, sizeof(unidx_c_vals), nullptr, 0) == IMPULSE_OK);

        void* perm_a = nullptr;
        size_t perm_a_sz = 0;
        assert(impulse_index_build_permutation(idx_a_vals, 8, 0x04, &perm_a, &perm_a_sz) == IMPULSE_OK);
        assert(impulse_writer_add_index(w, 0, 0xFFFFu, 0, 1u, "idx_a_perm", perm_a, perm_a_sz, 0ULL) == IMPULSE_OK);
        impulse_index_free(perm_a);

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

    ~OptFlagsSnapshotGuard() {
        if (snap) impulse_snapshot_close(snap);
        std::remove(path.c_str());
    }
};

void test_constant_parity() {
    static_assert(kOPT_NONE == IMPULSE_OPT_NONE);
    static_assert(kOPT_REGISTER_REUSE == IMPULSE_OPT_REGISTER_REUSE);
    static_assert(kOPT_CSE_PEEPHOLE == IMPULSE_OPT_CSE_PEEPHOLE);
    static_assert(kOPT_INDEX_PUSHDOWN == IMPULSE_OPT_INDEX_PUSHDOWN);
    static_assert(kOPT_CONJUNCTIVE_SPLIT == IMPULSE_OPT_CONJUNCTIVE_SPLIT);
    static_assert(kOPT_DCE == IMPULSE_OPT_DCE);
    static_assert(kOPT_WALK_FILTER_FUSION == IMPULSE_OPT_WALK_FILTER_FUSION);
    static_assert(kOPT_COST_BASED_PLANNING == IMPULSE_OPT_COST_BASED_PLANNING);
    static_assert(kOPT_DEFAULT == IMPULSE_OPT_DEFAULT);
    std::cout << "  [PASS] C++ kOPT_* and C IMPULSE_OPT_* constants match identically\n";
}

void test_all_32_masks_equivalence(const impulse_snapshot_t* snap) {
    // Query exercising conjunctive split, index pushdown, CSE (duplicate literal 10),
    // DCE (unused let binding), and register reuse (multiple sequential lets).
    const std::string src =
        "(query "
        "  (let ((dead (+ 10 10)) "
        "        (f (node-filter (domain-all \"Node\") "
        "             (lambda (u) (and (>= (attr u \"idx_a\") 10) "
        "                              (<= (attr u \"idx_a\") 30) "
        "                              (< (attr u \"unidx_c\") 10)))))) "
        "    (collect :frontier-ids \"ids\" f)))";

    // idx_a in [10, 30] => nodes 1(10), 2(15), 3(20), 4(25), 5(30)
    // unidx_c < 10      => nodes 1(2), 3(4), 4(5), 5(6)
    const std::vector<int64_t> expected = {1, 3, 4, 5};

    // Verify bool compile(false/true) delegates identically to kOPT_NONE / kOPT_DEFAULT
    auto bool_off = ImpScmCompiler::compile(src, snap, false);
    auto flag_off = ImpScmCompiler::compile_with_flags(src, snap, kOPT_NONE);
    assert(bool_off.impb_bytes == flag_off.impb_bytes);

    auto bool_on = ImpScmCompiler::compile(src, snap, true);
    auto flag_on = ImpScmCompiler::compile_with_flags(src, snap, kOPT_DEFAULT);
    assert(bool_on.impb_bytes == flag_on.impb_bytes);

    for (uint64_t mask = 0ULL; mask < 32ULL; ++mask) {
        auto cpp_res = ImpScmCompiler::compile_with_flags(src, snap, mask);
        impulse_vm_validation_t vr = impulse_vm_validate(cpp_res.impb_bytes.data(), cpp_res.impb_bytes.size());
        assert(vr.status == IMPULSE_VM_OK);

        // Verify C-ABI impulse_compile_impscm_flags produces byte-exact identical .impb
        uint8_t* c_bytes = nullptr;
        size_t c_len = 0;
        char err_buf[256] = {};
        int rc = impulse_compile_impscm_flags(src.c_str(), snap, mask, &c_bytes, &c_len, err_buf, sizeof(err_buf));
        assert(rc == 0 && c_bytes != nullptr);
        assert(c_len == cpp_res.impb_bytes.size());
        assert(std::memcmp(c_bytes, cpp_res.impb_bytes.data(), c_len) == 0);

        auto got = exec_frontier_ids_bytes(c_bytes, c_len, snap);
        impulse_vm_free_bytes(c_bytes);
        assert(got == expected);
    }

    std::cout << "  [PASS] all 32 opt_flags masks validate, match C-ABI byte-for-byte, and produce identical output\n";
}

void test_individual_bit_toggles(const impulse_snapshot_t* snap) {
    // Bit 0: kOPT_REGISTER_REUSE
    {
        // Chain of 6 sequential let bindings: reuse keeps max dst R lower than monotonic allocation
        const std::string src_chain =
            "(query "
            "  (let ((a (+ 1 2)) (b (+ a 3)) (c (+ b 4)) (d (+ c 5)) (e (+ d 6)) (f (+ e 7))) "
            "    (collect :scalar \"out\" f)))";
        auto r_off = ImpScmCompiler::compile_with_flags(src_chain, snap, kOPT_NONE);
        auto r_on  = ImpScmCompiler::compile_with_flags(src_chain, snap, kOPT_REGISTER_REUSE);
        assert(exec_scalar_i64(r_off, snap) == 28);
        assert(exec_scalar_i64(r_on, snap) == 28);
        assert(max_dst_r_in_words(r_on.code_words) < max_dst_r_in_words(r_off.code_words));

        // 20 sequential bindings: succeeds with kOPT_REGISTER_REUSE, exhausts R0..R15 without it
        std::string src_deep = "(query (let ((v0 1)";
        for (int i = 1; i <= 18; ++i) {
            src_deep += " (v" + std::to_string(i) + " (+ v" + std::to_string(i - 1) + " 1))";
        }
        src_deep += ") (collect :scalar \"out\" v18)))";
        auto deep_on = ImpScmCompiler::compile_with_flags(src_deep, snap, kOPT_REGISTER_REUSE);
        assert(exec_scalar_i64(deep_on, snap) == 19);
        bool threw = false;
        try {
            (void)ImpScmCompiler::compile_with_flags(src_deep, snap, kOPT_NONE);
        } catch (const std::runtime_error& ex) {
            threw = (std::string(ex.what()).find("REGISTER_EXHAUSTION") != std::string::npos);
        }
        assert(threw);
    }

    // Bit 1: kOPT_CSE_PEEPHOLE
    {
        const std::string src_cse =
            "(query "
            "  (let ((a (+ 42 42)) (b (+ 42 42))) "
            "    (collect :scalar \"out\" (+ a b))))";
        auto cse_off = ImpScmCompiler::compile_with_flags(src_cse, snap, kOPT_NONE);
        auto cse_on  = ImpScmCompiler::compile_with_flags(src_cse, snap, kOPT_CSE_PEEPHOLE);
        assert(exec_scalar_i64(cse_off, snap) == 168);
        assert(exec_scalar_i64(cse_on, snap) == 168);
        assert(count_opcode(cse_on.code_words, Opcode::OP_LOAD_CONST) <
               count_opcode(cse_off.code_words, Opcode::OP_LOAD_CONST));
    }

    // Bit 2: kOPT_INDEX_PUSHDOWN (auto pushdown + conjunctive pushdown + explicit index-scan always on)
    {
        const std::string src_simple =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") (lambda (u) (>= (attr u \"idx_a\") 25)))))";
        auto idx_off = ImpScmCompiler::compile_with_flags(src_simple, snap, kOPT_NONE);
        auto idx_on  = ImpScmCompiler::compile_with_flags(src_simple, snap, kOPT_INDEX_PUSHDOWN);
        assert(count_opcode(idx_off.code_words, Opcode::OP_INDEX_SCAN) == 0u);
        assert(count_opcode(idx_off.code_words, Opcode::OP_NODE_FILTER) == 1u);
        assert(count_opcode(idx_on.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(count_opcode(idx_on.code_words, Opcode::OP_NODE_FILTER) == 0u);

        const std::vector<int64_t> expected = {4, 5, 6, 7};
        assert(exec_frontier_ids_bytes(idx_off.impb_bytes.data(), idx_off.impb_bytes.size(), snap) == expected);
        assert(exec_frontier_ids_bytes(idx_on.impb_bytes.data(), idx_on.impb_bytes.size(), snap) == expected);

        // Conjunctive filter with kOPT_CONJUNCTIVE_SPLIT ON, toggling kOPT_INDEX_PUSHDOWN
        const std::string src_conj =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 15) (< (attr u \"unidx_c\") 10))))))";
        auto split_only = ImpScmCompiler::compile_with_flags(src_conj, snap, kOPT_CONJUNCTIVE_SPLIT);
        auto split_idx  = ImpScmCompiler::compile_with_flags(src_conj, snap, kOPT_CONJUNCTIVE_SPLIT | kOPT_INDEX_PUSHDOWN);
        assert(count_opcode(split_only.code_words, Opcode::OP_INDEX_SCAN) == 0u);
        assert(count_opcode(split_only.code_words, Opcode::OP_NODE_FILTER) == 2u);
        assert(count_opcode(split_idx.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(count_opcode(split_idx.code_words, Opcode::OP_NODE_FILTER) == 1u);

        // Explicit (index-scan ...) ALWAYS emits OP_INDEX_SCAN even under kOPT_NONE
        const std::string src_explicit =
            "(query (collect :frontier-ids \"ids\" (index-scan \"Node\" \"idx_a\" \">=\" 25)))";
        auto exp_none = ImpScmCompiler::compile_with_flags(src_explicit, snap, kOPT_NONE);
        assert(count_opcode(exp_none.code_words, Opcode::OP_INDEX_SCAN) == 1u);
        assert(exec_frontier_ids_bytes(exp_none.impb_bytes.data(), exp_none.impb_bytes.size(), snap) == expected);
    }

    // Bit 3: kOPT_CONJUNCTIVE_SPLIT
    {
        const std::string src_conj =
            "(query "
            "  (collect :frontier-ids \"ids\" "
            "    (node-filter (domain-all \"Node\") "
            "      (lambda (u) (and (>= (attr u \"idx_a\") 15) (< (attr u \"unidx_c\") 10))))))";
        auto split_off = ImpScmCompiler::compile_with_flags(src_conj, snap, kOPT_INDEX_PUSHDOWN);
        auto split_on  = ImpScmCompiler::compile_with_flags(src_conj, snap, kOPT_CONJUNCTIVE_SPLIT);
        assert(count_opcode(split_off.code_words, Opcode::OP_NODE_FILTER) == 0u);
        assert(count_opcode(split_off.code_words, Opcode::OP_INDEX_SCAN) == 0u);
        assert(count_opcode(split_off.code_words, Opcode::OP_LOAD_COLUMN) == 2u);
        assert(count_opcode(split_on.code_words, Opcode::OP_NODE_FILTER) == 2u);
        assert(count_opcode(split_on.code_words, Opcode::OP_LOAD_COLUMN) == 0u);
    }

    // Bit 4: kOPT_DCE
    {
        const std::string src_dce =
            "(query "
            "  (let ((dead (+ 11 22))) "
            "    (collect :scalar \"out\" 99)))";
        auto dce_off = ImpScmCompiler::compile_with_flags(src_dce, snap, kOPT_NONE);
        auto dce_on  = ImpScmCompiler::compile_with_flags(src_dce, snap, kOPT_DCE);
        assert(exec_scalar_i64(dce_off, snap) == 99);
        assert(exec_scalar_i64(dce_on, snap) == 99);
        assert(count_opcode(dce_off.code_words, Opcode::OP_SCALAR_INT_ALU) == 1u);
        assert(count_opcode(dce_on.code_words, Opcode::OP_SCALAR_INT_ALU) == 0u);
    }

    std::cout << "  [PASS] each individual OptFlags bit (0..4) independently toggles its pass\n";
}

} // namespace

int main() {
    std::cout << "Running test_impscm_opt_flags...\n";
    test_constant_parity();
    OptFlagsSnapshotGuard g("test_impscm_opt_flags_fixture.imps");
    test_all_32_masks_equivalence(g.snap);
    test_individual_bit_toggles(g.snap);
    std::cout << "ALL test_impscm_opt_flags PASSED!\n";
    return 0;
}
