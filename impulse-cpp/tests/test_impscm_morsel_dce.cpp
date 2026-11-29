#undef NDEBUG
#include <cassert>

#include "vm/impulse_impscm.hpp"
#include "vm/impulse_vm_isa.hpp"
#include "impulse_graph.h"
#include "impulse_vm.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using namespace impulse::compiler;
using namespace impulse::vm;

namespace impulse::compiler {
void eliminate_dead_code_pass(std::vector<uint64_t>& words);
}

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

static void exec_program(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap,
    AlignedWorkspace& aw
) {
    impulse_vm_validation_t vr = impulse_vm_validate(compiled.impb_bytes.data(), compiled.impb_bytes.size());
    assert(vr.status == IMPULSE_VM_OK);

    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, aw.ws, nullptr, 0, &out_bytes);
    assert(rc == IMPULSE_VM_OK);
}

static std::vector<int64_t> read_frontier_ids_output(AlignedWorkspace& aw, uint32_t slot) {
    impulse_vm_output_view_t view{};
    assert(impulse_vm_get_output(aw.ws, slot, &view) != 0);
    if (view.length == 0) return {};
    assert(view.i64_data != nullptr);
    return std::vector<int64_t>(view.i64_data, view.i64_data + view.length);
}

static std::vector<double> read_vec_f64_output(AlignedWorkspace& aw, uint32_t slot) {
    impulse_vm_output_view_t view{};
    assert(impulse_vm_get_output(aw.ws, slot, &view) != 0);
    if (view.length == 0) return {};
    assert(view.f64_data != nullptr);
    return std::vector<double>(view.f64_data, view.f64_data + view.length);
}

static int64_t read_scalar_i64_output(AlignedWorkspace& aw, uint32_t slot) {
    impulse_vm_output_view_t view{};
    assert(impulse_vm_get_output(aw.ws, slot, &view) != 0);
    assert(view.length == 1 && view.i64_data != nullptr);
    return view.i64_data[0];
}

struct TestSnapshotGuard {
    std::string path;
    impulse_snapshot_t* snap = nullptr;

