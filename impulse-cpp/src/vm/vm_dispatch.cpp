/**
 * @file v11_vm_dispatch.cpp
 * @brief C-ABI entrypoints and computed-goto / switch dispatch engine for ImpulseVM v0.11.0.
 *
 * Individual opcode implementations reside in `src/v11/opcodes/op_<hex>_<name>.inc` and are
 * included directly into the dispatch loop (matching the v0.10 architecture).
 */
#if defined(__clang__) || defined(__GNUC__)
  #pragma STDC FP_CONTRACT OFF
#endif

#include "vm_internal.hpp"
#include "opcodes/shared/p1_helpers.hpp"
#include "opcodes/shared/vm_decimal64.hpp"
#include "opcodes/shared/p2_helpers.hpp"
#include "opcodes/shared/p3_helpers.hpp"
#include "opcodes/shared/vm_parallel.hpp"
#include "opcodes/shared/p4_helpers.hpp"
#include "opcodes/shared/p5_helpers.hpp"
#include "impulse_graph_internal.hpp"

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>

#if !defined(IMPULSE_DISABLE_COMPUTED_GOTO) && (defined(__GNUC__) || defined(__clang__))
  #define VM_HAS_COMPUTED_GOTO 1
#else
  #define VM_HAS_COMPUTED_GOTO 0
#endif

#if defined(__clang__)
  #pragma clang diagnostic push
  #pragma clang diagnostic ignored "-Wgnu-label-as-value"
#elif defined(__GNUC__)
  #pragma GCC diagnostic push
  #pragma GCC diagnostic ignored "-Wpedantic"
#endif

namespace impulse::vm {

#define VM_OP_CASE(NAME)
#define VM_DISPATCH() return
IMPULSE_VM_NOINLINE static void exec_op_walk(
    uint64_t w, const VmSnapshotView* snap, impulse_vm_workspace_t& ws
) noexcept {
    #include "opcodes/op_30_walk.inc"
}
IMPULSE_VM_NOINLINE static void exec_op_spmv(
    uint64_t w, const VmSnapshotView* snap, impulse_vm_workspace_t& ws
) noexcept {
    #include "opcodes/op_34_spmv.inc"
}
IMPULSE_VM_NOINLINE static void exec_op_graph_kernel(
    uint64_t w, const VmSnapshotView* snap, impulse_vm_workspace_t& ws
) noexcept {
    #include "opcodes/op_3b_graph_kernel.inc"
}
#undef VM_OP_CASE
#undef VM_DISPATCH

#if defined(_MSC_VER)
  #pragma optimize("g", off)
#endif
static impulse_vm_status_t run_words_unlocked(
    const uint64_t* words,
    size_t word_count,
    const VmSnapshotView* snap,
    impulse_vm_workspace_t& ws,
    uint64_t max_steps,
    uint32_t entry_pc,
    bool already_validated
) noexcept {
    if (!already_validated) {
        impulse_vm_validation_t vr = impulse_vm_validate_words(words, word_count);
        if (vr.status != IMPULSE_VM_OK) {
            ws.state.pc = vr.bad_pc;
            ws.status = vr.status;
            return ws.status;
        }
    }

    ws.state.pc = entry_pc;
    ws.status = IMPULSE_VM_OK;
    ws.gas_remaining = max_steps;
    uint64_t steps = 0ULL;
    uint64_t w = 0ULL;
    // Pin arena watermark after code/const_pool/param/view setup so sliding compaction only moves execution temporaries.
    // Restore the caller's original arena.mark on exit so repeated executions on a reused workspace never ratchet arena.mark.
    const size_t saved_arena_mark = ws.arena.mark;
    struct ArenaMarkGuard {
        VmArena& arena;
        size_t saved;
        ~ArenaMarkGuard() noexcept { arena.mark = saved; }
    } arena_mark_guard{ws.arena, saved_arena_mark};
    {
        size_t m = (ws.arena.pos + 63u) & ~size_t(63u);
        ws.arena.mark = (m <= ws.arena.cap) ? m : ws.arena.pos;
        ws.arena.pos  = ws.arena.mark;
        ws.reset_arena_compact_threshold();
    }
#ifdef IMPULSE_VM_OPCODE_PROFILE
    uint8_t prof_op = 0xFFu;
    uint64_t prof_t0 = 0ULL;
  #define VM_PROF_FINISH() do { \
      if (prof_op != 0xFFu) { \
          vm_profile_record(ws, prof_op, vm_profile_now_ns() - prof_t0); \
          prof_op = 0xFFu; \
      } \
  } while (0)
  #define VM_PROF_BEGIN(OP) do { \
      uint8_t _pop = (OP); \
      if (_pop >= 0x20u && _pop < 128u) { \
          prof_op = _pop; \
          prof_t0 = vm_profile_now_ns(); \
      } else { \
          if (_pop < 128u) ws.op_stats[_pop].calls += 1ULL; \
          prof_op = 0xFFu; \
      } \
  } while (0)
#else
  #define VM_PROF_FINISH() ((void)0)
  #define VM_PROF_BEGIN(OP) ((void)0)
#endif

#if VM_HAS_COMPUTED_GOTO
    static const void* dispatch_table[256];
    static std::atomic<int> dispatch_init{0};
    if (dispatch_init.load(std::memory_order_acquire) != 2) {
        int expected = 0;
        if (dispatch_init.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            for (int i = 0; i < 256; ++i) dispatch_table[i] = &&op_INVALID;
#define VM_REGISTER_OP(CODE, NAME) dispatch_table[CODE] = &&op_##NAME;
            VM_IMPLEMENTED_OPS(VM_REGISTER_OP)
#undef VM_REGISTER_OP
            dispatch_init.store(2, std::memory_order_release);
        } else {
            while (dispatch_init.load(std::memory_order_acquire) != 2) {}
        }
    }

  #define VM_OP_CASE(NAME) op_##NAME:
  #define VM_DISPATCH() do { \
      VM_PROF_FINISH(); \
      if (ws.status != IMPULSE_VM_OK) return ws.status; \
      if (__builtin_expect(ws.arena.pos > ws.arena.compact_threshold, 0)) ws.compact_arena(); \
      if (steps >= max_steps) { ws.status = IMPULSE_VM_ERR_GAS_EXHAUSTED; return ws.status; } \
      if (static_cast<size_t>(ws.state.pc) >= word_count) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; return ws.status; } \
      ++steps; \
      if (ws.gas_remaining > 0ULL) --ws.gas_remaining; \
      w = words[ws.state.pc]; \
      uint8_t _dop = IMP_OPCODE(w); \
      VM_PROF_BEGIN(_dop); \
      goto *dispatch_table[_dop]; \
  } while (0)

    VM_DISPATCH();
#else
  #define VM_OP_CASE(NAME) case static_cast<uint8_t>(Opcode::OP_##NAME):
  #define VM_DISPATCH() goto vm_switch_next

    while (ws.status == IMPULSE_VM_OK) {
      vm_switch_next:
        VM_PROF_FINISH();
        if (ws.status != IMPULSE_VM_OK) {
            return ws.status;
        }
        if (ws.arena.pos > ws.arena.compact_threshold) {
            ws.compact_arena();
        }
        if (steps >= max_steps) {
            ws.status = IMPULSE_VM_ERR_GAS_EXHAUSTED;
            return ws.status;
        }
        if (static_cast<size_t>(ws.state.pc) >= word_count) {
            ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            return ws.status;
        }
        ++steps;
        if (ws.gas_remaining > 0ULL) --ws.gas_remaining;
        w = words[ws.state.pc];
        uint8_t _dop = IMP_OPCODE(w);
        VM_PROF_BEGIN(_dop);
        switch (_dop) {
#endif

    // --- Pillar 1: Control, Scalar ALU, 3VL, Windows & Spills (0x00..0x14) ---
    #include "opcodes/op_00_halt.inc"
    #include "opcodes/op_01_nop.inc"
    #include "opcodes/op_02_trap.inc"
    #include "opcodes/op_03_throw.inc"
    #include "opcodes/op_04_assert.inc"
    #include "opcodes/op_05_load_const.inc"
    #include "opcodes/op_06_load_const_pool.inc"
    #include "opcodes/op_07_load_param.inc"
    #include "opcodes/op_08_mov.inc"
    #include "opcodes/op_09_swap.inc"
    #include "opcodes/op_0a_spill.inc"
    #include "opcodes/op_0b_reload.inc"
    #include "opcodes/op_0c_scalar_int_alu.inc"
    #include "opcodes/op_0d_scalar_fp_alu.inc"
    #include "opcodes/op_0e_scalar_3vl.inc"
    #include "opcodes/op_0f_jmp.inc"
    #include "opcodes/op_10_jcc.inc"
    #include "opcodes/op_11_loop_decr.inc"
    #include "opcodes/op_12_call.inc"
    #include "opcodes/op_13_ret.inc"
    #include "opcodes/op_14_set_max_dop.inc"
    #include "opcodes/op_15_scalar_decimal_alu.inc"

    // --- Pillar 2: 3-Tier Adaptive Frontiers & Set Algebra (0x20..0x27) ---
    #include "opcodes/op_20_fseed.inc"
    #include "opcodes/op_21_init_domain_span.inc"
    #include "opcodes/op_22_set_op.inc"
    #include "opcodes/op_23_set_complement.inc"
    #include "opcodes/op_24_set_cardinality.inc"
    #include "opcodes/op_25_set_contains.inc"
    #include "opcodes/op_26_set_convert.inc"
    #include "opcodes/op_27_stable_check.inc"

    // --- Pillar 3: Topology, SpMV, Lexical Morsels & Structural Kernels (0x30..0x3B) ---
    VM_OP_CASE(WALK) { exec_op_walk(w, snap, ws); VM_DISPATCH(); }
    #include "opcodes/op_31_walk_filtered.inc"
    #include "opcodes/op_33_degree.inc"
    VM_OP_CASE(SPMV) { exec_op_spmv(w, snap, ws); VM_DISPATCH(); }
    #include "opcodes/op_35_walk_morsel.inc"
    #include "opcodes/op_36_filter_morsel.inc"
    #include "opcodes/op_37_morsel_commit.inc"
    #include "opcodes/op_38_morsel_end.inc"
    #include "opcodes/op_39_sample_neighbors.inc"
    #include "opcodes/op_3a_has_topology.inc"
    VM_OP_CASE(GRAPH_KERNEL) { exec_op_graph_kernel(w, snap, ws); VM_DISPATCH(); }

    // --- Pillar 4: Vectorized Columnar, 3VL, Math, Strings, Keys & Collect (0x40..0x57) ---
    #include "opcodes/op_40_load_column.inc"
    #include "opcodes/op_41_gather_node_attr.inc"
    #include "opcodes/op_42_gather_edge_attr.inc"
    #include "opcodes/op_43_gather_vec.inc"
    #include "opcodes/op_44_node_filter.inc"
    #include "opcodes/op_45_vec_cmp.inc"
    #include "opcodes/op_46_vec_3vl_op.inc"
    #include "opcodes/op_47_vec_str_pred.inc"
    #include "opcodes/op_48_vec_math_arith.inc"
    #include "opcodes/op_49_vec_math_exp_log.inc"
    #include "opcodes/op_4a_vec_math_trig_hyp.inc"
    #include "opcodes/op_4b_vec_math_act.inc"
    #include "opcodes/op_4c_vec_int_bitwise.inc"
    #include "opcodes/op_4d_vec_ternary.inc"
    #include "opcodes/op_4e_vec_blend.inc"
    #include "opcodes/op_4f_coalesce.inc"
    #include "opcodes/op_50_vec_init.inc"
    #include "opcodes/op_51_vec_point.inc"
    #include "opcodes/op_52_vec_reduce.inc"
    #include "opcodes/op_53_top_k.inc"
    #include "opcodes/op_54_index_scan.inc"
    #include "opcodes/op_55_map_keys_to_dense.inc"
    #include "opcodes/op_56_map_dense_to_keys.inc"
    #include "opcodes/op_57_collect.inc"
    #include "opcodes/op_58_vec_decimal_alu.inc"
    #include "opcodes/op_59_vec_lut2d.inc"

    // --- Pillar 5: Multi-Lane, Vector ANN/Rerank/Pool & MITra LANE_STATE (0x60..0x6F) ---
    #include "opcodes/op_60_lane_init_seeds.inc"
    #include "opcodes/op_61_lane_init_groups.inc"
    #include "opcodes/op_63_lane_walk.inc"
    #include "opcodes/op_64_lane_bitwise.inc"
    #include "opcodes/op_65_lane_filter_quorum.inc"
    #include "opcodes/op_66_lane_reduce_and.inc"
    #include "opcodes/op_67_lane_reduce_attr.inc"
    #include "opcodes/op_69_vector_ann_search.inc"
    #include "opcodes/op_6a_vector_rerank.inc"
    #include "opcodes/op_6b_lane_state_init.inc"
    #include "opcodes/op_6c_lane_state_walk.inc"
    #include "opcodes/op_6d_lane_state_op.inc"
    #include "opcodes/op_6e_lane_state_reduce.inc"
    #include "opcodes/op_6f_vector_pool.inc"

#if VM_HAS_COMPUTED_GOTO
    op_INVALID:
        ws.status = IMPULSE_VM_ERR_INVALID_OPCODE;
        return ws.status;
#else
        default:
            ws.status = IMPULSE_VM_ERR_INVALID_OPCODE;
            return ws.status;
        }
    }
    return ws.status;
