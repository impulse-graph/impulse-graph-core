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

    const uint64_t out_card = (out_dom < snap->domain_count) ? snap->domain_cards[out_dom] : 0ULL;
    if (out_card > 0ULL && out_card <= static_cast<uint64_t>(UINT32_MAX)) {
        // Bounded O(V) dense-bitset path (zero O(E) edge buffer allocation)
        const uint32_t n_out = static_cast<uint32_t>(out_card);
        const size_t n_words = (static_cast<size_t>(n_out) + 63u) >> 6;
        const size_t saved_mark = ws.arena.pos;
        uint64_t* vis_bits = ws.arena.alloc_array<uint64_t>(n_words, 64);
        const size_t after_vis_mark = ws.arena.pos;
        uint64_t* excl_bits = (s_excl_len > 0u) ? ws.arena.alloc_array<uint64_t>(n_words, 64) : nullptr;
        if (!vis_bits || (s_excl_len > 0u && !excl_bits)) {
            ws.arena.pos = saved_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        std::memset(vis_bits, 0, n_words * sizeof(uint64_t));
        if (excl_bits) {
            std::memset(excl_bits, 0, n_words * sizeof(uint64_t));
            for (uint32_t i = 0; i < s_excl_len; ++i) {
                uint32_t x = s_excl[i];
                if (x < n_out) excl_bits[x >> 6] |= (1ULL << (x & 63u));
            }
        }
        if (!(cmp_op <= 5u && !rhs_valid)) {
            const uint32_t* src_ids = nullptr; uint32_t src_len = 0u;
            if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) {
                ws.arena.pos = saved_mark;
                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                VM_DISPATCH();
            }
            if (!is_rev) {
                for (uint32_t i = 0; i < src_len; ++i) {
                    uint32_t u = src_ids[i];
                    if (rel->row_off_len > 0u && u < rel->row_off_len - 1u) {
                        const uint64_t e0 = rel->csr_row_off(u);
                        const uint64_t e1 = rel->csr_row_off(u + 1u);
                        if (e0 > e1 || e1 > rel->col_tgt_len) {
                            ws.arena.pos = saved_mark;
                            ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                            VM_DISPATCH();
                        }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 >= static_cast<uint64_t>(n_out)) continue;
                            uint32_t v = static_cast<uint32_t>(v64);
                            uint64_t bit = 1ULL << (v & 63u);
                            size_t wi = v >> 6;
                            if ((vis_bits[wi] & bit) != 0ULL) continue;
                            if (excl_bits && (excl_bits[wi] & bit) != 0ULL) continue;
                            if (p3_eval_edge_pred(*col, static_cast<uint32_t>(e), cmp_op, rhs_valid, rhs_bits, rhs_ty)) {
                                vis_bits[wi] |= bit;
                            }
                        }
                    }
                }
            } else {
                for (uint32_t i = 0; i < src_len; ++i) {
                    uint32_t v = src_ids[i];
                    if (rel->csc_row_off_len > 0u && v < rel->csc_row_off_len - 1u) {
                        const uint64_t p0 = rel->csc_row_off(v);
                        const uint64_t p1 = rel->csc_row_off(v + 1u);
                        if (p0 > p1 || p1 > rel->col_tgt_len) {
                            ws.arena.pos = saved_mark;
                            ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                            VM_DISPATCH();
                        }
                        for (uint64_t p = p0; p < p1; ++p) {
                            uint64_t u64 = rel->csc_col_src(p);
                            if (u64 >= static_cast<uint64_t>(n_out)) continue;
                            uint32_t u = static_cast<uint32_t>(u64);
                            uint64_t bit = 1ULL << (u & 63u);
                            size_t wi = u >> 6;
                            if ((vis_bits[wi] & bit) != 0ULL) continue;
                            if (excl_bits && (excl_bits[wi] & bit) != 0ULL) continue;
                            uint32_t e = static_cast<uint32_t>(rel->csc_edge_id(p));
                            if (p3_eval_edge_pred(*col, e, cmp_op, rhs_valid, rhs_bits, rhs_ty)) {
                                vis_bits[wi] |= bit;
                            }
                        }
                    }
                }
            }
        }
        for (uint32_t i = 0; i < s_accum_len; ++i) {
            uint32_t a = s_accum[i];
            if (a < n_out) vis_bits[a >> 6] |= (1ULL << (a & 63u));
        }
        uint32_t vis_cnt = 0u;
        for (size_t wi = 0; wi < n_words; ++wi) vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[wi]));

        ws.arena.pos = after_vis_mark;
        const uint8_t out_tier = (vis_cnt > 0u) ? compute_tier(ws.geometry, out_card, vis_cnt, false) : kTierEmpty;
        if (vis_cnt > 0u && out_tier == kTier2Dense) {
            ws.f_regs[dst].reset_empty(out_dom, out_card);
            ws.f_regs[dst].dense_bits = vis_bits;
            ws.f_regs[dst].dense_words = static_cast<uint32_t>(n_words);
            ws.f_regs[dst].nodes = nullptr;
            ws.f_regs[dst].node_count = vis_cnt;
            ws.f_regs[dst].tier = kTier2Dense;
            ws.f_regs[dst].cached_card = -1;
            ws.set_f_init(dst, true);
            ws.set_zf(false);
            ws.state.pc += 1u;
            VM_DISPATCH();
        }
        uint32_t* final_s = (vis_cnt > 0u) ? ws.arena.alloc_array<uint32_t>(vis_cnt, 8) : nullptr;
        if (vis_cnt > 0u && !final_s) {
            ws.arena.pos = saved_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        uint32_t k = 0u;
        for (size_t wi = 0; wi < n_words; ++wi) {
            uint64_t word = vis_bits[wi];
            uint32_t base = static_cast<uint32_t>(wi << 6);
            while (word != 0ULL) {
                uint32_t b = static_cast<uint32_t>(std::countr_zero(word));
                final_s[k++] = base + b;
                word &= (word - 1ULL);
            }
        }
        ws.f_regs[dst].reset_empty(out_dom, out_card);
        if (k > 0u) {
            ws.f_regs[dst].nodes = final_s;
            ws.f_regs[dst].node_count = k;
            ws.f_regs[dst].tier = out_tier;
            ws.f_regs[dst].cached_card = (out_tier == kTier0Inline || out_tier == kTierAllSpan)
                ? static_cast<int64_t>(k) : -1;
        }
        ws.set_f_init(dst, true);
        ws.set_zf(k == 0u);
        ws.state.pc += 1u;
        VM_DISPATCH();
    }

    VmMorselAccF out_acc{};
    if (!(cmp_op <= 5u && !rhs_valid)) {
        const uint32_t* src_ids = nullptr; uint32_t src_len = 0u;
        if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        if (!is_rev) {
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t u = src_ids[i];
                if (rel->row_off_len > 0u && u < rel->row_off_len - 1u) {
                    const uint64_t e0 = rel->csr_row_off(u);
                    const uint64_t e1 = rel->csr_row_off(u + 1u);
                    if (e0 > e1 || e1 > rel->col_tgt_len) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                    for (uint64_t e = e0; e < e1; ++e) {
                        uint64_t v64 = rel->csr_col_tgt(e);
                        if (v64 >= out_card) continue;
                        uint32_t v = static_cast<uint32_t>(v64);
                        if (!p3_sorted_contains(s_excl, s_excl_len, v) &&
                            p3_eval_edge_pred(*col, static_cast<uint32_t>(e), cmp_op, rhs_valid, rhs_bits, rhs_ty)) {
                            if (!out_acc.push(ws.arena, v)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
                        }
                    }
                }
            }
        } else {
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t v = src_ids[i];
                if (rel->csc_row_off_len > 0u && v < rel->csc_row_off_len - 1u) {
                    const uint64_t p0 = rel->csc_row_off(v);
                    const uint64_t p1 = rel->csc_row_off(v + 1u);
                    if (p0 > p1 || p1 > rel->col_tgt_len) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                    for (uint64_t p = p0; p < p1; ++p) {
                        uint64_t u64 = rel->csc_col_src(p);
                        if (u64 >= out_card) continue;
                        uint32_t u = static_cast<uint32_t>(u64);
                        uint32_t e = static_cast<uint32_t>(rel->csc_edge_id(p));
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
    if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, out_dom, out_card, final_s, final_len, ws.geometry, false)) {
        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
    }
    ws.set_f_init(dst, true);
    ws.set_zf(final_len == 0u);
    ws.state.pc += 1u;
    VM_DISPATCH();
}
