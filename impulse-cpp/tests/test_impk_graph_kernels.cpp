#include "impulse_impk.hpp"
#include "vm/impulse_impscm.hpp"
#include "impulse_graph.h"
#include "impulse_vm.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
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

    CHECK(impulse_writer_add_relation_ex(
        w, 0, 0, 0, 4, 4, 4, 8, 0,
        edge_off, sizeof(edge_off), edge_tgt, sizeof(edge_tgt),
        edge_off, sizeof(edge_off), edge_tgt, sizeof(edge_tgt),
        nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
    CHECK(impulse_writer_set_relation_name(w, 0, "EDGE") == IMPULSE_OK);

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
        CHECK(scm_cn.find("(param $src u64)") != std::string::npos);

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
    return 0;
}