    explicit TestSnapshotGuard(const std::string& filename) : path(filename) {
        uint32_t row_offsets[5] = {0, 1, 2, 3, 4};
        uint32_t col_indices[4] = {1, 2, 3, 0};
        double weights[4] = {5.0, 15.0, 25.0, 35.0};
        int64_t amounts[4] = {100LL, 200LL, 300LL, 400LL};
        int64_t node_vals[4] = {0LL, 10LL, 20LL, 30LL};

        impulse_writer_t* w = impulse_writer_create(path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        assert(w != nullptr);
        assert(impulse_writer_add_domain(w, 0, 1, "Account") == IMPULSE_OK);
        assert(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
        assert(impulse_writer_add_domain_attribute(
            w, 0, "val", 0x04, 1, node_vals, sizeof(node_vals), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_relation(
            w, 0, 0, 0, 4, 4, 0,
            row_offsets, sizeof(row_offsets),
            col_indices, sizeof(col_indices)) == IMPULSE_OK);
        assert(impulse_writer_set_metadata(w, "relation.0.name", "STEP") == IMPULSE_OK);
        assert(impulse_writer_add_attribute(
            w, 0, "weight", 0x07, 1, weights, sizeof(weights), nullptr, 0) == IMPULSE_OK);
        assert(impulse_writer_add_attribute_decimal64(
            w, 0, "amount", 0x15, 1, 18, 2, amounts, sizeof(amounts)) == IMPULSE_OK);
        assert(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);

        impulse_status_t st = IMPULSE_OK;
        snap = impulse_snapshot_open(path.c_str(), &st);
        assert(snap != nullptr && st == IMPULSE_OK);
    }

    ~TestSnapshotGuard() {
        if (snap) impulse_snapshot_close(snap);
        std::remove(path.c_str());
    }
};

// 1. Dead edge-stream (yield-frontier) before filter(1 == 0) ->
//    OP_WALK_MORSEL, OP_MORSEL_COMMIT, OP_MORSEL_END all eliminated, 3 words remain
//    (OP_FSEED.empty -> OP_COLLECT -> OP_HALT), execution matches opt=false.
void test_dead_edge_stream_yield_before_false_filter(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query\n"
        "  (let ((f_all (domain-all \"Account\"))\n"
        "        (f_out (seed \"Account\" 0)))\n"
        "    (edge-stream :fwd \"STEP\" f_all (lambda (u v e)\n"
        "      (where (> (edge-attr e \"weight\") 0.0))\n"
        "      (yield-frontier f_out v)))\n"
        "    (let ((f_dead (node-filter f_out (lambda (n) (= 1 0)))))\n"
        "      (collect :frontier-ids \"res\" f_dead))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    assert(count_opcode(unopt.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    assert(count_opcode(unopt.code_words, Opcode::OP_MORSEL_COMMIT) == 1u);
    assert(count_opcode(unopt.code_words, Opcode::OP_MORSEL_END) == 1u);

    assert(count_opcode(opt.code_words, Opcode::OP_WALK_MORSEL) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_COMMIT) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_END) == 0u);
    assert(opt.code_words.size() == 3u);
    assert(static_cast<Opcode>(IMP_OPCODE(opt.code_words[0])) == Opcode::OP_FSEED);
    assert(IMP_SUBOP(opt.code_words[0]) == subop::kFSEED_EMPTY);
    assert(static_cast<Opcode>(IMP_OPCODE(opt.code_words[1])) == Opcode::OP_COLLECT);
    assert(static_cast<Opcode>(IMP_OPCODE(opt.code_words[2])) == Opcode::OP_HALT);

    AlignedWorkspace aw_u, aw_o;
    exec_program(unopt, snap, aw_u);
    exec_program(opt, snap, aw_o);
    auto ids_u = read_frontier_ids_output(aw_u, 0);
    auto ids_o = read_frontier_ids_output(aw_o, 0);
    assert(ids_u.empty());
    assert(ids_o == ids_u);

    std::cout << "  [PASS] 1. dead edge-stream (yield-frontier) before filter(1 == 0) -> 3 words\n";
}

// 2. Dead edge-stream (scatter-add) -> morsel + pre-morsel OP_VEC_INIT + hoisted OP_LOAD_CONST all eliminated.
void test_dead_edge_stream_scatter_add(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query\n"
        "  (let ((f_all (domain-all \"Account\"))\n"
        "        (acc (vec-fill \"Account\" f64 0.0)))\n"
        "    (edge-stream :fwd \"STEP\" f_all (lambda (u v e)\n"
        "      (where (> (edge-attr e \"weight\") 10.0))\n"
        "      (scatter-add acc v (edge-attr e \"weight\"))))\n"
        "    (collect :scalar \"ok\" 42)))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    assert(count_opcode(unopt.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    assert(count_opcode(unopt.code_words, Opcode::OP_VEC_INIT) == 1u);
    assert(count_opcode(unopt.code_words, Opcode::OP_LOAD_CONST) >= 2u);

    assert(count_opcode(opt.code_words, Opcode::OP_WALK_MORSEL) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_COMMIT) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_END) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_VEC_INIT) == 0u);
    assert(count_opcode(opt.code_words, Opcode::OP_LOAD_CONST) == 1u); // only 42 remains

    AlignedWorkspace aw_u, aw_o;
    exec_program(unopt, snap, aw_u);
    exec_program(opt, snap, aw_o);
    assert(read_scalar_i64_output(aw_u, 0) == 42LL);
    assert(read_scalar_i64_output(aw_o, 0) == 42LL);

    std::cout << "  [PASS] 2. dead edge-stream (scatter-add) eliminates morsel + VEC_INIT + hoisted LOAD_CONST\n";
}

// 3. Live edge-stream (yield-frontier + scatter-add) alongside dead edge-stream ->
//    live preserved with exact opt=false parity, dead eliminated.
void test_live_and_dead_edge_streams(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query\n"
        "  (let ((f_all (domain-all \"Account\"))\n"
        "        (dead_acc (vec-fill \"Account\" f64 0.0))\n"
        "        (live_f (empty-frontier \"Account\"))\n"
        "        (live_acc (vec-fill \"Account\" f64 0.0)))\n"
        "    (edge-stream :fwd \"STEP\" f_all (lambda (u v e)\n"
        "      (where (> (edge-attr e \"weight\") 10.0))\n"
        "      (scatter-add dead_acc v (edge-attr e \"weight\"))))\n"
        "    (edge-stream :fwd \"STEP\" f_all (lambda (u v e)\n"
        "      (where (> (edge-attr e \"weight\") 10.0))\n"
        "      (yield-frontier live_f v)\n"
        "      (scatter-add live_acc v (edge-attr e \"weight\"))))\n"
        "    (collect :frontier-ids \"nodes\" live_f)\n"
        "    (collect :vec \"weights\" live_acc)))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    assert(count_opcode(unopt.code_words, Opcode::OP_WALK_MORSEL) == 2u);
    assert(count_opcode(unopt.code_words, Opcode::OP_MORSEL_END) == 2u);
    assert(count_opcode(unopt.code_words, Opcode::OP_VEC_INIT) == 2u);

    assert(count_opcode(opt.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_END) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_VEC_INIT) == 1u);

    AlignedWorkspace aw_u, aw_o;
    exec_program(unopt, snap, aw_u);
    exec_program(opt, snap, aw_o);

    auto ids_u = read_frontier_ids_output(aw_u, 0);
    auto ids_o = read_frontier_ids_output(aw_o, 0);
    auto vec_u = read_vec_f64_output(aw_u, 1);
    auto vec_o = read_vec_f64_output(aw_o, 1);

    assert(ids_u == ids_o);
    assert(vec_u == vec_o);
    // Edges with weight > 10: (1->2, w=15), (2->3, w=25), (3->0, w=35)
    assert(ids_o.size() == 3u);
    assert(ids_o[0] == 0LL && ids_o[1] == 2LL && ids_o[2] == 3LL);
    assert(vec_o.size() == 4u);
    assert(vec_o[0] == 35.0 && vec_o[1] == 0.0 && vec_o[2] == 15.0 && vec_o[3] == 25.0);

    std::cout << "  [PASS] 3. live edge-stream preserved alongside eliminated dead edge-stream\n";
}

