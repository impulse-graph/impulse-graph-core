// Opcode 0x63: OP_LANE_WALK
VM_OP_CASE(LANE_WALK) {
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t dst = IMP_DST(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const uint16_t rel_id = IMP_IMM16_LO(w);

    const VmRelView* rel = p3_get_rel(snap, ws, rel_id);
    if (!rel) VM_DISPATCH();
    const VmFrontier* f_src = p5_get_fml(ws, s1);
    if (!f_src) VM_DISPATCH();
    if (subop > 9u) { ws.status = IMPULSE_VM_ERR_INVALID_OPCODE; VM_DISPATCH(); }

    const bool endo = (rel->src_dom == rel->tgt_dom);
    const bool is_rev = (subop == 1u || subop == 5u || subop == 6u);
    const bool needs_fwd = (subop == 0u || subop == 2u || subop == 3u || subop == 4u || subop == 7u || subop == 8u || subop == 9u);
    const bool needs_rev = (subop == 1u || subop == 2u || subop == 5u || subop == 6u || subop == 8u || subop == 9u);
    const bool needs_endo = (subop >= 2u && subop != 7u);
    const uint16_t in_dom  = is_rev ? rel->tgt_dom : rel->src_dom;
    const uint16_t out_dom = is_rev ? rel->src_dom : rel->tgt_dom;
    if (needs_fwd && rel->row_offsets == nullptr &&
        (rel->csr_row_off_raw == nullptr || (!rel->has_csr && (rel->has_csc || rel->has_coo)))) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    if (needs_rev && rel->csc_row_off_raw == nullptr) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    if (needs_endo && !endo) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
    if (f_src->domain_id != in_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }

    const VmVector* edge_mask = nullptr;
    if (subop == 7u || subop == 9u) {
        edge_mask = ws.v_regs[s2];
        if (!edge_mask || (edge_mask->elem_tag != kVecTagU64 && edge_mask->elem_tag != kVecTagI64)) {
            ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH();
        }
        if (edge_mask->length < rel->col_tgt_len) {
            ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
        }
        if (needs_rev && rel->csc_edge_id_raw == nullptr &&
            rel->csc_row_off_len > 0u && rel->csc_row_off(rel->csc_row_off_len - 1u) > 0u) {
            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND; VM_DISPATCH();
        }
    }

    VmMlMap m_excl{};
    if ((flags & FLAG_MASKED_S3) != 0u) {
        const VmFrontier* fe = p5_get_fml(ws, s3);
        if (!fe) VM_DISPATCH();
        if (fe->domain_id != out_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        m_excl = p5_ml_view(*fe);
    }

    VmMlMap m_accum{};
    if ((flags & FLAG_ACCUM) != 0u) {
        const VmFrontier* fd = p5_get_fml(ws, dst);
        if (!fd) VM_DISPATCH();
        if (fd->domain_id != out_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        m_accum = p5_ml_view(*fd);
    }

    const uint64_t out_card = (out_dom < snap->domain_count) ? snap->domain_cards[out_dom] : 0ULL;
    const uint8_t aw = f_src->alloc_width;
    const uint8_t ac = f_src->active_lane_count;

    // Bounded O(V) dense lane-mask execution for all single-step (0,1,2,7) and fixpoint (3,4,5,6,8,9) subops
    // Eliminates O(E) edge pair arrays and per-iteration fixpoint arena leaks.
    if (out_card <= static_cast<uint64_t>(UINT32_MAX)) {
        const uint32_t oc = static_cast<uint32_t>(out_card);
        auto read_edge_mask = [&](uint32_t e) noexcept -> uint64_t {
            if (!edge_mask) return ~0ULL;
            return (e < edge_mask->length && edge_mask->is_valid_at(e))
                ? static_cast<uint64_t>(edge_mask->read_i64_at(e)) : 0ULL;
        };
        const size_t saved_mark = ws.arena.pos;
        uint64_t* vis = (oc > 0u) ? ws.arena.alloc_array<uint64_t>(oc, 64) : nullptr;
        const size_t after_vis_mark = ws.arena.pos;
        if (oc > 0u && !vis) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        if (oc > 0u) std::memset(vis, 0, static_cast<size_t>(oc) * sizeof(uint64_t));

        bool st_flag = ws.flag_st();
        const uint32_t ctgt_len = rel->col_tgt_len;

        if (subop == 0u || subop == 1u || subop == 2u || subop == 7u) {
            if (needs_fwd) {
                for (uint32_t i = 0; i < f_src->ml_count; ++i) {
                    uint64_t m = f_src->ml_masks[i];
                    if (m == 0ULL) continue;
                    uint64_t u64 = f_src->ml_nodes[i];
                    auto er = rel->csr_range(u64);
                    uint32_t s = er.begin;
                    uint32_t e_end = (er.end > ctgt_len) ? ctgt_len : er.end;
                    for (uint32_t e = s; e < e_end; ++e) {
                        uint64_t v = rel->csr_col_tgt(e);
                        if (v < oc) vis[v] |= (m & read_edge_mask(e));
                    }
                }
            }
            if (needs_rev) {
                for (uint32_t i = 0; i < f_src->ml_count; ++i) {
                    uint64_t m = f_src->ml_masks[i];
                    if (m == 0ULL) continue;
                    uint64_t v64 = f_src->ml_nodes[i];
                    auto er = rel->csc_range(v64);
                    uint32_t s = er.begin;
                    uint32_t e_end = (er.end > ctgt_len) ? ctgt_len : er.end;
                    for (uint32_t p = s; p < e_end; ++p) {
                        uint64_t u = rel->csc_col_src(p);
                        if (u < oc) {
                            uint64_t ev = edge_mask ? read_edge_mask(rel->csc_edge_id(p)) : ~0ULL;
                            vis[u] |= (m & ev);
                        }
                    }
                }
            }
            for (uint32_t i = 0; i < m_excl.len; ++i) {
                uint64_t u = m_excl.nodes[i];
                if (u < oc) vis[u] &= ~m_excl.masks[i];
            }
        } else { // Fixpoint: 3, 5 (.plus) or 4, 6, 8, 9 (.star)
            uint64_t* cur = (oc > 0u) ? ws.arena.alloc_array<uint64_t>(oc, 64) : nullptr;
            uint64_t* nxt = (oc > 0u) ? ws.arena.alloc_array<uint64_t>(oc, 64) : nullptr;
            uint64_t* excl_arr = (oc > 0u && m_excl.len > 0u) ? ws.arena.alloc_array<uint64_t>(oc, 64) : nullptr;
            uint32_t* q_cur = (oc > 0u) ? ws.arena.alloc_array<uint32_t>(oc, 8) : nullptr;
            uint32_t* q_nxt = (oc > 0u) ? ws.arena.alloc_array<uint32_t>(oc, 8) : nullptr;
            if (oc > 0u && (!cur || !nxt || !q_cur || !q_nxt || (m_excl.len > 0u && !excl_arr))) {
                ws.arena.pos = saved_mark;
                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                VM_DISPATCH();
            }
            if (oc > 0u) {
                std::memset(cur, 0, static_cast<size_t>(oc) * sizeof(uint64_t));
                std::memset(nxt, 0, static_cast<size_t>(oc) * sizeof(uint64_t));
                if (excl_arr) {
                    std::memset(excl_arr, 0, static_cast<size_t>(oc) * sizeof(uint64_t));
                    for (uint32_t i = 0; i < m_excl.len; ++i) {
                        uint64_t u = m_excl.nodes[i];
                        if (u < oc) excl_arr[u] |= m_excl.masks[i];
                    }
                }
            }
            uint32_t q_cur_len = 0u;
            if (subop == 3u || subop == 5u) { // fixpoint_plus: expand 1 hop first
                for (uint32_t i = 0; i < f_src->ml_count; ++i) {
                    uint64_t m = f_src->ml_masks[i];
                    if (m == 0ULL) continue;
                    uint64_t u64 = f_src->ml_nodes[i];
                    if (needs_fwd) {
                        auto er = rel->csr_range(u64);
                        uint32_t s = er.begin;
                        uint32_t e_end = (er.end > ctgt_len) ? ctgt_len : er.end;
                        for (uint32_t e = s; e < e_end; ++e) {
                            uint64_t v = rel->csr_col_tgt(e);
                            if (v >= oc) continue;
                            uint64_t blocked = vis[v] | (excl_arr ? excl_arr[v] : 0ULL);
                            uint64_t delta = (m & read_edge_mask(e)) & ~blocked;
                            if (delta != 0ULL) {
                                vis[v] |= delta;
                                if (cur[v] == 0ULL) q_cur[q_cur_len++] = static_cast<uint32_t>(v);
                                cur[v] |= delta;
                            }
                        }
                    }
                    if (needs_rev) {
                        auto er = rel->csc_range(u64);
                        uint32_t s = er.begin;
                        uint32_t e_end = (er.end > ctgt_len) ? ctgt_len : er.end;
                        for (uint32_t p = s; p < e_end; ++p) {
                            uint64_t v = rel->csc_col_src(p);
                            if (v >= oc) continue;
                            uint64_t ev = edge_mask ? read_edge_mask(rel->csc_edge_id(p)) : ~0ULL;
                            uint64_t blocked = vis[v] | (excl_arr ? excl_arr[v] : 0ULL);
                            uint64_t delta = (m & ev) & ~blocked;
                            if (delta != 0ULL) {
                                vis[v] |= delta;
                                if (cur[v] == 0ULL) q_cur[q_cur_len++] = static_cast<uint32_t>(v);
                                cur[v] |= delta;
                            }
                        }
                    }
                }
            } else { // fixpoint_star: seed with m_src \ m_excl
                for (uint32_t i = 0; i < f_src->ml_count; ++i) {
                    uint64_t u64 = f_src->ml_nodes[i];
                    if (u64 >= oc) continue;
                    uint64_t m = f_src->ml_masks[i] & ~(excl_arr ? excl_arr[u64] : 0ULL);
                    uint64_t delta = m & ~vis[u64];
                    if (delta != 0ULL) {
                        vis[u64] |= delta;
                        if (cur[u64] == 0ULL) q_cur[q_cur_len++] = static_cast<uint32_t>(u64);
                        cur[u64] |= delta;
                    }
                }
            }
            while (q_cur_len > 0u) {
                uint32_t q_nxt_len = 0u;
                for (uint32_t qi = 0; qi < q_cur_len; ++qi) {
                    uint32_t u = q_cur[qi];
                    uint64_t m = cur[u];
                    cur[u] = 0ULL;
                    if (m == 0ULL) continue;
                    if (needs_fwd) {
                        auto er = rel->csr_range(u);
                        uint32_t s = er.begin;
                        uint32_t e_end = (er.end > ctgt_len) ? ctgt_len : er.end;
                        for (uint32_t e = s; e < e_end; ++e) {
                            uint64_t v = rel->csr_col_tgt(e);
                            if (v >= oc) continue;
                            uint64_t blocked = vis[v] | (excl_arr ? excl_arr[v] : 0ULL);
                            uint64_t delta = (m & read_edge_mask(e)) & ~blocked;
                            if (delta != 0ULL) {
                                vis[v] |= delta;
                                if (nxt[v] == 0ULL) q_nxt[q_nxt_len++] = static_cast<uint32_t>(v);
                                nxt[v] |= delta;
                            }
                        }
                    }
                    if (needs_rev) {
                        auto er = rel->csc_range(u);
                        uint32_t s = er.begin;
                        uint32_t e_end = (er.end > ctgt_len) ? ctgt_len : er.end;
                        for (uint32_t p = s; p < e_end; ++p) {
                            uint64_t v = rel->csc_col_src(p);
                            if (v >= oc) continue;
                            uint64_t ev = edge_mask ? read_edge_mask(rel->csc_edge_id(p)) : ~0ULL;
                            uint64_t blocked = vis[v] | (excl_arr ? excl_arr[v] : 0ULL);
                            uint64_t delta = (m & ev) & ~blocked;
                            if (delta != 0ULL) {
                                vis[v] |= delta;
                                if (nxt[v] == 0ULL) q_nxt[q_nxt_len++] = static_cast<uint32_t>(v);
                                nxt[v] |= delta;
                            }
                        }
                    }
                }
                std::swap(cur, nxt);
                std::swap(q_cur, q_nxt);
                q_cur_len = q_nxt_len;
            }
            st_flag = true;
            // Rewind cur / nxt / excl_arr / q_cur / q_nxt before allocating output arrays
            ws.arena.pos = after_vis_mark;
        }

        for (uint32_t i = 0; i < m_accum.len; ++i) {
            uint64_t u = m_accum.nodes[i];
            if (u < oc) vis[u] |= m_accum.masks[i];
        }
        uint32_t cnt = 0u;
        for (uint32_t v = 0; v < oc; ++v) if (vis[v] != 0ULL) ++cnt;
        uint64_t* out_nodes = (cnt > 0u) ? ws.arena.alloc_array<uint64_t>(cnt, 8) : nullptr;
        uint64_t* out_masks = (cnt > 0u) ? ws.arena.alloc_array<uint64_t>(cnt, 8) : nullptr;
        if (cnt > 0u && (!out_nodes || !out_masks)) {
            ws.arena.pos = saved_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        uint32_t k = 0u;
        for (uint32_t v = 0; v < oc; ++v) {
            uint64_t m = vis[v];
            if (m != 0ULL) { out_nodes[k] = v; out_masks[k] = m; ++k; }
        }
        ws.f_regs[dst].reset_empty(out_dom, out_card);
        ws.f_regs[dst].multi_lane = true;
        ws.f_regs[dst].alloc_width = aw;
        ws.f_regs[dst].active_lane_count = ac;
        ws.f_regs[dst].ml_count = cnt;
        ws.f_regs[dst].ml_nodes = out_nodes;
        ws.f_regs[dst].ml_masks = out_masks;
        ws.f_regs[dst].tier = compute_tier(ws.geometry, out_card, cnt, false);
        ws.f_regs[dst].cached_card = static_cast<int64_t>(cnt);
        ws.set_f_init(dst, true);
        ws.set_zf(cnt == 0u);
        ws.set_st(st_flag);
        ws.state.pc += 1u;
        VM_DISPATCH();
    }

    const VmMlMap m_src = p5_ml_view(*f_src);

    VmMlMap out_m{};
    bool st_flag = ws.flag_st();
    if (subop == 0u || subop == 1u || subop == 2u || subop == 7u) {
        if (!p5_lane_walk_step_once(ws.arena, subop, *rel, edge_mask, m_src, m_excl, &out_m)) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
    } else if (subop == 3u || subop == 5u) { // fixpoint_plus
        VmMlMap visited{};
        VmMlMap frontier{};
        if (!p5_lane_walk_step_once(ws.arena, subop, *rel, edge_mask, m_src, m_excl, &frontier)) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
        while (frontier.len > 0u) {
            VmMlMap next_vis{}, excl_u{}, next_fr{};
            if (!p5_ml_union(ws.arena, visited, frontier, &next_vis) ||
                !p5_ml_union(ws.arena, m_excl, next_vis, &excl_u) ||
                !p5_lane_walk_step_once(ws.arena, subop, *rel, edge_mask, frontier, excl_u, &next_fr)) {
                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
            }
            visited = next_vis;
            frontier = next_fr;
        }
        out_m = visited;
        st_flag = true;
    } else { // 4, 6, 8, 9: fixpoint_star
        VmMlMap visited{};
        if (!p5_ml_diff(ws.arena, m_src, m_excl, &visited)) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
        VmMlMap frontier = visited;
        while (frontier.len > 0u) {
            VmMlMap excl_u{}, next_fr{}, next_vis{};
            if (!p5_ml_union(ws.arena, m_excl, visited, &excl_u) ||
                !p5_lane_walk_step_once(ws.arena, subop, *rel, edge_mask, frontier, excl_u, &next_fr) ||
                !p5_ml_union(ws.arena, visited, next_fr, &next_vis)) {
                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
            }
            visited = next_vis;
            frontier = next_fr;
        }
        out_m = visited;
        st_flag = true;
    }

    VmMlMap final_m{};
    if (!p5_ml_union(ws.arena, m_accum, out_m, &final_m)) {
        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
    }
    if (!ws.f_regs[dst].init_multi_lane(ws.arena, out_dom, out_card, aw, ac, final_m.nodes, final_m.masks, final_m.len, ws.geometry)) {
        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
    }
    ws.set_f_init(dst, true);
    ws.set_zf(final_m.len == 0u);
    ws.set_st(st_flag);
    ws.state.pc += 1u;
    VM_DISPATCH();
}
