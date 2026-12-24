/**
 * @file test_vm.cpp
 * @brief Native C++20 unit & invariant tests for ImpulseVM v0.11.0 (M3).
 *
 * Verifies:
 *   1. Exact 256B / 64B-aligned impulse_vm_state_t C-ABI layout.
 *   2. Canonical XXH3-64 known-answer test vectors.
 *   3. Caller-owned workspace alignment, overflow, and CAS non-reentrancy guards.
 *   4. Zero-allocation hot-path execution (0 heap allocations during execute).
 *   5. Pillar 1 scalar/control/window/spill invariants.
 */
#include "impulse_graph.h"
#include "impulse_vm.h"
#include "vm/vm_internal.hpp"
#include "vm/vm_xxh3.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        std::abort(); \
    } \
} while (0)

using namespace impulse::vm;

static std::atomic<size_t> g_alloc_count{0};
static std::atomic<bool>   g_track_allocs{false};

#if defined(__SANITIZE_THREAD__)
#define IMPULSE_TEST_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define IMPULSE_TEST_TSAN 1
#endif
#endif

#if defined(__SANITIZE_ADDRESS__)
#define IMPULSE_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define IMPULSE_TEST_ASAN 1
#endif
#endif

#if !defined(IMPULSE_TEST_TSAN) && !defined(IMPULSE_TEST_ASAN)
void* operator new(size_t sz) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    void* p = std::malloc(sz == 0 ? 1 : sz);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p) noexcept {
    std::free(p);
}

void operator delete(void* p, size_t) noexcept {
    std::free(p);
}
#endif

static uint64_t enc(uint8_t op, uint8_t flags, uint8_t subop,
                    uint8_t dst, uint8_t s1, uint8_t s2, uint8_t s3, uint32_t imm32) {
    uint64_t b0 = op;
    uint64_t b1 = static_cast<uint64_t>(((flags & 0xFu) << 4) | (subop & 0xFu));
    uint64_t b2 = static_cast<uint64_t>(((dst & 0xFu) << 4) | (s1 & 0xFu));
    uint64_t b3 = static_cast<uint64_t>(((s2 & 0xFu) << 4) | (s3 & 0xFu));
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24) | (static_cast<uint64_t>(imm32) << 32);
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
    hdr.required_domains = 0;
    hdr.reserved = 0;
    hdr.program_xxh3_64 = VmXxh3::hash64(
        reinterpret_cast<const uint8_t*>(words.data()),
        words.size() * sizeof(uint64_t));

    std::vector<uint8_t> out(sizeof(hdr) + words.size() * sizeof(uint64_t));
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    std::memcpy(out.data() + sizeof(hdr), words.data(), words.size() * sizeof(uint64_t));
    return out;
}

static void test_xxh3_known_answers() {
    // Official xxHash v0.8.2 XXH3_64bits("") == 0x2d06800538d394c2
    uint64_t h0 = VmXxh3::hash64(nullptr, 0);
    CHECK(h0 == 0x2d06800538d394c2ULL);

    // Sanity across all length regimes (1..3, 4..8, 9..16, 17..128, 129..240, >240)
    uint8_t buf[1024];
    for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    uint64_t h_short = VmXxh3::hash64_with_seed(buf, 3, 0x494D505630313130ULL);
    uint64_t h_mid   = VmXxh3::hash64_with_seed(buf, 160, 0x494D505630313130ULL);
    uint64_t h_long  = VmXxh3::hash64_with_seed(buf, 1024, 0x494D505630313130ULL);
    CHECK(h_short != 0 && h_mid != 0 && h_long != 0);
    CHECK(h_short != h_mid && h_mid != h_long);
}

