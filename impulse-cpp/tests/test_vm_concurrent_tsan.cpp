/**
 * @file test_vm_concurrent_tsan.cpp
 * @brief Multi-threaded TSan concurrency & blue-green snapshot lifecycle test for ImpulseVM.
 *
 * Verifies:
 *   1. Concurrent read-only ImpulseVM execution across 8 reader threads sharing a
 *      single prepared .imps snapshot (impulse_snapshot_open + impulse_vm_prepare_snapshot)
 *      with per-thread caller-owned scratch/result buffers.
 *   2. Exact deterministic outputs & ICTX v2 logical hashes across all threads for:
 *      - OP_WALK (forward + reverse)
 *      - OP_WALK_MORSEL + OP_GATHER_EDGE_ATTR + OP_MORSEL_COMMIT
 *      - OP_GATHER_NODE_ATTR + OP_REDUCE
 *      - Combined OP_WALK + OP_GATHER_NODE_ATTR + OP_WALK_MORSEL + OP_GATHER_EDGE_ATTR
 *   3. Lock-free blue-green snapshot swap lifecycle:
 *      open & prepare snapshot B -> atomic pointer swap -> hazard-pointer drain of
 *      in-flight readers on A -> impulse_snapshot_close(A) -> verify all readers
 *      observe deterministic Snapshot B results with zero data races under TSan.
 */

#include "impulse_graph.h"
#include "impulse_vm.h"
#include "vm/vm_internal.hpp"
#include "vm/vm_xxh3.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <functional>
#if !defined(_WIN32)
#include <pthread.h>
#endif

#ifdef _WIN32
#include <process.h>
#define IMP_TSAN_GETPID() _getpid()
#else
#include <unistd.h>
#define IMP_TSAN_GETPID() ::getpid()
#endif

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        std::abort(); \
    } \
} while (0)

using namespace impulse::vm;

namespace {

constexpr uint8_t kTypeI64 = 4u;
constexpr uint8_t kTypeF64 = 7u;

static uint64_t enc(uint8_t op, uint8_t flags, uint8_t subop,
                    uint8_t dst, uint8_t s1, uint8_t s2, uint8_t s3, uint32_t imm32) {
    uint64_t b0 = op;
    uint64_t b1 = static_cast<uint64_t>(((flags & 0xFu) << 4) | (subop & 0xFu));
    uint64_t b2 = static_cast<uint64_t>(((dst & 0xFu) << 4) | (s1 & 0xFu));
    uint64_t b3 = static_cast<uint64_t>(((s2 & 0xFu) << 4) | (s3 & 0xFu));
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24) | (static_cast<uint64_t>(imm32) << 32);
}

static uint32_t pack16(uint16_t lo, uint16_t hi) {
    return static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16);
}

static std::vector<uint8_t> build_impb(const std::vector<uint64_t>& words) {
    impulse_impb_header_t hdr{};
    hdr.magic = kImpbMagic;
    hdr.isa_version = kImpbVersion;
    hdr.header_flags = 0;
    hdr.max_call_depth = 16;
    hdr.code_word_count = static_cast<uint32_t>(words.size());
    hdr.const_pool_bytes = 0;
    hdr.entry_pc = 0;
    hdr.required_domains = 1;
    hdr.reserved = 0;
    hdr.program_xxh3_64 = VmXxh3::hash64(
        reinterpret_cast<const uint8_t*>(words.data()),
        words.size() * sizeof(uint64_t));

    std::vector<uint8_t> out(sizeof(hdr) + words.size() * sizeof(uint64_t));
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    std::memcpy(out.data() + sizeof(hdr), words.data(), words.size() * sizeof(uint64_t));
    return out;
}

