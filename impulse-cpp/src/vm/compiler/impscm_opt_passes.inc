// ImpScheme v0.11 straight-line CSE deduplication and dead code elimination passes
bool is_cse_bailout_op(uint8_t op_raw) noexcept {
    switch (static_cast<Opcode>(op_raw)) {
        case Opcode::OP_JMP:
        case Opcode::OP_JCC:
        case Opcode::OP_LOOP_DECR:
        case Opcode::OP_CALL:
        case Opcode::OP_RET:
        case Opcode::OP_WALK_MORSEL:
        case Opcode::OP_FILTER_MORSEL:
        case Opcode::OP_MORSEL_COMMIT:
        case Opcode::OP_MORSEL_END:
        case Opcode::OP_SPILL:
        case Opcode::OP_RELOAD:
        case Opcode::OP_SWAP:
            return true;
        default:
            return false;
    }
}

bool is_dce_control_bailout_op(uint8_t op_raw) noexcept {
    switch (static_cast<Opcode>(op_raw)) {
        case Opcode::OP_JMP:
        case Opcode::OP_JCC:
        case Opcode::OP_LOOP_DECR:
        case Opcode::OP_CALL:
        case Opcode::OP_RET:
        case Opcode::OP_SWAP:
            return true;
        default:
            return false;
    }
}

// Returns destination bank for pure register-producing ops: 0=R, 1=F, 2=V, -1=unknown/bailout.
int pure_dst_bank(uint8_t op_raw, uint8_t subop) noexcept {
    switch (static_cast<Opcode>(op_raw)) {
        case Opcode::OP_LOAD_CONST:
        case Opcode::OP_SCALAR_INT_ALU:
        case Opcode::OP_SCALAR_FP_ALU:
        case Opcode::OP_SCALAR_3VL:
        case Opcode::OP_SCALAR_DECIMAL_ALU:
        case Opcode::OP_SET_CARDINALITY:
        case Opcode::OP_SET_CONTAINS:
        case Opcode::OP_VEC_REDUCE:
        case Opcode::OP_HAS_TOPOLOGY:
            return 0; // R
        case Opcode::OP_FSEED:
        case Opcode::OP_INIT_DOMAIN_SPAN:
        case Opcode::OP_SET_OP:
        case Opcode::OP_SET_COMPLEMENT:
        case Opcode::OP_WALK:
        case Opcode::OP_WALK_FILTERED:
        case Opcode::OP_NODE_FILTER:
        case Opcode::OP_INDEX_SCAN:
        case Opcode::OP_LANE_INIT_SEEDS:
        case Opcode::OP_LANE_INIT_GROUPS:
        case Opcode::OP_LANE_WALK:
        case Opcode::OP_LANE_BITWISE:
        case Opcode::OP_LANE_FILTER_QUORUM:
        case Opcode::OP_LANE_REDUCE_AND:
            return 1; // F
        case Opcode::OP_GRAPH_KERNEL:
            if (subop == subop::kGRAPH_KERNEL_TRI_COUNT_TOTAL || subop == subop::kGRAPH_KERNEL_MSF_BORUVKA) return 0;
            if (subop == subop::kGRAPH_KERNEL_KCORE_FRONTIER) return 1;
            if (subop <= 15u) return 2;
            return -1;
        case Opcode::OP_SPMV:
        case Opcode::OP_LOAD_COLUMN:
        case Opcode::OP_GATHER_VEC:
        case Opcode::OP_VEC_CMP:
        case Opcode::OP_VEC_STR_PRED:
        case Opcode::OP_VEC_MATH_ARITH:
        case Opcode::OP_VEC_MATH_EXP_LOG:
        case Opcode::OP_VEC_MATH_TRIG_HYP:
        case Opcode::OP_VEC_MATH_ACT:
        case Opcode::OP_VEC_INT_BITWISE:
        case Opcode::OP_VEC_TERNARY:
        case Opcode::OP_VEC_BLEND:
        case Opcode::OP_COALESCE:
        case Opcode::OP_VEC_INIT:
        case Opcode::OP_VEC_DECIMAL_ALU:
        case Opcode::OP_TOP_K:
        case Opcode::OP_VECTOR_ANN_SEARCH:
        case Opcode::OP_VECTOR_RERANK:
        case Opcode::OP_LANE_REDUCE_ATTR:
            return 2; // V
        case Opcode::OP_GATHER_NODE_ATTR:
            return (subop == subop::kGATHER_NODE_ATTR_SCALAR) ? 0 : 2;
        case Opcode::OP_GATHER_EDGE_ATTR:
            return (subop == subop::kGATHER_EDGE_ATTR_SCALAR) ? 0 : 2;
        case Opcode::OP_VEC_3VL_OP:
            return (subop == subop::kVEC_3VL_OP_ASSERT_FINITE) ? -1 : 2;
        case Opcode::OP_DEGREE:
            if (subop == subop::kDEGREE_VEC_FWD_V || subop == subop::kDEGREE_VEC_REV_V) return 2;
            if (subop == subop::kDEGREE_SUM_FWD_R || subop == subop::kDEGREE_SUM_REV_R ||
                subop == subop::kDEGREE_NODE_FWD_R || subop == subop::kDEGREE_NODE_REV_R) return 0;
            return -1;
        case Opcode::OP_LOAD_CONST_POOL:
            if (subop == subop::kLOAD_CONST_POOL_STR) return 0;
            if (subop == subop::kLOAD_CONST_POOL_FRONTIER) return 1;
            if (subop == subop::kLOAD_CONST_POOL_VEC) return 2;
            return -1;
        case Opcode::OP_LOAD_PARAM:
            return (subop == subop::kLOAD_PARAM_SCALAR) ? 0
                 : (subop == subop::kLOAD_PARAM_FRONTIER ? 1 : 2);
        case Opcode::OP_MOV:
            if (subop == subop::kMOV_R || subop == subop::kMOV_CLEAR_R) return 0;
            if (subop == subop::kMOV_F || subop == subop::kMOV_CLEAR_F) return 1;
            if (subop == subop::kMOV_V || subop == subop::kMOV_CLEAR_V) return 2;
            return -1;
        case Opcode::OP_SET_CONVERT:
            return (subop == subop::kSET_CONVERT_V2F_IDS || subop == subop::kSET_CONVERT_B2F) ? 1 : 2;
        case Opcode::OP_VEC_POINT:
            return (subop == subop::kVEC_POINT_VEC_GET || subop == subop::kVEC_POINT_VEC_LEN) ? 0 : 2;
        default:
            return -1;
    }
}

bool is_straight_line_root_op(uint8_t op_raw, uint8_t subop) noexcept {
    switch (static_cast<Opcode>(op_raw)) {
        case Opcode::OP_HALT:
        case Opcode::OP_NOP:
        case Opcode::OP_TRAP:
        case Opcode::OP_THROW:
        case Opcode::OP_SET_MAX_DOP:
        case Opcode::OP_ASSERT:
        case Opcode::OP_STABLE_CHECK:
        case Opcode::OP_COLLECT:
            return true;
        case Opcode::OP_VEC_3VL_OP:
            return subop == subop::kVEC_3VL_OP_ASSERT_FINITE;
        case Opcode::OP_GRAPH_KERNEL:
            return subop == subop::kGRAPH_KERNEL_TOPO_SORT;
        case Opcode::OP_SCALAR_DECIMAL_ALU:
            return subop != subop::kSCALAR_DECIMAL_ALU_DIV_SAFE &&
                   subop != subop::kSCALAR_DECIMAL_ALU_DEC_TO_F64;
        case Opcode::OP_VEC_DECIMAL_ALU:
            return subop != subop::kVEC_DECIMAL_ALU_DIV_SAFE &&
                   subop != subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R &&
                   subop != subop::kVEC_DECIMAL_ALU_DEC_TO_F64;
        default:
            return false;
    }
}

