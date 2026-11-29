/*
 * test_vm_validator_mcdc.cpp — Exhaustive MC/DC Test Suite for src/vm/vm_validator.cpp.
 * Exercises every compound guard in validate_word, check_jump_target,
 * writes_bank_inside_morsel, has_uninitialized_morsel_v_read, is_in_cfg_cycle,
 * validate_words_in_arena, and validate_impb_in_arena.
 */
#include "impulse_vm.h"
#include "vm/vm_internal.hpp"
#include "vm/vm_xxh3.hpp"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

using namespace impulse::vm;

static uint64_t mk_w(Opcode op, uint8_t sub = 0, uint8_t flg = 0,
                     uint8_t dst = 0, uint8_t s1 = 0, uint8_t s2 = 0,
                     uint8_t s3 = 0, uint32_t imm = 0) {
    return encode_word(op, flg, sub, dst, s1, s2, s3, imm);
}

static uint64_t mk_u16(Opcode op, uint8_t sub, uint8_t flg,
                       uint8_t dst, uint8_t s1, uint8_t s2, uint8_t s3,
                       uint16_t lo, uint16_t hi) {
    return encode_word(op, flg, sub, dst, s1, s2, s3,
                       static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16));
}

static std::vector<uint8_t> build_impb_raw(const std::vector<uint64_t>& words,
                                           uint32_t entry_pc = 0,
                                           uint8_t header_flags = 0,
                                           uint8_t max_call_depth = 0,
                                           uint16_t reserved = 0,
                                           uint32_t magic = kImpbMagic,
                                           uint16_t ver = kImpbVersion,
                                           uint32_t const_pool_bytes = 0,
                                           bool bad_hash = false) {
    size_t code_bytes = words.size() * sizeof(uint64_t);
    std::vector<uint8_t> buf(sizeof(impulse_impb_header_t) + code_bytes, 0u);
    if (!words.empty()) {
        std::memcpy(buf.data() + sizeof(impulse_impb_header_t), words.data(), code_bytes);
    }
    impulse_impb_header_t hdr{};
    hdr.magic = magic;
    hdr.isa_version = ver;
    hdr.header_flags = header_flags;
    hdr.max_call_depth = max_call_depth;
    hdr.code_word_count = static_cast<uint32_t>(words.size());
    hdr.const_pool_bytes = const_pool_bytes;
    hdr.entry_pc = entry_pc;
    hdr.required_domains = 1u;
    hdr.reserved = reserved;
    hdr.program_xxh3_64 = VmXxh3::hash64(buf.data() + sizeof(hdr), code_bytes);
    if (bad_hash) hdr.program_xxh3_64 ^= 1ULL;
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    return buf;
}

static impulse_vm_status_t val_words(const std::vector<uint64_t>& w) {
    return impulse_vm_validate_words(w.data(), w.size()).status;
}

static impulse_vm_status_t val_in_filter_morsel(const std::vector<uint64_t>& body) {
    std::vector<uint64_t> w;
    uint16_t end_off = static_cast<uint16_t>(body.size() + 1u);
    w.push_back(mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, end_off));
    for (uint64_t bw : body) w.push_back(bw);
    w.push_back(mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, end_off));
    w.push_back(mk_w(Opcode::OP_HALT));
    return val_words(w);
}

