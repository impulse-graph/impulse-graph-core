// Opcode 0x3B: OP_GRAPH_KERNEL
VM_OP_CASE(GRAPH_KERNEL) {
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t dst = IMP_DST(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const uint16_t rel_id = IMP_IMM16_LO(w);
    const uint16_t imm_hi = IMP_IMM16_HI(w);

    const VmRelView* rel = p3_get_rel(snap, ws, rel_id);
    if (!rel) VM_DISPATCH();
    if (rel->src_dom != rel->tgt_dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
    if (subop > 15u) { ws.status = IMPULSE_VM_ERR_INVALID_OPCODE; VM_DISPATCH(); }
    if (!rel->has_csr) { ws.status = IMPULSE_VM_ERR_INVALID_OPERAND; VM_DISPATCH(); }

    const uint16_t dom = rel->src_dom;
    const uint64_t n64 = (dom < snap->domain_count) ? snap->domain_cards[dom] : 0ULL;
    if (n64 > UINT32_MAX) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    const uint32_t n = static_cast<uint32_t>(n64);

    const VmFrontier* f_mask = nullptr;
    if ((flags & FLAG_MASKED_S3) != 0u) {
        f_mask = p3_get_f1bit(ws, s3);
        if (!f_mask) VM_DISPATCH();
        if (f_mask->domain_id != dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
    }
    auto node_in = [&](uint32_t u) noexcept -> bool {
        return f_mask == nullptr || f_mask->contains_1bit(u);
    };
    const bool has_valid_csc = (rel->has_csc && rel->csc_row_off_raw != nullptr &&
                                static_cast<uint64_t>(rel->csc_row_off_len) >= n64 + 1ULL);
    const size_t full_mark = ws.arena.pos;

    // -------------------------------------------------------------------------
    // Subop 0: .cc_afforest — Zero-copy direct-CSR Afforest with neighbor
    // sampling + giant-component mode skip (on symmetric CSR) and exact min-ID
    // canonicalization. Strictly O(V) scratch (zero 2*E undirected copy!).
    // -------------------------------------------------------------------------
    if (subop == 0u) {
        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        int64_t* out = (n > 0u) ? ws.arena.alloc_array<int64_t>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out) || !vbits || !ov) { ws.arena.pos = full_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        const size_t tmp_mark = ws.arena.pos;
        uint32_t* parent = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        if (n > 0u && !parent) { ws.arena.pos = tmp_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        for (uint32_t i = 0; i < n; ++i) parent[i] = i;

        auto uf_find = [&](uint32_t x) noexcept -> uint32_t {
            while (parent[x] != x) {
                parent[x] = parent[parent[x]];
                x = parent[x];
            }
            return x;
        };
        auto uf_link = [&](uint32_t u, uint32_t v) noexcept {
            uint32_t ra = uf_find(u), rb = uf_find(v);
            if (ra != rb) {
                if (ra < rb) parent[rb] = ra;
                else parent[ra] = rb;
            }
        };

        const bool is_sym = ((rel->section_features & IMPULSE_SECTION_FEAT_SYMMETRIC) != 0ULL);
        const uint32_t eff_dop = vm_effective_dop(ws.state.max_dop, ws.geometry.max_dop);
        const bool use_par = (eff_dop > 1u && n >= 2048u);

        auto par_link = [&](uint32_t u, uint32_t v) noexcept {
            uint32_t p1 = vm_atomic_load_u32(&parent[u]);
            uint32_t p2 = vm_atomic_load_u32(&parent[v]);
            while (p1 != p2) {
                uint32_t hi = (p1 > p2) ? p1 : p2;
                uint32_t lo = (p1 > p2) ? p2 : p1;
                uint32_t expected = hi;
                if (vm_atomic_cas_u32(&parent[hi], expected, lo)) break;
                p1 = vm_atomic_load_u32(&parent[p1]);
                p2 = vm_atomic_load_u32(&parent[p2]);
            }
        };
        auto par_compress = [&]() noexcept {
            vm_parallel_for_chunks(eff_dop, n, 1024u, [&](uint32_t, uint32_t lo, uint32_t hi) noexcept {
                for (uint32_t u = lo; u < hi; ++u) {
                    uint32_t p = vm_atomic_load_u32(&parent[u]);
                    uint32_t gp = vm_atomic_load_u32(&parent[p]);
                    while (p != gp) {
                        p = gp;
                        gp = vm_atomic_load_u32(&parent[p]);
                    }
                    vm_atomic_store_u32(&parent[u], p);
                }
            });
        };

        // Afforest Phase 1: sample first k = 2 neighbors per vertex + compress
        constexpr uint32_t kNeighborRounds = 2u;
        for (uint32_t r = 0u; r < kNeighborRounds; ++r) {
            if (use_par) {
                vm_parallel_for_chunks(eff_dop, n, 512u, [&](uint32_t, uint32_t lo, uint32_t hi) noexcept {
                    for (uint32_t u = lo; u < hi; ++u) {
                        if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
                        const uint32_t e0 = rel->csr_row_off(u);
                        const uint32_t e1 = rel->csr_row_off(u + 1u);
                        if (e1 > e0 && r < e1 - e0) {
                            const uint64_t v64 = rel->csr_col_tgt(e0 + r);
                            if (v64 < n) {
                                const uint32_t v = static_cast<uint32_t>(v64);
                                if (v != u && node_in(v)) par_link(u, v);
                            }
                        }
                    }
                });
                par_compress();
            } else {
                for (uint32_t u = 0; u < n; ++u) {
                    if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
                    const uint32_t e0 = rel->csr_row_off(u);
                    const uint32_t e1 = rel->csr_row_off(u + 1u);
                    if (e1 > e0 && r < e1 - e0) {
                        const uint64_t v64 = rel->csr_col_tgt(e0 + r);
                        if (v64 < n) {
                            const uint32_t v = static_cast<uint32_t>(v64);
                            if (v != u && node_in(v)) uf_link(u, v);
                        }
                    }
                }
                for (uint32_t u = 0; u < n; ++u) parent[u] = uf_find(u);
            }
        }

        // Afforest Phase 2: on symmetric CSR with large V, sample 1024 vertices to skip modal giant component
        bool skip_modal = false;
        uint32_t modal_root = 0u;
        if (is_sym && n >= 2048u) {
            constexpr uint32_t kSamples = 1024u;
            uint32_t sample_roots[kSamples];
            uint32_t sample_cnt = 0u;
            const uint32_t step = n / kSamples;
            for (uint32_t i = 0; i < kSamples; ++i) {
                uint32_t u = i * step;
                if (u < n && node_in(u)) sample_roots[sample_cnt++] = parent[u];
            }
            if (sample_cnt >= 64u) {
                // Boyer-Moore majority/mode candidate check
                uint32_t cand = 0u, votes = 0u;
                for (uint32_t i = 0; i < sample_cnt; ++i) {
                    if (votes == 0u) { cand = sample_roots[i]; votes = 1u; }
                    else if (sample_roots[i] == cand) { ++votes; }
                    else { --votes; }
                }
                uint32_t freq = 0u;
                for (uint32_t i = 0; i < sample_cnt; ++i) {
                    if (sample_roots[i] == cand) ++freq;
                }
                if (freq * 4u >= sample_cnt) {
                    skip_modal = true;
                    modal_root = cand;
                }
            }
        }

        // Afforest Phase 3: scan remaining edges (e >= e0 + kNeighborRounds), skipping modal component on symmetric CSR
        if (use_par) {
            vm_parallel_for_chunks(eff_dop, n, 512u, [&](uint32_t, uint32_t lo, uint32_t hi) noexcept {
                for (uint32_t u = lo; u < hi; ++u) {
                    if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
                    if (skip_modal && vm_atomic_load_u32(&parent[u]) == modal_root) continue;
                    const uint32_t e0 = rel->csr_row_off(u);
                    const uint32_t e1 = rel->csr_row_off(u + 1u);
                    const uint32_t e_start = (e1 > e0 && kNeighborRounds < e1 - e0) ? (e0 + kNeighborRounds) : e1;
                    for (uint32_t e = e_start; e < e1; ++e) {
                        const uint64_t v64 = rel->csr_col_tgt(e);
                        if (v64 < n) {
                            const uint32_t v = static_cast<uint32_t>(v64);
                            if (v != u && node_in(v)) par_link(u, v);
                        }
                    }
                }
            });
            par_compress();
        } else {
            for (uint32_t u = 0; u < n; ++u) {
                if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
                if (skip_modal && parent[u] == modal_root) continue;
                const uint32_t e0 = rel->csr_row_off(u);
                const uint32_t e1 = rel->csr_row_off(u + 1u);
                const uint32_t e_start = (e1 > e0 && kNeighborRounds < e1 - e0) ? (e0 + kNeighborRounds) : e1;
                for (uint32_t e = e_start; e < e1; ++e) {
                    const uint64_t v64 = rel->csr_col_tgt(e);
                    if (v64 < n) {
                        const uint32_t v = static_cast<uint32_t>(v64);
                        if (v != u && node_in(v)) uf_link(u, v);
                    }
                }
            }
        }

        if (n > 0u) std::memset(out, 0, static_cast<size_t>(n) * sizeof(int64_t));
        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        bool any = false;
        for (uint32_t u = 0; u < n; ++u) {
            if (node_in(u)) {
                out[u] = static_cast<int64_t>(uf_find(u));
                vbits[u >> 6] |= (1ULL << (u & 63u));
                any = true;
            }
        }
        ws.arena.pos = tmp_mark; // Rewind transient parent[]
        new (ov) VmVector();
        ov->elem_tag = kVecTagU64; ov->length = n; ov->i64_data = out; ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(!any);
        ws.state.pc += 1u;
        VM_DISPATCH();
    }

    // -------------------------------------------------------------------------
    // Subops 1..4 (.kcore_nums, .kcore_frontier, .tri_count_total, .tri_count_vec):
    // Fast path: when relation declares IMPULSE_SECTION_FEAT_SIMPLE_UNDIRECTED
    // (CSR_SORTED | NO_SELF_LOOPS | SYMMETRIC) and unmasked, operate ZERO-COPY
    // directly on mmap'd CSR with O(V) scratch.
    // Fallback: for directed/unsorted/multi-edge/masked subgraphs, build
    // deduplicated simple undirected adjacency in transient ws.arena and rewind.
    // -------------------------------------------------------------------------
    if (subop >= 1u && subop <= 4u) {
    const bool direct_csr = rel->is_simple_undirected_csr() && (f_mask == nullptr);

    // Pre-allocate persistent output buffers BEFORE transient scratch so we can
    // cleanly rewind ws.arena.pos to tmp_mark on completion!
    size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
    if (vwords == 0u) vwords = 1u;
    int64_t* out_vec_data = nullptr;
    uint64_t* out_vec_vbits = nullptr;
    VmVector* out_vec_hdr = nullptr;
    if (subop == 1u || subop == 4u) {
        out_vec_data = (n > 0u) ? ws.arena.alloc_array<int64_t>(n, 8) : nullptr;
        out_vec_vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        out_vec_hdr = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out_vec_data) || !out_vec_vbits || !out_vec_hdr) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
    }

    const size_t tmp_mark = ws.arena.pos;

    uint32_t* raw_deg = nullptr;
    uint32_t* adj_nbrs = nullptr;
    uint32_t* adj_len = nullptr;
    if (!direct_csr) {
        raw_deg = ws.arena.alloc_array<uint32_t>(static_cast<size_t>(n) + 1u, 8);
        if (!raw_deg) { ws.arena.pos = tmp_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        std::memset(raw_deg, 0, (static_cast<size_t>(n) + 1u) * sizeof(uint32_t));
        uint64_t total_raw = 0ULL;
        for (uint32_t u = 0; u < n; ++u) {
            if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
            const uint32_t e0 = rel->csr_row_off(u);
            const uint32_t e1 = rel->csr_row_off(u + 1u);
            for (uint32_t e = e0; e < e1; ++e) {
                uint64_t v64 = rel->csr_col_tgt(e);
                if (v64 < n && static_cast<uint32_t>(v64) != u && node_in(static_cast<uint32_t>(v64))) {
                    uint32_t v = static_cast<uint32_t>(v64);
                    raw_deg[u + 1u]++;
                    raw_deg[v + 1u]++;
                    total_raw += 2ULL;
                }
            }
        }
        if (total_raw > UINT32_MAX) { ws.arena.pos = tmp_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        for (uint32_t u = 0; u < n; ++u) raw_deg[u + 1u] += raw_deg[u];

        adj_nbrs = (total_raw > 0ULL) ? ws.arena.alloc_array<uint32_t>(static_cast<size_t>(total_raw), 8) : nullptr;
        uint32_t* cur = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        adj_len = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        if ((total_raw > 0ULL && !adj_nbrs) || (n > 0u && (!cur || !adj_len))) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        if (n > 0u) std::memcpy(cur, raw_deg, static_cast<size_t>(n) * sizeof(uint32_t));
        for (uint32_t u = 0; u < n; ++u) {
            if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
            const uint32_t e0 = rel->csr_row_off(u);
            const uint32_t e1 = rel->csr_row_off(u + 1u);
            for (uint32_t e = e0; e < e1; ++e) {
                uint64_t v64 = rel->csr_col_tgt(e);
                if (v64 < n && static_cast<uint32_t>(v64) != u && node_in(static_cast<uint32_t>(v64))) {
                    uint32_t v = static_cast<uint32_t>(v64);
                    adj_nbrs[cur[u]++] = v;
                    adj_nbrs[cur[v]++] = u;
                }
            }
        }
        const uint32_t dedup_dop = vm_effective_dop(ws.state.max_dop, ws.geometry.max_dop);
        if (dedup_dop > 1u && n >= 2048u) {
            vm_parallel_for_chunks(dedup_dop, n, 1024u, [&](uint32_t, uint32_t u_lo, uint32_t u_hi) noexcept {
                for (uint32_t u = u_lo; u < u_hi; ++u) {
                    uint32_t start = raw_deg[u];
                    uint32_t count = raw_deg[u + 1u] - start;
                    adj_len[u] = (count > 0u) ? p2_dedupe_sorted_inplace(adj_nbrs + start, count) : 0u;
                }
            });
        } else {
            for (uint32_t u = 0; u < n; ++u) {
                uint32_t start = raw_deg[u];
                uint32_t count = raw_deg[u + 1u] - start;
                adj_len[u] = (count > 0u) ? p2_dedupe_sorted_inplace(adj_nbrs + start, count) : 0u;
            }
        }
    }

    auto row_start = [&](uint32_t u) noexcept -> uint32_t {
        if (direct_csr) return (u + 1u < rel->row_off_len) ? rel->csr_row_off(u) : 0u;
        return raw_deg[u];
    };
    auto row_len = [&](uint32_t u) noexcept -> uint32_t {
        if (direct_csr) return (u + 1u < rel->row_off_len) ? (rel->csr_row_off(u + 1u) - rel->csr_row_off(u)) : 0u;
        return adj_len[u];
    };
    auto nbr_at = [&](uint32_t idx) noexcept -> uint32_t {
        if (direct_csr) return static_cast<uint32_t>(rel->csr_col_tgt(idx));
        return adj_nbrs[idx];
    };

    if (subop == 1u) {
        // ---------------------------------------------------------------------
        // Subop 1: .kcore_nums — Batagelj-Zaversnik O(V + E) bucket-queue peeling
        // ---------------------------------------------------------------------
        uint32_t* deg = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t* core = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint8_t* removed = (n > 0u) ? ws.arena.alloc_array<uint8_t>(n, 8) : nullptr;
        if (n > 0u && (!deg || !core || !removed)) {
            ws.arena.pos = tmp_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
        uint32_t active_cnt = 0u;
        uint32_t max_deg = 0u;
        for (uint32_t u = 0; u < n; ++u) {
            core[u] = 0u;
            if (!node_in(u)) {
                deg[u] = 0u;
                removed[u] = 1u;
            } else {
                const uint32_t du = row_len(u);
                deg[u] = du;
                if (du > max_deg) max_deg = du;
                removed[u] = 0u;
                active_cnt++;
            }
        }

        uint32_t* bin = ws.arena.alloc_array<uint32_t>(static_cast<size_t>(max_deg) + 1u, 8);
        uint32_t* pos = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t* vert = (active_cnt > 0u) ? ws.arena.alloc_array<uint32_t>(active_cnt, 8) : nullptr;
        if (!bin || (n > 0u && !pos) || (active_cnt > 0u && !vert)) {
            ws.arena.pos = tmp_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
        std::memset(bin, 0, (static_cast<size_t>(max_deg) + 1u) * sizeof(uint32_t));
        for (uint32_t u = 0; u < n; ++u) {
            if (!removed[u]) bin[deg[u]]++;
        }
        uint32_t start_pos = 0u;
        for (uint32_t d = 0u; d <= max_deg; ++d) {
            uint32_t num = bin[d];
            bin[d] = start_pos;
            start_pos += num;
        }
        for (uint32_t u = 0; u < n; ++u) {
            if (!removed[u]) {
                uint32_t du = deg[u];
                uint32_t p = bin[du]++;
                pos[u] = p;
                vert[p] = u;
            }
        }
        for (uint32_t d = max_deg; d >= 1u; --d) bin[d] = bin[d - 1u];
        bin[0] = 0u;

        for (uint32_t idx = 0u; idx < active_cnt; ++idx) {
            const uint32_t v = vert[idx];
            const uint32_t dv = deg[v];
            core[v] = dv;
            removed[v] = 1u;
            const uint32_t sv = row_start(v), lv = row_len(v);
            for (uint32_t k = 0u; k < lv; ++k) {
                const uint32_t u = nbr_at(sv + k);
                if (u < n && !removed[u] && deg[u] > dv) {
                    const uint32_t du = deg[u];
                    const uint32_t pu = pos[u];
                    const uint32_t pw = bin[du];
                    const uint32_t wv = vert[pw];
                    if (u != wv) {
                        pos[u] = pw;
                        vert[pu] = wv;
                        pos[wv] = pu;
                        vert[pw] = u;
                    }
                    bin[du]++;
                    deg[u] = du - 1u;
                }
            }
        }

        if (n > 0u) std::memset(out_vec_data, 0, static_cast<size_t>(n) * sizeof(int64_t));
        std::memset(out_vec_vbits, 0, vwords * sizeof(uint64_t));
        bool any_pos = false;
        for (uint32_t u = 0; u < n; ++u) {
            if (node_in(u)) {
                out_vec_data[u] = static_cast<int64_t>(core[u]);
                out_vec_vbits[u >> 6] |= (1ULL << (u & 63u));
                if (core[u] > 0u) any_pos = true;
            }
        }
        ws.arena.pos = tmp_mark;
        new (out_vec_hdr) VmVector();
        out_vec_hdr->elem_tag = kVecTagU64;
        out_vec_hdr->length = n;
        out_vec_hdr->i64_data = out_vec_data;
        out_vec_hdr->valid_bits = out_vec_vbits;
        ws.v_regs[dst] = out_vec_hdr;
        ws.set_zf(!any_pos);
        ws.state.pc += 1u;
    } else if (subop == 2u) {
        // ---------------------------------------------------------------------
        // Subop 2: .kcore_frontier — O(V + E) threshold queue peeling (no full
        // core decomposition when only core[u] >= k_thresh is requested!).
        // ---------------------------------------------------------------------
        const uint32_t k_thresh = static_cast<uint32_t>(imm_hi);
        uint32_t* deg = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t* queue = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint8_t* removed = (n > 0u) ? ws.arena.alloc_array<uint8_t>(n, 8) : nullptr;
        if (n > 0u && (!deg || !queue || !removed)) {
            ws.arena.pos = tmp_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
        }
        uint32_t q_head = 0u, q_tail = 0u;
        for (uint32_t u = 0; u < n; ++u) {
            if (!node_in(u)) {
                deg[u] = 0u;
                removed[u] = 1u;
            } else {
                const uint32_t du = row_len(u);
                deg[u] = du;
                if (du < k_thresh) {
                    removed[u] = 1u;
                    queue[q_tail++] = u;
                } else {
                    removed[u] = 0u;
                }
            }
        }
        while (q_head < q_tail) {
            const uint32_t u = queue[q_head++];
            const uint32_t su = row_start(u), lu = row_len(u);
            for (uint32_t i = 0u; i < lu; ++i) {
                const uint32_t v = nbr_at(su + i);
                if (v < n && !removed[v]) {
                    if (deg[v] > 0u) deg[v]--;
                    if (deg[v] < k_thresh) {
                        removed[v] = 1u;
                        queue[q_tail++] = v;
                    }
                }
            }
        }
        // Reuse queue[] to compact surviving vertex IDs in ascending order, then rewind
        uint32_t cnt = 0u;
        for (uint32_t u = 0; u < n; ++u) {
            if (!removed[u]) queue[cnt++] = u;
        }
        // Copy survivors into a tiny stack/arena slice after rewinding? Better: init_from_sorted_ids copies into ws.arena;
        // if we copy queue[0..cnt) to a temporary or just move it down before init:
        if (cnt > 0u) {
            // Copy survivors down before init_from_sorted_ids; rewind fully on failure so no scratch leaks.
            const size_t aligned_mark = (tmp_mark + 7u) & ~size_t(7u);
            std::memmove(ws.arena.base + aligned_mark, queue, static_cast<size_t>(cnt) * sizeof(uint32_t));
            const uint32_t* surv = reinterpret_cast<const uint32_t*>(ws.arena.base + aligned_mark);
            ws.arena.pos = aligned_mark + ((static_cast<size_t>(cnt) * sizeof(uint32_t) + 7u) & ~size_t(7u));
            if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, dom, n64, surv, cnt, ws.geometry, true)) {
                ws.arena.pos = full_mark;
                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                VM_DISPATCH();
            }
        } else {
            ws.arena.pos = tmp_mark;
            if (!ws.f_regs[dst].init_from_sorted_ids(ws.arena, dom, n64, nullptr, 0u, ws.geometry, true)) {
                ws.arena.pos = full_mark;
                ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
                VM_DISPATCH();
            }
        }
        ws.set_f_init(dst, true);
        ws.set_zf(cnt == 0u);
        ws.state.pc += 1u;
    } else {
        // ---------------------------------------------------------------------
        // Subop 3 (.tri_count_total) & Subop 4 (.tri_count_vec):
        // Materialized Degree-Oriented DAG (DODG): build compact sorted N+(u)
        // adjacency arrays in parallel (total edges E_dag <= E_undir, average
        // degree bounded by arboricity), then intersect N+(u) & N+(v) directly.
        // Every w in N+(u) ∩ N+(v) uniquely satisfies u <deg v <deg w.
        // ---------------------------------------------------------------------
        uint64_t* tri_u = nullptr;
        if (subop == 4u && n > 0u) {
            std::memset(out_vec_data, 0, static_cast<size_t>(n) * sizeof(int64_t));
            tri_u = reinterpret_cast<uint64_t*>(out_vec_data);
        }

        auto higher = [&](uint32_t a, uint32_t b) noexcept -> bool {
            const uint32_t da = row_len(a), db = row_len(b);
            return (da < db) || (da == db && a < b);
        };

        const uint32_t eff_dop = vm_effective_dop(ws.state.max_dop, ws.geometry.max_dop);
        const size_t dodg_mark = ws.arena.pos;
        uint32_t* dag_off = ws.arena.alloc_array<uint32_t>(static_cast<size_t>(n) + 1u, 8);
        uint32_t* dag_nbrs = nullptr;
        uint32_t e_dag = 0u;
        bool use_dodg = false;

        if (dag_off) {
            dag_off[0] = 0u;
            // Pass 1: count DODG out-degree per vertex
            auto count_dag_range = [&](uint32_t u_lo, uint32_t u_hi) noexcept {
                for (uint32_t u = u_lo; u < u_hi; ++u) {
                    if (!node_in(u)) { dag_off[u + 1u] = 0u; continue; }
                    const uint32_t su = row_start(u), lu = row_len(u);
                    if (lu < 2u) { dag_off[u + 1u] = 0u; continue; }
                    uint32_t cnt = 0u;
                    for (uint32_t iv = 0u; iv < lu; ++iv) {
                        const uint32_t v = nbr_at(su + iv);
                        if (v < n && higher(u, v)) ++cnt;
                    }
                    dag_off[u + 1u] = cnt;
                }
            };
            if (eff_dop > 1u && n >= 2048u) {
                vm_parallel_for_chunks(eff_dop, n, 1024u,
                    [&](uint32_t, uint32_t lo, uint32_t hi) noexcept { count_dag_range(lo, hi); });
            } else {
                count_dag_range(0u, n);
            }

            uint64_t e_dag_64 = 0ULL;
            for (uint32_t u = 0; u < n; ++u) {
                e_dag_64 += dag_off[u + 1u];
                dag_off[u + 1u] = static_cast<uint32_t>(e_dag_64);
            }
            if (e_dag_64 <= UINT32_MAX) {
                e_dag = static_cast<uint32_t>(e_dag_64);
                dag_nbrs = (e_dag > 0u) ? ws.arena.alloc_array<uint32_t>(e_dag, 8) : nullptr;
                if (e_dag == 0u || dag_nbrs != nullptr) {
                    use_dodg = true;
                }
            }
        }
        if (!use_dodg) {
            // Graceful O(0) scratch fallback when caller arena is tight (e.g. TB-scale SIMPLE_UNDIRECTED)
            ws.arena.pos = dodg_mark;
            dag_off = nullptr;
            dag_nbrs = nullptr;
        }

        // Pass 2: fill compact sorted N+(u) arrays
        if (use_dodg && e_dag > 0u) {
            auto fill_dag_range = [&](uint32_t u_lo, uint32_t u_hi) noexcept {
                for (uint32_t u = u_lo; u < u_hi; ++u) {
                    uint32_t pos = dag_off[u];
                    const uint32_t end_pos = dag_off[u + 1u];
                    if (pos == end_pos) continue;
                    const uint32_t su = row_start(u), lu = row_len(u);
                    for (uint32_t iv = 0u; iv < lu; ++iv) {
                        const uint32_t v = nbr_at(su + iv);
                        if (v < n && higher(u, v)) dag_nbrs[pos++] = v;
                    }
                }
            };
            if (eff_dop > 1u && n >= 2048u) {
                vm_parallel_for_chunks(eff_dop, n, 1024u,
                    [&](uint32_t, uint32_t lo, uint32_t hi) noexcept { fill_dag_range(lo, hi); });
            } else {
                fill_dag_range(0u, n);
            }
        }

        // Pass 3: intersect compact sorted N+(u) and N+(v) (or zero-scratch streaming fallback)
        uint64_t total_tri = 0ULL;
        if (use_dodg && e_dag > 0u) {
            if (eff_dop > 1u && n >= 2048u) {
                std::atomic<uint64_t> par_total{0ULL};
                vm_parallel_for_chunks(eff_dop, n, 64u, [&](uint32_t, uint32_t u_lo, uint32_t u_hi) noexcept {
                    uint64_t local_tri = 0ULL;
                    for (uint32_t u = u_lo; u < u_hi; ++u) {
                        const uint32_t su = dag_off[u], eu = dag_off[u + 1u];
                        const uint32_t du = eu - su;
                        if (du < 2u) continue;
                        const uint32_t* pu = dag_nbrs + su;
                        uint64_t u_tris = 0ULL;
                        for (uint32_t iv = 0u; iv < du; ++iv) {
                            const uint32_t v = pu[iv];
                            const uint32_t sv = dag_off[v], ev = dag_off[v + 1u];
                            const uint32_t dv = ev - sv;
                            if (dv == 0u) continue;
                            const uint32_t* pv = dag_nbrs + sv;
                            uint64_t v_tris = 0ULL;
                            if (static_cast<uint64_t>(dv) > static_cast<uint64_t>(du) * 16ULL) {
                                for (uint32_t iu = 0u; iu < du; ++iu) {
                                    const uint32_t wn = pu[iu];
                                    if (p3_sorted_contains(pv, dv, wn)) {
                                        local_tri++;
                                        if (tri_u) { u_tris++; v_tris++; vm_atomic_add_u64(&tri_u[wn], 1ULL); }
                                    }
                                }
                            } else if (static_cast<uint64_t>(du) > static_cast<uint64_t>(dv) * 16ULL) {
                                for (uint32_t jv = 0u; jv < dv; ++jv) {
                                    const uint32_t wn = pv[jv];
                                    if (p3_sorted_contains(pu, du, wn)) {
                                        local_tri++;
                                        if (tri_u) { u_tris++; v_tris++; vm_atomic_add_u64(&tri_u[wn], 1ULL); }
                                    }
                                }
                            } else {
                                uint32_t iu = 0u, jv = 0u;
                                while (iu < du && jv < dv) {
                                    const uint32_t wu = pu[iu];
                                    const uint32_t wv = pv[jv];
                                    if (wu < wv) { ++iu; }
                                    else if (wv < wu) { ++jv; }
                                    else {
                                        local_tri++;
                                        if (tri_u) { u_tris++; v_tris++; vm_atomic_add_u64(&tri_u[wu], 1ULL); }
                                        ++iu; ++jv;
                                    }
                                }
                            }
                            if (tri_u && v_tris > 0ULL) vm_atomic_add_u64(&tri_u[v], v_tris);
                        }
                        if (tri_u && u_tris > 0ULL) vm_atomic_add_u64(&tri_u[u], u_tris);
                    }
                    if (local_tri > 0ULL) par_total.fetch_add(local_tri, std::memory_order_relaxed);
                });
                total_tri = par_total.load(std::memory_order_acquire);
            } else {
                for (uint32_t u = 0; u < n; ++u) {
                    const uint32_t su = dag_off[u], eu = dag_off[u + 1u];
                    const uint32_t du = eu - su;
                    if (du < 2u) continue;
                    const uint32_t* pu = dag_nbrs + su;
                    for (uint32_t iv = 0u; iv < du; ++iv) {
                        const uint32_t v = pu[iv];
                        const uint32_t sv = dag_off[v], ev = dag_off[v + 1u];
                        const uint32_t dv = ev - sv;
                        if (dv == 0u) continue;
                        const uint32_t* pv = dag_nbrs + sv;
                        if (static_cast<uint64_t>(dv) > static_cast<uint64_t>(du) * 16ULL) {
                            for (uint32_t iu = 0u; iu < du; ++iu) {
                                const uint32_t wn = pu[iu];
                                if (p3_sorted_contains(pv, dv, wn)) {
                                    total_tri++;
                                    if (tri_u) { tri_u[u]++; tri_u[v]++; tri_u[wn]++; }
                                }
                            }
                        } else if (static_cast<uint64_t>(du) > static_cast<uint64_t>(dv) * 16ULL) {
                            for (uint32_t jv = 0u; jv < dv; ++jv) {
                                const uint32_t wn = pv[jv];
                                if (p3_sorted_contains(pu, du, wn)) {
                                    total_tri++;
                                    if (tri_u) { tri_u[u]++; tri_u[v]++; tri_u[wn]++; }
                                }
                            }
                        } else {
                            uint32_t iu = 0u, jv = 0u;
                            while (iu < du && jv < dv) {
                                const uint32_t wu = pu[iu];
                                const uint32_t wv = pv[jv];
                                if (wu < wv) { ++iu; }
                                else if (wv < wu) { ++jv; }
                                else {
                                    total_tri++;
                                    if (tri_u) { tri_u[u]++; tri_u[v]++; tri_u[wu]++; }
                                    ++iu; ++jv;
                                }
                            }
                        }
                    }
                }
            }
        } else if (!use_dodg) {
            // Zero-O(E)-scratch streaming DODG-on-the-fly intersection
            auto sorted_contains_row = [&](uint32_t base_off, uint32_t len, uint32_t target) noexcept -> bool {
                if (!direct_csr) {
                    return p3_sorted_contains(adj_nbrs + base_off, len, target);
                }
                uint32_t lo = 0u, hi = len;
                while (lo < hi) {
                    uint32_t mid = lo + ((hi - lo) >> 1);
                    uint32_t mv = static_cast<uint32_t>(rel->csr_col_tgt(base_off + mid));
                    if (mv < target) lo = mid + 1u;
                    else if (mv > target) hi = mid;
                    else return true;
                }
                return false;
            };
            if (eff_dop > 1u && n >= 2048u) {
                std::atomic<uint64_t> par_total{0ULL};
                vm_parallel_for_chunks(eff_dop, n, 64u, [&](uint32_t, uint32_t u_lo, uint32_t u_hi) noexcept {
                    uint64_t local_tri = 0ULL;
                    for (uint32_t u = u_lo; u < u_hi; ++u) {
                        if (!node_in(u)) continue;
                        const uint32_t su = row_start(u), lu = row_len(u);
                        if (lu < 2u) continue;
                        uint64_t u_tris = 0ULL;
                        for (uint32_t iv = 0u; iv < lu; ++iv) {
                            const uint32_t v = nbr_at(su + iv);
                            if (v >= n || !higher(u, v)) continue;
                            const uint32_t sv = row_start(v), lv = row_len(v);
                            if (lv < 2u) continue;
                            uint64_t v_tris = 0ULL;
                            if (static_cast<uint64_t>(lv) > static_cast<uint64_t>(lu) * 16ULL) {
                                for (uint32_t iu = 0u; iu < lu; ++iu) {
                                    const uint32_t wn = nbr_at(su + iu);
                                    if (wn < n && higher(v, wn) && sorted_contains_row(sv, lv, wn)) {
                                        local_tri++;
                                        if (tri_u) { u_tris++; v_tris++; vm_atomic_add_u64(&tri_u[wn], 1ULL); }
                                    }
                                }
                            } else {
                                uint32_t iu = 0u, jv = 0u;
                                while (iu < lu && jv < lv) {
                                    const uint32_t wu = nbr_at(su + iu);
                                    const uint32_t wv = nbr_at(sv + jv);
                                    if (wu < wv) { ++iu; }
                                    else if (wv < wu) { ++jv; }
                                    else {
                                        if (wu < n && higher(v, wu)) {
                                            local_tri++;
                                            if (tri_u) { u_tris++; v_tris++; vm_atomic_add_u64(&tri_u[wu], 1ULL); }
                                        }
                                        ++iu; ++jv;
                                    }
                                }
                            }
                            if (tri_u && v_tris > 0ULL) vm_atomic_add_u64(&tri_u[v], v_tris);
                        }
                        if (tri_u && u_tris > 0ULL) vm_atomic_add_u64(&tri_u[u], u_tris);
                    }
                    if (local_tri > 0ULL) par_total.fetch_add(local_tri, std::memory_order_relaxed);
                });
                total_tri = par_total.load(std::memory_order_acquire);
            } else {
                for (uint32_t u = 0; u < n; ++u) {
                    if (!node_in(u)) continue;
                    const uint32_t su = row_start(u), lu = row_len(u);
                    if (lu < 2u) continue;
                    for (uint32_t iv = 0u; iv < lu; ++iv) {
                        const uint32_t v = nbr_at(su + iv);
                        if (v >= n || !higher(u, v)) continue;
                        const uint32_t sv = row_start(v), lv = row_len(v);
                        if (lv < 2u) continue;
                        if (static_cast<uint64_t>(lv) > static_cast<uint64_t>(lu) * 16ULL) {
                            for (uint32_t iu = 0u; iu < lu; ++iu) {
                                const uint32_t wn = nbr_at(su + iu);
                                if (wn < n && higher(v, wn) && sorted_contains_row(sv, lv, wn)) {
                                    total_tri++;
                                    if (tri_u) { tri_u[u]++; tri_u[v]++; tri_u[wn]++; }
                                }
                            }
                        } else {
                            uint32_t iu = 0u, jv = 0u;
                            while (iu < lu && jv < lv) {
                                const uint32_t wu = nbr_at(su + iu);
                                const uint32_t wv = nbr_at(sv + jv);
                                if (wu < wv) { ++iu; }
                                else if (wv < wu) { ++jv; }
                                else {
                                    if (wu < n && higher(v, wu)) {
                                        total_tri++;
                                        if (tri_u) { tri_u[u]++; tri_u[v]++; tri_u[wu]++; }
                                    }
                                    ++iu; ++jv;
                                }
                            }
                        }
                    }
                }
            }
        }

        if (subop == 3u) {
            ws.arena.pos = tmp_mark;
            ws.write_r(dst, static_cast<uint8_t>(ScalarType::SCALAR_U64), total_tri);
            p1_set_scalar_flags(ws, true, total_tri);
            ws.state.pc += 1u;
        } else {
            std::memset(out_vec_vbits, 0, vwords * sizeof(uint64_t));
            for (uint32_t u = 0; u < n; ++u) {
                if (node_in(u)) {
                    out_vec_vbits[u >> 6] |= (1ULL << (u & 63u));
                }
            }
            ws.arena.pos = tmp_mark;
            new (out_vec_hdr) VmVector();
            out_vec_hdr->elem_tag = kVecTagU64;
            out_vec_hdr->length = n;
            out_vec_hdr->i64_data = out_vec_data;
            out_vec_hdr->valid_bits = out_vec_vbits;
            ws.v_regs[dst] = out_vec_hdr;
            ws.set_zf(total_tri == 0ULL);
            ws.state.pc += 1u;
        }
    }
    } else if (subop == 5u || subop == 6u) {
        // ---------------------------------------------------------------------
        // Subops 5 & 6: .bfs_levels / .bfs_parent — Direction-Optimizing BFS
        // Fixed O(V) scratch (8.25 * V B), deterministic min-u parent tree,
        // Beamer CSC pull pass when has_csc, and OP_SET_MAX_DOP parallelism.
        // ---------------------------------------------------------------------
        const VmFrontier* f_src = p3_get_f1bit(ws, s1);
        if (!f_src) VM_DISPATCH();
        if (f_src->domain_id != dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }

        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        int64_t* out = (n > 0u) ? ws.arena.alloc_array<int64_t>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out) || !vbits || !ov) { ws.arena.pos = full_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        const size_t tmp_mark = ws.arena.pos;
        const size_t bwords = (static_cast<size_t>(n) + 63u) >> 6;
        int32_t* level = (n > 0u) ? ws.arena.alloc_array<int32_t>(n, 8) : nullptr;
        uint32_t* parent = (subop == 6u && n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint64_t* cur_bits = (bwords > 0u) ? ws.arena.alloc_array<uint64_t>(bwords, 8) : nullptr;
        uint64_t* next_bits = (bwords > 0u) ? ws.arena.alloc_array<uint64_t>(bwords, 8) : nullptr;
        if ((n > 0u && (!level || (subop == 6u && !parent))) || (bwords > 0u && (!cur_bits || !next_bits))) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        for (uint32_t i = 0; i < n; ++i) level[i] = -1;
        if (parent) {
            for (uint32_t i = 0; i < n; ++i) parent[i] = UINT32_MAX;
        }
        if (bwords > 0u) std::memset(cur_bits, 0, bwords * sizeof(uint64_t));

        uint64_t cur_cnt = 0ULL;
        bool any_reached = false;
        for (uint32_t u = 0; u < n; ++u) {
            if (f_src->contains_1bit(u) && node_in(u)) {
                level[u] = 0;
                if (parent) parent[u] = u;
                cur_bits[u >> 6] |= (1ULL << (u & 63u));
                ++cur_cnt;
                any_reached = true;
            }
        }

        const uint32_t max_depth = (imm_hi == 0u) ? static_cast<uint32_t>(INT32_MAX) : static_cast<uint32_t>(imm_hi);
        const uint32_t eff_dop = vm_effective_dop(ws.state.max_dop, ws.geometry.max_dop);
        uint32_t depth = 0u;
        while (cur_cnt > 0ULL && depth < max_depth) {
            const int32_t next_d = static_cast<int32_t>(depth + 1u);
            std::memset(next_bits, 0, bwords * sizeof(uint64_t));
            uint64_t next_cnt = 0ULL;

            const bool use_pull = (has_valid_csc && cur_cnt * 14ULL > n);
            if (use_pull) {
                if (eff_dop > 1u && n >= 2048u) {
                    uint64_t thread_cnts[64] = {};
                    const uint32_t nw = (eff_dop > 64u) ? 64u : eff_dop;
                    vm_parallel_for_chunks(nw, static_cast<uint32_t>(bwords), 32u,
                        [&](uint32_t tid, uint32_t w_lo, uint32_t w_hi) noexcept {
                            uint64_t local_cnt = 0ULL;
                            for (uint32_t w_idx = w_lo; w_idx < w_hi; ++w_idx) {
                                const uint32_t v_base = w_idx << 6;
                                const uint32_t v_end = (n - v_base < 64u) ? n : (v_base + 64u);
                                uint64_t out_w = 0ULL;
                                for (uint32_t v = v_base; v < v_end; ++v) {
                                    if (level[v] != -1 || !node_in(v)) continue;
                                    const uint64_t rs = rel->csc_row_off(v);
                                    const uint64_t re = rel->csc_row_off(v + 1u);
                                    uint32_t min_p = UINT32_MAX;
                                    for (uint64_t e = rs; e < re; ++e) {
                                        const uint64_t u64 = rel->csc_col_src(e);
                                        if (u64 < n) {
                                            const uint32_t u = static_cast<uint32_t>(u64);
                                            if ((cur_bits[u >> 6] & (1ULL << (u & 63u))) != 0ULL) {
                                                if (u < min_p) min_p = u;
                                                if (!parent) break;
                                            }
                                        }
                                    }
                                    if (min_p != UINT32_MAX) {
                                        level[v] = next_d;
                                        if (parent) parent[v] = min_p;
                                        out_w |= (1ULL << (v & 63u));
                                        ++local_cnt;
                                    }
                                }
                                next_bits[w_idx] = out_w;
                            }
                            thread_cnts[tid] += local_cnt;
                        });
                    for (uint32_t t = 0; t < nw; ++t) next_cnt += thread_cnts[t];
                } else {
                    for (uint32_t v = 0; v < n; ++v) {
                        if (level[v] != -1 || !node_in(v)) continue;
                        const uint64_t rs = rel->csc_row_off(v);
                        const uint64_t re = rel->csc_row_off(v + 1u);
                        uint32_t min_p = UINT32_MAX;
                        for (uint64_t e = rs; e < re; ++e) {
                            const uint64_t u64 = rel->csc_col_src(e);
                            if (u64 < n) {
                                const uint32_t u = static_cast<uint32_t>(u64);
                                if ((cur_bits[u >> 6] & (1ULL << (u & 63u))) != 0ULL) {
                                    if (u < min_p) min_p = u;
                                    if (!parent) break;
                                }
                            }
                        }
                        if (min_p != UINT32_MAX) {
                            level[v] = next_d;
                            if (parent) parent[v] = min_p;
                            next_bits[v >> 6] |= (1ULL << (v & 63u));
                            ++next_cnt;
                        }
                    }
                }
            } else {
                // Push pass (ascending u guarantees first discoverer is min-u parent!)
                for (size_t wi = 0; wi < bwords; ++wi) {
                    uint64_t bw = cur_bits[wi];
                    while (bw != 0ULL) {
                        const uint32_t bit = static_cast<uint32_t>(std::countr_zero(bw));
                        bw &= (bw - 1ULL);
                        const uint32_t u = static_cast<uint32_t>((wi << 6) | bit);
                        if (u >= n || u + 1u >= rel->row_off_len) continue;
                        const uint64_t rs = rel->csr_row_off(u);
                        const uint64_t re = rel->csr_row_off(u + 1u);
                        for (uint64_t e = rs; e < re; ++e) {
                            const uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 < n) {
                                const uint32_t v = static_cast<uint32_t>(v64);
                                if (!node_in(v)) continue;
                                if (level[v] == -1) {
                                    level[v] = next_d;
                                    if (parent) parent[v] = u;
                                    next_bits[v >> 6] |= (1ULL << (v & 63u));
                                    ++next_cnt;
                                } else if (parent && level[v] == next_d && u < parent[v]) {
                                    parent[v] = u;
                                }
                            }
                        }
                    }
                }
            }
            uint64_t* tmp_b = cur_bits;
            cur_bits = next_bits;
            next_bits = tmp_b;
            cur_cnt = next_cnt;
            ++depth;
        }

        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        for (uint32_t i = 0; i < n; ++i) {
            if (subop == 5u) {
                out[i] = static_cast<int64_t>(level[i]);
            } else {
                out[i] = (parent[i] == UINT32_MAX) ? -1LL : static_cast<int64_t>(parent[i]);
            }
            vbits[i >> 6] |= (1ULL << (i & 63u));
        }
        ws.arena.pos = tmp_mark;
        new (ov) VmVector();
        ov->elem_tag = kVecTagI64;
        ov->length = n;
        ov->i64_data = out;
        ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(!any_reached);
        ws.state.pc += 1u;
    } else if (subop == 7u) {
        // ---------------------------------------------------------------------
        // Subop 7: .sssp_delta — Fixed-memory O(V) indexed min-heap SSSP
        // (16 * V B scratch, non-negative finite edge weights, +Inf unreachable).
        // ---------------------------------------------------------------------
        const VmFrontier* f_src = p3_get_f1bit(ws, s1);
        if (!f_src) VM_DISPATCH();
        if (f_src->domain_id != dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }

        const VmVector* weight_col = nullptr;
        if (imm_hi != 0xFFFFu) {
            weight_col = p3_find_edge_attr(*rel, imm_hi);
            if (!weight_col) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
            if (!p2_is_numeric_vec(weight_col)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
        }

        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        double* out = (n > 0u) ? ws.arena.alloc_array<double>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out) || !vbits || !ov) { ws.arena.pos = full_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        const size_t tmp_mark = ws.arena.pos;
        uint32_t* heap = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t* pos = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        if (n > 0u && (!heap || !pos)) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        const double kInf = std::numeric_limits<double>::infinity();
        for (uint32_t i = 0; i < n; ++i) {
            out[i] = kInf;
            pos[i] = UINT32_MAX;
        }
        uint32_t hsz = 0u;
        auto sift_up = [&](uint32_t idx) noexcept {
            const uint32_t u = heap[idx];
            const double du = out[u];
            while (idx > 0u) {
                const uint32_t p = (idx - 1u) >> 1;
                const uint32_t pu = heap[p];
                if (out[pu] <= du) break;
                heap[idx] = pu;
                pos[pu] = idx;
                idx = p;
            }
            heap[idx] = u;
            pos[u] = idx;
        };
        auto sift_down = [&](uint32_t idx) noexcept {
            const uint32_t u = heap[idx];
            const double du = out[u];
            for (;;) {
                uint32_t l = (idx << 1) + 1u;
                if (l >= hsz) break;
                uint32_t r = l + 1u;
                uint32_t best = (r < hsz && out[heap[r]] < out[heap[l]]) ? r : l;
                if (du <= out[heap[best]]) break;
                heap[idx] = heap[best];
                pos[heap[idx]] = idx;
                idx = best;
            }
            heap[idx] = u;
            pos[u] = idx;
        };
        auto push_or_dec = [&](uint32_t v, double nd) noexcept {
            out[v] = nd;
            if (pos[v] == UINT32_MAX) {
                const uint32_t idx = hsz++;
                heap[idx] = v;
                pos[v] = idx;
                sift_up(idx);
            } else {
                sift_up(pos[v]);
            }
        };

        bool any_reached = false;
        for (uint32_t u = 0; u < n; ++u) {
            if (f_src->contains_1bit(u) && node_in(u)) {
                push_or_dec(u, 0.0);
                any_reached = true;
            }
        }

        while (hsz > 0u) {
            const uint32_t u = heap[0];
            pos[u] = UINT32_MAX;
            --hsz;
            if (hsz > 0u) {
                heap[0] = heap[hsz];
                pos[heap[0]] = 0u;
                sift_down(0u);
            }
            const double du = out[u];
            if (u + 1u >= rel->row_off_len) continue;
            const uint64_t rs = rel->csr_row_off(u);
            const uint64_t re = rel->csr_row_off(u + 1u);
            for (uint64_t e = rs; e < re; ++e) {
                const uint64_t v64 = rel->csr_col_tgt(e);
                if (v64 >= n) continue;
                const uint32_t v = static_cast<uint32_t>(v64);
                if (!node_in(v)) continue;
                double ew = 1.0;
                if (weight_col) {
                    if (e >= weight_col->length) {
                        ws.arena.pos = tmp_mark;
                        ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                        VM_DISPATCH();
                    }
                    if (!weight_col->is_valid_at(static_cast<uint32_t>(e))) {
                        ws.arena.pos = tmp_mark;
                        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                        VM_DISPATCH();
                    }
                    ew = p2_read_numeric_as_f64(*weight_col, static_cast<uint32_t>(e));
                }
                if (!std::isfinite(ew) || ew < 0.0) {
                    ws.arena.pos = full_mark;
                    ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                    VM_DISPATCH();
                }
                const double nd = du + ew;
                if (nd < out[v]) {
                    push_or_dec(v, nd);
                }
            }
        }

        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        for (uint32_t i = 0; i < n; ++i) vbits[i >> 6] |= (1ULL << (i & 63u));
        ws.arena.pos = tmp_mark;
        new (ov) VmVector();
        ov->elem_tag = kVecTagF64;
        ov->length = n;
        ov->f64_data = out;
        ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(!any_reached);
        ws.state.pc += 1u;
    } else if (subop == 8u) {
        // ---------------------------------------------------------------------
        // Subop 8: .pagerank_pull — Fused Pull PageRank (constant 20 * V B
        // ping-pong scratch, parallel zero-atomic CSC pull when has_csc, CSR
        // push fallback when !has_csc, exact dangling mass redistribution).
        // ---------------------------------------------------------------------
        if (!ws.is_r_valid(s1) || ws.read_r_type(s1) != static_cast<uint8_t>(ScalarType::SCALAR_F64)) {
            ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH;
            VM_DISPATCH();
        }
        const double damp = p1_bits_to_f64(ws.read_r_raw(s1));
        if (std::isnan(damp) || damp <= 0.0 || damp >= 1.0) {
            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
            VM_DISPATCH();
        }
        const uint32_t iters = (imm_hi == 0u) ? 20u : static_cast<uint32_t>(imm_hi);

        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        double* out = (n > 0u) ? ws.arena.alloc_array<double>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out) || !vbits || !ov) { ws.arena.pos = full_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        const size_t tmp_mark = ws.arena.pos;
        double* r_buf = (n > 0u) ? ws.arena.alloc_array<double>(n, 8) : nullptr;
        uint32_t* out_deg = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        if (n > 0u && (!r_buf || !out_deg)) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }

        uint32_t active_n = 0u;
        for (uint32_t u = 0; u < n; ++u) {
            out_deg[u] = 0u;
            if (!node_in(u)) continue;
            ++active_n;
            if (u + 1u < rel->row_off_len) {
                const uint64_t rs = rel->csr_row_off(u);
                const uint64_t re = rel->csr_row_off(u + 1u);
                if (f_mask == nullptr) {
                    out_deg[u] = static_cast<uint32_t>(re - rs);
                } else {
                    uint32_t deg = 0u;
                    for (uint64_t e = rs; e < re; ++e) {
                        const uint64_t v64 = rel->csr_col_tgt(e);
                        if (v64 < n && node_in(static_cast<uint32_t>(v64))) ++deg;
                    }
                    out_deg[u] = deg;
                }
            }
        }

        if (active_n == 0u) {
            for (uint32_t i = 0; i < n; ++i) out[i] = 0.0;
        } else {
            const double inv_n = 1.0 / static_cast<double>(active_n);
            double* r_cur = out;
            double* r_next = r_buf;
            for (uint32_t u = 0; u < n; ++u) r_cur[u] = node_in(u) ? inv_n : 0.0;

            const bool use_pull = has_valid_csc;
            const uint32_t eff_dop = vm_effective_dop(ws.state.max_dop, ws.geometry.max_dop);
            for (uint32_t it = 0; it < iters; ++it) {
                double dangling = 0.0;
                if (use_pull) {
                    // Pre-scale r_cur[u] = damp * (r_cur[u] / out_deg[u]) in-place once per vertex
                    // so the inner CSC pull loop performs zero divisions and zero out_deg[u] loads.
                    for (uint32_t u = 0; u < n; ++u) {
                        if (!node_in(u)) {
                            r_cur[u] = 0.0;
                        } else if (out_deg[u] == 0u) {
                            dangling += r_cur[u];
                            r_cur[u] = 0.0;
                        } else {
                            r_cur[u] = damp * (r_cur[u] / static_cast<double>(out_deg[u]));
                        }
                    }
                    const double base = ((1.0 - damp) + damp * dangling) * inv_n;
                    auto pull_range = [&](uint32_t lo, uint32_t hi) noexcept {
                        if (f_mask == nullptr) {
                            for (uint32_t v = lo; v < hi; ++v) {
                                double acc = base;
                                const uint64_t rs = rel->csc_row_off(v);
                                const uint64_t re = rel->csc_row_off(v + 1u);
                                for (uint64_t e = rs; e < re; ++e) {
                                    const uint64_t u64 = rel->csc_col_src(e);
                                    if (u64 < n) acc += r_cur[static_cast<uint32_t>(u64)];
                                }
                                r_next[v] = acc;
                            }
                        } else {
                            for (uint32_t v = lo; v < hi; ++v) {
                                if (!node_in(v)) { r_next[v] = 0.0; continue; }
                                double acc = base;
                                const uint64_t rs = rel->csc_row_off(v);
                                const uint64_t re = rel->csc_row_off(v + 1u);
                                for (uint64_t e = rs; e < re; ++e) {
                                    const uint64_t u64 = rel->csc_col_src(e);
                                    if (u64 < n) acc += r_cur[static_cast<uint32_t>(u64)];
                                }
                                r_next[v] = acc;
                            }
                        }
                    };
                    if (eff_dop > 1u && n >= 2048u) {
                        vm_parallel_for_chunks(eff_dop, n, 1024u,
                            [&](uint32_t, uint32_t lo, uint32_t hi) noexcept { pull_range(lo, hi); });
                    } else {
                        pull_range(0u, n);
                    }
                } else {
                    for (uint32_t u = 0; u < n; ++u) {
                        if (node_in(u) && out_deg[u] == 0u) dangling += r_cur[u];
                    }
                    const double base = ((1.0 - damp) + damp * dangling) * inv_n;
                    for (uint32_t v = 0; v < n; ++v) r_next[v] = node_in(v) ? base : 0.0;
                    for (uint32_t u = 0; u < n; ++u) {
                        if (!node_in(u) || out_deg[u] == 0u || u + 1u >= rel->row_off_len) continue;
                        const double contrib = damp * (r_cur[u] / static_cast<double>(out_deg[u]));
                        const uint64_t rs = rel->csr_row_off(u);
                        const uint64_t re = rel->csr_row_off(u + 1u);
                        for (uint64_t e = rs; e < re; ++e) {
                            const uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 < n) {
                                const uint32_t v = static_cast<uint32_t>(v64);
                                if (node_in(v)) r_next[v] += contrib;
                            }
                        }
                    }
                }
                double* tmp_p = r_cur;
                r_cur = r_next;
                r_next = tmp_p;
            }
            if (r_cur != out && n > 0u) {
                std::memcpy(out, r_cur, static_cast<size_t>(n) * sizeof(double));
            }
        }

        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        for (uint32_t i = 0; i < n; ++i) vbits[i >> 6] |= (1ULL << (i & 63u));
        ws.arena.pos = tmp_mark;
        new (ov) VmVector();
        ov->elem_tag = kVecTagF64;
        ov->length = n;
        ov->f64_data = out;
        ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(active_n == 0u);
        ws.state.pc += 1u;
    } else if (subop == 9u) {
        // ---------------------------------------------------------------------
        // Subop 9: .scc_fb_color — Iterative Kosaraju SCC directly over CSR+CSC
        // (zero topology synthesis, zero recursion, strictly O(V) scratch).
        // ---------------------------------------------------------------------
        if (!has_valid_csc) {
            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
            VM_DISPATCH();
        }
        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        int64_t* out = (n > 0u) ? ws.arena.alloc_array<int64_t>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out) || !vbits || !ov) { ws.arena.pos = full_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        const size_t tmp_mark = ws.arena.pos;
        uint32_t* stk = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint64_t* cur = (n > 0u) ? ws.arena.alloc_array<uint64_t>(n, 8) : nullptr;
        uint32_t* order = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t* comp = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint64_t* vis = ws.arena.alloc_array<uint64_t>(vwords, 8);
        if ((n > 0u && (!stk || !cur || !order || !comp)) || !vis) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        std::memset(vis, 0, vwords * sizeof(uint64_t));
        uint32_t ord_len = 0u;

        // Pass 1: iterative DFS on CSR for finish order
        for (uint32_t start = 0; start < n; ++start) {
            if (!node_in(start) || ((vis[start >> 6] & (1ULL << (start & 63u))) != 0ULL)) continue;
            uint32_t sp = 0u;
            vis[start >> 6] |= (1ULL << (start & 63u));
            stk[sp] = start;
            cur[sp] = (start + 1u < rel->row_off_len) ? rel->csr_row_off(start) : 0ULL;
            ++sp;
            while (sp > 0u) {
                const uint32_t u = stk[sp - 1u];
                const uint64_t re = (u + 1u < rel->row_off_len) ? rel->csr_row_off(u + 1u) : 0ULL;
                if (cur[sp - 1u] < re) {
                    const uint64_t e = cur[sp - 1u]++;
                    const uint64_t v64 = rel->csr_col_tgt(e);
                    if (v64 < n) {
                        const uint32_t v = static_cast<uint32_t>(v64);
                        if (node_in(v) && ((vis[v >> 6] & (1ULL << (v & 63u))) == 0ULL)) {
                            vis[v >> 6] |= (1ULL << (v & 63u));
                            stk[sp] = v;
                            cur[sp] = (v + 1u < rel->row_off_len) ? rel->csr_row_off(v) : 0ULL;
                            ++sp;
                        }
                    }
                } else {
                    order[ord_len++] = u;
                    --sp;
                }
            }
        }

        // Pass 2: iterative BFS/DFS on CSC in reverse finish order, canonicalizing to min-ID
        for (uint32_t i = 0; i < n; ++i) comp[i] = UINT32_MAX;
        for (uint32_t idx = ord_len; idx > 0u; --idx) {
            const uint32_t root = order[idx - 1u];
            if (comp[root] != UINT32_MAX) continue;
            uint32_t q_head = 0u, q_tail = 0u;
            uint32_t min_id = root;
            comp[root] = root;
            stk[q_tail++] = root;
            while (q_head < q_tail) {
                const uint32_t u = stk[q_head++];
                if (u < min_id) min_id = u;
                const uint64_t rs = rel->csc_row_off(u);
                const uint64_t re = rel->csc_row_off(u + 1u);
                for (uint64_t e = rs; e < re; ++e) {
                    const uint64_t p64 = rel->csc_col_src(e);
                    if (p64 < n) {
                        const uint32_t p = static_cast<uint32_t>(p64);
                        if (node_in(p) && comp[p] == UINT32_MAX) {
                            comp[p] = root;
                            stk[q_tail++] = p;
                        }
                    }
                }
            }
            for (uint32_t j = 0; j < q_tail; ++j) comp[stk[j]] = min_id;
        }

        if (n > 0u) std::memset(out, 0, static_cast<size_t>(n) * sizeof(int64_t));
        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        bool any = false;
        for (uint32_t u = 0; u < n; ++u) {
            if (node_in(u)) {
                out[u] = static_cast<int64_t>(comp[u]);
                vbits[u >> 6] |= (1ULL << (u & 63u));
                any = true;
            }
        }
        ws.arena.pos = tmp_mark;
        new (ov) VmVector();
        ov->elem_tag = kVecTagU64;
        ov->length = n;
        ov->i64_data = out;
        ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(!any);
        ws.state.pc += 1u;
    } else if (subop == 10u) {
        // ---------------------------------------------------------------------
        // Subop 10: .topo_sort — Kahn topological sort with min-ID min-heap
        // (12 * V B fixed scratch; rejects directed cycles with ERR_INVALID_OPERAND).
        // ---------------------------------------------------------------------
        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        int64_t* out = (n > 0u) ? ws.arena.alloc_array<int64_t>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out) || !vbits || !ov) { ws.arena.pos = full_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        const size_t tmp_mark = ws.arena.pos;
        uint32_t* in_deg = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t* heap = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        if (n > 0u && (!in_deg || !heap)) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        if (n > 0u) std::memset(in_deg, 0, static_cast<size_t>(n) * sizeof(uint32_t));
        uint32_t active_n = 0u;
        for (uint32_t u = 0; u < n; ++u) {
            if (!node_in(u)) continue;
            ++active_n;
            if (u + 1u < rel->row_off_len) {
                const uint64_t rs = rel->csr_row_off(u);
                const uint64_t re = rel->csr_row_off(u + 1u);
                for (uint64_t e = rs; e < re; ++e) {
                    const uint64_t v64 = rel->csr_col_tgt(e);
                    if (v64 < n && node_in(static_cast<uint32_t>(v64))) ++in_deg[static_cast<uint32_t>(v64)];
                }
            }
        }
        uint32_t hsz = 0u;
        auto heap_push = [&](uint32_t val) noexcept {
            uint32_t idx = hsz++;
            while (idx > 0u) {
                uint32_t p = (idx - 1u) >> 1;
                if (heap[p] <= val) break;
                heap[idx] = heap[p];
                idx = p;
            }
            heap[idx] = val;
        };
        auto heap_pop = [&]() noexcept -> uint32_t {
            uint32_t top = heap[0];
            uint32_t last = heap[--hsz];
            if (hsz > 0u) {
                uint32_t idx = 0u;
                for (;;) {
                    uint32_t l = (idx << 1) + 1u;
                    if (l >= hsz) break;
                    uint32_t r = l + 1u;
                    uint32_t best = (r < hsz && heap[r] < heap[l]) ? r : l;
                    if (last <= heap[best]) break;
                    heap[idx] = heap[best];
                    idx = best;
                }
                heap[idx] = last;
            }
            return top;
        };
        for (uint32_t u = 0; u < n; ++u) {
            if (node_in(u) && in_deg[u] == 0u) heap_push(u);
        }
        if (n > 0u) std::memset(out, 0, static_cast<size_t>(n) * sizeof(int64_t));
        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        uint32_t emitted = 0u;
        while (hsz > 0u) {
            const uint32_t u = heap_pop();
            out[u] = static_cast<int64_t>(emitted++);
            vbits[u >> 6] |= (1ULL << (u & 63u));
            if (u + 1u < rel->row_off_len) {
                const uint64_t rs = rel->csr_row_off(u);
                const uint64_t re = rel->csr_row_off(u + 1u);
                for (uint64_t e = rs; e < re; ++e) {
                    const uint64_t v64 = rel->csr_col_tgt(e);
                    if (v64 < n) {
                        const uint32_t v = static_cast<uint32_t>(v64);
                        if (node_in(v) && --in_deg[v] == 0u) heap_push(v);
                    }
                }
            }
        }
        ws.arena.pos = tmp_mark;
        if (emitted < active_n) {
            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
            VM_DISPATCH();
        }
        new (ov) VmVector();
        ov->elem_tag = kVecTagU64;
        ov->length = n;
        ov->i64_data = out;
        ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(active_n == 0u);
        ws.state.pc += 1u;
    } else if (subop == 11u) {
        // ---------------------------------------------------------------------
        // Subop 11: .lpa — Synchronous deterministic Label Propagation (min-label
        // tie-break, ping-pong 8 * V B scratch).
        // ---------------------------------------------------------------------
        const uint32_t iters = (imm_hi == 0u) ? 10u : static_cast<uint32_t>(imm_hi);
        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        int64_t* out = (n > 0u) ? ws.arena.alloc_array<int64_t>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out) || !vbits || !ov) { ws.arena.pos = full_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        const size_t tmp_mark = ws.arena.pos;
        uint32_t* lbl = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t* nxt = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t max_deg = 1u;
        uint32_t active_n = 0u;
        for (uint32_t u = 0; u < n; ++u) {
            if (!node_in(u)) continue;
            ++active_n;
            if (u + 1u < rel->row_off_len) {
                uint32_t d = static_cast<uint32_t>(rel->csr_row_off(u + 1u) - rel->csr_row_off(u));
                if (d > max_deg) max_deg = d;
            }
        }
        uint32_t* nbr_buf = ws.arena.alloc_array<uint32_t>(max_deg, 8);
        if ((n > 0u && (!lbl || !nxt)) || !nbr_buf) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        for (uint32_t u = 0; u < n; ++u) lbl[u] = u;

        auto sort_u32 = [](uint32_t* a, uint32_t len) noexcept {
            if (len <= 24u) {
                for (uint32_t i = 1u; i < len; ++i) {
                    const uint32_t key = a[i];
                    uint32_t j = i;
                    while (j > 0u && a[j - 1u] > key) {
                        a[j] = a[j - 1u];
                        --j;
                    }
                    a[j] = key;
                }
                return;
            }
            // In-place heapsort (zero recursion, zero STL, O(d log d))
            for (uint32_t i = len >> 1; i > 0u; --i) {
                uint32_t idx = i - 1u;
                uint32_t v = a[idx];
                for (;;) {
                    uint32_t l = (idx << 1) + 1u;
                    if (l >= len) break;
                    uint32_t r = l + 1u;
                    uint32_t best = (r < len && a[r] > a[l]) ? r : l;
                    if (v >= a[best]) break;
                    a[idx] = a[best];
                    idx = best;
                }
                a[idx] = v;
            }
            for (uint32_t end = len; end > 1u; --end) {
                uint32_t v = a[end - 1u];
                a[end - 1u] = a[0];
                uint32_t idx = 0u;
                const uint32_t lim = end - 1u;
                for (;;) {
                    uint32_t l = (idx << 1) + 1u;
                    if (l >= lim) break;
                    uint32_t r = l + 1u;
                    uint32_t best = (r < lim && a[r] > a[l]) ? r : l;
                    if (v >= a[best]) break;
                    a[idx] = a[best];
                    idx = best;
                }
                a[idx] = v;
            }
        };

        auto pick_mode = [&](uint32_t* buf, uint32_t cnt) noexcept -> uint32_t {
            if (cnt == 1u) return buf[0];
            if (cnt == 2u) return (buf[0] <= buf[1]) ? buf[0] : buf[1];
            sort_u32(buf, cnt);
            uint32_t best_l = buf[0], best_c = 1u;
            uint32_t cur_l = buf[0], cur_c = 1u;
            for (uint32_t j = 1u; j < cnt; ++j) {
                if (buf[j] == cur_l) {
                    ++cur_c;
                } else {
                    if (cur_c > best_c) { best_c = cur_c; best_l = cur_l; }
                    cur_l = buf[j];
                    cur_c = 1u;
                }
            }
            if (cur_c > best_c) { best_c = cur_c; best_l = cur_l; }
            return best_l;
        };

        const uint32_t eff_dop = vm_effective_dop(ws.state.max_dop, ws.geometry.max_dop);
        constexpr uint32_t kLpaStackCap = 256u;
        for (uint32_t it = 0; it < iters; ++it) {
            bool changed = false;
            if (eff_dop > 1u && n >= 2048u) {
                std::atomic<uint32_t> par_changed{0u};
                std::atomic<uint32_t> has_hubs{0u};
                vm_parallel_for_chunks(eff_dop, n, 1024u, [&](uint32_t, uint32_t u_lo, uint32_t u_hi) noexcept {
                    uint32_t stack_buf[kLpaStackCap];
                    bool local_chg = false;
                    bool local_hub = false;
                    for (uint32_t u = u_lo; u < u_hi; ++u) {
                        if (!node_in(u)) { nxt[u] = u; continue; }
                        if (u + 1u >= rel->row_off_len) { nxt[u] = lbl[u]; continue; }
                        const uint64_t rs = rel->csr_row_off(u);
                        const uint64_t re = rel->csr_row_off(u + 1u);
                        if (re - rs > kLpaStackCap) {
                            local_hub = true;
                            continue;
                        }
                        uint32_t cnt = 0u;
                        for (uint64_t e = rs; e < re; ++e) {
                            const uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 < n && node_in(static_cast<uint32_t>(v64))) {
                                stack_buf[cnt++] = lbl[static_cast<uint32_t>(v64)];
                            }
                        }
                        if (cnt == 0u) {
                            nxt[u] = lbl[u];
                        } else {
                            const uint32_t best_l = pick_mode(stack_buf, cnt);
                            nxt[u] = best_l;
                            if (best_l != lbl[u]) local_chg = true;
                        }
                    }
                    if (local_chg) par_changed.store(1u, std::memory_order_relaxed);
                    if (local_hub) has_hubs.store(1u, std::memory_order_relaxed);
                });
                changed = (par_changed.load(std::memory_order_acquire) != 0u);
                if (has_hubs.load(std::memory_order_acquire) != 0u) {
                    for (uint32_t u = 0; u < n; ++u) {
                        if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
                        const uint64_t rs = rel->csr_row_off(u);
                        const uint64_t re = rel->csr_row_off(u + 1u);
                        if (re - rs <= kLpaStackCap) continue;
                        uint32_t cnt = 0u;
                        for (uint64_t e = rs; e < re; ++e) {
                            const uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 < n && node_in(static_cast<uint32_t>(v64))) {
                                nbr_buf[cnt++] = lbl[static_cast<uint32_t>(v64)];
                            }
                        }
                        if (cnt == 0u) {
                            nxt[u] = lbl[u];
                        } else {
                            const uint32_t best_l = pick_mode(nbr_buf, cnt);
                            nxt[u] = best_l;
                            if (best_l != lbl[u]) changed = true;
                        }
                    }
                }
            } else {
                for (uint32_t u = 0; u < n; ++u) {
                    if (!node_in(u)) { nxt[u] = u; continue; }
                    uint32_t cnt = 0u;
                    if (u + 1u < rel->row_off_len) {
                        const uint64_t rs = rel->csr_row_off(u);
                        const uint64_t re = rel->csr_row_off(u + 1u);
                        for (uint64_t e = rs; e < re; ++e) {
                            const uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 < n && node_in(static_cast<uint32_t>(v64))) {
                                nbr_buf[cnt++] = lbl[static_cast<uint32_t>(v64)];
                            }
                        }
                    }
                    if (cnt == 0u) {
                        nxt[u] = lbl[u];
                    } else {
                        const uint32_t best_l = pick_mode(nbr_buf, cnt);
                        nxt[u] = best_l;
                        if (best_l != lbl[u]) changed = true;
                    }
                }
            }
            uint32_t* tmp_p = lbl;
            lbl = nxt;
            nxt = tmp_p;
            if (!changed) break;
        }

        if (n > 0u) std::memset(out, 0, static_cast<size_t>(n) * sizeof(int64_t));
        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        for (uint32_t u = 0; u < n; ++u) {
            if (node_in(u)) {
                out[u] = static_cast<int64_t>(lbl[u]);
                vbits[u >> 6] |= (1ULL << (u & 63u));
            }
        }
        ws.arena.pos = tmp_mark;
        new (ov) VmVector();
        ov->elem_tag = kVecTagU64;
        ov->length = n;
        ov->i64_data = out;
        ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(active_n == 0u);
        ws.state.pc += 1u;
    } else if (subop == 12u) {
        // ---------------------------------------------------------------------
        // Subop 12: .msf_boruvka — Boruvka Minimum Spanning Forest total weight
        // (20 * V B fixed scratch, deterministic tie-breaking, F64 in R[dst]).
        // ---------------------------------------------------------------------
        const VmVector* weight_col = nullptr;
        if (imm_hi != 0xFFFFu) {
            weight_col = p3_find_edge_attr(*rel, imm_hi);
            if (!weight_col) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }
            if (!p2_is_numeric_vec(weight_col)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }
        }
        struct BoruvkaBest {
            uint64_t w_bits;
            uint32_t u;
            uint32_t v;
        };
        const size_t tmp_mark = ws.arena.pos;
        uint32_t* parent = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        BoruvkaBest* best = (n > 0u) ? ws.arena.alloc_array<BoruvkaBest>(n, 8) : nullptr;
        if (n > 0u && (!parent || !best)) {
            ws.arena.pos = full_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        for (uint32_t i = 0; i < n; ++i) parent[i] = i;
        auto uf_find = [&](uint32_t x) noexcept -> uint32_t {
            while (parent[x] != x) {
                parent[x] = parent[parent[x]];
                x = parent[x];
            }
            return x;
        };
        const double kInf = std::numeric_limits<double>::infinity();
        const uint64_t kInfBits = p1_f64_to_bits(kInf);
        const uint32_t eff_dop = vm_effective_dop(ws.state.max_dop, ws.geometry.max_dop);
        double total_w = 0.0;
        uint64_t selected = 0ULL;
        bool progress = true;
        while (progress) {
            progress = false;
            // Flatten parent[] once per round so the edge scan does pure read-only O(1) parent[u]/parent[v]
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t r = i;
                while (parent[r] != r) r = parent[r];
                parent[i] = r;
                best[i].w_bits = kInfBits;
                best[i].u = UINT32_MAX;
                best[i].v = UINT32_MAX;
            }
            if (eff_dop > 1u && n >= 2048u) {
                constexpr uint32_t kLockMask = 1023u;
                std::atomic_flag locks[1024];
                for (uint32_t i = 0; i < 1024u; ++i) locks[i].clear(std::memory_order_relaxed);
                std::atomic<int> par_err{IMPULSE_VM_OK};
                auto consider_par = [&](uint32_t cu, uint32_t a, uint32_t b, double ew, uint64_t ew_bits) noexcept {
                    auto* w_atom = reinterpret_cast<std::atomic<uint64_t>*>(&best[cu].w_bits);
                    const double cur_w = p1_bits_to_f64(w_atom->load(std::memory_order_relaxed));
                    if (ew > cur_w) return;
                    auto& lk = locks[cu & kLockMask];
                    while (lk.test_and_set(std::memory_order_acquire)) {}
                    const double locked_w = p1_bits_to_f64(w_atom->load(std::memory_order_relaxed));
                    if (ew < locked_w ||
                        (ew == locked_w && (best[cu].u == UINT32_MAX || a < best[cu].u ||
                                            (a == best[cu].u && b < best[cu].v)))) {
                        best[cu].u = a;
                        best[cu].v = b;
                        w_atom->store(ew_bits, std::memory_order_relaxed);
                    }
                    lk.clear(std::memory_order_release);
                };
                vm_parallel_for_chunks(eff_dop, n, 1024u, [&](uint32_t, uint32_t u_lo, uint32_t u_hi) noexcept {
                    if (par_err.load(std::memory_order_relaxed) != IMPULSE_VM_OK) return;
                    for (uint32_t u = u_lo; u < u_hi; ++u) {
                        if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
                        const uint32_t ru = parent[u];
                        const uint64_t rs = rel->csr_row_off(u);
                        const uint64_t re = rel->csr_row_off(u + 1u);
                        if (!weight_col) {
                            const uint64_t one_bits = p1_f64_to_bits(1.0);
                            for (uint64_t e = rs; e < re; ++e) {
                                const uint64_t v64 = rel->csr_col_tgt(e);
                                if (v64 >= n) continue;
                                const uint32_t v = static_cast<uint32_t>(v64);
                                if (v == u || !node_in(v)) continue;
                                const uint32_t rv = parent[v];
                                if (ru != rv) {
                                    const uint32_t a = (u < v) ? u : v;
                                    const uint32_t b = (u < v) ? v : u;
                                    consider_par(ru, a, b, 1.0, one_bits);
                                    consider_par(rv, a, b, 1.0, one_bits);
                                }
                            }
                        } else {
                            for (uint64_t e = rs; e < re; ++e) {
                                const uint64_t v64 = rel->csr_col_tgt(e);
                                if (v64 >= n) continue;
                                const uint32_t v = static_cast<uint32_t>(v64);
                                if (v == u || !node_in(v)) continue;
                                if (e >= weight_col->length) {
                                    int exp = IMPULSE_VM_OK;
                                    par_err.compare_exchange_strong(exp, IMPULSE_VM_ERR_OUT_OF_BOUNDS);
                                    return;
                                }
                                if (!weight_col->is_valid_at(static_cast<uint32_t>(e))) {
                                    int exp = IMPULSE_VM_OK;
                                    par_err.compare_exchange_strong(exp, IMPULSE_VM_ERR_INVALID_OPERAND);
                                    return;
                                }
                                const double ew = p2_read_numeric_as_f64(*weight_col, static_cast<uint32_t>(e));
                                if (!std::isfinite(ew) || ew < 0.0) {
                                    int exp = IMPULSE_VM_OK;
                                    par_err.compare_exchange_strong(exp, IMPULSE_VM_ERR_INVALID_OPERAND);
                                    return;
                                }
                                const uint32_t rv = parent[v];
                                if (ru != rv) {
                                    const uint32_t a = (u < v) ? u : v;
                                    const uint32_t b = (u < v) ? v : u;
                                    const uint64_t ew_bits = p1_f64_to_bits(ew);
                                    consider_par(ru, a, b, ew, ew_bits);
                                    consider_par(rv, a, b, ew, ew_bits);
                                }
                            }
                        }
                    }
                });
                const int err_code = par_err.load(std::memory_order_acquire);
                if (err_code != IMPULSE_VM_OK) {
                    ws.arena.pos = full_mark;
                    ws.status = static_cast<impulse_vm_status_t>(err_code);
                    VM_DISPATCH();
                }
            } else {
                auto consider = [&](uint32_t cu, uint32_t u, uint32_t v, double ew) noexcept {
                    const double cur_w = p1_bits_to_f64(best[cu].w_bits);
                    if (ew > cur_w) return;
                    const uint32_t a = (u < v) ? u : v;
                    const uint32_t b = (u < v) ? v : u;
                    if (ew < cur_w ||
                        (best[cu].u == UINT32_MAX || a < best[cu].u ||
                         (a == best[cu].u && b < best[cu].v))) {
                        best[cu].w_bits = p1_f64_to_bits(ew);
                        best[cu].u = a;
                        best[cu].v = b;
                    }
                };
                for (uint32_t u = 0; u < n; ++u) {
                    if (!node_in(u) || u + 1u >= rel->row_off_len) continue;
                    const uint32_t ru = parent[u];
                    const uint64_t rs = rel->csr_row_off(u);
                    const uint64_t re = rel->csr_row_off(u + 1u);
                    if (!weight_col) {
                        for (uint64_t e = rs; e < re; ++e) {
                            const uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 >= n) continue;
                            const uint32_t v = static_cast<uint32_t>(v64);
                            if (v == u || !node_in(v)) continue;
                            const uint32_t rv = parent[v];
                            if (ru != rv) {
                                consider(ru, u, v, 1.0);
                                consider(rv, u, v, 1.0);
                            }
                        }
                    } else {
                        for (uint64_t e = rs; e < re; ++e) {
                            const uint64_t v64 = rel->csr_col_tgt(e);
                            if (v64 >= n) continue;
                            const uint32_t v = static_cast<uint32_t>(v64);
                            if (v == u || !node_in(v)) continue;
                            if (e >= weight_col->length) {
                                ws.arena.pos = full_mark;
                                ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                                VM_DISPATCH();
                            }
                            if (!weight_col->is_valid_at(static_cast<uint32_t>(e))) {
                                ws.arena.pos = full_mark;
                                ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                                VM_DISPATCH();
                            }
                            const double ew = p2_read_numeric_as_f64(*weight_col, static_cast<uint32_t>(e));
                            if (!std::isfinite(ew) || ew < 0.0) {
                                ws.arena.pos = full_mark;
                                ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
                                VM_DISPATCH();
                            }
                            const uint32_t rv = parent[v];
                            if (ru != rv) {
                                consider(ru, u, v, ew);
                                consider(rv, u, v, ew);
                            }
                        }
                    }
                }
            }
            for (uint32_t c = 0; c < n; ++c) {
                if (best[c].u != UINT32_MAX) {
                    const uint32_t ra = uf_find(best[c].u);
                    const uint32_t rb = uf_find(best[c].v);
                    if (ra != rb) {
                        if (ra < rb) parent[rb] = ra;
                        else parent[ra] = rb;
                        total_w += p1_bits_to_f64(best[c].w_bits);
                        ++selected;
                        progress = true;
                    }
                }
            }
        }
        ws.arena.pos = tmp_mark;
        ws.write_r(dst, static_cast<uint8_t>(ScalarType::SCALAR_F64), p1_f64_to_bits(total_w));
        ws.set_zf(selected == 0ULL);
        ws.set_nf(false);
        ws.state.pc += 1u;
    } else if (subop == 13u) {
        // ---------------------------------------------------------------------
        // Subop 13: .ppr_acl — Andersen-Chung-Lang Local Push PPR
        // Fixed O(V) scratch (ring queue + p/r/out_deg/in_q = 24.125 * V B).
        // ---------------------------------------------------------------------
        const VmFrontier* f_src = p3_get_f1bit(ws, s1);
        if (!f_src) VM_DISPATCH();
        if (f_src->domain_id != dom) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        if (!ws.is_r_valid(s2) || ws.read_r_type(s2) != static_cast<uint8_t>(ScalarType::SCALAR_F64)) {
            ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH;
            VM_DISPATCH();
        }
        const double alpha = p1_bits_to_f64(ws.read_r_raw(s2));
        if (std::isnan(alpha) || alpha <= 0.0 || alpha >= 1.0) {
            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
            VM_DISPATCH();
        }
        static constexpr double kPow10Neg[13] = {
            1e0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9, 1e-10, 1e-11, 1e-12
        };
        const uint32_t exp_k = (imm_hi == 0u) ? 4u : ((imm_hi > 12u) ? 12u : static_cast<uint32_t>(imm_hi));
        const double eps = kPow10Neg[exp_k];

        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        double* out = (n > 0u) ? ws.arena.alloc_array<double>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && !out) || !vbits || !ov) { ws.arena.pos = full_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        const size_t tmp_mark = ws.arena.pos;
        double* r_arr = (n > 0u) ? ws.arena.alloc_array<double>(n, 8) : nullptr;
        uint32_t* out_deg = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint32_t* q = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        uint64_t* in_q = ws.arena.alloc_array<uint64_t>(vwords, 8);
        if ((n > 0u && (!r_arr || !out_deg || !q)) || !in_q) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        for (uint32_t u = 0; u < n; ++u) {
            out[u] = 0.0;
            r_arr[u] = 0.0;
            out_deg[u] = 0u;
            if (node_in(u) && u + 1u < rel->row_off_len) {
                const uint64_t rs = rel->csr_row_off(u);
                const uint64_t re = rel->csr_row_off(u + 1u);
                if (f_mask == nullptr) {
                    out_deg[u] = static_cast<uint32_t>(re - rs);
                } else {
                    uint32_t deg = 0u;
                    for (uint64_t e = rs; e < re; ++e) {
                        const uint64_t v64 = rel->csr_col_tgt(e);
                        if (v64 < n && node_in(static_cast<uint32_t>(v64))) ++deg;
                    }
                    out_deg[u] = deg;
                }
            }
        }
        std::memset(in_q, 0, vwords * sizeof(uint64_t));

        uint32_t seed_cnt = 0u;
        for (uint32_t u = 0; u < n; ++u) {
            if (f_src->contains_1bit(u) && node_in(u)) ++seed_cnt;
        }
        uint32_t q_head = 0u, q_tail = 0u, q_cnt = 0u;
        if (seed_cnt > 0u) {
            const double init_r = 1.0 / static_cast<double>(seed_cnt);
            for (uint32_t u = 0; u < n; ++u) {
                if (f_src->contains_1bit(u) && node_in(u)) {
                    r_arr[u] = init_r;
                    const double thresh = eps * static_cast<double>(out_deg[u] > 0u ? out_deg[u] : 1u);
                    if (r_arr[u] >= thresh && ((in_q[u >> 6] & (1ULL << (u & 63u))) == 0ULL)) {
                        in_q[u >> 6] |= (1ULL << (u & 63u));
                        q[q_tail] = u;
                        q_tail = (q_tail + 1u == n) ? 0u : (q_tail + 1u);
                        ++q_cnt;
                    }
                }
            }
        }
        const uint64_t max_pushes = (64ULL * n > 100000ULL) ? (64ULL * n) : 100000ULL;
        uint64_t pushes = 0ULL;
        while (q_cnt > 0u && pushes < max_pushes) {
            const uint32_t u = q[q_head];
            q_head = (q_head + 1u == n) ? 0u : (q_head + 1u);
            --q_cnt;
            in_q[u >> 6] &= ~(1ULL << (u & 63u));
            const uint32_t deg = out_deg[u];
            const double thresh = eps * static_cast<double>(deg > 0u ? deg : 1u);
            if (r_arr[u] >= thresh) {
                ++pushes;
                const double ru = r_arr[u];
                r_arr[u] = 0.0;
                out[u] += alpha * ru;
                if (deg > 0u && u + 1u < rel->row_off_len) {
                    const double share = (1.0 - alpha) * ru / static_cast<double>(deg);
                    const uint64_t rs = rel->csr_row_off(u);
                    const uint64_t re = rel->csr_row_off(u + 1u);
                    for (uint64_t e = rs; e < re; ++e) {
                        const uint64_t v64 = rel->csr_col_tgt(e);
                        if (v64 < n) {
                            const uint32_t v = static_cast<uint32_t>(v64);
                            if (node_in(v)) {
                                r_arr[v] += share;
                                const double vt = eps * static_cast<double>(out_deg[v] > 0u ? out_deg[v] : 1u);
                                if (r_arr[v] >= vt && ((in_q[v >> 6] & (1ULL << (v & 63u))) == 0ULL)) {
                                    in_q[v >> 6] |= (1ULL << (v & 63u));
                                    q[q_tail] = v;
                                    q_tail = (q_tail + 1u == n) ? 0u : (q_tail + 1u);
                                    ++q_cnt;
                                }
                            }
                        }
                    }
                }
            }
        }
        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        for (uint32_t i = 0; i < n; ++i) vbits[i >> 6] |= (1ULL << (i & 63u));
        ws.arena.pos = tmp_mark;
        new (ov) VmVector();
        ov->elem_tag = kVecTagF64;
        ov->length = n;
        ov->f64_data = out;
        ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(seed_cnt == 0u);
        ws.state.pc += 1u;
    } else if (subop == 14u || subop == 15u) {
        // ---------------------------------------------------------------------
        // Subops 14 & 15: .link_pred_cn (V_U64) / .link_pred_jaccard (V_F64)
        // Fixed O(V) scratch (4.125 * V B: ns_bits + epoch-stamped seen[]).
        // ---------------------------------------------------------------------
        const uint8_t rty = ws.read_r_type(s1);
        if (!ws.is_r_valid(s1) ||
            (rty != static_cast<uint8_t>(ScalarType::SCALAR_I64) &&
             rty != static_cast<uint8_t>(ScalarType::SCALAR_U64))) {
            ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH;
            VM_DISPATCH();
        }
        const int64_t raw_s = static_cast<int64_t>(ws.read_r_raw(s1));
        if (raw_s < 0 || static_cast<uint64_t>(raw_s) >= n64) {
            ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            VM_DISPATCH();
        }
        const uint32_t s_node = static_cast<uint32_t>(raw_s);

        size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
        if (vwords == 0u) vwords = 1u;
        int64_t* out_u64 = (subop == 14u && n > 0u) ? ws.arena.alloc_array<int64_t>(n, 8) : nullptr;
        double* out_f64 = (subop == 15u && n > 0u) ? ws.arena.alloc_array<double>(n, 8) : nullptr;
        uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        if ((n > 0u && ((subop == 14u && !out_u64) || (subop == 15u && !out_f64))) || !vbits || !ov) {
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }

        const size_t tmp_mark = ws.arena.pos;
        uint64_t* ns_bits = ws.arena.alloc_array<uint64_t>(vwords, 8);
        uint32_t* seen = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        if (!ns_bits || (n > 0u && !seen)) {
            ws.arena.pos = tmp_mark;
            ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
            VM_DISPATCH();
        }
        std::memset(ns_bits, 0, vwords * sizeof(uint64_t));
        if (n > 0u) std::memset(seen, 0, static_cast<size_t>(n) * sizeof(uint32_t));

        uint32_t deg_s = 0u;
        if (node_in(s_node) && s_node + 1u < rel->row_off_len) {
            const uint64_t rs = rel->csr_row_off(s_node);
            const uint64_t re = rel->csr_row_off(s_node + 1u);
            for (uint64_t e = rs; e < re; ++e) {
                const uint64_t w64 = rel->csr_col_tgt(e);
                if (w64 < n) {
                    const uint32_t w = static_cast<uint32_t>(w64);
                    if (w != s_node && node_in(w) && ((ns_bits[w >> 6] & (1ULL << (w & 63u))) == 0ULL)) {
                        ns_bits[w >> 6] |= (1ULL << (w & 63u));
                        ++deg_s;
                    }
                }
            }
        }

        if (out_u64) std::memset(out_u64, 0, static_cast<size_t>(n) * sizeof(int64_t));
        if (out_f64) std::memset(out_f64, 0, static_cast<size_t>(n) * sizeof(double));
        std::memset(vbits, 0, vwords * sizeof(uint64_t));
        uint32_t epoch = 0u;
        bool any_nz = false;
        for (uint32_t u = 0; u < n; ++u) {
            if (!node_in(u)) continue;
            if (++epoch == 0u) {
                std::memset(seen, 0, static_cast<size_t>(n) * sizeof(uint32_t));
                epoch = 1u;
            }
            uint32_t cn = 0u;
            uint32_t deg_u = 0u;
            if (u + 1u < rel->row_off_len) {
                const uint64_t rs = rel->csr_row_off(u);
                const uint64_t re = rel->csr_row_off(u + 1u);
                for (uint64_t e = rs; e < re; ++e) {
                    const uint64_t w64 = rel->csr_col_tgt(e);
                    if (w64 < n) {
                        const uint32_t w = static_cast<uint32_t>(w64);
                        if (w != u && node_in(w) && seen[w] != epoch) {
                            seen[w] = epoch;
                            ++deg_u;
                            if ((ns_bits[w >> 6] & (1ULL << (w & 63u))) != 0ULL) ++cn;
                        }
                    }
                }
            }
            if (cn > 0u) any_nz = true;
            if (subop == 14u) {
                out_u64[u] = static_cast<int64_t>(cn);
            } else {
                const uint32_t denom = deg_s + deg_u - cn;
                out_f64[u] = (denom == 0u) ? 0.0 : (static_cast<double>(cn) / static_cast<double>(denom));
            }
            vbits[u >> 6] |= (1ULL << (u & 63u));
        }

        ws.arena.pos = tmp_mark;
        new (ov) VmVector();
        ov->elem_tag = (subop == 14u) ? kVecTagU64 : kVecTagF64;
        ov->length = n;
        if (subop == 14u) ov->i64_data = out_u64;
        else ov->f64_data = out_f64;
        ov->valid_bits = vbits;
        ws.v_regs[dst] = ov;
        ws.set_zf(!any_nz);
        ws.state.pc += 1u;
    }
    VM_DISPATCH();
}