#endif

#undef VM_OP_CASE
#undef VM_DISPATCH
}

bool vm_exec_morsel_p4_op(
    impulse_vm_workspace_t& ws,
    const VmSnapshotView* snap,
    uint64_t w,
    const uint64_t* words,
    size_t word_count
) noexcept {
    (void)snap;
    (void)words;
    (void)word_count;
    const uint8_t _dop = IMP_OPCODE(w);
#define VM_OP_CASE(NAME) case static_cast<uint8_t>(Opcode::OP_##NAME):
#define VM_DISPATCH() return true
    switch (_dop) {
        #include "opcodes/op_26_set_convert.inc"
        #include "opcodes/op_41_gather_node_attr.inc"
        #include "opcodes/op_42_gather_edge_attr.inc"
        #include "opcodes/op_43_gather_vec.inc"
        #include "opcodes/op_45_vec_cmp.inc"
        #include "opcodes/op_46_vec_3vl_op.inc"
        #include "opcodes/op_47_vec_str_pred.inc"
        #include "opcodes/op_49_vec_math_exp_log.inc"
        #include "opcodes/op_4a_vec_math_trig_hyp.inc"
        #include "opcodes/op_4b_vec_math_act.inc"
        #include "opcodes/op_4c_vec_int_bitwise.inc"
        #include "opcodes/op_4d_vec_ternary.inc"
        #include "opcodes/op_4e_vec_blend.inc"
        #include "opcodes/op_4f_coalesce.inc"
        #include "opcodes/op_51_vec_point.inc"
        #include "opcodes/op_58_vec_decimal_alu.inc"
        #include "opcodes/op_59_vec_lut2d.inc"
        #include "opcodes/op_6a_vector_rerank.inc"
        default:
            ws.status = IMPULSE_VM_ERR_INVALID_OPCODE;
            return false;
    }
#undef VM_OP_CASE
#undef VM_DISPATCH
}

#if defined(_MSC_VER)
  #pragma optimize("", on)
#endif

impulse_vm_status_t execute_words_internal(
    const uint64_t* words,
    size_t word_count,
    const VmSnapshotView* snap,
    impulse_vm_workspace_t& ws,
    uint64_t max_steps,
    uint32_t entry_pc,
    bool already_validated
) noexcept {
    uint32_t expected = 0u;
    if (!ws.in_use.compare_exchange_strong(expected, 1u, std::memory_order_acquire)) {
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    struct InUseGuard {
        std::atomic<uint32_t>& flag;
        ~InUseGuard() noexcept { flag.store(0u, std::memory_order_release); }
    } guard{ws.in_use};

    return run_words_unlocked(words, word_count, snap, ws, max_steps, entry_pc, already_validated);
}

} // namespace impulse::vm

#if defined(__clang__)
  #pragma clang diagnostic pop
#elif defined(__GNUC__)
  #pragma GCC diagnostic pop
#endif

extern "C" IMPULSE_API const char* impulse_vm_status_string(impulse_vm_status_t status) {
    switch (status) {
        case IMPULSE_VM_OK:                      return "IMPULSE_VM_OK";
        case IMPULSE_VM_ERR_INVALID_OPCODE:      return "IMPULSE_VM_ERR_INVALID_OPCODE";
        case IMPULSE_VM_ERR_OUT_OF_BOUNDS:       return "IMPULSE_VM_ERR_OUT_OF_BOUNDS";
        case IMPULSE_VM_ERR_NULL_SNAPSHOT:       return "IMPULSE_VM_ERR_NULL_SNAPSHOT";
        case IMPULSE_VM_ERR_STACK_OVERFLOW:      return "IMPULSE_VM_ERR_STACK_OVERFLOW";
        case IMPULSE_VM_ERR_STACK_UNDERFLOW:     return "IMPULSE_VM_ERR_STACK_UNDERFLOW";
        case IMPULSE_VM_ERR_INVALID_OPERAND:     return "IMPULSE_VM_ERR_INVALID_OPERAND";
        case IMPULSE_VM_ERR_USER_THROW:          return "IMPULSE_VM_ERR_USER_THROW";
        case IMPULSE_VM_ERR_ASSERTION_FAILED:    return "IMPULSE_VM_ERR_ASSERTION_FAILED";
        case IMPULSE_VM_ERR_TRAP:                return "IMPULSE_VM_ERR_TRAP";
        case IMPULSE_VM_ERR_DOMAIN_MISMATCH:     return "IMPULSE_VM_ERR_DOMAIN_MISMATCH";
        case IMPULSE_VM_ERR_BUFFER_OVERFLOW:     return "IMPULSE_VM_ERR_BUFFER_OVERFLOW";
        case IMPULSE_VM_ERR_FLOATING_POINT:      return "IMPULSE_VM_ERR_FLOATING_POINT";
        case IMPULSE_VM_ERR_GAS_EXHAUSTED:       return "IMPULSE_VM_ERR_GAS_EXHAUSTED";
        case IMPULSE_VM_ERR_TYPE_MISMATCH:       return "IMPULSE_VM_ERR_TYPE_MISMATCH";
        case IMPULSE_VM_ERR_VALIDATION_FAILED:   return "IMPULSE_VM_ERR_VALIDATION_FAILED";
        case IMPULSE_VM_ERR_ARITHMETIC_OVERFLOW: return "IMPULSE_VM_ERR_ARITHMETIC_OVERFLOW";
        case IMPULSE_VM_ERR_DIV_BY_ZERO:         return "IMPULSE_VM_ERR_DIV_BY_ZERO";
        case IMPULSE_VM_ERR_IO:                  return "IMPULSE_VM_ERR_IO";
        case IMPULSE_VM_ERR_ALIGNMENT:           return "IMPULSE_VM_ERR_ALIGNMENT";
        default:                                 return "UNKNOWN_VM_STATUS";
    }
}