struct ScopedFileCleanup {
    std::string path;
    explicit ScopedFileCleanup(std::string p) : path(std::move(p)) {}
    ~ScopedFileCleanup() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

static std::string make_temp_path(const char* tag) {
    std::string name = std::string("impulse_tsan_") + tag + "_" + std::to_string(IMP_TSAN_GETPID()) + ".imps";
    return (std::filesystem::temp_directory_path() / name).string();
}

/**
 * Builds a small deterministic .imps snapshot with:
 *   - Domain 0 ("Node"): 8 nodes
 *     - attr 0 ("score"): f64[8]
 *     - attr 1 ("rank"):  i64[8]
 *   - Relation 0 ("LINK", dom 0 -> dom 0): CSR + CSC (both present)
 *     - attr 0 ("weight"): f64[edge_count]
 */
static void write_test_snapshot(const std::string& path, bool variant_b) {
    constexpr uint32_t kNodes = 8;
    // Variant A: ring + chords (12 edges)
    // Variant B: shifted ring + different chords (12 edges, distinct weights/scores)
    const uint32_t csr_off_a[kNodes + 1] = {0, 2, 3, 5, 6, 8, 9, 11, 12};
    const uint32_t csr_col_a[12] = {1, 2, 2, 3, 4, 4, 5, 6, 6, 7, 0, 0};

    const uint32_t csr_off_b[kNodes + 1] = {0, 1, 3, 4, 6, 7, 9, 10, 12};
    const uint32_t csr_col_b[12] = {3, 0, 4, 5, 1, 6, 7, 2, 7, 0, 1, 3};

    const uint32_t* csr_off = variant_b ? csr_off_b : csr_off_a;
    const uint32_t* csr_col = variant_b ? csr_col_b : csr_col_a;
    constexpr uint32_t kEdges = 12;

    // Build CSC from CSR
    uint32_t csc_off[kNodes + 1] = {};
    for (uint32_t e = 0; e < kEdges; ++e) {
        csc_off[csr_col[e] + 1u]++;
    }
    for (uint32_t v = 0; v < kNodes; ++v) {
        csc_off[v + 1u] += csc_off[v];
    }
    uint32_t cur[kNodes];
    std::memcpy(cur, csc_off, sizeof(cur));
    uint32_t csc_col[kEdges] = {};
    for (uint32_t u = 0; u < kNodes; ++u) {
        for (uint32_t e = csr_off[u]; e < csr_off[u + 1u]; ++e) {
            uint32_t v = csr_col[e];
            csc_col[cur[v]++] = u;
        }
    }

    double scores[kNodes];
    int64_t ranks[kNodes];
    for (uint32_t i = 0; i < kNodes; ++i) {
        scores[i] = variant_b ? (100.0 + static_cast<double>(i) * 3.5)
                              : (10.0 + static_cast<double>(i) * 1.25);
        ranks[i] = variant_b ? (1000LL + static_cast<int64_t>(i) * 7LL)
                             : (100LL + static_cast<int64_t>(i) * 5LL);
    }
    double weights[kEdges];
    for (uint32_t e = 0; e < kEdges; ++e) {
        weights[e] = variant_b ? (2.5 + static_cast<double>(e) * 0.75)
                               : (0.5 + static_cast<double>(e) * 0.25);
    }

    impulse_writer_t* w = impulse_writer_create(path.c_str(), 0);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, 1, "Node") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, kNodes) == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_dense_id_width(w, 0, 4) == IMPULSE_OK);
    CHECK(impulse_writer_add_domain_attribute(
        w, 0, "score", kTypeF64, 1, scores, sizeof(scores), nullptr, 0) == IMPULSE_OK);
    CHECK(impulse_writer_add_domain_attribute(
        w, 0, "rank", kTypeI64, 1, ranks, sizeof(ranks), nullptr, 0) == IMPULSE_OK);

    CHECK(impulse_writer_add_relation_ex(
        w, 0, 0, IMPULSE_ENC_RAW, 4, 4, kNodes, kEdges,
        0,
        csr_off, (kNodes + 1u) * sizeof(uint32_t),
        csr_col, kEdges * sizeof(uint32_t),
        csc_off, sizeof(csc_off),
        csc_col, sizeof(csc_col),
        nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
    CHECK(impulse_writer_set_metadata(w, "relation.0.name", "LINK") == IMPULSE_OK);
    CHECK(impulse_writer_add_attribute(
        w, 0, "weight", kTypeF64, 1, weights, sizeof(weights), nullptr, 0) == IMPULSE_OK);
    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);
}

