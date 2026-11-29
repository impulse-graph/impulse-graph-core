#include "vm/impulse_impscm.hpp"
#include "vm/impulse_vm_isa.hpp"
#include "impulse_graph.h"
#include "impulse_vm.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace impulse::compiler;
using namespace impulse::vm;

namespace impulse::compiler {
void deduplicate_straight_line_pass(std::vector<uint64_t>& words);
}

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; \
            std::abort();                                                                       \
        }                                                                                       \
    } while (0)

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
        CHECK(buf != nullptr);
        std::memset(buf, 0, aligned);
        impulse_vm_status_t rc = impulse_workspace_init(buf, aligned, &ws);
        CHECK(rc == IMPULSE_VM_OK && ws != nullptr);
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

static int64_t exec_scalar_i64(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap,
    const std::vector<impulse_vm_param_binding_t>& bindings = {}
) {
    impulse_vm_validation_t vr = impulse_vm_validate(compiled.impb_bytes.data(), compiled.impb_bytes.size());
    CHECK(vr.status == IMPULSE_VM_OK);

    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    params.bindings = bindings.empty() ? nullptr : bindings.data();
    params.binding_count = static_cast<uint32_t>(bindings.size());
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, aw.ws, nullptr, 0, &out_bytes);
    CHECK(rc == IMPULSE_VM_OK);

    impulse_vm_output_view_t view{};
    CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
    CHECK(view.length == 1 && view.i64_data != nullptr);
    return view.i64_data[0];
}

static std::vector<int64_t> exec_vec_i64(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap,
    const std::vector<impulse_vm_param_binding_t>& bindings = {}
) {
    impulse_vm_validation_t vr = impulse_vm_validate(compiled.impb_bytes.data(), compiled.impb_bytes.size());
    CHECK(vr.status == IMPULSE_VM_OK);

    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    params.bindings = bindings.empty() ? nullptr : bindings.data();
    params.binding_count = static_cast<uint32_t>(bindings.size());
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, aw.ws, nullptr, 0, &out_bytes);
    CHECK(rc == IMPULSE_VM_OK);

    impulse_vm_output_view_t view{};
    CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
    if (view.length == 0) return {};
    CHECK(view.i64_data != nullptr);
    return std::vector<int64_t>(view.i64_data, view.i64_data + view.length);
}

struct TestSnapshotGuard {
    std::string path;
    impulse_snapshot_t* snap = nullptr;

    explicit TestSnapshotGuard(const std::string& filename) : path(filename) {
        uint32_t row_offsets[5] = {0, 1, 2, 3, 4};
        uint32_t col_indices[4] = {1, 2, 3, 0};
        int64_t balances[4] = {1000LL, 2000LL, 3000LL, 4000LL};
        int64_t amounts[4] = {100LL, 200LL, 300LL, 400LL};

        impulse_writer_t* w = impulse_writer_create(path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, 1, "Account") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
        CHECK(impulse_writer_add_domain_attribute_decimal64(
            w, 0, "balance", 0x15, 1, 18, 2, balances, sizeof(balances)) == IMPULSE_OK);
        CHECK(impulse_writer_add_relation(
            w, 0, 0, 0, 4, 4, 0,
            row_offsets, sizeof(row_offsets),
            col_indices, sizeof(col_indices)) == IMPULSE_OK);
        CHECK(impulse_writer_set_metadata(w, "relation.0.name", "STEP") == IMPULSE_OK);
        CHECK(impulse_writer_add_attribute_decimal64(
            w, 0, "amount", 0x15, 1, 18, 2, amounts, sizeof(amounts)) == IMPULSE_OK);
        CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);

        impulse_status_t st = IMPULSE_OK;
        snap = impulse_snapshot_open(path.c_str(), &st);
        CHECK(snap != nullptr && st == IMPULSE_OK);
    }

    ~TestSnapshotGuard() {
        if (snap) impulse_snapshot_close(snap);
        std::remove(path.c_str());
    }
};

// 1. Duplicate load-node-attr on same (domain, attr) -> 1 OP_LOAD_COLUMN when opt=true vs 2 when opt=false
void test_duplicate_load_column(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query "
        "  (let ((v1 (load-node-attr \"Account\" \"balance\"))"
        "        (v2 (load-node-attr \"Account\" \"balance\")))"
        "    (collect :vec \"sum\" (+ v1 v2))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    const size_t unopt_cols = count_opcode(unopt.code_words, Opcode::OP_LOAD_COLUMN);
    const size_t opt_cols = count_opcode(opt.code_words, Opcode::OP_LOAD_COLUMN);
    CHECK(unopt_cols == 2u);
    CHECK(opt_cols == 1u);

    auto unopt_out = exec_vec_i64(unopt, snap);
    auto opt_out = exec_vec_i64(opt, snap);
    CHECK(unopt_out.size() == 4u);
    CHECK(unopt_out == opt_out);
    CHECK(opt_out[0] == 2000LL && opt_out[1] == 4000LL && opt_out[2] == 6000LL && opt_out[3] == 8000LL);

    std::cout << "  [PASS] duplicate OP_LOAD_COLUMN deduplication (2 -> 1, identical output)\n";
}

