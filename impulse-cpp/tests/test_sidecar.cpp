#include "impulse_graph.h"
#include "impulse_sidecar.h"
#include "impulse_vm.h"
#include "vm/impulse_impscm.hpp"

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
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

static std::string make_temp_dir() {
    fs::path dir = fs::temp_directory_path() / ("impulse_sidecar_test_" + std::to_string(reinterpret_cast<uintptr_t>(&dir)));
    fs::create_directories(dir);
    return dir.string();
}

static void write_bytes(const std::string& path, const void* data, size_t n) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    check(ofs.good(), "write_bytes open");
    if (n > 0) ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(n));
    ofs.close();
}

static std::vector<uint8_t> read_bytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    check(ifs.good(), "read_bytes open");
    auto sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (sz > 0) ifs.read(reinterpret_cast<char*>(buf.data()), sz);
    return buf;
}

static impulse_snapshot_t* build_test_snapshot(const std::string& dir, uint32_t n_cells) {
    std::string imps_path = dir + "/cells.imps";
    impulse_writer_t* w = impulse_writer_create(imps_path.c_str(), 0);
    check(w != nullptr, "writer create");
    check(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_UINT64, "Cell") == IMPULSE_OK, "add domain");
    check(impulse_writer_set_domain_node_count(w, 0, n_cells) == IMPULSE_OK, "set node count");
    check(impulse_writer_set_domain_dense_id_width(w, 0, 4) == IMPULSE_OK, "set dense width");

    // Simple chain: 0->1->2->...->(n_cells-1)
    std::vector<uint32_t> csr_off(n_cells + 1u, 0u);
    std::vector<uint32_t> csr_col;
    for (uint32_t i = 0; i < n_cells; ++i) {
        csr_off[i] = static_cast<uint32_t>(csr_col.size());
        if (i + 1u < n_cells) csr_col.push_back(i + 1u);
    }
    csr_off[n_cells] = static_cast<uint32_t>(csr_col.size());
    check(impulse_writer_add_relation(
              w, 0, 0, 0, n_cells, csr_col.size(), 0,
              csr_off.data(), csr_off.size() * sizeof(uint32_t),
              csr_col.data(), csr_col.size() * sizeof(uint32_t)) == IMPULSE_OK,
          "add rel");
    check(impulse_writer_set_metadata(w, "relation.0.name", "NEXT") == IMPULSE_OK, "set rel name");
    check(impulse_writer_finalize(w) == IMPULSE_OK, "finalize");
    impulse_writer_destroy(w);

    impulse_status_t open_st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(imps_path.c_str(), &open_st);
    check(snap != nullptr && open_st == IMPULSE_OK, "open snapshot");
    return snap;
}

static void* alloc_aligned_128(std::vector<uint8_t>& backing, size_t bytes) {
    backing.assign(bytes + 128u, 0u);
    uintptr_t raw = reinterpret_cast<uintptr_t>(backing.data());
    uintptr_t aligned = (raw + 127u) & ~uintptr_t(127u);
    return reinterpret_cast<void*>(aligned);
}