struct QueryBundle {
    std::vector<uint8_t> q_walk;        // OP_WALK (fwd + rev)
    std::vector<uint8_t> q_node_attr;   // OP_GATHER_NODE_ATTR + OP_REDUCE
    std::vector<uint8_t> q_morsel_edge; // OP_WALK_MORSEL + OP_GATHER_EDGE_ATTR + OP_MORSEL_COMMIT
    std::vector<uint8_t> q_combined;    // OP_WALK + OP_GATHER_NODE_ATTR + OP_WALK_MORSEL + OP_GATHER_EDGE_ATTR
};

static QueryBundle build_queries() {
    QueryBundle qb;

    // Query 0: OP_WALK forward 1-hop from all-span, then reverse 1-hop, collect card
    {
        std::vector<uint64_t> words = {
            enc(static_cast<uint8_t>(Opcode::OP_INIT_DOMAIN_SPAN), 0, 0, 0, 0, 0, 0, 0),            // INIT_DOMAIN_SPAN F0, dom=0
            enc(static_cast<uint8_t>(Opcode::OP_WALK), 0, subop::kWALK_FWD, 1, 0, 0, 0, 0),         // WALK.fwd F1, F0, rel=0
            enc(static_cast<uint8_t>(Opcode::OP_WALK), 0, subop::kWALK_REV, 2, 1, 0, 0, 0),         // WALK.rev F2, F1, rel=0
            enc(static_cast<uint8_t>(Opcode::OP_SET_CARDINALITY), 0, 0, 1, 2, 0, 0, 0),             // SET_CARDINALITY R1, F2
            enc(static_cast<uint8_t>(Opcode::OP_HALT), 0, 0, 0, 0, 0, 0, 0),                        // HALT
        };
        qb.q_walk = build_impb(words);
    }

    // Query 1: OP_GATHER_NODE_ATTR (score f64, attr 0) + OP_GATHER_NODE_ATTR (rank i64, attr 1) + OP_VEC_REDUCE
    {
        std::vector<uint64_t> words = {
            enc(static_cast<uint8_t>(Opcode::OP_INIT_DOMAIN_SPAN), 0, 0, 0, 0, 0, 0, 0),                      // INIT_DOMAIN_SPAN F0, dom=0
            enc(static_cast<uint8_t>(Opcode::OP_SET_CONVERT), 0, 0, 0, 0, 0, 0, 0),                           // SET_CONVERT.f2v_ids V0, F0
            enc(static_cast<uint8_t>(Opcode::OP_GATHER_NODE_ATTR), 0, 0, 1, 0, 0, 0, pack16(0, 0)),           // GATHER_NODE_ATTR.vec V1, V0, dom=0, attr=0 (score)
            enc(static_cast<uint8_t>(Opcode::OP_GATHER_NODE_ATTR), 0, 0, 2, 0, 0, 0, pack16(0, 1)),           // GATHER_NODE_ATTR.vec V2, V0, dom=0, attr=1 (rank)
            enc(static_cast<uint8_t>(Opcode::OP_VEC_REDUCE), 0, subop::kVEC_REDUCE_SUM, 1, 1, 0, 0, 0),       // VEC_REDUCE.sum R1, V1
            enc(static_cast<uint8_t>(Opcode::OP_VEC_REDUCE), 0, subop::kVEC_REDUCE_SUM, 2, 2, 0, 0, 0),       // VEC_REDUCE.sum R2, V2
            enc(static_cast<uint8_t>(Opcode::OP_HALT), 0, 0, 0, 0, 0, 0, 0),                                  // HALT
        };
        qb.q_node_attr = build_impb(words);
    }

    // Query 2: OP_WALK_MORSEL + OP_GATHER_EDGE_ATTR + OP_MORSEL_COMMIT (scatter_add) + OP_VEC_REDUCE
    {
        std::vector<uint64_t> words = {
            enc(static_cast<uint8_t>(Opcode::OP_INIT_DOMAIN_SPAN), 0, 0, 0, 0, 0, 0, 0),                              // 0: INIT_DOMAIN_SPAN F0, dom=0
            enc(static_cast<uint8_t>(Opcode::OP_VEC_INIT), 0, subop::kVEC_INIT_DOM_F64, 0, 0, 0, 0, pack16(0, 0)),    // 1: VEC_INIT.dom_f64 V0, dom=0 (zeros)
            enc(static_cast<uint8_t>(Opcode::OP_WALK_MORSEL), 0, 0, 0, 0, 0, 0, pack16(0, 3)),                        // 2: WALK_MORSEL.fwd F0, rel=0, end_off=3 (-> pc 5)
            enc(static_cast<uint8_t>(Opcode::OP_GATHER_EDGE_ATTR), 0, 0, 12, 10, 0, 0, pack16(0, 0)),                 // 3: GATHER_EDGE_ATTR.vec M4(V12), M2(V10), rel=0, attr=0
            enc(static_cast<uint8_t>(Opcode::OP_MORSEL_COMMIT), 0, subop::kMORSEL_COMMIT_SCATTER_ADD, 0, 9, 12, 0, 0),// 4: MORSEL_COMMIT.scatter_add V0, M1(V9), M4(V12)
            enc(static_cast<uint8_t>(Opcode::OP_MORSEL_END), 0, 0, 0, 0, 0, 0, pack16(0, 3)),                         // 5: MORSEL_END (end_off=3)
            enc(static_cast<uint8_t>(Opcode::OP_VEC_REDUCE), 0, subop::kVEC_REDUCE_SUM, 1, 0, 0, 0, 0),               // 6: VEC_REDUCE.sum R1, V0
            enc(static_cast<uint8_t>(Opcode::OP_HALT), 0, 0, 0, 0, 0, 0, 0),                                          // 7: HALT
        };
        qb.q_morsel_edge = build_impb(words);
    }

    // Query 3: Combined OP_WALK + OP_GATHER_NODE_ATTR + OP_WALK_MORSEL + OP_GATHER_EDGE_ATTR
    {
        std::vector<uint64_t> words = {
            enc(static_cast<uint8_t>(Opcode::OP_INIT_DOMAIN_SPAN), 0, 0, 0, 0, 0, 0, 0),                              // 0: INIT_DOMAIN_SPAN F0, dom=0
            enc(static_cast<uint8_t>(Opcode::OP_WALK), 0, subop::kWALK_FWD, 1, 0, 0, 0, 0),                           // 1: WALK.fwd F1, F0, rel=0
            enc(static_cast<uint8_t>(Opcode::OP_VEC_INIT), 0, subop::kVEC_INIT_DOM_F64, 0, 0, 0, 0, pack16(0, 0)),    // 2: VEC_INIT.dom_f64 V0, dom=0
            enc(static_cast<uint8_t>(Opcode::OP_WALK_MORSEL), 0, 0, 0, 1, 0, 0, pack16(0, 5)),                        // 3: WALK_MORSEL.fwd F1, rel=0, end_off=5 (-> pc 8)
            enc(static_cast<uint8_t>(Opcode::OP_GATHER_NODE_ATTR), 0, 0, 11, 8, 0, 0, pack16(0, 0)),                  // 4: GATHER_NODE_ATTR.vec M3(V11), M0(V8), dom=0, attr=0
            enc(static_cast<uint8_t>(Opcode::OP_GATHER_EDGE_ATTR), 0, 0, 12, 10, 0, 0, pack16(0, 0)),                 // 5: GATHER_EDGE_ATTR.vec M4(V12), M2(V10), rel=0, attr=0
            enc(static_cast<uint8_t>(Opcode::OP_VEC_MATH_ARITH), 0, 0, 13, 11, 12, 0, 0),                             // 6: VEC_MATH_ARITH.add M5(V13), M3(V11), M4(V12)
            enc(static_cast<uint8_t>(Opcode::OP_MORSEL_COMMIT), 0, subop::kMORSEL_COMMIT_SCATTER_ADD, 0, 9, 13, 0, 0),// 7: MORSEL_COMMIT.scatter_add V0, M1(V9), M5(V13)
            enc(static_cast<uint8_t>(Opcode::OP_MORSEL_END), 0, 0, 0, 0, 0, 0, pack16(0, 5)),                         // 8: MORSEL_END (end_off=5)
            enc(static_cast<uint8_t>(Opcode::OP_VEC_REDUCE), 0, subop::kVEC_REDUCE_SUM, 1, 0, 0, 0, 0),               // 9: VEC_REDUCE.sum R1, V0
            enc(static_cast<uint8_t>(Opcode::OP_HALT), 0, 0, 0, 0, 0, 0, 0),                                          // 10: HALT
        };
        qb.q_combined = build_impb(words);
    }

    // Validate every compiled query up front
    CHECK(impulse_vm_validate(qb.q_walk.data(), qb.q_walk.size()).status == IMPULSE_VM_OK);
    CHECK(impulse_vm_validate(qb.q_node_attr.data(), qb.q_node_attr.size()).status == IMPULSE_VM_OK);
    CHECK(impulse_vm_validate(qb.q_morsel_edge.data(), qb.q_morsel_edge.size()).status == IMPULSE_VM_OK);
    CHECK(impulse_vm_validate(qb.q_combined.data(), qb.q_combined.size()).status == IMPULSE_VM_OK);
    return qb;
}

