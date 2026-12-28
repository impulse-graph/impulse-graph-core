#include "vm_internal.hpp"
#include "impulse_vm.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::abort(); \
    } \
} while (0)

using namespace impulse::vm;

static uint64_t pack_word(Opcode op, uint8_t sub, uint8_t flags,
                          uint8_t dst, uint8_t s1, uint8_t s2, uint8_t s3,
                          uint16_t imm_lo, uint16_t imm_hi) {
    return static_cast<uint64_t>(static_cast<uint8_t>(op))
         | (static_cast<uint64_t>(sub & 0xFu) << 8)
         | (static_cast<uint64_t>(flags & 0xFu) << 12)
         | (static_cast<uint64_t>(s1 & 0xFu) << 16)
         | (static_cast<uint64_t>(dst & 0xFu) << 20)
         | (static_cast<uint64_t>(s3 & 0xFu) << 24)
         | (static_cast<uint64_t>(s2 & 0xFu) << 28)
         | (static_cast<uint64_t>(imm_lo) << 32)
         | (static_cast<uint64_t>(imm_hi) << 48);
}

static void test_vm_rel_view_64bit_accessors_and_guards() {
    const uint64_t huge_e0 = 0x0000000100000000ULL; // 2^32
    const uint64_t huge_e1 = 0x0000000100000003ULL; // 2^32 + 3
    const uint64_t ro64[3] = {0ULL, huge_e0, huge_e1};
    const uint64_t csc_ro64[2] = {huge_e0, huge_e1};
    const uint64_t csc_eid64[1] = {0x0000000200000007ULL};

    VmRelView rel{};
    rel.edge_idx_width = 8u;
    rel.csr_row_off_raw = reinterpret_cast<const uint8_t*>(ro64);
    rel.row_off_len = 3u;
    rel.col_tgt_len = huge_e1;
    rel.csc_row_off_raw = reinterpret_cast<const uint8_t*>(csc_ro64);
    rel.csc_row_off_len = 2u;
    rel.csc_edge_id_raw = reinterpret_cast<const uint8_t*>(csc_eid64);
    rel.coo_edge_count = huge_e1;

    CHECK(rel.csr_row_off(0) == 0ULL);
    CHECK(rel.csr_row_off(1) == huge_e0);
    CHECK(rel.csr_row_off(2) == huge_e1);
    CHECK(rel.csc_row_off(0) == huge_e0);
    CHECK(rel.csc_row_off(1) == huge_e1);
    CHECK(rel.csc_edge_id(0) == 0x0000000200000007ULL);

    CHECK(rel.valid_edge_slice(0ULL, huge_e0));
    CHECK(rel.valid_edge_slice(huge_e0, huge_e1));
    CHECK(rel.valid_edge_slice(huge_e1, huge_e1));
    CHECK(!rel.valid_edge_slice(huge_e1, huge_e0));
    CHECK(!rel.valid_edge_slice(huge_e0, huge_e1 + 1ULL));
    CHECK(!rel.valid_edge_slice(0ULL, UINT64_MAX));
    std::printf("[PASS] test_vm_rel_view_64bit_accessors_and_guards\n");
}