// Returns a packed 32-bit mask of source registers read by instruction word w:
// bits 0..15 are R0..R15 and bits 16..31 are V0..V15.
uint32_t read_rv_masks(uint64_t w) noexcept {
    const Opcode op = static_cast<Opcode>(IMP_OPCODE(w));
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;
    uint16_t r_mask = 0u;
    uint16_t v_mask = 0u;

    switch (op) {
        case Opcode::OP_HALT:
        case Opcode::OP_NOP:
        case Opcode::OP_TRAP:
        case Opcode::OP_LOAD_CONST:
        case Opcode::OP_LOAD_CONST_POOL:
        case Opcode::OP_LOAD_PARAM:
        case Opcode::OP_LOAD_COLUMN:
        case Opcode::OP_HAS_TOPOLOGY:
        case Opcode::OP_SET_OP:
        case Opcode::OP_SET_COMPLEMENT:
        case Opcode::OP_SET_CARDINALITY:
        case Opcode::OP_WALK:
            break;
        case Opcode::OP_STABLE_CHECK:
            if (subop == subop::kSTABLE_CHECK_VEC_L1) {
                v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_THROW:
            if (subop == subop::kTHROW_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_SET_MAX_DOP:
            if (subop == subop::kSET_MAX_DOP_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_GRAPH_KERNEL:
            if (subop == subop::kGRAPH_KERNEL_PAGERANK_PULL ||
                subop == subop::kGRAPH_KERNEL_LINK_PRED_CN ||
                subop == subop::kGRAPH_KERNEL_LINK_PRED_JACCARD) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGRAPH_KERNEL_PPR_ACL) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_TOP_K:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            break;
        case Opcode::OP_VECTOR_ANN_SEARCH:
            v_mask |= static_cast<uint16_t>(1u << s1);
            r_mask |= static_cast<uint16_t>(1u << s2);
            break;
        case Opcode::OP_VECTOR_RERANK:
            v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            break;
        case Opcode::OP_LANE_INIT_SEEDS:
            v_mask |= static_cast<uint16_t>(1u << s1);
            break;
        case Opcode::OP_LANE_INIT_GROUPS:
            v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            break;
        case Opcode::OP_LANE_WALK:
            if (subop == subop::kLANE_WALK_FWD_EDGE_MASKED ||
                subop == subop::kLANE_WALK_BOTH_FIXPOINT_STAR_MASKED) {
                v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_LANE_BITWISE:
        case Opcode::OP_LANE_FILTER_QUORUM:
        case Opcode::OP_LANE_REDUCE_AND:
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            break;
        case Opcode::OP_LANE_REDUCE_ATTR:
            v_mask |= static_cast<uint16_t>(1u << s2);
            break;
        case Opcode::OP_ASSERT:
            if (subop == subop::kASSERT_TRUE_R ||
                subop == subop::kASSERT_NOT_NULL_R ||
                subop == subop::kASSERT_IS_NULL_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_COLLECT:
            if (subop == subop::kCOLLECT_SCALAR) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kCOLLECT_VEC || subop == subop::kCOLLECT_TABLE_COL) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_INIT_DOMAIN_SPAN:
            if (subop != subop::kINIT_DOMAIN_SPAN_ALL_SPAN) {
                r_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            }
            break;
        case Opcode::OP_FSEED:
            if (subop == subop::kFSEED_SINGLE_REG ||
                subop == subop::kFSEED_INSERT_REG ||
                subop == subop::kFSEED_REMOVE_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_MOV:
            if (subop == subop::kMOV_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kMOV_V) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_SCALAR_INT_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSCALAR_INT_ALU_NOT && s3 == 0u) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_SCALAR_FP_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kSCALAR_FP_ALU_DIV ||
                subop == subop::kSCALAR_FP_ALU_MIN ||
                subop == subop::kSCALAR_FP_ALU_MAX ||
                subop == subop::kSCALAR_FP_ALU_FMA ||
                subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kSCALAR_FP_ALU_FMA || subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_SCALAR_3VL:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSCALAR_3VL_NOT &&
                subop != subop::kSCALAR_3VL_IS_NULL &&
                subop != subop::kSCALAR_3VL_IS_NOT_NULL) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_SCALAR_DECIMAL_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kSCALAR_DECIMAL_ALU_DIV_ROUND ||
                subop == subop::kSCALAR_DECIMAL_ALU_DIV_SAFE) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_SET_CONTAINS:
            r_mask |= static_cast<uint16_t>(1u << s2);
            break;
        case Opcode::OP_SET_CONVERT:
            if (subop == subop::kSET_CONVERT_V2F_IDS || subop == subop::kSET_CONVERT_B2F) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_WALK_FILTERED:
            if ((subop & 7u) <= 5u) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_DEGREE:
            if (subop == subop::kDEGREE_NODE_FWD_R || subop == subop::kDEGREE_NODE_REV_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_SPMV:
            if (subop != subop::kSPMV_FWD_FIRST_SRC) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            {
                const uint16_t spmv_attr = IMP_IMM16_HI(w);
                if (spmv_attr >= 0xFFE0u && spmv_attr <= 0xFFEFu) {
                    v_mask |= static_cast<uint16_t>(1u << (spmv_attr & 0xFu));
                }
            }
            break;
        case Opcode::OP_GATHER_NODE_ATTR:
            if (subop == subop::kGATHER_NODE_ATTR_VEC) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGATHER_NODE_ATTR_SCALAR) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_GATHER_EDGE_ATTR:
            if (subop == subop::kGATHER_EDGE_ATTR_VEC) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGATHER_EDGE_ATTR_SCALAR) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_GATHER_VEC:
            v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            break;
        case Opcode::OP_NODE_FILTER:
            if (subop != subop::kNODE_FILTER_IS_NULL && subop != subop::kNODE_FILTER_IS_NOT_NULL) {
                if (scalar_rhs) {
                    r_mask |= static_cast<uint16_t>(1u << s2);
                    if (subop == subop::kNODE_FILTER_BETWEEN) r_mask |= static_cast<uint16_t>(1u << s3);
                } else {
                    v_mask |= static_cast<uint16_t>(1u << s2);
                    if (subop == subop::kNODE_FILTER_BETWEEN) v_mask |= static_cast<uint16_t>(1u << s3);
                }
            }
            break;
        case Opcode::OP_INDEX_SCAN:
            r_mask |= static_cast<uint16_t>(1u << s2);
            if (subop == subop::kINDEX_SCAN_BETWEEN_CC || subop == subop::kINDEX_SCAN_BETWEEN_CO) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_VEC_CMP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kVEC_CMP_IN_SET) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kVEC_CMP_BETWEEN) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s3);
                else v_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_VEC_3VL_OP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_3VL_OP_AND ||
                subop == subop::kVEC_3VL_OP_OR ||
                subop == subop::kVEC_3VL_OP_XOR) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_STR_PRED:
        case Opcode::OP_COALESCE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            break;
        case Opcode::OP_VEC_MATH_ARITH:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kVEC_MATH_ARITH_COPYSIGN) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_MATH_EXP_LOG:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_MATH_EXP_LOG_POW || subop == subop::kVEC_MATH_EXP_LOG_HYPOT) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_MATH_TRIG_HYP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_MATH_TRIG_HYP_ATAN2) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_MATH_ACT:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_MATH_ACT_LEAKY_RELU) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_INT_BITWISE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kVEC_INT_BITWISE_NOT &&
                subop != subop::kVEC_INT_BITWISE_POPCOUNT &&
                subop != subop::kVEC_INT_BITWISE_CLZ &&
                subop != subop::kVEC_INT_BITWISE_CTZ &&
                subop != subop::kVEC_INT_BITWISE_BSWAP) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_TERNARY:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if (subop == subop::kVEC_TERNARY_FMA_V ||
                subop == subop::kVEC_TERNARY_LERP_V ||
                subop == subop::kVEC_TERNARY_CLAMP_V ||
                subop == subop::kVEC_TERNARY_SAFE_DIV_V) {
                v_mask |= static_cast<uint16_t>(1u << s3);
            } else {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_VEC_BLEND:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if ((subop & 1u) != 0u) r_mask |= static_cast<uint16_t>(1u << s3);
            else v_mask |= static_cast<uint16_t>(1u << s3);
            break;
        case Opcode::OP_VEC_INIT:
            if (scalar_rhs) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_POINT:
            if (subop == subop::kVEC_POINT_VEC_GET) {
                v_mask |= static_cast<uint16_t>(1u << s1);
                r_mask |= static_cast<uint16_t>(1u << s2);
            } else if (subop == subop::kVEC_POINT_VEC_SET) {
                r_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            } else {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_VEC_REDUCE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            break;
        case Opcode::OP_VEC_DECIMAL_ALU:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kVEC_DECIMAL_ALU_DIV_SAFE ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_R ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            } else if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_V) {
                v_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        default:
            break;
    }
    return static_cast<uint32_t>(r_mask) | (static_cast<uint32_t>(v_mask) << 16);
}