struct QueryResult {
    uint64_t logical_hash = 0;
    uint64_t r1_raw = 0;
};

static QueryResult run_one_query(const std::vector<uint8_t>& impb,
                                 const impulse_snapshot_t* snap,
                                 impulse_vm_workspace_t* ws,
                                 uint8_t* result_buf,
                                 size_t result_cap) {
    size_t out_bytes = 0;
    impulse_vm_status_t st = impulse_vm_execute(
        impb.data(), impb.size(), snap, nullptr, ws, result_buf, result_cap, &out_bytes);
    if (st != IMPULSE_VM_OK) {
        std::fprintf(stderr,
            "impulse_vm_execute failed: st=%d (%s) pc=%u arena_pos=%zu arena_mark=%zu arena_cap=%zu\n",
            static_cast<int>(st), impulse_vm_status_string(st),
            ws->state.pc, ws->arena.pos, ws->arena.mark, ws->arena.cap);
    }
    CHECK(st == IMPULSE_VM_OK);
    CHECK(ws->arena.mark == 0u);
    impulse_vm_ictx_v2_t digest = impulse_vm_compute_ictx_v2(ws);
    const impulse_vm_state_t* state = impulse_vm_get_state(ws);
    CHECK(state != nullptr);
    return {digest.logical_hash, state->r_regs[1]};
}

