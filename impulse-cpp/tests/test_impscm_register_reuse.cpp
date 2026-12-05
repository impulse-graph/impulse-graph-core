#include "vm/impulse_impscm.hpp"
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
    if (rc != IMPULSE_VM_OK) {
        std::cerr << "exec_scalar_i64 failed with rc=" << static_cast<int>(rc) << "\n";
    }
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
    if (rc != IMPULSE_VM_OK) {
        std::cerr << "exec_scalar_i64 failed with rc=" << static_cast<int>(rc) << "\n";
    }
    CHECK(rc == IMPULSE_VM_OK);
    impulse_vm_output_view_t view{};
    CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
    if (view.length == 0) return {};
    CHECK(view.i64_data != nullptr);
    return std::vector<int64_t>(view.i64_data, view.i64_data + view.length);
}

static void assert_register_exhaustion(const std::string& src, const impulse_snapshot_t* snap) {
    bool threw = false;
    try {
        (void)ImpScmCompiler::compile(src, snap, true);
    } catch (const std::exception& ex) {
        threw = true;
        std::string msg = ex.what();
        CHECK(msg.find("REGISTER_EXHAUSTION") != std::string::npos);
    }
    CHECK(threw);
}

struct TestSnapshotGuard {
    std::string path;
    impulse_snapshot_t* snap = nullptr;