static void test_validate_word_mcdc() {
    std::cout << "[Validator MC/DC] Testing validate_word compound guards..." << std::endl;
    const uint64_t halt = mk_w(Opcode::OP_HALT);

    // Null / empty
    assert(impulse_vm_validate_words(nullptr, 1).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(impulse_vm_validate_words(&halt, 0).status == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // OP_LOAD_CONST: subop=7 (NULL), imm32==0 vs imm32!=0, ext==0 vs ext==1
    assert(val_words({mk_w(Opcode::OP_LOAD_CONST, 7, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_LOAD_CONST, 7, 0, 0, 0, 0, 0, 1), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);
    assert(val_words({mk_w(Opcode::OP_LOAD_CONST, 7, FLAG_EXTENDED, 0, 0, 0, 0, 0),
                      mk_w(Opcode::OP_EXTENSION_PAYLOAD, 0, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);

    // OP_VEC_DECIMAL_ALU (lines 121-127)
    // subop 3, 4, 15: mbz_ok = !mask
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 3, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 3, FLAG_MASKED_S3, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 4, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 4, FLAG_MASKED_S3, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 15, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 15, FLAG_MASKED_S3, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);
    // subop 7..14: mbz_ok = !scalar && (mask || s3 == 0)
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 7, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 7, FLAG_MASKED_S3, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 7, 0, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 7, FLAG_SCALAR_RHS, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);
    // else (subop 0): mbz_ok = mask || s3 == 0
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 0, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 0, FLAG_MASKED_S3, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 0, 0, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);

    // OP_LANE_WALK (line 133): (subop != 8 || s2 == 0) && (mask || s3 == 0)
    assert(val_words({mk_w(Opcode::OP_LANE_WALK, 0, 0, 0, 0, 1, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_LANE_WALK, 8, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_LANE_WALK, 8, 0, 0, 0, 1, 0, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);
    assert(val_words({mk_w(Opcode::OP_LANE_WALK, 0, FLAG_MASKED_S3, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_LANE_WALK, 0, 0, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);

    // default branch (line 141): !is_mask_s3_only(code) || mask || (s3 == 0)
    assert(val_words({mk_w(Opcode::OP_SET_OP, 0, 0, 0, 0, 0, 1, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_WALK, 0, 0, 1, 0, 0, 0, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_WALK, 0, FLAG_MASKED_S3, 1, 0, 0, 2, 0), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_w(Opcode::OP_WALK, 0, 0, 1, 0, 0, 2, 0), halt}) == IMPULSE_VM_ERR_INVALID_OPERAND);
}

static void test_morsel_writes_and_uninit_v_reads() {
    std::cout << "[Validator MC/DC] Testing morsel write-bank and uninitialized V-read guards..." << std::endl;

    // writes_bank_inside_morsel: OP_MOV subops 0, 3 (kWriteR -> fail), 1, 4 (kWriteF -> dst>=8 ok, dst<8 fail), 2 (kWriteV)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MOV, 0, 0, 8, 0, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MOV, 3, 0, 8, 0, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MOV, 1, 0, 8, 0, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MOV, 1, 0, 7, 0, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MOV, 4, 0, 8, 0, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MOV, 2, 0, 12, 8, 0, 0, 0)}) == IMPULSE_VM_OK);

    // OP_SWAP in morsel: F-bank (subop 1) and V-bank (subop 2) with dst<8 or s1<8
    assert(val_in_filter_morsel({mk_w(Opcode::OP_SWAP, 1, 0, 8, 9, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_SWAP, 1, 0, 7, 9, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_SWAP, 1, 0, 8, 7, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_SWAP, 2, 0, 8, 11, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_SWAP, 2, 0, 7, 8, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_SWAP, 2, 0, 8, 7, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // In OP_FILTER_MORSEL, M0(8) and M3(11) are initialized; M1(9), M2(10), M4..M7(12..15) are uninitialized.
    // OP_GATHER_NODE_ATTR (line 227): subop==0 && check_uninit(s1)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_GATHER_NODE_ATTR, 0, 0, 12, 8, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_GATHER_NODE_ATTR, 0, 0, 12, 9, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_GATHER_NODE_ATTR, 1, 0, 12, 9, 0, 0, 0)}) == IMPULSE_VM_OK);

    // OP_GATHER_VEC (line 229)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_GATHER_VEC, 0, 0, 12, 8, 8, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_GATHER_VEC, 0, 0, 12, 9, 8, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_GATHER_VEC, 0, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // OP_VEC_CMP (lines 231-233): subop=6 (between) with scalar=0/1 and s3=8/9
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_CMP, 6, 0, 12, 8, 8, 8, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_CMP, 6, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_CMP, 6, FLAG_SCALAR_RHS, 12, 8, 0, 9, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_CMP, 7, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);

    // OP_VEC_STR_PRED / OP_COALESCE (line 239)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_COALESCE, 0, 0, 12, 8, 8, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_COALESCE, 0, 0, 12, 9, 8, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_COALESCE, 0, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_COALESCE, 0, FLAG_SCALAR_RHS, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);

    // OP_VEC_MATH_EXP_LOG (line 243): subop 8/10 binary vs subop 0 unary
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_EXP_LOG, 8, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_EXP_LOG, 8, FLAG_SCALAR_RHS, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_EXP_LOG, 10, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_EXP_LOG, 0, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);

    // OP_VEC_MATH_TRIG_HYP (line 245): subop 6 binary
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_TRIG_HYP, 6, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_TRIG_HYP, 6, FLAG_SCALAR_RHS, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_TRIG_HYP, 0, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);

    // OP_VEC_MATH_ACT (line 247): subop 1 binary
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_ACT, 1, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_ACT, 1, FLAG_SCALAR_RHS, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_ACT, 0, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);

    // OP_VEC_INT_BITWISE (line 250): subop<=2, subop=3, subop 4..9, subop=10
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_INT_BITWISE, 0, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_INT_BITWISE, 3, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_INT_BITWISE, 4, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_INT_BITWISE, 4, FLAG_SCALAR_RHS, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_INT_BITWISE, 10, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);

    // OP_VEC_TERNARY (line 254): subop=0,2,4,6 vs 1, scalar=0/1
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_TERNARY, 0, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_TERNARY, 2, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_TERNARY, 4, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_TERNARY, 6, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_TERNARY, 1, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_TERNARY, 0, FLAG_SCALAR_RHS, 12, 8, 9, 8, 0)}) == IMPULSE_VM_OK);

    // OP_VEC_DECIMAL_ALU (lines 256-259)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 0, 0, 12, 8, 8, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 0, 0, 12, 9, 8, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 0, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 0, FLAG_SCALAR_RHS, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 15, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 7, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 4, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_DECIMAL_ALU, 4, 0, 12, 8, 8, 8, 0)}) == IMPULSE_VM_OK);

    // OP_VEC_BLEND (line 264)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_BLEND, 0, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_BLEND, 2, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_BLEND, 1, 0, 12, 8, 8, 9, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_BLEND, 0, FLAG_SCALAR_RHS, 12, 8, 9, 8, 0)}) == IMPULSE_VM_OK);

    // OP_VECTOR_RERANK (line 266) + BodyPairOnly (line 599)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VECTOR_RERANK, 4, 0, 12, 8, 8, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VECTOR_RERANK, 4, 0, 12, 9, 8, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VECTOR_RERANK, 4, 0, 12, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VECTOR_RERANK, 0, 0, 12, 9, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // OP_VEC_POINT (line 268) + BodyCastOnly (line 602)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_POINT, 2, 0, 12, 8, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_POINT, 2, 0, 12, 9, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_POINT, 0, 0, 12, 9, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // mask && s3 < 8 in morsel body (line 605)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_ARITH, 0, FLAG_MASKED_S3, 12, 8, 8, 11, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_VEC_MATH_ARITH, 0, FLAG_MASKED_S3, 12, 8, 8, 7, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // OP_MORSEL_COMMIT uninit reads (line 270-271) & CommitOnly guards (lines 568-573)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 0, 0, 1, 8, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 0, 0, 1, 9, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 8, 0, 1, 0, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 9, 0, 1, 9, 8, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 9, 0, 1, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 9, FLAG_SCALAR_RHS, 1, 8, 0, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 1, 0, 1, 8, 8, 0, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 1, 0, 1, 8, 9, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 1, FLAG_SCALAR_RHS, 1, 8, 0, 0, 0)}) == IMPULSE_VM_OK);
    // CommitOnly: dst>=8, s1<8 (subop!=8), s2<8 (!scalar), mask&&s3<8, aliases_outer_f (src & mask)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 0, 0, 8, 8, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 0, 0, 1, 7, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 1, 0, 1, 8, 7, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 0, FLAG_MASKED_S3, 1, 8, 0, 7, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 0, FLAG_MASKED_S3, 1, 8, 0, 8, 0)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_MORSEL_COMMIT, 0, 0, 0, 8, 0, 0, 0)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    // Aliases outer mask_f (s3=2 in WALK_MORSEL)
    {
        std::vector<uint64_t> w = {
            mk_u16(Opcode::OP_WALK_MORSEL, 0, FLAG_MASKED_S3, 0, 0, 0, 2, 0, 2),
            mk_w(Opcode::OP_MORSEL_COMMIT, 1, 0, 2, 8, 8, 0, 0),
            mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 2),
            mk_w(Opcode::OP_HALT),
        };
        assert(val_words(w) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    }
}

static void test_morsel_structure_and_jumps() {
    std::cout << "[Validator MC/DC] Testing morsel headers, FwdJumpOnly, and outer jump guards..." << std::endl;
    const uint64_t halt = mk_w(Opcode::OP_HALT);

    // Stray OP_MORSEL_END & OP_MORSEL_COMMIT outside morsel (line 468)
    assert(val_words({mk_w(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_words({mk_w(Opcode::OP_MORSEL_COMMIT, 0, 0, 1, 8, 0, 0, 0), halt}) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // Header errors (lines 474, 479): end_off<1, end_pc>=n, s1>=8, mask&&s3>=8, bad end opcode, bad end_off match
    assert(val_words({mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, 0), halt}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_words({mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, 9), halt}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_words({mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 8, 0, 0, 0, 1),
                      mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 1), halt}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_words({mk_u16(Opcode::OP_WALK_MORSEL, 0, FLAG_MASKED_S3, 0, 0, 0, 8, 0, 1),
                      mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 1), halt}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_words({mk_u16(Opcode::OP_WALK_MORSEL, 0, FLAG_MASKED_S3, 0, 0, 0, 2, 0, 1),
                      mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 1), halt}) == IMPULSE_VM_OK);
    assert(val_words({mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, 1),
                      mk_w(Opcode::OP_NOP), halt}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_words({mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, 1),
                      mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 2), halt}) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // FwdJumpOnly inside morsel (lines 546-555)
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 1u)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, static_cast<uint32_t>(-1))}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 2u)}) == IMPULSE_VM_ERR_VALIDATION_FAILED); // past m_end_pc
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JCC, 6, 0, 0, 0, 0, 0, 1u)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JCC, 5, 0, 0, 0, 0, 0, 1u)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JCC, 10, 0, 0, 0, 0, 0, 1u)}) == IMPULSE_VM_ERR_INVALID_OPCODE);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JCC, 8, 0, 0, 8, 0, 0, 1u)}) == IMPULSE_VM_OK);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JCC, 8, 0, 0, 7, 0, 0, 1u)}) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    assert(val_in_filter_morsel({mk_w(Opcode::OP_JCC, 9, 0, 0, 8, 0, 0, 1u)}) == IMPULSE_VM_OK);
    // Jump inside morsel way past end of program (st != OK in check_jump_target)
    assert(val_in_filter_morsel({
        mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 100u),
    }) == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // Outer jump into morsel interior (line 644) vs jumping past morsel
    {
        std::vector<uint64_t> w_bad = {
            mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 2u), // lands on OP_NOP inside morsel
            mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, 2),
            mk_w(Opcode::OP_NOP),
            mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 2),
            halt,
        };
        assert(val_words(w_bad) == IMPULSE_VM_ERR_VALIDATION_FAILED);

        std::vector<uint64_t> w_ok = {
            mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 4u), // lands on halt
            mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, 2),
            mk_w(Opcode::OP_NOP),
            mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 2),
            halt,
        };
        assert(val_words(w_ok) == IMPULSE_VM_OK);
    }
}

