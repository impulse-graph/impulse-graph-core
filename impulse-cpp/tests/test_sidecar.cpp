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

static std::vector<uint8_t> make_npy_bytes(const std::string& descr, size_t count, const void* payload, size_t plen) {
    std::string dict = "{'descr': '" + descr + "', 'fortran_order': False, 'shape': (" + std::to_string(count) + ",), }\n";
    // Pad header so 10 + header_len is 64-byte aligned
    size_t raw_h = 10u + dict.size();
    size_t pad = (64u - (raw_h % 64u)) % 64u;
    if (pad > 0) {
        dict.pop_back(); // remove '\n'
        dict.append(pad, ' ');
        dict.push_back('\n');
    }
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
    return raw;
}

static void test_all_dtypes_size_nullability_matrix(const std::string& dir, impulse_snapshot_t* snap) {
    constexpr uint32_t N = 65; // domain "Cell" cardinality
    constexpr uint32_t sizes[3] = {N - 1u, N, N + 1u}; // <, =, > domain

    struct DtypeSpec {
        impulse_sidecar_dtype_t dtype;
        uint32_t vm_param_kind;
        const char* impscm_type;
        const char* npy_descr;
        const char* ext;
        bool is_float;
        const char* add_lit;
    };

    const DtypeSpec specs[] = {
        {IMPULSE_SIDECAR_F32, IMPULSE_VM_PARAM_VEC_F32, "f32", "<f4", "f32", true,  "2.5"},
        {IMPULSE_SIDECAR_F64, IMPULSE_VM_PARAM_VEC_F64, "f64", "<f8", "f64", true,  "2.5"},
        {IMPULSE_SIDECAR_I64, IMPULSE_VM_PARAM_VEC_I64, "i64", "<i8", "i64", false, "10"},
        {IMPULSE_SIDECAR_U64, IMPULSE_VM_PARAM_VEC_U64, "u64", "<u8", "u64", false, "10"},
    };

    // Valid bits for N=65: 2 words (16 bytes), mark index 7 and 64 as NULL (bit = 0)
    uint64_t valid_65[2] = {~0ULL, 1ULL};
    valid_65[0] &= ~(1ULL << 7);
    valid_65[1] &= ~1ULL; // bit 64 = 0
    std::string vb_65_path = dir + "/valid_65.bits";
    write_bytes(vb_65_path, valid_65, sizeof(valid_65));

    // Wrong-size valid bits: 1 word (too small) and 3 words (too large)
    uint64_t valid_1w[1] = {~0ULL};
    uint64_t valid_3w[3] = {~0ULL, 1ULL, 0ULL};
    std::string vb_1w_path = dir + "/valid_1w.bits";
    std::string vb_3w_path = dir + "/valid_3w.bits";
    write_bytes(vb_1w_path, valid_1w, sizeof(valid_1w));
    write_bytes(vb_3w_path, valid_3w, sizeof(valid_3w));

    for (const auto& sp : specs) {
        std::string src = std::string("(query (param $v (vec ") + sp.impscm_type +
                          " \"Cell\")) (let ([out (+ $v " + sp.add_lit +
                          ")] [sum (reduce :sum $v)]) (collect :vec \"out\" out) (collect :scalar \"sum\" sum) (collect :vec \"raw\" $v)))";
        auto compiled = impulse::compiler::ImpScmCompiler::compile(src, snap, true);
        check(!compiled.impb_bytes.empty(), "compile matrix impscm");

        impulse_vm_memory_plan_t plan{};
        check(impulse_vm_plan_memory(compiled.impb_bytes.data(), compiled.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK,
              "plan matrix");
        size_t scratch_sz = plan.guaranteed_scratch_bytes + 65536u;

        auto exec_binding = [&](const impulse_vm_param_binding_t& b, impulse_vm_ictx_v2_t* out_d,
                                impulse_vm_workspace_t** out_ws, std::vector<uint8_t>& sb) -> impulse_vm_status_t {
            impulse_vm_workspace_t* ws = nullptr;
            check(impulse_workspace_init(alloc_aligned_128(sb, scratch_sz), scratch_sz, &ws) == IMPULSE_VM_OK, "ws init");
            impulse_vm_params_t params{};
            params.gas_limit = 1000000ULL;
            params.bindings = &b;
            params.binding_count = 1;
            impulse_vm_status_t st = impulse_vm_execute(compiled.impb_bytes.data(), compiled.impb_bytes.size(),
                                                        snap, &params, ws, nullptr, 0, nullptr);
            if (st == IMPULSE_VM_OK && out_d) *out_d = impulse_vm_compute_ictx_v2(ws);
            if (out_ws) *out_ws = ws;
            return st;
        };

        // 1. Size vs Domain (<, =, >) x Bound vs Unbound x Raw vs Npy
        for (uint32_t sz : sizes) {
            std::vector<uint8_t> payload;
            if (sp.dtype == IMPULSE_SIDECAR_F32) {
                std::vector<float> v(sz);
                for (uint32_t i = 0; i < sz; ++i) v[i] = 10.0f + static_cast<float>(i);
                payload.resize(sz * 4u);
                std::memcpy(payload.data(), v.data(), payload.size());
            } else if (sp.dtype == IMPULSE_SIDECAR_F64) {
                std::vector<double> v(sz);
                for (uint32_t i = 0; i < sz; ++i) v[i] = 10.0 + static_cast<double>(i);
                payload.resize(sz * 8u);
                std::memcpy(payload.data(), v.data(), payload.size());
            } else if (sp.dtype == IMPULSE_SIDECAR_I64) {
                std::vector<int64_t> v(sz);
                for (uint32_t i = 0; i < sz; ++i) v[i] = -50 + static_cast<int64_t>(i) * 3;
                payload.resize(sz * 8u);
                std::memcpy(payload.data(), v.data(), payload.size());
            } else {
                std::vector<uint64_t> v(sz);
                for (uint32_t i = 0; i < sz; ++i) v[i] = 100ULL + static_cast<uint64_t>(i) * 3ULL;
                payload.resize(sz * 8u);
                std::memcpy(payload.data(), v.data(), payload.size());
            }

            std::string raw_p = dir + "/mat_" + sp.ext + "_" + std::to_string(sz) + ".raw";
            std::string npy_p = dir + "/mat_" + sp.ext + "_" + std::to_string(sz) + ".npy";
            write_bytes(raw_p, payload.data(), payload.size());
            auto npy_b = make_npy_bytes(sp.npy_descr, sz, payload.data(), payload.size());
            write_bytes(npy_p, npy_b.data(), npy_b.size());

            // Bound (domain_id = 0): only sz == N succeeds
            for (uint32_t mode : {IMPULSE_SIDECAR_IO_MMAP, IMPULSE_SIDECAR_IO_READ}) {
                impulse_sidecar_open_opts_t opts{};
                opts.struct_size = sizeof(opts);
                opts.io_mode = mode;
                opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
                opts.domain_id = 0;

                impulse_sidecar_t* sc_r = nullptr;
                impulse_sidecar_t* sc_n = nullptr;
                impulse_vm_status_t st_r = impulse_sidecar_open_raw(raw_p.c_str(), sp.dtype, snap, &opts, &sc_r);
                impulse_vm_status_t st_n = impulse_sidecar_open_npy(npy_p.c_str(), snap, &opts, &sc_n);

                if (sz == N) {
                    check(st_r == IMPULSE_VM_OK && sc_r != nullptr, "bound sz==N raw OK");
                    check(st_n == IMPULSE_VM_OK && sc_n != nullptr, "bound sz==N npy OK");
                    check(impulse_sidecar_dtype(sc_r) == sp.dtype, "bound raw dtype");
                    check(impulse_sidecar_dtype(sc_n) == sp.dtype, "bound npy dtype");
                    check(impulse_sidecar_count(sc_r) == N, "bound raw count");
                    check(impulse_sidecar_count(sc_n) == N, "bound npy count");

                    // Direct binding parity
                    impulse_vm_param_binding_t b_dir{};
                    b_dir.param_id = 0;
                    b_dir.kind = sp.vm_param_kind;
                    b_dir.domain_id = 0;
                    b_dir.flags = IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND | IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
                    b_dir.count = N;
                    b_dir.data_ptr = payload.data();

                    impulse_vm_param_binding_t b_r{}, b_n{};
                    check(impulse_sidecar_as_binding(sc_r, 0, &b_r) == IMPULSE_VM_OK, "as_binding raw");
                    check(impulse_sidecar_as_binding(sc_n, 0, &b_n) == IMPULSE_VM_OK, "as_binding npy");

                    std::vector<uint8_t> sb_d, sb_r, sb_n;
                    impulse_vm_ictx_v2_t dd{}, dr{}, dn{};
                    check(exec_binding(b_dir, &dd, nullptr, sb_d) == IMPULSE_VM_OK, "exec direct");
                    check(exec_binding(b_r, &dr, nullptr, sb_r) == IMPULSE_VM_OK, "exec raw");
                    check(exec_binding(b_n, &dn, nullptr, sb_n) == IMPULSE_VM_OK, "exec npy");
                    check(dr.logical_hash == dd.logical_hash, "non-null raw vs direct ICTX v2 parity");
                    check(dn.logical_hash == dd.logical_hash, "non-null npy vs direct ICTX v2 parity");

                    impulse_sidecar_close(sc_r);
                    impulse_sidecar_close(sc_n);
                } else {
                    check(st_r == IMPULSE_VM_ERR_OUT_OF_BOUNDS, "bound sz!=N raw -> OUT_OF_BOUNDS");
                    check(st_n == IMPULSE_VM_ERR_OUT_OF_BOUNDS, "bound sz!=N npy -> OUT_OF_BOUNDS");
                }
            }

            // Unbound (domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND): all 3 sizes open cleanly
            {
                impulse_sidecar_open_opts_t uopts{};
                uopts.struct_size = sizeof(uopts);
                uopts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
                uopts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
                uopts.domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND;

                impulse_sidecar_t* sc_u = nullptr;
                check(impulse_sidecar_open_npy(npy_p.c_str(), snap, &uopts, &sc_u) == IMPULSE_VM_OK, "unbound open_npy OK");
                check(impulse_sidecar_count(sc_u) == sz, "unbound count == sz");

                impulse_vm_param_binding_t b_u{};
                check(impulse_sidecar_as_binding(sc_u, 0, &b_u) == IMPULSE_VM_OK, "unbound as_binding");
                std::vector<uint8_t> sb_u;
                impulse_vm_workspace_t* ws_u = nullptr;
                check(exec_binding(b_u, nullptr, &ws_u, sb_u) == IMPULSE_VM_OK, "unbound exec OK");
                impulse_vm_output_view_t ov_u{};
                check(impulse_vm_get_output(ws_u, 0, &ov_u) == 1, "unbound output 0");
                check(ov_u.length == sz, "unbound output length == sz");
                impulse_sidecar_close(sc_u);
            }
        }

        // 2. Nullability matrix for this dtype (at sz == N)
        std::vector<uint8_t> null_payload;
        if (sp.dtype == IMPULSE_SIDECAR_F32) {
            std::vector<float> v(N);
            for (uint32_t i = 0; i < N; ++i) v[i] = (i == 7) ? std::numeric_limits<float>::quiet_NaN() : (10.0f + static_cast<float>(i));
            null_payload.resize(N * 4u);
            std::memcpy(null_payload.data(), v.data(), null_payload.size());
        } else if (sp.dtype == IMPULSE_SIDECAR_F64) {
            std::vector<double> v(N);
            for (uint32_t i = 0; i < N; ++i) v[i] = (i == 7) ? std::numeric_limits<double>::quiet_NaN() : (10.0 + static_cast<double>(i));
            null_payload.resize(N * 8u);
            std::memcpy(null_payload.data(), v.data(), null_payload.size());
        } else if (sp.dtype == IMPULSE_SIDECAR_I64) {
            std::vector<int64_t> v(N);
            for (uint32_t i = 0; i < N; ++i) v[i] = (i == 7 || i == 64) ? -1LL : static_cast<int64_t>(i + 1);
            null_payload.resize(N * 8u);
            std::memcpy(null_payload.data(), v.data(), null_payload.size());
        } else {
            std::vector<uint64_t> v(N);
            for (uint32_t i = 0; i < N; ++i) v[i] = (i == 7 || i == 64) ? 0ULL : static_cast<uint64_t>(i + 1);
            null_payload.resize(N * 8u);
            std::memcpy(null_payload.data(), v.data(), null_payload.size());
        }

        std::string np_raw = dir + "/null_" + sp.ext + ".raw";
        std::string np_npy = dir + "/null_" + sp.ext + ".npy";
        write_bytes(np_raw, null_payload.data(), null_payload.size());
        auto np_npy_b = make_npy_bytes(sp.npy_descr, N, null_payload.data(), null_payload.size());
        write_bytes(np_npy, np_npy_b.data(), np_npy_b.size());

        if (sp.is_float) {
            // NaN under NAN_REJECT -> ERR_INVALID_OPERAND (raw & npy, mmap & read)
            for (uint32_t mode : {IMPULSE_SIDECAR_IO_MMAP, IMPULSE_SIDECAR_IO_READ}) {
                impulse_sidecar_open_opts_t ropts{};
                ropts.struct_size = sizeof(ropts);
                ropts.io_mode = mode;
                ropts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
                ropts.domain_id = 0;
                impulse_sidecar_t* sc_bad = nullptr;
                check(impulse_sidecar_open_raw(np_raw.c_str(), sp.dtype, snap, &ropts, &sc_bad) == IMPULSE_VM_ERR_INVALID_OPERAND,
                      "float NaN NAN_REJECT raw");
                check(impulse_sidecar_open_npy(np_npy.c_str(), snap, &ropts, &sc_bad) == IMPULSE_VM_ERR_INVALID_OPERAND,
                      "float NaN NAN_REJECT npy");
            }
            // NaN under NAN_AS_NULL + paired valid_bits_path (idx 7 = NaN, idx 64 = valid_bits=0)
            impulse_sidecar_open_opts_t vopts{};
            vopts.struct_size = sizeof(vopts);
            vopts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
            vopts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
            vopts.domain_id = 0;
            vopts.valid_bits_path = vb_65_path.c_str();
            impulse_sidecar_t* sc_nv = nullptr;
            check(impulse_sidecar_open_npy(np_npy.c_str(), snap, &vopts, &sc_nv) == IMPULSE_VM_OK, "float NaN + valid_bits OK");

            impulse_vm_param_binding_t b_nv{};
            check(impulse_sidecar_as_binding(sc_nv, 0, &b_nv) == IMPULSE_VM_OK, "float NaN + valid_bits bind");
            std::vector<uint8_t> sb_nv;
            impulse_vm_workspace_t* ws_nv = nullptr;
            check(exec_binding(b_nv, nullptr, &ws_nv, sb_nv) == IMPULSE_VM_OK, "float NaN + valid_bits exec");
            impulse_vm_output_view_t ov_nv{};
            check(impulse_vm_get_output(ws_nv, 0, &ov_nv) == 1, "float NaN + valid_bits output");
            check(ov_nv.valid_bits != nullptr, "float output has valid_bits");
            check(((ov_nv.valid_bits[0] >> 7) & 1ULL) == 0ULL, "idx 7 is NULL (NaN)");
            check(((ov_nv.valid_bits[1] >> 0) & 1ULL) == 0ULL, "idx 64 is NULL (valid_bits)");
            check(((ov_nv.valid_bits[0] >> 0) & 1ULL) == 1ULL, "idx 0 is valid");
            impulse_sidecar_close(sc_nv);
        } else {
            // I64 / U64 with paired valid_bits_path -> NULLs at idx 7 & 64
            for (uint32_t mode : {IMPULSE_SIDECAR_IO_MMAP, IMPULSE_SIDECAR_IO_READ}) {
                impulse_sidecar_open_opts_t vopts{};
                vopts.struct_size = sizeof(vopts);
                vopts.io_mode = mode;
                vopts.domain_id = 0;
                vopts.valid_bits_path = vb_65_path.c_str();

                impulse_sidecar_t* sc_iv = nullptr;
                check(impulse_sidecar_open_npy(np_npy.c_str(), snap, &vopts, &sc_iv) == IMPULSE_VM_OK, "int + valid_bits npy OK");
                impulse_vm_param_binding_t b_iv{};
                check(impulse_sidecar_as_binding(sc_iv, 0, &b_iv) == IMPULSE_VM_OK, "int + valid_bits bind");
                std::vector<uint8_t> sb_iv;
                impulse_vm_workspace_t* ws_iv = nullptr;
                impulse_vm_ictx_v2_t d_iv{};
                check(exec_binding(b_iv, &d_iv, &ws_iv, sb_iv) == IMPULSE_VM_OK, "int + valid_bits exec");

                // Parity against direct binding with valid_bits
                impulse_vm_param_binding_t b_dir{};
                b_dir.param_id = 0;
                b_dir.kind = sp.vm_param_kind;
                b_dir.domain_id = 0;
                b_dir.flags = IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND | IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY;
                b_dir.count = N;
                b_dir.data_ptr = null_payload.data();
                b_dir.valid_bits = valid_65;
                std::vector<uint8_t> sb_d;
                impulse_vm_ictx_v2_t d_dir{};
                check(exec_binding(b_dir, &d_dir, nullptr, sb_d) == IMPULSE_VM_OK, "int direct + valid_bits exec");
                check(d_iv.logical_hash == d_dir.logical_hash, "int nullable sidecar vs direct ICTX v2 parity");

                impulse_vm_output_view_t ov_iv{};
                check(impulse_vm_get_output(ws_iv, 0, &ov_iv) == 1, "int nullable output");
                check(ov_iv.valid_bits != nullptr, "int nullable output valid_bits");
                check(((ov_iv.valid_bits[0] >> 7) & 1ULL) == 0ULL, "int idx 7 is NULL");
                check(((ov_iv.valid_bits[1] >> 0) & 1ULL) == 0ULL, "int idx 64 is NULL");

                // Export I64/U64 passthrough (slot 2): STRICT_NO_NULLS fails without valid_bits_path; sentinel succeeds; valid_bits_path succeeds
                if (mode == IMPULSE_SIDECAR_IO_MMAP) {
                    std::string exp_strict = dir + "/exp_strict_" + sp.ext + ".npy";
                    impulse_sidecar_export_opts_t eo_strict{};
                    eo_strict.struct_size = sizeof(eo_strict);
                    eo_strict.format = IMPULSE_SIDECAR_FMT_NPY;
                    eo_strict.target_dtype = IMPULSE_SIDECAR_DTYPE_AUTO;
                    eo_strict.flags = IMPULSE_SIDECAR_EXPORT_STRICT_NO_NULLS;
                    check(impulse_vm_export_output_vec(ws_iv, 2, exp_strict.c_str(), &eo_strict) == IMPULSE_VM_ERR_INVALID_OPERAND,
                          "STRICT_NO_NULLS fails on nullable int");

                    std::string exp_sent = dir + "/exp_sent_" + sp.ext + ".npy";
                    impulse_sidecar_export_opts_t eo_sent{};
                    eo_sent.struct_size = sizeof(eo_sent);
                    eo_sent.format = IMPULSE_SIDECAR_FMT_NPY;
                    eo_sent.target_dtype = IMPULSE_SIDECAR_DTYPE_AUTO;
                    eo_sent.int_null_sentinel = -9999LL;
                    check(impulse_vm_export_output_vec(ws_iv, 2, exp_sent.c_str(), &eo_sent) == IMPULSE_VM_OK,
                          "sentinel export OK");

                    // Verify sentinel value at index 7 & 64
                    impulse_sidecar_open_opts_t sent_open{};
                    sent_open.struct_size = sizeof(sent_open);
                    sent_open.io_mode = IMPULSE_SIDECAR_IO_MMAP;
                    sent_open.domain_id = 0;
                    impulse_sidecar_t* sc_sent = nullptr;
                    check(impulse_sidecar_open_npy(exp_sent.c_str(), snap, &sent_open, &sc_sent) == IMPULSE_VM_OK,
                          "reopen sentinel npy OK");
                    const auto* sent_i64 = static_cast<const int64_t*>(impulse_sidecar_data(sc_sent));
                    check(sent_i64[7] == -9999LL && sent_i64[64] == -9999LL && sent_i64[0] != -9999LL,
                          "sentinel values at NULL indices");
                    impulse_sidecar_close(sc_sent);

                    std::string exp_vb_npy = dir + "/exp_vb_" + sp.ext + ".npy";
                    std::string exp_vb_bits = dir + "/exp_vb_" + sp.ext + ".valid.bits";
                    impulse_sidecar_export_opts_t eo_vb{};
                    eo_vb.struct_size = sizeof(eo_vb);
                    eo_vb.format = IMPULSE_SIDECAR_FMT_NPY;
                    eo_vb.target_dtype = IMPULSE_SIDECAR_DTYPE_AUTO;
                    eo_vb.valid_bits_path = exp_vb_bits.c_str();
                    check(impulse_vm_export_output_vec(ws_iv, 2, exp_vb_npy.c_str(), &eo_vb) == IMPULSE_VM_OK,
                          "valid_bits_path export OK");

                    impulse_sidecar_open_opts_t re_opts{};
                    re_opts.struct_size = sizeof(re_opts);
                    re_opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
                    re_opts.domain_id = 0;
                    re_opts.valid_bits_path = exp_vb_bits.c_str();
                    impulse_sidecar_t* sc_re = nullptr;
                    check(impulse_sidecar_open_npy(exp_vb_npy.c_str(), snap, &re_opts, &sc_re) == IMPULSE_VM_OK,
                          "reopen exported int + valid_bits OK");
                    impulse_sidecar_close(sc_re);
                }

                impulse_sidecar_close(sc_iv);
            }
        }

        // Wrong-size valid_bits (< and >) -> OUT_OF_BOUNDS
        for (const auto& bad_vb : {vb_1w_path, vb_3w_path}) {
            impulse_sidecar_open_opts_t bopts{};
            bopts.struct_size = sizeof(bopts);
            bopts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
            bopts.domain_id = 0;
            bopts.valid_bits_path = bad_vb.c_str();
            impulse_sidecar_t* sc_bad_vb = nullptr;
            check(impulse_sidecar_open_raw(np_raw.c_str(), sp.dtype, snap, &bopts, &sc_bad_vb) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
                  "wrong-size valid_bits -> OUT_OF_BOUNDS");
        }
    }
}

static void test_frontier_size_matrix(const std::string& dir, impulse_snapshot_t* snap) {
    // Domain N = 65 -> BITSET requires exactly 2 words (16 bytes)
    impulse_sidecar_open_opts_t opts{};
    opts.struct_size = sizeof(opts);
    opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
    opts.domain_id = 0;
    impulse_sidecar_t* sc = nullptr;

    uint64_t b1[1] = {1ULL};
    uint64_t b2[2] = {1ULL, 1ULL};
    uint64_t b3[3] = {1ULL, 1ULL, 0ULL};
    write_bytes(dir + "/f_1w.bits", b1, sizeof(b1));
    write_bytes(dir + "/f_2w.bits", b2, sizeof(b2));
    write_bytes(dir + "/f_3w.bits", b3, sizeof(b3));

    check(impulse_sidecar_open_raw((dir + "/f_1w.bits").c_str(), IMPULSE_SIDECAR_FRONTIER_BITSET, snap, &opts, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "bitset < domain words -> OUT_OF_BOUNDS");
    check(impulse_sidecar_open_raw((dir + "/f_2w.bits").c_str(), IMPULSE_SIDECAR_FRONTIER_BITSET, snap, &opts, &sc) == IMPULSE_VM_OK,
          "bitset == domain words -> OK");
    impulse_sidecar_close(sc);
    check(impulse_sidecar_open_raw((dir + "/f_3w.bits").c_str(), IMPULSE_SIDECAR_FRONTIER_BITSET, snap, &opts, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "bitset > domain words -> OUT_OF_BOUNDS");

    // Sparse FRONTIER_U32 & FRONTIER_U64: count < N (3), count == N (65), count > N (66, all valid IDs)
    for (uint32_t cnt : {3u, 65u, 66u}) {
        std::vector<uint32_t> u32_ids(cnt);
        std::vector<uint64_t> u64_ids(cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            u32_ids[i] = i % 65u;
            u64_ids[i] = i % 65u;
        }
        std::string p32 = dir + "/fu32_" + std::to_string(cnt) + ".raw";
        std::string p64 = dir + "/fu64_" + std::to_string(cnt) + ".raw";
        write_bytes(p32, u32_ids.data(), u32_ids.size() * 4u);
        write_bytes(p64, u64_ids.data(), u64_ids.size() * 8u);
        check(impulse_sidecar_open_raw(p32.c_str(), IMPULSE_SIDECAR_FRONTIER_U32, snap, &opts, &sc) == IMPULSE_VM_OK,
              "sparse u32 count <,=,> N -> OK");
        check(impulse_sidecar_count(sc) == cnt, "sparse u32 count");
        impulse_sidecar_close(sc);
        check(impulse_sidecar_open_raw(p64.c_str(), IMPULSE_SIDECAR_FRONTIER_U64, snap, &opts, &sc) == IMPULSE_VM_OK,
              "sparse u64 count <,=,> N -> OK");
        check(impulse_sidecar_count(sc) == cnt, "sparse u64 count");
        impulse_sidecar_close(sc);
    }
}

static void test_edge_cases_all_null_zero_null_endian_mmap_coercion(const std::string& dir, impulse_snapshot_t* snap) {
    constexpr uint32_t N = 65;

    // 1. All-null and Zero-null across f32, f64, i64, u64
    uint64_t all_zero_vb[2] = {0ULL, 0ULL};
    uint64_t all_one_vb[2]  = {~0ULL, 1ULL};
    std::string vb_all_null = dir + "/vb_all_null.bits";
    std::string vb_zero_null = dir + "/vb_zero_null.bits";
    write_bytes(vb_all_null, all_zero_vb, sizeof(all_zero_vb));
    write_bytes(vb_zero_null, all_one_vb, sizeof(all_one_vb));

    // All-NaN f32 & f64 -> reduce :sum is NULL, (+ $v 1.0) has all valid_bits == 0
    {
        std::vector<float> nan_f32(N, std::numeric_limits<float>::quiet_NaN());
        std::string p = dir + "/all_nan.f32";
        write_bytes(p, nan_f32.data(), nan_f32.size() * sizeof(float));

        impulse_sidecar_open_opts_t opts{};
        opts.struct_size = sizeof(opts);
        opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
        opts.domain_id = 0;
        impulse_sidecar_t* sc = nullptr;
        check(impulse_sidecar_open_raw(p.c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_OK, "all-NaN f32 open");

        const char* src = R"((query (param $v (vec f32 "Cell")) (let ([s (reduce :sum $v)] [m (reduce :mean $v)] [o (+ $v 1.0)]) (collect :scalar "s" s) (collect :scalar "m" m) (collect :vec "o" o))))";
        auto comp = impulse::compiler::ImpScmCompiler::compile(src, snap, true);
        impulse_vm_memory_plan_t plan{};
        check(impulse_vm_plan_memory(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK, "plan");
        size_t ssz = plan.guaranteed_scratch_bytes + 65536u;
        std::vector<uint8_t> sb;
        impulse_vm_workspace_t* ws = nullptr;
        check(impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws) == IMPULSE_VM_OK, "ws");
        impulse_vm_param_binding_t b{};
        check(impulse_sidecar_as_binding(sc, 0, &b) == IMPULSE_VM_OK, "bind");
        impulse_vm_params_t params{}; params.gas_limit = 1000000ULL; params.bindings = &b; params.binding_count = 1;
        check(impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK, "exec all-nan");

        impulse_vm_output_view_t ov_s{}, ov_m{}, ov_o{};
        check(impulse_vm_get_output(ws, 0, &ov_s) == 1, "get scalar sum");
        check(ov_s.f64_data[0] == 0.0, "all-NaN reduce :sum is 0.0");
        check(impulse_vm_get_output(ws, 1, &ov_m) == 1, "get scalar mean");
        check(ov_m.valid_bits != nullptr && (ov_m.valid_bits[0] & 1ULL) == 0ULL, "all-NaN reduce :mean is NULL");
        check(impulse_vm_get_output(ws, 2, &ov_o) == 1, "get vec");
        check(ov_o.valid_bits != nullptr && ov_o.valid_bits[0] == 0ULL && (ov_o.valid_bits[1] & 1ULL) == 0ULL,
              "all-NaN output vec has all valid_bits == 0");
        impulse_sidecar_close(sc);
    }

    // All-null i64 via valid_bits -> reduce :sum is NULL, STRICT_NO_NULLS fails
    {
        std::vector<int64_t> vals(N, 42LL);
        std::string p = dir + "/all_null_i64.raw";
        write_bytes(p, vals.data(), vals.size() * sizeof(int64_t));

        impulse_sidecar_open_opts_t opts{};
        opts.struct_size = sizeof(opts);
        opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        opts.domain_id = 0;
        opts.valid_bits_path = vb_all_null.c_str();
        impulse_sidecar_t* sc = nullptr;
        check(impulse_sidecar_open_raw(p.c_str(), IMPULSE_SIDECAR_I64, snap, &opts, &sc) == IMPULSE_VM_OK, "all-null i64 open");

        const char* src = R"((query (param $v (vec i64 "Cell")) (let ([m (reduce :mean $v)]) (collect :scalar "m" m) (collect :vec "raw" $v))))";
        auto comp = impulse::compiler::ImpScmCompiler::compile(src, snap, true);
        impulse_vm_memory_plan_t plan{};
        check(impulse_vm_plan_memory(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK, "plan");
        size_t ssz = plan.guaranteed_scratch_bytes + 65536u;
        std::vector<uint8_t> sb;
        impulse_vm_workspace_t* ws = nullptr;
        check(impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws) == IMPULSE_VM_OK, "ws");
        impulse_vm_param_binding_t b{};
        check(impulse_sidecar_as_binding(sc, 0, &b) == IMPULSE_VM_OK, "bind");
        impulse_vm_params_t params{}; params.gas_limit = 1000000ULL; params.bindings = &b; params.binding_count = 1;
        check(impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK, "exec all-null i64");

        impulse_vm_output_view_t ov_s{};
        check(impulse_vm_get_output(ws, 0, &ov_s) == 1, "get scalar");
        check(ov_s.valid_bits != nullptr && (ov_s.valid_bits[0] & 1ULL) == 0ULL, "all-null i64 reduce :mean is NULL");

        // Zero-null via vb_zero_null -> STRICT_NO_NULLS succeeds
        impulse_sidecar_close(sc);
        opts.valid_bits_path = vb_zero_null.c_str();
        check(impulse_sidecar_open_raw(p.c_str(), IMPULSE_SIDECAR_I64, snap, &opts, &sc) == IMPULSE_VM_OK, "zero-null i64 open");
        check(impulse_sidecar_as_binding(sc, 0, &b) == IMPULSE_VM_OK, "bind zero-null");
        check(impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK, "exec zero-null i64");
        impulse_sidecar_export_opts_t eo{};
        eo.struct_size = sizeof(eo);
        eo.format = IMPULSE_SIDECAR_FMT_NPY;
        eo.target_dtype = IMPULSE_SIDECAR_I64;
        eo.flags = IMPULSE_SIDECAR_EXPORT_STRICT_NO_NULLS;
        check(impulse_vm_export_output_vec(ws, 1, (dir + "/zero_null_ok.npy").c_str(), &eo) == IMPULSE_VM_OK,
              "STRICT_NO_NULLS succeeds on zero-null i64");
        impulse_sidecar_close(sc);
    }

    // 2. Endian correctness: explicit LE byte patterns + big-endian .npy rejection for all dtypes
    {
        // LE bytes for 1.0f = 00 00 80 3F, -2.0f = 00 00 00 C0
        std::vector<uint8_t> le_f32(N * 4u, 0u);
        le_f32[2] = 0x80u; le_f32[3] = 0x3Fu; // [0] = 1.0f
        le_f32[6] = 0x00u; le_f32[7] = 0xC0u; // [1] = -2.0f
        std::string le_f32_p = dir + "/le_bytes.f32";
        write_bytes(le_f32_p, le_f32.data(), le_f32.size());

        impulse_sidecar_open_opts_t opts{};
        opts.struct_size = sizeof(opts);
        opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        opts.domain_id = 0;
        impulse_sidecar_t* sc = nullptr;
        check(impulse_sidecar_open_raw(le_f32_p.c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_OK, "le f32 open");
        const auto* fp = static_cast<const float*>(impulse_sidecar_data(sc));
        check(fp[0] == 1.0f && fp[1] == -2.0f, "explicit LE f32 byte order");
        impulse_sidecar_close(sc);

        // Large U64 > INT64_MAX (0x8000000000000005ULL) in explicit LE bytes
        std::vector<uint8_t> le_u64(N * 8u, 0u);
        le_u64[0] = 0x05u; le_u64[7] = 0x80u; // 0x8000000000000005ULL
        std::string le_u64_p = dir + "/le_bytes.u64";
        write_bytes(le_u64_p, le_u64.data(), le_u64.size());
        check(impulse_sidecar_open_raw(le_u64_p.c_str(), IMPULSE_SIDECAR_U64, snap, &opts, &sc) == IMPULSE_VM_OK, "le u64 open");
        const auto* up = static_cast<const uint64_t*>(impulse_sidecar_data(sc));
        check(up[0] == 0x8000000000000005ULL, "explicit LE u64 > INT64_MAX");
        impulse_sidecar_close(sc);

        // Big-endian .npy rejection for >f4, >f8, >i8, >u8, >u4
        std::vector<uint8_t> dummy65_4(N * 4u, 0u);
        std::vector<uint8_t> dummy65_8(N * 8u, 0u);
        for (const char* be_d : {">f4", ">u4"}) {
            auto nb = make_npy_bytes(be_d, N, dummy65_4.data(), dummy65_4.size());
            std::string bp = dir + "/be_" + std::string(be_d + 1) + ".npy";
            write_bytes(bp, nb.data(), nb.size());
            check(impulse_sidecar_open_npy(bp.c_str(), snap, &opts, &sc) == IMPULSE_VM_ERR_TYPE_MISMATCH,
                  "big-endian 4B npy rejected");
        }
        for (const char* be_d : {">f8", ">i8", ">u8"}) {
            auto nb = make_npy_bytes(be_d, N, dummy65_8.data(), dummy65_8.size());
            std::string bp = dir + "/be_" + std::string(be_d + 1) + ".npy";
            write_bytes(bp, nb.data(), nb.size());
            check(impulse_sidecar_open_npy(bp.c_str(), snap, &opts, &sc) == IMPULSE_VM_ERR_TYPE_MISMATCH,
                  "big-endian 8B npy rejected");
        }
    }

    // 3. Correct mmap vs IO_READ FD-close contract:
    //    Open with IO_READ, delete the file on disk immediately, verify sidecar data & execution still succeed!
    {
        std::vector<double> d65(N, 3.5);
        std::string transient = dir + "/transient_read.f64";
        write_bytes(transient, d65.data(), d65.size() * sizeof(double));

        impulse_sidecar_open_opts_t ropts{};
        ropts.struct_size = sizeof(ropts);
        ropts.io_mode = IMPULSE_SIDECAR_IO_READ;
        ropts.domain_id = 0;
        impulse_sidecar_t* sc_read = nullptr;
        check(impulse_sidecar_open_raw(transient.c_str(), IMPULSE_SIDECAR_F64, snap, &ropts, &sc_read) == IMPULSE_VM_OK,
              "IO_READ open transient");
        fs::remove(transient); // Delete file immediately!
        check(static_cast<const double*>(impulse_sidecar_data(sc_read))[64] == 3.5,
              "IO_READ data survives file deletion (private buffer + closed FD)");
        impulse_sidecar_close(sc_read);
    }

    // 4. Type coercion matrix:
    //    - f32 sidecar -> (vec f64 "Cell") OK (widens f32 -> f64)
    //    - f64 sidecar -> (vec f32 "Cell") OK (both map to kVecTagF64)
    //    - i64 sidecar -> (vec u64 "Cell") -> ERR_TYPE_MISMATCH
    //    - u64 sidecar -> (vec i64 "Cell") -> ERR_TYPE_MISMATCH
    //    - i64 sidecar -> (vec f64 "Cell") -> ERR_TYPE_MISMATCH
    {
        std::vector<float> vf32(N, 4.5f);
        std::vector<double> vf64(N, 4.5);
        std::vector<int64_t> vi64(N, 7LL);
        std::vector<uint64_t> vu64(N, 7ULL);
        write_bytes(dir + "/c.f32", vf32.data(), vf32.size() * 4u);
        write_bytes(dir + "/c.f64", vf64.data(), vf64.size() * 8u);
        write_bytes(dir + "/c.i64", vi64.data(), vi64.size() * 8u);
        write_bytes(dir + "/c.u64", vu64.data(), vu64.size() * 8u);

        impulse_sidecar_open_opts_t opts{};
        opts.struct_size = sizeof(opts);
        opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        opts.domain_id = 0;
        impulse_sidecar_t *sc_f32 = nullptr, *sc_f64 = nullptr, *sc_i64 = nullptr, *sc_u64 = nullptr;
        check(impulse_sidecar_open_raw((dir + "/c.f32").c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc_f32) == IMPULSE_VM_OK, "c.f32");
        check(impulse_sidecar_open_raw((dir + "/c.f64").c_str(), IMPULSE_SIDECAR_F64, snap, &opts, &sc_f64) == IMPULSE_VM_OK, "c.f64");
        check(impulse_sidecar_open_raw((dir + "/c.i64").c_str(), IMPULSE_SIDECAR_I64, snap, &opts, &sc_i64) == IMPULSE_VM_OK, "c.i64");
        check(impulse_sidecar_open_raw((dir + "/c.u64").c_str(), IMPULSE_SIDECAR_U64, snap, &opts, &sc_u64) == IMPULSE_VM_OK, "c.u64");

        auto try_bind_to = [&](impulse_sidecar_t* sc, const char* decl_type) -> impulse_vm_status_t {
            std::string q = std::string("(query (param $v (vec ") + decl_type + " \"Cell\")) (collect :vec \"o\" $v))";
            auto comp = impulse::compiler::ImpScmCompiler::compile(q, snap, true);
            impulse_vm_memory_plan_t plan{};
            impulse_vm_plan_memory(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, 1u, &plan);
            size_t ssz = plan.guaranteed_scratch_bytes + 65536u;
            std::vector<uint8_t> sb;
            impulse_vm_workspace_t* ws = nullptr;
            impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws);
            impulse_vm_param_binding_t b{};
            impulse_sidecar_as_binding(sc, 0, &b);
            impulse_vm_params_t params{}; params.gas_limit = 1000000ULL; params.bindings = &b; params.binding_count = 1;
            return impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &params, ws, nullptr, 0, nullptr);
        };

        check(try_bind_to(sc_f32, "f64") == IMPULSE_VM_OK, "coercion f32 -> (vec f64) OK");
        check(try_bind_to(sc_f64, "f32") == IMPULSE_VM_OK, "coercion f64 -> (vec f32) OK");
        check(try_bind_to(sc_i64, "u64") == IMPULSE_VM_ERR_TYPE_MISMATCH, "i64 -> (vec u64) TYPE_MISMATCH");
        check(try_bind_to(sc_u64, "i64") == IMPULSE_VM_ERR_TYPE_MISMATCH, "u64 -> (vec i64) TYPE_MISMATCH");
        check(try_bind_to(sc_i64, "f64") == IMPULSE_VM_ERR_TYPE_MISMATCH, "i64 -> (vec f64) TYPE_MISMATCH");

        // Explicit cast coercion: (cast f64 $i64) + 1.5
        {
            bool threw = false;
            try {
                impulse::compiler::ImpScmCompiler::compile(
                    R"((query (param $v (vec i64 "Cell")) (collect :vec "o" (+ $v 1.5))))", snap, true);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            check(threw, "implicit int+float mixing rejected by ImpScmCompiler");

            auto comp_cast = impulse::compiler::ImpScmCompiler::compile(
                R"((query (param $v (vec i64 "Cell")) (collect :vec "o" (+ (cast $v f64) 1.5))))", snap, true);
            impulse_vm_memory_plan_t plan{};
            impulse_vm_plan_memory(comp_cast.impb_bytes.data(), comp_cast.impb_bytes.size(), snap, 1u, &plan);
            size_t ssz = plan.guaranteed_scratch_bytes + 65536u;
            std::vector<uint8_t> sb;
            impulse_vm_workspace_t* ws = nullptr;
            impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws);
            impulse_vm_param_binding_t b{};
            impulse_sidecar_as_binding(sc_i64, 0, &b);
            impulse_vm_params_t params{}; params.gas_limit = 1000000ULL; params.bindings = &b; params.binding_count = 1;
            check(impulse_vm_execute(comp_cast.impb_bytes.data(), comp_cast.impb_bytes.size(), snap, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
                  "explicit (cast f64 $i64) + 1.5 OK");
            impulse_vm_output_view_t ov{};
            check(impulse_vm_get_output(ws, 0, &ov) == 1 && std::fabs(ov.f64_data[0] - 8.5) < 1e-12, "cast i64->f64 + 1.5 == 8.5");
        }

        impulse_sidecar_close(sc_f32);
        impulse_sidecar_close(sc_f64);
        impulse_sidecar_close(sc_i64);
        impulse_sidecar_close(sc_u64);
    }
}

static void test_p0_p1_subslab_relbound_alignment_spmv_weightvec_and_aligned_result(
    const std::string& dir, impulse_snapshot_t* snap) {
    constexpr uint32_t N = 65;
    constexpr uint32_t E = 64; // chain 0->1->...->64 has 64 edges

    // 1. Explicit alignment contract (IMPULSE_VM_ERR_ALIGNMENT) on from_slice & vm_bind_params
    alignas(64) uint8_t aligned_raw[64u * 10u]{};
    std::vector<float> f64_vals(E);
    for (uint32_t e = 0; e < E; ++e) f64_vals[e] = 2.0f + 0.25f * static_cast<float>(e);
    std::memcpy(aligned_raw, f64_vals.data(), E * sizeof(float));

    impulse_sidecar_open_opts_t slice_opts{};
    slice_opts.struct_size = sizeof(slice_opts);
    slice_opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
    slice_opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT | IMPULSE_VM_PARAM_FLAG_RELATION_BOUND | IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
    slice_opts.domain_id = 0; // relation 0 ("NEXT")

    // Misaligned (+4B) with STRICT_ALIGN_64 -> IMPULSE_VM_ERR_ALIGNMENT
    impulse_slice_view_t bad_sv{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, E, aligned_raw + 4u, nullptr};
    impulse_sidecar_t* sc_bad = nullptr;
    check(impulse_sidecar_from_slice(&bad_sv, snap, &slice_opts, &sc_bad) == IMPULSE_VM_ERR_ALIGNMENT,
          "from_slice +4B with STRICT_ALIGN_64 -> ERR_ALIGNMENT");

    // Odd address (+1B) even without STRICT_ALIGN_64 -> IMPULSE_VM_ERR_ALIGNMENT
    slice_opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT | IMPULSE_VM_PARAM_FLAG_RELATION_BOUND;
    impulse_slice_view_t odd_sv{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, E, aligned_raw + 1u, nullptr};
    check(impulse_sidecar_from_slice(&odd_sv, snap, &slice_opts, &sc_bad) == IMPULSE_VM_ERR_ALIGNMENT,
          "from_slice +1B -> ERR_ALIGNMENT");

    // Valid 64B-aligned from_slice with RELATION_BOUND | STRICT_ALIGN_64
    slice_opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT | IMPULSE_VM_PARAM_FLAG_RELATION_BOUND | IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
    impulse_slice_view_t ok_sv{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, E, aligned_raw, nullptr};
    impulse_sidecar_t* sc_slice = nullptr;
    check(impulse_sidecar_from_slice(&ok_sv, snap, &slice_opts, &sc_slice) == IMPULSE_VM_OK,
          "from_slice 64B-aligned RELATION_BOUND -> OK");
    check(impulse_sidecar_count(sc_slice) == E, "from_slice count == E");

    // 2. Sub-slab impulse_sidecar_open_raw_range (4 packed corners in 1 file)
    std::vector<float> slab(4u * E, 0.0f);
    for (uint32_t c = 0; c < 4u; ++c) {
        for (uint32_t e = 0; e < E; ++e) {
            slab[c * E + e] = static_cast<float>(c) + 0.25f * static_cast<float>(e);
        }
    }
    std::string slab_path = dir + "/corners_slab.bin";
    write_bytes(slab_path, slab.data(), slab.size() * sizeof(float));

    const uint64_t corner_bytes = static_cast<uint64_t>(E) * sizeof(float); // 256 bytes (64B aligned)
    const uint64_t c2_off = 2ULL * corner_bytes; // corner 2: w[e] = 2.0 + 0.25*e

    // RELATION_BOUND rejects < E and > E
    check(impulse_sidecar_open_raw_range(slab_path.c_str(), c2_off, corner_bytes - 4u, IMPULSE_SIDECAR_F32, snap, &slice_opts, &sc_bad) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "open_raw_range RELATION_BOUND < E -> OUT_OF_BOUNDS");
    check(impulse_sidecar_open_raw_range(slab_path.c_str(), c2_off, corner_bytes + 4u, IMPULSE_SIDECAR_F32, snap, &slice_opts, &sc_bad) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "open_raw_range RELATION_BOUND > E -> OUT_OF_BOUNDS");

    impulse_sidecar_t *sc_c2_mmap = nullptr, *sc_c2_read = nullptr;
    check(impulse_sidecar_open_raw_range(slab_path.c_str(), c2_off, corner_bytes, IMPULSE_SIDECAR_F32, snap, &slice_opts, &sc_c2_mmap) == IMPULSE_VM_OK,
          "open_raw_range corner 2 MMAP -> OK");
    slice_opts.io_mode = IMPULSE_SIDECAR_IO_READ;
    check(impulse_sidecar_open_raw_range(slab_path.c_str(), c2_off, corner_bytes, IMPULSE_SIDECAR_F32, snap, &slice_opts, &sc_c2_read) == IMPULSE_VM_OK,
          "open_raw_range corner 2 READ -> OK");

    // 3. OP_SPMV :weight-vec on :dag (:max-plus) + :fixpoint (:min-plus) with f32_ro_data fast path vs f64 parity
    const char* dag_src = R"(
        (query
          (param $seed (frontier "Cell"))
          (param $arc_w (vec f32))
          (let ([arr (spmv :fwd :max-plus "NEXT" $seed 0.0 :weight-vec $arc_w :dag)]
                [fp  (spmv :fwd :max-plus "NEXT" $seed 0.0 :weight-vec $arc_w :fixpoint)])
            (collect :vec "arr" arr)
            (collect :vec "fp" fp)))
    )";
    auto comp_dag = impulse::compiler::ImpScmCompiler::compile(dag_src, snap, true);
    impulse_vm_memory_plan_t plan{};
    check(impulse_vm_plan_memory(comp_dag.impb_bytes.data(), comp_dag.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK, "plan dag");
    size_t ssz = plan.guaranteed_scratch_bytes + 65536u;

    std::vector<uint64_t> seed0 = {0ULL};
    std::vector<double> f64_edge_w(E);
    for (uint32_t e = 0; e < E; ++e) f64_edge_w[e] = static_cast<double>(f64_vals[e]);

    auto run_dag = [&](const impulse_vm_param_binding_t& wb, std::vector<uint8_t>& sb,
                       impulse_vm_workspace_t*& out_ws, impulse_vm_ictx_v2_t& out_d) {
        check(impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &out_ws) == IMPULSE_VM_OK, "ws dag");
        impulse_vm_param_binding_t sb0{};
        sb0.param_id = 0;
        sb0.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
        sb0.domain_id = 0;
        sb0.count = 1;
        sb0.data_ptr = seed0.data();
        impulse_vm_param_binding_t binds[2] = {sb0, wb};
        impulse_vm_params_t params{};
        params.gas_limit = 1000000ULL;
        params.bindings = binds;
        params.binding_count = 2;
        check(impulse_vm_execute(comp_dag.impb_bytes.data(), comp_dag.impb_bytes.size(), snap, &params, out_ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              "exec dag :weight-vec");
        out_d = impulse_vm_compute_ictx_v2(out_ws);
    };

    impulse_vm_param_binding_t b_mmap{}, b_read{}, b_slice{}, b_f64{};
    check(impulse_sidecar_as_binding(sc_c2_mmap, 1, &b_mmap) == IMPULSE_VM_OK, "bind c2 mmap");
    check(impulse_sidecar_as_binding(sc_c2_read, 1, &b_read) == IMPULSE_VM_OK, "bind c2 read");
    check(impulse_sidecar_as_binding(sc_slice, 1, &b_slice) == IMPULSE_VM_OK, "bind c2 slice");
    b_f64.param_id = 1;
    b_f64.kind = IMPULSE_VM_PARAM_VEC_F64;
    b_f64.domain_id = 0;
    b_f64.flags = IMPULSE_VM_PARAM_FLAG_RELATION_BOUND | IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
    b_f64.count = E;
    b_f64.data_ptr = f64_edge_w.data();

    std::vector<uint8_t> sb1, sb2, sb3, sb4;
    impulse_vm_workspace_t *ws1 = nullptr, *ws2 = nullptr, *ws3 = nullptr, *ws4 = nullptr;
    impulse_vm_ictx_v2_t d1{}, d2{}, d3{}, d4{};
    run_dag(b_mmap, sb1, ws1, d1);
    run_dag(b_read, sb2, ws2, d2);
    run_dag(b_slice, sb3, ws3, d3);
    run_dag(b_f64, sb4, ws4, d4);

    // Bit-exact ICTX v2 parity across f32 sub-slab mmap, f32 sub-slab read, f32 from_slice, and f64!
    check(d1.logical_hash == d4.logical_hash, "OP_SPMV :weight-vec :dag/:fixpoint f32 mmap == f64 ICTX v2");
    check(d2.logical_hash == d4.logical_hash, "OP_SPMV :weight-vec :dag/:fixpoint f32 read == f64 ICTX v2");
    check(d3.logical_hash == d4.logical_hash, "OP_SPMV :weight-vec :dag/:fixpoint f32 slice == f64 ICTX v2");

    impulse_vm_output_view_t ov_arr{};
    check(impulse_vm_get_output(ws1, 0, &ov_arr) == 1 && ov_arr.length == N, "get dag output");
    // sum_{e=0..63} (2.0 + 0.25*e) = 128 + 504 = 632.0
    check(std::fabs(ov_arr.f64_data[0] - 0.0) < 1e-12, "dag arr[0] == 0.0");
    check(std::fabs(ov_arr.f64_data[1] - 2.0) < 1e-12, "dag arr[1] == 2.0");
    check(std::fabs(ov_arr.f64_data[64] - 632.0) < 1e-12, "dag arr[64] == 632.0");

    // 4. 64B-aligned detached result buffer (impulse_vm_serialize_outputs_aligned + result_buf_get_output)
    size_t req_bytes = 0u;
    check(impulse_vm_serialize_outputs_aligned(ws1, nullptr, 0, &req_bytes) == IMPULSE_VM_OK && req_bytes >= 64u,
          "query aligned result_buf size");
    std::vector<uint8_t> aligned_out_backing;
    void* aligned_out = alloc_aligned_128(aligned_out_backing, req_bytes + 64u);
    check(impulse_vm_serialize_outputs_aligned(ws1, static_cast<uint8_t*>(aligned_out) + 8u, req_bytes, nullptr) == IMPULSE_VM_ERR_ALIGNMENT,
          "misaligned result_buf -> ERR_ALIGNMENT");
    size_t written = 0u;
    check(impulse_vm_serialize_outputs_aligned(ws1, aligned_out, req_bytes, &written) == IMPULSE_VM_OK && written == req_bytes,
          "serialize_outputs_aligned OK");

    impulse_vm_output_view_t rov0{}, rov1{};
    check(impulse_vm_result_buf_get_output(aligned_out, written, 0, &rov0) == 1, "result_buf_get_output 0");
    check(impulse_vm_result_buf_get_output(aligned_out, written, 1, &rov1) == 1, "result_buf_get_output 1");
    check((reinterpret_cast<uintptr_t>(rov0.f64_data) & 63u) == 0u, "slot 0 f64_data is 64B aligned");
    check((reinterpret_cast<uintptr_t>(rov1.f64_data) & 63u) == 0u, "slot 1 f64_data is 64B aligned");
    check(std::fabs(rov0.f64_data[64] - 632.0) < 1e-12, "aligned result_buf slot 0[64] == 632.0");
    check(std::fabs(rov1.f64_data[64] - 632.0) < 1e-12, "aligned result_buf slot 1[64] == 632.0");

    impulse_sidecar_close(sc_c2_read);
    impulse_sidecar_close(sc_c2_mmap);
    impulse_sidecar_close(sc_slice);
}

static void test_p2_p3_composite_snapshot_overlays_and_virtual_csr(
    const std::string& dir, impulse_snapshot_t* base_snap) {
    constexpr uint32_t N = 65;
    constexpr uint32_t E = 64;

    // P2: Domain attrs (F32 + narrow U32) and Edge attr (F32) on base relation 0 ("NEXT")
    std::vector<float> temps(N);
    std::vector<uint32_t> cell_types(N);
    for (uint32_t i = 0; i < N; ++i) {
        temps[i] = 70.0f + 0.5f * static_cast<float>(i);
        cell_types[i] = i % 4u;
    }
    std::vector<float> delays(E);
    std::vector<float> delays_shadow(E, 1.0f);
    for (uint32_t e = 0; e < E; ++e) delays[e] = 2.0f + 0.25f * static_cast<float>(e);

    impulse_composite_builder_t* b1 = nullptr;
    check(impulse_composite_builder_create(base_snap, &b1) == IMPULSE_VM_OK, "composite create");

    impulse_slice_view_t sv_temp{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, N, temps.data(), nullptr};
    impulse_slice_view_t sv_u32{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, N, cell_types.data(), nullptr};
    impulse_slice_view_t sv_delay{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, E, delays.data(), nullptr};

    // Wrong count rejected
    impulse_slice_view_t sv_bad{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, N - 1u, temps.data(), nullptr};
    check(impulse_composite_attach_domain_attr(b1, 0, "bad", &sv_bad, IMPULSE_VM_PARAM_FLAG_NAN_REJECT) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "composite domain attr wrong count -> OUT_OF_BOUNDS");

    check(impulse_composite_attach_domain_attr(b1, 0, "live_temp", &sv_temp, IMPULSE_VM_PARAM_FLAG_NAN_REJECT) == IMPULSE_VM_OK,
          "attach domain attr F32");
    check(impulse_composite_attach_domain_attr(b1, 0, "cell_type", &sv_u32, 0u) == IMPULSE_VM_OK,
          "attach domain attr narrow U32");
    check(impulse_composite_attach_edge_attr(b1, 0, "delay", &sv_delay, IMPULSE_VM_PARAM_FLAG_NAN_REJECT) == IMPULSE_VM_OK,
          "attach edge attr F32");

    // P3: Virtual CSR relation "JUMP2" (u -> u + 2 for u < 63, 63 edges, CSR-only)
    std::vector<uint32_t> jump_off(N + 1u, 0u);
    std::vector<uint32_t> jump_col;
    for (uint32_t u = 0; u < N; ++u) {
        jump_off[u] = static_cast<uint32_t>(jump_col.size());
        if (u + 2u < N) jump_col.push_back(u + 2u);
    }
    jump_off[N] = static_cast<uint32_t>(jump_col.size());

    // Negative upfront O(N + E) validation checks: non-monotonic csr_off and OOB csr_col
    std::vector<uint32_t> bad_off = jump_off;
    bad_off[5] = 0u; // non-monotonic!
    impulse_slice_view_t sv_bad_off{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, N + 1u, bad_off.data(), nullptr};
    impulse_slice_view_t sv_jcol{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, jump_col.size(), jump_col.data(), nullptr};
    check(impulse_composite_attach_relation_csr(b1, "BAD_MONO", 0, 0, &sv_bad_off, &sv_jcol, nullptr, nullptr, nullptr, nullptr) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "non-monotonic csr_off -> OUT_OF_BOUNDS");

    std::vector<uint32_t> bad_col = jump_col;
    bad_col[3] = N; // OOB target ID!
    impulse_slice_view_t sv_joff{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, N + 1u, jump_off.data(), nullptr};
    impulse_slice_view_t sv_bad_col{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, bad_col.size(), bad_col.data(), nullptr};
    check(impulse_composite_attach_relation_csr(b1, "BAD_OOB", 0, 0, &sv_joff, &sv_bad_col, nullptr, nullptr, nullptr, nullptr) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
          "OOB csr_col -> OUT_OF_BOUNDS");

    uint16_t jump_rel_id = 0u;
    check(impulse_composite_attach_relation_csr(b1, "JUMP2", 0, 0, &sv_joff, &sv_jcol, nullptr, nullptr, nullptr, &jump_rel_id) == IMPULSE_VM_OK,
          "attach virtual CSR JUMP2");
    check(jump_rel_id == 1u, "JUMP2 assigned rel_id 1");

    impulse_snapshot_t* comp1 = nullptr;
    check(impulse_composite_build(b1, &comp1) == IMPULSE_VM_OK && comp1 != nullptr, "composite build 1");
    impulse_composite_builder_destroy(b1);

    // Run native schema query over comp1 (zero $param vector plumbing!)
    const char* native_q = R"(
        (query
          (param $seed (frontier "Cell"))
          (let ([arr (spmv :fwd :max-plus "NEXT" $seed 0.0 :edge-attr "delay" :dag)]
                [t   (+ (load-node-attr "Cell" "live_temp") 1.5)]
                [ct  (load-node-attr "Cell" "cell_type")]
                [j   (walk :out "JUMP2" $seed)])
            (collect :vec "arr" arr)
            (collect :vec "t" t)
            (collect :vec "ct" ct)
            (collect :frontier-ids "j" j)))
    )";
    auto c1 = impulse::compiler::ImpScmCompiler::compile(native_q, comp1, true);
    impulse_vm_memory_plan_t plan{};
    check(impulse_vm_plan_memory(c1.impb_bytes.data(), c1.impb_bytes.size(), comp1, 1u, &plan) == IMPULSE_VM_OK, "plan comp1");
    size_t ssz = plan.guaranteed_scratch_bytes + 65536u;
    std::vector<uint8_t> sb1;
    impulse_vm_workspace_t* ws1 = nullptr;
    check(impulse_workspace_init(alloc_aligned_128(sb1, ssz), ssz, &ws1) == IMPULSE_VM_OK, "ws comp1");
    std::vector<uint64_t> seed01 = {0ULL, 1ULL};
    impulse_vm_param_binding_t bseed{};
    bseed.param_id = 0;
    bseed.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
    bseed.domain_id = 0;
    bseed.count = 2;
    bseed.data_ptr = seed01.data();
    impulse_vm_params_t p1{}; p1.gas_limit = 1000000ULL; p1.bindings = &bseed; p1.binding_count = 1;
    check(impulse_vm_execute(c1.impb_bytes.data(), c1.impb_bytes.size(), comp1, &p1, ws1, nullptr, 0, nullptr) == IMPULSE_VM_OK,
          "exec native query on comp1");

    impulse_vm_output_view_t ov_arr{}, ov_t{}, ov_ct{}, ov_j{};
    check(impulse_vm_get_output(ws1, 0, &ov_arr) == 1 && std::fabs(ov_arr.f64_data[64] - 632.0) < 1e-12, "comp1 native :edge-attr delay arr[64] == 632.0");
    check(impulse_vm_get_output(ws1, 1, &ov_t) == 1 && std::fabs(ov_t.f64_data[10] - 76.5) < 1e-12, "comp1 native live_temp[10]+1.5 == 76.5");
    check(impulse_vm_get_output(ws1, 2, &ov_ct) == 1 && ov_ct.i64_data[7] == 3LL, "comp1 narrow U32 cell_type[7] == 3");
    check(impulse_vm_get_output(ws1, 3, &ov_j) == 1 && ov_j.length == 2u && ov_j.i64_data[0] == 2 && ov_j.i64_data[1] == 3,
          "comp1 virtual CSR JUMP2 walk {0,1} -> {2,3}");

    // Reverse spmv on CSR-only virtual relation MUST fail fast at Lifecycle-3 compile time (no VM CSC synthesis!)
    bool rev_spmv_failed = false;
    try {
        impulse::compiler::ImpScmCompiler::compile(
            R"((query (param $seed (frontier "Cell")) (collect :vec "r" (spmv :rev :min-plus "JUMP2" $seed 0.0))))",
            comp1, true);
    } catch (const std::runtime_error&) {
        rev_spmv_failed = true;
    }
    check(rev_spmv_failed, "reverse spmv on CSR-only virtual relation fails at bind time");

    // Shadowing test: shadow "delay" with all 1.0f in comp2 -> arr[64] == 64.0
    impulse_composite_builder_t* b2 = nullptr;
    check(impulse_composite_builder_create(comp1, &b2) == IMPULSE_VM_OK, "composite create 2");
    impulse_slice_view_t sv_shadow{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, E, delays_shadow.data(), nullptr};
    check(impulse_composite_attach_edge_attr(b2, 0, "delay", &sv_shadow, IMPULSE_VM_PARAM_FLAG_NAN_REJECT) == IMPULSE_VM_OK,
          "shadow edge attr delay");
    impulse_snapshot_t* comp2 = nullptr;
    check(impulse_composite_build(b2, &comp2) == IMPULSE_VM_OK && comp2 != nullptr, "composite build 2");
    impulse_composite_builder_destroy(b2);

    auto c2 = impulse::compiler::ImpScmCompiler::compile(native_q, comp2, true);
    std::vector<uint8_t> sb2;
    impulse_vm_workspace_t* ws2 = nullptr;
    check(impulse_workspace_init(alloc_aligned_128(sb2, ssz), ssz, &ws2) == IMPULSE_VM_OK, "ws comp2");
    check(impulse_vm_execute(c2.impb_bytes.data(), c2.impb_bytes.size(), comp2, &p1, ws2, nullptr, 0, nullptr) == IMPULSE_VM_OK,
          "exec shadowed comp2");
    check(impulse_vm_get_output(ws2, 0, &ov_arr) == 1 && std::fabs(ov_arr.f64_data[64] - 64.0) < 1e-12,
          "comp2 shadowed delay arr[64] == 64.0");

    // SWE sweep hardening checks:
    // - Duplicate relation name rejected
    // - csc_edge_ids without CSC rejected
    // - Truncated aligned result buffer rejected by impulse_vm_result_buf_get_output
    {
        impulse_composite_builder_t* bneg = nullptr;
        check(impulse_composite_builder_create(comp1, &bneg) == IMPULSE_VM_OK, "composite neg builder");
        uint16_t dummy_rel = 0;
        check(impulse_composite_attach_relation_csr(bneg, "JUMP2", 0, 0, &sv_joff, &sv_jcol,
                                                    nullptr, nullptr, nullptr, &dummy_rel) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "duplicate relation name rejected");
        check(impulse_composite_attach_relation_csr(bneg, "JUMP3", 0, 0, &sv_joff, &sv_jcol,
                                                    nullptr, nullptr, &sv_jcol, &dummy_rel) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "csc_edge_ids without csc rejected");
        impulse_composite_builder_destroy(bneg);

        size_t req_bytes = 0;
        check(impulse_vm_serialize_outputs_aligned(ws2, nullptr, 0, &req_bytes) == IMPULSE_VM_OK && req_bytes > 128u,
              "aligned serialize size query");
        std::vector<uint8_t> ab;
        void* ab_ptr = alloc_aligned_128(ab, req_bytes);
        check(impulse_vm_serialize_outputs_aligned(ws2, ab_ptr, req_bytes, &req_bytes) == IMPULSE_VM_OK,
              "aligned serialize write");
        impulse_vm_output_view_t ov_trunc{};
        check(impulse_vm_result_buf_get_output(ab_ptr, req_bytes, 0, &ov_trunc) == 1,
              "aligned result full size OK");
        check(impulse_vm_result_buf_get_output(ab_ptr, 64u + 4u * 32u + 16u, 0, &ov_trunc) == 0,
              "aligned result truncated payload rejected");
    }

    impulse_snapshot_close(comp2);
    impulse_snapshot_close(comp1);
    (void)dir;
}

static void test_mcdc_boundary_and_edge_cases(const std::string& dir, const impulse_snapshot_t* snap) {
    constexpr uint32_t N = 65;
    constexpr uint32_t E = N - 1;

    // 1. MC/DC on validate_and_finalize_sidecar, open_raw_range, and from_slice
    {
        std::vector<float> fvals(E, 2.0f);
        std::string p_edge = dir + "/mcdc_edge.f32";
        write_bytes(p_edge, fvals.data(), fvals.size() * sizeof(float));

        impulse_sidecar_t* sc = nullptr;
        impulse_sidecar_open_opts_t opts{};
        opts.struct_size = sizeof(opts);
        opts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        opts.domain_id = 0;

        // DOMAIN_BOUND | RELATION_BOUND simultaneously -> ERR_INVALID_OPERAND
        opts.flags = IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND | IMPULSE_VM_PARAM_FLAG_RELATION_BOUND;
        check(impulse_sidecar_open_raw(p_edge.c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: DOMAIN_BOUND | RELATION_BOUND rejected");

        // RELATION_BOUND with FRONTIER_* -> ERR_INVALID_OPERAND
        opts.flags = IMPULSE_VM_PARAM_FLAG_RELATION_BOUND;
        check(impulse_sidecar_open_raw(p_edge.c_str(), IMPULSE_SIDECAR_FRONTIER_BITSET, snap, &opts, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: RELATION_BOUND + FRONTIER_BITSET rejected");
        check(impulse_sidecar_open_raw(p_edge.c_str(), IMPULSE_SIDECAR_FRONTIER_U32, snap, &opts, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: RELATION_BOUND + FRONTIER_U32 rejected");
        check(impulse_sidecar_open_raw(p_edge.c_str(), IMPULSE_SIDECAR_FRONTIER_U64, snap, &opts, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: RELATION_BOUND + FRONTIER_U64 rejected");

        // RELATION_BOUND with unknown relation_id -> ERR_DOMAIN_MISMATCH
        opts.domain_id = 99;
        check(impulse_sidecar_open_raw(p_edge.c_str(), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_ERR_DOMAIN_MISMATCH,
              "MCDC: RELATION_BOUND unknown rel_id rejected");

        // RELATION_BOUND with count == E - 1 -> ERR_OUT_OF_BOUNDS
        opts.domain_id = 0;
        check(impulse_sidecar_open_raw_range(p_edge.c_str(), 0, (E - 1u) * sizeof(float), IMPULSE_SIDECAR_F32, snap, &opts, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: RELATION_BOUND count == E - 1 rejected");

        // STRICT_ALIGN_64 on open_raw_range: offset 0 OK, offset 4 ERR_ALIGNMENT, offset 1 ERR_ALIGNMENT (no silent copy!)
        opts.domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND;
        opts.flags = IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64;
        check(impulse_sidecar_open_raw_range(p_edge.c_str(), 0, 16u, IMPULSE_SIDECAR_F32, nullptr, &opts, &sc) == IMPULSE_VM_OK,
              "MCDC: STRICT_ALIGN_64 offset 0 OK");
        impulse_sidecar_close(sc);
        check(impulse_sidecar_open_raw_range(p_edge.c_str(), 4, 16u, IMPULSE_SIDECAR_F32, nullptr, &opts, &sc) == IMPULSE_VM_ERR_ALIGNMENT,
              "MCDC: STRICT_ALIGN_64 offset 4 rejected");
        check(impulse_sidecar_open_raw_range(p_edge.c_str(), 1, 16u, IMPULSE_SIDECAR_F32, nullptr, &opts, &sc) == IMPULSE_VM_ERR_ALIGNMENT,
              "MCDC: STRICT_ALIGN_64 offset 1 rejected (no silent copy)");

        // open_raw_range: IO_READ mode + EOF empty slice + OOB offset/len
        opts.flags = IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
        opts.io_mode = IMPULSE_SIDECAR_IO_READ;
        check(impulse_sidecar_open_raw_range(p_edge.c_str(), 16u, 16u, IMPULSE_SIDECAR_F32, nullptr, &opts, &sc) == IMPULSE_VM_OK &&
              impulse_sidecar_count(sc) == 4u,
              "MCDC: open_raw_range IO_READ sub-range OK");
        impulse_sidecar_close(sc);
        check(impulse_sidecar_open_raw_range(p_edge.c_str(), E * sizeof(float), 0u, IMPULSE_SIDECAR_F32, nullptr, &opts, &sc) == IMPULSE_VM_OK &&
              impulse_sidecar_count(sc) == 0u,
              "MCDC: open_raw_range EOF 0-elem slice OK");
        impulse_sidecar_close(sc);
        check(impulse_sidecar_open_raw_range(p_edge.c_str(), E * sizeof(float) + 4u, 0u, IMPULSE_SIDECAR_F32, nullptr, &opts, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: open_raw_range offset > file_size rejected");
        check(impulse_sidecar_open_raw_range(p_edge.c_str(), 16u, E * sizeof(float), IMPULSE_SIDECAR_F32, nullptr, &opts, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: open_raw_range offset+len > file_size rejected");

        // from_slice boundary conditions: bad struct_size, null data with count>0, empty 0-count, misaligned valid_bits, unbound bitset count=65 & 64
        impulse_slice_view_t bad_sz{4u, IMPULSE_SIDECAR_F32, 4u, fvals.data(), nullptr};
        check(impulse_sidecar_from_slice(&bad_sz, nullptr, nullptr, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: from_slice bad struct_size rejected");
        impulse_slice_view_t null_data{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, 4u, nullptr, nullptr};
        check(impulse_sidecar_from_slice(&null_data, nullptr, nullptr, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: from_slice count>0 null data rejected");
        impulse_slice_view_t empty_sv{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, 0u, nullptr, nullptr};
        check(impulse_sidecar_from_slice(&empty_sv, nullptr, nullptr, &sc) == IMPULSE_VM_OK && impulse_sidecar_count(sc) == 0u,
              "MCDC: from_slice empty 0-count OK");
        impulse_sidecar_close(sc);

        alignas(64) uint8_t vb_raw[16]{};
        impulse_slice_view_t misalign_vb{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, 4u, fvals.data(),
                                         reinterpret_cast<const uint64_t*>(vb_raw + 1)};
        check(impulse_sidecar_from_slice(&misalign_vb, nullptr, nullptr, &sc) == IMPULSE_VM_ERR_ALIGNMENT,
              "MCDC: from_slice misaligned valid_bits_ptr rejected");

        // Unbound FRONTIER_BITSET word boundary: count=65 (tail bit 65 set vs clean) & count=64 (rem==0, bit 63 set)
        alignas(64) uint64_t bs2[2] = {~0ULL, 0x1ULL}; // bits 0..64 set (valid for count=65)
        impulse_slice_view_t bs65_ok{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_FRONTIER_BITSET, 65u, bs2, nullptr};
        check(impulse_sidecar_from_slice(&bs65_ok, nullptr, nullptr, &sc) == IMPULSE_VM_OK && impulse_sidecar_count(sc) == 65u,
              "MCDC: unbound FRONTIER_BITSET count=65 preserves exact count");
        impulse_sidecar_close(sc);

        bs2[1] = 0x2ULL; // bit 65 set -> illegal tail padding for count=65!
        check(impulse_sidecar_from_slice(&bs65_ok, nullptr, nullptr, &sc) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: unbound FRONTIER_BITSET count=65 non-zero tail bit rejected");

        alignas(64) uint64_t bs1[1] = {~0ULL}; // bit 63 set -> valid for exact word boundary count=64
        impulse_slice_view_t bs64_ok{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_FRONTIER_BITSET, 64u, bs1, nullptr};
        check(impulse_sidecar_from_slice(&bs64_ok, nullptr, nullptr, &sc) == IMPULSE_VM_OK && impulse_sidecar_count(sc) == 64u,
              "MCDC: unbound FRONTIER_BITSET count=64 exact word boundary OK");
        impulse_sidecar_close(sc);

        // NAN_REJECT on F64 slice
        alignas(64) double f64_nan[4] = {1.0, std::numeric_limits<double>::quiet_NaN(), 3.0, 4.0};
        impulse_slice_view_t sv_f64_nan{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F64, 4u, f64_nan, nullptr};
        impulse_sidecar_open_opts_t rj{};
        rj.struct_size = sizeof(rj);
        rj.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        rj.flags = IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
        rj.domain_id = IMPULSE_SIDECAR_DOMAIN_UNBOUND;
        check(impulse_sidecar_from_slice(&sv_f64_nan, nullptr, &rj, &sc) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: from_slice F64 NAN_REJECT rejects NaN");
    }

    // 2. OP_SPMV :weight-vec MC/DC (NaN-masked edge skips fast path, valid_bits-masked edge, length mismatch, F64 weight-vec)
    {
        const std::string spmv_q = R"(
            (query
              (param $seed (frontier "Cell"))
              (param $w (vec f32))
              (collect :vec "arr" (spmv :fwd :max-plus "NEXT" $seed 0.0 :weight-vec $w :dag)))
        )";
        auto comp = impulse::compiler::ImpScmCompiler::compile(spmv_q, snap, true);
        impulse_vm_memory_plan_t plan{};
        check(impulse_vm_plan_memory(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, 1u, &plan) == IMPULSE_VM_OK, "mcdc spmv plan");
        size_t ssz = plan.guaranteed_scratch_bytes + 65536u;
        std::vector<uint8_t> sb;
        impulse_vm_workspace_t* ws = nullptr;
        check(impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws) == IMPULSE_VM_OK, "mcdc spmv ws");

        // Break chain at edge 5 (5 -> 6) with NaN under NAN_AS_NULL -> nodes 6..64 unreachable (invalid/null), node 5 == 5.0
        alignas(64) float w_nan[E];
        for (uint32_t e = 0; e < E; ++e) w_nan[e] = 1.0f;
        w_nan[5] = std::numeric_limits<float>::quiet_NaN();

        uint64_t seed0 = 0;
        impulse_vm_param_binding_t b[2]{};
        b[0].param_id = 0; b[0].kind = IMPULSE_VM_PARAM_FRONTIER_IDS; b[0].domain_id = 0; b[0].count = 1; b[0].data_ptr = &seed0;
        b[1].param_id = 1; b[1].kind = IMPULSE_VM_PARAM_VEC_F32; b[1].flags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL;
        b[1].count = E; b[1].data_ptr = w_nan;
        impulse_vm_params_t p{};
        p.binding_count = 2;
        p.bindings = b;
        check(impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &p, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              "MCDC: spmv :weight-vec with NaN edge executes");
        impulse_vm_output_view_t ov{};
        check(impulse_vm_get_output(ws, 0, &ov) == 1 && std::fabs(ov.f64_data[5] - 5.0) < 1e-12,
              "MCDC: spmv :weight-vec node 5 reached with 5.0");
        check(std::fabs(ov.f64_data[6] - 0.0) < 1e-12, "MCDC: spmv :weight-vec NaN edge 5 skips relaxation to node 6");

        // Length mismatch (E - 1) -> ERR_OUT_OF_BOUNDS
        b[1].count = E - 1;
        check(impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &p, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: spmv :weight-vec length != E rejected");

        // valid_bits masking edge 3 (3 -> 4) with all finite weights -> node 3 == 3.0, node 4 null
        alignas(64) float w_fin[E];
        for (uint32_t e = 0; e < E; ++e) w_fin[e] = 1.0f;
        alignas(64) uint64_t w_vb[1] = {~0ULL & ~(1ULL << 3)};
        b[1].count = E; b[1].data_ptr = w_fin; b[1].valid_bits = w_vb; b[1].flags = IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY | IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
        check(impulse_vm_execute(comp.impb_bytes.data(), comp.impb_bytes.size(), snap, &p, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              "MCDC: spmv :weight-vec with valid_bits executes");
        check(impulse_vm_get_output(ws, 0, &ov) == 1 && std::fabs(ov.f64_data[3] - 3.0) < 1e-12,
              "MCDC: spmv :weight-vec valid_bits node 3 == 3.0");
        check(std::fabs(ov.f64_data[4] - 0.0) < 1e-12, "MCDC: spmv :weight-vec valid_bits masks edge 3");
    }

    // 3. P2 Narrow Integer Boundary Values (I8/U8/I16/U16/I32/U32) + F64 NaN overlay + Nullable overlay
    {
        alignas(64) int8_t   v_i8[N]{};  v_i8[0]  = -128; v_i8[1]  = 127;
        alignas(64) uint8_t  v_u8[N]{};  v_u8[0]  = 255u; v_u8[1]  = 128u;
        alignas(64) int16_t  v_i16[N]{}; v_i16[0] = -32768; v_i16[1] = 32767;
        alignas(64) uint16_t v_u16[N]{}; v_u16[0] = 65535u;
        alignas(64) int32_t  v_i32[N]{}; v_i32[0] = INT32_MIN; v_i32[1] = INT32_MAX;
        alignas(64) uint32_t v_u32[N]{}; v_u32[0] = 0xFFFFFFFFu;
        alignas(64) double   v_f64[N]{};
        for (uint32_t i = 0; i < N; ++i) v_f64[i] = static_cast<double>(i);
        v_f64[2] = std::numeric_limits<double>::quiet_NaN();
        alignas(64) uint64_t v_vb[2] = {~0ULL & ~(1ULL << 1), 0x1ULL}; // index 1 null

        impulse_composite_builder_t* b = nullptr;
        check(impulse_composite_builder_create(snap, &b) == IMPULSE_VM_OK, "mcdc comp create");
        auto att = [&](const char* name, impulse_sidecar_dtype_t dt, const void* ptr, const uint64_t* vb = nullptr, uint32_t flags = 0) {
            impulse_slice_view_t sv{sizeof(impulse_slice_view_t), static_cast<uint32_t>(dt), N, ptr, vb};
            return impulse_composite_attach_domain_attr(b, 0, name, &sv, flags);
        };
        check(att("a_i8",  IMPULSE_SIDECAR_I8,  v_i8)  == IMPULSE_VM_OK, "attach I8");
        check(att("a_u8",  IMPULSE_SIDECAR_U8,  v_u8)  == IMPULSE_VM_OK, "attach U8");
        check(att("a_i16", IMPULSE_SIDECAR_I16, v_i16) == IMPULSE_VM_OK, "attach I16");
        check(att("a_u16", IMPULSE_SIDECAR_U16, v_u16) == IMPULSE_VM_OK, "attach U16");
        check(att("a_i32", IMPULSE_SIDECAR_I32, v_i32, v_vb) == IMPULSE_VM_OK, "attach nullable I32");
        check(att("a_u32", IMPULSE_SIDECAR_U32, v_u32) == IMPULSE_VM_OK, "attach U32");
        check(att("a_f64", IMPULSE_SIDECAR_F64, v_f64, nullptr, IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL) == IMPULSE_VM_OK, "attach F64 NAN_AS_NULL");
        // Negative: NAN_REJECT on F64 with NaN
        check(att("a_f64_rej", IMPULSE_SIDECAR_F64, v_f64, nullptr, IMPULSE_VM_PARAM_FLAG_NAN_REJECT) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: overlay F64 NAN_REJECT rejected");
        // Negative: unsupported FRONTIER_BITSET as attr
        check(att("bad_dt", IMPULSE_SIDECAR_FRONTIER_BITSET, v_vb) == IMPULSE_VM_ERR_TYPE_MISMATCH,
              "MCDC: overlay FRONTIER_BITSET rejected");
        // Negative: unknown domain_id
        impulse_slice_view_t sv_ok{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_I8, N, v_i8, nullptr};
        check(impulse_composite_attach_domain_attr(b, 99, "x", &sv_ok, 0) == IMPULSE_VM_ERR_DOMAIN_MISMATCH,
              "MCDC: overlay unknown domain_id rejected");
        // Negative: count mismatch
        impulse_slice_view_t sv_short{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_I8, N - 1, v_i8, nullptr};
        check(impulse_composite_attach_domain_attr(b, 0, "x", &sv_short, 0) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: overlay count mismatch rejected");

        // 4. P3 Virtual CSR + Full CSC + csc_edge_ids (U16 targets, U64 offsets!) + E=0 empty virtual relation + negative MC/DC
        // Build reverse-capable 2-hop relation JUMP2_CSC: u -> u+2 for u in 0..62 (63 edges)
        constexpr uint32_t E2 = N - 2;
        alignas(64) uint64_t j_off[N + 1]{};
        alignas(64) uint16_t j_col[E2]{};
        alignas(64) uint64_t csc_off[N + 1]{};
        alignas(64) uint16_t csc_col[E2]{};
        alignas(64) uint64_t csc_eid[E2]{};
        alignas(64) float    v_w[E2]{};
        for (uint32_t u = 0; u < N; ++u) {
            j_off[u] = (u < E2) ? u : E2;
            if (u < E2) { j_col[u] = static_cast<uint16_t>(u + 2u); v_w[u] = 3.0f; }
        }
        j_off[N] = E2;
        csc_off[0] = 0; csc_off[1] = 0; csc_off[2] = 0;
        for (uint32_t v = 2; v < N; ++v) {
            csc_off[v] = v - 2u;
            csc_col[v - 2u] = static_cast<uint16_t>(v - 2u);
            csc_eid[v - 2u] = v - 2u;
        }
        csc_off[N] = E2;

        impulse_slice_view_t sv_joff{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U64, N + 1, j_off, nullptr};
        impulse_slice_view_t sv_jcol{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U16, E2, j_col, nullptr};
        impulse_slice_view_t sv_coff{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U64, N + 1, csc_off, nullptr};
        impulse_slice_view_t sv_ccol{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U16, E2, csc_col, nullptr};
        impulse_slice_view_t sv_ceid{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U64, E2, csc_eid, nullptr};

        uint16_t rel_csc_id = 0;
        check(impulse_composite_attach_relation_csr(b, "JUMP2_CSC", 0, 0, &sv_joff, &sv_jcol,
                                                    &sv_coff, &sv_ccol, &sv_ceid, &rel_csc_id) == IMPULSE_VM_OK,
              "MCDC: attach virtual CSR+CSC+csc_edge_ids (U64 off, U16 col)");
        impulse_slice_view_t sv_vw{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_F32, E2, v_w, nullptr};
        check(impulse_composite_attach_edge_attr(b, rel_csc_id, "vw", &sv_vw, IMPULSE_VM_PARAM_FLAG_NAN_REJECT) == IMPULSE_VM_OK,
              "MCDC: attach edge attr to virtual relation");

        // E=0 empty virtual relation
        alignas(64) uint32_t zero_off[N + 1]{};
        impulse_slice_view_t sv_zoff{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, N + 1, zero_off, nullptr};
        impulse_slice_view_t sv_zcol{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, 0, nullptr, nullptr};
        uint16_t rel_empty_id = 0;
        check(impulse_composite_attach_relation_csr(b, "EMPTY_REL", 0, 0, &sv_zoff, &sv_zcol,
                                                    nullptr, nullptr, nullptr, &rel_empty_id) == IMPULSE_VM_OK,
              "MCDC: attach E=0 empty virtual relation");

        // Negative CSC MC/DC: half-CSC, dtype mismatch, OOB csc_col, OOB csc_edge_id, non-zero csc_off[0]
        uint16_t dummy_id = 0;
        check(impulse_composite_attach_relation_csr(b, "BAD1", 0, 0, &sv_joff, &sv_jcol, &sv_coff, nullptr, nullptr, &dummy_id) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: csc_off without csc_col rejected");
        check(impulse_composite_attach_relation_csr(b, "BAD2", 0, 0, &sv_joff, &sv_jcol, nullptr, &sv_ccol, nullptr, &dummy_id) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: csc_col without csc_off rejected");
        impulse_slice_view_t sv_bad_ceid_dt{sizeof(impulse_slice_view_t), IMPULSE_SIDECAR_U32, E2, csc_eid, nullptr};
        check(impulse_composite_attach_relation_csr(b, "BAD3", 0, 0, &sv_joff, &sv_jcol, &sv_coff, &sv_ccol, &sv_bad_ceid_dt, &dummy_id) == IMPULSE_VM_ERR_TYPE_MISMATCH,
              "MCDC: csc_edge_ids dtype mismatch rejected");
        csc_eid[0] = E2; // == edge_cnt (OOB)
        check(impulse_composite_attach_relation_csr(b, "BAD4", 0, 0, &sv_joff, &sv_jcol, &sv_coff, &sv_ccol, &sv_ceid, &dummy_id) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: csc_edge_ids OOB rejected");
        csc_eid[0] = 0;
        csc_col[0] = N; // == src_card (OOB)
        check(impulse_composite_attach_relation_csr(b, "BAD5", 0, 0, &sv_joff, &sv_jcol, &sv_coff, &sv_ccol, nullptr, &dummy_id) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: csc_col OOB rejected");
        csc_col[0] = 0;
        csc_off[0] = 1; // != 0
        check(impulse_composite_attach_relation_csr(b, "BAD6", 0, 0, &sv_joff, &sv_jcol, &sv_coff, &sv_ccol, nullptr, &dummy_id) == IMPULSE_VM_ERR_OUT_OF_BOUNDS,
              "MCDC: csc_off[0] != 0 rejected");
        csc_off[0] = 0;

        impulse_snapshot_t* comp = nullptr;
        check(impulse_composite_build(b, &comp) == IMPULSE_VM_OK && comp != nullptr, "mcdc comp build");
        // Builder after build() must reject further calls
        check(impulse_composite_attach_domain_attr(b, 0, "late", &sv_ok, 0) == IMPULSE_VM_ERR_INVALID_OPERAND,
              "MCDC: builder after build() rejected");
        impulse_composite_builder_destroy(b);

        // Execute narrow boundary verification + reverse walk + reverse weighted SpMV + empty relation walk!
        const std::string q = R"(
            (query
              (param $seed (frontier "Cell"))
              (let ([i8v  (load-node-attr "Cell" "a_i8")]
                    [u8v  (load-node-attr "Cell" "a_u8")]
                    [i16v (load-node-attr "Cell" "a_i16")]
                    [u16v (load-node-attr "Cell" "a_u16")]
                    [i32v (load-node-attr "Cell" "a_i32")]
                    [u32v (load-node-attr "Cell" "a_u32")]
                    [f64v (load-node-attr "Cell" "a_f64")]
                    [rev_f (walk :rev "JUMP2_CSC" $seed)]
                    [rev_s (spmv :rev :max-plus "JUMP2_CSC" $seed 0.0 :edge-attr "vw" :fixpoint)]
                    [emp_f (walk :fwd "EMPTY_REL" $seed)])
                (collect :vec "i8v" i8v)
                (collect :vec "u8v" u8v)
                (collect :vec "i16v" i16v)
                (collect :vec "u16v" u16v)
                (collect :vec "i32v" i32v)
                (collect :vec "u32v" u32v)
                (collect :vec "f64v" f64v)
                (collect :frontier-ids "rev_f" rev_f)
                (collect :vec "rev_s" rev_s)
                (collect :frontier-ids "emp_f" emp_f)))
        )";
        auto c = impulse::compiler::ImpScmCompiler::compile(q, comp, true);
        impulse_vm_memory_plan_t plan{};
        check(impulse_vm_plan_memory(c.impb_bytes.data(), c.impb_bytes.size(), comp, 1u, &plan) == IMPULSE_VM_OK, "mcdc plan");
        size_t ssz = plan.guaranteed_scratch_bytes + 65536u;
        std::vector<uint8_t> sb;
        impulse_vm_workspace_t* ws = nullptr;
        check(impulse_workspace_init(alloc_aligned_128(sb, ssz), ssz, &ws) == IMPULSE_VM_OK, "mcdc ws");
        uint64_t seed_hi = 64;
        impulse_vm_param_binding_t pb{};
        pb.param_id = 0; pb.kind = IMPULSE_VM_PARAM_FRONTIER_IDS; pb.domain_id = 0; pb.count = 1; pb.data_ptr = &seed_hi;
        impulse_vm_params_t params{};
        params.binding_count = 1;
        params.bindings = &pb;
        check(impulse_vm_execute(c.impb_bytes.data(), c.impb_bytes.size(), comp, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              "MCDC: exec narrow + rev CSC + empty rel");

        impulse_vm_output_view_t ov{};
        check(impulse_vm_get_output(ws, 0, &ov) == 1 && ov.i64_data[0] == -128 && ov.i64_data[1] == 127, "MCDC: I8 sign-ext");
        check(impulse_vm_get_output(ws, 1, &ov) == 1 && ov.i64_data[0] == 255 && ov.i64_data[1] == 128, "MCDC: U8 zero-ext");
        check(impulse_vm_get_output(ws, 2, &ov) == 1 && ov.i64_data[0] == -32768 && ov.i64_data[1] == 32767, "MCDC: I16 sign-ext");
        check(impulse_vm_get_output(ws, 3, &ov) == 1 && ov.i64_data[0] == 65535, "MCDC: U16 zero-ext");
        check(impulse_vm_get_output(ws, 4, &ov) == 1 && ov.i64_data[0] == INT32_MIN &&
              ov.valid_bits != nullptr && ((ov.valid_bits[0] >> 1) & 1ULL) == 0ULL, "MCDC: nullable I32");
        check(impulse_vm_get_output(ws, 5, &ov) == 1 && static_cast<uint64_t>(ov.i64_data[0]) == 0xFFFFFFFFULL, "MCDC: U32 zero-ext");
        check(impulse_vm_get_output(ws, 6, &ov) == 1 && ov.valid_bits != nullptr && ((ov.valid_bits[0] >> 2) & 1ULL) == 0ULL,
              "MCDC: F64 NAN_AS_NULL materialized validity");
        check(impulse_vm_get_output(ws, 7, &ov) == 1 && ov.length == 1 && ov.i64_data[0] == 62,
              "MCDC: reverse walk on virtual CSC 64 -> 62");
        // Reverse DAG SpMV from 64 by 2-hops with weight 3.0 -> 32 hops to node 0 => 96.0!
        check(impulse_vm_get_output(ws, 8, &ov) == 1 && std::fabs(ov.f64_data[0] - 96.0) < 1e-12,
              "MCDC: reverse weighted SpMV on virtual CSC+csc_edge_ids == 96.0");
        check(impulse_vm_get_output(ws, 9, &ov) == 1 && ov.length == 0,
              "MCDC: empty E=0 virtual relation walk returns 0 nodes");

        // 5. Aligned result buffer MC/DC (bad magic, bad index, small cap, unaligned out_buf)
        size_t req = 0;
        check(impulse_vm_serialize_outputs_aligned(ws, nullptr, 0, &req) == IMPULSE_VM_OK, "MCDC aligned size");
        std::vector<uint8_t> ab;
        uint8_t* ptr = static_cast<uint8_t*>(alloc_aligned_128(ab, req + 64u));
        check(impulse_vm_serialize_outputs_aligned(ws, ptr + 8, req, nullptr) == IMPULSE_VM_ERR_ALIGNMENT,
              "MCDC: unaligned result_buf rejected");
        check(impulse_vm_serialize_outputs_aligned(ws, ptr, req - 1u, nullptr) == IMPULSE_VM_ERR_BUFFER_OVERFLOW,
              "MCDC: small result_buf cap rejected");
        check(impulse_vm_serialize_outputs_aligned(ws, ptr, req, &req) == IMPULSE_VM_OK, "MCDC aligned write");
        impulse_vm_output_view_t av{};
        check(impulse_vm_result_buf_get_output(ptr, req, 99, &av) == 0, "MCDC: index >= oc rejected");
        check(impulse_vm_result_buf_get_output(ptr, 32, 0, &av) == 0, "MCDC: buf_bytes < 64 rejected");
        ptr[0] ^= 0xFF; // corrupt magic
        check(impulse_vm_result_buf_get_output(ptr, req, 0, &av) == 0, "MCDC: corrupt magic rejected");

        impulse_snapshot_close(comp);
    }

    // 6. Out-of-order close UAF hardening test:
    //    Close BOTH base_snap AND attached sidecar BEFORE executing and closing comp!
    {
        fs::create_directories(dir + "/uaf_sub");
        impulse_snapshot_t* fresh_base = build_test_snapshot(dir + "/uaf_sub", N);
        std::vector<float> dvals(E, 2.0f);
        std::string dp = dir + "/uaf_delay.f32";
        write_bytes(dp, dvals.data(), dvals.size() * sizeof(float));

        impulse_sidecar_open_opts_t ropts{};
        ropts.struct_size = sizeof(ropts);
        ropts.io_mode = IMPULSE_SIDECAR_IO_MMAP;
        ropts.flags = IMPULSE_VM_PARAM_FLAG_RELATION_BOUND | IMPULSE_VM_PARAM_FLAG_NAN_REJECT;
        ropts.domain_id = 0;
        impulse_sidecar_t* sc_del = nullptr;
        check(impulse_sidecar_open_raw(dp.c_str(), IMPULSE_SIDECAR_F32, fresh_base, &ropts, &sc_del) == IMPULSE_VM_OK,
              "UAF: open edge sidecar");

        impulse_composite_builder_t* ub = nullptr;
        check(impulse_composite_builder_create(fresh_base, &ub) == IMPULSE_VM_OK, "UAF: builder create");
        check(impulse_composite_attach_edge_sidecar(ub, 0, "uaf_delay", sc_del) == IMPULSE_VM_OK, "UAF: attach edge sidecar");
        impulse_snapshot_t* ucomp = nullptr;
        check(impulse_composite_build(ub, &ucomp) == IMPULSE_VM_OK && ucomp != nullptr, "UAF: composite build");
        impulse_composite_builder_destroy(ub);

        // Close BOTH the sidecar AND the base snapshot BEFORE executing on ucomp!
        impulse_sidecar_close(sc_del);
        impulse_snapshot_close(fresh_base);

        const std::string uq = R"(
            (query (param $seed (frontier "Cell"))
              (collect :vec "arr" (spmv :fwd :max-plus "NEXT" $seed 0.0 :edge-attr "uaf_delay" :dag)))
        )";
        auto uc = impulse::compiler::ImpScmCompiler::compile(uq, ucomp, true);
        impulse_vm_memory_plan_t uplan{};
        check(impulse_vm_plan_memory(uc.impb_bytes.data(), uc.impb_bytes.size(), ucomp, 1u, &uplan) == IMPULSE_VM_OK, "UAF: plan");
        size_t ussz = uplan.guaranteed_scratch_bytes + 65536u;
        std::vector<uint8_t> usb;
        impulse_vm_workspace_t* uws = nullptr;
        check(impulse_workspace_init(alloc_aligned_128(usb, ussz), ussz, &uws) == IMPULSE_VM_OK, "UAF: ws");
        uint64_t seed0 = 0;
        impulse_vm_param_binding_t upb{};
        upb.param_id = 0; upb.kind = IMPULSE_VM_PARAM_FRONTIER_IDS; upb.domain_id = 0; upb.count = 1; upb.data_ptr = &seed0;
        impulse_vm_params_t uparams{};
        uparams.binding_count = 1; uparams.bindings = &upb;
        check(impulse_vm_execute(uc.impb_bytes.data(), uc.impb_bytes.size(), ucomp, &uparams, uws, nullptr, 0, nullptr) == IMPULSE_VM_OK,
              "UAF: execute composite after base + sidecar closed");
        impulse_vm_output_view_t uov{};
        check(impulse_vm_get_output(uws, 0, &uov) == 1 && std::fabs(uov.f64_data[64] - 128.0) < 1e-12,
              "UAF: composite result == 128.0 after base + sidecar closed");
        impulse_snapshot_close(ucomp);
    }
}

int main() {
    std::string dir = make_temp_dir();
    impulse_snapshot_t* snap = build_test_snapshot(dir, 65);

    test_f32_mmap_vs_f64_parity_and_impscm(dir, snap);
    test_frontier_walk_by_walk_roundtrip(dir, snap);
    test_negative_and_hardening(dir, snap);
    test_all_dtypes_size_nullability_matrix(dir, snap);
    test_frontier_size_matrix(dir, snap);
    test_edge_cases_all_null_zero_null_endian_mmap_coercion(dir, snap);
    test_p0_p1_subslab_relbound_alignment_spmv_weightvec_and_aligned_result(dir, snap);
    test_p2_p3_composite_snapshot_overlays_and_virtual_csr(dir, snap);
    test_mcdc_boundary_and_edge_cases(dir, snap);

    impulse_snapshot_close(snap);
    fs::remove_all(dir);
    std::cout << "test_sidecar: ALL PASSED\n";
    return 0;
}