inline uint64_t replace_s1(uint64_t w, uint8_t reg) noexcept {
    return (w & ~(0xFULL << 16)) | (static_cast<uint64_t>(reg & 0xFu) << 16);
}

inline uint64_t replace_s3(uint64_t w, uint8_t reg) noexcept {
    return (w & ~(0xFULL << 24)) | (static_cast<uint64_t>(reg & 0xFu) << 24);
}

inline uint64_t replace_s2(uint64_t w, uint8_t reg) noexcept {
    return (w & ~(0xFULL << 28)) | (static_cast<uint64_t>(reg & 0xFu) << 28);
}

uint64_t rewrite_src_operands(
    uint64_t w,
    const int8_t alias_r[16],
    const int8_t alias_v[16]
) noexcept {
    auto map_r = [&](uint8_t r) noexcept -> uint8_t {
        return (r < 16u && alias_r[r] >= 0) ? static_cast<uint8_t>(alias_r[r]) : r;
    };
    auto map_v = [&](uint8_t v) noexcept -> uint8_t {
        return (v < 16u && alias_v[v] >= 0) ? static_cast<uint8_t>(alias_v[v]) : v;
    };

    const Opcode op = static_cast<Opcode>(IMP_OPCODE(w));
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;

    switch (op) {
        case Opcode::OP_HALT:
        case Opcode::OP_NOP:
        case Opcode::OP_TRAP:
        case Opcode::OP_LOAD_CONST:
        case Opcode::OP_LOAD_CONST_POOL:
        case Opcode::OP_LOAD_PARAM:
        case Opcode::OP_LOAD_COLUMN:
        case Opcode::OP_HAS_TOPOLOGY:
        case Opcode::OP_SET_OP:
        case Opcode::OP_SET_COMPLEMENT:
        case Opcode::OP_SET_CARDINALITY:
        case Opcode::OP_WALK:
            return w;
        case Opcode::OP_STABLE_CHECK:
            if (subop == subop::kSTABLE_CHECK_VEC_L1) {
                w = replace_s1(w, map_v(s1));
                w = replace_s2(w, map_v(s2));
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_THROW:
            if (subop == subop::kTHROW_REG) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_SET_MAX_DOP:
            if (subop == subop::kSET_MAX_DOP_REG) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_GRAPH_KERNEL:
            if (subop == subop::kGRAPH_KERNEL_PAGERANK_PULL ||
                subop == subop::kGRAPH_KERNEL_LINK_PRED_CN ||
                subop == subop::kGRAPH_KERNEL_LINK_PRED_JACCARD) {
                w = replace_s1(w, map_r(s1));
            } else if (subop == subop::kGRAPH_KERNEL_PPR_ACL) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_TOP_K:
            w = replace_s1(w, map_v(s1));
            if (scalar_rhs) w = replace_s2(w, map_r(s2));
            return w;
        case Opcode::OP_VECTOR_ANN_SEARCH:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, map_r(s2));
            return w;
        case Opcode::OP_VECTOR_RERANK:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, map_v(s2));
            return w;
        case Opcode::OP_LANE_INIT_SEEDS:
            w = replace_s1(w, map_v(s1));
            return w;
        case Opcode::OP_LANE_INIT_GROUPS:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, map_v(s2));
            return w;
        case Opcode::OP_LANE_WALK:
            if (subop == subop::kLANE_WALK_FWD_EDGE_MASKED ||
                subop == subop::kLANE_WALK_BOTH_FIXPOINT_STAR_MASKED) {
                w = replace_s2(w, map_v(s2));
            }
            return w;
        case Opcode::OP_LANE_BITWISE:
        case Opcode::OP_LANE_FILTER_QUORUM:
        case Opcode::OP_LANE_REDUCE_AND:
            if (scalar_rhs) w = replace_s2(w, map_r(s2));
            return w;
        case Opcode::OP_LANE_REDUCE_ATTR:
            w = replace_s2(w, map_v(s2));
            return w;
        case Opcode::OP_ASSERT:
            if (subop == subop::kASSERT_TRUE_R ||
                subop == subop::kASSERT_NOT_NULL_R ||
                subop == subop::kASSERT_IS_NULL_R) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_COLLECT:
            if (subop == subop::kCOLLECT_SCALAR) {
                w = replace_s1(w, map_r(s1));
            } else if (subop == subop::kCOLLECT_VEC || subop == subop::kCOLLECT_TABLE_COL) {
                w = replace_s1(w, map_v(s1));
            }
            return w;
        case Opcode::OP_INIT_DOMAIN_SPAN:
            if (subop != subop::kINIT_DOMAIN_SPAN_ALL_SPAN) {
                w = replace_s1(w, map_r(s1));
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_FSEED:
            if (subop == subop::kFSEED_SINGLE_REG ||
                subop == subop::kFSEED_INSERT_REG ||
                subop == subop::kFSEED_REMOVE_REG) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_MOV:
            if (subop == subop::kMOV_R) {
                w = replace_s1(w, map_r(s1));
            } else if (subop == subop::kMOV_V) {
                w = replace_s1(w, map_v(s1));
            }
            return w;
        case Opcode::OP_SCALAR_INT_ALU:
            w = replace_s1(w, map_r(s1));
            if (subop != subop::kSCALAR_INT_ALU_NOT && s3 == 0u) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_SCALAR_FP_ALU:
            w = replace_s1(w, map_r(s1));
            if (subop <= subop::kSCALAR_FP_ALU_DIV ||
                subop == subop::kSCALAR_FP_ALU_MIN ||
                subop == subop::kSCALAR_FP_ALU_MAX ||
                subop == subop::kSCALAR_FP_ALU_FMA ||
                subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                w = replace_s2(w, map_r(s2));
            }
            if (subop == subop::kSCALAR_FP_ALU_FMA || subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_SCALAR_3VL:
            w = replace_s1(w, map_r(s1));
            if (subop != subop::kSCALAR_3VL_NOT &&
                subop != subop::kSCALAR_3VL_IS_NULL &&
                subop != subop::kSCALAR_3VL_IS_NOT_NULL) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_SCALAR_DECIMAL_ALU:
            w = replace_s1(w, map_r(s1));
            if (subop <= subop::kSCALAR_DECIMAL_ALU_DIV_ROUND ||
                subop == subop::kSCALAR_DECIMAL_ALU_DIV_SAFE) {
                w = replace_s2(w, map_r(s2));
            }
            if (subop == subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND) {
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_SET_CONTAINS:
            w = replace_s2(w, map_r(s2));
            return w;
        case Opcode::OP_SET_CONVERT:
            if (subop == subop::kSET_CONVERT_V2F_IDS || subop == subop::kSET_CONVERT_B2F) {
                w = replace_s1(w, map_v(s1));
            }
            return w;
        case Opcode::OP_WALK_FILTERED:
            if ((subop & 7u) <= 5u) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_DEGREE:
            if (subop == subop::kDEGREE_NODE_FWD_R || subop == subop::kDEGREE_NODE_REV_R) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_SPMV:
            if (subop != subop::kSPMV_FWD_FIRST_SRC) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            {
                const uint16_t spmv_attr = IMP_IMM16_HI(w);
                if (spmv_attr >= 0xFFE0u && spmv_attr <= 0xFFEFu) {
                    const uint16_t mapped_attr = static_cast<uint16_t>(0xFFE0u | (map_v(static_cast<uint8_t>(spmv_attr & 0xFu)) & 0xFu));
                    w = (w & 0x0000FFFFFFFFFFFFULL) | (static_cast<uint64_t>(mapped_attr) << 48);
                }
            }
            return w;
        case Opcode::OP_GATHER_NODE_ATTR:
            if (subop == subop::kGATHER_NODE_ATTR_VEC) {
                w = replace_s1(w, map_v(s1));
            } else if (subop == subop::kGATHER_NODE_ATTR_SCALAR) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_GATHER_EDGE_ATTR:
            if (subop == subop::kGATHER_EDGE_ATTR_VEC) {
                w = replace_s1(w, map_v(s1));
            } else if (subop == subop::kGATHER_EDGE_ATTR_SCALAR) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_GATHER_VEC:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, map_v(s2));
            return w;
        case Opcode::OP_NODE_FILTER:
            if (subop != subop::kNODE_FILTER_IS_NULL && subop != subop::kNODE_FILTER_IS_NOT_NULL) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
                if (subop == subop::kNODE_FILTER_BETWEEN) {
                    w = replace_s3(w, scalar_rhs ? map_r(s3) : map_v(s3));
                }
            }
            return w;
        case Opcode::OP_INDEX_SCAN:
            w = replace_s2(w, map_r(s2));
            if (subop == subop::kINDEX_SCAN_BETWEEN_CC || subop == subop::kINDEX_SCAN_BETWEEN_CO) {
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_VEC_CMP:
            w = replace_s1(w, map_v(s1));
            if (subop != subop::kVEC_CMP_IN_SET) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            if (subop == subop::kVEC_CMP_BETWEEN) {
                w = replace_s3(w, scalar_rhs ? map_r(s3) : map_v(s3));
            }
            return w;
        case Opcode::OP_VEC_3VL_OP:
            w = replace_s1(w, map_v(s1));
            if (subop == subop::kVEC_3VL_OP_AND ||
                subop == subop::kVEC_3VL_OP_OR ||
                subop == subop::kVEC_3VL_OP_XOR) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_STR_PRED:
        case Opcode::OP_COALESCE:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            return w;
        case Opcode::OP_VEC_MATH_ARITH:
            w = replace_s1(w, map_v(s1));
            if (subop <= subop::kVEC_MATH_ARITH_COPYSIGN) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_MATH_EXP_LOG:
            w = replace_s1(w, map_v(s1));
            if (subop == subop::kVEC_MATH_EXP_LOG_POW || subop == subop::kVEC_MATH_EXP_LOG_HYPOT) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_MATH_TRIG_HYP:
            w = replace_s1(w, map_v(s1));
            if (subop == subop::kVEC_MATH_TRIG_HYP_ATAN2) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_MATH_ACT:
            w = replace_s1(w, map_v(s1));
            if (subop == subop::kVEC_MATH_ACT_LEAKY_RELU) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_INT_BITWISE:
            w = replace_s1(w, map_v(s1));
            if (subop != subop::kVEC_INT_BITWISE_NOT &&
                subop != subop::kVEC_INT_BITWISE_POPCOUNT &&
                subop != subop::kVEC_INT_BITWISE_CLZ &&
                subop != subop::kVEC_INT_BITWISE_CTZ &&
                subop != subop::kVEC_INT_BITWISE_BSWAP) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_TERNARY:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            if (subop == subop::kVEC_TERNARY_FMA_V ||
                subop == subop::kVEC_TERNARY_LERP_V ||
                subop == subop::kVEC_TERNARY_CLAMP_V ||
                subop == subop::kVEC_TERNARY_SAFE_DIV_V) {
                w = replace_s3(w, map_v(s3));
            } else {
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_VEC_BLEND:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            w = replace_s3(w, ((subop & 1u) != 0u) ? map_r(s3) : map_v(s3));
            return w;
        case Opcode::OP_VEC_INIT:
            if (scalar_rhs) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_VEC_POINT:
            if (subop == subop::kVEC_POINT_VEC_GET) {
                w = replace_s1(w, map_v(s1));
                w = replace_s2(w, map_r(s2));
            } else if (subop == subop::kVEC_POINT_VEC_SET) {
                w = replace_s1(w, map_r(s1));
                w = replace_s2(w, map_r(s2));
            } else {
                w = replace_s1(w, map_v(s1));
            }
            return w;
        case Opcode::OP_VEC_REDUCE:
            w = replace_s1(w, map_v(s1));
            return w;
        case Opcode::OP_VEC_DECIMAL_ALU:
            w = replace_s1(w, map_v(s1));
            if (subop <= subop::kVEC_DECIMAL_ALU_DIV_SAFE ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_R ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                w = replace_s3(w, map_r(s3));
            } else if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_V) {
                w = replace_s3(w, map_v(s3));
            }
            return w;
        default:
            return w;
    }
}