struct ThreadBuffers {
    static constexpr size_t kScratchBytes = 256u * 1024u;
    static constexpr size_t kResultBytes  = 16u * 1024u;
    alignas(128) uint8_t scratch[kScratchBytes];
    alignas(64)  uint8_t result[kResultBytes];
    impulse_vm_workspace_t* ws = nullptr;

    void init() {
        CHECK(impulse_workspace_init(scratch, kScratchBytes, &ws) == IMPULSE_VM_OK);
        CHECK(ws != nullptr);
    }
};

struct SnapshotSlot {
    impulse_snapshot_t* snap = nullptr;
    QueryResult golden[4]{};
    int id = 0;
};

static void compute_golden(SnapshotSlot& slot, const QueryBundle& qb) {
    auto bufs = std::make_unique<ThreadBuffers>();
    bufs->init();
    const std::vector<uint8_t>* progs[4] = {&qb.q_walk, &qb.q_node_attr, &qb.q_morsel_edge, &qb.q_combined};
    for (int i = 0; i < 4; ++i) {
        slot.golden[i] = run_one_query(*progs[i], slot.snap, bufs->ws, bufs->result, ThreadBuffers::kResultBytes);
    }
}

struct LargeStackThread {
#if !defined(_WIN32)
    pthread_t handle{};
    bool joined = true;
    static void* trampoline(void* arg) {
        std::unique_ptr<std::function<void()>> fn(static_cast<std::function<void()>*>(arg));
        (*fn)();
        return nullptr;
    }
    explicit LargeStackThread(std::function<void()> fn) : joined(false) {
        pthread_attr_t attr;
        CHECK(pthread_attr_init(&attr) == 0);
        CHECK(pthread_attr_setstacksize(&attr, 4u * 1024u * 1024u) == 0);
        auto* heap_fn = new std::function<void()>(std::move(fn));
        int rc = pthread_create(&handle, &attr, &trampoline, heap_fn);
        pthread_attr_destroy(&attr);
        CHECK(rc == 0);
    }
    LargeStackThread(LargeStackThread&& o) noexcept : handle(o.handle), joined(o.joined) { o.joined = true; }
    LargeStackThread(const LargeStackThread&) = delete;
    void join() {
        if (!joined) {
            CHECK(pthread_join(handle, nullptr) == 0);
            joined = true;
        }
    }
    ~LargeStackThread() { join(); }
#else
    std::thread th;
    explicit LargeStackThread(std::function<void()> fn) : th(std::move(fn)) {}
    LargeStackThread(LargeStackThread&&) noexcept = default;
    void join() { if (th.joinable()) th.join(); }
#endif
};

} // namespace

