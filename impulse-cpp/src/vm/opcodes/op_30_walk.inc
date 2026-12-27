// Opcode 0x30: OP_WALK
VM_OP_CASE(WALK) {
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t dst = IMP_DST(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s3 = IMP_S3(w);
    const uint16_t rel_id = IMP_IMM16_LO(w);
    const uint16_t imm_hi = IMP_IMM16_HI(w);

    const VmRelView* rel = p3_get_rel(snap, ws, rel_id);
    if (!rel) VM_DISPATCH();
    const VmFrontier* f_src = p3_get_f1bit(ws, s1);
    if (!f_src) VM_DISPATCH();

    bool endo = (rel->src_dom == rel->tgt_dom);
    uint16_t in_dom  = (subop == 1u || subop == 9u) ? rel->tgt_dom : rel->src_dom;
    uint16_t out_dom = (subop == 1u || subop == 9u) ? rel->src_dom : rel->tgt_dom;
    bool needs_fwd = (subop == 0u || subop == 2u || subop == 3u || subop == 4u || subop == 7u);
    bool needs_rev = (subop == 1u || subop == 2u || subop == 5u || subop == 6u);
    if ((subop == 8u || subop == 9u) && !rel->has_coo) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    if (needs_fwd && rel->row_offsets == nullptr &&
        (rel->csr_row_off_raw == nullptr || (!rel->has_csr && (rel->has_csc || rel->has_coo)))) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    if (needs_rev && rel->csc_row_off_raw == nullptr) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    if ((subop >= 2u && subop <= 7u && !endo) || f_src->domain_id != in_dom) {
        ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH;
        VM_DISPATCH();
    }
    if (subop == 7u && imm_hi < 1u) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }

    const uint32_t* s_excl = nullptr;
    uint32_t s_excl_len = 0u;
    if ((flags & FLAG_MASKED_S3) != 0u) {
        const VmFrontier* fe = p3_get_f1bit(ws, s3);
        if (!fe) VM_DISPATCH();
        if (fe->domain_id != out_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        if (!fe->materialize_1bit(ws.arena, &s_excl, &s_excl_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    }
    const uint32_t* s_accum = nullptr;
    uint32_t s_accum_len = 0u;
    if ((flags & FLAG_ACCUM) != 0u) {
        const VmFrontier* fd = p3_get_f1bit(ws, dst);
        if (!fd) VM_DISPATCH();
        if (fd->domain_id != out_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        if (!fd->materialize_1bit(ws.arena, &s_accum, &s_accum_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    }

    const uint32_t* s_src = nullptr;
    uint32_t s_src_len = 0u;
    if (!f_src->materialize_1bit(ws.arena, &s_src, &s_src_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

    uint64_t out_card = (out_dom < snap->domain_count) ? snap->domain_cards[out_dom] : 0ULL;

    // COO forward / reverse walk (subop 8 = coo_fwd, subop 9 = coo_rev)
    if (subop == 8u || subop == 9u) {
        uint64_t in_card = (in_dom < snap->domain_count) ? snap->domain_cards[in_dom] : 0ULL;
        const uint32_t n_in = static_cast<uint32_t>(in_card);
        const uint32_t n_out = static_cast<uint32_t>(out_card);
        const size_t in_words = (static_cast<size_t>(n_in) + 63u) >> 6;
        const size_t out_words = (static_cast<size_t>(n_out) + 63u) >> 6;
        uint64_t* src_bits = (in_words > 0u) ? ws.arena.alloc_array<uint64_t>(in_words, 64) : nullptr;
        uint64_t* out_bits = (out_words > 0u) ? ws.arena.alloc_array<uint64_t>(out_words, 64) : nullptr;
        uint64_t* excl_bits = (s_excl_len > 0u && out_words > 0u) ? ws.arena.alloc_array<uint64_t>(out_words, 64) : nullptr;
        if ((in_words > 0u && !src_bits) || (out_words > 0u && !out_bits) || (s_excl_len > 0u && out_words > 0u && !excl_bits)) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        if (src_bits) {
            std::memset(src_bits, 0, in_words * sizeof(uint64_t));
            for (uint32_t i = 0; i < s_src_len; ++i) {
                uint32_t x = s_src[i];
                if (x < n_in) src_bits[x >> 6] |= (1ULL << (x & 63u));
            }
        }
        if (out_bits) std::memset(out_bits, 0, out_words * sizeof(uint64_t));
        if (excl_bits) {
            std::memset(excl_bits, 0, out_words * sizeof(uint64_t));
            for (uint32_t i = 0; i < s_excl_len; ++i) {
                uint32_t x = s_excl[i];
                if (x < n_out) excl_bits[x >> 6] |= (1ULL << (x & 63u));
            }
        }
        uint32_t vis_cnt = 0u;
        const uint32_t m = rel->coo_edge_count;
        if (src_bits && out_bits) {
            if (subop == 8u) {
                for (uint32_t i = 0; i < m; ++i) {
                    uint32_t u = static_cast<uint32_t>(rel->coo_src(i));
                    if (u < n_in && (src_bits[u >> 6] & (1ULL << (u & 63u)))) {
                        uint32_t v = static_cast<uint32_t>(rel->coo_tgt(i));
                        if (v < n_out && (!excl_bits || !(excl_bits[v >> 6] & (1ULL << (v & 63u))))) {
                            uint64_t bit = 1ULL << (v & 63u);
                            if ((out_bits[v >> 6] & bit) == 0ULL) { out_bits[v >> 6] |= bit; ++vis_cnt; }
                        }
                    }
                }
            } else {
                for (uint32_t i = 0; i < m; ++i) {
                    uint32_t v = static_cast<uint32_t>(rel->coo_tgt(i));
                    if (v < n_in && (src_bits[v >> 6] & (1ULL << (v & 63u)))) {
                        uint32_t u = static_cast<uint32_t>(rel->coo_src(i));
                        if (u < n_out && (!excl_bits || !(excl_bits[u >> 6] & (1ULL << (u & 63u))))) {
                            uint64_t bit = 1ULL << (u & 63u);
                            if ((out_bits[u >> 6] & bit) == 0ULL) { out_bits[u >> 6] |= bit; ++vis_cnt; }
                        }
                    }
                }
            }
        }
        if (out_bits && s_accum_len > 0u) {
            for (uint32_t i = 0; i < s_accum_len; ++i) {
                uint32_t x = s_accum[i];
                if (x < n_out) {
                    uint64_t bit = 1ULL << (x & 63u);
                    if ((out_bits[x >> 6] & bit) == 0ULL) { out_bits[x >> 6] |= bit; ++vis_cnt; }
                }
            }
        }
        uint32_t* out_ids = (vis_cnt > 0u) ? ws.arena.alloc_array<uint32_t>(vis_cnt, 64) : nullptr;
        if (vis_cnt > 0u && !out_ids) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        uint32_t pos = 0u;
        for (size_t wi = 0; wi < out_words; ++wi) {
            uint64_t word = out_bits[wi];
            while (word) {
                uint32_t b = static_cast<uint32_t>(std::countr_zero(word));
                out_ids[pos++] = static_cast<uint32_t>((wi << 6) + b);
                word &= word - 1ULL;
            }
        }
        ws.f_regs[dst].reset_empty(out_dom, out_card);
        if (pos > 0u) {
            ws.f_regs[dst].nodes = out_ids;
            ws.f_regs[dst].node_count = pos;
            ws.f_regs[dst].tier = compute_tier(ws.geometry, out_card, pos, false);
            ws.f_regs[dst].cached_card = (ws.f_regs[dst].tier == kTier0Inline || ws.f_regs[dst].tier == kTierAllSpan)
                ? static_cast<int64_t>(pos) : -1;
        }
        ws.set_f_init(dst, true);
        ws.set_zf(pos == 0u);
        ws.state.pc += 1u;
        VM_DISPATCH();
    }

    // Fast level-synchronous dense bitset BFS path for forward walks (subops 0, 3, 4, 7);
    // rewinds arena & falls back to sparse path on tight arena.
    if ((subop == 0u || subop == 3u || subop == 4u || subop == 7u) &&
        out_card > 0ULL && out_card <= static_cast<uint64_t>(UINT32_MAX)) {
        const uint32_t n_out = static_cast<uint32_t>(out_card);
        const size_t n_words = (static_cast<size_t>(n_out) + 63u) >> 6;
        const size_t saved_mark = ws.arena.pos;
        uint64_t* vis_bits = ws.arena.alloc_array<uint64_t>(n_words, 64);
        const size_t after_vis_mark = ws.arena.pos;
        uint64_t* excl_bits = (s_excl_len > 0u) ? ws.arena.alloc_array<uint64_t>(n_words, 64) : nullptr;
        uint64_t* cur_bits = (subop != 0u) ? ws.arena.alloc_array<uint64_t>(n_words, 64) : nullptr;
        uint64_t* next_bits = (subop != 0u) ? ws.arena.alloc_array<uint64_t>(n_words, 64) : nullptr;
        if (vis_bits && (s_excl_len == 0u || excl_bits) && (subop == 0u || (cur_bits && next_bits))) {
            std::memset(vis_bits, 0, n_words * sizeof(uint64_t));
            if (excl_bits) {
                std::memset(excl_bits, 0, n_words * sizeof(uint64_t));
                for (uint32_t i = 0; i < s_excl_len; ++i) {
                    uint32_t x = s_excl[i];
                    if (x < n_out) excl_bits[x >> 6] |= (1ULL << (x & 63u));
                }
            }
            const uint32_t row_off_len = rel->row_off_len;
            const uint64_t col_len = rel->col_tgt_len;
            const uint8_t tgt_w = (rel->tgt_node_width != 0u) ? rel->tgt_node_width : rel->node_id_width;
            const bool has_ro32 = (rel->csr_row_off_raw != nullptr && rel->edge_idx_width == 4u);
            const bool fast32_mmap = (has_ro32 && tgt_w == 4u);
            const bool fast16_mmap = (has_ro32 && tgt_w == 2u);
            const bool fast64_mmap = (has_ro32 && tgt_w == 8u);
            const uint32_t* __restrict ro32 = has_ro32 ? reinterpret_cast<const uint32_t*>(rel->csr_row_off_raw) : nullptr;
            const uint16_t* __restrict ct16 = fast16_mmap ? reinterpret_cast<const uint16_t*>(rel->csr_col_idx_raw) : nullptr;
            const uint32_t* __restrict ct32 = fast32_mmap ? reinterpret_cast<const uint32_t*>(rel->csr_col_idx_raw) : nullptr;
            const uint64_t* __restrict ct64 = fast64_mmap ? reinterpret_cast<const uint64_t*>(rel->csr_col_idx_raw) : nullptr;
            bool st_flag = ws.flag_st();
            uint32_t vis_cnt = 0u;
            bool oob_err = false;

            const bool can_dobfs_pull = (rel->has_csc && rel->csc_row_off_raw != nullptr &&
                                         rel->csc_col_idx_raw != nullptr && rel->src_dom == rel->tgt_dom &&
                                         n_out >= 1024u);
            const uint64_t last_word_mask = ((n_out & 63u) != 0u) ? ((1ULL << (n_out & 63u)) - 1ULL) : ~0ULL;

            auto expand_bitset_level = [&](size_t min_w, size_t max_w, uint32_t cur_cnt) {
                // Beamer DOBFS bottom-up pull pass when frontier is dense (> 5% of V) and CSC is available
                if (can_dobfs_pull && cur_cnt > (n_out / 20u)) {
                    const uint32_t csc_rows = rel->csc_row_off_len;
                    const uint32_t eff_dop = vm_effective_dop(ws.state.max_dop, ws.geometry.max_dop);
                    auto pull_range = [&](size_t w_lo, size_t w_hi, std::atomic<bool>* par_oob) noexcept {
                        for (size_t w = w_lo; w < w_hi; ++w) {
                            uint64_t blocked = vis_bits[w] | (excl_bits ? excl_bits[w] : 0ULL);
                            uint64_t unvis = ~blocked;
                            if (w + 1u == n_words) unvis &= last_word_mask;
                            if (!unvis) continue;
                            const uint32_t base = static_cast<uint32_t>(w << 6);
                            uint64_t hit = 0ULL;
                            do {
                                uint32_t b = static_cast<uint32_t>(std::countr_zero(unvis));
                                unvis &= (unvis - 1ULL);
                                uint32_t v = base + b;
                                if (csc_rows == 0u || v >= csc_rows - 1u) continue;
                                uint64_t p0 = rel->csc_row_off(v), p1 = rel->csc_row_off(v + 1u);
                                if (p0 > p1 || p1 > col_len) {
                                    if (par_oob) par_oob->store(true, std::memory_order_relaxed);
                                    else oob_err = true;
                                    return;
                                }
                                for (uint64_t p = p0; p < p1; ++p) {
                                    uint64_t u64 = rel->csc_col_src(p);
                                    if (u64 < static_cast<uint64_t>(n_out)) {
                                        uint32_t u = static_cast<uint32_t>(u64);
                                        if (((cur_bits[u >> 6] >> (u & 63u)) & 1ULL) != 0ULL) {
                                            hit |= (1ULL << b);
                                            break; // Early-break on first active incoming neighbor!
                                        }
                                    }
                                }
                            } while (unvis != 0ULL);
                            if (hit) next_bits[w] |= hit;
                        }
                    };
                    if (eff_dop > 1u && n_words >= 64u) {
                        std::atomic<bool> par_oob{false};
                        vm_parallel_for_chunks(eff_dop, static_cast<uint32_t>(n_words), 16u,
                            [&](uint32_t, uint32_t lo, uint32_t hi) noexcept {
                                pull_range(static_cast<size_t>(lo), static_cast<size_t>(hi), &par_oob);
                            });
                        if (par_oob.load(std::memory_order_acquire)) oob_err = true;
                    } else {
                        pull_range(0u, n_words, nullptr);
                    }
                    return;
                }
                if (fast32_mmap) {
                    for (size_t w = min_w; w <= max_w; ++w) {
                        uint64_t word = cur_bits[w];
                        if (!word) continue;
                        const uint32_t base = static_cast<uint32_t>(w << 6);
                        do {
                            uint32_t u = base + static_cast<uint32_t>(std::countr_zero(word));
                            word &= (word - 1ULL);
                            if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                            uint32_t e0 = ro32[u], e1 = ro32[u + 1u];
                            if (e0 > e1 || e1 > col_len) { oob_err = true; return; }
                            for (uint64_t e = e0; e < e1; ++e) {
                                uint32_t v = ct32[e];
                                if (v < n_out) next_bits[v >> 6] |= (1ULL << (v & 63u));
                            }
                        } while (word != 0ULL);
                    }
                } else if (fast16_mmap) {
                    for (size_t w = min_w; w <= max_w; ++w) {
                        uint64_t word = cur_bits[w];
                        if (!word) continue;
                        const uint32_t base = static_cast<uint32_t>(w << 6);
                        do {
                            uint32_t u = base + static_cast<uint32_t>(std::countr_zero(word));
                            word &= (word - 1ULL);
                            if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                            uint32_t e0 = ro32[u], e1 = ro32[u + 1u];
                            if (e0 > e1 || e1 > col_len) { oob_err = true; return; }
                            for (uint64_t e = e0; e < e1; ++e) {
                                uint32_t v = static_cast<uint32_t>(ct16[e]);
                                if (v < n_out) next_bits[v >> 6] |= (1ULL << (v & 63u));
                            }
                        } while (word != 0ULL);
                    }
                } else if (fast64_mmap) {
                    for (size_t w = min_w; w <= max_w; ++w) {
                        uint64_t word = cur_bits[w];
                        if (!word) continue;
                        const uint32_t base = static_cast<uint32_t>(w << 6);
                        do {
                            uint32_t u = base + static_cast<uint32_t>(std::countr_zero(word));
                            word &= (word - 1ULL);
                            if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                            uint32_t e0 = ro32[u], e1 = ro32[u + 1u];
                            if (e0 > e1 || e1 > col_len) { oob_err = true; return; }
                            for (uint64_t e = e0; e < e1; ++e) {
                                uint64_t v64 = ct64[e];
                                if (v64 < static_cast<uint64_t>(n_out)) {
                                    uint32_t v = static_cast<uint32_t>(v64);
                                    next_bits[v >> 6] |= (1ULL << (v & 63u));
                                }
                            }
                        } while (word != 0ULL);
                    }
                } else {
                    for (size_t w = min_w; w <= max_w; ++w) {
                        uint64_t word = cur_bits[w];
                        if (!word) continue;
                        const uint32_t base = static_cast<uint32_t>(w << 6);
                        do {
                            uint32_t u = base + static_cast<uint32_t>(std::countr_zero(word));
                            word &= (word - 1ULL);
                            if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                            uint64_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                            if (e0 > e1 || e1 > col_len) { oob_err = true; return; }
                            for (uint64_t e = e0; e < e1; ++e) {
                                uint64_t v64 = rel->csr_col_tgt(e);
                                if (v64 < static_cast<uint64_t>(n_out)) {
                                    uint32_t v = static_cast<uint32_t>(v64);
                                    next_bits[v >> 6] |= (1ULL << (v & 63u));
                                }
                            }
                        } while (word != 0ULL);
                    }
                }
            };

            auto merge_next_level = [&](size_t& out_min_w, size_t& out_max_w, uint32_t& out_cur_cnt) {
                size_t nmin = n_words, nmax = 0u;
                uint32_t ccnt = 0u;
                if (!excl_bits) {
                    for (size_t w = 0; w < n_words; ++w) {
                        uint64_t nw = next_bits[w] & ~vis_bits[w];
                        next_bits[w] = 0ULL;
                        cur_bits[w] = nw;
                        if (nw) {
                            vis_bits[w] |= nw;
                            if (nmin > w) nmin = w;
                            nmax = w;
                            uint32_t pc = static_cast<uint32_t>(std::popcount(nw));
                            ccnt += pc;
                            vis_cnt += pc;
                        }
                    }
                } else {
                    for (size_t w = 0; w < n_words; ++w) {
                        uint64_t nw = next_bits[w] & ~vis_bits[w] & ~excl_bits[w];
                        next_bits[w] = 0ULL;
                        cur_bits[w] = nw;
                        if (nw) {
                            vis_bits[w] |= nw;
                            if (nmin > w) nmin = w;
                            nmax = w;
                            uint32_t pc = static_cast<uint32_t>(std::popcount(nw));
                            ccnt += pc;
                            vis_cnt += pc;
                        }
                    }
                }
                out_min_w = nmin;
                out_max_w = nmax;
                out_cur_cnt = ccnt;
            };

            if (subop == 0u) {
                if (fast32_mmap && !excl_bits) {
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                        uint32_t e0 = ro32[u], e1 = ro32[u + 1u];
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint32_t v = ct32[e];
                            if (v < n_out) vis_bits[v >> 6] |= (1ULL << (v & 63u));
                        }
                    }
                    for (size_t w = 0; w < n_words; ++w) {
                        vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                    }
                } else if (fast16_mmap && !excl_bits) {
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                        uint32_t e0 = ro32[u], e1 = ro32[u + 1u];
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint32_t v = static_cast<uint32_t>(ct16[e]);
                            if (v < n_out) vis_bits[v >> 6] |= (1ULL << (v & 63u));
                        }
                    }
                    for (size_t w = 0; w < n_words; ++w) {
                        vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                    }
                } else if (fast64_mmap && !excl_bits) {
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                        uint32_t e0 = ro32[u], e1 = ro32[u + 1u];
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint64_t v64 = ct64[e];
                            if (v64 < static_cast<uint64_t>(n_out)) {
                                uint32_t v = static_cast<uint32_t>(v64);
                                vis_bits[v >> 6] |= (1ULL << (v & 63u));
                            }
                        }
                    }
                    for (size_t w = 0; w < n_words; ++w) {
                        vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                    }
                } else {
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                        uint64_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 < static_cast<uint64_t>(n_out)) {
                                uint32_t v = static_cast<uint32_t>(v64);
                                vis_bits[v >> 6] |= (1ULL << (v & 63u));
                            }
                        }
                    }
                    if (excl_bits) {
                        for (size_t w = 0; w < n_words; ++w) {
                            vis_bits[w] &= ~excl_bits[w];
                            vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                        }
                    } else {
                        for (size_t w = 0; w < n_words; ++w) {
                            vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                        }
                    }
                }
            } else if (subop == 3u) { // fixpoint_plus
                std::memset(next_bits, 0, n_words * sizeof(uint64_t));
                for (uint32_t i = 0; i < s_src_len; ++i) {
                    uint32_t u = s_src[i];
                    if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                    uint64_t e0 = fast32_mmap ? static_cast<uint64_t>(ro32[u]) : rel->csr_row_off(u);
                    uint64_t e1 = fast32_mmap ? static_cast<uint64_t>(ro32[u + 1u]) : rel->csr_row_off(u + 1u);
                    if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                    for (uint64_t e = e0; e < e1; ++e) {
                        uint64_t v64 = fast32_mmap ? static_cast<uint64_t>(ct32[e]) : rel->csr_col_tgt(e);
                        if (v64 < static_cast<uint64_t>(n_out)) {
                            uint32_t v = static_cast<uint32_t>(v64);
                            next_bits[v >> 6] |= (1ULL << (v & 63u));
                        }
                    }
                }
                size_t min_w = n_words, max_w = 0u;
                uint32_t cur_cnt = 0u;
                merge_next_level(min_w, max_w, cur_cnt);
                while (min_w <= max_w) {
                    expand_bitset_level(min_w, max_w, cur_cnt);
                    if (oob_err) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                    merge_next_level(min_w, max_w, cur_cnt);
                }
                st_flag = true;
            } else if (subop == 4u) { // fixpoint_star
                std::memset(cur_bits, 0, n_words * sizeof(uint64_t));
                std::memset(next_bits, 0, n_words * sizeof(uint64_t));
                size_t min_w = n_words, max_w = 0u;
                uint32_t cur_cnt = 0u;
                for (uint32_t i = 0; i < s_src_len; ++i) {
                    uint32_t u = s_src[i];
                    if (u >= n_out) continue;
                    uint64_t bit = 1ULL << (u & 63u);
                    size_t wi = u >> 6;
                    if (excl_bits && (excl_bits[wi] & bit)) continue;
                    if ((vis_bits[wi] & bit) == 0ULL) {
                        vis_bits[wi] |= bit;
                        cur_bits[wi] |= bit;
                        if (min_w > wi) min_w = wi;
                        if (max_w < wi) max_w = wi;
                        ++vis_cnt;
                        ++cur_cnt;
                    }
                }
                while (min_w <= max_w) {
                    expand_bitset_level(min_w, max_w, cur_cnt);
                    if (oob_err) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                    merge_next_level(min_w, max_w, cur_cnt);
                }
                st_flag = true;
            } else { // subop == 7u: fwd_bounded k
                std::memset(next_bits, 0, n_words * sizeof(uint64_t));
                bool converged = false;
                for (uint32_t i = 0; i < s_src_len; ++i) {
                    uint32_t u = s_src[i];
                    if (row_off_len == 0u || u >= row_off_len - 1u) continue;
                    uint64_t e0 = fast32_mmap ? static_cast<uint64_t>(ro32[u]) : rel->csr_row_off(u);
                    uint64_t e1 = fast32_mmap ? static_cast<uint64_t>(ro32[u + 1u]) : rel->csr_row_off(u + 1u);
                    if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                    for (uint64_t e = e0; e < e1; ++e) {
                        uint64_t v64 = fast32_mmap ? static_cast<uint64_t>(ct32[e]) : rel->csr_col_tgt(e);
                        if (v64 < static_cast<uint64_t>(n_out)) {
                            uint32_t v = static_cast<uint32_t>(v64);
                            next_bits[v >> 6] |= (1ULL << (v & 63u));
                        }
                    }
                }
                size_t min_w = n_words, max_w = 0u;
                uint32_t cur_cnt = 0u;
                merge_next_level(min_w, max_w, cur_cnt);
                if (min_w > max_w) {
                    converged = true;
                } else {
                    for (uint16_t hop = 1u; hop < imm_hi; ++hop) {
                        expand_bitset_level(min_w, max_w, cur_cnt);
                        if (oob_err) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        merge_next_level(min_w, max_w, cur_cnt);
                        if (min_w > max_w) {
                            converged = true;
                            break;
                        }
                    }
                }
                st_flag = converged;
            }

            if (s_accum_len > 0u) {
                for (uint32_t i = 0; i < s_accum_len; ++i) {
                    uint32_t a = s_accum[i];
                    if (a < n_out) {
                        uint64_t bit = 1ULL << (a & 63u);
                        size_t wi = a >> 6;
                        if ((vis_bits[wi] & bit) == 0ULL) {
                            vis_bits[wi] |= bit;
                            ++vis_cnt;
                        }
                    }
                }
            }

            // Reclaim cur_bits / next_bits / excl_bits while keeping vis_bits intact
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
                ws.set_st(st_flag);
                ws.state.pc += 1u;
                VM_DISPATCH();
            }

            uint32_t* final_s = (vis_cnt > 0u) ? ws.arena.alloc_array<uint32_t>(vis_cnt, 8) : nullptr;
            if (vis_cnt > 0u && !final_s) {
                // Tight arena: rewind and let sparse path handle (or report OOM cleanly)
                ws.arena.pos = saved_mark;
            } else {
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
                ws.set_st(st_flag);
                ws.state.pc += 1u;
                VM_DISPATCH();
            }
        } else {
            ws.arena.pos = saved_mark;
        }
    }

    // Fast bounded O(V) dense bitset path for reverse 1-hop (subop 1), both (subop 2),
    // and reverse fixpoints (subops 5 & 6) directly over off-heap CSR/CSC
    if ((subop == 1u || subop == 2u || subop == 5u || subop == 6u) &&
        rel->csc_row_off_raw != nullptr &&
        (subop != 2u || rel->csr_row_off_raw != nullptr || rel->row_offsets != nullptr) &&
        out_card > 0ULL && out_card <= static_cast<uint64_t>(UINT32_MAX)) {
        const uint32_t n_out = static_cast<uint32_t>(out_card);
        const size_t n_words = (static_cast<size_t>(n_out) + 63u) >> 6;
        const size_t saved_mark = ws.arena.pos;
        uint64_t* vis_bits = ws.arena.alloc_array<uint64_t>(n_words, 64);
        const size_t after_vis_mark = ws.arena.pos;
        uint64_t* excl_bits = (s_excl_len > 0u) ? ws.arena.alloc_array<uint64_t>(n_words, 64) : nullptr;
        const bool is_rev_fp = (subop == 5u || subop == 6u);
        uint64_t* cur_bits  = is_rev_fp ? ws.arena.alloc_array<uint64_t>(n_words, 64) : nullptr;
        uint64_t* next_bits = is_rev_fp ? ws.arena.alloc_array<uint64_t>(n_words, 64) : nullptr;
        if (vis_bits && (s_excl_len == 0u || excl_bits) && (!is_rev_fp || (cur_bits && next_bits))) {
            std::memset(vis_bits, 0, n_words * sizeof(uint64_t));
            if (excl_bits) {
                std::memset(excl_bits, 0, n_words * sizeof(uint64_t));
                for (uint32_t i = 0; i < s_excl_len; ++i) {
                    uint32_t x = s_excl[i];
                    if (x < n_out) excl_bits[x >> 6] |= (1ULL << (x & 63u));
                }
            }
            const uint32_t csc_rows = rel->csc_row_off_len;
            const uint64_t col_len = rel->col_tgt_len;
            const uint8_t src_w = (rel->src_node_width != 0u) ? rel->src_node_width : rel->node_id_width;
            const bool csc_ro32 = (rel->edge_idx_width == 4u);
            const uint32_t* __restrict cro32 = csc_ro32 ? reinterpret_cast<const uint32_t*>(rel->csc_row_off_raw) : nullptr;
            uint32_t vis_cnt = 0u;
            bool st_flag = ws.flag_st();

            if (subop == 1u) {
                if (csc_ro32 && src_w == 4u && !excl_bits) {
                    const uint32_t* __restrict cs32 = reinterpret_cast<const uint32_t*>(rel->csc_col_idx_raw);
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (csc_rows == 0u || u >= csc_rows - 1u) continue;
                        uint32_t e0 = cro32[u], e1 = cro32[u + 1u];
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint32_t v = cs32[e];
                            if (v < n_out) vis_bits[v >> 6] |= (1ULL << (v & 63u));
                        }
                    }
                    for (size_t w = 0; w < n_words; ++w) vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                } else if (csc_ro32 && src_w == 2u && !excl_bits) {
                    const uint16_t* __restrict cs16 = reinterpret_cast<const uint16_t*>(rel->csc_col_idx_raw);
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (csc_rows == 0u || u >= csc_rows - 1u) continue;
                        uint32_t e0 = cro32[u], e1 = cro32[u + 1u];
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint32_t v = static_cast<uint32_t>(cs16[e]);
                            if (v < n_out) vis_bits[v >> 6] |= (1ULL << (v & 63u));
                        }
                    }
                    for (size_t w = 0; w < n_words; ++w) vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                } else if (csc_ro32 && src_w == 8u && !excl_bits) {
                    const uint64_t* __restrict cs64 = reinterpret_cast<const uint64_t*>(rel->csc_col_idx_raw);
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (csc_rows == 0u || u >= csc_rows - 1u) continue;
                        uint32_t e0 = cro32[u], e1 = cro32[u + 1u];
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint64_t v64 = cs64[e];
                            if (v64 < static_cast<uint64_t>(n_out)) {
                                uint32_t v = static_cast<uint32_t>(v64);
                                vis_bits[v >> 6] |= (1ULL << (v & 63u));
                            }
                        }
                    }
                    for (size_t w = 0; w < n_words; ++w) vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                } else {
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (csc_rows == 0u || u >= csc_rows - 1u) continue;
                        uint64_t e0 = rel->csc_row_off(u), e1 = rel->csc_row_off(u + 1u);
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint64_t v64 = rel->csc_col_src(e);
                            if (v64 >= static_cast<uint64_t>(n_out)) continue;
                            uint32_t v = static_cast<uint32_t>(v64);
                            uint64_t bit = 1ULL << (v & 63u);
                            size_t wi = v >> 6;
                            if (excl_bits && (excl_bits[wi] & bit)) continue;
                            if ((vis_bits[wi] & bit) == 0ULL) { vis_bits[wi] |= bit; ++vis_cnt; }
                        }
                    }
                }
            } else if (subop == 2u) { // .both (CSR + CSC into single O(V) bitset)
                const uint32_t row_off_len = rel->row_off_len;
                for (uint32_t i = 0; i < s_src_len; ++i) {
                    uint32_t u = s_src[i];
                    if (row_off_len > 0u && u < row_off_len - 1u) {
                        uint64_t e0 = rel->csr_row_off(u), e1 = rel->csr_row_off(u + 1u);
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 < static_cast<uint64_t>(n_out)) {
                                uint32_t v = static_cast<uint32_t>(v64);
                                vis_bits[v >> 6] |= (1ULL << (v & 63u));
                            }
                        }
                    }
                    if (csc_rows > 0u && u < csc_rows - 1u) {
                        uint64_t e0 = rel->csc_row_off(u), e1 = rel->csc_row_off(u + 1u);
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint64_t v64 = rel->csc_col_src(e);
                            if (v64 < static_cast<uint64_t>(n_out)) {
                                uint32_t v = static_cast<uint32_t>(v64);
                                vis_bits[v >> 6] |= (1ULL << (v & 63u));
                            }
                        }
                    }
                }
                if (excl_bits) {
                    for (size_t w = 0; w < n_words; ++w) {
                        vis_bits[w] &= ~excl_bits[w];
                        vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                    }
                } else {
                    for (size_t w = 0; w < n_words; ++w) vis_cnt += static_cast<uint32_t>(std::popcount(vis_bits[w]));
                }
            } else { // subop == 5u (.rev_fixpoint_plus) or 6u (.rev_fixpoint_star)
                std::memset(cur_bits, 0, n_words * sizeof(uint64_t));
                std::memset(next_bits, 0, n_words * sizeof(uint64_t));
                auto merge_rev_next = [&](size_t& out_min_w, size_t& out_max_w) {
                    size_t nmin = n_words, nmax = 0u;
                    for (size_t w = 0; w < n_words; ++w) {
                        uint64_t nw = next_bits[w] & ~vis_bits[w] & (excl_bits ? ~excl_bits[w] : ~0ULL);
                        next_bits[w] = 0ULL;
                        cur_bits[w] = nw;
                        if (nw) {
                            vis_bits[w] |= nw;
                            if (nmin > w) nmin = w;
                            nmax = w;
                            vis_cnt += static_cast<uint32_t>(std::popcount(nw));
                        }
                    }
                    out_min_w = nmin;
                    out_max_w = nmax;
                };
                size_t min_w = n_words, max_w = 0u;
                if (subop == 5u) {
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (csc_rows == 0u || u >= csc_rows - 1u) continue;
                        uint64_t e0 = rel->csc_row_off(u), e1 = rel->csc_row_off(u + 1u);
                        if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                        for (uint64_t e = e0; e < e1; ++e) {
                            uint64_t v64 = rel->csc_col_src(e);
                            if (v64 < static_cast<uint64_t>(n_out)) {
                                uint32_t v = static_cast<uint32_t>(v64);
                                next_bits[v >> 6] |= (1ULL << (v & 63u));
                            }
                        }
                    }
                    merge_rev_next(min_w, max_w);
                } else {
                    for (uint32_t i = 0; i < s_src_len; ++i) {
                        uint32_t u = s_src[i];
                        if (u >= n_out) continue;
                        uint64_t bit = 1ULL << (u & 63u);
                        size_t wi = u >> 6;
                        if (excl_bits && (excl_bits[wi] & bit)) continue;
                        if ((vis_bits[wi] & bit) == 0ULL) {
                            vis_bits[wi] |= bit;
                            cur_bits[wi] |= bit;
                            if (min_w > wi) min_w = wi;
                            if (max_w < wi) max_w = wi;
                            ++vis_cnt;
                        }
                    }
                }
                while (min_w <= max_w) {
                    for (size_t w = min_w; w <= max_w; ++w) {
                        uint64_t word = cur_bits[w];
                        if (!word) continue;
                        const uint32_t base = static_cast<uint32_t>(w << 6);
                        do {
                            uint32_t u = base + static_cast<uint32_t>(std::countr_zero(word));
                            word &= (word - 1ULL);
                            if (csc_rows == 0u || u >= csc_rows - 1u) continue;
                            uint64_t e0 = rel->csc_row_off(u), e1 = rel->csc_row_off(u + 1u);
                            if (e0 > e1 || e1 > col_len) { ws.arena.pos = saved_mark; ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
                            for (uint64_t e = e0; e < e1; ++e) {
                                uint64_t v64 = rel->csc_col_src(e);
                                if (v64 < static_cast<uint64_t>(n_out)) {
                                    uint32_t v = static_cast<uint32_t>(v64);
                                    next_bits[v >> 6] |= (1ULL << (v & 63u));
                                }
                            }
                        } while (word != 0ULL);
                    }
                    merge_rev_next(min_w, max_w);
                }
                st_flag = true;
            }

            if (s_accum_len > 0u) {
                for (uint32_t i = 0; i < s_accum_len; ++i) {
                    uint32_t x = s_accum[i];
                    if (x < n_out) {
                        uint64_t bit = 1ULL << (x & 63u);
                        size_t wi = x >> 6;
                        if ((vis_bits[wi] & bit) == 0ULL) { vis_bits[wi] |= bit; ++vis_cnt; }
                    }
                }
            }

            // Reclaim cur_bits / next_bits / excl_bits while keeping vis_bits intact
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
                ws.set_st(st_flag);
                ws.state.pc += 1u;
                VM_DISPATCH();
            }

            uint32_t* final_s = (vis_cnt > 0u) ? ws.arena.alloc_array<uint32_t>(vis_cnt, 8) : nullptr;
            if (vis_cnt > 0u && !final_s) {
                ws.arena.pos = saved_mark;
            } else {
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
                ws.set_st(st_flag);
                ws.state.pc += 1u;
                VM_DISPATCH();
            }
        } else {
            ws.arena.pos = saved_mark;
        }
    }

    uint32_t* out_s = nullptr;
    uint32_t out_len = 0u;
    bool st_flag = ws.flag_st();
    impulse_vm_status_t step_err = IMPULSE_VM_ERR_BUFFER_OVERFLOW;

    if (subop == 0u) {
        if (!p3_fwd_step(ws.arena, *rel, s_src, s_src_len, s_excl, s_excl_len, nullptr, 0u, &out_s, &out_len, &step_err)) {
            ws.status = step_err; VM_DISPATCH();
        }
    } else if (subop == 1u) {
        if (!p3_rev_step(ws.arena, *rel, s_src, s_src_len, s_excl, s_excl_len, nullptr, 0u, &out_s, &out_len, &step_err)) {
            ws.status = step_err; VM_DISPATCH();
        }
    } else if (subop == 2u) {
        uint32_t* f_p = nullptr; uint32_t f_n = 0u;
        uint32_t* r_p = nullptr; uint32_t r_n = 0u;
        if (!p3_fwd_step(ws.arena, *rel, s_src, s_src_len, s_excl, s_excl_len, nullptr, 0u, &f_p, &f_n, &step_err) ||
            !p3_rev_step(ws.arena, *rel, s_src, s_src_len, s_excl, s_excl_len, nullptr, 0u, &r_p, &r_n, &step_err)) {
            ws.status = step_err; VM_DISPATCH();
        }
        if (!p3_union_sorted(ws.arena, f_p, f_n, r_p, r_n, &out_s, &out_len)) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
    } else if (subop == 3u || subop == 5u) { // fixpoint_plus
        uint32_t* visited = nullptr; uint32_t vis_len = 0u;
        uint32_t* frontier = nullptr; uint32_t fr_len = 0u;
        bool ok = (subop == 3u)
            ? p3_fwd_step(ws.arena, *rel, s_src, s_src_len, s_excl, s_excl_len, nullptr, 0u, &frontier, &fr_len, &step_err)
            : p3_rev_step(ws.arena, *rel, s_src, s_src_len, s_excl, s_excl_len, nullptr, 0u, &frontier, &fr_len, &step_err);
        if (!ok) { ws.status = step_err; VM_DISPATCH(); }
        while (fr_len > 0u) {
            uint32_t* nv = nullptr; uint32_t nvl = 0u;
            if (!p3_union_sorted(ws.arena, visited, vis_len, frontier, fr_len, &nv, &nvl)) {
                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
            }
            visited = nv; vis_len = nvl;
            uint32_t* nf = nullptr; uint32_t nfl = 0u;
            ok = (subop == 3u)
                ? p3_fwd_step(ws.arena, *rel, frontier, fr_len, s_excl, s_excl_len, visited, vis_len, &nf, &nfl, &step_err)
                : p3_rev_step(ws.arena, *rel, frontier, fr_len, s_excl, s_excl_len, visited, vis_len, &nf, &nfl, &step_err);
            if (!ok) { ws.status = step_err; VM_DISPATCH(); }
            frontier = nf; fr_len = nfl;
        }
        out_s = visited; out_len = vis_len; st_flag = true;
    } else if (subop == 4u || subop == 6u) { // fixpoint_star
        uint32_t* visited = (s_src_len > 0u) ? ws.arena.alloc_array<uint32_t>(s_src_len, 8) : nullptr;
        if (s_src_len > 0u && !visited) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        uint32_t vis_len = 0u;
        for (uint32_t i = 0; i < s_src_len; ++i) {
            if (!p3_sorted_contains(s_excl, s_excl_len, s_src[i])) visited[vis_len++] = s_src[i];
        }
        uint32_t* frontier = visited; uint32_t fr_len = vis_len;
        while (fr_len > 0u) {
            uint32_t* nf = nullptr; uint32_t nfl = 0u;
            bool ok = (subop == 4u)
                ? p3_fwd_step(ws.arena, *rel, frontier, fr_len, s_excl, s_excl_len, visited, vis_len, &nf, &nfl, &step_err)
                : p3_rev_step(ws.arena, *rel, frontier, fr_len, s_excl, s_excl_len, visited, vis_len, &nf, &nfl, &step_err);
            if (!ok) { ws.status = step_err; VM_DISPATCH(); }
            if (nfl > 0u) {
                uint32_t* nv = nullptr; uint32_t nvl = 0u;
                if (!p3_union_sorted(ws.arena, visited, vis_len, nf, nfl, &nv, &nvl)) {
                    ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
                }
                visited = nv; vis_len = nvl;
            }
            frontier = nf; fr_len = nfl;
        }
        out_s = visited; out_len = vis_len; st_flag = true;
    } else if (subop == 7u) { // fwd_bounded k
        uint32_t* visited = nullptr; uint32_t vis_len = 0u;
        const uint32_t* frontier = s_src; uint32_t fr_len = s_src_len;
        bool converged = false;
        for (uint16_t hop = 0u; hop < imm_hi && !converged; ++hop) {
            uint32_t* nf = nullptr; uint32_t nfl = 0u;
            if (!p3_fwd_step(ws.arena, *rel, frontier, fr_len, s_excl, s_excl_len, visited, vis_len, &nf, &nfl, &step_err)) {
                ws.status = step_err; VM_DISPATCH();
            }
            if (nfl == 0u) {
                converged = true;
            } else {
                uint32_t* nv = nullptr; uint32_t nvl = 0u;
                if (!p3_union_sorted(ws.arena, visited, vis_len, nf, nfl, &nv, &nvl)) {
                    ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
                }
                visited = nv; vis_len = nvl;
                frontier = nf; fr_len = nfl;
            }
        }
        out_s = visited; out_len = vis_len; st_flag = converged;
    } else {
        ws.status = IMPULSE_VM_ERR_INVALID_OPCODE;
        VM_DISPATCH();
    }

    uint32_t* final_s = out_s;
    uint32_t final_len = out_len;
    if (s_accum_len > 0u) {
        if (!p3_union_sorted(ws.arena, s_accum, s_accum_len, out_s, out_len, &final_s, &final_len)) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
    }
    if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, out_dom, out_card, final_s, final_len, ws.geometry, false)) {
        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
    }
    ws.set_f_init(dst, true);
    ws.set_zf(final_len == 0u);
    ws.set_st(st_flag);
    ws.state.pc += 1u;
    VM_DISPATCH();
}