    explicit TestSnapshotGuard(const std::string& filename) : path(filename) {
        // 4-node cycle: 0 -> 1 -> 2 -> 3 -> 0
        uint32_t row_offsets[5] = {0, 1, 2, 3, 4};
        uint32_t col_indices[4] = {1, 2, 3, 0};
        int64_t balances[4] = {1000LL, 2000LL, 3000LL, 4000LL}; // DECIMAL(18, 2): 10.00, 20.00, 30.00, 40.00
        int64_t amounts[4] = {100LL, 200LL, 300LL, 400LL};      // DECIMAL(18, 2): 1.00, 2.00, 3.00, 4.00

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

// 1. Deep chain of 25+ sequential let-scoped walk/node-filter steps (>16 F-regs)
void test_deep_frontier_chain(const impulse_snapshot_t* snap) {
    // 26 walks alternating with node-filter (total 52 F-producing ops, 26 walks around 4-cycle => node 2)
    std::ostringstream oss;
    oss << "(query (let ((f0 (seed \"Account\" 0))";
    for (int i = 1; i <= 26; ++i) {
        oss << " (w" << i << " (walk :fwd \"STEP\" f" << (i - 1) << "))"
            << " (f" << i << " (node-filter w" << i << " \"balance\" >= (dec \"10.00\" 18 2)))";
    }
    oss << ") (collect :frontier-ids \"out\" f26)))";

    for (uint64_t flags : {kOPT_REGISTER_REUSE, kOPT_DEFAULT}) {
        auto compiled = ImpScmCompiler::compile_with_flags(oss.str(), snap, flags);
        auto ids = exec_vec_i64(compiled, snap);
        CHECK(ids.size() == 1 && ids[0] == 2LL);
    }

    // Also test 25 nested expression walks without let
    std::string nested = "(seed \"Account\" 0)";
    for (int i = 0; i < 25; ++i) {
        nested = "(walk :fwd \"STEP\" " + nested + ")";
    }
    auto compiled_nested = ImpScmCompiler::compile("(query (collect :frontier-ids \"out\" " + nested + "))", snap, true);
    auto ids_nested = exec_vec_i64(compiled_nested, snap);
    // 25 % 4 == 1
    CHECK(ids_nested.size() == 1 && ids_nested[0] == 1LL);

    std::cout << "  [PASS] deep frontier chain (26+ let-scoped walk/node-filter steps, F-bank reuse)\n";
}

// 2. Deep chain of 25+ sequential scalar arithmetic & decimal expressions (>16 R-regs)
void test_deep_scalar_chain(const impulse_snapshot_t* snap) {
    // 30 sequential non-constant i64 scalar steps using $base param (no constant folding)
    {
        std::ostringstream oss;
        oss << "(query (param $base i64) (let ((r0 $base)";
        for (int i = 1; i <= 30; ++i) {
            oss << " (r" << i << " (+ r" << (i - 1) << " " << i << "))";
        }
        oss << ") (collect :scalar \"sum\" r30)))";

        auto compiled = ImpScmCompiler::compile(oss.str(), snap, true);
        impulse_vm_param_binding_t pb{};
        pb.param_id = 0;
        pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
        pb.scalar_bits = static_cast<uint64_t>(100LL);
        // 100 + (1 + 2 + ... + 30) = 100 + 465 = 565
        CHECK(exec_scalar_i64(compiled, snap, {pb}) == 565LL);
    }

    // 25 sequential non-constant DECIMAL(18, 2) steps using $d0 param
    {
        std::ostringstream oss;
        oss << "(query (param $d0 (decimal 18 2)) (let ((d0 $d0)";
        for (int i = 1; i <= 25; ++i) {
            oss << " (d" << i << " (+ d" << (i - 1) << " (dec \"1.25\" 10 2)))";
        }
        oss << ") (collect :scalar \"dsum\" d25)))";

        auto compiled = ImpScmCompiler::compile(oss.str(), snap, true);
        impulse_vm_param_binding_t pb{};
        pb.param_id = 0;
        pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
        pb.scalar_bits = static_cast<uint64_t>(1000LL); // 10.00
        // 1000 + 25 * 125 = 4125 (41.25)
        CHECK(exec_scalar_i64(compiled, snap, {pb}) == 4125LL);
    }

    std::cout << "  [PASS] deep scalar chain (30 i64 + 25 decimal steps, R-bank reuse)\n";
}

// 3. Deep chain of 25+ sequential vector expressions (>16 V-regs)
void test_deep_vector_chain(const impulse_snapshot_t* snap) {
    std::ostringstream oss;
    oss << "(query (let ((v0 (load-node-attr \"Account\" \"balance\"))";
    for (int i = 1; i <= 26; ++i) {
        oss << " (v" << i << " (+ v" << (i - 1) << " (dec \"1.00\" 10 2)))";
    }
    oss << ") (collect :vec \"vout\" v26)))";

    for (uint64_t flags : {kOPT_REGISTER_REUSE, kOPT_DEFAULT}) {
        auto compiled = ImpScmCompiler::compile_with_flags(oss.str(), snap, flags);
        auto out = exec_vec_i64(compiled, snap);
        CHECK(out.size() == 4);
        CHECK(out[0] == 3600LL && out[1] == 4600LL && out[2] == 5600LL && out[3] == 6600LL);
    }

    std::cout << "  [PASS] deep vector chain (26 sequential vector steps, V-bank reuse)\n";
}

// 4. Outer-scope preservation test (outer let variable + shadowed variable + $param survive 20-temp inner block)
void test_outer_scope_preservation(const impulse_snapshot_t* snap) {
    std::ostringstream oss;
    oss << "(query (param $k i64)\n"
        << "  (let ((x (+ $k 7))\n"
        << "        (f_outer (seed \"Account\" 1))\n"
        << "        (v_outer (load-node-attr \"Account\" \"balance\")))\n"
        << "    (let ((before_x (+ x 1))\n"
        << "          (inner_res (let ((x 999)\n" // shadows outer x!
        << "                           (t0 (+ x 1))";
    for (int i = 1; i <= 20; ++i) {
        oss << " (t" << i << " (+ t" << (i - 1) << " 1))";
    }
    // Also churn 20 F-temps and 20 V-temps in the inner scope
    oss << " (tf0 (seed \"Account\" 0))";
    for (int i = 1; i <= 20; ++i) {
        oss << " (tf" << i << " (walk :fwd \"STEP\" tf" << (i - 1) << "))";
    }
    oss << " (tv0 (load-node-attr \"Account\" \"balance\"))";
    for (int i = 1; i <= 20; ++i) {
        oss << " (tv" << i << " (+ tv" << (i - 1) << " (dec \"0.50\" 10 2)))";
    }
    // t20 = 999 + 21 = 1020; cardinality(tf20) = 1
    oss << ") (+ t20 (cardinality tf20)))))\n"
        // Now use outer x, outer $k, outer f_outer, outer v_outer AFTER the inner block!
        << "      (collect :scalar \"res\" (+ (+ before_x x) (+ (+ $k inner_res) (+ (cardinality f_outer) (cast (reduce :sum v_outer) i64))))))))";

    auto compiled = ImpScmCompiler::compile(oss.str(), snap, true);
    impulse_vm_param_binding_t pb{};
    pb.param_id = 0;
    pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
    pb.scalar_bits = static_cast<uint64_t>(10LL);
    // $k = 10, x = 17, before_x = 18, inner_res = 1020 + 1 = 1021, card(f_outer) = 1, trunc(sum(v_outer) = 100.00) = 100
    // Wait: (cast (reduce :sum v_outer) i64) truncates scale 2 -> 100!
    // Total = (18 + 17) + (10 + 1021) + (1 + 100) = 35 + 1031 + 101 = 1167
    CHECK(exec_scalar_i64(compiled, snap, {pb}) == 1167LL);

    std::cout << "  [PASS] outer-scope preservation across shadowed 20-temp inner R/F/V blocks\n";
}

// 5. Morsel safety test: edge-stream with outer captured register + 20 pre/post temps
void test_morsel_safety(const impulse_snapshot_t* snap) {
    std::ostringstream oss;
    oss << "(query (param $bonus (decimal 18 2))\n"
        << "  (let ((p0 (dec \"1.00\" 10 2))";
    for (int i = 1; i <= 20; ++i) {
        oss << " (p" << i << " (+ p" << (i - 1) << " (dec \"0.10\" 10 2)))";
    }
    oss << " (pf0 (seed \"Account\" 0))";
    for (int i = 1; i <= 20; ++i) {
        oss << " (pf" << i << " (walk :fwd \"STEP\" pf" << (i - 1) << "))";
    }
    oss << " (pv0 (load-node-attr \"Account\" \"balance\"))";
    for (int i = 1; i <= 20; ++i) {
        oss << " (pv" << i << " (+ pv" << (i - 1) << " (dec \"1.00\" 10 2)))";
    }
    // Now allocate morsel sink acc and src frontier f_all after 20 pre-temps
    oss << " (acc (vec-fill \"Account\" (decimal 18 2) 0))\n"
        << " (f_all (domain-all \"Account\")))\n"
        << "    (edge-stream :fwd \"STEP\" f_all (lambda (u v e)\n"
        << "      (where (>= (edge-attr e \"amount\") (dec \"2.00\" 10 2)))\n"
        << "      (scatter-add acc v (+ (edge-attr e \"amount\") $bonus))))\n"
        // 20 post-morsel temps over acc (must not clobber acc before use)
        << "    (let ((q0 acc)";
    for (int i = 1; i <= 20; ++i) {
        oss << " (q" << i << " (+ q" << (i - 1) << " (dec \"0.05\" 10 2)))";
    }
    oss << ") (collect :vec \"out\" q20))))";

    auto compiled = ImpScmCompiler::compile(oss.str(), snap, true);
    impulse_vm_param_binding_t pb{};
    pb.param_id = 0;
    pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
    pb.scalar_bits = static_cast<uint64_t>(50LL); // 0.50

    // Edges: 0->1 (100, filtered out), 1->2 (200 + 50 = 250), 2->3 (300 + 50 = 350), 3->0 (400 + 50 = 450)
    // acc = [450, 0, 250, 350]
    // q20 = acc + 20 * 5 = acc + 100 = [550, 100, 350, 450]
    auto out = exec_vec_i64(compiled, snap, {pb});
    CHECK(out.size() == 4);
    CHECK(out[0] == 550LL && out[1] == 100LL && out[2] == 350LL && out[3] == 450LL);

    std::cout << "  [PASS] morsel safety (outer capture + 20 pre/post temps across R/F/V)\n";
}

// 6. True exhaustion tests (17 simultaneously live let variables all referenced at end)
void test_true_register_exhaustion(const impulse_snapshot_t* snap) {
    // 6a. 17 simultaneously live R-bank scalar variables -> must throw REGISTER_EXHAUSTION
    {
        std::ostringstream oss;
        oss << "(query (param $p i64) (let (";
        for (int i = 0; i < 17; ++i) {
            oss << " (r" << i << " (+ $p " << i << "))";
        }
        oss << ") (collect :scalar \"s\" ";
        for (int i = 0; i < 16; ++i) oss << "(+ r" << i << " ";
        oss << "r16";
        for (int i = 0; i < 16; ++i) oss << ")";
        oss << ")))";
        assert_register_exhaustion(oss.str(), snap);
    }

    // 6b. 15 simultaneously live R-bank scalar variables (plus 1 temp) -> must SUCCEED
    {
        std::ostringstream oss;
        oss << "(query (param $p i64) (let (";
        for (int i = 0; i < 14; ++i) {
            oss << " (r" << i << " (+ $p " << i << "))";
        }
        oss << ") (collect :scalar \"s\" ";
        for (int i = 0; i < 13; ++i) oss << "(+ r" << i << " ";
        oss << "r13";
        for (int i = 0; i < 13; ++i) oss << ")";
        oss << ")))";
        auto compiled = ImpScmCompiler::compile(oss.str(), snap, true);
        impulse_vm_param_binding_t pb{};
        pb.param_id = 0;
        pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
        pb.scalar_bits = static_cast<uint64_t>(10LL);
        // 14 * 10 + (0 + 1 + ... + 13) = 140 + 91 = 231
        CHECK(exec_scalar_i64(compiled, snap, {pb}) == 231LL);
    }

    // 6c. 17 simultaneously live F-bank frontier variables -> must throw REGISTER_EXHAUSTION
    {
        std::ostringstream oss;
        oss << "(query (let (";
        for (int i = 0; i < 17; ++i) {
            oss << " (f" << i << " (seed \"Account\" " << (i % 4) << "))";
        }
        oss << ") (collect :frontier-ids \"u\" ";
        for (int i = 0; i < 16; ++i) oss << "(set-union f" << i << " ";
        oss << "f16";
        for (int i = 0; i < 16; ++i) oss << ")";
        oss << ")))";
        assert_register_exhaustion(oss.str(), snap);
    }

    // 6d. 17 simultaneously live V-bank vector variables (V0..V15 all pinned during nested +) -> must throw REGISTER_EXHAUSTION: V0..V15
    {
        std::ostringstream oss;
        oss << "(query (let (";
        for (int i = 0; i < 17; ++i) {
            oss << " (v" << i << " (load-node-attr \"Account\" \"balance\"))";
        }
        oss << ") (collect :vec \"vs\" ";
        for (int i = 0; i < 16; ++i) oss << "(+ v" << i << " ";
        oss << "v16";
        for (int i = 0; i < 16; ++i) oss << ")";
        oss << ")))";
        bool threw = false;
        try {
            (void)ImpScmCompiler::compile(oss.str(), snap, true);
        } catch (const std::exception& ex) {
            threw = true;
            std::string msg = ex.what();
            CHECK(msg.find("REGISTER_EXHAUSTION: V0..V15") != std::string::npos);
        }
        CHECK(threw);
    }

    std::cout << "  [PASS] true register exhaustion (17 live R/F/V throw REGISTER_EXHAUSTION)\n";
}

// 7. Outer live F11 across edge-stream with (where ...): dynamic predicate frontier allocation
void test_morsel_outer_f11_preservation(const impulse_snapshot_t* snap) {
    // Allocate f0..f11 into F0..F11; f8 is consumed by c8 right before edge-stream,
    // while f1..f7, f9, f10, f11 remain live across edge-stream (so f11 occupies F11).
    // f11 has 3 nodes {0, 1, 3}, while (where amount >= 4.00) matches only 1 edge (3->0).
    // Dynamic predicate allocation picks F12 instead of clobbering F11.
    const std::string src =
        "(query\n"
        "  (let ((f0 (domain-all \"Account\"))\n"
        "        (f1 (seed \"Account\" 0))\n"
        "        (f2 (seed \"Account\" 1))\n"
        "        (f3 (seed \"Account\" 2))\n"
        "        (f4 (seed \"Account\" 3))\n"
        "        (f5 (seed \"Account\" 0))\n"
        "        (f6 (seed \"Account\" 1))\n"
        "        (f7 (seed \"Account\" 2))\n"
        "        (f8 (seed \"Account\" 3))\n"
        "        (f9 (seed \"Account\" 0))\n"
        "        (f10 (seed \"Account\" 1))\n"
        "        (f11 (seed \"Account\" 0 1 3))\n"
        "        (c8 (cardinality f8))\n"
        "        (acc (vec-fill \"Account\" (decimal 18 2) 0)))\n"
        "    (edge-stream :fwd \"STEP\" f0 (lambda (u v e)\n"
        "      (where (>= (edge-attr e \"amount\") (dec \"4.00\" 10 2)))\n"
        "      (scatter-add acc v (edge-attr e \"amount\"))))\n"
        "    (collect :scalar \"res\"\n"
        "      (+ (+ c8 (cast (reduce :sum acc) i64))\n"
        "         (+ (+ (cardinality f1) (cardinality f2))\n"
        "            (+ (+ (cardinality f3) (cardinality f4))\n"
        "               (+ (+ (cardinality f5) (cardinality f6))\n"
        "                  (+ (+ (cardinality f7) (cardinality f9))\n"
        "                     (+ (cardinality f10) (cardinality f11))))))))))";

    for (uint64_t flags : {kOPT_REGISTER_REUSE, kOPT_DEFAULT}) {
        auto compiled = ImpScmCompiler::compile_with_flags(src, snap, flags);
        // c8(1) + sum(acc)=4 + 9*1 + card(f11)=3 => 17
        CHECK(exec_scalar_i64(compiled, snap) == 17LL);
    }

    std::cout << "  [PASS] outer live F11 preserved across edge-stream (where ...) predicate\n";
}

} // namespace

int main() {
    std::cout << "=== ImpScheme Register Reuse & Liveness Suite ===\n";
    TestSnapshotGuard sg("test_impscm_register_reuse.imps");
    test_deep_frontier_chain(sg.snap);
    test_deep_scalar_chain(sg.snap);
    test_deep_vector_chain(sg.snap);
    test_outer_scope_preservation(sg.snap);
    test_morsel_safety(sg.snap);
    test_true_register_exhaustion(sg.snap);
    test_morsel_outer_f11_preservation(sg.snap);
    std::cout << "=== ALL ImpScheme Register Reuse Tests PASSED ===\n";
    return 0;
}
