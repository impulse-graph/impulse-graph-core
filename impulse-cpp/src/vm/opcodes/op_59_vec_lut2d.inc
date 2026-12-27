// Opcode 0x59: OP_VEC_LUT2D (Pillar 4 — 2D bilinear LUT evaluation over self-describing f64 slab)
VM_OP_CASE(VEC_LUT2D) {
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t dst   = IMP_DST(w);
    const uint8_t s1    = IMP_S1(w);
    const uint8_t s2    = IMP_S2(w);
    const uint8_t s3    = IMP_S3(w);
    const uint16_t imm_lo = IMP_IMM16_LO(w);
    const bool scalar   = (flags & FLAG_SCALAR_RHS) != 0u;
    const bool extrap   = (subop == 1u || subop == 3u);
    const bool indexed  = (subop == 2u || subop == 3u);

    if ((flags & FLAG_EXTENDED) == 0u || ws.state.pc + 1u >= word_count) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    const uint64_t w1 = words[ws.state.pc + 1u];
    const uint32_t ext_hi = IMP_IMM32(w1);
    const uint8_t s_lut = static_cast<uint8_t>(ext_hi & 0xFu);
    const uint8_t s_tbl = static_cast<uint8_t>((ext_hi >> 4) & 0xFu);

    const VmFrontier* mask = p4_get_mask_frontier(ws, flags, s3);
    if (ws.status != IMPULSE_VM_OK) VM_DISPATCH();

    const VmVector* vx = ws.v_regs[s1];
    const VmVector* vlut = ws.v_regs[s_lut];
    if (!vx || !vlut || !p4_is_numeric_vec(vx) || vlut->elem_tag != kVecTagF64) {
        ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH;
        VM_DISPATCH();
    }

    const uint32_t n = vx->length;
    const VmVector* vy = nullptr;
    bool scalar_y_valid = false;
    double scalar_y_val = 0.0;
    if (scalar) {
        if (ws.is_r_valid(s2)) {
            const uint8_t ty = ws.read_r_type(s2);
            const uint64_t raw = ws.read_r_raw(s2);
            if (ty == static_cast<uint8_t>(ScalarType::SCALAR_F64)) {
                scalar_y_val = p1_bits_to_f64(raw);
                scalar_y_valid = true;
            } else if (ty == static_cast<uint8_t>(ScalarType::SCALAR_I64)) {
                scalar_y_val = static_cast<double>(static_cast<int64_t>(raw));
                scalar_y_valid = true;
            } else if (ty == static_cast<uint8_t>(ScalarType::SCALAR_U64)) {
                scalar_y_val = static_cast<double>(raw);
                scalar_y_valid = true;
            } else if (ty == static_cast<uint8_t>(ScalarType::SCALAR_F32_RAW)) {
                float f = 0.0f;
                uint32_t u32 = static_cast<uint32_t>(raw);
                std::memcpy(&f, &u32, sizeof(f));
                scalar_y_val = static_cast<double>(f);
                scalar_y_valid = true;
            } else {
                ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH;
                VM_DISPATCH();
            }
        }
    } else {
        vy = ws.v_regs[s2];
        if (!vy || !p4_is_numeric_vec(vy)) {
            ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH;
            VM_DISPATCH();
        }
        if (vy->length != n) {
            ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            VM_DISPATCH();
        }
    }

    const VmVector* vtbl = nullptr;
    if (indexed) {
        vtbl = ws.v_regs[s_tbl];
        if (!vtbl || (vtbl->elem_tag != kVecTagI64 && vtbl->elem_tag != kVecTagU64)) {
            ws.status = IMPULSE_VM_ERR_TYPE_MISMATCH;
            VM_DISPATCH();
        }
        if (vtbl->length != n) {
            ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
            VM_DISPATCH();
        }
    }

    // Parse & validate V_lut slab header
    const uint32_t slab_len = vlut->length;
    const double* slab = vlut->f64_data;
    auto is_exact_int = [](double d) noexcept -> bool {
        return std::isfinite(d) && d >= 0.0 && d <= 4294967295.0 && std::floor(d) == d;
    };
    if (slab_len < 2u || !slab || !vlut->is_valid_at(0u) || !is_exact_int(slab[0])) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }
    const uint32_t num_tables = static_cast<uint32_t>(slab[0]);
    if (num_tables == 0u || static_cast<uint64_t>(num_tables) + 1ULL > slab_len) {
        ws.status = IMPULSE_VM_ERR_INVALID_OPERAND;
        VM_DISPATCH();
    }

    auto validate_table = [&](uint32_t tid, uint32_t& out_base, uint32_t& out_M, uint32_t& out_N) noexcept -> impulse_vm_status_t {
        if (tid >= num_tables) return IMPULSE_VM_ERR_OUT_OF_BOUNDS;
        if (!vlut->is_valid_at(1u + tid) || !is_exact_int(slab[1u + tid])) return IMPULSE_VM_ERR_INVALID_OPERAND;
        const uint32_t base = static_cast<uint32_t>(slab[1u + tid]);
        if (static_cast<uint64_t>(base) + 2ULL > slab_len) return IMPULSE_VM_ERR_INVALID_OPERAND;
        if (!vlut->is_valid_at(base) || !vlut->is_valid_at(base + 1u) ||
            !is_exact_int(slab[base]) || !is_exact_int(slab[base + 1u])) {
            return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
        const uint32_t M = static_cast<uint32_t>(slab[base]);
        const uint32_t N = static_cast<uint32_t>(slab[base + 1u]);
        if (M < 1u || M > 256u || N < 1u || N > 256u || static_cast<uint64_t>(M) * N > 65536ULL) {
            return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
        const uint64_t need = static_cast<uint64_t>(base) + 2ULL + M + N + static_cast<uint64_t>(M) * N;
        if (need > slab_len) return IMPULSE_VM_ERR_INVALID_OPERAND;
        const uint32_t x_off = base + 2u;
        const uint32_t y_off = x_off + M;
        for (uint32_t i = 0; i < M; ++i) {
            if (!vlut->is_valid_at(x_off + i) || !std::isfinite(slab[x_off + i])) return IMPULSE_VM_ERR_INVALID_OPERAND;
            if (i > 0u && !(slab[x_off + i - 1u] < slab[x_off + i])) return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
        for (uint32_t j = 0; j < N; ++j) {
            if (!vlut->is_valid_at(y_off + j) || !std::isfinite(slab[y_off + j])) return IMPULSE_VM_ERR_INVALID_OPERAND;
            if (j > 0u && !(slab[y_off + j - 1u] < slab[y_off + j])) return IMPULSE_VM_ERR_INVALID_OPERAND;
        }
        out_base = base;
        out_M = M;
        out_N = N;
        return IMPULSE_VM_OK;
    };

    uint32_t single_base = 0u, single_M = 0u, single_N = 0u;
    if (!indexed) {
        impulse_vm_status_t vst = validate_table(imm_lo, single_base, single_M, single_N);
        if (vst != IMPULSE_VM_OK) { ws.status = vst; VM_DISPATCH(); }
    }

    auto find_bracket = [&](const double* axis, uint32_t len, double q, uint32_t& i0, uint32_t& i1, double& t) noexcept {
        if (len == 1u) {
            i0 = 0u; i1 = 0u; t = 0.0; return;
        }
        if (q <= axis[0]) {
            if (!extrap) { i0 = 0u; i1 = 0u; t = 0.0; }
            else { i0 = 0u; i1 = 1u; t = (q - axis[0]) / (axis[1] - axis[0]); }
            return;
        }
        if (q >= axis[len - 1u]) {
            if (!extrap) { i0 = len - 1u; i1 = len - 1u; t = 0.0; }
            else { i0 = len - 2u; i1 = len - 1u; t = (q - axis[len - 2u]) / (axis[len - 1u] - axis[len - 2u]); }
            return;
        }
        uint32_t lo = 0u;
        if (len <= 16u) {
            while (lo + 1u < len - 1u && axis[lo + 1u] <= q) ++lo;
        } else {
            uint32_t hi = len - 1u;
            while (lo + 1u < hi) {
                uint32_t mid = lo + ((hi - lo) >> 1);
                if (axis[mid] <= q) lo = mid; else hi = mid;
            }
        }
        i0 = lo;
        i1 = lo + 1u;
        t = (q - axis[i0]) / (axis[i1] - axis[i0]);
    };

    size_t vwords = (static_cast<size_t>(n) + 63u) >> 6;
    if (vwords == 0u) vwords = 1u;
    double* out = (n > 0u) ? ws.arena.alloc_array<double>(n, 8) : nullptr;
    uint64_t* vbits = ws.arena.alloc_array<uint64_t>(vwords, 8);
    auto* ov = static_cast<VmVector*>(ws.arena.alloc(sizeof(VmVector), alignof(VmVector)));
    if ((n > 0u && !out) || !vbits || !ov) {
        ws.status = IMPULSE_VM_ERR_BUFFER_OVERFLOW;
        VM_DISPATCH();
    }
    if (n > 0u) std::memset(out, 0, static_cast<size_t>(n) * sizeof(double));
    std::memset(vbits, 0, vwords * sizeof(uint64_t));

    uint32_t valid_cnt = 0u;
    for (uint32_t idx = 0; idx < n; ++idx) {
        if (mask && !mask->contains_1bit(idx)) continue;
        if (!vx->is_valid_at(idx)) continue;
        const double x = p4_vec_to_f64(*vx, idx);
        if (std::isnan(x)) continue;

        double y = 0.0;
        if (scalar) {
            if (!scalar_y_valid || std::isnan(scalar_y_val)) continue;
            y = scalar_y_val;
        } else {
            if (!vy->is_valid_at(idx)) continue;
            y = p4_vec_to_f64(*vy, idx);
            if (std::isnan(y)) continue;
        }

        uint32_t base = single_base, M = single_M, N = single_N;
        if (indexed) {
            if (!vtbl->is_valid_at(idx)) continue;
            if (vtbl->elem_tag == kVecTagI64) {
                int64_t raw_tid = vtbl->i64_data[idx];
                if (raw_tid < 0) continue; // negative table ID -> NULL
                if (static_cast<uint64_t>(raw_tid) >= num_tables) {
                    ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                    VM_DISPATCH();
                }
                impulse_vm_status_t vst = validate_table(static_cast<uint32_t>(raw_tid), base, M, N);
                if (vst != IMPULSE_VM_OK) { ws.status = vst; VM_DISPATCH(); }
            } else {
                uint64_t raw_tid = static_cast<uint64_t>(vtbl->i64_data[idx]);
                if (raw_tid >= num_tables) {
                    ws.status = IMPULSE_VM_ERR_OUT_OF_BOUNDS;
                    VM_DISPATCH();
                }
                impulse_vm_status_t vst = validate_table(static_cast<uint32_t>(raw_tid), base, M, N);
                if (vst != IMPULSE_VM_OK) { ws.status = vst; VM_DISPATCH(); }
            }
        }

        const uint32_t x_off = base + 2u;
        const uint32_t y_off = x_off + M;
        const uint32_t z_off = y_off + N;
        uint32_t i0 = 0u, i1 = 0u, j0 = 0u, j1 = 0u;
        double tx = 0.0, ty = 0.0;
        find_bracket(slab + x_off, M, x, i0, i1, tx);
        find_bracket(slab + y_off, N, y, j0, j1, ty);

        const uint32_t p00 = z_off + i0 * N + j0;
        const uint32_t p01 = z_off + i0 * N + j1;
        const uint32_t p10 = z_off + i1 * N + j0;
        const uint32_t p11 = z_off + i1 * N + j1;
        if (!vlut->is_valid_at(p00) || !vlut->is_valid_at(p01) ||
            !vlut->is_valid_at(p10) || !vlut->is_valid_at(p11)) {
            continue;
        }
        const double z00 = slab[p00], z01 = slab[p01], z10 = slab[p10], z11 = slab[p11];
        // Non-FMA deterministic evaluation matching Java/OCaml to 0 ULP
        const double d0 = z10 - z00;
        const double p0 = tx * d0;
        const double r0 = z00 + p0;
        const double d1 = z11 - z01;
        const double p1 = tx * d1;
        const double r1 = z01 + p1;
        const double dr = r1 - r0;
        const double pr = ty * dr;
        const double res_val = r0 + pr;
        if (std::isnan(res_val)) continue;

        out[idx] = res_val;
        vbits[idx >> 6] |= (1ULL << (idx & 63u));
        ++valid_cnt;
    }

    new (ov) VmVector();
    ov->elem_tag = kVecTagF64;
    ov->length = n;
    ov->f64_data = out;
    ov->valid_bits = vbits;
    ws.v_regs[dst] = ov;
    ws.set_zf(valid_cnt == 0u);
    ws.state.pc += 2u;
    VM_DISPATCH();
}