// 2. Duplicate OP_LOAD_CONST (both inline i32 and extended i64) -> fewer OP_LOAD_CONST when opt=true
void test_duplicate_load_const(const impulse_snapshot_t* snap) {
    // Use $p parameter so arithmetic is not constant-folded away, forcing OP_LOAD_CONST emissions.
    const std::string src =
        "(query (param $p i64)"
        "  (let ((a (+ $p 777))"
        "        (b (+ $p 777))"
        "        (c (+ $p 5000000000))"
        "        (d (+ $p 5000000000)))"
        "    (collect :scalar \"out\" (+ (+ a b) (+ c d)))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    const size_t unopt_consts = count_opcode(unopt.code_words, Opcode::OP_LOAD_CONST);
    const size_t opt_consts = count_opcode(opt.code_words, Opcode::OP_LOAD_CONST);
    CHECK(unopt_consts >= 4u);
    CHECK(opt_consts < unopt_consts);
    CHECK(opt_consts == 2u);

    impulse_vm_param_binding_t pb{};
    pb.param_id = 0;
    pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
    pb.scalar_bits = static_cast<uint64_t>(10LL);

    const int64_t expected = (10LL + 777LL) * 2LL + (10LL + 5000000000LL) * 2LL;
    CHECK(exec_scalar_i64(unopt, snap, {pb}) == expected);
    CHECK(exec_scalar_i64(opt, snap, {pb}) == expected);

    std::cout << "  [PASS] duplicate OP_LOAD_CONST deduplication (" << unopt_consts
              << " -> " << opt_consts << ", identical output)\n";
}

// 3. Overwrite-safety test: R_existing and R_dup both load the same constant,
//    then R_existing is overwritten before R_dup is read -> must NOT clobber R_dup!
void test_overwrite_safety(const impulse_snapshot_t* snap) {
    // In the inner let, `c0` loads 999 into a low R-reg (say R1), `c1` loads 999 into R2 (live outer),
    // then a chain of 20 temps overwrites low R-regs (including c0's register) while c1 remains live!
    std::ostringstream oss;
    oss << "(query (param $p i64)\n"
        << "  (let ((tmp_use (+ $p 999))\n"       // 999 loaded into a temp R-reg that is freed right after
        << "        (keep_const (+ 999 0))\n"     // another 999 kept in env (or non-folded via let)
        << "        (k0 (+ $p 999))";             // another 999 in a live register
    // Now churn 20 sequential scalar temps so every free R-reg (including the first 999 reg) is overwritten!
    oss << " (t0 (+ $p 1))";
    for (int i = 1; i <= 20; ++i) {
        oss << " (t" << i << " (+ t" << (i - 1) << " " << (i + 1) << "))";
    }
    oss << ")\n"
        << "    (collect :scalar \"res\" (+ (+ tmp_use keep_const) (+ k0 t20)))))";

    auto unopt = ImpScmCompiler::compile_with_flags(oss.str(), snap, kOPT_REGISTER_REUSE);
    auto opt = ImpScmCompiler::compile(oss.str(), snap, true);

    impulse_vm_param_binding_t pb{};
    pb.param_id = 0;
    pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
    pb.scalar_bits = static_cast<uint64_t>(5LL);

    const int64_t r_unopt = exec_scalar_i64(unopt, snap, {pb});
    const int64_t r_opt = exec_scalar_i64(opt, snap, {pb});
    // tmp_use = 1004, keep_const = 999, k0 = 1004, t20 = 5 + (1+2+...+21) = 5 + 231 = 236
    // total = 1004 + 999 + 1004 + 236 = 3243
    CHECK(r_unopt == 3243LL);
    CHECK(r_opt == 3243LL);

    // Also test overwrite safety specifically for duplicate OP_LOAD_COLUMN when first V-reg is overwritten!
    std::ostringstream voss;
    voss << "(query\n"
         << "  (let ((s1 (reduce :sum (load-node-attr \"Account\" \"balance\")))\n" // V0 freed after reduce
         << "        (v_keep (load-node-attr \"Account\" \"balance\"))";           // V_keep must survive churn
    voss << " (vt0 (load-node-attr \"Account\" \"balance\"))";
    for (int i = 1; i <= 10; ++i) {
        voss << " (vt" << i << " (+ vt" << (i - 1) << " (dec \"1.00\" 10 2)))";
    }
    voss << ")\n"
         << "    (collect :scalar \"vres\" (+ s1 (+ (reduce :sum v_keep) (reduce :sum vt10))))))";

    auto v_unopt = ImpScmCompiler::compile_with_flags(voss.str(), snap, kOPT_REGISTER_REUSE);
    auto v_opt = ImpScmCompiler::compile(voss.str(), snap, true);

    const int64_t vr_unopt = exec_scalar_i64(v_unopt, snap);
    const int64_t vr_opt = exec_scalar_i64(v_opt, snap);
    // sum(balance) = 10000; vt10 = balance + 1000 per node => sum = 14000; total = 10000 + 10000 + 14000 = 34000
    CHECK(vr_unopt == 34000LL);
    CHECK(vr_opt == 34000LL);

    std::cout << "  [PASS] overwrite-safety (R-bank & V-bank duplicate loads with intervening overwrite)\n";
}