static void test_f32_mmap_vs_f64_parity_and_impscm(const std::string& dir, impulse_snapshot_t* snap) {
    constexpr uint32_t N = 65; // non-multiple of 64 to test tail masks too
    std::vector<float> temps_f32(N);
    std::vector<double> temps_f64(N);
    for (uint32_t i = 0; i < N; ++i) {
        if (i == 7) {
            temps_f32[i] = std::numeric_limits<float>::quiet_NaN();
            temps_f64[i] = std::numeric_limits<double>::quiet_NaN();
        } else if (i == 13) {
            temps_f32[i] = -0.0f;
            temps_f64[i] = -0.0;
        } else {
            temps_f32[i] = 70.0f + static_cast<float>(i) * 0.5f;
            temps_f64[i] = static_cast<double>(temps_f32[i]);
        }
    }

    std::string raw_path = dir + "/cell_temp.f32";
    write_bytes(raw_path, temps_f32.data(), temps_f32.size() * sizeof(float));

    impulse_sidecar_open_opts_t open_opts{};
    open_opts.struct_size = sizeof(open_opts);
    open_opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
    open_opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
    open_opts.domain_id = 0;

    impulse_sidecar_t* sc_mmap = nullptr;
    check(impulse_sidecar_open_raw(raw_path.c_str(), IMPULSE_SIDECAR_F32, snap, &open_opts, &sc_mmap) == IMPULSE_VM_OK,
          "open raw f32 mmap");
    check(impulse_sidecar_dtype(sc_mmap) == IMPULSE_SIDECAR_F32, "sidecar dtype f32");
    check(impulse_sidecar_count(sc_mmap) == N, "sidecar count N");
    check(impulse_sidecar_data(sc_mmap) != nullptr, "sidecar data ptr");

    // Also test IO_READ opt-in mode
    open_opts.io_mode = IMPULSE_SIDECAR_IO_READ;
    impulse_sidecar_t* sc_read = nullptr;
    check(impulse_sidecar_open_raw(raw_path.c_str(), IMPULSE_SIDECAR_F32, snap, &open_opts, &sc_read) == IMPULSE_VM_OK,
          "open raw f32 read");

    // ImpScheme query exercising (param $temp (vec f32 "Cell")), arithmetic, cmp, reduce, spmv, collect
    const char* src = R"(
        (query
          (param $temp (vec f32 "Cell"))
          (param $seed (frontier "Cell"))
          (let ([shifted (+ $temp 1.5)]
                [hot     (> $temp 85.0)]
                [total   (reduce :sum $temp)]
                [prop    (spmv :fwd :plus-times "NEXT" $seed $temp)])
            (collect :vec "shifted" shifted)
            (collect :vec "prop" prop)
            (collect :scalar "total" total)
            (collect :vec "hot" hot)))
    )";
    auto compiled = impulse::compiler::ImpScmCompiler::compile(src, snap, true);
    check(!compiled.impb_bytes.empty(), "compile impscm with (vec f32)");

    impulse_vm_memory_plan_t plan{};
    check(impulse_vm_plan_memory(compiled.impb_bytes.data(), compiled.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK,
          "plan memory");
    size_t scratch_sz = plan.guaranteed_scratch_bytes + 65536u;

    std::vector<uint64_t> seeds = {0, 1, 2, 10, 40, 63};

    auto run_with_vec_binding = [&](const impulse_vm_param_binding_t& vb,
                                    std::vector<uint8_t>& scratch_backing,
                                    impulse_vm_workspace_t*& out_ws,
                                    impulse_vm_ictx_v2_t& out_digest) {
        void* sptr = alloc_aligned_128(scratch_backing, scratch_sz);
        check(impulse_workspace_init(sptr, scratch_sz, &out_ws) == IMPULSE_VM_OK, "ws init");
        impulse_vm_param_binding_t seed_b{};
        seed_b.param_id = 1;
        seed_b.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
        seed_b.domain_id = 0;
        seed_b.count = static_cast<uint32_t>(seeds.size());
        seed_b.data_ptr = seeds.data();

        impulse_vm_param_binding_t binds[2] = {vb, seed_b};
        impulse_vm_params_t params{};
        params.gas_limit = 1000000ULL;
        params.bindings = binds;
        params.binding_count = 2;

        check(impulse_vm_execute(compiled.impb_bytes.data(), compiled.impb_bytes.size(),
                                 snap, &params, out_ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              "vm execute");
        out_digest = impulse_vm_compute_ictx_v2(out_ws);
    };

    impulse_vm_param_binding_t bind_f32_mmap{};
    check(impulse_sidecar_as_binding(sc_mmap, 0, &bind_f32_mmap) == IMPULSE_VM_OK, "as_binding mmap");

    impulse_vm_param_binding_t bind_f32_read{};
    check(impulse_sidecar_as_binding(sc_read, 0, &bind_f32_read) == IMPULSE_VM_OK, "as_binding read");

    impulse_vm_param_binding_t bind_f64{};
    bind_f64.param_id = 0;
    bind_f64.kind = IMPULSE_VM_PARAM_VEC_F64;
    bind_f64.domain_id = 0;
    bind_f64.flags = IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND | IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
    bind_f64.count = N;
    bind_f64.data_ptr = temps_f64.data();

    std::vector<uint8_t> sb1, sb2, sb3;
    impulse_vm_workspace_t* ws_mmap = nullptr;
    impulse_vm_workspace_t* ws_read = nullptr;
    impulse_vm_workspace_t* ws_f64 = nullptr;
    impulse_vm_ictx_v2_t d_mmap{}, d_read{}, d_f64{};

    run_with_vec_binding(bind_f32_mmap, sb1, ws_mmap, d_mmap);
    run_with_vec_binding(bind_f32_read, sb2, ws_read, d_read);
    run_with_vec_binding(bind_f64, sb3, ws_f64, d_f64);

    // Option B invariant: bit-exact ICTX v2 logical_hash parity across mmap f32, read f32, and f64!
    check(d_mmap.logical_hash == d_f64.logical_hash, "ICTX v2 logical_hash parity: mmap f32 vs f64");
    check(d_read.logical_hash == d_f64.logical_hash, "ICTX v2 logical_hash parity: read f32 vs f64");

    // Verify shifted output slot 0 (element 7 is NULL due to NaN, element 0 is 71.5)
    impulse_vm_output_view_t ov0{};
    check(impulse_vm_get_output(ws_mmap, 0, &ov0) == 1, "get output 0");
    check(ov0.length == N, "output 0 length");
    check(std::fabs(ov0.f64_data[0] - 71.5) < 1e-12, "output 0[0] == 71.5");
    check(ov0.valid_bits != nullptr && ((ov0.valid_bits[0] >> 7) & 1ULL) == 0ULL, "output 0[7] is Kleene NULL");

    // Export output 0 to .npy (narrowing f64 -> f32) with atomic rename, then re-open via open_npy!
    std::string npy_path = dir + "/shifted_out.npy";
    impulse_sidecar_export_opts_t exp_opts{};
    exp_opts.struct_size = sizeof(exp_opts);
    exp_opts.format = IMPULSE_SIDECAR_FMT_NPY;
    exp_opts.target_dtype = IMPULSE_SIDECAR_F32;
    exp_opts.flags = IMPULSE_SIDECAR_EXPORT_ATOMIC;
    check(impulse_vm_export_output_vec(ws_mmap, 0, npy_path.c_str(), &exp_opts) == IMPULSE_VM_OK,
          "export output 0 to f32 npy");

    // Verify 64-byte aligned payload offset in emitted .npy
    auto npy_bytes = read_bytes(npy_path);
    check(npy_bytes.size() >= 64u + N * sizeof(float), "npy size");
    uint16_t hlen = 0;
    std::memcpy(&hlen, npy_bytes.data() + 8, 2);
    check(((10u + hlen) % 64u) == 0u, "npy payload 64-byte aligned");

    // Re-open exported .npy via mmap and verify round-trip values (including quiet NaN at index 7)
    impulse_sidecar_open_opts_t npy_open{};
    npy_open.struct_size = sizeof(npy_open);
    npy_open.io_mode = IMPULSE_SIDECAR_IO_MMAP;
    npy_open.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
    npy_open.domain_id = 0;
    impulse_sidecar_t* sc_npy = nullptr;
    check(impulse_sidecar_open_npy(npy_path.c_str(), snap, &npy_open, &sc_npy) == IMPULSE_VM_OK,
          "open exported f32 npy");
    check(impulse_sidecar_dtype(sc_npy) == IMPULSE_SIDECAR_F32, "npy dtype f32");
    check(impulse_sidecar_count(sc_npy) == N, "npy count N");
    const auto* roundtrip = static_cast<const float*>(impulse_sidecar_data(sc_npy));
    check(std::fabs(roundtrip[0] - 71.5f) < 1e-6f, "npy roundtrip[0]");
    check(std::isnan(roundtrip[7]), "npy roundtrip[7] is quiet NaN");

    // Concurrent multi-threaded read-only sharing of one mmap sidecar (TSan check)
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            std::vector<uint8_t> tsb;
            impulse_vm_workspace_t* tws = nullptr;
            impulse_vm_ictx_v2_t td{};
            impulse_vm_param_binding_t tb{};
            if (impulse_sidecar_as_binding(sc_mmap, 0, &tb) != IMPULSE_VM_OK) { failures.fetch_add(1); return; }
            run_with_vec_binding(tb, tsb, tws, td);
            if (td.logical_hash != d_f64.logical_hash) failures.fetch_add(1);
        });
    }
    for (auto& th : threads) th.join();
    check(failures.load() == 0, "concurrent read-only sidecar sharing");

    impulse_sidecar_close(sc_npy);
    impulse_sidecar_close(sc_read);
    impulse_sidecar_close(sc_mmap);
}