// 4. OP_SPILL / OP_RELOAD around dead morsel (pass-level test):
//    (a) spilled F8 dead downstream -> OP_FSEED + OP_SPILL + morsel + OP_RELOAD all eliminated.
//    (b) spilled F8 live downstream -> morsel eliminated, OP_FSEED + OP_SPILL + OP_RELOAD preserved.
void test_spill_reload_around_dead_morsel() {
    auto build_case = [](bool collect_f8) {
        VmProgramBuilder pb;
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);   // F0 = {0} (morsel src)
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 2, 0, 0, 0, 0, 0);        // F2 = empty (dead commit dst)
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 8, 0, 0, 0, 0, 0);   // F8 = outer live frontier
        pb.emit_u16(Opcode::OP_SPILL, subop::kSPILL_F, 0, 0, 8, 0, 0, 0, 0);            // spill F8 -> slot 0
        pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 2);
        pb.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER, 0, 2, 9, 0, 0, 0);
        pb.emit_u16(Opcode::OP_MORSEL_END, subop::kMORSEL_END_END, 0, 0, 0, 0, 0, 0, 2);
        pb.emit_u16(Opcode::OP_RELOAD, subop::kRELOAD_F, 0, 8, 0, 0, 0, 0, 0);          // reload slot 0 -> F8
        if (collect_f8) {
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 8, 0, 0, 0, 0);
        }
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        return pb.words();
    };

    // 4a: F8 dead downstream -> everything except OP_HALT eliminated
    {
        auto words = build_case(false);
        eliminate_dead_code_pass(words);
        assert(count_opcode(words, Opcode::OP_SPILL) == 0u);
        assert(count_opcode(words, Opcode::OP_RELOAD) == 0u);
        assert(count_opcode(words, Opcode::OP_WALK_MORSEL) == 0u);
        assert(count_opcode(words, Opcode::OP_MORSEL_END) == 0u);
        assert(count_opcode(words, Opcode::OP_FSEED) == 0u);
        assert(words.size() == 1u);
        assert(static_cast<Opcode>(IMP_OPCODE(words[0])) == Opcode::OP_HALT);
    }

    // 4b: F8 live downstream -> morsel + F0 + F2 eliminated, F8 + OP_SPILL + OP_RELOAD + OP_COLLECT preserved
    {
        auto words = build_case(true);
        eliminate_dead_code_pass(words);
        assert(count_opcode(words, Opcode::OP_WALK_MORSEL) == 0u);
        assert(count_opcode(words, Opcode::OP_MORSEL_COMMIT) == 0u);
        assert(count_opcode(words, Opcode::OP_MORSEL_END) == 0u);
        assert(count_opcode(words, Opcode::OP_FSEED) == 1u);
        assert(count_opcode(words, Opcode::OP_SPILL) == 1u);
        assert(count_opcode(words, Opcode::OP_RELOAD) == 1u);
        assert(count_opcode(words, Opcode::OP_COLLECT) == 1u);
        assert(words.size() == 5u);
    }

    std::cout << "  [PASS] 4. OP_SPILL/OP_RELOAD around dead morsel (dead & live F8 cases)\n";
}

