// ImpScheme v0.11 index scans, node filters, edge-stream morsels, and spill liveness
    void validate_attr_scalar_cmp(
        const AttrInfo& ai,
        const std::string& attr_name,
        const TypedVal& rhs_val,
        const std::string& op_str,
        bool allow_bool,
        bool is_ordering
    ) {
        const ValBank rhs_bank = rhs_val.bank;
        if (ai.is_embedding()) {
            throw std::runtime_error("TYPE_MISMATCH: embedding attribute '" + attr_name +
                                     "' cannot be compared as a scalar; use vector-ann-search or vector-rerank");
        }
        if (!is_scalar_bank(rhs_bank)) {
            throw std::runtime_error("TYPE_MISMATCH: attribute comparison on '" + attr_name +
                                     "' requires scalar RHS, got " + val_bank_name(rhs_bank));
        }
        ValBank col_bank = attr_type_to_vec_bank(ai);
        if (is_str_bank(col_bank) != is_str_bank(rhs_bank) ||
            is_bool_bank(col_bank) != is_bool_bank(rhs_bank)) {
            throw std::runtime_error("TYPE_MISMATCH: incompatible attribute comparison on '" + attr_name +
                                     "' (" + val_bank_name(col_bank) + " vs " + val_bank_name(rhs_bank) + ")");
        }
        if (is_bool_bank(col_bank)) {
            if (!allow_bool) {
                throw std::runtime_error("TYPE_MISMATCH: index-scan does not support BOOL column '" + attr_name + "'");
            }
            if (is_ordering) {
                throw std::runtime_error("TYPE_MISMATCH: ordering operator '" + op_str +
                                         "' invalid on BOOL column '" + attr_name + "'");
            }
        }
        if ((is_int_bank(col_bank) && is_float_bank(rhs_bank)) ||
            (is_float_bank(col_bank) && is_int_bank(rhs_bank))) {
            throw std::runtime_error("TYPE_MISMATCH: implicit int/float comparison on '" + attr_name +
                                     "' forbidden; use (cast ...)");
        }
        if (is_int_bank(col_bank) && is_int_bank(rhs_bank)) {
            check_int_signedness_compat(col_bank, false, 0, rhs_bank, rhs_val.is_const, rhs_val.const_val,
                                        "attribute comparison");
        }
    }

    TypedVal emit_index_scan_range_vals(
        uint16_t dom_id,
        const AttrInfo& ai,
        const std::string& attr_name,
        const std::string& op_str,
        bool is_between_cc,
        const TypedVal& lo_val,
        const TypedVal& hi_val
    ) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        if (!is_scalar_bank(lo_val.bank) || !is_scalar_bank(hi_val.bank)) {
            throw std::runtime_error("TYPE_MISMATCH: index-scan range bounds must be scalar values");
        }
        pin_val(lo_val);
        pin_val(hi_val);
        if (ai.is_decimal() || is_decimal_bank(lo_val.bank) || is_decimal_bank(hi_val.bank)) {
            uint16_t col_prec = 0;
            uint8_t col_scale = 0;
            if (ai.is_decimal()) {
                col_prec = ai.precision;
                col_scale = ai.scale;
            } else {
                ValBank col_bank = attr_type_to_vec_bank(ai);
                if (col_bank != ValBank::VecI64) {
                    throw std::runtime_error("TYPE_MISMATCH: cannot index-scan non-decimal column '" + attr_name +
                                             "' (" + val_bank_name(col_bank) + ") with DECIMAL; use (cast ...)");
                }
                col_prec = 18u;
                col_scale = 0u;
            }
            TypedVal dec_lo = ensure_decimal(lo_val, op_str);
            TypedVal dec_hi = ensure_decimal(hi_val, op_str);
            uint8_t r_lo = 0;
            if (dec_lo.is_const) {
                FoldedDecimalComparison fc_lo = ai.is_decimal()
                    ? fold_decimal_comparison(DecimalCmpOp::GE, col_prec, col_scale, dec_lo.const_val, dec_lo.scale)
                    : fold_i64_decimal_comparison(DecimalCmpOp::GE, dec_lo.const_val, dec_lo.scale);
                if (fc_lo.kind == DecimalFoldKind::ALWAYS_FALSE) {
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                    return TypedVal::empty_frontier(dst_f, dom_id);
                }
                int64_t lo_thresh = (fc_lo.kind == DecimalFoldKind::ALWAYS_TRUE)
                    ? (ai.is_decimal() ? -(kDecPow10[col_prec] - 1LL) : std::numeric_limits<int64_t>::min())
                    : fc_lo.threshold_unscaled;
                if (lo_thresh == dec_lo.const_val) {
                    r_lo = dec_lo.reg;
                } else {
                    r_lo = alloc_r();
                    emit_const_i64(r_lo, lo_thresh);
                }
            } else {
                if (dec_lo.scale > col_scale) {
                    throw std::runtime_error("TYPE_MISMATCH: dynamic index-scan lo scale (" +
                                             std::to_string(dec_lo.scale) + ") exceeds column scale (" +
                                             std::to_string(col_scale) + ")");
                }
                r_lo = (dec_lo.scale < col_scale) ? rescale_decimal_up(dec_lo, col_scale).reg : dec_lo.reg;
            }
            pinned_r_mask |= (1u << r_lo);
            uint8_t r_hi = 0;
            uint8_t sub = is_between_cc ? subop::kINDEX_SCAN_BETWEEN_CC : subop::kINDEX_SCAN_BETWEEN_CO;
            if (dec_hi.is_const) {
                DecimalCmpOp hi_cmp = is_between_cc ? DecimalCmpOp::LE : DecimalCmpOp::LT;
                FoldedDecimalComparison fc_hi = ai.is_decimal()
                    ? fold_decimal_comparison(hi_cmp, col_prec, col_scale, dec_hi.const_val, dec_hi.scale)
                    : fold_i64_decimal_comparison(hi_cmp, dec_hi.const_val, dec_hi.scale);
                if (fc_hi.kind == DecimalFoldKind::ALWAYS_FALSE) {
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                    return TypedVal::empty_frontier(dst_f, dom_id);
                }
                int64_t hi_thresh = 0;
                if (fc_hi.kind == DecimalFoldKind::ALWAYS_TRUE) {
                    hi_thresh = ai.is_decimal() ? (kDecPow10[col_prec] - 1LL) : std::numeric_limits<int64_t>::max();
                    sub = subop::kINDEX_SCAN_BETWEEN_CC;
                } else {
                    hi_thresh = fc_hi.threshold_unscaled;
                    sub = (fc_hi.op == DecimalCmpOp::LT)
                        ? subop::kINDEX_SCAN_BETWEEN_CO
                        : subop::kINDEX_SCAN_BETWEEN_CC;
                }
                if (hi_thresh == dec_hi.const_val) {
                    r_hi = dec_hi.reg;
                } else {
                    r_hi = alloc_r();
                    emit_const_i64(r_hi, hi_thresh);
                }
            } else {
                if (dec_hi.scale > col_scale) {
                    throw std::runtime_error("TYPE_MISMATCH: dynamic index-scan hi scale (" +
                                             std::to_string(dec_hi.scale) + ") exceeds column scale (" +
                                             std::to_string(col_scale) + ")");
                }
                r_hi = (dec_hi.scale < col_scale) ? rescale_decimal_up(dec_hi, col_scale).reg : dec_hi.reg;
            }
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_INDEX_SCAN, sub, 0, dst_f, 0, r_lo, r_hi, dom_id, ai.attr_id);
            return TypedVal::frontier(dst_f, dom_id);
        }
        validate_attr_scalar_cmp(ai, attr_name, lo_val, op_str, /*allow_bool=*/false, /*is_ordering=*/true);
        validate_attr_scalar_cmp(ai, attr_name, hi_val, op_str, /*allow_bool=*/false, /*is_ordering=*/true);
        uint8_t dst_f = alloc_f();
        uint8_t sub = is_between_cc ? subop::kINDEX_SCAN_BETWEEN_CC : subop::kINDEX_SCAN_BETWEEN_CO;
        b.emit_u16(Opcode::OP_INDEX_SCAN, sub, 0, dst_f, 0, lo_val.reg, hi_val.reg, dom_id, ai.attr_id);
        return TypedVal::frontier(dst_f, dom_id);
    }

    TypedVal eval_index_scan_range(
        uint16_t dom_id,
        const AttrInfo& ai,
        const std::string& attr_name,
        const std::string& op_str,
        bool is_between_cc,
        const SExprPtr& lo_expr,
        const SExprPtr& hi_expr
    ) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        TypedVal lo_val = eval_expr(lo_expr);
        pin_val(lo_val);
        TypedVal hi_val = eval_expr(hi_expr);
        pin_val(hi_val);
        return emit_index_scan_range_vals(dom_id, ai, attr_name, op_str, is_between_cc, lo_val, hi_val);
    }

    TypedVal eval_index_scan(const SExprPtr& e) {
        // (index-scan "Domain" "attr" op lo [hi])
        if (e->elems.size() < 5 || e->elems.size() > 6 ||
            e->elems[1]->kind != SExprKind::String || e->elems[2]->kind != SExprKind::String) {
            throw std::runtime_error("PARSE_ERROR: (index-scan \"Domain\" \"attr\" op lo [hi]) expected");
        }
        uint16_t dom_id = resolve_domain(e->elems[1]->text);
        const std::string& attr_name = e->elems[2]->text;
        AttrInfo ai = resolve_node_attr(dom_id, attr_name);
        if (snap && !has_range_index(dom_id, ai.attr_id)) {
            throw std::runtime_error("MISSING_INDEX: no range index on domain '" + e->elems[1]->text +
                                     "' attribute '" + attr_name + "'");
        }
        const std::string& op_str = e->elems[3]->text;
        bool is_between_cc = (op_str == "between" || op_str == "between_cc");
        bool is_between_co = (op_str == "between-co" || op_str == "between_co");

        if (is_between_cc || is_between_co) {
            if (e->elems.size() != 6) {
                throw std::runtime_error("PARSE_ERROR: index-scan " + op_str + " requires lo and hi");
            }
            return eval_index_scan_range(dom_id, ai, attr_name, op_str, is_between_cc, e->elems[4], e->elems[5]);
        }

        if (e->elems.size() != 5) {
            throw std::runtime_error("PARSE_ERROR: (index-scan \"Domain\" \"attr\" op val) expected");
        }
        DecimalCmpOp cmp_op = DecimalCmpOp::EQ;
        if (!parse_cmp_op(op_str, cmp_op) || cmp_op == DecimalCmpOp::NE) {
            throw std::runtime_error("PARSE_ERROR: unsupported index-scan op '" + op_str + "'");
        }
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        TypedVal lo_val = eval_expr(e->elems[4]);
        if (!is_scalar_bank(lo_val.bank)) {
            throw std::runtime_error("TYPE_MISMATCH: index-scan bound must be a scalar value");
        }
        pin_val(lo_val);
        if (ai.is_decimal() || is_decimal_bank(lo_val.bank)) {
            uint16_t col_prec = 0;
            uint8_t col_scale = 0;
            if (ai.is_decimal()) {
                col_prec = ai.precision;
                col_scale = ai.scale;
            } else {
                ValBank col_bank = attr_type_to_vec_bank(ai);
                if (col_bank != ValBank::VecI64) {
                    throw std::runtime_error("TYPE_MISMATCH: cannot index-scan non-decimal column '" + attr_name +
                                             "' (" + val_bank_name(col_bank) + ") with DECIMAL; use (cast ...)");
                }
                col_prec = 18u;
                col_scale = 0u;
            }
            TypedVal dec_lo = ensure_decimal(lo_val, op_str);
            if (dec_lo.is_const) {
                FoldedDecimalComparison fc = ai.is_decimal()
                    ? fold_decimal_comparison(cmp_op, col_prec, col_scale, dec_lo.const_val, dec_lo.scale)
                    : fold_i64_decimal_comparison(cmp_op, dec_lo.const_val, dec_lo.scale);
                if (fc.kind == DecimalFoldKind::ALWAYS_FALSE) {
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                    return TypedVal::empty_frontier(dst_f, dom_id);
                }
                if (fc.kind == DecimalFoldKind::ALWAYS_TRUE) {
                    if (!ai.is_nullable()) {
                        uint8_t dst_f = alloc_f();
                        b.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, subop::kINIT_DOMAIN_SPAN_ALL_SPAN, 0,
                                   dst_f, 0, 0, 0, dom_id, 0);
                        return TypedVal::domain_all_frontier(dst_f, dom_id);
                    }
                    uint8_t f_all = alloc_pinned_f();
                    b.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, subop::kINIT_DOMAIN_SPAN_ALL_SPAN, 0,
                               f_all, 0, 0, 0, dom_id, 0);
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_NODE_FILTER, subop::kNODE_FILTER_IS_NOT_NULL, 0,
                               dst_f, f_all, 0, 0, dom_id, ai.attr_id);
                    return TypedVal::frontier(dst_f, dom_id);
                }
                uint8_t r_thresh = 0;
                if (fc.threshold_unscaled == dec_lo.const_val) {
                    r_thresh = dec_lo.reg;
                } else {
                    r_thresh = alloc_r();
                    emit_const_i64(r_thresh, fc.threshold_unscaled);
                }
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(fc.op), 0,
                           dst_f, 0, r_thresh, 0, dom_id, ai.attr_id);
                return TypedVal::frontier(dst_f, dom_id);
            }
            uint8_t r_cmp = dec_lo.reg;
            if (dec_lo.scale < col_scale) {
                r_cmp = rescale_decimal_up(dec_lo, col_scale).reg;
            } else if (dec_lo.scale > col_scale) {
                throw std::runtime_error("TYPE_MISMATCH: dynamic index-scan parameter scale (" +
                                         std::to_string(dec_lo.scale) + ") exceeds column scale (" +
                                         std::to_string(col_scale) + "); cast parameter first");
            }
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(cmp_op), 0,
                       dst_f, 0, r_cmp, 0, dom_id, ai.attr_id);
            return TypedVal::frontier(dst_f, dom_id);
        }

        validate_attr_scalar_cmp(ai, attr_name, lo_val, op_str, /*allow_bool=*/false, cmp_op != DecimalCmpOp::EQ);
        uint8_t dst_f = alloc_f();
        b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(cmp_op), 0,
                   dst_f, 0, lo_val.reg, 0, dom_id, ai.attr_id);
        return TypedVal::frontier(dst_f, dom_id);
    }

    TypedVal emit_single_index_scan_val(
        uint16_t dom_id,
        const AttrInfo& ai,
        const std::string& attr_name,
        const std::string& op_str,
        DecimalCmpOp cmp_op,
        const TypedVal& rhs_val,
        bool& always_true_non_null
    ) {
        always_true_non_null = false;
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        if (!is_scalar_bank(rhs_val.bank)) {
            throw std::runtime_error("TYPE_MISMATCH: index-scan RHS must be a scalar value");
        }
        pin_val(rhs_val);
        if (ai.is_decimal() || is_decimal_bank(rhs_val.bank)) {
            uint16_t col_prec = 0;
            uint8_t col_scale = 0;
            if (ai.is_decimal()) {
                col_prec = ai.precision;
                col_scale = ai.scale;
            } else {
                ValBank col_bank = attr_type_to_vec_bank(ai);
                if (col_bank != ValBank::VecI64) {
                    throw std::runtime_error("TYPE_MISMATCH: cannot compare non-decimal column '" + attr_name +
                                             "' (" + val_bank_name(col_bank) + ") with DECIMAL; use (cast ...)");
                }
                col_prec = 18u;
                col_scale = 0u;
            }
            TypedVal dec_rhs = ensure_decimal(rhs_val, op_str);
            if (dec_rhs.is_const) {
                FoldedDecimalComparison fc = ai.is_decimal()
                    ? fold_decimal_comparison(cmp_op, col_prec, col_scale, dec_rhs.const_val, dec_rhs.scale)
                    : fold_i64_decimal_comparison(cmp_op, dec_rhs.const_val, dec_rhs.scale);
                if (fc.kind == DecimalFoldKind::ALWAYS_FALSE) {
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                    return TypedVal::empty_frontier(dst_f, dom_id);
                }
                if (fc.kind == DecimalFoldKind::ALWAYS_TRUE) {
                    if (!ai.is_nullable()) {
                        always_true_non_null = true;
                        return TypedVal{};
                    }
                    uint8_t f_all = alloc_pinned_f();
                    b.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, subop::kINIT_DOMAIN_SPAN_ALL_SPAN, 0,
                               f_all, 0, 0, 0, dom_id, 0);
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_NODE_FILTER, subop::kNODE_FILTER_IS_NOT_NULL, 0,
                               dst_f, f_all, 0, 0, dom_id, ai.attr_id);
                    return TypedVal::frontier(dst_f, dom_id);
                }
                uint8_t r_thresh = 0;
                if (fc.threshold_unscaled == dec_rhs.const_val) {
                    r_thresh = dec_rhs.reg;
                } else {
                    r_thresh = alloc_r();
                    b.emit_load_const_i64(r_thresh, fc.threshold_unscaled);
                }
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(fc.op), 0,
                           dst_f, 0, r_thresh, 0, dom_id, ai.attr_id);
                return TypedVal::frontier(dst_f, dom_id);
            }
            uint8_t r_cmp = dec_rhs.reg;
            if (dec_rhs.scale < col_scale) {
                r_cmp = rescale_decimal_up(dec_rhs, col_scale).reg;
            } else if (dec_rhs.scale > col_scale) {
                throw std::runtime_error("TYPE_MISMATCH: dynamic node-filter parameter scale (" +
                                         std::to_string(dec_rhs.scale) + ") exceeds column scale (" +
                                         std::to_string(col_scale) + "); cast parameter first");
            }
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(cmp_op), 0,
                       dst_f, 0, r_cmp, 0, dom_id, ai.attr_id);
            return TypedVal::frontier(dst_f, dom_id);
        }

        validate_attr_scalar_cmp(ai, attr_name, rhs_val, op_str, /*allow_bool=*/false, cmp_op != DecimalCmpOp::EQ);
        uint8_t dst_f = alloc_f();
        b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(cmp_op), 0,
                   dst_f, 0, rhs_val.reg, 0, dom_id, ai.attr_id);
        return TypedVal::frontier(dst_f, dom_id);
    }

    template <typename EnsureSrcFn>
    TypedVal emit_simple_node_filter_val(
        uint16_t dom_id,
        EnsureSrcFn&& ensure_src_f,
        const AttrInfo& ai,
        const std::string& attr_name,
        const std::string& op_str,
        DecimalCmpOp cmp_op,
        const TypedVal& rhs_val,
        bool allow_index_pushdown,
        bool has_rhs_num = false,
        double rhs_num = 0.0
    ) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        pin_val(rhs_val);

        if (is_vec_bank(rhs_val.bank)) {
            TypedVal& sf = ensure_src_f();
            uint8_t v_col = alloc_pinned_v();
            b.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, v_col, 0, 0, 0, dom_id, ai.attr_id);
            TypedVal col_vec = ai.is_decimal()
                ? TypedVal::vec_decimal(v_col, dom_id, ai.precision, ai.scale)
                : TypedVal::vec(attr_type_to_vec_bank(ai), v_col, dom_id);
            TypedVal pred_vec = eval_comparison(op_str, col_vec, rhs_val);
            uint8_t f_pred = alloc_pinned_f();
            b.emit_u16(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_B2F, 0, f_pred, pred_vec.reg, 0, 0, dom_id, 0);
            uint8_t dst_f = alloc_f();
            b.emit(Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT, 0, dst_f, sf.reg, f_pred, 0, 0);
            return TypedVal::frontier(dst_f, dom_id);
        }
        if (!is_scalar_bank(rhs_val.bank)) {
            throw std::runtime_error("TYPE_MISMATCH: node-filter comparison RHS on '" + attr_name +
                                     "' must be scalar or vector, got " + val_bank_name(rhs_val.bank));
        }
        if (rhs_val.is_null_lit) {
            if (cmp_op == DecimalCmpOp::EQ || cmp_op == DecimalCmpOp::NE) {
                TypedVal& sf = ensure_src_f();
                uint8_t dst_f = alloc_f();
                uint8_t sub = (cmp_op == DecimalCmpOp::EQ)
                    ? subop::kNODE_FILTER_IS_NULL
                    : subop::kNODE_FILTER_IS_NOT_NULL;
                b.emit_u16(Opcode::OP_NODE_FILTER, sub, 0, dst_f, sf.reg, 0, 0, dom_id, ai.attr_id);
                return TypedVal::frontier(dst_f, dom_id);
            }
            throw std::runtime_error("TYPE_MISMATCH: ordering comparison '" + op_str +
                                     "' against null is not supported; use = null or != null");
        }

        bool can_pushdown =
            allow_index_pushdown && has_opt(kOPT_INDEX_PUSHDOWN) && has_range_index(dom_id, ai.attr_id);
        if (can_pushdown && has_opt(kOPT_COST_BASED_PLANNING) && has_rhs_num) {
            if (auto st = load_attr_stats(dom_id, ai.attr_id)) {
                double sel = 0.0;
                if (estimate_scalar_selectivity(*st, cmp_op, rhs_num, sel) &&
                    sel > kINDEX_SCAN_MAX_SELECTIVITY) {
                    can_pushdown = false;
                }
            }
        }

        if (ai.is_decimal() || is_decimal_bank(rhs_val.bank)) {
            uint16_t col_prec = 0;
            uint8_t col_scale = 0;
            if (ai.is_decimal()) {
                col_prec = ai.precision;
                col_scale = ai.scale;
            } else {
                ValBank col_bank = attr_type_to_vec_bank(ai);
                if (col_bank != ValBank::VecI64) {
                    throw std::runtime_error("TYPE_MISMATCH: cannot compare non-decimal column '" + attr_name +
                                             "' (" + val_bank_name(col_bank) + ") with DECIMAL; use (cast ...)");
                }
                col_prec = 18u;
                col_scale = 0u;
            }
            TypedVal dec_rhs = ensure_decimal(rhs_val, op_str);
            if (dec_rhs.is_const) {
                FoldedDecimalComparison fc = ai.is_decimal()
                    ? fold_decimal_comparison(cmp_op, col_prec, col_scale, dec_rhs.const_val, dec_rhs.scale)
                    : fold_i64_decimal_comparison(cmp_op, dec_rhs.const_val, dec_rhs.scale);
                if (fc.kind == DecimalFoldKind::ALWAYS_FALSE) {
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                    return TypedVal::empty_frontier(dst_f, dom_id);
                }
                if (fc.kind == DecimalFoldKind::ALWAYS_TRUE) {
                    TypedVal& sf = ensure_src_f();
                    if (!ai.is_nullable()) {
                        return sf;
                    }
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_NODE_FILTER, subop::kNODE_FILTER_IS_NOT_NULL, 0,
                               dst_f, sf.reg, 0, 0, dom_id, ai.attr_id);
                    return TypedVal::frontier(dst_f, dom_id);
                }
                uint8_t r_thresh = alloc_pinned_r();
                b.emit_load_const_i64(r_thresh, fc.threshold_unscaled);
                if (can_pushdown && fc.op != DecimalCmpOp::NE) {
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(fc.op), 0,
                               dst_f, 0, r_thresh, 0, dom_id, ai.attr_id);
                    return TypedVal::frontier(dst_f, dom_id);
                }
                TypedVal& sf = ensure_src_f();
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_NODE_FILTER, cmp_op_to_node_filter_subop(fc.op), FLAG_SCALAR_RHS,
                           dst_f, sf.reg, r_thresh, 0, dom_id, ai.attr_id);
                return TypedVal::frontier(dst_f, dom_id);
            }
            uint8_t r_cmp = dec_rhs.reg;
            if (dec_rhs.scale < col_scale) {
                r_cmp = rescale_decimal_up(dec_rhs, col_scale).reg;
            } else if (dec_rhs.scale > col_scale) {
                throw std::runtime_error("TYPE_MISMATCH: dynamic node-filter parameter scale (" +
                                         std::to_string(dec_rhs.scale) + ") exceeds column scale (" +
                                         std::to_string(col_scale) + "); cast parameter first");
            }
            if (can_pushdown && cmp_op != DecimalCmpOp::NE) {
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(cmp_op), 0,
                           dst_f, 0, r_cmp, 0, dom_id, ai.attr_id);
                return TypedVal::frontier(dst_f, dom_id);
            }
            TypedVal& sf = ensure_src_f();
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_NODE_FILTER, cmp_op_to_node_filter_subop(cmp_op), FLAG_SCALAR_RHS,
                       dst_f, sf.reg, r_cmp, 0, dom_id, ai.attr_id);
            return TypedVal::frontier(dst_f, dom_id);
        }

        validate_attr_scalar_cmp(ai, attr_name, rhs_val, op_str, /*allow_bool=*/true,
                                 cmp_op != DecimalCmpOp::EQ && cmp_op != DecimalCmpOp::NE);
        ValBank col_bank = attr_type_to_vec_bank(ai);
        if (can_pushdown && cmp_op != DecimalCmpOp::NE &&
            (is_int_bank(col_bank) || is_float_bank(col_bank))) {
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_INDEX_SCAN, cmp_op_to_index_scan_subop(cmp_op), 0,
                       dst_f, 0, rhs_val.reg, 0, dom_id, ai.attr_id);
            return TypedVal::frontier(dst_f, dom_id);
        }
        TypedVal& sf = ensure_src_f();
        uint8_t dst_f = alloc_f();
        b.emit_u16(Opcode::OP_NODE_FILTER, cmp_op_to_node_filter_subop(cmp_op), FLAG_SCALAR_RHS,
                   dst_f, sf.reg, rhs_val.reg, 0, dom_id, ai.attr_id);
        return TypedVal::frontier(dst_f, dom_id);
    }

    template <typename EnsureSrcFn>
    TypedVal emit_simple_node_filter(
        uint16_t dom_id,
        EnsureSrcFn&& ensure_src_f,
        bool is_src_known_empty,
        const std::string& attr_name,
        const std::string& op_str,
        DecimalCmpOp cmp_op,
        const SExprPtr& rhs_expr,
        bool allow_index_pushdown
    ) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        AttrInfo ai = resolve_node_attr(dom_id, attr_name);
        if (is_src_known_empty) {
            TypedVal& src_ref = ensure_src_f();
            {
                DryRunRollback rb(*this);
                TypedVal rhs_val = eval_expr(rhs_expr);
                double rhs_num = 0.0;
                const bool has_rhs_num = extract_const_numeric(rhs_expr, rhs_num);
                TypedVal dummy_f = src_ref;
                auto dummy_fn = [&]() -> TypedVal& { return dummy_f; };
                (void)emit_simple_node_filter_val(
                    dom_id, dummy_fn, ai, attr_name, op_str, cmp_op, rhs_val,
                    /*allow_index_pushdown=*/false, has_rhs_num, rhs_num);
            }
            return src_ref;
        }
        TypedVal rhs_val = eval_expr(rhs_expr);
        double rhs_num = 0.0;
        const bool has_rhs_num = extract_const_numeric(rhs_expr, rhs_num);
        return emit_simple_node_filter_val(
            dom_id, std::forward<EnsureSrcFn>(ensure_src_f), ai,
            attr_name, op_str, cmp_op, rhs_val, allow_index_pushdown,
            has_rhs_num, rhs_num);
    }

    TypedVal eval_node_filter(const SExprPtr& e) {
        if (e->elems.size() < 3) throw std::runtime_error("PARSE_ERROR: malformed node-filter");
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);

        auto match_attr_cmp_with_var = [&](const SExprPtr& pred, const std::string& lv,
                                           std::string& out_attr, std::string& out_op, SExprPtr& out_rhs) -> bool {
            if (!pred || pred->kind != SExprKind::List || pred->elems.size() != 3) return false;
            DecimalCmpOp dummy = DecimalCmpOp::EQ;
            if (!parse_cmp_op(pred->elems[0]->text, dummy)) return false;
            const auto& lhs_form = pred->elems[1];
            const auto& rhs_form = pred->elems[2];
            if (lhs_form->kind == SExprKind::List && lhs_form->elems.size() == 3 &&
                lhs_form->elems[0]->text == "attr" &&
                (lv.empty() || lhs_form->elems[1]->text == lv) &&
                lhs_form->elems[2]->kind == SExprKind::String) {
                if (!lv.empty() && expr_uses_symbol(rhs_form, lv)) {
                    return false;
                }
                out_attr = lhs_form->elems[2]->text;
                out_op = pred->elems[0]->text;
                out_rhs = rhs_form;
                return true;
            }
            if (rhs_form->kind == SExprKind::List && rhs_form->elems.size() == 3 &&
                rhs_form->elems[0]->text == "attr" &&
                (lv.empty() || rhs_form->elems[1]->text == lv) &&
                rhs_form->elems[2]->kind == SExprKind::String) {
                if (!lv.empty() && expr_uses_symbol(lhs_form, lv)) {
                    return false;
                }
                out_attr = rhs_form->elems[2]->text;
                out_op = cmp_op_to_str(flip_cmp_op(dummy));
                out_rhs = lhs_form;
                return true;
            }
            return false;
        };

        // Item 5: Walk + Filter Fusion (kOPT_WALK_FILTER_FUSION).
        // Check BEFORE eagerly evaluating e->elems[1] so we can fuse (walk :fwd|:rev "Rel" src)
        // + simple target-node comparison into a single OP_WALK_MORSEL block.
        if (has_opt(kOPT_WALK_FILTER_FUSION) && morsel == nullptr &&
            e->elems[1]->kind == SExprKind::List &&
            e->elems[1]->elems.size() == 4 &&
            e->elems[1]->elems[0]->kind == SExprKind::Symbol &&
            e->elems[1]->elems[0]->text == "walk" &&
            (e->elems[1]->elems[1]->text == ":fwd" || e->elems[1]->elems[1]->text == ":rev") &&
            e->elems[1]->elems[2]->kind == SExprKind::String) {

            std::string f_attr;
            std::string f_op_str;
            SExprPtr f_rhs_expr;
            bool f_simple = false;

            if (e->elems.size() == 5 && e->elems[2]->kind == SExprKind::String) {
                f_attr = e->elems[2]->text;
                f_op_str = e->elems[3]->text;
                f_rhs_expr = e->elems[4];
                f_simple = true;
            } else if (e->elems.size() == 3 && e->elems[2]->kind == SExprKind::List &&
                       e->elems[2]->elems.size() >= 3 && e->elems[2]->elems[0]->text == "lambda") {
                const auto& lam = e->elems[2];
                std::string f_lv;
                if (lam->elems[1]->kind == SExprKind::List && !lam->elems[1]->elems.empty()) {
                    f_lv = lam->elems[1]->elems[0]->text;
                }
                if (match_attr_cmp_with_var(lam->elems[2], f_lv, f_attr, f_op_str, f_rhs_expr)) {
                    f_simple = true;
                }
            }

            if (f_simple) {
                const auto& walk_e = e->elems[1];
                const std::string& dir = walk_e->elems[1]->text;
                const std::string& rel_name = walk_e->elems[2]->text;
                const SExprPtr& src_expr = walk_e->elems[3];

                RelInfo rel = resolve_rel(rel_name);
                validate_rel_topology(rel, dir);
                const bool is_rev = (dir == ":rev");
                const uint16_t expected_src_dom = is_rev ? rel.tgt_dom : rel.src_dom;
                const uint16_t tgt_dom = is_rev ? rel.src_dom : rel.tgt_dom;

                TypedVal w_src_f = eval_expr(src_expr);
                if (w_src_f.bank != ValBank::Frontier) {
                    throw std::runtime_error("TYPE_MISMATCH: walk expects frontier");
                }
                if (w_src_f.dom_id != expected_src_dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: walk source frontier domain mismatch on '" + rel_name + "'");
                }

                DecimalCmpOp f_cmp_op = DecimalCmpOp::EQ;
                if (!parse_cmp_op(f_op_str, f_cmp_op)) {
                    throw std::runtime_error("PARSE_ERROR: unsupported node-filter op '" + f_op_str + "'");
                }
                AttrInfo ai = resolve_node_attr(tgt_dom, f_attr);

                if (w_src_f.known_empty) {
                    {
                        DryRunRollback rb(*this);
                        TypedVal rhs_val = eval_expr(f_rhs_expr);
                        double rhs_num = 0.0;
                        const bool has_rhs_num = extract_const_numeric(f_rhs_expr, rhs_num);
                        TypedVal dummy_f = TypedVal::empty_frontier(0, tgt_dom);
                        auto dummy_fn = [&]() -> TypedVal& { return dummy_f; };
                        (void)emit_simple_node_filter_val(
                            tgt_dom, dummy_fn, ai, f_attr, f_op_str, f_cmp_op, rhs_val,
                            /*allow_index_pushdown=*/false, has_rhs_num, rhs_num);
                    }
                    uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, tgt_dom);
                    return TypedVal::empty_frontier(dst_f, tgt_dom);
                }

                const uint32_t base_pin_f = pinned_f_mask;
                pin_f(w_src_f);
                TypedVal rhs_val = eval_expr(f_rhs_expr);
                pin_val(rhs_val);

                bool can_fuse = !ai.is_decimal() &&
                                !is_decimal_bank(rhs_val.bank) &&
                                !is_vec_bank(rhs_val.bank) &&
                                !rhs_val.is_null_lit &&
                                is_numeric_attr(ai);
                if (can_fuse) {
                    ValBank col_bank = attr_type_to_vec_bank(ai);
                    const bool int_ok = is_int_bank(col_bank) && is_int_bank(rhs_val.bank) &&
                        !((col_bank == ValBank::VecU64 && rhs_val.bank == ValBank::ScalarI64 &&
                           !(rhs_val.is_const && rhs_val.const_val >= 0)) ||
                          (col_bank == ValBank::VecI64 && rhs_val.bank == ValBank::ScalarU64));
                    can_fuse = int_ok || (is_float_bank(col_bank) && is_float_bank(rhs_val.bank));
                }
                if (can_fuse && is_rev && snap != nullptr && rel.rel_idx < snap->relations.size()) {
                    const auto& rd = snap->relations[rel.rel_idx];
                    bool has_csc_eid = (rd.csc_edge_id_offset != 0u);
                    auto oit = snap->overlay_relations.find(rel.rel_id);
                    if (oit != snap->overlay_relations.end() && oit->second.csc_eid != nullptr) has_csc_eid = true;
                    bool has_edge_attrs =
                        (rel.rel_idx < snap->relation_attributes.size() && !snap->relation_attributes[rel.rel_idx].empty());
                    if (has_edge_attrs && !has_csc_eid && rd.edge_count > 0u) {
                        can_fuse = false;
                    }
                }
                if (can_fuse) {
                    const bool dst_f_avail = has_opt(kOPT_REGISTER_REUSE)
                        ? ((live_f_mask() & 0x00FFu) != 0x00FFu)
                        : (next_f < 8u);
                    can_fuse = (w_src_f.reg < 8u) && dst_f_avail && ((live_v_mask() & 0xFF00u) == 0u) && (used_spill_mask == 0u);
                }

                if (can_fuse) {
                    const uint8_t dst_f = alloc_f();
                    b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, tgt_dom);

                    const uint16_t outer_live_high_f = static_cast<uint16_t>(live_f_mask() & 0xFF00u);
                    for (uint8_t f = 8u; f < 16u; ++f) {
                        if ((outer_live_high_f & (1u << f)) != 0u) {
                            b.emit_u16(Opcode::OP_SPILL, 1u, 0, 0, f, 0, 0, static_cast<uint16_t>(f - 8u), 0);
                        }
                    }

                    const uint8_t w_sub = is_rev ? subop::kWALK_MORSEL_REV : subop::kWALK_MORSEL_FWD;
                    // OP_WALK_MORSEL always populates V8=edge.src (rel.src_dom) and V9=edge.tgt (rel.tgt_dom).
                    // For :fwd the walked-to node is V9; for :rev the walked-to node is V8.
                    const uint8_t tgt_v = is_rev ? 8u : 9u;
                    const uint16_t body_len = 5u;
                    b.emit_u16(Opcode::OP_WALK_MORSEL, w_sub, 0, 0, w_src_f.reg, 0, 0, rel.rel_id, body_len);
                    b.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0, 12, tgt_v, 0, 0, tgt_dom, ai.attr_id);
                    b.emit(Opcode::OP_VEC_CMP, cmp_op_to_vec_cmp_subop(f_cmp_op), FLAG_SCALAR_RHS, 13, 12, rhs_val.reg, 0, 0);
                    b.emit(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_B2F, 0, 9, 13, 0, 0, 0);
                    b.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER, FLAG_MASKED_S3, dst_f, tgt_v, 0, 9, tgt_dom, 0);
                    b.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, rel.rel_id, body_len);

                    for (uint8_t f = 8u; f < 16u; ++f) {
                        if ((outer_live_high_f & (1u << f)) != 0u) {
                            b.emit_u16(Opcode::OP_RELOAD, 1u, 0, f, 0, 0, 0, static_cast<uint16_t>(f - 8u), 0);
                        }
                    }
                    return TypedVal::frontier(dst_f, tgt_dom);
                }

                // Fallback cleanly: emit unfused OP_WALK + emit_simple_node_filter_val without re-evaluating src/rhs.
                const uint8_t wsub = is_rev ? subop::kWALK_REV : subop::kWALK_FWD;
                const uint8_t f_mid = alloc_f();
                b.emit_u16(Opcode::OP_WALK, wsub, 0, f_mid, w_src_f.reg, 0, 0, rel.rel_id, 0);
                TypedVal mid_f = TypedVal::frontier(f_mid, tgt_dom);
                pinned_f_mask = base_pin_f;
                pin_val(rhs_val);
                pin_f(mid_f);
                auto get_mid_f = [&]() -> TypedVal& { return mid_f; };
                return emit_simple_node_filter_val(
                    tgt_dom, get_mid_f, ai, f_attr, f_op_str, f_cmp_op, rhs_val,
                    /*allow_index_pushdown=*/false);
            }
        }

        // Detect inline (domain-all "Dom") so index-scan pushdown avoids emitting a dead OP_INIT_DOMAIN_SPAN.
        bool inline_domain_all =
            e->elems[1]->kind == SExprKind::List &&
            e->elems[1]->elems.size() == 2 &&
            e->elems[1]->elems[0]->kind == SExprKind::Symbol &&
            e->elems[1]->elems[0]->text == "domain-all" &&
            e->elems[1]->elems[1]->kind == SExprKind::String;

        uint16_t dom_id = 0;
        bool is_domain_all = false;
        TypedVal src_f{};
        bool src_materialized = false;

        if (inline_domain_all) {
            dom_id = resolve_domain(e->elems[1]->elems[1]->text);
            is_domain_all = true;
        } else {
            src_f = eval_expr(e->elems[1]);
            if (src_f.bank != ValBank::Frontier) {
                throw std::runtime_error("TYPE_MISMATCH: node-filter expects frontier");
            }
            pin_f(src_f);
            dom_id = src_f.dom_id;
            is_domain_all = src_f.is_domain_all;
            src_materialized = true;
        }

        auto ensure_src_f = [&]() -> TypedVal& {
            if (!src_materialized) {
                uint8_t f_all = alloc_pinned_f();
                b.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, subop::kINIT_DOMAIN_SPAN_ALL_SPAN, 0,
                           f_all, 0, 0, 0, dom_id, 0);
                src_f = TypedVal::domain_all_frontier(f_all, dom_id);
                src_materialized = true;
            }
            return src_f;
        };

        std::string attr_name;
        std::string op_str;
        SExprPtr rhs_expr;
        std::string lam_var;
        SExprPtr lam_body;
        bool fast_path = false;

        auto match_attr_cmp = [&](const SExprPtr& pred, std::string& out_attr, std::string& out_op, SExprPtr& out_rhs) -> bool {
            return match_attr_cmp_with_var(pred, lam_var, out_attr, out_op, out_rhs);
        };

        if (e->elems.size() == 5 && e->elems[2]->kind == SExprKind::String) {
            attr_name = e->elems[2]->text;
            op_str = e->elems[3]->text;
            rhs_expr = e->elems[4];
            fast_path = true;
        } else if (e->elems.size() == 3 && e->elems[2]->kind == SExprKind::List &&
                   e->elems[2]->elems.size() >= 3 && e->elems[2]->elems[0]->text == "lambda") {
            const auto& lam = e->elems[2];
            if (lam->elems[1]->kind == SExprKind::List && !lam->elems[1]->elems.empty()) {
                lam_var = lam->elems[1]->elems[0]->text;
            }
            lam_body = lam->elems[2];

            if (match_attr_cmp(lam_body, attr_name, op_str, rhs_expr)) {
                fast_path = true;
            } else if (has_opt(kOPT_CONJUNCTIVE_SPLIT) && !(src_materialized && src_f.known_empty) &&
                       lam_body && lam_body->kind == SExprKind::List && lam_body->elems.size() >= 3 &&
                       lam_body->elems[0]->kind == SExprKind::Symbol && lam_body->elems[0]->text == "and") {
                std::vector<SExprPtr> conjuncts;
                flatten_and_conjuncts(lam_body, conjuncts);
                if (conjuncts.size() >= 2u) {
                    struct SimpleCmp {
                        bool valid = false;
                        std::string attr;
                        std::string op_str;
                        DecimalCmpOp cmp_op = DecimalCmpOp::EQ;
                        SExprPtr rhs_expr;
                        SExprPtr orig_expr;
                        double sort_sel = kINDEX_SCAN_MAX_SELECTIVITY;
                    };
                    struct IndexPlan {
                        bool is_between = false;
                        std::string attr;
                        AttrInfo ai{};
                        bool is_cc = false;
                        SExprPtr lo_expr;
                        SExprPtr hi_expr;
                        SExprPtr orig_i;
                        SExprPtr orig_j;
                        std::string op_str;
                        DecimalCmpOp cmp_op = DecimalCmpOp::EQ;
                        SExprPtr rhs_expr;
                        SExprPtr orig_expr;
                        double sort_sel = kINDEX_SCAN_MAX_SELECTIVITY;
                    };

                    const size_t m = conjuncts.size();
                    std::vector<SimpleCmp> simple(m);
                    bool has_any_simple = false;
                    for (size_t i = 0; i < m; ++i) {
                        std::string a, op_s;
                        SExprPtr r;
                        if (match_attr_cmp(conjuncts[i], a, op_s, r)) {
                            DecimalCmpOp cop = DecimalCmpOp::EQ;
                            if (parse_cmp_op(op_s, cop)) {
                                simple[i].valid = true;
                                simple[i].attr = std::move(a);
                                simple[i].op_str = std::move(op_s);
                                simple[i].cmp_op = cop;
                                simple[i].rhs_expr = std::move(r);
                                simple[i].orig_expr = conjuncts[i];
                                has_any_simple = true;
                            }
                        }
                    }

                    if (has_any_simple) {
                        std::vector<uint8_t> consumed(m, 0u);
                        std::vector<IndexPlan> index_plans;

                        // Step A — Identify indexed plans (only when is_domain_all and kOPT_INDEX_PUSHDOWN)
                        if (is_domain_all && has_opt(kOPT_INDEX_PUSHDOWN)) {
                            // A1: Pair indexed BETWEEN ranges
                            for (size_t i = 0; i < m; ++i) {
                                if (consumed[i] || !simple[i].valid ||
                                    (simple[i].rhs_expr && simple[i].rhs_expr->kind == SExprKind::Null)) continue;
                                AttrInfo ai = resolve_node_attr(dom_id, simple[i].attr);
                                if (!is_numeric_attr(ai) || !has_range_index(dom_id, ai.attr_id)) continue;
                                if (simple[i].cmp_op == DecimalCmpOp::GE) {
                                    for (size_t j = i + 1u; j < m; ++j) {
                                        if (!consumed[j] && simple[j].valid &&
                                            !(simple[j].rhs_expr && simple[j].rhs_expr->kind == SExprKind::Null) &&
                                            simple[j].attr == simple[i].attr &&
                                            (simple[j].cmp_op == DecimalCmpOp::LE ||
                                             simple[j].cmp_op == DecimalCmpOp::LT)) {
                                            const bool is_cc = (simple[j].cmp_op == DecimalCmpOp::LE);
                                            double sort_sel = kINDEX_SCAN_MAX_SELECTIVITY;
                                            if (has_opt(kOPT_COST_BASED_PLANNING)) {
                                                double lo_num = 0.0, hi_num = 0.0;
                                                if (extract_const_numeric(simple[i].rhs_expr, lo_num) &&
                                                    extract_const_numeric(simple[j].rhs_expr, hi_num)) {
                                                    if (auto st = load_attr_stats(dom_id, ai.attr_id)) {
                                                        double sel = 0.0;
                                                        if (estimate_between_selectivity(*st, lo_num, hi_num, is_cc, sel)) {
                                                            if (sel > kINDEX_SCAN_MAX_SELECTIVITY) {
                                                                continue;
                                                            }
                                                            sort_sel = sel;
                                                        }
                                                    }
                                                }
                                            }
                                            consumed[i] = 1u;
                                            consumed[j] = 1u;
                                            IndexPlan plan{};
                                            plan.is_between = true;
                                            plan.attr = simple[i].attr;
                                            plan.ai = ai;
                                            plan.is_cc = is_cc;
                                            plan.lo_expr = simple[i].rhs_expr;
                                            plan.hi_expr = simple[j].rhs_expr;
                                            plan.orig_i = simple[i].orig_expr;
                                            plan.orig_j = simple[j].orig_expr;
                                            plan.sort_sel = sort_sel;
                                            index_plans.push_back(std::move(plan));
                                            break;
                                        }
                                    }
                                } else if (simple[i].cmp_op == DecimalCmpOp::LE ||
                                           simple[i].cmp_op == DecimalCmpOp::LT) {
                                    for (size_t j = i + 1u; j < m; ++j) {
                                        if (!consumed[j] && simple[j].valid &&
                                            !(simple[j].rhs_expr && simple[j].rhs_expr->kind == SExprKind::Null) &&
                                            simple[j].attr == simple[i].attr &&
                                            simple[j].cmp_op == DecimalCmpOp::GE) {
                                            const bool is_cc = (simple[i].cmp_op == DecimalCmpOp::LE);
                                            double sort_sel = kINDEX_SCAN_MAX_SELECTIVITY;
                                            if (has_opt(kOPT_COST_BASED_PLANNING)) {
                                                double lo_num = 0.0, hi_num = 0.0;
                                                if (extract_const_numeric(simple[j].rhs_expr, lo_num) &&
                                                    extract_const_numeric(simple[i].rhs_expr, hi_num)) {
                                                    if (auto st = load_attr_stats(dom_id, ai.attr_id)) {
                                                        double sel = 0.0;
                                                        if (estimate_between_selectivity(*st, lo_num, hi_num, is_cc, sel)) {
                                                            if (sel > kINDEX_SCAN_MAX_SELECTIVITY) {
                                                                continue;
                                                            }
                                                            sort_sel = sel;
                                                        }
                                                    }
                                                }
                                            }
                                            consumed[i] = 1u;
                                            consumed[j] = 1u;
                                            IndexPlan plan{};
                                            plan.is_between = true;
                                            plan.attr = simple[i].attr;
                                            plan.ai = ai;
                                            plan.is_cc = is_cc;
                                            plan.lo_expr = simple[j].rhs_expr;
                                            plan.hi_expr = simple[i].rhs_expr;
                                            plan.orig_i = simple[i].orig_expr;
                                            plan.orig_j = simple[j].orig_expr;
                                            plan.sort_sel = sort_sel;
                                            index_plans.push_back(std::move(plan));
                                            break;
                                        }
                                    }
                                }
                            }

                            // A2: Single indexed predicates
                            for (size_t i = 0; i < m; ++i) {
                                if (consumed[i] || !simple[i].valid || simple[i].cmp_op == DecimalCmpOp::NE ||
                                    (simple[i].rhs_expr && simple[i].rhs_expr->kind == SExprKind::Null)) continue;
                                AttrInfo ai = resolve_node_attr(dom_id, simple[i].attr);
                                if (is_numeric_attr(ai) && has_range_index(dom_id, ai.attr_id)) {
                                    double sort_sel = kINDEX_SCAN_MAX_SELECTIVITY;
                                    if (has_opt(kOPT_COST_BASED_PLANNING)) {
                                        double rhs_num = 0.0;
                                        if (extract_const_numeric(simple[i].rhs_expr, rhs_num)) {
                                            if (auto st = load_attr_stats(dom_id, ai.attr_id)) {
                                                double sel = 0.0;
                                                if (estimate_scalar_selectivity(*st, simple[i].cmp_op, rhs_num, sel)) {
                                                    if (sel > kINDEX_SCAN_MAX_SELECTIVITY) {
                                                        continue;
                                                    }
                                                    sort_sel = sel;
                                                }
                                            }
                                        }
                                    }
                                    consumed[i] = 1u;
                                    IndexPlan plan{};
                                    plan.is_between = false;
                                    plan.attr = simple[i].attr;
                                    plan.ai = ai;
                                    plan.op_str = simple[i].op_str;
                                    plan.cmp_op = simple[i].cmp_op;
                                    plan.rhs_expr = simple[i].rhs_expr;
                                    plan.orig_expr = simple[i].orig_expr;
                                    plan.sort_sel = sort_sel;
                                    index_plans.push_back(std::move(plan));
                                }
                            }
                        }

                        // Step B — Collect residual conjuncts in original left-to-right order
                        std::vector<SimpleCmp> residual_simple;
                        std::vector<SExprPtr> residual_general;
                        for (size_t i = 0; i < m; ++i) {
                            if (consumed[i]) continue;
                            if (simple[i].valid) {
                                SimpleCmp sc = simple[i];
                                sc.sort_sel = kINDEX_SCAN_MAX_SELECTIVITY;
                                residual_simple.push_back(std::move(sc));
                            } else {
                                residual_general.push_back(conjuncts[i]);
                            }
                        }

                        if (has_opt(kOPT_COST_BASED_PLANNING)) {
                            std::stable_sort(
                                index_plans.begin(), index_plans.end(),
                                [](const IndexPlan& a, const IndexPlan& b) {
                                    return a.sort_sel < b.sort_sel;
                                });
                        }

                        // Step C — Emit frontiers & intersect
                        const uint32_t base_pin_f = pinned_f_mask;
                        bool has_cur_f = false;
                        TypedVal cur_f{};

                        auto validate_conjunctive_tail = [&](size_t start_plan_idx, size_t start_res_simple_idx, bool check_general) {
                            DryRunRollback rb(*this);
                            PinGuard val_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                            std::string prev_var = node_filter_var;
                            uint16_t prev_dom = node_filter_dom;
                            try {
                                std::vector<SExprPtr> extra_gen;
                                for (size_t pi = start_plan_idx; pi < index_plans.size(); ++pi) {
                                    const auto& p = index_plans[pi];
                                    if (p.is_between) {
                                        TypedVal lo_v = eval_expr(p.lo_expr);
                                        TypedVal hi_v = eval_expr(p.hi_expr);
                                        if (is_vec_bank(lo_v.bank) || is_vec_bank(hi_v.bank) ||
                                            lo_v.is_null_lit || hi_v.is_null_lit) {
                                            extra_gen.push_back(p.orig_i);
                                            extra_gen.push_back(p.orig_j);
                                        } else {
                                            (void)emit_index_scan_range_vals(
                                                dom_id, p.ai, p.attr,
                                                p.is_cc ? "between" : "between-co",
                                                p.is_cc, lo_v, hi_v);
                                        }
                                    } else {
                                        TypedVal rv = eval_expr(p.rhs_expr);
                                        if (is_vec_bank(rv.bank)) {
                                            extra_gen.push_back(p.orig_expr);
                                        } else {
                                            TypedVal dummy_f = TypedVal::empty_frontier(0, dom_id);
                                            auto dummy_fn = [&]() -> TypedVal& { return dummy_f; };
                                            double rn = 0.0;
                                            bool hrn = extract_const_numeric(p.rhs_expr, rn);
                                            (void)emit_simple_node_filter_val(
                                                dom_id, dummy_fn, p.ai, p.attr, p.op_str, p.cmp_op, rv,
                                                /*allow_index_pushdown=*/false, hrn, rn);
                                        }
                                    }
                                }
                                for (size_t rsi = start_res_simple_idx; rsi < residual_simple.size(); ++rsi) {
                                    const auto& sc = residual_simple[rsi];
                                    AttrInfo ai = resolve_node_attr(dom_id, sc.attr);
                                    TypedVal rv = eval_expr(sc.rhs_expr);
                                    TypedVal dummy_f = TypedVal::empty_frontier(0, dom_id);
                                    auto dummy_fn = [&]() -> TypedVal& { return dummy_f; };
                                    double rn = 0.0;
                                    bool hrn = extract_const_numeric(sc.rhs_expr, rn);
                                    (void)emit_simple_node_filter_val(
                                        dom_id, dummy_fn, ai, sc.attr, sc.op_str, sc.cmp_op, rv,
                                        /*allow_index_pushdown=*/false, hrn, rn);
                                }
                                if (check_general) {
                                    node_filter_var = lam_var;
                                    node_filter_dom = dom_id;
                                    auto check_gen_expr = [&](const SExprPtr& ge) {
                                        TypedVal pv = eval_expr(ge);
                                        if (!pv.is_null_lit && pv.bank != ValBank::ScalarBool && pv.bank != ValBank::VecBool) {
                                            throw std::runtime_error(
                                                std::string("TYPE_MISMATCH: node-filter predicate must evaluate to BOOL vector, got ") +
                                                val_bank_name(pv.bank));
                                        }
                                    };
                                    for (const auto& ge : extra_gen) check_gen_expr(ge);
                                    for (const auto& ge : residual_general) check_gen_expr(ge);
                                    node_filter_var = prev_var;
                                    node_filter_dom = prev_dom;
                                }
                            } catch (...) {
                                node_filter_var = prev_var;
                                node_filter_dom = prev_dom;
                                throw;
                            }
                        };

                        // C1: Emit index_plans
                        for (size_t pi = 0; pi < index_plans.size(); ++pi) {
                            const auto& plan = index_plans[pi];
                            PinGuard step_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                            if (has_cur_f) {
                                pin_f(cur_f);
                            }
                            TypedVal next_f{};
                            if (plan.is_between) {
                                TypedVal lo_val = eval_expr(plan.lo_expr);
                                pin_val(lo_val);
                                TypedVal hi_val = eval_expr(plan.hi_expr);
                                if (is_vec_bank(lo_val.bank) || is_vec_bank(hi_val.bank) ||
                                    lo_val.is_null_lit || hi_val.is_null_lit) {
                                    residual_general.push_back(plan.orig_i);
                                    residual_general.push_back(plan.orig_j);
                                    continue;
                                }
                                pin_val(hi_val);
                                next_f = emit_index_scan_range_vals(
                                    dom_id, plan.ai, plan.attr,
                                    plan.is_cc ? "between" : "between-co",
                                    plan.is_cc, lo_val, hi_val);
                            } else {
                                TypedVal rhs_val = eval_expr(plan.rhs_expr);
                                if (is_vec_bank(rhs_val.bank)) {
                                    residual_general.push_back(plan.orig_expr);
                                    continue;
                                }
                                if (rhs_val.is_null_lit) {
                                    SimpleCmp sc{};
                                    sc.valid = true;
                                    sc.attr = plan.attr;
                                    sc.op_str = plan.op_str;
                                    sc.cmp_op = plan.cmp_op;
                                    sc.rhs_expr = plan.rhs_expr;
                                    sc.orig_expr = plan.orig_expr;
                                    residual_simple.push_back(std::move(sc));
                                    continue;
                                }
                                bool always_true_non_null = false;
                                next_f = emit_single_index_scan_val(
                                    dom_id, plan.ai, plan.attr, plan.op_str, plan.cmp_op,
                                    rhs_val, always_true_non_null);
                                if (always_true_non_null) {
                                    continue;
                                }
                            }
                            if (next_f.known_empty) {
                                validate_conjunctive_tail(pi + 1u, 0u, true);
                                pinned_f_mask = base_pin_f;
                                return next_f;
                            }
                            if (!has_cur_f) {
                                cur_f = next_f;
                                has_cur_f = true;
                            } else {
                                pin_f(next_f);
                                uint8_t merged_f = alloc_f();
                                b.emit(Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT, 0,
                                       merged_f, cur_f.reg, next_f.reg, 0, 0);
                                pinned_f_mask = base_pin_f;
                                cur_f = TypedVal::frontier(merged_f, dom_id);
                            }
                        }

                        // C2: Materialize source frontier if no index plan produced cur_f
                        if (!has_cur_f) {
                            cur_f = ensure_src_f();
                            has_cur_f = true;
                        }

                        // C3: Emit residual_simple sequentially via OP_NODE_FILTER
                        if (has_opt(kOPT_COST_BASED_PLANNING) && residual_simple.size() > 1u && !cur_f.known_empty) {
                            for (auto& sc : residual_simple) {
                                double rhs_num = 0.0;
                                if (extract_const_numeric(sc.rhs_expr, rhs_num)) {
                                    AttrInfo ai = resolve_node_attr(dom_id, sc.attr);
                                    if (auto st = load_attr_stats(dom_id, ai.attr_id)) {
                                        double sel = 0.0;
                                        if (estimate_scalar_selectivity(*st, sc.cmp_op, rhs_num, sel)) {
                                            sc.sort_sel = sel;
                                        }
                                    }
                                }
                            }
                            std::stable_sort(
                                residual_simple.begin(), residual_simple.end(),
                                [](const SimpleCmp& a, const SimpleCmp& b) {
                                    return a.sort_sel < b.sort_sel;
                                });
                        }
                        for (size_t rsi = 0; rsi < residual_simple.size(); ++rsi) {
                            const auto& sc = residual_simple[rsi];
                            if (cur_f.known_empty) {
                                validate_conjunctive_tail(index_plans.size(), rsi, true);
                                return cur_f;
                            }
                            PinGuard step_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                            pin_f(cur_f);
                            auto get_cur_f = [&]() -> TypedVal& { return cur_f; };
                            cur_f = emit_simple_node_filter(
                                dom_id, get_cur_f, false,
                                sc.attr, sc.op_str, sc.cmp_op, sc.rhs_expr,
                                /*allow_index_pushdown=*/false);
                        }

                        // C4: Emit residual_general if non-empty
                        if (!residual_general.empty()) {
                            if (cur_f.known_empty) {
                                validate_conjunctive_tail(index_plans.size(), residual_simple.size(), true);
                                return cur_f;
                            }
                            SExprPtr rem_expr;
                            if (residual_general.size() == 1u) {
                                rem_expr = residual_general[0];
                            } else {
                                rem_expr = std::make_shared<SExpr>();
                                rem_expr->kind = SExprKind::List;
                                auto and_sym = std::make_shared<SExpr>();
                                and_sym->kind = SExprKind::Symbol;
                                and_sym->text = "and";
                                rem_expr->elems.push_back(std::move(and_sym));
                                for (const auto& rg : residual_general) {
                                    rem_expr->elems.push_back(rg);
                                }
                            }
                            PinGuard gen_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                            pin_f(cur_f);
                            std::string prev_var = node_filter_var;
                            uint16_t prev_dom = node_filter_dom;
                            node_filter_var = lam_var;
                            node_filter_dom = dom_id;
                            TypedVal pred_vec{};
                            try {
                                pred_vec = eval_expr(rem_expr);
                            } catch (...) {
                                node_filter_var = prev_var;
                                node_filter_dom = prev_dom;
                                throw;
                            }
                            node_filter_var = prev_var;
                            node_filter_dom = prev_dom;
                            if (pred_vec.is_null_lit) {
                                uint8_t dst_f = alloc_f();
                                b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                                return TypedVal::empty_frontier(dst_f, dom_id);
                            }
                            if (pred_vec.bank == ValBank::ScalarBool) {
                                if (pred_vec.is_const) {
                                    if (pred_vec.const_val == 0LL) {
                                        uint8_t dst_f = alloc_f();
                                        b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                                        return TypedVal::empty_frontier(dst_f, dom_id);
                                    }
                                    return cur_f;
                                }
                                uint8_t v_pred = alloc_v();
                                b.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_BOOL_3VL, FLAG_SCALAR_RHS,
                                           v_pred, 0, pred_vec.reg, 0, dom_id, 0);
                                pred_vec = TypedVal::vec(ValBank::VecBool, v_pred, dom_id);
                            }
                            if (pred_vec.bank != ValBank::VecBool) {
                                throw std::runtime_error(
                                    std::string("TYPE_MISMATCH: node-filter predicate must evaluate to BOOL vector, got ") +
                                    val_bank_name(pred_vec.bank));
                            }
                            uint8_t f_pred = alloc_pinned_f();
                            b.emit_u16(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_B2F, 0,
                                       f_pred, pred_vec.reg, 0, 0, dom_id, 0);
                            uint8_t dst_f = alloc_f();
                            b.emit(Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT, 0,
                                   dst_f, cur_f.reg, f_pred, 0, 0);
                            return TypedVal::frontier(dst_f, dom_id);
                        }

                        return cur_f;
                    }
                }
            }
        } else {
            throw std::runtime_error("PARSE_ERROR: malformed node-filter");
        }

        if (!fast_path) {
            TypedVal& sf = ensure_src_f();
            if (sf.known_empty) {
                DryRunRollback rb(*this);
                std::string prev_var = node_filter_var;
                uint16_t prev_dom = node_filter_dom;
                node_filter_var = lam_var;
                node_filter_dom = dom_id;
                try {
                    TypedVal pred_vec = eval_expr(lam_body);
                    if (!pred_vec.is_null_lit && pred_vec.bank != ValBank::ScalarBool && pred_vec.bank != ValBank::VecBool) {
                        throw std::runtime_error(
                            std::string("TYPE_MISMATCH: node-filter predicate must evaluate to BOOL vector, got ") +
                            val_bank_name(pred_vec.bank));
                    }
                } catch (...) {
                    node_filter_var = prev_var;
                    node_filter_dom = prev_dom;
                    throw;
                }
                node_filter_var = prev_var;
                node_filter_dom = prev_dom;
                return sf;
            }
            std::string prev_var = node_filter_var;
            uint16_t prev_dom = node_filter_dom;
            node_filter_var = lam_var;
            node_filter_dom = dom_id;
            TypedVal pred_vec{};
            try {
                pred_vec = eval_expr(lam_body);
            } catch (...) {
                node_filter_var = prev_var;
                node_filter_dom = prev_dom;
                throw;
            }
            node_filter_var = prev_var;
            node_filter_dom = prev_dom;
            if (pred_vec.is_null_lit) {
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                return TypedVal::empty_frontier(dst_f, dom_id);
            }
            if (pred_vec.bank == ValBank::ScalarBool) {
                if (pred_vec.is_const) {
                    if (pred_vec.const_val == 0LL) {
                        uint8_t dst_f = alloc_f();
                        b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst_f, 0, 0, 0, 0, dom_id);
                        return TypedVal::empty_frontier(dst_f, dom_id);
                    }
                    return sf;
                }
                uint8_t v_pred = alloc_v();
                b.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_BOOL_3VL, FLAG_SCALAR_RHS,
                           v_pred, 0, pred_vec.reg, 0, dom_id, 0);
                pred_vec = TypedVal::vec(ValBank::VecBool, v_pred, dom_id);
            }
            if (pred_vec.bank != ValBank::VecBool) {
                throw std::runtime_error(std::string("TYPE_MISMATCH: node-filter predicate must evaluate to BOOL vector, got ") +
                                         val_bank_name(pred_vec.bank));
            }
            uint8_t f_pred = alloc_pinned_f();
            b.emit_u16(Opcode::OP_SET_CONVERT, subop::kSET_CONVERT_B2F, 0, f_pred, pred_vec.reg, 0, 0, dom_id, 0);
            uint8_t dst_f = alloc_f();
            b.emit(Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT, 0, dst_f, sf.reg, f_pred, 0, 0);
            return TypedVal::frontier(dst_f, dom_id);
        }

        DecimalCmpOp cmp_op = DecimalCmpOp::EQ;
        if (!parse_cmp_op(op_str, cmp_op)) {
            throw std::runtime_error("PARSE_ERROR: unsupported node-filter op '" + op_str + "'");
        }
        return emit_simple_node_filter(
            dom_id, ensure_src_f, src_materialized && src_f.known_empty,
            attr_name, op_str, cmp_op, rhs_expr,
            /*allow_index_pushdown=*/(has_opt(kOPT_INDEX_PUSHDOWN) && is_domain_all));
    }

    TypedVal eval_edge_stream(const SExprPtr& e) {
        if (morsel) {
            throw std::runtime_error("PARSE_ERROR: nested edge-stream is not allowed inside edge-stream morsels");
        }
        if (e->elems.size() < 5) throw std::runtime_error("PARSE_ERROR: malformed edge-stream");
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        const std::string& dir = e->elems[1]->text;
        if (dir != ":fwd" && dir != ":rev") {
            throw std::runtime_error("PARSE_ERROR: edge-stream expects :fwd or :rev");
        }
        const std::string& rel_name = e->elems[2]->text;
        RelInfo rel = resolve_rel(rel_name);
        validate_rel_topology(rel, dir);
        TypedVal src_f = eval_expr(e->elems[3]);
        if (src_f.bank != ValBank::Frontier) {
            throw std::runtime_error("TYPE_MISMATCH: edge-stream expects frontier");
        }
        if (src_f.reg >= 8u) {
            throw std::runtime_error("REGISTER_EXHAUSTION: edge-stream source frontier must be in F0..F7");
        }
        pin_f(src_f);
        uint16_t expected_src = (dir == ":rev") ? rel.tgt_dom : rel.src_dom;
        if (src_f.dom_id != expected_src) {
            throw std::runtime_error("DOMAIN_MISMATCH: edge-stream source frontier domain mismatch on '" + rel_name + "'");
        }
        const auto& lam = e->elems[4];
        if (lam->kind != SExprKind::List || lam->elems.size() < 3 || lam->elems[0]->text != "lambda") {
            throw std::runtime_error("PARSE_ERROR: edge-stream expects (lambda (src tgt edge) ...)");
        }
        const auto& params = lam->elems[1]->elems;
        if (params.size() != 3) {
            throw std::runtime_error("PARSE_ERROR: edge-stream lambda requires 3 params (src tgt edge)");
        }
        std::string src_var = params[0]->text;
        std::string tgt_var = params[1]->text;
        std::string edge_var = params[2]->text;

        uint8_t w_sub = (dir == ":rev") ? subop::kWALK_MORSEL_REV : subop::kWALK_MORSEL_FWD;

        // Materialize ONLY lazy vec params referenced inside the morsel body into V0..V7 BEFORE
        // computing outer_live_high_v and entering MorselScope.
        materialize_lazy_vec_params(lam, /*for_morsel=*/true);
        // OP_WALK_MORSEL clears morsel-private F8..F15 and V8..V15 at morsel exit, so spill/reload live outer high regs.
        const uint32_t outer_live_high_f = live_f_mask() & 0xFF00u;
        const uint32_t outer_live_high_v = live_v_mask() & 0xFF00u;

        // Buffer morsel body words separately so any scalar OP_LOAD_CONST inside the body
        // is hoisted cleanly BEFORE OP_WALK_MORSEL (OP_LOAD_CONST is MorselRole::Forbidden).
        VmProgramBuilder outer_b = std::move(b);
        b = VmProgramBuilder();

        // Outer F8..F15 and V8..V15 are spilled around OP_WALK_MORSEL..OP_MORSEL_END, so clear
        // their pin bits and mark outer high-reg env bindings as spilled while lowering the morsel
        // body so morsel-private F9..F15 and V12..V15 are available without spurious exhaustion.
        auto saved_morsel_env = env;
        pinned_f_mask &= 0x00FFu;
        pinned_v_mask &= 0x00FFu;
        for (auto& kv : env) {
            if (!kv.second.is_spilled && !kv.second.is_lazy_param &&
                ((is_any_frontier_bank(kv.second.bank) && kv.second.reg >= 8u) ||
                 (is_vec_bank(kv.second.bank) && kv.second.reg >= 8u))) {
                kv.second.is_spilled = true;
                kv.second.reg = 0xFFu;
            }
        }

        auto prev_morsel = std::move(morsel);
        morsel = std::make_unique<MorselScope>();
        morsel->rel = rel;
        morsel->src_var = src_var;
        morsel->tgt_var = tgt_var;
        morsel->edge_var = edge_var;
        morsel->hoisted_b = &outer_b;

        TypedVal result = src_f;
        uint16_t morsel_mutated_f = 0u;
        try {
            for (size_t i = 2; i < lam->elems.size(); ++i) {
                const auto& stmt = lam->elems[i];
                if (stmt->kind != SExprKind::List || stmt->elems.empty()) {
                    throw std::runtime_error("PARSE_ERROR: malformed edge-stream statement");
                }
                const std::string& sh = stmt->elems[0]->text;
                if (sh == "where") {
                    if (stmt->elems.size() != 2) {
                        throw std::runtime_error("PARSE_ERROR: (where pred-expr) expects 1 predicate");
                    }
                    TypedVal pred = eval_expr(stmt->elems[1]);
                    if (pred.bank != ValBank::VecBool) {
                        throw std::runtime_error("TYPE_MISMATCH: where requires bool vector predicate");
                    }
                    if (pred.reg < 8u) {
                        throw std::runtime_error("TYPE_MISMATCH: where requires a morsel-indexed bool predicate (use attr, edge-attr, or vec-at)");
                    }
                    // Convert V-bank bool vector into dynamically allocated morsel mask frontier (F9..F15)
                    if (morsel->pred_reg < 0) {
                        uint8_t pred_f = alloc_pinned_f();
                        b.emit(Opcode::OP_SET_CONVERT, 2u, 0, pred_f, pred.reg, 0, 0, 0);
                        morsel->pred_reg = static_cast<int>(pred_f);
                    } else {
                        uint8_t tmp_f = alloc_f();
                        b.emit(Opcode::OP_SET_CONVERT, 2u, 0, tmp_f, pred.reg, 0, 0, 0);
                        b.emit(Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT, 0,
                               static_cast<uint8_t>(morsel->pred_reg),
                               static_cast<uint8_t>(morsel->pred_reg), tmp_f, 0, 0);
                    }
                } else if (sh == "scatter-add") {
                    if (stmt->elems.size() != 4 || stmt->elems[2]->kind != SExprKind::Symbol) {
                        throw std::runtime_error("PARSE_ERROR: (scatter-add acc-vec cursor val-expr)");
                    }
                    PinGuard stmt_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                    TypedVal out_vec = eval_expr(stmt->elems[1]);
                    if (!is_vec_bank(out_vec.bank)) {
                        throw std::runtime_error("TYPE_MISMATCH: scatter-add accumulator must be a vector");
                    }
                    if (out_vec.reg >= 8u) {
                        throw std::runtime_error("REGISTER_EXHAUSTION: scatter-add accumulator must be in V0..V7");
                    }
                    pin_val(out_vec);
                    const std::string& idx_sym = stmt->elems[2]->text;
                    int idx_reg = (idx_sym == tgt_var) ? 9 : ((idx_sym == src_var) ? 8 : -1);
                    if (idx_reg < 0) {
                        throw std::runtime_error("PARSE_ERROR: scatter-add target must be src or tgt cursor");
                    }
                    // OP_WALK_MORSEL always places rel.src_dom in V8 and rel.tgt_dom in V9 regardless of :fwd/:rev
                    uint16_t sc_cursor_dom = (idx_reg == 9) ? rel.tgt_dom : rel.src_dom;
                    if (out_vec.dom_id != 0xFFFFu && out_vec.dom_id != sc_cursor_dom) {
                        throw std::runtime_error("DOMAIN_MISMATCH: scatter-add accumulator domain does not match cursor domain");
                    }
                    TypedVal val_expr = eval_expr(stmt->elems[3]);
                    if (is_vec_bank(val_expr.bank) && val_expr.reg < 8u) {
                        throw std::runtime_error("TYPE_MISMATCH: scatter-add requires a scalar or morsel-indexed vector value (use attr, edge-attr, or vec-at)");
                    }
                    pin_val(val_expr);
                    uint8_t flags = FLAG_ACCUM | ((morsel->pred_reg >= 0) ? FLAG_MASKED_S3 : 0u);
                    uint8_t pred_r = (morsel->pred_reg >= 0) ? static_cast<uint8_t>(morsel->pred_reg) : 0u;
                    if (is_decimal_bank(out_vec.bank) || is_decimal_bank(val_expr.bank)) {
                        TypedVal dec_val = ensure_decimal(val_expr, "scatter-add");
                        if (!is_decimal_bank(out_vec.bank)) {
                            throw std::runtime_error("TYPE_MISMATCH: scatter-add decimal value into non-decimal accumulator");
                        }
                        if (is_scalar_bank(dec_val.bank)) {
                            if (dec_val.scale < out_vec.scale) {
                                dec_val = rescale_decimal_up(dec_val, out_vec.scale);
                            } else if (dec_val.scale > out_vec.scale) {
                                uint8_t r_round = alloc_r();
                                if (morsel && morsel->hoisted_b) {
                                    morsel->hoisted_b->emit_u16(
                                        Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_ROUND_SCALE, 0,
                                        r_round, dec_val.reg, 0, 0,
                                        static_cast<uint16_t>(dec_val.scale - out_vec.scale), 0u);
                                    morsel->hoisted_r_mask |= (1u << r_round);
                                } else {
                                    b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_ROUND_SCALE, 0,
                                               r_round, dec_val.reg, 0, 0,
                                               static_cast<uint16_t>(dec_val.scale - out_vec.scale), 0u);
                                }
                                dec_val = TypedVal::decimal(r_round, out_vec.precision, out_vec.scale);
                            }
                            flags |= FLAG_SCALAR_RHS;
                        } else {
                            if (dec_val.scale < out_vec.scale) {
                                dec_val = rescale_decimal_up(dec_val, out_vec.scale);
                            } else if (dec_val.scale > out_vec.scale) {
                                uint8_t v_round = alloc_v();
                                b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_ROUND_SCALE, 0,
                                           v_round, dec_val.reg, 0, 0,
                                           static_cast<uint16_t>(dec_val.scale - out_vec.scale), 0u);
                                dec_val = TypedVal::vec_decimal(v_round, out_vec.dom_id, out_vec.precision, out_vec.scale);
                            }
                        }
                        b.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD_CHK,
                                   flags, out_vec.reg, static_cast<uint8_t>(idx_reg), dec_val.reg, pred_r,
                                   out_vec.dom_id, 0);
                    } else {
                        if (out_vec.bank != ValBank::VecF64) {
                            throw std::runtime_error("TYPE_MISMATCH: scatter-add accumulator must be f64 or decimal vector, got " +
                                                     std::string(val_bank_name(out_vec.bank)));
                        }
                        if (!is_float_bank(val_expr.bank)) {
                            throw std::runtime_error("TYPE_MISMATCH: scatter-add into f64 accumulator requires f64 value, got " +
                                                     std::string(val_bank_name(val_expr.bank)) + "; use (cast ...)");
                        }
                        if (is_scalar_bank(val_expr.bank)) {
                            flags |= FLAG_SCALAR_RHS;
                        }
                        b.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD,
                                   flags, out_vec.reg, static_cast<uint8_t>(idx_reg), val_expr.reg, pred_r,
                                   out_vec.dom_id, 0);
                    }
                    result = out_vec;
                } else if (sh == "yield-frontier") {
                    if (stmt->elems.size() != 3 || stmt->elems[2]->kind != SExprKind::Symbol) {
                        throw std::runtime_error("PARSE_ERROR: (yield-frontier out-f cursor)");
                    }
                    TypedVal out_f = eval_expr(stmt->elems[1]);
                    if (out_f.bank != ValBank::Frontier) {
                        throw std::runtime_error("TYPE_MISMATCH: yield-frontier expects frontier");
                    }
                    if (out_f.reg >= 8u) {
                        throw std::runtime_error("REGISTER_EXHAUSTION: yield-frontier output register must be in F0..F7");
                    }
                    if (out_f.reg == src_f.reg) {
                        throw std::runtime_error("PARSE_ERROR: yield-frontier output frontier cannot alias edge-stream source frontier");
                    }
                    pin_val(out_f);
                    mutated_f_mask |= static_cast<uint16_t>(1u << out_f.reg);
                    morsel_mutated_f |= static_cast<uint16_t>(1u << out_f.reg);
                    for (auto& kv : env) {
                        if (!kv.second.is_spilled && is_any_frontier_bank(kv.second.bank) && kv.second.reg == out_f.reg) {
                            kv.second.known_empty = false;
                        }
                    }
                    const std::string& idx_sym = stmt->elems[2]->text;
                    int idx_reg_i = (idx_sym == tgt_var) ? 9 : ((idx_sym == src_var) ? 8 : -1);
                    if (idx_reg_i < 0) {
                        throw std::runtime_error("PARSE_ERROR: yield-frontier cursor must be src or tgt cursor");
                    }
                    // OP_WALK_MORSEL always places rel.src_dom in V8 and rel.tgt_dom in V9 regardless of :fwd/:rev
                    uint16_t cursor_dom = (idx_reg_i == 9) ? rel.tgt_dom : rel.src_dom;
                    if (out_f.dom_id != cursor_dom) {
                        throw std::runtime_error("DOMAIN_MISMATCH: yield-frontier output domain does not match cursor domain");
                    }
                    uint8_t flags = FLAG_ACCUM | ((morsel->pred_reg >= 0) ? FLAG_MASKED_S3 : 0u);
                    uint8_t pred_r = (morsel->pred_reg >= 0) ? static_cast<uint8_t>(morsel->pred_reg) : 0u;
                    b.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER,
                               flags, out_f.reg, static_cast<uint8_t>(idx_reg_i), 0, pred_r, out_f.dom_id, 0);
                    result = TypedVal::frontier(out_f.reg, out_f.dom_id);
                } else {
                    result = eval_expr(stmt);
                }
            }
            if ((is_vec_bank(result.bank) || is_any_frontier_bank(result.bank)) && result.reg >= 8u) {
                throw std::runtime_error(
                    "PARSE_ERROR: edge-stream body must end with a commit statement (scatter-add or yield-frontier) or outer value; cannot return morsel-private register");
            }
        } catch (...) {
            env = std::move(saved_morsel_env);
            b = std::move(outer_b);
            morsel = std::move(prev_morsel);
            throw;
        }
        env = std::move(saved_morsel_env);
        if (morsel_mutated_f != 0u) {
            for (auto& kv : env) {
                if (!kv.second.is_spilled && is_any_frontier_bank(kv.second.bank) &&
                    kv.second.reg < 16u && (morsel_mutated_f & static_cast<uint16_t>(1u << kv.second.reg)) != 0u) {
                    kv.second.known_empty = false;
                }
            }
        }
        std::vector<uint64_t> body_words = b.words();
        b = std::move(outer_b);
        morsel = std::move(prev_morsel);

        if (body_words.size() + 1u > 65535u) {
            throw std::runtime_error("PARSE_ERROR: edge-stream morsel body exceeds maximum 65535 instructions");
        }
        uint16_t body_len = static_cast<uint16_t>(1u + body_words.size());
        int f_spill_slots[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
        int v_spill_slots[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
        for (uint8_t f = 8u; f < 16u; ++f) {
            if ((outer_live_high_f & (1u << f)) != 0u) {
                int sl = alloc_spill_slot();
                if (sl < 0) throw std::runtime_error("REGISTER_EXHAUSTION: morsel F8..F15 spill slots");
                f_spill_slots[f - 8u] = sl;
                b.emit_u16(Opcode::OP_SPILL, 1u, 0, 0, f, 0, 0, static_cast<uint16_t>(sl), 0);
            }
        }
        for (uint8_t v = 8u; v < 16u; ++v) {
            if ((outer_live_high_v & (1u << v)) != 0u) {
                int sl = alloc_spill_slot();
                if (sl < 0) throw std::runtime_error("REGISTER_EXHAUSTION: morsel V8..V15 spill slots");
                v_spill_slots[v - 8u] = sl;
                b.emit_u16(Opcode::OP_SPILL, 2u, 0, 0, v, 0, 0, static_cast<uint16_t>(sl), 0);
            }
        }
        b.emit_u16(Opcode::OP_WALK_MORSEL, w_sub, 0, 0, src_f.reg, 0, 0, rel.rel_id, body_len);
        b.append_words(body_words);
        b.emit_u16(Opcode::OP_MORSEL_END, 0, 0, 0, 0, 0, 0, rel.rel_id, body_len);
        for (uint8_t v = 8u; v < 16u; ++v) {
            if (v_spill_slots[v - 8u] >= 0) {
                b.emit_u16(Opcode::OP_RELOAD, 2u, 0, v, 0, 0, 0, static_cast<uint16_t>(v_spill_slots[v - 8u]), 0);
                free_spill_slot(static_cast<uint8_t>(v_spill_slots[v - 8u]));
            }
        }
        for (uint8_t f = 8u; f < 16u; ++f) {
            if (f_spill_slots[f - 8u] >= 0) {
                b.emit_u16(Opcode::OP_RELOAD, 1u, 0, f, 0, 0, 0, static_cast<uint16_t>(f_spill_slots[f - 8u]), 0);
                free_spill_slot(static_cast<uint8_t>(f_spill_slots[f - 8u]));
            }
        }
        return result;
    }

    bool in_tail_pos = false;

    void free_spill_if_unreferenced(uint8_t slot) noexcept {
        if (slot >= 16u) return;
        for (const auto& kv : env) {
            if (kv.second.is_spilled && kv.second.spill_slot == slot) return;
        }
        free_spill_slot(slot);
    }

    static void record_symbol_last_use(const SExprPtr& node,
                                       size_t step_idx,
                                       std::unordered_map<std::string, size_t>& last_use) {
        if (!node) return;
        if (node->kind == SExprKind::Symbol || node->kind == SExprKind::Param) {
            auto it = last_use.find(node->text);
            if (it == last_use.end() || step_idx > it->second) {
                last_use[node->text] = step_idx;
            }
            return;
        }
        if (node->kind != SExprKind::List || node->elems.empty()) return;
        const auto& h = node->elems[0];
        if (h->kind == SExprKind::Symbol && h->text == "let" &&
            node->elems.size() >= 3 && node->elems[1]->kind == SExprKind::List) {
            std::unordered_map<std::string, bool> shadowed;
            for (const auto& b : node->elems[1]->elems) {
                if (b->kind == SExprKind::List && b->elems.size() == 2) {
                    record_symbol_last_use_filtered(b->elems[1], step_idx, last_use, shadowed);
                    if (b->elems[0]->kind == SExprKind::Symbol) {
                        shadowed[b->elems[0]->text] = true;
                    }
                }
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, shadowed);
            }
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "repeat" &&
            node->elems.size() == 4 && node->elems[2]->kind == SExprKind::List &&
            node->elems[2]->elems.size() == 2) {
            record_symbol_last_use(node->elems[1], step_idx, last_use);
            record_symbol_last_use(node->elems[2]->elems[1], step_idx, last_use);
            std::unordered_map<std::string, bool> shadowed;
            if (node->elems[2]->elems[0]->kind == SExprKind::Symbol) {
                shadowed[node->elems[2]->elems[0]->text] = true;
            }
            record_symbol_last_use_filtered(node->elems[3], step_idx, last_use, shadowed);
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "fixpoint" &&
            node->elems.size() >= 3 && node->elems[1]->kind == SExprKind::List &&
            node->elems[1]->elems.size() == 2) {
            record_symbol_last_use(node->elems[1]->elems[1], step_idx, last_use);
            std::unordered_map<std::string, bool> shadowed;
            if (node->elems[1]->elems[0]->kind == SExprKind::Symbol) {
                shadowed[node->elems[1]->elems[0]->text] = true;
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, shadowed);
            }
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "fixpoint-multi" &&
            node->elems.size() >= 4 && node->elems[1]->kind == SExprKind::List) {
            std::unordered_map<std::string, bool> shadowed;
            for (const auto& b : node->elems[1]->elems) {
                if (b->kind == SExprKind::List && b->elems.size() == 2) {
                    record_symbol_last_use(b->elems[1], step_idx, last_use);
                    if (b->elems[0]->kind == SExprKind::Symbol) {
                        shadowed[b->elems[0]->text] = true;
                    }
                }
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, shadowed);
            }
            return;
        }
        if (h->kind == SExprKind::Symbol && (h->text == "implog" || h->text == "impk")) {
            auto it = last_use.find("__imp_barrier__");
            if (it == last_use.end() || step_idx > it->second) {
                last_use["__imp_barrier__"] = step_idx;
            }
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "lambda" &&
            node->elems.size() >= 3 && node->elems[1]->kind == SExprKind::List) {
            std::unordered_map<std::string, bool> shadowed;
            for (const auto& p : node->elems[1]->elems) {
                if (p->kind == SExprKind::Symbol) shadowed[p->text] = true;
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, shadowed);
            }
            return;
        }
        for (size_t i = 1; i < node->elems.size(); ++i) {
            record_symbol_last_use(node->elems[i], step_idx, last_use);
        }
    }

    static void record_symbol_last_use_filtered(const SExprPtr& node,
                                                size_t step_idx,
                                                std::unordered_map<std::string, size_t>& last_use,
                                                const std::unordered_map<std::string, bool>& shadowed) {
        if (!node) return;
        if (node->kind == SExprKind::Symbol || node->kind == SExprKind::Param) {
            if (shadowed.find(node->text) != shadowed.end()) return;
            auto it = last_use.find(node->text);
            if (it == last_use.end() || step_idx > it->second) {
                last_use[node->text] = step_idx;
            }
            return;
        }
        if (node->kind != SExprKind::List || node->elems.empty()) return;
        const auto& h = node->elems[0];
        if (h->kind == SExprKind::Symbol && (h->text == "implog" || h->text == "impk")) {
            auto it = last_use.find("__imp_barrier__");
            if (it == last_use.end() || step_idx > it->second) {
                last_use["__imp_barrier__"] = step_idx;
            }
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "let" &&
            node->elems.size() >= 3 && node->elems[1]->kind == SExprKind::List) {
            auto inner_shadow = shadowed;
            for (const auto& b : node->elems[1]->elems) {
                if (b->kind == SExprKind::List && b->elems.size() == 2) {
                    record_symbol_last_use_filtered(b->elems[1], step_idx, last_use, inner_shadow);
                    if (b->elems[0]->kind == SExprKind::Symbol) {
                        inner_shadow[b->elems[0]->text] = true;
                    }
                }
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, inner_shadow);
            }
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "repeat" &&
            node->elems.size() == 4 && node->elems[2]->kind == SExprKind::List &&
            node->elems[2]->elems.size() == 2) {
            record_symbol_last_use_filtered(node->elems[1], step_idx, last_use, shadowed);
            record_symbol_last_use_filtered(node->elems[2]->elems[1], step_idx, last_use, shadowed);
            auto inner_shadow = shadowed;
            if (node->elems[2]->elems[0]->kind == SExprKind::Symbol) {
                inner_shadow[node->elems[2]->elems[0]->text] = true;
            }
            record_symbol_last_use_filtered(node->elems[3], step_idx, last_use, inner_shadow);
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "fixpoint" &&
            node->elems.size() >= 3 && node->elems[1]->kind == SExprKind::List &&
            node->elems[1]->elems.size() == 2) {
            record_symbol_last_use_filtered(node->elems[1]->elems[1], step_idx, last_use, shadowed);
            auto inner_shadow = shadowed;
            if (node->elems[1]->elems[0]->kind == SExprKind::Symbol) {
                inner_shadow[node->elems[1]->elems[0]->text] = true;
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, inner_shadow);
            }
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "fixpoint-multi" &&
            node->elems.size() >= 4 && node->elems[1]->kind == SExprKind::List) {
            auto inner_shadow = shadowed;
            for (const auto& b : node->elems[1]->elems) {
                if (b->kind == SExprKind::List && b->elems.size() == 2) {
                    record_symbol_last_use_filtered(b->elems[1], step_idx, last_use, shadowed);
                    if (b->elems[0]->kind == SExprKind::Symbol) {
                        inner_shadow[b->elems[0]->text] = true;
                    }
                }
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, inner_shadow);
            }
            return;
        }
        if (h->kind == SExprKind::Symbol && h->text == "lambda" &&
            node->elems.size() >= 3 && node->elems[1]->kind == SExprKind::List) {
            auto inner_shadow = shadowed;
            for (const auto& p : node->elems[1]->elems) {
                if (p->kind == SExprKind::Symbol) inner_shadow[p->text] = true;
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, inner_shadow);
            }
            return;
        }
        for (size_t i = 1; i < node->elems.size(); ++i) {
            record_symbol_last_use_filtered(node->elems[i], step_idx, last_use, shadowed);
        }
    }