static void test_vm_64bit_edge_offset_oob_guards_across_opcodes() {
    // Corrupted 64-bit offsets that would wrap to 1 and 2 if truncated to uint32_t!
    const uint64_t ro64_bad[3] = {0ULL, 0x0000000100000001ULL, 0x0000000100000002ULL};
    const uint32_t ct32[2] = {1u, 0u};

    VmRelView rel{};
    rel.rel_id = 0u;
    rel.src_dom = 0u;
    rel.tgt_dom = 0u;
    rel.edge_idx_width = 8u;
    rel.node_id_width = 4u;
    rel.src_node_width = 4u;
    rel.tgt_node_width = 4u;
    rel.has_csr = true;
    rel.has_csc = true;
    rel.csr_row_off_raw = reinterpret_cast<const uint8_t*>(ro64_bad);
    rel.csr_col_idx_raw = reinterpret_cast<const uint8_t*>(ct32);
    rel.csc_row_off_raw = reinterpret_cast<const uint8_t*>(ro64_bad);
    rel.csc_col_idx_raw = reinterpret_cast<const uint8_t*>(ct32);
    rel.row_off_len = 3u;
    rel.csc_row_off_len = 3u;
    rel.col_tgt_len = 2ULL;

    uint64_t dom_cards[1] = {2ULL};
    VmSnapshotView snap{};
    snap.domain_count = 1u;
    snap.domain_cards = dom_cards;
    snap.relation_count = 1u;
    snap.relations = &rel;

    std::vector<uint8_t> arena_buf(256u * 1024u + 128u, 0u);
    uint8_t* aligned_arena = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(arena_buf.data()) + 127u) & ~uintptr_t(127u));
    auto run_expect_oob = [&](const std::vector<uint64_t>& prog, const char* label) {
        impulse_vm_workspace_t* ws = nullptr;
        CHECK(impulse_workspace_init(aligned_arena, 256u * 1024u, &ws) == IMPULSE_VM_OK);
        impulse_vm_status_t rc = execute_words_internal(prog.data(), prog.size(), &snap, *ws, 10000ULL);
        if (rc != IMPULSE_VM_ERR_OUT_OF_BOUNDS) {
            std::fprintf(stderr, "%s: expected OUT_OF_BOUNDS(2), got %u (pc=%u)\n",
                         label, static_cast<unsigned>(rc), ws->state.pc);
            std::abort();
        }
    };

    // 1. OP_WALK.fwd
    run_expect_oob({
        pack_word(Opcode::OP_FSEED, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_WALK, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    }, "OP_WALK.fwd");

    // 2. OP_WALK.rev
    run_expect_oob({
        pack_word(Opcode::OP_FSEED, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_WALK, 1u, 0u, 1u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    }, "OP_WALK.rev");

    // 3. OP_SPMV.fwd_plus_times
    run_expect_oob({
        pack_word(Opcode::OP_FSEED, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_LOAD_CONST, 0u, 0u, 1u, 0u, 0u, 0u, 1u, 0u),
        pack_word(Opcode::OP_SPMV, 0u, FLAG_SCALAR_RHS, 0u, 0u, 1u, 0u, 0u, 0xFFFFu),
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    }, "OP_SPMV.fwd_plus_times");

    // 4. OP_SPMV.rev_min_plus
    run_expect_oob({
        pack_word(Opcode::OP_FSEED, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_LOAD_CONST, 0u, 0u, 1u, 0u, 0u, 0u, 1u, 0u),
        pack_word(Opcode::OP_SPMV, 3u, FLAG_SCALAR_RHS, 0u, 0u, 1u, 0u, 0u, 0xFFFFu),
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    }, "OP_SPMV.rev_min_plus");

    // 5. OP_WALK_MORSEL.fwd
    run_expect_oob({
        pack_word(Opcode::OP_FSEED, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_WALK_MORSEL, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 2u),
        pack_word(Opcode::OP_NOP, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_MORSEL_END, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 2u),
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    }, "OP_WALK_MORSEL.fwd");

    // 6. OP_SAMPLE_NEIGHBORS.frontier_wor
    run_expect_oob({
        pack_word(Opcode::OP_FSEED, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_LOAD_CONST, 1u, 0u, 1u, 0u, 0u, 0u, 42u, 0u),
        pack_word(Opcode::OP_SAMPLE_NEIGHBORS, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 2u),
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    }, "OP_SAMPLE_NEIGHBORS");

    // 7. OP_GRAPH_KERNEL.cc_afforest
    run_expect_oob({
        pack_word(Opcode::OP_GRAPH_KERNEL, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    }, "OP_GRAPH_KERNEL");

    std::printf("[PASS] test_vm_64bit_edge_offset_oob_guards_across_opcodes (7 opcodes)\n");
}

static void test_vm_64bit_edge_idx_width_valid_walk_and_weighted_spmv() {
    // 3-node DAG 0 -> 1 (w=2.5), 1 -> 2 (w=3.5) with 64-bit CSR/CSC offsets & 64-bit CSC edge IDs
    const uint64_t csr_ro64[4] = {0ULL, 1ULL, 2ULL, 2ULL};
    const uint32_t csr_ct32[2] = {1u, 2u};
    const uint64_t csc_ro64[4] = {0ULL, 0ULL, 1ULL, 2ULL};
    const uint32_t csc_cs32[2] = {0u, 1u};
    const uint64_t csc_eid64[2] = {0ULL, 1ULL};

    double w_vals[2] = {2.5, 3.5};
    uint64_t w_valid[1] = {3ULL};
    VmVector w_vec{};
    w_vec.elem_tag = kVecTagF64;
    w_vec.length = 2u;
    w_vec.f64_data = w_vals;
    w_vec.valid_bits = w_valid;
    uint32_t eattr_ids[1] = {0u};
    VmVector* eattr_vecs[1] = {&w_vec};

    VmRelView rel{};
    rel.rel_id = 0u;
    rel.src_dom = 0u;
    rel.tgt_dom = 0u;
    rel.edge_idx_width = 8u;
    rel.node_id_width = 4u;
    rel.src_node_width = 4u;
    rel.tgt_node_width = 4u;
    rel.has_csr = true;
    rel.has_csc = true;
    rel.csr_row_off_raw = reinterpret_cast<const uint8_t*>(csr_ro64);
    rel.csr_col_idx_raw = reinterpret_cast<const uint8_t*>(csr_ct32);
    rel.row_off_len = 4u;
    rel.col_tgt_len = 2ULL;
    rel.csc_row_off_raw = reinterpret_cast<const uint8_t*>(csc_ro64);
    rel.csc_col_idx_raw = reinterpret_cast<const uint8_t*>(csc_cs32);
    rel.csc_edge_id_raw = reinterpret_cast<const uint8_t*>(csc_eid64);
    rel.csc_row_off_len = 4u;
    rel.edge_attr_ids = eattr_ids;
    rel.edge_attrs = eattr_vecs;
    rel.edge_attr_count = 1u;

    uint64_t dom_cards[1] = {3ULL};
    VmSnapshotView snap{};
    snap.domain_count = 1u;
    snap.domain_cards = dom_cards;
    snap.relation_count = 1u;
    snap.relations = &rel;

    // 1. Walk fwd + rev
    std::vector<uint64_t> prog = {
        pack_word(Opcode::OP_FSEED, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_WALK, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_WALK, 1u, 0u, 2u, 1u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_SET_CARDINALITY, 0u, 0u, 2u, 2u, 0u, 0u, 0u, 0u),
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    };
    std::vector<uint8_t> arena_buf(256u * 1024u + 128u, 0u);
    uint8_t* aligned_arena = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(arena_buf.data()) + 127u) & ~uintptr_t(127u));
    impulse_vm_workspace_t* ws = nullptr;
    CHECK(impulse_workspace_init(aligned_arena, 256u * 1024u, &ws) == IMPULSE_VM_OK);
    CHECK(execute_words_internal(prog.data(), prog.size(), &snap, *ws, 10000ULL) == IMPULSE_VM_OK);
    CHECK(ws->read_r_raw(2u) == 1ULL);

    // 2. Weighted OP_SPMV.fwd_min_plus_dag (subop 12) over 64-bit CSR offsets: 0->1(2.5)->2(6.0)
    //    and OP_SPMV.rev_min_plus (subop 3) over 64-bit CSC offsets & 64-bit csc_edge_id!
    std::vector<uint64_t> spmv_prog = {
        pack_word(Opcode::OP_FSEED, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),          // F0 = {0}
        pack_word(Opcode::OP_LOAD_CONST, 6u, FLAG_EXTENDED, 0u, 0u, 0u, 0u, 0u, 0u), // R0 = 0.0 (f64)
        0xFFULL,
        pack_word(Opcode::OP_VEC_INIT, 4u, FLAG_SCALAR_RHS, 0u, 0u, 0u, 0u, 3u, 0u), // V0 = [0.0, 0.0, 0.0]
        pack_word(Opcode::OP_SPMV, 15u, 0u, 1u, 0u, 0u, 0u, 0u, 0u),          // V1 = dag max-plus (w attr 0)
        pack_word(Opcode::OP_FSEED, 1u, 0u, 1u, 0u, 0u, 0u, 2u, 0u),          // F1 = {2}
        pack_word(Opcode::OP_SPMV, 3u, 0u, 2u, 1u, 1u, 0u, 0u, 0u),           // V2 = rev min-plus from 2: V2[1] = 6.0 + 3.5 = 9.5
        pack_word(Opcode::OP_HALT, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    };
    CHECK(impulse_workspace_init(aligned_arena, 256u * 1024u, &ws) == IMPULSE_VM_OK);
    CHECK(execute_words_internal(spmv_prog.data(), spmv_prog.size(), &snap, *ws, 10000ULL) == IMPULSE_VM_OK);
    CHECK(ws->v_regs[1] && ws->v_regs[1]->length == 3u);
    CHECK(std::fabs(ws->v_regs[1]->f64_data[1] - 2.5) < 1e-12);
    CHECK(std::fabs(ws->v_regs[1]->f64_data[2] - 6.0) < 1e-12);
    CHECK(ws->v_regs[2] && ws->v_regs[2]->length == 3u);
    CHECK(ws->v_regs[2]->is_valid_at(1u) && std::fabs(ws->v_regs[2]->f64_data[1] - 9.5) < 1e-12);

    std::printf("[PASS] test_vm_64bit_edge_idx_width_valid_walk_and_weighted_spmv\n");
}

int main() {
    test_vm_rel_view_64bit_accessors_and_guards();
    test_vm_64bit_edge_offset_oob_guards_across_opcodes();
    test_vm_64bit_edge_idx_width_valid_walk_and_weighted_spmv();
    return 0;
}