// 5. Side-effecting ops inside morsel (SCATTER_ADD_CHK and OP_ASSERT):
//    morsel preserved even when commit target is unused.
void test_side_effecting_morsel_preserved(const impulse_snapshot_t* snap) {
    // 5a. Pass-level: OP_MORSEL_COMMIT with kMORSEL_COMMIT_SCATTER_ADD_CHK (subop 9)
    {
        VmProgramBuilder pb;
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
        pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_I64, 0, 1, 0, 0, 0, 0, 0);
        pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 3);
        pb.emit_u16(Opcode::OP_GATHER_EDGE_ATTR, subop::kGATHER_EDGE_ATTR_VEC, 0, 12, 10, 0, 0, 0, 1);
        pb.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD_CHK, 0, 1, 9, 12, 0, 0);
        pb.emit_u16(Opcode::OP_MORSEL_END, subop::kMORSEL_END_END, 0, 0, 0, 0, 0, 0, 3);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);

        auto words = pb.words();
        const size_t orig_size = words.size();
        eliminate_dead_code_pass(words);
        assert(words.size() == orig_size);
        assert(count_opcode(words, Opcode::OP_WALK_MORSEL) == 1u);
        assert(count_opcode(words, Opcode::OP_MORSEL_COMMIT) == 1u);
        assert(count_opcode(words, Opcode::OP_MORSEL_END) == 1u);
        assert(count_opcode(words, Opcode::OP_VEC_INIT) == 1u);
    }

    // 5b. End-to-end ImpScheme: decimal scatter-add emits SCATTER_ADD_CHK -> preserved even when acc unused
    {
        const std::string src =
            "(query\n"
            "  (let ((f_all (domain-all \"Account\"))\n"
            "        (acc (vec-fill \"Account\" (decimal 18 2) 0)))\n"
            "    (edge-stream :fwd \"STEP\" f_all (lambda (u v e)\n"
            "      (scatter-add acc v (edge-attr e \"amount\"))))\n"
            "    (collect :scalar \"ok\" 7)))";

        auto opt = ImpScmCompiler::compile(src, snap, true);
        assert(count_opcode(opt.code_words, Opcode::OP_WALK_MORSEL) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_COMMIT) == 1u);
        assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_END) == 1u);

        AlignedWorkspace aw;
        exec_program(opt, snap, aw);
        assert(read_scalar_i64_output(aw, 0) == 7LL);
    }

    // 5c. Pass-level: OP_ASSERT inside morsel whose yield target is unused -> morsel & R1 preserved
    {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(1, 1LL);                                                 // R1 = 1 (read by OP_ASSERT)
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);          // F0 = all (morsel src)
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 2, 0, 0, 0, 0, 0);        // F2 = empty (unused commit dst)
        pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 3);
        pb.emit(Opcode::OP_ASSERT, subop::kASSERT_TRUE_R, 0, 0, 1, 0, 0, 0);            // assert R1 != 0
        pb.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER, 0, 2, 9, 0, 0, 0);
        pb.emit_u16(Opcode::OP_MORSEL_END, subop::kMORSEL_END_END, 0, 0, 0, 0, 0, 0, 3);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);

        auto words = pb.words();
        const size_t orig_size = words.size();
        eliminate_dead_code_pass(words);
        assert(words.size() == orig_size);
        assert(count_opcode(words, Opcode::OP_WALK_MORSEL) == 1u);
        assert(count_opcode(words, Opcode::OP_ASSERT) == 1u);
        assert(count_opcode(words, Opcode::OP_LOAD_CONST) == 1u);
    }

    std::cout << "  [PASS] 5. side-effecting ops inside morsel (SCATTER_ADD_CHK & OP_ASSERT) preserved\n";
}

// 6. Regression for Finding 3: env-bound empty-frontier mutated by yield-frontier inside edge-stream
//    must NOT be treated as known_empty by subsequent node-filter.
void test_mutated_empty_frontier_node_filter(const impulse_snapshot_t* snap) {
    const std::string src =
        "(query\n"
        "  (let ((outF (empty-frontier \"Account\")))\n"
        "    (edge-stream :fwd \"STEP\" (seed \"Account\" 0) (lambda (u v e)\n"
        "      (yield-frontier outF v)))\n"
        "    (collect :frontier-ids \"res\"\n"
        "      (node-filter outF (lambda (u) (> (attr u \"val\") 0))))))";

    auto unopt = ImpScmCompiler::compile(src, snap, false);
    auto opt = ImpScmCompiler::compile(src, snap, true);

    assert(count_opcode(opt.code_words, Opcode::OP_WALK_MORSEL) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_COMMIT) == 1u);
    assert(count_opcode(opt.code_words, Opcode::OP_MORSEL_END) == 1u);

    AlignedWorkspace aw_u, aw_o;
    exec_program(unopt, snap, aw_u);
    exec_program(opt, snap, aw_o);
    auto ids_u = read_frontier_ids_output(aw_u, 0);
    auto ids_o = read_frontier_ids_output(aw_o, 0);
    assert(ids_u.size() == 1u && ids_u[0] == 1LL);
    assert(ids_o == ids_u);

    std::cout << "  [PASS] 6. env-bound empty-frontier mutated by yield-frontier preserved across node-filter\n";
}

