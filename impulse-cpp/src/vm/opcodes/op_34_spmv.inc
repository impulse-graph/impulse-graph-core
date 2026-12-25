// Opcode 0x34: OP_SPMV
VM_OP_CASE(SPMV) {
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

    const bool is_fixpoint = (subop >= 9u && subop <= 12u);
    const bool is_dag = (subop >= 13u && subop <= 15u);
    const bool is_rev = (subop == 1u || subop == 3u || subop == 10u || subop == 12u);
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
    if ((is_fixpoint || is_dag) && rel->src_dom != rel->tgt_dom) {
        ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH;
        VM_DISPATCH();
    }
    if (f_src->domain_id != in_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }

    const VmFrontier* tgt_mask = nullptr;
    if ((flags & FLAG_MASKED_S3) != 0u) {
        tgt_mask = p3_get_f1bit(ws, s3);
        if (!tgt_mask) VM_DISPATCH();
        if (tgt_mask->domain_id != out_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
    }

    const VmVector* weight_col = nullptr;
    if (attr_id >= 0xFFE0u && attr_id <= 0xFFEFu) {
        weight_col = ws.v_regs[attr_id & 0xFu];
        if (!weight_col || !p2_is_numeric_vec(weight_col)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
        if (weight_col->length != rel->col_tgt_len) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
        if (is_rev && rel->csc_edge_id_raw == nullptr &&
            rel->csc_row_off_len > 0u && rel->csc_row_off(rel->csc_row_off_len - 1u) > 0u) {
            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
            VM_DISPATCH();
        }
    } else if (attr_id != 0xFFFFu) {
        weight_col = p3_find_edge_attr(*rel, attr_id);
        if (!weight_col || !p2_is_numeric_vec(weight_col)) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
        if (is_rev && rel->csc_edge_id_raw == nullptr &&
            rel->csc_row_off_len > 0u && rel->csc_row_off(rel->csc_row_off_len - 1u) > 0u) {
            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
            VM_DISPATCH();
        }
    }

    uint64_t n_in64  = (in_dom  < snap->domain_count) ? snap->domain_cards[in_dom]  : 0ULL;
    uint64_t n_out64 = (out_dom < snap->domain_count) ? snap->domain_cards[out_dom] : 0ULL;
    if (n_in64 > UINT32_MAX || n_out64 > UINT32_MAX) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    uint32_t n_in  = static_cast<uint32_t>(n_in64);
    uint32_t n_out = static_cast<uint32_t>(n_out64);
    size_t vwords = (n_out > 0u) ? ((static_cast<size_t>(n_out) + 63u) >> 6) : 1u;

    // -------------------------------------------------------------------------
    // Monotone delta-driven fixpoint subops 9..12 (synchronous level-by-level):
    //   9:  fwd_min_plus_fixpoint  (CSR, min-plus)
    //   10: rev_min_plus_fixpoint  (CSC via csc_edge_id, min-plus)
    //   11: fwd_max_plus_fixpoint  (CSR, max-plus)
    //   12: rev_max_plus_fixpoint  (CSC via csc_edge_id, max-plus)
    // -------------------------------------------------------------------------
    if (is_fixpoint) {
        const bool is_min = (subop == 9u || subop == 10u);
        const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;
        const bool scalar_valid = scalar_rhs && ws.is_r_valid(s2);
        const double scalar_val = scalar_valid ? p1_bits_to_f64(ws.read_r_raw(s2)) : std::numeric_limits<double>::quiet_NaN();
        const VmVector* rv = nullptr;
        if (!scalar_rhs) {
            rv = ws.v_regs[s2];
            if (!rv || !p2_is_numeric_vec(rv)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
            if (rv->length < n_in) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
        }

        VmVector* ov = ws.acquire_spmv_f64_vec(n_out, vwords);
        if (!ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        const size_t tmp_arena_mark = ws.arena.pos;

        double* __restrict out = ov->f64_data;
        uint64_t* __restrict out_valid = ov->valid_bits;
        std::memset(out_valid, 0, vwords * sizeof(uint64_t));

        // Copy V_init (s2) into out ONCE (safe even when dst == s2), canonicalizing NaN -> NULL.
        if (scalar_rhs) {
            if (scalar_valid && !std::isnan(scalar_val) && n_out > 0u) {
                for (uint32_t i = 0; i < n_out; ++i) out[i] = scalar_val;
                for (size_t wi = 0; wi < vwords; ++wi) out_valid[wi] = ~0ULL;
                if ((n_out & 63u) != 0u) out_valid[vwords - 1u] = (1ULL << (n_out & 63u)) - 1ULL;
            }
        } else if (n_out > 0u) {
            if (rv->elem_tag == kVecTagF64 && rv->f64_data != nullptr && rv->valid_ro_bytes == nullptr) {
                std::memcpy(out, rv->f64_data, static_cast<size_t>(n_out) * sizeof(double));
                if (rv->valid_bits == nullptr) {
                    for (size_t wi = 0; wi < vwords; ++wi) out_valid[wi] = ~0ULL;
                    if ((n_out & 63u) != 0u) out_valid[vwords - 1u] = (1ULL << (n_out & 63u)) - 1ULL;
                } else {
                    std::memcpy(out_valid, rv->valid_bits, vwords * sizeof(uint64_t));
                    if ((n_out & 63u) != 0u) out_valid[vwords - 1u] &= (1ULL << (n_out & 63u)) - 1ULL;
                }
                for (uint32_t i = 0; i < n_out; ++i) {
                    const size_t wi = i >> 6;
                    const uint64_t bit = 1ULL << (i & 63u);
                    if ((out_valid[wi] & bit) != 0ULL && std::isnan(out[i])) {
                        out_valid[wi] &= ~bit;
                    }
                }
            } else {
                for (uint32_t i = 0; i < n_out; ++i) {
                    if (rv->is_valid_at(i)) {
                        const double dv = p2_read_numeric_as_f64(*rv, i);
                        if (!std::isnan(dv)) {
                            out[i] = dv;
                            out_valid[i >> 6] |= (1ULL << (i & 63u));
                        }
                    }
                }
            }
        }

        const uint32_t* src_ids = nullptr;
        uint32_t src_len = 0u;
        if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) {
            ws.arena.pos = tmp_arena_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }

        uint32_t* f_cur = (n_out > 0u) ? ws.arena.alloc_array<uint32_t>(n_out, 64) : nullptr;
        uint32_t* f_next = (n_out > 0u) ? ws.arena.alloc_array<uint32_t>(n_out, 64) : nullptr;
        double* __restrict delta_val = (n_out > 0u) ? ws.arena.alloc_array<double>(n_out, 64) : nullptr;
        uint64_t* __restrict in_next = ws.arena.alloc_array<uint64_t>(vwords, 64);
        if ((n_out > 0u && (!f_cur || !f_next || !delta_val)) || !in_next) {
            ws.arena.pos = tmp_arena_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        std::memset(in_next, 0, vwords * sizeof(uint64_t));

        uint32_t f_cur_len = 0u;
        for (uint32_t i = 0; i < src_len; ++i) {
            uint32_t u = src_ids[i];
            if (u < n_out && ((out_valid[u >> 6] >> (u & 63u)) & 1ULL) != 0ULL && !std::isnan(out[u])) {
                const size_t wi = u >> 6;
                const uint64_t bit = 1ULL << (u & 63u);
                if ((in_next[wi] & bit) == 0ULL) {
                    in_next[wi] |= bit;
                    f_cur[f_cur_len++] = u;
                }
            }
        }
        for (uint32_t i = 0; i < f_cur_len; ++i) {
            const uint32_t u = f_cur[i];
            in_next[u >> 6] &= ~(1ULL << (u & 63u));
        }

        const bool f64_weights = (!weight_col || (weight_col->elem_tag == kVecTagF64 && weight_col->f64_data != nullptr && !weight_col->f64_nan_as_null && weight_col->valid_ro_bytes == nullptr));
        const bool f32_nonnull_weights = (weight_col && weight_col->elem_tag == kVecTagF64 &&
                                          weight_col->f32_ro_data != nullptr && !weight_col->f32_nan_as_null &&
                                          !weight_col->valid_bits && weight_col->valid_ro_bytes == nullptr);
        const bool fast_weights = f64_weights || f32_nonnull_weights;
        const double* __restrict w_data = (weight_col && f64_weights) ? weight_col->f64_data : nullptr;
        const float* __restrict w_f32 = f32_nonnull_weights ? weight_col->f32_ro_data : nullptr;
        const bool has_w_fast = (w_data != nullptr || w_f32 != nullptr);
        const uint64_t* __restrict w_vbits = (weight_col && f64_weights) ? weight_col->valid_bits : nullptr;
        const uint32_t w_len = weight_col ? weight_col->length : 0u;
        const uint32_t row_off_len = rel->row_off_len;
        const uint32_t csc_rows = rel->csc_row_off_len;
        const uint32_t col_len = rel->col_tgt_len;
        const uint8_t tgt_w = (rel->tgt_node_width != 0u) ? rel->tgt_node_width : rel->node_id_width;
        const uint8_t src_w = (rel->src_node_width != 0u) ? rel->src_node_width : rel->node_id_width;
        const uint8_t eidx_w = rel->edge_idx_width;

        uint64_t total_updates = 0ULL;
        uint32_t iters = 0u;

        // Hoisted fast-path checks
        const bool fwd_fast_u32 = (!is_rev && !tgt_mask && fast_weights && !w_vbits &&
                                   rel->csr_row_off_raw != nullptr && rel->csr_col_idx_raw != nullptr &&
                                   tgt_w == 4u && (eidx_w == 4u || eidx_w == 8u));
        const bool rev_fast_u32 = (is_rev && !tgt_mask && fast_weights && !w_vbits &&
                                   rel->csc_row_off_raw != nullptr && rel->csc_col_idx_raw != nullptr &&
                                   (!has_w_fast || rel->csc_edge_id_raw != nullptr) &&
                                   src_w == 4u && (eidx_w == 4u || eidx_w == 8u));

        const uint32_t* __restrict csr_ro32 = (fwd_fast_u32 && eidx_w == 4u) ? reinterpret_cast<const uint32_t*>(rel->csr_row_off_raw) : nullptr;
        const uint64_t* __restrict csr_ro64 = (fwd_fast_u32 && eidx_w == 8u) ? reinterpret_cast<const uint64_t*>(rel->csr_row_off_raw) : nullptr;
        const uint32_t* __restrict csr_ct32 = fwd_fast_u32 ? reinterpret_cast<const uint32_t*>(rel->csr_col_idx_raw) : nullptr;

        const uint32_t* __restrict csc_ro32 = (rev_fast_u32 && eidx_w == 4u) ? reinterpret_cast<const uint32_t*>(rel->csc_row_off_raw) : nullptr;
        const uint64_t* __restrict csc_ro64 = (rev_fast_u32 && eidx_w == 8u) ? reinterpret_cast<const uint64_t*>(rel->csc_row_off_raw) : nullptr;
        const uint32_t* __restrict csc_cs32 = rev_fast_u32 ? reinterpret_cast<const uint32_t*>(rel->csc_col_idx_raw) : nullptr;
        const uint32_t* __restrict csc_eid32 = (rev_fast_u32 && has_w_fast && eidx_w == 4u) ? reinterpret_cast<const uint32_t*>(rel->csc_edge_id_raw) : nullptr;
        const uint64_t* __restrict csc_eid64 = (rev_fast_u32 && has_w_fast && eidx_w == 8u) ? reinterpret_cast<const uint64_t*>(rel->csc_edge_id_raw) : nullptr;

        auto relax_min = [&](uint32_t v, double cand, uint32_t& f_next_len) noexcept {
            if (std::isnan(cand)) return;
            const size_t wi = v >> 6;
            const uint64_t bit = 1ULL << (v & 63u);
            const bool has = (out_valid[wi] & bit) != 0ULL;
            if (!has || cand < out[v] || std::isnan(out[v])) {
                if ((in_next[wi] & bit) == 0ULL) {
                    in_next[wi] |= bit;
                    delta_val[v] = cand;
                    f_next[f_next_len++] = v;
                } else {
                    delta_val[v] = p1_ieee_min_f64(delta_val[v], cand);
                }
            }
        };

        auto relax_max = [&](uint32_t v, double cand, uint32_t& f_next_len) noexcept {
            if (std::isnan(cand)) return;
            const size_t wi = v >> 6;
            const uint64_t bit = 1ULL << (v & 63u);
            const bool has = (out_valid[wi] & bit) != 0ULL;
            if (!has || cand > out[v] || std::isnan(out[v])) {
                if ((in_next[wi] & bit) == 0ULL) {
                    in_next[wi] |= bit;
                    delta_val[v] = cand;
                    f_next[f_next_len++] = v;
                } else {
                    delta_val[v] = p1_ieee_max_f64(delta_val[v], cand);
                }
            }
        };

        while (f_cur_len > 0u) {
            if (++iters > n_out) {
                ws.arena.pos = tmp_arena_mark;
                ws.status = IMPULSE_VM_ERR_GAS_EXHAUSTED;
                VM_DISPATCH();
            }
            uint32_t f_next_len = 0u;

            if (fwd_fast_u32) {
                if (is_min) {
                    for (uint32_t i = 0; i < f_cur_len; ++i) {
                        const uint32_t u = f_cur[i];
                        if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                        const double du = out[u];
                        const uint64_t e0_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u]) : csr_ro64[u];
                        const uint64_t e1_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u + 1u]) : csr_ro64[u + 1u];
                        if (e0_64 > e1_64 || e1_64 > static_cast<uint64_t>(col_len)) {
                            ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                        }
                        const uint32_t e0 = static_cast<uint32_t>(e0_64);
                        const uint32_t e1 = static_cast<uint32_t>(e1_64);
                        for (uint32_t e = e0; e < e1; ++e) {
                            const uint32_t v = csr_ct32[e];
                            if (v >= n_out) continue;
                            if (has_w_fast && e >= w_len) continue;
                            const double ew = w_data ? w_data[e] : (w_f32 ? static_cast<double>(w_f32[e]) : 1.0);
                            relax_min(v, du + ew, f_next_len);
                        }
                    }
                } else {
                    for (uint32_t i = 0; i < f_cur_len; ++i) {
                        const uint32_t u = f_cur[i];
                        if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                        const double du = out[u];
                        const uint64_t e0_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u]) : csr_ro64[u];
                        const uint64_t e1_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u + 1u]) : csr_ro64[u + 1u];
                        if (e0_64 > e1_64 || e1_64 > static_cast<uint64_t>(col_len)) {
                            ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                        }
                        const uint32_t e0 = static_cast<uint32_t>(e0_64);
                        const uint32_t e1 = static_cast<uint32_t>(e1_64);
                        for (uint32_t e = e0; e < e1; ++e) {
                            const uint32_t v = csr_ct32[e];
                            if (v >= n_out) continue;
                            if (has_w_fast && e >= w_len) continue;
                            const double ew = w_data ? w_data[e] : (w_f32 ? static_cast<double>(w_f32[e]) : 1.0);
                            relax_max(v, du + ew, f_next_len);
                        }
                    }
                }
            } else if (rev_fast_u32) {
                if (is_min) {
                    for (uint32_t i = 0; i < f_cur_len; ++i) {
                        const uint32_t v = f_cur[i];
                        if (csc_rows == 0u || v >= csc_rows - 1u) continue;
                        const double dv_val = out[v];
                        const uint64_t p0_64 = csc_ro32 ? static_cast<uint64_t>(csc_ro32[v]) : csc_ro64[v];
                        const uint64_t p1_64 = csc_ro32 ? static_cast<uint64_t>(csc_ro32[v + 1u]) : csc_ro64[v + 1u];
                        if (p0_64 > p1_64 || p1_64 > static_cast<uint64_t>(col_len)) {
                            ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                        }
                        const uint32_t p0 = static_cast<uint32_t>(p0_64);
                        const uint32_t p1 = static_cast<uint32_t>(p1_64);
                        for (uint32_t p = p0; p < p1; ++p) {
                            const uint32_t u = csc_cs32[p];
                            if (u >= n_out) continue;
                            double ew = 1.0;
                            if (has_w_fast) {
                                const uint32_t e = csc_eid32 ? csc_eid32[p] : static_cast<uint32_t>(csc_eid64[p]);
                                if (e >= w_len) continue;
                                ew = w_data ? w_data[e] : static_cast<double>(w_f32[e]);
                            }
                            relax_min(u, dv_val + ew, f_next_len);
                        }
                    }
                } else {
                    for (uint32_t i = 0; i < f_cur_len; ++i) {
                        const uint32_t v = f_cur[i];
                        if (csc_rows == 0u || v >= csc_rows - 1u) continue;
                        const double dv_val = out[v];
                        const uint64_t p0_64 = csc_ro32 ? static_cast<uint64_t>(csc_ro32[v]) : csc_ro64[v];
                        const uint64_t p1_64 = csc_ro32 ? static_cast<uint64_t>(csc_ro32[v + 1u]) : csc_ro64[v + 1u];
                        if (p0_64 > p1_64 || p1_64 > static_cast<uint64_t>(col_len)) {
                            ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                        }
                        const uint32_t p0 = static_cast<uint32_t>(p0_64);
                        const uint32_t p1 = static_cast<uint32_t>(p1_64);
                        for (uint32_t p = p0; p < p1; ++p) {
                            const uint32_t u = csc_cs32[p];
                            if (u >= n_out) continue;
                            double ew = 1.0;
                            if (has_w_fast) {
                                const uint32_t e = csc_eid32 ? csc_eid32[p] : static_cast<uint32_t>(csc_eid64[p]);
                                if (e >= w_len) continue;
                                ew = w_data ? w_data[e] : static_cast<double>(w_f32[e]);
                            }
                            relax_max(u, dv_val + ew, f_next_len);
                        }
                    }
                }
            } else if (!is_rev) {
                for (uint32_t i = 0; i < f_cur_len; ++i) {
                    const uint32_t u = f_cur[i];
                    if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                    const double du = out[u];
                    const uint32_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                    if (e0 > e1 || e1 > col_len) {
                        ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                    }
                    for (uint32_t e = e0; e < e1; ++e) {
                        const uint64_t v64 = rel->csr_col_tgt(e);
                        if (v64 >= static_cast<uint64_t>(n_out)) continue;
                        const uint32_t v = static_cast<uint32_t>(v64);
                        if (tgt_mask && !tgt_mask->contains_1bit(v)) continue;
                        if (weight_col && (e >= weight_col->length || !weight_col->is_valid_at(e))) continue;
                        const double ew = weight_col ? p2_read_numeric_as_f64(*weight_col, e) : 1.0;
                        if (is_min) relax_min(v, du + ew, f_next_len);
                        else relax_max(v, du + ew, f_next_len);
                    }
                }
            } else {
                for (uint32_t i = 0; i < f_cur_len; ++i) {
                    const uint32_t v = f_cur[i];
                    if (csc_rows == 0u || v >= csc_rows - 1u) continue;
                    const double dv_val = out[v];
                    const uint32_t p0 = rel->csc_row_off(v), p1 = rel->csc_row_off(v + 1u);
                    if (p0 > p1 || p1 > col_len) {
                        ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                    }
                    for (uint32_t p = p0; p < p1; ++p) {
                        const uint64_t u64 = rel->csc_col_src(p);
                        if (u64 >= static_cast<uint64_t>(n_out)) continue;
                        const uint32_t u = static_cast<uint32_t>(u64);
                        if (tgt_mask && !tgt_mask->contains_1bit(u)) continue;
                        const uint32_t e = rel->csc_edge_id(p);
                        if (weight_col && (e >= weight_col->length || !weight_col->is_valid_at(e))) continue;
                        const double ew = weight_col ? p2_read_numeric_as_f64(*weight_col, e) : 1.0;
                        if (is_min) relax_min(u, dv_val + ew, f_next_len);
                        else relax_max(u, dv_val + ew, f_next_len);
                    }
                }
            }

            // Commit phase: update ONLY touched vertices in F_next
            total_updates += f_next_len;
            for (uint32_t i = 0; i < f_next_len; ++i) {
                const uint32_t v = f_next[i];
                const size_t wi = v >> 6;
                const uint64_t bit = 1ULL << (v & 63u);
                in_next[wi] &= ~bit;
                out[v] = delta_val[v];
                out_valid[wi] |= bit;
            }
            std::swap(f_cur, f_next);
            f_cur_len = f_next_len;
        }

        ws.arena.pos = tmp_arena_mark;
        ws.v_regs[dst] = ov;
        ws.set_zf(total_updates == 0ULL);
        ws.state.pc += 1u;
        VM_DISPATCH();
    }

    // -------------------------------------------------------------------------
    // 1-pass topological DAG sweep subops 13..15 (CSR-only, zero CSC reads):
    //   13: fwd_min_plus_dag  (CSR push u = 0 .. N-1)
    //   14: rev_min_plus_dag  (CSR pull u = N-1 .. 0)
    //   15: fwd_max_plus_dag  (CSR push u = 0 .. N-1)
    // -------------------------------------------------------------------------
    if (is_dag) {
        const bool is_dag_rev = (subop == 14u);
        const bool is_min = (subop == 13u || subop == 14u);
        const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;
        const bool scalar_valid = scalar_rhs && ws.is_r_valid(s2);
        const double scalar_val = scalar_valid ? p1_bits_to_f64(ws.read_r_raw(s2)) : std::numeric_limits<double>::quiet_NaN();
        const VmVector* rv = nullptr;
        if (!scalar_rhs) {
            rv = ws.v_regs[s2];
            if (!rv || !p2_is_numeric_vec(rv)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
            if (rv->length < n_in) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
        }

        VmVector* ov = ws.acquire_spmv_f64_vec(n_out, vwords);
        if (!ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        const size_t tmp_arena_mark = ws.arena.pos;

        double* __restrict out = ov->f64_data;
        uint64_t* __restrict out_valid = ov->valid_bits;
        std::memset(out_valid, 0, vwords * sizeof(uint64_t));

        // Copy V_init (s2) into out ONCE (safe even when dst == s2), canonicalizing NaN -> NULL.
        if (scalar_rhs) {
            if (scalar_valid && !std::isnan(scalar_val) && n_out > 0u) {
                for (uint32_t i = 0; i < n_out; ++i) out[i] = scalar_val;
                for (size_t wi = 0; wi < vwords; ++wi) out_valid[wi] = ~0ULL;
                if ((n_out & 63u) != 0u) out_valid[vwords - 1u] = (1ULL << (n_out & 63u)) - 1ULL;
            }
        } else if (n_out > 0u) {
            if (rv->elem_tag == kVecTagF64 && rv->f64_data != nullptr && rv->valid_ro_bytes == nullptr) {
                std::memcpy(out, rv->f64_data, static_cast<size_t>(n_out) * sizeof(double));
                if (rv->valid_bits == nullptr) {
                    for (size_t wi = 0; wi < vwords; ++wi) out_valid[wi] = ~0ULL;
                    if ((n_out & 63u) != 0u) out_valid[vwords - 1u] = (1ULL << (n_out & 63u)) - 1ULL;
                } else {
                    std::memcpy(out_valid, rv->valid_bits, vwords * sizeof(uint64_t));
                    if ((n_out & 63u) != 0u) out_valid[vwords - 1u] &= (1ULL << (n_out & 63u)) - 1ULL;
                }
                for (uint32_t i = 0; i < n_out; ++i) {
                    const size_t wi = i >> 6;
                    const uint64_t bit = 1ULL << (i & 63u);
                    if ((out_valid[wi] & bit) != 0ULL && std::isnan(out[i])) {
                        out_valid[wi] &= ~bit;
                    }
                }
            } else {
                for (uint32_t i = 0; i < n_out; ++i) {
                    if (rv->is_valid_at(i)) {
                        const double dv = p2_read_numeric_as_f64(*rv, i);
                        if (!std::isnan(dv)) {
                            out[i] = dv;
                            out_valid[i >> 6] |= (1ULL << (i & 63u));
                        }
                    }
                }
            }
        }

        // Single N-bit active bitset (718 KB for 5.74M pins, rewound on exit).
        uint64_t* __restrict active = ws.arena.alloc_array<uint64_t>(vwords, 64);
        if (!active) {
            ws.arena.pos = tmp_arena_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        std::memset(active, 0, vwords * sizeof(uint64_t));
        if (f_src->tier == kTierAllSpan && n_out > 0u) {
            for (size_t wi = 0; wi < vwords; ++wi) active[wi] = ~0ULL;
            if ((n_out & 63u) != 0u) active[vwords - 1u] = (1ULL << (n_out & 63u)) - 1ULL;
        } else if (f_src->tier != kTierEmpty && f_src->node_count > 0u) {
            if (f_src->nodes == nullptr && f_src->dense_bits != nullptr) {
                size_t copy_w = (vwords < f_src->dense_words) ? vwords : static_cast<size_t>(f_src->dense_words);
                std::memcpy(active, f_src->dense_bits, copy_w * sizeof(uint64_t));
                if ((n_out & 63u) != 0u) active[vwords - 1u] &= (1ULL << (n_out & 63u)) - 1ULL;
            } else if (f_src->nodes != nullptr) {
                for (uint32_t i = 0; i < f_src->node_count; ++i) {
                    uint32_t u = f_src->nodes[i];
                    if (u < n_out) active[u >> 6] |= (1ULL << (u & 63u));
                }
            }
        }

        const bool f64_weights = (!weight_col || (weight_col->elem_tag == kVecTagF64 && weight_col->f64_data != nullptr && !weight_col->f64_nan_as_null && weight_col->valid_ro_bytes == nullptr));
        const bool f32_nonnull_weights = (weight_col && weight_col->elem_tag == kVecTagF64 &&
                                          weight_col->f32_ro_data != nullptr && !weight_col->f32_nan_as_null &&
                                          !weight_col->valid_bits && weight_col->valid_ro_bytes == nullptr);
        const bool fast_weights = f64_weights || f32_nonnull_weights;
        const double* __restrict w_data = (weight_col && f64_weights) ? weight_col->f64_data : nullptr;
        const float* __restrict w_f32 = f32_nonnull_weights ? weight_col->f32_ro_data : nullptr;
        const bool has_w_fast = (w_data != nullptr || w_f32 != nullptr);
        const uint64_t* __restrict w_vbits = (weight_col && f64_weights) ? weight_col->valid_bits : nullptr;
        const uint32_t w_len = weight_col ? weight_col->length : 0u;
        const uint32_t row_off_len = rel->row_off_len;
        const uint32_t col_len = rel->col_tgt_len;
        const uint8_t tgt_w = (rel->tgt_node_width != 0u) ? rel->tgt_node_width : rel->node_id_width;
        const uint8_t eidx_w = rel->edge_idx_width;

        const bool csr_fast_u32 = (!tgt_mask && fast_weights && !w_vbits &&
                                   rel->csr_row_off_raw != nullptr && rel->csr_col_idx_raw != nullptr &&
                                   tgt_w == 4u && (eidx_w == 4u || eidx_w == 8u));
        const uint32_t* __restrict csr_ro32 = (csr_fast_u32 && eidx_w == 4u) ? reinterpret_cast<const uint32_t*>(rel->csr_row_off_raw) : nullptr;
        const uint64_t* __restrict csr_ro64 = (csr_fast_u32 && eidx_w == 8u) ? reinterpret_cast<const uint64_t*>(rel->csr_row_off_raw) : nullptr;
        const uint32_t* __restrict csr_ct32 = csr_fast_u32 ? reinterpret_cast<const uint32_t*>(rel->csr_col_idx_raw) : nullptr;

        uint64_t total_updates = 0ULL;

        if (!is_dag_rev) {
            if (csr_fast_u32) {
                if (is_min) {
                    for (uint32_t u = 0; u < n_out; ++u) {
                        if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                        const uint64_t e0_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u]) : csr_ro64[u];
                        const uint64_t e1_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u + 1u]) : csr_ro64[u + 1u];
                        if (e0_64 > e1_64 || e1_64 > static_cast<uint64_t>(col_len)) {
                            ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                        }
                        const uint32_t e0 = static_cast<uint32_t>(e0_64);
                        const uint32_t e1 = static_cast<uint32_t>(e1_64);
                        const size_t ui = u >> 6;
                        const uint64_t ubit = 1ULL << (u & 63u);
                        const bool u_active = (((active[ui] & out_valid[ui]) & ubit) != 0ULL) && !std::isnan(out[u]);
                        if (!u_active) {
                            for (uint32_t e = e0; e < e1; ++e) {
                                if (csr_ct32[e] <= u) {
                                    ws.arena.pos = tmp_arena_mark;
                                    ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                                    VM_DISPATCH();
                                }
                            }
                            continue;
                        }
                        const double du = out[u];
                        for (uint32_t e = e0; e < e1; ++e) {
                            const uint32_t v = csr_ct32[e];
                            if (v <= u) {
                                ws.arena.pos = tmp_arena_mark;
                                ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                                VM_DISPATCH();
                            }
                            if (v >= n_out) continue;
                            if (has_w_fast && e >= w_len) continue;
                            const double cand = du + (w_data ? w_data[e] : (w_f32 ? static_cast<double>(w_f32[e]) : 1.0));
                            if (std::isnan(cand)) continue;
                            const size_t vi = v >> 6;
                            const uint64_t vbit = 1ULL << (v & 63u);
                            if ((out_valid[vi] & vbit) == 0ULL || cand < out[v] || std::isnan(out[v])) {
                                out[v] = cand;
                                out_valid[vi] |= vbit;
                                active[vi] |= vbit;
                                ++total_updates;
                            } else if (cand == out[v]) {
                                out[v] = p1_ieee_min_f64(out[v], cand);
                            }
                        }
                    }
                } else {
                    for (uint32_t u = 0; u < n_out; ++u) {
                        if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                        const uint64_t e0_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u]) : csr_ro64[u];
                        const uint64_t e1_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u + 1u]) : csr_ro64[u + 1u];
                        if (e0_64 > e1_64 || e1_64 > static_cast<uint64_t>(col_len)) {
                            ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                        }
                        const uint32_t e0 = static_cast<uint32_t>(e0_64);
                        const uint32_t e1 = static_cast<uint32_t>(e1_64);
                        const size_t ui = u >> 6;
                        const uint64_t ubit = 1ULL << (u & 63u);
                        const bool u_active = (((active[ui] & out_valid[ui]) & ubit) != 0ULL) && !std::isnan(out[u]);
                        if (!u_active) {
                            for (uint32_t e = e0; e < e1; ++e) {
                                if (csr_ct32[e] <= u) {
                                    ws.arena.pos = tmp_arena_mark;
                                    ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                                    VM_DISPATCH();
                                }
                            }
                            continue;
                        }
                        const double du = out[u];
                        for (uint32_t e = e0; e < e1; ++e) {
                            const uint32_t v = csr_ct32[e];
                            if (v <= u) {
                                ws.arena.pos = tmp_arena_mark;
                                ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                                VM_DISPATCH();
                            }
                            if (v >= n_out) continue;
                            if (has_w_fast && e >= w_len) continue;
                            const double cand = du + (w_data ? w_data[e] : (w_f32 ? static_cast<double>(w_f32[e]) : 1.0));
                            if (std::isnan(cand)) continue;
                            const size_t vi = v >> 6;
                            const uint64_t vbit = 1ULL << (v & 63u);
                            if ((out_valid[vi] & vbit) == 0ULL || cand > out[v] || std::isnan(out[v])) {
                                out[v] = cand;
                                out_valid[vi] |= vbit;
                                active[vi] |= vbit;
                                ++total_updates;
                            } else if (cand == out[v]) {
                                out[v] = p1_ieee_max_f64(out[v], cand);
                            }
                        }
                    }
                }
            } else {
                for (uint32_t u = 0; u < n_out; ++u) {
                    if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                    const uint32_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                    if (e0 > e1 || e1 > col_len) {
                        ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                    }
                    const size_t ui = u >> 6;
                    const uint64_t ubit = 1ULL << (u & 63u);
                    const bool u_active = (((active[ui] & out_valid[ui]) & ubit) != 0ULL) && !std::isnan(out[u]);
                    if (!u_active) {
                        for (uint32_t e = e0; e < e1; ++e) {
                            if (rel->csr_col_tgt(e) <= static_cast<uint64_t>(u)) {
                                ws.arena.pos = tmp_arena_mark;
                                ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                                VM_DISPATCH();
                            }
                        }
                        continue;
                    }
                    const double du = out[u];
                    for (uint32_t e = e0; e < e1; ++e) {
                        const uint64_t v64 = rel->csr_col_tgt(e);
                        if (v64 <= static_cast<uint64_t>(u)) {
                            ws.arena.pos = tmp_arena_mark;
                            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                            VM_DISPATCH();
                        }
                        if (v64 >= static_cast<uint64_t>(n_out)) continue;
                        const uint32_t v = static_cast<uint32_t>(v64);
                        if (tgt_mask && !tgt_mask->contains_1bit(v)) continue;
                        if (weight_col && (e >= weight_col->length || !weight_col->is_valid_at(e))) continue;
                        const double ew = weight_col ? p2_read_numeric_as_f64(*weight_col, e) : 1.0;
                        const double cand = du + ew;
                        if (std::isnan(cand)) continue;
                        const size_t vi = v >> 6;
                        const uint64_t vbit = 1ULL << (v & 63u);
                        const bool has = (out_valid[vi] & vbit) != 0ULL;
                        const bool improves = !has || std::isnan(out[v]) || (is_min ? (cand < out[v]) : (cand > out[v]));
                        if (improves) {
                            out[v] = cand;
                            out_valid[vi] |= vbit;
                            active[vi] |= vbit;
                            ++total_updates;
                        } else if (cand == out[v]) {
                            out[v] = is_min ? p1_ieee_min_f64(out[v], cand) : p1_ieee_max_f64(out[v], cand);
                        }
                    }
                }
            }
        } else {
            // subop 14: rev_min_plus_dag (CSR pull u = N-1 .. 0)
            if (csr_fast_u32) {
                for (uint32_t u = n_out; u-- > 0u; ) {
                    if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                    const uint64_t e0_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u]) : csr_ro64[u];
                    const uint64_t e1_64 = csr_ro32 ? static_cast<uint64_t>(csr_ro32[u + 1u]) : csr_ro64[u + 1u];
                    if (e0_64 > e1_64 || e1_64 > static_cast<uint64_t>(col_len)) {
                        ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                    }
                    const uint32_t e0 = static_cast<uint32_t>(e0_64);
                    const uint32_t e1 = static_cast<uint32_t>(e1_64);
                    bool has_best = false;
                    double best_u = 0.0;
                    for (uint32_t e = e0; e < e1; ++e) {
                        const uint32_t v = csr_ct32[e];
                        if (v <= u) {
                            ws.arena.pos = tmp_arena_mark;
                            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                            VM_DISPATCH();
                        }
                        if (v >= n_out) continue;
                        const size_t vi = v >> 6;
                        const uint64_t vbit = 1ULL << (v & 63u);
                        if (((active[vi] & out_valid[vi]) & vbit) == 0ULL) continue;
                        const double dv = out[v];
                        if (std::isnan(dv)) continue;
                        if (has_w_fast && e >= w_len) continue;
                        const double cand = dv + (w_data ? w_data[e] : (w_f32 ? static_cast<double>(w_f32[e]) : 1.0));
                        if (std::isnan(cand)) continue;
                        if (!has_best) { best_u = cand; has_best = true; }
                        else { best_u = p1_ieee_min_f64(best_u, cand); }
                    }
                    if (has_best) {
                        const size_t ui = u >> 6;
                        const uint64_t ubit = 1ULL << (u & 63u);
                        if ((out_valid[ui] & ubit) == 0ULL || best_u < out[u] || std::isnan(out[u])) {
                            out[u] = best_u;
                            out_valid[ui] |= ubit;
                            active[ui] |= ubit;
                            ++total_updates;
                        } else if (best_u == out[u]) {
                            out[u] = p1_ieee_min_f64(out[u], best_u);
                        }
                    }
                }
            } else {
                for (uint32_t u = n_out; u-- > 0u; ) {
                    if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                    const uint32_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                    if (e0 > e1 || e1 > col_len) {
                        ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
                    }
                    bool has_best = false;
                    double best_u = 0.0;
                    for (uint32_t e = e0; e < e1; ++e) {
                        const uint64_t v64 = rel->csr_col_tgt(e);
                        if (v64 <= static_cast<uint64_t>(u)) {
                            ws.arena.pos = tmp_arena_mark;
                            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                            VM_DISPATCH();
                        }
                        if (v64 >= static_cast<uint64_t>(n_out)) continue;
                        const uint32_t v = static_cast<uint32_t>(v64);
                        const size_t vi = v >> 6;
                        const uint64_t vbit = 1ULL << (v & 63u);
                        if (((active[vi] & out_valid[vi]) & vbit) == 0ULL) continue;
                        const double dv = out[v];
                        if (std::isnan(dv)) continue;
                        if (weight_col && (e >= weight_col->length || !weight_col->is_valid_at(e))) continue;
                        const double ew = weight_col ? p2_read_numeric_as_f64(*weight_col, e) : 1.0;
                        const double cand = dv + ew;
                        if (std::isnan(cand)) continue;
                        if (!has_best) { best_u = cand; has_best = true; }
                        else { best_u = p1_ieee_min_f64(best_u, cand); }
                    }
                    if (has_best && (!tgt_mask || tgt_mask->contains_1bit(u))) {
                        const size_t ui = u >> 6;
                        const uint64_t ubit = 1ULL << (u & 63u);
                        if ((out_valid[ui] & ubit) == 0ULL || best_u < out[u] || std::isnan(out[u])) {
                            out[u] = best_u;
                            out_valid[ui] |= ubit;
                            active[ui] |= ubit;
                            ++total_updates;
                        } else if (best_u == out[u]) {
                            out[u] = p1_ieee_min_f64(out[u], best_u);
                        }
                    }
                }
            }
        }

        ws.arena.pos = tmp_arena_mark;
        ws.v_regs[dst] = ov;
        ws.set_zf(total_updates == 0ULL);
        ws.state.pc += 1u;
        VM_DISPATCH();
    }

    // Streaming forward SpMV path (!is_rev): avoids materializing an O(E) SpmvEdge array in arena.
    if (!is_rev) {
        const uint32_t row_off_len = rel->row_off_len;
        const uint32_t col_len = rel->col_tgt_len;

        if (subop == 7u) { // .fwd_first_src
            const uint32_t* src_ids = nullptr; uint32_t src_len = 0u;
            if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
            int64_t* out = (n_out > 0u) ? ws.arena.alloc_array<int64_t>(n_out, 8) : nullptr;
            uint64_t* valid = ws.arena.alloc_array<uint64_t>(vwords, 8);
            auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
            if ((n_out > 0u && !out) || !valid || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
            std::memset(valid, 0, vwords * sizeof(uint64_t));
            uint32_t hits = 0u;
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t u = src_ids[i];
                if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                uint64_t u64 = static_cast<uint64_t>(u);
                uint32_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                if (e0 > e1 || e1 > col_len) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                for (uint32_t e = e0; e < e1; ++e) {
                    uint64_t v64 = rel->csr_col_tgt(e);
                    if (v64 >= static_cast<uint64_t>(n_out)) continue;
                    uint32_t v = static_cast<uint32_t>(v64);
                    if (tgt_mask && !tgt_mask->contains_1bit(v)) continue;
                    bool has = ((valid[v >> 6] >> (v & 63u)) & 1ULL) != 0ULL;
                    if (!has) {
                        out[v] = static_cast<int64_t>(u64);
                        valid[v >> 6] |= (1ULL << (v & 63u));
                        ++hits;
                    } else if (u64 < static_cast<uint64_t>(out[v])) {
                        out[v] = static_cast<int64_t>(u64);
                    }
                }
            }
            new (ov) VmVector();
            ov->elem_tag = kVecTagU64; ov->length = n_out; ov->i64_data = out; ov->valid_bits = valid;
            ws.v_regs[dst] = ov;
            ws.set_zf(hits == 0u);
            ws.state.pc += 1u;
            VM_DISPATCH();
        }

        bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;
        bool scalar_valid = scalar_rhs && ws.is_r_valid(s2);
        double scalar_val = scalar_valid ? p1_bits_to_f64(ws.read_r_raw(s2)) : std::numeric_limits<double>::quiet_NaN();
        const VmVector* rv = nullptr;
        if (!scalar_rhs) {
            rv = ws.v_regs[s2];
            if (!rv || !p2_is_numeric_vec(rv)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
            if (rv->length < n_in) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
        }

        if (subop == 8u) { // .fwd_argmin_plus
            const uint32_t* src_ids = nullptr; uint32_t src_len = 0u;
            if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
            double* rhs_snap = nullptr;
            uint8_t* rhs_snap_valid = nullptr;
            bool direct_f64_rhs = (!scalar_rhs && rv->elem_tag == kVecTagF64);
            if (!scalar_rhs && !direct_f64_rhs && rv->length > 0u) {
                rhs_snap = ws.arena.alloc_array<double>(rv->length, 8);
                rhs_snap_valid = ws.arena.alloc_array<uint8_t>(rv->length, 8);
                if (!rhs_snap || !rhs_snap_valid) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
                for (uint32_t i = 0; i < rv->length; ++i) {
                    if (rv->is_valid_at(i)) {
                        rhs_snap_valid[i] = 1u;
                        rhs_snap[i] = p2_read_numeric_as_f64(*rv, i);
                    } else {
                        rhs_snap_valid[i] = 0u;
                    }
                }
            }
            double* best_cost = (n_out > 0u) ? ws.arena.alloc_array<double>(n_out, 8) : nullptr;
            int64_t* best_src = (n_out > 0u) ? ws.arena.alloc_array<int64_t>(n_out, 8) : nullptr;
            uint64_t* valid = ws.arena.alloc_array<uint64_t>(vwords, 8);
            auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
            if ((n_out > 0u && (!best_cost || !best_src)) || !valid || !ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
            std::memset(valid, 0, vwords * sizeof(uint64_t));
            uint32_t hits = 0u;
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t u = src_ids[i];
                if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                bool u_ok = scalar_rhs ? scalar_valid : (u < n_in && (direct_f64_rhs ? rv->is_valid_at(u) : rhs_snap_valid[u] != 0u));
                if (!u_ok) continue;
                double du = scalar_rhs ? scalar_val : (direct_f64_rhs ? rv->read_f64_at(u) : rhs_snap[u]);
                uint64_t u64 = static_cast<uint64_t>(u);
                uint32_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                if (e0 > e1 || e1 > col_len) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                for (uint32_t e = e0; e < e1; ++e) {
                    uint64_t v64 = rel->csr_col_tgt(e);
                    if (v64 >= static_cast<uint64_t>(n_out)) continue;
                    uint32_t v = static_cast<uint32_t>(v64);
                    if (tgt_mask && !tgt_mask->contains_1bit(v)) continue;
                    if (weight_col && (e >= weight_col->length || !weight_col->is_valid_at(e))) continue;
                    double ew = weight_col ? p2_read_numeric_as_f64(*weight_col, e) : 1.0;
                    double c = du + ew;
                    if (std::isnan(c)) continue;
                    bool has = ((valid[v >> 6] >> (v & 63u)) & 1ULL) != 0ULL;
                    if (!has) {
                        best_cost[v] = c;
                        best_src[v] = static_cast<int64_t>(u64);
                        valid[v >> 6] |= (1ULL << (v & 63u));
                        ++hits;
                    } else if (c < best_cost[v] || (c == best_cost[v] && u64 < static_cast<uint64_t>(best_src[v]))) {
                        best_cost[v] = c;
                        best_src[v] = static_cast<int64_t>(u64);
                    }
                }
            }
            new (ov) VmVector();
            ov->elem_tag = kVecTagU64; ov->length = n_out; ov->i64_data = best_src; ov->valid_bits = valid;
            ws.v_regs[dst] = ov;
            ws.set_zf(hits == 0u);
            ws.state.pc += 1u;
            VM_DISPATCH();
        }

        const VmVector* dv = nullptr;
        if ((flags & FLAG_ACCUM) != 0u) {
            dv = ws.v_regs[dst];
            if (!dv) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
            if (dv->elem_tag != kVecTagF64 || dv->length != n_out) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
        }

        bool is_plus_times = (subop == 0u);
        VmVector* ov = ws.acquire_spmv_f64_vec(n_out, vwords);
        if (!ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        const size_t tmp_arena_mark = ws.arena.pos;

        const uint32_t* src_ids = nullptr; uint32_t src_len = 0u;
        if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        double* rhs_snap = nullptr;
        uint8_t* rhs_snap_valid = nullptr;
        // Safe even when dst == s2 because acquire_spmv_f64_vec never returns a referenced vector.
        bool direct_f64_rhs = (!scalar_rhs && rv->elem_tag == kVecTagF64);
        if (!scalar_rhs && !direct_f64_rhs && rv->length > 0u) {
            rhs_snap = ws.arena.alloc_array<double>(rv->length, 8);
            rhs_snap_valid = ws.arena.alloc_array<uint8_t>(rv->length, 8);
            if (!rhs_snap || !rhs_snap_valid) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
            for (uint32_t i = 0; i < rv->length; ++i) {
                if (rv->is_valid_at(i)) {
                    rhs_snap_valid[i] = 1u;
                    rhs_snap[i] = p2_read_numeric_as_f64(*rv, i);
                } else {
                    rhs_snap_valid[i] = 0u;
                }
            }
        }

        double* out = ov->f64_data;
        uint64_t* out_valid = ov->valid_bits;
        std::memset(out_valid, 0, vwords * sizeof(uint64_t));

        if (dv != nullptr) {
            if (dv->f64_data != nullptr && !dv->f64_nan_as_null && dv->valid_ro_bytes == nullptr) {
                if (n_out > 0u) std::memcpy(out, dv->f64_data, static_cast<size_t>(n_out) * sizeof(double));
                if (dv->valid_bits == nullptr) {
                    for (uint32_t i = 0; i < n_out; ++i) out_valid[i >> 6] |= (1ULL << (i & 63u));
                } else {
                    std::memcpy(out_valid, dv->valid_bits, vwords * sizeof(uint64_t));
                }
            } else {
                for (uint32_t i = 0; i < n_out; ++i) {
                    if (dv->is_valid_at(i)) {
                        out[i] = dv->read_f64_at(i);
                        out_valid[i >> 6] |= (1ULL << (i & 63u));
                    } else {
                        out[i] = 0.0;
                    }
                }
            }
        } else if (is_plus_times) {
            if (n_out > 0u) std::memset(out, 0, static_cast<size_t>(n_out) * sizeof(double));
            for (size_t wi = 0; wi < vwords; ++wi) out_valid[wi] = ~0ULL;
            if ((n_out & 63u) != 0u) out_valid[vwords - 1u] = (1ULL << (n_out & 63u)) - 1ULL;
            else if (n_out == 0u) out_valid[0] = 0ULL;
        }

        uint32_t hits = 0u;
        const bool f64_w = (!weight_col || (weight_col->elem_tag == kVecTagF64 && weight_col->f64_data != nullptr && !weight_col->f64_nan_as_null && weight_col->valid_ro_bytes == nullptr));
        const uint8_t tgt_w = (rel->tgt_node_width != 0u) ? rel->tgt_node_width : rel->node_id_width;
        const uint8_t eidx_w = rel->edge_idx_width;
        const bool fast_csr_u32 = (!tgt_mask && f64_w && rel->csr_row_off_raw != nullptr &&
                                   rel->csr_col_idx_raw != nullptr && tgt_w == 4u &&
                                   (eidx_w == 4u || eidx_w == 8u));

        if (subop == 0u && !tgt_mask && f64_w) {
            const double* w_data = weight_col ? weight_col->f64_data : nullptr;
            const uint64_t* w_vbits = weight_col ? weight_col->valid_bits : nullptr;
            const uint32_t w_len = weight_col ? weight_col->length : 0u;
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t u = src_ids[i];
                if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                bool u_ok = scalar_rhs ? scalar_valid : (u < n_in && (direct_f64_rhs ? rv->is_valid_at(u) : rhs_snap_valid[u] != 0u));
                if (!u_ok) continue;
                double ru = scalar_rhs ? scalar_val : (direct_f64_rhs ? rv->read_f64_at(u) : rhs_snap[u]);
                if (std::isnan(ru)) continue;
                uint32_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                if (e0 > e1 || e1 > col_len) { ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                for (uint32_t e = e0; e < e1; ++e) {
                    uint64_t v64 = rel->csr_col_tgt(e);
                    if (v64 >= static_cast<uint64_t>(n_out)) continue;
                    uint32_t v = static_cast<uint32_t>(v64);
                    double ew = 1.0;
                    if (w_data) {
                        if (e >= w_len || (w_vbits && (((w_vbits[e >> 6] >> (e & 63u)) & 1ULL) == 0ULL))) continue;
                        ew = w_data[e];
                    }
                    double contrib = ru * ew;
                    if (std::isnan(contrib)) continue;
                    ++hits;
                    uint64_t bit = 1ULL << (v & 63u);
                    size_t wi = v >> 6;
                    double prev = (out_valid[wi] & bit) ? out[v] : 0.0;
                    out[v] = prev + contrib;
                    out_valid[wi] |= bit;
                }
            }
        } else if ((subop == 2u || subop == 4u) && fast_csr_u32) {
            const double* __restrict w_data = weight_col ? weight_col->f64_data : nullptr;
            const uint64_t* __restrict w_vbits = weight_col ? weight_col->valid_bits : nullptr;
            const uint32_t w_len = weight_col ? weight_col->length : 0u;
            const uint32_t* __restrict ro32 = (eidx_w == 4u) ? reinterpret_cast<const uint32_t*>(rel->csr_row_off_raw) : nullptr;
            const uint64_t* __restrict ro64 = (eidx_w == 8u) ? reinterpret_cast<const uint64_t*>(rel->csr_row_off_raw) : nullptr;
            const uint32_t* __restrict ct32 = reinterpret_cast<const uint32_t*>(rel->csr_col_idx_raw);
            const bool is_min = (subop == 2u);
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t u = src_ids[i];
                if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                bool u_ok = scalar_rhs ? scalar_valid : (u < n_in && (direct_f64_rhs ? rv->is_valid_at(u) : rhs_snap_valid[u] != 0u));
                if (!u_ok) continue;
                double ru = scalar_rhs ? scalar_val : (direct_f64_rhs ? rv->read_f64_at(u) : rhs_snap[u]);
                if (std::isnan(ru)) continue;
                uint64_t e0_64 = ro32 ? static_cast<uint64_t>(ro32[u]) : ro64[u];
                uint64_t e1_64 = ro32 ? static_cast<uint64_t>(ro32[u + 1u]) : ro64[u + 1u];
                if (e0_64 > e1_64 || e1_64 > static_cast<uint64_t>(col_len)) { ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                uint32_t e0 = static_cast<uint32_t>(e0_64);
                uint32_t e1 = static_cast<uint32_t>(e1_64);
                for (uint32_t e = e0; e < e1; ++e) {
                    uint32_t v = ct32[e];
                    if (v >= n_out) continue;
                    double ew = 1.0;
                    if (w_data) {
                        if (e >= w_len || (w_vbits && (((w_vbits[e >> 6] >> (e & 63u)) & 1ULL) == 0ULL))) continue;
                        ew = w_data[e];
                    }
                    double contrib = ru + ew;
                    if (std::isnan(contrib)) continue;
                    ++hits;
                    const size_t wi = v >> 6;
                    const uint64_t bit = 1ULL << (v & 63u);
                    const bool has = (out_valid[wi] & bit) != 0ULL;
                    out[v] = has ? (is_min ? p1_ieee_min_f64(out[v], contrib) : p1_ieee_max_f64(out[v], contrib)) : contrib;
                    out_valid[wi] |= bit;
                }
            }
        } else {
            for (uint32_t i = 0; i < src_len; ++i) {
                uint32_t u = src_ids[i];
                if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                bool u_ok = scalar_rhs ? scalar_valid : (u < n_in && (direct_f64_rhs ? rv->is_valid_at(u) : rhs_snap_valid[u] != 0u));
                if (!u_ok) continue;
                double ru = scalar_rhs ? scalar_val : (direct_f64_rhs ? rv->read_f64_at(u) : rhs_snap[u]);
                uint32_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                if (e0 > e1 || e1 > col_len) { ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                for (uint32_t e = e0; e < e1; ++e) {
                    uint64_t v64 = rel->csr_col_tgt(e);
                    if (v64 >= static_cast<uint64_t>(n_out)) continue;
                    uint32_t v = static_cast<uint32_t>(v64);
                    if (tgt_mask && !tgt_mask->contains_1bit(v)) continue;
                    if (weight_col && (e >= weight_col->length || !weight_col->is_valid_at(e))) continue;
                    double ew = weight_col ? p2_read_numeric_as_f64(*weight_col, e) : 1.0;
                    double contrib = ru;
                    if (subop == 0u || subop == 5u) contrib = ru * ew;
                    else if (subop == 2u || subop == 4u) contrib = ru + ew;
                    else if (subop == 6u) contrib = p1_ieee_max_f64(ru, ew);
                    if (std::isnan(contrib)) continue;
                    ++hits;
                    bool has = ((out_valid[v >> 6] >> (v & 63u)) & 1ULL) != 0ULL;
                    if (subop == 0u) {
                        double prev = has ? out[v] : 0.0;
                        out[v] = prev + contrib;
                        out_valid[v >> 6] |= (1ULL << (v & 63u));
                    } else if (subop == 2u || subop == 6u) {
                        out[v] = has ? p1_ieee_min_f64(out[v], contrib) : contrib;
                        out_valid[v >> 6] |= (1ULL << (v & 63u));
                    } else if (subop == 4u || subop == 5u) {
                        out[v] = has ? p1_ieee_max_f64(out[v], contrib) : contrib;
                        out_valid[v >> 6] |= (1ULL << (v & 63u));
                    }
                }
            }
        }

        if (subop == 0u) {
            for (uint32_t i = 0; i < n_out; ++i) {
                size_t wi = i >> 6;
                uint64_t bit = 1ULL << (i & 63u);
                if ((out_valid[wi] & bit) != 0ULL && std::isnan(out[i])) {
                    out[i] = 0.0;
                    out_valid[wi] &= ~bit;
                }
            }
        }

        ws.arena.pos = tmp_arena_mark;
        ws.v_regs[dst] = ov;
        ws.set_zf(hits == 0u);
        ws.state.pc += 1u;
        VM_DISPATCH();
    }

    // Streaming reverse SpMV path (is_rev: subop == 1 rev_plus_times, subop == 3 rev_min_plus) directly over CSC
    bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;
    bool scalar_valid = scalar_rhs && ws.is_r_valid(s2);
    double scalar_val = scalar_valid ? p1_bits_to_f64(ws.read_r_raw(s2)) : std::numeric_limits<double>::quiet_NaN();
    const VmVector* rv = nullptr;
    if (!scalar_rhs) {
        rv = ws.v_regs[s2];
        if (!rv || !p2_is_numeric_vec(rv)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
        if (rv->length < n_in) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
    }
    const VmVector* dv = nullptr;
    if ((flags & FLAG_ACCUM) != 0u) {
        dv = ws.v_regs[dst];
        if (!dv) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
        if (dv->elem_tag != kVecTagF64 || dv->length != n_out) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
    }

    bool is_plus_times = (subop == 1u);
    VmVector* ov = ws.acquire_spmv_f64_vec(n_out, vwords);
    if (!ov) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    const size_t tmp_arena_mark = ws.arena.pos;

    const uint32_t* src_ids = nullptr; uint32_t src_len = 0u;
    if (!f_src->materialize_1bit(ws.arena, &src_ids, &src_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

    double* rhs_snap = nullptr;
    uint8_t* rhs_snap_valid = nullptr;
    // Safe even when dst == s2 because acquire_spmv_f64_vec never returns a referenced vector.
    bool direct_f64_rhs = (!scalar_rhs && rv->elem_tag == kVecTagF64);
    if (!scalar_rhs && !direct_f64_rhs && rv->length > 0u) {
        rhs_snap = ws.arena.alloc_array<double>(rv->length, 8);
        rhs_snap_valid = ws.arena.alloc_array<uint8_t>(rv->length, 8);
        if (!rhs_snap || !rhs_snap_valid) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        for (uint32_t i = 0; i < rv->length; ++i) {
            if (rv->is_valid_at(i)) {
                rhs_snap_valid[i] = 1u;
                rhs_snap[i] = p2_read_numeric_as_f64(*rv, i);
            } else {
                rhs_snap_valid[i] = 0u;
            }
        }
    }

    double* out = ov->f64_data;
    uint64_t* out_valid = ov->valid_bits;
    std::memset(out_valid, 0, vwords * sizeof(uint64_t));

    if (dv != nullptr) {
        if (dv->f64_data != nullptr && !dv->f64_nan_as_null && dv->valid_ro_bytes == nullptr) {
            if (n_out > 0u) std::memcpy(out, dv->f64_data, static_cast<size_t>(n_out) * sizeof(double));
            if (dv->valid_bits == nullptr) {
                for (uint32_t i = 0; i < n_out; ++i) out_valid[i >> 6] |= (1ULL << (i & 63u));
            } else {
                std::memcpy(out_valid, dv->valid_bits, vwords * sizeof(uint64_t));
            }
        } else {
            for (uint32_t i = 0; i < n_out; ++i) {
                if (dv->is_valid_at(i)) {
                    out[i] = dv->read_f64_at(i);
                    out_valid[i >> 6] |= (1ULL << (i & 63u));
                } else {
                    out[i] = 0.0;
                }
            }
        }
    } else if (is_plus_times) {
        if (n_out > 0u) std::memset(out, 0, static_cast<size_t>(n_out) * sizeof(double));
        for (size_t wi = 0; wi < vwords; ++wi) out_valid[wi] = ~0ULL;
        if ((n_out & 63u) != 0u) out_valid[vwords - 1u] = (1ULL << (n_out & 63u)) - 1ULL;
        else if (n_out == 0u) out_valid[0] = 0ULL;
    }

    uint32_t hits = 0u;
    const uint32_t csc_rows = rel->csc_row_off_len;
    const uint32_t col_len = rel->col_tgt_len;
    const bool f64_w = (!weight_col || (weight_col->elem_tag == kVecTagF64 && weight_col->f64_data != nullptr && !weight_col->f64_nan_as_null && weight_col->valid_ro_bytes == nullptr));
    const uint8_t src_w = (rel->src_node_width != 0u) ? rel->src_node_width : rel->node_id_width;
    const uint8_t eidx_w = rel->edge_idx_width;
    const bool fast_csc_u32 = (subop == 3u && !tgt_mask && f64_w &&
                               rel->csc_row_off_raw != nullptr && rel->csc_col_idx_raw != nullptr &&
                               (!weight_col || rel->csc_edge_id_raw != nullptr) &&
                               src_w == 4u && (eidx_w == 4u || eidx_w == 8u));

    if (fast_csc_u32) {
        const double* __restrict w_data = weight_col ? weight_col->f64_data : nullptr;
        const uint64_t* __restrict w_vbits = weight_col ? weight_col->valid_bits : nullptr;
        const uint32_t w_len = weight_col ? weight_col->length : 0u;
        const uint32_t* __restrict cro32 = (eidx_w == 4u) ? reinterpret_cast<const uint32_t*>(rel->csc_row_off_raw) : nullptr;
        const uint64_t* __restrict cro64 = (eidx_w == 8u) ? reinterpret_cast<const uint64_t*>(rel->csc_row_off_raw) : nullptr;
        const uint32_t* __restrict cs32 = reinterpret_cast<const uint32_t*>(rel->csc_col_idx_raw);
        const uint32_t* __restrict eid32 = (w_data && eidx_w == 4u) ? reinterpret_cast<const uint32_t*>(rel->csc_edge_id_raw) : nullptr;
        const uint64_t* __restrict eid64 = (w_data && eidx_w == 8u) ? reinterpret_cast<const uint64_t*>(rel->csc_edge_id_raw) : nullptr;
        for (uint32_t i = 0; i < src_len; ++i) {
            uint32_t v = src_ids[i];
            if (csc_rows == 0u || v >= csc_rows - 1u) continue;
            bool v_ok = scalar_rhs ? scalar_valid : (v < n_in && (direct_f64_rhs ? rv->is_valid_at(v) : rhs_snap_valid[v] != 0u));
            if (!v_ok) continue;
            double rv_val = scalar_rhs ? scalar_val : (direct_f64_rhs ? rv->read_f64_at(v) : rhs_snap[v]);
            if (std::isnan(rv_val)) continue;
            uint64_t p0_64 = cro32 ? static_cast<uint64_t>(cro32[v]) : cro64[v];
            uint64_t p1_64 = cro32 ? static_cast<uint64_t>(cro32[v + 1u]) : cro64[v + 1u];
            if (p0_64 > p1_64 || p1_64 > static_cast<uint64_t>(col_len)) { ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
            uint32_t p0 = static_cast<uint32_t>(p0_64);
            uint32_t p1 = static_cast<uint32_t>(p1_64);
            for (uint32_t p = p0; p < p1; ++p) {
                uint32_t u = cs32[p];
                if (u >= n_out) continue;
                double ew = 1.0;
                if (w_data) {
                    uint32_t e = eid32 ? eid32[p] : static_cast<uint32_t>(eid64[p]);
                    if (e >= w_len || (w_vbits && (((w_vbits[e >> 6] >> (e & 63u)) & 1ULL) == 0ULL))) continue;
                    ew = w_data[e];
                }
                double contrib = rv_val + ew;
                if (std::isnan(contrib)) continue;
                ++hits;
                const size_t wi = u >> 6;
                const uint64_t bit = 1ULL << (u & 63u);
                const bool has = (out_valid[wi] & bit) != 0ULL;
                out[u] = has ? p1_ieee_min_f64(out[u], contrib) : contrib;
                out_valid[wi] |= bit;
            }
        }
    } else {
        for (uint32_t i = 0; i < src_len; ++i) {
            uint32_t v = src_ids[i];
            if (csc_rows == 0u || v >= csc_rows - 1u) continue;
            bool v_ok = scalar_rhs ? scalar_valid : (v < n_in && (direct_f64_rhs ? rv->is_valid_at(v) : rhs_snap_valid[v] != 0u));
            if (!v_ok) continue;
            double rv_val = scalar_rhs ? scalar_val : (direct_f64_rhs ? rv->read_f64_at(v) : rhs_snap[v]);
            uint32_t p0 = rel->csc_row_off(v), p1 = rel->csc_row_off(v + 1u);
            if (p0 > p1 || p1 > col_len) { ws.arena.pos = tmp_arena_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
            for (uint32_t p = p0; p < p1; ++p) {
                uint64_t u64 = rel->csc_col_src(p);
                if (u64 >= static_cast<uint64_t>(n_out)) continue;
                uint32_t u = static_cast<uint32_t>(u64);
                if (tgt_mask && !tgt_mask->contains_1bit(u)) continue;
                uint32_t e = rel->csc_edge_id(p);
                if (weight_col && (e >= weight_col->length || !weight_col->is_valid_at(e))) continue;
                double ew = weight_col ? p2_read_numeric_as_f64(*weight_col, e) : 1.0;
                double contrib = (subop == 1u) ? (rv_val * ew) : (rv_val + ew);
                if (std::isnan(contrib)) continue;
                ++hits;
                bool has = ((out_valid[u >> 6] >> (u & 63u)) & 1ULL) != 0ULL;
                if (subop == 1u) {
                    double prev = has ? out[u] : 0.0;
                    out[u] = prev + contrib;
                    out_valid[u >> 6] |= (1ULL << (u & 63u));
                } else {
                    out[u] = has ? p1_ieee_min_f64(out[u], contrib) : contrib;
                    out_valid[u >> 6] |= (1ULL << (u & 63u));
                }
            }
        }
    }

    if (subop == 0u || subop == 1u) {
        for (uint32_t i = 0; i < n_out; ++i) {
            size_t wi = i >> 6;
            uint64_t bit = 1ULL << (i & 63u);
            if ((out_valid[wi] & bit) != 0ULL && std::isnan(out[i])) {
                out[i] = 0.0;
                out_valid[wi] &= ~bit;
            }
        }
    }

    ws.arena.pos = tmp_arena_mark;
    ws.v_regs[dst] = ov;
    ws.set_zf(hits == 0u);
    ws.state.pc += 1u;
    VM_DISPATCH();
}