// Post-lowering straight-line CSE & peephole deduplication pass over impOps v0.11 bytecode:
// deduplicates identical OP_LOAD_CONST and OP_LOAD_COLUMN instructions (with forward-span
// overwrite safety and FLAG_ACCUM exclusion), rewrites source R/V operands through aliases,
// and drops redundant self-OP_MOV instructions. Bails out unchanged on any control flow,
// morsel, spill/reload, swap, or unknown opcode.
void deduplicate_straight_line(std::vector<uint64_t>& words) {
    if (words.empty()) return;

    struct InsnSpan {
        size_t start;
        uint8_t len;
    };
    std::vector<InsnSpan> spans;
    std::vector<int8_t> write_bank;
    std::vector<uint8_t> write_dst;
    std::vector<uint16_t> read_r_mask;
    std::vector<uint16_t> read_v_mask;
    std::vector<uint8_t> is_raw_self_move;
    spans.reserve(words.size());
    write_bank.reserve(words.size());
    write_dst.reserve(words.size());
    read_r_mask.reserve(words.size());
    read_v_mask.reserve(words.size());
    is_raw_self_move.reserve(words.size());
    uint16_t accum_r_mask = 0u;
    uint16_t accum_v_mask = 0u;

    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const uint8_t op_raw = IMP_OPCODE(w);
        const Opcode op = static_cast<Opcode>(op_raw);
        const uint8_t subop = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        const uint8_t s1 = IMP_S1(w);
        const uint8_t dst = IMP_DST(w);
        const bool has_ext = (flags & FLAG_EXTENDED) != 0u;
        if (has_ext && i + 1u >= words.size()) {
            return;
        }
        const uint8_t len = has_ext ? 2u : 1u;
        if (is_cse_bailout_op(op_raw)) {
            return;
        }
        if (op == Opcode::OP_ASSERT &&
            (subop == subop::kASSERT_ZF_SET || subop == subop::kASSERT_ZF_CLEAR ||
             subop == subop::kASSERT_ST_SET)) {
            return;
        }
        int w_bank = -1;
        if (is_straight_line_root_op(op_raw, subop)) {
            if (op == Opcode::OP_STABLE_CHECK && subop == subop::kSTABLE_CHECK_VEC_L1) {
                w_bank = 0;
            } else {
                w_bank = pure_dst_bank(op_raw, subop);
            }
        } else {
            w_bank = pure_dst_bank(op_raw, subop);
            if (w_bank < 0) {
                return;
            }
        }
        if (w_bank == 0 && (flags & FLAG_ACCUM) != 0u) {
            accum_r_mask |= static_cast<uint16_t>(1u << dst);
        } else if (w_bank == 2 &&
                   (((flags & FLAG_ACCUM) != 0u) ||
                    (op == Opcode::OP_VEC_POINT && subop == subop::kVEC_POINT_VEC_SET))) {
            accum_v_mask |= static_cast<uint16_t>(1u << dst);
        }
        const uint32_t packed_reads = read_rv_masks(w);
        const bool raw_self_move =
            (op == Opcode::OP_MOV && flags == 0u &&
             (subop == subop::kMOV_R || subop == subop::kMOV_F || subop == subop::kMOV_V) &&
             dst == s1);
        spans.push_back({i, len});
        write_bank.push_back(static_cast<int8_t>(w_bank));
        write_dst.push_back(dst);
        read_r_mask.push_back(static_cast<uint16_t>(packed_reads & 0xFFFFu));
        read_v_mask.push_back(static_cast<uint16_t>((packed_reads >> 16) & 0xFFFFu));
        is_raw_self_move.push_back(raw_self_move ? 1u : 0u);
        i += len;
    }

    struct ConstVal {
        bool valid = false;
        uint8_t subop = 0;
        uint16_t imm_lo = 0;
        uint16_t imm_hi = 0;
        bool has_ext = false;
        uint64_t ext_word = 0;

        bool matches(uint8_t s, uint16_t lo, uint16_t hi, bool ext, uint64_t ew) const noexcept {
            return valid && subop == s && imm_lo == lo && imm_hi == hi && has_ext == ext && ext_word == ew;
        }
    };

    struct ColVal {
        bool valid = false;
        uint8_t subop = 0;
        uint16_t imm_lo = 0;
        uint16_t imm_hi = 0;

        bool matches(uint8_t s, uint16_t lo, uint16_t hi) const noexcept {
            return valid && subop == s && imm_lo == lo && imm_hi == hi;
        }
    };

    ConstVal const_val[16]{};
    ColVal col_val[16]{};
    int8_t alias_r[16];
    int8_t alias_v[16];
    std::fill_n(alias_r, 16, static_cast<int8_t>(-1));
    std::fill_n(alias_v, 16, static_cast<int8_t>(-1));

    auto invalidate_r = [&](uint8_t r) noexcept {
        const_val[r].valid = false;
        alias_r[r] = -1;
        for (int k = 0; k < 16; ++k) {
            if (alias_r[k] == static_cast<int8_t>(r)) {
                alias_r[k] = -1;
            }
        }
    };

    auto invalidate_v = [&](uint8_t v) noexcept {
        col_val[v].valid = false;
        alias_v[v] = -1;
        for (int k = 0; k < 16; ++k) {
            if (alias_v[k] == static_cast<int8_t>(v)) {
                alias_v[k] = -1;
            }
        }
    };

    auto is_alias_safe = [&](size_t cur_idx, int bank, uint8_t dst, uint8_t existing) noexcept -> bool {
        if (existing == dst) {
            return true;
        }
        const uint16_t dst_bit = static_cast<uint16_t>(1u << dst);
        bool existing_clobbered = false;
        for (size_t j = cur_idx + 1u; j < spans.size(); ++j) {
            if (is_raw_self_move[j] != 0u) {
                continue;
            }
            if (existing_clobbered) {
                const uint16_t rmask = (bank == 0) ? read_r_mask[j] : read_v_mask[j];
                if ((rmask & dst_bit) != 0u) {
                    return false;
                }
            }
            if (write_bank[j] == bank) {
                if (write_dst[j] == dst) {
                    return true;
                }
                if (write_dst[j] == existing) {
                    existing_clobbered = true;
                }
            }
        }
        return true;
    };

    std::vector<uint64_t> out;
    out.reserve(words.size());
    bool changed = false;

    for (size_t idx = 0; idx < spans.size(); ++idx) {
        const uint64_t orig_w = words[spans[idx].start];
        const bool has_ext = (spans[idx].len == 2u);
        const uint64_t ext_word = has_ext ? words[spans[idx].start + 1u] : 0ULL;

        const uint64_t w = rewrite_src_operands(orig_w, alias_r, alias_v);
        const uint8_t op_raw = IMP_OPCODE(w);
        const Opcode op = static_cast<Opcode>(op_raw);
        const uint8_t subop = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        const uint8_t s1 = IMP_S1(w);
        const uint8_t dst = IMP_DST(w);

        // Redundant self-move elimination
        if (op == Opcode::OP_MOV && flags == 0u &&
            (subop == subop::kMOV_R || subop == subop::kMOV_F || subop == subop::kMOV_V) &&
            dst == s1) {
            changed = true;
            continue;
        }

        // Duplicate OP_LOAD_CONST elimination
        if (op == Opcode::OP_LOAD_CONST &&
            (flags == 0u || flags == FLAG_EXTENDED) &&
            (accum_r_mask & static_cast<uint16_t>(1u << dst)) == 0u) {
            const uint16_t imm_lo = IMP_IMM16_LO(w);
            const uint16_t imm_hi = IMP_IMM16_HI(w);
            if (const_val[dst].matches(subop, imm_lo, imm_hi, has_ext, ext_word)) {
                changed = true;
                continue;
            }
            bool dropped = false;
            for (int r = 0; r < 16; ++r) {
                if (const_val[r].matches(subop, imm_lo, imm_hi, has_ext, ext_word) &&
                    is_alias_safe(idx, 0, dst, static_cast<uint8_t>(r))) {
                    invalidate_r(dst);
                    alias_r[dst] = static_cast<int8_t>(r);
                    changed = true;
                    dropped = true;
                    break;
                }
            }
            if (dropped) continue;
            invalidate_r(dst);
            const_val[dst] = {true, subop, imm_lo, imm_hi, has_ext, ext_word};
            if (w != orig_w) changed = true;
            out.push_back(w);
            if (has_ext) out.push_back(ext_word);
            continue;
        }

        // Duplicate OP_LOAD_COLUMN elimination
        if (op == Opcode::OP_LOAD_COLUMN &&
            flags == 0u &&
            (accum_v_mask & static_cast<uint16_t>(1u << dst)) == 0u) {
            const uint16_t imm_lo = IMP_IMM16_LO(w);
            const uint16_t imm_hi = IMP_IMM16_HI(w);
            if (col_val[dst].matches(subop, imm_lo, imm_hi)) {
                changed = true;
                continue;
            }
            bool dropped = false;
            for (int v = 0; v < 16; ++v) {
                if (col_val[v].matches(subop, imm_lo, imm_hi) &&
                    is_alias_safe(idx, 2, dst, static_cast<uint8_t>(v))) {
                    invalidate_v(dst);
                    alias_v[dst] = static_cast<int8_t>(v);
                    changed = true;
                    dropped = true;
                    break;
                }
            }
            if (dropped) continue;
            invalidate_v(dst);
            col_val[dst] = {true, subop, imm_lo, imm_hi};
            if (w != orig_w) changed = true;
            out.push_back(w);
            if (has_ext) out.push_back(ext_word);
            continue;
        }

        // General kept instruction: invalidate destination register if in R or V
        const int dst_bank = write_bank[idx];
        if (dst_bank == 0) {
            invalidate_r(dst);
        } else if (dst_bank == 2) {
            invalidate_v(dst);
        }
        if (w != orig_w) {
            changed = true;
        }
        out.push_back(w);
        if (has_ext) out.push_back(ext_word);
    }

    if (changed) {
        words = std::move(out);
    }
}