// 4. Bailout safety on morsel program (contains OP_WALK_MORSEL / OP_MORSEL_END)
void test_morsel_bailout_safety(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query\n"
        "  (let ((acc (vec-fill \"Account\" (decimal 18 2) 0))\n"
        "        (f_all (domain-all \"Account\")))\n"
        "    (edge-stream :fwd \"STEP\" f_all (lambda (u v e)\n"
        "      (scatter-add acc v (edge-attr e \"amount\"))))\n"
        "    (collect :vec \"out\" acc)))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    auto u_out = exec_vec_i64(unopt, snap);
    auto o_out = exec_vec_i64(opt, snap);
    CHECK(u_out == o_out);
    CHECK(o_out.size() == 4u);
    CHECK(o_out[0] == 400LL && o_out[1] == 100LL && o_out[2] == 200LL && o_out[3] == 300LL);

    std::cout << "  [PASS] morsel bailout safety\n";
}

// 5. Self-move (OP_MOV) elimination: strips R/F/V no-op self-moves, preserves real moves and CLEAR_R
void test_self_move_elimination() {
    VmProgramBuilder pb;
    pb.emit_load_const_i64(0, 42LL);
    pb.emit(Opcode::OP_MOV, subop::kMOV_R, 0, 0, 0, 0, 0, 0);        // self-move R0 <- R0 (strip)
    pb.emit(Opcode::OP_MOV, subop::kMOV_F, 0, 2, 2, 0, 0, 0);        // self-move F2 <- F2 (strip)
    pb.emit(Opcode::OP_MOV, subop::kMOV_V, 0, 3, 3, 0, 0, 0);        // self-move V3 <- V3 (strip)
    pb.emit(Opcode::OP_MOV, subop::kMOV_R, 0, 1, 0, 0, 0, 0);        // real move R1 <- R0 (keep)
    pb.emit(Opcode::OP_MOV, subop::kMOV_CLEAR_R, 0, 0, 0, 0, 0, 0);  // clear R0 (keep)
    pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 1, 0, 0, 0, 0);
    pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);

    std::vector<uint64_t> raw = pb.words();
    std::vector<uint64_t> deduped = raw;
    deduplicate_straight_line_pass(deduped);

    CHECK(deduped.size() == raw.size() - 3u);
    CHECK(count_opcode(deduped, Opcode::OP_MOV) == 2u);

    std::cout << "  [PASS] self-move (OP_MOV) elimination (3 stripped, 2 real/clear preserved)\n";
}

// 6. FLAG_ACCUM preservation: OP_LOAD_CONST targeting a FLAG_ACCUM register must never be elided
void test_flag_accum_preservation() {
    VmProgramBuilder pb;
    pb.emit_load_const_i64(0, 10LL);
    pb.emit_load_const_i64(1, 10LL);
    pb.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_ADD, FLAG_ACCUM, 1, 0, 0, 0, 0);
    pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 1, 0, 0, 0, 0);
    pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);

    std::vector<uint64_t> deduped = pb.words();
    deduplicate_straight_line_pass(deduped);

    CHECK(count_opcode(deduped, Opcode::OP_LOAD_CONST) == 2u);

    std::cout << "  [PASS] FLAG_ACCUM target OP_LOAD_CONST preservation\n";
}

// 7. OP_ASSERT zf_set / zf_clear bailout: deduplication must bail out unchanged
void test_assert_zf_bailout() {
    for (uint8_t assert_subop : {subop::kASSERT_ZF_SET, subop::kASSERT_ZF_CLEAR}) {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(0, 7LL);
        pb.emit_load_const_i64(1, 7LL);
        pb.emit(Opcode::OP_MOV, subop::kMOV_R, 0, 0, 0, 0, 0, 0);
        pb.emit(Opcode::OP_ASSERT, assert_subop, 0, 0, 0, 0, 0, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);

        std::vector<uint64_t> raw = pb.words();
        std::vector<uint64_t> out = raw;
        deduplicate_straight_line_pass(out);

        CHECK(out == raw);
    }

    std::cout << "  [PASS] OP_ASSERT zf_set / zf_clear bailout unchanged\n";
}

} // namespace

int main() {
    std::cout << "Running ImpScm CSE & Peephole Deduplication tests...\n";
    TestSnapshotGuard guard("test_impscm_cse_peephole_snap.imps");

    test_duplicate_load_column(guard.snap);
    test_duplicate_load_const(guard.snap);
    test_overwrite_safety(guard.snap);
    test_morsel_bailout_safety(guard.snap);
    test_self_move_elimination();
    test_flag_accum_preservation();
    test_assert_zf_bailout();

    std::cout << "ALL ImpScm CSE & Peephole Deduplication tests PASSED!\n";
    return 0;
}