static void test_workspace_guards_and_zero_malloc() {
    alignas(128) static uint8_t raw[1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;

    // 1. Misaligned scratch_buf rejected
    CHECK(impulse_workspace_init(raw + 16, sizeof(raw) - 16, &ws) == IMPULSE_VM_ERR_INVALID_OPERAND);
    // 2. Undersized scratch_buf rejected
    CHECK(impulse_workspace_init(raw, 512, &ws) == IMPULSE_VM_ERR_BUFFER_OVERFLOW);
    // 3. Valid 128B-aligned init succeeds
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);
    CHECK(ws != nullptr);

    // Build simple Pillar 1 program: R0 = 10; R1 = 32; R2 = R0 + R1; HALT
    std::vector<uint64_t> words = {
        enc(0x05, 0, 0, 0, 0, 0, 0, 10),
        enc(0x05, 0, 0, 1, 0, 0, 0, 32),
        enc(0x0C, 0, 0, 2, 0, 1, 0, 0),
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    auto impb = build_impb(words);

    // 4. Memory planner
    impulse_vm_memory_plan_t plan{};
    CHECK(impulse_vm_plan_memory(impb.data(), impb.size(), nullptr, 1, &plan) == IMPULSE_VM_OK);
    CHECK(plan.min_scratch_bytes > 0 && plan.guaranteed_scratch_bytes >= plan.min_scratch_bytes);

    // 5. Misaligned result_buf rejected
    alignas(64) uint8_t res_buf[1024];
    size_t res_bytes = 0;
    CHECK(impulse_vm_execute(impb.data(), impb.size(), nullptr, nullptr, ws,
                                  res_buf + 8, sizeof(res_buf) - 8, &res_bytes)
           == IMPULSE_VM_ERR_INVALID_OPERAND);

    // 6. Non-reentrancy CAS guard
    ws->in_use.store(1u, std::memory_order_relaxed);
    CHECK(execute_words_internal(words.data(), words.size(), nullptr, *ws, 1000)
           == IMPULSE_VM_ERR_INVALID_OPERAND);
    ws->in_use.store(0u, std::memory_order_relaxed);

    // 7. Zero-malloc hot-path verification (direct words execution after validation)
    ws->reset_execution_state();
    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    uint64_t r_before = g_alloc_count.load(std::memory_order_relaxed);
    for (int iter = 0; iter < 10; ++iter) {
        ws->reset_execution_state();
        CHECK(execute_words_internal(words.data(), words.size(), nullptr, *ws, 1000, 0u, true) == IMPULSE_VM_OK);
        CHECK(ws->read_r_raw(2) == 42ULL);
    }
    uint64_t r_after = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs.store(false, std::memory_order_relaxed);
    CHECK(r_after == r_before);

    // 8. End-to-end C-ABI execute
    CHECK(impulse_vm_execute(impb.data(), impb.size(), nullptr, nullptr, ws,
                                  res_buf, sizeof(res_buf), &res_bytes) == IMPULSE_VM_OK);
    const impulse_vm_state_t* st = impulse_vm_get_state(ws);
    CHECK(st != nullptr);
    CHECK(st->r_regs[2] == 42ULL);
    CHECK(st->pc == 3u);
    impulse_vm_ictx_v2_t d1 = impulse_vm_compute_ictx_v2(ws);
    impulse_vm_ictx_v2_t d2 = impulse_vm_compute_ictx_v2(ws);
    CHECK(d1.logical_hash == d2.logical_hash && d1.physical_hash == d2.physical_hash);
}

static void test_swe_sweep_p1_regressions() {
    alignas(128) static uint8_t raw[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);

    // Finding #1: impulse_vm_execute must check in_use CAS BEFORE mutating workspace
    std::vector<uint64_t> simple = {
        enc(0x05, 0, 0, 0, 0, 0, 0, 7),
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    auto simple_impb = build_impb(simple);
    ws->state.pc = 99u;
    ws->status = IMPULSE_VM_ERR_TRAP;
    ws->in_use.store(1u, std::memory_order_relaxed);
    alignas(64) uint8_t res_buf[256];
    size_t res_bytes = 0;
    CHECK(impulse_vm_execute(simple_impb.data(), simple_impb.size(), nullptr, nullptr, ws,
                                 res_buf, sizeof(res_buf), &res_bytes) == IMPULSE_VM_ERR_INVALID_OPERAND);
    // Workspace state must NOT have been clobbered!
    CHECK(ws->state.pc == 99u);
    CHECK(ws->status == IMPULSE_VM_ERR_TRAP);
    ws->in_use.store(0u, std::memory_order_relaxed);

    // Finding #2a: .impb hdr.entry_pc must be respected at execution
    std::vector<uint64_t> entry_prog = {
        enc(0x05, 0, 0, 0, 0, 0, 0, 111), // pc=0 (skipped)
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),   // pc=1
        enc(0x05, 0, 0, 0, 0, 0, 0, 222), // pc=2 (entry_pc)
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),   // pc=3
    };
    auto entry_impb = build_impb(entry_prog);
    {
        impulse_impb_header_t hdr{};
        std::memcpy(&hdr, entry_impb.data(), sizeof(hdr));
        hdr.entry_pc = 2u;
        std::memcpy(entry_impb.data(), &hdr, sizeof(hdr));
    }
    CHECK(impulse_vm_execute(entry_impb.data(), entry_impb.size(), nullptr, nullptr, ws,
                                 res_buf, sizeof(res_buf), &res_bytes) == IMPULSE_VM_OK);
    CHECK(impulse_vm_get_state(ws)->r_regs[0] == 222ULL);

    // Finding #2b: .impb hdr.max_call_depth enforced at runtime
    std::vector<uint64_t> call_prog = {
        enc(0x12, 0, 0, 0, 0, 0, 0, 2), // pc=0: CALL +2
        enc(0x00, 0, 0, 0, 0, 0, 0, 0), // pc=1: HALT
        enc(0x13, 0, 0, 0, 0, 0, 0, 0), // pc=2: RET
    };
    auto call_impb = build_impb(call_prog);
    {
        impulse_impb_header_t hdr{};
        std::memcpy(&hdr, call_impb.data(), sizeof(hdr));
        hdr.max_call_depth = 0u;
        std::memcpy(call_impb.data(), &hdr, sizeof(hdr));
    }
    CHECK(impulse_vm_execute(call_impb.data(), call_impb.size(), nullptr, nullptr, ws,
                                 res_buf, sizeof(res_buf), &res_bytes) == IMPULSE_VM_ERR_STACK_OVERFLOW);

    // Finding #9: entry_pc pointing to 0xFF OP_EXTENSION_PAYLOAD rejected by validator
    std::vector<uint64_t> ext_prog = {
        enc(0x05, 0x8, 4, 0, 0, 0, 0, 1), // pc=0: LOAD_CONST.i64.ext
        encode_extension_word(0),          // pc=1: 0xFF
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),   // pc=2: HALT
    };
    auto ext_impb = build_impb(ext_prog);
    {
        impulse_impb_header_t hdr{};
        std::memcpy(&hdr, ext_impb.data(), sizeof(hdr));
        hdr.entry_pc = 1u;
        std::memcpy(ext_impb.data(), &hdr, sizeof(hdr));
    }
    CHECK(impulse_vm_validate(ext_impb.data(), ext_impb.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // Wave 5 normative spec: OP_STABLE_CHECK.vec_l1 converts kVecTagU64 as unsigned uint64_t (matching spec/OCaml/Java)
    ws->reset_execution_state();
    int64_t u64_a[1] = {static_cast<int64_t>(0xFFFFFFFFFFFFFFFFULL)}; // UINT64_MAX -> 2^64
    int64_t u64_b[1] = {0};
    uint64_t vbits[1] = {1ULL};
    VmVector va{};
    va.elem_tag = kVecTagU64;
    va.length = 1;
    va.i64_data = u64_a;
    va.valid_bits = vbits;
    VmVector vb{};
    vb.elem_tag = kVecTagU64;
    vb.length = 1;
    vb.i64_data = u64_b;
    vb.valid_bits = vbits;
    ws->v_regs[0] = &va;
    ws->v_regs[1] = &vb;
    double eps = 2.0;
    uint64_t eps_bits = 0;
    std::memcpy(&eps_bits, &eps, 8);
    ws->write_r(2, static_cast<uint8_t>(ScalarType::SCALAR_F64), eps_bits);
    uint64_t stable_prog[2] = {
        enc(0x27, 0, 1, 3, 0, 1, 2, 0), // STABLE_CHECK.vec_l1 R3, V0, V1, R2
        enc(0x00, 0, 0, 0, 0, 0, 0, 0), // HALT
    };
    CHECK(execute_words_internal(stable_prog, 2, nullptr, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    double diff = 0.0;
    std::memcpy(&diff, &ws->state.r_regs[3], 8);
    CHECK(diff == 18446744073709551616.0); // |2^64 - 0.0| == 2^64 (unsigned U64 -> f64)
    CHECK(!ws->flag_st());

    // Finding #7: load_frontier_ids .accum on kTierAllSpan must recompute tier with is_all_span=false
    ws->reset_execution_state();
    uint64_t dom_cards[1] = {4ULL};
    VmSnapshotView snap{};
    snap.domain_cards = dom_cards;
    snap.domain_count = 1u;
    ws->f_regs[0].reset_empty(0u, 4ULL);
    ws->f_regs[0].tier = kTierAllSpan;
    ws->f_regs[0].cached_card = 4;
    ws->set_f_init(0, true);
    uint64_t f_ids[1] = {1ULL};
    ws->const_pool[0] = {ConstPoolKind::Frontier, 0u, nullptr, f_ids, 1u, {}};
    ws->const_pool_count = 1u;
    uint64_t lcp_prog[2] = {
        enc(0x06, FLAG_ACCUM, 1, 0, 0, 0, 0, 0), // LOAD_CONST_POOL.frontier.accum F0, pool=0, dom=0
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),          // HALT
    };
    CHECK(execute_words_internal(lcp_prog, 2, &snap, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    CHECK(ws->f_regs[0].tier == kTier0Inline);
    CHECK(ws->f_regs[0].node_count == 4u);

    // Finding #10: VmFrontier::init_from_sorted_ids with know_card=false still caches card for Tier0_inline
    uint32_t small_ids[2] = {0u, 2u};
    CHECK(ws->f_regs[1].init_from_sorted_ids(ws->arena, 0u, 100ULL, small_ids, 2u, kGeomP0, false));
    CHECK(ws->f_regs[1].tier == kTier0Inline);
    CHECK(ws->f_regs[1].cached_card == 2);
}

static void test_swe_sweep_p2_regressions() {
    alignas(128) static uint8_t raw[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);

    // P2 Finding #1: OP_SET_CARDINALITY.single_lane OOB in switch-dispatch must NOT fall through
    ws->reset_execution_state();
    uint64_t ml_nodes[1] = {0ULL};
    uint64_t ml_masks[1] = {1ULL};
    CHECK(ws->f_regs[0].init_multi_lane(ws->arena, 0u, 8ULL, 8u, 2u, ml_nodes, ml_masks, 1u, kGeomP0));
    ws->set_f_init(0, true);
    ws->write_r(1, static_cast<uint8_t>(ScalarType::SCALAR_U64), 999ULL);
    uint64_t card_oob[2] = {
        enc(0x24, 0, 4, 1, 0, 0, 0, 8u), // SET_CARDINALITY.single_lane R1, F0, lane=8 (OOB for width=8)
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(card_oob, 2, nullptr, *ws, 100, 0u, true) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    CHECK(ws->state.pc == 0u);
    CHECK(ws->read_r_raw(1) == 999ULL);

    // P2 Finding #2: OP_SET_CONVERT.f2v_ids must memoize cached_card on F[s1]
    ws->reset_execution_state();
    uint32_t ids4[4] = {0u, 1u, 2u, 3u};
    CHECK(ws->f_regs[0].init_from_sorted_ids(ws->arena, 0u, 100ULL, ids4, 4u, kGeomP1, false));
    CHECK(ws->f_regs[0].cached_card == -1);
    ws->set_f_init(0, true);
    uint64_t f2v_prog[2] = {
        enc(0x26, 0, 0, 0, 0, 0, 0, 0), // SET_CONVERT.f2v_ids V0, F0
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(f2v_prog, 2, nullptr, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    CHECK(ws->f_regs[0].cached_card == 4);

    // P2 Finding #3: OP_STABLE_CHECK.frontier_eq with kTierAllSpan and mismatched domain_card
    ws->reset_execution_state();
    ws->f_regs[0].init_all_span(0u, 5ULL); // {0,1,2,3,4}
    ws->set_f_init(0, true);
    uint32_t ids5[5] = {0u, 1u, 2u, 3u, 9u};
    CHECK(ws->f_regs[1].init_from_sorted_ids(ws->arena, 0u, 10ULL, ids5, 5u, kGeomP0, true));
    ws->set_f_init(1, true);
    uint64_t st_prog[2] = {
        enc(0x27, 0, 0, 0, 0, 1, 0, 0), // STABLE_CHECK.frontier_eq F0, F1
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(st_prog, 2, nullptr, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    CHECK(!ws->flag_st());
    CHECK(!ws->flag_zf());
}

static void test_swe_sweep_p3_regressions() {
    alignas(128) static uint8_t raw[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);

    uint64_t dom_cards[1] = {4ULL};
    uint32_t row_off[5] = {0u, 1u, 2u, 2u, 2u};
    uint64_t col_tgt[2] = {1ULL, 2ULL};
    VmRelView rel{};
    rel.src_dom = 0u;
    rel.tgt_dom = 0u;
    rel.row_offsets = row_off;
    rel.row_off_len = 5u;
    rel.col_targets = col_tgt;
    rel.col_tgt_len = 2u;
    rel.has_csr = true;
    VmSnapshotView snap{};
    snap.domain_cards = dom_cards;
    snap.domain_count = 1u;
    snap.relations = &rel;
    snap.relation_count = 1u;

    // P3 Finding #1 (P0): OP_SAMPLE_NEIGHBORS.vec_wr OOB node ID in switch-dispatch must trap at pc=0 without overwriting V[dst]
    ws->reset_execution_state();
    int64_t seed_ids[2] = {0, 99}; // 99 >= dcard(4) -> OOB
    uint64_t vbits_all[1] = {3ULL};
    VmVector v_seeds{};
    v_seeds.elem_tag = kVecTagU64;
    v_seeds.length = 2u;
    v_seeds.i64_data = seed_ids;
    v_seeds.valid_bits = vbits_all;
    ws->v_regs[0] = &v_seeds;
    ws->v_regs[1] = &v_seeds; // sentinel
    ws->write_r(2, static_cast<uint8_t>(ScalarType::SCALAR_U64), 42ULL);
    uint64_t samp_oob[2] = {
        enc(0x39, 0, 1, 1, 0, 2, 0, (1u << 16) | 0u), // SAMPLE_NEIGHBORS.vec_wr V1, V0, R2, rel=0, k=1
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(samp_oob, 2, &snap, *ws, 100, 0u, true) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    CHECK(ws->state.pc == 0u);
    CHECK(ws->v_regs[1] == &v_seeds);

    // P3 Finding #4 (P1): OP_MORSEL_COMMIT.scatter_add targeting valid zero-length V0
    ws->reset_execution_state();
    VmVector v_empty_f64{};
    v_empty_f64.elem_tag = kVecTagF64;
    v_empty_f64.length = 0u;
    ws->v_regs[0] = &v_empty_f64;
    ws->f_regs[0].reset_empty(0u, 4ULL);
    ws->set_f_init(0, true);
    double one = 1.0;
    uint64_t one_bits = 0;
    std::memcpy(&one_bits, &one, 8);
    ws->write_r(1, static_cast<uint8_t>(ScalarType::SCALAR_F64), one_bits);
    uint64_t morsel_empty_vec[4] = {
        enc(0x36, 0, 0, 0, 0, 0, 0, (2u << 16)),           // FILTER_MORSEL F0, end_off=2
        enc(0x37, FLAG_SCALAR_RHS, 2, 0, 8, 1, 0, 0xFFFF), // MORSEL_COMMIT.scatter_add.s V0, M0(V8), R1
        enc(0x38, 0, 0, 0, 0, 0, 0, 0),                    // MORSEL_END
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),                    // HALT
    };
    // With 0 items -> OK
    CHECK(execute_words_internal(morsel_empty_vec, 4, &snap, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    // With 1 item -> ERR_OUT_OF_BOUNDS (not ERR_TYPE_MISMATCH)
    ws->v_regs[0] = &v_empty_f64;
    uint32_t id0[1] = {0u};
    CHECK(ws->f_regs[0].init_from_sorted_ids(ws->arena, 0u, 4ULL, id0, 1u, kGeomP0, true));
    CHECK(execute_words_internal(morsel_empty_vec, 4, &snap, *ws, 100, 0u, true) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);

    // P3 Finding #2 (P0): OP_MORSEL_COMMIT with dst >= 8 on unvalidated bytecode traps ERR_VALIDATION_FAILED
    ws->reset_execution_state();
    ws->f_regs[0].reset_empty(0u, 4ULL);
    ws->set_f_init(0, true);
    uint64_t morsel_bad_dst[4] = {
        enc(0x36, 0, 0, 0, 0, 0, 0, (2u << 16)),
        enc(0x37, 0, 8, 9, 0, 0, 0, 0), // dst = 9 >= 8
        enc(0x38, 0, 0, 0, 0, 0, 0, 0),
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(morsel_bad_dst, 4, &snap, *ws, 100, 0u, true) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // P3 Finding #14 (P2): OP_WALK_FILTERED .is_not_null on kVecTagLaneState edge attr returns empty
    ws->reset_execution_state();
    VmVector ls_attr{};
    ls_attr.elem_tag = kVecTagLaneState;
    ls_attr.length = 2u;
    uint32_t ea_ids[1] = {0u};
    VmVector* ea_ptrs[1] = {&ls_attr};
    rel.edge_attr_ids = ea_ids;
    rel.edge_attrs = ea_ptrs;
    rel.edge_attr_count = 1u;
    CHECK(ws->f_regs[0].init_from_sorted_ids(ws->arena, 0u, 4ULL, id0, 1u, kGeomP0, true));
    ws->set_f_init(0, true);
    uint64_t wf_ls[2] = {
        enc(0x31, 0, 6, 1, 0, 0, 0, (0u << 16) | 0u), // WALK_FILTERED.is_not_null F1, F0, rel=0, attr=0
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(wf_ls, 2, &snap, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    CHECK(ws->flag_zf());
}

static void test_swe_sweep_p4_regressions() {
    alignas(128) static uint8_t raw[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);

    // P4 Finding #2: OP_VEC_3VL_OP invalid subop 12..15 must return ERR_INVALID_OPCODE
    ws->reset_execution_state();
    uint64_t bvalid[1] = {1ULL};
    uint64_t bdata[1] = {1ULL};
    VmVector vb{};
    vb.elem_tag = kVecTagBool3vl;
    vb.length = 1u;
    vb.valid_bits = bvalid;
    vb.bool_data_bits = bdata;
    ws->v_regs[0] = &vb;
    uint64_t bad_3vl[2] = {
        enc(0x46, 0, 12, 1, 0, 0, 0, 0), // VEC_3VL_OP subop=12 (invalid)
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(bad_3vl, 2, nullptr, *ws, 100, 0u, true) == IMPULSE_VM_ERR_INVALID_OPCODE);

    // P4 Finding #7: OP_VEC_INT_BITWISE invalid subop 14..15 must return ERR_INVALID_OPCODE
    ws->reset_execution_state();
    int64_t ivals[1] = {7};
    VmVector vi{};
    vi.elem_tag = kVecTagI64;
    vi.length = 1u;
    vi.i64_data = ivals;
    vi.valid_bits = bvalid;
    ws->v_regs[0] = &vi;
    uint64_t bad_bw[2] = {
        enc(0x4C, 0, 14, 1, 0, 0, 0, 0), // VEC_INT_BITWISE subop=14 (invalid)
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(bad_bw, 2, nullptr, *ws, 100, 0u, true) == IMPULSE_VM_ERR_INVALID_OPCODE);

    // P4 Finding #9: OP_NODE_FILTER .ne on F64 column with valid-bit-set NaN must drop NaN (ZF=true)
    ws->reset_execution_state();
    double fvals[1] = {std::numeric_limits<double>::quiet_NaN()};
    VmVector vf{};
    vf.elem_tag = kVecTagF64;
    vf.length = 1u;
    vf.f64_data = fvals;
    vf.valid_bits = bvalid;
    uint64_t dom_cards[1] = {1ULL};
    VmDomAttrEntry na[1] = {{0u, 0u, &vf}};
    VmSnapshotView snap{};
    snap.domain_cards = dom_cards;
    snap.domain_count = 1u;
    snap.node_attrs = na;
    snap.node_attr_count = 1u;
    uint32_t id0[1] = {0u};
    CHECK(ws->f_regs[0].init_from_sorted_ids(ws->arena, 0u, 1ULL, id0, 1u, kGeomP0, true));
    ws->set_f_init(0, true);
    double rhs = 1.0;
    uint64_t rhs_bits = 0;
    std::memcpy(&rhs_bits, &rhs, 8);
    ws->write_r(2, static_cast<uint8_t>(ScalarType::SCALAR_F64), rhs_bits);
    uint64_t nf_nan[2] = {
        enc(0x44, FLAG_SCALAR_RHS, 1, 1, 0, 2, 0, 0), // NODE_FILTER.ne.s F1, F0, R2, dom=0, attr=0
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(nf_nan, 2, &snap, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    CHECK(ws->flag_zf());
}

static void test_swe_sweep_p5_regressions() {
    alignas(128) static uint8_t raw[4 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);

    uint64_t dom_cards[1] = {2ULL};
    VmSnapshotView snap{};
    snap.domain_cards = dom_cards;
    snap.domain_count = 1u;

    // P5 Finding #1 (P0) & #2 (P1): LANE_STATE_INIT k=256 -> to_lane_frontier must clamp active_lane_count <= 64 (not wrap to 0)
    // and k=65 -> to_lane_frontier -> LANE_REDUCE_ATTR.count must NOT shift 1ULL << 64 (UBSan clean).
    ws->reset_execution_state();
    uint64_t p5_clamp_prog[4] = {
        enc(0x6B, 0, 0, 0, 0, 0, 0, (256u << 16) | 0u), // LANE_STATE_INIT.zero_f32 V0, dom=0, k=256
        enc(0x6D, 0, 3, 0, 0, 0, 0, 0),                 // LANE_STATE_OP.to_lane_frontier F0, V0
        enc(0x67, 0, 3, 1, 0, 0, 0, 0),                 // LANE_REDUCE_ATTR.count V1, F0
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(p5_clamp_prog, 4, &snap, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    CHECK(ws->f_regs[0].active_lane_count == 64u);
    CHECK(ws->v_regs[1] != nullptr && ws->v_regs[1]->length == 64u);

    ws->reset_execution_state();
    uint64_t p5_shift_prog[4] = {
        enc(0x6B, 0, 0, 0, 0, 0, 0, (65u << 16) | 0u),  // LANE_STATE_INIT.zero_f32 V0, dom=0, k=65
        enc(0x6D, 0, 3, 0, 0, 0, 0, 0),                 // LANE_STATE_OP.to_lane_frontier F0, V0
        enc(0x67, 0, 3, 1, 0, 0, 0, 0),                 // LANE_REDUCE_ATTR.count V1, F0 (would UB-shift 1ULL<<64)
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),
    };
    CHECK(execute_words_internal(p5_shift_prog, 4, &snap, *ws, 100, 0u, true) == IMPULSE_VM_OK);
    CHECK(ws->f_regs[0].active_lane_count == 64u);
}

static void test_real_imps_bridge_e2e() {
    const char* path = std::getenv("IMPULSE_TEST_IMPS_PATH");
    if (!path || path[0] == '\0') {
        path = "/Users/jesse/impulse/.worktrees/v11-m3/impulse-graph-core/datasets/v11_bridge_test.imps";
    }
    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(path, &st);
    if (!snap || st != IMPULSE_OK) {
        std::printf("test_real_imps_bridge_e2e: SKIP (snapshot not found at %s)\n", path);
        return;
    }

    // Real .imps (generated via impulse-cli): 1 domain (64 nodes), 1 relation (246 edges, CSR+CSC, 2 edge attrs: weight:f32, ts:i64)
    // Program:
    //  0: HAS_TOPOLOGY.has_csr      R0, rel=0           -> 1
    //  1: HAS_TOPOLOGY.has_csc      R1, rel=0           -> 1
    //  2: HAS_TOPOLOGY.domain_card  R2, dom=0           -> 64
    //  3: HAS_TOPOLOGY.rel_edges    R3, rel=0           -> 246
    //  4: INIT_DOMAIN_SPAN.all_span F0, dom=0
    //  5: DEGREE.sum_fwd_r          R4, F0, rel=0       -> 246
    //  6: LOAD_CONST.u32            R5, 0
    //  7: SET_SINGLETON             F1, R5, dom=0
    //  8: WALK.fwd_fixpoint_star    F2, F1, rel=0
    //  9: SET_CARDINALITY.card_1bit R6, F2              -> >= 1
    // 10: LOAD_COLUMN.edge_attr     V0, rel=0, attr=0   (weight:f32 -> F64 vec len 246)
    // 11: VEC_POINT.vec_len         R7, V0              -> 246
    // 12: VEC_INIT.const_f64        V1, dom=0 (via all_span -> SPMV) -> use LOAD_CONST.f32 R8=1.0 + SPMV.fwd_plus_times.scalar
    // 12: LOAD_CONST.f32            R8, 1.0f (0x3F800000)
    // 13: SPMV.fwd_plus_times.s     V2, F0, R8, rel=0, attr=0 (uses real edge attr 0)
    // 14: VEC_REDUCE.count_valid    R9, V2              -> 64
    // 15: HALT.ok
    std::vector<uint64_t> words = {
        enc(0x3A, 0, 0, 0, 0, 0, 0, 0),            // HAS_TOPOLOGY.has_csr R0, rel=0
        enc(0x3A, 0, 1, 1, 0, 0, 0, 0),            // HAS_TOPOLOGY.has_csc R1, rel=0
        enc(0x3A, 0, 8, 2, 0, 0, 0, 0),            // HAS_TOPOLOGY.domain_card R2, dom=0
        enc(0x3A, 0, 9, 3, 0, 0, 0, 0),            // HAS_TOPOLOGY.rel_edges R3, rel=0
        enc(0x21, 0, 0, 0, 0, 0, 0, 0),            // INIT_DOMAIN_SPAN.all_span F0, dom=0
        enc(0x33, 0, 0, 4, 0, 0, 0, 0),            // DEGREE.sum_fwd_r R4, F0, rel=0
        enc(0x05, 0, 1, 5, 0, 0, 0, 63),           // LOAD_CONST.u32 R5, 63
        enc(0x20, 0, 2, 1, 5, 0, 0, 0),            // FSEED.reg F1, R5, dom=0
        enc(0x30, 0, 4, 2, 1, 0, 0, 0),            // WALK.fwd_fixpoint_star F2, F1, rel=0
        enc(0x24, 0, 0, 6, 2, 0, 0, 0),            // SET_CARDINALITY.card_1bit R6, F2
        enc(0x40, 0, 1, 0, 0, 0, 0, (0u << 16) | 0u), // LOAD_COLUMN.edge_attr V0, rel=0, attr=0
        enc(0x51, 0, 3, 7, 0, 0, 0, 0),            // VEC_POINT.vec_len R7, V0
        enc(0x05, 0, 2, 8, 0, 0, 0, 0x3F800000u),  // LOAD_CONST.f32 R8, 1.0f
        enc(0x34, FLAG_SCALAR_RHS, 0, 2, 0, 8, 0, (0u << 16) | 0u), // SPMV.fwd_plus_times.s V2, F0, R8, rel=0, attr=0
        enc(0x52, 0, 3, 9, 2, 0, 0, 0),            // VEC_REDUCE.count_valid R9, V2
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),            // HALT.ok
    };
    auto impb = build_impb(words);
    // Set required_domains = 1 in header and recompute nothing (header_xxh3 covers code words only)
    impulse_impb_header_t hdr{};
    std::memcpy(&hdr, impb.data(), sizeof(hdr));
    hdr.required_domains = 1u;
    std::memcpy(impb.data(), &hdr, sizeof(hdr));

    alignas(128) static uint8_t raw[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);

    // Zero-malloc gate across the entire real .imps bridge + execution
    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    impulse_vm_status_t rc = impulse_vm_execute(
        impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr);
    g_track_allocs.store(false, std::memory_order_relaxed);

    CHECK(rc == IMPULSE_VM_OK);
    CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0u);
    CHECK(ws->read_r_raw(0) == 1ULL);   // has_csr
    CHECK(ws->read_r_raw(1) == 1ULL);   // has_csc
    CHECK(ws->read_r_raw(2) == 64ULL);  // domain_card
    CHECK(ws->read_r_raw(3) == 246ULL); // rel_edges
    CHECK(ws->read_r_raw(4) == 246ULL); // sum_fwd_r
    CHECK(ws->read_r_raw(6) >= 1ULL && ws->read_r_raw(6) <= 64ULL); // reachable from node 0
    CHECK(ws->read_r_raw(7) == 246ULL); // edge_attr len
    CHECK(ws->read_r_raw(9) == 64ULL);  // spmv output count_valid

    impulse_snapshot_close(snap);
    std::printf("test_real_imps_bridge_e2e: PASS (0 allocs, dom=64, edges=246, reach=%llu)\n",
                static_cast<unsigned long long>(ws->read_r_raw(6)));
}

static void test_full_pillars_zero_malloc_and_tight_arena_oom() {
    // Construct a compact 8-node graph with CSR + node_attr + edge_attr covering Pillars 1..5
    uint64_t dom_cards[1] = {8ULL};
    uint32_t roff[9] = {0, 2, 4, 6, 8, 9, 10, 11, 12};
    uint64_t ctgt[12] = {1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 7, 0};
    double eweights[12] = {1.0, 2.0, 1.5, 0.5, 1.0, 2.5, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0};
    uint64_t evalid[1] = {0xFFFULL};
    VmVector evec{};
    evec.elem_tag = kVecTagF64;
    evec.length = 12u;
    evec.f64_data = eweights;
    evec.valid_bits = evalid;
    uint32_t eids[1] = {0u};
    VmVector* eptrs[1] = {&evec};

    VmRelView rel{};
    rel.rel_id = 0u; rel.src_dom = 0u; rel.tgt_dom = 0u;
    rel.row_offsets = roff; rel.row_off_len = 9u;
    rel.col_targets = ctgt; rel.col_tgt_len = 12u;
    rel.has_csr = true; rel.has_csc = true;
    rel.edge_attr_ids = eids; rel.edge_attrs = eptrs; rel.edge_attr_count = 1u;

    double nattrs[8] = {10.0, 20.0, 30.0, 40.0, 50.0, 60.0, 70.0, 80.0};
    uint64_t nvalid[1] = {0xFFULL};
    VmVector nvec{};
    nvec.elem_tag = kVecTagF64;
    nvec.length = 8u;
    nvec.f64_data = nattrs;
    nvec.valid_bits = nvalid;
    VmDomAttrEntry na[1] = {{0u, 0u, &nvec}};

    VmSnapshotView snap{};
    snap.domain_cards = dom_cards; snap.domain_count = 1u;
    snap.relations = &rel; snap.relation_count = 1u;
    snap.node_attrs = na; snap.node_attr_count = 1u;

    // Full Pillars 1..5 program:
    // P1: LOAD_CONST, SPILL, RELOAD
    // P2: INIT_DOMAIN_SPAN, SET_SINGLETON, SET_OP, SET_CARDINALITY
    // P3: WALK.fwd, SPMV.fwd_plus_times, GRAPH_KERNEL.cc_afforest, WALK_MORSEL/MORSEL_COMMIT/MORSEL_END
    // P4: LOAD_COLUMN.node_attr, VEC_MATH_ARITH.add, TOP_K.desc_ids, VEC_REDUCE.sum
    // P5: LANE_STATE_INIT.zero_f32, LANE_STATE_WALK.fwd_min_plus, LANE_STATE_REDUCE.min
    uint64_t prog[] = {
        enc(0x05, 0, 1, 0, 0, 0, 0, 0),                            // 0: LOAD_CONST.u32 R0, 0
        enc(0x0A, 0, 0, 0, 0, 0, 0, 0),                            // 1: SPILL.r R0, slot=0
        enc(0x0B, 0, 0, 1, 0, 0, 0, 0),                            // 2: RELOAD.r R1, slot=0
        enc(0x21, 0, 0, 0, 0, 0, 0, 0),                            // 3: INIT_DOMAIN_SPAN.all_span F0, dom=0
        enc(0x20, 0, 2, 1, 1, 0, 0, 0),                            // 4: FSEED.reg F1, R1, dom=0
        enc(0x30, 0, 0, 2, 1, 0, 0, 0),                            // 5: WALK.fwd F2, F1, rel=0
        enc(0x22, 0, 0, 2, 1, 2, 0, 0),                            // 6: SET_OP.union F2, F1, F2
        enc(0x24, 0, 0, 2, 2, 0, 0, 0),                            // 7: SET_CARDINALITY.card_1bit R2, F2
        enc(0x40, 0, 0, 0, 0, 0, 0, 0),                            // 8: LOAD_COLUMN.node_attr V0, dom=0, attr=0
        enc(0x34, 0, 0, 1, 0, 0, 0, (0u << 16) | 0u),              // 9: SPMV.fwd_plus_times V1, F0, V0, rel=0, attr=0
        enc(0x3B, 0, 0, 2, 0, 0, 0, 0),                            // 10: GRAPH_KERNEL.cc_afforest V2, F0, rel=0
        enc(0x35, 0, 0, 0, 1, 0, 0, (2u << 16) | 0u),              // 11: WALK_MORSEL.fwd F1, rel=0, end_delta=2
        enc(0x37, 0, 0, 3, 9, 0, 0, 0),                            // 12: MORSEL_COMMIT.frontier F3, V9 (v_tgt)
        enc(0x38, 0, 0, 0, 0, 0, 0, (2u << 16)),                   // 13: MORSEL_END back_delta=2
        enc(0x48, 0, 0, 3, 0, 1, 0, 0),                            // 14: VEC_MATH_ARITH.add V3, V0, V1
        enc(0x53, 0, 0, 4, 3, 0, 0, 3),                            // 15: TOP_K.desc_ids V4, V3, k=3
        enc(0x52, 0, 0, 3, 3, 0, 0, 0),                            // 16: VEC_REDUCE.sum R3, V3
        enc(0x6B, 0, 0, 5, 0, 0, 0, (4u << 16) | 0u),              // 17: LANE_STATE_INIT.zero_f32 V5, dom=0, k=4
        enc(0x6C, 0, 0, 6, 5, 0, 0, (0u << 16) | 0u),              // 18: LANE_STATE_WALK.fwd_min_plus V6, V5, rel=0, attr=0
        enc(0x6E, 0, 0, 7, 6, 0, 0, 0),                            // 19: LANE_STATE_REDUCE.min V7, V6
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),                            // 20: HALT.ok
    };
    constexpr size_t kProgLen = sizeof(prog) / sizeof(prog[0]);

    // 1. Baseline run with generous buffer under strict zero-malloc gate
    alignas(128) static uint8_t big_buf[256 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(big_buf, sizeof(big_buf), &ws) == IMPULSE_VM_OK);

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    impulse_vm_status_t base_rc = execute_words_internal(prog, kProgLen, &snap, *ws, 10000, 0u, true);
    g_track_allocs.store(false, std::memory_order_relaxed);

    CHECK(base_rc == IMPULSE_VM_OK);
    CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0u);
    impulse_vm_ictx_v2_t base_hash = impulse_vm_compute_ictx_v2(ws);
    size_t peak_arena = ws->arena.peak;
    size_t hdr_aligned = (sizeof(impulse_vm_workspace_t) + 127u) & ~static_cast<size_t>(127u);

    // 2. Tight-arena OOM fault-injection sweep: step scratch_bytes by +128B from header+128 up to header+peak+2048
    size_t oom_count = 0, ok_count = 0;
    for (size_t sz = hdr_aligned + 128u; sz <= hdr_aligned + peak_arena + 2048u; sz += 128u) {
        CHECK(sz <= sizeof(big_buf));
        impulse_vm_workspace_t* tws = nullptr;
        impulse_vm_status_t init_rc = impulse_workspace_init(big_buf, sz, &tws);
        if (init_rc == IMPULSE_VM_ERR_BUFFER_OVERFLOW) {
            ++oom_count;
            continue;
        }
        CHECK(init_rc == IMPULSE_VM_OK);

        g_alloc_count.store(0, std::memory_order_relaxed);
        g_track_allocs.store(true, std::memory_order_relaxed);
        impulse_vm_status_t rc = execute_words_internal(prog, kProgLen, &snap, *tws, 10000, 0u, true);
        g_track_allocs.store(false, std::memory_order_relaxed);

        CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0u);
        if (rc == IMPULSE_VM_ERR_BUFFER_OVERFLOW) {
            ++oom_count;
        } else {
            CHECK(rc == IMPULSE_VM_OK);
            impulse_vm_ictx_v2_t h = impulse_vm_compute_ictx_v2(tws);
            CHECK(h.logical_hash == base_hash.logical_hash);
            ++ok_count;
        }
    }
    CHECK(oom_count > 0u);
    CHECK(ok_count > 0u);
    std::printf("test_full_pillars_zero_malloc_and_tight_arena_oom: PASS (0 allocs, peak_arena=%zuB, oom_steps=%zu, ok_steps=%zu)\n",
                peak_arena, oom_count, ok_count);
}

static void test_validator_zero_malloc_large_and_branchy() {
    // 2500-word program (>2048 stack threshold) with a branchy morsel + SAMPLE_NEIGHBORS.vec_wr CFG cycle check
    std::vector<uint64_t> words;
    words.reserve(2510);
    words.push_back(enc(0x21, 0, 0, 0, 0, 0, 0, 0));              // INIT_DOMAIN_SPAN.all_span F0, dom=0
    words.push_back(enc(0x35, 0, 0, 0, 0, 0, 0, (4u << 16) | 0u)); // WALK_MORSEL.fwd F0, rel=0, end_delta=4
    words.push_back(enc(0x0F, 0, 0, 0, 0, 0, 0, 2));              // JMP +2 (forward jump inside morsel -> exercises m_has_join/m_join_written)
    words.push_back(enc(0x37, 0, 0, 1, 9, 0, 0, 0));              // MORSEL_COMMIT.frontier F1, V9
    words.push_back(enc(0x37, 0, 0, 1, 9, 0, 0, 0));              // join target
    words.push_back(enc(0x38, 0, 0, 0, 0, 0, 0, (4u << 16)));     // MORSEL_END back_delta=4
    // Pad with NOPs past 2048 words
    while (words.size() < 2498) {
        words.push_back(enc(0x01, 0, 0, 0, 0, 0, 0, 0));          // NOP
    }
    words.push_back(enc(0x00, 0, 0, 0, 0, 0, 0, 0));              // HALT.ok

    auto impb = build_impb(words);
    alignas(128) static uint8_t raw[1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    impulse_vm_validation_t vr = validate_impb_in_arena(impb.data(), impb.size(), &ws->arena);
    g_track_allocs.store(false, std::memory_order_relaxed);

    CHECK(vr.status == IMPULSE_VM_OK);
    CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0u);
    CHECK(ws->arena.pos == 0u); // arena rewound cleanly after validation
    std::printf("test_validator_zero_malloc_large_and_branchy: PASS (0 allocs, words=%zu)\n", words.size());
}

static void test_mcdc_validator_planner_and_cabi() {
    // 1. v11_memory_planner.cpp: cover every MC/DC condition (null args, short len, invalid impb,
    //    max_dop=0 vs >0, snapshot null vs non-null, SPMV, MORSEL_COMMIT, GRAPH_KERNEL subops 0..4,
    //    COLLECT, FLAG_EXTENDED).
    impulse_vm_memory_plan_t plan{};
    std::vector<uint64_t> planner_prog = {
        enc(0x05, FLAG_EXTENDED, 4, 0, 0, 0, 0, 0),            // LOAD_CONST.i64 (ext)
        enc(0xFF, 0, 0, 0, 0, 0, 0, 42),                       // EXTENSION_PAYLOAD
        enc(0x34, 0, 0, 1, 0, 0, 0, 0),                        // OP_SPMV
        enc(0x3B, 0, 0, 0, 0, 0, 0, 0),                        // OP_GRAPH_KERNEL subop=0
        enc(0x3B, 0, 1, 0, 0, 0, 0, 0),                        // OP_GRAPH_KERNEL subop=1
        enc(0x3B, 0, 2, 0, 0, 0, 0, 0),                        // OP_GRAPH_KERNEL subop=2
        enc(0x3B, 0, 3, 0, 0, 0, 0, 0),                        // OP_GRAPH_KERNEL subop=3
        enc(0x3B, 0, 4, 0, 0, 0, 0, 0),                        // OP_GRAPH_KERNEL subop=4
        enc(0x35, 0, 0, 0, 0, 0, 0, (2u << 16) | 0u),          // OP_WALK_MORSEL
        enc(0x37, 0, 0, 1, 9, 0, 0, 0),                        // OP_MORSEL_COMMIT
        enc(0x38, 0, 0, 0, 0, 0, 0, (2u << 16)),               // OP_MORSEL_END
        enc(0x57, 0, 0, 0, 0, 0, 0, 0),                        // OP_COLLECT
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),                        // OP_HALT
    };
    auto planner_impb = build_impb(planner_prog);
    CHECK(impulse_vm_plan_memory(nullptr, planner_impb.size(), nullptr, 1, &plan) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(impulse_vm_plan_memory(planner_impb.data(), planner_impb.size(), nullptr, 1, nullptr) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(impulse_vm_plan_memory(planner_impb.data(), 4, nullptr, 1, &plan) == IMPULSE_VM_ERR_INVALID_OPERAND);
    auto bad_impb = planner_impb;
    bad_impb[0] = 0; // corrupt magic
    CHECK(impulse_vm_plan_memory(bad_impb.data(), bad_impb.size(), nullptr, 1, &plan) != IMPULSE_VM_OK);
    CHECK(impulse_vm_plan_memory(planner_impb.data(), planner_impb.size(), nullptr, 0, &plan) == IMPULSE_VM_OK);
    CHECK(plan.min_scratch_bytes > 0 && plan.guaranteed_scratch_bytes >= plan.min_scratch_bytes && plan.max_result_bytes > 0);
    CHECK(impulse_vm_plan_memory(planner_impb.data(), planner_impb.size(), nullptr, 4, &plan) == IMPULSE_VM_OK);

    // 2. C-ABI entrypoints in v11_vm_dispatch.cpp (null/alignment/size/header/params guards)
    alignas(128) static uint8_t raw[512 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(nullptr, sizeof(raw), &ws) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(impulse_workspace_init(raw, sizeof(raw), nullptr) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(impulse_workspace_init(raw + 1, sizeof(raw) - 1, &ws) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(impulse_workspace_init(raw, 64, &ws) == IMPULSE_VM_ERR_BUFFER_OVERFLOW);
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);
    CHECK(impulse_vm_get_state(nullptr) == nullptr);
    CHECK(impulse_vm_get_state(ws) != nullptr);
    impulse_vm_ictx_v2_t null_h = impulse_vm_compute_ictx_v2(nullptr);
    CHECK(null_h.logical_hash == 0ULL && null_h.physical_hash == 0ULL);
    impulse_vm_reset_opcode_stats(ws);
    impulse_vm_opcode_stat_t stats_buf[128]{};
    (void)impulse_vm_get_opcode_stats(ws, stats_buf);

    std::vector<uint64_t> halt_prog = { enc(0x00, 0, 0, 0, 0, 0, 0, 0) };
    auto halt_impb = build_impb(halt_prog);
    CHECK(impulse_vm_execute(nullptr, halt_impb.size(), nullptr, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(impulse_vm_execute(halt_impb.data(), halt_impb.size(), nullptr, nullptr, nullptr, nullptr, 0, nullptr) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(impulse_vm_execute(halt_impb.data(), 4, nullptr, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    // required_domains > 0 with null snapshot -> ERR_NULL_SNAPSHOT
    auto req_dom_impb = halt_impb;
    impulse_impb_header_t rhdr{};
    std::memcpy(&rhdr, req_dom_impb.data(), sizeof(rhdr));
    rhdr.required_domains = 1u;
    std::memcpy(req_dom_impb.data(), &rhdr, sizeof(rhdr));
    CHECK(impulse_vm_execute(req_dom_impb.data(), req_dom_impb.size(), nullptr, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_NULL_SNAPSHOT);
    // Execute with params (geometry_override + gas_limit)
    impulse_vm_geometry_t geom = kGeomP1;
    impulse_vm_params_t prm{};
    prm.gas_limit = 100ULL;
    prm.geometry_override = &geom;
    CHECK(impulse_vm_execute(halt_impb.data(), halt_impb.size(), nullptr, &prm, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK);

    // 3. v11_validator.cpp MC/DC: validate_word MBZ conditions for every opcode case
    auto val_one = [](uint64_t w) -> impulse_vm_status_t {
        uint64_t prog[2] = { w, enc(0x00, 0, 0, 0, 0, 0, 0, 0) };
        return impulse_vm_validate_words(prog, 2).status;
    };
    // HALT/NOP/RET MBZ: toggle each of dst, s1, s2, s3, imm32 independently
    CHECK(val_one(enc(0x01, 0, 0, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x01, 0, 0, 1, 0, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x01, 0, 0, 0, 1, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x01, 0, 0, 0, 0, 1, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x01, 0, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x01, 0, 0, 0, 0, 0, 0, 1)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    // EXTENSION_PAYLOAD MBZ: toggle each of flags, subop, dst, s1, s2, s3 independently
    {
        uint64_t p_ok[3] = { enc(0x05, FLAG_EXTENDED, 4, 0, 0, 0, 0, 0), enc(0xFF, 0, 0, 0, 0, 0, 0, 99), enc(0x00, 0, 0, 0, 0, 0, 0, 0) };
        CHECK(impulse_vm_validate_words(p_ok, 3).status == IMPULSE_VM_OK);
        uint64_t bad_exts[6] = {
            enc(0xFF, 1, 0, 0, 0, 0, 0, 0), enc(0xFF, 0, 1, 0, 0, 0, 0, 0),
            enc(0xFF, 0, 0, 1, 0, 0, 0, 0), enc(0xFF, 0, 0, 0, 1, 0, 0, 0),
            enc(0xFF, 0, 0, 0, 0, 1, 0, 0), enc(0xFF, 0, 0, 0, 0, 0, 1, 0),
        };
        for (uint64_t bw : bad_exts) {
            uint64_t p_bad[3] = { enc(0x05, FLAG_EXTENDED, 4, 0, 0, 0, 0, 0), bw, enc(0x00, 0, 0, 0, 0, 0, 0, 0) };
            CHECK(impulse_vm_validate_words(p_bad, 3).status != IMPULSE_VM_OK);
        }
    }
    // LOAD_CONST MBZ: ext_valid, null_valid (subop=7 imm!=0), s1/s2/s3!=0
    CHECK(val_one(enc(0x05, 0, 7, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x05, 0, 7, 0, 0, 0, 0, 1)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x05, 0, 0, 0, 1, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x05, 0, 0, 0, 0, 1, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x05, 0, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x05, 0, 4, 0, 0, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    // SPILL/RELOAD MBZ: imm_lo >= 16, imm_hi != 0
    CHECK(val_one(enc(0x0A, 0, 0, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x0A, 0, 0, 0, 0, 0, 0, 16)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x0A, 0, 0, 0, 0, 0, 0, (1u << 16))) == IMPULSE_VM_ERR_INVALID_OPERAND);
    // JMP MBZ: dst/s1/s2/s3 != 0, offset == 0, OOB negative/positive, jump to EXTENSION_PAYLOAD
    CHECK(val_one(enc(0x0F, 0, 0, 0, 0, 0, 0, 1)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x0F, 0, 0, 1, 0, 0, 0, 1)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x0F, 0, 0, 0, 1, 0, 0, 1)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x0F, 0, 0, 0, 0, 1, 0, 1)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x0F, 0, 0, 0, 0, 0, 1, 1)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x0F, 0, 0, 0, 0, 0, 0, 0)) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    CHECK(val_one(enc(0x0F, 0, 0, 0, 0, 0, 0, static_cast<uint32_t>(-1))) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    CHECK(val_one(enc(0x0F, 0, 0, 0, 0, 0, 0, 10)) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    // SPMV MBZ: subop>=7 with ACCUM, !mask with s3!=0
    CHECK(val_one(enc(0x34, 0, 0, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x34, FLAG_ACCUM, 0, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x34, FLAG_ACCUM, 7, 0, 0, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x34, 0, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x34, FLAG_MASKED_S3, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_OK);
    // VEC_CMP MBZ: subop=6 (mask/imm32), subop=7 (scalar/mask/s3), other (mask/s3)
    CHECK(val_one(enc(0x45, 0, 6, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x45, FLAG_MASKED_S3, 6, 0, 0, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x45, 0, 6, 0, 0, 0, 0, 1)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x45, 0, 7, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x45, FLAG_SCALAR_RHS, 7, 0, 0, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x45, 0, 7, 0, 0, 0, 1, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x45, FLAG_MASKED_S3, 7, 0, 0, 0, 1, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x45, 0, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x45, FLAG_MASKED_S3, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_OK);
    // VEC_TERNARY MBZ: subop=8 with scalar
    CHECK(val_one(enc(0x4D, 0, 8, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x4D, FLAG_SCALAR_RHS, 8, 0, 0, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x4D, FLAG_SCALAR_RHS, 0, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    // LANE_WALK MBZ: subop=8 with s2!=0, !mask with s3!=0
    CHECK(val_one(enc(0x63, 0, 8, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x63, 0, 8, 0, 0, 1, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x63, 0, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x63, FLAG_MASKED_S3, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_OK);
    // LANE_STATE_WALK MBZ: subop=3/8 with scalar, !mask with s3!=0
    CHECK(val_one(enc(0x6C, 0, 3, 0, 0, 0, 0, 0)) == IMPULSE_VM_OK);
    CHECK(val_one(enc(0x6C, FLAG_SCALAR_RHS, 3, 0, 0, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x6C, FLAG_SCALAR_RHS, 8, 0, 0, 0, 0, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x6C, 0, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_ERR_INVALID_OPERAND);
    CHECK(val_one(enc(0x6C, FLAG_MASKED_S3, 0, 0, 0, 0, 1, 0)) == IMPULSE_VM_OK);

    // 4. v11_validator.cpp MC/DC: has_uninitialized_morsel_v_read across all morsel-legal ops
    //    Inside WALK_MORSEL: V8..V11 are pre-initialized, V12..V15 are uninitialized.
    auto check_morsel_body = [](uint64_t body_op, impulse_vm_status_t expected) {
        uint64_t prog[4] = {
            enc(0x35, 0, 0, 0, 0, 0, 0, (2u << 16) | 0u), // WALK_MORSEL
            body_op,
            enc(0x38, 0, 0, 0, 0, 0, 0, (2u << 16)),      // MORSEL_END
            enc(0x00, 0, 0, 0, 0, 0, 0, 0),
        };
        auto got = impulse_vm_validate_words(prog, 4).status;
        if (got != expected) {
            std::fprintf(stderr, "morsel_body mismatch op=0x%02x sub=%u flg=%u got=%d exp=%d\n",
                         (unsigned)IMP_OPCODE(body_op), (unsigned)IMP_SUBOP(body_op),
                         (unsigned)IMP_FLAGS(body_op), (int)got, (int)expected);
        }
        CHECK(got == expected);
    };
    // MOV.v / SWAP.v / SPILL.v / SET_CONVERT / GATHER_* / GATHER_VEC
    check_morsel_body(enc(0x08, 0, 2, 12, 8, 0, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x08, 0, 2, 12, 13, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x09, 0, 2, 8, 9, 0, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x09, 0, 2, 12, 8, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x09, 0, 2, 8, 12, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x0A, 0, 2, 0, 8, 0, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x0A, 0, 2, 0, 12, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x26, 0, 1, 8, 8, 0, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x26, 0, 1, 8, 12, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x26, 0, 2, 8, 12, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x41, 0, 0, 12, 13, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x42, 0, 0, 12, 13, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x43, 0, 0, 12, 8, 9, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x43, 0, 0, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x43, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    // VEC_CMP / VEC_3VL_OP / VEC_STR_PRED / COALESCE / VEC_MATH_* / VEC_INT_BITWISE / VEC_TERNARY / VEC_BLEND / MORSEL_COMMIT
    check_morsel_body(enc(0x45, 0, 0, 12, 8, 9, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x45, 0, 0, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x45, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x45, FLAG_SCALAR_RHS, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x45, 0, 6, 12, 8, 9, 13, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x45, FLAG_SCALAR_RHS, 6, 12, 8, 13, 14, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x46, 0, 0, 12, 8, 9, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x46, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x46, 0, 1, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x46, 0, 3, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x46, 0, 2, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x47, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x47, FLAG_SCALAR_RHS, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x4F, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4F, FLAG_SCALAR_RHS, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x48, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x48, FLAG_SCALAR_RHS, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x48, 0, 8, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x49, 0, 8, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x49, 0, 10, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x49, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x4A, 0, 6, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4A, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x4B, 0, 1, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4B, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x4C, 0, 0, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4C, 0, 4, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4C, 0, 3, 12, 8, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x4D, 0, 0, 12, 8, 9, 13, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4D, 0, 0, 12, 8, 13, 9, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4D, 0, 1, 12, 8, 9, 13, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x4E, 0, 0, 12, 8, 9, 13, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4E, 0, 0, 12, 8, 13, 9, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x4E, 0, 1, 12, 8, 9, 13, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x37, 0, 0, 1, 13, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x37, 0, 2, 1, 9, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED);
    check_morsel_body(enc(0x37, FLAG_SCALAR_RHS, 2, 1, 9, 13, 0, 0), IMPULSE_VM_OK);
    check_morsel_body(enc(0x37, 0, 8, 1, 13, 14, 0, 0), IMPULSE_VM_OK);

    // Toggle remaining C1/scalar/subop MC/DC pairs in has_uninitialized_morsel_v_read & writes_bank_inside_morsel
    check_morsel_body(enc(0x08, 0, 1, 8, 8, 0, 0, 0), IMPULSE_VM_OK);   // MOV.f (subop!=2)
    check_morsel_body(enc(0x09, 0, 1, 8, 8, 0, 0, 0), IMPULSE_VM_OK);   // SWAP.f (subop!=2)
    check_morsel_body(enc(0x0A, 0, 1, 0, 8, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // SPILL.f rejected in morsel
    check_morsel_body(enc(0x26, 0, 0, 12, 8, 0, 0, 0), IMPULSE_VM_OK);  // SET_CONVERT subop=0 (V write)
    check_morsel_body(enc(0x26, 0, 2, 8, 8, 0, 0, 0), IMPULSE_VM_OK);   // SET_CONVERT subop=2 (F write)
    check_morsel_body(enc(0x41, 0, 0, 12, 8, 0, 0, 0), IMPULSE_VM_OK);  // GATHER_NODE_ATTR subop=0 ok
    check_morsel_body(enc(0x42, 0, 0, 12, 8, 0, 0, 0), IMPULSE_VM_OK);  // GATHER_EDGE_ATTR subop=0 ok
    check_morsel_body(enc(0x45, 0, 7, 12, 8, 13, 0, 0), IMPULSE_VM_OK); // VEC_CMP subop=7 (ignores s2)
    check_morsel_body(enc(0x46, 0, 0, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // 3VL s1 uninit
    check_morsel_body(enc(0x46, FLAG_SCALAR_RHS, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);      // 3VL scalar=true
    check_morsel_body(enc(0x47, 0, 0, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // STR_PRED s1 uninit
    check_morsel_body(enc(0x4F, 0, 0, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // COALESCE s1 uninit
    check_morsel_body(enc(0x48, 0, 0, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // ARITH s1 uninit
    check_morsel_body(enc(0x49, 0, 8, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // EXP_LOG s1 uninit
    check_morsel_body(enc(0x49, FLAG_SCALAR_RHS, 8, 12, 8, 13, 0, 0), IMPULSE_VM_OK);      // EXP_LOG scalar=true
    check_morsel_body(enc(0x4A, 0, 6, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // TRIG_HYP s1 uninit
    check_morsel_body(enc(0x4A, FLAG_SCALAR_RHS, 6, 12, 8, 13, 0, 0), IMPULSE_VM_OK);      // TRIG_HYP scalar=true
    check_morsel_body(enc(0x4B, 0, 1, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // ACT s1 uninit
    check_morsel_body(enc(0x4B, FLAG_SCALAR_RHS, 1, 12, 8, 13, 0, 0), IMPULSE_VM_OK);      // ACT scalar=true
    check_morsel_body(enc(0x4C, 0, 0, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // INT_BITWISE s1 uninit
    check_morsel_body(enc(0x4C, FLAG_SCALAR_RHS, 0, 12, 8, 13, 0, 0), IMPULSE_VM_OK);      // INT_BITWISE scalar=true
    check_morsel_body(enc(0x4D, 0, 0, 12, 13, 8, 9, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // TERNARY s1 uninit
    check_morsel_body(enc(0x4D, FLAG_SCALAR_RHS, 0, 12, 8, 13, 9, 0), IMPULSE_VM_OK);      // TERNARY scalar=true
    check_morsel_body(enc(0x4D, 0, 2, 12, 8, 9, 13, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // TERNARY subop=2 s3
    check_morsel_body(enc(0x4D, 0, 4, 12, 8, 9, 13, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // TERNARY subop=4 s3
    check_morsel_body(enc(0x4D, 0, 6, 12, 8, 9, 13, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // TERNARY subop=6 s3
    check_morsel_body(enc(0x4E, 0, 0, 12, 13, 8, 9, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // BLEND s1 uninit
    check_morsel_body(enc(0x4E, FLAG_SCALAR_RHS, 0, 12, 8, 13, 9, 0), IMPULSE_VM_OK);      // BLEND scalar=true
    check_morsel_body(enc(0x4E, 0, 2, 12, 8, 9, 13, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // BLEND subop=2 s3
    check_morsel_body(enc(0x6A, 0, 4, 12, 8, 9, 0, 0), IMPULSE_VM_OK);                     // RERANK subop=4 ok
    check_morsel_body(enc(0x6A, 0, 4, 12, 13, 8, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // RERANK s1 uninit
    check_morsel_body(enc(0x6A, 0, 4, 12, 8, 13, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // RERANK s2 uninit
    check_morsel_body(enc(0x51, 0, 2, 12, 8, 0, 0, 0), IMPULSE_VM_OK);                     // VEC_POINT subop=2 ok
    check_morsel_body(enc(0x51, 0, 2, 12, 13, 0, 0, 0), IMPULSE_VM_ERR_VALIDATION_FAILED); // VEC_POINT s1 uninit

    std::printf("test_mcdc_validator_planner_and_cabi: PASS\n");
}

#include "vm/impulse_bytecode_emitter.hpp"
#include <filesystem>
#undef OP_HALT

static std::string v11_tmp_path(const char* name) {
    return (std::filesystem::temp_directory_path() / name).string();
}

static void test_v11_emitter_const_pool_params_and_collect_e2e() {
    using namespace impulse::compiler;
    using namespace impulse::compiler;

    // 1. Build a 5-node chain snapshot (0->1->2->3->4) on disk via impulse_writer
    const std::string path = v11_tmp_path("test_v11_emitter_e2e.imps");
    impulse_writer_t* w = impulse_writer_create(path.c_str(), 0);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, 0, "Node") == IMPULSE_OK);
    uint32_t roff[6] = {0, 1, 2, 3, 4, 4};
    uint32_t cidx[4] = {1, 2, 3, 4};
    CHECK(impulse_writer_add_relation(w, 0, 0, 1, 5, 4, 0, roff, sizeof(roff), cidx, sizeof(cidx)) == IMPULSE_OK);
    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t open_st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(path.c_str(), &open_st);
    CHECK(snap != nullptr && open_st == IMPULSE_OK);

    // 2. Compile 2-hop walk + collect list via ImpulseBytecodeEmitter
    auto w1 = std::make_shared<ScmWalk>();
    w1->relation_name = "NEXT"; w1->direction = WalkDirection::FORWARD_CSR; w1->physical_rel_id = 0;
    auto w2 = std::make_shared<ScmWalk>();
    w2->relation_name = "NEXT"; w2->direction = WalkDirection::FORWARD_CSR; w2->physical_rel_id = 0;
    auto c_list = std::make_shared<ScmCollect>();
    c_list->output_type = ScmCollect::OutputType::LIST;
    auto two_hop = std::make_shared<ScmProgram>(std::vector<AstPtr>{w1, w2, c_list});
    auto compiled = ImpulseBytecodeEmitter::emit(two_hop, snap, 0);
    CHECK(!compiled.impb_bytes.empty());

    alignas(128) static uint8_t raw[1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(raw, sizeof(raw), &ws) == IMPULSE_VM_OK);

    uint64_t seed_ids[1] = {0ULL};
    impulse_vm_param_binding_t bind{};
    bind.param_id = 0u;
    bind.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
    bind.domain_id = 0u;
    bind.count = 1u;
    bind.data_ptr = seed_ids;

    impulse_vm_params_t params{};
    params.gas_limit = 100000ULL;
    params.bindings = &bind;
    params.binding_count = 1u;

    alignas(64) uint8_t result_buf[4096];
    size_t result_bytes = 0;

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, ws, result_buf, sizeof(result_buf), &result_bytes);
    g_track_allocs.store(false, std::memory_order_relaxed);

    CHECK(rc == IMPULSE_VM_OK);
    CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0u);
    CHECK(result_bytes > 0u);
    CHECK(impulse_vm_get_output_count(ws) == 1u);
    impulse_vm_output_view_t ov{};
    CHECK(impulse_vm_get_output(ws, 0, &ov) == 1);
    CHECK(ov.length == 1u);
    CHECK(ov.i64_data != nullptr && ov.i64_data[0] == 2);

    // 3. Compile Fixpoint Kleene* + COUNT reduction -> scalar 4 from seed {1}
    auto fix_node = std::make_shared<ScmFixpoint>("NEXT", WalkDirection::FORWARD_CSR, 100);
    fix_node->physical_rel_id = 0;
    auto c_bs = std::make_shared<ScmCollect>();
    c_bs->output_type = ScmCollect::OutputType::BITSET;
    auto fix_prog = std::make_shared<ScmProgram>(std::vector<AstPtr>{
        fix_node,
        std::make_shared<ScmReduce>(ScmReduce::Op::COUNT),
        c_bs,
    });
    auto compiled_fix = ImpulseBytecodeEmitter::emit(fix_prog, snap, 0);
    seed_ids[0] = 1ULL;
    rc = impulse_vm_execute(
        compiled_fix.impb_bytes.data(), compiled_fix.impb_bytes.size(),
        snap, &params, ws, nullptr, 0, nullptr);
    CHECK(rc == IMPULSE_VM_OK);
    CHECK(impulse_vm_get_output_count(ws) == 1u);
    CHECK(impulse_vm_get_output(ws, 0, &ov) == 1);
    CHECK(ov.length == 1u && ov.i64_data[0] == 4);

    // 4. Test .impb const_pool roundtrip (Frontier) with 0 allocs
    VmProgramBuilder pb;
    uint32_t f_cp = pb.add_const_pool_frontier({1ULL, 3ULL});
    pb.emit_u16(impulse::vm::Opcode::OP_LOAD_CONST_POOL, impulse::vm::subop::kLOAD_CONST_POOL_FRONTIER,
                0, 0, 0, 0, 0, static_cast<uint16_t>(f_cp), 0u);
    pb.emit_u16(impulse::vm::Opcode::OP_COLLECT, impulse::vm::subop::kCOLLECT_FRONTIER_IDS,
                0, 0, 0, 0, 0, 0u, 0u);
    pb.emit(impulse::vm::Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
    auto cp_impb = pb.build_impb(0, 0, 1);

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    rc = impulse_vm_execute(cp_impb.data(), cp_impb.size(), snap, nullptr, ws, nullptr, 0, nullptr);
    g_track_allocs.store(false, std::memory_order_relaxed);
    CHECK(rc == IMPULSE_VM_OK);
    CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0u);
    CHECK(impulse_vm_get_output(ws, 0, &ov) == 1);
    CHECK(ov.length == 2u && ov.i64_data[0] == 1 && ov.i64_data[1] == 3);

    impulse_snapshot_close(snap);
    std::printf("test_v11_emitter_const_pool_params_and_collect_e2e: PASS (0 allocs)\n");
}

static void test_v11_imps_coo_roundtrip_and_hardening() {
    const std::string out_path_str = v11_tmp_path("v11_coo_cpp_roundtrip.imps");
    const char* out_path = out_path_str.c_str();
    impulse_writer_t* w = impulse_writer_create(out_path, IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_INT32, "User") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, 6) == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_dense_id_width(w, 0, 2) == IMPULSE_OK); // uint16_t
    CHECK(impulse_writer_add_domain(w, 1, IMPULSE_KEY_TYPE_INT32, "Item") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 1, 10) == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_dense_id_width(w, 1, 4) == IMPULSE_OK); // uint32_t

    // Relation 0: COO-only unsorted, uint16 src, uint32 tgt, explicit uint32 edge IDs, f64 weights
    const uint16_t coo_src0[5] = {2, 0, 1, 0, 2};
    const uint32_t coo_tgt0[5] = {7, 3, 7, 5, 3};
    const uint32_t coo_eid0[5] = {4, 1, 0, 3, 2};
    const double   weights0[5] = {1.5, 2.5, 3.0, 4.0, 10.0};
    CHECK(impulse_writer_add_relation_ex(
        w, 0, 1, 0, 4, 4, 6, 5, 0,
        nullptr, 0, nullptr, 0,
        nullptr, 0, nullptr, 0,
        coo_src0, sizeof(coo_src0),
        coo_tgt0, sizeof(coo_tgt0),
        coo_eid0, sizeof(coo_eid0),
        IMPULSE_COO_ORDER_UNSORTED) == IMPULSE_OK);
    CHECK(impulse_writer_add_attribute(w, 0, "weight", 7, 1, weights0, sizeof(weights0), nullptr, 0) == IMPULSE_OK);

    // Relation 1: CSR + COO SRC_TGT, identity edge IDs (coo_edge_id = nullptr)
    const uint32_t csr_ro1[7]  = {0, 2, 3, 5, 5, 5, 5};
    const uint32_t csr_ct1[5]  = {3, 5, 7, 3, 7};
    const uint16_t coo_src1[5] = {0, 0, 1, 2, 2};
    const uint32_t coo_tgt1[5] = {3, 5, 7, 3, 7};
    CHECK(impulse_writer_add_relation_ex(
        w, 0, 1, 0, 4, 4, 6, 5, 0,
        csr_ro1, sizeof(csr_ro1), csr_ct1, sizeof(csr_ct1),
        nullptr, 0, nullptr, 0,
        coo_src1, sizeof(coo_src1),
        coo_tgt1, sizeof(coo_tgt1),
        nullptr, 0,
        IMPULSE_COO_ORDER_SRC_TGT) == IMPULSE_OK);

    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(out_path, &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_snapshot_version(snap) == 11);
    impulse_domain_catalog_entry_t d0{}, d1{};
    CHECK(impulse_snapshot_get_domain_entry(snap, 0, &d0, nullptr) == IMPULSE_OK && d0.dense_id_width == 2);
    CHECK(impulse_snapshot_get_domain_entry(snap, 1, &d1, nullptr) == IMPULSE_OK && d1.dense_id_width == 4);
    impulse_relation_directory_entry_t r0{}, r1{};
    CHECK(impulse_snapshot_get_relation_entry(snap, 0, &r0) == IMPULSE_OK);
    CHECK(r0.csr_row_off_bytes == 0 && r0.coo_src_bytes == sizeof(coo_src0) && r0.coo_tgt_bytes == sizeof(coo_tgt0));
    CHECK(r0.coo_edge_id_bytes == sizeof(coo_eid0) && r0.coo_order == IMPULSE_COO_ORDER_UNSORTED);
    CHECK(impulse_snapshot_get_relation_entry(snap, 1, &r1) == IMPULSE_OK);
    CHECK(r1.csr_row_off_bytes == sizeof(csr_ro1) && r1.coo_edge_id_bytes == 0 && r1.coo_order == IMPULSE_COO_ORDER_SRC_TGT);

    CHECK(impulse_vm_prepare_snapshot(snap) == IMPULSE_VM_OK);

    alignas(128) static uint8_t scratch[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(scratch, sizeof(scratch), &ws) == IMPULSE_VM_OK);

    // Program: OP_WALK_MORSEL.coo_fwd(rel=0) + GATHER_EDGE_ATTR + MORSEL_COMMIT.scatter_add + VEC_REDUCE.sum
    std::vector<uint64_t> prog = {
        enc(0x21, 0, 0, 0, 0, 0, 0, 0),            // F0 = all(dom 0)
        enc(0x50, 0, 12, 1, 0, 0, 0, 1),           // V1 = VEC_INIT.dom_f64(dom 1, 0.0)
        enc(0x35, 0, 2, 0, 0, 0, 0, (3u << 16)),   // WALK_MORSEL.coo_fwd(F0, rel=0, bodyLen=3)
        enc(0x42, 0, 0, 11, 10, 0, 0, 0),          // V11 = GATHER_EDGE_ATTR(V10, rel=0, attr=0)
        enc(0x37, 0, 2, 1, 9, 11, 0, 1),           // MORSEL_COMMIT.scatter_add(V1[dom 1], V9, V11)
        enc(0x38, 0, 0, 0, 0, 0, 0, (3u << 16)),   // MORSEL_END
        enc(0x52, 0, 0, 0, 1, 0, 0, 0),            // R0 = VEC_REDUCE.sum(V1) == 21.0
        enc(0x30, 0, 8, 2, 0, 0, 0, 0),            // F2 = WALK.coo_fwd(F0, rel=0) -> {3,5,7}
        enc(0x24, 0, 0, 1, 2, 0, 0, 0),            // R1 = card(F2) == 3
        enc(0x30, 0, 9, 3, 2, 0, 0, 0),            // F3 = WALK.coo_rev(F2, rel=0) -> {0,1,2}
        enc(0x24, 0, 0, 2, 3, 0, 0, 0),            // R2 = card(F3) == 3
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),            // HALT
    };
    auto impb = build_impb(prog);

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    impulse_vm_status_t rc = impulse_vm_execute(impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr);
    g_track_allocs.store(false, std::memory_order_relaxed);
    CHECK(rc == IMPULSE_VM_OK);
    CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0u);
    const auto* st_v11 = impulse_vm_get_state(ws);
    double sum_val = 0.0;
    std::memcpy(&sum_val, &st_v11->r_regs[0], sizeof(double));
    CHECK(std::abs(sum_val - 21.0) < 1e-9);
    CHECK(st_v11->r_regs[1] == 3ULL);
    CHECK(st_v11->r_regs[2] == 3ULL);
    impulse_snapshot_close(snap);

    // Negative hardening: bad dense_id_width = 3, bad coo_order = 5
    {
        const std::string bad_path = v11_tmp_path("v11_coo_bad_arg.imps");
        impulse_writer_t* badw = impulse_writer_create(bad_path.c_str(), 0);
        CHECK(impulse_writer_add_domain(badw, 0, IMPULSE_KEY_TYPE_INT32, "U") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_dense_id_width(badw, 0, 3) == IMPULSE_ERR_INVALID_ARGUMENT);
        CHECK(impulse_writer_add_relation_ex(
            badw, 0, 0, 0, 4, 4, 2, 1, 0,
            nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
            coo_src0, 4, coo_tgt0, 4, nullptr, 0, 5) == IMPULSE_ERR_INVALID_ARGUMENT);
        impulse_writer_destroy(badw);
    }
    // Negative hardening: non-virtual relation with edge_count > 0 and no CSR/CSC/COO -> rejected on open
    {
        const std::string empty_rel_str = v11_tmp_path("v11_coo_no_layout.imps");
        const char* empty_rel_path = empty_rel_str.c_str();
        impulse_writer_t* ew = impulse_writer_create(empty_rel_path, 0);
        CHECK(impulse_writer_add_domain(ew, 0, IMPULSE_KEY_TYPE_INT32, "U") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(ew, 0, 4) == IMPULSE_OK);
        CHECK(impulse_writer_add_relation_ex(
            ew, 0, 0, 0, 4, 4, 4, 2, 0,
            nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
            nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        CHECK(impulse_writer_finalize(ew) == IMPULSE_OK);
        impulse_writer_destroy(ew);
        impulse_status_t est = IMPULSE_OK;
        CHECK(impulse_snapshot_open(empty_rel_path, &est) == nullptr && est == IMPULSE_ERR_INVALID_ARGUMENT);
        std::remove(empty_rel_path);
    }
    std::printf("test_v11_imps_coo_roundtrip_and_hardening: PASS (0 allocs)\n");
}

static void test_v11_imps_decimal64_morsel_and_load_column() {
    const std::string out_path_str = v11_tmp_path("v11_decimal64_e2e.imps");
    const char* out_path = out_path_str.c_str();

    impulse_writer_t* w = impulse_writer_create(out_path, 0);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_INT32, "Account") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);

    // Non-nullable DECIMAL64(18, 2) node attribute: [1000, 2000, 3000, 4000] (sum = 10000)
    const int64_t node_bal[4] = {1000LL, 2000LL, 3000LL, 4000LL};
    CHECK(impulse_writer_add_domain_attribute_decimal64(
        w, 0, "balance", 0x15u, 1u, 18u, 2u, node_bal, sizeof(node_bal)) == IMPULSE_OK);

    // CSR edges: 0->1 (e0), 0->2 (e1), 1->2 (e2), 2->3 (e3)
    const uint32_t csr_ro[5] = {0, 2, 3, 4, 4};
    const uint32_t csr_ct[4] = {1, 2, 2, 3};
    CHECK(impulse_writer_add_relation_ex(
        w, 0, 0, 0, 4, 4, 4, 4, 0,
        csr_ro, sizeof(csr_ro), csr_ct, sizeof(csr_ct),
        nullptr, 0, nullptr, 0,
        nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);

    // Nullable DECIMAL64(18, 2) edge attribute (0x95): 128B-padded validity bitmap + 4 * int64_t
    // Valid edges: e0=150, e1=NULL, e2=250, e3=350 (bitmap = 0b1101 = 0x0D)
    alignas(128) uint8_t edge_buf[128 + 4 * sizeof(int64_t)]{};
    edge_buf[0] = 0x0Du;
    const int64_t edge_vals[4] = {150LL, 999999LL, 250LL, 350LL};
    std::memcpy(edge_buf + 128, edge_vals, sizeof(edge_vals));
    CHECK(impulse_writer_add_attribute_decimal64(
        w, 0, "fee", 0x95u, 1u, 18u, 2u, edge_buf, sizeof(edge_buf)) == IMPULSE_OK);

    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(out_path, &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_vm_prepare_snapshot(snap) == IMPULSE_VM_OK);

    alignas(128) static uint8_t scratch[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(scratch, sizeof(scratch), &ws) == IMPULSE_VM_OK);

    // Program:
    //  1) OP_LOAD_COLUMN.node_attr(dom=0, attr=0) -> V0 (DECIMAL64 tagged I64)
    //     R0 = VEC_REDUCE.sum_i64_chk(V0) == 10000
    //  2) OP_WALK_MORSEL.fwd(F0=all(dom 0), rel=0):
    //     M4 (V12) = GATHER_NODE_ATTR(M0=V8, dom=0, attr=0)  [src balance, 0x15 -> I64]
    //     M5 (V13) = GATHER_EDGE_ATTR(M2=V10, rel=0, attr=0) [edge fee, 0x95 -> nullable I64]
    //     M6 (V14) = VEC_DECIMAL_ALU.add_chk(V12, V13)       [e0:1150, e1:NULL, e2:2250, e3:3350]
    //     MORSEL_COMMIT.scatter_add_chk(V1, M1=V9, M6=V14)   [node1+=1150, node2+=2250, node3+=3350]
    //  3) R1 = VEC_REDUCE.sum_i64_chk(V1) == 6750
    std::vector<uint64_t> prog = {
        enc(0x40, 0, 0, 0, 0, 0, 0, 0),            // V0 = LOAD_COLUMN.node_attr(dom=0, attr=0)
        enc(0x52, 0, 11, 0, 0, 0, 0, 0),           // R0 = VEC_REDUCE.sum_i64_chk(V0) == 10000
        enc(0x21, 0, 0, 0, 0, 0, 0, 0),            // F0 = all(dom 0)
        enc(0x50, 0, 8, 1, 0, 0, 0, 0),            // V1 = VEC_INIT.dom_i64(dom 0, 0)
        enc(0x35, 0, 0, 0, 0, 0, 0, (5u << 16)),   // WALK_MORSEL.fwd(F0, rel=0, end_off=5)
        enc(0x41, 0, 0, 12, 8, 0, 0, 0),           // V12 = GATHER_NODE_ATTR(V8, dom=0, attr=0)
        enc(0x42, 0, 0, 13, 10, 0, 0, 0),          // V13 = GATHER_EDGE_ATTR(V10, rel=0, attr=0)
        enc(0x58, 0, 0, 14, 12, 13, 0, 0),         // V14 = VEC_DECIMAL_ALU.add_chk(V12, V13)
        enc(0x37, 0, 9, 1, 9, 14, 0, 0),           // MORSEL_COMMIT.scatter_add_chk(V1, V9, V14)
        enc(0x38, 0, 0, 0, 0, 0, 0, (5u << 16)),   // MORSEL_END
        enc(0x52, 0, 11, 1, 1, 0, 0, 0),           // R1 = VEC_REDUCE.sum_i64_chk(V1) == 6750
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),            // HALT
    };
    auto impb = build_impb(prog);

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_relaxed);
    impulse_vm_status_t rc = impulse_vm_execute(impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr);
    g_track_allocs.store(false, std::memory_order_relaxed);
    CHECK(rc == IMPULSE_VM_OK);
    CHECK(g_alloc_count.load(std::memory_order_relaxed) == 0u);
    const auto* st_v11 = impulse_vm_get_state(ws);
    CHECK(static_cast<int64_t>(st_v11->r_regs[0]) == 10000LL);
    CHECK(static_cast<int64_t>(st_v11->r_regs[1]) == 6750LL);

    impulse_snapshot_close(snap);
    std::remove(out_path);
    std::printf("test_v11_imps_decimal64_morsel_and_load_column: PASS (0 allocs)\n");
}

static void test_imps_string_node_and_edge_attrs() {
    const char* out_path = "test_vm_string_attrs.imps";
    std::remove(out_path);
    impulse_writer_t* w = impulse_writer_create(out_path, 0);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_UINT32, "User") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, 3) == IMPULSE_OK);

    const uint32_t roff[4] = {0u, 2u, 2u, 2u};
    const uint32_t ctgt[2] = {1u, 2u};
    CHECK(impulse_writer_add_relation(
        w, 0, 0, 0, 3, 2, 0, roff, sizeof(roff), ctgt, sizeof(ctgt)) == IMPULSE_OK);

    // Node string attribute: ["admin", "viewer", "guest"]
    const char node_str[] = "adminviewerguest";
    const uint32_t node_off[4] = {0u, 5u, 11u, 16u};
    CHECK(impulse_writer_add_domain_attribute(
        w, 0, "role", IMPULSE_KEY_TYPE_STRING, 1,
        node_str, 16, node_off, sizeof(node_off)) == IMPULSE_OK);

    // Edge string attribute: ["direct", "proxy"]
    const char edge_str[] = "directproxy";
    const uint32_t edge_off[3] = {0u, 6u, 11u};
    CHECK(impulse_writer_add_attribute(
        w, 0, "label", IMPULSE_KEY_TYPE_STRING, 1,
        edge_str, 11, edge_off, sizeof(edge_off)) == IMPULSE_OK);

    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(out_path, &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_vm_prepare_snapshot(snap) == IMPULSE_VM_OK);

    alignas(128) static uint8_t scratch[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(scratch, sizeof(scratch), &ws) == IMPULSE_VM_OK);

    // 1) GATHER_NODE_ATTR on string + VEC_CMP.ne.scalar against i32 -> TYPE_MISMATCH (not OOB)
    std::vector<uint64_t> prog_type_neg = {
        enc(0x20, 0, 1, 0, 0, 0, 0, 0),            // FSEED.single_imm F0, 0
        enc(0x04, 0, 1, 5, 0, 0, 0, 80),           // LOAD_CONST.i32 R5, 80
        enc(0x36, 0, 0, 0, 0, 0, 0, (4u << 16)),   // FILTER_MORSEL F0, end_off=4
        enc(0x41, 0, 0, 12, 8, 0, 0, 0),           // GATHER_NODE_ATTR.vec M4(V12), M0(V8), dom=0, attr=0
        enc(0x45, 0x2, 1, 13, 12, 5, 0, 0),        // VEC_CMP.ne.scalar M5(V13), M4(V12), R5
        enc(0x37, 0, 0, 1, 8, 0, 0, 0),            // MORSEL_COMMIT.yield_frontier F1, M0
        enc(0x38, 0, 0, 0, 0, 0, 0, (4u << 16)),   // MORSEL_END
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),            // HALT
    };
    auto impb_neg = build_impb(prog_type_neg);
    impulse_vm_status_t rc_neg = impulse_vm_execute(
        impb_neg.data(), impb_neg.size(), snap, nullptr, ws, nullptr, 0, nullptr);
    CHECK(rc_neg == IMPULSE_VM_ERR_TYPE_MISMATCH);

    // 2) WALK_MORSEL + GATHER_EDGE_ATTR on string edge attr -> OK
    std::vector<uint64_t> prog_edge_ok = {
        enc(0x21, 0, 0, 0, 0, 0, 0, 0),            // FSEED.all_domain F0, dom=0
        enc(0x35, 0, 0, 0, 0, 0, 0, (3u << 16)),   // WALK_MORSEL.fwd F0, rel=0, end_off=3
        enc(0x42, 0, 0, 12, 10, 0, 0, 0),          // GATHER_EDGE_ATTR.vec M4(V12), M2(V10), rel=0, attr=0
        enc(0x37, 0, 0, 1, 9, 0, 0, 0),            // MORSEL_COMMIT.yield_frontier F1, M1(V9), dom=0
        enc(0x38, 0, 0, 0, 0, 0, 0, (3u << 16)),   // MORSEL_END
        enc(0x00, 0, 0, 0, 0, 0, 0, 0),            // HALT
    };
    auto impb_ok = build_impb(prog_edge_ok);
    impulse_vm_status_t rc_ok = impulse_vm_execute(
        impb_ok.data(), impb_ok.size(), snap, nullptr, ws, nullptr, 0, nullptr);
    CHECK(rc_ok == IMPULSE_VM_OK);

    impulse_snapshot_close(snap);
    std::remove(out_path);
    std::printf("test_imps_string_node_and_edge_attrs: PASS\n");
}

static void test_csc_edge_id_perm_and_spmv_pool_reuse() {
    using namespace impulse::compiler;

    // 1) .imps v0.11 with non-identity CSC edge-ID permutation (csc_edge_id(p) != p for every edge):
    //    CSR: e0: 0->2 (w=10), e1: 0->3 (w=100), e2: 1->0 (w=7), e3: 2->1 (w=3), e4: 3->1 (w=50)
    //    CSC: v=0: {1 (e2)}, v=1: {2 (e3), 3 (e4)}, v=2: {0 (e0)}, v=3: {0 (e1)}
    const std::string ok_path = v11_tmp_path("v11_csc_edge_id_perm.imps");
    {
        impulse_writer_t* w = impulse_writer_create(ok_path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_INT32, "Node") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
        const double init_v[4] = {1.0, 2.0, 4.0, 8.0};
        CHECK(impulse_writer_add_domain_attribute(w, 0, "x", 7, 1, init_v, sizeof(init_v), nullptr, 0) == IMPULSE_OK);

        const uint32_t csr_ro[5] = {0, 2, 3, 4, 5};
        const uint32_t csr_ct[5] = {2, 3, 0, 1, 1};
        const uint32_t csc_ro[5] = {0, 1, 3, 4, 5};
        const uint32_t csc_cs[5] = {1, 2, 3, 0, 0};
        const uint32_t csc_eid[5] = {2, 3, 4, 0, 1};
        const double weights[5] = {10.0, 100.0, 7.0, 3.0, 50.0};

        CHECK(impulse_writer_add_relation_ex(
            w, 0, 0, 0, 4, 4, 4, 5, 0,
            csr_ro, sizeof(csr_ro), csr_ct, sizeof(csr_ct),
            csc_ro, sizeof(csc_ro), csc_cs, sizeof(csc_cs),
            nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        CHECK(impulse_writer_set_relation_csc_edge_ids(w, 0, csc_eid, sizeof(csc_eid)) == IMPULSE_OK);
        CHECK(impulse_writer_add_attribute(w, 0, "w", 7, 1, weights, sizeof(weights), nullptr, 0) == IMPULSE_OK);
        CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);
    }

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(ok_path.c_str(), &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_vm_prepare_snapshot(snap) == IMPULSE_VM_OK);

    alignas(128) static uint8_t scratch[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(scratch, sizeof(scratch), &ws) == IMPULSE_VM_OK);

    VmProgramBuilder pb;
    pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);                 // F0 = all(dom 0)
    pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0 = x
    pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_REV_MIN_PLUS, 0, 1, 0, 0, 0, 0, 0);     // V1 = rev_min_plus
    pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_REV_PLUS_TIMES, 0, 2, 0, 0, 0, 0, 0);   // V2 = rev_plus_times
    pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 1, 0, 0, 0, 0);        // slot 0: V1
    pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 2, 0, 0, 1, 0);        // slot 1: V2
    pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
    auto impb = pb.build_impb(0, 0, 1);

    CHECK(impulse_vm_execute(impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK);
    impulse_vm_output_view_t out_min{}, out_sum{};
    CHECK(impulse_vm_get_output(ws, 0, &out_min) == 1 && out_min.length == 4u);
    CHECK(impulse_vm_get_output(ws, 1, &out_sum) == 1 && out_sum.length == 4u);
    CHECK(std::abs(out_min.f64_data[0] - 14.0) < 1e-9);
    CHECK(std::abs(out_min.f64_data[1] - 8.0) < 1e-9);
    CHECK(std::abs(out_min.f64_data[2] - 5.0) < 1e-9);
    CHECK(std::abs(out_min.f64_data[3] - 52.0) < 1e-9);
    CHECK(std::abs(out_sum.f64_data[0] - 840.0) < 1e-9);
    CHECK(std::abs(out_sum.f64_data[1] - 7.0) < 1e-9);
    CHECK(std::abs(out_sum.f64_data[2] - 6.0) < 1e-9);
    CHECK(std::abs(out_sum.f64_data[3] - 100.0) < 1e-9);
    impulse_snapshot_close(snap);
    std::remove(ok_path.c_str());

    // 2) Legacy .imps without csc_edge_id_offset MUST fail fast on OP_SPMV.rev_* with edge attr
    const std::string legacy_path = v11_tmp_path("v11_csc_no_edge_id.imps");
    {
        impulse_writer_t* w = impulse_writer_create(legacy_path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_INT32, "Node") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
        const double init_v[4] = {1.0, 2.0, 4.0, 8.0};
        CHECK(impulse_writer_add_domain_attribute(w, 0, "x", 7, 1, init_v, sizeof(init_v), nullptr, 0) == IMPULSE_OK);
        const uint32_t csr_ro[5] = {0, 2, 3, 4, 5};
        const uint32_t csr_ct[5] = {2, 3, 0, 1, 1};
        const uint32_t csc_ro[5] = {0, 1, 3, 4, 5};
        const uint32_t csc_cs[5] = {1, 2, 3, 0, 0};
        const double weights[5] = {10.0, 100.0, 7.0, 3.0, 50.0};
        CHECK(impulse_writer_add_relation_ex(
            w, 0, 0, 0, 4, 4, 4, 5, 0,
            csr_ro, sizeof(csr_ro), csr_ct, sizeof(csr_ct),
            csc_ro, sizeof(csc_ro), csc_cs, sizeof(csc_cs),
            nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        CHECK(impulse_writer_add_attribute(w, 0, "w", 7, 1, weights, sizeof(weights), nullptr, 0) == IMPULSE_OK);
        CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);
    }
    impulse_snapshot_t* legacy_snap = impulse_snapshot_open(legacy_path.c_str(), &st);
    CHECK(legacy_snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_vm_prepare_snapshot(legacy_snap) == IMPULSE_VM_OK);
    CHECK(impulse_vm_execute(impb.data(), impb.size(), legacy_snap, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_INVALID_OPERAND);
    impulse_snapshot_close(legacy_snap);
    std::remove(legacy_path.c_str());

    // 3) Iterative OP_SPMV.fwd_max_plus.accum pool reuse: 100 iterations over 4096 nodes (~32KB/vec = 3.2MB without reuse)
    //    executed inside a 512 KB scratch workspace -> MUST succeed with bounded arena pos.
    const std::string loop_path = v11_tmp_path("v11_spmv_pool_reuse.imps");
    constexpr uint32_t kN = 4096u;
    {
        impulse_writer_t* w = impulse_writer_create(loop_path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_INT32, "Node") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 0, kN) == IMPULSE_OK);
        std::vector<double> init_x(kN, 0.0);
        init_x[0] = 1.0;
        CHECK(impulse_writer_add_domain_attribute(w, 0, "x", 7, 1, init_x.data(), init_x.size() * sizeof(double), nullptr, 0) == IMPULSE_OK);
        std::vector<uint32_t> ro(kN + 1u, 0u);
        std::vector<uint32_t> ct;
        std::vector<double> wt;
        for (uint32_t u = 0; u < kN; ++u) {
            ro[u] = static_cast<uint32_t>(ct.size());
            if (u + 1u < kN) { ct.push_back(u + 1u); wt.push_back(1.0); }
        }
        ro[kN] = static_cast<uint32_t>(ct.size());
        CHECK(impulse_writer_add_relation_ex(
            w, 0, 0, 0, 4, 4, kN, ct.size(), 0,
            ro.data(), ro.size() * sizeof(uint32_t), ct.data(), ct.size() * sizeof(uint32_t),
            nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        CHECK(impulse_writer_add_attribute(w, 0, "w", 7, 1, wt.data(), wt.size() * sizeof(double), nullptr, 0) == IMPULSE_OK);
        CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);
    }
    impulse_snapshot_t* loop_snap = impulse_snapshot_open(loop_path.c_str(), &st);
    CHECK(loop_snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_vm_prepare_snapshot(loop_snap) == IMPULSE_VM_OK);

    alignas(128) static uint8_t tight_scratch[512 * 1024];
    impulse_vm_workspace_t* tight_ws = nullptr;
    CHECK(impulse_workspace_init(tight_scratch, sizeof(tight_scratch), &tight_ws) == IMPULSE_VM_OK);

    VmProgramBuilder lb;
    lb.emit_load_const_i64(0, 100); // R0 = 100 iters
    lb.emit_load_const_i64(1, 1);   // R1 = 1
    lb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0);
    lb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0 = x
    size_t lpc = lb.pc();
    lb.emit(Opcode::OP_MOV, subop::kMOV_V, 0, 3, 0, 0, 0, 0);                                 // V3 = V0 (aliased)
    lb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MAX_PLUS, FLAG_ACCUM, 3, 0, 0, 0, 0, 0);    // V3 = max_plus(V0)
    lb.emit(Opcode::OP_MOV, subop::kMOV_V, 0, 0, 3, 0, 0, 0);                                 // V0 = V3
    lb.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_SUB, 0, 0, 0, 1, 0, 0);         // R0 -= 1
    size_t jpc = lb.pc();
    lb.emit(Opcode::OP_JCC, subop::kJCC_JNZ, 0, 0, 0, 0, 0,
            static_cast<uint32_t>(static_cast<int32_t>(lpc) - static_cast<int32_t>(jpc)));
    lb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
    lb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
    auto loop_impb = lb.build_impb(0, 0, 1);

    impulse_vm_params_t lp{};
    lp.gas_limit = UINT64_MAX;
    CHECK(impulse_vm_execute(loop_impb.data(), loop_impb.size(), loop_snap, &lp, tight_ws, nullptr, 0, nullptr) == IMPULSE_VM_OK);
    impulse_vm_output_view_t lout{};
    CHECK(impulse_vm_get_output(tight_ws, 0, &lout) == 1 && lout.length == kN);
    CHECK(std::abs(lout.f64_data[100] - 101.0) < 1e-9);
    impulse_snapshot_close(loop_snap);
    std::remove(loop_path.c_str());

    std::printf("test_csc_edge_id_perm_and_spmv_pool_reuse: PASS (tight_arena_used=%zuB / %zuB)\n",
                tight_ws->arena.pos, tight_ws->arena.cap);
}

static void test_swe_sweep_spmv_fixpoint_dag_compact_and_spill() {
    using impulse::compiler::VmProgramBuilder;
    // 1) OP_SPMV subops 9..15 positive & negative tests on a 4-node DAG:
    //    0 -> 1 (w=2), 0 -> 2 (w=10), 1 -> 2 (w=3), 2 -> 3 (w=4)
    //    Forward min-plus from 0 (init [0, NaN, NULL, NULL]): [0, 2, 5, 9]
    //    Forward max-plus from 0:                             [0, 2, 10, 14]
    //    Reverse min-plus from 3 (init [NULL, NULL, NULL, 0]): [9, 7, 4, 0]
    //    Reverse max-plus from 3:                              [14, 7, 4, 0]
    const std::string dag_path = v11_tmp_path("v11_spmv_dag_fp.imps");
    {
        impulse_writer_t* w = impulse_writer_create(dag_path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_INT32, "Node") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
        CHECK(impulse_writer_add_domain(w, 1, IMPULSE_KEY_TYPE_INT32, "Other") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 1, 2) == IMPULSE_OK);

        // Node attr 0: fwd_init with NaN at slot 1 (tests NaN -> NULL canonicalization!)
        const double fwd_init[4] = {0.0, std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0};
        const uint8_t fwd_bm = 0x03u; // slots 0, 1 valid (slot 1 is NaN), slots 2, 3 NULL
        // Write nullable attribute: 128B padded bitmap + payload
        std::vector<uint8_t> fwd_buf(128u + sizeof(fwd_init), 0u);
        fwd_buf[0] = fwd_bm;
        std::memcpy(fwd_buf.data() + 128u, fwd_init, sizeof(fwd_init));
        CHECK(impulse_writer_add_domain_attribute(w, 0, "fwd_init", static_cast<uint8_t>(7u | 0x80u), 1,
                                                  fwd_buf.data(), fwd_buf.size(), nullptr, 0) == IMPULSE_OK);

        // Node attr 1: rev_init = [NULL, NULL, NULL, 0.0]
        const double rev_init[4] = {0.0, 0.0, 0.0, 0.0};
        std::vector<uint8_t> rev_buf(128u + sizeof(rev_init), 0u);
        rev_buf[0] = 0x08u; // only slot 3 valid
        std::memcpy(rev_buf.data() + 128u, rev_init, sizeof(rev_init));
        CHECK(impulse_writer_add_domain_attribute(w, 0, "rev_init", static_cast<uint8_t>(7u | 0x80u), 1,
                                                  rev_buf.data(), rev_buf.size(), nullptr, 0) == IMPULSE_OK);

        // Rel 0: DAG on dom 0 -> dom 0 with CSC + CSC edge IDs
        const uint32_t csr_ro[5] = {0, 2, 3, 4, 4};
        const uint32_t csr_ct[4] = {1, 2, 2, 3};
        const uint32_t csc_ro[5] = {0, 0, 1, 3, 4};
        const uint32_t csc_cs[4] = {0, 0, 1, 2};
        const uint32_t csc_eid[4] = {0, 1, 2, 3};
        const double weights[4] = {2.0, 10.0, 3.0, 4.0};
        CHECK(impulse_writer_add_relation_ex(
            w, 0, 0, 0, 4, 4, 4, 4, 0,
            csr_ro, sizeof(csr_ro), csr_ct, sizeof(csr_ct),
            csc_ro, sizeof(csc_ro), csc_cs, sizeof(csc_cs),
            nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        // Low #14: mismatched csc_edge_id_bytes rejected
        CHECK(impulse_writer_set_relation_csc_edge_ids(w, 0, csc_eid, 8) == IMPULSE_ERR_INVALID_ARGUMENT);
        CHECK(impulse_writer_set_relation_csc_edge_ids(w, 0, csc_eid, sizeof(csc_eid)) == IMPULSE_OK);
        CHECK(impulse_writer_add_attribute(w, 0, "w", 7, 1, weights, sizeof(weights), nullptr, 0) == IMPULSE_OK);

        // Rel 1: Cycle 0 -> 1 -> 0 (negative weight -1 on 1->0 triggers cycle gas exhaustion on fixpoint,
        //        and back-edge 1->0 triggers INVALID_OPERAND on DAG even when node 1 is inactive!)
        const uint32_t cyc_ro[5] = {0, 1, 2, 2, 2};
        const uint32_t cyc_ct[2] = {1, 0};
        const double cyc_w[2] = {-1.0, -1.0};
        CHECK(impulse_writer_add_relation_ex(
            w, 0, 0, 0, 4, 4, 4, 2, 0,
            cyc_ro, sizeof(cyc_ro), cyc_ct, sizeof(cyc_ct),
            nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        CHECK(impulse_writer_add_attribute(w, 1, "w", 7, 1, cyc_w, sizeof(cyc_w), nullptr, 0) == IMPULSE_OK);

        // Rel 2: Cross-domain 0 -> 1 (domain mismatch for fixpoint/DAG)
        const uint32_t x_ro[5] = {0, 1, 1, 1, 1};
        const uint32_t x_ct[1] = {0};
        CHECK(impulse_writer_add_relation_ex(
            w, 0, 1, 0, 4, 4, 4, 1, 0,
            x_ro, sizeof(x_ro), x_ct, sizeof(x_ct),
            nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);

        CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);
    }

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(dag_path.c_str(), &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_vm_prepare_snapshot(snap) == IMPULSE_VM_OK);

    alignas(128) static uint8_t scratch[2 * 1024 * 1024];
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(scratch, sizeof(scratch), &ws) == IMPULSE_VM_OK);

    // 1a) Positive: subops 9, 10, 11, 12, 13, 14, 15
    {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(0, 0); // R0 = 0
        pb.emit_load_const_i64(1, 3); // R1 = 3
        pb.emit_u16(Opcode::OP_FSEED, 2, 0, 0, 0, 0, 0, 0, 0); // F0 = {0}
        pb.emit_u16(Opcode::OP_FSEED, 2, 0, 1, 1, 0, 0, 0, 0); // F1 = {3}
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0 = fwd_init
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 1, 0, 0, 0, 0, 1); // V1 = rev_init

        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MIN_PLUS_FIXPOINT, 0, 2, 0, 0, 0, 0, 0); // V2
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_REV_MIN_PLUS_FIXPOINT, 0, 3, 1, 1, 0, 0, 0); // V3
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MAX_PLUS_FIXPOINT, 0, 4, 0, 0, 0, 0, 0); // V4
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_REV_MAX_PLUS_FIXPOINT, 0, 5, 1, 1, 0, 0, 0); // V5
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MIN_PLUS_DAG,      0, 6, 0, 0, 0, 0, 0); // V6
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_REV_MIN_PLUS_DAG,      0, 7, 1, 1, 0, 0, 0); // V7
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MAX_PLUS_DAG,      0, 8, 0, 0, 0, 0, 0); // V8

        // Also test tgt_mask on fwd_min_plus_fixpoint (mask = {0, 1, 3}, excluding node 2)
        pb.emit_load_const_i64(2, 1);
        pb.emit_u16(Opcode::OP_FSEED, 2, 0, 2, 2, 0, 0, 0, 0); // F2 = {1}
        pb.emit(Opcode::OP_SET_OP, 0, 0, 3, 0, 2, 0, 0); // F3 = {0, 1}
        pb.emit(Opcode::OP_SET_OP, 0, 0, 3, 3, 1, 0, 0); // F3 = {0, 1, 3}
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MIN_PLUS_FIXPOINT, FLAG_MASKED_S3, 9, 0, 0, 3, 0, 0); // V9

        for (uint16_t slot = 0; slot < 8u; ++slot) {
            pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, static_cast<uint8_t>(2u + slot), 0, 0, slot, 0);
        }
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = pb.build_impb(0, 0, 1);
        CHECK(impulse_vm_execute(impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK);

        impulse_vm_output_view_t o{};
        // V2 (fwd min fp) & V6 (fwd min dag): [0, 2, 5, 9]
        for (uint16_t slot : {uint16_t(0), uint16_t(4)}) {
            CHECK(impulse_vm_get_output(ws, slot, &o) == 1 && o.length == 4u);
            CHECK(std::abs(o.f64_data[0] - 0.0) < 1e-9 && std::abs(o.f64_data[1] - 2.0) < 1e-9);
            CHECK(std::abs(o.f64_data[2] - 5.0) < 1e-9 && std::abs(o.f64_data[3] - 9.0) < 1e-9);
        }
        // V3 (rev min fp) & V7 (rev min dag): [9, 7, 4, 0]
        for (uint16_t slot : {uint16_t(1), uint16_t(5)}) {
            CHECK(impulse_vm_get_output(ws, slot, &o) == 1 && o.length == 4u);
            CHECK(std::abs(o.f64_data[0] - 9.0) < 1e-9 && std::abs(o.f64_data[1] - 7.0) < 1e-9);
            CHECK(std::abs(o.f64_data[2] - 4.0) < 1e-9 && std::abs(o.f64_data[3] - 0.0) < 1e-9);
        }
        // V4 (fwd max fp) & V8 (fwd max dag): [0, 2, 10, 14]
        for (uint16_t slot : {uint16_t(2), uint16_t(6)}) {
            CHECK(impulse_vm_get_output(ws, slot, &o) == 1 && o.length == 4u);
            CHECK(std::abs(o.f64_data[0] - 0.0) < 1e-9 && std::abs(o.f64_data[1] - 2.0) < 1e-9);
            CHECK(std::abs(o.f64_data[2] - 10.0) < 1e-9 && std::abs(o.f64_data[3] - 14.0) < 1e-9);
        }
        // V5 (rev max fp): [14, 7, 4, 0]
        CHECK(impulse_vm_get_output(ws, 3, &o) == 1 && o.length == 4u);
        CHECK(std::abs(o.f64_data[0] - 14.0) < 1e-9 && std::abs(o.f64_data[3] - 0.0) < 1e-9);
        // V9 (tgt_mask excluding 2): node 2 and node 3 stay NULL, node 1 = 2.0
        CHECK(impulse_vm_get_output(ws, 7, &o) == 1 && o.length == 4u);
        CHECK(o.valid_bits != nullptr && ((o.valid_bits[0] & 0x0Fu) == 0x03u));
        CHECK(std::abs(o.f64_data[1] - 2.0) < 1e-9);
    }

    // 1b) Negative: negative cycle on fixpoint -> GAS_EXHAUSTED
    {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(0, 0);
        pb.emit_u16(Opcode::OP_FSEED, 2, 0, 0, 0, 0, 0, 0, 0);
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0);
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MIN_PLUS_FIXPOINT, 0, 1, 0, 0, 0, 1, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = pb.build_impb(0, 0, 1);
        CHECK(impulse_vm_execute(impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_GAS_EXHAUSTED);
    }

    // 1c) Negative: back-edge 1->0 on fwd_min_plus_dag (13) & fwd_max_plus_dag (15) EVEN WHEN node 1 is inactive -> INVALID_OPERAND
    for (uint8_t dag_sub : {subop::kSPMV_FWD_MIN_PLUS_DAG, subop::kSPMV_REV_MIN_PLUS_DAG, subop::kSPMV_FWD_MAX_PLUS_DAG}) {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(0, 3); // seed = {3} (isolated, so node 1 with back-edge 1->0 is inactive!)
        pb.emit_u16(Opcode::OP_FSEED, 2, 0, 0, 0, 0, 0, 0, 0);
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 1); // rev_init: only 3 valid
        pb.emit_u16(Opcode::OP_SPMV, dag_sub, 0, 1, 0, 0, 0, 1, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = pb.build_impb(0, 0, 1);
        CHECK(impulse_vm_execute(impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_INVALID_OPERAND);
    }

    // 1d) Negative: cross-domain relation on fixpoint/DAG -> DOMAIN_MISMATCH
    {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(0, 0);
        pb.emit_u16(Opcode::OP_FSEED, 2, 0, 0, 0, 0, 0, 0, 0);
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0);
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MIN_PLUS_DAG, 0, 1, 0, 0, 0, 2, 0xFFFFu);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = pb.build_impb(0, 0, 1);
        CHECK(impulse_vm_execute(impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_ERR_DOMAIN_MISMATCH);
    }

    // 1e) OP_SPILL / OP_RELOAD across V8..V15
    {
        VmProgramBuilder pb;
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 1, 0, 0, 0, 0, 1); // V1
        for (uint8_t v = 8u; v < 16u; ++v) {
            pb.emit(Opcode::OP_MOV, subop::kMOV_V, 0, v, static_cast<uint8_t>(v & 1u), 0, 0, 0);
            pb.emit_u16(Opcode::OP_SPILL, 2u, 0, 0, v, 0, 0, static_cast<uint16_t>(v - 8u), 0);
            pb.emit(Opcode::OP_MOV, subop::kMOV_V, 0, v, static_cast<uint8_t>((v + 1u) & 1u), 0, 0, 0);
        }
        for (uint8_t v = 8u; v < 16u; ++v) {
            pb.emit_u16(Opcode::OP_RELOAD, 2u, 0, v, 0, 0, 0, static_cast<uint16_t>(v - 8u), 0);
        }
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 8, 0, 0, 0, 0);  // was V0 (valid_bits = 0x01 after NaN->NULL)
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 15, 0, 0, 1, 0); // was V1 (valid_bits = 0x08)
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = pb.build_impb(0, 0, 1);
        CHECK(impulse_vm_execute(impb.data(), impb.size(), snap, nullptr, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK);
        impulse_vm_output_view_t o0{}, o1{};
        CHECK(impulse_vm_get_output(ws, 0, &o0) == 1 && o0.valid_bits != nullptr && (o0.valid_bits[0] & 0x0Fu) == 0x01u);
        CHECK(impulse_vm_get_output(ws, 1, &o1) == 1 && o1.valid_bits != nullptr && (o1.valid_bits[0] & 0x0Fu) == 0x08u);
    }

    // 2) Runtime compact_arena() execution (with 0-length VmVector + 64B-aligned f64_data)
    {
        alignas(128) static uint8_t tiny_scratch[256 * 1024];
        impulse_vm_workspace_t* tws = nullptr;
        CHECK(impulse_workspace_init(tiny_scratch, sizeof(tiny_scratch), &tws) == IMPULSE_VM_OK);
        // Allocate a 0-length VmVector with 1-word valid_bits, plus a 16-element 64B-aligned f64 VmVector,
        // then burn garbage in the arena so compact_arena() relocates both!
        uint8_t* garbage = static_cast<uint8_t*>(tws->arena.alloc(64 * 1024, 64));
        CHECK(garbage != nullptr);
        auto* v_empty = static_cast<VmVector*>(tws->arena.alloc(sizeof(VmVector), alignof(VmVector)));
        uint64_t* empty_vb = tws->arena.alloc_array<uint64_t>(1, 8);
        CHECK(v_empty && empty_vb);
        new (v_empty) VmVector();
        v_empty->elem_tag = kVecTagF64;
        v_empty->length = 0u;
        v_empty->valid_bits = empty_vb;
        *empty_vb = 0xCAFEBABE12345678ULL;
        tws->v_regs[0] = v_empty;

        auto* v_big = static_cast<VmVector*>(tws->arena.alloc(sizeof(VmVector), alignof(VmVector)));
        double* big_f64 = tws->arena.alloc_array<double>(16, 64);
        uint64_t* big_vb = tws->arena.alloc_array<uint64_t>(1, 8);
        CHECK(v_big && big_f64 && big_vb);
        new (v_big) VmVector();
        v_big->elem_tag = kVecTagF64;
        v_big->length = 16u;
        v_big->f64_data = big_f64;
        v_big->valid_bits = big_vb;
        *big_vb = 0xFFFFULL;
        for (int i = 0; i < 16; ++i) big_f64[i] = static_cast<double>(i * 3 + 1);
        tws->v_regs[1] = v_big;

        const size_t pos_before = tws->arena.pos;
        tws->compact_arena();
        CHECK(tws->arena.pos < pos_before);
        CHECK(tws->v_regs[0] != nullptr && tws->v_regs[0]->valid_bits != nullptr);
        CHECK(*tws->v_regs[0]->valid_bits == 0xCAFEBABE12345678ULL);
        CHECK(tws->v_regs[1] != nullptr && tws->v_regs[1]->f64_data != nullptr);
        CHECK((reinterpret_cast<uintptr_t>(tws->v_regs[1]->f64_data) & 63u) == 0u);
        for (int i = 0; i < 16; ++i) {
            CHECK(std::abs(tws->v_regs[1]->f64_data[i] - static_cast<double>(i * 3 + 1)) < 1e-9);
        }
    }

    // 3) Critical #1 regression: ImpScheme nested non-tail let spill-slot pinning
    //    Spill an outer variable (a0), reload it inside a non-tail let, force another spill inside
    //    the non-tail let, and verify a0 is still intact after the non-tail let exits!
    {
        std::string scm = "(query \"nested_spill\"\n"
                          "  (param $p i64)\n"
                          "  (let (\n";
        for (int i = 0; i < 17; ++i) {
            scm += "    (a" + std::to_string(i) + " (+ $p " + std::to_string(i + 1) + "))\n";
        }
        // Non-tail let bound to `inner_res`: reloads a0 (which was spilled), creates 20 fresh bindings
        // forcing new spills inside the non-tail let, returns (+ a0 b19).
        scm += "    (inner_res (let (\n"
               "      (r0 (+ a0 100))\n";
        for (int j = 0; j < 20; ++j) {
            scm += "      (b" + std::to_string(j) + " (+ r0 " + std::to_string(j + 1) + "))\n";
        }
        scm += "      ) (+ a0 b19)))\n"
               "    )\n"
               "    (collect :scalar \"out_a0\" a0)\n"
               "    (collect :scalar \"out_sum\" (+ a0 (+ a16 inner_res)))\n"
               "  ))\n";

        uint8_t* impb_ptr = nullptr;
        size_t impb_len = 0;
        char err_buf[512] = {};
        int rc = impulse_compile_impscm(scm.c_str(), snap, 1, &impb_ptr, &impb_len, err_buf, sizeof(err_buf));
        if (rc != 0) {
            std::fprintf(stderr, "nested_spill compile failed: %s\n", err_buf);
        }
        CHECK(rc == 0 && impb_ptr != nullptr && impb_len > 0);

        impulse_vm_param_binding_t pval{};
        pval.param_id = 0;
        pval.kind = IMPULSE_VM_PARAM_SCALAR_I64;
        pval.scalar_bits = static_cast<uint64_t>(10LL);
        impulse_vm_params_t params{};
        params.bindings = &pval;
        params.binding_count = 1;
        CHECK(impulse_vm_execute(impb_ptr, impb_len, snap, &params, ws, nullptr, 0, nullptr) == IMPULSE_VM_OK);
        std::free(impb_ptr);

        // With $p = 10: a0 = 11, a16 = 27, r0 = 111, b19 = 131, inner_res = 11 + 131 = 142
        // out_a0 = 11, out_sum = 11 + 27 + 142 = 180
        impulse_vm_output_view_t oa0{}, osum{};
        CHECK(impulse_vm_get_output(ws, 0, &oa0) == 1 && oa0.i64_data[0] == 11);
        CHECK(impulse_vm_get_output(ws, 1, &osum) == 1 && osum.i64_data[0] == 180);
    }

    impulse_snapshot_close(snap);
    std::remove(dag_path.c_str());

    // 4) Critical #2 regression: OOB CSR row offset in corrupted .imps -> IMPULSE_VM_ERR_OUT_OF_BOUNDS
    {
        alignas(128) uint32_t bad_ro[4] = {0u, 999u, 999u, 1u}; // interior offset 999 > col_tgt_len(1)!
        alignas(128) uint32_t bad_ct[1] = {1u};
        uint64_t dom_cards[1] = {3ULL};
        VmRelView rv{};
        rv.rel_id = 0; rv.src_dom = 0; rv.tgt_dom = 0;
        rv.csr_row_off_raw = reinterpret_cast<const uint8_t*>(bad_ro);
        rv.csr_col_idx_raw = reinterpret_cast<const uint8_t*>(bad_ct);
        rv.row_off_len = 4u;
        rv.col_tgt_len = 1u;
        rv.node_id_width = 4u; rv.src_node_width = 4u; rv.tgt_node_width = 4u; rv.edge_idx_width = 4u;
        rv.has_csr = true;
        VmSnapshotView sv{};
        sv.domain_cards = dom_cards; sv.domain_count = 1u;
        sv.relations = &rv; sv.relation_count = 1u;

        VmProgramBuilder pb;
        pb.emit_load_const_i64(0, 0);
        pb.emit_u16(Opcode::OP_FSEED, 2, 0, 0, 0, 0, 0, 0, 0);
        pb.emit_u16(Opcode::OP_WALK, 0, 0, 1, 0, 0, 0, 0, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        const auto& words = pb.words();
        CHECK(execute_words_internal(words.data(), words.size(), &sv, *ws, 10000, 0u, true) == IMPULSE_VM_ERR_OUT_OF_BOUNDS);
    }

    std::printf("test_swe_sweep_spmv_fixpoint_dag_compact_and_spill: PASS\n");
}

static void test_memory_planner_183_tight_and_sound() {
    using namespace impulse::vm;
    using impulse::compiler::VmProgramBuilder;

    const uint32_t N_PIN  = 50000u;
    const uint32_t N_TILE = 256u;
    const std::string path = (std::filesystem::temp_directory_path() / "impulse_test_planner_183.imps").string();
    {
        impulse_writer_t* w = impulse_writer_create(path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_INT32, "Pin") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 0, N_PIN) == IMPULSE_OK);
        CHECK(impulse_writer_add_domain(w, 1, IMPULSE_KEY_TYPE_INT32, "Tile3D") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 1, N_TILE) == IMPULSE_OK);

        std::vector<double> pin_arr(N_PIN, 0.0);
        CHECK(impulse_writer_add_domain_attribute(w, 0, "arrival", 7, 1,
            pin_arr.data(), pin_arr.size() * sizeof(double), nullptr, 0) == IMPULSE_OK);

        std::vector<double> tile_val(N_TILE, 2.0);
        CHECK(impulse_writer_add_domain_attribute(w, 1, "cost", 7, 1,
            tile_val.data(), tile_val.size() * sizeof(double), nullptr, 0) == IMPULSE_OK);

        // Rel 0: Pin -> Pin DAG chain (i -> i+1), weight = 1.0
        std::vector<uint32_t> pin_ro(N_PIN + 1u);
        std::vector<uint32_t> pin_ct(N_PIN - 1u);
        std::vector<double>   pin_w(N_PIN - 1u, 1.0);
        for (uint32_t i = 0; i < N_PIN - 1u; ++i) {
            pin_ro[i] = i;
            pin_ct[i] = i + 1u;
        }
        pin_ro[N_PIN - 1u] = N_PIN - 1u;
        pin_ro[N_PIN]      = N_PIN - 1u;
        CHECK(impulse_writer_add_relation_ex(
            w, 0, 0, 0, 4, 4, N_PIN, N_PIN - 1u, 0,
            pin_ro.data(), pin_ro.size() * sizeof(uint32_t),
            pin_ct.data(), pin_ct.size() * sizeof(uint32_t),
            nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        CHECK(impulse_writer_add_attribute(w, 0, "delay", 7, 1,
            pin_w.data(), pin_w.size() * sizeof(double), nullptr, 0) == IMPULSE_OK);

        // Rel 1: Tile3D -> Tile3D ring (i -> (i+1)%N_TILE), weight = 1.5
        std::vector<uint32_t> tile_ro(N_TILE + 1u);
        std::vector<uint32_t> tile_ct(N_TILE);
        std::vector<double>   tile_w(N_TILE, 1.5);
        for (uint32_t i = 0; i < N_TILE; ++i) {
            tile_ro[i] = i;
            tile_ct[i] = (i + 1u) % N_TILE;
        }
        tile_ro[N_TILE] = N_TILE;
        CHECK(impulse_writer_add_relation_ex(
            w, 1, 1, 0, 4, 4, N_TILE, N_TILE, 0,
            tile_ro.data(), tile_ro.size() * sizeof(uint32_t),
            tile_ct.data(), tile_ct.size() * sizeof(uint32_t),
            nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
        CHECK(impulse_writer_add_attribute(w, 1, "weight", 7, 1,
            tile_w.data(), tile_w.size() * sizeof(double), nullptr, 0) == IMPULSE_OK);

        CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);
    }

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(path.c_str(), &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);
    CHECK(impulse_vm_prepare_snapshot(snap) == IMPULSE_VM_OK);

    // Helper: allocate exact plan.guaranteed_scratch_bytes and plan.max_result_bytes, execute, assert OK!
    auto run_exact_planned = [&](const std::vector<uint8_t>& impb,
                                 impulse_vm_memory_plan_t* out_plan,
                                 impulse_vm_output_view_t* out_first = nullptr) {
        impulse_vm_memory_plan_t plan{};
        CHECK(impulse_vm_plan_memory(impb.data(), impb.size(), snap, 1u, &plan) == IMPULSE_VM_OK);
        CHECK(plan.guaranteed_scratch_bytes >= plan.min_scratch_bytes);
        if (out_plan) *out_plan = plan;

        void* raw_scratch = nullptr;
        void* raw_result  = nullptr;
        size_t res_cap = (plan.max_result_bytes > 0u) ? plan.max_result_bytes : 64u;
#ifdef _WIN32
        raw_scratch = _aligned_malloc(plan.guaranteed_scratch_bytes, 128);
        raw_result  = _aligned_malloc(res_cap, 64);
#else
        CHECK(posix_memalign(&raw_scratch, 128, plan.guaranteed_scratch_bytes) == 0 && raw_scratch != nullptr);
        CHECK(posix_memalign(&raw_result, 64, res_cap) == 0 && raw_result != nullptr);
#endif
        impulse_vm_workspace_t* ws = nullptr;
        CHECK(impulse_workspace_init(raw_scratch, plan.guaranteed_scratch_bytes, &ws) == IMPULSE_VM_OK);
        size_t actual_res_bytes = 0u;
        impulse_vm_status_t exec_st = impulse_vm_execute(
            impb.data(), impb.size(), snap, nullptr, ws, raw_result, res_cap, &actual_res_bytes);
        if (exec_st != IMPULSE_VM_OK) {
            std::fprintf(stderr, "Exact-planned execution failed: %s (scratch=%zu, res_cap=%zu, actual_res=%zu)\n",
                         impulse_vm_status_string(exec_st), plan.guaranteed_scratch_bytes, res_cap, actual_res_bytes);
        }
        CHECK(exec_st == IMPULSE_VM_OK);
        CHECK(actual_res_bytes <= res_cap);
        if (out_first && impulse_vm_get_output_count(ws) > 0u) {
            impulse_vm_output_view_t ov{};
            CHECK(impulse_vm_get_output(ws, 0u, &ov) == 1);
            *out_first = ov;
            // Copy scalar out before freeing raw_scratch
            if (ov.elem_tag == kVecTagF64 && ov.f64_data && ov.length >= 1u) {
                static double saved_f64 = 0.0;
                saved_f64 = ov.f64_data[0];
                out_first->f64_data = &saved_f64;
            }
        }
#ifdef _WIN32
        _aligned_free(raw_scratch);
        _aligned_free(raw_result);
#else
        std::free(raw_scratch);
        std::free(raw_result);
#endif
    };

    // Scenario A (#183 exact repro): INIT_DOMAIN_SPAN(Pin) + LOAD_COLUMN(Pin) + SPMV.fwd_max_plus_dag + VEC_REDUCE.max + COLLECT.scalar
    {
        VmProgramBuilder pb;
        pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 0, 0); // F0 = all Pin (zero-copy)
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0 = arrival (zero-copy)
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MAX_PLUS_DAG, 0, 1, 0, 0, 0, 0, 0); // V1 = max_plus_dag(F0, V0)
        pb.emit(Opcode::OP_VEC_REDUCE, subop::kVEC_REDUCE_MAX, 0, 0, 1, 0, 0, 0); // R0 = max(V1)
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 0, 0, 0, 0, 0); // slot 0 = R0
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = build_impb(pb.words());

        impulse_vm_memory_plan_t plan{};
        impulse_vm_output_view_t out0{};
        run_exact_planned(impb, &plan, &out0);
        // Live working set = 1 Pin f64 vector (~406 KB). Old planner billed ~9.8 MB (24x)!
        // New planner must be < 3x live working set + workspace overhead (< 1.2 MB), and max_result <= 4 KiB!
        const size_t live_vec = static_cast<size_t>(N_PIN) * 8u;
        CHECK(plan.guaranteed_scratch_bytes < 3u * live_vec + 256u * 1024u);
        CHECK(plan.max_result_bytes > 0u && plan.max_result_bytes <= 4096u);
        CHECK(out0.elem_tag == kVecTagF64 && out0.f64_data != nullptr && std::abs(out0.f64_data[0] - 49999.0) < 1e-6);
        std::printf("  #183 Scenario A (Pin DAG + COLLECT.scalar): scratch=%zu B (%.2fx live), result=%zu B\n",
                    plan.guaranteed_scratch_bytes,
                    static_cast<double>(plan.guaranteed_scratch_bytes) / static_cast<double>(live_vec),
                    plan.max_result_bytes);
    }

    // Scenario B: Small-domain Tile3D query on the same 50K-node multi-domain snapshot
    {
        VmProgramBuilder pb;
        pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 1, 0); // F0 = all Tile3D
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 1, 0); // V0 = cost
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_PLUS_TIMES, 0, 1, 0, 0, 0, 1, 0); // V1 = Tile3D SpMV
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 1, 0, 0, 0, 0); // slot 0 = V1 (Tile3D)
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = build_impb(pb.words());

        impulse_vm_memory_plan_t plan{};
        run_exact_planned(impb, &plan);
        // Must size for Tile3D (256 nodes), NOT Pin (50,000 nodes)!
        CHECK(plan.guaranteed_scratch_bytes < 512u * 1024u);
        CHECK(plan.max_result_bytes < 8192u);
        std::printf("  #183 Scenario B (Tile3D SpMV + COLLECT.vec): scratch=%zu B, result=%zu B\n",
                    plan.guaranteed_scratch_bytes, plan.max_result_bytes);
    }

    // Scenario C: Loop / back-edge (40 iterations of Pin VEC_MATH_ARITH) exercising sliding compaction inside exact plan
    {
        VmProgramBuilder pb;
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0 = Pin arrival
        pb.emit_load_const_i64(0, 40); // R0 = 40 iterations
        pb.emit_load_const_f64(1, 1.0); // R1 = 1.0
        pb.emit(Opcode::OP_MOV, subop::kMOV_V, 0, 1, 0, 0, 0, 0); // V1 = V0
        // Loop body at PC=5 (after 2-word LOAD_CONST_I64 + 2-word LOAD_CONST_F64 + 1-word LOAD_COLUMN + 1-word MOV)
        const uint32_t loop_pc = static_cast<uint32_t>(pb.words().size());
        pb.emit(Opcode::OP_VEC_MATH_ARITH, 0 /*ADD*/, FLAG_SCALAR_RHS, 1, 1, 1, 0, 0); // V1 = V1 + R1
        const int32_t back_off = static_cast<int32_t>(loop_pc) - static_cast<int32_t>(pb.words().size());
        pb.emit(Opcode::OP_LOOP_DECR, 0, 0, 0, 0, 0, 0, static_cast<uint32_t>(back_off));
        pb.emit(Opcode::OP_VEC_REDUCE, subop::kVEC_REDUCE_MAX, 0, 0, 1, 0, 0, 0);
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 0, 0, 0, 0, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = build_impb(pb.words());

        impulse_vm_memory_plan_t plan{};
        impulse_vm_output_view_t out0{};
        run_exact_planned(impb, &plan, &out0);
        CHECK(out0.elem_tag == kVecTagF64 && out0.f64_data != nullptr && std::abs(out0.f64_data[0] - 40.0) < 1e-6);
        std::printf("  #183 Scenario C (40-iter Pin loop + compaction): scratch=%zu B, result=%zu B\n",
                    plan.guaranteed_scratch_bytes, plan.max_result_bytes);
    }

    // Scenario D: OP_SPMV.fwd_min_plus_fixpoint on Pin inside exact plan
    {
        VmProgramBuilder pb;
        pb.emit_load_const_i64(0, 0);
        pb.emit_u16(Opcode::OP_FSEED, 2, 0, 0, 0, 0, 0, 0, 0); // F0 = {0} on Pin
        pb.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, 0, 0, 0, 0, 0, 0); // V0 = arrival
        pb.emit_u16(Opcode::OP_SPMV, subop::kSPMV_FWD_MIN_PLUS_FIXPOINT, 0, 1, 0, 0, 0, 0, 0); // V1
        pb.emit(Opcode::OP_VEC_REDUCE, subop::kVEC_REDUCE_MAX, 0, 0, 1, 0, 0, 0);
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 0, 0, 0, 0, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = build_impb(pb.words());

        impulse_vm_memory_plan_t plan{};
        run_exact_planned(impb, &plan);
        std::printf("  #183 Scenario D (Pin fixpoint): scratch=%zu B, result=%zu B\n",
                    plan.guaranteed_scratch_bytes, plan.max_result_bytes);
    }

    // Scenario E: OP_SPILL / OP_RELOAD on Pin + Tile3D inside exact plan
    {
        VmProgramBuilder pb;
        pb.emit_u16(Opcode::OP_VEC_INIT, 8 | 4, 0, 0, 0, 0, 0, 0, 0); // V0 = Pin f64
        pb.emit_u16(Opcode::OP_SPILL, subop::kSPILL_V, 0, 0, 0, 0, 0, 0, 0); // spill V0 -> slot 0
        pb.emit_u16(Opcode::OP_VEC_INIT, 8 | 4, 0, 0, 0, 0, 0, 1, 0); // V0 = Tile3D f64
        pb.emit_u16(Opcode::OP_RELOAD, subop::kRELOAD_V, 0, 1, 0, 0, 0, 0, 0); // V1 = reload slot 0 (Pin)
        pb.emit(Opcode::OP_VEC_REDUCE, subop::kVEC_REDUCE_SUM, 0, 0, 1, 0, 0, 0);
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, 0, 0, 0, 0, 0, 0, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = build_impb(pb.words());

        impulse_vm_memory_plan_t plan{};
        run_exact_planned(impb, &plan);
        std::printf("  #183 Scenario E (Pin + Tile3D spill/reload): scratch=%zu B, result=%zu B\n",
                    plan.guaranteed_scratch_bytes, plan.max_result_bytes);
    }

    // Scenario F: OP_WALK_MORSEL + OP_GATHER_EDGE_ATTR + OP_MORSEL_COMMIT on Tile3D inside exact plan
    {
        VmProgramBuilder pb;
        pb.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, 0, 0, 0, 0, 0, 0, 1, 0); // F0 = all Tile3D
        pb.emit_u16(Opcode::OP_VEC_INIT, 8 | 4, 0, 0, 0, 0, 0, 1, 0); // V0 = Tile3D f64 sink
        pb.emit_u16(Opcode::OP_WALK_MORSEL, 0, 0, 0, 0, 0, 0, 1, 3); // rel=1 (Tile3D), end_off=3
        pb.emit_u16(Opcode::OP_GATHER_EDGE_ATTR, 0, 0, 12, 10, 0, 0, 1, 0); // V12 = weight[V10]
        pb.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD, 0, 0, 9, 12, 0, 1, 0); // V0 += V12 at V9
        pb.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 3);
        pb.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, 0, 0, 0, 0, 0, 0, 0);
        pb.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);
        auto impb = build_impb(pb.words());

        impulse_vm_memory_plan_t plan{};
        run_exact_planned(impb, &plan);
        CHECK(plan.max_result_bytes < 8192u);
        std::printf("  #183 Scenario F (Tile3D morsel + scatter_add): scratch=%zu B, result=%zu B\n",
                    plan.guaranteed_scratch_bytes, plan.max_result_bytes);
    }

    impulse_snapshot_close(snap);
    std::remove(path.c_str());
    std::printf("test_memory_planner_183_tight_and_sound: PASS\n");
}

static void test_impscm_spmv_dag_and_fixpoint() {
    const std::string dag_path = v11_tmp_path("v12_impscm_spmv_dag.imps");
    const std::string bip_path = v11_tmp_path("v12_impscm_spmv_bip.imps");
    const std::string cyc_path = v11_tmp_path("v12_impscm_spmv_cyc.imps");

    // 1. Weighted 5-node CSR-only DAG:
    //    0->1 (2.0), 0->2 (10.0), 1->2 (3.0), 1->4 (1.0), 2->3 (4.0), 3->4 (5.0)
    {
        impulse_writer_t* w = impulse_writer_create(dag_path.c_str(), 0);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, 0, "Node") == 0);
        CHECK(impulse_writer_set_domain_node_count(w, 0, 5) == 0);
        const uint32_t row_off[6] = {0, 2, 4, 5, 6, 6};
        const uint32_t col_tgt[6] = {1, 2, 2, 4, 3, 4};
        CHECK(impulse_writer_add_relation(w, 0, 0, 1, 5, 6, 0,
                                          row_off, sizeof(row_off),
                                          col_tgt, sizeof(col_tgt)) == 0);
        CHECK(impulse_writer_set_metadata(w, "relation.0.name", "NEXT") == 0);
        const double weights[6] = {2.0, 10.0, 3.0, 1.0, 4.0, 5.0};
        CHECK(impulse_writer_add_attribute(w, 0, "w", 7, 1, weights, sizeof(weights), nullptr, 0) == IMPULSE_OK);
        CHECK(impulse_writer_finalize(w) == 0);
        impulse_writer_destroy(w);
    }

    // 2. Bipartite snapshot (User -> Group) for non-endo DOMAIN_MISMATCH check
    {
        impulse_writer_t* w = impulse_writer_create(bip_path.c_str(), 0);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, 0, "User") == 0);
        CHECK(impulse_writer_set_domain_node_count(w, 0, 2) == 0);
        CHECK(impulse_writer_add_domain(w, 1, 0, "Group") == 0);
        CHECK(impulse_writer_set_domain_node_count(w, 1, 2) == 0);
        const uint32_t row_off[3] = {0, 1, 1};
        const uint32_t col_tgt[1] = {0};
        CHECK(impulse_writer_add_relation(w, 0, 1, 1, 2, 1, 0,
                                          row_off, sizeof(row_off),
                                          col_tgt, sizeof(col_tgt)) == 0);
        CHECK(impulse_writer_set_metadata(w, "relation.0.name", "MEMBER_OF") == 0);
        CHECK(impulse_writer_finalize(w) == 0);
        impulse_writer_destroy(w);
    }

    // 3. Cyclic snapshot (0 -> 1 -> 2 -> 1) for runtime DAG back-edge trap
    {
        impulse_writer_t* w = impulse_writer_create(cyc_path.c_str(), 0);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, 0, "Node") == 0);
        CHECK(impulse_writer_set_domain_node_count(w, 0, 3) == 0);
        const uint32_t row_off[4] = {0, 1, 2, 3};
        const uint32_t col_tgt[3] = {1, 2, 1};
        CHECK(impulse_writer_add_relation(w, 0, 0, 1, 3, 3, 0,
                                          row_off, sizeof(row_off),
                                          col_tgt, sizeof(col_tgt)) == 0);
        CHECK(impulse_writer_set_metadata(w, "relation.0.name", "NEXT") == 0);
        CHECK(impulse_writer_finalize(w) == 0);
        impulse_writer_destroy(w);
    }

    impulse_status_t open_st = IMPULSE_OK;
    impulse_snapshot_t* dag_snap = impulse_snapshot_open(dag_path.c_str(), &open_st);
    CHECK(dag_snap != nullptr && open_st == IMPULSE_OK);
    impulse_snapshot_t* bip_snap = impulse_snapshot_open(bip_path.c_str(), &open_st);
    CHECK(bip_snap != nullptr && open_st == IMPULSE_OK);
    impulse_snapshot_t* cyc_snap = impulse_snapshot_open(cyc_path.c_str(), &open_st);
    CHECK(cyc_snap != nullptr && open_st == IMPULSE_OK);

    const size_t scratch_bytes = 256u * 1024u;
    std::vector<uint8_t> scratch_raw(scratch_bytes + 128u);
    void* scratch_ptr = reinterpret_cast<void*>(
        (reinterpret_cast<uintptr_t>(scratch_raw.data()) + 127u) & ~static_cast<uintptr_t>(127u));
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(scratch_ptr, scratch_bytes, &ws) == IMPULSE_VM_OK);

    auto compile_and_exec = [&](impulse_snapshot_t* s, const char* src, impulse_vm_status_t expected_vm_st) {
        uint8_t* impb = nullptr;
        size_t impb_len = 0;
        char err[512] = {};
        int rc = impulse_compile_impscm(src, s, 1, &impb, &impb_len, err, sizeof(err));
        if (rc != 0) {
            std::fprintf(stderr, "Unexpected compile error: %s\n", err);
        }
        CHECK(rc == 0 && impb != nullptr && impb_len > 0);
        impulse_vm_memory_plan_t plan{};
        CHECK(impulse_vm_plan_memory(impb, impb_len, s, 1, &plan) == IMPULSE_VM_OK);
        CHECK(plan.guaranteed_scratch_bytes <= scratch_bytes);
        impulse_vm_status_t st = impulse_vm_execute(impb, impb_len, s, nullptr, ws, nullptr, 0, nullptr);
        CHECK(st == expected_vm_st);
        impulse_vm_free_bytes(impb);
    };

    // Positive 1: fwd_min_plus_dag (weighted)
    compile_and_exec(dag_snap,
        "(query (let ([init (spmv :fwd :min-plus \"NEXT\" (seed \"Node\" 0) 0.0 :edge-attr \"w\")] "
        "             [dist (spmv :fwd :min-plus \"NEXT\" (domain-all \"Node\") init :edge-attr \"w\" :dag)]) "
        "         (collect :vec \"dist\" dist)))",
        IMPULSE_VM_OK);
    {
        impulse_vm_output_view_t ov{};
        CHECK(impulse_vm_get_output(ws, 0, &ov) == 1);
        CHECK(ov.length == 5u && ov.f64_data != nullptr);
        CHECK(ov.valid_bits != nullptr && (ov.valid_bits[0] & 1ULL) == 0ULL);
        CHECK(std::fabs(ov.f64_data[1] - 2.0) < 1e-12);
        CHECK(std::fabs(ov.f64_data[2] - 5.0) < 1e-12);
        CHECK(std::fabs(ov.f64_data[3] - 9.0) < 1e-12);
        CHECK(std::fabs(ov.f64_data[4] - 3.0) < 1e-12);
    }

    // Positive 2: rev_min_plus_dag (CSR-only snapshot, zero CSC)
    compile_and_exec(dag_snap,
        "(query (let ([init (spmv :fwd :min-plus \"NEXT\" (seed \"Node\" 3) 0.0 :edge-attr \"w\")] "
        "             [dist (spmv :rev :min-plus \"NEXT\" (domain-all \"Node\") init :edge-attr \"w\" :dag)]) "
        "         (collect :vec \"dist\" dist)))",
        IMPULSE_VM_OK);
    {
        impulse_vm_output_view_t ov{};
        CHECK(impulse_vm_get_output(ws, 0, &ov) == 1);
        CHECK(ov.length == 5u && ov.f64_data != nullptr);
        CHECK(std::fabs(ov.f64_data[4] - 5.0) < 1e-12);
        CHECK(std::fabs(ov.f64_data[3] - 10.0) < 1e-12);
        CHECK(std::fabs(ov.f64_data[2] - 14.0) < 1e-12);
        CHECK(std::fabs(ov.f64_data[1] - 6.0) < 1e-12);
        CHECK(std::fabs(ov.f64_data[0] - 8.0) < 1e-12);
    }

    // Positive 3: fwd_max_plus_dag (critical path)
    compile_and_exec(dag_snap,
        "(query (let ([dist (spmv :fwd :max-plus \"NEXT\" (seed \"Node\" 0) 0.0 :edge-attr \"w\" :dag)]) "
        "         (collect :vec \"dist\" dist)))",
        IMPULSE_VM_OK);
    {
        impulse_vm_output_view_t ov{};
        CHECK(impulse_vm_get_output(ws, 0, &ov) == 1);
        CHECK(ov.length == 5u && ov.f64_data != nullptr);
        CHECK(std::fabs(ov.f64_data[4] - 19.0) < 1e-12);
    }

    // Positive 4: :accum preserves SSA immutability of base vector
    compile_and_exec(dag_snap,
        "(query (let ([base (vec-fill \"Node\" f64 100.0)] "
        "             [acc  (spmv :fwd :plus-times \"NEXT\" (seed \"Node\" 0) 1.0 :edge-attr \"w\" :accum base)]) "
        "         (collect :vec \"base\" base) (collect :vec \"acc\" acc)))",
        IMPULSE_VM_OK);
    {
        impulse_vm_output_view_t b_ov{}, a_ov{};
        CHECK(impulse_vm_get_output(ws, 0, &b_ov) == 1);
        CHECK(impulse_vm_get_output(ws, 1, &a_ov) == 1);
        CHECK(std::fabs(b_ov.f64_data[1] - 100.0) < 1e-12);
        CHECK(std::fabs(a_ov.f64_data[1] - 102.0) < 1e-12);
        CHECK(std::fabs(a_ov.f64_data[2] - 110.0) < 1e-12);
    }

    // Negative runtime: back-edge traps with IMPULSE_VM_ERR_INVALID_OPERAND
    compile_and_exec(cyc_snap,
        "(query (collect :vec \"dist\" (spmv :fwd :max-plus \"NEXT\" (seed \"Node\" 0) 0.0 :dag)))",
        IMPULSE_VM_ERR_INVALID_OPERAND);

    // Negative compile rejections
    auto expect_compile_err = [&](impulse_snapshot_t* s, const char* src, const char* substr) {
        uint8_t* impb = nullptr;
        size_t impb_len = 0;
        char err[512] = {};
        int rc = impulse_compile_impscm(src, s, 1, &impb, &impb_len, err, sizeof(err));
        CHECK(rc != 0);
        CHECK(std::strstr(err, substr) != nullptr);
        if (impb) impulse_vm_free_bytes(impb);
    };
    expect_compile_err(bip_snap,
        "(query (collect :vec \"o\" (spmv :fwd :min-plus \"MEMBER_OF\" (seed \"User\" 0) 0.0 :dag)))",
        "DOMAIN_MISMATCH");
    expect_compile_err(dag_snap,
        "(query (collect :vec \"o\" (spmv :rev :max-plus \"NEXT\" (seed \"Node\" 0) 0.0 :dag)))",
        "PARSE_ERROR");
    expect_compile_err(dag_snap,
        "(query (let ([v (vec-fill \"Node\" f64 0.0)]) (collect :vec \"o\" (spmv :fwd :min-plus \"NEXT\" (seed \"Node\" 0) v :accum v :dag))))",
        "PARSE_ERROR");
    expect_compile_err(dag_snap,
        "(query (collect :vec \"o\" (spmv :fwd :min-plus \"NEXT\" (seed \"Node\" 0) 0.0 :fixpoint :dag)))",
        "PARSE_ERROR");
    expect_compile_err(dag_snap,
        "(query (collect :vec \"o\" (spmv :fwd :max-plus \"NEXT\" (seed \"Node\" 0) 0 :dag)))",
        "TYPE_MISMATCH");

    impulse_snapshot_close(dag_snap);
    impulse_snapshot_close(bip_snap);
    impulse_snapshot_close(cyc_snap);
    std::remove(dag_path.c_str());
    std::remove(bip_path.c_str());
    std::remove(cyc_path.c_str());
    std::printf("test_impscm_spmv_dag_and_fixpoint: PASS\n");
}

static void test_graph_kernel_p0_zero_copy_and_parity() {
    // Build a V=2200 symmetric simple undirected graph exercising:
    // - Giant component (0..2099) with hub vertex 0 connected to 1..400 (deg=400, triggers lv > 16*lu DODG binary search)
    //   plus chain 1-2-3-...-2099 (forms 399 triangles with hub 0, triggers Afforest Phase 2 modal skip at V >= 2048)
    // - Secondary K4 component (2100..2103: core=3, 4 triangles, 3 tris/node)
    // - Isolated vertices (2104..2199: core=0, 0 triangles)
    constexpr uint32_t V = 2200;
    std::vector<std::vector<uint32_t>> adj(V);
    auto add_undir = [&](uint32_t u, uint32_t v) {
        adj[u].push_back(v);
        adj[v].push_back(u);
    };
    for (uint32_t i = 1; i <= 400; ++i) add_undir(0, i);
    for (uint32_t i = 1; i < 2099; ++i) add_undir(i, i + 1);
    for (uint32_t a = 2100; a <= 2103; ++a)
        for (uint32_t b = a + 1; b <= 2103; ++b)
            add_undir(a, b);

    std::vector<uint32_t> row_off(V + 1, 0);
    std::vector<uint64_t> col_tgt;
    for (uint32_t u = 0; u < V; ++u) {
        std::sort(adj[u].begin(), adj[u].end());
        adj[u].erase(std::unique(adj[u].begin(), adj[u].end()), adj[u].end());
        row_off[u] = static_cast<uint32_t>(col_tgt.size());
        for (uint32_t v : adj[u]) col_tgt.push_back(v);
    }
    row_off[V] = static_cast<uint32_t>(col_tgt.size());

    auto run_with_features = [&](uint64_t feat_bits,
                                 uint16_t dop,
                                 std::vector<int64_t>& out_cc,
                                 std::vector<int64_t>& out_kcore,
                                 std::vector<uint32_t>& out_kfront,
                                 uint64_t& out_tri_tot,
                                 std::vector<int64_t>& out_tri_vec) {
        uint64_t dom_cards[1] = { V };
        VmRelView rel{};
        rel.rel_id = 0;
        rel.src_dom = 0;
        rel.tgt_dom = 0;
        rel.row_offsets = row_off.data();
        rel.row_off_len = V + 1;
        rel.col_targets = col_tgt.data();
        rel.col_tgt_len = static_cast<uint32_t>(col_tgt.size());
        rel.has_csr = true;
        rel.section_features = feat_bits;

        VmSnapshotView sv{};
        sv.domain_cards = dom_cards;
        sv.domain_count = 1;
        sv.relations = &rel;
        sv.relation_count = 1;

        std::vector<uint64_t> prog = {
            enc(0x14, 0, 0, 0, 0, 0, 0, dop),          // OP_SET_MAX_DOP.imm dop
            enc(0x3B, 0, 0, 0, 0, 0, 0, 0),            // V0 = cc_afforest(rel=0)
            enc(0x3B, 0, 1, 1, 0, 0, 0, 0),            // V1 = kcore_nums(rel=0)
            enc(0x3B, 0, 2, 0, 0, 0, 0, (3u << 16)),   // F0 = kcore_frontier(rel=0, k=3)
            enc(0x3B, 0, 3, 0, 0, 0, 0, 0),            // R0 = tri_count_total(rel=0)
            enc(0x3B, 0, 4, 2, 0, 0, 0, 0),            // V2 = tri_count_vec(rel=0)
            enc(0x00, 0, 0, 0, 0, 0, 0, 0),            // HALT
        };
        auto impb = build_impb(prog);
        // Tight O(V) scratch when SIMPLE_UNDIRECTED is set; larger when fallback builds 2*E copy
        const size_t arena_sz = (feat_bits != 0ULL) ? (256u * 1024u) : (2u * 1024u * 1024u);
        std::vector<uint8_t> buf(arena_sz + 128u, 0);
        void* aligned_buf = reinterpret_cast<void*>((reinterpret_cast<uintptr_t>(buf.data()) + 127u) & ~uintptr_t(127u));
        impulse_vm_workspace_t* ws = nullptr;
        CHECK(impulse_workspace_init(aligned_buf, arena_sz, &ws) == IMPULSE_VM_OK);
        CHECK(execute_words_internal(prog.data(), prog.size(), &sv, *ws, 1000, 0u, true) == IMPULSE_VM_OK);

        out_cc.assign(ws->v_regs[0]->i64_data, ws->v_regs[0]->i64_data + V);
        out_kcore.assign(ws->v_regs[1]->i64_data, ws->v_regs[1]->i64_data + V);
        const uint32_t* fptr = nullptr;
        uint32_t flen = 0;
        CHECK(ws->f_regs[0].materialize_1bit(ws->arena, &fptr, &flen));
        out_kfront.assign(fptr, fptr + flen);
        out_tri_tot = ws->read_r_raw(0);
        out_tri_vec.assign(ws->v_regs[2]->i64_data, ws->v_regs[2]->i64_data + V);
    };

    std::vector<int64_t> cc0, kc0, tv0, cc1, kc1, tv1, cc4, kc4, tv4, cc8, kc8, tv8;
    std::vector<uint32_t> kf0, kf1, kf4, kf8;
    uint64_t tt0 = 0, tt1 = 0, tt4 = 0, tt8 = 0;
    run_with_features(0ULL, 1u, cc0, kc0, kf0, tt0, tv0);
    run_with_features(IMPULSE_SECTION_FEAT_SIMPLE_UNDIRECTED, 1u, cc1, kc1, kf1, tt1, tv1);
    run_with_features(IMPULSE_SECTION_FEAT_SIMPLE_UNDIRECTED, 4u, cc4, kc4, kf4, tt4, tv4);
    run_with_features(IMPULSE_SECTION_FEAT_SIMPLE_UNDIRECTED, 8u, cc8, kc8, kf8, tt8, tv8);

    // Exact bit-for-bit parity across fallback, SIMPLE_UNDIRECTED (dop=1), dop=4, and dop=8!
    CHECK(cc0 == cc1 && cc1 == cc4 && cc4 == cc8);
    CHECK(kc0 == kc1 && kc1 == kc4 && kc4 == kc8);
    CHECK(kf0 == kf1 && kf1 == kf4 && kf4 == kf8);
    CHECK(tt0 == tt1 && tt1 == tt4 && tt4 == tt8);
    CHECK(tv0 == tv1 && tv1 == tv4 && tv4 == tv8);

    // Verify exact mathematical answers:
    // - 399 triangles in giant component (hub 0 with chain 1..400) + 4 triangles in K4 = 403 total
    CHECK(tt1 == 403ULL);
    CHECK(tv1[0] == 399);
    CHECK(tv1[2100] == 3 && tv1[2103] == 3);
    CHECK(tv1[2104] == 0);
    // - Components: 0..2099 -> 0, 2100..2103 -> 2100, 2104 -> 2104
    CHECK(cc1[0] == 0 && cc1[2099] == 0 && cc1[2100] == 2100 && cc1[2103] == 2100 && cc1[2104] == 2104);
    // - 3-core frontier: ONLY K4 {2100, 2101, 2102, 2103} (hub 0 + chain 1..400 is 2-core!)
    CHECK(kf1.size() == 4u && kf1[0] == 2100u && kf1[3] == 2103u);
    CHECK(kc1[0] == 2 && kc1[2099] == 1 && kc1[2100] == 3 && kc1[2104] == 0);
    std::printf("test_graph_kernel_p0_zero_copy_and_parity: PASS\n");
}

int main() {
    test_xxh3_known_answers();
    test_workspace_guards_and_zero_malloc();
    test_swe_sweep_p1_regressions();
    test_swe_sweep_p2_regressions();
    test_swe_sweep_p3_regressions();
    test_swe_sweep_p4_regressions();
    test_swe_sweep_p5_regressions();
    test_real_imps_bridge_e2e();
    test_full_pillars_zero_malloc_and_tight_arena_oom();
    test_validator_zero_malloc_large_and_branchy();
    test_mcdc_validator_planner_and_cabi();
    test_v11_emitter_const_pool_params_and_collect_e2e();
    test_v11_imps_coo_roundtrip_and_hardening();
    test_v11_imps_decimal64_morsel_and_load_column();
    test_imps_string_node_and_edge_attrs();
    test_csc_edge_id_perm_and_spmv_pool_reuse();
    test_swe_sweep_spmv_fixpoint_dag_compact_and_spill();
    test_memory_planner_183_tight_and_sound();
    test_impscm_spmv_dag_and_fixpoint();
    test_graph_kernel_p0_zero_copy_and_parity();
    std::printf("test_vm: ALL PASSED\n");
    return 0;
}