// Marks all source registers read by instruction word w into (r_mask, f_mask, v_mask).
// Returns false if the opcode is unrecognized so callers can bail out conservatively.
bool mark_insn_reads(
    uint64_t w,
    uint16_t& r_mask,
    uint16_t& f_mask,
    uint16_t& v_mask
) noexcept {
    const Opcode op = static_cast<Opcode>(IMP_OPCODE(w));
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s3 = IMP_S3(w);
    const uint8_t s2 = IMP_S2(w);
    const bool masked = (flags & FLAG_MASKED_S3) != 0u;
    const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;

    switch (op) {
        case Opcode::OP_HALT:
        case Opcode::OP_NOP:
        case Opcode::OP_TRAP:
        case Opcode::OP_LOAD_CONST:
        case Opcode::OP_LOAD_CONST_POOL:
        case Opcode::OP_LOAD_PARAM:
        case Opcode::OP_LOAD_COLUMN:
        case Opcode::OP_HAS_TOPOLOGY:
            return true;
        case Opcode::OP_THROW:
            if (subop == subop::kTHROW_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_SET_MAX_DOP:
            if (subop == subop::kSET_MAX_DOP_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_ASSERT:
            if (subop == subop::kASSERT_NONEMPTY_F || subop == subop::kASSERT_EMPTY_F) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kASSERT_TRUE_R ||
                       subop == subop::kASSERT_NOT_NULL_R ||
                       subop == subop::kASSERT_IS_NULL_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_STABLE_CHECK:
            if (subop == subop::kSTABLE_CHECK_VEC_L1) {
                v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
                r_mask |= static_cast<uint16_t>(1u << s3);
            } else {
                f_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            }
            return true;
        case Opcode::OP_COLLECT:
            if (subop == subop::kCOLLECT_FRONTIER_BITSET || subop == subop::kCOLLECT_FRONTIER_IDS) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kCOLLECT_VEC || subop == subop::kCOLLECT_TABLE_COL) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kCOLLECT_SCALAR) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            if (masked) {
                f_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_INIT_DOMAIN_SPAN:
            if (subop != subop::kINIT_DOMAIN_SPAN_ALL_SPAN) {
                r_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            }
            return true;
        case Opcode::OP_FSEED:
            if (subop == subop::kFSEED_SINGLE_REG ||
                subop == subop::kFSEED_INSERT_REG ||
                subop == subop::kFSEED_REMOVE_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_MOV:
            if (subop == subop::kMOV_R) r_mask |= static_cast<uint16_t>(1u << s1);
            else if (subop == subop::kMOV_F) f_mask |= static_cast<uint16_t>(1u << s1);
            else if (subop == subop::kMOV_V) v_mask |= static_cast<uint16_t>(1u << s1);
            return true;
        case Opcode::OP_SCALAR_INT_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSCALAR_INT_ALU_NOT && s3 == 0u) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            return true;
        case Opcode::OP_SCALAR_FP_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kSCALAR_FP_ALU_DIV ||
                subop == subop::kSCALAR_FP_ALU_MIN ||
                subop == subop::kSCALAR_FP_ALU_MAX ||
                subop == subop::kSCALAR_FP_ALU_FMA ||
                subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kSCALAR_FP_ALU_FMA || subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_SCALAR_3VL:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSCALAR_3VL_NOT &&
                subop != subop::kSCALAR_3VL_IS_NULL &&
                subop != subop::kSCALAR_3VL_IS_NOT_NULL) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            return true;
        case Opcode::OP_SCALAR_DECIMAL_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kSCALAR_DECIMAL_ALU_DIV_ROUND ||
                subop == subop::kSCALAR_DECIMAL_ALU_DIV_SAFE) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_SET_OP:
            f_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            return true;
        case Opcode::OP_SET_COMPLEMENT:
        case Opcode::OP_SET_CARDINALITY:
            f_mask |= static_cast<uint16_t>(1u << s1);
            return true;
        case Opcode::OP_SET_CONTAINS:
            f_mask |= static_cast<uint16_t>(1u << s1);
            r_mask |= static_cast<uint16_t>(1u << s2);
            return true;
        case Opcode::OP_SET_CONVERT:
            if (subop == subop::kSET_CONVERT_F2V_IDS || subop == subop::kSET_CONVERT_F2B) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            } else {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_WALK:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_GRAPH_KERNEL:
            if (subop == subop::kGRAPH_KERNEL_BFS_LEVELS ||
                subop == subop::kGRAPH_KERNEL_BFS_PARENT ||
                subop == subop::kGRAPH_KERNEL_SSSP_DELTA) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGRAPH_KERNEL_PAGERANK_PULL ||
                       subop == subop::kGRAPH_KERNEL_LINK_PRED_CN ||
                       subop == subop::kGRAPH_KERNEL_LINK_PRED_JACCARD) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGRAPH_KERNEL_PPR_ACL) {
                f_mask |= static_cast<uint16_t>(1u << s1);
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_TOP_K:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VECTOR_ANN_SEARCH:
            v_mask |= static_cast<uint16_t>(1u << s1);
            r_mask |= static_cast<uint16_t>(1u << s2);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VECTOR_RERANK:
            v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_LANE_INIT_SEEDS:
            v_mask |= static_cast<uint16_t>(1u << s1);
            return true;
        case Opcode::OP_LANE_INIT_GROUPS:
            v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            return true;
        case Opcode::OP_LANE_WALK:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kLANE_WALK_FWD_EDGE_MASKED ||
                subop == subop::kLANE_WALK_BOTH_FIXPOINT_STAR_MASKED) {
                v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_LANE_BITWISE:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else if (subop == subop::kLANE_BITWISE_AND_NOT_LANES) f_mask |= static_cast<uint16_t>(1u << s2);
            return true;
        case Opcode::OP_LANE_FILTER_QUORUM:
        case Opcode::OP_LANE_REDUCE_AND:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            return true;
        case Opcode::OP_LANE_REDUCE_ATTR:
            f_mask |= static_cast<uint16_t>(1u << s1);
            v_mask |= static_cast<uint16_t>(1u << s2);
            return true;
        case Opcode::OP_WALK_FILTERED:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if ((subop & 7u) <= 5u) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_DEGREE:
            if (subop == subop::kDEGREE_NODE_FWD_R || subop == subop::kDEGREE_NODE_REV_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kDEGREE_SUM_FWD_R || subop == subop::kDEGREE_SUM_REV_R) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_SPMV:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSPMV_FWD_FIRST_SRC) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            {
                const uint16_t spmv_attr = IMP_IMM16_HI(w);
                if (spmv_attr >= 0xFFE0u && spmv_attr <= 0xFFEFu) {
                    v_mask |= static_cast<uint16_t>(1u << (spmv_attr & 0xFu));
                }
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_GATHER_NODE_ATTR:
            if (subop == subop::kGATHER_NODE_ATTR_VEC) v_mask |= static_cast<uint16_t>(1u << s1);
            else if (subop == subop::kGATHER_NODE_ATTR_SCALAR) r_mask |= static_cast<uint16_t>(1u << s1);
            else f_mask |= static_cast<uint16_t>(1u << s1);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_GATHER_EDGE_ATTR:
            if (subop == subop::kGATHER_EDGE_ATTR_VEC) v_mask |= static_cast<uint16_t>(1u << s1);
            else if (subop == subop::kGATHER_EDGE_ATTR_SCALAR) r_mask |= static_cast<uint16_t>(1u << s1);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_GATHER_VEC:
            v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_NODE_FILTER:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kNODE_FILTER_IS_NULL && subop != subop::kNODE_FILTER_IS_NOT_NULL) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
                if (subop == subop::kNODE_FILTER_BETWEEN) {
                    if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s3);
                    else v_mask |= static_cast<uint16_t>(1u << s3);
                }
            }
            return true;
        case Opcode::OP_INDEX_SCAN:
            r_mask |= static_cast<uint16_t>(1u << s2);
            if (subop == subop::kINDEX_SCAN_BETWEEN_CC || subop == subop::kINDEX_SCAN_BETWEEN_CO) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_VEC_CMP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_CMP_IN_SET) {
                f_mask |= static_cast<uint16_t>(1u << s2);
            } else {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kVEC_CMP_BETWEEN) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s3);
                else v_mask |= static_cast<uint16_t>(1u << s3);
            } else if (masked) {
                f_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_VEC_3VL_OP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_3VL_OP_AND ||
                subop == subop::kVEC_3VL_OP_OR ||
                subop == subop::kVEC_3VL_OP_XOR) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_STR_PRED:
        case Opcode::OP_COALESCE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_MATH_ARITH:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kVEC_MATH_ARITH_COPYSIGN) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_MATH_EXP_LOG:
        case Opcode::OP_VEC_MATH_TRIG_HYP:
        case Opcode::OP_VEC_MATH_ACT:
        case Opcode::OP_VEC_INT_BITWISE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_TERNARY:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if (subop == subop::kVEC_TERNARY_FMA_V ||
                subop == subop::kVEC_TERNARY_LERP_V ||
                subop == subop::kVEC_TERNARY_CLAMP_V ||
                subop == subop::kVEC_TERNARY_SAFE_DIV_V) {
                v_mask |= static_cast<uint16_t>(1u << s3);
            } else if (subop == subop::kVEC_TERNARY_FMA_R ||
                       subop == subop::kVEC_TERNARY_LERP_R ||
                       subop == subop::kVEC_TERNARY_CLAMP_R ||
                       subop == subop::kVEC_TERNARY_SAFE_DIV_R ||
                       subop == subop::kVEC_TERNARY_TIME_VALID_AT_R ||
                       subop == subop::kVEC_TERNARY_MUL_DIV_I64_R) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_VEC_BLEND:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if ((subop & 1u) != 0u) r_mask |= static_cast<uint16_t>(1u << s3);
            else v_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_INIT:
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            return true;
        case Opcode::OP_VEC_POINT:
            if (subop == subop::kVEC_POINT_VEC_GET) {
                v_mask |= static_cast<uint16_t>(1u << s1);
                r_mask |= static_cast<uint16_t>(1u << s2);
            } else if (subop == subop::kVEC_POINT_VEC_SET) {
                r_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            } else {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_VEC_REDUCE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_DECIMAL_ALU:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kVEC_DECIMAL_ALU_DIV_SAFE ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_R ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            } else if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_V) {
                v_mask |= static_cast<uint16_t>(1u << s3);
            } else if (masked) {
                f_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        default:
            return false;
    }
}