static void test_frontier_walk_by_walk_roundtrip(const std::string& dir, impulse_snapshot_t* snap) {
    // Walk 1: seed {0, 10, 62} -> 1-hop NEXT -> {1, 11, 63}
    const char* walk_src = R"(
        (query
          (param $seed (frontier "Cell"))
          (let ([next (walk :out "NEXT" $seed)])
            (collect :frontier-ids "next_ids" next)))
    )";
    auto compiled = impulse::compiler::ImpScmCompiler::compile(walk_src, snap, true);
    impulse_vm_memory_plan_t plan{};
    check(impulse_vm_plan_memory(compiled.impb_bytes.data(), compiled.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK,
          "plan walk");
    size_t scratch_sz = plan.guaranteed_scratch_bytes + 65536u;

    std::vector<uint8_t> sb1;
    impulse_vm_workspace_t* ws1 = nullptr;
    check(impulse_workspace_init(alloc_aligned_128(sb1, scratch_sz), scratch_sz, &ws1) == IMPULSE_VM_OK, "ws1 init");

    std::vector<uint64_t> seed1 = {0, 10, 62};
    impulse_vm_param_binding_t b1{};
    b1.param_id = 0;
    b1.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
    b1.domain_id = 0;
    b1.count = static_cast<uint32_t>(seed1.size());
    b1.data_ptr = seed1.data();
    impulse_vm_params_t p1{};
    p1.gas_limit = 100000ULL;
    p1.bindings = &b1;
    p1.binding_count = 1;
    check(impulse_vm_execute(compiled.impb_bytes.data(), compiled.impb_bytes.size(), snap, &p1, ws1, nullptr, 0, nullptr) == IMPULSE_VM_OK,
          "walk 1 execute");

    // Export frontier register F1 (result of walk) as dense .bits AND sparse .npy (<u4)
    std::string bits_path = dir + "/walk1.bits";
    std::string ids_npy_path = dir + "/walk1_ids.npy";
    impulse_sidecar_export_opts_t exp_bits{};
    exp_bits.struct_size = sizeof(exp_bits);
    exp_bits.format = IMPULSE_SIDECAR_FMT_RAW;
    exp_bits.target_dtype = IMPULSE_SIDECAR_FRONTIER_BITSET;
    exp_bits.flags = IMPULSE_SIDECAR_EXPORT_ATOMIC;
    check(impulse_vm_export_frontier(ws1, 1, bits_path.c_str(), &exp_bits) == IMPULSE_VM_OK, "export frontier .bits");

    impulse_sidecar_export_opts_t exp_u32{};
    exp_u32.struct_size = sizeof(exp_u32);
    exp_u32.format = IMPULSE_SIDECAR_FMT_NPY;
    exp_u32.target_dtype = IMPULSE_SIDECAR_FRONTIER_U32;
    check(impulse_vm_export_frontier(ws1, 1, ids_npy_path.c_str(), &exp_u32) == IMPULSE_VM_OK, "export frontier u32 .npy");

    // Re-import walk1.bits into Walk 2 -> expects {2, 12, 64}!
    impulse_sidecar_open_opts_t open_bits{};
    open_bits.struct_size = sizeof(open_bits);
    open_bits.io_mode = IMPULSE_SIDECAR_IO_MMAP;
    open_bits.domain_id = 0;
    impulse_sidecar_t* sc_bits = nullptr;
    check(impulse_sidecar_open_raw(bits_path.c_str(), IMPULSE_SIDECAR_FRONTIER_BITSET, snap, &open_bits, &sc_bits) == IMPULSE_VM_OK,
          "open walk1.bits");

    std::vector<uint8_t> sb2;
    impulse_vm_workspace_t* ws2 = nullptr;
    check(impulse_workspace_init(alloc_aligned_128(sb2, scratch_sz), scratch_sz, &ws2) == IMPULSE_VM_OK, "ws2 init");
    impulse_vm_param_binding_t b2{};
    check(impulse_sidecar_as_binding(sc_bits, 0, &b2) == IMPULSE_VM_OK, "bind walk1.bits");
    check(b2.kind == IMPULSE_VM_PARAM_FRONTIER_BITSET, "binding kind FRONTIER_BITSET");
    impulse_vm_params_t p2{};
    p2.gas_limit = 100000ULL;
    p2.bindings = &b2;
    p2.binding_count = 1;
    check(impulse_vm_execute(compiled.impb_bytes.data(), compiled.impb_bytes.size(), snap, &p2, ws2, nullptr, 0, nullptr) == IMPULSE_VM_OK,
          "walk 2 execute from bitset");

    impulse_vm_output_view_t ov2{};
    check(impulse_vm_get_output(ws2, 0, &ov2) == 1, "walk 2 output");
    check(ov2.length == 3u, "walk 2 cardinality == 3");
    check(ov2.i64_data[0] == 2 && ov2.i64_data[1] == 12 && ov2.i64_data[2] == 64, "walk 2 reached {2, 12, 64}");

    // Also verify sparse u32 .npy re-import
    impulse_sidecar_t* sc_u32 = nullptr;
    check(impulse_sidecar_open_npy(ids_npy_path.c_str(), snap, &open_bits, &sc_u32) == IMPULSE_VM_OK, "open walk1_ids.npy");
    check(impulse_sidecar_count(sc_u32) == 3u, "walk1_ids count == 3");

    impulse_sidecar_close(sc_u32);
    impulse_sidecar_close(sc_bits);
}

