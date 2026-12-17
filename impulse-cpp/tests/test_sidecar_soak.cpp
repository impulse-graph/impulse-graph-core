// E2E Vector Sidecar Soak, Pathological Aliasing, and Watermarked Memory-Pollution Test Suite.
//
// Exercises:
//   1. Pathological 256-param (exact kMaxParams ceiling) + 506-reference aliased query
//      mixing f32/f64/u64/i64 casts + 257-param boundary rejection.
//   2. 500 distinct watermarked vectors packed into one slab, opened via open_raw_range,
//      mounted on a single CompositeSnapshot, compiled & executed in ONE 500-attribute query,
//      then re-executed AFTER closing all 500 sidecar handles (refcount UAF verification).
//   3. 2,000-iteration single-workspace soak across watermarked bands + OP_SPMV :weight-vec
//      + aligned result_buf reuse (catches stale scratch / arena leaks / cross-query pollution).
//   4. 8-thread x 250-iter = 2,000 concurrent watermarked executions sharing one CompositeSnapshot
//      (catches cross-thread memory pollution or shared-view races).

#include "impulse_graph.h"
#include "impulse_sidecar.h"
#include "impulse_vm.h"
#include "vm/impulse_impscm.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

static void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        std::abort();
    }
}

static void* alloc_aligned_128(std::vector<uint8_t>& backing, size_t bytes) {
    backing.assign(bytes + 128u, 0u);
    uintptr_t p = reinterpret_cast<uintptr_t>(backing.data());
    uintptr_t aligned = (p + 127u) & ~uintptr_t(127u);
    return reinterpret_cast<void*>(aligned);
}

static std::string make_temp_dir() {
    fs::path p = fs::temp_directory_path() / ("impulse_sidecar_soak_" + std::to_string(std::rand()));
    fs::create_directories(p);
    return p.string();
}

static impulse_snapshot_t* build_chain_snapshot(const std::string& dir, uint32_t n) {
    const std::string path = dir + "/soak_chain.imps";
    impulse_writer_t* w = impulse_writer_create(path.c_str(), 0);
    check(w != nullptr, "writer create");
    check(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_UINT64, "Cell") == IMPULSE_OK, "add domain");
    check(impulse_writer_set_domain_node_count(w, 0, n) == IMPULSE_OK, "set node count");
    check(impulse_writer_set_domain_dense_id_width(w, 0, 4) == IMPULSE_OK, "set dense width");

    std::vector<uint32_t> off(n + 1u, 0u);
    std::vector<uint32_t> tgt;
    tgt.reserve(n > 0u ? n - 1u : 0u);
    for (uint32_t u = 0; u < n; ++u) {
        off[u] = static_cast<uint32_t>(tgt.size());
        if (u + 1u < n) tgt.push_back(u + 1u);
    }
    off[n] = static_cast<uint32_t>(tgt.size());

    check(impulse_writer_add_relation(w, 0, 0, 0, n, tgt.size(), 0,
                                      off.data(), off.size() * sizeof(uint32_t),
                                      tgt.data(), tgt.size() * sizeof(uint32_t)) == IMPULSE_OK, "add relation");
    check(impulse_writer_set_metadata(w, "relation.0.name", "NEXT") == IMPULSE_OK, "set rel name");
    check(impulse_writer_finalize(w) == IMPULSE_OK, "writer finalize");
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(path.c_str(), &st);
    check(snap != nullptr && st == IMPULSE_OK, "open snapshot");
    return snap;
}

static inline uint32_t wm_noise(uint32_t vec_id, uint32_t node_u) noexcept {
    // Deterministic pseudo-random offset in [0, 99] unique to (vec_id, node_u)
    uint64_t x = (static_cast<uint64_t>(vec_id) + 1ULL) * 0x9E3779B97F4A7C15ULL ^
                 (static_cast<uint64_t>(node_u) + 1ULL) * 0xBF58476D1CE4E5B9ULL;
    x ^= (x >> 30);
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= (x >> 27);
    return static_cast<uint32_t>(x % 100ULL);
}