// Post-lowering backward register-liveness Dead Code Elimination (DCE) pass over straight-line
// impOps v0.11 bytecode, including well-formed atomic morsel blocks and OP_SPILL/OP_RELOAD.
// Preserves (word, ext_word) pairs when FLAG_EXTENDED is set, and safely bails out on
// control-flow jumps, calls, swaps, or malformed morsel/spill sequences.
void eliminate_dead_code(std::vector<uint64_t>& words) {
    if (words.empty()) return;

    struct InsnSpan {
        size_t start;
        uint8_t len;
    };
    std::vector<InsnSpan> spans;
    std::vector<int> morsel_start;
    spans.reserve(words.size());
    morsel_start.reserve(words.size());
    int active_morsel_start = -1;

    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const uint8_t op_raw = IMP_OPCODE(w);
        const Opcode op = static_cast<Opcode>(op_raw);
        const uint8_t subop = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        const bool has_ext = (flags & FLAG_EXTENDED) != 0u;
        if (has_ext && i + 1u >= words.size()) {
            return;
        }
        const uint8_t len = has_ext ? 2u : 1u;
        if (is_dce_control_bailout_op(op_raw)) {
            return;
        }
        if (op == Opcode::OP_ASSERT &&
            (subop == subop::kASSERT_ZF_SET || subop == subop::kASSERT_ZF_CLEAR ||
             subop == subop::kASSERT_ST_SET)) {
            return;
        }

        if (op == Opcode::OP_WALK_MORSEL || op == Opcode::OP_FILTER_MORSEL) {
            if (active_morsel_start >= 0) {
                return;
            }
            active_morsel_start = static_cast<int>(spans.size());
            morsel_start.push_back(-1);
        } else if (op == Opcode::OP_MORSEL_END) {
            if (active_morsel_start < 0) {
                return;
            }
            morsel_start.push_back(active_morsel_start);
            active_morsel_start = -1;
        } else if (op == Opcode::OP_MORSEL_COMMIT) {
            if (active_morsel_start < 0) {
                return;
            }
            morsel_start.push_back(-1);
        } else if (op == Opcode::OP_SPILL || op == Opcode::OP_RELOAD) {
            if (active_morsel_start >= 0 || subop > 2u || IMP_IMM16_LO(w) >= 16u) {
                return;
            }
            morsel_start.push_back(-1);
        } else {
            if (active_morsel_start >= 0 &&
                !is_straight_line_root_op(op_raw, subop) &&
                pure_dst_bank(op_raw, subop) < 0) {
                return;
            }
            morsel_start.push_back(-1);
        }

        spans.push_back({i, len});
        i += len;
    }

    if (active_morsel_start >= 0) {
        return;
    }

    const size_t n_insns = spans.size();
    std::vector<uint8_t> keep(n_insns, 0u);
    uint16_t live_r = 0u;
    uint16_t live_f = 0u;
    uint16_t live_v = 0u;
    uint16_t live_spill_r = 0u;
    uint16_t live_spill_f = 0u;
    uint16_t live_spill_v = 0u;
    size_t kept_word_count = 0u;

    for (size_t rev = n_insns; rev > 0u; --rev) {
        const size_t idx = rev - 1u;
        const uint64_t w = words[spans[idx].start];
        const uint8_t op_raw = IMP_OPCODE(w);
        const Opcode op = static_cast<Opcode>(op_raw);
        const uint8_t subop = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        const uint8_t s1 = IMP_S1(w);
        const uint8_t dst = IMP_DST(w);
        const bool accum = (flags & FLAG_ACCUM) != 0u;

        // Case 1: Atomic morsel block [start_idx .. idx]
        if (op == Opcode::OP_MORSEL_END) {
            const size_t start_idx = static_cast<size_t>(morsel_start[idx]);
            bool morsel_live = false;
            for (size_t k = start_idx + 1u; k < idx; ++k) {
                const uint64_t wk = words[spans[k].start];
                const uint8_t op_k_raw = IMP_OPCODE(wk);
                const Opcode op_k = static_cast<Opcode>(op_k_raw);
                const uint8_t subop_k = IMP_SUBOP(wk);
                const uint8_t dst_k = IMP_DST(wk);
                if (is_straight_line_root_op(op_k_raw, subop_k)) {
                    morsel_live = true;
                    break;
                }
                if (op_k == Opcode::OP_MORSEL_COMMIT) {
                    if (subop_k == subop::kMORSEL_COMMIT_YIELD_FRONTIER ||
                        subop_k == subop::kMORSEL_COMMIT_YIELD_LANE_OR) {
                        if ((live_f & static_cast<uint16_t>(1u << dst_k)) != 0u) {
                            morsel_live = true;
                            break;
                        }
                    } else if (subop_k >= 2u && subop_k <= 7u) {
                        if ((live_v & static_cast<uint16_t>(1u << dst_k)) != 0u) {
                            morsel_live = true;
                            break;
                        }
                    } else if (subop_k == subop::kMORSEL_COMMIT_COUNT_ADD_R) {
                        if ((live_r & static_cast<uint16_t>(1u << dst_k)) != 0u) {
                            morsel_live = true;
                            break;
                        }
                    } else {
                        // kMORSEL_COMMIT_SCATTER_ADD_CHK (9, can trap on overflow) or >= 10
                        morsel_live = true;
                        break;
                    }
                }
            }

            if (morsel_live) {
                for (size_t k = start_idx; k <= idx; ++k) {
                    keep[k] = 1u;
                    kept_word_count += spans[k].len;
                }
                const uint64_t wh = words[spans[start_idx].start];
                const Opcode header_op = static_cast<Opcode>(IMP_OPCODE(wh));
                const uint8_t header_flags = IMP_FLAGS(wh);
                const uint8_t header_s1 = IMP_S1(wh);
                const uint8_t header_s3 = IMP_S3(wh);
                live_f |= static_cast<uint16_t>(1u << header_s1);
                if (header_op == Opcode::OP_WALK_MORSEL && (header_flags & FLAG_MASKED_S3) != 0u) {
                    live_f |= static_cast<uint16_t>(1u << header_s3);
                }

                for (size_t k = start_idx + 1u; k < idx; ++k) {
                    const uint64_t wk = words[spans[k].start];
                    const Opcode op_k = static_cast<Opcode>(IMP_OPCODE(wk));
                    const uint8_t subop_k = IMP_SUBOP(wk);
                    const uint8_t flags_k = IMP_FLAGS(wk);
                    const uint8_t s1_k = IMP_S1(wk);
                    const uint8_t dst_k = IMP_DST(wk);
                    const uint8_t s3_k = IMP_S3(wk);
                    const uint8_t s2_k = IMP_S2(wk);
                    const bool masked_k = (flags_k & FLAG_MASKED_S3) != 0u;
                    const bool scalar_rhs_k = (flags_k & FLAG_SCALAR_RHS) != 0u;

                    if (op_k == Opcode::OP_MORSEL_COMMIT) {
                        if (subop_k == subop::kMORSEL_COMMIT_YIELD_FRONTIER ||
                            subop_k == subop::kMORSEL_COMMIT_YIELD_LANE_OR) {
                            live_f |= static_cast<uint16_t>(1u << dst_k);
                        } else if (subop_k == subop::kMORSEL_COMMIT_COUNT_ADD_R) {
                            live_r |= static_cast<uint16_t>(1u << dst_k);
                        } else if ((subop_k >= 2u && subop_k <= 7u) ||
                                   subop_k == subop::kMORSEL_COMMIT_SCATTER_ADD_CHK) {
                            live_v |= static_cast<uint16_t>(1u << dst_k);
                        }

                        if (subop_k != subop::kMORSEL_COMMIT_COUNT_ADD_R && s1_k < 8u) {
                            live_v |= static_cast<uint16_t>(1u << s1_k);
                        }
                        if ((subop_k >= 1u && subop_k <= 7u) ||
                            subop_k == subop::kMORSEL_COMMIT_SCATTER_ADD_CHK) {
                            if (scalar_rhs_k) {
                                live_r |= static_cast<uint16_t>(1u << s2_k);
                            } else if (s2_k < 8u) {
                                live_v |= static_cast<uint16_t>(1u << s2_k);
                            }
                        }
                        if (masked_k && s3_k < 8u) {
                            live_f |= static_cast<uint16_t>(1u << s3_k);
                        }
                    } else {
                        uint16_t r_mask = 0u;
                        uint16_t f_mask = 0u;
                        uint16_t v_mask = 0u;
                        if (!mark_insn_reads(wk, r_mask, f_mask, v_mask)) {
                            return;
                        }
                        live_r |= r_mask;
                        live_f |= static_cast<uint16_t>(f_mask & 0x00FFu);
                        live_v |= static_cast<uint16_t>(v_mask & 0x00FFu);
                    }
                }
            }
            rev = start_idx + 1u;
            continue;
        }

        // Case 2: OP_RELOAD
        if (op == Opcode::OP_RELOAD) {
            const uint16_t slot = IMP_IMM16_LO(w);
            const uint16_t dst_bit = static_cast<uint16_t>(1u << dst);
            const uint16_t slot_bit = static_cast<uint16_t>(1u << slot);
            uint16_t& live_bank = (subop == 0u) ? live_r : ((subop == 1u) ? live_f : live_v);
            uint16_t& spill_bank = (subop == 0u) ? live_spill_r : ((subop == 1u) ? live_spill_f : live_spill_v);
            if ((live_bank & dst_bit) != 0u) {
                keep[idx] = 1u;
                kept_word_count += spans[idx].len;
                live_bank = static_cast<uint16_t>(live_bank & ~dst_bit);
                spill_bank |= slot_bit;
            }
            continue;
        }

        // Case 3: OP_SPILL
        if (op == Opcode::OP_SPILL) {
            const uint16_t slot = IMP_IMM16_LO(w);
            const uint16_t slot_bit = static_cast<uint16_t>(1u << slot);
            const uint16_t s1_bit = static_cast<uint16_t>(1u << s1);
            uint16_t& live_bank = (subop == 0u) ? live_r : ((subop == 1u) ? live_f : live_v);
            uint16_t& spill_bank = (subop == 0u) ? live_spill_r : ((subop == 1u) ? live_spill_f : live_spill_v);
            if ((spill_bank & slot_bit) != 0u) {
                keep[idx] = 1u;
                kept_word_count += spans[idx].len;
                spill_bank = static_cast<uint16_t>(spill_bank & ~slot_bit);
                live_bank |= s1_bit;
            }
            continue;
        }

        // Case 4: Side-effecting / trapping root ops: always keep
        if (is_straight_line_root_op(op_raw, subop)) {
            keep[idx] = 1u;
            kept_word_count += spans[idx].len;
            const int r_bank = (op == Opcode::OP_STABLE_CHECK && subop == subop::kSTABLE_CHECK_VEC_L1)
                             ? 0 : pure_dst_bank(op_raw, subop);
            if (r_bank == 0) live_r = static_cast<uint16_t>(live_r & ~(1u << dst));
            else if (r_bank == 1) live_f = static_cast<uint16_t>(live_f & ~(1u << dst));
            else if (r_bank == 2) live_v = static_cast<uint16_t>(live_v & ~(1u << dst));
            if (!mark_insn_reads(w, live_r, live_f, live_v)) {
                return;
            }
            continue;
        }

        const int dst_bank = pure_dst_bank(op_raw, subop);
        if (dst_bank < 0) {
            // Unknown / unhandled op: bail out conservatively
            return;
        }

        const uint16_t dst_bit = static_cast<uint16_t>(1u << dst);
        const bool dst_live = (dst_bank == 0) ? ((live_r & dst_bit) != 0u)
                            : ((dst_bank == 1) ? ((live_f & dst_bit) != 0u)
                                               : ((live_v & dst_bit) != 0u));
        if (!dst_live) {
            continue;
        }

        keep[idx] = 1u;
        kept_word_count += spans[idx].len;

        const bool in_place = accum
            || (op == Opcode::OP_FSEED &&
                (subop == subop::kFSEED_INSERT_REG || subop == subop::kFSEED_REMOVE_REG))
            || (op == Opcode::OP_VEC_POINT && subop == subop::kVEC_POINT_VEC_SET);
        if (!in_place) {
            if (dst_bank == 0) live_r = static_cast<uint16_t>(live_r & ~dst_bit);
            else if (dst_bank == 1) live_f = static_cast<uint16_t>(live_f & ~dst_bit);
            else live_v = static_cast<uint16_t>(live_v & ~dst_bit);
        }

        if (!mark_insn_reads(w, live_r, live_f, live_v)) {
            return;
        }
    }

    if (kept_word_count == words.size()) {
        return;
    }
    std::vector<uint64_t> out;
    out.reserve(kept_word_count);
    for (size_t idx = 0; idx < n_insns; ++idx) {
        if (!keep[idx]) continue;
        out.push_back(words[spans[idx].start]);
        if (spans[idx].len == 2u) {
            out.push_back(words[spans[idx].start + 1u]);
        }
    }
    words = std::move(out);
}

