// Opcode 0x44: OP_NODE_FILTER
VM_OP_CASE(NODE_FILTER) {
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t dst = IMP_DST(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const uint16_t dom_id = IMP_IMM16_LO(w);
    const uint16_t attr_id = IMP_IMM16_HI(w);

    if (!snap) { ws.status = IMPULSE_VM_ERR_NULL_SNAPSHOT; VM_DISPATCH(); }
    const VmFrontier* f_src = p3_get_f1bit(ws, s1);
    if (!f_src) VM_DISPATCH();
    if (f_src->domain_id != dom_id) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
    if (dom_id >= snap->domain_count) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
    const VmVector* col = p3_find_node_attr(snap, dom_id, attr_id);
    if (!col) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }

    const uint64_t dom_card = snap->domain_cards[dom_id];
    const bool accum = (flags & FLAG_ACCUM) != 0u;
    const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;

    const uint32_t* acc_ids = nullptr; uint32_t acc_len = 0u;
    if (accum) {
        const VmFrontier* fd = p3_get_f1bit(ws, dst);
        if (!fd) VM_DISPATCH();
        if (fd->domain_id != dom_id) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        if (!fd->materialize_1bit(ws.arena, &acc_ids, &acc_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    }

    const uint32_t* src_ids = nullptr; uint32_t src_len = 0u;
    if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

    const VmVector* v_s2 = scalar_rhs ? nullptr : ws.v_regs[s2];
    const VmVector* v_s3 = scalar_rhs ? nullptr : ws.v_regs[s3];

    uint32_t* kept = (src_len > 0u) ? ws.arena.alloc_array<uint32_t>(src_len, 8) : nullptr;
    if (src_len > 0u && !kept) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    uint32_t kept_cnt = 0u;

    for (uint32_t i = 0; i < src_len; ++i) {
        uint32_t u = src_ids[i];
        if (u >= col->length) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
        bool col_valid = col->is_valid_at(u);
        bool keep = false;
        if (subop == 7u) { // .is_null
            keep = !col_valid;
        } else if (subop == 8u) { // .is_not_null
            keep = col_valid;
        } else if (col_valid) {
            if (col->elem_tag == kVecTagF64) {
                double x = col->read_f64_at(u);
                bool rhs_ok = scalar_rhs
                    ? p4_is_scalar_f64_valid(ws, s2)
                    : (p4_is_numeric_vec(v_s2) && u < v_s2->length && v_s2->is_valid_at(u));
                bool lo_ok = !std::isnan(x) && rhs_ok;
                if (lo_ok) {
                    double lo = scalar_rhs ? p4_read_scalar_f64(ws, s2) : p4_vec_to_f64(*v_s2, u);
                    if (!std::isnan(lo)) {
                        if (subop == 6u) { // .between
                            bool hi_ok = scalar_rhs ? p4_is_scalar_f64_valid(ws, s3)
                                                    : (p4_is_numeric_vec(v_s3) && u < v_s3->length && v_s3->is_valid_at(u));
                            if (hi_ok) {
                                double hi = scalar_rhs ? p4_read_scalar_f64(ws, s3) : p4_vec_to_f64(*v_s3, u);
                                keep = !std::isnan(hi) && (x >= lo && x <= hi);
                            }
                        } else {
                            keep = p4_eval_cmp_f64(subop, x, lo);
                        }
                    }
                }
            } else if (col->elem_tag == kVecTagI64 || col->elem_tag == kVecTagU64) {
                bool is_u = (col->elem_tag == kVecTagU64);
                int64_t x = col->read_i64_at(u);
                bool lo_ok = scalar_rhs ? ws.is_r_valid(s2)
                                        : (v_s2 && (v_s2->elem_tag == kVecTagI64 || v_s2->elem_tag == kVecTagU64) && u < v_s2->length && v_s2->is_valid_at(u));
                if (lo_ok) {
                    int64_t lo = scalar_rhs ? static_cast<int64_t>(ws.read_r_raw(s2)) : v_s2->read_i64_at(u);
                    if (subop == 6u) {
                        bool hi_ok = scalar_rhs ? ws.is_r_valid(s3)
                                                : (v_s3 && (v_s3->elem_tag == kVecTagI64 || v_s3->elem_tag == kVecTagU64) && u < v_s3->length && v_s3->is_valid_at(u));
                        if (hi_ok) {
                            int64_t hi = scalar_rhs ? static_cast<int64_t>(ws.read_r_raw(s3)) : v_s3->read_i64_at(u);
                            if (is_u) {
                                uint64_t xu = static_cast<uint64_t>(x), lou = static_cast<uint64_t>(lo), hiu = static_cast<uint64_t>(hi);
                                keep = (xu >= lou && xu <= hiu);
                            } else {
                                keep = (x >= lo && x <= hi);
                            }
                        }
                    } else {
                        int cmp = 0;
                        if (is_u) {
                            uint64_t xu = static_cast<uint64_t>(x), lou = static_cast<uint64_t>(lo);
                            cmp = (xu < lou) ? -1 : (xu > lou ? 1 : 0);
                        } else {
                            cmp = (x < lo) ? -1 : (x > lo ? 1 : 0);
                        }
                        keep = p4_eval_cmp_op(subop, cmp);
                    }
                }
            } else if (col->elem_tag == kVecTagStr && col->has_str_backing()) {
                VmStrSlice x = col->read_str_at(u);
                bool lo_ok = false;
                VmStrSlice lo{};
                if (scalar_rhs) {
                    if (ws.is_r_valid(s2) &&
                        ws.read_r_type(s2) == static_cast<uint8_t>(ScalarType::SCALAR_STR_HANDLE)) {
                        lo = ws.resolve_scalar_str(ws.read_r_raw(s2));
                        lo_ok = (lo.valid != 0u);
                    }
                } else if (v_s2 && v_s2->elem_tag == kVecTagStr && v_s2->has_str_backing() && u < v_s2->length && v_s2->is_valid_at(u)) {
                    lo = v_s2->read_str_at(u);
                    lo_ok = (lo.valid != 0u);
                }
                if (lo_ok && x.valid != 0u) {
                    if (subop == 6u) {
                        bool hi_ok = false;
                        VmStrSlice hi{};
                        if (scalar_rhs) {
                            if (ws.is_r_valid(s3) &&
                                ws.read_r_type(s3) == static_cast<uint8_t>(ScalarType::SCALAR_STR_HANDLE)) {
                                hi = ws.resolve_scalar_str(ws.read_r_raw(s3));
                                hi_ok = (hi.valid != 0u);
                            }
                        } else if (v_s3 && v_s3->elem_tag == kVecTagStr && v_s3->has_str_backing() && u < v_s3->length && v_s3->is_valid_at(u)) {
                            hi = v_s3->read_str_at(u);
                            hi_ok = (hi.valid != 0u);
                        }
                        if (hi_ok) {
                            keep = (p4_str_cmp(x, lo) >= 0 && p4_str_cmp(x, hi) <= 0);
                        }
                    } else {
                        keep = p4_eval_cmp_op(subop, p4_str_cmp(x, lo));
                    }
                }
            } else if (col->elem_tag == kVecTagBool3vl && col->has_bool_backing()) {
                bool x = col->bool_data_at(u);
                bool lo_ok = false;
                bool lo = false;
                if (scalar_rhs) {
                    if (ws.is_r_valid(s2)) {
                        lo = (ws.read_r_raw(s2) != 0ULL);
                        lo_ok = true;
                    }
                } else if (v_s2 && v_s2->elem_tag == kVecTagBool3vl && v_s2->has_bool_backing() && u < v_s2->length && v_s2->is_valid_at(u)) {
                    lo = v_s2->bool_data_at(u);
                    lo_ok = true;
                }
                if (lo_ok) {
                    if (subop == 6u) {
                        bool hi_ok = false;
                        bool hi = false;
                        if (scalar_rhs) {
                            if (ws.is_r_valid(s3)) {
                                hi = (ws.read_r_raw(s3) != 0ULL);
                                hi_ok = true;
                            }
                        } else if (v_s3 && v_s3->elem_tag == kVecTagBool3vl && v_s3->has_bool_backing() && u < v_s3->length && v_s3->is_valid_at(u)) {
                            hi = v_s3->bool_data_at(u);
                            hi_ok = true;
                        }
                        if (hi_ok) {
                            keep = ((!lo || x) && (!x || hi));
                        }
                    } else {
                        int cmp = (x == lo) ? 0 : (x ? 1 : -1);
                        keep = p4_eval_cmp_op(subop, cmp);
                    }
                }
            }
        }
        if (keep) kept[kept_cnt++] = u;
    }

    uint32_t* final_ids = kept;
    uint32_t final_len = kept_cnt;
    if (accum && acc_len > 0u) {
        if (!p3_union_sorted(ws.arena, acc_ids, acc_len, kept, kept_cnt, &final_ids, &final_len)) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
    }
    if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, dom_id, dom_card, final_ids, final_len, ws.geometry, true)) {
        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
    }
    ws.set_f_init(dst, true);
    ws.set_zf(final_len == 0u);
    ws.state.pc += 1u;
    VM_DISPATCH();
}