static void test_negative_and_hardening(const std::string& dir, impulse_snapshot_t* snap) {
    impulse_sidecar_t* sc = nullptr;
    impulse_sidecar_open_opts_t opts{};
    opts.struct_size = sizeof(opts);
    opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
    opts.domain_id = 0;

    // 1. Missing file -> IMPULSE_VM_ERR_IO
    check(impulse_sidecar_open_raw((dir + "/nonexistent.f32").c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_ERR_IO,
          "missing file -> ERR_IO");

    // 2. Truncated raw file (64 floats instead of 65) -> IMPULSE_VM_ERR_OUT_OF_BOUNDS
    std::vector<float> trunc_f32(64, 1.0f);
    std::string trunc_path = dir + "/trunc.f32";
    write_bytes(trunc_path, trunc_f32.data(), trunc_f32.size() * sizeof(float));
    check(impulse_sidecar_open_raw(trunc_path.c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "truncated raw -> OUT_OF_BOUNDS");

    // 3. Unknown domain_id -> IMPULSE_VM_ERR_DOMAIN_MISMATCH
    opts.domain_id = 99;
    check(impulse_sidecar_open_raw(trunc_path.c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_ERR_DOMAIN_MISMATCH,
          "unknown domain_id -> DOMAIN_MISMATCH");
    opts.domain_id = 0;

    // 4. NAN_REJECT rejects NaN at open time -> IMPULSE_VM_ERR_INVALID_OPERAND
    std::vector<float> nan_f32(65, 1.0f);
    nan_f32[3] = std::numeric_limits<float>::quiet_NaN();
    std::string nan_path = dir + "/nan.f32";
    write_bytes(nan_path, nan_f32.data(), nan_f32.size() * sizeof(float));
    opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
    check(impulse_sidecar_open_raw(nan_path.c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
          "NAN_REJECT -> INVALID_OPERAND");
    opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;

    // 5. Non-zero tail padding bit in FRONTIER_BITSET (domain_card = 65 -> bit 65 is illegal!)
    uint64_t bad_bits[2] = {1ULL, 0x2ULL}; // bit 65 set!
    std::string bad_bits_path = dir + "/bad_tail.bits";
    write_bytes(bad_bits_path, bad_bits, sizeof(bad_bits));
    check(impulse_sidecar_open_raw(bad_bits_path.c_str(), IMPULSE_SIDECAR_FRONTIER_BITSET, snap, &opts, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "non-zero tail bit -> OUT_OF_BOUNDS");

    // 6. OOB sparse frontier ID
    uint64_t oob_ids[2] = {0ULL, 65ULL};
    std::string oob_path = dir + "/oob.u64";
    write_bytes(oob_path, oob_ids, sizeof(oob_ids));
    check(impulse_sidecar_open_raw(oob_path.c_str(), IMPULSE_SIDECAR_FRONTIER_U64, snap, &opts, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "OOB sparse ID -> OUT_OF_BOUNDS");

    // 7. Bad .npy magic
    std::string bad_magic = dir + "/bad_magic.npy";
    write_bytes(bad_magic, "NOTANPYFILE12345", 16);
    check(impulse_sidecar_open_npy(bad_magic.c_str(), snap, &opts, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
          "bad npy magic -> INVALID_OPERAND");

    // 8. Big-endian .npy (>f4) -> IMPULSE_VM_ERR_TYPE_MISMATCH
    auto make_npy = [&](const std::string& dict, const void* payload, size_t plen, const std::string& outp) {
        std::vector<uint8_t> raw;
        raw.push_back(0x93u);
        for (char c : std::string("NUMPY")) raw.push_back(static_cast<uint8_t>(c));
        raw.push_back(1u);
        raw.push_back(0u);
        uint16_t hl = static_cast<uint16_t>(dict.size());
        raw.push_back(static_cast<uint8_t>(hl & 0xFFu));
        raw.push_back(static_cast<uint8_t>((hl >> 8u) & 0xFFu));
        for (char c : dict) raw.push_back(static_cast<uint8_t>(c));
        const auto* p = static_cast<const uint8_t*>(payload);
        raw.insert(raw.end(), p, p + plen);
        write_bytes(outp, raw.data(), raw.size());
    };

    std::vector<float> f65(65, 2.5f);
    std::string be_path = dir + "/be.npy";
    make_npy("{'descr': '>f4', 'fortran_order': False, 'shape': (65,), }\n", f65.data(), f65.size() * 4, be_path);
    check(impulse_sidecar_open_npy(be_path.c_str(), snap, &opts, &sc) == IMPULSE_VM_ERR_TYPE_MISMATCH,
          "big-endian npy -> TYPE_MISMATCH");

    // 9. 2-D .npy shape -> IMPULSE_VM_ERR_INVALID_OPERAND
    std::string d2_path = dir + "/d2.npy";
    make_npy("{'descr': '<f4', 'fortran_order': False, 'shape': (5, 13), }\n", f65.data(), f65.size() * 4, d2_path);
    check(impulse_sidecar_open_npy(d2_path.c_str(), snap, &opts, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
          "2D npy -> INVALID_OPERAND");

    // 10. Unaligned .npy payload (data_offset % 8 != 0) succeeds via aligned fallback
    std::vector<double> d65(65, 3.25);
    std::string unaligned_path = dir + "/unaligned.npy";
    // 10 + 57 = 67 (not divisible by 8)
    std::string udict = "{'descr': '<f8', 'fortran_order': False, 'shape': (65,)}\n";
    make_npy(udict, d65.data(), d65.size() * 8, unaligned_path);
    check(impulse_sidecar_open_npy(unaligned_path.c_str(), snap, &opts, &sc) == IMPULSE_VM_OK,
          "unaligned npy -> OK via aligned fallback");
    check((reinterpret_cast<uintptr_t>(impulse_sidecar_data(sc)) & 7u) == 0u, "unaligned npy fallback is 8B-aligned");
    check(static_cast<const double*>(impulse_sidecar_data(sc))[64] == 3.25, "unaligned npy value intact");
    impulse_sidecar_close(sc);
}

int main() {
    std::string dir = make_temp_dir();
    impulse_snapshot_t* snap = build_test_snapshot(dir, 65);

    test_f32_mmap_vs_f64_parity_and_impscm(dir, snap);
    test_frontier_walk_by_walk_roundtrip(dir, snap);
    test_negative_and_hardening(dir, snap);

    impulse_snapshot_close(snap);
    fs::remove_all(dir);
    std::cout << "test_sidecar: ALL PASSED\n";
    return 0;
}