static void test_cfg_cycle_and_arena_oom() {
    std::cout << "[Validator MC/DC] Testing is_in_cfg_cycle DFS paths and arena OOM..." << std::endl;
    const uint64_t halt = mk_w(Opcode::OP_HALT);
    const uint64_t nop  = mk_w(Opcode::OP_NOP);
    const uint64_t samp = mk_w(Opcode::OP_SAMPLE_NEIGHBORS, 1, 0, 0, 0, 0, 0, 0);

    // 1. Diamond CFG with OP_JMP + OP_JCC (no cycle, hits !visited false on both JMP and JCC)
    {
        std::vector<uint64_t> w = {
            samp,                                        // pc=0
            mk_w(Opcode::OP_JCC, 0, 0, 0, 0, 0, 0, 2u),  // pc=1 -> pc=3 or pc=2
            mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 1u),  // pc=2 -> pc=3 (already visited or visits first)
            nop,                                         // pc=3
            mk_w(Opcode::OP_JCC, 0, 0, 0, 0, 0, 0, 2u),  // pc=4 -> pc=6 or pc=5
            nop,                                         // pc=5 -> pc=6
            halt,                                        // pc=6
        };
        assert(val_words(w) == IMPULSE_VM_OK);
    }

    // 2. Reverse diamond where JMP visits target after JCC already visited it
    {
        std::vector<uint64_t> w = {
            samp,                                        // pc=0
            mk_w(Opcode::OP_JCC, 0, 0, 0, 0, 0, 0, 3u),  // pc=1 -> pc=4 or pc=2
            nop,                                         // pc=2 -> pc=3
            mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 1u),  // pc=3 -> pc=4
            halt,                                        // pc=4
        };
        assert(val_words(w) == IMPULSE_VM_OK);
    }

    // 3. Cycle via OP_JMP back to samp
    {
        std::vector<uint64_t> w = {
            samp,                                                          // pc=0
            mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, static_cast<uint32_t>(-1)), // pc=1 -> pc=0
        };
        assert(val_words(w) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    }

    // 4. Cycle via OP_JCC where fallthrough next_pc == target_pc
    {
        std::vector<uint64_t> w = {
            mk_w(Opcode::OP_JCC, 0, 0, 0, 0, 0, 0, 3u),                     // pc=0 -> pc=3 or pc=1 (samp)
            samp,                                                           // pc=1
            mk_w(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, static_cast<uint32_t>(-2)), // pc=2 -> pc=0
            halt,                                                           // pc=3
        };
        assert(val_words(w) == IMPULSE_VM_ERR_VALIDATION_FAILED);
    }

    // 5. Large program (> 2048 words) with morsel span > 256 words & arena OOM tests
    {
        std::vector<uint64_t> big;
        big.reserve(2100);
        big.push_back(mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, 260));
        for (int i = 0; i < 259; ++i) big.push_back(nop);
        big.push_back(mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 260));
        big.push_back(samp);
        while (big.size() < 2099) big.push_back(nop);
        big.push_back(halt);

        // Heap path (arena == nullptr)
        assert(val_words(big) == IMPULSE_VM_OK);

        // Arena with plenty of space
        std::vector<uint8_t> big_buf(256 * 1024, 0u);
        VmArena big_arena{big_buf.data(), big_buf.size(), 0u};
        assert(validate_words_in_arena(big.data(), big.size(), &big_arena).status == IMPULSE_VM_OK);

        // Tiny arena -> OOM on in_morsel_interior (line 442)
        std::vector<uint8_t> tiny_buf(64, 0u);
        VmArena tiny_arena{tiny_buf.data(), tiny_buf.size(), 0u};
        assert(validate_words_in_arena(big.data(), big.size(), &tiny_arena).status == IMPULSE_VM_ERR_BUFFER_OVERFLOW);

        // Medium arena -> enough for in_morsel_interior (2100B), OOM on m_has_join/m_join_written (line 499)
        std::vector<uint8_t> med_buf(2200, 0u);
        VmArena med_arena{med_buf.data(), med_buf.size(), 0u};
        assert(validate_words_in_arena(big.data(), big.size(), &med_arena).status == IMPULSE_VM_ERR_BUFFER_OVERFLOW);

        // Arena enough for in_morsel_interior + morsel joins, OOM on is_in_cfg_cycle visited/stack_buf (line 293)
        std::vector<uint8_t> dfs_buf(5000, 0u);
        VmArena dfs_arena{dfs_buf.data(), dfs_buf.size(), 0u};
        assert(validate_words_in_arena(big.data(), big.size(), &dfs_arena).status == IMPULSE_VM_ERR_BUFFER_OVERFLOW);
    }
}

