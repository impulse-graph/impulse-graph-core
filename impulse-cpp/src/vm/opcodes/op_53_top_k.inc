// Opcode 0x53: OP_TOP_K
VM_OP_CASE(TOP_K) {
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t dst = IMP_DST(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const uint16_t imm_lo = IMP_IMM16_LO(w);

    const VmFrontier* mask = p4_get_mask_frontier(ws, flags, s3);
    if (ws.status != IMPULSE_VM_OK) VM_DISPATCH();
    const VmVector* v = ws.v_regs[s1];
    if (!p4_is_numeric_vec(v)) { ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH; VM_DISPATCH(); }

    const uint32_t n = v->length;
    uint64_t k64 = 0ULL;
    if ((flags & FLAG_SCALAR_RHS) != 0u) {
        if (!ws.is_r_valid(s2) || static_cast<int64_t>(ws.read_r_raw(s2)) < 0) {
            ws.status = IMPULSE_VM_ERR_INVALID_OPERAND; VM_DISPATCH();
        }
        k64 = ws.read_r_raw(s2);
    } else {
        k64 = static_cast<uint64_t>(imm_lo);
    }
    const uint32_t k = (k64 < static_cast<uint64_t>(n)) ? static_cast<uint32_t>(k64) : n;
    const bool desc = (subop == subop::kTOP_K_DESC_IDS || subop == subop::kTOP_K_DESC_SCORES);

    // Comparator: returns true if (va, a) should rank BEFORE (vb, b) in final output.
    // Note: -0.0 == +0.0 ties broken by lowest index (matches Java / OCaml).
    auto better = [&](double va, uint32_t a, double vb, uint32_t b) noexcept -> bool {
        if (desc) {
            if (va > vb) return true;
            if (va < vb) return false;
        } else {
            if (va < vb) return true;
            if (va > vb) return false;
        }
        return a < b;
    };

    if (k == 0u) {
        auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
        uint64_t* vbits = p4_alloc_valid_all_true(ws.arena, 0u);
        if (!ov || !vbits) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
        new (ov) VmVector();
        ov->length = 0u;
        ov->valid_bits = vbits;
        ov->elem_tag = (subop <= 1u) ? kVecTagU64 : kVecTagF64;
        ws.v_regs[dst] = ov;
        ws.set_zf(true);
        ws.state.pc += 1u;
        VM_DISPATCH();
    }

    // Pre-allocate worst-case output buffers BEFORE transient scratch so we can rewind ws.arena cleanly.
    auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
    uint64_t* vbits = p4_alloc_valid_all_true(ws.arena, k);
    int64_t* out_i64 = (subop <= 1u) ? ws.arena.alloc_array<int64_t>(k, 8) : nullptr;
    double* out_f64 = (subop > 1u) ? ws.arena.alloc_array<double>(k, 8) : nullptr;
    if (!ov || !vbits || (subop <= 1u && !out_i64) || (subop > 1u && !out_f64)) {
        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH();
    }

    const size_t tmp_mark = ws.arena.pos;
    uint32_t take = 0u;

    if (static_cast<uint64_t>(k) * 16ULL < static_cast<uint64_t>(n)) {
        // Bounded size-k binary heap: O(n log k) time, O(k) scratch!
        // Heap root [0] holds the WORST element among the current top-k so we can evict in O(log k).
        uint32_t* h_idx = ws.arena.alloc_array<uint32_t>(k, 8);
        double*   h_val = ws.arena.alloc_array<double>(k, 8);
        if (!h_idx || !h_val) { ws.arena.pos = tmp_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        auto sift_up_worst = [&](uint32_t pos) noexcept {
            while (pos > 0u) {
                uint32_t p = (pos - 1u) >> 1;
                // Root must be WORST: if better(parent, child), child is worse -> swap child up!
                if (better(h_val[p], h_idx[p], h_val[pos], h_idx[pos])) {
                    std::swap(h_idx[p], h_idx[pos]);
                    std::swap(h_val[p], h_val[pos]);
                    pos = p;
                } else {
                    break;
                }
            }
        };
        auto sift_down_worst = [&](uint32_t sz, uint32_t pos) noexcept {
            while (true) {
                uint32_t l = (pos << 1) + 1u;
                if (l >= sz) break;
                uint32_t r = l + 1u;
                uint32_t worst = l;
                if (r < sz && better(h_val[l], h_idx[l], h_val[r], h_idx[r])) {
                    worst = r;
                }
                if (better(h_val[pos], h_idx[pos], h_val[worst], h_idx[worst])) {
                    std::swap(h_idx[pos], h_idx[worst]);
                    std::swap(h_val[pos], h_val[worst]);
                    pos = worst;
                } else {
                    break;
                }
            }
        };

        uint32_t h_sz = 0u;
        for (uint32_t i = 0; i < n; ++i) {
            if (!p4_lane_active(mask, i) || !v->is_valid_at(i)) continue;
            double x = p4_vec_to_f64(*v, i);
            if (std::isnan(x)) continue;
            if (h_sz < k) {
                h_idx[h_sz] = i;
                h_val[h_sz] = x;
                sift_up_worst(h_sz);
                h_sz++;
            } else if (better(x, i, h_val[0], h_idx[0])) {
                h_idx[0] = i;
                h_val[0] = x;
                sift_down_worst(k, 0u);
            }
        }
        take = h_sz;
        // Extract from worst-heap into output in reverse order so out[0] is BEST!
        for (uint32_t rem = take; rem > 0u; --rem) {
            uint32_t best_pos = rem - 1u;
            if (subop <= 1u) out_i64[best_pos] = static_cast<int64_t>(h_idx[0]);
            else out_f64[best_pos] = h_val[0];
            if (best_pos > 0u) {
                h_idx[0] = h_idx[best_pos];
                h_val[0] = h_val[best_pos];
                sift_down_worst(best_pos, 0u);
            }
        }
    } else {
        uint32_t* idxs = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
        double*   vals = (n > 0u) ? ws.arena.alloc_array<double>(n, 8) : nullptr;
        if (n > 0u && (!idxs || !vals)) { ws.arena.pos = tmp_mark; ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

        uint32_t m = 0u;
        for (uint32_t i = 0; i < n; ++i) {
            if (!p4_lane_active(mask, i) || !v->is_valid_at(i)) continue;
            double x = p4_vec_to_f64(*v, i);
            if (std::isnan(x)) continue;
            vals[i] = x;
            idxs[m++] = i;
        }
        take = (k < m) ? k : m;
        auto cmp = [&](uint32_t a, uint32_t b) noexcept { return better(vals[a], a, vals[b], b); };
        if (take < m) {
            std::partial_sort(idxs, idxs + take, idxs + m, cmp);
        } else {
            std::sort(idxs, idxs + m, cmp);
        }
        if (subop <= 1u) {
            for (uint32_t i = 0; i < take; ++i) out_i64[i] = static_cast<int64_t>(idxs[i]);
        } else {
            for (uint32_t i = 0; i < take; ++i) out_f64[i] = vals[idxs[i]];
        }
    }

    ws.arena.pos = tmp_mark;
    if (take < k) {
        // Mask trailing valid_bits words cleanly to length == take
        const size_t tw = (take > 0u) ? ((static_cast<size_t>(take) + 63u) >> 6) : 1u;
        const size_t kw = ((static_cast<size_t>(k) + 63u) >> 6);
        for (size_t wi = tw; wi < kw; ++wi) vbits[wi] = 0ULL;
        if (take == 0u) vbits[0] = 0ULL;
        else if ((take & 63u) != 0u) vbits[tw - 1u] = (1ULL << (take & 63u)) - 1ULL;
    }

    new (ov) VmVector();
    ov->length = take;
    ov->valid_bits = vbits;
    if (subop <= 1u) {
        ov->elem_tag = kVecTagU64;
        ov->i64_data = out_i64;
    } else {
        ov->elem_tag = kVecTagF64;
        ov->f64_data = out_f64;
    }
    ws.v_regs[dst] = ov;
    ws.set_zf(take == 0u);
    ws.state.pc += 1u;
    VM_DISPATCH();
}