extern "C" IMPULSE_API impulse_vm_status_t impulse_workspace_init(
    void* scratch_buf,
    size_t scratch_bytes,
    impulse_vm_workspace_t** out_ws
) {
    using namespace impulse::vm;
    if (!scratch_buf || !out_ws) {
        impulse_set_last_error("impulse_workspace_init: scratch_buf and out_ws must not be NULL");
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if ((reinterpret_cast<uintptr_t>(scratch_buf) & 127u) != 0u) {
        impulse_set_last_error("impulse_workspace_init: scratch_buf must be 128-byte aligned");
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    size_t header_aligned = (sizeof(impulse_vm_workspace_t) + 127u) & ~size_t(127u);
    if (scratch_bytes < header_aligned + 1024u) {
        impulse_set_last_error("impulse_workspace_init: scratch_bytes too small (required at least " +
                               std::to_string(header_aligned + 1024u) + " bytes, provided " +
                               std::to_string(scratch_bytes) + " bytes)");
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }

    auto* ws = new (scratch_buf) impulse_vm_workspace_t();
    ws->magic = kWorkspaceMagic;
    ws->total_capacity = scratch_bytes;
    ws->in_use.store(0u, std::memory_order_relaxed);
    ws->frontier_epoch = 1ULL;
    ws->host_max_threads = 16u;
    ws->max_call_depth = static_cast<uint8_t>(kMaxCallDepth);
    ws->geometry = kGeomP0;
    ws->const_pool_count = 0u;
    ws->param_count = 0u;
    ws->str_count = 0u;
    ws->output_count = 0u;

    ws->arena.base = static_cast<uint8_t*>(scratch_buf) + header_aligned;
    ws->arena.cap  = scratch_bytes - header_aligned;
    ws->arena.pos  = 0u;
    ws->arena.mark = 0u;

    ws->reset_execution_state();
    *out_ws = ws;
    impulse_clear_last_error_fast();
    return IMPULSE_VM_OK;
}

using namespace impulse::vm;

namespace {

VmVector* decode_imps_attr_to_vec(const uint8_t* raw,
                                   size_t file_size,
                                   const impulse_attribute_descriptor_t& desc,
                                   uint64_t row_count,
                                   VmArena& arena) noexcept {
    if (row_count > static_cast<uint64_t>(UINT32_MAX)) return nullptr;
    const uint32_t n = static_cast<uint32_t>(row_count);
    const uint8_t base_type = desc.type_code & 0x7Fu;
    const bool is_nullable = (desc.type_code & 0x80u) != 0u;
    if (desc.data_offset > file_size || desc.data_bytes > file_size - desc.data_offset) {
        return nullptr;
    }
    const uint8_t* ptr = raw + desc.data_offset;
    size_t payload_bytes = static_cast<size_t>(desc.data_bytes);
    auto* vec = static_cast<VmVector*>(arena.alloc(sizeof(VmVector), alignof(VmVector)));
    if (!vec) return nullptr;
    new (vec) VmVector();
    vec->nullable = is_nullable;
    vec->length = n;

    // Zero-copy validity bitmap directly into mmap'd .imps payload (128B-padded)
    if (is_nullable && n > 0u) {
        size_t bm_bytes = (static_cast<size_t>(n) + 7u) >> 3;
        size_t padded_bm = (bm_bytes + 127u) & ~static_cast<size_t>(127u);
        if (payload_bytes < padded_bm) return nullptr;
        const size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if ((reinterpret_cast<uintptr_t>(ptr) & 7u) == 0u && padded_bm >= vwords * sizeof(uint64_t)) {
            vec->valid_bits = const_cast<uint64_t*>(reinterpret_cast<const uint64_t*>(ptr));
        } else {
            vec->valid_ro_bytes = ptr;
        }
        ptr += padded_bm;
        payload_bytes -= padded_bm;
    }

    const uint32_t dim = (desc.dimension == 0u) ? 1u : desc.dimension;
    if (base_type == 6u && dim > 1u) {
        // Zero-copy Float32 embedding column directly into mmap'd payload
        if (static_cast<size_t>(n) > (std::numeric_limits<size_t>::max)() / static_cast<size_t>(dim)) return nullptr;
        size_t total = static_cast<size_t>(n) * static_cast<size_t>(dim);
        if (total > payload_bytes / sizeof(float)) return nullptr;
        vec->elem_tag = kVecTagEmb;
        vec->emb_dim = dim;
        vec->emb_f32_ro = (total > 0u) ? ptr : nullptr;
        return vec;
    }
    if ((base_type >= 1u && base_type <= 4u) || base_type == 0x15u) {
        const size_t elem_sz = (base_type == 1u) ? 1u : (base_type == 2u ? 2u : (base_type == 3u ? 4u : 8u));
        if (static_cast<size_t>(n) > payload_bytes / elem_sz) return nullptr;
        vec->elem_tag = kVecTagI64;
        if (elem_sz == 8u && (n == 0u || (reinterpret_cast<uintptr_t>(ptr) & 7u) == 0u)) {
            vec->i64_data = (n > 0u) ? const_cast<int64_t*>(reinterpret_cast<const int64_t*>(ptr)) : nullptr;
        } else {
            vec->int_ro_data = (n > 0u) ? ptr : nullptr;
            vec->int_ro_width = static_cast<uint8_t>(elem_sz);
        }
        return vec;
    }
    if (base_type == 6u || base_type == 7u) {
        const size_t elem_sz = (base_type == 6u) ? 4u : 8u;
        if (static_cast<size_t>(n) > payload_bytes / elem_sz) return nullptr;
        vec->elem_tag = kVecTagF64;
        if (base_type == 6u) {
            if (n == 0u || (reinterpret_cast<uintptr_t>(ptr) & 3u) == 0u) {
                vec->f32_ro_data = (n > 0u) ? reinterpret_cast<const float*>(ptr) : nullptr;
            } else {
                vec->f32_ro_bytes = ptr;
            }
            vec->f32_nan_as_null = true;
        } else if (n == 0u || (reinterpret_cast<uintptr_t>(ptr) & 7u) == 0u) {
            vec->f64_data = (n > 0u) ? const_cast<double*>(reinterpret_cast<const double*>(ptr)) : nullptr;
            vec->f64_nan_as_null = true;
        } else {
            vec->f64_ro_bytes = ptr;
            vec->f64_nan_as_null = true;
        }
        return vec;
    }
    if (base_type == 8u || base_type == 9u || (base_type >= 0x11u && base_type <= 0x14u)) {
        const size_t elem_sz = (base_type == 0x11u) ? 1u
                             : (base_type == 0x12u ? 2u
                             : (base_type == 0x13u ? 4u : 8u));
        if (static_cast<size_t>(n) > payload_bytes / elem_sz) return nullptr;
        vec->elem_tag = kVecTagU64;
        if (elem_sz == 8u && (n == 0u || (reinterpret_cast<uintptr_t>(ptr) & 7u) == 0u)) {
            vec->i64_data = (n > 0u) ? const_cast<int64_t*>(reinterpret_cast<const int64_t*>(ptr)) : nullptr;
        } else {
            vec->int_ro_data = (n > 0u) ? ptr : nullptr;
            vec->int_ro_width = static_cast<uint8_t>(elem_sz);
        }
        return vec;
    }
    if (base_type == 11u) {
        // Zero-copy UTF-8 string column backed by mmap'd offsets[n+1] + payload
        const bool is_off64 = (desc.reserved1 & 0x01u) != 0u;
        const size_t off_elem_sz = is_off64 ? sizeof(uint64_t) : sizeof(uint32_t);
        const bool has_offsets = (desc.offsets_offset > 0u)
            && (desc.offsets_offset <= file_size)
            && (desc.offsets_bytes <= file_size - desc.offsets_offset)
            && (desc.offsets_bytes >= (static_cast<size_t>(n) + 1u) * off_elem_sz);
        vec->elem_tag = kVecTagStr;
        vec->str_ro_offsets = has_offsets ? (raw + desc.offsets_offset) : nullptr;
        vec->str_ro_data = ptr;
        vec->str_ro_bytes = payload_bytes;
        vec->str_ro_off64 = is_off64;
        return vec;
    }
    if (base_type == 0x0Fu) {
        // Zero-copy 1-bit packed BOOL column directly into mmap'd payload
        const size_t min_bytes = (static_cast<size_t>(n) + 7u) >> 3;
        if (n > 0u && payload_bytes < min_bytes) return nullptr;
        vec->elem_tag = kVecTagBool3vl;
        vec->bool_ro_bytes = (n > 0u) ? ptr : nullptr;
        return vec;
    }
    return nullptr;
}

static VmVector* build_overlay_attr_vec(
    const impulse_external_attr_backing& ext,
    VmArena& arena
) noexcept {
    auto* vec = static_cast<VmVector*>(arena.alloc(sizeof(VmVector), alignof(VmVector)));
    if (!vec) return nullptr;
    new (vec) VmVector();
    const uint32_t n = ext.count;
    vec->length = n;
    vec->valid_bits = const_cast<uint64_t*>(ext.valid_bits);
    vec->nullable = (ext.valid_bits != nullptr);

    const uint8_t base = static_cast<uint8_t>(ext.type_code & 0x7Fu);
    if (base == 0x06u) { // F32 (Option B zero-copy read-only float* / unaligned f32_ro_bytes)
        vec->elem_tag = kVecTagF64;
        if (n == 0u || (reinterpret_cast<uintptr_t>(ext.data_ptr) & 3u) == 0u) {
            vec->f32_ro_data = (n > 0u) ? static_cast<const float*>(ext.data_ptr) : nullptr;
        } else {
            vec->f32_ro_bytes = static_cast<const uint8_t*>(ext.data_ptr);
        }
        vec->f32_nan_as_null = ext.nan_as_null;
        if (ext.nan_as_null) vec->nullable = true;
        return vec;
    }
    if (base == 0x07u) { // F64 (zero-copy; NaN-as-NULL handled lazily via f64_nan_as_null)
        vec->elem_tag = kVecTagF64;
        vec->f64_nan_as_null = ext.nan_as_null;
        if (ext.nan_as_null) vec->nullable = true;
        if (n == 0u || (reinterpret_cast<uintptr_t>(ext.data_ptr) & 7u) == 0u) {
            vec->f64_data = (n > 0u) ? const_cast<double*>(static_cast<const double*>(ext.data_ptr)) : nullptr;
        } else {
            vec->f64_ro_bytes = static_cast<const uint8_t*>(ext.data_ptr);
        }
        return vec;
    }
    if (base == 0x04u || base == 0x14u) { // I64 / U64 (zero-copy)
        vec->elem_tag = (base == 0x14u) ? kVecTagU64 : kVecTagI64;
        if (n == 0u || (reinterpret_cast<uintptr_t>(ext.data_ptr) & 7u) == 0u) {
            vec->i64_data = (n > 0u) ? const_cast<int64_t*>(static_cast<const int64_t*>(ext.data_ptr)) : nullptr;
        } else {
            vec->int_ro_data = static_cast<const uint8_t*>(ext.data_ptr);
            vec->int_ro_width = 8u;
        }
        return vec;
    }
    if ((base >= 0x01u && base <= 0x03u) || (base >= 0x11u && base <= 0x13u)) { // Narrow I8..I32 / U8..U32 (zero-copy)
        const bool is_unsigned = (base >= 0x11u);
        const uint8_t width = (base == 0x01u || base == 0x11u) ? 1u
                            : ((base == 0x02u || base == 0x12u) ? 2u : 4u);
        vec->elem_tag = is_unsigned ? kVecTagU64 : kVecTagI64;
        vec->int_ro_data = (n > 0u) ? static_cast<const uint8_t*>(ext.data_ptr) : nullptr;
        vec->int_ro_width = width;
        return vec;
    }
    return nullptr;
}

bool build_snapshot_view_from_imps(const impulse_snapshot_t* snapshot,
                                   VmArena& arena,
                                   VmSnapshotView& view) noexcept {
    const uint8_t* raw = static_cast<const uint8_t*>(snapshot->mmap_ptr);
    const size_t fsz = snapshot->file_size;

    size_t nd = snapshot->domains.size();
    for (size_t i = 0; i < snapshot->domains.size(); ++i) {
        if (snapshot->domains[i].domain_id + 1u > nd) nd = snapshot->domains[i].domain_id + 1u;
    }
    for (size_t r = 0; r < snapshot->relations.size(); ++r) {
        const auto& rd = snapshot->relations[r];
        if (rd.src_domain_id + 1u > nd) nd = rd.src_domain_id + 1u;
        if (rd.tgt_domain_id + 1u > nd) nd = rd.tgt_domain_id + 1u;
    }
    uint64_t* dom_cards = (nd > 0) ? arena.alloc_array<uint64_t>(nd, 8) : nullptr;
    uint8_t* dom_widths = (nd > 0) ? arena.alloc_array<uint8_t>(nd, 8) : nullptr;
    if (nd > 0 && (!dom_cards || !dom_widths)) return false;
    if (nd > 0) {
        std::memset(dom_cards, 0, nd * sizeof(uint64_t));
        std::memset(dom_widths, 0, nd * sizeof(uint8_t));
    }
    for (size_t i = 0; i < snapshot->domains.size(); ++i) {
        uint16_t did = snapshot->domains[i].domain_id;
        dom_cards[did] = snapshot->domains[i].node_count;
        dom_widths[did] = snapshot->domains[i].dense_id_width;
    }
    const bool legacy_v9_or_no_doms = snapshot->domains.empty() || snapshot->header.version < 10u;
    if (legacy_v9_or_no_doms) {
        for (size_t r = 0; r < snapshot->relations.size(); ++r) {
            const auto& rd = snapshot->relations[r];
            if (dom_cards[rd.src_domain_id] < rd.node_count) {
                dom_cards[rd.src_domain_id] = rd.node_count;
            }
            if (dom_cards[rd.tgt_domain_id] == 0u) {
                dom_cards[rd.tgt_domain_id] = rd.node_count;
            }
            if (dom_cards[0] == 0u && rd.node_count > 0u) {
                dom_cards[0] = rd.node_count;
            }
        }
    }
    view.domain_cards = dom_cards;
    view.domain_count = static_cast<uint32_t>(nd);
    view.raw_snapshot = snapshot;

    // Relations (CSR topology + edge attributes)
    const size_t nr = snapshot->relations.size();
    if (nr > 0 && raw != nullptr) {
        VmRelView* rels = arena.alloc_array<VmRelView>(nr, alignof(VmRelView));
        if (!rels) return false;
        for (size_t r = 0; r < nr; ++r) {
            new (&rels[r]) VmRelView();
            const auto& rd = snapshot->relations[r];
            rels[r].rel_id = rd.relation_id;
            rels[r].src_dom = rd.src_domain_id;
            rels[r].tgt_dom = rd.tgt_domain_id;
            rels[r].has_csr = (rd.csr_row_off_bytes > 0u);
            rels[r].has_csc = (rd.csc_row_off_bytes > 0u);
            rels[r].has_coo = (rd.coo_src_bytes > 0u && rd.coo_tgt_bytes > 0u) ||
                              (((rd.section_features & IMPULSE_SECTION_FEAT_HAS_COO) != 0ULL) && rd.edge_count == 0u);
            if (rd.node_id_width != 0u && rd.node_id_width != 2u && rd.node_id_width != 4u && rd.node_id_width != 8u &&
                rd.node_id_width != 16u && rd.node_id_width != 32u && rd.node_id_width != 64u) {
                return false;
            }
            if (rd.edge_index_width != 0u && rd.edge_index_width != 4u && rd.edge_index_width != 8u &&
                rd.edge_index_width != 32u && rd.edge_index_width != 64u) {
                return false;
            }
            rels[r].node_id_width = (rd.node_id_width == 2u || rd.node_id_width == 16u) ? 2u
                                  : ((rd.node_id_width == 8u || rd.node_id_width == 64u) ? 8u : 4u);
            rels[r].edge_idx_width = (rd.edge_index_width == 8u || rd.edge_index_width == 64u) ? 8u : 4u;
            uint8_t src_dw = (rd.src_domain_id < nd) ? dom_widths[rd.src_domain_id] : 0u;
            uint8_t tgt_dw = (rd.tgt_domain_id < nd) ? dom_widths[rd.tgt_domain_id] : 0u;
            uint8_t src_w = (src_dw == 2u || src_dw == 4u || src_dw == 8u) ? src_dw : rels[r].node_id_width;
            uint8_t tgt_w = (tgt_dw == 2u || tgt_dw == 4u || tgt_dw == 8u) ? tgt_dw : rels[r].node_id_width;
            rels[r].src_node_width = src_w;
            rels[r].tgt_node_width = tgt_w;
            rels[r].coo_src_width = src_w;
            rels[r].coo_tgt_width = tgt_w;
            rels[r].coo_order = rd.coo_order;
            rels[r].section_features = rd.section_features;

            if (rd.node_count >= UINT32_MAX) {
                return false;
            }
            if (rels[r].edge_idx_width == 4u && rd.edge_count > UINT32_MAX) {
                return false;
            }
            const uint64_t n_edges = rd.edge_count;
            auto orel_it = snapshot->overlay_relations.find(static_cast<uint16_t>(r));
            if (orel_it != snapshot->overlay_relations.end()) {
                const auto& ext = orel_it->second;
                rels[r].has_csr = true;
                rels[r].csr_row_off_raw = ext.csr_off;
                rels[r].csr_col_idx_raw = (ext.edge_count > 0u) ? ext.csr_col : nullptr;
                rels[r].row_off_len = static_cast<uint32_t>(ext.node_count) + 1u;
                rels[r].col_tgt_len = ext.edge_count;
                rels[r].node_id_width = ext.node_id_width;
                rels[r].src_node_width = ext.node_id_width;
                rels[r].tgt_node_width = ext.node_id_width;
                rels[r].edge_idx_width = ext.edge_idx_width;
                if (ext.csc_off != nullptr) {
                    rels[r].has_csc = true;
                    rels[r].csc_row_off_raw = ext.csc_off;
                    rels[r].csc_col_idx_raw = (ext.edge_count > 0u) ? ext.csc_col : nullptr;
                    rels[r].csc_edge_id_raw = (ext.edge_count > 0u) ? ext.csc_eid : nullptr;
                    rels[r].csc_row_off_len = static_cast<uint32_t>(rd.csc_row_off_bytes / ext.edge_idx_width);
                } else {
                    rels[r].has_csc = false;
                }
            } else {
            if (rels[r].has_csr) {
                const uint32_t n_rows = static_cast<uint32_t>(rd.node_count) + 1u;
                const uint64_t need_ro = static_cast<uint64_t>(n_rows) * rels[r].edge_idx_width;
                if (n_edges > (fsz / tgt_w)) {
                    return false;
                }
                const uint64_t need_ct = n_edges * tgt_w;
                if (rd.csr_row_off_offset > fsz || rd.csr_row_off_bytes > fsz - rd.csr_row_off_offset ||
                    rd.csr_row_off_bytes < need_ro ||
                    rd.csr_col_idx_offset > fsz || rd.csr_col_idx_bytes > fsz - rd.csr_col_idx_offset ||
                    rd.csr_col_idx_bytes < need_ct) {
                    return false;
                }
                rels[r].csr_row_off_raw = raw + rd.csr_row_off_offset;
                rels[r].csr_col_idx_raw = (n_edges > 0u) ? (raw + rd.csr_col_idx_offset) : nullptr;
                rels[r].row_off_len = n_rows;
                rels[r].col_tgt_len = n_edges;
            }
            if (rels[r].has_csc) {
                const uint32_t csc_rows = static_cast<uint32_t>(rd.csc_row_off_bytes / rels[r].edge_idx_width);
                if (n_edges > (fsz / src_w)) {
                    return false;
                }
                const uint64_t need_ct = n_edges * src_w;
                if (rd.csc_row_off_offset > fsz || rd.csc_row_off_bytes > fsz - rd.csc_row_off_offset ||
                    rd.csc_col_idx_offset > fsz || rd.csc_col_idx_bytes > fsz - rd.csc_col_idx_offset ||
                    rd.csc_col_idx_bytes < need_ct) {
                    return false;
                }
                rels[r].csc_row_off_raw = raw + rd.csc_row_off_offset;
                rels[r].csc_col_idx_raw = (n_edges > 0u) ? (raw + rd.csc_col_idx_offset) : nullptr;
                rels[r].csc_row_off_len = csc_rows;
                if (rels[r].col_tgt_len == 0u) rels[r].col_tgt_len = n_edges;
                if (((rd.section_features & IMPULSE_SECTION_FEAT_CSC_EDGE_IDS) != 0ULL || rd.csc_edge_id_offset > 0u) &&
                    n_edges > 0u) {
                    if (n_edges > (fsz / rels[r].edge_idx_width)) {
                        return false;
                    }
                    const uint64_t need_eid = n_edges * rels[r].edge_idx_width;
                    if (rd.csc_edge_id_offset == 0u || rd.csc_edge_id_offset > fsz || need_eid > fsz - rd.csc_edge_id_offset) {
                        return false;
                    }
                    rels[r].csc_edge_id_raw = raw + rd.csc_edge_id_offset;
                }
            }
            if (rels[r].has_coo) {
                if (n_edges > (fsz / src_w) || n_edges > (fsz / tgt_w)) {
                    return false;
                }
                const uint64_t need_src = n_edges * src_w;
                const uint64_t need_tgt = n_edges * tgt_w;
                if (rd.coo_src_offset > fsz || rd.coo_src_bytes > fsz - rd.coo_src_offset || rd.coo_src_bytes < need_src ||
                    rd.coo_tgt_offset > fsz || rd.coo_tgt_bytes > fsz - rd.coo_tgt_offset || rd.coo_tgt_bytes < need_tgt) {
                    return false;
                }
                if (rd.coo_edge_id_offset > 0u || rd.coo_edge_id_bytes > 0u) {
                    if (n_edges > (fsz / rels[r].edge_idx_width)) {
                        return false;
                    }
                    const uint64_t need_eid = n_edges * rels[r].edge_idx_width;
                    if (rd.coo_edge_id_offset > fsz || rd.coo_edge_id_bytes > fsz - rd.coo_edge_id_offset ||
                        rd.coo_edge_id_bytes < need_eid) {
                        return false;
                    }
                    rels[r].coo_edge_id_raw = (n_edges > 0u) ? (raw + rd.coo_edge_id_offset) : nullptr;
                }
                rels[r].coo_src_raw = (n_edges > 0u) ? (raw + rd.coo_src_offset) : nullptr;
                rels[r].coo_tgt_raw = (n_edges > 0u) ? (raw + rd.coo_tgt_offset) : nullptr;
                rels[r].coo_edge_count = n_edges;
                if (rels[r].col_tgt_len == 0u) rels[r].col_tgt_len = n_edges;
            }
            } // end else !overlay_relations

            if (r < snapshot->relation_attributes.size() && !snapshot->relation_attributes[r].empty()) {
                const auto& attrs = snapshot->relation_attributes[r];
                uint32_t* ids = arena.alloc_array<uint32_t>(attrs.size(), 8);
                VmVector** vecs = arena.alloc_array<VmVector*>(attrs.size(), 8);
                if (!ids || !vecs) return false;
                uint32_t cnt = 0u;
                for (size_t a = 0; a < attrs.size(); ++a) {
                    const uint32_t okey = (static_cast<uint32_t>(r) << 16) | static_cast<uint32_t>(a);
                    auto oit = snapshot->overlay_edge_attrs.find(okey);
                    const bool is_ov = (oit != snapshot->overlay_edge_attrs.end());
                    const uint8_t bt = static_cast<uint8_t>(attrs[a].type_code & 0x7Fu);
                    const bool is_decodable = (bt >= 1u && bt <= 4u) || (bt >= 6u && bt <= 9u) ||
                                              bt == 11u || bt == 0x0Fu ||
                                              (bt >= 0x11u && bt <= 0x15u);
                    VmVector* v = is_ov
                                      ? build_overlay_attr_vec(oit->second, arena)
                                      : decode_imps_attr_to_vec(raw, fsz, attrs[a], rd.edge_count, arena);
                    if (!v && (is_ov || is_decodable)) return false;
                    if (v) {
                        ids[cnt] = static_cast<uint32_t>(a);
                        vecs[cnt] = v;
                        ++cnt;
                    }
                }
                rels[r].edge_attr_ids = ids;
                rels[r].edge_attrs = vecs;
                rels[r].edge_attr_count = cnt;
            }
        }
        view.relations = rels;
        view.relation_count = static_cast<uint32_t>(nr);
    }

    // Domain node attributes
    size_t total_na = 0;
    for (size_t d = 0; d < snapshot->domain_attributes.size(); ++d) {
        total_na += snapshot->domain_attributes[d].size();
    }
    if (total_na > 0 && (raw != nullptr || !snapshot->overlay_domain_attrs.empty())) {
        VmDomAttrEntry* entries = arena.alloc_array<VmDomAttrEntry>(total_na, alignof(VmDomAttrEntry));
        if (!entries) return false;
        uint32_t cnt = 0u;
        for (size_t d = 0; d < snapshot->domain_attributes.size() && d < snapshot->domains.size(); ++d) {
            const auto& attrs = snapshot->domain_attributes[d];
            const uint16_t did = snapshot->domains[d].domain_id;
            const uint64_t n_nodes = snapshot->domains[d].node_count;
            for (size_t a = 0; a < attrs.size(); ++a) {
                const uint32_t okey = (static_cast<uint32_t>(d) << 16) | static_cast<uint32_t>(a);
                auto oit = snapshot->overlay_domain_attrs.find(okey);
                const bool is_ov = (oit != snapshot->overlay_domain_attrs.end());
                const uint8_t bt = static_cast<uint8_t>(attrs[a].type_code & 0x7Fu);
                const bool is_decodable = (bt >= 1u && bt <= 4u) || (bt >= 6u && bt <= 9u) ||
                                          bt == 11u || bt == 0x0Fu ||
                                          (bt >= 0x11u && bt <= 0x15u);
                VmVector* v = is_ov
                                  ? build_overlay_attr_vec(oit->second, arena)
                                  : decode_imps_attr_to_vec(raw, fsz, attrs[a], n_nodes, arena);
                if (!v && (is_ov || is_decodable)) return false;
                if (v) {
                    entries[cnt++] = {did, static_cast<uint16_t>(a), v};
                }
            }
        }
        view.node_attrs = entries;
        view.node_attr_count = cnt;
    }

    // Zero-copy domain key catalogs (backed directly by mmap'd string attribute columns)
    size_t kc_cap = 0u;
    for (size_t d = 0; d < snapshot->domains.size(); ++d) {
        if (snapshot->domains[d].key_attr_index != 0xFFFFu) ++kc_cap;
    }
    if (kc_cap > 0u) {
        VmKeyCatalog* kcs = arena.alloc_array<VmKeyCatalog>(kc_cap, alignof(VmKeyCatalog));
        if (!kcs) return false;
        uint32_t kcnt = 0u;
        for (size_t d = 0; d < snapshot->domains.size(); ++d) {
            const uint16_t kai = snapshot->domains[d].key_attr_index;
            if (kai == 0xFFFFu) continue;
            const uint16_t did = snapshot->domains[d].domain_id;
            const VmVector* kv = nullptr;
            for (uint32_t i = 0; i < view.node_attr_count; ++i) {
                if (view.node_attrs[i].dom_id == did && view.node_attrs[i].attr_id == kai) {
                    kv = view.node_attrs[i].vec;
                    break;
                }
            }
            if (kv && kv->elem_tag == kVecTagStr && kv->has_str_backing()) {
                kcs[kcnt++] = VmKeyCatalog{did, kv->str_data, kv->length, kv};
            }
        }
        view.key_catalogs = (kcnt > 0u) ? kcs : nullptr;
        view.key_catalog_count = kcnt;
    }

    // Secondary indexes
    if (!snapshot->indexes.empty()) {
        VmIndexEntry* idx = arena.alloc_array<VmIndexEntry>(snapshot->indexes.size(), alignof(VmIndexEntry));
        if (!idx) return false;
        uint32_t cnt = 0u;
        for (const auto& ie : snapshot->indexes) {
            if (ie.relation_id == 0xFFFFu) {
                const uint8_t* ptr = nullptr;
                uint64_t dbytes = 0u;
                if (raw != nullptr && ie.data_offset > 0u && ie.data_bytes > 0u &&
                    ie.data_offset <= fsz && ie.data_bytes <= fsz - ie.data_offset) {
                    ptr = raw + ie.data_offset;
                    dbytes = ie.data_bytes;
                }
                idx[cnt++] = {ie.domain_id, ie.attribute_index, VmStrSlice{},
                              ie.index_type, ptr, dbytes, ie.payload_feature_mask};
            }
        }
        view.indexes = idx;
        view.index_count = cnt;
    }
    return true;
}

bool decode_impb_const_pool(const uint8_t* ptr,
                            size_t len,
                            impulse_vm_workspace_t& ws) noexcept {
    if (len == 0u) return true;
    if (!ptr || len < 8u) return false;
    uint32_t entry_count = 0u;
    uint32_t reserved = 0u;
    std::memcpy(&entry_count, ptr, 4u);
    std::memcpy(&reserved, ptr + 4u, 4u);
    if (reserved != 0u || entry_count > kMaxConstPool) return false;

    size_t off = 8u;
    for (uint32_t i = 0; i < entry_count; ++i) {
        if (off + 16u > len) return false;
        uint32_t id = 0u;
        uint8_t kind = 0u;
        uint8_t elem_tag = 0u;
        uint16_t flags = 0u;
        uint32_t count = 0u;
        uint32_t extra = 0u;
        std::memcpy(&id, ptr + off, 4u);
        kind = ptr[off + 4u];
        elem_tag = ptr[off + 5u];
        std::memcpy(&flags, ptr + off + 6u, 2u);
        std::memcpy(&count, ptr + off + 8u, 4u);
        std::memcpy(&extra, ptr + off + 12u, 4u);
        off += 16u;

        VmConstPoolEntry& ent = ws.const_pool[ws.const_pool_count];
        ent = VmConstPoolEntry{};
        ent.id = id;

        if (kind == static_cast<uint8_t>(ConstPoolKind::Str)) {
            if (off + count > len) return false;
            char* sbuf = (count > 0u) ? ws.arena.alloc_array<char>(count, 1) : nullptr;
            if (count > 0u && !sbuf) return false;
            if (count > 0u) std::memcpy(sbuf, ptr + off, count);
            ent.kind = ConstPoolKind::Str;
            ent.str = {sbuf, count, 1u};
            off = (off + count + 7u) & ~size_t(7u);
        } else if (kind == static_cast<uint8_t>(ConstPoolKind::Frontier)) {
            size_t nbytes = static_cast<size_t>(count) * sizeof(uint64_t);
            if (off + nbytes > len) return false;
            uint64_t* ids = (count > 0u) ? ws.arena.alloc_array<uint64_t>(count, 8) : nullptr;
            if (count > 0u && !ids) return false;
            if (nbytes > 0u) std::memcpy(ids, ptr + off, nbytes);
            ent.kind = ConstPoolKind::Frontier;
            ent.f_ids = ids;
            ent.f_len = count;
            off += nbytes;
        } else if (kind == static_cast<uint8_t>(ConstPoolKind::Vec)) {
            auto* vec = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
            if (!vec) return false;
            new (vec) VmVector();
            vec->elem_tag = elem_tag;
            vec->length = count;
            const size_t nwords = (count > 0u) ? ((static_cast<size_t>(count) + 63u) >> 6) : 0u;
            if ((flags & 1u) != 0u && nwords > 0u) {
                size_t vbytes = nwords * sizeof(uint64_t);
                if (off + vbytes > len) return false;
                uint64_t* vb = ws.arena.alloc_array<uint64_t>(nwords, 8);
                if (!vb) return false;
                std::memcpy(vb, ptr + off, vbytes);
                vec->valid_bits = vb;
                off += vbytes;
            }
            if (elem_tag == kVecTagI64 || elem_tag == kVecTagU64) {
                size_t dbytes = static_cast<size_t>(count) * sizeof(int64_t);
                if (off + dbytes > len) return false;
                int64_t* d = (count > 0u) ? ws.arena.alloc_array<int64_t>(count, 8) : nullptr;
                if (count > 0u && !d) return false;
                if (dbytes > 0u) std::memcpy(d, ptr + off, dbytes);
                vec->i64_data = d;
                off += dbytes;
            } else if (elem_tag == kVecTagF64) {
                size_t dbytes = static_cast<size_t>(count) * sizeof(double);
                if (off + dbytes > len) return false;
                double* d = (count > 0u) ? ws.arena.alloc_array<double>(count, 8) : nullptr;
                if (count > 0u && !d) return false;
                if (dbytes > 0u) std::memcpy(d, ptr + off, dbytes);
                vec->f64_data = d;
                off += dbytes;
            } else if (elem_tag == kVecTagBool3vl) {
                size_t dbytes = nwords * sizeof(uint64_t);
                if (off + dbytes > len) return false;
                uint64_t* d = (nwords > 0u) ? ws.arena.alloc_array<uint64_t>(nwords, 8) : nullptr;
                if (nwords > 0u && !d) return false;
                if (dbytes > 0u) std::memcpy(d, ptr + off, dbytes);
                vec->bool_data_bits = d;
                off += dbytes;
            } else if (elem_tag == kVecTagStr) {
                VmStrSlice* d = (count > 0u) ? ws.arena.alloc_array<VmStrSlice>(count, alignof(VmStrSlice)) : nullptr;
                if (count > 0u && !d) return false;
                for (uint32_t k = 0; k < count; ++k) {
                    if (off + 4u > len) return false;
                    uint32_t slen = 0u;
                    std::memcpy(&slen, ptr + off, 4u);
                    off += 4u;
                    const bool bit_valid = (!vec->valid_bits) ||
                        (((vec->valid_bits[k >> 6] >> (k & 63u)) & 1ULL) != 0ULL);
                    if (slen == 0xFFFFFFFFu) {
                        d[k] = {nullptr, 0u, 0u};
                    } else {
                        if (off + slen > len) return false;
                        if (!bit_valid) {
                            d[k] = {nullptr, 0u, 0u};
                            off += slen;
                        } else {
                            char* sbuf = (slen > 0u) ? static_cast<char*>(ws.arena.alloc(slen, 1)) : nullptr;
                            if (slen > 0u && !sbuf) return false;
                            if (slen > 0u) std::memcpy(sbuf, ptr + off, slen);
                            d[k] = {sbuf, slen, 1u};
                            off += slen;
                        }
                    }
                }
                vec->str_data = d;
                off = (off + 7u) & ~size_t(7u);
            } else {
                return false;
            }
            ent.kind = ConstPoolKind::Vec;
            ent.vec = vec;
        } else {
            return false;
        }
        ws.const_pool_count += 1u;
    }
    return off <= len;
}

impulse_vm_status_t bind_c_abi_params(const impulse_vm_params_t* params,
                                      const VmSnapshotView* snap,
                                      impulse_vm_workspace_t& ws) noexcept {
    if (!params || !params->bindings || params->binding_count == 0u) return IMPULSE_VM_OK;
    if (params->binding_count > kMaxParams) return IMPULSE_VM_ERR_INVALID_OPERAND;
    for (uint32_t i = 0; i < params->binding_count; ++i) {
        const auto& b = params->bindings[i];
        VmParamEntry& e = ws.params[ws.param_count];
        e = VmParamEntry{};
        e.id = b.param_id;
        const bool domain_bound    = (b.flags & IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND) != 0u;
        const bool relation_bound  = (b.flags & IMPULSE_VM_PARAM_FLAG_RELATION_BOUND) != 0u;
        const bool strict_align_64 = (b.flags & IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64) != 0u;
        const bool borrow_zc       = (b.flags & IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY) != 0u;
        const bool nan_as_null     = (b.flags & IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL) != 0u;
        const bool nan_reject      = (b.flags & IMPULSE_VM_PARAM_FLAG_NAN_REJECT) != 0u;
        if (nan_as_null && nan_reject) return IMPULSE_VM_ERR_INVALID_OPERAND;
        if (domain_bound && relation_bound) return IMPULSE_VM_ERR_INVALID_OPERAND;

        switch (b.kind) {
            case IMPULSE_VM_PARAM_SCALAR_NULL:
                e.kind = ParamKind::Scalar;
                e.scalar_type = 0u;
                e.scalar_valid = false;
                e.scalar_bits = 0ULL;
                break;
            case IMPULSE_VM_PARAM_SCALAR_I64:
                e.kind = ParamKind::Scalar;
                e.scalar_type = static_cast<uint8_t>(ScalarType::SCALAR_I64);
                e.scalar_valid = true;
                e.scalar_bits = b.scalar_bits;
                break;
            case IMPULSE_VM_PARAM_SCALAR_U64:
                e.kind = ParamKind::Scalar;
                e.scalar_type = static_cast<uint8_t>(ScalarType::SCALAR_U64);
                e.scalar_valid = true;
                e.scalar_bits = b.scalar_bits;
                break;
            case IMPULSE_VM_PARAM_SCALAR_F64:
                e.kind = ParamKind::Scalar;
                e.scalar_type = static_cast<uint8_t>(ScalarType::SCALAR_F64);
                e.scalar_valid = true;
                e.scalar_bits = b.scalar_bits;
                break;
            case IMPULSE_VM_PARAM_SCALAR_BOOL:
                e.kind = ParamKind::Scalar;
                e.scalar_type = static_cast<uint8_t>(ScalarType::SCALAR_BOOL_3VL);
                e.scalar_valid = true;
                e.scalar_bits = (b.scalar_bits != 0ULL) ? 1ULL : 0ULL;
                break;
            case IMPULSE_VM_PARAM_SCALAR_STR: {
                e.kind = ParamKind::Str;
                char* sbuf = (b.count > 0u) ? ws.arena.alloc_array<char>(b.count, 1) : nullptr;
                if (b.count > 0u && (!sbuf || !b.data_ptr)) return !b.data_ptr ? IMPULSE_VM_ERR_INVALID_OPERAND : IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                if (b.count > 0u) std::memcpy(sbuf, b.data_ptr, b.count);
                e.str = {sbuf, b.count, 1u};
                break;
            }
            case IMPULSE_VM_PARAM_FRONTIER_IDS: {
                e.kind = ParamKind::Frontier;
                e.dom_id = b.domain_id;
                uint64_t* ids = (b.count > 0u) ? ws.arena.alloc_array<uint64_t>(b.count, 8) : nullptr;
                if (b.count > 0u && (!ids || !b.data_ptr)) return !b.data_ptr ? IMPULSE_VM_ERR_INVALID_OPERAND : IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                if (b.count > 0u) std::memcpy(ids, b.data_ptr, static_cast<size_t>(b.count) * sizeof(uint64_t));
                e.f_ids = ids;
                e.f_len = b.count;
                break;
            }
            case IMPULSE_VM_PARAM_FRONTIER_BITSET: {
                if (domain_bound || snap != nullptr) {
                    uint64_t dom_card = 0;
                    impulse_vm_status_t dst = vm_lookup_domain_card(snap, b.domain_id, &dom_card);
                    if (dst != IMPULSE_VM_OK) return dst;
                    if (static_cast<uint64_t>(b.count) != dom_card) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                }
                const uint32_t nw = (b.count > 0u) ? static_cast<uint32_t>((static_cast<size_t>(b.count) + 63u) >> 6) : 0u;
                if (nw > 0u && !b.data_ptr) return IMPULSE_VM_ERR_INVALID_OPERAND;
                const auto* src_bytes = static_cast<const uint8_t*>(b.data_ptr);
                if (nw > 0u && (b.count & 63u) != 0u) {
                    uint64_t last_word = 0ULL;
                    std::memcpy(&last_word, src_bytes + static_cast<size_t>(nw - 1u) * sizeof(uint64_t), sizeof(uint64_t));
                    const uint64_t tail_mask = ~((1ULL << (b.count & 63u)) - 1ULL);
                    if ((last_word & tail_mask) != 0ULL) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                }
                e.kind = ParamKind::FrontierBitset;
                e.dom_id = b.domain_id;
                e.f_len = b.count;
                if (borrow_zc && (nw == 0u || (reinterpret_cast<uintptr_t>(b.data_ptr) & 7u) == 0u)) {
                    e.f_ids = const_cast<uint64_t*>(static_cast<const uint64_t*>(b.data_ptr));
                    e.scalar_valid = true;
                } else {
                    uint64_t* words = (nw > 0u) ? ws.arena.alloc_array<uint64_t>(nw, 64) : nullptr;
                    if (nw > 0u && !words) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                    if (nw > 0u) std::memcpy(words, src_bytes, static_cast<size_t>(nw) * sizeof(uint64_t));
                    e.f_ids = words;
                    e.scalar_valid = false;
                }
                break;
            }
            case IMPULSE_VM_PARAM_VEC_I64:
            case IMPULSE_VM_PARAM_VEC_U64:
            case IMPULSE_VM_PARAM_VEC_F64:
            case IMPULSE_VM_PARAM_VEC_F32: {
                if (domain_bound) {
                    uint64_t dom_card = 0;
                    impulse_vm_status_t dst = vm_lookup_domain_card(snap, b.domain_id, &dom_card);
                    if (dst != IMPULSE_VM_OK) return dst;
                    if (static_cast<uint64_t>(b.count) != dom_card) return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
                } else if (relation_bound) {
                    if (!snap) return IMPULSE_VM_ERR_NULL_SNAPSHOT;
                    if (b.domain_id >= snap->relation_count) return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
                    const uint64_t edge_cnt = snap->relations[b.domain_id].col_tgt_len;
                    if (static_cast<uint64_t>(b.count) != edge_cnt) return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
                }
                if (b.count > 0u && !b.data_ptr) return IMPULSE_VM_ERR_INVALID_OPERAND;
                // Explicit alignment contract for BORROW_ZERO_COPY / STRICT_ALIGN_64
                if (b.count > 0u && (borrow_zc || strict_align_64)) {
                    const size_t elem_align = (b.kind == IMPULSE_VM_PARAM_VEC_F32) ? 4u : 8u;
                    const size_t req_align = strict_align_64 ? 64u : elem_align;
                    if ((reinterpret_cast<uintptr_t>(b.data_ptr) & (req_align - 1u)) != 0u) {
                        return IMPULSE_VM_ERR_ALIGNMENT;
                    }
                    if (b.valid_bits && ((reinterpret_cast<uintptr_t>(b.valid_bits) & 7u) != 0u)) {
                        return IMPULSE_VM_ERR_ALIGNMENT;
                    }
                }
                auto* vec = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
                if (!vec) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                new (vec) VmVector();
                vec->length = b.count;
                bool valid_bits_owned_in_arena = false;
                if (b.valid_bits && b.count > 0u) {
                    size_t nw = (static_cast<size_t>(b.count) + 63u) >> 6;
                    if (borrow_zc && ((reinterpret_cast<uintptr_t>(b.valid_bits) & 7u) == 0u)) {
                        vec->valid_bits = const_cast<uint64_t*>(b.valid_bits);
                    } else {
                        uint64_t* vb = ws.arena.alloc_array<uint64_t>(nw, 8);
                        if (!vb) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        std::memcpy(vb, b.valid_bits, nw * sizeof(uint64_t));
                        vec->valid_bits = vb;
                        valid_bits_owned_in_arena = true;
                    }
                    vec->nullable = true;
                }
                if (b.kind == IMPULSE_VM_PARAM_VEC_F32) {
                    // Option B: mmap-friendly read-only float* (zero-copy, widens on read)
                    vec->elem_tag = kVecTagF64;
                    const auto* src_bytes = static_cast<const uint8_t*>(b.data_ptr);
                    if (nan_reject && b.count > 0u) {
                        for (uint32_t k = 0; k < b.count; ++k) {
                            float fk = 0.0f;
                            std::memcpy(&fk, src_bytes + static_cast<size_t>(k) * sizeof(float), sizeof(float));
                            if (std::isnan(fk)) return IMPULSE_VM_ERR_INVALID_OPERAND;
                        }
                    }
                    const bool aligned4 = (b.count == 0u) || ((reinterpret_cast<uintptr_t>(b.data_ptr) & 3u) == 0u);
                    if (aligned4) {
                        vec->f32_ro_data = (b.count > 0u) ? static_cast<const float*>(b.data_ptr) : nullptr;
                        vec->f32_nan_as_null = !nan_reject;
                        if (vec->f32_nan_as_null) vec->nullable = true;
                    } else {
                        float* fbuf = ws.arena.alloc_array<float>(b.count, 64);
                        if (!fbuf) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        std::memcpy(fbuf, src_bytes, static_cast<size_t>(b.count) * sizeof(float));
                        vec->f32_ro_data = fbuf;
                        vec->f32_nan_as_null = !nan_reject;
                        if (vec->f32_nan_as_null) vec->nullable = true;
                    }
                } else if (b.kind == IMPULSE_VM_PARAM_VEC_F64) {
                    vec->elem_tag = kVecTagF64;
                    const auto* src_bytes = static_cast<const uint8_t*>(b.data_ptr);
                    bool any_nan = false;
                    if ((nan_reject || nan_as_null) && b.count > 0u) {
                        for (uint32_t k = 0; k < b.count; ++k) {
                            double dk = 0.0;
                            std::memcpy(&dk, src_bytes + static_cast<size_t>(k) * sizeof(double), sizeof(double));
                            if (std::isnan(dk)) {
                                if (nan_reject) return IMPULSE_VM_ERR_INVALID_OPERAND;
                                any_nan = true;
                                break;
                            }
                        }
                    }
                    const bool aligned8 = (b.count == 0u) || ((reinterpret_cast<uintptr_t>(b.data_ptr) & 7u) == 0u);
                    if (borrow_zc && aligned8 && !any_nan) {
                        vec->f64_data = (b.count > 0u) ? const_cast<double*>(static_cast<const double*>(b.data_ptr)) : nullptr;
                    } else {
                        double* d = (b.count > 0u) ? ws.arena.alloc_array<double>(b.count, 8) : nullptr;
                        if (b.count > 0u && !d) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        if (b.count > 0u) std::memcpy(d, src_bytes, static_cast<size_t>(b.count) * sizeof(double));
                        if (any_nan && nan_as_null) {
                            size_t nw = (static_cast<size_t>(b.count) + 63u) >> 6;
                            uint64_t* vb = nullptr;
                            if (valid_bits_owned_in_arena && vec->valid_bits != nullptr) {
                                vb = vec->valid_bits;
                            } else {
                                vb = ws.arena.alloc_array<uint64_t>(nw, 8);
                                if (!vb) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                                if (vec->valid_bits) {
                                    std::memcpy(vb, vec->valid_bits, nw * sizeof(uint64_t));
                                } else {
                                    std::memset(vb, 0xFF, nw * sizeof(uint64_t));
                                    if ((b.count & 63u) != 0u) vb[nw - 1u] = (1ULL << (b.count & 63u)) - 1ULL;
                                }
                            }
                            for (uint32_t k = 0; k < b.count; ++k) {
                                if (std::isnan(d[k])) {
                                    vb[k >> 6] &= ~(1ULL << (k & 63u));
                                    d[k] = 0.0;
                                }
                            }
                            vec->valid_bits = vb;
                            vec->nullable = true;
                        }
                        vec->f64_data = d;
                    }
                } else {
                    vec->elem_tag = (b.kind == IMPULSE_VM_PARAM_VEC_U64) ? kVecTagU64 : kVecTagI64;
                    const bool aligned8 = (b.count == 0u) || ((reinterpret_cast<uintptr_t>(b.data_ptr) & 7u) == 0u);
                    if (borrow_zc && aligned8) {
                        vec->i64_data = (b.count > 0u) ? const_cast<int64_t*>(static_cast<const int64_t*>(b.data_ptr)) : nullptr;
                    } else {
                        int64_t* d = (b.count > 0u) ? ws.arena.alloc_array<int64_t>(b.count, 8) : nullptr;
                        if (b.count > 0u && !d) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                        if (b.count > 0u) std::memcpy(d, b.data_ptr, static_cast<size_t>(b.count) * sizeof(int64_t));
                        vec->i64_data = d;
                    }
                }
                e.kind = ParamKind::Vec;
                e.vec = vec;
                break;
            }
            default:
                return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
        ws.param_count += 1u;
    }
    return IMPULSE_VM_OK;
}

impulse_vm_status_t serialize_outputs_to_result_buf(
    const impulse_vm_workspace_t& ws,
    void* result_buf,
    size_t result_cap,
    size_t* out_result_bytes
) noexcept {
    if (!result_buf) {
        if (out_result_bytes) *out_result_bytes = 0u;
        return IMPULSE_VM_OK;
    }
    // Header: [output_count:u32, reserved:u32] + per-slot [slot:u16, elem_tag:u8, flags:u8, length:u32] + payload
    size_t needed = 8u;
    for (uint32_t i = 0; i < ws.output_count; ++i) {
        const VmVector* v = ws.outputs[i].vec;
        needed += 8u;
        if (!v) continue;
        size_t nw = (v->length > 0u) ? ((static_cast<size_t>(v->length) + 63u) >> 6) : 0u;
        if ((v->valid_bits || v->valid_ro_bytes || v->f32_nan_as_null || v->f64_nan_as_null) && nw > 0u) needed += nw * 8u;
        if (v->elem_tag == kVecTagI64 || v->elem_tag == kVecTagU64 || v->elem_tag == kVecTagF64) {
            needed += static_cast<size_t>(v->length) * 8u;
        } else if (v->elem_tag == kVecTagBool3vl) {
            needed += nw * 8u;
        } else if (v->elem_tag == kVecTagStr && v->has_str_backing()) {
            for (uint32_t k = 0; k < v->length; ++k) {
                VmStrSlice sl = v->read_str_at(k);
                needed += 4u + (sl.valid ? sl.len : 0u);
            }
            needed = (needed + 7u) & ~size_t(7u);
        }
    }
    if (out_result_bytes) *out_result_bytes = needed;
    if (needed > result_cap) {
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }
    auto* dst = static_cast<uint8_t*>(result_buf);
    uint32_t oc = ws.output_count;
    uint32_t zero = 0u;
    std::memcpy(dst, &oc, 4u);
    std::memcpy(dst + 4u, &zero, 4u);
    size_t pos = 8u;
    for (uint32_t i = 0; i < ws.output_count; ++i) {
        const VmVector* v = ws.outputs[i].vec;
        uint16_t slot = ws.outputs[i].slot;
        uint8_t tag = v ? v->elem_tag : 0u;
        const bool has_vbits = (v && (v->valid_bits || v->valid_ro_bytes || v->f32_nan_as_null || v->f64_nan_as_null) && v->length > 0u);
        uint8_t fl = has_vbits ? 1u : 0u;
        uint32_t n = v ? v->length : 0u;
        std::memcpy(dst + pos, &slot, 2u);
        dst[pos + 2u] = tag;
        dst[pos + 3u] = fl;
        std::memcpy(dst + pos + 4u, &n, 4u);
        pos += 8u;
        if (!v) continue;
        size_t nw = (n > 0u) ? ((static_cast<size_t>(n) + 63u) >> 6) : 0u;
        if (fl != 0u && nw > 0u) {
            if (v->valid_bits && !v->f64_nan_as_null && !v->f32_nan_as_null) {
                std::memcpy(dst + pos, v->valid_bits, nw * 8u);
            } else {
                for (size_t w = 0u; w < nw; ++w) {
                    uint64_t word = 0ULL;
                    const uint32_t base = static_cast<uint32_t>(w << 6);
                    const uint32_t end = (base + 64u < n) ? (base + 64u) : n;
                    for (uint32_t k = base; k < end; ++k) {
                        if (v->is_valid_at(k)) word |= (1ULL << (k & 63u));
                    }
                    std::memcpy(dst + pos + w * 8u, &word, 8u);
                }
            }
            pos += nw * 8u;
        }
        if ((tag == kVecTagI64 || tag == kVecTagU64) && n > 0u && v->has_i64_backing()) {
            if (v->i64_data) {
                std::memcpy(dst + pos, v->i64_data, static_cast<size_t>(n) * 8u);
            } else {
                for (uint32_t k = 0; k < n; ++k) {
                    int64_t iv = v->read_i64_at(k);
                    std::memcpy(dst + pos + static_cast<size_t>(k) * 8u, &iv, 8u);
                }
            }
            pos += static_cast<size_t>(n) * 8u;
        } else if (tag == kVecTagF64 && n > 0u && v->has_f64_backing()) {
            if (v->f64_data && !v->f64_nan_as_null) {
                std::memcpy(dst + pos, v->f64_data, static_cast<size_t>(n) * 8u);
            } else {
                for (uint32_t k = 0; k < n; ++k) {
                    double d = v->read_f64_at(k);
                    std::memcpy(dst + pos + static_cast<size_t>(k) * 8u, &d, 8u);
                }
            }
            pos += static_cast<size_t>(n) * 8u;
        } else if (tag == kVecTagBool3vl && nw > 0u && v->has_bool_backing()) {
            if (v->bool_data_bits) {
                std::memcpy(dst + pos, v->bool_data_bits, nw * 8u);
            } else {
                for (size_t w = 0u; w < nw; ++w) {
                    uint64_t word = 0ULL;
                    const uint32_t base = static_cast<uint32_t>(w << 6);
                    const uint32_t end = (base + 64u < n) ? (base + 64u) : n;
                    for (uint32_t k = base; k < end; ++k) {
                        if (v->bool_data_at(k)) word |= (1ULL << (k & 63u));
                    }
                    std::memcpy(dst + pos + w * 8u, &word, 8u);
                }
            }
            pos += nw * 8u;
        } else if (tag == kVecTagStr && v->has_str_backing()) {
            for (uint32_t k = 0; k < n; ++k) {
                VmStrSlice sv = v->read_str_at(k);
                uint32_t sl = sv.valid ? sv.len : 0xFFFFFFFFu;
                std::memcpy(dst + pos, &sl, 4u);
                pos += 4u;
                if (sv.valid && sv.len > 0u) {
                    std::memcpy(dst + pos, sv.ptr, sv.len);
                    pos += sv.len;
                }
            }
            while ((pos & 7u) != 0u) dst[pos++] = 0u;
        }
    }
    return IMPULSE_VM_OK;
}

struct VmCachedSnapshotView {
    uint8_t* buf = nullptr;
    size_t cap = 0;
    VmArena arena{};
    VmSnapshotView view{};
    ~VmCachedSnapshotView() {
#ifdef _WIN32
        _aligned_free(buf);
#else
        std::free(buf);
#endif
    }
};

void destroy_cached_snapshot_view(void* p) {
    delete static_cast<VmCachedSnapshotView*>(p);
}

} // namespace

extern "C" IMPULSE_API impulse_vm_status_t impulse_vm_prepare_snapshot(
    const impulse_snapshot_t* snapshot
) {
    using namespace impulse::vm;
    if (!snapshot) {
        impulse_set_last_error("impulse_vm_prepare_snapshot: snapshot must not be NULL");
        return IMPULSE_VM_ERR_NULL_SNAPSHOT;
    }
    if (snapshot->vm_cached_view.load(std::memory_order_acquire) != nullptr) {
        impulse_clear_last_error_fast();
        return IMPULSE_VM_OK;
    }

    std::lock_guard<std::mutex> lock(snapshot->vm_view_mutex);
    if (snapshot->vm_cached_view.load(std::memory_order_acquire) != nullptr) return IMPULSE_VM_OK;

    // Compute exact O(domains + relations + attrs) metadata size (zero-copy .imps attribute views)
    auto safe_add = [](size_t& acc, size_t add) noexcept -> bool {
        if (add > (std::numeric_limits<size_t>::max)() - acc) return false;
        acc += add;
        return true;
    };
    auto add_attr_bytes = [&](size_t& acc, const impulse_attribute_descriptor_t& /*desc*/, uint64_t row_count) noexcept -> bool {
        if (row_count > static_cast<uint64_t>(UINT32_MAX)) return false;
        return safe_add(acc, sizeof(VmVector) + 64u);
    };

    size_t nd = snapshot->domains.size();
    for (size_t i = 0; i < snapshot->domains.size(); ++i) {
        if (snapshot->domains[i].domain_id + 1u > nd) nd = snapshot->domains[i].domain_id + 1u;
    }
    for (size_t r = 0; r < snapshot->relations.size(); ++r) {
        const auto& rd = snapshot->relations[r];
        if (rd.src_domain_id + 1u > nd) nd = rd.src_domain_id + 1u;
        if (rd.tgt_domain_id + 1u > nd) nd = rd.tgt_domain_id + 1u;
    }
    size_t cap = 4096u;
    if (!safe_add(cap, nd * (sizeof(uint64_t) + sizeof(uint8_t)) + 256u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    const size_t nr = snapshot->relations.size();
    if (!safe_add(cap, nr * sizeof(VmRelView) + 256u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    for (size_t r = 0; r < nr; ++r) {
        if (r < snapshot->relation_attributes.size() && !snapshot->relation_attributes[r].empty()) {
            const auto& attrs = snapshot->relation_attributes[r];
            if (!safe_add(cap, attrs.size() * (sizeof(uint32_t) + sizeof(VmVector*)) + 256u)) {
                return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            }
            for (size_t a = 0; a < attrs.size(); ++a) {
                if (!add_attr_bytes(cap, attrs[a], snapshot->relations[r].edge_count)) {
                    return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                }
            }
        }
    }
    size_t total_na = 0u;
    for (size_t d = 0; d < snapshot->domain_attributes.size() && d < snapshot->domains.size(); ++d) {
        const auto& attrs = snapshot->domain_attributes[d];
        total_na += attrs.size();
        for (size_t a = 0; a < attrs.size(); ++a) {
            if (!add_attr_bytes(cap, attrs[a], snapshot->domains[d].node_count)) {
                return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            }
        }
    }
    if (!safe_add(cap, total_na * sizeof(VmDomAttrEntry) + 256u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    if (!safe_add(cap, snapshot->domains.size() * sizeof(VmKeyCatalog) + 256u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    if (!safe_add(cap, snapshot->indexes.size() * sizeof(VmIndexEntry) + 256u)) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    cap = (cap + 127u) & ~static_cast<size_t>(127u);
    void* raw = nullptr;
#ifdef _WIN32
    raw = _aligned_malloc(cap, 128);
    if (!raw) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
#else
    if (posix_memalign(&raw, 128, cap) != 0 || !raw) {
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }
#endif
    auto* cached = new VmCachedSnapshotView();
    cached->buf = static_cast<uint8_t*>(raw);
    cached->cap = cap;
    cached->arena.base = cached->buf;
    cached->arena.cap = cap;
    cached->arena.pos = 0u;
    cached->arena.mark = 0u;
    if (!build_snapshot_view_from_imps(snapshot, cached->arena, cached->view)) {
        delete cached;
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }
    snapshot->vm_cached_view_dtor = &destroy_cached_snapshot_view;
    snapshot->vm_cached_view.store(cached, std::memory_order_release);
    return IMPULSE_VM_OK;
}

namespace impulse::vm {

const VmSnapshotView* vm_get_cached_snapshot_view(const impulse_snapshot_t* snapshot) noexcept {
    if (!snapshot) return nullptr;
    const void* cached_ptr = snapshot->vm_cached_view.load(std::memory_order_acquire);
    return cached_ptr ? &static_cast<const VmCachedSnapshotView*>(cached_ptr)->view : nullptr;
}

impulse_vm_status_t execute_impb_internal(
    const void* impb_bytes,
    size_t impb_len,
    const impulse_snapshot_t* snapshot,
    const impulse_vm_params_t* params,
    impulse_vm_workspace_t* scratch_ws,
    void* result_buf,
    size_t result_cap,
    size_t* out_result_bytes,
    bool already_validated
) noexcept {
    if (!impb_bytes || !scratch_ws || scratch_ws->magic != kWorkspaceMagic) {
        impulse_set_last_error("impulse_vm_execute: impb_bytes and initialized scratch_ws are required");
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if (result_buf != nullptr && (reinterpret_cast<uintptr_t>(result_buf) & 63u) != 0u) {
        impulse_set_last_error("impulse_vm_execute: result_buf must be 64-byte aligned");
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    if (out_result_bytes) {
        *out_result_bytes = 0u;
    }
    (void)result_cap;

    // Acquire non-reentrancy CAS guard BEFORE mutating any workspace state!
    uint32_t expected = 0u;
    if (!scratch_ws->in_use.compare_exchange_strong(expected, 1u, std::memory_order_acquire)) {
        impulse_set_last_error("impulse_vm_execute: workspace is already in use by another concurrent call");
        return IMPULSE_VM_ERR_INVALID_OPERAND;
    }
    struct InUseGuard {
        std::atomic<uint32_t>& flag;
        ~InUseGuard() noexcept { flag.store(0u, std::memory_order_release); }
    } guard{scratch_ws->in_use};

    // Reset workspace arena watermark and position so validation and fresh execution always start from offset 0.
    scratch_ws->arena.mark = 0u;
    scratch_ws->arena.pos = 0u;
    scratch_ws->arena.peak = 0u;

    impulse_impb_header_t hdr{};
    if (!already_validated) {
        impulse_vm_validation_t vr = validate_impb_in_arena(impb_bytes, impb_len, &scratch_ws->arena);
        if (vr.status != IMPULSE_VM_OK) {
            scratch_ws->state.pc = vr.bad_pc;
            scratch_ws->status = vr.status;
            impulse_set_last_error(std::string("impulse_vm_execute: bytecode validation failed (") +
                                   impulse_vm_status_string(vr.status) + ") at PC=" +
                                   std::to_string(vr.bad_pc));
            return vr.status;
        }
        std::memcpy(&hdr, impb_bytes, sizeof(hdr));
    } else {
        if (impb_len < sizeof(hdr)) {
            scratch_ws->status = IMPULSE_VM_ERR_VALIDATION_FAILED;
            return IMPULSE_VM_ERR_VALIDATION_FAILED;
        }
        std::memcpy(&hdr, impb_bytes, sizeof(hdr));
        const size_t code_bytes = static_cast<size_t>(hdr.code_word_count) * sizeof(uint64_t);
        if (code_bytes > impb_len - sizeof(hdr) ||
            hdr.const_pool_bytes > impb_len - sizeof(hdr) - code_bytes) {
            scratch_ws->status = IMPULSE_VM_ERR_VALIDATION_FAILED;
            return IMPULSE_VM_ERR_VALIDATION_FAILED;
        }
    }

    if (hdr.required_domains > 0u) {
        if (!snapshot) {
            scratch_ws->status = IMPULSE_VM_ERR_NULL_SNAPSHOT;
            impulse_set_last_error("impulse_vm_execute: program requires snapshot domains but snapshot is NULL");
            return IMPULSE_VM_ERR_NULL_SNAPSHOT;
        }
        if (snapshot->domains.size() < hdr.required_domains) {
            scratch_ws->status = IMPULSE_VM_ERR_DOMAIN_MISMATCH;
            impulse_set_last_error("impulse_vm_execute: snapshot has " +
                                   std::to_string(snapshot->domains.size()) +
                                   " domains, program requires " +
                                   std::to_string(hdr.required_domains));
            return IMPULSE_VM_ERR_DOMAIN_MISMATCH;
        }
    }

    scratch_ws->reset_execution_state();
    scratch_ws->const_pool_count = 0u;
    scratch_ws->param_count = 0u;
    scratch_ws->max_call_depth = hdr.max_call_depth;
    if (params && params->geometry_override) {
        scratch_ws->geometry = *params->geometry_override;
    } else {
        scratch_ws->geometry = kGeomP0;
    }
    uint64_t gas = (params && params->gas_limit > 0ULL) ? params->gas_limit : UINT64_MAX;

    uint64_t* words = scratch_ws->arena.alloc_array<uint64_t>(hdr.code_word_count, 8);
    if (!words) {
        scratch_ws->status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        impulse_set_last_error("impulse_vm_execute: scratch workspace exhausted allocating code words");
        return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
    }
    std::memcpy(words,
                static_cast<const uint8_t*>(impb_bytes) + sizeof(hdr),
                static_cast<size_t>(hdr.code_word_count) * sizeof(uint64_t));

    if ((hdr.header_flags & 0x01u) != 0u && hdr.const_pool_bytes > 0u) {
        const uint8_t* cp_ptr = static_cast<const uint8_t*>(impb_bytes) +
                                sizeof(hdr) +
                                static_cast<size_t>(hdr.code_word_count) * sizeof(uint64_t);
        if (!decode_impb_const_pool(cp_ptr, hdr.const_pool_bytes, *scratch_ws)) {
            scratch_ws->status = IMPULSE_VM_ERR_VALIDATION_FAILED;
            impulse_set_last_error("impulse_vm_execute: failed to decode .impb constant pool");
            return IMPULSE_VM_ERR_VALIDATION_FAILED;
        }
    }

    VmSnapshotView view{};
    const VmSnapshotView* view_ptr = nullptr;
    if (snapshot != nullptr) {
        const void* cached_ptr = snapshot->vm_cached_view.load(std::memory_order_acquire);
        if (cached_ptr != nullptr) {
            view_ptr = &static_cast<const VmCachedSnapshotView*>(cached_ptr)->view;
        } else {
            if (!build_snapshot_view_from_imps(snapshot, scratch_ws->arena, view)) {
                scratch_ws->status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                impulse_set_last_error("impulse_vm_execute: scratch workspace exhausted building snapshot view");
                return IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            }
            view_ptr = &view;
        }
    }

    impulse_vm_status_t bind_st = bind_c_abi_params(params, view_ptr, *scratch_ws);
    if (bind_st != IMPULSE_VM_OK) {
        scratch_ws->status = bind_st;
        impulse_set_last_error(std::string("impulse_vm_execute: invalid host parameter binding (") +
                               impulse_vm_status_string(bind_st) + ")");
        return bind_st;
    }

    impulse_vm_status_t st = run_words_unlocked(words, hdr.code_word_count, view_ptr, *scratch_ws, gas, hdr.entry_pc, true);
    if (st == IMPULSE_VM_OK && result_buf != nullptr) {
        impulse_vm_status_t ser_st = serialize_outputs_to_result_buf(*scratch_ws, result_buf, result_cap, out_result_bytes);
        if (ser_st != IMPULSE_VM_OK) {
            scratch_ws->status = ser_st;
            impulse_set_last_error(std::string("impulse_vm_execute: output serialization failed: ") +
                                   impulse_vm_status_string(ser_st));
            return ser_st;
        }
    }
    if (st != IMPULSE_VM_OK) {
        impulse_set_last_error(std::string("impulse_vm_execute: VM trapped with ") +
                               impulse_vm_status_string(st) + " at PC=" +
                               std::to_string(scratch_ws->state.pc));
    } else {
        impulse_clear_last_error_fast();
    }
    return st;
}

} // namespace impulse::vm

extern "C" IMPULSE_API impulse_vm_status_t impulse_vm_execute(
    const void* impb_bytes,
    size_t impb_len,
    const impulse_snapshot_t* snapshot,
    const impulse_vm_params_t* params,
    impulse_vm_workspace_t* scratch_ws,
    void* result_buf,
    size_t result_cap,
    size_t* out_result_bytes
) {
    return impulse::vm::execute_impb_internal(
        impb_bytes, impb_len, snapshot, params, scratch_ws,
        result_buf, result_cap, out_result_bytes, /*already_validated=*/false);
}

extern "C" IMPULSE_API const impulse_vm_state_t* impulse_vm_get_state(
    const impulse_vm_workspace_t* ws
) {
    return ws ? &ws->state : nullptr;
}

extern "C" IMPULSE_API uint32_t impulse_vm_get_output_count(
    const impulse_vm_workspace_t* ws
) {
    return ws ? ws->output_count : 0u;
}

extern "C" IMPULSE_API size_t impulse_vm_workspace_peak_bytes(
    const impulse_vm_workspace_t* ws
) {
    if (!ws || !ws->arena.base) return 0u;
    const auto base_off = static_cast<size_t>(
        ws->arena.base - reinterpret_cast<const uint8_t*>(ws));
    return base_off + ws->arena.peak;
}

extern "C" IMPULSE_API int impulse_vm_get_output(
    const impulse_vm_workspace_t* ws,
    uint32_t index,
    impulse_vm_output_view_t* out
) {
    if (!ws || !out || index >= ws->output_count) return 0;
    const auto& slot = ws->outputs[index];
    const auto* v = slot.vec;
    out->slot = slot.slot;
    out->elem_tag = v ? v->elem_tag : 0u;
    out->reserved = 0u;
    out->length = v ? v->length : 0u;
    out->i64_data = v ? v->i64_data : nullptr;
    out->f64_data = v ? v->f64_data : nullptr;
    out->valid_bits = v ? v->valid_bits : nullptr;
    out->bool_data_bits = v ? v->bool_data_bits : nullptr;
    return 1;
}

// 64-byte-aligned detached result buffer format ('IMPA' v1):
// [0..63]   Header: magic:u32(0x494D5041), version:u32(1), output_count:u32, reserved:u32, pad[48]
// [64..]    Directory: output_count x 32-byte slot descriptors (padded up to 64B boundary)
//           { slot:u16, elem_tag:u8, flags:u8, length:u32, valid_offset:u64, data_offset:u64, reserved:u64 }
// [payload] Each non-empty valid_bits and data array starts at a 64-byte aligned offset.
static constexpr uint32_t kAlignedResultMagic = 0x494D5041u;

struct AlignedSlotDirEntry {
    uint16_t slot;
    uint8_t  elem_tag;
    uint8_t  flags;
    uint32_t length;
    uint64_t valid_offset;
    uint64_t data_offset;
    uint64_t reserved;
};
static_assert(sizeof(AlignedSlotDirEntry) == 32, "AlignedSlotDirEntry must be 32 bytes");

extern "C" IMPULSE_API impulse_vm_status_t impulse_vm_serialize_outputs_aligned(
    const impulse_vm_workspace_t* ws,
    void* out_buf,
    size_t out_cap,
    size_t* out_bytes
) {
    if (!ws) return IMPULSE_VM_ERR_INVALID_OPERAND;
    if (out_buf != nullptr && (reinterpret_cast<uintptr_t>(out_buf) & 63u) != 0u) {
        return IMPULSE_VM_ERR_ALIGNMENT;
    }
    auto align64 = [](size_t x) noexcept -> size_t { return (x + 63u) & ~size_t(63u); };

    const uint32_t oc = ws->output_count;
    size_t pos = align64(64u + static_cast<size_t>(oc) * sizeof(AlignedSlotDirEntry));

    auto has_aligned_validity = [](const VmVector* v) noexcept -> bool {
        return v && v->length > 0u &&
               (v->valid_bits != nullptr || v->valid_ro_bytes != nullptr ||
                v->f32_nan_as_null || v->f64_nan_as_null);
    };

    // Pass 1: compute total aligned size
    for (uint32_t i = 0; i < oc; ++i) {
        const VmVector* v = ws->outputs[i].vec;
        if (!v || v->length == 0u) continue;
        const size_t nw = (static_cast<size_t>(v->length) + 63u) >> 6;
        if (has_aligned_validity(v)) pos = align64(pos + nw * 8u);
        if (v->elem_tag == kVecTagI64 || v->elem_tag == kVecTagU64 || v->elem_tag == kVecTagF64) {
            pos = align64(pos + static_cast<size_t>(v->length) * 8u);
        } else if (v->elem_tag == kVecTagBool3vl) {
            pos = align64(pos + nw * 8u);
        } else {
            impulse_set_last_error("impulse_vm_serialize_outputs_aligned: unsupported vector element tag for aligned result buffer");
            return IMPULSE_VM_ERR_TYPE_MISMATCH;
        }
    }
    if (out_bytes) *out_bytes = pos;
    if (!out_buf) return IMPULSE_VM_OK;
    if (pos > out_cap) return IMPULSE_VM_ERR_BUFFER_OVERFLOW;

    auto* dst = static_cast<uint8_t*>(out_buf);
    std::memset(dst, 0, 64u);
    uint32_t magic = kAlignedResultMagic;
    uint32_t ver = 1u;
    std::memcpy(dst + 0u, &magic, 4u);
    std::memcpy(dst + 4u, &ver, 4u);
    std::memcpy(dst + 8u, &oc, 4u);

    size_t pay_pos = align64(64u + static_cast<size_t>(oc) * sizeof(AlignedSlotDirEntry));
    for (uint32_t i = 0; i < oc; ++i) {
        const VmVector* v = ws->outputs[i].vec;
        AlignedSlotDirEntry ent{};
        ent.slot = ws->outputs[i].slot;
        ent.elem_tag = v ? v->elem_tag : 0u;
        ent.length = v ? v->length : 0u;
        const bool has_val = has_aligned_validity(v);
        ent.flags = has_val ? 1u : 0u;
        if (v && v->length > 0u) {
            const size_t nw = (static_cast<size_t>(v->length) + 63u) >> 6;
            if (has_val) {
                ent.valid_offset = pay_pos;
                if (v->valid_bits && !v->valid_ro_bytes && !v->f32_nan_as_null && !v->f64_nan_as_null) {
                    std::memcpy(dst + pay_pos, v->valid_bits, nw * 8u);
                } else {
                    std::memset(dst + pay_pos, 0, nw * 8u);
                    auto* vw = reinterpret_cast<uint64_t*>(dst + pay_pos);
                    for (uint32_t k = 0; k < v->length; ++k) {
                        if (v->is_valid_at(k)) vw[k >> 6] |= (1ULL << (k & 63u));
                    }
                }
                pay_pos = align64(pay_pos + nw * 8u);
            }
            if (v->elem_tag == kVecTagI64 || v->elem_tag == kVecTagU64) {
                ent.data_offset = pay_pos;
                if (v->i64_data) {
                    std::memcpy(dst + pay_pos, v->i64_data, static_cast<size_t>(v->length) * 8u);
                } else if (v->int_ro_data) {
                    auto* out_i = reinterpret_cast<int64_t*>(dst + pay_pos);
                    for (uint32_t k = 0; k < v->length; ++k) out_i[k] = v->read_i64_at(k);
                } else {
                    std::memset(dst + pay_pos, 0, static_cast<size_t>(v->length) * 8u);
                }
                pay_pos = align64(pay_pos + static_cast<size_t>(v->length) * 8u);
            } else if (v->elem_tag == kVecTagF64) {
                ent.data_offset = pay_pos;
                if (v->f64_data && !v->f64_nan_as_null) {
                    std::memcpy(dst + pay_pos, v->f64_data, static_cast<size_t>(v->length) * 8u);
                } else if (v->has_f64_backing()) {
                    auto* out_d = reinterpret_cast<double*>(dst + pay_pos);
                    for (uint32_t k = 0; k < v->length; ++k) out_d[k] = v->read_f64_at(k);
                } else {
                    std::memset(dst + pay_pos, 0, static_cast<size_t>(v->length) * 8u);
                }
                pay_pos = align64(pay_pos + static_cast<size_t>(v->length) * 8u);
            } else if (v->elem_tag == kVecTagBool3vl) {
                ent.data_offset = pay_pos;
                if (v->bool_data_bits) {
                    std::memcpy(dst + pay_pos, v->bool_data_bits, nw * 8u);
                } else if (v->bool_ro_bytes) {
                    std::memset(dst + pay_pos, 0, nw * 8u);
                    auto* bw = reinterpret_cast<uint64_t*>(dst + pay_pos);
                    for (uint32_t k = 0; k < v->length; ++k) {
                        if (v->bool_data_at(k)) bw[k >> 6] |= (1ULL << (k & 63u));
                    }
                } else {
                    std::memset(dst + pay_pos, 0, nw * 8u);
                }
                pay_pos = align64(pay_pos + nw * 8u);
            }
        }
        std::memcpy(dst + 64u + static_cast<size_t>(i) * sizeof(AlignedSlotDirEntry), &ent, sizeof(ent));
    }
    return IMPULSE_VM_OK;
}

extern "C" IMPULSE_API int impulse_vm_result_buf_get_output(
    const void* aligned_buf,
    size_t buf_bytes,
    uint32_t index,
    impulse_vm_output_view_t* out
) {
    if (!aligned_buf || !out || buf_bytes < 64u) return 0;
    if ((reinterpret_cast<uintptr_t>(aligned_buf) & 7u) != 0u) return 0;
    const auto* src = static_cast<const uint8_t*>(aligned_buf);
    uint32_t magic = 0u, ver = 0u, oc = 0u;
    std::memcpy(&magic, src + 0u, 4u);
    std::memcpy(&ver, src + 4u, 4u);
    std::memcpy(&oc, src + 8u, 4u);
    if (magic != kAlignedResultMagic || ver != 1u || index >= oc) return 0;
    const size_t dir_off = 64u + static_cast<size_t>(index) * sizeof(AlignedSlotDirEntry);
    if (dir_off > buf_bytes || sizeof(AlignedSlotDirEntry) > buf_bytes - dir_off) return 0;

    AlignedSlotDirEntry ent{};
    std::memcpy(&ent, src + dir_off, sizeof(ent));
    std::memset(out, 0, sizeof(*out));
    out->slot = ent.slot;
    out->elem_tag = ent.elem_tag;
    out->length = ent.length;
    const size_t nw = (ent.length > 0u) ? ((static_cast<size_t>(ent.length) + 63u) >> 6) : 0u;
    if (ent.valid_offset != 0ULL) {
        const size_t valid_bytes = nw * 8u;
        if ((ent.valid_offset & 7ULL) != 0ULL || ent.valid_offset > buf_bytes ||
            valid_bytes > buf_bytes - static_cast<size_t>(ent.valid_offset)) {
            return 0;
        }
        out->valid_bits = reinterpret_cast<const uint64_t*>(src + ent.valid_offset);
    }
    if (ent.data_offset != 0ULL) {
        size_t data_bytes = 0u;
        if (ent.elem_tag == kVecTagI64 || ent.elem_tag == kVecTagU64 || ent.elem_tag == kVecTagF64) {
            data_bytes = static_cast<size_t>(ent.length) * 8u;
        } else if (ent.elem_tag == kVecTagBool3vl) {
            data_bytes = nw * 8u;
        } else {
            return 0;
        }
        if ((ent.data_offset & 7ULL) != 0ULL || ent.data_offset > buf_bytes ||
            data_bytes > buf_bytes - static_cast<size_t>(ent.data_offset)) {
            return 0;
        }
        if (ent.elem_tag == kVecTagI64 || ent.elem_tag == kVecTagU64) {
            out->i64_data = reinterpret_cast<const int64_t*>(src + ent.data_offset);
        } else if (ent.elem_tag == kVecTagF64) {
            out->f64_data = reinterpret_cast<const double*>(src + ent.data_offset);
        } else if (ent.elem_tag == kVecTagBool3vl) {
            out->bool_data_bits = reinterpret_cast<const uint64_t*>(src + ent.data_offset);
        }
    }
    return 1;
}

extern "C" IMPULSE_API int impulse_vm_get_output_str(
    const impulse_vm_workspace_t* ws,
    uint32_t index,
    uint32_t elem_idx,
    const char** out_ptr,
    uint32_t* out_len,
    int* out_valid
) {
    if (!ws || index >= ws->output_count) return 0;
    const auto* v = ws->outputs[index].vec;
    if (!v || v->elem_tag != impulse::vm::kVecTagStr || !v->has_str_backing() || elem_idx >= v->length) return 0;
    const auto s = v->read_str_at(elem_idx);
    if (out_ptr) *out_ptr = s.ptr;
    if (out_len) *out_len = s.len;
    if (out_valid) *out_valid = s.valid ? 1 : 0;
    return 1;
}

extern "C" IMPULSE_API void impulse_vm_reset_opcode_stats(
    impulse_vm_workspace_t* ws
) {
#ifdef IMPULSE_VM_OPCODE_PROFILE
    if (ws) ws->reset_opcode_stats();
#else
    (void)ws;
#endif
}

extern "C" IMPULSE_API int impulse_vm_get_opcode_stats(
    const impulse_vm_workspace_t* ws,
    impulse_vm_opcode_stat_t* out_128
) {
#ifdef IMPULSE_VM_OPCODE_PROFILE
    if (!ws || !out_128) return 0;
    std::memcpy(out_128, ws->op_stats, sizeof(ws->op_stats));
    return 1;
#else
    (void)ws;
    (void)out_128;
    return 0;
#endif
}
