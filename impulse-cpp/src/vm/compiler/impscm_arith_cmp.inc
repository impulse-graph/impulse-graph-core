// ImpScheme v0.11 decimal arithmetic, casts, and scalar/vector comparison lowering
    TypedVal eval_decimal_binary(
        const std::string& head,
        const TypedVal& raw_lhs,
        const TypedVal& raw_rhs,
        uint32_t outer_saved_r,
        uint32_t outer_saved_v
    ) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        pin_r(raw_lhs);
        pin_v(raw_lhs);
        pin_r(raw_rhs);
        pin_v(raw_rhs);

        TypedVal lhs = ensure_decimal(raw_lhs, head);
        TypedVal rhs = ensure_decimal(raw_rhs, head);

        bool l_vec = is_vec_bank(lhs.bank);
        bool r_vec = is_vec_bank(rhs.bank);
        if (!morsel && l_vec && r_vec && lhs.dom_id != rhs.dom_id) {
            throw std::runtime_error("DOMAIN_MISMATCH: vector decimal op domain mismatch");
        }
        uint16_t out_dom = l_vec ? lhs.dom_id : (r_vec ? rhs.dom_id : 0xFFFFu);

        auto unpin_if_dead_v = [&](uint8_t reg, uint8_t keep1, uint8_t keep2) noexcept {
            if (reg < 16u && reg != keep1 && reg != keep2 &&
                (outer_saved_v & (1u << reg)) == 0u && !is_vec_in_env(reg)) {
                pinned_v_mask &= ~(1u << reg);
            }
        };

        if (head == "+" || head == "-") {
            uint8_t s = std::max(lhs.scale, rhs.scale);
            int int_digits = std::max(static_cast<int>(lhs.precision) - lhs.scale,
                                      static_cast<int>(rhs.precision) - rhs.scale);
            uint16_t p = static_cast<uint16_t>(std::min(18, int_digits + static_cast<int>(s) + 1));
            if (!l_vec && !r_vec && lhs.is_const && rhs.is_const) {
                int64_t a_val = lhs.const_val;
                int64_t b_val = rhs.const_val;
                impulse_vm_status_t st = IMPULSE_VM_OK;
                uint8_t delta_l = static_cast<uint8_t>(s - lhs.scale);
                if (delta_l > 0u) {
                    st = dec_rescale(a_val, static_cast<uint16_t>(delta_l), 0u, &a_val);
                }
                uint8_t delta_r = static_cast<uint8_t>(s - rhs.scale);
                if (st == IMPULSE_VM_OK && delta_r > 0u) {
                    st = dec_rescale(b_val, static_cast<uint16_t>(delta_r), 0u, &b_val);
                }
                int64_t res = 0;
                if (st == IMPULSE_VM_OK) {
                    st = (head == "+") ? dec_add_chk(a_val, b_val, &res)
                                       : dec_sub_chk(a_val, b_val, &res);
                }
                if (st == IMPULSE_VM_OK) {
                    uint8_t dst = alloc_r();
                    emit_const_i64(dst, res);
                    return TypedVal::const_decimal(dst, p, s, res);
                }
            }
            TypedVal a = rescale_decimal_up(lhs, s);
            if (l_vec && a.reg != lhs.reg) {
                unpin_if_dead_v(lhs.reg, a.reg, r_vec ? rhs.reg : 0xFFu);
            }
            pin_r(a);
            pin_v(a);
            TypedVal bv = rescale_decimal_up(rhs, s);
            if (r_vec && bv.reg != rhs.reg) {
                unpin_if_dead_v(rhs.reg, bv.reg, l_vec ? a.reg : 0xFFu);
            }
            pin_r(bv);
            pin_v(bv);

            if (!l_vec && !r_vec) {
                uint8_t dst = alloc_dst_r(&a, &bv, outer_saved_r);
                uint8_t sub = (head == "+") ? subop::kSCALAR_DECIMAL_ALU_ADD_CHK
                                            : subop::kSCALAR_DECIMAL_ALU_SUB_CHK;
                const_builder().emit(Opcode::OP_SCALAR_DECIMAL_ALU, sub, 0, dst, a.reg, bv.reg, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::decimal(dst, p, s);
            }
            if (l_vec && r_vec) {
                uint8_t dst = alloc_dst_v(&a, &bv, outer_saved_v);
                uint8_t sub = (head == "+") ? subop::kVEC_DECIMAL_ALU_ADD_CHK
                                            : subop::kVEC_DECIMAL_ALU_SUB_CHK;
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, sub, 0, dst, a.reg, bv.reg, 0, 0);
                return TypedVal::vec_decimal(dst, out_dom, p, s);
            }
            if (l_vec) {
                uint8_t dst = alloc_dst_v(&a, nullptr, outer_saved_v);
                uint8_t sub = (head == "+") ? subop::kVEC_DECIMAL_ALU_ADD_CHK
                                            : subop::kVEC_DECIMAL_ALU_SUB_CHK;
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, sub, FLAG_SCALAR_RHS, dst, a.reg, bv.reg, 0, 0);
                return TypedVal::vec_decimal(dst, out_dom, p, s);
            }
            // scalar +/- vec
            if (head == "+") {
                uint8_t dst = alloc_dst_v(&bv, nullptr, outer_saved_v);
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_ADD_CHK,
                       FLAG_SCALAR_RHS, dst, bv.reg, a.reg, 0, 0);
                return TypedVal::vec_decimal(dst, out_dom, p, s);
            }
            // scalar - vec => (-vec) + scalar
            uint8_t neg_v = alloc_pinned_v();
            b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_NEG_CHK, 0, neg_v, bv.reg, 0, 0, 0);
            uint8_t dst = alloc_dst_v(&bv, nullptr, outer_saved_v);
            b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_ADD_CHK,
                   FLAG_SCALAR_RHS, dst, neg_v, a.reg, 0, 0);
            return TypedVal::vec_decimal(dst, out_dom, p, s);
        }

        if (head == "*") {
            int raw_s = static_cast<int>(lhs.scale) + static_cast<int>(rhs.scale);
            uint8_t s = static_cast<uint8_t>(std::min(18, raw_s));
            uint16_t p = static_cast<uint16_t>(std::min(18, static_cast<int>(lhs.precision) + rhs.precision));
            int div_pow = raw_s - static_cast<int>(s);

            if (!l_vec && !r_vec) {
                if (lhs.is_const && rhs.is_const) {
                    int64_t res = 0;
                    impulse_vm_status_t st = (div_pow == 0)
                        ? dec_mul_chk(lhs.const_val, rhs.const_val, &res)
                        : dec_mul_div_round(lhs.const_val, rhs.const_val,
                                            kDecPow10[static_cast<size_t>(div_pow)], &res);
                    if (st == IMPULSE_VM_OK) {
                        uint8_t dst = alloc_r();
                        emit_const_i64(dst, res);
                        return TypedVal::const_decimal(dst, p, s, res);
                    }
                }
                uint8_t dst = alloc_pinned_r();
                auto& sb = const_builder();
                if (div_pow == 0) {
                    sb.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_MUL_CHK,
                            0, dst, lhs.reg, rhs.reg, 0, 0);
                } else {
                    uint8_t r_div = alloc_r();
                    emit_const_i64(r_div, kDecimalPow10[static_cast<size_t>(div_pow)]);
                    sb.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND,
                            0, dst, lhs.reg, rhs.reg, r_div, 0);
                }
                note_hoisted_r(dst);
                return TypedVal::decimal(dst, p, s);
            }
            const TypedVal& v_op = l_vec ? lhs : rhs;
            const TypedVal& other = l_vec ? rhs : lhs;
            bool scalar_rhs = !is_vec_bank(other.bank);
            uint8_t flags = scalar_rhs ? FLAG_SCALAR_RHS : 0u;
            uint8_t dst = alloc_dst_v(&v_op, scalar_rhs ? nullptr : &other, outer_saved_v);
            if (div_pow == 0) {
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_MUL_CHK,
                       flags, dst, v_op.reg, other.reg, 0, 0);
            } else {
                uint8_t r_div = alloc_r();
                emit_const_i64(r_div, kDecimalPow10[static_cast<size_t>(div_pow)]);
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_MUL_DIV_R,
                       flags, dst, v_op.reg, other.reg, r_div, 0);
            }
            return TypedVal::vec_decimal(dst, out_dom, p, s);
        }

        // "/" or "safe-div"
        bool is_safe = (head == "safe-div");
        uint8_t s = static_cast<uint8_t>(std::min(18, std::max<int>(6, lhs.scale)));
        uint16_t p = 18u;
        int raw_k = static_cast<int>(s) - static_cast<int>(lhs.scale) + static_cast<int>(rhs.scale);

        if (!l_vec && !r_vec) {
            if (lhs.is_const && rhs.is_const && rhs.const_val != 0LL) {
                int64_t num_val = lhs.const_val;
                int k = raw_k;
                impulse_vm_status_t st = IMPULSE_VM_OK;
                if (k > 18) {
                    st = dec_rescale(num_val, static_cast<uint16_t>(k - 18), 0u, &num_val);
                    if (st == IMPULSE_VM_OK) {
                        k = 18;
                    }
                }
                int64_t res = 0;
                if (st == IMPULSE_VM_OK) {
                    st = dec_mul_div_round(num_val, kDecPow10[static_cast<size_t>(k)], rhs.const_val, &res);
                }
                if (st == IMPULSE_VM_OK) {
                    uint8_t dst = alloc_r();
                    emit_const_i64(dst, res);
                    return TypedVal::const_decimal(dst, p, s, res);
                }
            }
            uint8_t dst = alloc_pinned_r();
            auto& sb = const_builder();
            if (!is_safe) {
                TypedVal num = lhs;
                int k = raw_k;
                if (k > 18) {
                    num = rescale_decimal_up(lhs, static_cast<uint8_t>(lhs.scale + (k - 18)));
                    pin_r(num);
                    k = 18;
                }
                uint8_t r_mul = alloc_r();
                emit_const_i64(r_mul, kDecimalPow10[static_cast<size_t>(k)]);
                sb.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND,
                        0, dst, num.reg, r_mul, rhs.reg, 0);
            } else if (raw_k == 0) {
                sb.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_DIV_SAFE,
                        0, dst, lhs.reg, rhs.reg, 0, 0);
            } else {
                // Safe-div with 128-bit scaling: check rhs IS NULL or rhs == 0 BEFORE any k > 18 pre-rescale!
                uint8_t r_zero = alloc_pinned_r();
                uint8_t r_is_bad = alloc_pinned_r();
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_IS_NULL, 0,
                        r_is_bad, rhs.reg, 0, 0, 0);
                note_hoisted_r(r_is_bad);
                size_t jcc_null_pc = sb.emit(Opcode::OP_JCC, 6u, 0, 0, r_is_bad, 0, 0, 0);
                emit_const_i64(r_zero, 0LL);
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_I64, 0,
                        r_is_bad, rhs.reg, r_zero, 0, 0);
                size_t jcc_zero_pc = sb.emit(Opcode::OP_JCC, 6u, 0, 0, r_is_bad, 0, 0, 0);
                TypedVal num = lhs;
                int k = raw_k;
                if (k > 18) {
                    num = rescale_decimal_up(lhs, static_cast<uint8_t>(lhs.scale + (k - 18)));
                    pin_r(num);
                    k = 18;
                }
                uint8_t r_mul = alloc_r();
                emit_const_i64(r_mul, kDecimalPow10[static_cast<size_t>(k)]);
                sb.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND,
                        0, dst, num.reg, r_mul, rhs.reg, 0);
                size_t jmp_end_pc = sb.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
                size_t null_pc = sb.pc();
                sb.patch_imm32(jcc_null_pc, static_cast<uint32_t>(null_pc - jcc_null_pc));
                sb.patch_imm32(jcc_zero_pc, static_cast<uint32_t>(null_pc - jcc_zero_pc));
                emit_const_null(dst);
                size_t end_pc = sb.pc();
                sb.patch_imm32(jmp_end_pc, static_cast<uint32_t>(end_pc - jmp_end_pc));
            }
            note_hoisted_r(dst);
            return TypedVal::decimal(dst, p, s);
        }

        TypedVal num = lhs;
        if (!l_vec) {
            if (morsel) {
                throw std::runtime_error("PARSE_ERROR: scalar / vector decimal division is not supported inside edge-stream morsels");
            }
            uint8_t v_num = alloc_pinned_v();
            b.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_I64, FLAG_SCALAR_RHS,
                       v_num, 0, num.reg, 0, out_dom, 0);
            num = TypedVal::vec_decimal(v_num, out_dom, num.precision, num.scale);
        }

        if (!r_vec) {
            int k = raw_k;
            if (is_safe && k > 18) {
                if (morsel) {
                    throw std::runtime_error("PARSE_ERROR: high-scale safe-div decimal division is not supported inside edge-stream morsels");
                }
                uint8_t dst = alloc_pinned_v();
                uint8_t r_zero = alloc_pinned_r();
                uint8_t r_is_bad = alloc_pinned_r();
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_IS_NULL, 0,
                       r_is_bad, rhs.reg, 0, 0, 0);
                size_t jcc_null_pc = b.emit(Opcode::OP_JCC, 6u, 0, 0, r_is_bad, 0, 0, 0);
                emit_const_i64(r_zero, 0LL);
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_I64, 0,
                       r_is_bad, rhs.reg, r_zero, 0, 0);
                size_t jcc_zero_pc = b.emit(Opcode::OP_JCC, 6u, 0, 0, r_is_bad, 0, 0, 0);
                TypedVal pre_num = rescale_decimal_up(num, static_cast<uint8_t>(num.scale + (k - 18)));
                pin_v(pre_num);
                uint8_t r_mul = alloc_r();
                emit_const_i64(r_mul, kDecimalPow10[18]);
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R,
                       FLAG_SCALAR_RHS, dst, pre_num.reg, r_mul, rhs.reg, 0);
                size_t jmp_end_pc = b.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
                size_t null_pc = b.pc();
                b.patch_imm32(jcc_null_pc, static_cast<uint32_t>(null_pc - jcc_null_pc));
                b.patch_imm32(jcc_zero_pc, static_cast<uint32_t>(null_pc - jcc_zero_pc));
                uint8_t r_null = alloc_r();
                emit_const_null(r_null);
                b.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_I64, FLAG_SCALAR_RHS,
                           dst, 0, r_null, 0, out_dom, 0);
                size_t end_pc = b.pc();
                b.patch_imm32(jmp_end_pc, static_cast<uint32_t>(end_pc - jmp_end_pc));
                return TypedVal::vec_decimal(dst, out_dom, p, s);
            }
            if (k > 18) {
                TypedVal scaled_num = rescale_decimal_up(num, static_cast<uint8_t>(num.scale + (k - 18)));
                if (scaled_num.reg != num.reg) unpin_if_dead_v(num.reg, scaled_num.reg, 0xFFu);
                num = scaled_num;
                pin_v(num);
                k = 18;
            }
            uint8_t dst = alloc_dst_v(&num, nullptr, outer_saved_v);
            uint8_t r_mul = alloc_r();
            emit_const_i64(r_mul, kDecimalPow10[static_cast<size_t>(k)]);
            uint8_t sub = is_safe ? subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R
                                  : subop::kVEC_DECIMAL_ALU_MUL_DIV_R;
            b.emit(Opcode::OP_VEC_DECIMAL_ALU, sub, FLAG_SCALAR_RHS, dst, num.reg, r_mul, rhs.reg, 0);
            return TypedVal::vec_decimal(dst, out_dom, p, s);
        }

        // vec / vec
        if (is_safe) {
            uint8_t r_zero = alloc_pinned_r();
            uint8_t r_null = alloc_pinned_r();
            emit_const_i64(r_zero, 0LL);
            emit_const_null(r_null);
            uint8_t v_non_zero = alloc_pinned_v();
            b.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_NE, FLAG_SCALAR_RHS,
                   v_non_zero, rhs.reg, r_zero, 0, 0);
            uint8_t v_safe_rhs = alloc_pinned_v();
            b.emit(Opcode::OP_VEC_BLEND, subop::kVEC_BLEND_KLEENE_VR, 0,
                   v_safe_rhs, v_non_zero, rhs.reg, r_null, 0);
            unpin_if_dead_v(rhs.reg, v_safe_rhs, num.reg);
            int k = raw_k;
            if (k > 18) {
                uint8_t v_safe_num = alloc_pinned_v();
                b.emit(Opcode::OP_VEC_BLEND, subop::kVEC_BLEND_KLEENE_VR, 0,
                       v_safe_num, v_non_zero, num.reg, r_null, 0);
                unpin_if_dead_v(v_non_zero, v_safe_rhs, v_safe_num);
                unpin_if_dead_v(num.reg, v_safe_rhs, v_safe_num);
                num = rescale_decimal_up(
                    TypedVal::vec_decimal(v_safe_num, out_dom, num.precision, num.scale),
                    static_cast<uint8_t>(num.scale + (k - 18)));
                if (num.reg != v_safe_num) unpin_if_dead_v(v_safe_num, v_safe_rhs, num.reg);
                pin_v(num);
                k = 18;
            } else {
                unpin_if_dead_v(v_non_zero, v_safe_rhs, num.reg);
            }
            uint8_t r_mul = alloc_r();
            emit_const_i64(r_mul, kDecimalPow10[static_cast<size_t>(k)]);
            TypedVal safe_rhs_tv = TypedVal::vec_decimal(v_safe_rhs, out_dom, rhs.precision, rhs.scale);
            uint8_t dst = alloc_dst_v(&num, &safe_rhs_tv, outer_saved_v);
            b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_MUL_DIV_V,
                   FLAG_SCALAR_RHS, dst, num.reg, r_mul, v_safe_rhs, 0);
            return TypedVal::vec_decimal(dst, out_dom, p, s);
        }

        int k = raw_k;
        if (k > 18) {
            TypedVal scaled_num = rescale_decimal_up(num, static_cast<uint8_t>(num.scale + (k - 18)));
            if (scaled_num.reg != num.reg) unpin_if_dead_v(num.reg, scaled_num.reg, rhs.reg);
            num = scaled_num;
            pin_v(num);
            k = 18;
        }
        uint8_t dst = alloc_dst_v(&num, &rhs, outer_saved_v);
        uint8_t r_mul = alloc_r();
        emit_const_i64(r_mul, kDecimalPow10[static_cast<size_t>(k)]);
        b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_MUL_DIV_V,
               FLAG_SCALAR_RHS, dst, num.reg, r_mul, rhs.reg, 0);
        return TypedVal::vec_decimal(dst, out_dom, p, s);
    }

    TypedVal eval_cast(const TypedVal& v, const TypeSpec& target) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        pin_r(v);
        pin_v(v);
        bool is_vec = is_vec_bank(v.bank);

        if (target.scalar_bank == ValBank::ScalarDecimal) {
            uint16_t tp = target.precision;
            uint8_t ts = target.scale;
            if (is_decimal_bank(v.bank)) {
                if (ts > v.scale) {
                    uint8_t delta = static_cast<uint8_t>(ts - v.scale);
                    if (!is_vec) {
                        auto& sb = const_builder();
                        uint8_t r1 = alloc_pinned_r();
                        sb.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_RESCALE, 0,
                                    r1, v.reg, 0, 0, delta, 0u);
                        note_hoisted_r(r1);
                        uint8_t r2 = alloc_r();
                        sb.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                                    r2, r1, 0, 0, tp, 0u);
                        note_hoisted_r(r2);
                        return TypedVal::decimal(r2, tp, ts);
                    }
                    uint8_t v1 = alloc_pinned_v();
                    b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_RESCALE, 0,
                               v1, v.reg, 0, 0, delta, 0u);
                    uint8_t v2 = alloc_v();
                    b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_BOUND_CHK, 0,
                               v2, v1, 0, 0, tp, 0u);
                    return TypedVal::vec_decimal(v2, v.dom_id, tp, ts);
                } else if (ts < v.scale) {
                    uint8_t delta = static_cast<uint8_t>(v.scale - ts);
                    if (!is_vec) {
                        auto& sb = const_builder();
                        uint8_t r1 = alloc_pinned_r();
                        sb.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_ROUND_SCALE, 0,
                                    r1, v.reg, 0, 0, delta, 0u);
                        note_hoisted_r(r1);
                        uint8_t r2 = alloc_r();
                        sb.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                                    r2, r1, 0, 0, tp, 0u);
                        note_hoisted_r(r2);
                        return TypedVal::decimal(r2, tp, ts);
                    }
                    uint8_t v1 = alloc_pinned_v();
                    b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_ROUND_SCALE, 0,
                               v1, v.reg, 0, 0, delta, 0u);
                    uint8_t v2 = alloc_v();
                    b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_BOUND_CHK, 0,
                               v2, v1, 0, 0, tp, 0u);
                    return TypedVal::vec_decimal(v2, v.dom_id, tp, ts);
                } else {
                    if (tp < v.precision) {
                        if (!is_vec) {
                            uint8_t r2 = alloc_r();
                            const_builder().emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                                                     r2, v.reg, 0, 0, tp, 0u);
                            note_hoisted_r(r2);
                            return TypedVal::decimal(r2, tp, ts);
                        }
                        uint8_t v2 = alloc_v();
                        b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_BOUND_CHK, 0,
                                   v2, v.reg, 0, 0, tp, 0u);
                        return TypedVal::vec_decimal(v2, v.dom_id, tp, ts);
                    }
                    return !is_vec ? TypedVal::decimal(v.reg, tp, ts)
                                   : TypedVal::vec_decimal(v.reg, v.dom_id, tp, ts);
                }
            }
            if (is_int_bank(v.bank)) {
                if (!is_vec) {
                    auto& sb = const_builder();
                    uint8_t cur_r = v.reg;
                    if (v.bank == ValBank::ScalarU64) {
                        if (v.is_const) {
                            uint64_t uv = static_cast<uint64_t>(v.const_val);
                            if (uv > 999999999999999999ULL) {
                                throw std::runtime_error(
                                    "DECIMAL_OVERFLOW: unsigned integer literal exceeds DECIMAL(18, 0) range");
                            }
                        } else {
                            emit_check_scalar_u64_decimal_range(cur_r, 999999999999999999ULL);
                        }
                    }
                    if (ts > 0u) {
                        uint8_t r1 = alloc_pinned_r();
                        sb.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_RESCALE, 0,
                                    r1, cur_r, 0, 0, ts, 0u);
                        note_hoisted_r(r1);
                        cur_r = r1;
                    }
                    uint8_t r2 = alloc_r();
                    sb.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                                r2, cur_r, 0, 0, tp, 0u);
                    note_hoisted_r(r2);
                    return TypedVal::decimal(r2, tp, ts);
                }
                uint8_t cur_v = v.reg;
                if (v.bank == ValBank::VecU64) {
                    if (morsel) {
                        throw std::runtime_error("TYPE_MISMATCH: cannot cast u64 vector to DECIMAL inside edge-stream morsels");
                    }
                    uint8_t v_i64 = emit_checked_vec_u64_to_i64_decimal(cur_v, 18u);
                    pinned_v_mask |= (1u << v_i64);
                    cur_v = v_i64;
                }
                if (ts > 0u) {
                    uint8_t v1 = alloc_pinned_v();
                    b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_RESCALE, 0,
                               v1, cur_v, 0, 0, ts, 0u);
                    cur_v = v1;
                }
                uint8_t v2 = alloc_v();
                b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_BOUND_CHK, 0,
                           v2, cur_v, 0, 0, tp, 0u);
                return TypedVal::vec_decimal(v2, v.dom_id, tp, ts);
            }
            if (is_float_bank(v.bank)) {
                if (!is_vec) {
                    uint8_t dst = alloc_r();
                    const_builder().emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_F64_TO_DEC, 0,
                                             dst, v.reg, 0, 0, ts, tp);
                    note_hoisted_r(dst);
                    return TypedVal::decimal(dst, tp, ts);
                }
                uint8_t dst = alloc_v();
                b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_F64_TO_DEC, 0,
                           dst, v.reg, 0, 0, ts, tp);
                return TypedVal::vec_decimal(dst, v.dom_id, tp, ts);
            }
            throw std::runtime_error(std::string("TYPE_MISMATCH: cannot cast ") + val_bank_name(v.bank) + " to DECIMAL");
        }

        if (target.scalar_bank == ValBank::ScalarF64) {
            if (is_any_frontier_bank(v.bank) || is_str_bank(v.bank) || is_bool_bank(v.bank)) {
                throw std::runtime_error(std::string("TYPE_MISMATCH: cannot cast ") + val_bank_name(v.bank) + " to f64");
            }
            if (is_decimal_bank(v.bank)) {
                if (!is_vec) {
                    uint8_t dst = alloc_r();
                    const_builder().emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_DEC_TO_F64, 0,
                                             dst, v.reg, 0, 0, v.scale, 0u);
                    note_hoisted_r(dst);
                    return TypedVal::scalar(ValBank::ScalarF64, dst);
                }
                uint8_t dst = alloc_v();
                b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_DEC_TO_F64, 0,
                           dst, v.reg, 0, 0, v.scale, 0u);
                return TypedVal::vec(ValBank::VecF64, dst, v.dom_id);
            }
            if (!is_vec) {
                if (v.bank == ValBank::ScalarF64) return v;
                if (v.bank == ValBank::ScalarU64) {
                    uint8_t dst = emit_u64_to_f64_scalar(v.reg);
                    return TypedVal::scalar(ValBank::ScalarF64, dst);
                }
                uint8_t dst = alloc_r();
                const_builder().emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_I64_TO_F64, 0, dst, v.reg, 0, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::scalar(ValBank::ScalarF64, dst);
            }
            if (v.bank == ValBank::VecF64) return v;
            uint8_t dst = alloc_v();
            b.emit_u16(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_CAST, 0, dst, v.reg, 0, 0, 4u, 0u);
            return TypedVal::vec(ValBank::VecF64, dst, v.dom_id);
        }

        if (target.scalar_bank == ValBank::ScalarI64 || target.scalar_bank == ValBank::ScalarU64) {
            if (is_any_frontier_bank(v.bank) || is_str_bank(v.bank) || is_bool_bank(v.bank)) {
                throw std::runtime_error(std::string("TYPE_MISMATCH: cannot cast ") + val_bank_name(v.bank) + " to " +
                                         val_bank_name(target.scalar_bank));
            }
            if (is_decimal_bank(v.bank)) {
                if (!is_vec) {
                    uint8_t cur_r = v.reg;
                    if (v.scale > 0u) {
                        uint8_t dst = alloc_r();
                        const_builder().emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_TRUNC_SCALE, 0,
                                                 dst, cur_r, 0, 0, v.scale, 0u);
                        note_hoisted_r(dst);
                        cur_r = dst;
                    }
                    if (target.scalar_bank == ValBank::ScalarU64) {
                        uint8_t dst = alloc_r();
                        const_builder().emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_SHR_U, 0,
                                             dst, cur_r, 0, 1, 0u);
                        note_hoisted_r(dst);
                        cur_r = dst;
                    }
                    return TypedVal::scalar(target.scalar_bank, cur_r);
                }
                ValBank out_vb = (target.scalar_bank == ValBank::ScalarU64) ? ValBank::VecU64 : ValBank::VecI64;
                uint8_t cur_v = v.reg;
                if (v.scale > 0u) {
                    uint8_t t_v = (target.scalar_bank == ValBank::ScalarU64) ? alloc_pinned_v() : alloc_v();
                    b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_TRUNC_SCALE, 0,
                               t_v, cur_v, 0, 0, v.scale, 0u);
                    cur_v = t_v;
                }
                if (target.scalar_bank == ValBank::ScalarU64) {
                    uint8_t u_v = alloc_v();
                    b.emit_u16(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_CAST, 0, u_v, cur_v, 0, 0, 1u, 0u);
                    return TypedVal::vec(ValBank::VecU64, u_v, v.dom_id);
                }
                return TypedVal::vec(out_vb, cur_v, v.dom_id);
            }
            if (!is_vec) {
                if (is_int_bank(v.bank)) {
                    if (v.bank == target.scalar_bank) return v;
                    uint8_t dst = alloc_r();
                    uint8_t tag_sub = (target.scalar_bank == ValBank::ScalarU64)
                        ? subop::kSCALAR_INT_ALU_SHR_U
                        : subop::kSCALAR_INT_ALU_OR;
                    const_builder().emit(Opcode::OP_SCALAR_INT_ALU, tag_sub, 0, dst, v.reg, 0, 1, 0u);
                    note_hoisted_r(dst);
                    if (v.is_const) {
                        return (target.scalar_bank == ValBank::ScalarU64)
                            ? TypedVal::const_u64(dst, static_cast<uint64_t>(v.const_val))
                            : TypedVal::const_int(dst, v.const_val);
                    }
                    return TypedVal::scalar(target.scalar_bank, dst);
                }
                if (target.scalar_bank == ValBank::ScalarU64) {
                    uint8_t dst = emit_f64_to_u64_scalar(v.reg);
                    return TypedVal::scalar(ValBank::ScalarU64, dst);
                }
                uint8_t dst = alloc_r();
                const_builder().emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_F64_TO_I64, 0, dst, v.reg, 0, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::scalar(target.scalar_bank, dst);
            }
            uint8_t dst = alloc_v();
            uint16_t ty_code = (target.scalar_bank == ValBank::ScalarU64) ? 1u : 0u;
            b.emit_u16(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_CAST, 0, dst, v.reg, 0, 0, ty_code, 0u);
            return TypedVal::vec((ty_code == 1u) ? ValBank::VecU64 : ValBank::VecI64, dst, v.dom_id);
        }
        throw std::runtime_error(std::string("TYPE_MISMATCH: unsupported cast target ") +
                                 val_bank_name(target.scalar_bank));
    }

    uint8_t emit_u64_to_f64_scalar(uint8_t src_reg) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        if (src_reg < 16u) pinned_r_mask |= (1u << src_reg);
        auto& sb = const_builder();
        uint8_t r_hi = alloc_pinned_r();
        uint8_t r_lo = alloc_pinned_r();
        uint8_t r_c  = alloc_pinned_r();
        emit_const_i64(r_c, 0xFFFFFFFFLL);
        sb.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_SHR_U, 0, r_hi, src_reg, 0, 1, 32u);
        sb.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_AND, 0, r_lo, src_reg, r_c, 0, 0);
        sb.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_I64_TO_F64, 0, r_hi, r_hi, 0, 0, 0);
        sb.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_I64_TO_F64, 0, r_lo, r_lo, 0, 0, 0);
        emit_const_f64(r_c, 4294967296.0);
        uint8_t dst = alloc_r();
        sb.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_FMA, 0, dst, r_hi, r_c, r_lo, 0);
        note_hoisted_r(r_hi);
        note_hoisted_r(r_lo);
        note_hoisted_r(r_c);
        note_hoisted_r(dst);
        return dst;
    }

    uint8_t emit_f64_to_u64_scalar(uint8_t src_reg) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        if (src_reg < 16u) pinned_r_mask |= (1u << src_reg);
        auto& sb = const_builder();
        uint8_t dst    = alloc_pinned_r();
        uint8_t r_c    = alloc_pinned_r();
        uint8_t r_flag = alloc_pinned_r();
        note_hoisted_r(dst);
        note_hoisted_r(r_c);
        note_hoisted_r(r_flag);
        // Check valid & non-NaN via src == src
        sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_F64, 0, r_flag, src_reg, src_reg, 0, 0);
        size_t jcc_null = sb.emit(Opcode::OP_JCC, subop::kJCC_JFALSE_OR_NULL_R, 0, 0, r_flag, 0, 0, 0);
        // Check src <= 0.0 -> 0ULL
        emit_const_f64(r_c, 0.0);
        sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_F64, 0, r_flag, src_reg, r_c, 0, 0);
        size_t jcc_zero = sb.emit(Opcode::OP_JCC, 6u, 0, 0, r_flag, 0, 0, 0);
        // Check src >= 2^64 -> UINT64_MAX
        emit_const_f64(r_c, 18446744073709551616.0);
        sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_F64, 0, r_flag, r_c, src_reg, 0, 0);
        size_t jcc_max = sb.emit(Opcode::OP_JCC, 6u, 0, 0, r_flag, 0, 0, 0);
        // Check src >= 2^63 -> subtract 2^63, convert, set MSB
        emit_const_f64(r_c, 9223372036854775808.0);
        sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_F64, 0, r_flag, r_c, src_reg, 0, 0);
        size_t jcc_hi = sb.emit(Opcode::OP_JCC, 6u, 0, 0, r_flag, 0, 0, 0);
        // [0, 2^63)
        sb.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_F64_TO_I64, 0, dst, src_reg, 0, 0, 0);
        sb.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_SHR_U, 0, dst, dst, 0, 1, 0u);
        size_t jmp_end1 = sb.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
        // [2^63, 2^64)
        size_t hi_pc = sb.pc();
        sb.patch_imm32(jcc_hi, static_cast<uint32_t>(hi_pc - jcc_hi));
        sb.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_SUB, 0, r_c, src_reg, r_c, 0, 0);
        sb.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_F64_TO_I64, 0, dst, r_c, 0, 0, 0);
        emit_const_u64(r_c, 0x8000000000000000ULL);
        sb.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_OR, 0, dst, dst, r_c, 0, 0);
        sb.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_SHR_U, 0, dst, dst, 0, 1, 0u);
        size_t jmp_end2 = sb.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
        // <= 0.0
        size_t zero_pc = sb.pc();
        sb.patch_imm32(jcc_zero, static_cast<uint32_t>(zero_pc - jcc_zero));
        emit_const_u64(dst, 0ULL);
        size_t jmp_end3 = sb.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
        // >= 2^64
        size_t max_pc = sb.pc();
        sb.patch_imm32(jcc_max, static_cast<uint32_t>(max_pc - jcc_max));
        emit_const_u64(dst, UINT64_MAX);
        size_t jmp_end4 = sb.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
        // NULL / NaN
        size_t null_pc = sb.pc();
        sb.patch_imm32(jcc_null, static_cast<uint32_t>(null_pc - jcc_null));
        emit_const_null(dst);
        size_t end_pc = sb.pc();
        sb.patch_imm32(jmp_end1, static_cast<uint32_t>(end_pc - jmp_end1));
        sb.patch_imm32(jmp_end2, static_cast<uint32_t>(end_pc - jmp_end2));
        sb.patch_imm32(jmp_end3, static_cast<uint32_t>(end_pc - jmp_end3));
        sb.patch_imm32(jmp_end4, static_cast<uint32_t>(end_pc - jmp_end4));
        return dst;
    }

    void emit_scalar_i64_cmp(DecimalCmpOp op, uint8_t dst, uint8_t a, uint8_t b_reg) {
        auto& sb = const_builder();
        note_hoisted_r(dst);
        switch (op) {
            case DecimalCmpOp::EQ:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::NE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_NE_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LT:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::GT:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_I64, 0, dst, b_reg, a, 0, 0); break;
            case DecimalCmpOp::GE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_I64, 0, dst, b_reg, a, 0, 0); break;
        }
    }

    void emit_scalar_u64_cmp(DecimalCmpOp op, uint8_t dst, uint8_t a, uint8_t b_reg) {
        auto& sb = const_builder();
        note_hoisted_r(dst);
        switch (op) {
            case DecimalCmpOp::EQ:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::NE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_NE_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LT:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_U64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_U64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::GT:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_U64, 0, dst, b_reg, a, 0, 0); break;
            case DecimalCmpOp::GE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_U64, 0, dst, b_reg, a, 0, 0); break;
        }
    }

    void emit_scalar_f64_cmp(DecimalCmpOp op, uint8_t dst, uint8_t a, uint8_t b_reg) {
        auto& sb = const_builder();
        note_hoisted_r(dst);
        switch (op) {
            case DecimalCmpOp::EQ:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_F64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::NE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_NE_F64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LT:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_F64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_F64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::GT:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_F64, 0, dst, b_reg, a, 0, 0); break;
            case DecimalCmpOp::GE:
                sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_F64, 0, dst, b_reg, a, 0, 0); break;
        }
    }

    TypedVal emit_folded_vec_cmp(DecimalCmpOp op, const TypedVal& vec_dec, const TypedVal& const_lit, uint16_t out_dom,
                                 bool is_raw_i64 = false) {
        FoldedDecimalComparison fc = is_raw_i64
            ? fold_i64_decimal_comparison(op, const_lit.const_val, const_lit.scale)
            : fold_decimal_comparison(op, vec_dec.precision, vec_dec.scale, const_lit.const_val, const_lit.scale);
        if (fc.kind == DecimalFoldKind::COMPARE) {
            uint8_t r_thresh = alloc_r();
            emit_const_i64(r_thresh, fc.threshold_unscaled);
            uint8_t dst = alloc_v();
            b.emit(Opcode::OP_VEC_CMP, cmp_op_to_vec_cmp_subop(fc.op), FLAG_SCALAR_RHS,
                   dst, vec_dec.reg, r_thresh, 0, 0);
            return TypedVal::vec(ValBank::VecBool, dst, out_dom);
        }
        uint8_t dst = alloc_v();
        if (fc.kind == DecimalFoldKind::ALWAYS_FALSE) {
            // Preserves Kleene 3VL NULL lanes: vec_dec != vec_dec
            b.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_NE, 0, dst, vec_dec.reg, vec_dec.reg, 0, 0);
        } else {
            // Preserves Kleene 3VL NULL lanes: vec_dec == vec_dec
            b.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_EQ, 0, dst, vec_dec.reg, vec_dec.reg, 0, 0);
        }
        return TypedVal::vec(ValBank::VecBool, dst, out_dom);
    }

    static bool eval_cmp_order(DecimalCmpOp op, int cmp) noexcept {
        switch (op) {
            case DecimalCmpOp::EQ: return cmp == 0;
            case DecimalCmpOp::NE: return cmp != 0;
            case DecimalCmpOp::LT: return cmp < 0;
            case DecimalCmpOp::LE: return cmp <= 0;
            case DecimalCmpOp::GT: return cmp > 0;
            case DecimalCmpOp::GE: return cmp >= 0;
        }
        return false;
    }

    static int compare_decimal_exact(int64_t a, uint8_t sa, int64_t b, uint8_t sb) noexcept {
        if (a == 0LL && b == 0LL) return 0;
        if (a < 0LL && b >= 0LL) return -1;
        if (a >= 0LL && b < 0LL) return 1;
        const bool neg = (a < 0LL);
        const uint64_t ua = dec_abs_u64(a);
        const uint64_t ub = dec_abs_u64(b);
        uint64_t ahi = 0ULL, alo = ua;
        uint64_t bhi = 0ULL, blo = ub;
        if (sa < sb) {
            dec_mul_u64_to_u128(ua, static_cast<uint64_t>(kDecPow10[sb - sa]), &ahi, &alo);
        } else if (sb < sa) {
            dec_mul_u64_to_u128(ub, static_cast<uint64_t>(kDecPow10[sa - sb]), &bhi, &blo);
        }
        int mag_cmp = 0;
        if (ahi != bhi) mag_cmp = (ahi < bhi) ? -1 : 1;
        else if (alo != blo) mag_cmp = (alo < blo) ? -1 : 1;
        return neg ? -mag_cmp : mag_cmp;
    }

    TypedVal eval_comparison(const std::string& head, const TypedVal& lhs, const TypedVal& rhs) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        pin_r(lhs);
        pin_v(lhs);
        pin_r(rhs);
        pin_v(rhs);

        DecimalCmpOp cmp_op = DecimalCmpOp::EQ;
        if (!parse_cmp_op(head, cmp_op)) {
            throw std::runtime_error("PARSE_ERROR: unknown comparison op '" + head + "'");
        }
        if (is_any_frontier_bank(lhs.bank) || is_any_frontier_bank(rhs.bank)) {
            throw std::runtime_error("TYPE_MISMATCH: cannot compare frontier values with '" + head + "'");
        }
        if (lhs.is_null_lit || rhs.is_null_lit) {
            if (cmp_op != DecimalCmpOp::EQ && cmp_op != DecimalCmpOp::NE) {
                throw std::runtime_error("TYPE_MISMATCH: ordering comparison '" + head +
                                         "' against null is not supported; use = null or != null");
            }
            const bool is_eq = (cmp_op == DecimalCmpOp::EQ);
            if (lhs.is_null_lit && rhs.is_null_lit) {
                uint8_t dst = alloc_r();
                emit_const_i64(dst, is_eq ? 1LL : 0LL);
                return TypedVal::const_bool(dst, is_eq);
            }
            const TypedVal& val_side = lhs.is_null_lit ? rhs : lhs;
            if (!is_vec_bank(val_side.bank)) {
                uint8_t dst = alloc_r();
                uint8_t sub = is_eq ? subop::kSCALAR_3VL_IS_NULL : subop::kSCALAR_3VL_IS_NOT_NULL;
                const_builder().emit(Opcode::OP_SCALAR_3VL, sub, 0, dst, val_side.reg, 0, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::scalar(ValBank::ScalarBool, dst);
            }
            uint8_t dst = alloc_v();
            uint8_t sub = is_eq ? subop::kVEC_3VL_OP_IS_NULL : subop::kVEC_3VL_OP_IS_NOT_NULL;
            b.emit(Opcode::OP_VEC_3VL_OP, sub, 0, dst, val_side.reg, 0, 0, 0);
            return TypedVal::vec(ValBank::VecBool, dst, val_side.dom_id);
        }
        bool any_dec = is_decimal_bank(lhs.bank) || is_decimal_bank(rhs.bank);
        if (any_dec) {
            TypedVal dl = ensure_decimal(lhs, head);
            TypedVal dr = ensure_decimal(rhs, head);
            bool l_vec = is_vec_bank(dl.bank);
            bool r_vec = is_vec_bank(dr.bank);
            if (!morsel && l_vec && r_vec && dl.dom_id != dr.dom_id) {
                throw std::runtime_error("DOMAIN_MISMATCH: vector decimal comparison domain mismatch");
            }
            uint16_t out_dom = l_vec ? dl.dom_id : (r_vec ? dr.dom_id : 0xFFFFu);

            // Compile-time constant scalar decimal comparison folding
            if (!l_vec && !r_vec && dl.is_const && dr.is_const) {
                int cmp = compare_decimal_exact(dl.const_val, dl.scale, dr.const_val, dr.scale);
                bool res = eval_cmp_order(cmp_op, cmp);
                uint8_t dst = alloc_r();
                emit_const_i64(dst, res ? 1LL : 0LL);
                return TypedVal::const_bool(dst, res);
            }

            // Compile-time boundary folding (both vec <op> lit AND symmetric lit <op> vec)
            if (l_vec && !r_vec && dr.is_const) {
                return emit_folded_vec_cmp(cmp_op, dl, dr, out_dom, lhs.bank == ValBank::VecI64);
            }
            if (!l_vec && r_vec && dl.is_const) {
                return emit_folded_vec_cmp(flip_cmp_op(cmp_op), dr, dl, out_dom, rhs.bank == ValBank::VecI64);
            }

            uint8_t s = std::max(dl.scale, dr.scale);
            TypedVal a = rescale_decimal_up(dl, s);
            pin_r(a);
            pin_v(a);
            TypedVal bv = rescale_decimal_up(dr, s);
            pin_r(bv);
            pin_v(bv);

            if (!l_vec && !r_vec) {
                uint8_t dst = alloc_r();
                emit_scalar_i64_cmp(cmp_op, dst, a.reg, bv.reg);
                return TypedVal::scalar(ValBank::ScalarBool, dst);
            }
            if (l_vec && r_vec) {
                uint8_t dst = alloc_v();
                b.emit(Opcode::OP_VEC_CMP, cmp_op_to_vec_cmp_subop(cmp_op), 0, dst, a.reg, bv.reg, 0, 0);
                return TypedVal::vec(ValBank::VecBool, dst, out_dom);
            }
            if (l_vec) {
                uint8_t dst = alloc_v();
                b.emit(Opcode::OP_VEC_CMP, cmp_op_to_vec_cmp_subop(cmp_op), FLAG_SCALAR_RHS,
                       dst, a.reg, bv.reg, 0, 0);
                return TypedVal::vec(ValBank::VecBool, dst, out_dom);
            }
            uint8_t dst = alloc_v();
            b.emit(Opcode::OP_VEC_CMP, cmp_op_to_vec_cmp_subop(flip_cmp_op(cmp_op)), FLAG_SCALAR_RHS,
                   dst, bv.reg, a.reg, 0, 0);
            return TypedVal::vec(ValBank::VecBool, dst, out_dom);
        }

        if (is_any_frontier_bank(lhs.bank) || is_any_frontier_bank(rhs.bank)) {
            throw std::runtime_error("TYPE_MISMATCH: cannot compare frontier values with '" + head + "'");
        }
        if (is_str_bank(lhs.bank) != is_str_bank(rhs.bank) ||
            is_bool_bank(lhs.bank) != is_bool_bank(rhs.bank)) {
            throw std::runtime_error("TYPE_MISMATCH: incompatible comparison operands (" +
                                     std::string(val_bank_name(lhs.bank)) + " vs " + val_bank_name(rhs.bank) + ")");
        }
        if (is_bool_bank(lhs.bank) && cmp_op != DecimalCmpOp::EQ && cmp_op != DecimalCmpOp::NE) {
            throw std::runtime_error("TYPE_MISMATCH: ordering operator '" + head + "' invalid on " + val_bank_name(lhs.bank));
        }
        if (is_str_bank(lhs.bank) && !is_vec_bank(lhs.bank) && !is_vec_bank(rhs.bank) &&
            cmp_op != DecimalCmpOp::EQ && cmp_op != DecimalCmpOp::NE) {
            throw std::runtime_error("TYPE_MISMATCH: ordering operator '" + head + "' invalid on " + val_bank_name(lhs.bank));
        }
        if ((is_int_bank(lhs.bank) && is_float_bank(rhs.bank)) ||
            (is_float_bank(lhs.bank) && is_int_bank(rhs.bank))) {
            throw std::runtime_error("TYPE_MISMATCH: implicit int/float comparison forbidden; use (cast ...)");
        }
        if (!morsel && is_vec_bank(lhs.bank) && is_vec_bank(rhs.bank) && lhs.dom_id != rhs.dom_id) {
            throw std::runtime_error("DOMAIN_MISMATCH: vector comparison domain mismatch");
        }
        if (!is_vec_bank(lhs.bank) && !is_vec_bank(rhs.bank)) {
            const bool mixed_u64_i64 =
                (lhs.bank == ValBank::ScalarU64 && rhs.bank == ValBank::ScalarI64) ||
                (rhs.bank == ValBank::ScalarU64 && lhs.bank == ValBank::ScalarI64);
            const bool use_u64 =
                (lhs.bank == ValBank::ScalarU64 && rhs.bank == ValBank::ScalarU64) ||
                (lhs.bank == ValBank::ScalarU64 && rhs.bank == ValBank::ScalarI64 && rhs.is_const && rhs.const_val >= 0) ||
                (rhs.bank == ValBank::ScalarU64 && lhs.bank == ValBank::ScalarI64 && lhs.is_const && lhs.const_val >= 0);
            if (mixed_u64_i64 && !use_u64) {
                throw std::runtime_error("TYPE_MISMATCH: cannot compare u64 and signed i64 without explicit (cast ...)");
            }
            if (lhs.is_const && rhs.is_const) {
                bool res = false;
                if (is_float_bank(lhs.bank) && is_float_bank(rhs.bank)) {
                    double a = 0.0, bv = 0.0;
                    std::memcpy(&a, &lhs.const_val, sizeof(a));
                    std::memcpy(&bv, &rhs.const_val, sizeof(bv));
                    switch (cmp_op) {
                        case DecimalCmpOp::EQ: res = (a == bv); break;
                        case DecimalCmpOp::NE: res = (a != bv); break;
                        case DecimalCmpOp::LT: res = (a < bv); break;
                        case DecimalCmpOp::LE: res = (a <= bv); break;
                        case DecimalCmpOp::GT: res = (a > bv); break;
                        case DecimalCmpOp::GE: res = (a >= bv); break;
                    }
                } else if (use_u64) {
                    uint64_t ua = static_cast<uint64_t>(lhs.const_val);
                    uint64_t ub = static_cast<uint64_t>(rhs.const_val);
                    int cmp = (ua < ub) ? -1 : ((ua > ub) ? 1 : 0);
                    res = eval_cmp_order(cmp_op, cmp);
                } else {
                    int cmp = (lhs.const_val < rhs.const_val) ? -1 : ((lhs.const_val > rhs.const_val) ? 1 : 0);
                    res = eval_cmp_order(cmp_op, cmp);
                }
                uint8_t dst = alloc_r();
                emit_const_i64(dst, res ? 1LL : 0LL);
                return TypedVal::const_bool(dst, res);
            }
            if (is_str_bank(lhs.bank)) {
                if (lhs.has_const_str && rhs.has_const_str) {
                    bool res = (cmp_op == DecimalCmpOp::EQ)
                        ? (lhs.const_str == rhs.const_str)
                        : (lhs.const_str != rhs.const_str);
                    uint8_t dst = alloc_r();
                    emit_const_i64(dst, res ? 1LL : 0LL);
                    return TypedVal::const_bool(dst, res);
                }
                if (lhs.has_const_str || rhs.has_const_str) {
                    const std::string& lit = lhs.has_const_str ? lhs.const_str : rhs.const_str;
                    const TypedVal& dyn = lhs.has_const_str ? rhs : lhs;
                    PinGuard spg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                    pin_r(dyn);
                    auto& cb = const_builder();
                    auto alloc_hoisted_v = [&]() -> uint8_t {
                        if (!morsel) return alloc_v();
                        const uint32_t busy = live_v_mask() | pinned_v_mask;
                        for (uint8_t cand = 0u; cand < 8u; ++cand) {
                            if ((busy & (1u << cand)) == 0u) return cand;
                        }
                        throw std::runtime_error(
                            "REGISTER_EXHAUSTION: no free V0..V7 register to hoist scalar string comparison for edge-stream morsel");
                    };
                    uint32_t cp_id = cb.add_const_pool_vec_str({lit});
                    uint8_t v_lit = alloc_hoisted_v();
                    cb.emit(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, v_lit, 0, 0, 0, cp_id);
                    pinned_v_mask |= (1u << v_lit);
                    uint8_t v_bool = alloc_hoisted_v();
                    uint8_t sp_sub = (cmp_op == DecimalCmpOp::EQ)
                        ? subop::kVEC_STR_PRED_EQ : subop::kVEC_STR_PRED_NE;
                    cb.emit(Opcode::OP_VEC_STR_PRED, sp_sub, FLAG_SCALAR_RHS, v_bool, v_lit, dyn.reg, 0, 0);
                    pinned_v_mask |= (1u << v_bool);
                    uint8_t r_zero = alloc_r();
                    emit_const_i64(r_zero, 0LL);
                    pinned_r_mask |= (1u << r_zero);
                    uint8_t dst = alloc_r();
                    cb.emit(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_GET, 0, dst, v_bool, r_zero, 0, 0);
                    note_hoisted_r(dst);
                    return TypedVal::scalar(ValBank::ScalarBool, dst);
                }
                throw std::runtime_error("TYPE_MISMATCH: comparing two runtime scalar strings is not supported in v0.11 ISA");
            }
            uint8_t dst = alloc_r();
            if (is_float_bank(lhs.bank)) {
                emit_scalar_f64_cmp(cmp_op, dst, lhs.reg, rhs.reg);
            } else if (use_u64) {
                emit_scalar_u64_cmp(cmp_op, dst, lhs.reg, rhs.reg);
            } else {
                emit_scalar_i64_cmp(cmp_op, dst, lhs.reg, rhs.reg);
            }
            return TypedVal::scalar(ValBank::ScalarBool, dst);
        }
        uint16_t out_dom = is_vec_bank(lhs.bank) ? lhs.dom_id : rhs.dom_id;
        if (is_str_bank(lhs.bank)) {
            auto str_pred_subop = [](DecimalCmpOp op) noexcept -> uint8_t {
                switch (op) {
                    case DecimalCmpOp::EQ: return subop::kVEC_STR_PRED_EQ;
                    case DecimalCmpOp::NE: return subop::kVEC_STR_PRED_NE;
                    case DecimalCmpOp::LT: return subop::kVEC_STR_PRED_LT;
                    case DecimalCmpOp::LE: return subop::kVEC_STR_PRED_LE;
                    case DecimalCmpOp::GT: return subop::kVEC_STR_PRED_GT;
                    case DecimalCmpOp::GE: return subop::kVEC_STR_PRED_GE;
                }
                return subop::kVEC_STR_PRED_EQ;
            };
            uint8_t dst = alloc_v();
            if (is_vec_bank(lhs.bank) && is_vec_bank(rhs.bank)) {
                b.emit(Opcode::OP_VEC_STR_PRED, str_pred_subop(cmp_op), 0, dst, lhs.reg, rhs.reg, 0, 0);
            } else if (is_vec_bank(lhs.bank)) {
                b.emit(Opcode::OP_VEC_STR_PRED, str_pred_subop(cmp_op), FLAG_SCALAR_RHS, dst, lhs.reg, rhs.reg, 0, 0);
            } else {
                b.emit(Opcode::OP_VEC_STR_PRED, str_pred_subop(flip_cmp_op(cmp_op)), FLAG_SCALAR_RHS,
                       dst, rhs.reg, lhs.reg, 0, 0);
            }
            return TypedVal::vec(ValBank::VecBool, dst, out_dom);
        }
        if (is_bool_bank(lhs.bank)) {
            uint8_t xor_v = (cmp_op == DecimalCmpOp::EQ) ? alloc_pinned_v() : alloc_v();
            if (is_vec_bank(lhs.bank) && is_vec_bank(rhs.bank)) {
                b.emit(Opcode::OP_VEC_3VL_OP, subop::kVEC_3VL_OP_XOR, 0, xor_v, lhs.reg, rhs.reg, 0, 0);
            } else if (is_vec_bank(lhs.bank)) {
                b.emit(Opcode::OP_VEC_3VL_OP, subop::kVEC_3VL_OP_XOR, FLAG_SCALAR_RHS, xor_v, lhs.reg, rhs.reg, 0, 0);
            } else {
                b.emit(Opcode::OP_VEC_3VL_OP, subop::kVEC_3VL_OP_XOR, FLAG_SCALAR_RHS, xor_v, rhs.reg, lhs.reg, 0, 0);
            }
            if (cmp_op == DecimalCmpOp::EQ) {
                uint8_t dst = alloc_v();
                b.emit(Opcode::OP_VEC_3VL_OP, subop::kVEC_3VL_OP_NOT, 0, dst, xor_v, 0, 0, 0);
                return TypedVal::vec(ValBank::VecBool, dst, out_dom);
            }
            return TypedVal::vec(ValBank::VecBool, xor_v, out_dom);
        }
        if (is_int_bank(lhs.bank) && is_int_bank(rhs.bank)) {
            check_int_signedness_compat(lhs.bank, lhs.is_const, lhs.const_val,
                                        rhs.bank, rhs.is_const, rhs.const_val, "vector comparison");
        }
        uint8_t dst = alloc_v();
        if (is_vec_bank(lhs.bank) && is_vec_bank(rhs.bank)) {
            b.emit(Opcode::OP_VEC_CMP, cmp_op_to_vec_cmp_subop(cmp_op), 0, dst, lhs.reg, rhs.reg, 0, 0);
        } else if (is_vec_bank(lhs.bank)) {
            b.emit(Opcode::OP_VEC_CMP, cmp_op_to_vec_cmp_subop(cmp_op), FLAG_SCALAR_RHS,
                   dst, lhs.reg, rhs.reg, 0, 0);
        } else {
            b.emit(Opcode::OP_VEC_CMP, cmp_op_to_vec_cmp_subop(flip_cmp_op(cmp_op)), FLAG_SCALAR_RHS,
                   dst, rhs.reg, lhs.reg, 0, 0);
        }
        return TypedVal::vec(ValBank::VecBool, dst, out_dom);
    }

    static void check_int_signedness_compat(
        ValBank lb, bool l_const, int64_t l_val,
        ValBank rb, bool r_const, int64_t r_val,
        const char* ctx
    ) {
        const bool l_u = (lb == ValBank::ScalarU64 || lb == ValBank::VecU64);
        const bool r_u = (rb == ValBank::ScalarU64 || rb == ValBank::VecU64);
        const bool l_s = (lb == ValBank::ScalarI64 || lb == ValBank::VecI64);
        const bool r_s = (rb == ValBank::ScalarI64 || rb == ValBank::VecI64);
        if (l_u && r_s && !(r_const && r_val >= 0)) {
            throw std::runtime_error(std::string("TYPE_MISMATCH: cannot compare u64 with negative or dynamic i64 in ") +
                                     ctx + "; use (cast ...)");
        }
        if (r_u && l_s && !(l_const && l_val >= 0)) {
            throw std::runtime_error(std::string("TYPE_MISMATCH: cannot compare signed i64 with u64 in ") +
                                     ctx + "; use (cast ...)");
        }
    }