// 7. Regression for Findings 1 & 2: OP_MORSEL_COMMIT kMORSEL_COMMIT_YIELD_LANE_OR (subop == 1)
//    targets F[dst] (not V[dst]) and reads R[s2] when FLAG_SCALAR_RHS is set.
void test_yield_lane_or_liveness_and_scalar_rhs() {
    // 7a. F2 live, V2 dead, FLAG_SCALAR_RHS reading R1 -> morsel + OP_LOAD_CONST(R1) + F0/F2 preserved
    {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(1, 3LL);                                                 // R1 = lane mask
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);   // F0 = {0} (morsel src)
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 2, 0, 0, 0, 0, 0);        // F2 = empty (commit dst)
        pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 2);
        pb.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_LANE_OR,
                FLAG_SCALAR_RHS, 2, 9, 1, 0, 0);                                        // F2 |= (V9, R1)
        pb.emit_u16(Opcode::OP_MORSEL_END, subop::kMORSEL_END_END, 0, 0, 0, 0, 0, 0, 2);
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 2, 0, 0, 0, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);

        auto words = pb.words();
        const size_t orig_size = words.size();
        eliminate_dead_code_pass(words);
        assert(words.size() == orig_size);
        assert(count_opcode(words, Opcode::OP_WALK_MORSEL) == 1u);
        assert(count_opcode(words, Opcode::OP_MORSEL_COMMIT) == 1u);
        assert(count_opcode(words, Opcode::OP_MORSEL_END) == 1u);
        assert(count_opcode(words, Opcode::OP_LOAD_CONST) == 1u);
        assert(count_opcode(words, Opcode::OP_FSEED) == 2u);
    }

    // 7b. F2 dead, V2 live -> YIELD_LANE_OR targets F2, NOT V2, so morsel + R1 eliminated, V2 preserved
    {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(1, 3LL);                                                 // R1 = lane mask (dead)
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);   // F0 (dead)
        pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 2, 0, 0, 0, 0, 0);        // F2 (dead)
        pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_F64, 0, 2, 0, 0, 0, 0, 0);// V2 (live)
        pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 2);
        pb.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_LANE_OR,
                FLAG_SCALAR_RHS, 2, 9, 1, 0, 0);
        pb.emit_u16(Opcode::OP_MORSEL_END, subop::kMORSEL_END_END, 0, 0, 0, 0, 0, 0, 2);
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 2, 0, 0, 0, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);

        auto words = pb.words();
        eliminate_dead_code_pass(words);
        assert(count_opcode(words, Opcode::OP_WALK_MORSEL) == 0u);
        assert(count_opcode(words, Opcode::OP_MORSEL_COMMIT) == 0u);
        assert(count_opcode(words, Opcode::OP_MORSEL_END) == 0u);
        assert(count_opcode(words, Opcode::OP_LOAD_CONST) == 0u);
        assert(count_opcode(words, Opcode::OP_FSEED) == 0u);
        assert(count_opcode(words, Opcode::OP_VEC_INIT) == 1u);
        assert(count_opcode(words, Opcode::OP_COLLECT) == 1u);
        assert(words.size() == 3u);
    }

    std::cout << "  [PASS] 7. OP_MORSEL_COMMIT kMORSEL_COMMIT_YIELD_LANE_OR F[dst] liveness & R[s2] propagation\n";
}

} // namespace

int main() {
    std::cout << "Running ImpScheme Morsel-Block Backward DCE tests...\n";
    TestSnapshotGuard guard("test_impscm_morsel_dce_fixture.imps");
    test_dead_edge_stream_yield_before_false_filter(guard.snap);
    test_dead_edge_stream_scatter_add(guard.snap);
    test_live_and_dead_edge_streams(guard.snap);
    test_spill_reload_around_dead_morsel();
    test_side_effecting_morsel_preserved(guard.snap);
    test_mutated_empty_frontier_node_filter(guard.snap);
    test_yield_lane_or_liveness_and_scalar_rhs();
    std::cout << "ALL ImpScheme Morsel-Block Backward DCE tests passed!\n";
    return 0;
}