static void test_impb_container_mcdc() {
    std::cout << "[Validator MC/DC] Testing validate_impb_in_arena container guards..." << std::endl;
    const uint64_t halt = mk_w(Opcode::OP_HALT);
    const uint64_t nop  = mk_w(Opcode::OP_NOP);

    // Null & truncated
    assert(impulse_vm_validate(nullptr, 64).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    uint8_t small[16] = {};
    assert(impulse_vm_validate(small, sizeof(small)).status == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // Valid baseline
    auto ok = build_impb_raw({halt});
    assert(impulse_vm_validate(ok.data(), ok.size()).status == IMPULSE_VM_OK);

    // Individual header field failures (line 693-695)
    auto bad_magic = build_impb_raw({halt}, 0, 0, 0, 0, 0x12345678u);
    assert(impulse_vm_validate(bad_magic.data(), bad_magic.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    auto bad_ver = build_impb_raw({halt}, 0, 0, 0, 0, kImpbMagic, 0x0001u);
    assert(impulse_vm_validate(bad_ver.data(), bad_ver.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    auto bad_flags = build_impb_raw({halt}, 0, 0x02u);
    assert(impulse_vm_validate(bad_flags.data(), bad_flags.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    auto bad_depth = build_impb_raw({halt}, 0, 0, static_cast<uint8_t>(kMaxCallDepth + 1u));
    assert(impulse_vm_validate(bad_depth.data(), bad_depth.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    auto bad_res = build_impb_raw({halt}, 0, 0, 0, 1u);
    assert(impulse_vm_validate(bad_res.data(), bad_res.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    auto zero_words = build_impb_raw({});
    assert(impulse_vm_validate(zero_words.data(), zero_words.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // Payload bounds & overflow (line 700)
    auto bad_len = build_impb_raw({halt}, 0, 0, 0, 0, kImpbMagic, kImpbVersion, 64u);
    assert(impulse_vm_validate(bad_len.data(), bad_len.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // Bad hash & bad entry_pc
    auto bad_hash = build_impb_raw({halt}, 0, 0, 0, 0, kImpbMagic, kImpbVersion, 0, true);
    assert(impulse_vm_validate(bad_hash.data(), bad_hash.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    auto bad_entry = build_impb_raw({halt}, 1u);
    assert(impulse_vm_validate(bad_entry.data(), bad_entry.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // entry_pc landing on 0xFF extension payload (line 731)
    auto ext_prog = build_impb_raw({
        mk_w(Opcode::OP_LOAD_CONST, 4, FLAG_EXTENDED, 0, 0, 0, 0, 0),
        mk_w(Opcode::OP_EXTENSION_PAYLOAD, 0, 0, 0, 0, 0, 0, 0),
        halt
    }, 1u);
    assert(impulse_vm_validate(ext_prog.data(), ext_prog.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);

    // entry_pc inside morsel interior vs before/at header vs after end (line 741)
    std::vector<uint64_t> morsel_words = {
        mk_u16(Opcode::OP_FILTER_MORSEL, 0, 0, 0, 0, 0, 0, 0, 2),
        nop,
        mk_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, 0, 2),
        halt,
    };
    auto m_entry_hdr = build_impb_raw(morsel_words, 0u);
    assert(impulse_vm_validate(m_entry_hdr.data(), m_entry_hdr.size()).status == IMPULSE_VM_OK);
    auto m_entry_mid = build_impb_raw(morsel_words, 1u);
    assert(impulse_vm_validate(m_entry_mid.data(), m_entry_mid.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    auto m_entry_end = build_impb_raw(morsel_words, 2u);
    assert(impulse_vm_validate(m_entry_end.data(), m_entry_end.size()).status == IMPULSE_VM_ERR_VALIDATION_FAILED);
    auto m_entry_after = build_impb_raw(morsel_words, 3u);
    assert(impulse_vm_validate(m_entry_after.data(), m_entry_after.size()).status == IMPULSE_VM_OK);
}

int main() {
    std::cout << "=== ImpulseVM Validator MC/DC Boundary Suite ===" << std::endl;
    test_validate_word_mcdc();
    test_morsel_writes_and_uninit_v_reads();
    test_morsel_structure_and_jumps();
    test_cfg_cycle_and_arena_oom();
    test_impb_container_mcdc();
    std::cout << "ALL VM VALIDATOR MC/DC TESTS PASSED!" << std::endl;
    return 0;
}