// ============================================================================
// Test 1: Pathological 500-ref aliased mixed-type query (same memory bound as
//         f32 / f64 / u64 / i64) + register-exhaustion & 257-param boundaries.
// ============================================================================
static void test_pathological_aliased_500_refs_and_param_boundaries(const impulse_snapshot_t* snap) {
    constexpr uint32_t N = 129; // non-power-of-two

    // Four watermarked backing arrays in disjoint numerical bands:
    //   f32: [10000, 10100)
    //   f64: [20000, 20100)
    //   u64: [50000, 50100)
    //   i64: [-50099, -50000]
    alignas(64) float    buf_f32[N];
    alignas(64) double   buf_f64[N];
    alignas(64) uint64_t buf_u64[N];
    alignas(64) int64_t  buf_i64[N];
    for (uint32_t u = 0; u < N; ++u) {
        buf_f32[u] = 10000.0f + static_cast<float>(wm_noise(1, u));
        buf_f64[u] = 20000.0  + static_cast<double>(wm_noise(2, u));
        buf_u64[u] = 50000ULL + static_cast<uint64_t>(wm_noise(3, u));
        buf_i64[u] = -50000LL - static_cast<int64_t>(wm_noise(4, u));
    }

    // Subtest 1A: 12 aliased params ($p0..$p11, 3x each of f32/f64/u64/i64) referenced 500 times
    // in ONE ImpScheme expression with mixed casts -> stresses compiler + register reuse + zero aliasing corruption.
    constexpr uint32_t kNumParams = 12u;
    constexpr uint32_t kTotalRefs = 500u;
    std::string q = "(query\n";
    for (uint32_t i = 0; i < kNumParams; ++i) {
        const char* dt = (i % 4u == 0u) ? "f32" : (i % 4u == 1u) ? "f64" : (i % 4u == 2u) ? "u64" : "i64";
        q += "  (param $p" + std::to_string(i) + " (vec " + dt + " \"Cell\"))\n";
    }
    q += "  (let (\n";
    auto term_for = [](uint32_t idx) -> std::string {
        uint32_t pid = idx % kNumParams;
        uint32_t kind = pid % 4u;
        if (kind == 0u || kind == 1u) return "$p" + std::to_string(pid);
        return "(cast $p" + std::to_string(pid) + " f64)";
    };
    q += "    [acc " + term_for(0) + "]\n";
    for (uint32_t r = 1u; r < kTotalRefs; ++r) {
        q += "    [acc (+ acc " + term_for(r) + ")]\n";
    }
    q += "  ) (collect :vec \"sum\" acc)))\n";

    auto comp = impulse::compiler::ImpScmCompiler::compile(q, snap, true);
    impulse_vm_memory_plan_t plan{};
    check(impulse_vm_plan_memory(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK,
          "T1 plan_memory");

    const size_t ssz = plan.guaranteed_scratch_bytes + 4u * 1024u * 1024u;
    std::vector<uint8_t> sb;
    impulse_vm_workspace_t* ws = nullptr;
    check(impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws) == IMPULSE_VM_OK, "T1 ws init");

    std::vector<impulse_vm_param_binding_t> bindings(kNumParams);
    for (uint32_t i = 0; i < kNumParams; ++i) {
        auto& b = bindings[i];
        b.param_id = i;
        b.domain_id = 0;
        b.count = N;
        b.flags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND | IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
        if (i % 4u == 0u) { b.kind = IMPULSE_VM_PARAM_VEC_F32; b.data_ptr = buf_f32; b.flags |= IMPULSE_VM_PARAM_FLAG_NAN_REJECT; }
        else if (i % 4u == 1u) { b.kind = IMPULSE_VM_PARAM_VEC_F64; b.data_ptr = buf_f64; b.flags |= IMPULSE_VM_PARAM_FLAG_NAN_REJECT; }
        else if (i % 4u == 2u) { b.kind = IMPULSE_VM_PARAM_VEC_U64; b.data_ptr = buf_u64; }
        else { b.kind = IMPULSE_VM_PARAM_VEC_I64; b.data_ptr = buf_i64; }
    }
    impulse_vm_params_t params{};
    params.binding_count = kNumParams;
    params.bindings = bindings.data();
    check(impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
          "T1 execute 500 aliased mixed-type refs");

    impulse_vm_output_view_t ov{};
    check(impulse_vm_get_output(ws, 0, &ov) == 1 && ov.length == N && ov.f64_data != nullptr, "T1 output view");
    // Analytical expected sum per node u: 500 terms -> 125 each of f32, f64, u64, i64
    for (uint32_t u = 0; u < N; ++u) {
        double expected = 125.0 * static_cast<double>(buf_f32[u])
                        + 125.0 * buf_f64[u]
                        + 125.0 * static_cast<double>(buf_u64[u])
                        + 125.0 * static_cast<double>(buf_i64[u]);
        check(std::fabs(ov.f64_data[u] - expected) < 1e-4, "T1 exact watermarked sum mismatch");
    }

    // Subtest 1B: 257 bindings (> kMaxParams == 256) MUST fail cleanly with ERR_INVALID_OPERAND
    std::vector<impulse_vm_param_binding_t> too_many(257u, bindings[0]);
    for (uint32_t i = 0; i < 257u; ++i) too_many[i].param_id = i;
    params.binding_count = 257u;
    params.bindings = too_many.data();
    check(impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_INVALID_OPERAND,
          "T1 257 params rejected cleanly");

    // Subtest 1C: 256 distinct watermarked vector $params in ONE query (full kMaxParams ceiling)
    //             via lazy OP_LOAD_PARAM, verifying exact sum with zero register exhaustion.
    {
        constexpr uint32_t kMaxVecParams = 256u;
        std::vector<std::vector<float>>    f32_vecs(kMaxVecParams / 4u, std::vector<float>(N));
        std::vector<std::vector<double>>   f64_vecs(kMaxVecParams / 4u, std::vector<double>(N));
        std::vector<std::vector<uint64_t>> u64_vecs(kMaxVecParams / 4u, std::vector<uint64_t>(N));
        std::vector<std::vector<int64_t>>  i64_vecs(kMaxVecParams / 4u, std::vector<int64_t>(N));
        std::vector<double> expected_256(N, 0.0);

        std::vector<impulse_vm_param_binding_t> b256(kMaxVecParams);
        std::string q256 = "(query\n";
        for (uint32_t i = 0; i < kMaxVecParams; ++i) {
            const uint32_t slot = i / 4u;
            const uint32_t kind = i % 4u;
            const char* dt = (kind == 0u) ? "f32" : (kind == 1u) ? "f64" : (kind == 2u) ? "u64" : "i64";
            q256 += "  (param $p" + std::to_string(i) + " (vec " + dt + " \"Cell\"))\n";
            auto& b = b256[i];
            b.param_id = i;
            b.domain_id = 0;
            b.count = N;
            b.flags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND;
            for (uint32_t u = 0; u < N; ++u) {
                const uint32_t noise = wm_noise(1000u + i, u);
                if (kind == 0u) {
                    f32_vecs[slot][u] = static_cast<float>((i + 1u) * 100u + noise);
                    expected_256[u] += static_cast<double>(f32_vecs[slot][u]);
                } else if (kind == 1u) {
                    f64_vecs[slot][u] = static_cast<double>((i + 1u) * 100u + noise);
                    expected_256[u] += f64_vecs[slot][u];
                } else if (kind == 2u) {
                    u64_vecs[slot][u] = static_cast<uint64_t>((i + 1u) * 100u + noise);
                    expected_256[u] += static_cast<double>(u64_vecs[slot][u]);
                } else {
                    i64_vecs[slot][u] = -static_cast<int64_t>((i + 1u) * 100u + noise);
                    expected_256[u] += static_cast<double>(i64_vecs[slot][u]);
                }
            }
            if (kind == 0u)      { b.kind = IMPULSE_VM_PARAM_VEC_F32; b.data_ptr = f32_vecs[slot].data(); b.flags |= IMPULSE_VM_PARAM_FLAG_NAN_REJECT; }
            else if (kind == 1u) { b.kind = IMPULSE_VM_PARAM_VEC_F64; b.data_ptr = f64_vecs[slot].data(); b.flags |= IMPULSE_VM_PARAM_FLAG_NAN_REJECT; }
            else if (kind == 2u) { b.kind = IMPULSE_VM_PARAM_VEC_U64; b.data_ptr = u64_vecs[slot].data(); }
            else                 { b.kind = IMPULSE_VM_PARAM_VEC_I64; b.data_ptr = i64_vecs[slot].data(); }
        }
        q256 += "  (let (\n    [acc $p0]\n";
        for (uint32_t i = 1u; i < kMaxVecParams; ++i) {
            const uint32_t kind = i % 4u;
            std::string term = (kind == 0u || kind == 1u)
                ? ("$p" + std::to_string(i))
                : ("(cast $p" + std::to_string(i) + " f64)");
            q256 += "    [acc (+ acc " + term + ")]\n";
        }
        q256 += "  ) (collect :vec \"sum256\" acc)))\n";

        auto comp256 = impulse::compiler::ImpScmCompiler::compile(q256, snap, true);
        impulse_vm_memory_plan_t plan256{};
        check(impulse_vm_plan_memory(comp256.impb_bytes.data(), comp256.impb_bytes.size(), snap, 1u, &plan256) == IMPULSE_VM_OK,
              "T1 256-param plan_memory");
        impulse_vm_params_t p256{};
        p256.binding_count = kMaxVecParams;
        p256.bindings = b256.data();
        check(impulse_vm_execute(comp256.impb_bytes.data(), comp256.impb_bytes.size(), snap, &p256, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              "T1 256-param execute");
        impulse_vm_output_view_t ov256{};
        check(impulse_vm_get_output(ws, 0, &ov256) == 1 && ov256.length == N && ov256.f64_data != nullptr,
              "T1 256-param output view");
        for (uint32_t u = 0; u < N; ++u) {
            check(std::fabs(ov256.f64_data[u] - expected_256[u]) < 1e-3, "T1 256-param exact watermarked sum mismatch");
        }
    }

    // Subtest 1D: Unoptimized (kOPT_NONE) >16 vector params still fails cleanly with REGISTER_EXHAUSTION
    std::string q_exhaust = "(query ";
    for (uint32_t i = 0; i < 20u; ++i) q_exhaust += "(param $p" + std::to_string(i) + " (vec f32 \"Cell\")) ";
    q_exhaust += "(collect :vec \"o\" $p0))";
    bool got_reg_exhaust = false;
    try {
        (void)impulse::compiler::ImpScmCompiler::compile(q_exhaust, snap, false);
    } catch (const std::runtime_error& e) {
        got_reg_exhaust = (std::string(e.what()).find("REGISTER_EXHAUSTION") != std::string::npos);
    }
    check(got_reg_exhaust, "T1 unoptimized >16 vector params fails cleanly with REGISTER_EXHAUSTION");

    std::cout << "  [PASS] T1: 500 aliased mixed-type refs + 256 distinct lazy vector $params + 257-param & reg-exhaust boundaries\n";
}

// ============================================================================
// Test 2: 500 distinct watermarked vectors packed in 1 slab -> open_raw_range
//         -> mounted on 1 CompositeSnapshot -> ONE 500-attribute query
//         -> close all 500 sidecars -> re-execute (refcount UAF check)
// ============================================================================
static void test_500_distinct_watermarked_vectors_composite_and_uaf(const std::string& dir, const impulse_snapshot_t* snap) {
    constexpr uint32_t N = 129;
    constexpr uint32_t K = 500;
    // Align each vector slot to 64 bytes inside a single packed slab file
    auto align64 = [](size_t x) -> size_t { return (x + 63u) & ~size_t(63u); };
    const size_t slot4 = align64(N * 4u);
    const size_t slot8 = align64(N * 8u);

    std::vector<uint64_t> offsets(K, 0ULL);
    std::vector<uint64_t> lengths(K, 0ULL);
    std::vector<impulse_sidecar_dtype_t> dtypes(K);
    std::vector<double> expected_sum(N, 0.0);

    size_t total_slab = 0u;
    for (uint32_t k = 0; k < K; ++k) {
        offsets[k] = total_slab;
        if (k % 4u == 0u)      { dtypes[k] = IMPULSE_SIDECAR_F32; lengths[k] = N * 4u; total_slab += slot4; }
        else if (k % 4u == 1u) { dtypes[k] = IMPULSE_SIDECAR_F64; lengths[k] = N * 8u; total_slab += slot8; }
        else if (k % 4u == 2u) { dtypes[k] = IMPULSE_SIDECAR_U64; lengths[k] = N * 8u; total_slab += slot8; }
        else                   { dtypes[k] = IMPULSE_SIDECAR_I64; lengths[k] = N * 8u; total_slab += slot8; }
    }

    std::vector<uint8_t> slab(total_slab, 0u);
    for (uint32_t k = 0; k < K; ++k) {
        // Disjoint watermark band per vector k: base = 50000 * (k + 1) (for f32, keep exact in float32 via 1000*(k+1))
        for (uint32_t u = 0; u < N; ++u) {
            const uint32_t noise = wm_noise(k, u);
            if (dtypes[k] == IMPULSE_SIDECAR_F32) {
                float v = static_cast<float>(1000u * (k + 1u) + noise);
                std::memcpy(slab.data() + offsets[k] + u * 4u, &v, 4u);
                expected_sum[u] += static_cast<double>(v);
            } else if (dtypes[k] == IMPULSE_SIDECAR_F64) {
                double v = static_cast<double>(50000ULL * (k + 1ULL) + noise);
                std::memcpy(slab.data() + offsets[k] + u * 8u, &v, 8u);
                expected_sum[u] += v;
            } else if (dtypes[k] == IMPULSE_SIDECAR_U64) {
                uint64_t v = 50000ULL * (k + 1ULL) + noise;
                std::memcpy(slab.data() + offsets[k] + u * 8u, &v, 8u);
                expected_sum[u] += static_cast<double>(v);
            } else {
                int64_t v = -static_cast<int64_t>(50000ULL * (k + 1ULL) + noise);
                std::memcpy(slab.data() + offsets[k] + u * 8u, &v, 8u);
                expected_sum[u] += static_cast<double>(v);
            }
        }
    }

    const std::string slab_path = dir + "/slab_500.bin";
    {
        std::ofstream ofs(slab_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(slab.data()), static_cast<std::streamsize>(slab.size()));
    }

    impulse_composite_builder_t* b = nullptr;
    check(impulse_composite_builder_create(snap, &b) == IMPULSE_VM_OK, "T2 builder create");

    std::vector<impulse_sidecar_t*> sidecars(K, nullptr);
    impulse_sidecar_open_opts_t opts{};
    opts.struct_size = sizeof(opts);
    opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
    opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT | IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
    opts.domain_id = 0;

    for (uint32_t k = 0; k < K; ++k) {
        check(impulse_sidecar_open_raw_range(slab_path.c_str(), offsets[k], lengths[k], dtypes[k], snap, &opts, &sidecars[k]) == IMPULSE_VM_OK,
              "T2 open_raw_range");
        std::string aname = "w" + std::to_string(k);
        check(impulse_composite_attach_domain_sidecar(b, 0, aname.c_str(), sidecars[k]) == IMPULSE_VM_OK,
              "T2 attach_domain_sidecar");
    }
    impulse_snapshot_t* comp = nullptr;
    check(impulse_composite_build(b, &comp) == IMPULSE_VM_OK && comp != nullptr, "T2 composite build");
    impulse_composite_builder_destroy(b);

    // Build ONE gigantic ImpScheme query referencing all 500 watermarked attributes + 4 spot-checks
    std::string q = "(query (let (\n";
    q += "  [acc (load-node-attr \"Cell\" \"w0\")]\n";
    for (uint32_t k = 1u; k < K; ++k) {
        std::string load = "(load-node-attr \"Cell\" \"w" + std::to_string(k) + "\")";
        if (dtypes[k] == IMPULSE_SIDECAR_U64 || dtypes[k] == IMPULSE_SIDECAR_I64) {
            load = "(cast " + load + " f64)";
        }
        q += "  [acc (+ acc " + load + ")]\n";
    }
    q += "  [s0   (+ (load-node-attr \"Cell\" \"w0\") 0.0)]\n";
    q += "  [s166 (load-node-attr \"Cell\" \"w166\")]\n"; // u64: 166 % 4 == 2
    q += "  [s333 (load-node-attr \"Cell\" \"w333\")]\n"; // f64: 333 % 4 == 1
    q += "  [s499 (load-node-attr \"Cell\" \"w499\")]\n"; // i64: 499 % 4 == 3
    q += ") (collect :vec \"sum\" acc) (collect :vec \"s0\" s0) (collect :vec \"s166\" s166) (collect :vec \"s333\" s333) (collect :vec \"s499\" s499)))\n";

    auto prog = impulse::compiler::ImpScmCompiler::compile(q, comp, true);
    impulse_vm_memory_plan_t plan{};
    check(impulse_vm_plan_memory(prog.impb_bytes.data(), prog.impb_bytes.size(), comp, 1u, &plan) == IMPULSE_VM_OK, "T2 plan");
    const size_t ssz = plan.guaranteed_scratch_bytes + 4u * 1024u * 1024u;
    std::vector<uint8_t> sb;
    impulse_vm_workspace_t* ws = nullptr;
    check(impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws) == IMPULSE_VM_OK, "T2 ws init");

    auto verify_run = [&](const char* phase) {
        check(impulse_vm_execute(prog.impb_bytes.data(), prog.impb_bytes.size(), comp, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              phase);
        impulse_vm_output_view_t ov_sum{}, ov_0{}, ov_166{}, ov_333{}, ov_499{};
        check(impulse_vm_get_output(ws, 0, &ov_sum) == 1 && ov_sum.length == N, "T2 sum view");
        check(impulse_vm_get_output(ws, 1, &ov_0)   == 1 && ov_0.length == N, "T2 s0 view");
        check(impulse_vm_get_output(ws, 2, &ov_166) == 1 && ov_166.length == N, "T2 s166 view");
        check(impulse_vm_get_output(ws, 3, &ov_333) == 1 && ov_333.length == N, "T2 s333 view");
        check(impulse_vm_get_output(ws, 4, &ov_499) == 1 && ov_499.length == N, "T2 s499 view");

        for (uint32_t u = 0; u < N; ++u) {
            check(std::fabs(ov_sum.f64_data[u] - expected_sum[u]) < 1e-2, "T2 500-vec watermark sum mismatch");
            // Strict watermark band checks (catch any cross-vector pollution!)
            check(ov_0.f64_data[u] >= 1000.0 && ov_0.f64_data[u] < 1100.0, "T2 w0 watermark band");
            uint64_t v166 = static_cast<uint64_t>(ov_166.i64_data[u]);
            check(v166 >= 50000ULL * 167ULL && v166 < 50000ULL * 167ULL + 100ULL, "T2 w166 watermark band");
            check(ov_333.f64_data[u] >= 50000.0 * 334.0 && ov_333.f64_data[u] < 50000.0 * 334.0 + 100.0, "T2 w333 watermark band");
            int64_t v499 = ov_499.i64_data[u];
            check(v499 <= -static_cast<int64_t>(50000ULL * 500ULL) && v499 > -static_cast<int64_t>(50000ULL * 500ULL + 100ULL),
                  "T2 w499 watermark band");
        }
    };

    verify_run("T2 exec with 500 open sidecars");
    // Close ALL 500 sidecars BEFORE re-executing (verifies refcount pinning!)
    for (uint32_t k = 0; k < K; ++k) {
        impulse_sidecar_close(sidecars[k]);
        sidecars[k] = nullptr;
    }
    verify_run("T2 re-exec after closing all 500 sidecars");

    impulse_snapshot_close(comp);
    std::cout << "  [PASS] T2: 500 distinct watermarked vectors (1 slab, 500-attr query, post-close UAF safe)\n";
}

// ============================================================================
// Test 3: 2,000-iteration single-workspace soak + aligned result_buf reuse
//         (watermarked bands across OP_SPMV :weight-vec corners + vector params)
// ============================================================================
static void test_2000_iter_workspace_reuse_soak(const impulse_snapshot_t* snap) {
    constexpr uint32_t N = 129;
    constexpr uint32_t E = N - 1;
    constexpr uint32_t kCorners = 50;

    // 50 watermarked edge-weight corners: corner c has weight = (c + 1) * 0.5f
    // so arr[N-1] == E * (c + 1) * 0.5
    std::vector<std::vector<float>> corners(kCorners, std::vector<float>(E));
    std::vector<std::vector<uint64_t>> node_wm(kCorners, std::vector<uint64_t>(N));
    for (uint32_t c = 0; c < kCorners; ++c) {
        float w = static_cast<float>(c + 1u) * 0.5f;
        for (uint32_t e = 0; e < E; ++e) corners[c][e] = w;
        for (uint32_t u = 0; u < N; ++u) node_wm[c][u] = 50000ULL * (c + 1ULL) + wm_noise(c, u);
    }

    const std::string q = R"(
        (query
          (param $seed (frontier "Cell"))
          (param $w (vec f32))
          (param $wm (vec u64 "Cell"))
          (let ([arr (spmv :fwd :max-plus "NEXT" $seed 0.0 :weight-vec $w :dag)]
                [out (+ arr (cast $wm f64))])
            (collect :vec "arr" arr)
            (collect :vec "out" out)))
    )";
    auto prog = impulse::compiler::ImpScmCompiler::compile(q, snap, true);
    impulse_vm_memory_plan_t plan{};
    check(impulse_vm_plan_memory(prog.impb_bytes.data(), prog.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK, "T3 plan");

    const size_t ssz = plan.guaranteed_scratch_bytes + 65536u;
    std::vector<uint8_t> sb, rb;
    impulse_vm_workspace_t* ws = nullptr;
    check(impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws) == IMPULSE_VM_OK, "T3 ws init");
    void* res_ptr = alloc_aligned_128(rb, 65536u);

    uint64_t seed0 = 0;
    for (uint32_t iter = 0; iter < 2000u; ++iter) {
        const uint32_t c = iter % kCorners;
        impulse_vm_param_binding_t b[3]{};
        b[0].param_id = 0; b[0].kind = IMPULSE_VM_PARAM_FRONTIER_IDS; b[0].domain_id = 0; b[0].count = 1; b[0].data_ptr = &seed0;
        b[1].param_id = 1; b[1].kind = IMPULSE_VM_PARAM_VEC_F32; b[1].count = E; b[1].data_ptr = corners[c].data();
        b[1].flags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_RELATION_BOUND | IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
        b[2].param_id = 2; b[2].kind = IMPULSE_VM_PARAM_VEC_U64; b[2].domain_id = 0; b[2].count = N; b[2].data_ptr = node_wm[c].data();
        b[2].flags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND;

        impulse_vm_params_t params{};
        params.binding_count = 3;
        params.bindings = b;
        check(impulse_vm_execute(prog.impb_bytes.data(), prog.impb_bytes.size(), snap, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              "T3 soak exec");

        size_t out_bytes = 0;
        check(impulse_vm_serialize_outputs_aligned(ws, res_ptr, 65536u, &out_bytes) == IMPULSE_VM_OK, "T3 serialize aligned");
        impulse_vm_output_view_t ov_arr{}, ov_out{};
        check(impulse_vm_result_buf_get_output(res_ptr, out_bytes, 0, &ov_arr) == 1, "T3 get arr");
        check(impulse_vm_result_buf_get_output(res_ptr, out_bytes, 1, &ov_out) == 1, "T3 get out");

        const double exp_arr = static_cast<double>(E) * static_cast<double>(c + 1u) * 0.5;
        check(std::fabs(ov_arr.f64_data[N - 1] - exp_arr) < 1e-9, "T3 spmv corner exact");
        const double band_lo = exp_arr + static_cast<double>(50000ULL * (c + 1ULL));
        check(ov_out.f64_data[N - 1] >= band_lo && ov_out.f64_data[N - 1] < band_lo + 100.0,
              "T3 watermark band exact (zero stale pollution)");
    }
    std::cout << "  [PASS] T3: 2,000-iter single-workspace soak + aligned result_buf reuse\n";
}

// ============================================================================
// Test 4: 8-thread x 250-iter = 2,000 concurrent watermarked executions
//         sharing ONE CompositeSnapshot (overlay attr + virtual CSR + :weight-vec)
// ============================================================================
static void test_multithreaded_watermarked_soak(const impulse_snapshot_t* snap) {
    constexpr uint32_t N = 129;
    constexpr uint32_t E = N - 1;
    constexpr uint32_t kThreads = 8;
    constexpr uint32_t kItersPerThread = 250;

    // Build shared CompositeSnapshot with overlaid node attr "base_wm" (1000000 + u) + virtual CSR "JUMP2"
    alignas(64) uint64_t base_wm[N];
    for (uint32_t u = 0; u < N; ++u) base_wm[u] = 1000000ULL + u;
    alignas(64) uint32_t j_off[N + 1];
    alignas(64) uint32_t j_col[N - 2];
    for (uint32_t u = 0; u < N; ++u) {
        j_off[u] = (u < N - 2) ? u : (N - 2);
        if (u < N - 2) j_col[u] = u + 2u;
    }
    j_off[N] = N - 2;

    impulse_composite_builder_t* b = nullptr;
    check(impulse_composite_builder_create(snap, &b) == IMPULSE_VM_OK, "T4 builder");
    impulse_slice_view_t sv_base{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U64, N, base_wm, nullptr};
    impulse_slice_view_t sv_joff{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, N + 1, j_off, nullptr};
    impulse_slice_view_t sv_jcol{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, N - 2, j_col, nullptr};
    check(impulse_composite_attach_domain_attr(b, 0, "base_wm", &sv_base, IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64) == IMPULSE_VM_OK, "T4 attach base_wm");
    uint16_t jrel = 0;
    check(impulse_composite_attach_relation_csr(b, "JUMP2", 0, 0, &sv_joff, &sv_jcol, nullptr, nullptr, nullptr, &jrel) == IMPULSE_VM_OK, "T4 attach JUMP2");
    impulse_snapshot_t* comp = nullptr;
    check(impulse_composite_build(b, &comp) == IMPULSE_VM_OK && comp != nullptr, "T4 build");
    impulse_composite_builder_destroy(b);

    // Prepare cached snapshot view once (Lifecycle 1) before sharing across worker threads
    check(impulse_vm_prepare_snapshot(comp) == IMPULSE_VM_OK, "T4 prepare_snapshot");

    const std::string q = R"(
        (query
          (param $seed (frontier "Cell"))
          (param $w (vec f32))
          (param $twm (vec u64 "Cell"))
          (let ([arr (spmv :fwd :max-plus "NEXT" $seed 0.0 :weight-vec $w :dag)]
                [tot (+ arr (+ (cast $twm f64) (cast (load-node-attr "Cell" "base_wm") f64)))]
                [j   (walk :out "JUMP2" $seed)])
            (collect :vec "tot" tot)
            (collect :frontier-ids "j" j)))
    )";
    auto prog = impulse::compiler::ImpScmCompiler::compile(q, comp, true);
    impulse_vm_memory_plan_t plan{};
    check(impulse_vm_plan_memory(prog.impb_bytes.data(), prog.impb_bytes.size(), comp, 1u, &plan) == IMPULSE_VM_OK, "T4 plan");
    const size_t ssz = plan.guaranteed_scratch_bytes + 65536u;

    std::atomic<uint32_t> failures{0u};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            std::vector<uint8_t> sb;
            impulse_vm_workspace_t* ws = nullptr;
            if (impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws) != IMPULSE_VM_OK) {
                failures.fetch_add(1u); return;
            }
            // Thread-unique watermarked sidecars: band = (t + 1) * 10,000,000
            std::vector<float> tw(E, static_cast<float>(t + 1u));
            std::vector<uint64_t> twm(N);
            const uint64_t t_base = static_cast<uint64_t>(t + 1u) * 10000000ULL;
            for (uint32_t u = 0; u < N; ++u) twm[u] = t_base + wm_noise(t + 1000u, u);

            uint64_t seed_u = t; // each thread seeds at node t -> JUMP2 reaches t + 2
            for (uint32_t it = 0; it < kItersPerThread; ++it) {
                impulse_vm_param_binding_t pb[3]{};
                pb[0].param_id = 0; pb[0].kind = IMPULSE_VM_PARAM_FRONTIER_IDS; pb[0].domain_id = 0; pb[0].count = 1; pb[0].data_ptr = &seed_u;
                pb[1].param_id = 1; pb[1].kind = IMPULSE_VM_PARAM_VEC_F32; pb[1].count = E; pb[1].data_ptr = tw.data();
                pb[1].flags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_RELATION_BOUND | IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
                pb[2].param_id = 2; pb[2].kind = IMPULSE_VM_PARAM_VEC_U64; pb[2].domain_id = 0; pb[2].count = N; pb[2].data_ptr = twm.data();
                pb[2].flags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND;

                impulse_vm_params_t params{};
                params.binding_count = 3;
                params.bindings = pb;
                if (impulse_vm_execute(prog.impb_bytes.data(), prog.impb_bytes.size(), comp, &params, ws, nullptr, 0, nullptr) != IMPULSE_VM_OK) {
                    failures.fetch_add(1u); return;
                }
                impulse_vm_output_view_t ov_tot{}, ov_j{};
                if (impulse_vm_get_output(ws, 0, &ov_tot) != 1 || impulse_vm_get_output(ws, 1, &ov_j) != 1) {
                    failures.fetch_add(1u); return;
                }
                const double exp_arr = static_cast<double>((N - 1u) - t) * static_cast<double>(t + 1u);
                const double exp_tot = exp_arr + static_cast<double>(twm[N - 1]) + static_cast<double>(base_wm[N - 1]);
                if (std::fabs(ov_tot.f64_data[N - 1] - exp_tot) > 1e-6 || ov_j.length != 1u || ov_j.i64_data[0] != static_cast<int64_t>(t + 2u)) {
                    failures.fetch_add(1u); return;
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    check(failures.load() == 0u, "T4 concurrent threads had 0 watermark/pollution failures");

    impulse_snapshot_close(comp);
    std::cout << "  [PASS] T4: 8 threads x 250 iters = 2,000 concurrent watermarked executions (0 races/pollution)\n";
}

int main() {
    std::string dir = make_temp_dir();
    impulse_snapshot_t* snap = build_chain_snapshot(dir, 129);

    test_pathological_aliased_500_refs_and_param_boundaries(snap);
    test_500_distinct_watermarked_vectors_composite_and_uaf(dir, snap);
    test_2000_iter_workspace_reuse_soak(snap);
    test_multithreaded_watermarked_soak(snap);

    impulse_snapshot_close(snap);
    fs::remove_all(dir);
    std::cout << "test_sidecar_soak: ALL PASSED\n";
    return 0;
}