int main() {
    const std::string path_a = make_temp_path("snapA");
    const std::string path_b = make_temp_path("snapB");
    ScopedFileCleanup clean_a(path_a);
    ScopedFileCleanup clean_b(path_b);

    write_test_snapshot(path_a, false);
    write_test_snapshot(path_b, true);

    QueryBundle qb = build_queries();
    const std::vector<uint8_t>* progs[4] = {&qb.q_walk, &qb.q_node_attr, &qb.q_morsel_edge, &qb.q_combined};

    // Open and prepare Snapshot A
    impulse_status_t st = IMPULSE_OK;
    SnapshotSlot slot_a{};
    slot_a.id = 1;
    slot_a.snap = impulse_snapshot_open(path_a.c_str(), &st);
    if (!slot_a.snap || st != IMPULSE_OK) {
        std::fprintf(stderr, "impulse_snapshot_open(%s) failed: st=%d err=%s\n",
                     path_a.c_str(), static_cast<int>(st), impulse_get_last_error());
    }
    CHECK(slot_a.snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_vm_prepare_snapshot(slot_a.snap) == IMPULSE_VM_OK);
    compute_golden(slot_a, qb);

    // Phase 1: 8 concurrent reader threads hammering Snapshot A
    {
        constexpr size_t kThreads = 8;
        constexpr int kIters = 150;
        std::atomic<uint64_t> total_execs{0};
        std::vector<LargeStackThread> workers;
        workers.reserve(kThreads);

        for (size_t t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t]() {
                auto bufs = std::make_unique<ThreadBuffers>();
                bufs->init();
                for (int iter = 0; iter < kIters; ++iter) {
                    int qi = static_cast<int>((static_cast<size_t>(iter) + t) & 3u);
                    QueryResult res = run_one_query(*progs[qi], slot_a.snap, bufs->ws, bufs->result, ThreadBuffers::kResultBytes);
                    CHECK(res.logical_hash == slot_a.golden[qi].logical_hash);
                    CHECK(res.r1_raw == slot_a.golden[qi].r1_raw);
                    total_execs.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& th : workers) th.join();
        CHECK(total_execs.load(std::memory_order_acquire) == kThreads * static_cast<size_t>(kIters));
    }

    // Phase 2: Blue-Green Swap Lifecycle
    // Readers concurrently query active_slot via hazard pointers while main thread
    // opens & prepares Snapshot B, atomically swaps active_slot A -> B, drains all
    // readers referencing A, closes A, and verifies all readers run cleanly on B.
    {
        constexpr size_t kSwapThreads = 6;
        std::atomic<SnapshotSlot*> active_slot{&slot_a};
        std::atomic<SnapshotSlot*> hazard[kSwapThreads];
        for (size_t t = 0; t < kSwapThreads; ++t) {
            hazard[t].store(nullptr, std::memory_order_relaxed);
        }
        std::atomic<bool> stop_flag{false};
        std::atomic<uint64_t> seen_a[kSwapThreads];
        std::atomic<uint64_t> seen_b[kSwapThreads];
        for (size_t t = 0; t < kSwapThreads; ++t) {
            seen_a[t].store(0, std::memory_order_relaxed);
            seen_b[t].store(0, std::memory_order_relaxed);
        }

        std::vector<LargeStackThread> readers;
        readers.reserve(kSwapThreads);
        for (size_t t = 0; t < kSwapThreads; ++t) {
            readers.emplace_back([&, t]() {
                auto bufs = std::make_unique<ThreadBuffers>();
                bufs->init();
                uint64_t iter = 0;
                while (!stop_flag.load(std::memory_order_acquire) ||
                       seen_b[t].load(std::memory_order_relaxed) < 20u) {
                    // Acquire hazard pointer on active slot
                    SnapshotSlot* s = nullptr;
                    for (;;) {
                        s = active_slot.load(std::memory_order_seq_cst);
                        hazard[t].store(s, std::memory_order_seq_cst);
                        if (active_slot.load(std::memory_order_seq_cst) == s) break;
                    }

                    int qi = static_cast<int>((iter + t) & 3u);
                    QueryResult res = run_one_query(*progs[qi], s->snap, bufs->ws, bufs->result, ThreadBuffers::kResultBytes);
                    CHECK(res.logical_hash == s->golden[qi].logical_hash);
                    CHECK(res.r1_raw == s->golden[qi].r1_raw);

                    if (s->id == 1) {
                        seen_a[t].fetch_add(1, std::memory_order_relaxed);
                    } else {
                        seen_b[t].fetch_add(1, std::memory_order_relaxed);
                    }

                    // Release hazard pointer
                    hazard[t].store(nullptr, std::memory_order_release);
                    ++iter;
                }
            });
        }

        // Let readers run on Snapshot A first
        while (true) {
            bool all_started = true;
            for (size_t t = 0; t < kSwapThreads; ++t) {
                if (seen_a[t].load(std::memory_order_relaxed) < 10u) {
                    all_started = false;
                    break;
                }
            }
            if (all_started) break;
            std::this_thread::yield();
        }

        // Open and prepare Snapshot B while readers are active on Snapshot A
        SnapshotSlot slot_b{};
        slot_b.id = 2;
        slot_b.snap = impulse_snapshot_open(path_b.c_str(), &st);
        CHECK(slot_b.snap != nullptr && st == IMPULSE_OK);
        CHECK(impulse_vm_prepare_snapshot(slot_b.snap) == IMPULSE_VM_OK);
        compute_golden(slot_b, qb);
        // Confirm Snapshot B produces distinct results from Snapshot A
        CHECK(slot_b.golden[1].logical_hash != slot_a.golden[1].logical_hash);
        CHECK(slot_b.golden[2].logical_hash != slot_a.golden[2].logical_hash);

        // Atomic swap A -> B
        active_slot.store(&slot_b, std::memory_order_seq_cst);

        // Drain all readers referencing slot_a
        for (;;) {
            bool any_on_a = false;
            for (size_t t = 0; t < kSwapThreads; ++t) {
                if (hazard[t].load(std::memory_order_seq_cst) == &slot_a) {
                    any_on_a = true;
                    break;
                }
            }
            if (!any_on_a) break;
            std::this_thread::yield();
        }

        // Safe to close Snapshot A while readers continue hammering Snapshot B
        impulse_snapshot_close(slot_a.snap);
        slot_a.snap = nullptr;

        // Let readers execute on Snapshot B, then signal stop
        while (true) {
            bool all_on_b = true;
            for (size_t t = 0; t < kSwapThreads; ++t) {
                if (seen_b[t].load(std::memory_order_relaxed) < 40u) {
                    all_on_b = false;
                    break;
                }
            }
            if (all_on_b) break;
            std::this_thread::yield();
        }
        stop_flag.store(true, std::memory_order_release);
        for (auto& th : readers) th.join();

        for (size_t t = 0; t < kSwapThreads; ++t) {
            CHECK(seen_a[t].load(std::memory_order_acquire) >= 10u);
            CHECK(seen_b[t].load(std::memory_order_acquire) >= 40u);
        }

        impulse_snapshot_close(slot_b.snap);
        slot_b.snap = nullptr;
    }

    std::printf("test_vm_concurrent_tsan: PASS (8-thread concurrent read + 6-thread blue-green swap)\n");
    return 0;
}
