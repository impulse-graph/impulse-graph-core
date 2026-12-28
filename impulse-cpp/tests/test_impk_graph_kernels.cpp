#include "impulse_impk.hpp"
#include "impulse_datalog.hpp"
#include "vm/impulse_impscm.hpp"
#include "vm/impulse_bytecode_emitter.hpp"
#include "impulse_graph.h"
#include "impulse_sidecar.h"
#include "impulse_index.h"
#include "impulse_vm.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace impulse::impk;
using namespace impulse::compiler;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; \
            std::abort();                                                                       \
        }                                                                                       \
    } while (0)

namespace {

static std::string cugraph_examples_dir() {
    std::string f(__FILE__);
    for (char& c : f) if (c == '\\') c = '/';
    size_t pos = f.rfind("/impulse-cpp/tests/");
    if (pos != std::string::npos) {
        return f.substr(0, pos) + "/impulse-cli/examples/cugraph_benchmarks/";
    }
    return "../impulse-cli/examples/cugraph_benchmarks/";
}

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
        CHECK(impulse_workspace_init(buf, aligned, &ws) == IMPULSE_VM_OK && ws != nullptr);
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

struct SnapshotGuard {
    std::string path;
    impulse_snapshot_t* snap = nullptr;
    ~SnapshotGuard() {
        if (snap) impulse_snapshot_close(snap);
        if (!path.empty()) std::remove(path.c_str());
    }
};

static SnapshotGuard build_test_snapshot(const std::string& filename) {
    SnapshotGuard g;
    g.path = filename;

    // Relation 0: EDGE — undirected 4-node triangle {0,1,2} + tail 2-3 (symmetric CSR + CSC)
    uint32_t edge_off[5] = {0, 2, 4, 7, 8};
    uint32_t edge_tgt[8] = {1, 2, 0, 2, 0, 1, 3, 2};

    // Relation 1: NEXT — directed 4-node DAG 0 -> 1 -> 2 -> 3 (CSR + CSC)
    uint32_t next_csr_off[5] = {0, 1, 2, 3, 3};
    uint32_t next_csr_tgt[3] = {1, 2, 3};
    uint32_t next_csc_off[5] = {0, 0, 1, 2, 3};
    uint32_t next_csc_src[3] = {0, 1, 2};

    impulse_writer_t* w = impulse_writer_create(filename.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);

    int64_t scores[4] = {10, 20, 30, 40};
    CHECK(impulse_writer_add_domain_attribute(w, 0, "score", 4u, 1u, scores, sizeof(scores), nullptr, 0) == IMPULSE_OK);
    float f32_vals[4] = {1.25f, 2.5f, 3.75f, 5.0f};
    CHECK(impulse_writer_add_domain_attribute(w, 0, "f32_val", 6u, 1u, f32_vals, sizeof(f32_vals), nullptr, 0) == IMPULSE_OK);
    float embs[8] = {1.0f, 0.0f, 0.0f, 1.0f, 0.707f, 0.707f, -1.0f, 0.0f};
    CHECK(impulse_writer_add_domain_attribute(w, 0, "embedding", 6u, 2u, embs, sizeof(embs), nullptr, 0) == IMPULSE_OK);
    const char role_data[] = "adminuseradminguest";
    uint32_t role_off[5] = {0, 5, 9, 14, 19};
    CHECK(impulse_writer_add_domain_attribute(w, 0, "role", 0x0Bu, 1u, role_data, 19, role_off, sizeof(role_off)) == IMPULSE_OK);
    uint64_t active_bits[1] = {(1ULL << 0) | (1ULL << 2)}; // nodes 0, 2 active; nodes 1, 3 inactive
    CHECK(impulse_writer_add_domain_attribute(w, 0, "active", 0x0Fu, 1u, active_bits, sizeof(active_bits), nullptr, 0) == IMPULSE_OK);
    uint64_t u64_vals[4] = {10ULL, 20ULL, 30ULL, 40ULL};
    CHECK(impulse_writer_add_domain_attribute(w, 0, "u64_attr", 0x14u, 1u, u64_vals, sizeof(u64_vals), nullptr, 0) == IMPULSE_OK);

    CHECK(impulse_writer_add_relation_ex(
        w, 0, 0, 0, 4, 4, 4, 8, 0,
        edge_off, sizeof(edge_off), edge_tgt, sizeof(edge_tgt),
        edge_off, sizeof(edge_off), edge_tgt, sizeof(edge_tgt),
        nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
    CHECK(impulse_writer_set_relation_name(w, 0, "EDGE") == IMPULSE_OK);
    double edge_weights[8] = {1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0};
    CHECK(impulse_writer_add_attribute(w, 0, "weight", 7u, 1u, edge_weights, sizeof(edge_weights), nullptr, 0) == IMPULSE_OK);

    CHECK(impulse_writer_add_relation_ex(
        w, 0, 0, 0, 4, 4, 4, 3, 0,
        next_csr_off, sizeof(next_csr_off), next_csr_tgt, sizeof(next_csr_tgt),
        next_csc_off, sizeof(next_csc_off), next_csc_src, sizeof(next_csc_src),
        nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
    CHECK(impulse_writer_set_relation_name(w, 1, "NEXT") == IMPULSE_OK);

    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    g.snap = impulse_snapshot_open(filename.c_str(), &st);
    CHECK(g.snap != nullptr && st == IMPULSE_OK);
    return g;
}

static impulse_vm_output_view_t run_impk(
    const std::string& script,
    const impulse_snapshot_t* snap,
    AlignedWorkspace& aw
) {
    std::string scm = ImpKCompiler::lower_to_impscm(script, snap);
    auto compiled = ImpScmCompiler::compile(scm, snap, true);
    impulse_vm_validation_t vr = impulse_vm_validate(compiled.impb_bytes.data(), compiled.impb_bytes.size());
    CHECK(vr.status == IMPULSE_VM_OK);

    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, aw.ws, nullptr, 0, &out_bytes);
    if (rc != IMPULSE_VM_OK) {
        std::cerr << "ImpK script failed rc=" << static_cast<int>(rc) << "\nScript:\n" << script << "\nSCM:\n" << scm << "\n";
    }
    CHECK(rc == IMPULSE_VM_OK);
    impulse_vm_output_view_t view{};
    CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
    return view;
}

} // namespace

int main() {
    auto g = build_test_snapshot("test_impk_graph_kernels.imps");
    AlignedWorkspace aw;

    // 0: cc / afforest / connected_components
    {
        auto v = run_impk("c = cc(EDGE)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        for (int i = 0; i < 4; ++i) CHECK(v.i64_data[i] == 0u);
    }

    // 1: kcore / k_core
    {
        auto v = run_impk("k = k_core(EDGE)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        CHECK(v.i64_data[0] == 2u && v.i64_data[1] == 2u && v.i64_data[2] == 2u && v.i64_data[3] == 1u);
    }

    // 2: kcore_frontier / k_core_frontier
    {
        auto v = run_impk("f = kcore_frontier(EDGE, 2)", g.snap, aw);
        CHECK(v.bool_data_bits != nullptr && (v.bool_data_bits[0] & 0xFu) == 0b0111u);
    }

    // 3: triangles / triangle_count
    {
        auto v = run_impk("t = triangle_count(EDGE)", g.snap, aw);
        CHECK(v.length == 1 && v.i64_data != nullptr && v.i64_data[0] == 1u);
    }

    // 4: triangles_vec / triangle_count_vec
    {
        auto v = run_impk("tv = triangles_vec(EDGE)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        CHECK(v.i64_data[0] == 1u && v.i64_data[1] == 1u && v.i64_data[2] == 1u && v.i64_data[3] == 0u);
    }

    // 5: bfs_levels / bfs + depth cap + composed frontier var
    {
        auto v = run_impk("d = bfs(NEXT, 0)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        CHECK(v.i64_data[0] == 0 && v.i64_data[1] == 1 && v.i64_data[2] == 2 && v.i64_data[3] == 3);

        auto vcap = run_impk("d = bfs_levels(NEXT, [0], 2)", g.snap, aw);
        CHECK(vcap.i64_data[0] == 0 && vcap.i64_data[1] == 1 && vcap.i64_data[2] == 2 && vcap.i64_data[3] == -1);

        auto vcomp = run_impk("f = kcore_frontier(EDGE, 2)\nd = bfs_levels(EDGE, f)", g.snap, aw);
        CHECK(vcomp.i64_data[0] == 0 && vcomp.i64_data[1] == 0 && vcomp.i64_data[2] == 0 && vcomp.i64_data[3] == 1);
    }

    // 6: bfs_parent
    {
        auto v = run_impk("p = bfs_parent(NEXT, 0)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        CHECK(v.i64_data[0] == 0 && v.i64_data[1] == 0 && v.i64_data[2] == 1 && v.i64_data[3] == 2);
    }

    // 7: sssp_delta / sssp
    {
        auto v = run_impk("dist = sssp(NEXT, 0)", g.snap, aw);
        CHECK(v.length == 4 && v.f64_data != nullptr);
        CHECK(std::fabs(v.f64_data[3] - 3.0) < 1e-9);
    }

    // 8: pagerank_pull
    {
        auto v = run_impk("pr = pagerank_pull(EDGE, 0.85, 10)", g.snap, aw);
        CHECK(v.length == 4 && v.f64_data != nullptr);
        double sum = v.f64_data[0] + v.f64_data[1] + v.f64_data[2] + v.f64_data[3];
        CHECK(std::fabs(sum - 1.0) < 1e-6);
    }

    // 9: scc / scc_fb_color
    {
        auto v = run_impk("s = scc(EDGE)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        for (int i = 0; i < 4; ++i) CHECK(v.i64_data[i] == 0u);
    }

    // 10: topo_sort / topological_sort
    {
        auto v = run_impk("o = topological_sort(NEXT)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        CHECK(v.i64_data[0] == 0u && v.i64_data[1] == 1u && v.i64_data[2] == 2u && v.i64_data[3] == 3u);
    }

    // 11: lpa / label_propagation
    {
        auto v = run_impk("c = lpa(EDGE, 5)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
    }

    // 12: msf_boruvka / msf / mst
    {
        auto v = run_impk("w = mst(EDGE)", g.snap, aw);
        CHECK(v.length == 1 && v.f64_data != nullptr && std::fabs(v.f64_data[0] - 3.0) < 1e-9);
    }

    // 13: ppr_acl / ppr
    {
        auto v = run_impk("p = ppr(EDGE, 0, 0.5, 2)", g.snap, aw);
        CHECK(v.length == 4 && v.f64_data != nullptr && v.f64_data[0] >= 0.5);
    }

    // 14: link_pred_cn / common_neighbors
    {
        auto v = run_impk("cn = common_neighbors(EDGE, 0)", g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        CHECK(v.i64_data[0] == 2u && v.i64_data[3] == 1u);
    }

    // 15: link_pred_jaccard / jaccard
    {
        auto v = run_impk("j = jaccard(EDGE, 0)", g.snap, aw);
        CHECK(v.length == 4 && v.f64_data != nullptr);
        CHECK(std::fabs(v.f64_data[0] - 1.0) < 1e-9);
        CHECK(std::fabs(v.f64_data[3] - 0.5) < 1e-9);
    }

    // $param auto-declaration + negative validation parity with Java
    {
        std::string scm_ppr = ImpKCompiler::lower_to_impscm("p = ppr_acl(EDGE, $seed, $alpha, 5)", g.snap);
        CHECK(scm_ppr.find("(param $seed (frontier \"Node\"))") != std::string::npos);
        CHECK(scm_ppr.find("(param $alpha f64)") != std::string::npos);

        std::string scm_cn = ImpKCompiler::lower_to_impscm("cn = link_pred_cn(EDGE, $src)", g.snap);
        CHECK(scm_cn.find("(param $src (id \"Node\"))") != std::string::npos);

        bool threw_type = false;
        try {
            (void)ImpKCompiler::lower_to_impscm("k = kcore(EDGE)\nd = bfs_levels(EDGE, k)", g.snap);
        } catch (const std::exception& ex) {
            threw_type = std::string(ex.what()).find("TYPE_MISMATCH") != std::string::npos;
        }
        CHECK(threw_type);

        bool threw_eps = false;
        try {
            (void)ImpKCompiler::lower_to_impscm("p = ppr_acl(EDGE, 0, 0.15, 13)", g.snap);
        } catch (const std::exception&) {
            threw_eps = true;
        }
        CHECK(threw_eps);
    }

    // C-ABI impulse_compile_impk end-to-end smoke test
    {
        uint8_t* impb = nullptr;
        size_t impb_len = 0;
        char err[256] = {0};
        CHECK(impulse_compile_impk("t = triangles(EDGE)", g.snap, 1, &impb, &impb_len, err, sizeof(err)) == 0);
        CHECK(impb != nullptr && impb_len > 0);
        impulse_vm_params_t params{};
        params.gas_limit = UINT64_MAX;
        size_t out_bytes = 0;
        CHECK(impulse_vm_execute(impb, impb_len, g.snap, &params, aw.ws, nullptr, 0, &out_bytes) == IMPULSE_VM_OK);
        impulse_vm_output_view_t v{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &v) != 0 && v.length == 1 && v.i64_data[0] == 1);
        impulse_vm_free_bytes(impb);
    }

    // Phase 4: ImpK v1 structured loops (repeat + fixpoint + vec_fill + spmv + collect)
    {
        const char* repeat_src =
            "r0 = vec_fill(\"Node\", f64, 1.0)\n"
            "r = repeat(3, v, r0, spmv(NEXT, v, dir=fwd, semiring=plus_times))\n"
            "collect r :vec\n";
        auto v = run_impk(repeat_src, g.snap, aw);
        CHECK(v.length == 4 && v.f64_data != nullptr);
        CHECK(std::fabs(v.f64_data[0] - 0.0) < 1e-9);
        CHECK(std::fabs(v.f64_data[1] - 0.0) < 1e-9);
        CHECK(std::fabs(v.f64_data[2] - 0.0) < 1e-9);
        CHECK(std::fabs(v.f64_data[3] - 1.0) < 1e-9);

        const char* fixpoint_src =
            "r0 = vec_fill(\"Node\", f64, 1.0)\n"
            "r = fixpoint(v, r0, spmv(NEXT, v, dir=fwd, semiring=plus_times), max_iters=10, eps=1e-9)\n"
            "collect r :vec\n";
        auto vf = run_impk(fixpoint_src, g.snap, aw);
        CHECK(vf.length == 4 && vf.f64_data != nullptr);
        for (int i = 0; i < 4; ++i) CHECK(std::fabs(vf.f64_data[i] - 0.0) < 1e-9);
    }

    // Phase 4: ImpLog v1 mutual recursion (Tarjan SCC -> fixpoint-multi) + C API + fragment rejection
    {
        const char* mutual_src =
            ".decl NEXT(X: Node, Y: Node)\n"
            ".seed(0)\n"
            "odd(X, Y) :-\n"
            "  NEXT(X, Y).\n"
            "odd(X, Z) :- even(X, Y), NEXT(Y, Z).\n"
            "even(X, Z) :- odd(X, Y), NEXT(Y, Z).\n"
            "?- even(0, Y).\n";
        uint8_t* impb = nullptr;
        size_t impb_len = 0;
        char err[256] = {0};
        int rc = impulse_compile_implog(mutual_src, g.snap, 1, &impb, &impb_len, err, sizeof(err));
        if (rc != 0) {
            std::cerr << "impulse_compile_implog failed: " << err << "\n";
        }
        CHECK(rc == 0 && impb != nullptr && impb_len > 0);
        impulse_vm_params_t params{};
        params.gas_limit = UINT64_MAX;
        size_t out_bytes = 0;
        CHECK(impulse_vm_execute(impb, impb_len, g.snap, &params, aw.ws, nullptr, 0, &out_bytes) == IMPULSE_VM_OK);
        impulse_vm_output_view_t v{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &v) != 0 && v.i64_data != nullptr);
        // On 0->1->2->3, odd={1,3}, even={2}
        CHECK(v.length == 1 && v.i64_data[0] == 2);
        impulse_vm_free_bytes(impb);

        // Negative: 3-ary head must fail with UNSUPPORTED_DATALOG_FRAGMENT
        uint8_t* bad_impb = nullptr;
        size_t bad_len = 0;
        char bad_err[256] = {0};
        int bad_rc = impulse_compile_implog(
            ".seed(0)\ntri(X, Y, Z) :- NEXT(X, Y), NEXT(Y, Z).\n",
            g.snap, 1, &bad_impb, &bad_len, bad_err, sizeof(bad_err));
        CHECK(bad_rc != 0);
        CHECK(std::string(bad_err).find("UNSUPPORTED_DATALOG_FRAGMENT") != std::string::npos);
    }

    // Phase 4: Cross-DSL composition (ImpK embedding ImpLog, ImpScheme embedding ImpLog + ImpK)
    {
        const char* cross_impk =
            "s = implog(\".seed(0)\\nstart(X, Y) :- NEXT(X, Y).\")\n"
            "d = bfs_levels(NEXT, s)\n"
            "collect d :vec\n";
        auto v = run_impk(cross_impk, g.snap, aw);
        CHECK(v.length == 4 && v.i64_data != nullptr);
        CHECK(v.i64_data[0] == -1 && v.i64_data[1] == 0 && v.i64_data[2] == 1 && v.i64_data[3] == 2);

        const char* cross_scm =
            "(query\n"
            "  (let ([f (implog \".seed(0)\\nstart(X, Y) :- NEXT(X, Y).\")]\n"
            "        [t (impk \"t = triangles(EDGE)\")])\n"
            "    (collect :scalar \"t\" t)))";
        uint8_t* impb = nullptr;
        size_t impb_len = 0;
        char err[256] = {0};
        int rc = impulse_compile_impscm(cross_scm, g.snap, 1, &impb, &impb_len, err, sizeof(err));
        if (rc != 0) std::cerr << "cross_scm compile failed: " << err << "\n";
        CHECK(rc == 0 && impb != nullptr && impb_len > 0);
        impulse_vm_params_t params{};
        params.gas_limit = UINT64_MAX;
        size_t out_bytes = 0;
        CHECK(impulse_vm_execute(impb, impb_len, g.snap, &params, aw.ws, nullptr, 0, &out_bytes) == IMPULSE_VM_OK);
        impulse_vm_output_view_t out_v{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &out_v) != 0 && out_v.length == 1 && out_v.i64_data[0] == 1);
        impulse_vm_free_bytes(impb);
    }

    std::cout << "PASS: test_impk_graph_kernels (all 16 OP_GRAPH_KERNEL subops + ImpK/ImpLog v1 + cross-DSL)\n";

    // =========================================================================
    // SWE-Sweep Gap Coverage Tests (P0/P1 remediations + edge cases)
    // =========================================================================
    auto run_implog = [&](const char* src, const impulse_snapshot_t* snap) -> impulse_vm_output_view_t {
        uint8_t* impb = nullptr;
        size_t len = 0;
        char err[512] = {0};
        int rc = impulse_compile_implog(src, snap, 1, &impb, &len, err, sizeof(err));
        if (rc != 0) {
            std::cerr << "run_implog compile failed: " << err << "\nSource:\n" << src << "\n";
        }
        CHECK(rc == 0 && impb != nullptr && len > 0);
        impulse_vm_params_t params{};
        params.gas_limit = UINT64_MAX;
        size_t out_bytes = 0;
        impulse_vm_status_t st = impulse_vm_execute(impb, len, snap, &params, aw.ws, nullptr, 0, &out_bytes);
        impulse_vm_free_bytes(impb);
        CHECK(st == IMPULSE_VM_OK);
        impulse_vm_output_view_t v{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &v) != 0);
        return v;
    };
    auto expect_implog_err = [&](const char* src, const char* substr) {
        uint8_t* impb = reinterpret_cast<uint8_t*>(0x1);
        size_t len = 999;
        char err[512] = {0};
        int rc = impulse_compile_implog(src, g.snap, 1, &impb, &len, err, sizeof(err));
        CHECK(rc != 0 && impb == nullptr && len == 0);
        if (std::string(err).find(substr) == std::string::npos) {
            std::cerr << "Expected '" << substr << "' in err, got: " << err << "\n";
        }
        CHECK(std::string(err).find(substr) != std::string::npos);
    };
    auto expect_impk_err = [&](const char* src, const char* substr) {
        uint8_t* impb = reinterpret_cast<uint8_t*>(0x1);
        size_t len = 999;
        char err[512] = {0};
        int rc = impulse_compile_impk(src, g.snap, 1, &impb, &len, err, sizeof(err));
        CHECK(rc != 0 && impb == nullptr && len == 0);
        if (std::string(err).find(substr) == std::string::npos) {
            std::cerr << "Expected '" << substr << "' in err, got: " << err << "\n";
        }
        CHECK(std::string(err).find(substr) != std::string::npos);
    };
    auto expect_scm_err = [&](const char* src, const char* substr) {
        uint8_t* impb = reinterpret_cast<uint8_t*>(0x1);
        size_t len = 999;
        char err[512] = {0};
        int rc = impulse_compile_impscm(src, g.snap, 1, &impb, &len, err, sizeof(err));
        CHECK(rc != 0 && impb == nullptr && len == 0);
        if (std::string(err).find(substr) == std::string::npos) {
            std::cerr << "Expected '" << substr << "' in err, got: " << err << "\n";
        }
        CHECK(std::string(err).find(substr) != std::string::npos);
    };

    // P0-1: Stratified negation actually excludes denied nodes (ReBAC allow-on-deny fix)
    {
        auto v = run_implog(
            "can_view(U, D) :- EDGE(U, D).\n"
            "blocked(U, D) :- NEXT(U, D).\n"
            "allowed(U, D) :- can_view(U, D), !blocked(U, D).\n"
            "?- allowed(0, D).\n",
            g.snap);
        // From node 0: EDGE(0,*)={1,2}, NEXT(0,*)={1} => allowed={2}
        CHECK(v.length == 1 && v.i64_data != nullptr && v.i64_data[0] == 2);
    }

    // P0-2: Stratified negation of a recursive predicate succeeds; real cycles rejected
    {
        auto v = run_implog(
            ".seed(0)\n"
            "reach(X, Y) :- NEXT(X, Y).\n"
            "reach(X, Z) :- reach(X, Y), NEXT(Y, Z).\n"
            "unreach(X, Y) :- EDGE(X, Y), !reach(X, Y).\n"
            "?- unreach(0, Y).\n",
            g.snap);
        // EDGE(0,*)={1,2}, reach(0,*)={1,2,3} => unreach={}
        CHECK(v.length == 0);

        // Non-stratifiable 2-cycle & 3-cycle with negation on non-back-edge
        expect_implog_err(
            "a(X, Y) :- EDGE(X, Y), !b(X, Y).\n"
            "b(X, Y) :- a(X, Y).\n",
            "STRATIFICATION_ERROR");
        expect_implog_err(
            "a(X, Y) :- b(X, Y).\n"
            "b(X, Y) :- EDGE(X, Y), !c(X, Y).\n"
            "c(X, Y) :- a(X, Y).\n",
            "STRATIFICATION_ERROR");
    }

    // P0-3: ImpLog node attribute comparisons (var.attr op lit, flipped lit op var.attr, unsupported X != Y)
    {
        auto v1 = run_implog(
            "filtered(U, V) :- EDGE(U, V), V.score >= 25.\n"
            "?- filtered(0, V).\n",
            g.snap);
        CHECK(v1.length == 1 && v1.i64_data != nullptr && v1.i64_data[0] == 2);

        auto v2 = run_implog(
            "filtered(U, V) :- EDGE(U, V), 25 <= V.score.\n"
            "?- filtered(0, V).\n",
            g.snap);
        CHECK(v2.length == 1 && v2.i64_data != nullptr && v2.i64_data[0] == 2);

        expect_implog_err(
            "bad(U, V) :- EDGE(U, V), U != V.\n",
            "UNSUPPORTED_DATALOG_FRAGMENT");
    }

    // P0-9, P1-2, P1-3: Reverse recursion, out-of-order body, constant goal seed, @param, negative fragments
    {
        // Reverse recursive rule from node 3 along NEXT (0->1->2->3) => {0,1,2}
        auto vrev = run_implog(
            "anc(X, Y) :- NEXT(Y, X).\n"
            "anc(X, Z) :- anc(X, Y), NEXT(Z, Y).\n"
            "?- anc(3, Y).\n",
            g.snap);
        CHECK(vrev.length == 3 && vrev.i64_data != nullptr);

        // Out-of-order body atoms chain cleanly
        auto vord = run_implog(
            "two(X, Z) :- NEXT(Y, Z), NEXT(X, Y).\n"
            "?- two(0, Z).\n",
            g.snap);
        CHECK(vord.length == 1 && vord.i64_data[0] == 2);

        // Multiple '.'-terminated rules on one line
        auto vmul = run_implog(
            "a(X, Y) :- NEXT(X, Y). b(X, Z) :- a(X, Y), NEXT(Y, Z). ?- b(0, Z).",
            g.snap);
        CHECK(vmul.length == 1 && vmul.i64_data[0] == 2);

        // @param normalized to $param compiles cleanly
        uint8_t* impb = nullptr; size_t len = 0; char err[256] = {0};
        CHECK(impulse_compile_implog("r(X, Y) :- NEXT(X, Y).\n?- r(@u, Y).\n", g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
        impulse_vm_free_bytes(impb);

        // Reject 0-ary head, non-linear recursion, disconnected join, and 2nd-arg goal binding
        expect_implog_err("p() :- EDGE(X, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("r(X, Y) :- NEXT(X, Y).\nr(X, Z) :- r(X, Y), r(Y, Z).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("d(X, Z) :- NEXT(X, Y), EDGE(A, B).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("r(X, Y) :- NEXT(X, Y).\n?- r(U, $doc).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
    }

    // P0-4, P0-5, P0-6, P1-5: Shadowing, outer let + param across splicing, recursion bombs, dynamic negative repeat, collect bank checks
    {
        // Shadowing inside repeat must NOT clobber outer 'v'
        const char* shadow_scm =
            "(query\n"
            "  (let ([v (vec-fill \"Node\" f64 1.0)]\n"
            "        [r (repeat 2 (v (vec-fill \"Node\" f64 2.0))\n"
            "             (spmv :fwd :plus-times \"NEXT\" (domain-all \"Node\") v))]\n"
            "        [out (+ v r)])\n"
            "    (collect :vec \"out\" out)))";
        uint8_t* impb = nullptr; size_t len = 0; char err[256] = {0};
        CHECK(impulse_compile_impscm(shadow_scm, g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
        impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX;
        size_t ob = 0;
        CHECK(impulse_vm_execute(impb, len, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
        impulse_vm_output_view_t ov{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 4);
        // v = [1,1,1,1], r = [0,0,2,2] => out = [1,1,3,3]
        CHECK(std::fabs(ov.f64_data[0] - 1.0) < 1e-9 && std::fabs(ov.f64_data[1] - 1.0) < 1e-9 &&
              std::fabs(ov.f64_data[2] - 3.0) < 1e-9 && std::fabs(ov.f64_data[3] - 3.0) < 1e-9);
        impulse_vm_free_bytes(impb);

        // Outer let var referenced inside embedded (impk ...) under opt_level=1 (P0-5)
        const char* outer_ref_scm =
            "(query\n"
            "  (let ([r0 (vec-fill \"Node\" f64 1.0)]\n"
            "        [r1 (impk \"y = spmv(NEXT, r0, dir=fwd, semiring=plus_times)\")])\n"
            "    (collect :vec \"r1\" r1)))";
        CHECK(impulse_compile_impscm(outer_ref_scm, g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
        CHECK(impulse_vm_execute(impb, len, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
        CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 4);
        CHECK(std::fabs(ov.f64_data[0] - 0.0) < 1e-9 && std::fabs(ov.f64_data[1] - 1.0) < 1e-9);
        impulse_vm_free_bytes(impb);

        // Embedded (implog ...) with $param registers param cleanly (P0-5)
        const char* emb_param_scm =
            "(query\n"
            "  (let ([f (implog \"r(X, Y) :- NEXT(X, Y).\\n?- r($u, Y).\")])\n"
            "    (collect :frontier-ids \"f\" f)))";
        CHECK(impulse_compile_impscm(emb_param_scm, g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
        impulse_vm_free_bytes(impb);

        // Dynamic negative repeat count ($k = -5) executes 0 iterations (P1-5)
        const char* neg_rep_scm =
            "(query\n"
            "  (param $k i64)\n"
            "  (let ([v0 (vec-fill \"Node\" f64 7.0)]\n"
            "        [res (repeat $k (v v0) (spmv :fwd :plus-times \"NEXT\" (domain-all \"Node\") v))])\n"
            "    (collect :vec \"res\" res)))";
        CHECK(impulse_compile_impscm(neg_rep_scm, g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
        impulse_vm_param_binding_t pb{};
        pb.param_id = 0; pb.kind = IMPULSE_VM_PARAM_SCALAR_I64; pb.scalar_bits = static_cast<uint64_t>(-5LL);
        impulse_vm_params_t pneg{}; pneg.gas_limit = UINT64_MAX; pneg.bindings = &pb; pneg.binding_count = 1;
        CHECK(impulse_vm_execute(impb, len, g.snap, &pneg, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
        CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 4 && std::fabs(ov.f64_data[0] - 7.0) < 1e-9);
        impulse_vm_free_bytes(impb);

        // Constant-0 repeat still validates body type (P1-5)
        expect_scm_err(
            "(query (let ([v0 (vec-fill \"Node\" f64 1.0)] [r (repeat 0 (v v0) (seed \"Node\" 0))]) (collect :vec \"r\" r)))",
            "TYPE_MISMATCH");

        // collect bank validation (P0-6)
        expect_scm_err("(query (collect :vec \"bad\" (seed \"Node\" 0)))", "TYPE_MISMATCH");
        expect_scm_err("(query (collect :frontier-bitset \"bad\" (vec-fill \"Node\" f64 1.0)))", "TYPE_MISMATCH");
        expect_scm_err("(query (collect :frontier-bitset \"bad\" (lane-init-seeds \"Node\" 0 1)))", "TYPE_MISMATCH");
        expect_scm_err("(query (collect :scalar \"bad\" (seed \"Node\" 0)))", "TYPE_MISMATCH");

        // Duplicate binding in fixpoint-multi rejected (P2-4)
        expect_scm_err(
            "(query (collect :frontier-bitset \"r\" (fixpoint-multi ((x (seed \"Node\" 0)) (x (seed \"Node\" 1))) (step x x) x)))",
            "PARSE_ERROR");

        // Deep nesting parser bomb rejected (P0-5)
        std::string deep(300, '(');
        deep += "1";
        deep += std::string(300, ')');
        expect_scm_err(deep.c_str(), "PARSE_ERROR");

        // Cross-DSL nesting bomb rejected (P0-5)
        std::string bomb = "x = triangles(EDGE)";
        for (int i = 0; i < 10; ++i) {
            std::string esc;
            for (char c : bomb) { if (c == '\\' || c == '"') esc.push_back('\\'); esc.push_back(c); }
            bomb = "x = impscm(\"(impk \\\"" + esc + "\\\")\")";
        }
        expect_impk_err(bomb.c_str(), "PARSE_ERROR");
    }

    // P0-7, P0-8, P1-4, P1-6: degree, topk, scientific notation, parenthesized infix, frontier repeat, Pillar 5
    {
        auto vd = run_impk("d = degree(EDGE)", g.snap, aw);
        CHECK(vd.length == 4 && vd.i64_data[0] == 2 && vd.i64_data[2] == 3 && vd.i64_data[3] == 1);

        auto vtk = run_impk("pr = pagerank_pull(EDGE, 0.85, 10)\ntop = topk(pr, 2)\ncollect top :vec", g.snap, aw);
        CHECK(vtk.length == 2 && vtk.i64_data != nullptr);

        // Scientific notation (1e-4), negative literals, parenthesized infix (P0-8)
        auto vsci = run_impk(
            "r0 = vec_fill(\"Node\", f64, 2.0)\n"
            "r = repeat(1, v, r0, (v + 1.0) * 0.5 + 1e-4)\n"
            "collect r :vec\n", g.snap, aw);
        CHECK(vsci.length == 4 && std::fabs(vsci.f64_data[0] - 1.5001) < 1e-9);

        // Repeat over FRONTIER infers frontier kind cleanly (P0-6)
        auto vf = run_impk(
            "s = impscm(\"(seed \\\"Node\\\" 0)\")\n"
            "f = repeat(2, x, s, impscm(\"(walk :fwd \\\"NEXT\\\" x)\"))\n", g.snap, aw);
        CHECK(vf.bool_data_bits != nullptr && (vf.bool_data_bits[0] & 0xFu) == (1ULL << 2));

        // Negative ImpK validation (P1-6, P3-3)
        expect_impk_err("y = bogus_fn(EDGE)", "PARSE_ERROR");
        expect_impk_err("v0 = vec_fill(\"Node\", f64, 1.0)\ny = spmv(EDGE, v0, bogus=1)", "PARSE_ERROR");
        expect_impk_err("v0 = vec_fill(\"Node\", f64, 1.0)\ny = fixpoint(v, v0, v, badopt=5)", "PARSE_ERROR");
        expect_impk_err("v0 = vec_fill(\"Node\", f64, 1.0)\ncollect undef :vec", "PARSE_ERROR");

        // Pillar 5 positive & negative validation (P1-4)
        uint8_t* impb = nullptr; size_t len = 0; char err[256] = {0};
        CHECK(impulse_compile_impscm(
            "(query (let ([f (walk-bounded :fwd \"NEXT\" (seed \"Node\" 0) 0 2)]) (collect :frontier-bitset \"f\" f)))",
            g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
        impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
        CHECK(impulse_vm_execute(impb, len, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
        impulse_vm_output_view_t ov{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && (ov.bool_data_bits[0] & 0xFu) == 0b0111u);
        impulse_vm_free_bytes(impb);

        expect_scm_err("(query (collect :frontier-bitset \"f\" (walk-bounded :bogus \"NEXT\" (seed \"Node\" 0) 0 2)))", "PARSE_ERROR");
        expect_scm_err("(query (collect :frontier-bitset \"f\" (lane-extract-lane (lane-walk :bogus \"EDGE\" (lane-init-seeds \"Node\" 0 1)) 0)))", "PARSE_ERROR");
        // vector-ann / vector-rerank reject non-embedding scalar attribute "score"
        expect_scm_err("(query (collect :vec \"h\" (vector-ann \"Node\" \"score\" (vec-fill \"Node\" f64 1.0) 2)))", "TYPE_MISMATCH");
        expect_scm_err("(query (collect :vec \"h\" (vector-rerank \"Node\" \"score\" (vec-fill \"Node\" u64 0) (vec-fill \"Node\" f64 1.0))))", "TYPE_MISMATCH");
        // Positive lane-* end-to-end
        auto vl = run_impk(
            "L0 = lane_seeds(\"Node\", 0, 1)\n"
            "L1 = lane_spmm(EDGE, L0, false)\n"
            "Q = lane_quorum(L1, 2)\n"
            "collect Q :frontier-bitset\n", g.snap, aw);
        CHECK(vl.bool_data_bits != nullptr && (vl.bool_data_bits[0] & 0xFu) == (1ULL << 2));
    }

    // P1-1: Compile ALL 14 runnable cugraph_benchmarks/*.impk scripts via impulse_compile_impk
    {
        const std::string base = cugraph_examples_dir();
        const char* scripts[] = {
            "pagerank.impk", "bfs.impk", "wcc.impk", "triangles.impk", "sssp.impk",
            "hits.impk", "k_core.impk", "sample_neighbors.impk", "jaccard_similarity.impk",
            "cosine_similarity.impk", "katz_centrality.impk", "eigenvector_centrality.impk",
            "mst.impk", "topological_sort.impk"
        };
        for (const char* fname : scripts) {
            std::ifstream ifs(base + fname);
            CHECK(ifs.is_open());
            std::ostringstream ss;
            ss << ifs.rdbuf();
            uint8_t* impb = nullptr; size_t len = 0; char err[512] = {0};
            int rc = impulse_compile_impk(ss.str().c_str(), g.snap, 1, &impb, &len, err, sizeof(err));
            if (rc != 0) {
                std::cerr << "cugraph example failed: " << fname << " -> " << err << "\n";
            }
            CHECK(rc == 0 && impb != nullptr && len > 0);
            impulse_vm_free_bytes(impb);
        }
    }

    // =========================================================================
    // Round 2 SWE-Sweep Gap Coverage Tests (P0/P1/P2 + Multi-Domain ReBAC + C-API)
    // =========================================================================

    // R2 P0-1 / P2-7: Mismatched brackets & malformed numeric literals fail fast (no infinite loop/OOM)
    {
        expect_scm_err("(query ]", "PARSE_ERROR");
        expect_scm_err("[a )", "PARSE_ERROR");
        expect_scm_err(")", "PARSE_ERROR");
        expect_scm_err("]", "PARSE_ERROR");
        expect_scm_err("(query (collect :scalar \"x\" 123abc))", "PARSE_ERROR");
        expect_scm_err("(query (collect :scalar \"x\" 1.2.3))", "PARSE_ERROR");
        expect_scm_err("(query (collect :scalar \"x\" 99999999999999999999999999999))", "PARSE_ERROR");
    }

    // R2 P0-2: ImpLog intermediate-variable negation & filter execute eagerly BEFORE subsequent hops
    {
        // EDGE(0,*)={1,2}, NEXT(0,*)={1}, NEXT(1,*)={2}, NEXT(2,*)={3}
        // Filtering Y with !NEXT(U, Y) removes 1 before walking NEXT(Y, D) => only {3} (NOT {2,3})
        auto v_neg = run_implog(
            "active(U, D) :- EDGE(U, Y), !NEXT(U, Y), NEXT(Y, D).\n"
            "?- active(0, D).\n", g.snap);
        CHECK(v_neg.length == 1 && v_neg.i64_data != nullptr && v_neg.i64_data[0] == 3);

        // Filtering Y with Y.score >= 25 removes node 1 (score 20) before walking NEXT(Y, Z) => only {3}
        auto v_flt = run_implog(
            "good(X, Z) :- EDGE(X, Y), Y.score >= 25, NEXT(Y, Z).\n"
            "?- good(0, Z).\n", g.snap);
        CHECK(v_flt.length == 1 && v_flt.i64_data != nullptr && v_flt.i64_data[0] == 3);
    }

    // R2 P0-3 / P0-4 / P1-4 / P1-5 / P1-6 / P2-4: ImpK full expressions, load/sum/min/max, hex, semicolons, depth cap
    {
        // Top-level '-', '/', unary '-', and graph kernel + arithmetic
        auto vsub = run_impk("r0 = vec_fill(\"Node\", f64, 5.0)\ny = r0 - 1.5\ncollect y :vec", g.snap, aw);
        CHECK(vsub.length == 4 && std::fabs(vsub.f64_data[0] - 3.5) < 1e-9);

        auto vdiv = run_impk("r0 = vec_fill(\"Node\", f64, 6.0)\ny = r0 / 2.0\ncollect y :vec", g.snap, aw);
        CHECK(vdiv.length == 4 && std::fabs(vdiv.f64_data[0] - 3.0) < 1e-9);

        auto vneg = run_impk("r0 = vec_fill(\"Node\", f64, 4.0)\ny = -r0\ncollect y :vec", g.snap, aw);
        CHECK(vneg.length == 4 && std::fabs(vneg.f64_data[0] + 4.0) < 1e-9);

        auto vtri = run_impk("t = triangles(EDGE) + 1\ncollect t :scalar", g.snap, aw);
        CHECK(vtri.length == 1 && vtri.i64_data != nullptr && vtri.i64_data[0] == 2);

        // load() + sum()/min()/max() reductions (scores = {10, 20, 30, 40})
        auto vsum = run_impk("s = load(\"Node\", \"score\")\ntot = sum(s)\ncollect tot :scalar", g.snap, aw);
        CHECK(vsum.length == 1 && vsum.f64_data != nullptr && std::fabs(vsum.f64_data[0] - 100.0) < 1e-9);

        auto vmin = run_impk("s = load(\"Node\", \"score\")\nmn = min(s)\ncollect mn :scalar", g.snap, aw);
        CHECK(vmin.length == 1 && vmin.f64_data != nullptr && std::fabs(vmin.f64_data[0] - 10.0) < 1e-9);

        auto vmax = run_impk("s = load(\"Node\", \"score\")\nmx = max(s)\ncollect mx :scalar", g.snap, aw);
        CHECK(vmax.length == 1 && vmax.f64_data != nullptr && std::fabs(vmax.f64_data[0] - 40.0) < 1e-9);

        // ScalarI64 abs / neg in ImpScheme
        {
            uint8_t* impb = nullptr; size_t len = 0; char err[256] = {0};
            CHECK(impulse_compile_impscm("(query (collect :scalar \"a\" (abs (neg 7))))", g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(impb, len, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.i64_data[0] == 7);
            impulse_vm_free_bytes(impb);
        }

        // Semicolon-separated statements on one line
        auto vsemi = run_impk("r0 = vec_fill(\"Node\", f64, 2.0); y = r0 + 3.0; collect y :vec", g.snap, aw);
        CHECK(vsemi.length == 4 && std::fabs(vsemi.f64_data[0] - 5.0) < 1e-9);

        // Hex literal in ImpK (lane_prune mask 0x01)
        auto vhex = run_impk(
            "L0 = lane_seeds(\"Node\", 0, 1)\n"
            "L1 = lane_prune(L0, 0x01)\n"
            "F0 = lane_extract(L1, 0)\n"
            "collect F0 :frontier-bitset\n", g.snap, aw);
        CHECK(vhex.bool_data_bits != nullptr);

        // spmv with semiring=first_src (optional vec arg) AND spmv with fixpoint=true (:min-plus)
        auto vfs = run_impk(
            "x = spmv(NEXT, dir=fwd, semiring=first_src)\n"
            "collect x :vec\n", g.snap, aw);
        CHECK(vfs.length == 4);
        auto vfp = run_impk(
            "v0 = vec_fill(\"Node\", f64, 0.0)\n"
            "x = spmv(NEXT, v0, dir=fwd, semiring=min_plus, fixpoint=true)\n"
            "collect x :vec\n", g.snap, aw);
        CHECK(vfp.length == 4);

        // Negative: duplicate collect, duplicate conflicting param, deep paren recursion bomb
        expect_impk_err("r0 = vec_fill(\"Node\", f64, 1.0)\ncollect r0 :vec\ncollect r0 :vec", "PARSE_ERROR");
        expect_impk_err("param $a : f64\nparam $a : i64\nr0 = vec_fill(\"Node\", f64, 1.0)\ncollect r0 :vec", "TYPE_MISMATCH");
        std::string deep_impk = "r0 = vec_fill(\"Node\", f64, 1.0)\ny = " + std::string(300, '(') + "r0" + std::string(300, ')') + "\ncollect y :vec";
        expect_impk_err(deep_impk.c_str(), "PARSE_ERROR");
    }

    // R2 P1-1 / P1-2 / P1-3 / P2-1 / P2-3: ImpLog soundness, wildcard neg, unary existential, injection defense
    {
        // Reject right-linear recursion and non-seed binary IDB chaining
        expect_implog_err(
            "r(X, Y) :- NEXT(X, Y).\n"
            "r(X, Z) :- NEXT(X, Y), r(Y, Z).\n",
            "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err(
            "a(X, Y) :- NEXT(X, Y).\n"
            "b(X, Z) :- NEXT(X, Y), a(Y, Z).\n",
            "UNSUPPORTED_DATALOG_FRAGMENT");

        // Wildcard negated EDB !NEXT(V, _) checks against (domain-all "Node"):
        // EDGE(2,*)={0,1,3}, nodes with outgoing NEXT are {0,1,2} => leaf={3}!
        auto vleaf = run_implog(
            "leaf(X, V) :- EDGE(X, V), !NEXT(V, _).\n"
            "?- leaf(2, V).\n", g.snap);
        CHECK(vleaf.length == 1 && vleaf.i64_data != nullptr && vleaf.i64_data[0] == 3);

        // Case-insensitive NOT + single '=' equality
        auto vnot = run_implog(
            "hit(X, V) :- EDGE(X, V), NOT NEXT(X, V), V.score = 30.\n"
            "?- hit(0, V).\n", g.snap);
        CHECK(vnot.length == 1 && vnot.i64_data != nullptr && vnot.i64_data[0] == 2);

        // Unary existential head r(X) :- NEXT(X, Y) returns {0, 1, 2}
        auto vun = run_implog(
            "has_out(X) :- NEXT(X, Y).\n"
            "?- has_out(X).\n", g.snap);
        CHECK(vun.length == 3 && vun.i64_data != nullptr);

        // Leading-comma multi-line continuation (no premature split)
        auto vcont = run_implog(
            "two(X, Z) :- NEXT(X, Y)\n"
            "  , NEXT(Y, Z).\n"
            "?- two(0, Z).\n", g.snap);
        CHECK(vcont.length == 1 && vcont.i64_data[0] == 2);

        // Reject unsafe head var, numeric constant in body atom, and S-expr injection in comparison string
        expect_implog_err("bad(X, W) :- NEXT(X, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("bad(X, Y) :- NEXT(0, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("bad(X, Y) :- NEXT(X, Y), Y.score == \"a\") (domain-all \"Node\") (\"b\".\n", "PARSE_ERROR");
    }

    // R2 P1-7 / P1-8 / P1-9: Cross-DSL param scope reuse, seed type check, spilled outer var across 0-iter repeat, bind-time topology & index checks
    {
        // Same $u param used across two sibling nested let scopes + conflicting type rejected
        const char* sibling_param_scm =
            "(query\n"
            "  (let ([a (let ([x (implog \"r(X, Y) :- NEXT(X, Y).\\n?- r($u, Y).\")]) x)]\n"
            "        [b (let ([y (implog \"r(X, Y) :- EDGE(X, Y).\\n?- r($u, Y).\")]) y)])\n"
            "    (collect :frontier-ids \"res\" (set-intersect a b))))";
        uint8_t* impb = nullptr; size_t len = 0; char err[512] = {0};
        CHECK(impulse_compile_impscm(sibling_param_scm, g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
        impulse_vm_param_binding_t pb{}; pb.param_id = 0; pb.kind = IMPULSE_VM_PARAM_SCALAR_U64; pb.scalar_bits = 0;
        impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; params.bindings = &pb; params.binding_count = 1;
        size_t ob = 0;
        CHECK(impulse_vm_execute(impb, len, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
        impulse_vm_output_view_t ov{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 1 && ov.i64_data[0] == 1);
        impulse_vm_free_bytes(impb);

        // Conflicting embedded $u type (id "Node" vs f64) must fail with TYPE_MISMATCH
        expect_scm_err(
            "(query (param $u f64) (let ([f (implog \"r(X, Y) :- NEXT(X, Y).\\n?- r($u, Y).\")]) (collect :frontier-ids \"f\" f)))",
            "TYPE_MISMATCH");

        // (seed "Node" 1.5) float rejected
        expect_scm_err("(query (collect :frontier-bitset \"f\" (seed \"Node\" 1.5)))", "TYPE_MISMATCH");

        // Spilled outer variable read inside & after 0-iteration dynamic repeat ($k = 0) preserves exact value!
        {
            std::ostringstream ss;
            ss << "(query (param $k i64) (let (";
            // Create 17 live V-regs so v0 spills to the spill slot before the repeat loop
            for (int i = 0; i < 17; ++i) {
                ss << "[v" << i << " (vec-fill \"Node\" f64 " << (i + 1) << ".0)] ";
            }
            ss << "[r (repeat $k (acc v16) (+ acc v0))] ";
            ss << "[out (+ v0 r)]) (collect :vec \"out\" out)))";
            CHECK(impulse_compile_impscm(ss.str().c_str(), g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
            impulse_vm_param_binding_t kb{}; kb.param_id = 0; kb.kind = IMPULSE_VM_PARAM_SCALAR_I64; kb.scalar_bits = 0;
            impulse_vm_params_t pk{}; pk.gas_limit = UINT64_MAX; pk.bindings = &kb; pk.binding_count = 1;
            CHECK(impulse_vm_execute(impb, len, g.snap, &pk, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 4);
            // k=0 => r == v16 (17.0), v0 == 1.0 => out == 18.0!
            CHECK(std::fabs(ov.f64_data[0] - 18.0) < 1e-9);
            // Also run with k=2 => r == 17.0 + 1.0 + 1.0 = 19.0, out == 20.0!
            kb.scalar_bits = 2;
            CHECK(impulse_vm_execute(impb, len, g.snap, &pk, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 4);
            CHECK(std::fabs(ov.f64_data[0] - 20.0) < 1e-9);
            impulse_vm_free_bytes(impb);
        }

        // Unindexed attribute in explicit index-scan fails fast with MISSING_INDEX
        expect_scm_err("(query (collect :frontier-bitset \"f\" (index-scan \"Node\" \"score\" >= 20)))", "MISSING_INDEX");

        // CSR-only snapshot fails fast at bind time with MISSING_TOPOLOGY for :rev walk, :rev edge-stream, :scc
        {
            SnapshotGuard csr_only;
            csr_only.path = "test_impk_csr_only.imps";
            uint32_t co[4] = {0, 1, 2, 2};
            uint32_t ct[2] = {1, 2};
            impulse_writer_t* w = impulse_writer_create(csr_only.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 3) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 0, 0, 3, 3, 3, 2, 0,
                co, sizeof(co), ct, sizeof(ct),
                nullptr, 0, nullptr, 0,
                nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "FWD_ONLY") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            csr_only.snap = impulse_snapshot_open(csr_only.path.c_str(), &st);
            CHECK(csr_only.snap != nullptr && st == IMPULSE_OK);

            auto expect_csr_err = [&](const char* scm_src) {
                uint8_t* b = nullptr; size_t l = 0; char e[512] = {0};
                int rc = impulse_compile_impscm(scm_src, csr_only.snap, 1, &b, &l, e, sizeof(e));
                CHECK(rc != 0 && std::string(e).find("MISSING_TOPOLOGY") != std::string::npos);
            };
            expect_csr_err("(query (collect :frontier-bitset \"f\" (walk :rev \"FWD_ONLY\" (seed \"Node\" 1))))");
            expect_csr_err("(query (collect :frontier-bitset \"f\" (walk :both \"FWD_ONLY\" (seed \"Node\" 1))))");
            expect_csr_err("(query (collect :vec \"s\" (graph-kernel :scc \"FWD_ONLY\")))");
        }
    }

    // R2 Pillar 5 E2E: lane_groups / lane_extract / lane_reduce_and / lane_reduce_attr + vector-rerank modes (:dot, :neg-l2, :l2, :mask)
    {
        // lane_groups("Node", $nodes, $lanes) via impulse_stmt_prepare + impulse_stmt_bind_nodes
        {
            std::vector<uint8_t> lbuf(4 * 1024 * 1024);
            const char* lg_src =
                "param $nodes : vec(u64)\n"
                "param $lanes : vec(u64)\n"
                "L0 = lane_groups(\"Node\", $nodes, $lanes)\n"
                "L1 = lane_spmm(EDGE, L0, false)\n"
                "F0 = lane_extract(L1, 0)\n"
                "collect F0 :frontier-bitset\n";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, lg_src, &stmt) == IMPULSE_OK && stmt != nullptr);
            uint64_t nids[2] = {0, 1};
            uint64_t lids[2] = {0, 1};
            CHECK(impulse_stmt_bind_nodes(stmt, "$nodes", nids, 2) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_nodes(stmt, "$lanes", lids, 2) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, lbuf.data(), lbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_column_data(stmt, 0) != nullptr);
            impulse_stmt_finalize(stmt);
        }

        auto vlra = run_impk(
            "L0 = lane_seeds(\"Node\", 0, 1)\n"
            "L1 = lane_spmm(EDGE, L0, false)\n"
            "R = lane_reduce_and(L1)\n"
            "collect R :frontier-bitset\n", g.snap, aw);
        // Neighbors of 0={1,2}, neighbors of 1={0,2} => AND = {2}
        CHECK(vlra.bool_data_bits != nullptr && (vlra.bool_data_bits[0] & 0xFu) == (1ULL << 2));

        // lane_reduce_attr (sum of score across active lanes)
        auto vlrattr = run_impk(
            "L0 = lane_seeds(\"Node\", 0, 1)\n"
            "L1 = lane_spmm(EDGE, L0, false)\n"
            "sc = load(\"Node\", \"score\")\n"
            "S = lane_reduce_attr(L1, sc, sum)\n"
            "collect S :vec\n", g.snap, aw);
        CHECK(vlrattr.length >= 2);

        // vector-ann (:mask) + vector-rerank with :dot, :cosine, :neg-l2, :l2 via impulse_stmt_prepare
        std::vector<uint8_t> rbuf(4 * 1024 * 1024);
        float qv[2] = {1.0f, 0.0f};
        for (const char* metric : {":dot", ":cosine", ":neg-l2", ":l2"}) {
            std::string scm_rr =
                std::string("(query (param $q (vec f64)) "
                "(let ([m (seed \"Node\" 0 1 2 3)] "
                "[c (vector-ann \"Node\" \"embedding\" $q 2 :mask m)] "
                "[s (vector-rerank \"Node\" \"embedding\" c $q :metric ") + metric + ")]) "
                "(collect :vec \"s\" s)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, scm_rr.c_str(), &stmt) == IMPULSE_OK && stmt != nullptr);
            CHECK(impulse_stmt_bind_vector(stmt, "$q", qv, 2) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, rbuf.data(), rbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) >= 1 && impulse_stmt_column_data(stmt, 0) != nullptr);
            impulse_stmt_finalize(stmt);
        }
    }

    // R2 P0-5 / P1-10 / P2-8: Unified impulse_stmt_prepare + impulse_stmt_bind_* + impulse_stmt_execute
    // across parameterized ImpK, parameterized multi-domain ImpLog (authz_rebac.implog), v0.11 ImpScheme, and detect_language edge cases
    {
        std::vector<uint8_t> stmt_buf(4 * 1024 * 1024);

        // 1) Parameterized pagerank.impk ($damping = 0.85)
        {
            std::ifstream ifs(cugraph_examples_dir() + "pagerank.impk");
            CHECK(ifs.is_open());
            {
                std::ostringstream ss; ss << ifs.rdbuf();
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, ss.str().c_str(), &stmt) == IMPULSE_OK && stmt != nullptr);
                CHECK(impulse_stmt_bind_float(stmt, "$damping", 0.85) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, stmt_buf.data(), stmt_buf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 4 && impulse_stmt_column_data(stmt, 0) != nullptr);
                impulse_stmt_finalize(stmt);
            }
        }

        // 2) Parameterized jaccard_similarity.impk ($src = 0)
        {
            std::ifstream ifs(cugraph_examples_dir() + "jaccard_similarity.impk");
            CHECK(ifs.is_open());
            {
                std::ostringstream ss; ss << ifs.rdbuf();
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, ss.str().c_str(), &stmt) == IMPULSE_OK && stmt != nullptr);
                CHECK(impulse_stmt_bind_uint(stmt, "$src", 0) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, stmt_buf.data(), stmt_buf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 4);
                const double* jscores = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
                CHECK(jscores != nullptr && std::fabs(jscores[0] - 1.0) < 1e-9 && std::fabs(jscores[3] - 0.5) < 1e-9);
                impulse_stmt_finalize(stmt);
            }
        }

        // 3) Parameterized cosine_similarity.impk ($q = [1.0f, 0.0f]) — also exercises Pillar 5 vector-ann + vector-rerank E2E!
        {
            std::ifstream ifs(cugraph_examples_dir() + "cosine_similarity.impk");
            CHECK(ifs.is_open());
            {
                std::ostringstream ss; ss << ifs.rdbuf();
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, ss.str().c_str(), &stmt) == IMPULSE_OK && stmt != nullptr);
                float qvec[2] = {1.0f, 0.0f};
                CHECK(impulse_stmt_bind_vector(stmt, "$q", qvec, 2) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, stmt_buf.data(), stmt_buf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) >= 1 && impulse_stmt_column_data(stmt, 0) != nullptr);
                impulse_stmt_finalize(stmt);
            }
        }

        // 4) v0.11 ImpScheme with leading ';' comment + $u param via impulse_stmt_prepare
        {
            const char* scm_q =
                "; leading comment\n"
                "(query (param $u (id \"Node\"))\n"
                "  (collect :frontier-ids \"out\" (walk :fwd \"NEXT\" (seed \"Node\" $u))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, scm_q, &stmt) == IMPULSE_OK && stmt != nullptr);
            CHECK(impulse_stmt_bind_node(stmt, "$u", 1) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, stmt_buf.data(), stmt_buf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1);
            const uint64_t* ids = static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(ids != nullptr && ids[0] == 2);
            impulse_stmt_finalize(stmt);
        }

        // 5) detect_language edge cases: 'match_' in ImpLog, ':-' inside ImpK implog("...")
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "match_rule(X, Y) :- NEXT(X, Y).\n?- match_rule(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, stmt_buf.data(), stmt_buf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1);
            CHECK(static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1);
            impulse_stmt_finalize(stmt);

            const char* impk_with_implog =
                "s = implog(\".seed(0)\\nr(X, Y) :- NEXT(X, Y).\")\n"
                "d = bfs_levels(NEXT, s)\n"
                "collect d :vec\n";
            CHECK(impulse_stmt_prepare(g.snap, impk_with_implog, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, stmt_buf.data(), stmt_buf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4);
            const int64_t* lvls = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(lvls != nullptr && lvls[1] == 0 && lvls[2] == 1 && lvls[3] == 2);
            impulse_stmt_finalize(stmt);
        }

        // 6) Multi-domain ReBAC (User -> Group -> Group -> Document): compile & execute actual authz_rebac.implog!
        {
            SnapshotGuard rebac;
            rebac.path = "test_rebac_multidomain.imps";
            // Domains: 0=User (2 nodes: u0, u1), 1=Group (3 nodes: g0->g1->g2), 2=Document (3 nodes: d0, d1, d2)
            // direct_member (User->Group): u0->g0, u1->g2
            uint32_t dm_off[3] = {0, 1, 2}; uint32_t dm_tgt[2] = {0, 2};
            // group_parent (Group->Group): g0->g1, g1->g2
            uint32_t gp_off[4] = {0, 1, 2, 2}; uint32_t gp_tgt[2] = {1, 2};
            // doc_viewer (Group->Document): g0->d0, g1->d1, g2->d2
            uint32_t dv_off[4] = {0, 1, 2, 3}; uint32_t dv_tgt[3] = {0, 1, 2};

            impulse_writer_t* w = impulse_writer_create(rebac.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 2) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "Group") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, 3) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 2, 1, "Document") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 2, 3) == IMPULSE_OK);

            CHECK(impulse_writer_add_relation_ex(
                w, 0, 1, 0, 4, 4, 2, 2, 0,
                dm_off, sizeof(dm_off), dm_tgt, sizeof(dm_tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "direct_member") == IMPULSE_OK);

            CHECK(impulse_writer_add_relation_ex(
                w, 1, 1, 0, 4, 4, 3, 2, 0,
                gp_off, sizeof(gp_off), gp_tgt, sizeof(gp_tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 1, "group_parent") == IMPULSE_OK);

            CHECK(impulse_writer_add_relation_ex(
                w, 1, 2, 0, 4, 4, 3, 3, 0,
                dv_off, sizeof(dv_off), dv_tgt, sizeof(dv_tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 2, "doc_viewer") == IMPULSE_OK);

            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            rebac.snap = impulse_snapshot_open(rebac.path.c_str(), &st);
            CHECK(rebac.snap != nullptr && st == IMPULSE_OK);

            std::ifstream ifs(cugraph_examples_dir() + "authz_rebac.implog");
            CHECK(ifs.is_open());
            {
                std::ostringstream ss; ss << ifs.rdbuf();
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(rebac.snap, ss.str().c_str(), &stmt) == IMPULSE_OK && stmt != nullptr);
                // u0 -> g0 -> g1 -> g2 => sees {d0, d1, d2} (3 docs)
                CHECK(impulse_stmt_bind_node(stmt, "$user", 0) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, stmt_buf.data(), stmt_buf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 3);
                // u1 -> g2 => sees only {d2} (1 doc)
                CHECK(impulse_stmt_bind_node(stmt, "$user", 1) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, stmt_buf.data(), stmt_buf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 1);
                CHECK(static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2);
                impulse_stmt_finalize(stmt);
            }
        }
    }

    // =========================================================================
    // Round 3 SWE-Sweep Gap Coverage Tests (All P0/P1/P2 + All 14 cugraph Execs)
    // =========================================================================

    // R3 Gap 1: Execute ALL remaining 11 cugraph_benchmarks/*.impk examples with value assertions
    {
        const std::string base = cugraph_examples_dir();
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);
        auto exec_example = [&](const char* fname, const std::function<void(impulse_stmt_t*)>& binder,
                                const std::function<void(impulse_stmt_t*)>& verifier) {
            std::ifstream ifs(base + fname);
            CHECK(ifs.is_open());
            std::ostringstream ss; ss << ifs.rdbuf();
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, ss.str().c_str(), &stmt) == IMPULSE_OK && stmt != nullptr);
            if (binder) binder(stmt);
            impulse_status_t erc = impulse_stmt_execute(stmt, sbuf.data(), sbuf.size());
            if (erc != IMPULSE_OK) {
                std::cerr << "exec_example failed on " << fname << " rc=" << static_cast<int>(erc)
                          << " err=" << impulse_get_last_error() << "\n";
            }
            CHECK(erc == IMPULSE_OK);
            verifier(stmt);
            impulse_stmt_finalize(stmt);
        };
        exec_example("bfs.impk", [](impulse_stmt_t* s) { CHECK(impulse_stmt_bind_node(s, "$seed", 0) == IMPULSE_OK); },
                     [](impulse_stmt_t* s) { CHECK(impulse_stmt_row_count(s) == 4 && static_cast<const int64_t*>(impulse_stmt_column_data(s, 0))[0] == 0); });
        exec_example("wcc.impk", nullptr,
                     [](impulse_stmt_t* s) { CHECK(impulse_stmt_row_count(s) == 4 && impulse_stmt_column_type(s, 0) == 0x09 && static_cast<const uint64_t*>(impulse_stmt_column_data(s, 0))[0] == 0); });
        exec_example("triangles.impk", nullptr,
                     [](impulse_stmt_t* s) { CHECK(impulse_stmt_row_count(s) == 1 && impulse_stmt_column_type(s, 0) == 0x09 && static_cast<const uint64_t*>(impulse_stmt_column_data(s, 0))[0] == 1); });
        exec_example("sssp.impk", [](impulse_stmt_t* s) { CHECK(impulse_stmt_bind_node(s, "$seed", 0) == IMPULSE_OK); },
                     [](impulse_stmt_t* s) { CHECK(impulse_stmt_row_count(s) == 4 && std::fabs(static_cast<const double*>(impulse_stmt_column_data(s, 0))[3] - 2.0) < 1e-9); });
        exec_example("hits.impk", nullptr,
                     [](impulse_stmt_t* s) {
                         CHECK(impulse_stmt_row_count(s) == 4);
                         const double* a = static_cast<const double*>(impulse_stmt_column_data(s, 0));
                         double sum = a[0] + a[1] + a[2] + a[3];
                         CHECK(std::fabs(sum - 1.0) < 1e-6);
                     });
        exec_example("eigenvector_centrality.impk", nullptr,
                     [](impulse_stmt_t* s) {
                         CHECK(impulse_stmt_row_count(s) == 4);
                         const double* v = static_cast<const double*>(impulse_stmt_column_data(s, 0));
                         double sum = v[0] + v[1] + v[2] + v[3];
                         CHECK(std::fabs(sum - 1.0) < 1e-6);
                     });
        exec_example("katz_centrality.impk", [](impulse_stmt_t* s) { CHECK(impulse_stmt_bind_float(s, "$alpha", 0.1) == IMPULSE_OK); },
                     [](impulse_stmt_t* s) {
                         CHECK(impulse_stmt_row_count(s) == 4);
                         const double* v = static_cast<const double*>(impulse_stmt_column_data(s, 0));
                         CHECK(v[2] > v[3]); // node 2 has deg 3 > node 3 deg 1
                     });
        exec_example("k_core.impk", nullptr,
                     [](impulse_stmt_t* s) {
                         CHECK(impulse_stmt_row_count(s) == 4 && impulse_stmt_column_type(s, 0) == 0x09);
                         const uint64_t* k = static_cast<const uint64_t*>(impulse_stmt_column_data(s, 0));
                         CHECK(k[0] == 2 && k[3] == 1);
                     });
        exec_example("sample_neighbors.impk", [](impulse_stmt_t* s) { CHECK(impulse_stmt_bind_node(s, "$seed", 0) == IMPULSE_OK); },
                     [](impulse_stmt_t* s) {
                         CHECK(impulse_stmt_row_count(s) == 4);
                         const int64_t* lv = static_cast<const int64_t*>(impulse_stmt_column_data(s, 0));
                         CHECK(lv[0] == 0 && lv[1] == 1 && lv[2] == 1 && lv[3] == -1);
                     });
        exec_example("mst.impk", nullptr,
                     [](impulse_stmt_t* s) { CHECK(impulse_stmt_row_count(s) == 1 && std::fabs(static_cast<const double*>(impulse_stmt_column_data(s, 0))[0] - 3.0) < 1e-9); });
        // topological_sort.impk runs on EDGE (undirected cycle -> returns partial/empty or valid vector); compile+exec on NEXT DAG:
        {
            auto vtopo = run_impk("order = topo_sort(NEXT)\ncollect order :vec", g.snap, aw);
            CHECK(vtopo.length == 4 && vtopo.i64_data[0] == 0 && vtopo.i64_data[3] == 3);
        }
    }

    // R3 P0-1 / P0-2 / P1-2 / P2-8: C-ABI bitset bounds, multi-domain bitset, cross-kind rebind, roaring/uuid rejection,
    // unbound param rejection, U64 column_type == 0x09, multi-column outputs, null bitmap, and impulse_exec scalar_value
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // P0-1: Valid 1-word bitset succeeds; undersized 0-word bitset fails fast with INVALID_ARGUMENT (no heap over-read!)
        {
            const char* q_bs = "(query (param $f (frontier \"Node\")) (collect :frontier-ids \"out\" (walk :fwd \"NEXT\" $f)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_bs, &stmt) == IMPULSE_OK);
            uint64_t w_ok[1] = {1ULL << 1}; // node 1 -> NEXT(1) = {2}
            CHECK(impulse_stmt_bind_bitset(stmt, "$f", w_ok, 1) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && impulse_stmt_column_type(stmt, 0) == 0x09);
            CHECK(static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2);

            // Undersized bitset (0 words for 4-node domain) MUST be rejected before VM dispatch
            CHECK(impulse_stmt_bind_bitset(stmt, "$f", w_ok, 0) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);

            // P0-2: Cross-kind rebind (bind_nodes -> bind_node) clears stale nodes_params!
            uint64_t two_nodes[2] = {0, 1};
            CHECK(impulse_stmt_bind_nodes(stmt, "$f", two_nodes, 2) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            CHECK(impulse_stmt_bind_node(stmt, "$f", 2) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 3);

            // P1-2: bind_roaring on declared param rejected honestly instead of silent seed=0
            uint8_t dummy_r[4] = {1, 2, 3, 4};
            CHECK(impulse_stmt_bind_roaring(stmt, "$f", dummy_r, 4) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);
            impulse_stmt_finalize(stmt);
        }

        // P0-1 multi-domain bitset: User(2) vs Document(100) — 1-word User bitset succeeds with dom_card=2 (not max_nodes=100)
        {
            SnapshotGuard md;
            md.path = "test_r3_md_bitset.imps";
            uint32_t off[3] = {0, 1, 2}; uint32_t tgt[2] = {0, 99};
            impulse_writer_t* w = impulse_writer_create(md.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 2) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "Document") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, 100) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 1, 0, 4, 4, 2, 2, 0,
                off, sizeof(off), tgt, sizeof(tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "OWNS") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            md.snap = impulse_snapshot_open(md.path.c_str(), &st);
            CHECK(md.snap != nullptr && st == IMPULSE_OK);

            impulse_stmt_t* stmt = nullptr;
            const char* q_md = "(query (param $u (frontier \"User\")) (collect :frontier-ids \"docs\" (walk :fwd \"OWNS\" $u)))";
            CHECK(impulse_stmt_prepare(md.snap, q_md, &stmt) == IMPULSE_OK);
            uint64_t u_bits[1] = {1ULL << 1}; // User 1 -> Document 99
            CHECK(impulse_stmt_bind_bitset(stmt, "$u", u_bits, 1) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 99);
            impulse_stmt_finalize(stmt);

            // Undersized 1-word bitset for 100-node Document domain (needs 2 words!) MUST fail cleanly!
            const char* q_doc = "(query (param $d (frontier \"Document\")) (collect :frontier-ids \"docs\" $d))";
            CHECK(impulse_stmt_prepare(md.snap, q_doc, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_bitset(stmt, "$d", u_bits, 1) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);
            impulse_stmt_finalize(stmt);
        }

        // P1-2: Multi-param unbound rejection, multi-column outputs, null bitmap, and P2-8 impulse_exec scalar_value
        {
            impulse_stmt_t* stmt = nullptr;
            const char* q_2p = "(query (param $a i64) (param $b i64) (collect :scalar \"s\" (+ $a $b)))";
            CHECK(impulse_stmt_prepare(g.snap, q_2p, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_int(stmt, "$a", 5) == IMPULSE_OK);
            // $b is unbound -> must fail cleanly rather than silently reading 0 or $a!
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);
            CHECK(impulse_stmt_bind_int(stmt, "$b", 7) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 12);
            impulse_stmt_finalize(stmt);

            // Multi-column output + nullable vector (1.0 / 0.0 produces NULL lanes)
            const char* q_mc =
                "(query (let ([v1 (vec-fill \"Node\" f64 1.0)] [z (vec-fill \"Node\" f64 0.0)] [n (/ v1 z)]) "
                "(collect :vec \"ones\" v1) (collect :vec \"nulls\" n)))";
            CHECK(impulse_stmt_prepare(g.snap, q_mc, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_column_count(stmt) == 2);
            CHECK(std::string(impulse_stmt_column_name(stmt, 0)) == "ones");
            CHECK(std::string(impulse_stmt_column_name(stmt, 1)) == "nulls");
            CHECK(!impulse_stmt_column_is_null(stmt, 0, 0));
            CHECK(impulse_stmt_column_is_null(stmt, 1, 0));
            impulse_stmt_finalize(stmt);

            // P2-8: impulse_exec scalar_value returns actual scalar output (1), NOT seed_node (0)
            impulse_execution_result_t res{};
            CHECK(impulse_exec(g.snap, "t = triangles(EDGE)", 0, &res) == IMPULSE_OK);
            CHECK(res.row_count == 1 && res.scalar_value == 1);
        }
    }

    // R3 P0-3 / P0-4 / P0-5 / P0-6 / P0-8 / P1-1 / P1-5 / P1-6 / P2-1 / P2-4 / P2-7: Compiler safety & soundness
    {
        // P0-3: Malformed edge-stream & vec-at arity rejected (no OOB crash)
        expect_scm_err("(query (let ([f (seed \"Node\" 0)]) (edge-stream :fwd \"EDGE\" f (lambda (s t e) (where)))))", "PARSE_ERROR");
        expect_scm_err("(query (let ([f (seed \"Node\" 0)]) (edge-stream :fwd \"EDGE\" f (lambda (s t e) (scatter-add)))))", "PARSE_ERROR");
        expect_scm_err("(query (let ([f (seed \"Node\" 0)]) (edge-stream :fwd \"EDGE\" f (lambda (s t e) (yield-frontier)))))", "PARSE_ERROR");
        expect_scm_err("(query (let ([f (seed \"Node\" 0)] [v (vec-fill \"Node\" f64 1.0)]) (edge-stream :fwd \"EDGE\" f (lambda (s t e) (vec-at v)))))", "PARSE_ERROR");
        // P1-6: yield-frontier unknown cursor typo rejected
        expect_scm_err("(query (let ([f (seed \"Node\" 0)] [o (empty-frontier \"Node\")]) (edge-stream :fwd \"EDGE\" f (lambda (s t e) (yield-frontier o bogus)))))", "PARSE_ERROR");

        // P0-6: vec-at on 9th live outer vector (V8) rejected cleanly instead of aliasing morsel src cursor V8
        {
            std::ostringstream ss;
            ss << "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)] ";
            for (int i = 0; i < 8; ++i) ss << "[v" << i << " (vec-fill \"Node\" f64 " << (i + 1) << ".0)] ";
            ss << "[es (edge-stream :fwd \"EDGE\" f (lambda (s t e) (scatter-add acc t (vec-at v7 s))))] ";
            ss << "[keep (+ es (+ v0 (+ v1 (+ v2 (+ v3 (+ v4 (+ v5 (+ v6 v7))))))))]) ";
            ss << "(collect :vec \"out\" keep)))";
            expect_scm_err(ss.str().c_str(), "REGISTER_EXHAUSTION");
        }

        // P0-4: eval_cast identity/same-class casts do NOT corrupt bits; non-numeric casts rejected
        {
            uint8_t* impb = nullptr; size_t len = 0; char err[256] = {0};
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            impulse_vm_output_view_t ov{};

            CHECK(impulse_compile_impscm("(query (collect :scalar \"x\" (cast 3.5 f64)))", g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
            CHECK(impulse_vm_execute(impb, len, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && std::fabs(ov.f64_data[0] - 3.5) < 1e-12);
            impulse_vm_free_bytes(impb);

            CHECK(impulse_compile_impscm("(query (collect :scalar \"x\" (cast 5 i64)))", g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
            CHECK(impulse_vm_execute(impb, len, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.i64_data[0] == 5);
            impulse_vm_free_bytes(impb);

            expect_scm_err("(query (collect :scalar \"x\" (cast \"hello\" f64)))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :scalar \"x\" (cast true i64)))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :scalar \"x\" (cast (seed \"Node\" 0) f64)))", "TYPE_MISMATCH");
        }

        // P0-5: VecU64 arithmetic (degree(EDGE) + 1) syncs compile-time bank to VecF64 (no runtime TYPE_MISMATCH)
        {
            auto v1 = run_impk("d = degree(EDGE)\nx = d + 1\ny = x + 1.0\ncollect y :vec", g.snap, aw);
            CHECK(v1.length == 4 && v1.f64_data != nullptr && std::fabs(v1.f64_data[0] - 4.0) < 1e-9 && std::fabs(v1.f64_data[2] - 5.0) < 1e-9);
            auto v2 = run_impk("d = degree(EDGE)\nx = d + 1\ny = -x\ncollect y :vec", g.snap, aw);
            CHECK(v2.length == 4 && v2.f64_data != nullptr && std::fabs(v2.f64_data[0] + 3.0) < 1e-9);
        }

        // P1-5: Float 1.0 - rerank_dot(...) works on unbound vector; 1.0 / rerank_dot(...) fails at bind time
        {
            std::vector<uint8_t> sbuf(4 * 1024 * 1024);
            const char* sub_unbound =
                "param $q : vec(f64)\n"
                "c = ann_search(\"Node\", \"embedding\", $q, 2)\n"
                "s = rerank_dot(\"Node\", \"embedding\", c, $q, cosine)\n"
                "d = 1.0 - s\n"
                "collect d :vec\n";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, sub_unbound, &stmt) == IMPULSE_OK);
            float qv[2] = {1.0f, 0.0f};
            CHECK(impulse_stmt_bind_vector(stmt, "$q", qv, 2) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) >= 1 && std::fabs(static_cast<const double*>(impulse_stmt_column_data(stmt, 0))[0] - 0.0) < 1e-5);
            impulse_stmt_finalize(stmt);

            expect_impk_err(
                "param $q : vec(f64)\nc = ann_search(\"Node\", \"embedding\", $q, 2)\n"
                "s = rerank_dot(\"Node\", \"embedding\", c, $q, cosine)\nd = 1.0 / s\ncollect d :vec",
                "DOMAIN_MISMATCH");
        }

        // P0-8: Embedded $param inside 0-iteration repeat does NOT leak uninitialized register to outer scope!
        {
            const char* leak_scm =
                "(query (param $k i64)\n"
                "  (let ([v0 (vec-fill \"Node\" f64 1.0)]\n"
                "        [a (repeat $k (v v0) (+ v (impk \"param $c : f64\\ny = vec_fill(\\\"Node\\\", f64, $c)\")))]\n"
                "        [b (impk \"param $c : f64\\ny = vec_fill(\\\"Node\\\", f64, $c)\")])\n"
                "    (collect :vec \"b\" b)))";
            std::vector<uint8_t> sbuf(4 * 1024 * 1024);
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, leak_scm, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_int(stmt, "$k", 0) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_float(stmt, "$c", 42.0) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4 && !impulse_stmt_column_is_null(stmt, 0, 0));
            CHECK(std::fabs(static_cast<const double*>(impulse_stmt_column_data(stmt, 0))[0] - 42.0) < 1e-9);
            impulse_stmt_finalize(stmt);
        }

        // P1-1: Cross-bank rejection in arithmetic, comparison, contains?
        expect_scm_err("(query (collect :scalar \"x\" (+ (seed \"Node\" 0) (seed \"Node\" 1))))", "TYPE_MISMATCH");
        expect_scm_err("(query (collect :scalar \"x\" (= (seed \"Node\" 0) (seed \"Node\" 1))))", "TYPE_MISMATCH");
        expect_scm_err("(query (collect :scalar \"x\" (contains? (seed \"Node\" 0) (seed \"Node\" 1))))", "TYPE_MISMATCH");

        // P1-6 / P2-1 / P2-4 / P2-7: vec("Node", f64), .5 / +5 literals, trailing args, inline kernel exprs
        {
            auto vdot = run_impk("r0 = vec_fill(\"Node\", f64, .5)\ny = r0 + +1.5\ncollect y :vec", g.snap, aw);
            CHECK(vdot.length == 4 && std::fabs(vdot.f64_data[0] - 2.0) < 1e-9);

            auto vinl = run_impk("d = bfs_levels(EDGE, kcore_frontier(EDGE, 2))\ncollect d :vec", g.snap, aw);
            CHECK(vinl.length == 4 && vinl.i64_data[0] == 0 && vinl.i64_data[3] == 1);

            auto vpr = run_impk("p = pagerank_pull(EDGE, 1.0 - 0.15, 5)\ncollect p :vec", g.snap, aw);
            CHECK(vpr.length == 4);

            uint8_t* impb = nullptr; size_t len = 0; char err[256] = {0};
            CHECK(impulse_compile_impk("param $v : vec(\"Node\", f64)\ny = $v + 1.0\ncollect y :vec", g.snap, 1, &impb, &len, err, sizeof(err)) == 0);
            impulse_vm_free_bytes(impb);

            expect_scm_err("(query (collect :vec \"c\" (graph-kernel :cc \"EDGE\" 123)))", "PARSE_ERROR");
            expect_scm_err("(query (collect :scalar \"s\" (reduce :sum (vec-fill \"Node\" f64 1.0) :mask)))", "PARSE_ERROR");
        }
    }

    // R3 P0-7 / P1-3 / P1-4 / P2-9: ImpLog soundness, edge cases, and detect_language false-positive defense
    {
        // P0-7(1): Positive existential constraint NEXT(V, _) excludes leaf node 3
        auto vnl = run_implog("non_leaf(X, V) :- EDGE(X, V), NEXT(V, _).\n?- non_leaf(2, V).\n", g.snap);
        CHECK(vnl.length == 2 && vnl.i64_data != nullptr && vnl.i64_data[0] == 0 && vnl.i64_data[1] == 1);

        // P0-7(3): Late intermediate constraint reordered BEFORE NEXT(Y, Z) => {2} (NOT {2, 3})
        auto vlate = run_implog("r(X, Z) :- EDGE(X, Y), NEXT(Y, Z), NEXT(X, Y).\n?- r(0, Z).\n", g.snap);
        CHECK(vlate.length == 1 && vlate.i64_data != nullptr && vlate.i64_data[0] == 2);

        // P0-7(3): Unary IDB-before-EDB ordering => {2} (NOT {1})
        auto vuidb = run_implog(".seed(0)\ns(Y) :- NEXT(X, Y).\nt(Z) :- NEXT(Y, Z), s(Y).\n?- t(Z).\n", g.snap);
        CHECK(vuidb.length == 1 && vuidb.i64_data != nullptr && vuidb.i64_data[0] == 2);

        // P0-7(4a): Unary goal constant filters target (does NOT misbind as source seed!)
        auto vug0 = run_implog("has_out(X) :- NEXT(X, Y).\n?- has_out(3).\n", g.snap);
        CHECK(vug0.length == 0);
        auto vug1 = run_implog("has_out(X) :- NEXT(X, Y).\n?- has_out(1).\n", g.snap);
        CHECK(vug1.length == 1 && vug1.i64_data[0] == 1);

        // P0-7(2) & P2-9: Self-loop, non-singleton converging join/negation, degenerate self-loop recursion rejected
        expect_implog_err("loop(U, V) :- EDGE(U, V), EDGE(V, V).\n?- loop(0, V).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("both(U, Z) :- EDGE(U, X), EDGE(X, Z), NEXT(X, Z).\n?- both(0, Z).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("ok(U, Z) :- EDGE(U, X), EDGE(X, Z), !NEXT(X, Z).\n?- ok(0, Z).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("r(X, Y) :- NEXT(X, Y).\nr(X, Y) :- r(X, Y), NEXT(Y, Y).\n?- r(0, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");

        // P0-7(4b) & P1-3: Unseeded ImpLog + detect_language false-positive defense via impulse_stmt_prepare
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);
        {
            impulse_stmt_t* stmt = nullptr;
            // Unseeded unary goal via impulse_stmt_prepare must return {0, 1, 2} (NOT {})
            CHECK(impulse_stmt_prepare(g.snap, "has_out(X) :- NEXT(X, Y).\n?- has_out(X).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 3);
            impulse_stmt_finalize(stmt);

            // "succ(" must NOT falsely match ImpK "cc("
            CHECK(impulse_stmt_prepare(g.snap, "succ(X, Y) :- NEXT(X, Y).\n?- succ(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1);
            impulse_stmt_finalize(stmt);

            // "// match edges" comment in ImpLog must NOT falsely route to Cypher
            CHECK(impulse_stmt_prepare(g.snap, ".decl NEXT(X: Node, Y: Node)\n// match edges\nr(X, Y) :- NEXT(X, Y).\n?- r(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1);
            impulse_stmt_finalize(stmt);

            // ImpK aliases k_core(EDGE) & load("Node", "score") auto-detect as ImpK
            CHECK(impulse_stmt_prepare(g.snap, "k = k_core(EDGE)", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap, "s = load(\"Node\", \"score\")", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4 && static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[3] == 40);
            impulse_stmt_finalize(stmt);

            // P1-4: Parameterized ImpLog comparison with $thresh + +25 literal
            CHECK(impulse_stmt_prepare(g.snap, "f(U, V) :- EDGE(U, V), V.score >= $thresh.\n?- f(0, V).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_int(stmt, "$thresh", 25) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2);
            impulse_stmt_finalize(stmt);
        }
    }

    // =========================================================================
    // Round 4 SWE-Sweep Gap Coverage Tests (All 9 P0 + 6 P1 + 7 P2)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R4 P0-1: ImpLog explicit reverse syntax (^R, ~R, R^T, R_rev) + 2-hop chain
        {
            for (const char* expr : {
                "anc(X, Y) :- ^NEXT(X, Y).\n?- anc(3, Y).\n",
                "anc(X, Y) :- ~NEXT(X, Y).\n?- anc(3, Y).\n",
                "anc(X, Y) :- NEXT^T(X, Y).\n?- anc(3, Y).\n",
                "anc(X, Y) :- NEXT_rev(X, Y).\n?- anc(3, Y).\n"
            }) {
                auto v = run_implog(expr, g.snap);
                CHECK(v.length == 1 && v.i64_data != nullptr && v.i64_data[0] == 2);
            }
            // 2-hop: EDGE(0, Y) = {1, 2}, ^NEXT(Y, Z) = {0, 1}
            auto v2 = run_implog("r(X, Z) :- EDGE(X, Y), ^NEXT(Y, Z).\n?- r(0, Z).\n", g.snap);
            CHECK(v2.length == 2 && v2.i64_data != nullptr && v2.i64_data[0] == 0 && v2.i64_data[1] == 1);
        }

        // R4 P0-2: Multi-hop unary existential & binary trailing existential rejected (no silent unfiltered return)
        expect_implog_err("two_hop(X) :- NEXT(X, Y), NEXT(Y, Z).\n?- two_hop(X).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err("r(X, Y) :- EDGE(X, Y), NEXT(Y, Z), NEXT(Z, W).\n?- r(0, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");

        // R4 P0-3: Head-source existential constraint NEXT(X, _) filters X BEFORE walking EDGE(X, Y)
        {
            // Node 3 has no outgoing NEXT -> empty!
            auto ve = run_implog("r(X, Y) :- EDGE(X, Y), NEXT(X, _).\n?- r(3, Y).\n", g.snap);
            CHECK(ve.length == 0);
            // Node 2 has outgoing NEXT(2, 3) -> EDGE(2, *) = {0, 1, 3}
            auto vh = run_implog("r(X, Y) :- EDGE(X, Y), NEXT(X, _).\n?- r(2, Y).\n", g.snap);
            CHECK(vh.length == 3);
        }

        // R4 P0-4: Multi-seed / unseeded binary IDB joins and negated binary IDBs rejected cleanly
        expect_implog_err(
            ".seed(0, 1)\np(X, Y) :- EDGE(X, Y).\nq(X, Y) :- NEXT(X, Y).\nres(X, Y) :- p(X, Y), !q(X, Y).\n?- res(X, Y).\n",
            "UNSUPPORTED_DATALOG_FRAGMENT");
        expect_implog_err(
            ".seed(0, 1)\np(X, Y) :- EDGE(X, Y).\nq(X, Y) :- NEXT(X, Y).\nres(X, Y) :- p(X, Y), q(X, Y).\n?- res(X, Y).\n",
            "UNSUPPORTED_DATALOG_FRAGMENT");

        // R4 P2-3 & P2-4: Reverse-arg negated EDB !NEXT(Y, X) works; $param / "str" in body atom rejected
        {
            // From node 1: EDGE(1, *) = {0, 2}, NEXT(Y, 1) = {0} => !NEXT(Y, X) excludes 0 => {2}!
            auto vrn = run_implog("r(X, Y) :- EDGE(X, Y), !NEXT(Y, X).\n?- r(1, Y).\n", g.snap);
            CHECK(vrn.length == 1 && vrn.i64_data != nullptr && vrn.i64_data[0] == 2);
            expect_implog_err("r(X, Y) :- EDGE($u, Y).\n?- r(0, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err("r(X, Y) :- EDGE(\"foo\", Y).\n?- r(0, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        }

        // R4 P0-5: Deep unary +/- chain rejected cleanly with PARSE_ERROR (no stack overflow!)
        {
            std::string deep_u = "x = " + std::string(1000, '-') + "1\ncollect x :scalar";
            expect_impk_err(deep_u.c_str(), "PARSE_ERROR");
        }

        // R4 P0-6: Scalar string '=' and '!=' compare string contents via interned deduplication
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "(query (collect :scalar \"eq\" (= \"hello\" \"hello\")))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap, "(query (param $s str) (collect :scalar \"eq\" (= $s \"hello\")))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_str(stmt, "$s", "hello") == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1);
            CHECK(impulse_stmt_bind_str(stmt, "$s", "world") == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 0);
            impulse_stmt_finalize(stmt);
        }

        // R4 P0-8: Collecting Float32 node attribute & directly collecting VEC_F32 param return exact widened f64 values!
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "s = load(\"Node\", \"f32_val\")\ncollect s :vec", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4);
            const double* fv = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(fv != nullptr && std::fabs(fv[0] - 1.25) < 1e-6 && std::fabs(fv[3] - 5.0) < 1e-6);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap, "(query (param $v (vec f64)) (collect :vec \"v\" $v))", &stmt) == IMPULSE_OK);
            float pv[3] = {1.5f, -2.25f, 9.0f};
            CHECK(impulse_stmt_bind_vector(stmt, "$v", pv, 3) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 3);
            const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(ov != nullptr && std::fabs(ov[0] - 1.5) < 1e-6 && std::fabs(ov[1] + 2.25) < 1e-6 && std::fabs(ov[2] - 9.0) < 1e-6);
            impulse_stmt_finalize(stmt);
        }

        // R4 P0-7 / P0-9 / P1-2 / P1-3 / P2-5: Bipartite edge-stream (:rev yield-frontier, cross-endpoint filter, domain checks)
        // + heterogeneous multi-column null-bitmap bounds (N=100 vec + scalar) + multi-domain lane_seeds rejection
        {
            SnapshotGuard bip;
            bip.path = "test_r4_bipartite.imps";
            // User(2): budget={100, 10}; Document(100): price={50, 200, ...}
            // OWNS (User->Document, CSR + CSC): u0->d0, u0->d1, u1->d0
            uint32_t csr_off[3] = {0, 2, 3};
            uint32_t csr_tgt[3] = {0, 1, 0};
            std::vector<uint32_t> csc_off(101, 3);
            csc_off[0] = 0; csc_off[1] = 2; csc_off[2] = 3;
            uint32_t csc_src[3] = {0, 1, 0};

            impulse_writer_t* w = impulse_writer_create(bip.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 2) == IMPULSE_OK);
            int64_t budgets[2] = {100, 10};
            CHECK(impulse_writer_add_domain_attribute(w, 0, "budget", 4u, 1u, budgets, sizeof(budgets), nullptr, 0) == IMPULSE_OK);

            CHECK(impulse_writer_add_domain(w, 1, 1, "Document") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, 100) == IMPULSE_OK);
            std::vector<int64_t> prices(100, 200);
            prices[0] = 50;
            CHECK(impulse_writer_add_domain_attribute(w, 1, "price", 4u, 1u, prices.data(), prices.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);

            CHECK(impulse_writer_add_relation_ex(
                w, 0, 1, 0, 4, 4, 2, 3, 0,
                csr_off, sizeof(csr_off), csr_tgt, sizeof(csr_tgt),
                csc_off.data(), csc_off.size() * sizeof(uint32_t), csc_src, sizeof(csc_src),
                nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "OWNS") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            bip.snap = impulse_snapshot_open(bip.path.c_str(), &st);
            CHECK(bip.snap != nullptr && st == IMPULSE_OK);

            // P0-7: Valid bipartite :rev edge-stream yielding User cursor `u` into User frontier succeeds!
            {
                const char* rev_ok =
                    "(query (let ([docs (seed \"Document\" 1)] [out_u (empty-frontier \"User\")]) "
                    "(collect :frontier-ids \"u\" (edge-stream :rev \"OWNS\" docs (lambda (u d e) (yield-frontier out_u u))))))";
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(bip.snap, rev_ok, &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 0);
                impulse_stmt_finalize(stmt);

                // Invalid: yielding User cursor `u` into Document frontier MUST fail with DOMAIN_MISMATCH!
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                const char* rev_bad =
                    "(query (let ([docs (seed \"Document\" 1)] [out_d (empty-frontier \"Document\")]) "
                    "(collect :frontier-ids \"d\" (edge-stream :rev \"OWNS\" docs (lambda (u d e) (yield-frontier out_d u))))))";
                CHECK(impulse_compile_impscm(rev_bad, bip.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
                CHECK(std::string(be).find("DOMAIN_MISMATCH") != std::string::npos);
            }

            // P1-2: Cross-endpoint bipartite filter (attr u "budget") >= (attr d "price"):
            // Only u0(100) -> d0(50) passes (u0->d1 fails 100<200, u1->d0 fails 10<50)!
            {
                const char* cross_ep =
                    "(query (let ([us (domain-all \"User\")] [out_d (empty-frontier \"Document\")]) "
                    "(collect :frontier-ids \"d\" (edge-stream :fwd \"OWNS\" us "
                    "(lambda (u d e) (where (>= (attr u \"budget\") (attr d \"price\"))) (yield-frontier out_d d))))))";
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(bip.snap, cross_ep, &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 0);
                impulse_stmt_finalize(stmt);
            }

            // P1-3: Bind-time DOMAIN_MISMATCH on scatter-add and vec-at with mismatched cursor domain
            {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                const char* bad_sc =
                    "(query (let ([us (seed \"User\" 0)] [acc_u (vec-fill \"User\" f64 0.0)]) "
                    "(collect :vec \"x\" (edge-stream :fwd \"OWNS\" us (lambda (u d e) (scatter-add acc_u d 1.0))))))";
                CHECK(impulse_compile_impscm(bad_sc, bip.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
                CHECK(std::string(be).find("DOMAIN_MISMATCH") != std::string::npos);

                const char* bad_va =
                    "(query (let ([us (seed \"User\" 0)] [acc_d (vec-fill \"Document\" f64 0.0)] [vu (vec-fill \"User\" f64 1.0)]) "
                    "(collect :vec \"x\" (edge-stream :fwd \"OWNS\" us (lambda (u d e) (scatter-add acc_d d (vec-at vu d)))))))";
                CHECK(impulse_compile_impscm(bad_va, bip.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
                CHECK(std::string(be).find("DOMAIN_MISMATCH") != std::string::npos);
            }

            // P2-5: Multi-domain lane_seeds(0, 1) without explicit domain rejected; explicit domain succeeds!
            {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impk("L = lane_seeds(0, 1)\nF = lane_extract(L, 0)\ncollect F :frontier-bitset",
                                           bip.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
                CHECK(std::string(be).find("DOMAIN_MISMATCH") != std::string::npos);

                // R5 P1-1: Explicit domain in multi-domain lane_seeds("User", 0, 1) succeeds cleanly!
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(bip.snap,
                    "L = lane_seeds(\"User\", 0, 1)\nF = lane_extract(L, 1)\ncollect F :frontier-ids", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1);
                impulse_stmt_finalize(stmt);
            }

            // P0-9: Heterogeneous multi-column query (vec len 100 + scalar len 1, and scalar + vec) — zero OOB read!
            {
                impulse_stmt_t* stmt = nullptr;
                const char* q_het1 = "(query (let ([v (vec-fill \"Document\" f64 1.0)]) (collect :vec \"v\" v) (collect :scalar \"s\" 42)))";
                CHECK(impulse_stmt_prepare(bip.snap, q_het1, &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_column_count(stmt) == 2);
                CHECK(!impulse_stmt_column_is_null(stmt, 1, 0));
                CHECK(impulse_stmt_column_is_null(stmt, 1, 64)); // OOB row_idx for scalar col 1 returns true safely!
                impulse_stmt_finalize(stmt);

                const char* q_het2 = "(query (let ([v (vec-fill \"Document\" f64 1.0)]) (collect :scalar \"s\" 42) (collect :vec \"v\" v)))";
                CHECK(impulse_stmt_prepare(bip.snap, q_het2, &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(!impulse_stmt_column_is_null(stmt, 1, 99)); // row 99 of vec col 1 is valid!
                impulse_stmt_finalize(stmt);
            }
        }

        // R4 P1-1: alloc_dst_r spilling R0 (17 live scalars in env + left-associative arithmetic) succeeds!
        {
            std::ostringstream ss;
            ss << "(query (let (";
            for (int i = 0; i < 17; ++i) ss << "[s" << i << " (+ " << (i + 1) << " 0)] ";
            ss << "[sum ";
            for (int i = 0; i < 16; ++i) ss << "(+ ";
            ss << "s0";
            for (int i = 1; i < 17; ++i) ss << " s" << i << ")";
            ss << "]) (collect :scalar \"sum\" sum)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, ss.str().c_str(), &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 153);
            impulse_stmt_finalize(stmt);
        }

        // R4 P1-4: ImpK param $src : id("Node") used as seed in bfs_levels / sssp / ppr
        {
            impulse_stmt_t* stmt = nullptr;
            const char* id_seed_impk = "param $src : id(\"Node\")\nd = bfs_levels(NEXT, $src)\ncollect d :vec";
            CHECK(impulse_stmt_prepare(g.snap, id_seed_impk, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_node(stmt, "$src", 1) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const int64_t* lv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(lv[0] == -1 && lv[1] == 0 && lv[2] == 1 && lv[3] == 2);
            impulse_stmt_finalize(stmt);
        }

        // R4 P1-5: detect_language with colliding predicate names (cc, match) & ImpK var named `match`
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "cc(X, Y) :- NEXT(X, Y).\n?- cc(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap, "match(X, Y) :- NEXT(X, Y).\n?- match(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap, "v0 = vec_fill(\"Node\", f64, 1.0)\nmatch = spmv(NEXT, v0, dir=fwd, semiring=plus_times)\ncollect match :vec", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4);
            impulse_stmt_finalize(stmt);
        }

        // R4 P1-6: Sticky has_seed_node defense (wrong param name & cross-type rebind fail cleanly)
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "r(X, Y) :- NEXT(X, Y).\n?- r($user, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_node(stmt, "$wrong_name", 1) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);
            CHECK(impulse_stmt_bind_node(stmt, "$user", 1) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_float(stmt, "$user", 1.5) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);
            impulse_stmt_finalize(stmt);
        }

        // R4 P2-2 / P2-6 / P3-4: Dynamic ScalarU64 unsigned cmp, vec_fill decimal, vec-fill null
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "(query (param $a u64) (param $b u64) (collect :scalar \"gt\" (> $a $b)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_uint(stmt, "$a", UINT64_MAX) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_uint(stmt, "$b", 1ULL) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1); // UINT64_MAX > 1 (unsigned!)
            impulse_stmt_finalize(stmt);

            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impk("v = vec_fill(\"Node\", decimal(10, 2), 0)\ncollect v :vec", g.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
            impulse_vm_free_bytes(bp);
            CHECK(impulse_compile_impscm("(query (collect :vec \"v\" (vec-fill \"Node\" f64 null)))", g.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
            impulse_vm_free_bytes(bp);
        }
    }

    // =========================================================================
    // Round 5 SWE-Sweep Gap Coverage Tests (All 7 P0 + 7 P1 + P2s)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R5 P0-1: String & Boolean node attributes in ImpLog, ImpScheme node-filter, and vector comparisons
        {
            // Nodes: 0(role="admin",active=true), 1(role="user",active=false), 2(role="admin",active=true), 3(role="guest",active=false)
            // EDGE(0, *) = {1, 2} -> V.role = "admin" keeps {2}, V.active = true keeps {2}, V.active = false keeps {1}
            auto vs = run_implog("r(U, V) :- EDGE(U, V), V.role = \"admin\".\n?- r(0, V).\n", g.snap);
            CHECK(vs.length == 1 && vs.i64_data != nullptr && vs.i64_data[0] == 2);

            auto vs_ne = run_implog("r(U, V) :- EDGE(U, V), V.role != \"admin\".\n?- r(0, V).\n", g.snap);
            CHECK(vs_ne.length == 1 && vs_ne.i64_data != nullptr && vs_ne.i64_data[0] == 1);

            auto vb_t = run_implog("r(U, V) :- EDGE(U, V), V.active = true.\n?- r(0, V).\n", g.snap);
            CHECK(vb_t.length == 1 && vb_t.i64_data != nullptr && vb_t.i64_data[0] == 2);

            auto vb_f = run_implog("r(U, V) :- EDGE(U, V), V.active = false.\n?- r(0, V).\n", g.snap);
            CHECK(vb_f.length == 1 && vb_f.i64_data != nullptr && vb_f.i64_data[0] == 1);

            // Vector-level string & boolean comparisons via OP_VEC_STR_PRED / OP_VEC_3VL_OP + C-ABI 3VL bool vector materialization (P1-5)
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (collect :vec \"is_admin\" (= (load-node-attr \"Node\" \"role\") \"admin\")))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4 && impulse_stmt_column_type(stmt, 0) == 0x0F);
            const uint8_t* ba = static_cast<const uint8_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(ba[0] == 1 && ba[1] == 0 && ba[2] == 1 && ba[3] == 0);
            CHECK(!impulse_stmt_column_is_null(stmt, 0, 0) && !impulse_stmt_column_is_null(stmt, 0, 1));
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap,
                "(query (collect :vec \"eq_t\" (= (load-node-attr \"Node\" \"active\") true)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4 && impulse_stmt_column_type(stmt, 0) == 0x0F);
            const uint8_t* bb = static_cast<const uint8_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(bb[0] == 1 && bb[1] == 0 && bb[2] == 1 && bb[3] == 0);
            impulse_stmt_finalize(stmt);

            // 3VL NULL propagation on BOOL vector preserved through impulse_stmt_column_is_null (P1-5)
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (let ([z (vec-fill \"Node\" f64 0.0)] [v (vec-fill \"Node\" f64 1.0)] [b (> (/ v z) 0.0)]) "
                "(collect :vec \"b\" b)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4 && impulse_stmt_column_type(stmt, 0) == 0x0F);
            CHECK(impulse_stmt_column_is_null(stmt, 0, 0) && impulse_stmt_column_is_null(stmt, 0, 3));
            impulse_stmt_finalize(stmt);

            // Ordering op on BOOL rejected with TYPE_MISMATCH
            expect_scm_err("(query (collect :vec \"b\" (< (load-node-attr \"Node\" \"active\") true)))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"active\" < true)))", "TYPE_MISMATCH");
        }

        // R5 P0-2: ImpLog wildcard source NEXT(_, Y) & unary helper IDB called from seeded binary query
        {
            // EDGE(0, Y) = {1, 2}; NEXT(_, Y) = {1, 2, 3} -> intersection MUST be {1, 2} (NOT {1}!)
            auto vw = run_implog("r(X, Y) :- EDGE(X, Y), NEXT(_, Y).\n?- r(0, Y).\n", g.snap);
            CHECK(vw.length == 2 && vw.i64_data != nullptr && vw.i64_data[0] == 1 && vw.i64_data[1] == 2);

            // Unary helper IDB has_in(Y) :- NEXT(W, Y) called from binary seeded query ?- r(0, Y) -> {1, 2}!
            auto vh = run_implog("has_in(Y) :- NEXT(W, Y).\nr(X, Y) :- EDGE(X, Y), has_in(Y).\n?- r(0, Y).\n", g.snap);
            CHECK(vh.length == 2 && vh.i64_data != nullptr && vh.i64_data[0] == 1 && vh.i64_data[1] == 2);
        }

        // R5 P0-3, P1-4, P2-1, P2-4: ImpLog validation hardening
        {
            // Self-loop recursion bypass MUST NOT hijack :transitive*
            expect_implog_err("reach(X, Y) :- NEXT(X, Y).\nreach(X, Z) :- reach(X, X), NEXT(X, Z).\n?- reach(0, Z).\n",
                              "UNSUPPORTED_DATALOG_FRAGMENT");
            // Non-int / non-param goal constant rejected
            expect_implog_err("r(X, Y) :- NEXT(X, Y).\n?- r(\"alice\", Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
            // Arity-1 call to binary EDB rejected
            expect_implog_err("p(X) :- EDGE(X).\n?- p(X).\n", "PARSE_ERROR");
            // Negative seed ID in .seed and ?- rejected
            expect_implog_err(".seed(-1)\nr(X, Y) :- NEXT(X, Y).\n?- r(X, Y).\n", "PARSE_ERROR");
            expect_implog_err("r(X, Y) :- NEXT(X, Y).\n?- r(-1, Y).\n", "PARSE_ERROR");
        }

        // R5 P0-4: Cross-bank & Str/Bool type-mismatch rejections in node-filter
        {
            expect_scm_err("(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"score\" = (seed \"Node\" 0))))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"score\" = \"hello\")))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"role\" = 42)))", "TYPE_MISMATCH");
        }

        // R5 P0-5: collect :mask on frontiers actually masks; :mask on :scalar rejected
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (collect :frontier-ids \"out\" (domain-all \"Node\") :mask (seed \"Node\" 2)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2);
            impulse_stmt_finalize(stmt);

            expect_scm_err("(query (collect :scalar \"s\" 1 :mask (seed \"Node\" 0)))", "PARSE_ERROR");
        }

        // R5 P0-7: Nested repeat / fixpoint / fixpoint-multi inside edge-stream rejected cleanly
        {
            expect_scm_err(
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                "(scatter-add acc v (repeat 2 (x 1.0) (+ x 1.0))))))))",
                "PARSE_ERROR");
            expect_scm_err(
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                "(scatter-add acc v (cardinality (fixpoint (y f) (walk :fwd \"EDGE\" y)))))))))",
                "PARSE_ERROR");
        }

        // R5 P1-2: Lazy vector parameter materialized before edge-stream morsel under opt_level=1
        {
            const char* q_lazy =
                "(query (param $w (vec f64 \"Node\")) "
                "(let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) (scatter-add acc v (vec-at $w u)))))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_lazy, &stmt) == IMPULSE_OK);
            float wv[4] = {7.5f, 1.0f, 1.0f, 1.0f};
            CHECK(impulse_stmt_bind_vector(stmt, "$w", wv, 4) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4);
            const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(std::fabs(ov[0] - 0.0) < 1e-6 && std::fabs(ov[1] - 7.5) < 1e-6 && std::fabs(ov[2] - 7.5) < 1e-6);
            impulse_stmt_finalize(stmt);
        }

        // R5 P1-3: 64-lane bitmask hex literals with bit 63 set (0x8000000000000000, 0xFFFFFFFFFFFFFFFF)
        {
            auto vl = run_impk(
                "L0 = lane_seeds(\"Node\", 0, 1)\n"
                "L1 = lane_prune(L0, 0x8000000000000000)\n"
                "F = lane_extract(L1, 0)\n"
                "collect F :frontier-ids", g.snap, aw);
            CHECK(vl.length == 1 && vl.i64_data[0] == 0);

            auto vl_all = run_impk(
                "L0 = lane_seeds(\"Node\", 0, 1)\n"
                "L1 = lane_prune(L0, 0xFFFFFFFFFFFFFFFF)\n"
                "F = lane_extract(L1, 0)\n"
                "collect F :frontier-ids", g.snap, aw);
            CHECK(vl_all.length == 0);

            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impscm(
                "(query (collect :frontier-ids \"f\" (lane-extract-lane (lane-prune-mask (lane-init-seeds \"Node\" 0) 0x8000000000000000) 0)))",
                g.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
            impulse_vm_free_bytes(bp);
        }

        // R5 P1-5 + R29 P1-1: Embedding attr rejected at prepare time in ImpScheme (TYPE_MISMATCH)
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "(query (collect :vec \"emb\" (load-node-attr \"Node\" \"embedding\")))", &stmt) != IMPULSE_OK);
            CHECK(std::string(impulse_get_last_error()).find("TYPE_MISMATCH") != std::string::npos);
        }

        // R5 P1-6: ImpK impscm(...) infers SCALAR / FRONTIER accurately without explicit collect
        {
            auto vt = run_impk("t = impscm(\"(graph-kernel :triangles \\\"EDGE\\\")\")", g.snap, aw);
            CHECK(vt.length == 1 && vt.i64_data[0] == 1);

            auto vc = run_impk("c = impscm(\"(contains? (seed \\\"Node\\\" 0) 0)\")", g.snap, aw);
            CHECK(vc.length == 1 && vc.i64_data[0] == 1);
        }

        // R5 P2-2: Dynamic ScalarU64 unsigned division (UINT64_MAX / 2)
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "(query (param $a u64) (param $b u64) (collect :scalar \"q\" (/ $a $b)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_uint(stmt, "$a", UINT64_MAX) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_uint(stmt, "$b", 2ULL) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_column_type(stmt, 0) == 0x09);
            CHECK(static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == (UINT64_MAX / 2ULL));
            impulse_stmt_finalize(stmt);
        }

        // R5 P2-5: ImpK normalize_param_type validates decimal(P, S)
        {
            expect_impk_err("param $d : decimal(foo, 2)\nx = 1\ncollect x :scalar", "PARSE_ERROR");
        }
    }

    // =========================================================================
    // Round 6 SWE-Sweep Gap Coverage Tests (All 4 P0 + 6 P1 + P2s)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R6 P0-1: edge-stream (scatter-add acc v <scalar>) sets FLAG_SCALAR_RHS and accumulates exact scalar value
        {
            impulse_stmt_t* stmt = nullptr;
            const char* q_sc =
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"out\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) (scatter-add acc v 1.0))))))";
            CHECK(impulse_stmt_prepare(g.snap, q_sc, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4);
            const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(std::fabs(ov[0] - 0.0) < 1e-9 && std::fabs(ov[1] - 1.0) < 1e-9 &&
                  std::fabs(ov[2] - 1.0) < 1e-9 && std::fabs(ov[3] - 0.0) < 1e-9);
            impulse_stmt_finalize(stmt);

            // Decimal scalar scatter-add with scale mismatch (rescaled in hoisted_b)
            const char* q_dec =
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" (decimal 10 2) (dec \"0.00\" 10 2))]) "
                "(collect :vec \"out\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) (scatter-add acc v (dec \"1.5\" 10 1)))))))";
            CHECK(impulse_stmt_prepare(g.snap, q_dec, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4);
            const int64_t* dv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(dv[0] == 0 && dv[1] == 150 && dv[2] == 150 && dv[3] == 0);
            impulse_stmt_finalize(stmt);

            // Non-float into f64 accumulator rejected cleanly
            expect_scm_err(
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"out\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) (scatter-add acc v 1))))))",
                "TYPE_MISMATCH");
        }

        // R6 P0-2: f32_ro_data vector bound via impulse_stmt_bind_vector used directly in morsel OP_VEC_CMP (no SIGSEGV!)
        {
            const char* q_f32_morsel =
                "(query (param $w (vec f64 \"Node\")) "
                "(let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"out\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) (where (> $w 0.5)) (scatter-add acc v (vec-at $w u)))))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_f32_morsel, &stmt) == IMPULSE_OK);
            float wv[4] = {2.5f, 0.1f, 3.0f, 4.0f}; // edge 0 (0->1) sees lane 0 (2.5 > 0.5 -> +2.5 on v=1); edge 1 (0->2) sees lane 1 (0.1 <= 0.5 -> filtered!)
            CHECK(impulse_stmt_bind_vector(stmt, "$w", wv, 4) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(std::fabs(ov[0] - 0.0) < 1e-6 && std::fabs(ov[1] - 2.5) < 1e-6 && std::fabs(ov[2] - 0.0) < 1e-6);
            impulse_stmt_finalize(stmt);
        }

        // R6 P0-3 & P0-4 & P2-4: ImpLog binary IDB in unary rule, repeated head/goal vars, arity mismatch, empty .seed() rejected
        {
            expect_implog_err(
                "reach(X, Y) :- NEXT(X, Y).\nq(V) :- EDGE(U, W), W.score >= 30, reach(W, V).\n?- q(V).\n",
                "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err(
                "blocked(U, D) :- NEXT(U, D).\nok(D) :- EDGE(U, D), !blocked(U, D).\n?- ok(D).\n",
                "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err(
                "reach(X, Y) :- NEXT(X, Y).\nreach(X, X) :- reach(X, Y), NEXT(Y, X).\n?- reach(0, Y).\n",
                "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err(
                "r(X, Y) :- NEXT(X, Y).\n?- r(X, X).\n",
                "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err(
                "p(X) :- NEXT(X, _).\np(X, Y) :- NEXT(X, Y).\n?- p(0, Y).\n",
                "PARSE_ERROR");
            expect_implog_err(
                "r(X, Y) :- NEXT(X, Y).\n?- r(X).\n",
                "PARSE_ERROR");
            expect_implog_err(
                ".seed()\nr(X, Y) :- NEXT(X, Y).\n?- r(X, Y).\n",
                "PARSE_ERROR");
            expect_implog_err(
                ".seed(0)\nr(X, Y) :- NEXT(X, Y).\n?- r(1, Y).\n",
                "PARSE_ERROR");
        }

        // R6 P1-4: opt_level=0 vs opt_level=1 parity on :rev walk+filter on EDGE (has edge attr "weight" & no csc_edge_id)
        {
            const char* q_rev_flt = "(query (collect :frontier-ids \"out\" (node-filter (walk :rev \"EDGE\" (seed \"Node\" 0)) \"score\" >= 20)))";
            for (int opt = 0; opt <= 1; ++opt) {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impscm(q_rev_flt, g.snap, opt, &bp, &bl, be, sizeof(be)) == 0);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bp, bl, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 2 &&
                      ov.i64_data[0] == 1 && ov.i64_data[1] == 2);
                impulse_vm_free_bytes(bp);
            }
        }

        // R6 P1-5: Morsel OP_GATHER_NODE_ATTR on 0x0F BOOL attribute "active"
        {
            const char* q_m_bool =
                "(query (let ([f (seed \"Node\" 0)] [out (empty-frontier \"Node\")]) "
                "(collect :frontier-ids \"o\" (edge-stream :fwd \"EDGE\" f "
                "(lambda (u v e) (where (= (attr v \"active\") true)) (yield-frontier out v))))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_m_bool, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2);
            impulse_stmt_finalize(stmt);
        }

        // R6 P1-6: VecU64 -> DECIMAL cast and arithmetic succeed cleanly
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (collect :vec \"d\" (cast (degree :fwd \"EDGE\") (decimal 10 2))))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4);
            const int64_t* dv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(dv[0] == 200 && dv[2] == 300 && dv[3] == 100);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap,
                "(query (collect :vec \"d\" (+ (degree :fwd \"EDGE\") (dec \"1.50\" 10 2))))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const int64_t* av = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(av[0] == 350 && av[2] == 450 && av[3] == 250);
            impulse_stmt_finalize(stmt);
        }

        // R6 P1-1 / P1-2 / P1-3: Large-N (N=40,000) BOOL prepare_snapshot + OP_NODE_FILTER exact guaranteed_scratch_bytes
        // + OP_LANE_REDUCE_ATTR 64-lane exact max_result_bytes!
        {
            SnapshotGuard big;
            big.path = "test_r6_planner_tight.imps";
            const uint32_t N = 40000u;
            std::vector<int64_t> sc(N, 10);
            std::vector<uint64_t> bbits((N + 63u) / 64u, 0xAAAAAAAAAAAAAAAAULL);
            std::vector<uint32_t> off(N + 1u, 0u);
            impulse_writer_t* w = impulse_writer_create(big.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "score", 4u, 1u, sc.data(), sc.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "flag", 0x0Fu, 1u, bbits.data(), bbits.size() * sizeof(uint64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 0, 0, 4, 4, N, 0, 0,
                off.data(), off.size() * sizeof(uint32_t), nullptr, 0,
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "E") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            big.snap = impulse_snapshot_open(big.path.c_str(), &st);
            CHECK(big.snap != nullptr && st == IMPULSE_OK);

            // P1-1: prepare_snapshot must decode 40k BOOL attr without arena OOM or silent drop
            CHECK(impulse_vm_prepare_snapshot(big.snap) == IMPULSE_VM_OK);
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(big.snap,
                "(query (collect :scalar \"c\" (cardinality (node-filter (domain-all \"Node\") \"flag\" = true))))", &stmt) == IMPULSE_OK);
            std::vector<uint8_t> exact_buf(impulse_stmt_buffer_size(stmt));
            CHECK(impulse_stmt_execute(stmt, exact_buf.data(), exact_buf.size()) == IMPULSE_OK);
            CHECK(static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 20000ULL);
            impulse_stmt_finalize(stmt);

            // P1-2: OP_NODE_FILTER over all 40k matching nodes with EXACT planned guaranteed_scratch_bytes!
            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impscm(
                "(query (collect :scalar \"c\" (cardinality (node-filter (domain-all \"Node\") \"score\" >= 0))))",
                big.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bp, bl, big.snap, 1, &plan) == IMPULSE_VM_OK);
            AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
            std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
            uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bp, bl, big.snap, &params, tight_ws.ws,
                                     reinterpret_cast<void*>(rp_a), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(tight_ws.ws, 0, &ov) != 0 && ov.i64_data[0] == N);
            impulse_vm_free_bytes(bp);
        }

        // R6 P1-3: OP_LANE_REDUCE_ATTR with 64 lanes on 4-node domain fits exact planned max_result_bytes!
        {
            std::ostringstream ss;
            ss << "(query (let ([L (lane-init-seeds \"Node\"";
            for (int i = 0; i < 64; ++i) ss << " " << (i % 4);
            ss << ")] [sc (load-node-attr \"Node\" \"score\")]) "
               << "(collect :vec \"s\" (lane-reduce-attr L sc :sum))))";
            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impscm(ss.str().c_str(), g.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bp, bl, g.snap, 1, &plan) == IMPULSE_VM_OK);
            AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
            std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
            uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bp, bl, g.snap, &params, tight_ws.ws,
                                     reinterpret_cast<void*>(rp_a), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(tight_ws.ws, 0, &ov) != 0 && ov.length == 64);
            impulse_vm_free_bytes(bp);
        }

        // R6 P2-3 & P2-5: Failed second run clears stale statement metadata; mixed dynamic u64 vs i64 rejected
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "(query (param $a i64) (collect :scalar \"x\" $a))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_int(stmt, "$a", 42) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), 16) == IMPULSE_ERR_INVALID_ARGUMENT);
            CHECK(impulse_stmt_row_count(stmt) == 0 && impulse_stmt_column_count(stmt) == 0);
            impulse_stmt_finalize(stmt);

            expect_scm_err("(query (param $u u64) (param $i i64) (collect :scalar \"eq\" (= $u $i)))", "TYPE_MISMATCH");
        }
    }

    // =========================================================================
    // Round 7 SWE-Sweep Gap Coverage Tests (All 5 P0 + 4 P1 + P2s)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R7 P0-1: ImpLog auxiliary filtered / negated / multi-hop branches rejected (never silently dropped!)
        {
            expect_implog_err("r(X, Z) :- EDGE(X, Y), Y.score >= 999, NEXT(X, Z).\n?- r(0, Z).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err("r(X, Z) :- EDGE(X, Y), !NEXT(Y, _), NEXT(X, Z).\n?- r(0, Z).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err("r(X, Z) :- NEXT(X, Y), NEXT(Y, W), EDGE(X, Z).\n?- r(3, Z).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err("u(Z) :- NEXT(X, Y), Y.score >= 999, EDGE(X, Z).\n?- u(Z).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        }

        // R7 P0-2 & P1-4: ImpLog :transitive* rejects constant/$param mid; order-independent .seed() & duplicate ?-
        {
            expect_implog_err("reach(X, Y) :- NEXT(X, Y).\nreach(X, Z) :- reach(X, 42), NEXT(42, Z).\n?- reach(0, Z).\n",
                              "UNSUPPORTED_DATALOG_FRAGMENT");
            expect_implog_err("reach(X, Y) :- NEXT(X, Y).\nreach(X, Z) :- reach(X, $m), NEXT($m, Z).\n?- reach(0, Z).\n",
                              "UNSUPPORTED_DATALOG_FRAGMENT");
            // .seed() AFTER ?- goal conflict MUST also be rejected!
            expect_implog_err("r(X, Y) :- NEXT(X, Y).\n?- r(2, Y).\n.seed(1)\n", "PARSE_ERROR");
            expect_implog_err("r(X, Y) :- NEXT(X, Y).\n?- r($u, Y).\n.seed(1)\n", "PARSE_ERROR");
            // Duplicate ?- goals rejected
            expect_implog_err("r(X, Y) :- NEXT(X, Y).\n?- r(0, Y).\n?- r(1, Y).\n", "PARSE_ERROR");
        }

        // R7 P0-3: edge-stream FLAG_ACCUM preserves non-zero acc, two sequential edge-streams, and non-empty out_f!
        {
            impulse_stmt_t* stmt = nullptr;
            // Non-zero initial accumulator
            const char* q_nz =
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 10.0)]) "
                "(edge-stream :fwd \"EDGE\" f (lambda (u v e) (scatter-add acc v 1.0))) "
                "(collect :vec \"out\" acc)))";
            CHECK(impulse_stmt_prepare(g.snap, q_nz, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(std::fabs(ov[0] - 10.0) < 1e-9 && std::fabs(ov[1] - 11.0) < 1e-9 &&
                  std::fabs(ov[2] - 11.0) < 1e-9 && std::fabs(ov[3] - 10.0) < 1e-9);
            impulse_stmt_finalize(stmt);

            // Two sequential edge-streams accumulating into same acc
            const char* q_seq =
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(edge-stream :fwd \"EDGE\" f (lambda (u v e) (scatter-add acc v 1.0))) "
                "(edge-stream :fwd \"NEXT\" f (lambda (u v e) (scatter-add acc v 10.0))) "
                "(collect :vec \"out\" acc)))";
            CHECK(impulse_stmt_prepare(g.snap, q_seq, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* sv = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(std::fabs(sv[0] - 0.0) < 1e-9 && std::fabs(sv[1] - 11.0) < 1e-9 &&
                  std::fabs(sv[2] - 1.0) < 1e-9 && std::fabs(sv[3] - 0.0) < 1e-9);
            impulse_stmt_finalize(stmt);

            // Non-empty pre-existing yield-frontier preserves node 3!
            const char* q_yf =
                "(query (let ([f (seed \"Node\" 0)] [out (seed \"Node\" 3)]) "
                "(edge-stream :fwd \"NEXT\" f (lambda (u v e) (yield-frontier out v))) "
                "(collect :frontier-ids \"out\" out)))";
            CHECK(impulse_stmt_prepare(g.snap, q_yf, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            const uint64_t* yv = static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(yv[0] == 1 && yv[1] == 3);
            impulse_stmt_finalize(stmt);
        }

        // R7 P0-4: Hoisted dynamic scalar decimal in edge-stream + subsequent literal in (where ...) does NOT clobber R1!
        {
            const char* q_hdec =
                "(query (param $d (decimal 10 1)) "
                "(let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" (decimal 10 2) (dec \"0.00\" 10 2))]) "
                "(edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                "(scatter-add acc v $d) "
                "(where (> (attr v \"score\") 10)))) "
                "(collect :vec \"out\" acc)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_hdec, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_int(stmt, "$d", 25) == IMPULSE_OK); // 2.5 -> 250 at scale 2!
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const int64_t* dv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(dv[0] == 0 && dv[1] == 250 && dv[2] == 250 && dv[3] == 0);
            impulse_stmt_finalize(stmt);
        }

        // R7 P0-5: Mixed signed i64 / unsigned u64 comparisons rejected in vector, node-filter, and walk+filter; valid u64 cmp works
        {
            expect_scm_err("(query (collect :vec \"b\" (> (degree :fwd \"EDGE\") -1)))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"u64_attr\" > -5)))", "TYPE_MISMATCH");
            expect_scm_err("(query (param $u u64) (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"score\" > $u)))", "TYPE_MISMATCH");
            expect_scm_err("(query (param $u u64) (collect :frontier-ids \"f\" (node-filter (walk :fwd \"EDGE\" (seed \"Node\" 0)) \"score\" > $u)))", "TYPE_MISMATCH");

            // Valid unsigned attribute comparison with non-negative literal succeeds!
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"u64_attr\" >= 30)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            const uint64_t* uv = static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(uv[0] == 2 && uv[1] == 3);
            impulse_stmt_finalize(stmt);
        }

        // R7 P1-1: OP_VEC_POINT (cast (attr u "score") f64) inside edge-stream executes cleanly!
        {
            const char* q_mcast =
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                "(scatter-add acc v (cast (attr u \"score\") f64)))))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_mcast, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(std::fabs(ov[0] - 0.0) < 1e-9 && std::fabs(ov[1] - 10.0) < 1e-9 && std::fabs(ov[2] - 10.0) < 1e-9);
            impulse_stmt_finalize(stmt);
        }

        // R7 P1-2 & P1-3: Tight planner execution for OP_LANE_WALK, OP_LANE_FILTER_QUORUM, OP_LANE_REDUCE_AND, and string OP_COLLECT!
        {
            SnapshotGuard big_l;
            big_l.path = "test_r7_lane_planner.imps";
            const uint32_t N = 12000u;
            std::vector<uint32_t> off(N + 1u);
            std::vector<uint32_t> tgt(N);
            for (uint32_t i = 0; i < N; ++i) { off[i] = i; tgt[i] = (i + 1u) % N; }
            off[N] = N;
            std::string str_blob;
            std::vector<uint32_t> str_off(N + 1u);
            for (uint32_t i = 0; i < N; ++i) {
                str_off[i] = static_cast<uint32_t>(str_blob.size());
                str_blob += "long_string_value_payload_";
            }
            str_off[N] = static_cast<uint32_t>(str_blob.size());

            impulse_writer_t* w = impulse_writer_create(big_l.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "label", 0x0Bu, 1u, str_blob.data(), str_blob.size(),
                                                      str_off.data(), str_off.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 0, 0, 4, 4, N, N, 0,
                off.data(), off.size() * sizeof(uint32_t), tgt.data(), tgt.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "RING") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            big_l.snap = impulse_snapshot_open(big_l.path.c_str(), &st);
            CHECK(big_l.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(big_l.snap) == IMPULSE_VM_OK);

            // OP_LANE_WALK + OP_LANE_FILTER_QUORUM + OP_LANE_REDUCE_AND with exact planned scratch & result buffers!
            {
                const char* q_lw =
                    "(query (let ([L0 (lane-init-seeds \"Node\" 0 1 2 3)] "
                    "[L1 (lane-walk :fwd \"RING\" L0)] "
                    "[F1 (lane-filter-quorum L1 1)] "
                    "[F2 (lane-reduce-and L1 1)]) "
                    "(collect :scalar \"c\" (cardinality F1))))";
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impscm(q_lw, big_l.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bp, bl, big_l.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
                std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
                uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bp, bl, big_l.snap, &params, tight_ws.ws,
                                         reinterpret_cast<void*>(rp_a), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(tight_ws.ws, 0, &ov) != 0 && ov.i64_data[0] == 4);
                impulse_vm_free_bytes(bp);
            }

            // String vector OP_COLLECT with 26-byte strings fits exact planned max_result_bytes!
            {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impscm("(query (collect :vec \"lbl\" (load-node-attr \"Node\" \"label\")))",
                                             big_l.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bp, bl, big_l.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
                std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
                uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bp, bl, big_l.snap, &params, tight_ws.ws,
                                         reinterpret_cast<void*>(rp_a), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
                impulse_vm_free_bytes(bp);
            }
        }

        // R7 P2-2 / P2-7 / P2-8: >=13 live outer vectors across edge-stream, collect in loop rejected, reduce on str rejected, uppercase PARAM/COLLECT
        {
            std::ostringstream ss;
            ss << "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)] ";
            for (int i = 0; i < 13; ++i) ss << "[v" << i << " (vec-fill \"Node\" f64 1.0)] ";
            ss << "[es (edge-stream :fwd \"EDGE\" f (lambda (u v e) (scatter-add acc v (cast (attr u \"score\") f64))))] ";
            ss << "[keep (+ es v0)]) (collect :vec \"o\" keep)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, ss.str().c_str(), &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            impulse_stmt_finalize(stmt);

            expect_scm_err("(query (repeat 2 (x 0) (collect :scalar \"c\" x)))", "PARSE_ERROR");
            expect_scm_err("(query (collect :scalar \"s\" (reduce :sum (load-node-attr \"Node\" \"role\"))))", "TYPE_MISMATCH");

            // Uppercase ImpK PARAM / COLLECT detected as ImpK
            CHECK(impulse_stmt_prepare(g.snap, "PARAM $k : f64\nv = vec_fill(\"Node\", f64, $k)\nCOLLECT v :vec", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_float(stmt, "$k", 3.25) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(std::fabs(static_cast<const double*>(impulse_stmt_column_data(stmt, 0))[0] - 3.25) < 1e-9);
            impulse_stmt_finalize(stmt);

            // Pillar 5 lane_keep E2E
            auto vk = run_impk("L0 = lane_seeds(\"Node\", 0, 1)\nL1 = lane_keep(L0, 2)\nF = lane_extract(L1, 1)\ncollect F :frontier-ids", g.snap, aw);
            CHECK(vk.length == 1 && vk.i64_data[0] == 1);
        }
    }

    // =========================================================================
    // Round 8 SWE-Sweep Gap Coverage Tests (All 5 P0 + 4 P1 + P2s)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R8 P0-1: Morsel OP_VEC_MATH_ARITH all subops (MIN, MAX, COPYSIGN, REM, RSQRT, FLOOR, CEIL, TRUNC, ROUND)
        {
            using namespace impulse::vm;
            auto run_morsel_math = [&](uint8_t subop_code, bool binary, double rhs_val,
                                       double exp_n1, double exp_n2) {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0); // F0 = {0}
                pb.emit_load_const_f64(2, 0.0);
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_F64, FLAG_SCALAR_RHS, 0, 0, 2, 0, 0, 0); // V0 = 0.0
                if (binary) pb.emit_load_const_f64(0, rhs_val);
                pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 4);
                pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 12, 9, 0, 0, 0, 1); // f32_val
                pb.emit(Opcode::OP_VEC_MATH_ARITH, subop_code, binary ? FLAG_SCALAR_RHS : 0u, 13, 12, binary ? 0u : 0u, 0, 0);
                pb.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD, FLAG_ACCUM, 0, 9, 13, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 4);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                CHECK(impulse_vm_validate(bytes.data(), bytes.size()).status == IMPULSE_VM_OK);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                impulse_vm_status_t st2 = impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob);
            if (st2 != IMPULSE_VM_OK) { std::cerr << "R15 P0-2 err: " << impulse_vm_status_string(st2) << " | " << impulse_get_last_error() << "\n"; }
            CHECK(st2 == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 4);
                CHECK(std::fabs(ov.f64_data[1] - exp_n1) < 1e-6);
                CHECK(std::fabs(ov.f64_data[2] - exp_n2) < 1e-6);
            };
            // Node 0 neighbors on EDGE: node 1 (f32_val=2.5), node 2 (f32_val=3.75)
            run_morsel_math(subop::kVEC_MATH_ARITH_MIN, true, 3.0, 2.5, 3.0);
            run_morsel_math(subop::kVEC_MATH_ARITH_MAX, true, 3.0, 3.0, 3.75);
            run_morsel_math(subop::kVEC_MATH_ARITH_COPYSIGN, true, -1.0, -2.5, -3.75);
            run_morsel_math(subop::kVEC_MATH_ARITH_REM, true, 2.0, 0.5, 1.75);
            run_morsel_math(subop::kVEC_MATH_ARITH_RSQRT, false, 0.0, 1.0 / std::sqrt(2.5), 1.0 / std::sqrt(3.75));
            run_morsel_math(subop::kVEC_MATH_ARITH_FLOOR, false, 0.0, 2.0, 3.0);
            run_morsel_math(subop::kVEC_MATH_ARITH_CEIL, false, 0.0, 3.0, 4.0);
            run_morsel_math(subop::kVEC_MATH_ARITH_TRUNC, false, 0.0, 2.0, 3.0);
            run_morsel_math(subop::kVEC_MATH_ARITH_ROUND, false, 0.0, 3.0, 4.0);
        }

        // R8 P0-2: Morsel OP_VEC_CMP BETWEEN (subop 6) on F64
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 2, 0); // F0 = {2} (neighbors: 0, 1, 3)
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 1, 0, 0, 0, 0, 0);  // F1 = {}
            pb.emit_load_const_f64(0, 2.0);
            pb.emit_load_const_f64(1, 4.0);
            pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 5);
            pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 12, 9, 0, 0, 0, 1); // f32_val
            pb.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_BETWEEN, FLAG_SCALAR_RHS, 13, 12, 0, 1, 0);
            pb.emit(Opcode::OP_SET_CONVERT, 2u, 0, 9, 13, 0, 0, 0);
            pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER,
                        FLAG_ACCUM | FLAG_MASKED_S3, 1, 9, 0, 9, 0, 0);
            pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 5);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();
            CHECK(impulse_vm_validate(bytes.data(), bytes.size()).status == IMPULSE_VM_OK);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            impulse_vm_status_t st2 = impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob);
            if (st2 != IMPULSE_VM_OK) { std::cerr << "R15 P0-2 err: " << impulse_vm_status_string(st2) << " | " << impulse_get_last_error() << "\n"; }
            CHECK(st2 == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 1 && ov.i64_data[0] == 1);
        }

        // R8 P0-3: ImpLog multi-domain binary IDB source-domain isolation (AGENTS.md §3.14)
        {
            SnapshotGuard md;
            md.path = "test_r8_multidom_implog.imps";
            uint32_t r1_off[3] = {0, 1, 2};
            uint32_t r1_tgt[2] = {0, 1};
            uint32_t r2_off[3] = {0, 1, 2};
            uint32_t r2_tgt[2] = {1, 2};
            impulse_writer_t* w = impulse_writer_create(md.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 2) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "Group") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, 2) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 2, 1, "Doc") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 2, 3) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 2, 0, 4, 4, 2, 2, 0,
                r1_off, sizeof(r1_off), r1_tgt, sizeof(r1_tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "REL1") == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 1, 2, 0, 4, 4, 2, 2, 0,
                r2_off, sizeof(r2_off), r2_tgt, sizeof(r2_tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 1, "REL2") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            md.snap = impulse_snapshot_open(md.path.c_str(), &st);
            CHECK(md.snap != nullptr && st == IMPULSE_OK);

            auto expect_md_err = [&](const char* dl, const char* needle) {
                uint8_t* bp = nullptr; size_t bl = 0; char eb[512] = {0};
                int rc = impulse_compile_implog(dl, md.snap, 1, &bp, &bl, eb, sizeof(eb));
                CHECK(rc != 0);
                CHECK(std::string(eb).find(needle) != std::string::npos);
            };
            expect_md_err("r(X, Y) :- REL1(X, Y).\nr(X, Y) :- REL2(X, Y).\n?- r(1, Y).\n", "DOMAIN_MISMATCH");
            expect_md_err("r1(X, Y) :- REL1(X, Y).\nr2(X, Y) :- r1(X, Y), REL2(X, Y).\n?- r2(1, Y).\n", "DOMAIN_MISMATCH");
            expect_md_err("r1(X, Y) :- REL1(X, Y).\nr2(X, Y) :- r1(X, Y), !REL2(X, Y).\n?- r2(1, Y).\n", "DOMAIN_MISMATCH");
        }

        // R8 P0-4: Single-atom unary ImpLog rules with .seed(...) preserve seed filtering and direction
        {
            auto run_implog_ids = [&](const char* dl) -> std::vector<uint64_t> {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, dl, &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                size_t n = impulse_stmt_row_count(stmt);
                const uint64_t* ptr = static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0));
                std::vector<uint64_t> out(ptr, ptr + n);
                impulse_stmt_finalize(stmt);
                return out;
            };
            auto v1 = run_implog_ids(".seed(1)\nhas_out(X) :- EDGE(X, _).\n?- has_out(X).\n");
            CHECK(v1.size() == 1 && v1[0] == 1);
            auto v2 = run_implog_ids(".seed(3)\nhas_out(X) :- NEXT(X, Y).\n?- has_out(X).\n");
            CHECK(v2.empty());
            auto v3 = run_implog_ids(".seed(1)\nhas_out(X) :- NEXT(X, Y).\n?- has_out(X).\n");
            CHECK(v3.size() == 1 && v3[0] == 1);
        }

        // R8 P0-5, P1-3, P1-4, P2-5: edge-stream return guard, scalar hoisting, nested/alias rejection, u64 literals
        {
            // P0-5: returning morsel-private V-reg rejected
            expect_scm_err(
                "(query (let ([f (seed \"Node\" 0)]) "
                "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) (attr v \"score\"))))))",
                "PARSE_ERROR");
            // P1-4: nested edge-stream & yield-frontier aliasing src_f rejected
            expect_scm_err(
                "(query (let ([f (seed \"Node\" 0)] [o (frontier-empty \"Node\")]) "
                "(collect :frontier-ids \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                "(edge-stream :fwd \"NEXT\" f (lambda (a b c) (yield-frontier o b))))))))",
                "PARSE_ERROR");
            expect_scm_err(
                "(query (let ([f (seed \"Node\" 0)]) "
                "(collect :frontier-ids \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) (yield-frontier f v))))))",
                "PARSE_ERROR");

            // P1-3: scalar param arithmetic + cast inside edge-stream hoisted cleanly
            {
                const char* q_hoist =
                    "(query (param $k f64) "
                    "(let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                    "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                    "(where (> (attr v \"score\") (cast (* $k 2.0) i64))) "
                    "(scatter-add acc v (+ $k 1.0)))))))";
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, q_hoist, &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_float(stmt, "$k", 12.0) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
                CHECK(std::fabs(ov[0] - 0.0) < 1e-9 && std::fabs(ov[1] - 0.0) < 1e-9 &&
                      std::fabs(ov[2] - 13.0) < 1e-9 && std::fabs(ov[3] - 0.0) < 1e-9);
                impulse_stmt_finalize(stmt);
            }

            // P2-5: unsigned literal >= 2^63 keeps ScalarU64 (works vs u64 degree, rejected vs signed i64 score)
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap,
                    "(query (collect :vec \"b\" (> (degree :fwd \"EDGE\") 0x8000000000000000)))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 4);
                impulse_stmt_finalize(stmt);
                expect_scm_err("(query (collect :vec \"b\" (> (load-node-attr \"Node\" \"score\") 0x8000000000000000)))",
                               "TYPE_MISMATCH");
            }
        }

        // R8 P1-1 & P1-2: Tight planner execution at N=25,000 for OP_VECTOR_ANN_SEARCH and OP_TOP_K!
        {
            SnapshotGuard big_v;
            big_v.path = "test_r8_ann_topk_planner.imps";
            const uint32_t N = 25000u;
            std::vector<int64_t> sc(N);
            std::vector<float> emb(N * 2u);
            for (uint32_t i = 0; i < N; ++i) {
                sc[i] = static_cast<int64_t>(i);
                emb[i * 2u] = static_cast<float>(i) * 0.001f;
                emb[i * 2u + 1u] = 1.0f;
            }
            impulse_writer_t* w = impulse_writer_create(big_v.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "score", 4u, 1u, sc.data(), sc.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "emb", 6u, 2u, emb.data(), emb.size() * sizeof(float), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            big_v.snap = impulse_snapshot_open(big_v.path.c_str(), &st);
            CHECK(big_v.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(big_v.snap) == IMPULSE_VM_OK);

            // P1-2: OP_TOP_K with exact planned scratch & result buffers
            {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impk("s = load(\"Node\", \"score\")\nt = topk(s, 2000)\ncollect t :vec",
                                           big_v.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bp, bl, big_v.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
                std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
                uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bp, bl, big_v.snap, &params, tight_ws.ws,
                                         reinterpret_cast<void*>(rp_a), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(tight_ws.ws, 0, &ov) != 0 && ov.length == 2000);
                impulse_vm_free_bytes(bp);
            }

            // P1-1: OP_VECTOR_ANN_SEARCH with exact planned scratch & result buffers
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(big_v.snap,
                    "param $q : vec(f64)\nf = ann_search(\"Node\", \"emb\", $q, 10)\ncollect f :vec",
                    &stmt) == IMPULSE_OK);
                float qv[2] = {24.999f, 1.0f};
                CHECK(impulse_stmt_bind_vector(stmt, "$q", qv, 2) == IMPULSE_OK);
                std::vector<uint8_t> exact_buf(impulse_stmt_buffer_size(stmt));
                CHECK(impulse_stmt_execute(stmt, exact_buf.data(), exact_buf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 10);
                impulse_stmt_finalize(stmt);
            }
        }
    }

    // =========================================================================
    // Round 9 SWE-Sweep Gap Coverage Tests (All 6 P1 + 2 P2 + P3s)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R9 P1-1: impulse_vm_plan_memory with snapshot == nullptr on OP_LOAD_COLUMN / OP_GATHER_* (no SIGSEGV)
        {
            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impscm(
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)] [s (load-node-attr \"Node\" \"score\")]) "
                "(edge-stream :fwd \"EDGE\" f (lambda (u v e) (scatter-add acc v (+ (edge-attr e \"weight\") (cast (attr v \"score\") f64))))) "
                "(collect :vec \"o\" acc)))", g.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bp, bl, nullptr, 1, &plan) == IMPULSE_VM_OK);
            CHECK(plan.guaranteed_scratch_bytes > 0);
            impulse_vm_free_bytes(bp);
        }

        // R9 P1-2: Tight planner execution for OP_GATHER_NODE_ATTR on string column (16B VmStrSlice) & scalar string VEC_GET
        {
            SnapshotGuard big_s;
            big_s.path = "test_r9_str_gather_planner.imps";
            const uint32_t N = 12000u;
            std::string str_blob;
            std::vector<uint32_t> str_off(N + 1u);
            for (uint32_t i = 0; i < N; ++i) {
                str_off[i] = static_cast<uint32_t>(str_blob.size());
                str_blob += "key_payload_value_";
            }
            str_off[N] = static_cast<uint32_t>(str_blob.size());
            impulse_writer_t* w = impulse_writer_create(big_s.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "label", 0x0Bu, 1u, str_blob.data(), str_blob.size(),
                                                      str_off.data(), str_off.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            big_s.snap = impulse_snapshot_open(big_s.path.c_str(), &st);
            CHECK(big_s.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(big_s.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, 1u, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), big_s.snap, 1, &plan) == IMPULSE_VM_OK);
            AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
            std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
            uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), big_s.snap, &params, tight_ws.ws,
                                     reinterpret_cast<void*>(rp_a), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
        }

        // R9 P1-3: ImpLog comparison parser accepts float literals and dotted string literals
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "high(X, Y) :- EDGE(X, Y), Y.f32_val > 2.0.\n?- high(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2); // nodes 1 (2.5) and 2 (3.75)
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap,
                "high2(X, Y) :- EDGE(X, Y), 3.0 < Y.f32_val.\n?- high2(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1); // node 2 (3.75)
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap,
                "dotted(X, Y) :- EDGE(X, Y), Y.role == \"alice@example.com\".\n?- dotted(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 0);
            impulse_stmt_finalize(stmt);
        }

        // R9 P1-4: ImpLog cross-domain unary .seed() & mutually recursive 3-pred binary SCC rejection
        {
            SnapshotGuard md2;
            md2.path = "test_r9_multidom_scc.imps";
            uint32_t ab_off[3] = {0, 1, 2}, ab_tgt[2] = {0, 1};
            uint32_t bb_off[4] = {0, 1, 2, 2}, bb_tgt[2] = {1, 2};
            uint32_t db_off[3] = {0, 1, 2}, db_tgt[2] = {1, 2};
            impulse_writer_t* w = impulse_writer_create(md2.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 2) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "Group") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, 2) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 2, 1, "Doc") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 2, 3) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 0, 2, 0, 4, 4, 2, 2, 0,
                ab_off, sizeof(ab_off), ab_tgt, sizeof(ab_tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "OWNS") == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 1, 2, 0, 4, 4, 2, 2, 0,
                db_off, sizeof(db_off), db_tgt, sizeof(db_tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 1, "GRANTS") == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 2, 2, 0, 4, 4, 3, 2, 0,
                bb_off, sizeof(bb_off), bb_tgt, sizeof(bb_tgt),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 2, "LINK") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            md2.snap = impulse_snapshot_open(md2.path.c_str(), &st);
            CHECK(md2.snap != nullptr && st == IMPULSE_OK);

            auto expect_md2_err = [&](const char* dl, const char* needle) {
                uint8_t* bp = nullptr; size_t bl = 0; char eb[512] = {0};
                int rc = impulse_compile_implog(dl, md2.snap, 1, &bp, &bl, eb, sizeof(eb));
                CHECK(rc != 0);
                CHECK(std::string(eb).find(needle) != std::string::npos);
            };
            // Disjunctive unary rules with .seed(0) across User and Group
            expect_md2_err(
                ".seed(0)\nacc(D) :- OWNS(U, D).\nacc(D) :- GRANTS(G, D).\n?- acc(D).\n",
                "DOMAIN_MISMATCH");
            // 3-predicate mutually recursive binary SCC aliasing User and Group via !GRANTS(X, Y)
            expect_md2_err(
                "a(X, Y) :- OWNS(X, Y).\n"
                "a(X, Y) :- b(X, Z), LINK(Z, Y).\n"
                "b(X, Y) :- c(X, Z), LINK(Z, Y), !GRANTS(X, Y).\n"
                "c(X, Y) :- a(X, Z), LINK(Z, Y).\n"
                "?- a(0, Y).\n",
                "DOMAIN_MISMATCH");
        }

        // R9 P1-5: Morsel OP_VEC_CMP mixed F64 vs I64 vector works (not all-NULL) & F64 vs Str returns TYPE_MISMATCH
        {
            using namespace impulse::vm;
            // F64 f32_val ({1.25, 2.5, 3.75, 5.0}) < I64 score ({10, 20, 30, 40}) -> all neighbors match!
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 1, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 6);
                pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 12, 9, 0, 0, 0, 1); // f32_val (F64)
                pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 13, 9, 0, 0, 0, 0); // score (I64)
                pb.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_LT, 0, 14, 12, 13, 0, 0);
                pb.emit(Opcode::OP_SET_CONVERT, 2u, 0, 9, 14, 0, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER,
                            FLAG_ACCUM | FLAG_MASKED_S3, 1, 9, 0, 9, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 6);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                impulse_vm_status_t st2 = impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob);
            if (st2 != IMPULSE_VM_OK) { std::cerr << "R15 P0-2 err: " << impulse_vm_status_string(st2) << " | " << impulse_get_last_error() << "\n"; }
            CHECK(st2 == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 2);
            }
            // F64 f32_val < Str role -> IMPULSE_VM_ERR_TYPE_MISMATCH
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 4);
                pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 12, 9, 0, 0, 0, 1); // f32_val (F64)
                pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 13, 9, 0, 0, 0, 3); // role (Str)
                pb.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_LT, 0, 14, 12, 13, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 4);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_ERR_TYPE_MISMATCH);
            }
        }

        // R9 P1-6, P2-1, P2-2, P3-2: VecI64 div & ScalarU64 mix rejection, partial column state cleanup, embedded implog in morsel, edge-attr cursor check
        {
            expect_scm_err("(query (collect :vec \"d\" (/ (vec-fill \"Node\" i64 7) 2)))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :vec \"d\" (safe-div (vec-fill \"Node\" i64 1) 2)))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :vec \"s\" (+ (vec-fill \"Node\" i64 1) (cardinality (domain-all \"Node\")))))", "TYPE_MISMATCH");

            // P2-1: Mid-loop marshaling failure leaves 0 columns and 0 rows
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (collect :vec \"sc\" (load-node-attr \"Node\" \"score\")) "
                "(collect :vec \"rl\" (load-node-attr \"Node\" \"role\")))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);
            CHECK(impulse_stmt_column_count(stmt) == 0 && impulse_stmt_row_count(stmt) == 0);
            impulse_stmt_finalize(stmt);

            // P2-2: Embedded implog/impk inside edge-stream rejected
            expect_scm_err(
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                "(implog \"r(X, Y) :- EDGE(X, Y). ?- r(0, Y).\") (scatter-add acc v 1.0))))))",
                "PARSE_ERROR");

            // P3-2: Wrong cursor in edge-attr rejected
            expect_scm_err(
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                "(scatter-add acc v (edge-attr u \"weight\")))))))",
                "UNBOUND_SYMBOL");
        }
    }

    // =========================================================================
    // Round 10 SWE-Sweep Gap Coverage Tests (All 3 P0 + 6 P1 + 4 P2 + P3s)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R10 P0-1, P0-2, P0-3, P1-1: Tight planner for OP_FILTER_MORSEL, OP_LANE_INIT_GROUPS (Dom1),
        // MultiLane OP_LOAD_PARAM, and multi-commit edge-stream (4 simultaneous scatter-adds)
        {
            SnapshotGuard big10;
            big10.path = "test_r10_planner_tight.imps";
            const uint32_t N0 = 10u;
            const uint32_t N1 = 30000u;
            std::vector<uint32_t> off(N1 + 1u);
            std::vector<uint32_t> tgt(N1);
            std::vector<int64_t> nodes_v(N1);
            std::vector<int64_t> lanes_v(N1);
            for (uint32_t i = 0; i < N1; ++i) {
                off[i] = i;
                tgt[i] = (i + 1u) % N1;
                nodes_v[i] = static_cast<int64_t>(i);
                lanes_v[i] = static_cast<int64_t>(i % 4u);
            }
            off[N1] = N1;
            impulse_writer_t* w = impulse_writer_create(big10.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Tiny") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "Big") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, N1) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 1, "nid", 4u, 1u, nodes_v.data(), nodes_v.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 1, "grp", 4u, 1u, lanes_v.data(), lanes_v.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 1, 1, 0, 4, 4, N1, N1, 0,
                off.data(), off.size() * sizeof(uint32_t), tgt.data(), tgt.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "RING") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            big10.snap = impulse_snapshot_open(big10.path.c_str(), &st);
            CHECK(big10.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(big10.snap) == IMPULSE_VM_OK);

            auto exec_exact_plan = [&](const uint8_t* bp, size_t bl, const impulse_vm_params_t* p_in) {
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bp, bl, big10.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
                std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
                uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
                impulse_vm_params_t params = p_in ? *p_in : impulse_vm_params_t{};
                params.gas_limit = UINT64_MAX;
                size_t ob = 0;
                CHECK(impulse_vm_execute(bp, bl, big10.snap, &params, tight_ws.ws,
                                         reinterpret_cast<void*>(rp_a), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
            };

            // P0-1: OP_FILTER_MORSEL over 30k nodes in Dom1 with exact planned scratch
            {
                using namespace impulse::vm;
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 1, 0); // F0 = all(Dom1)
                pb.emit_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 1, 2);
                pb.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_COUNT_ADD_R, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 1, 2);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                exec_exact_plan(bytes.data(), bytes.size(), nullptr);
            }

            // P0-2: OP_LANE_INIT_GROUPS on Dom1 (N0=10 vs N1=30k) with exact planned scratch
            {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impscm(
                    "(query (let ([ns (load-node-attr \"Big\" \"nid\")] [gs (load-node-attr \"Big\" \"grp\")] "
                    "[L (lane-init-groups \"Big\" ns gs)]) "
                    "(collect :scalar \"c\" (cardinality (lane-filter-quorum L 1)))))",
                    big10.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
                exec_exact_plan(bp, bl, nullptr);
                impulse_vm_free_bytes(bp);
            }

            // P0-3: OP_LOAD_PARAM .frontier with MultiLane param on Dom1 (30k nodes) plans >= 56 * N1 bytes!
            {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impscm(
                    "(query (param $lf (lane-frontier \"Big\")) "
                    "(collect :scalar \"c\" (cardinality (lane-filter-quorum $lf 1))))",
                    big10.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bp, bl, big10.snap, 1, &plan) == IMPULSE_VM_OK);
                CHECK(plan.guaranteed_scratch_bytes >= static_cast<size_t>(N1) * 56u);
                impulse_vm_free_bytes(bp);
            }

            // P1-1: Single edge-stream with 4 simultaneous scatter-add accumulators on 30k nodes with exact planned scratch
            {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                int crc = impulse_compile_impscm(
                    "(query (let ([f (domain-all \"Big\")] "
                    "[a0 (vec-fill \"Big\" f64 0.0)] [a1 (vec-fill \"Big\" f64 0.0)] "
                    "[a2 (vec-fill \"Big\" f64 0.0)] [a3 (vec-fill \"Big\" f64 0.0)]) "
                    "(edge-stream :fwd \"RING\" f (lambda (u v e) "
                    "(scatter-add a0 v 1.0) (scatter-add a1 v 2.0) (scatter-add a2 v 3.0) (scatter-add a3 v 4.0))) "
                    "(collect :scalar \"s\" (reduce :sum (+ (+ a0 a1) (+ a2 a3))))))",
                    big10.snap, 1, &bp, &bl, be, sizeof(be));
                if (crc != 0) std::cerr << "R10 P1-1 compile err: " << be << "\n";
                CHECK(crc == 0);
                exec_exact_plan(bp, bl, nullptr);
                impulse_vm_free_bytes(bp);
            }
        }

        // R10 P1-2 & P1-3: Scalar u64 signedness rejection, SCALAR_U64 runtime tag preservation, exact u64<->f64 casts
        {
            expect_scm_err("(query (param $u u64) (param $i i64) (collect :scalar \"q\" (/ $u $i)))", "TYPE_MISMATCH");

            // u64 + u64 emits runtime U64 tag (0x09)
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, "(query (param $a u64) (param $b u64) (collect :scalar \"s\" (+ $a $b)))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_int(stmt, "$a", 10) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_int(stmt, "$b", 20) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_column_type(stmt, 0) == 0x09);
                CHECK(static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 30ULL);
                impulse_stmt_finalize(stmt);
            }

            // (cast $u f64) for u64 >= 2^63 returns +9223372036854775808.0 (positive!)
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, "(query (collect :scalar \"f\" (cast 0x8000000000000000 f64)))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                double fv = static_cast<const double*>(impulse_stmt_column_data(stmt, 0))[0];
                CHECK(fv == 9223372036854775808.0);
                impulse_stmt_finalize(stmt);
            }

            // (cast -1.0 u64) == 0ULL (0x09), (cast 1e19 u64) == 10000000000000000000ULL (0x09), (cast $i u64) has tag 0x09
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap,
                    "(query (param $a f64) (param $b f64) (param $i i64) "
                    "(collect :scalar \"z\" (cast $a u64)) "
                    "(collect :scalar \"h\" (cast $b u64)) "
                    "(collect :scalar \"u\" (cast $i u64)))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_float(stmt, "$a", -1.0) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_float(stmt, "$b", 1e19) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_int(stmt, "$i", 77) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_column_type(stmt, 0) == 0x09 &&
                      static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 0ULL);
                CHECK(impulse_stmt_column_type(stmt, 1) == 0x09 &&
                      static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 1))[0] == 10000000000000000000ULL);
                CHECK(impulse_stmt_column_type(stmt, 2) == 0x09 &&
                      static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 2))[0] == 77ULL);
                impulse_stmt_finalize(stmt);
            }
        }

        // R10 P1-4 & P1-5: ImpLog var.attr = null / != null on all types, and unsafe binary rule rejection
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "ok(X, Y) :- EDGE(X, Y), Y.score != null.\n?- ok(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap, "okf(X, Y) :- EDGE(X, Y), Y.f32_val != null.\n?- okf(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap, "ns(X, Y) :- EDGE(X, Y), Y.role = null.\n?- ns(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 0);
            impulse_stmt_finalize(stmt);

            expect_implog_err("p(X, Y) :- EDGE(Z, Y).\n?- p($s, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        }

        // R10 P1-6: Morsel OP_COALESCE supports BOOL and STR vectors
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 1, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 7);
            pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 12, 9, 0, 0, 0, 4); // active (BOOL)
            pb.emit(Opcode::OP_COALESCE, 0, 0, 13, 12, 12, 0, 0);
            pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 14, 9, 0, 0, 0, 3); // role (STR)
            pb.emit(Opcode::OP_COALESCE, 0, 0, 15, 14, 14, 0, 0);
            pb.emit(Opcode::OP_SET_CONVERT, 2u, 0, 9, 13, 0, 0, 0);
            pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER,
                        FLAG_ACCUM | FLAG_MASKED_S3, 1, 9, 0, 9, 0, 0);
            pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 7);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            impulse_vm_status_t st2 = impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob);
            if (st2 != IMPULSE_VM_OK) { std::cerr << "R15 P0-2 err: " << impulse_vm_status_string(st2) << " | " << impulse_get_last_error() << "\n"; }
            CHECK(st2 == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 1 && ov.i64_data[0] == 2);
        }

        // R10 P2-1 & P2-2: Inline % comment with apostrophe routes to ImpLog; ImpK auto-declared $s frontier kind preserved
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                ".seed(0). % don't change\nreach(X, Y) :- EDGE(X, Y).\n?- reach(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            impulse_stmt_finalize(stmt);

            std::string scm_s = ImpKCompiler::lower_to_impscm("d = bfs(EDGE, $s)\nout = $s\n", g.snap);
            CHECK(scm_s.find("(collect :frontier-bitset \"out\" out)") != std::string::npos);
            auto comp_s = ImpScmCompiler::compile(scm_s, g.snap, true);
            CHECK(impulse_vm_validate(comp_s.impb_bytes.data(), comp_s.impb_bytes.size()).status == IMPULSE_VM_OK);
        }
    }

    // =========================================================================
    // Round 11 SWE-Sweep Gap Coverage Tests (All 3 P0 + 5 P1 + P2)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R11 P0-1: Walk+Filter Fusion with != null and = null on i64 attr at opt_level=1
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (let ([s (seed \"Node\" 0)] [f (node-filter (walk :fwd \"EDGE\" s) \"score\" != null)]) "
                "(collect :frontier-ids \"out\" f)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap,
                "(query (let ([s (seed \"Node\" 0)] [f (node-filter (walk :fwd \"EDGE\" s) \"score\" = null)]) "
                "(collect :frontier-ids \"out\" f)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 0);
            impulse_stmt_finalize(stmt);
        }

        // R11 P0-2 & P1-5 (VecU64 overflow): Indexed nullable i64 conjunctive node-filter with = null & > null; VecU64 UINT64_MAX -> DECIMAL traps
        {
            SnapshotGuard idx_s;
            idx_s.path = "test_r11_idx_null_u64.imps";
            int64_t age_vals[4] = {0, 20, 0, 40};
            std::vector<uint8_t> age_payload(128u + sizeof(age_vals), 0u);
            age_payload[0] = static_cast<uint8_t>((1u << 1) | (1u << 3)); // nodes 0 and 2 are NULL!
            std::memcpy(age_payload.data() + 128u, age_vals, sizeof(age_vals));
            int64_t sc_vals[4] = {10, 20, 30, 40};
            uint64_t big_u64[4] = {1ULL, UINT64_MAX, 2ULL, 3ULL};
            impulse_writer_t* w = impulse_writer_create(idx_s.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(
                w, 0, "age", 0x84u, 1u, age_payload.data(), age_payload.size(), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "score", 4u, 1u, sc_vals, sizeof(sc_vals), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "big_u64", 0x14u, 1u, big_u64, sizeof(big_u64), nullptr, 0) == IMPULSE_OK);
            void* perm_age = nullptr; size_t perm_age_sz = 0;
            CHECK(impulse_index_build_permutation(age_vals, 4, 0x04, &perm_age, &perm_age_sz) == IMPULSE_OK);
            CHECK(impulse_writer_add_index(w, 0, 0xFFFFu, 0, 1u, "age_perm", perm_age, perm_age_sz, 0ULL) == IMPULSE_OK);
            impulse_index_free(perm_age);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            idx_s.snap = impulse_snapshot_open(idx_s.path.c_str(), &st);
            CHECK(idx_s.snap != nullptr && st == IMPULSE_OK);

            // P0-2: Conjunctive filter (= age null) AND (>= score 20) on indexed nullable column returns {2}
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(idx_s.snap,
                "(query (let ([f (node-filter (domain-all \"Node\") "
                "(lambda (u) (and (= (attr u \"age\") null) (>= (attr u \"score\") 20))))]) "
                "(collect :frontier-ids \"out\" f)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1);
            CHECK(static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2ULL);
            impulse_stmt_finalize(stmt);

            // P0-2: Ordering (> age null) on indexed column rejected with TYPE_MISMATCH
            uint8_t* bp = nullptr; size_t bl = 0; char eb[512] = {0};
            CHECK(impulse_compile_impscm(
                "(query (let ([f (node-filter (domain-all \"Node\") "
                "(lambda (u) (and (> (attr u \"age\") null) (>= (attr u \"score\") 20))))]) "
                "(collect :frontier-ids \"out\" f)))", idx_s.snap, 1, &bp, &bl, eb, sizeof(eb)) != 0);
            CHECK(std::string(eb).find("TYPE_MISMATCH") != std::string::npos);

            // P1-5: VecU64 containing UINT64_MAX cast to DECIMAL(18, 0) traps with ARITHMETIC_OVERFLOW (NOT -1!)
            bp = nullptr; bl = 0; eb[0] = '\0';
            CHECK(impulse_compile_impscm(
                "(query (collect :vec \"d\" (cast (load-node-attr \"Node\" \"big_u64\") (decimal 18 0))))",
                idx_s.snap, 1, &bp, &bl, eb, sizeof(eb)) == 0);
            impulse_vm_params_t vp{}; vp.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bp, bl, idx_s.snap, &vp, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_ERR_ARITHMETIC_OVERFLOW);
            impulse_vm_free_bytes(bp);
        }

        // R11 P0-3: Morsel-local let binding in V12..V15 is preserved across nested arithmetic
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(collect :vec \"o\" (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
                "(scatter-add acc v (let ([a (cast (attr u \"score\") f64)]) "
                "(+ (+ (* a 2.0) (* (+ a 1.0) (+ a 3.0))) a))))))))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            // a = 10 -> 2*10 + 11*13 + 10 = 173.0
            CHECK(std::fabs(ov[1] - 173.0) < 1e-9 && std::fabs(ov[2] - 173.0) < 1e-9);
            impulse_stmt_finalize(stmt);
        }

        // R11 P1-1: ImpLog IDB named *_rev does NOT collide with base IDB; transpose on head/goal/IDB rejected
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "path(X, Y) :- NEXT(X, Y).\npath_rev(X, Y) :- NEXT(Y, X).\n?- path(0, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 1ULL);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(g.snap,
                "path(X, Y) :- NEXT(X, Y).\npath_rev(X, Y) :- NEXT(Y, X).\n?- path_rev(1, Y).\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 0ULL);
            impulse_stmt_finalize(stmt);

            expect_implog_err("^path(X, Y) :- NEXT(X, Y).\n?- path(0, Y).\n", "PARSE_ERROR");
            expect_implog_err("path(X, Y) :- NEXT(X, Y).\n?- ^path(0, Y).\n", "PARSE_ERROR");
            expect_implog_err("path(X, Y) :- NEXT(X, Y).\nr(X, Y) :- ^path(X, Y).\n?- r(0, Y).\n", "UNSUPPORTED_DATALOG_FRAGMENT");
        }

        // R11 P1-3: OP_LOAD_PARAM_VEC on small-V snapshot with 4096-element vector param fits exact impulse_stmt_buffer_size
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, "(query (param $w (vec f32)) (collect :vec \"o\" $w))", &stmt) == IMPULSE_OK);
            std::vector<float> wv(4096, 1.5f);
            CHECK(impulse_stmt_bind_vector(stmt, "$w", wv.data(), wv.size()) == IMPULSE_OK);
            std::vector<uint8_t> exact_buf(impulse_stmt_buffer_size(stmt));
            CHECK(impulse_stmt_execute(stmt, exact_buf.data(), exact_buf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4096);
            impulse_stmt_finalize(stmt);
        }

        // R11 P1-4: ImpK jaccard($u) binds $u to domain-typed (id "Dom") preventing cross-domain reuse
        {
            SnapshotGuard md3;
            md3.path = "test_r11_impk_id_dom.imps";
            uint32_t o2[3] = {0, 1, 2}, t2[2] = {1, 0};
            impulse_writer_t* w = impulse_writer_create(md3.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 2) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "Product") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, 2) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 0, 0, 0, 4, 4, 2, 2, 0, o2, sizeof(o2), t2, sizeof(t2),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "REL_A") == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 1, 1, 0, 4, 4, 2, 2, 0, o2, sizeof(o2), t2, sizeof(t2),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 1, "REL_B") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            md3.snap = impulse_snapshot_open(md3.path.c_str(), &st);
            CHECK(md3.snap != nullptr && st == IMPULSE_OK);

            uint8_t* bp = nullptr; size_t bl = 0; char eb[512] = {0};
            CHECK(impulse_compile_impk("j1 = jaccard(REL_A, $u)\nj2 = jaccard(REL_B, $u)\ncollect j2 :vec",
                                       md3.snap, 1, &bp, &bl, eb, sizeof(eb)) != 0);
            CHECK(std::string(eb).find("TYPE_MISMATCH") != std::string::npos);
        }

        // R11 P1-5: Scalar u64 >= 2^63 to DECIMAL rejected (const) / traps ARITH_OVERFLOW (dynamic)
        {
            expect_scm_err("(query (collect :scalar \"x\" (+ (dec \"1.00\" 10 2) 18446744073709551615)))", "DECIMAL_OVERFLOW");
            expect_scm_err("(query (collect :scalar \"x\" (cast 18446744073709551615 (decimal 18 0))))", "DECIMAL_OVERFLOW");

            uint8_t* bp = nullptr; size_t bl = 0; char eb[256] = {0};
            CHECK(impulse_compile_impscm("(query (param $u u64) (collect :scalar \"x\" (cast $u (decimal 18 0))))",
                                         g.snap, 1, &bp, &bl, eb, sizeof(eb)) == 0);
            impulse_vm_param_binding_t bind{};
            bind.param_id = 0;
            bind.kind = IMPULSE_VM_PARAM_SCALAR_U64;
            bind.scalar_bits = UINT64_MAX;
            impulse_vm_params_t vp{}; vp.gas_limit = UINT64_MAX; vp.bindings = &bind; vp.binding_count = 1;
            size_t ob = 0;
            CHECK(impulse_vm_execute(bp, bl, g.snap, &vp, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_ERR_ARITHMETIC_OVERFLOW);
            impulse_vm_free_bytes(bp);
        }
    }

    // =========================================================================
    // Round 12 SWE-Sweep Gap Coverage Tests (All 5 P1 + 2 P2)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R12 P1-1: Multi-chunk non-accum scalar scatter_add preserves chunk rewind (no leak on 60+ chunks!)
        {
            SnapshotGuard dense12;
            dense12.path = "test_r12_morsel_chunks.imps";
            const uint32_t N = 4000u;
            const uint32_t DEG = 40u; // 160,000 edges -> ~40 chunks of 4096
            std::vector<uint32_t> off(N + 1u);
            std::vector<uint32_t> tgt(N * DEG);
            std::vector<double> sc(N, 1.0);
            for (uint32_t i = 0; i < N; ++i) {
                off[i] = i * DEG;
                for (uint32_t j = 0; j < DEG; ++j) tgt[i * DEG + j] = (i + j) % N;
            }
            off[N] = N * DEG;
            impulse_writer_t* w = impulse_writer_create(dense12.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "w", 7u, 1u, sc.data(), sc.size() * sizeof(double), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 0, 0, 0, 4, 4, N, N * DEG, 0,
                off.data(), off.size() * sizeof(uint32_t), tgt.data(), tgt.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "E") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            dense12.snap = impulse_snapshot_open(dense12.path.c_str(), &st);
            CHECK(dense12.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(dense12.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_load_const_f64(0, 1.0);
            pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_F64, FLAG_SCALAR_RHS, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 4);
            pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 12, 9, 0, 0, 0, 0);
            pb.emit(Opcode::OP_VEC_MATH_ARITH, subop::kVEC_MATH_ARITH_ADD, FLAG_SCALAR_RHS, 13, 12, 0, 0, 0);
            // Non-accum scalar scatter_add (previously set can_rewind_chunks = false and leaked every chunk!)
            pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD, FLAG_SCALAR_RHS, 0, 9, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 4);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), dense12.snap, 1, &plan) == IMPULSE_VM_OK);
            AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
            std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
            uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), dense12.snap, &params, tight_ws.ws,
                                     reinterpret_cast<void*>(rp_a), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(tight_ws.ws, 0, &ov) != 0 && ov.length == N &&
                  std::fabs(ov.f64_data[0] - static_cast<double>(DEG)) < 1e-6);
        }

        // R12 P1-2, P1-3, P1-4, P1-5: Bipartite Small(10)->Big(50k) scatter_add, OP_DEGREE scalar sum,
        // OP_STABLE_CHECK, and OP_LANE_STATE_WALK subop 1 planner sizing
        {
            SnapshotGuard bip12;
            bip12.path = "test_r12_bipartite_planner.imps";
            const uint32_t NS = 10u;
            const uint32_t NB = 50000u;
            std::vector<uint32_t> s_off(NS + 1u);
            std::vector<uint32_t> s_tgt(NS);
            for (uint32_t i = 0; i < NS; ++i) { s_off[i] = i; s_tgt[i] = i; }
            s_off[NS] = NS;
            std::vector<uint32_t> b_off(NB + 1u);
            std::vector<uint32_t> b_tgt(NB);
            std::vector<double> b_sc(NB, 1.0);
            for (uint32_t i = 0; i < NB; ++i) { b_off[i] = i; b_tgt[i] = (i + 1u) % NB; }
            b_off[NB] = NB;

            impulse_writer_t* w = impulse_writer_create(bip12.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Small") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, NS) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "Big") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, NB) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 1, "score", 7u, 1u, b_sc.data(), b_sc.size() * sizeof(double), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 0, 1, 0, 4, 4, NS, NS, 0,
                s_off.data(), s_off.size() * sizeof(uint32_t), s_tgt.data(), s_tgt.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "SB") == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 1, 1, 0, 4, 4, NB, NB, 0,
                b_off.data(), b_off.size() * sizeof(uint32_t), b_tgt.data(), b_tgt.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 1, "BB") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            bip12.snap = impulse_snapshot_open(bip12.path.c_str(), &st);
            CHECK(bip12.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(bip12.snap) == IMPULSE_VM_OK);

            auto exec_exact12 = [&](const char* tag, const uint8_t* bp, size_t bl) {
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bp, bl, bip12.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace tight_ws(plan.guaranteed_scratch_bytes);
                std::vector<uint8_t> tight_res_raw(plan.max_result_bytes + 64u);
                uintptr_t rp_a = (reinterpret_cast<uintptr_t>(tight_res_raw.data()) + 63u) & ~uintptr_t(63u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                impulse_vm_status_t rc = impulse_vm_execute(
                    bp, bl, bip12.snap, &params, tight_ws.ws,
                    plan.max_result_bytes > 0 ? reinterpret_cast<void*>(rp_a) : nullptr, plan.max_result_bytes, &ob);
                if (rc != IMPULSE_VM_OK) {
                    std::cerr << "R12 " << tag << " failed rc=" << static_cast<int>(rc)
                              << " scratch=" << plan.guaranteed_scratch_bytes
                              << " res=" << plan.max_result_bytes << "\n";
                }
                CHECK(rc == IMPULSE_VM_OK);
            };

            // P1-2: Small(10)->Big(50k) edge-stream scattering into Big fits exact planned scratch
            {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impscm(
                    "(query (let ([acc (load-node-attr \"Big\" \"score\")] [src (domain-all \"Small\")]) "
                    "(let ([res (edge-stream :fwd \"SB\" src (lambda (s t e) (scatter-add acc t 1.0)))]) "
                    "(collect :scalar \"s\" (reduce :sum res)))))",
                    bip12.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
                exec_exact12("P1-2", bp, bl);
                impulse_vm_free_bytes(bp);
            }

            // P1-3: OP_DEGREE scalar sum (subop 0) over 50k nodes fits exact planned scratch
            {
                using namespace impulse::vm;
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 1, 0);
                pb.emit_u16(Opcode::OP_DEGREE, subop::kDEGREE_SUM_FWD_R, 0, 0, 0, 0, 0, 1, 0);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                exec_exact12("P1-3", bytes.data(), bytes.size());
            }

            // P1-4: OP_STABLE_CHECK (subop 0) over two 50k frontiers fits exact planned scratch
            {
                using namespace impulse::vm;
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 1, 0);
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 1, 0, 0, 0, 1, 0);
                pb.emit(Opcode::OP_STABLE_CHECK, 0, 0, 0, 0, 1, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                exec_exact12("P1-4", bytes.data(), bytes.size());
            }

            // P1-5: OP_LANE_STATE_WALK subop 1 (FWD_MAX_PLUS) on Small(10)->Big(50k) plans for Big (50k), NOT Small (10)
            {
                using namespace impulse::vm;
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_LANE_STATE_INIT, 0, 0, 0, 0, 0, 0, 0, 8); // Dom 0 (Small), K=8
                pb.emit_u16(Opcode::OP_LANE_STATE_WALK, 1u, 0, 1, 0, 0, 0, 0, 0); // rel 0 (SB: Small->Big), FWD_MAX_PLUS
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), bip12.snap, 1, &plan) == IMPULSE_VM_OK);
                CHECK(plan.guaranteed_scratch_bytes >= static_cast<size_t>(NB) * 8u * 18u);
            }
        }

        // R12 P2-1: edge-stream with 14 live outer vectors (occupying V12..V15) compiles, executes, and preserves V12..V13!
        {
            std::ostringstream ss;
            ss << "(query (let ([f (seed \"Node\" 0)] [acc (vec-fill \"Node\" f64 0.0)] ";
            for (int i = 0; i < 14; ++i) ss << "[v" << i << " (vec-fill \"Node\" f64 " << (i + 1) << ".0)] ";
            ss << "[es (edge-stream :fwd \"EDGE\" f (lambda (u v e) "
               << "(where (> (attr v \"score\") 10)) "
               << "(scatter-add acc v (cast (attr u \"score\") f64))))] ";
            ss << "[keep (+ (+ es v12) v13)]) (collect :vec \"o\" keep)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, ss.str().c_str(), &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* ov = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            // node 1: es=10 + v12=13 + v13=14 = 37.0; node 0: es=0 + 13 + 14 = 27.0
            CHECK(std::fabs(ov[0] - 27.0) < 1e-9 && std::fabs(ov[1] - 37.0) < 1e-9);
            impulse_stmt_finalize(stmt);
        }
    }

    // =========================================================================
    // Round 13 SWE-Sweep Gap Coverage Tests (All 3 P0 + 3 P1 + P2s + P3s)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R13 P0-1: OP_MORSEL_COMMIT .yield_frontier and .yield_lane_or respect narrowed F8 (MF0) mask
        {
            SnapshotGuard star13;
            star13.path = "test_r13_morsel_f8.imps";
            const uint32_t N = 12u;
            std::vector<uint32_t> off(N + 1u, N);
            off[0] = 0u;
            std::vector<uint32_t> tgt(N);
            std::vector<int64_t> lm_attr(N, 1LL);
            for (uint32_t i = 0; i < N; ++i) { tgt[i] = i; }
            impulse_writer_t* w = impulse_writer_create(star13.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "N") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "lm", 4u, 1u, lm_attr.data(), lm_attr.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 0, 0, 4, 4, N, N, 0,
                off.data(), off.size() * sizeof(uint32_t), tgt.data(), tgt.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            star13.snap = impulse_snapshot_open(star13.path.c_str(), &st);
            CHECK(star13.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(star13.snap) == IMPULSE_VM_OK);
            AlignedWorkspace aw(2 * 1024 * 1024);

            // Narrow F8 to lanes {5, 9} via (V9 == 5) | (V9 == 9) -> OP_SET_CONVERT.b2f F8, V14
            using namespace impulse::vm;
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 1, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 0, 0, 0, 0, 5);
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 1, 0, 0, 0, 9);
                pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 6);
                pb.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_EQ, FLAG_SCALAR_RHS, 12, 9, 0, 0, 0);
                pb.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_EQ, FLAG_SCALAR_RHS, 13, 9, 1, 0, 0);
                pb.emit(Opcode::OP_VEC_3VL_OP, subop::kVEC_3VL_OP_OR, 0, 14, 12, 13, 0, 0);
                pb.emit(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_B2F, 0, 8, 14, 0, 0, 0); // narrow F8={5,9}
                pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER, 0, 1, 9, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 6);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), star13.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 2);
                CHECK(ov.i64_data[0] == 5 && ov.i64_data[1] == 9);
            }
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 0, 0, 0, 0, 5);
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 1, 0, 0, 0, 9);
                pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 7);
                pb.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_EQ, FLAG_SCALAR_RHS, 12, 9, 0, 0, 0);
                pb.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_EQ, FLAG_SCALAR_RHS, 13, 9, 1, 0, 0);
                pb.emit(Opcode::OP_VEC_3VL_OP, subop::kVEC_3VL_OP_OR, 0, 14, 12, 13, 0, 0);
                pb.emit(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_B2F, 0, 8, 14, 0, 0, 0); // narrow F8={5,9}
                pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 15, 9, 0, 0, 0, 0); // lm=1
                pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_LANE_OR, 0, 1, 9, 15, 0, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 7);
                pb.emit_u16(Opcode::OP_LANE_FILTER_QUORUM, 0, 0, 2, 1, 0, 0, 1, 0);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 2, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), star13.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 2);
                CHECK(ov.i64_data[0] == 5 && ov.i64_data[1] == 9);
            }
        }

        // R13 P0-2: yield-frontier target spilled across 16 live frontiers is NOT constant-folded to empty!
        {
            std::ostringstream ss;
            ss << "(query (let ([out (empty-frontier \"Node\")] [f0 (seed \"Node\" 0)] "
               << "[_es (edge-stream :fwd \"EDGE\" f0 (lambda (u v e) (yield-frontier out v)))] ";
            for (int i = 0; i < 16; ++i) {
                ss << "[k" << i << " (seed \"Node\" " << (i % 6) << ")] ";
            }
            ss << "[w (walk :fwd \"EDGE\" out)] ";
            // Keep k0..k15 live via union count so out truly spills and reloads!
            ss << "[u0 (set-union k0 k1)]) "
               << "(collect :scalar \"wc\" (+ (cardinality w) (* 0 (cardinality u0))))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, ss.str().c_str(), &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            // out = {1, 2}, walk :fwd from {1, 2} = {2, 3, 4} (card >= 2, definitely > 0!)
            uint64_t wc = static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0];
            CHECK(wc >= 2ULL);
            impulse_stmt_finalize(stmt);
        }

        // R13 P0-3 + P1-3: Zero-copy .imps attrs (I32, U16, F32, F64+NaN, BOOL, STR, F32[4] emb) + Key Catalog
        {
            SnapshotGuard zc13;
            zc13.path = "test_r13_zerocopy_keycat.imps";
            const uint32_t N = 4u;
            int32_t i32_col[4] = {-10, 20, -30, 40};
            uint16_t u16_col[4] = {100u, 200u, 300u, 400u};
            float f32_col[4] = {1.5f, std::numeric_limits<float>::quiet_NaN(), 3.5f, 4.5f};
            double f64_col[4] = {10.5, 20.5, std::numeric_limits<double>::quiet_NaN(), 40.5};
            uint8_t bool_col[1] = {0b00001010u}; // true at 1, 3
            const char* strs[4] = {"alpha", "beta", "gamma", "delta"};
            std::string str_pay;
            uint32_t str_off[5] = {0, 0, 0, 0, 0};
            for (uint32_t i = 0; i < N; ++i) {
                str_pay.append(strs[i]);
                str_off[i + 1] = static_cast<uint32_t>(str_pay.size());
            }
            float emb_col[16] = {
                1.f, 0.f, 0.f, 0.f,
                0.f, 1.f, 0.f, 0.f,
                0.f, 0.f, 1.f, 0.f,
                0.70710678f, 0.70710678f, 0.f, 0.f
            };
            impulse_writer_t* w = impulse_writer_create(zc13.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Item") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "i32c", 3u, 1u, i32_col, sizeof(i32_col), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "u16c", 0x12u, 1u, u16_col, sizeof(u16_col), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "f32c", 6u, 1u, f32_col, sizeof(f32_col), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "f64c", 7u, 1u, f64_col, sizeof(f64_col), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "boolc", 0x0Fu, 1u, bool_col, sizeof(bool_col), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "keystr", 11u, 1u, str_pay.data(), str_pay.size(), str_off, sizeof(str_off)) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "emb", 6u, 4u, emb_col, sizeof(emb_col), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_key_attr(w, 0, 5u) == IMPULSE_OK); // attr 5 = keystr
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            zc13.snap = impulse_snapshot_open(zc13.path.c_str(), &st);
            CHECK(zc13.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(zc13.snap) == IMPULSE_VM_OK);

            // Verify zero-copy attribute reading + NaN-as-NULL + collect materialization
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(zc13.snap,
                    "(query "
                    "(collect :vec \"i\" (load-node-attr \"Item\" \"i32c\")) "
                    "(collect :vec \"u\" (load-node-attr \"Item\" \"u16c\")) "
                    "(collect :vec \"f32\" (load-node-attr \"Item\" \"f32c\")) "
                    "(collect :vec \"f64\" (load-node-attr \"Item\" \"f64c\")) "
                    "(collect :vec \"b\" (load-node-attr \"Item\" \"boolc\")) "
                    "(collect :scalar \"cnt\" (cardinality (node-filter (domain-all \"Item\") \"keystr\" = \"gamma\"))))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                const int64_t* iv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                const uint64_t* uv = static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 1));
                const double* f32v = static_cast<const double*>(impulse_stmt_column_data(stmt, 2));
                const double* f64v = static_cast<const double*>(impulse_stmt_column_data(stmt, 3));
                const uint8_t* bv = static_cast<const uint8_t*>(impulse_stmt_column_data(stmt, 4));
                CHECK(iv[0] == -10 && iv[3] == 40);
                CHECK(uv[0] == 100 && uv[3] == 400);
                CHECK(std::fabs(f32v[0] - 1.5) < 1e-6 && impulse_stmt_column_is_null(stmt, 2, 1) == 1);
                CHECK(std::fabs(f64v[0] - 10.5) < 1e-9 && impulse_stmt_column_is_null(stmt, 3, 2) == 1);
                CHECK(bv[0] == 0 && bv[1] == 1 && bv[2] == 0 && bv[3] == 1);
                CHECK(static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 5))[0] == 1ULL);
                impulse_stmt_finalize(stmt);
            }

            // Verify zero-copy F32[4] embedding load_node + ANN search + mean_pool
            {
                using namespace impulse::vm;
                VmProgramBuilder pb;
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 0, 0, 0, 0, 2); // R0 = node 2 ([0,0,1,0])
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 1, 0, 0, 0, 1); // R1 = k = 1
                pb.emit_u16(Opcode::OP_VECTOR_POOL, subop::kVECTOR_POOL_LOAD_NODE, 0, 0, 0, 0, 0, 0, 6); // V0 = emb[2]
                pb.emit_u16(Opcode::OP_VECTOR_ANN_SEARCH, subop::kVECTOR_ANN_SEARCH_IDS, 0, 1, 0, 1, 0, 0, 6); // V1 = top-1
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_VECTOR_POOL, subop::kVECTOR_POOL_MEAN_POOL, 0, 2, 0, 0, 0, 0, 6); // V2 = mean
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 1, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 2, 0, 0, 1, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                AlignedWorkspace aw(1024 * 1024);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), zc13.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov0{}, ov1{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov0) != 0 && ov0.length == 1 && ov0.i64_data[0] == 2);
                CHECK(impulse_vm_get_output(aw.ws, 1, &ov1) != 0 && ov1.length == 4 && std::fabs(ov1.f64_data[2] - 0.25) < 1e-6);
            }

            // P1-3: OP_HAS_TOPOLOGY.has_key_catalog + OP_MAP_KEYS_TO_DENSE + OP_MAP_DENSE_TO_KEYS on .imps!
            {
                using namespace impulse::vm;
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_HAS_TOPOLOGY, subop::kHAS_TOPOLOGY_HAS_KEY_CAT, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 1, 0, 0, 0, 2); // dense id 2 -> "gamma"
                pb.emit_u16(Opcode::OP_MAP_DENSE_TO_KEYS, subop::kMAP_DENSE_TO_KEYS_SCALAR, 0, 2, 1, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_MAP_KEYS_TO_DENSE, subop::kMAP_KEYS_TO_DENSE_SCALAR_TO_R, 0, 3, 2, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 2, 0, 0, 1, 0);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 3, 0, 0, 2, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                AlignedWorkspace aw(1024 * 1024);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), zc13.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov0{}, ov2{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov0) != 0 && ov0.i64_data[0] == 1);
                const char* sp = nullptr; uint32_t sl = 0; int sv = 0;
                CHECK(impulse_vm_get_output_str(aw.ws, 1, 0, &sp, &sl, &sv) != 0 && sv == 1 &&
                      std::string(sp, sl) == "gamma");
                CHECK(impulse_vm_get_output(aw.ws, 2, &ov2) != 0 && ov2.i64_data[0] == 2);
            }
        }

        // R13 P1-2 & P2-5: 1200-node chain (OP_WALK.rev_fixpoint_star, OP_LANE_WALK.fwd_fixpoint_star
        // under EXACT planned scratch + ImpLog filtered recursion > 1000 hops)
        {
            SnapshotGuard ch13;
            ch13.path = "test_r13_chain1200.imps";
            const uint32_t N = 1200u;
            std::vector<uint32_t> off(N + 1u), tgt(N - 1u), csc_off(N + 1u), csc_src(N - 1u), csc_eid(N - 1u);
            std::vector<uint8_t> active_bits((N + 7u) >> 3, 0xFFu);
            csc_off[0] = 0u; csc_off[1] = 0u;
            for (uint32_t i = 0; i < N - 1u; ++i) {
                off[i] = i; tgt[i] = i + 1u;
                csc_off[i + 2u] = i + 1u; csc_src[i] = i; csc_eid[i] = i;
            }
            off[N - 1u] = N - 1u; off[N] = N - 1u;
            impulse_writer_t* w = impulse_writer_create(ch13.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "C") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "active", 0x0Fu, 1u, active_bits.data(), active_bits.size(), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 0, 0, 4, 4, N, N - 1u, IMPULSE_SECTION_FEAT_CSC_EDGE_IDS,
                off.data(), off.size() * sizeof(uint32_t), tgt.data(), tgt.size() * sizeof(uint32_t),
                csc_off.data(), csc_off.size() * sizeof(uint32_t), csc_src.data(), csc_src.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_csc_edge_ids(w, 0, csc_eid.data(), csc_eid.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "E") == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            ch13.snap = impulse_snapshot_open(ch13.path.c_str(), &st);
            CHECK(ch13.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(ch13.snap) == IMPULSE_VM_OK);

            auto exec_exact_ch = [&](const std::string& scm) -> uint64_t {
                uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
                CHECK(impulse_compile_impscm(scm.c_str(), ch13.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bp, bl, ch13.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace tws(plan.guaranteed_scratch_bytes);
                std::vector<uint8_t> rbuf(plan.max_result_bytes + 64u);
                uintptr_t rp = (reinterpret_cast<uintptr_t>(rbuf.data()) + 63u) & ~uintptr_t(63u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bp, bl, ch13.snap, &params, tws.ws,
                                         plan.max_result_bytes > 0 ? reinterpret_cast<void*>(rp) : nullptr,
                                         plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(tws.ws, 0, &ov) != 0 && ov.length == 1);
                uint64_t val = static_cast<uint64_t>(ov.i64_data[0]);
                impulse_vm_free_bytes(bp);
                return val;
            };

            // P1-2: OP_WALK.rev_fixpoint_star on 1200-node chain with exact planned scratch
            CHECK(exec_exact_ch("(query (collect :scalar \"c\" (cardinality (walk :rev \"E\" (seed \"C\" 1199) :transitive*))))") == 1200ULL);
            // P1-2: OP_LANE_WALK.fwd_fixpoint_star on 1200-node chain with exact planned scratch
            CHECK(exec_exact_ch("(query (collect :scalar \"c\" (cardinality (lane-filter-quorum (lane-walk :fwd \"E\" (lane-init-seeds \"C\" 0) :transitive*) 1))))") == 1200ULL);

            // P2-5: ImpLog filtered recursive reachability across 1200 hops (> hardcoded 1000)
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(ch13.snap,
                    "reach(X, Y) :- E(X, Y).\n"
                    "reach(X, Y) :- reach(X, Z), E(Z, Y), Z.active = true.\n"
                    "?- reach(0, Y).\n", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 1199);
                impulse_stmt_finalize(stmt);
            }
        }

        // R13 P1-2 (dense O(E) walk_both / walk_filtered) + P2-3 (walk_filtered on STR traps TYPE_MISMATCH)
        {
            SnapshotGuard dense13;
            dense13.path = "test_r13_dense_walk.imps";
            const uint32_t N = 100u;
            const uint32_t K = 50u;
            const uint32_t E = N * K; // 5000 edges (50x V)
            std::vector<uint32_t> off(N + 1u), tgt(E), csc_off(N + 1u, 0u), csc_src(E), csc_eid(E);
            std::vector<int64_t> ew(E, 7LL);
            std::string sl_pay(E, 'a');
            std::vector<uint32_t> sl_off(E + 1u);
            for (uint32_t i = 0; i <= E; ++i) sl_off[i] = i;
            for (uint32_t u = 0; u < N; ++u) {
                off[u] = u * K;
                for (uint32_t j = 0; j < K; ++j) {
                    uint32_t v = (u + j + 1u) % N;
                    tgt[u * K + j] = v;
                    csc_off[v + 1u]++;
                }
            }
            off[N] = E;
            for (uint32_t i = 0; i < N; ++i) csc_off[i + 1u] += csc_off[i];
            std::vector<uint32_t> csc_pos = csc_off;
            for (uint32_t u = 0; u < N; ++u) {
                for (uint32_t e = off[u]; e < off[u + 1u]; ++e) {
                    uint32_t v = tgt[e];
                    uint32_t p = csc_pos[v]++;
                    csc_src[p] = u;
                    csc_eid[p] = e;
                }
            }
            impulse_writer_t* w = impulse_writer_create(dense13.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "D") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 0, 0, 4, 4, N, E, IMPULSE_SECTION_FEAT_CSC_EDGE_IDS,
                off.data(), off.size() * sizeof(uint32_t), tgt.data(), tgt.size() * sizeof(uint32_t),
                csc_off.data(), csc_off.size() * sizeof(uint32_t), csc_src.data(), csc_src.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_csc_edge_ids(w, 0, csc_eid.data(), csc_eid.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_set_relation_name(w, 0, "DENSE") == IMPULSE_OK);
            CHECK(impulse_writer_add_attribute(w, 0, "w", 4u, 1u, ew.data(), ew.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_attribute(w, 0, "lbl", 11u, 1u, sl_pay.data(), sl_pay.size(), sl_off.data(), sl_off.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            dense13.snap = impulse_snapshot_open(dense13.path.c_str(), &st);
            CHECK(dense13.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(dense13.snap) == IMPULSE_VM_OK);

            // OP_WALK.both and OP_WALK_FILTERED matching all 5000 edges fit exact planned scratch
            using namespace impulse::vm;
            auto run_exact_d = [&](const std::vector<uint8_t>& bytes, impulse_vm_status_t exp_st) {
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), dense13.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace tws(plan.guaranteed_scratch_bytes);
                std::vector<uint8_t> rbuf(plan.max_result_bytes + 64u);
                uintptr_t rp = (reinterpret_cast<uintptr_t>(rbuf.data()) + 63u) & ~uintptr_t(63u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), dense13.snap, &params, tws.ws,
                                         plan.max_result_bytes > 0 ? reinterpret_cast<void*>(rp) : nullptr,
                                         plan.max_result_bytes, &ob) == exp_st);
            };
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_WALK, subop::kWALK_BOTH, 0, 1, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                run_exact_d(pb.build_impb(), IMPULSE_VM_OK);
            }
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 0, 0, 0, 0, 7);
                pb.emit_u16(Opcode::OP_WALK_FILTERED, 0, 0, 1, 0, 0, 0, 0, 0); // attr 0 = w (I64)
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                run_exact_d(pb.build_impb(), IMPULSE_VM_OK);
            }
            {
                // Normative ISA (OCaml eval_p3.ml): OP_WALK_FILTERED on STR edge attr returns OK + empty frontier
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_LOAD_CONST, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_WALK_FILTERED, 0, 0, 1, 0, 0, 0, 0, 1); // attr 1 = lbl (STR)
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                run_exact_d(pb.build_impb(), IMPULSE_VM_OK);
            }
        }

        // R13 P2-1: Straight-line DCE does NOT delete trapping (graph-kernel :topo-sort "EDGE") on cyclic graph
        {
            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impscm(
                "(query (let ([t (graph-kernel :topo-sort \"EDGE\")]) (collect :scalar \"ok\" 1)))",
                g.snap, 1, &bp, &bl, be, sizeof(be)) == 0);
            AlignedWorkspace aw(2 * 1024 * 1024);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bp, bl, g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_ERR_INVALID_OPERAND);
            impulse_vm_free_bytes(bp);
        }

        // R13 P3-1: ImpK (collect :auto ...) resolves exact ImpScmCompiler ValBank for impscm(...)
        {
            expect_impk_err(
                "l0 = impscm(\"(lane-init-seeds \\\"Node\\\" 0)\")\n"
                "em = impscm(\"(vec-fill \\\"Node\\\" u64 1)\")\n"
                "l1 = impscm(\"(lane-walk-edge-masked \\\"EDGE\\\" l0 em)\")\n",
                "LANE_FRONTIER");
            std::string scm_lw = ImpKCompiler::lower_to_impscm(
                "l0 = impscm(\"(lane-init-seeds \\\"Node\\\" 0)\")\n"
                "em = impscm(\"(vec-fill \\\"Node\\\" u64 1)\")\n"
                "l1 = impscm(\"(lane-walk-edge-masked \\\"EDGE\\\" l0 em)\")\n"
                "f = impscm(\"(lane-filter-quorum l1 1)\")\n",
                g.snap);
            auto comp_lw = ImpScmCompiler::compile(scm_lw, g.snap, true);
            CHECK(!comp_lw.output_schema.empty());
            CHECK(comp_lw.output_schema[0].collect_kind == "frontier-bitset");
        }
    }

    // =========================================================================
    // Round 14 SWE-Sweep Gap Coverage Tests (All 2 P0 + 3 P1 + 3 P2)
    // =========================================================================
    {
        std::vector<uint8_t> sbuf(4 * 1024 * 1024);

        // R14 P0-1 & P1-3 (OP_MAP_KEYS_TO_DENSE.f_to_f on zero-copy .imps key catalogs with exact planned scratch)
        {
            SnapshotGuard kc14;
            kc14.path = "test_r14_f_to_f_keycat.imps";
            const uint32_t NA = 500u, NB = 500u;
            std::string pay_a, pay_b;
            std::vector<uint32_t> off_a(NA + 1u, 0u), off_b(NB + 1u, 0u);
            for (uint32_t i = 0; i < NA; ++i) {
                std::string k = "k" + std::to_string(i);
                pay_a.append(k);
                off_a[i + 1u] = static_cast<uint32_t>(pay_a.size());
            }
            for (uint32_t i = 0; i < NB; ++i) {
                // Reverse order in DomB: DomA[i] == DomB[NB - 1 - i]
                std::string k = "k" + std::to_string(NB - 1u - i);
                pay_b.append(k);
                off_b[i + 1u] = static_cast<uint32_t>(pay_b.size());
            }
            impulse_writer_t* w = impulse_writer_create(kc14.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "DomA") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, NA) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "key", 11u, 1u, pay_a.data(), pay_a.size(), off_a.data(), off_a.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_key_attr(w, 0, 0u) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "DomB") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, NB) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 1, "key", 11u, 1u, pay_b.data(), pay_b.size(), off_b.data(), off_b.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_key_attr(w, 1, 0u) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);

            impulse_status_t st = IMPULSE_OK;
            kc14.snap = impulse_snapshot_open(kc14.path.c_str(), &st);
            CHECK(kc14.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(kc14.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 7, 0); // DomA (hi=0) node 7 (lo=7) ("k7")
            pb.emit_u16(Opcode::OP_MAP_KEYS_TO_DENSE, subop::kMAP_KEYS_TO_DENSE_F_TO_F, 0, 1, 0, 0, 0, 1, 0); // -> DomB node 492
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), kc14.snap, 1, &plan) == IMPULSE_VM_OK);
            AlignedWorkspace tws(plan.guaranteed_scratch_bytes);
            std::vector<uint8_t> rbuf(plan.max_result_bytes + 64u);
            uintptr_t rp = (reinterpret_cast<uintptr_t>(rbuf.data()) + 63u) & ~uintptr_t(63u);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), kc14.snap, &params, tws.ws,
                                     reinterpret_cast<void*>(rp), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(tws.ws, 0, &ov) != 0 && ov.length == 1 && ov.i64_data[0] == 492);
        }

        // R14 P0-2: compact_arena() does NOT double-remap shared str_data after unmasked OP_COLLECT
        {
            using namespace impulse::vm;
            // Create a string vector in V0 via OP_MAP_DENSE_TO_KEYS (materialized str_data in arena),
            // shallow-copy it into outputs[0] via unmasked OP_COLLECT, then churn allocations in a tight
            // workspace to force compact_arena() and verify every output string remains intact!
            SnapshotGuard sc14;
            sc14.path = "test_r14_compact_str.imps";
            const uint32_t N = 16u;
            std::string pay;
            std::vector<uint32_t> off(N + 1u, 0u);
            for (uint32_t i = 0; i < N; ++i) {
                std::string s = "str_item_" + std::to_string(i);
                pay.append(s);
                off[i + 1u] = static_cast<uint32_t>(pay.size());
            }
            impulse_writer_t* w = impulse_writer_create(sc14.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "S") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "k", 11u, 1u, pay.data(), pay.size(), off.data(), off.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_key_attr(w, 0, 0u) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            sc14.snap = impulse_snapshot_open(sc14.path.c_str(), &st);
            CHECK(sc14.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(sc14.snap) == IMPULSE_VM_OK);

            VmProgramBuilder pb;
            // Allocate dead scratch in V1 first so V0 shifts during compaction
            pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 1, 0, 0, 0, 64, 0);
            pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_MAP_DENSE_TO_KEYS, subop::kMAP_DENSE_TO_KEYS_FRONTIER_SORTED, 0, 0, 0, 0, 0, 0, 0); // V0 = str_data in arena
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0); // outputs[0] shallow-copies V0
            // Churn dead V1 allocations to trigger multiple compact_arena() passes while V0 & outputs[0] alias str_data
            for (int iter = 0; iter < 80; ++iter) {
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 1, 0, 0, 0, 512, 0);
            }
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();
            // Tight 192 KB workspace forces compaction during the 80 x 4 KB VEC_INIT churn (~320 KB total)
            AlignedWorkspace tws(192 * 1024);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), sc14.snap, &params, tws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            for (uint32_t i = 0; i < N; ++i) {
                const char* sp = nullptr; uint32_t sl = 0; int sv = 0;
                CHECK(impulse_vm_get_output_str(tws.ws, 0, i, &sp, &sl, &sv) != 0 && sv == 1);
                CHECK(std::string(sp, sl) == ("str_item_" + std::to_string(i)));
            }
        }

        // R14 P1-1: Composite snapshot with 1,000-node INT32 overlay and F64 NaN-as-NULL overlay prepares & executes cleanly
        {
            SnapshotGuard ov14;
            ov14.path = "test_r14_overlay_1000.imps";
            const uint32_t N = 1000u;
            impulse_writer_t* w = impulse_writer_create(ov14.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            ov14.snap = impulse_snapshot_open(ov14.path.c_str(), &st);
            CHECK(ov14.snap != nullptr && st == IMPULSE_OK);

            std::vector<int32_t> i32_ov(N);
            std::vector<double> f64_ov(N);
            for (uint32_t i = 0; i < N; ++i) {
                i32_ov[i] = static_cast<int32_t>(i) - 500;
                f64_ov[i] = (i == 42u) ? std::numeric_limits<double>::quiet_NaN() : static_cast<double>(i);
            }
            impulse_composite_builder_t* cb = nullptr;
            CHECK(impulse_composite_builder_create(ov14.snap, &cb) == IMPULSE_VM_OK && cb != nullptr);
            impulse_slice_view_t s_i32{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_I32, N, i32_ov.data(), nullptr};
            impulse_slice_view_t s_f64{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F64, N, f64_ov.data(), nullptr};
            CHECK(impulse_composite_attach_domain_attr(cb, 0u, "ov_i32", &s_i32, 0u) == IMPULSE_VM_OK);
            CHECK(impulse_composite_attach_domain_attr(cb, 0u, "ov_f64", &s_f64, IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL) == IMPULSE_VM_OK);
            impulse_snapshot_t* comp = nullptr;
            CHECK(impulse_composite_build(cb, &comp) == IMPULSE_VM_OK && comp != nullptr);
            impulse_composite_builder_destroy(cb);

            CHECK(impulse_vm_prepare_snapshot(comp) == IMPULSE_VM_OK);
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(comp,
                "(query (collect :vec \"i\" (load-node-attr \"Node\" \"ov_i32\")) "
                "(collect :vec \"f\" (load-node-attr \"Node\" \"ov_f64\")))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const int64_t* iv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
            const double* fv = static_cast<const double*>(impulse_stmt_column_data(stmt, 1));
            CHECK(iv[0] == -500 && iv[999] == 499);
            CHECK(impulse_stmt_column_is_null(stmt, 1, 42) == 1 && fv[43] == 43.0);
            impulse_stmt_finalize(stmt);
            impulse_snapshot_close(comp);
        }

        // R14 P1-2, P1-3 (embedding gather planner), P2-1, P2-2:
        {
            SnapshotGuard emb14;
            emb14.path = "test_r14_emb_morsel.imps";
            const uint32_t N = 2000u;
            const uint32_t DIM = 64u;
            std::vector<float> emb(static_cast<size_t>(N) * DIM, 0.0f);
            for (uint32_t i = 0; i < N; ++i) emb[static_cast<size_t>(i) * DIM + (i % DIM)] = 2.0f;
            std::vector<uint32_t> off(N + 1u, 0u);
            std::vector<uint32_t> tgt(10u);
            off[0] = 0u;
            for (uint32_t j = 0; j < 10u; ++j) tgt[j] = j;
            for (uint32_t i = 1; i <= N; ++i) off[i] = 10u;
            std::string spay(N, 'x');
            std::vector<uint32_t> soff(N + 1u);
            for (uint32_t i = 0; i <= N; ++i) soff[i] = i;

            impulse_writer_t* w = impulse_writer_create(emb14.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "E") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "emb", 6u, DIM, emb.data(), emb.size() * sizeof(float), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "s", 11u, 1u, spay.data(), spay.size(), soff.data(), soff.size() * sizeof(uint32_t)) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 0, 0, 4, 4, N, 10u, 0,
                off.data(), off.size() * sizeof(uint32_t), tgt.data(), tgt.size() * sizeof(uint32_t),
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            emb14.snap = impulse_snapshot_open(emb14.path.c_str(), &st);
            CHECK(emb14.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(emb14.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            // P1-3: OP_GATHER_NODE_ATTR.frontier_compact on 2000 x 64 F32 emb fits exact planned scratch
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_FRONTIER_COMPACT, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), emb14.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace tws(plan.guaranteed_scratch_bytes);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), emb14.snap, &params, tws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            }

            // P1-2: OP_VECTOR_RERANK.pair_dot (subop 4) + OP_GATHER_NODE_ATTR(emb) + OP_MOV.clear_v + OP_SET_CONVERT.f2v_ids inside morsel
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_F64, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 6);
                pb.emit_u16(Opcode::OP_VECTOR_RERANK, subop::kVECTOR_RERANK_PAIR_DOT, 0, 12, 8, 9, 0, 0, 0); // V12 = dot(emb[0], emb[0..9])
                pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 13, 9, 0, 0, 0, 0); // emb gather
                pb.emit(Opcode::OP_MOV, subop::kMOV_CLEAR_V, 0, 13, 0, 0, 0, 0);
                pb.emit(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_F2V_IDS, 0, 14, 8, 0, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD, 0, 0, 9, 12, 0, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 6);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb();
                AlignedWorkspace aw(2 * 1024 * 1024);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), emb14.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.f64_data[0] == 4.0 && ov.f64_data[1] == 0.0);
            }

            // Note: OP_MORSEL_COMMIT scatter with mismatched value vec and OP_VEC_CMP with short RHS
            // follow normative spec vectors p3_fuzz_05/06/08 (IMPULSE_VM_OK).
        }

        // R14 P2-3: ImpK lower_to_impscm defaults match ImpK parse / ImpScm / OP_GRAPH_KERNEL (lpa=10, ppr eps_exp=4)
        {
            std::string scm_lpa = ImpKCompiler::lower_to_impscm("c = lpa(EDGE)", g.snap);
            CHECK(scm_lpa.find("(graph-kernel :lpa \"EDGE\" 10)") != std::string::npos);
            std::string scm_ppr = ImpKCompiler::lower_to_impscm("p = ppr(EDGE, 0, 0.15)", g.snap);
            CHECK(scm_ppr.find(" 4)") != std::string::npos);
        }

        // --- Round 15 Regression Suite (P0-1..P0-3, P1-1..P1-4, P2-2..P2-4) ---

        // R15 P0-1a: Morsel-private F8 cleared on exit must not leave stale arena pointers for compact_arena()
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_F64, 0, 0, 0, 0, 0, 0, 0);
            // Morsel initializes F8 via OP_SET_CONVERT.v2f_ids inside chunk, then exits (clears F8..F15)
            pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 3);
            pb.emit_u16(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_V2F_IDS, 0, 8, 9, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER, 0, 1, 9, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 3);
            // Churn dead V1 allocations in tight workspace to force multiple compact_arena() passes
            for (int it = 0; it < 80; ++it) {
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 1, 0, 0, 0, 512, 0);
            }
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();
            AlignedWorkspace tws(320 * 1024);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            impulse_vm_status_t st15 = impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, tws.ws, nullptr, 0, &ob);
            if (st15 != IMPULSE_VM_OK) { std::cerr << "R15 P0-1a err: " << impulse_vm_status_string(st15) << " | " << impulse_get_last_error() << "\n"; }
            CHECK(st15 == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(tws.ws, 0, &ov) != 0 && ov.length >= 1);
        }

        // R15 P0-1b: Partial-stride OP_CALL/OP_RET + compaction inside callee respects f_stride/v_stride/saved_f_valid
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            // Seed F0 and F1, V0 and V1
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 1, 0, 0, 0, 1, 0);
            pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 0, 0, 0, 0, 16, 0);
            pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 1, 0, 0, 0, 16, 0);
            // Call 1 with full stride (subop=1, saves all 16 F and V regs into call_frames[0]), immediately returns
            size_t call1_pc = pb.emit(Opcode::OP_CALL, 1, 0, 0, 0, 0, 0, 0);
            // Call 2 with partial stride (fs=1, vs=1) into callee that forces compaction
            size_t call2_pc = pb.emit(Opcode::OP_CALL, 0, 0, 0, 1, 1, 1, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 0, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            // Callee 1: immediate RET
            size_t c1_pc = pb.emit(Opcode::OP_RET, 0, 0, 0, 0, 0, 0, 0);
            // Callee 2: churn allocations to force compact_arena() while call_frames[0] has fs=1, vs=1
            size_t c2_pc = pb.pc();
            for (int it = 0; it < 80; ++it) {
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 2, 0, 0, 0, 512, 0);
            }
            pb.emit(Opcode::OP_RET, 0, 0, 0, 0, 0, 0, 0);
            pb.patch_imm32(call1_pc, static_cast<uint32_t>(static_cast<int32_t>(c1_pc) - static_cast<int32_t>(call1_pc)));
            pb.patch_imm32(call2_pc, static_cast<uint32_t>(static_cast<int32_t>(c2_pc) - static_cast<int32_t>(call2_pc)));
            auto bytes = pb.build_impb(4u, 0u, 1u);
            AlignedWorkspace tws(320 * 1024);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            impulse_vm_status_t st15 = impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, tws.ws, nullptr, 0, &ob);
            if (st15 != IMPULSE_VM_OK) { std::cerr << "R15 P0-1a err: " << impulse_vm_status_string(st15) << " | " << impulse_get_last_error() << "\n"; }
            CHECK(st15 == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(tws.ws, 0, &ov) != 0 && ov.length == 1 && ov.i64_data[0] == 0);
        }

        // R15 P0-2: OP_MORSEL_COMMIT .scatter_add fast path with morsel mask F9 containing ID >= chunk_len
        {
            using namespace impulse::vm;
            // In g.snap, node 3 has 1 outgoing edge 3 -> 2 (chunk len = 1, V9[0] = 2).
            // Converting V9 to morsel-private F9 via OP_SET_CONVERT.v2f_ids gives F9 = {2} (2 >= len=1).
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 3, 0);
            pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_F64, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 4);
            pb.emit_u16(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_V2F_IDS, 0, 9, 9, 0, 0, 0, 0); // F9 = {2}
            pb.emit_u16(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_CAST, 0, 12, 9, 0, 0, 4u, 0);  // V12 = [2.0] (len=1)
            // Masked scatter_add with S3 = F9 (ID 2 >= chunk len 1) hits fast path bounds check safely
            pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD, FLAG_MASKED_S3, 0, 9, 12, 9, 0, 0);
            pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 4);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();
            AlignedWorkspace aw(2 * 1024 * 1024);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            impulse_vm_status_t st2 = impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob);
            if (st2 != IMPULSE_VM_OK) { std::cerr << "R15 P0-2 err: " << impulse_vm_status_string(st2) << " | " << impulse_get_last_error() << "\n"; }
            CHECK(st2 == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.f64_data[2] == 0.0);
        }

        // R15 P0-3: Unaligned caller pointers (buf + 1) for FRONTIER_BITSET, VEC_F32 (NAN_REJECT), and VEC_F64 (NAN_AS_NULL)
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, 0, 0, 0, 0, 1, 3);
            pb.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, 1, 0, 0, 0, 2, 3);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 1, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 1, 0, 0, 2, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();

            // Unaligned buffers at +1 byte offset
            std::vector<uint8_t> bs_raw(16, 0);
            uint64_t bits = 0x5ULL; // nodes 0 and 2
            std::memcpy(bs_raw.data() + 1, &bits, sizeof(bits));

            std::vector<uint8_t> f32_raw(32, 0);
            float f32v[4] = {1.5f, 2.5f, 3.5f, 4.5f};
            std::memcpy(f32_raw.data() + 1, f32v, sizeof(f32v));

            std::vector<uint8_t> f64_raw(64, 0);
            double f64v[4] = {10.0, std::numeric_limits<double>::quiet_NaN(), 30.0, 40.0};
            std::memcpy(f64_raw.data() + 1, f64v, sizeof(f64v));

            impulse_vm_param_binding_t binds[3]{};
            binds[0].param_id = 0; binds[0].kind = IMPULSE_VM_PARAM_FRONTIER_BITSET;
            binds[0].domain_id = 0; binds[0].count = 4; binds[0].data_ptr = bs_raw.data() + 1;
            binds[1].param_id = 1; binds[1].kind = IMPULSE_VM_PARAM_VEC_F32;
            binds[1].count = 4; binds[1].data_ptr = f32_raw.data() + 1; binds[1].flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
            binds[2].param_id = 2; binds[2].kind = IMPULSE_VM_PARAM_VEC_F64;
            binds[2].count = 4; binds[2].data_ptr = f64_raw.data() + 1; binds[2].flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;

            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; params.bindings = binds; params.binding_count = 3;
            AlignedWorkspace aw(2 * 1024 * 1024);
            size_t ob = 0;
            impulse_vm_status_t st2 = impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob);
            if (st2 != IMPULSE_VM_OK) { std::cerr << "R15 P0-2 err: " << impulse_vm_status_string(st2) << " | " << impulse_get_last_error() << "\n"; }
            CHECK(st2 == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov0{}, ov1{}, ov2{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov0) != 0 && ov0.length == 2 && ov0.i64_data[0] == 0 && ov0.i64_data[1] == 2);
            CHECK(impulse_vm_get_output(aw.ws, 1, &ov1) != 0 && ov1.length == 4 && ov1.f64_data[3] == 4.5);
            CHECK(impulse_vm_get_output(aw.ws, 2, &ov2) != 0 && ov2.length == 4 && ov2.f64_data[0] == 10.0 &&
                  ov2.valid_bits != nullptr && ((ov2.valid_bits[0] >> 1) & 1ULL) == 0ULL && ov2.f64_data[2] == 30.0);

            // Tail bit out-of-bounds on unaligned bitset must still fail cleanly
            uint64_t bad_bits = (1ULL << 4);
            std::memcpy(bs_raw.data() + 1, &bad_bits, sizeof(bad_bits));
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
        }

        // R15 P1-1: 2,000-row arena-backed embedding vector compacts cleanly via contiguous-span coalescing
        {
            SnapshotGuard em15;
            em15.path = "test_r15_emb_compact_2000.imps";
            const uint32_t N = 2000u;
            const uint32_t DIM = 4u;
            std::vector<float> emb(static_cast<size_t>(N) * DIM);
            for (uint32_t i = 0; i < N; ++i) {
                for (uint32_t d = 0; d < DIM; ++d) emb[static_cast<size_t>(i) * DIM + d] = static_cast<float>(i + d);
            }
            impulse_writer_t* w = impulse_writer_create(em15.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "E") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "emb", 6u, DIM, emb.data(), emb.size() * sizeof(float), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            em15.snap = impulse_snapshot_open(em15.path.c_str(), &st);
            CHECK(em15.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(em15.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            VmProgramBuilder pb;
            // Allocate dead scratch in V1 first so V0 shifts during compaction
            pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 1, 0, 0, 0, 1024, 0);
            pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
            // Gather all 2,000 embedding rows (2000 * 4 * 8 = 64 KB flat buffer + 16 KB pointer table = 80 KB)
            pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_FRONTIER_COMPACT, 0, 0, 0, 0, 0, 0, 0);
            // Churn 60 x 8 KB = 480 KB in tight 320 KB workspace -> forces multiple compact_arena() passes;
            // without coalescing, 2,000 emb_rows > kMaxSlices would abort compaction and OOM!
            for (int it = 0; it < 60; ++it) {
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 1, 0, 0, 0, 1024, 0);
            }
            // Collect compacted 2,000-row embedding vector (and verify length + zero OOM)
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();

            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX;
            AlignedWorkspace tws(320 * 1024);
            size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), em15.snap, &params, tws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(tws.ws, 0, &ov) != 0 && ov.length == N);
        }

        // R15 P1-2: COO-only relation populates col_tgt_len for OP_HAS_TOPOLOGY.edge_count and RELATION_BOUND params
        {
            SnapshotGuard coo15;
            coo15.path = "test_r15_coo_only.imps";
            std::vector<uint32_t> coo_src = {0, 1, 2};
            std::vector<uint32_t> coo_tgt = {1, 2, 0};
            impulse_writer_t* w = impulse_writer_create(coo15.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(
                w, 0, 0, 0, 4, 4, 4, 3u, 0,
                nullptr, 0, nullptr, 0,
                nullptr, 0, nullptr, 0,
                coo_src.data(), coo_src.size() * sizeof(uint32_t),
                coo_tgt.data(), coo_tgt.size() * sizeof(uint32_t),
                nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            coo15.snap = impulse_snapshot_open(coo15.path.c_str(), &st);
            CHECK(coo15.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(coo15.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_HAS_TOPOLOGY, subop::kHAS_TOPOLOGY_REL_EDGES, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, 0, 0, 0, 0, 0, 3);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 1, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();

            double ew[4] = {1.0, 2.0, 3.0, 4.0};
            impulse_vm_param_binding_t bind{};
            bind.param_id = 0; bind.kind = IMPULSE_VM_PARAM_VEC_F64; bind.domain_id = 0;
            bind.count = 3; bind.data_ptr = ew; bind.flags = IMPULSE_VM_PARAM_FLAG_RELATION_BOUND;
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; params.bindings = &bind; params.binding_count = 1;
            AlignedWorkspace aw(1024 * 1024);
            size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), coo15.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov0{}, ov1{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov0) != 0 && ov0.length == 1 && ov0.i64_data[0] == 3);
            CHECK(impulse_vm_get_output(aw.ws, 1, &ov1) != 0 && ov1.length == 3 && ov1.f64_data[2] == 3.0);

            bind.count = 4; // wrong edge count must fail with DOMAIN_MISMATCH
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), coo15.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_ERR_DOMAIN_MISMATCH);
        }

        // R15 P1-3: Nested tail let with 16 live outer vectors compiles & executes without REGISTER_EXHAUSTION
        {
            std::string q = "(query (let (";
            for (int i = 0; i < 16; ++i) {
                q += "[v" + std::to_string(i) + " (vec-fill \"Node\" f64 " + std::to_string(i + 1) + ".0)] ";
            }
            q += ") (let ([tmp (+ v0 v1)] [acc (+ tmp (+ v2 (+ v3 (+ v4 (+ v5 (+ v6 (+ v7 (+ v8 (+ v9 (+ v10 (+ v11 (+ v12 (+ v13 (+ v14 v15))))))))))))))]) "
                 "(collect :vec \"sum\" acc))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q.c_str(), &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* sums = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            // sum(1..16) = 136.0
            CHECK(sums != nullptr && sums[0] == 136.0);
            impulse_stmt_finalize(stmt);
        }

        // R15 P1-4 & P2-2: Const-pool kVecTagStr (100 x 100B) planner sizing & serialize_outputs_aligned rejection
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            std::vector<std::string> strs(100u, std::string(100u, 'A'));
            uint32_t cpid = pb.add_const_pool_vec_str(strs);
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 0, 0, 0, 0, static_cast<uint16_t>(cpid), 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb(0u, 0u, 0u);

            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), nullptr, 1, &plan) == IMPULSE_VM_OK);
            CHECK(plan.max_result_bytes >= 100u * 100u);

            AlignedWorkspace tws(plan.guaranteed_scratch_bytes);
            std::vector<uint8_t> rbuf(plan.max_result_bytes + 64u);
            uintptr_t rp = (reinterpret_cast<uintptr_t>(rbuf.data()) + 63u) & ~uintptr_t(63u);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), nullptr, &params, tws.ws,
                                     reinterpret_cast<void*>(rp), plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
            CHECK(ob <= plan.max_result_bytes && ob >= 100u * 100u);

            // P2-2: serialize_outputs_aligned rejects kVecTagStr with IMPULSE_VM_ERR_TYPE_MISMATCH
            size_t ab_req = 0;
            CHECK(impulse_vm_serialize_outputs_aligned(tws.ws, nullptr, 0, &ab_req) == IMPULSE_VM_ERR_TYPE_MISMATCH);
        }

        // R15 P2-3 & R16 P0-1 / P3-1: Unified IS_NULL/IS_NOT_NULL semantics for = null / != null across
        // scalar, vec, opt-default vs opt-none, (or ...), edge-stream (where ...), and TYPE_MISMATCH on ordering < / >
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query "
                "(collect :scalar \"f\" (= 1.5 null)) "
                "(collect :scalar \"s\" (!= \"abc\" null)) "
                "(collect :scalar \"b\" (= #t null)) "
                "(collect :scalar \"nn\" (= null null)) "
                "(collect :vec \"vf\" (!= (vec-fill \"Node\" f64 2.0) null)))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_column_is_null(stmt, 0, 0) == 0 && static_cast<const uint8_t*>(impulse_stmt_column_data(stmt, 0))[0] == 0);
            CHECK(impulse_stmt_column_is_null(stmt, 1, 0) == 0 && static_cast<const uint8_t*>(impulse_stmt_column_data(stmt, 1))[0] == 1);
            CHECK(impulse_stmt_column_is_null(stmt, 2, 0) == 0 && static_cast<const uint8_t*>(impulse_stmt_column_data(stmt, 2))[0] == 0);
            CHECK(impulse_stmt_column_is_null(stmt, 3, 0) == 0 && static_cast<const uint8_t*>(impulse_stmt_column_data(stmt, 3))[0] == 1);
            CHECK(impulse_stmt_column_is_null(stmt, 4, 0) == 0 && static_cast<const uint8_t*>(impulse_stmt_column_data(stmt, 4))[0] == 1);
            impulse_stmt_finalize(stmt);

            // Ordering against null rejected with TYPE_MISMATCH across bool, f64, str, and vec-str
            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impscm("(query (collect :scalar \"bad\" (< #t null)))", g.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("TYPE_MISMATCH") != std::string::npos);
            CHECK(impulse_compile_impscm("(query (collect :scalar \"bad\" (> 1.5 null)))", g.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("TYPE_MISMATCH") != std::string::npos);
            CHECK(impulse_compile_impscm("(query (collect :vec \"bad\" (> (load-node-attr \"Node\" \"role\") null)))", g.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("TYPE_MISMATCH") != std::string::npos);

            // R16 P0-1: Optimizer parity (IMPULSE_OPT_DEFAULT vs IMPULSE_OPT_NONE), (or ...), and edge-stream (where ...)
            SnapshotGuard n16;
            n16.path = "test_r16_null_parity.imps";
            {
                int64_t age[4] = {10, 20, 0, 40};
                std::vector<uint8_t> age_payload(128u + sizeof(age), 0u);
                age_payload[0] = 0x0Bu; // node 2 is NULL (bits 0,1,3 valid)
                std::memcpy(age_payload.data() + 128u, age, sizeof(age));
                std::vector<int64_t> score = {5, 25, 30, 50};
                uint32_t off[5] = {0, 2, 2, 2, 2};
                uint32_t tgt[2] = {1, 2}; // 0 -> 1 (non-null age), 0 -> 2 (null age)
                impulse_writer_t* w = impulse_writer_create(n16.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
                CHECK(w != nullptr);
                CHECK(impulse_writer_add_domain(w, 0, 1, "N") == IMPULSE_OK);
                CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
                CHECK(impulse_writer_add_domain_attribute(w, 0, "age", 0x84u, 1u, age_payload.data(), age_payload.size(), nullptr, 0) == IMPULSE_OK);
                CHECK(impulse_writer_add_domain_attribute(w, 0, "score", 4u, 1u, score.data(), score.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
                CHECK(impulse_writer_add_relation_ex(w, 0, 0, 0, 4, 4, 4, 2, 0,
                    off, sizeof(off), tgt, sizeof(tgt),
                    nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
                CHECK(impulse_writer_set_relation_name(w, 0, "E") == IMPULSE_OK);
                CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
                impulse_writer_destroy(w);
                impulse_status_t st = IMPULSE_OK;
                n16.snap = impulse_snapshot_open(n16.path.c_str(), &st);
                CHECK(n16.snap != nullptr && st == IMPULSE_OK);
                CHECK(impulse_vm_prepare_snapshot(n16.snap) == IMPULSE_VM_OK);
            }
            const char* q_and = "(query (collect :frontier-ids \"out\" "
                "(node-filter (domain-all \"N\") (lambda (u) (and (= (attr u \"age\") null) (> (attr u \"score\") 10))))))";
            uint8_t* b_def = nullptr; size_t l_def = 0;
            uint8_t* b_none = nullptr; size_t l_none = 0;
            CHECK(impulse_compile_impscm_flags(q_and, n16.snap, IMPULSE_OPT_DEFAULT, &b_def, &l_def, be, sizeof(be)) == 0);
            CHECK(impulse_compile_impscm_flags(q_and, n16.snap, IMPULSE_OPT_NONE, &b_none, &l_none, be, sizeof(be)) == 0);
            AlignedWorkspace aw(1024 * 1024);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(b_def, l_def, n16.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov_def{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov_def) != 0 && ov_def.length == 1 && ov_def.i64_data[0] == 2);
            CHECK(impulse_vm_execute(b_none, l_none, n16.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov_none{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov_none) != 0 && ov_none.length == 1 && ov_none.i64_data[0] == 2);
            impulse_vm_free_bytes(b_def);
            impulse_vm_free_bytes(b_none);

            // (or (= age null) #f) -> {2}; (or (= age null) (!= age null)) -> {0,1,2,3}; edge-stream (where (= (attr v "age") null)) -> {2}
            CHECK(impulse_stmt_prepare(n16.snap,
                "(query (collect :frontier-ids \"a\" (node-filter (domain-all \"N\") (lambda (u) (or (= (attr u \"age\") null) #f)))))",
                &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(n16.snap,
                "(query (collect :frontier-ids \"b\" (node-filter (domain-all \"N\") (lambda (u) (or (= (attr u \"age\") null) (!= (attr u \"age\") null))))))",
                &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 4);
            impulse_stmt_finalize(stmt);

            CHECK(impulse_stmt_prepare(n16.snap,
                "(query (let ([out (empty-frontier \"N\")]) (collect :frontier-ids \"c\" (edge-stream :fwd \"E\" (seed \"N\" 0) (lambda (u v e) (where (= (attr v \"age\") null)) (yield-frontier out v))))))",
                &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 && static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0))[0] == 2);
            impulse_stmt_finalize(stmt);
        }

        // R16 P1-1: Straight-line OP_WALK.coo_fwd on 1,000,000-node source domain fits exact guaranteed_scratch_bytes
        {
            SnapshotGuard coo_big;
            coo_big.path = "test_r16_coo_1m.imps";
            uint32_t coo_src[1] = {42u};
            uint32_t coo_tgt[1] = {7u};
            impulse_writer_t* w = impulse_writer_create(coo_big.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "Big") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 1000000u) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "Small") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, 16u) == IMPULSE_OK);
            CHECK(impulse_writer_add_relation_ex(w, 0, 0, 1, 4, 4, 1000000u, 1u, 0,
                nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                coo_src, sizeof(coo_src), coo_tgt, sizeof(coo_tgt), nullptr, 0, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            coo_big.snap = impulse_snapshot_open(coo_big.path.c_str(), &st);
            CHECK(coo_big.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(coo_big.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_WALK, subop::kWALK_COO_FWD, 0, 1, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 1, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb(0u, 0u, 2u);
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), coo_big.snap, 1, &plan) == IMPULSE_VM_OK);
            AlignedWorkspace tws(plan.guaranteed_scratch_bytes);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), coo_big.snap, &params, tws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(tws.ws, 0, &ov) != 0 && ov.length == 1 && ov.i64_data[0] == 7);
        }

        // R16 P1-2: Overlapping shallow-copied emb_rows AND 3,000-row reversed OP_GATHER_VEC compact cleanly
        {
            SnapshotGuard em16;
            em16.path = "test_r16_emb_overlap_rev.imps";
            const uint32_t N = 3000u;
            const uint32_t DIM = 4u;
            std::vector<float> emb(static_cast<size_t>(N) * DIM);
            for (uint32_t i = 0; i < N; ++i) {
                for (uint32_t d = 0; d < DIM; ++d) emb[static_cast<size_t>(i) * DIM + d] = static_cast<float>(i + d);
            }
            impulse_writer_t* w = impulse_writer_create(em16.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "E") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "emb", 6u, DIM, emb.data(), emb.size() * sizeof(float), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            em16.snap = impulse_snapshot_open(em16.path.c_str(), &st);
            CHECK(em16.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(em16.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            VmProgramBuilder pb;
            std::vector<int64_t> idx_a = {0, 1};
            std::vector<int64_t> idx_b = {1, 2};
            std::vector<int64_t> idx_rev(N);
            for (uint32_t i = 0; i < N; ++i) idx_rev[i] = static_cast<int64_t>(N - 1u - i);
            uint32_t cp_a = pb.add_const_pool_vec_u64(idx_a);
            uint32_t cp_b = pb.add_const_pool_vec_u64(idx_b);
            uint32_t cp_rev = pb.add_const_pool_vec_u64(idx_rev);

            pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_FRONTIER_COMPACT, 0, 0, 0, 0, 0, 0, 0); // V0 = flat 3000x4
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 1, 0, 0, 0, static_cast<uint16_t>(cp_a), 0);
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 2, 0, 0, 0, static_cast<uint16_t>(cp_b), 0);
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 3, 0, 0, 0, static_cast<uint16_t>(cp_rev), 0);
            pb.emit(Opcode::OP_GATHER_VEC, 0, 0, 4, 0, 1, 0, 0); // V4 = [row 0, row 1]
            pb.emit(Opcode::OP_GATHER_VEC, 0, 0, 5, 0, 2, 0, 0); // V5 = [row 1, row 2] (overlaps V4!)
            pb.emit(Opcode::OP_GATHER_VEC, 0, 0, 6, 0, 3, 0, 0); // V6 = reversed 3,000 rows!
            pb.emit(Opcode::OP_MOV, subop::kMOV_CLEAR_V, 0, 0, 0, 0, 0, 0); // drop original V0
            // Churn 60 x 8 KB = 480 KB in tight 448 KB workspace to force compaction over V4/V5/V6
            for (int it = 0; it < 60; ++it) {
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 7, 0, 0, 0, 1024, 0);
            }
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 4, 0, 0, 0, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 5, 0, 0, 1, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 6, 0, 0, 2, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb();

            AlignedWorkspace tws(448 * 1024);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), em16.snap, &params, tws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov2{};
            CHECK(impulse_vm_get_output(tws.ws, 2, &ov2) != 0 && ov2.length == N);
        }

        // R16 P2-1 & P2-2: Unaligned F32 overlay rejected with ERR_ALIGNMENT; aligned F32 overlay & nullable VEC_F64 with NAN_AS_NULL work cleanly
        {
            std::vector<uint8_t> raw_f32(4 * sizeof(float) + 4, 0);
            float fvals[4] = {1.25f, std::numeric_limits<float>::quiet_NaN(), 3.75f, 4.5f};
            std::memcpy(raw_f32.data() + 1, fvals, sizeof(fvals));
            impulse_composite_builder_t* cb = nullptr;
            CHECK(impulse_composite_builder_create(g.snap, &cb) == IMPULSE_VM_OK && cb != nullptr);
            impulse_slice_view_t sv_unaligned{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, 4u, raw_f32.data() + 1, nullptr};
            CHECK(impulse_composite_attach_domain_attr(cb, 0u, "unaligned_f32", &sv_unaligned, IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL) == IMPULSE_VM_ERR_ALIGNMENT);
            impulse_slice_view_t sv_aligned{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, 4u, fvals, nullptr};
            CHECK(impulse_composite_attach_domain_attr(cb, 0u, "aligned_f32", &sv_aligned, IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL) == IMPULSE_VM_OK);
            impulse_snapshot_t* comp = nullptr;
            CHECK(impulse_composite_build(cb, &comp) == IMPULSE_VM_OK && comp != nullptr);
            impulse_composite_builder_destroy(cb);
            CHECK(impulse_vm_prepare_snapshot(comp) == IMPULSE_VM_OK);

            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(comp, "(query (collect :vec \"u\" (load-node-attr \"Node\" \"aligned_f32\")))", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* dv = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(dv[0] == 1.25 && impulse_stmt_column_is_null(stmt, 0, 1) == 1 && dv[2] == 3.75 && dv[3] == 4.5);
            impulse_stmt_finalize(stmt);
            impulse_snapshot_close(comp);

            // P2-2: Nullable VEC_F64 with valid_bits + NAN_AS_NULL mutates arena valid_bits in place
            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, 0, 0, 0, 0, 0, 3);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb(0u, 0u, 0u);
            double dvals[4] = {10.0, std::numeric_limits<double>::quiet_NaN(), 30.0, 40.0};
            uint64_t vbits[1] = {0x7ULL}; // element 3 NULL from caller; element 1 NaN -> NULL
            impulse_vm_param_binding_t bind{};
            bind.param_id = 0; bind.kind = IMPULSE_VM_PARAM_VEC_F64; bind.count = 4;
            bind.data_ptr = dvals; bind.valid_bits = vbits; bind.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; params.bindings = &bind; params.binding_count = 1;
            AlignedWorkspace aw(256 * 1024); size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), nullptr, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 4 && ov.valid_bits != nullptr);
            CHECK(((ov.valid_bits[0] >> 0) & 1ULL) == 1ULL && ((ov.valid_bits[0] >> 1) & 1ULL) == 0ULL &&
                  ((ov.valid_bits[0] >> 2) & 1ULL) == 1ULL && ((ov.valid_bits[0] >> 3) & 1ULL) == 0ULL);
        }

        // R16 P2-3: Multi-line string literal inside ImpK implog("...\n?- ...") routes to ImpK (not ImpLog)
        {
            const char* ml_impk =
                "f = implog(\"reach(X, Y) :- EDGE(X, Y).\n"
                "?- reach(0, Y).\")\n"
                "collect f";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, ml_impk, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 1 &&
                  static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0))[0] == ((1ULL << 1) | (1ULL << 2)));
            impulse_stmt_finalize(stmt);
        }

        // R16 P2-4: 200 empty const-pool Vec entries plan exact sizeof(VmVector) headroom and execute cleanly
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            for (int i = 0; i < 200; ++i) {
                pb.add_const_pool_vec_f64({});
            }
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 0, 0, 0, 0, 199, 0);
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb(0u, 0u, 0u);
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), nullptr, 1, &plan) == IMPULSE_VM_OK);
            AlignedWorkspace tws(plan.guaranteed_scratch_bytes);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), nullptr, &params, tws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
        }

        // R15 P2-4: impulse_stmt_prepare(nullptr, ...) sizes buffer via impulse_vm_plan_memory and executes cleanly
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(nullptr, "(query (collect :scalar \"ans\" (+ 20 22)))", &stmt) == IMPULSE_OK);
            size_t need = impulse_stmt_buffer_size(stmt);
            CHECK(need >= 65536u);
            std::vector<uint8_t> exact_buf(need);
            CHECK(impulse_stmt_execute(stmt, exact_buf.data(), exact_buf.size()) == IMPULSE_OK);
            const int64_t* ans = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
            CHECK(ans != nullptr && ans[0] == 42);
            impulse_stmt_finalize(stmt);
        }

        // --- Round 17 Regression Suite (P1-1..P1-3, P2-1, P3-1) ---

        // R17 P1-1: Scalar != null / = null inside edge-stream morsel hoists OP_SCALAR_3VL before OP_WALK_MORSEL
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "(query (param $p i64) "
                "(let ([f (seed \"Node\" 0)] [out (empty-frontier \"Node\")]) "
                "(collect :frontier-ids \"out\" "
                "(edge-stream :fwd \"EDGE\" f "
                "(lambda (u v e) (where (and (!= $p null) (> (attr v \"score\") 10))) (yield-frontier out v))))))",
                &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_bind_int(stmt, "$p", 7) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            // Node 0 -> {1 (score 20), 2 (score 30)} both > 10
            CHECK(impulse_stmt_row_count(stmt) == 2);
            impulse_stmt_finalize(stmt);
        }

        // R17 P1-2: 100,000 1-byte strings in const-pool VecStr fit exact plan.guaranteed_scratch_bytes (zero OOM)
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            std::vector<std::string> many(100000u, "a");
            uint32_t cpid = pb.add_const_pool_vec_str(many);
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 0, 0, 0, 0, static_cast<uint16_t>(cpid), 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb(0u, 0u, 0u);
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), nullptr, 1, &plan) == IMPULSE_VM_OK);
            AlignedWorkspace tws(plan.guaranteed_scratch_bytes);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), nullptr, &params, tws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
        }

        // R17 P1-3: Known-empty frontier short-circuits still validate predicates & match kOPT_NONE vs kOPT_DEFAULT
        {
            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            const char* q_empty_simple =
                "(query (collect :frontier-ids \"o\" (node-filter (empty-frontier \"Node\") (lambda (x) (< (attr x \"score\") null)))))";
            CHECK(impulse_compile_impscm_flags(q_empty_simple, g.snap, IMPULSE_OPT_DEFAULT, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("TYPE_MISMATCH") != std::string::npos);

            const char* q_empty_gen =
                "(query (collect :frontier-ids \"o\" (node-filter (empty-frontier \"Node\") (lambda (x) (or (< (attr x \"score\") null) unbound_var)))))";
            CHECK(impulse_compile_impscm_flags(q_empty_gen, g.snap, IMPULSE_OPT_DEFAULT, &bp, &bl, be, sizeof(be)) != 0);

            const char* q_empty_walk =
                "(query (collect :frontier-ids \"o\" (node-filter (walk :fwd \"EDGE\" (empty-frontier \"Node\")) (lambda (x) (< (attr x \"score\") null)))))";
            CHECK(impulse_compile_impscm_flags(q_empty_walk, g.snap, IMPULSE_OPT_DEFAULT, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("TYPE_MISMATCH") != std::string::npos);

            SnapshotGuard dec17;
            dec17.path = "test_r17_dec_conj.imps";
            int64_t dec_vals[4] = {100, 200, 300, 400};
            int64_t age_vals[4] = {10, 20, 30, 40};
            impulse_writer_t* w = impulse_writer_create(dec17.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute_decimal64(w, 0, "dec_col", 0x15, 1, 10, 2, dec_vals, sizeof(dec_vals)) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "age", 4u, 1u, age_vals, sizeof(age_vals), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            dec17.snap = impulse_snapshot_open(dec17.path.c_str(), &st);
            CHECK(dec17.snap != nullptr && st == IMPULSE_OK);

            const char* q_conj_empty =
                "(query (collect :frontier-ids \"o\" (node-filter (domain-all \"User\") "
                "(lambda (x) (and (> (attr x \"dec_col\") 999999999999999999) (< (attr x \"age\") null))))))";
            CHECK(impulse_compile_impscm_flags(q_conj_empty, dec17.snap, IMPULSE_OPT_DEFAULT, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("TYPE_MISMATCH") != std::string::npos);
            CHECK(impulse_compile_impscm_flags(q_conj_empty, dec17.snap, IMPULSE_OPT_NONE, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("TYPE_MISMATCH") != std::string::npos);
        }

        // R17 P2-1: ImpLog with inline '%' comment containing apostrophe before ':-' routes to ImpLog
        {
            const char* dl_pct =
                "reach(X, Y) % user's reachable nodes\n"
                " :- EDGE(X, Y).\n"
                "?- reach(0, Y).\n";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, dl_pct, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            impulse_stmt_finalize(stmt);
        }

        // R17 P3-1: ImpK logical-line splitter clears escaped across injected '\n' inside multi-line string
        {
            // Trailing '\' before newline inside string literal does not swallow the closing '"' on next line
            std::string scm = ImpKCompiler::lower_to_impscm("s = \"abc\\\n\"\ncollect s", g.snap);
            CHECK(!scm.empty());
        }

        // --- Round 18 Regression Suite (P1-1..P1-5) ---

        // R18 P1-1: Lazy (param $w (vec f64 "Node")) inside edge-stream morsel compiles & executes under kOPT_DEFAULT
        {
            const char* q_lazy =
                "(query (param $w (vec f64 \"Node\")) "
                "(let ([acc (vec-fill \"Node\" f64 0.0)]) "
                "(edge-stream :fwd \"EDGE\" (domain-all \"Node\") "
                "(lambda (s t e) (scatter-add acc t (vec-at $w s)))) "
                "(collect :vec \"out\" acc)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_lazy, &stmt) == IMPULSE_OK);
            float wv[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            CHECK(impulse_stmt_bind_vector(stmt, "$w", wv, 4) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* out = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            // Node 0 receives from {1 (2.0), 2 (3.0)} => 5.0; Node 3 receives from {2 (3.0)} => 3.0
            CHECK(out != nullptr && out[0] == 5.0 && out[3] == 3.0);
            impulse_stmt_finalize(stmt);
        }

        // R18 P1-2: OP_CALL / OP_RET planner accounts for 16 * f_max single-instruction frontier copy burst
        {
            using namespace impulse::vm;
            VmProgramBuilder pb_call;
            pb_call.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
            size_t cpc = pb_call.emit(Opcode::OP_CALL, 1, 0, 0, 0, 0, 0, 0);
            pb_call.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            size_t rpc = pb_call.emit(Opcode::OP_RET, 0, 0, 0, 0, 0, 0, 0);
            pb_call.patch_imm32(cpc, static_cast<uint32_t>(static_cast<int32_t>(rpc) - static_cast<int32_t>(cpc)));
            auto bytes = pb_call.build_impb(4u, 0u, 1u);
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), g.snap, 1, &plan) == IMPULSE_VM_OK);
            // 2 * (16 * 4096+) burst headroom included in guaranteed_scratch_bytes
            CHECK(plan.guaranteed_scratch_bytes > 256u * 1024u);
        }

        // R18 P1-3: ImpLog inline '%' comments with 'return' or identifier prefix 'with_perm' route to ImpLog
        {
            const char* dl1 =
                "reach(X, Y) % don't return duplicates\n"
                " :- EDGE(X, Y).\n"
                "?- reach(0, Y).\n";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, dl1, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            impulse_stmt_finalize(stmt);

            const char* dl2 =
                "with_perm(X, Y) % user's edge\n"
                " :- EDGE(X, Y).\n"
                "?- with_perm(0, Y).\n";
            CHECK(impulse_stmt_prepare(g.snap, dl2, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_row_count(stmt) == 2);
            impulse_stmt_finalize(stmt);
        }

        // R18 P1-4: known_empty dry-run rolls back next_r/f/v (opt=0) AND output_slot/output_schema (opt=1)
        {
            // Opt=0: 20 sequential known-empty node-filters do not burn R/V registers into REGISTER_EXHAUSTION
            std::string q20 = "(query (let ([f (empty-frontier \"Node\")]";
            for (int i = 0; i < 20; ++i) {
                q20 += " [f" + std::to_string(i) + " (node-filter f (lambda (u) (= (attr u \"score\") " + std::to_string(i) + ")))]";
            }
            q20 += ") (collect :frontier-ids \"out\" f19)))";
            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impscm_flags(q20.c_str(), g.snap, IMPULSE_OPT_NONE, &bp, &bl, be, sizeof(be)) == 0);
            impulse_vm_free_bytes(bp);

            // Opt=1: collect inside known-empty predicate rolled back cleanly (single output "out" at slot 0)
            const char* q_dead_col =
                "(query (let ([f (node-filter (empty-frontier \"Node\") "
                "(lambda (u) (let ([_ (collect :scalar \"dead\" 1)]) (= (attr u \"score\") 10))))]) "
                "(collect :frontier-ids \"out\" f)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_dead_col, &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_column_count(stmt) == 1);
            CHECK(std::string(impulse_stmt_column_name(stmt, 0)) == "out");
            CHECK(impulse_stmt_row_count(stmt) == 0);
            impulse_stmt_finalize(stmt);
        }

        // R18 P1-5: OP_LOAD_PARAM.frontier (FrontierBitset) with FLAG_ACCUM enforces init & domain match
        {
            SnapshotGuard d2;
            d2.path = "test_r18_2dom_accum.imps";
            impulse_writer_t* w = impulse_writer_create(d2.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "A") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain(w, 1, 1, "B") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 1, 4) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            d2.snap = impulse_snapshot_open(d2.path.c_str(), &st);
            CHECK(d2.snap != nullptr && st == IMPULSE_OK);

            using namespace impulse::vm;
            AlignedWorkspace aw(512 * 1024);
            uint64_t bs[1] = {0x8ULL}; // node 3
            impulse_vm_param_binding_t bind{};
            bind.param_id = 0; bind.kind = IMPULSE_VM_PARAM_FRONTIER_BITSET;
            bind.domain_id = 1; bind.count = 4; bind.data_ptr = bs;
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; params.bindings = &bind; params.binding_count = 1;
            size_t ob = 0;

            // 1. Uninitialized F0 + FLAG_ACCUM -> TYPE_MISMATCH
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, FLAG_ACCUM, 0, 0, 0, 0, 0, 1);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb(0u, 0u, 2u);
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), d2.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_ERR_TYPE_MISMATCH);
            }
            // 2. Domain 0 F0 + FLAG_ACCUM with Domain 1 bitset -> DOMAIN_MISMATCH (no cross-domain merge!)
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 1, 0); // Dom 0 node 1
                pb.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, FLAG_ACCUM, 0, 0, 0, 0, 0, 1); // Dom 1 bitset
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb(0u, 0u, 2u);
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), d2.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_ERR_DOMAIN_MISMATCH);
            }
            // 3. Domain 1 F0 + FLAG_ACCUM with Domain 1 bitset -> OK union {1, 3}
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 1, 1); // Dom 1 node 1
                pb.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, FLAG_ACCUM, 0, 0, 0, 0, 0, 1); // Dom 1 node 3
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, 0, 0, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb(0u, 0u, 2u);
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), d2.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 2 && ov.i64_data[0] == 1 && ov.i64_data[1] == 3);
            }
        }

        // --- Round 19 Regression Suite (P1-1, P1-2, P3-3) ---

        // R19 P1-1a: edge-stream with 9 lazy vec params ($v0..$v8) referencing only $v8 compiles & executes cleanly
        {
            std::string q = "(query ";
            for (int i = 0; i < 9; ++i) q += "(param $v" + std::to_string(i) + " (vec f64 \"Node\")) ";
            q += "(let ([acc (vec-fill \"Node\" f64 0.0)] [f (domain-all \"Node\")]) "
                 "(edge-stream :fwd \"EDGE\" f (lambda (s t e) (scatter-add acc t (vec-at $v8 s)))) "
                 "(collect :vec \"acc\" acc)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q.c_str(), &stmt) == IMPULSE_OK);
            float wv[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            for (int i = 0; i < 9; ++i) {
                std::string pn = "$v" + std::to_string(i);
                CHECK(impulse_stmt_bind_vector(stmt, pn.c_str(), wv, 4) == IMPULSE_OK);
            }
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* out = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(out != nullptr && out[0] == 5.0 && out[3] == 3.0);
            impulse_stmt_finalize(stmt);
        }

        // R19 P1-1b: repeat loop with 20 lazy vec params ($v0..$v19) referencing only $v0 compiles & executes cleanly
        {
            std::string q = "(query ";
            for (int i = 0; i < 20; ++i) q += "(param $v" + std::to_string(i) + " (vec f64 \"Node\")) ";
            q += "(let ([x (repeat 2 (acc (vec-fill \"Node\" f64 1.0)) (+ acc $v0))]) "
                 "(collect :vec \"x\" x)))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q.c_str(), &stmt) == IMPULSE_OK);
            float wv[4] = {10.0f, 20.0f, 30.0f, 40.0f};
            for (int i = 0; i < 20; ++i) {
                std::string pn = "$v" + std::to_string(i);
                CHECK(impulse_stmt_bind_vector(stmt, pn.c_str(), wv, 4) == IMPULSE_OK);
            }
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* out = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            CHECK(out != nullptr && out[0] == 21.0 && out[3] == 81.0);
            impulse_stmt_finalize(stmt);
        }

        // R19 P1-2: OP_CALL sliding stride s2=15/s3=15 and per-frame OP_SPILL across kMaxCallDepth+1 frames
        {
            using namespace impulse::vm;
            auto plan_call = [&](uint8_t s2, uint8_t s3, bool with_spill) -> size_t {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
                size_t cpc = pb.emit(Opcode::OP_CALL, 0, 0, 0, 0, s2, s3, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                size_t rpc = pb.pc();
                if (with_spill) {
                    pb.emit_u16(Opcode::OP_SPILL, subop::kSPILL_F, 0, 0, 0, 0, 0, 7, 0);
                }
                pb.emit(Opcode::OP_RET, 0, 0, 0, 0, 0, 0, 0);
                pb.patch_imm32(cpc, static_cast<uint32_t>(static_cast<int32_t>(rpc) - static_cast<int32_t>(cpc)));
                auto bytes = pb.build_impb(16u, 0u, 1u);
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), g.snap, 1, &plan) == IMPULSE_VM_OK);
                return plan.guaranteed_scratch_bytes;
            };
            size_t small_stride = plan_call(2, 2, false);
            size_t large_stride = plan_call(15, 15, false);
            size_t with_spills  = plan_call(15, 15, true);
            CHECK(large_stride > small_stride + 400u * 1024u);
            CHECK(with_spills > large_stride + 400u * 1024u);
        }

        // R19 P3-3: ImpK spmv dir= and semiring= case-insensitive options
        {
            std::string scm = ImpKCompiler::lower_to_impscm(
                "x = vec_fill(\"Node\", f64, 1.0)\ny = spmv(EDGE, x, dir=\"REV\", semiring=\"MIN_PLUS\")\ncollect y",
                g.snap);
            CHECK(scm.find("(spmv :rev :min-plus") != std::string::npos);
        }

        // --- Round 20 Regression Suite (P1-1..P1-5, P2-2, P3-1) ---

        // R20 P1-1: OP_CALL planner sizes v_max from max_tracked_v_card (e.g. 50,000) rather than max_dom_card (4)
        {
            using namespace impulse::vm;
            VmProgramBuilder pb;
            pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 0, 0, 0, 0, 50000u, 0);
            size_t cpc = pb.emit(Opcode::OP_CALL, 0, 0, 0, 0, 0, 2, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            size_t rpc = pb.emit(Opcode::OP_RET, 0, 0, 0, 0, 0, 0, 0);
            pb.patch_imm32(cpc, static_cast<uint32_t>(static_cast<int32_t>(rpc) - static_cast<int32_t>(cpc)));
            auto bytes = pb.build_impb(4u, 0u, 1u);
            impulse_vm_memory_plan_t plan{};
            CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), g.snap, 1, &plan) == IMPULSE_VM_OK);
            // (16 + 16*2) * ~400 KB = ~19 MB
            CHECK(plan.guaranteed_scratch_bytes > 10u * 1024u * 1024u);
        }

        // R20 P1-2: materialize_lazy_vec_params(for_morsel=true) does not spill a V0..V7 reg aliased by a morsel-referenced var
        {
            const char* q_alias =
                "(query (param $lp (vec f64 \"Node\")) "
                "(let ([v0 (vec-fill \"Node\" f64 1.0)] [v1 (vec-fill \"Node\" f64 2.0)] [v2 v1] "
                "      [v3 (vec-fill \"Node\" f64 3.0)] [v4 (vec-fill \"Node\" f64 4.0)] "
                "      [v5 (vec-fill \"Node\" f64 5.0)] [v6 (vec-fill \"Node\" f64 6.0)] "
                "      [v7 (vec-fill \"Node\" f64 7.0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                "(edge-stream :fwd \"EDGE\" (seed \"Node\" 0) "
                "(lambda (s t e) (scatter-add acc t (+ (vec-at v2 s) (vec-at $lp s))))) "
                "(collect :vec \"out\" (+ acc (+ v0 (+ v3 (+ v4 (+ v5 (+ v6 v7)))))))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q_alias, &stmt) == IMPULSE_OK);
            float lpv[4] = {10.0f, 0.0f, 0.0f, 0.0f};
            CHECK(impulse_stmt_bind_vector(stmt, "$lp", lpv, 4) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* out = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            // Node 1 receives 2.0 + 10.0 = 12.0; plus v0+v3+v4+v5+v6+v7 = 1+3+4+5+6+7 = 26.0 => 38.0
            CHECK(out != nullptr && out[1] == 38.0);
            impulse_stmt_finalize(stmt);
        }

        // R20 P1-3: Non-tail let inside edge-stream with 13 live outer vectors does not re-pin spilled outer V12..V15
        {
            std::string q = "(query (let (";
            for (int i = 0; i < 13; ++i) {
                q += "[v" + std::to_string(i) + " (vec-fill \"Node\" f64 " + std::to_string(i + 1) + ".0)] ";
            }
            q += "[out (empty-frontier \"Node\")]) "
                 "(edge-stream :fwd \"EDGE\" (seed \"Node\" 0) "
                 "(lambda (s t e) (where (let ([w (attr t \"score\")]) (> w 0))) (yield-frontier out t))) "
                 "(collect :frontier-ids \"f\" out) "
                 "(collect :vec \"s\" (+ v0 (+ v1 (+ v2 (+ v3 (+ v4 (+ v5 (+ v6 (+ v7 (+ v8 (+ v9 (+ v10 (+ v11 v12)))))))))))))))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q.c_str(), &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            CHECK(impulse_stmt_column_count(stmt) == 2);
            const double* sums = static_cast<const double*>(impulse_stmt_column_data(stmt, 1));
            // sum(1..13) = 91.0
            CHECK(sums != nullptr && sums[0] == 91.0);
            impulse_stmt_finalize(stmt);
        }

        // R20 P1-4: 16 live outer vectors + lazy vec param referenced inside repeat loop compiles cleanly
        {
            std::string q = "(query (param $p (vec f64 \"Node\")) (let (";
            for (int i = 0; i < 16; ++i) {
                q += "[v" + std::to_string(i) + " (vec-fill \"Node\" f64 1.0)] ";
            }
            std::string sum16 = "v0";
            for (int i = 1; i < 16; ++i) sum16 = "(+ " + sum16 + " v" + std::to_string(i) + ")";
            q += "[r (repeat 3 (acc 0.0) (+ acc (reduce :sum $p)))]) "
                 "(collect :scalar \"r\" r) "
                 "(collect :vec \"s\" " + sum16 + ")))";
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap, q.c_str(), &stmt) == IMPULSE_OK);
            float pv[4] = {2.0f, 3.0f, 4.0f, 5.0f};
            CHECK(impulse_stmt_bind_vector(stmt, "$p", pv, 4) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* rv = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            const double* sv = static_cast<const double*>(impulse_stmt_column_data(stmt, 1));
            CHECK(rv != nullptr && rv[0] == 42.0 && sv != nullptr && sv[0] == 16.0);
            impulse_stmt_finalize(stmt);
        }

        // R20 P1-5: 4,096-node alternating interned-string blend vector compacts cleanly without kMaxSlices overflow
        {
            SnapshotGuard s4k;
            s4k.path = "test_r20_coalesce_4096_str.imps";
            const uint32_t N = 4096u;
            impulse_writer_t* w = impulse_writer_create(s4k.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "S") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            s4k.snap = impulse_snapshot_open(s4k.path.c_str(), &st);
            CHECK(s4k.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(s4k.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            VmProgramBuilder pb;
            std::vector<std::string> hi_strs(N), lo_strs(N);
            std::vector<uint64_t> odd_ids;
            odd_ids.reserve(N / 2u);
            for (uint32_t i = 0; i < N; ++i) {
                char buf[16];
                std::snprintf(buf, sizeof(buf), "H%04u", i);
                hi_strs[i] = buf;
                std::snprintf(buf, sizeof(buf), "L%04u", i);
                lo_strs[i] = buf;
                if (i & 1u) odd_ids.push_back(i);
            }
            uint32_t cp_hi = pb.add_const_pool_vec_str(hi_strs);
            uint32_t cp_lo = pb.add_const_pool_vec_str(lo_strs);
            uint32_t cp_odd = pb.add_const_pool_frontier(odd_ids);
            // V0 = hi_strs (arena region A), V1 = lo_strs (arena region B, separated by 64KB VmStrSlice array)
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 0, 0, 0, 0, static_cast<uint16_t>(cp_hi), 0);
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 1, 0, 0, 0, static_cast<uint16_t>(cp_lo), 0);
            pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_FRONTIER, 0, 1, 0, 0, 0, static_cast<uint16_t>(cp_odd), 0);
            // V2 = masked coalesce on F1 (odd lanes = hi_strs[i], even lanes = NULL)
            pb.emit(Opcode::OP_COALESCE, 0, FLAG_MASKED_S3, 2, 0, 0, 1, 0);
            // V3 = coalesce(V2, V1) -> 4,096 alternating non-adjacent arena pointers (4,095 transitions > kMaxSlices=2048)
            pb.emit(Opcode::OP_COALESCE, 0, 0, 3, 2, 1, 0, 0);
            // Churn 100 x 8 KB = 800 KB into V2 in a 640 KB workspace -> forces multiple compact_arena() passes
            for (int it = 0; it < 100; ++it) {
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 2, 0, 0, 0, 1024, 0);
            }
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 3, 0, 0, 0, 0);
            pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
            auto bytes = pb.build_impb(0u, 0u, 1u);

            AlignedWorkspace tws(640 * 1024);
            impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
            CHECK(impulse_vm_execute(bytes.data(), bytes.size(), s4k.snap, &params, tws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            const char* sp = nullptr; uint32_t sl = 0; int sv = 0;
            CHECK(impulse_vm_get_output_str(tws.ws, 0, 0, &sp, &sl, &sv) != 0 && sv == 1 && std::string(sp, sl) == "L0000");
            CHECK(impulse_vm_get_output_str(tws.ws, 0, 1, &sp, &sl, &sv) != 0 && sv == 1 && std::string(sp, sl) == "H0001");
            CHECK(impulse_vm_get_output_str(tws.ws, 0, 2047, &sp, &sl, &sv) != 0 && sv == 1 && std::string(sp, sl) == "H2047");
            CHECK(impulse_vm_get_output_str(tws.ws, 0, 2048, &sp, &sl, &sv) != 0 && sv == 1 && std::string(sp, sl) == "L2048");
            CHECK(impulse_vm_get_output_str(tws.ws, 0, 4094, &sp, &sl, &sv) != 0 && sv == 1 && std::string(sp, sl) == "L4094");
            CHECK(impulse_vm_get_output_str(tws.ws, 0, 4095, &sp, &sl, &sv) != 0 && sv == 1 && std::string(sp, sl) == "H4095");
        }

        // R20 P2-2 & P3-1: ImpK spmv rejects invalid dag=/fixpoint= and conflicting explicit param types
        {
            uint8_t* bp = nullptr; size_t bl = 0; char be[256] = {0};
            CHECK(impulse_compile_impk("x = vec_fill(\"Node\", f64, 1.0)\ny = spmv(EDGE, x, dag=1)\ncollect y",
                                       g.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("PARSE_ERROR") != std::string::npos);
            CHECK(impulse_compile_impk("param $x : u64\nparam $x : id(\"Node\")\nd = bfs(EDGE, $x)\ncollect d",
                                       g.snap, 1, &bp, &bl, be, sizeof(be)) != 0);
            CHECK(std::string(be).find("TYPE_MISMATCH") != std::string::npos);
        }

        // --- Round 21 Regression Suite (Planner P1-1..P1-3, P2-1) ---
        {
            SnapshotGuard s20k;
            s20k.path = "test_r21_planner_20k.imps";
            const uint32_t N = 20000u;
            std::vector<int64_t> nids(N), lanes0(N, 0), lanes1(N, 1);
            for (uint32_t i = 0; i < N; ++i) nids[i] = static_cast<int64_t>(i);
            impulse_writer_t* w = impulse_writer_create(s20k.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
            CHECK(w != nullptr);
            CHECK(impulse_writer_add_domain(w, 0, 1, "B") == IMPULSE_OK);
            CHECK(impulse_writer_set_domain_node_count(w, 0, N) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "nid", 4u, 1u, nids.data(), nids.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "l0", 4u, 1u, lanes0.data(), lanes0.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_add_domain_attribute(w, 0, "l1", 4u, 1u, lanes1.data(), lanes1.size() * sizeof(int64_t), nullptr, 0) == IMPULSE_OK);
            CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
            impulse_writer_destroy(w);
            impulse_status_t st = IMPULSE_OK;
            s20k.snap = impulse_snapshot_open(s20k.path.c_str(), &st);
            CHECK(s20k.snap != nullptr && st == IMPULSE_OK);
            CHECK(impulse_vm_prepare_snapshot(s20k.snap) == IMPULSE_VM_OK);

            using namespace impulse::vm;
            auto run_at_exact_plan = [&](const std::vector<uint8_t>& bytes, impulse_snapshot_t* sn) {
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), sn, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace exact_ws(plan.guaranteed_scratch_bytes);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), sn, &params, exact_ws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                return plan;
            };

            // R21 P1-1a: Straight-line 1-bit OP_SET_OP union on 20k full frontiers fits exact guaranteed_scratch_bytes
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 3, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_SET_COMPLEMENT, 0, 0, 0, 3, 0, 0, 0);
                pb.emit(Opcode::OP_SET_COMPLEMENT, 0, 0, 1, 3, 0, 0, 0);
                pb.emit(Opcode::OP_SET_OP, subop::kSET_OP_UNION, 0, 2, 0, 1, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                run_at_exact_plan(pb.build_impb(0u, 0u, 0u), s20k.snap);
            }

            // R21 P1-1b: Straight-line multi-lane OP_SET_OP union on 20k full multi-lane frontiers fits exact plan
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0 = nid
                pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 1, 0, 0, 0, 0, 1); // V1 = l0
                pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 2, 0, 0, 0, 0, 2); // V2 = l1
                pb.emit_u16(Opcode::OP_LANE_INIT_GROUPS, subop::kLANE_INIT_GROUPS_GROUPS, 0, 0, 0, 1, 0, 0, 0);
                pb.emit_u16(Opcode::OP_LANE_INIT_GROUPS, subop::kLANE_INIT_GROUPS_GROUPS, 0, 1, 0, 2, 0, 0, 0);
                pb.emit(Opcode::OP_SET_OP, subop::kSET_OP_UNION, 0, 2, 0, 1, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                run_at_exact_plan(pb.build_impb(0u, 0u, 0u), s20k.snap);
            }

            // R21 P1-2: Straight-line OP_LANE_BITWISE prune_mask on 20k multi-lane frontier fits exact plan
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 1, 0, 0, 0, 0, 1);
                pb.emit_u16(Opcode::OP_LANE_INIT_GROUPS, subop::kLANE_INIT_GROUPS_GROUPS, 0, 1, 0, 1, 0, 0, 0);
                pb.emit_u16(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_PRUNE_MASK, 0, 2, 1, 0, 0, 2, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                run_at_exact_plan(pb.build_impb(0u, 0u, 0u), s20k.snap);
            }

            // R21 P1-3a + P2-1: OP_LANE_REDUCE_AND & OP_LANE_FILTER_QUORUM with FLAG_ACCUM on 20k frontiers fit exact plan
            {
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 1, 0, 0, 0, 0, 1);
                pb.emit_u16(Opcode::OP_LANE_INIT_GROUPS, subop::kLANE_INIT_GROUPS_GROUPS, 0, 1, 0, 1, 0, 0, 0);
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 4, 0, 0, 0, 0, 0);
                pb.emit(Opcode::OP_SET_COMPLEMENT, 0, 0, 2, 4, 0, 0, 0);
                pb.emit_u16(Opcode::OP_LANE_REDUCE_AND, subop::kLANE_REDUCE_AND_REDUCE_AND, FLAG_ACCUM, 2, 1, 0, 0, 0, 0);
                pb.emit(Opcode::OP_SET_COMPLEMENT, 0, 0, 3, 4, 0, 0, 0);
                pb.emit_u16(Opcode::OP_LANE_FILTER_QUORUM, subop::kLANE_FILTER_QUORUM_AT_LEAST, FLAG_ACCUM, 3, 1, 0, 0, 1, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                run_at_exact_plan(pb.build_impb(0u, 0u, 0u), s20k.snap);
            }

            // R21 P1-3b: OP_VECTOR_RERANK with 12,000-dim query (96 KB dense copy > 64 KB slack) fits exact plan
            {
                SnapshotGuard semb;
                semb.path = "test_r21_rerank_12k.imps";
                const uint32_t D = 12000u;
                std::vector<float> embs(2u * D, 1.0f);
                impulse_writer_t* ew = impulse_writer_create(semb.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
                CHECK(ew != nullptr);
                CHECK(impulse_writer_add_domain(ew, 0, 1, "E") == IMPULSE_OK);
                CHECK(impulse_writer_set_domain_node_count(ew, 0, 2u) == IMPULSE_OK);
                CHECK(impulse_writer_add_domain_attribute(ew, 0, "emb", 6u, D, embs.data(), embs.size() * sizeof(float), nullptr, 0) == IMPULSE_OK);
                CHECK(impulse_writer_finalize(ew) == IMPULSE_OK);
                impulse_writer_destroy(ew);
                impulse_status_t est = IMPULSE_OK;
                semb.snap = impulse_snapshot_open(semb.path.c_str(), &est);
                CHECK(semb.snap != nullptr && est == IMPULSE_OK);
                CHECK(impulse_vm_prepare_snapshot(semb.snap) == IMPULSE_VM_OK);

                VmProgramBuilder pb;
                uint32_t cp_ids = pb.add_const_pool_vec_u64({0, 1});
                pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 0, 0, 0, 0, static_cast<uint16_t>(cp_ids), 0);
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_F64, 0, 1, 0, 0, 0, static_cast<uint16_t>(D), 0);
                pb.emit_u16(Opcode::OP_VECTOR_RERANK, subop::kVECTOR_RERANK_DOT, 0, 2, 0, 1, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                run_at_exact_plan(pb.build_impb(0u, 0u, 0u), semb.snap);
            }
        }

        // --- Round 22 Regression Suite (P0-1, P0-2, P1-1, P1-2) ---
        {
            // R22 P0-1a: u64 column vs DECIMAL literal/param in node-filter rejected cleanly with TYPE_MISMATCH
            expect_scm_err("(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"u64_attr\" > (dec \"-5.0\" 10 1))))",
                           "TYPE_MISMATCH");
            expect_scm_err("(query (param $d (decimal 10 0)) (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"u64_attr\" < $d)))",
                           "TYPE_MISMATCH");

            // R22 P0-1b: i64 column with value 2e18 (> 10^18 - 1) compared against DECIMAL(18, 0) max 999999999999999999
            {
                SnapshotGuard sbig;
                sbig.path = "test_r22_big_i64_dec.imps";
                int64_t bigs[2] = {2000000000000000000LL, 500LL};
                impulse_writer_t* w = impulse_writer_create(sbig.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
                CHECK(w != nullptr);
                CHECK(impulse_writer_add_domain(w, 0, 1, "Big") == IMPULSE_OK);
                CHECK(impulse_writer_set_domain_node_count(w, 0, 2u) == IMPULSE_OK);
                CHECK(impulse_writer_add_domain_attribute(w, 0, "big", 4u, 1u, bigs, sizeof(bigs), nullptr, 0) == IMPULSE_OK);
                CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
                impulse_writer_destroy(w);
                impulse_status_t st = IMPULSE_OK;
                sbig.snap = impulse_snapshot_open(sbig.path.c_str(), &st);
                CHECK(sbig.snap != nullptr && st == IMPULSE_OK);
                CHECK(impulse_vm_prepare_snapshot(sbig.snap) == IMPULSE_VM_OK);

                // node-filter: big > 999999999999999999 must return {0}, NOT empty!
                {
                    impulse_stmt_t* stmt = nullptr;
                    CHECK(impulse_stmt_prepare(sbig.snap,
                        "(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Big\") \"big\" > (dec \"999999999999999999\" 18 0))))",
                        &stmt) == IMPULSE_OK);
                    CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                    CHECK(impulse_stmt_row_count(stmt) == 1);
                    const int64_t* ids = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                    CHECK(ids != nullptr && ids[0] == 0);
                    impulse_stmt_finalize(stmt);
                }
                // node-filter: big <= 999999999999999999 must return {1}, NOT {0, 1}!
                {
                    impulse_stmt_t* stmt = nullptr;
                    CHECK(impulse_stmt_prepare(sbig.snap,
                        "(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Big\") \"big\" <= (dec \"999999999999999999\" 18 0))))",
                        &stmt) == IMPULSE_OK);
                    CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                    CHECK(impulse_stmt_row_count(stmt) == 1);
                    const int64_t* ids = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                    CHECK(ids != nullptr && ids[0] == 1);
                    impulse_stmt_finalize(stmt);
                }
                // eval_comparison: (> (load-node-attr "Big" "big") (dec "999999999999999999" 18 0)) -> [true, false]
                {
                    impulse_stmt_t* stmt = nullptr;
                    CHECK(impulse_stmt_prepare(sbig.snap,
                        "(query (collect :vec \"m\" (> (load-node-attr \"Big\" \"big\") (dec \"999999999999999999\" 18 0))))",
                        &stmt) == IMPULSE_OK);
                    CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                    const uint64_t* bits = static_cast<const uint64_t*>(impulse_stmt_column_data(stmt, 0));
                    CHECK(bits != nullptr && (bits[0] & 3ULL) == 1ULL);
                    impulse_stmt_finalize(stmt);
                }
            }

            // R22 P0-2: (vec-fill "Node" (decimal 10 2) <vec_expr>) rejected cleanly with TYPE_MISMATCH
            expect_scm_err(
                "(query (let ([x 42] [v (load-node-attr \"Node\" \"score\")] [bad (vec-fill \"Node\" (decimal 10 2) v)]) (collect :vec \"out\" bad)))",
                "TYPE_MISMATCH");

            // R22 P1-1: ImpLog unary rule under statement_seed_mode (no ?-) does not flip $seeds to Y
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, "p(X) :- EDGE(X, Y), Y.score > 10.\n", &stmt) != IMPULSE_OK);
                CHECK(std::string(impulse_get_last_error()).find("UNSUPPORTED_DATALOG_FRAGMENT") != std::string::npos);
                // With explicit ?- p(X)., reverse walk over domain-all(Y) succeeds
                CHECK(impulse_stmt_prepare(g.snap, "p(X) :- EDGE(X, Y), Y.score > 10.\n?- p(X).\n", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                impulse_stmt_finalize(stmt);
            }

            // R22 P1-2: impulse_stmt_bind_uint(UINT64_MAX) on I64 / DECIMAL param fails with INVALID_ARGUMENT
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, "(query (param $x i64) (collect :scalar \"out\" $x))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_uint(stmt, "$x", UINT64_MAX) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);
                impulse_stmt_finalize(stmt);

                CHECK(impulse_stmt_prepare(g.snap, "(query (param $d (decimal 18 0)) (collect :scalar \"out\" $d))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_uint(stmt, "$d", UINT64_MAX) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_ERR_INVALID_ARGUMENT);
                impulse_stmt_finalize(stmt);
            }
        }

        // --- Round 23 Regression Suite (P0-1, P0-2, P1-1) ---
        {
            // R23 P0-1: Positive unary IDB constraining binary rule head source preserves query seed
            {
                auto r_reach = run_implog(
                    "active(U) :- EDGE(U, _).\n"
                    "reach(X, Y) :- EDGE(X, Y), active(X).\n"
                    "?- reach(0, Y).\n", g.snap);
                // Seed 0 has EDGE -> {1, 2}; node 1 has EDGE -> 2 and node 2 -> 3 (must NOT leak 3!)
                CHECK(r_reach.length == 2 && r_reach.i64_data != nullptr && r_reach.i64_data[0] == 1 && r_reach.i64_data[1] == 2);

                // Also test with parameterized seed $u (node 3 has EDGE(3,2) but NOT NEXT(3,_) -> empty; seed 0 -> {1, 2})
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap,
                    "active(U) :- NEXT(U, _).\n"
                    "reach(X, Y) :- EDGE(X, Y), active(X).\n"
                    "?- reach($u, Y).\n", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_bind_node(stmt, "$u", 3) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 0);
                CHECK(impulse_stmt_bind_node(stmt, "$u", 0) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 2);
                impulse_stmt_finalize(stmt);
            }

            // R23 P0-2: ImpScheme repeat clears state_v.is_null_lit so loop state starting at null evaluates runtime value
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap,
                    "(query (let ([r (repeat 2 (x null) 5)]) "
                    "(collect :scalar \"eq_null\" (= r null)) "
                    "(collect :scalar \"eq_five\" (= r 5)) "
                    "(collect :scalar \"lt_ten\" (< r 10))))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                const int64_t* eq_null = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                const int64_t* eq_five = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 1));
                const int64_t* lt_ten  = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 2));
                CHECK(eq_null != nullptr && eq_null[0] == 0);
                CHECK(eq_five != nullptr && eq_five[0] == 1);
                CHECK(lt_ten  != nullptr && lt_ten[0]  == 1);
                impulse_stmt_finalize(stmt);

                expect_scm_err(
                    "(query (let ([r (repeat 2 (x null) 5)]) (collect :scalar \"bad\" (and r true))))",
                    "TYPE_MISMATCH");
            }

            // R23 P1-1: edge-stream rejects bare outer V0..V7 in where/scatter-add, and morsel OP_SET_CONVERT .b2f clamps to len
            {
                expect_scm_err(
                    "(query (let ([active (load-node-attr \"Node\" \"active\")] [out (empty-frontier \"Node\")]) "
                    "(edge-stream :fwd \"EDGE\" (seed \"Node\" 0) (lambda (u v e) (where active) (yield-frontier out v))) "
                    "(collect :frontier-ids \"out\" out)))",
                    "TYPE_MISMATCH");
                expect_scm_err(
                    "(query (let ([w (vec-fill \"Node\" f64 1.0)] [acc (vec-fill \"Node\" f64 0.0)]) "
                    "(edge-stream :fwd \"EDGE\" (seed \"Node\" 0) (lambda (u v e) (scatter-add acc v w))) "
                    "(collect :vec \"out\" acc)))",
                    "TYPE_MISMATCH");

                // Raw bytecode: morsel OP_SET_CONVERT .b2f on 4-element bool V0 over 2-edge morsel clamps count to 2 (not 4)
                using namespace impulse::vm;
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0); // F0 = {0} (2 outgoing EDGEs: 0->1, 0->2)
                pb.emit_load_const_i64(0, 1); // R0 = true
                pb.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_BOOL_3VL, FLAG_SCALAR_RHS, 0, 0, 0, 0, 0, 0); // V0 = [true,true,true,true] (len 4)
                pb.emit_load_const_i64(1, 0); // R1 = 0 accumulator
                // OP_WALK_MORSEL fwd rel 0 from F0, body_len = 3 (SET_CONVERT, MORSEL_COMMIT, MORSEL_END)
                pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 3);
                pb.emit(Opcode::OP_SET_CONVERT, 2u, 0, 9, 0, 0, 0, 0); // F9 = b2f(V0) -> must clamp to len=2!
                pb.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_COUNT_ADD_R, FLAG_ACCUM | FLAG_MASKED_S3, 1, 0, 0, 9, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 3);
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 1, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb(0u, 0u, 1u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
                impulse_vm_output_view_t ov{};
                CHECK(impulse_vm_get_output(aw.ws, 0, &ov) != 0 && ov.length == 1 && ov.i64_data[0] == 2);
            }
        }

        // --- Round 24 Regression Suite (P1-1, P1-2, P1-3, P2-1) ---
        {
            // R24 P1-1: OP_LANE_INIT_GROUPS with 4,000 pairs on a 100-node domain fits exact guaranteed_scratch_bytes
            {
                SnapshotGuard s100;
                s100.path = "test_r24_lane_groups_4k.imps";
                impulse_writer_t* w = impulse_writer_create(s100.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
                CHECK(w != nullptr);
                CHECK(impulse_writer_add_domain(w, 0, 1, "D") == IMPULSE_OK);
                CHECK(impulse_writer_set_domain_node_count(w, 0, 100u) == IMPULSE_OK);
                CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
                impulse_writer_destroy(w);
                impulse_status_t st = IMPULSE_OK;
                s100.snap = impulse_snapshot_open(s100.path.c_str(), &st);
                CHECK(s100.snap != nullptr && st == IMPULSE_OK);
                CHECK(impulse_vm_prepare_snapshot(s100.snap) == IMPULSE_VM_OK);

                using namespace impulse::vm;
                std::vector<int64_t> nodes(4000), lanes(4000);
                for (size_t i = 0; i < 4000; ++i) {
                    nodes[i] = static_cast<int64_t>(i % 100u);
                    lanes[i] = static_cast<int64_t>((i / 100u) % 40u);
                }
                VmProgramBuilder pb;
                uint32_t cp_n = pb.add_const_pool_vec_u64(nodes);
                uint32_t cp_l = pb.add_const_pool_vec_u64(lanes);
                pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 0, 0, 0, 0, static_cast<uint16_t>(cp_n), 0);
                pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 1, 0, 0, 0, static_cast<uint16_t>(cp_l), 0);
                pb.emit_u16(Opcode::OP_LANE_INIT_GROUPS, subop::kLANE_INIT_GROUPS_GROUPS, 0, 0, 0, 1, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb(0u, 0u, 0u);
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), s100.snap, 1, &plan) == IMPULSE_VM_OK);
                AlignedWorkspace exact_ws(plan.guaranteed_scratch_bytes);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), s100.snap, &params, exact_ws.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            }

            // R24 P1-2: ImpK impscm(...) kind inference for scalar arithmetic, walk-bounded, let-frontier, degree
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, "x = impscm(\"(+ 1 2)\")\n", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                const int64_t* xv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                CHECK(xv != nullptr && xv[0] == 3);
                impulse_stmt_finalize(stmt);

                CHECK(impulse_stmt_prepare(g.snap,
                    "f = impscm(\"(let ([s (seed \\\"Node\\\" 0)]) (walk-bounded :fwd \\\"EDGE\\\" s 1 2))\")\n"
                    "d = bfs(EDGE, f)\n"
                    "collect d\n", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                impulse_stmt_finalize(stmt);

                CHECK(impulse_stmt_prepare(g.snap,
                    "s = impscm(\"(degree :fwd \\\"EDGE\\\" (seed \\\"Node\\\" 0))\")\n", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                const int64_t* sv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                CHECK(sv != nullptr && sv[0] == 2);
                impulse_stmt_finalize(stmt);
            }

            // R24 P1-3: ImpLog rejects malformed / float / empty body atom arguments with PARSE_ERROR
            {
                expect_implog_err("r(X, Y) :- EDGE(X, 1.5), EDGE(1.5, Y).\n?- r(0, Y).\n", "PARSE_ERROR");
                expect_implog_err("r(X, Y) :- EDGE(, Y).\n?- r(0, Y).\n", "PARSE_ERROR");
                expect_implog_err("r(X, Y) :- EDGE(X, foo+bar), EDGE(foo+bar, Y).\n?- r(0, Y).\n", "PARSE_ERROR");
            }
        }

        // --- Round 25 Regression Suite (P0-1, P1-1) ---
        {
            // R25 P0-1: Negated self-loop !R(Y, Y) rejected cleanly (never silently lowered to !R(_, Y))
            expect_implog_err("no_self(X, Y) :- EDGE(X, Y), !EDGE(Y, Y).\n?- no_self(0, Y).\n",
                              "UNSUPPORTED_DATALOG_FRAGMENT");

            // R25 P1-1: Converging EDB join with singleton head source in 2nd arg (E3(Z, X)) succeeds via reverse walk
            {
                // NEXT: 0->1->2->3; EDGE: undirected {0-1, 0-2, 1-2, 2-3}
                // NEXT(0, Y)={1}, NEXT(1, Z)={2}, EDGE(Z, 0)={2} -> {2}!
                auto r_tri = run_implog(
                    "tri(X, Z) :- NEXT(X, Y), NEXT(Y, Z), EDGE(Z, X).\n"
                    "?- tri(0, Z).\n", g.snap);
                CHECK(r_tri.length == 1 && r_tri.i64_data != nullptr && r_tri.i64_data[0] == 2);
            }
        }

        // --- Round 26 Regression Suite (P1-1, P2-1, P2-2) ---
        {
            // R26 P1-1: Cypher queries with negative map literal `{score:-1}` or `.decl*` property names route to Cypher (not ImpLog)
            {
                impulse_stmt_t* stmt = nullptr;
                // `{score:-1}` must route to Cypher (not ImpLog rule parser)
                CHECK(impulse_stmt_prepare(g.snap, "MATCH (u:Node {score:-1}) RETURN u", &stmt) != IMPULSE_OK);
                std::string err_map = impulse_get_last_error();
                CHECK(err_map.find("ImpLog") == std::string::npos && err_map.find("expected rule") == std::string::npos);

                // Property named `declined` must route to Cypher (not ImpLog `.decl` directive)
                SnapshotGuard sdecl;
                sdecl.path = "test_r26_cypher_declined.imps";
                uint32_t roff[3] = {0, 1, 1};
                uint32_t ctgt[1] = {1};
                uint32_t coff[3] = {0, 0, 1};
                uint32_t csrc[1] = {0};
                int64_t decl_vals[2] = {0, 1};
                impulse_writer_t* w = impulse_writer_create(sdecl.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
                CHECK(w != nullptr);
                CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
                CHECK(impulse_writer_set_domain_node_count(w, 0, 2u) == IMPULSE_OK);
                CHECK(impulse_writer_add_domain_attribute(w, 0, "declined", 4u, 1u, decl_vals, sizeof(decl_vals), nullptr, 0) == IMPULSE_OK);
                CHECK(impulse_writer_add_relation_ex(
                    w, 0, 0, 0, 4, 4, 2, 1, 0,
                    roff, sizeof(roff), ctgt, sizeof(ctgt),
                    coff, sizeof(coff), csrc, sizeof(csrc),
                    nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
                CHECK(impulse_writer_set_relation_name(w, 0, "E") == IMPULSE_OK);
                CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
                impulse_writer_destroy(w);
                impulse_status_t st = IMPULSE_OK;
                sdecl.snap = impulse_snapshot_open(sdecl.path.c_str(), &st);
                CHECK(sdecl.snap != nullptr && st == IMPULSE_OK);
                CHECK(impulse_stmt_prepare(sdecl.snap, "MATCH (u:User)-[:E]->(v:User) WHERE u.id = 0 AND u.declined == 0 RETURN v", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 1);
                impulse_stmt_finalize(stmt);
            }

            // R26 P2-2: Scalar string collect > 4 KB fits exact plan.max_result_bytes
            {
                SnapshotGuard sstr;
                sstr.path = "test_r26_long_scalar_str.imps";
                std::string big_s(6000, 'Z');
                uint32_t offs[2] = {0u, static_cast<uint32_t>(big_s.size())};
                impulse_writer_t* w = impulse_writer_create(sstr.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
                CHECK(w != nullptr);
                CHECK(impulse_writer_add_domain(w, 0, 1, "S") == IMPULSE_OK);
                CHECK(impulse_writer_set_domain_node_count(w, 0, 1u) == IMPULSE_OK);
                CHECK(impulse_writer_add_domain_attribute(w, 0, "txt", 0x0Bu, 1u, big_s.data(), big_s.size(), offs, sizeof(offs)) == IMPULSE_OK);
                CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
                impulse_writer_destroy(w);
                impulse_status_t st = IMPULSE_OK;
                sstr.snap = impulse_snapshot_open(sstr.path.c_str(), &st);
                CHECK(sstr.snap != nullptr && st == IMPULSE_OK);
                using namespace impulse::vm;
                VmProgramBuilder pb;
                pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0 = txt
                pb.emit_load_const_i64(0, 0); // R0 = 0
                pb.emit(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_GET, 0, 1, 0, 0, 0, 0); // R1 = V0[R0] (6000B string)
                pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 1, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb(0u, 0u, 1u);
                impulse_vm_memory_plan_t plan{};
                CHECK(impulse_vm_plan_memory(bytes.data(), bytes.size(), sstr.snap, 1, &plan) == IMPULSE_VM_OK);
                CHECK(plan.max_result_bytes >= 6000u);
                AlignedWorkspace exact_ws(plan.guaranteed_scratch_bytes);
                std::vector<uint8_t> rbuf(plan.max_result_bytes + 64u);
                uint8_t* aligned_rbuf = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(rbuf.data()) + 63u) & ~uintptr_t(63u));
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), sstr.snap, &params, exact_ws.ws, aligned_rbuf, plan.max_result_bytes, &ob) == IMPULSE_VM_OK);
            }
        }

        // --- Round 27 Regression Suite (P0-1, P1-1) ---
        {
            // R27 P0-1: fixpoint-multi parallel swap (step b a) preserves old `a` without sequential OP_MOV.f clobber
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap,
                    "(query (let ([res (fixpoint-multi ((a (seed \"Node\" 0)) (b (seed \"Node\" 1))) :max-iters 1 "
                    "(step b a) b)]) (collect :frontier-ids \"res\" res)))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                CHECK(impulse_stmt_row_count(stmt) == 1);
                const int64_t* ids = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                CHECK(ids != nullptr && ids[0] == 0);
                impulse_stmt_finalize(stmt);
            }

            // R27 P1-1: scalar - vec_i64 with lhs = -1 and rhs[0] = INT64_MIN produces INT64_MAX without spurious overflow
            {
                SnapshotGuard smin;
                smin.path = "test_r27_i64min_sub.imps";
                int64_t vals[2] = {std::numeric_limits<int64_t>::min(), 5LL};
                impulse_writer_t* w = impulse_writer_create(smin.path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
                CHECK(w != nullptr);
                CHECK(impulse_writer_add_domain(w, 0, 1, "M") == IMPULSE_OK);
                CHECK(impulse_writer_set_domain_node_count(w, 0, 2u) == IMPULSE_OK);
                CHECK(impulse_writer_add_domain_attribute(w, 0, "x", 4u, 1u, vals, sizeof(vals), nullptr, 0) == IMPULSE_OK);
                CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
                impulse_writer_destroy(w);
                impulse_status_t st = IMPULSE_OK;
                smin.snap = impulse_snapshot_open(smin.path.c_str(), &st);
                CHECK(smin.snap != nullptr && st == IMPULSE_OK);

                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(smin.snap,
                    "(query (collect :vec \"out\" (- -1 (load-node-attr \"M\" \"x\"))))", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                const int64_t* ov = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                CHECK(ov != nullptr && ov[0] == std::numeric_limits<int64_t>::max() && ov[1] == -6LL);
                impulse_stmt_finalize(stmt);
            }
        }

        // --- Round 28 Regression Suite (P0-1: wrap-free row_off bounds check on UINT32_MAX / UINT64_MAX frontier nodes) ---
        {
            using namespace impulse::vm;
            // 1) OP_LANE_WALK with ml_nodes containing UINT64_MAX via OP_MORSEL_COMMIT .yield_lane_or must NOT wrap or SIGSEGV!
            {
                VmProgramBuilder pb2;
                uint32_t cp_seed0 = pb2.add_const_pool_vec_u64({0LL});
                uint32_t cp_max   = pb2.add_const_pool_vec_u64({-1LL, -1LL});
                pb2.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
                pb2.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 2, 0, 0, 0, static_cast<uint16_t>(cp_seed0), 0);
                pb2.emit_u16(Opcode::OP_LANE_INIT_SEEDS, 0, 0, 1, 2, 0, 0, 0, 0); // F1 = multi-lane {0} (dom 0)
                pb2.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 1, 0, 0, 0, static_cast<uint16_t>(cp_max), 0); // V1 = [UINT64_MAX, UINT64_MAX]
                pb2.emit_load_const_i64(1, 1);  // R1 = lane mask 1
                pb2.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 3);
                pb2.emit(Opcode::OP_GATHER_VEC, 0, 0, 12, 1, 8, 0, 0); // V12 = V1[M0] = [UINT64_MAX, UINT64_MAX]
                pb2.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_LANE_OR, FLAG_ACCUM | FLAG_SCALAR_RHS, 1, 12, 1, 0, 0, 0);
                pb2.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 3);
                pb2.emit_u16(Opcode::OP_LANE_WALK, subop::kLANE_WALK_FWD, 0, 2, 1, 0, 0, 0, 0);
                pb2.emit_u16(Opcode::OP_LANE_WALK, subop::kLANE_WALK_FWD_FIXPOINT_PLUS, 0, 3, 1, 0, 0, 0, 0);
                pb2.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb2.build_impb(0u, 0u, 0u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            }

            // 2) OP_WALK (.fwd, .rev, .both, .rev_fixpoint_plus) with UINT32_MAX node in F1 via OP_MORSEL_COMMIT .yield_frontier
            {
                VmProgramBuilder pb;
                uint32_t cp_max = pb.add_const_pool_vec_u64({-1LL, -1LL});
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_IMM, 0, 0, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, 1, 0, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, 1, 0, 0, 0, static_cast<uint16_t>(cp_max), 0);
                pb.emit_u16(Opcode::OP_WALK_MORSEL, subop::kWALK_MORSEL_FWD, 0, 0, 0, 0, 0, 0, 3);
                pb.emit(Opcode::OP_GATHER_VEC, 0, 0, 12, 1, 8, 0, 0); // V12 = V1[M0] = [UINT64_MAX, UINT64_MAX]
                pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER, FLAG_ACCUM, 1, 12, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 3);
                pb.emit_u16(Opcode::OP_WALK, subop::kWALK_FWD, 0, 2, 1, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_WALK, subop::kWALK_REV, 0, 3, 1, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_WALK, subop::kWALK_BOTH, 0, 4, 1, 0, 0, 0, 0);
                pb.emit_u16(Opcode::OP_WALK, subop::kWALK_REV_FIXPOINT_PLUS, 0, 5, 1, 0, 0, 0, 0);
                pb.emit(Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
                auto bytes = pb.build_impb(0u, 0u, 0u);
                impulse_vm_params_t params{}; params.gas_limit = UINT64_MAX; size_t ob = 0;
                CHECK(impulse_vm_execute(bytes.data(), bytes.size(), g.snap, &params, aw.ws, nullptr, 0, &ob) == IMPULSE_VM_OK);
            }
        }

        // --- Round 29 Regression Suite (P1-1, P1-2, P2-2) ---
        {
            // R29 P1-1: Embedding attributes rejected cleanly with TYPE_MISMATCH in load-node-attr, attr, node-filter, ImpLog
            expect_scm_err("(query (collect :vec \"e\" (load-node-attr \"Node\" \"embedding\")))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") \"embedding\" > 0.5)))", "TYPE_MISMATCH");
            expect_scm_err("(query (collect :frontier-ids \"f\" (node-filter (domain-all \"Node\") (lambda (u) (> (attr u \"embedding\") 0.5)))))", "TYPE_MISMATCH");
            expect_implog_err("bad(X) :- EDGE(X, _), X.embedding > 0.5.\n?- bad(X).\n", "TYPE_MISMATCH");

            // R29 P1-2: ImpK infer_sexpr_kind handles (neg ...) and (impk "...") scalar results cleanly
            {
                impulse_stmt_t* stmt = nullptr;
                CHECK(impulse_stmt_prepare(g.snap, "x = impscm(\"(neg 5)\")\n", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                const int64_t* xv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                CHECK(xv != nullptr && xv[0] == -5);
                impulse_stmt_finalize(stmt);

                CHECK(impulse_stmt_prepare(g.snap, "x = impscm(\"(impk \\\"t = triangles(EDGE)\\\")\")\n", &stmt) == IMPULSE_OK);
                CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
                const int64_t* tv = static_cast<const int64_t*>(impulse_stmt_column_data(stmt, 0));
                CHECK(tv != nullptr && tv[0] == 1);
                impulse_stmt_finalize(stmt);
            }

            // R29 P2-2: ImpLog named existential variable T on head source schedules identically to '_'
            {
                auto r_ex = run_implog(
                    "tagged_src(X, Y) :- EDGE(X, Y), NEXT(X, T).\n"
                    "?- tagged_src(0, Y).\n", g.snap);
                CHECK(r_ex.length == 2 && r_ex.i64_data != nullptr && r_ex.i64_data[0] == 1 && r_ex.i64_data[1] == 2);
            }
        }

        // --- Round 30 Regression Suite (P1-1: spmv :accum with VecI64 / VecU64 auto-cast to VecF64) ---
        {
            impulse_stmt_t* stmt = nullptr;
            CHECK(impulse_stmt_prepare(g.snap,
                "d = degree(EDGE)\n"
                "x = vec_fill(\"Node\", f64, 1.0)\n"
                "y = spmv(EDGE, x, accum=d)\n"
                "collect y\n", &stmt) == IMPULSE_OK);
            CHECK(impulse_stmt_execute(stmt, sbuf.data(), sbuf.size()) == IMPULSE_OK);
            const double* yv = static_cast<const double*>(impulse_stmt_column_data(stmt, 0));
            // EDGE is undirected with degrees [2, 2, 3, 1]; spmv(EDGE, [1,1,1,1]) = [2, 2, 3, 1]; accum + spmv = [4, 4, 6, 2]
            CHECK(yv != nullptr && std::fabs(yv[0] - 4.0) < 1e-9 && std::fabs(yv[2] - 6.0) < 1e-9 && std::fabs(yv[3] - 2.0) < 1e-9);
            impulse_stmt_finalize(stmt);
        }
    }

    // P1-7: C-ABI null-arg safety & out-param zeroing on pre-poisoned pointers
    {
        uint8_t* p = reinterpret_cast<uint8_t*>(0x1);
        size_t n = 123;
        char err[256] = {0};
        CHECK(impulse_compile_impk(nullptr, g.snap, 1, &p, &n, err, sizeof(err)) == -1);
        CHECK(p == nullptr && n == 0 && err[0] != '\0');

        p = reinterpret_cast<uint8_t*>(0x1); n = 123; err[0] = '\0';
        CHECK(impulse_compile_implog(nullptr, g.snap, 1, &p, &n, err, sizeof(err)) == -1);
        CHECK(p == nullptr && n == 0 && err[0] != '\0');

        p = reinterpret_cast<uint8_t*>(0x1); n = 123; err[0] = '\0';
        CHECK(impulse_compile_impscm_flags(nullptr, g.snap, 1, &p, &n, err, sizeof(err)) == -1);
        CHECK(p == nullptr && n == 0 && err[0] != '\0');
    }

    std::cout << "PASS: SWE-sweep P0/P1 remediation & gap coverage tests\n";
    return 0;
}
