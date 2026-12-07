// Opcode 0x31: OP_WALK_FILTERED
VM_OP_CASE(WALK_FILTERED) {
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t dst = IMP_DST(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const uint16_t rel_id = IMP_IMM16_LO(w);
    const uint16_t attr_id = IMP_IMM16_HI(w);

    const VmRelView* rel = p3_get_rel(snap, ws, rel_id);
    if (!rel) VM_DISPATCH();
    const VmFrontier* f_src = p3_get_f1bit(ws, s1);
    if (!f_src) VM_DISPATCH();

    bool is_rev = (subop >= 8u);
    uint8_t cmp_op = subop & 7u;
    uint16_t in_dom  = is_rev ? rel->tgt_dom : rel->src_dom;
    uint16_t out_dom = is_rev ? rel->src_dom : rel->tgt_dom;
    if (!is_rev && rel->row_offsets == nullptr &&
        (rel->csr_row_off_raw == nullptr || (!rel->has_csr && (rel->has_csc || rel->has_coo)))) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    if (is_rev && rel->csc_row_off_raw == nullptr) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    if (is_rev && rel->csc_edge_id_raw == nullptr &&
        rel->csc_row_off_len > 0u && rel->csc_row_off(rel->csc_row_off_len - 1u) > 0u) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    if (f_src->domain_id != in_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }

    const VmVector* col = p3_find_edge_attr(*rel, attr_id);
    if (!col) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }

    const uint32_t* s_excl = nullptr; uint32_t s_excl_len = 0u;
    if ((flags & FLAG_MASKED_S3) != 0u) {
        const VmFrontier* fe = p3_get_f1bit(ws, s3);
        if (!fe) VM_DISPATCH();
        if (fe->domain_id != out_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        if (!fe->materialize_1bit(ws.arena, &s_excl, &s_excl_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    }
    const uint32_t* s_accum = nullptr; uint32_t s_accum_len = 0u;
    if ((flags & FLAG_ACCUM) != 0u) {
        const VmFrontier* fd = p3_get_f1bit(ws, dst);
        if (!fd) VM_DISPATCH();
        if (fd->domain_id != out_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        if (!fd->materialize_1bit(ws.arena, &s_accum, &s_accum_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    }

    bool rhs_valid = (cmp_op <= 5u) && ws.is_r_valid(s2);
    uint64_t rhs_bits = rhs_valid ? ws.read_r_raw(s2) : 0ULL;
    uint8_t rhs_ty = rhs_valid ? ws.read_r_type(s2) : 0u;

    VmMorselAccF out_acc{};
    if (!(cmp_op <= 5u && !rhs_valid)) {
        const uint32_t* src_ids = nullptr; uint32_t src_len = 0u;
        if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        if (!is_rev) {
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t u = src_ids[i];
                if (u + 1u < rel->row_off_len) {
                    for (uint32_t e = rel->csr_row_off(u); e < rel->csr_row_off(u + 1u); ++e) {
                        uint32_t v = static_cast<uint32_t>(rel->csr_col_tgt(e));
                        if (!p3_sorted_contains(s_excl, s_excl_len, v) &&
                            p3_eval_edge_pred(*col, e, cmp_op, rhs_valid, rhs_bits, rhs_ty)) {
                            if (!out_acc.push(ws.arena, v)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
                        }
                    }
                }
            }
        } else {
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t v = src_ids[i];
                if (rel->csc_row_off_len > 0u && v < rel->csc_row_off_len - 1u) {
                    for (uint32_t p = rel->csc_row_off(v); p < rel->csc_row_off(v + 1u); ++p) {
                        uint32_t u = static_cast<uint32_t>(rel->csc_col_src(p));
                        uint32_t e = rel->csc_edge_id(p);
                        if (!p3_sorted_contains(s_excl, s_excl_len, u) &&
                            p3_eval_edge_pred(*col, e, cmp_op, rhs_valid, rhs_bits, rhs_ty)) {
                            if (!out_acc.push(ws.arena, u)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
                        }
                    }
                }
            }
        }
    }

    uint32_t out_uniq = p2_dedupe_sorted_inplace(out_acc.data, out_acc.len);
    uint32_t* final_s = out_acc.data;
    uint32_t final_len = out_uniq;
    if (s_accum_len > 0u) {
        if (!p3_union_sorted(ws.arena, s_accum, s_accum_len, out_acc.data, out_uniq, &final_s, &final_len)) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
    }
    uint64_t out_card = (out_dom < snap->domain_count) ? snap->domain_cards[out_dom] : 0ULL;
    if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, out_dom, out_card, final_s, final_len, ws.geometry, false)) {
        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
    }
    ws.set_f_init(dst, true);
    ws.set_zf(final_len == 0u);
    ws.state.pc += 1u;
    VM_DISPATCH();
}
