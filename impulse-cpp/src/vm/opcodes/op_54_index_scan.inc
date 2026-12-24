// Opcode 0x54: OP_INDEX_SCAN
VM_OP_CASE(INDEX_SCAN) {
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t dst = IMP_DST(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const uint16_t dom_id = IMP_IMM16_LO(w);
    const uint16_t attr_id = IMP_IMM16_HI(w);

    if (!snap) { ws.status = IMPULSE_VM_ERR_NULL_SNAPSHOT; VM_DISPATCH(); }
    if (dom_id >= snap->domain_count || !p3_has_index(snap, dom_id, attr_id)) {
        ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH();
    }
    const VmVector* col = p3_find_node_attr(snap, dom_id, attr_id);
    if (!col) { ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS; VM_DISPATCH(); }

    const uint64_t dom_card = snap->domain_cards[dom_id];
    const bool accum = (flags & FLAG_ACCUM) != 0u;
    const uint32_t* acc_ids = nullptr; uint32_t acc_len = 0u;
    if (accum) {
        const VmFrontier* fd = p3_get_f1bit(ws, dst);
        if (!fd) VM_DISPATCH();
        if (fd->domain_id != dom_id) { ws.status = IMPULSE_VM_ERR_DOMAIN_MISMATCH; VM_DISPATCH(); }
        if (!fd->materialize_1bit(ws.arena, &acc_ids, &acc_len)) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
    }

    const bool lo_valid = ws.is_r_valid(s2);
    const bool hi_valid = ws.is_r_valid(s3);
    const uint64_t lo_bits = ws.read_r_raw(s2);
    const uint64_t hi_bits = ws.read_r_raw(s3);
    const double lo_f = p1_bits_to_f64(lo_bits);
    const double hi_f = p1_bits_to_f64(hi_bits);
    const VmStrSlice lo_str = lo_valid ? ws.resolve_scalar_str(lo_bits) : VmStrSlice{nullptr, 0u, 0u};
    const VmStrSlice hi_str = hi_valid ? ws.resolve_scalar_str(hi_bits) : VmStrSlice{nullptr, 0u, 0u};

    uint32_t n = col->length;
    uint32_t* kept = nullptr;
    uint32_t kept_cnt = 0u;
    bool handled_fast_path = false;

    if (!lo_valid || n == 0u) {
        handled_fast_path = true;
    }

    // Fast Path 1: Section 2.6 Permutation Index (type=1) — O(log N + K) binary search
    if (!handled_fast_path && (col->elem_tag == kVecTagI64 || col->elem_tag == kVecTagF64)) {
        const VmIndexEntry* perm = p3_find_index(snap, dom_id, attr_id, 1u);
        if (perm != nullptr && perm->data_bytes >= 16u &&
            (!col->nullable || (perm->feature_mask & 1ULL) != 0ULL)) {
            uint64_t perm_count_raw = 0u;
            std::memcpy(&perm_count_raw, perm->data_ptr, 8u);
            if (perm_count_raw <= (perm->data_bytes - 16u) / 4u) {
                const uint32_t p_count = static_cast<uint32_t>(std::min<uint64_t>(perm_count_raw, n));
                const uint8_t* perm_ids = perm->data_ptr + 16u;
                auto read_perm_u = [perm_ids](uint32_t pos) noexcept -> uint32_t {
                    uint32_t u = 0u;
                    std::memcpy(&u, perm_ids + static_cast<size_t>(pos) * 4u, 4u);
                    return u;
                };

                if (col->elem_tag == kVecTagI64) {
                    const int64_t lo = static_cast<int64_t>(lo_bits);
                    const int64_t hi = static_cast<int64_t>(hi_bits);
                    if ((subop == 1u && (!hi_valid || lo > hi)) ||
                        (subop == 2u && (!hi_valid || lo >= hi))) {
                        handled_fast_path = true;
                    } else {
                        auto lb = [&](int64_t key) noexcept -> uint32_t {
                            uint32_t l = 0u, r = p_count;
                            while (l < r) {
                                uint32_t mid = l + ((r - l) >> 1);
                                uint32_t u = read_perm_u(mid);
                                if (u < n && col->is_valid_at(u) && col->read_i64_at(u) < key) l = mid + 1u;
                                else r = mid;
                            }
                            return l;
                        };
                        auto ub = [&](int64_t key) noexcept -> uint32_t {
                            uint32_t l = 0u, r = p_count;
                            while (l < r) {
                                uint32_t mid = l + ((r - l) >> 1);
                                uint32_t u = read_perm_u(mid);
                                if (u < n && col->is_valid_at(u) && col->read_i64_at(u) <= key) l = mid + 1u;
                                else r = mid;
                            }
                            return l;
                        };
                        auto valid_end = [&]() noexcept -> uint32_t {
                            if (!col->nullable) return p_count;
                            uint32_t l = 0u, r = p_count;
                            while (l < r) {
                                uint32_t mid = l + ((r - l) >> 1);
                                uint32_t u = read_perm_u(mid);
                                if (u < n && col->is_valid_at(u)) l = mid + 1u;
                                else r = mid;
                            }
                            return l;
                        };
                        uint32_t start_pos = 0u, end_pos = 0u;
                        switch (subop) {
                            case 0: start_pos = lb(lo); end_pos = ub(lo); break;
                            case 1: start_pos = lb(lo); end_pos = ub(hi); break;
                            case 2: start_pos = lb(lo); end_pos = lb(hi); break;
                            case 3: start_pos = 0u;     end_pos = lb(lo); break;
                            case 4: start_pos = 0u;     end_pos = ub(lo); break;
                            case 5: start_pos = ub(lo); end_pos = valid_end(); break;
                            case 6: start_pos = lb(lo); end_pos = valid_end(); break;
                            default: start_pos = 0u; end_pos = 0u; break;
                        }
                        if (end_pos > start_pos) {
                            uint32_t span = end_pos - start_pos;
                            kept = ws.arena.alloc_array<uint32_t>(span, 8);
                            if (!kept) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
                            for (uint32_t pos = start_pos; pos < end_pos; ++pos) {
                                uint32_t u = read_perm_u(pos);
                                if (u < n && col->is_valid_at(u)) kept[kept_cnt++] = u;
                            }
                            if (kept_cnt > 1u) std::sort(kept, kept + kept_cnt);
                        }
                        handled_fast_path = true;
                    }
                } else {
                    // kVecTagF64 (NaNs sort last in Permutation index)
                    if (std::isnan(lo_f) ||
                        (subop == 1u && (!hi_valid || std::isnan(hi_f) || lo_f > hi_f)) ||
                        (subop == 2u && (!hi_valid || std::isnan(hi_f) || lo_f >= hi_f))) {
                        handled_fast_path = true;
                    } else {
                        auto lb = [&](double key) noexcept -> uint32_t {
                            uint32_t l = 0u, r = p_count;
                            while (l < r) {
                                uint32_t mid = l + ((r - l) >> 1);
                                uint32_t u = read_perm_u(mid);
                                if (u < n && col->is_valid_at(u) && !std::isnan(col->read_f64_at(u)) && col->read_f64_at(u) < key) l = mid + 1u;
                                else r = mid;
                            }
                            return l;
                        };
                        auto ub = [&](double key) noexcept -> uint32_t {
                            uint32_t l = 0u, r = p_count;
                            while (l < r) {
                                uint32_t mid = l + ((r - l) >> 1);
                                uint32_t u = read_perm_u(mid);
                                if (u < n && col->is_valid_at(u) && !std::isnan(col->read_f64_at(u)) && col->read_f64_at(u) <= key) l = mid + 1u;
                                else r = mid;
                            }
                            return l;
                        };
                        auto valid_end = [&]() noexcept -> uint32_t {
                            uint32_t l = 0u, r = p_count;
                            while (l < r) {
                                uint32_t mid = l + ((r - l) >> 1);
                                uint32_t u = read_perm_u(mid);
                                if (u < n && col->is_valid_at(u) && !std::isnan(col->read_f64_at(u))) l = mid + 1u;
                                else r = mid;
                            }
                            return l;
                        };
                        uint32_t start_pos = 0u, end_pos = 0u;
                        switch (subop) {
                            case 0: start_pos = lb(lo_f); end_pos = ub(lo_f); break;
                            case 1: start_pos = lb(lo_f); end_pos = ub(hi_f); break;
                            case 2: start_pos = lb(lo_f); end_pos = lb(hi_f); break;
                            case 3: start_pos = 0u;       end_pos = lb(lo_f); break;
                            case 4: start_pos = 0u;       end_pos = ub(lo_f); break;
                            case 5: start_pos = ub(lo_f); end_pos = valid_end(); break;
                            case 6: start_pos = lb(lo_f); end_pos = valid_end(); break;
                            default: start_pos = 0u; end_pos = 0u; break;
                        }
                        if (end_pos > start_pos) {
                            uint32_t span = end_pos - start_pos;
                            kept = ws.arena.alloc_array<uint32_t>(span, 8);
                            if (!kept) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
                            for (uint32_t pos = start_pos; pos < end_pos; ++pos) {
                                uint32_t u = read_perm_u(pos);
                                if (u < n && col->is_valid_at(u) && !std::isnan(col->read_f64_at(u))) kept[kept_cnt++] = u;
                            }
                            if (kept_cnt > 1u) std::sort(kept, kept + kept_cnt);
                        }
                        handled_fast_path = true;
                    }
                }
            }
        }
    }

    // Fast Path 2: Section 2.6 ZoneMap Index (type=2) — O(pages) block pruning + row scan
    if (!handled_fast_path && col->elem_tag == kVecTagI64) {
        const VmIndexEntry* zm = p3_find_index(snap, dom_id, attr_id, 2u);
        if (zm != nullptr && zm->data_bytes >= 24u) {
            uint32_t page_size = 0u;
            uint32_t page_count = 0u;
            std::memcpy(&page_size, zm->data_ptr + 8u, 4u);
            std::memcpy(&page_count, zm->data_ptr + 12u, 4u);
            if (page_size > 0u &&
                static_cast<uint64_t>(page_count) <= (zm->data_bytes - 24u) / 16u) {
                const int64_t lo = static_cast<int64_t>(lo_bits);
                const int64_t hi = static_cast<int64_t>(hi_bits);
                if (!((subop == 1u && (!hi_valid || lo > hi)) ||
                      (subop == 2u && (!hi_valid || lo >= hi)))) {
                    const bool exact_i64 = (zm->feature_mask & 1ULL) != 0ULL;
                    kept = ws.arena.alloc_array<uint32_t>(n, 8);
                    if (!kept) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }
                    for (uint32_t p = 0u; p < page_count; ++p) {
                        const uint8_t* blk = zm->data_ptr + 24u + static_cast<size_t>(p) * 16u;
                        bool eligible = false;
                        if (exact_i64) {
                            int64_t pmin = 0, pmax = 0;
                            std::memcpy(&pmin, blk, 8u);
                            std::memcpy(&pmax, blk + 8u, 8u);
                            if (pmin > pmax) continue;
                            switch (subop) {
                                case 0: eligible = (lo >= pmin && lo <= pmax); break;
                                case 1: eligible = (pmax >= lo && pmin <= hi); break;
                                case 2: eligible = (pmax >= lo && pmin <  hi); break;
                                case 3: eligible = (pmin <  lo); break;
                                case 4: eligible = (pmin <= lo); break;
                                case 5: eligible = (pmax >  lo); break;
                                case 6: eligible = (pmax >= lo); break;
                                default: break;
                            }
                        } else {
                            double pmin = 0.0, pmax = 0.0;
                            std::memcpy(&pmin, blk, 8u);
                            std::memcpy(&pmax, blk + 8u, 8u);
                            if (pmin > pmax) continue;
                            double dlo = static_cast<double>(lo);
                            double dhi = static_cast<double>(hi);
                            switch (subop) {
                                case 0: eligible = (dlo >= pmin && dlo <= pmax); break;
                                case 1: case 2: eligible = (pmax >= dlo && pmin <= dhi); break;
                                case 3: case 4: eligible = (pmin <= dlo); break;
                                case 5: case 6: eligible = (pmax >= dlo); break;
                                default: break;
                            }
                        }
                        if (!eligible) continue;
                        uint64_t start_l = static_cast<uint64_t>(p) * static_cast<uint64_t>(page_size);
                        if (start_l >= n) break;
                        uint32_t start = static_cast<uint32_t>(start_l);
                        uint32_t end = static_cast<uint32_t>(std::min<uint64_t>(start_l + page_size, n));
                        for (uint32_t u = start; u < end; ++u) {
                            if (!col->is_valid_at(u)) continue;
                            int64_t x = col->read_i64_at(u);
                            bool keep = false;
                            switch (subop) {
                                case 0: keep = (x == lo); break;
                                case 1: keep = (x >= lo && x <= hi); break;
                                case 2: keep = (x >= lo && x <  hi); break;
                                case 3: keep = (x <  lo); break;
                                case 4: keep = (x <= lo); break;
                                case 5: keep = (x >  lo); break;
                                case 6: keep = (x >= lo); break;
                                default: break;
                            }
                            if (keep) kept[kept_cnt++] = u;
                        }
                    }
                }
                handled_fast_path = true;
            }
        }
    }

    // Path 3: Fallback linear scan (U64, STR, or synthetic test fixtures without index payload)
    if (!handled_fast_path) {
    kept = (n > 0u) ? ws.arena.alloc_array<uint32_t>(n, 8) : nullptr;
    if (n > 0u && !kept) { ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW; VM_DISPATCH(); }

    for (uint32_t u = 0; u < n; ++u) {
        if (!col->is_valid_at(u) || !lo_valid) continue;
        bool keep = false;
        switch (col->elem_tag) {
            case kVecTagI64: {
                int64_t x = col->read_i64_at(u);
                int64_t lo = static_cast<int64_t>(lo_bits);
                int64_t hi = static_cast<int64_t>(hi_bits);
                switch (subop) {
                    case 0: keep = (x == lo); break;
                    case 1: keep = hi_valid && x >= lo && x <= hi; break;
                    case 2: keep = hi_valid && x >= lo && x <  hi; break;
                    case 3: keep = (x <  lo); break;
                    case 4: keep = (x <= lo); break;
                    case 5: keep = (x >  lo); break;
                    case 6: keep = (x >= lo); break;
                    default: break;
                }
                break;
            }
            case kVecTagU64: {
                uint64_t x = static_cast<uint64_t>(col->read_i64_at(u));
                switch (subop) {
                    case 0: keep = (x == lo_bits); break;
                    case 1: keep = hi_valid && x >= lo_bits && x <= hi_bits; break;
                    case 2: keep = hi_valid && x >= lo_bits && x <  hi_bits; break;
                    case 3: keep = (x <  lo_bits); break;
                    case 4: keep = (x <= lo_bits); break;
                    case 5: keep = (x >  lo_bits); break;
                    case 6: keep = (x >= lo_bits); break;
                    default: break;
                }
                break;
            }
            case kVecTagF64: {
                double x = col->read_f64_at(u);
                if (!std::isnan(lo_f)) {
                    switch (subop) {
                        case 0: keep = (x == lo_f); break;
                        case 1: keep = hi_valid && !std::isnan(hi_f) && x >= lo_f && x <= hi_f; break;
                        case 2: keep = hi_valid && !std::isnan(hi_f) && x >= lo_f && x <  hi_f; break;
                        case 3: keep = (x <  lo_f); break;
                        case 4: keep = (x <= lo_f); break;
                        case 5: keep = (x >  lo_f); break;
                        case 6: keep = (x >= lo_f); break;
                        default: break;
                    }
                }
                break;
            }
            case kVecTagStr: {
                VmStrSlice x = col->read_str_at(u);
                if (lo_str.valid) {
                    switch (subop) {
                        case 0: keep = p4_str_eq(x, lo_str); break;
                        case 1: keep = hi_str.valid && p4_str_cmp(x, lo_str) >= 0 && p4_str_cmp(x, hi_str) <= 0; break;
                        case 2: keep = hi_str.valid && p4_str_cmp(x, lo_str) >= 0 && p4_str_cmp(x, hi_str) <  0; break;
                        case 3: keep = p4_str_cmp(x, lo_str) <  0; break;
                        case 4: keep = p4_str_cmp(x, lo_str) <= 0; break;
                        case 5: keep = p4_str_cmp(x, lo_str) >  0; break;
                        case 6: keep = p4_str_cmp(x, lo_str) >= 0; break;
                        default: break;
                    }
                }
                break;
            }
            default: break;
        }
        if (keep) kept[kept_cnt++] = u;
    }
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
