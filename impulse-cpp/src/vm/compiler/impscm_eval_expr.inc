// ImpScheme v0.11 main expression lowering (graph ops, lanes, control flow, loops, collect)
    TypedVal eval_expr(const SExprPtr& e) {
        const bool cur_tail = in_tail_pos;
        in_tail_pos = false;
        if (e->kind == SExprKind::Int) {
            uint8_t r = alloc_r();
            if (e->is_u64) {
                emit_const_u64(r, static_cast<uint64_t>(e->i_val));
                return TypedVal::const_u64(r, static_cast<uint64_t>(e->i_val));
            }
            emit_const_i64(r, e->i_val);
            return TypedVal::const_int(r, e->i_val);
        }
        if (e->kind == SExprKind::Float) {
            uint8_t r = alloc_r();
            emit_const_f64(r, e->f_val);
            return TypedVal::const_float(r, e->f_val);
        }
        if (e->kind == SExprKind::Bool) {
            uint8_t r = alloc_r();
            emit_const_i64(r, e->b_val ? 1LL : 0LL);
            return TypedVal::const_bool(r, e->b_val);
        }
        if (e->kind == SExprKind::String) {
            uint8_t r = alloc_r();
            auto& cb = const_builder();
            uint32_t cp_id = cb.add_const_pool_str(e->text);
            if (morsel && morsel->hoisted_b) morsel->hoisted_r_mask |= (1u << r);
            cb.emit(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_STR, 0, r, 0, 0, 0, cp_id);
            TypedVal tv = TypedVal::scalar(ValBank::ScalarStr, r);
            tv.has_const_str = true;
            tv.const_str = e->text;
            return tv;
        }
        if (e->kind == SExprKind::Null) {
            uint8_t r = alloc_r();
            emit_const_null(r);
            return TypedVal::null_scalar(r);
        }
        if (e->kind == SExprKind::Symbol || e->kind == SExprKind::Param) {
            auto it = env.find(e->text);
            if (it == env.end()) {
                throw std::runtime_error("UNBOUND_SYMBOL: '" + e->text + "'");
            }
            TypedVal& v = it->second;
            if (v.is_lazy_param) {
                if (morsel) {
                    const uint32_t busy = live_v_mask() | pinned_v_mask;
                    int found = -1;
                    for (uint8_t cand = 0u; cand < 8u; ++cand) {
                        if ((busy & (1u << cand)) == 0u) { found = cand; break; }
                    }
                    if (found < 0) {
                        throw std::runtime_error("REGISTER_EXHAUSTION: no free V0..V7 register to hoist lazy vector param '" +
                                                 e->text + "' for edge-stream morsel");
                    }
                    const uint8_t vreg = static_cast<uint8_t>(found);
                    const_builder().emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, vreg, 0, 0, 0,
                                             v.lazy_param_id, v.lazy_param_tag);
                    v.reg = vreg;
                    v.is_lazy_param = false;
                    return v;
                }
                const uint8_t vreg = alloc_v();
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, vreg, 0, 0, 0,
                           v.lazy_param_id, v.lazy_param_tag);
                TypedVal loaded = v;
                loaded.reg = vreg;
                loaded.is_lazy_param = false;
                return loaded;
            }
            if (v.is_spilled) {
                if (morsel) {
                    throw std::runtime_error("REGISTER_EXHAUSTION: cannot reload spilled outer variable '" +
                                             e->text + "' inside edge-stream morsel");
                }
                const uint8_t slot = v.spill_slot;
                const uint8_t sub = is_any_frontier_bank(v.bank) ? 1u
                                  : is_vec_bank(v.bank) ? 2u : 0u;
                const uint8_t new_reg = (sub == 1u) ? alloc_f()
                                      : (sub == 2u) ? alloc_v() : alloc_r();
                b.emit_u16(Opcode::OP_RELOAD, sub, 0, new_reg, 0, 0, 0, slot, 0);
                // If this spill slot is pinned (e.g. inside a loop or non-tail let), keep the slot intact
                // and return a local reloaded copy without mutating outer env.
                if (slot < 16u && (pinned_spill_mask & static_cast<uint16_t>(1u << slot)) != 0u) {
                    TypedVal loaded = v;
                    loaded.is_spilled = false;
                    loaded.spill_slot = 0;
                    loaded.reg = new_reg;
                    return loaded;
                }
                // Update all env aliases sharing this spill slot
                for (auto& kv2 : env) {
                    if (kv2.second.is_spilled && kv2.second.spill_slot == slot) {
                        kv2.second.is_spilled = false;
                        kv2.second.spill_slot = 0;
                        kv2.second.reg = new_reg;
                    }
                }
                free_spill_slot(slot);
            }
            if (v.bank == ValBank::Frontier && v.known_empty &&
                v.reg < 16u && (mutated_f_mask & static_cast<uint16_t>(1u << v.reg)) != 0u) {
                return TypedVal::frontier(v.reg, v.dom_id);
            }
            return v;
        }
        if (e->kind != SExprKind::List || e->elems.empty() || e->elems[0]->kind != SExprKind::Symbol) {
            throw std::runtime_error("PARSE_ERROR: expected form");
        }
        const std::string& head = e->elems[0]->text;

        // Exact decimal literal: (dec "123.45" P S)
        if (head == "dec") {
            if (e->elems.size() != 4 || e->elems[1]->kind != SExprKind::String ||
                e->elems[2]->kind != SExprKind::Int || e->elems[3]->kind != SExprKind::Int) {
                throw std::runtime_error("PARSE_ERROR: (dec \"digits\" P S) expected");
            }
            int64_t p_raw = e->elems[2]->i_val;
            int64_t s_raw = e->elems[3]->i_val;
            if (p_raw < 1 || p_raw > 18 || s_raw < 0 || s_raw > p_raw) {
                throw std::runtime_error("PARSE_ERROR: invalid DECIMAL(" + std::to_string(p_raw) + ", " +
                                         std::to_string(s_raw) + ")");
            }
            uint16_t p = static_cast<uint16_t>(p_raw);
            uint8_t s = static_cast<uint8_t>(s_raw);
            int64_t unscaled = parse_decimal_unscaled_exact(e->elems[1]->text, p, s);
            uint8_t r = alloc_r();
            emit_const_i64(r, unscaled);
            return TypedVal::const_decimal(r, p, s, unscaled);
        }

        if (head == "let") {
            if (e->elems.size() < 3 || e->elems[1]->kind != SExprKind::List) {
                throw std::runtime_error("PARSE_ERROR: malformed let");
            }
            const auto& bindings = e->elems[1]->elems;
            const size_t n_binds = bindings.size();
            const bool is_tail_let = cur_tail;

            // Only pin outer env registers and spill slots when NOT in tail position (if non-tail,
            // sibling expressions after this let may still read shadowed or reloaded outer bindings).
            PinGuard outer_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            SpillPinGuard outer_spg(pinned_spill_mask);
            if (!is_tail_let) {
                pin_env(env);
                for (const auto& kv : env) {
                    if (kv.second.is_spilled && kv.second.spill_slot < 16u) {
                        pinned_spill_mask |= static_cast<uint16_t>(1u << kv.second.spill_slot);
                    }
                }
            }
            auto saved_env = env;

            // O(N) single-pass liveness: compute last step index that reads each local binding.
            // Step indices: 0..n_binds-1 are binding RHSs; n_binds..n_binds+body_len-1 are body elems.
            // Handle sequential re-binding within the same let by tracking per-binding-index last use.
            std::vector<size_t> bind_last_use(n_binds, 0u);
            if (has_opt(kOPT_REGISTER_REUSE)) {
                // Reverse scan: map symbol -> next step that reads it (before any re-shadowing)
                std::unordered_map<std::string, size_t> next_use;
                const size_t n_elems = e->elems.size();
                for (size_t bi = n_elems; bi-- > 2u; ) {
                    size_t step = n_binds + (bi - 2u);
                    record_symbol_last_use(e->elems[bi], step, next_use);
                }
                for (size_t i = n_binds; i-- > 0u; ) {
                    const auto& bind = bindings[i];
                    if (bind->kind == SExprKind::List && bind->elems.size() == 2 &&
                        bind->elems[0]->kind == SExprKind::Symbol) {
                        const std::string& bname = bind->elems[0]->text;
                        auto it = next_use.find(bname);
                        size_t lu = (it != next_use.end()) ? it->second : 0u;
                        auto bit = next_use.find("__imp_barrier__");
                        if (bit != next_use.end() && bit->second > lu) {
                            lu = bit->second;
                        }
                        bind_last_use[i] = lu;
                        // This binding shadows any earlier binding of bname for subsequent steps
                        next_use.erase(bname);
                        record_symbol_last_use(bind->elems[1], i, next_use);
                    }
                }
            }

            // Track active local bindings -> their last-use step index (O(1) per-step pruning)
            std::unordered_map<std::string, size_t> active_local_last_use;
            std::vector<std::vector<std::string>> expire_at_step(n_binds + (e->elems.size() - 2u));

            auto prune_expired_at = [&](size_t step) {
                if (step >= expire_at_step.size()) return;
                for (const auto& sym : expire_at_step[step]) {
                    auto ait = active_local_last_use.find(sym);
                    if (ait != active_local_last_use.end() && ait->second <= step) {
                        auto eit = env.find(sym);
                        if (eit != env.end()) {
                            uint8_t sp = eit->second.is_spilled ? eit->second.spill_slot : 0xFFu;
                            env.erase(eit);
                            if (sp < 16u) free_spill_if_unreferenced(sp);
                        }
                        active_local_last_use.erase(ait);
                    }
                }
            };

            TypedVal last{};
            try {
                for (size_t i = 0; i < n_binds; ++i) {
                    const auto& bind = bindings[i];
                    if (bind->kind != SExprKind::List || bind->elems.size() != 2 || bind->elems[0]->kind != SExprKind::Symbol) {
                        throw std::runtime_error("PARSE_ERROR: malformed let binding");
                    }
                    in_tail_pos = false;
                    TypedVal v = eval_expr(bind->elems[1]);
                    const std::string& bname = bind->elems[0]->text;
                    if (has_opt(kOPT_REGISTER_REUSE)) {
                        prune_expired_at(i);
                        size_t lu = bind_last_use[i];
                        if (lu > i) {
                            auto prev_it = env.find(bname);
                            uint8_t old_sp = (prev_it != env.end() && prev_it->second.is_spilled)
                                           ? prev_it->second.spill_slot : 0xFFu;
                            env[bname] = v;
                            if (old_sp < 16u) free_spill_if_unreferenced(old_sp);
                            active_local_last_use[bname] = lu;
                            if (lu < expire_at_step.size()) {
                                expire_at_step[lu].push_back(bname);
                            }
                        } else {
                            auto prev_it = env.find(bname);
                            if (prev_it != env.end()) {
                                uint8_t old_sp = prev_it->second.is_spilled ? prev_it->second.spill_slot : 0xFFu;
                                env.erase(prev_it);
                                if (old_sp < 16u) free_spill_if_unreferenced(old_sp);
                            }
                            active_local_last_use.erase(bname);
                        }
                    } else {
                        env[bname] = v;
                    }
                }
                for (size_t i = 2; i < e->elems.size(); ++i) {
                    size_t step = n_binds + (i - 2u);
                    in_tail_pos = is_tail_let && (i + 1u == e->elems.size());
                    last = eval_expr(e->elems[i]);
                    if (has_opt(kOPT_REGISTER_REUSE)) {
                        prune_expired_at(step);
                    }
                }
            } catch (...) {
                in_tail_pos = is_tail_let;
                env = std::move(saved_env);
                throw;
            }
            in_tail_pos = is_tail_let;
            if (!is_tail_let) {
                for (const auto& kv : env) {
                    if (kv.second.is_spilled && kv.second.spill_slot < 16u) {
                        free_spill_slot(kv.second.spill_slot);
                    }
                }
                env = std::move(saved_env);
            } else {
                // In tail position, release any remaining local spill slots before returning
                for (const auto& kv : active_local_last_use) {
                    auto eit = env.find(kv.first);
                    if (eit != env.end()) {
                        uint8_t sp = eit->second.is_spilled ? eit->second.spill_slot : 0xFFu;
                        env.erase(eit);
                        if (sp < 16u) free_spill_if_unreferenced(sp);
                    }
                }
                env = std::move(saved_env);
            }
            return last;
        }

        if (head == "domain-all") {
            if (e->elems.size() != 2 || e->elems[1]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (domain-all \"Dom\")");
            uint16_t dom = resolve_domain(e->elems[1]->text);
            uint8_t dst = alloc_f();
            b.emit_u16(Opcode::OP_INIT_DOMAIN_SPAN, subop::kINIT_DOMAIN_SPAN_ALL_SPAN, 0, dst, 0, 0, 0, dom, 0);
            return TypedVal::domain_all_frontier(dst, dom);
        }

        if (head == "empty-frontier") {
            if (e->elems.size() != 2 || e->elems[1]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (empty-frontier \"Dom\")");
            uint16_t dom = resolve_domain(e->elems[1]->text);
            uint8_t dst = alloc_f();
            b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst, 0, 0, 0, 0, dom);
            return TypedVal::empty_frontier(dst, dom);
        }

        if (head == "seed") {
            if (e->elems.size() < 2 || e->elems[1]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (seed \"Dom\" id...)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            uint16_t dom = resolve_domain(e->elems[1]->text);
            uint8_t dst = alloc_pinned_f();
            if (e->elems.size() == 2) {
                b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst, 0, 0, 0, 0, dom);
                return TypedVal::empty_frontier(dst, dom);
            } else {
                TypedVal id0 = eval_expr(e->elems[2]);
                if (!is_scalar_bank(id0.bank) || !is_int_bank(id0.bank)) {
                    throw std::runtime_error("TYPE_MISMATCH: seed id must be scalar integer");
                }
                if (id0.dom_id != 0xFFFFu && id0.dom_id != dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: seed id domain mismatch");
                }
                b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_REG, 0, dst, id0.reg, 0, 0, 0, dom);
                for (size_t i = 3; i < e->elems.size(); ++i) {
                    TypedVal idi = eval_expr(e->elems[i]);
                    if (!is_scalar_bank(idi.bank) || !is_int_bank(idi.bank)) {
                        throw std::runtime_error("TYPE_MISMATCH: seed id must be scalar integer");
                    }
                    if (idi.dom_id != 0xFFFFu && idi.dom_id != dom) {
                        throw std::runtime_error("DOMAIN_MISMATCH: seed id domain mismatch");
                    }
                    b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_INSERT_REG, 0, dst, idi.reg, 0, 0, 0, dom);
                }
            }
            return TypedVal::frontier(dst, dom);
        }

        if (head == "walk") {
            if (e->elems.size() < 4 || e->elems[1]->kind != SExprKind::Keyword || e->elems[2]->kind != SExprKind::String) {
                throw std::runtime_error("PARSE_ERROR: (walk :fwd|:rev|:both \"REL\" f ...)");
            }
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            std::string dir = e->elems[1]->text;
            if (dir == ":out") dir = ":fwd";
            else if (dir == ":in") dir = ":rev";
            if (dir != ":fwd" && dir != ":rev" && dir != ":both") {
                throw std::runtime_error("PARSE_ERROR: walk expects :fwd, :rev, or :both");
            }
            RelInfo rel = resolve_rel(e->elems[2]->text);
            validate_rel_topology(rel, dir);
            TypedVal src_f = eval_expr(e->elems[3]);
            if (src_f.bank != ValBank::Frontier) throw std::runtime_error("TYPE_MISMATCH: walk expects frontier");
            pin_f(src_f);

            bool trans_plus = false, trans_star = false;
            bool has_exclude = false;
            TypedVal excl_f{};
            for (size_t i = 4; i < e->elems.size(); ++i) {
                if (e->elems[i]->kind != SExprKind::Keyword) {
                    throw std::runtime_error("PARSE_ERROR: walk option must be keyword");
                }
                const std::string& kw = e->elems[i]->text;
                if (kw == ":transitive+") trans_plus = true;
                else if (kw == ":transitive*") trans_star = true;
                else if (kw == ":exclude") {
                    if (i + 1 >= e->elems.size() || has_exclude) {
                        throw std::runtime_error("PARSE_ERROR: walk :exclude requires a single frontier argument");
                    }
                    excl_f = eval_expr(e->elems[++i]);
                    if (excl_f.bank != ValBank::Frontier) {
                        throw std::runtime_error("TYPE_MISMATCH: walk :exclude expects 1-bit FRONTIER");
                    }
                    pin_f(excl_f);
                    has_exclude = true;
                } else {
                    throw std::runtime_error("PARSE_ERROR: unknown walk option '" + kw + "'");
                }
            }
            if (trans_plus && trans_star) {
                throw std::runtime_error("PARSE_ERROR: walk cannot combine :transitive+ and :transitive*");
            }

            uint16_t expected_src = (dir == ":rev") ? rel.tgt_dom : rel.src_dom;
            uint16_t out_dom = (dir == ":rev") ? rel.src_dom : rel.tgt_dom;
            if ((dir == ":both" || trans_plus || trans_star) && rel.src_dom != rel.tgt_dom) {
                throw std::runtime_error("DOMAIN_MISMATCH: non-endo relation '" + e->elems[2]->text + "' in :both/:transitive");
            }
            if (src_f.dom_id != expected_src) {
                throw std::runtime_error("DOMAIN_MISMATCH: walk source frontier domain mismatch on '" + e->elems[2]->text + "'");
            }
            if (has_exclude && excl_f.dom_id != out_dom) {
                throw std::runtime_error("DOMAIN_MISMATCH: walk :exclude frontier domain mismatch");
            }
            if (src_f.known_empty) {
                if (out_dom == src_f.dom_id) {
                    return src_f;
                }
                uint8_t dst = alloc_f();
                b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, dst, 0, 0, 0, 0, out_dom);
                return TypedVal::empty_frontier(dst, out_dom);
            }

            uint8_t wsub = subop::kWALK_FWD;
            if (dir == ":fwd") {
                if (trans_star) wsub = subop::kWALK_FWD_FIXPOINT_STAR;
                else if (trans_plus) wsub = subop::kWALK_FWD_FIXPOINT_PLUS;
                else wsub = subop::kWALK_FWD;
            } else if (dir == ":rev") {
                if (trans_star) wsub = subop::kWALK_REV_FIXPOINT_STAR;
                else if (trans_plus) wsub = subop::kWALK_REV_FIXPOINT_PLUS;
                else wsub = subop::kWALK_REV;
            } else if (dir == ":both") {
                wsub = subop::kWALK_BOTH;
            }
            uint8_t dst = alloc_f();
            uint8_t flags = has_exclude ? FLAG_MASKED_S3 : 0u;
            uint8_t s3 = has_exclude ? excl_f.reg : 0u;
            b.emit_u16(Opcode::OP_WALK, wsub, flags, dst, src_f.reg, 0, s3, rel.rel_id, 0);
            return TypedVal::frontier(dst, out_dom);
        }

        if (head == "spmv") {
            // Canonical: (spmv :fwd|:rev semiring "REL" f [rhs] [:edge-attr "w"] [:mask m] [:accum init] [:fixpoint|:dag])
            // Legacy ImpK shorthand: (spmv :fwd|:rev "REL" f rhs ["edge-attr"])
            if (e->elems.size() < 5u || e->elems[1]->kind != SExprKind::Keyword) {
                throw std::runtime_error("PARSE_ERROR: spmv expects (spmv :fwd|:rev [semiring] \"REL\" f [rhs] [options...])");
            }
            const std::string& dir = e->elems[1]->text;
            const bool is_rev = (dir == ":rev");
            if (!is_rev && dir != ":fwd") {
                throw std::runtime_error("PARSE_ERROR: spmv expects :fwd or :rev");
            }

            std::string semiring;
            std::string rel_name;
            SExprPtr src_f_expr;
            SExprPtr rhs_expr;
            std::string edge_attr_name;
            bool has_edge_attr = false;
            SExprPtr weight_vec_expr;
            SExprPtr mask_expr;
            SExprPtr accum_expr;
            bool is_fixpoint = false;
            bool is_dag = false;

            const auto& arg2 = e->elems[2];
            if (arg2->kind == SExprKind::Keyword) {
                semiring = arg2->text;
                if (e->elems[3]->kind != SExprKind::String) {
                    throw std::runtime_error("PARSE_ERROR: spmv expects relation string");
                }
                rel_name = e->elems[3]->text;
                src_f_expr = e->elems[4];
                size_t opt_idx = 5u;
                if (semiring != ":first-src") {
                    if (e->elems.size() < 6u) {
                        throw std::runtime_error("PARSE_ERROR: spmv '" + semiring + "' requires rhs argument");
                    }
                    rhs_expr = e->elems[5];
                    opt_idx = 6u;
                }
                for (size_t i = opt_idx; i < e->elems.size(); ++i) {
                    if (e->elems[i]->kind != SExprKind::Keyword) {
                        throw std::runtime_error("PARSE_ERROR: expected spmv option keyword");
                    }
                    const std::string& kw = e->elems[i]->text;
                    if (kw == ":edge-attr") {
                        if (i + 1u >= e->elems.size() || e->elems[i + 1u]->kind != SExprKind::String) {
                            throw std::runtime_error("PARSE_ERROR: spmv :edge-attr requires attribute name");
                        }
                        if (has_edge_attr) {
                            throw std::runtime_error("PARSE_ERROR: duplicate spmv :edge-attr");
                        }
                        edge_attr_name = e->elems[++i]->text;
                        has_edge_attr = true;
                    } else if (kw == ":weight-vec") {
                        if (i + 1u >= e->elems.size()) {
                            throw std::runtime_error("PARSE_ERROR: spmv :weight-vec requires vector expression");
                        }
                        if (weight_vec_expr) {
                            throw std::runtime_error("PARSE_ERROR: duplicate spmv :weight-vec");
                        }
                        weight_vec_expr = e->elems[++i];
                    } else if (kw == ":mask") {
                        if (i + 1u >= e->elems.size()) {
                            throw std::runtime_error("PARSE_ERROR: spmv :mask requires frontier argument");
                        }
                        if (mask_expr) {
                            throw std::runtime_error("PARSE_ERROR: duplicate spmv :mask");
                        }
                        mask_expr = e->elems[++i];
                    } else if (kw == ":accum") {
                        if (i + 1u >= e->elems.size()) {
                            throw std::runtime_error("PARSE_ERROR: spmv :accum requires vector argument");
                        }
                        if (accum_expr) {
                            throw std::runtime_error("PARSE_ERROR: duplicate spmv :accum");
                        }
                        accum_expr = e->elems[++i];
                    } else if (kw == ":fixpoint") {
                        is_fixpoint = true;
                    } else if (kw == ":dag") {
                        is_dag = true;
                    } else {
                        throw std::runtime_error("PARSE_ERROR: unknown spmv option '" + kw + "'");
                    }
                }
            } else if (arg2->kind == SExprKind::String) {
                // Backward-compatible ImpK shorthand: (spmv :fwd|:rev "REL" f rhs ["edge-attr"])
                if (e->elems.size() > 6u) {
                    throw std::runtime_error("PARSE_ERROR: spmv shorthand expects 5 or 6 elements");
                }
                semiring = ":plus-times";
                rel_name = arg2->text;
                src_f_expr = e->elems[3];
                rhs_expr = e->elems[4];
                if (e->elems.size() == 6u) {
                    if (e->elems[5]->kind != SExprKind::String) {
                        throw std::runtime_error("PARSE_ERROR: spmv edge attr must be string");
                    }
                    edge_attr_name = e->elems[5]->text;
                    has_edge_attr = true;
                }
            } else {
                throw std::runtime_error("PARSE_ERROR: spmv expects semiring keyword or relation string as 2nd argument");
            }

            if (is_fixpoint && is_dag) {
                throw std::runtime_error("PARSE_ERROR: spmv :fixpoint and :dag are mutually exclusive");
            }

            uint8_t sub = 0u;
            if (is_dag) {
                if (!is_rev && semiring == ":min-plus") sub = subop::kSPMV_FWD_MIN_PLUS_DAG;
                else if (is_rev && semiring == ":min-plus") sub = subop::kSPMV_REV_MIN_PLUS_DAG;
                else if (!is_rev && semiring == ":max-plus") sub = subop::kSPMV_FWD_MAX_PLUS_DAG;
                else {
                    throw std::runtime_error("PARSE_ERROR: unsupported spmv :dag combination (" + dir + " " + semiring + ")");
                }
            } else if (is_fixpoint) {
                if (!is_rev && semiring == ":min-plus") sub = subop::kSPMV_FWD_MIN_PLUS_FIXPOINT;
                else if (is_rev && semiring == ":min-plus") sub = subop::kSPMV_REV_MIN_PLUS_FIXPOINT;
                else if (!is_rev && semiring == ":max-plus") sub = subop::kSPMV_FWD_MAX_PLUS_FIXPOINT;
                else if (is_rev && semiring == ":max-plus") sub = subop::kSPMV_REV_MAX_PLUS_FIXPOINT;
                else {
                    throw std::runtime_error("PARSE_ERROR: unsupported spmv :fixpoint combination (" + dir + " " + semiring + ")");
                }
            } else {
                if (!is_rev && semiring == ":plus-times") sub = subop::kSPMV_FWD_PLUS_TIMES;
                else if (is_rev && semiring == ":plus-times") sub = subop::kSPMV_REV_PLUS_TIMES;
                else if (!is_rev && semiring == ":min-plus") sub = subop::kSPMV_FWD_MIN_PLUS;
                else if (is_rev && semiring == ":min-plus") sub = subop::kSPMV_REV_MIN_PLUS;
                else if (!is_rev && semiring == ":max-plus") sub = subop::kSPMV_FWD_MAX_PLUS;
                else if (!is_rev && semiring == ":max-times") sub = subop::kSPMV_FWD_MAX_TIMES;
                else if (!is_rev && semiring == ":min-max") sub = subop::kSPMV_FWD_MIN_MAX;
                else if (!is_rev && semiring == ":first-src") sub = subop::kSPMV_FWD_FIRST_SRC;
                else if (!is_rev && semiring == ":argmin-plus") sub = subop::kSPMV_FWD_ARGMIN_PLUS;
                else {
                    throw std::runtime_error("PARSE_ERROR: unsupported spmv combination (" + dir + " " + semiring + ")");
                }
            }

            if (accum_expr && sub >= subop::kSPMV_FWD_FIRST_SRC) {
                throw std::runtime_error("PARSE_ERROR: spmv :accum is forbidden on :first-src, :argmin-plus, :fixpoint, and :dag");
            }
            if (has_edge_attr && weight_vec_expr) {
                throw std::runtime_error("PARSE_ERROR: spmv :edge-attr and :weight-vec are mutually exclusive");
            }
            if ((has_edge_attr || weight_vec_expr) && sub == subop::kSPMV_FWD_FIRST_SRC) {
                throw std::runtime_error("PARSE_ERROR: spmv :first-src forbids :edge-attr / :weight-vec");
            }

            RelInfo rel = resolve_rel(rel_name);
            if ((is_fixpoint || is_dag) && rel.src_dom != rel.tgt_dom) {
                throw std::runtime_error("DOMAIN_MISMATCH: spmv " + std::string(is_dag ? ":dag" : ":fixpoint") +
                                         " requires endo-relation (src_dom == tgt_dom) on '" + rel_name + "'");
            }
            // Note: rev_min_plus_dag (subop 14) executes via CSR pull (zero CSC required).
            const bool uses_csc = is_rev && (sub != subop::kSPMV_REV_MIN_PLUS_DAG);
            if (snap && rel.rel_idx < snap->relations.size()) {
                const auto& rd = snap->relations[rel.rel_idx];
                if (uses_csc && rd.csc_row_off_bytes == 0u) {
                    throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel_name + "' does not have reverse CSC topology");
                }
                bool has_csc_eid = (rd.csc_edge_id_offset != 0u);
                auto oit = snap->overlay_relations.find(rel.rel_id);
                if (oit != snap->overlay_relations.end() && oit->second.csc_eid != nullptr) {
                    has_csc_eid = true;
                }
                if (uses_csc && (has_edge_attr || weight_vec_expr) && rd.edge_count > 0u && !has_csc_eid) {
                    throw std::runtime_error("MISSING_TOPOLOGY: weighted reverse spmv on '" + rel_name + "' requires CSC edge-id mapping");
                }
                if (!uses_csc && rd.csr_row_off_bytes == 0u) {
                    throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel_name + "' does not have forward CSR topology");
                }
            }

            const uint16_t expected_src_dom = is_rev ? rel.tgt_dom : rel.src_dom;
            const uint16_t out_dom = is_rev ? rel.src_dom : rel.tgt_dom;

            uint16_t attr_id = 0xFFFFu;
            if (has_edge_attr) {
                AttrInfo ai = resolve_edge_attr(rel, edge_attr_name);
                if (!is_numeric_attr(ai)) {
                    throw std::runtime_error("TYPE_MISMATCH: spmv :edge-attr '" + edge_attr_name + "' must be numeric");
                }
                attr_id = ai.attr_id;
            }

            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            if (weight_vec_expr) {
                TypedVal wv = eval_expr(weight_vec_expr);
                if (!is_vec_bank(wv.bank) || wv.bank == ValBank::VecDecimal ||
                    (!is_float_bank(wv.bank) && !is_int_bank(wv.bank))) {
                    throw std::runtime_error("TYPE_MISMATCH: spmv :weight-vec expects numeric non-decimal vector");
                }
                pin_v(wv);
                attr_id = static_cast<uint16_t>(0xFFE0u | (wv.reg & 0xFu));
            }
            TypedVal src_f = eval_expr(src_f_expr);
            if (src_f.bank != ValBank::Frontier) {
                throw std::runtime_error("TYPE_MISMATCH: spmv expects 1-bit FRONTIER");
            }
            if (src_f.dom_id != expected_src_dom) {
                throw std::runtime_error("DOMAIN_MISMATCH: spmv source frontier domain mismatch on '" + rel_name + "'");
            }
            pin_f(src_f);

            uint8_t flags = 0u;
            uint8_t s2 = 0u;
            if (rhs_expr) {
                TypedVal rhs = eval_expr(rhs_expr);
                if (is_vec_bank(rhs.bank)) {
                    if (rhs.bank == ValBank::VecDecimal || (!is_float_bank(rhs.bank) && !is_int_bank(rhs.bank))) {
                        throw std::runtime_error("TYPE_MISMATCH: spmv expects numeric non-decimal vector");
                    }
                    if (rhs.dom_id != 0xFFFFu && rhs.dom_id != expected_src_dom) {
                        throw std::runtime_error("DOMAIN_MISMATCH: spmv vector domain mismatch on '" + rel_name + "'");
                    }
                    pin_v(rhs);
                    s2 = rhs.reg;
                } else if (rhs.bank == ValBank::ScalarF64) {
                    pin_r(rhs);
                    s2 = rhs.reg;
                    flags |= FLAG_SCALAR_RHS;
                } else {
                    throw std::runtime_error("TYPE_MISMATCH: spmv expects numeric vector or f64 scalar rhs");
                }
            }

            uint8_t s3 = 0u;
            if (mask_expr) {
                TypedVal mask_f = eval_expr(mask_expr);
                if (mask_f.bank != ValBank::Frontier) {
                    throw std::runtime_error("TYPE_MISMATCH: spmv :mask expects 1-bit FRONTIER");
                }
                if (mask_f.dom_id != out_dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: spmv :mask domain mismatch on '" + rel_name + "'");
                }
                pin_f(mask_f);
                s3 = mask_f.reg;
                flags |= FLAG_MASKED_S3;
            }

            bool has_accum = false;
            TypedVal accum_v{};
            if (accum_expr) {
                accum_v = eval_expr(accum_expr);
                if (!is_vec_bank(accum_v.bank) || accum_v.bank == ValBank::VecDecimal ||
                    (!is_float_bank(accum_v.bank) && !is_int_bank(accum_v.bank))) {
                    throw std::runtime_error("TYPE_MISMATCH: spmv :accum expects numeric non-decimal vector");
                }
                if (accum_v.dom_id != 0xFFFFu && accum_v.dom_id != out_dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: spmv :accum domain mismatch on '" + rel_name + "'");
                }
                pin_v(accum_v);
                flags |= FLAG_ACCUM;
                has_accum = true;
            }

            ValBank out_bank = (sub == subop::kSPMV_FWD_FIRST_SRC || sub == subop::kSPMV_FWD_ARGMIN_PLUS)
                                   ? ValBank::VecU64
                                   : ValBank::VecF64;
            uint8_t dst_v = alloc_v();
            if (has_accum) {
                if (out_bank == ValBank::VecF64 && accum_v.bank != ValBank::VecF64) {
                    // OP_SPMV FLAG_ACCUM requires kVecTagF64 accumulator; cast VecI64/VecU64 -> VecF64 into dst_v
                    b.emit_u16(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_CAST, 0, dst_v, accum_v.reg, 0, 0, 4u, 0u);
                } else {
                    b.emit(Opcode::OP_MOV, subop::kMOV_V, 0, dst_v, accum_v.reg, 0, 0, 0);
                }
            }
            b.emit_u16(Opcode::OP_SPMV, sub, flags, dst_v, src_f.reg, s2, s3, rel.rel_id, attr_id);
            return TypedVal::vec(out_bank, dst_v, out_dom);
        }

        if (head == "set-union" || head == "set-intersect" || head == "set-diff" || head == "set-sym-diff") {
            if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: set-op requires 2 frontiers");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal a = eval_expr(e->elems[1]);
            pin_val(a);
            TypedVal bv = eval_expr(e->elems[2]);
            pin_val(bv);
            if (a.bank != ValBank::Frontier || bv.bank != ValBank::Frontier)
                throw std::runtime_error("TYPE_MISMATCH: set-op requires frontiers");
            if (a.dom_id != bv.dom_id)
                throw std::runtime_error("DOMAIN_MISMATCH: set-op domain mismatch");
            if (head == "set-intersect") {
                if (a.known_empty) return a;
                if (bv.known_empty) return bv;
            } else if (head == "set-diff") {
                if (a.known_empty || bv.known_empty) return a;
            } else if (head == "set-union") {
                if (a.known_empty) return bv;
                if (bv.known_empty) return a;
            }
            uint8_t ssub = subop::kSET_OP_UNION;
            if (head == "set-intersect") ssub = subop::kSET_OP_INTERSECT;
            else if (head == "set-diff") ssub = subop::kSET_OP_DIFF;
            else if (head == "set-sym-diff") ssub = subop::kSET_OP_SYM_DIFF;
            uint8_t dst = alloc_f();
            b.emit(Opcode::OP_SET_OP, ssub, 0, dst, a.reg, bv.reg, 0, 0);
            return TypedVal::frontier(dst, a.dom_id);
        }

        if (head == "set-complement") {
            if (e->elems.size() != 2) throw std::runtime_error("PARSE_ERROR: (set-complement f)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal a = eval_expr(e->elems[1]);
            pin_val(a);
            if (a.bank != ValBank::Frontier)
                throw std::runtime_error("TYPE_MISMATCH: set-complement requires 1-bit FRONTIER");
            uint8_t dst = alloc_f();
            b.emit(Opcode::OP_SET_COMPLEMENT, subop::kSET_COMPLEMENT_COMPLEMENT, 0, dst, a.reg, 0, 0, 0);
            return TypedVal::frontier(dst, a.dom_id);
        }

        if (head == "walk-bounded") {
            // (walk-bounded :fwd|:rev|:both "REL" f minHops maxHops)
            if (e->elems.size() != 6 || e->elems[1]->kind != SExprKind::Keyword ||
                e->elems[2]->kind != SExprKind::String ||
                e->elems[4]->kind != SExprKind::Int || e->elems[5]->kind != SExprKind::Int) {
                throw std::runtime_error("PARSE_ERROR: (walk-bounded :fwd|:rev|:both \"REL\" f min max)");
            }
            const std::string& dir = e->elems[1]->text;
            if (dir != ":fwd" && dir != ":rev" && dir != ":both")
                throw std::runtime_error("PARSE_ERROR: walk-bounded expects :fwd, :rev, or :both");
            RelInfo rel = resolve_rel(e->elems[2]->text);
            if (rel.src_dom != rel.tgt_dom)
                throw std::runtime_error("DOMAIN_MISMATCH: walk-bounded requires endo relation");
            if ((dir == ":fwd" || dir == ":both") && snap && rel.rel_idx < snap->relations.size() &&
                snap->relations[rel.rel_idx].csr_row_off_bytes == 0u)
                throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSR");
            if ((dir == ":rev" || dir == ":both") && snap && rel.rel_idx < snap->relations.size() &&
                snap->relations[rel.rel_idx].csc_row_off_bytes == 0u)
                throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSC");
            int64_t min_hops = e->elems[4]->i_val;
            int64_t max_hops = e->elems[5]->i_val;
            if (min_hops < 0 || max_hops < min_hops || max_hops > 64)
                throw std::runtime_error("PARSE_ERROR: walk-bounded hops must satisfy 0 <= min <= max <= 64");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal src_f = eval_expr(e->elems[3]);
            if (src_f.bank != ValBank::Frontier || src_f.dom_id != rel.src_dom)
                throw std::runtime_error("DOMAIN_MISMATCH: walk-bounded source frontier mismatch");
            if (src_f.known_empty) return src_f;
            pin_val(src_f);
            uint8_t wsub = (dir == ":rev") ? subop::kWALK_REV
                         : (dir == ":both") ? subop::kWALK_BOTH : subop::kWALK_FWD;
            uint8_t acc_f = alloc_pinned_f();
            if (min_hops == 0) {
                b.emit(Opcode::OP_MOV, subop::kMOV_F, 0, acc_f, src_f.reg, 0, 0, 0);
            } else {
                b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_EMPTY, 0, acc_f, 0, 0, 0, 0, rel.src_dom);
            }
            uint8_t cur_f = src_f.reg;
            uint8_t hop_f = (max_hops > 0) ? alloc_pinned_f() : 0u;
            for (int64_t h = 1; h <= max_hops; ++h) {
                b.emit_u16(Opcode::OP_WALK, wsub, 0, hop_f, cur_f, 0, 0, rel.rel_id, 0);
                if (h >= min_hops) {
                    b.emit(Opcode::OP_SET_OP, subop::kSET_OP_UNION, 0, acc_f, acc_f, hop_f, 0, 0);
                }
                cur_f = hop_f;
            }
            return TypedVal::frontier(acc_f, rel.src_dom);
        }

        if (head == "vector-ann") {
            // (vector-ann "Dom" "attr" query-vec k [:mask f])
            if ((e->elems.size() != 5 && e->elems.size() != 7) ||
                e->elems[1]->kind != SExprKind::String || e->elems[2]->kind != SExprKind::String) {
                throw std::runtime_error("PARSE_ERROR: (vector-ann \"Dom\" \"attr\" query-vec k [:mask f])");
            }
            uint16_t dom = resolve_domain(e->elems[1]->text);
            AttrInfo ai = resolve_node_attr(dom, e->elems[2]->text);
            if (!ai.is_embedding())
                throw std::runtime_error("TYPE_MISMATCH: vector-ann requires Float32 embedding attribute (dim > 1)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal qv = eval_expr(e->elems[3]);
            if (!is_vec_bank(qv.bank) || (!is_float_bank(qv.bank) && !is_int_bank(qv.bank)))
                throw std::runtime_error("TYPE_MISMATCH: vector-ann query must be numeric vector");
            pin_val(qv);
            TypedVal kv = eval_expr(e->elems[4]);
            if (!is_scalar_bank(kv.bank) || !is_int_bank(kv.bank))
                throw std::runtime_error("TYPE_MISMATCH: vector-ann k must be scalar integer");
            pin_val(kv);
            uint8_t flags = 0u, s3 = 0u;
            if (e->elems.size() == 7) {
                if (e->elems[5]->kind != SExprKind::Keyword || e->elems[5]->text != ":mask")
                    throw std::runtime_error("PARSE_ERROR: unknown vector-ann option");
                TypedVal mf = eval_expr(e->elems[6]);
                if (mf.bank != ValBank::Frontier || mf.dom_id != dom)
                    throw std::runtime_error("DOMAIN_MISMATCH: vector-ann :mask mismatch");
                pin_val(mf);
                flags = FLAG_MASKED_S3;
                s3 = mf.reg;
            }
            uint8_t dst_v = alloc_v();
            b.emit_u16(Opcode::OP_VECTOR_ANN_SEARCH, subop::kVECTOR_ANN_SEARCH_IDS, flags, dst_v, qv.reg, kv.reg, s3, dom, ai.attr_id);
            return TypedVal::vec(ValBank::VecU64, dst_v, 0xFFFFu);
        }

        if (head == "vector-rerank") {
            // (vector-rerank "Dom" "attr" ids-vec query-vec [:metric :dot|:cosine|:neg-l2|:l2])
            if ((e->elems.size() != 5 && e->elems.size() != 7) ||
                e->elems[1]->kind != SExprKind::String || e->elems[2]->kind != SExprKind::String) {
                throw std::runtime_error("PARSE_ERROR: (vector-rerank \"Dom\" \"attr\" ids-vec query-vec [:metric ...])");
            }
            uint16_t dom = resolve_domain(e->elems[1]->text);
            AttrInfo ai = resolve_node_attr(dom, e->elems[2]->text);
            if (!ai.is_embedding())
                throw std::runtime_error("TYPE_MISMATCH: vector-rerank requires Float32 embedding attribute (dim > 1)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal ids_v = eval_expr(e->elems[3]);
            if (!is_vec_bank(ids_v.bank) || !is_int_bank(ids_v.bank))
                throw std::runtime_error("TYPE_MISMATCH: vector-rerank ids must be integer vector");
            pin_val(ids_v);
            TypedVal qv = eval_expr(e->elems[4]);
            if (!is_vec_bank(qv.bank) || (!is_float_bank(qv.bank) && !is_int_bank(qv.bank)))
                throw std::runtime_error("TYPE_MISMATCH: vector-rerank query must be numeric vector");
            pin_val(qv);
            uint8_t sub = subop::kVECTOR_RERANK_DOT;
            if (e->elems.size() == 7) {
                if (e->elems[5]->kind != SExprKind::Keyword || e->elems[5]->text != ":metric" ||
                    e->elems[6]->kind != SExprKind::Keyword)
                    throw std::runtime_error("PARSE_ERROR: vector-rerank expects :metric :dot|:cosine|:neg-l2|:l2");
                const std::string& m = e->elems[6]->text;
                if (m == ":dot") sub = subop::kVECTOR_RERANK_DOT;
                else if (m == ":cosine") sub = subop::kVECTOR_RERANK_COSINE;
                else if (m == ":neg-l2") sub = subop::kVECTOR_RERANK_NEG_L2_SQ;
                else if (m == ":l2") sub = subop::kVECTOR_RERANK_L2_SQ;
                else throw std::runtime_error("PARSE_ERROR: unknown vector-rerank metric '" + m + "'");
            }
            uint8_t dst_v = alloc_v();
            b.emit_u16(Opcode::OP_VECTOR_RERANK, sub, 0, dst_v, ids_v.reg, qv.reg, 0, dom, ai.attr_id);
            return TypedVal::vec(ValBank::VecF64, dst_v, 0xFFFFu);
        }

        if (head == "lane-init-seeds") {
            if (morsel) throw std::runtime_error("PARSE_ERROR: lane-init-seeds is not allowed inside edge-stream morsel");
            if (e->elems.size() < 3 || e->elems[1]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (lane-init-seeds \"Dom\" id0 ... | vec)");
            uint16_t dom = resolve_domain(e->elems[1]->text);
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            uint8_t seed_v = 0u;
            if (e->elems.size() == 3 && e->elems[2]->kind != SExprKind::Int) {
                TypedVal sv = eval_expr(e->elems[2]);
                if (!is_vec_bank(sv.bank) || !is_int_bank(sv.bank))
                    throw std::runtime_error("TYPE_MISMATCH: lane-init-seeds expects integer vector");
                pin_val(sv);
                seed_v = sv.reg;
            } else {
                size_t n_seeds = e->elems.size() - 2;
                if (n_seeds > 64) throw std::runtime_error("PARSE_ERROR: lane-init-seeds supports at most 64 seeds");
                std::vector<int64_t> seeds(n_seeds);
                for (size_t i = 0; i < n_seeds; ++i) {
                    if (e->elems[i + 2]->kind != SExprKind::Int || e->elems[i + 2]->i_val < 0)
                        throw std::runtime_error("PARSE_ERROR: lane-init-seeds node id must be non-negative int");
                    seeds[i] = e->elems[i + 2]->i_val;
                }
                uint32_t cp_id = b.add_const_pool_vec_u64(seeds);
                seed_v = alloc_pinned_v();
                b.emit(Opcode::OP_LOAD_CONST_POOL, subop::kLOAD_CONST_POOL_VEC, 0, seed_v, 0, 0, 0, cp_id);
            }
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_LANE_INIT_SEEDS, subop::kLANE_INIT_SEEDS_AUTO_WIDTH, 0, dst_f, seed_v, 0, 0, dom, 0);
            return TypedVal::lane_frontier(dst_f, dom);
        }

        if (head == "lane-init-groups") {
            if (morsel) throw std::runtime_error("PARSE_ERROR: lane-init-groups is not allowed inside edge-stream morsel");
            if (e->elems.size() != 4 || e->elems[1]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (lane-init-groups \"Dom\" nodesVec lanesVec)");
            uint16_t dom = resolve_domain(e->elems[1]->text);
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal nv = eval_expr(e->elems[2]);
            if (!is_vec_bank(nv.bank) || !is_int_bank(nv.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-init-groups nodes must be integer vector");
            pin_val(nv);
            TypedVal lv = eval_expr(e->elems[3]);
            if (!is_vec_bank(lv.bank) || !is_int_bank(lv.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-init-groups lanes must be integer vector");
            pin_val(lv);
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_LANE_INIT_GROUPS, subop::kLANE_INIT_GROUPS_GROUPS, 0, dst_f, nv.reg, lv.reg, 0, dom, 0);
            return TypedVal::lane_frontier(dst_f, dom);
        }

        if (head == "lane-walk") {
            if (e->elems.size() < 4 || e->elems[1]->kind != SExprKind::Keyword || e->elems[2]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (lane-walk :fwd|:rev|:both \"REL\" lf [:transitive+|:transitive*])");
            const std::string& dir = e->elems[1]->text;
            if (dir != ":fwd" && dir != ":rev" && dir != ":both")
                throw std::runtime_error("PARSE_ERROR: lane-walk expects :fwd, :rev, or :both");
            RelInfo rel = resolve_rel(e->elems[2]->text);
            if ((dir == ":fwd" || dir == ":both") && snap && rel.rel_idx < snap->relations.size() &&
                snap->relations[rel.rel_idx].csr_row_off_bytes == 0u)
                throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSR");
            if ((dir == ":rev" || dir == ":both") && snap && rel.rel_idx < snap->relations.size() &&
                snap->relations[rel.rel_idx].csc_row_off_bytes == 0u)
                throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSC");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lf = eval_expr(e->elems[3]);
            if (lf.bank != ValBank::LaneFrontier)
                throw std::runtime_error("TYPE_MISMATCH: lane-walk expects LANE_FRONTIER");
            bool trans_plus = false, trans_star = false;
            for (size_t i = 4; i < e->elems.size(); ++i) {
                if (e->elems[i]->kind != SExprKind::Keyword)
                    throw std::runtime_error("PARSE_ERROR: lane-walk option must be keyword");
                if (e->elems[i]->text == ":transitive+") trans_plus = true;
                else if (e->elems[i]->text == ":transitive*") trans_star = true;
                else throw std::runtime_error("PARSE_ERROR: unknown lane-walk option '" + e->elems[i]->text + "'");
            }
            if (trans_plus && trans_star)
                throw std::runtime_error("PARSE_ERROR: lane-walk cannot combine :transitive+ and :transitive*");
            uint16_t exp_src = (dir == ":rev") ? rel.tgt_dom : rel.src_dom;
            uint16_t out_dom = (dir == ":rev") ? rel.src_dom : rel.tgt_dom;
            if ((dir == ":both" || trans_plus || trans_star) && rel.src_dom != rel.tgt_dom)
                throw std::runtime_error("DOMAIN_MISMATCH: lane-walk requires endo relation");
            if (lf.dom_id != exp_src)
                throw std::runtime_error("DOMAIN_MISMATCH: lane-walk source domain mismatch");
            pin_val(lf);
            if (dir == ":both" && trans_plus) {
                uint8_t hop_f = alloc_pinned_f();
                b.emit_u16(Opcode::OP_LANE_WALK, subop::kLANE_WALK_BOTH, 0, hop_f, lf.reg, 0, 0, rel.rel_id, 0);
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_LANE_WALK, subop::kLANE_WALK_BOTH_FIXPOINT_STAR, 0, dst_f, hop_f, 0, 0, rel.rel_id, 0);
                return TypedVal::lane_frontier(dst_f, out_dom);
            }
            uint8_t sub = subop::kLANE_WALK_FWD;
            if (dir == ":fwd") {
                sub = trans_star ? subop::kLANE_WALK_FWD_FIXPOINT_STAR
                    : (trans_plus ? subop::kLANE_WALK_FWD_FIXPOINT_PLUS : subop::kLANE_WALK_FWD);
            } else if (dir == ":rev") {
                sub = trans_star ? subop::kLANE_WALK_REV_FIXPOINT_STAR
                    : (trans_plus ? subop::kLANE_WALK_REV_FIXPOINT_PLUS : subop::kLANE_WALK_REV);
            } else {
                sub = trans_star ? subop::kLANE_WALK_BOTH_FIXPOINT_STAR : subop::kLANE_WALK_BOTH;
            }
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_LANE_WALK, sub, 0, dst_f, lf.reg, 0, 0, rel.rel_id, 0);
            return TypedVal::lane_frontier(dst_f, out_dom);
        }

        if (head == "lane-walk-edge-masked") {
            if (e->elems.size() != 4 || e->elems[1]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (lane-walk-edge-masked \"REL\" lf edgeMaskVec)");
            RelInfo rel = resolve_rel(e->elems[1]->text);
            if (snap && rel.rel_idx < snap->relations.size() &&
                snap->relations[rel.rel_idx].csr_row_off_bytes == 0u)
                throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSR");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lf = eval_expr(e->elems[2]);
            if (lf.bank != ValBank::LaneFrontier || lf.dom_id != rel.src_dom)
                throw std::runtime_error("DOMAIN_MISMATCH: lane-walk-edge-masked frontier mismatch");
            pin_val(lf);
            TypedVal em = eval_expr(e->elems[3]);
            if (!is_vec_bank(em.bank) || !is_int_bank(em.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-walk-edge-masked edge mask must be integer vector");
            pin_val(em);
            uint8_t dst_f = alloc_f();
            b.emit_u16(Opcode::OP_LANE_WALK, subop::kLANE_WALK_FWD_EDGE_MASKED, 0, dst_f, lf.reg, em.reg, 0, rel.rel_id, 0);
            return TypedVal::lane_frontier(dst_f, rel.tgt_dom);
        }

        if (head == "lane-filter-quorum") {
            if (e->elems.size() < 3 || e->elems.size() > 4)
                throw std::runtime_error("PARSE_ERROR: (lane-filter-quorum lf k [:at-least|:exact|:at-most])");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lf = eval_expr(e->elems[1]);
            if (lf.bank != ValBank::LaneFrontier)
                throw std::runtime_error("TYPE_MISMATCH: lane-filter-quorum expects LANE_FRONTIER");
            pin_val(lf);
            uint8_t sub = subop::kLANE_FILTER_QUORUM_AT_LEAST;
            if (e->elems.size() == 4) {
                if (e->elems[3]->kind != SExprKind::Keyword)
                    throw std::runtime_error("PARSE_ERROR: lane-filter-quorum mode must be keyword");
                const std::string& m = e->elems[3]->text;
                if (m == ":at-least") sub = subop::kLANE_FILTER_QUORUM_AT_LEAST;
                else if (m == ":exact") sub = subop::kLANE_FILTER_QUORUM_EXACT;
                else if (m == ":at-most") sub = subop::kLANE_FILTER_QUORUM_AT_MOST_NONZERO;
                else throw std::runtime_error("PARSE_ERROR: unknown lane-filter-quorum mode '" + m + "'");
            }
            if (e->elems[2]->kind == SExprKind::Int) {
                if (e->elems[2]->i_val < 0 || e->elems[2]->i_val > 65535)
                    throw std::runtime_error("PARSE_ERROR: lane-filter-quorum k out of u16 range");
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_LANE_FILTER_QUORUM, sub, 0, dst_f, lf.reg, 0, 0, static_cast<uint16_t>(e->elems[2]->i_val), 0);
                return TypedVal::frontier(dst_f, lf.dom_id);
            }
            TypedVal kv = eval_expr(e->elems[2]);
            if (!is_scalar_bank(kv.bank) || !is_int_bank(kv.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-filter-quorum k must be scalar integer");
            pin_val(kv);
            uint8_t dst_f = alloc_f();
            b.emit(Opcode::OP_LANE_FILTER_QUORUM, sub, FLAG_SCALAR_RHS, dst_f, lf.reg, kv.reg, 0, 0);
            return TypedVal::frontier(dst_f, lf.dom_id);
        }

        if (head == "lane-reduce-and") {
            if (e->elems.size() < 2 || e->elems.size() > 3)
                throw std::runtime_error("PARSE_ERROR: (lane-reduce-and lf [mask])");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lf = eval_expr(e->elems[1]);
            if (lf.bank != ValBank::LaneFrontier)
                throw std::runtime_error("TYPE_MISMATCH: lane-reduce-and expects LANE_FRONTIER");
            pin_val(lf);
            if (e->elems.size() == 3) {
                TypedVal req = eval_expr(e->elems[2]);
                if (!is_scalar_bank(req.bank) || !is_int_bank(req.bank))
                    throw std::runtime_error("TYPE_MISMATCH: lane-reduce-and mask must be scalar integer");
                pin_val(req);
                uint8_t dst_f = alloc_f();
                b.emit(Opcode::OP_LANE_REDUCE_AND, subop::kLANE_REDUCE_AND_REDUCE_AND, FLAG_SCALAR_RHS, dst_f, lf.reg, req.reg, 0, 0);
                return TypedVal::frontier(dst_f, lf.dom_id);
            }
            uint8_t dst_f = alloc_f();
            b.emit(Opcode::OP_LANE_REDUCE_AND, subop::kLANE_REDUCE_AND_REDUCE_AND, 0, dst_f, lf.reg, 0, 0, 0);
            return TypedVal::frontier(dst_f, lf.dom_id);
        }

        if (head == "lane-prune-mask") {
            if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (lane-prune-mask lf mask)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lf = eval_expr(e->elems[1]);
            if (lf.bank != ValBank::LaneFrontier)
                throw std::runtime_error("TYPE_MISMATCH: lane-prune-mask expects LANE_FRONTIER");
            pin_val(lf);
            TypedVal mask = eval_expr(e->elems[2]);
            if (mask.bank == ValBank::LaneFrontier) {
                if (mask.dom_id != lf.dom_id)
                    throw std::runtime_error("DOMAIN_MISMATCH: lane-prune-mask domain mismatch");
                pin_val(mask);
                uint8_t dst_f = alloc_f();
                b.emit(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_AND_NOT_LANES, 0, dst_f, lf.reg, mask.reg, 0, 0);
                return TypedVal::lane_frontier(dst_f, lf.dom_id);
            }
            if (mask.bank == ValBank::ScalarI64 || mask.bank == ValBank::ScalarU64) {
                pin_val(mask);
                uint8_t dst_f = alloc_f();
                b.emit(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_PRUNE_MASK, FLAG_SCALAR_RHS, dst_f, lf.reg, mask.reg, 0, 0);
                return TypedVal::lane_frontier(dst_f, lf.dom_id);
            }
            throw std::runtime_error("TYPE_MISMATCH: lane-prune-mask expects LANE_FRONTIER or scalar integer mask");
        }

        if (head == "lane-keep-mask") {
            if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (lane-keep-mask lf maskScalar)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lf = eval_expr(e->elems[1]);
            if (lf.bank != ValBank::LaneFrontier)
                throw std::runtime_error("TYPE_MISMATCH: lane-keep-mask expects LANE_FRONTIER");
            pin_val(lf);
            TypedVal ms = eval_expr(e->elems[2]);
            if (ms.bank != ValBank::ScalarI64 && ms.bank != ValBank::ScalarU64)
                throw std::runtime_error("TYPE_MISMATCH: lane-keep-mask expects scalar integer mask");
            pin_val(ms);
            uint8_t dst_f = alloc_f();
            b.emit(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_KEEP_MASK, FLAG_SCALAR_RHS, dst_f, lf.reg, ms.reg, 0, 0);
            return TypedVal::lane_frontier(dst_f, lf.dom_id);
        }

        if (head == "lane-extract-lane") {
            if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (lane-extract-lane lf lane)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lf = eval_expr(e->elems[1]);
            if (lf.bank != ValBank::LaneFrontier)
                throw std::runtime_error("TYPE_MISMATCH: lane-extract-lane expects LANE_FRONTIER");
            pin_val(lf);
            if (e->elems[2]->kind == SExprKind::Int) {
                if (e->elems[2]->i_val < 0 || e->elems[2]->i_val >= 64)
                    throw std::runtime_error("PARSE_ERROR: lane-extract-lane index must be in [0, 63]");
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_EXTRACT_LANE, 0, dst_f, lf.reg, 0, 0,
                           static_cast<uint16_t>(e->elems[2]->i_val), 0);
                return TypedVal::frontier(dst_f, lf.dom_id);
            }
            TypedVal lv = eval_expr(e->elems[2]);
            if (!is_scalar_bank(lv.bank) || !is_int_bank(lv.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-extract-lane index must be scalar integer");
            pin_val(lv);
            uint8_t dst_f = alloc_f();
            b.emit(Opcode::OP_LANE_BITWISE, subop::kLANE_BITWISE_EXTRACT_LANE, FLAG_SCALAR_RHS, dst_f, lf.reg, lv.reg, 0, 0);
            return TypedVal::frontier(dst_f, lf.dom_id);
        }

        if (head == "lane-reduce-attr") {
            if (e->elems.size() != 4 || e->elems[3]->kind != SExprKind::Keyword)
                throw std::runtime_error("PARSE_ERROR: (lane-reduce-attr lf vec :sum|:min|:max|:count)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lf = eval_expr(e->elems[1]);
            if (lf.bank != ValBank::LaneFrontier)
                throw std::runtime_error("TYPE_MISMATCH: lane-reduce-attr expects LANE_FRONTIER");
            pin_val(lf);
            TypedVal vec = eval_expr(e->elems[2]);
            if (!is_vec_bank(vec.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-reduce-attr expects vector");
            if (vec.dom_id != 0xFFFFu && vec.dom_id != lf.dom_id)
                throw std::runtime_error("DOMAIN_MISMATCH: lane-reduce-attr vector domain mismatch");
            pin_val(vec);
            const std::string& kind = e->elems[3]->text;
            uint8_t sub = subop::kLANE_REDUCE_ATTR_SUM;
            if (kind == ":sum") sub = subop::kLANE_REDUCE_ATTR_SUM;
            else if (kind == ":min") sub = subop::kLANE_REDUCE_ATTR_MIN;
            else if (kind == ":max") sub = subop::kLANE_REDUCE_ATTR_MAX;
            else if (kind == ":count") sub = subop::kLANE_REDUCE_ATTR_COUNT;
            else throw std::runtime_error("PARSE_ERROR: unknown lane-reduce-attr kind '" + kind + "'");
            if (sub != subop::kLANE_REDUCE_ATTR_COUNT && is_decimal_bank(vec.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-reduce-attr does not support DECIMAL vectors without explicit cast");
            if (sub != subop::kLANE_REDUCE_ATTR_COUNT && !is_float_bank(vec.bank) &&
                !is_int_bank(vec.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-reduce-attr requires numeric vector");
            uint8_t dst_v = alloc_v();
            b.emit(Opcode::OP_LANE_REDUCE_ATTR, sub, 0, dst_v, lf.reg, vec.reg, 0, 0);
            return TypedVal::vec((sub == subop::kLANE_REDUCE_ATTR_COUNT) ? ValBank::VecU64 : ValBank::VecF64, dst_v, 0xFFFFu);
        }

        if (head == "top-k") {
            // (top-k :desc|:asc k vec [:mask f] [:scores])
            if (e->elems.size() < 4 || e->elems[1]->kind != SExprKind::Keyword) {
                throw std::runtime_error("PARSE_ERROR: (top-k :desc|:asc k vec [:mask f] [:scores])");
            }
            const std::string& ord = e->elems[1]->text;
            const bool asc = (ord == ":asc");
            if (!asc && ord != ":desc") {
                throw std::runtime_error("PARSE_ERROR: top-k expects :desc or :asc");
            }
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal vec = eval_expr(e->elems[3]);
            if (!is_vec_bank(vec.bank) || (!is_float_bank(vec.bank) && !is_int_bank(vec.bank) && !is_decimal_bank(vec.bank))) {
                throw std::runtime_error("TYPE_MISMATCH: top-k expects numeric vector");
            }
            pin_val(vec);
            bool has_mask = false;
            TypedVal mask_f{};
            bool scores = false;
            for (size_t i = 4; i < e->elems.size(); ++i) {
                if (e->elems[i]->kind != SExprKind::Keyword) {
                    throw std::runtime_error("PARSE_ERROR: top-k option must be keyword");
                }
                const std::string& kw = e->elems[i]->text;
                if (kw == ":mask") {
                    if (i + 1 >= e->elems.size() || has_mask) {
                        throw std::runtime_error("PARSE_ERROR: malformed top-k :mask option");
                    }
                    mask_f = eval_expr(e->elems[++i]);
                    if (mask_f.bank != ValBank::Frontier) {
                        throw std::runtime_error("TYPE_MISMATCH: top-k :mask expects 1-bit FRONTIER");
                    }
                    if (vec.dom_id != 0xFFFFu && mask_f.dom_id != vec.dom_id) {
                        throw std::runtime_error("DOMAIN_MISMATCH: top-k :mask domain mismatch");
                    }
                    pin_val(mask_f);
                    has_mask = true;
                } else if (kw == ":scores") {
                    scores = true;
                } else {
                    throw std::runtime_error("PARSE_ERROR: unknown top-k option '" + kw + "'");
                }
            }
            if (scores && is_decimal_bank(vec.bank)) {
                throw std::runtime_error("TYPE_MISMATCH: top-k :scores does not support DECIMAL without explicit (cast ... f64)");
            }
            uint8_t sub = scores
                ? (asc ? subop::kTOP_K_ASC_SCORES : subop::kTOP_K_DESC_SCORES)
                : (asc ? subop::kTOP_K_ASC_IDS : subop::kTOP_K_DESC_IDS);
            uint8_t flags = has_mask ? FLAG_MASKED_S3 : 0u;
            uint8_t s3 = has_mask ? mask_f.reg : 0u;
            if (e->elems[2]->kind == SExprKind::Int) {
                if (e->elems[2]->i_val < 0 || e->elems[2]->i_val > 65535) {
                    throw std::runtime_error("PARSE_ERROR: top-k k out of u16 range");
                }
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_TOP_K, sub, flags, dst_v, vec.reg, 0, s3,
                           static_cast<uint16_t>(e->elems[2]->i_val), 0);
                return TypedVal::vec(scores ? ValBank::VecF64 : ValBank::VecU64, dst_v, 0xFFFFu);
            }
            TypedVal kv = eval_expr(e->elems[2]);
            if (!is_scalar_bank(kv.bank) || !is_int_bank(kv.bank)) {
                throw std::runtime_error("TYPE_MISMATCH: top-k k must be scalar integer");
            }
            pin_val(kv);
            uint8_t dst_v = alloc_v();
            b.emit(Opcode::OP_TOP_K, sub, static_cast<uint8_t>(flags | FLAG_SCALAR_RHS),
                   dst_v, vec.reg, kv.reg, s3, 0);
            return TypedVal::vec(scores ? ValBank::VecF64 : ValBank::VecU64, dst_v, 0xFFFFu);
        }

        if (head == "degree") {
            // (degree :fwd|:rev "REL" [frontier])
            if ((e->elems.size() != 3 && e->elems.size() != 4) ||
                e->elems[1]->kind != SExprKind::Keyword || e->elems[2]->kind != SExprKind::String) {
                throw std::runtime_error("PARSE_ERROR: (degree :fwd|:rev \"REL\" [frontier])");
            }
            const std::string& dir = e->elems[1]->text;
            const bool is_rev = (dir == ":rev");
            if (!is_rev && dir != ":fwd") {
                throw std::runtime_error("PARSE_ERROR: degree expects :fwd or :rev");
            }
            RelInfo rel = resolve_rel(e->elems[2]->text);
            if (!is_rev && snap && rel.rel_idx < snap->relations.size() &&
                snap->relations[rel.rel_idx].csr_row_off_bytes == 0u) {
                throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSR");
            }
            if (is_rev && snap && rel.rel_idx < snap->relations.size() &&
                snap->relations[rel.rel_idx].csc_row_off_bytes == 0u) {
                throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSC");
            }
            uint16_t dom = is_rev ? rel.tgt_dom : rel.src_dom;
            if (e->elems.size() == 4) {
                PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                TypedVal f = eval_expr(e->elems[3]);
                if (f.bank != ValBank::Frontier) {
                    throw std::runtime_error("TYPE_MISMATCH: degree frontier argument must be 1-bit FRONTIER");
                }
                if (f.dom_id != dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: degree frontier domain mismatch");
                }
                pin_val(f);
                uint8_t dst_r = alloc_r();
                uint8_t sub = is_rev ? subop::kDEGREE_SUM_REV_R : subop::kDEGREE_SUM_FWD_R;
                b.emit_u16(Opcode::OP_DEGREE, sub, 0, dst_r, f.reg, 0, 0, rel.rel_id, 0);
                return TypedVal::scalar(ValBank::ScalarU64, dst_r);
            }
            uint8_t dst_v = alloc_v();
            uint8_t sub = is_rev ? subop::kDEGREE_VEC_REV_V : subop::kDEGREE_VEC_FWD_V;
            b.emit_u16(Opcode::OP_DEGREE, sub, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
            return TypedVal::vec(ValBank::VecU64, dst_v, dom);
        }

        if (head == "repeat") {
            // (repeat count (var init-expr) body-expr)
            if (morsel) {
                throw std::runtime_error("PARSE_ERROR: repeat is not allowed inside edge-stream morsels");
            }
            if (e->elems.size() != 4 || e->elems[2]->kind != SExprKind::List ||
                e->elems[2]->elems.size() != 2 || e->elems[2]->elems[0]->kind != SExprKind::Symbol) {
                throw std::runtime_error("PARSE_ERROR: (repeat count (var init-expr) body-expr)");
            }
            const std::string& vname = e->elems[2]->elems[0]->text;
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            SpillPinGuard spg(pinned_spill_mask);
            materialize_lazy_vec_params(e->elems[3], /*for_morsel=*/false);
            pin_env(env);
            pin_active_spills();
            TypedVal init_v = eval_expr(e->elems[2]->elems[1]);
            pin_val(init_v);
            TypedVal state_v = init_v;
            state_v.is_const = false;
            state_v.is_null_lit = false;
            state_v.known_empty = false;
            state_v.is_domain_all = false;
            if (is_any_frontier_bank(init_v.bank)) {
                state_v.reg = alloc_pinned_f();
                b.emit(Opcode::OP_MOV, subop::kMOV_F, 0, state_v.reg, init_v.reg, 0, 0, 0);
                mutated_f_mask |= static_cast<uint16_t>(1u << state_v.reg);
            } else if (is_vec_bank(init_v.bank)) {
                state_v.reg = alloc_pinned_v();
                b.emit(Opcode::OP_MOV, subop::kMOV_V, 0, state_v.reg, init_v.reg, 0, 0, 0);
            } else {
                state_v.reg = alloc_pinned_r();
                b.emit(Opcode::OP_MOV, subop::kMOV_R, 0, state_v.reg, init_v.reg, 0, 0, 0);
            }
            uint8_t cnt_r = alloc_pinned_r();
            size_t jcc_skip_pc = static_cast<size_t>(-1);
            if (e->elems[1]->kind == SExprKind::Int) {
                if (e->elems[1]->i_val < 0) throw std::runtime_error("PARSE_ERROR: repeat count must be >= 0");
                emit_const_i64(cnt_r, e->elems[1]->i_val);
                if (e->elems[1]->i_val == 0) {
                    jcc_skip_pc = b.pc();
                    b.emit(Opcode::OP_JCC, subop::kJCC_JFALSE_OR_NULL_R, 0, 0, cnt_r, 0, 0, 0);
                }
            } else {
                PinGuard cnt_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                TypedVal cv = eval_expr(e->elems[1]);
                if (!is_scalar_bank(cv.bank) || !is_int_bank(cv.bank))
                    throw std::runtime_error("TYPE_MISMATCH: repeat count must be scalar integer");
                b.emit(Opcode::OP_MOV, subop::kMOV_R, 0, cnt_r, cv.reg, 0, 0, 0);
                uint8_t zero_r = alloc_pinned_r();
                uint8_t pos_r = alloc_pinned_r();
                emit_const_i64(zero_r, 0);
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_I64, 0, pos_r, zero_r, cnt_r, 0, 0);
                jcc_skip_pc = b.pc();
                b.emit(Opcode::OP_JCC, subop::kJCC_JFALSE_OR_NULL_R, 0, 0, pos_r, 0, 0, 0);
            }
            size_t loop_head = b.pc();
            auto saved_env_rep = env;
            env[vname] = state_v;
            TypedVal next_v{};
            ++loop_depth;
            try {
                next_v = eval_expr(e->elems[3]);
            } catch (...) {
                --loop_depth;
                env = std::move(saved_env_rep);
                throw;
            }
            --loop_depth;
            env = std::move(saved_env_rep);
            if (next_v.bank != state_v.bank || next_v.dom_id != state_v.dom_id ||
                (is_decimal_bank(state_v.bank) &&
                 (next_v.precision != state_v.precision || next_v.scale != state_v.scale)))
                throw std::runtime_error("TYPE_MISMATCH: repeat body type/domain must match loop state");
            uint8_t mov_sub = is_any_frontier_bank(state_v.bank) ? subop::kMOV_F
                            : (is_vec_bank(state_v.bank) ? subop::kMOV_V : subop::kMOV_R);
            b.emit(Opcode::OP_MOV, mov_sub, 0, state_v.reg, next_v.reg, 0, 0, 0);
            size_t decr_pc = b.pc();
            b.emit(Opcode::OP_LOOP_DECR, subop::kLOOP_DECR_DECR, 0, cnt_r, 0, 0, 0,
                   static_cast<uint32_t>(static_cast<int32_t>(loop_head) - static_cast<int32_t>(decr_pc)));
            if (jcc_skip_pc != static_cast<size_t>(-1)) {
                size_t exit_pc = b.pc();
                b.patch_imm32(jcc_skip_pc, static_cast<uint32_t>(exit_pc - jcc_skip_pc));
            }
            return state_v;
        }

        if (head == "fixpoint") {
            // (fixpoint (var init-expr) [:max-iters N] [:eps E] body-expr)
            if (morsel) {
                throw std::runtime_error("PARSE_ERROR: fixpoint is not allowed inside edge-stream morsels");
            }
            if (e->elems.size() < 3 || e->elems[1]->kind != SExprKind::List ||
                e->elems[1]->elems.size() != 2 || e->elems[1]->elems[0]->kind != SExprKind::Symbol) {
                throw std::runtime_error("PARSE_ERROR: (fixpoint (var init-expr) [:max-iters N] [:eps E] body-expr)");
            }
            const std::string& vname = e->elems[1]->elems[0]->text;
            int64_t max_iters = 100;
            double eps = 0.0;
            size_t idx = 2;
            while (idx + 2 < e->elems.size() && e->elems[idx]->kind == SExprKind::Keyword) {
                const std::string& kw = e->elems[idx]->text;
                if (kw == ":max-iters") {
                    if (e->elems[idx + 1]->kind != SExprKind::Int || e->elems[idx + 1]->i_val <= 0)
                        throw std::runtime_error("PARSE_ERROR: :max-iters must be positive int");
                    max_iters = e->elems[idx + 1]->i_val;
                    idx += 2;
                } else if (kw == ":eps") {
                    if (e->elems[idx + 1]->kind == SExprKind::Float) eps = e->elems[idx + 1]->f_val;
                    else if (e->elems[idx + 1]->kind == SExprKind::Int) eps = static_cast<double>(e->elems[idx + 1]->i_val);
                    else throw std::runtime_error("PARSE_ERROR: :eps must be numeric literal");
                    if (!std::isfinite(eps) || eps < 0.0)
                        throw std::runtime_error("PARSE_ERROR: :eps must be finite and >= 0");
                    idx += 2;
                } else {
                    throw std::runtime_error("PARSE_ERROR: unknown fixpoint option '" + kw + "'");
                }
            }
            if (idx + 1 != e->elems.size())
                throw std::runtime_error("PARSE_ERROR: fixpoint expects single body expression");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            SpillPinGuard spg(pinned_spill_mask);
            materialize_lazy_vec_params(e->elems[idx], /*for_morsel=*/false);
            pin_env(env);
            pin_active_spills();
            TypedVal init_v = eval_expr(e->elems[1]->elems[1]);
            pin_val(init_v);
            const bool is_f = is_any_frontier_bank(init_v.bank);
            if (is_decimal_bank(init_v.bank))
                throw std::runtime_error("TYPE_MISMATCH: fixpoint does not support DECIMAL vectors without explicit (cast ... f64)");
            const bool is_v = is_vec_bank(init_v.bank) && (is_float_bank(init_v.bank) || is_int_bank(init_v.bank));
            if (!is_f && !is_v)
                throw std::runtime_error("TYPE_MISMATCH: fixpoint state must be frontier, lane-frontier, or numeric vector");
            TypedVal state_v = init_v;
            state_v.is_const = false;
            state_v.is_null_lit = false;
            state_v.known_empty = false;
            state_v.is_domain_all = false;
            if (is_f) {
                state_v.reg = alloc_pinned_f();
                b.emit(Opcode::OP_MOV, subop::kMOV_F, 0, state_v.reg, init_v.reg, 0, 0, 0);
                mutated_f_mask |= static_cast<uint16_t>(1u << state_v.reg);
            } else {
                state_v.reg = alloc_pinned_v();
                b.emit(Opcode::OP_MOV, subop::kMOV_V, 0, state_v.reg, init_v.reg, 0, 0, 0);
            }
            uint8_t cnt_r = alloc_pinned_r();
            emit_const_i64(cnt_r, max_iters);
            uint8_t eps_r = 0u, l1_r = 0u;
            if (is_v) {
                eps_r = alloc_pinned_r();
                l1_r = alloc_pinned_r();
                emit_const_f64(eps_r, eps);
            }
            size_t loop_head = b.pc();
            auto saved_env_fp = env;
            env[vname] = state_v;
            TypedVal next_v{};
            ++loop_depth;
            try {
                next_v = eval_expr(e->elems[idx]);
            } catch (...) {
                --loop_depth;
                env = std::move(saved_env_fp);
                throw;
            }
            --loop_depth;
            env = std::move(saved_env_fp);
            if (next_v.bank != state_v.bank || next_v.dom_id != state_v.dom_id ||
                (is_decimal_bank(state_v.bank) &&
                 (next_v.precision != state_v.precision || next_v.scale != state_v.scale)))
                throw std::runtime_error("TYPE_MISMATCH: fixpoint body type/domain must match loop state");
            if (is_f) {
                b.emit(Opcode::OP_STABLE_CHECK, subop::kSTABLE_CHECK_FRONTIER_EQ, 0, 0, state_v.reg, next_v.reg, 0, 0);
                b.emit(Opcode::OP_MOV, subop::kMOV_F, 0, state_v.reg, next_v.reg, 0, 0, 0);
            } else {
                b.emit(Opcode::OP_STABLE_CHECK, subop::kSTABLE_CHECK_VEC_L1, 0, l1_r, state_v.reg, next_v.reg, eps_r, 0);
                b.emit(Opcode::OP_MOV, subop::kMOV_V, 0, state_v.reg, next_v.reg, 0, 0, 0);
            }
            size_t jcc_exit_pc = b.pc();
            b.emit(Opcode::OP_JCC, subop::kJCC_JST, 0, 0, 0, 0, 0, 0);
            size_t decr_pc = b.pc();
            b.emit(Opcode::OP_LOOP_DECR, subop::kLOOP_DECR_DECR, 0, cnt_r, 0, 0, 0,
                   static_cast<uint32_t>(static_cast<int32_t>(loop_head) - static_cast<int32_t>(decr_pc)));
            size_t exit_pc = b.pc();
            b.patch_imm32(jcc_exit_pc, static_cast<uint32_t>(exit_pc - jcc_exit_pc));
            return state_v;
        }

        if (head == "fixpoint-multi") {
            // (fixpoint-multi ((v1 init1) ...) [:max-iters N] (step next1 ...) result-expr)
            if (morsel) {
                throw std::runtime_error("PARSE_ERROR: fixpoint-multi is not allowed inside edge-stream morsels");
            }
            if (e->elems.size() < 4 || e->elems[1]->kind != SExprKind::List || e->elems[1]->elems.empty())
                throw std::runtime_error("PARSE_ERROR: (fixpoint-multi ((v1 init1) ...) [:max-iters N] (step next1 ...) result)");
            int64_t max_iters = 100;
            size_t idx = 2;
            if (idx + 2 < e->elems.size() && e->elems[idx]->kind == SExprKind::Keyword &&
                e->elems[idx]->text == ":max-iters") {
                if (e->elems[idx + 1]->kind != SExprKind::Int || e->elems[idx + 1]->i_val <= 0)
                    throw std::runtime_error("PARSE_ERROR: :max-iters must be positive int");
                max_iters = e->elems[idx + 1]->i_val;
                idx += 2;
            }
            if (idx + 2 != e->elems.size() || e->elems[idx]->kind != SExprKind::List ||
                e->elems[idx]->elems.empty() || e->elems[idx]->elems[0]->kind != SExprKind::Symbol ||
                e->elems[idx]->elems[0]->text != "step") {
                throw std::runtime_error("PARSE_ERROR: fixpoint-multi expects (step next1 ...) and result-expr");
            }
            const auto& bindings = e->elems[1]->elems;
            const auto& step_elems = e->elems[idx]->elems;
            if (step_elems.size() != bindings.size() + 1)
                throw std::runtime_error("PARSE_ERROR: fixpoint-multi step count must match binding count");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            SpillPinGuard spg(pinned_spill_mask);
            materialize_lazy_vec_params(e, /*for_morsel=*/false);
            pin_env(env);
            pin_active_spills();
            std::vector<std::string> names;
            std::unordered_set<std::string> seen_names;
            std::vector<TypedVal> states;
            for (const auto& bind : bindings) {
                if (bind->kind != SExprKind::List || bind->elems.size() != 2 ||
                    bind->elems[0]->kind != SExprKind::Symbol)
                    throw std::runtime_error("PARSE_ERROR: malformed fixpoint-multi binding");
                if (!seen_names.insert(bind->elems[0]->text).second)
                    throw std::runtime_error("PARSE_ERROR: duplicate fixpoint-multi binding '" + bind->elems[0]->text + "'");
                names.push_back(bind->elems[0]->text);
                TypedVal iv = eval_expr(bind->elems[1]);
                if (!is_any_frontier_bank(iv.bank))
                    throw std::runtime_error("TYPE_MISMATCH: fixpoint-multi bindings must be frontiers");
                TypedVal sv = iv;
                sv.known_empty = false;
                sv.is_domain_all = false;
                sv.reg = alloc_pinned_f();
                b.emit(Opcode::OP_MOV, subop::kMOV_F, 0, sv.reg, iv.reg, 0, 0, 0);
                mutated_f_mask |= static_cast<uint16_t>(1u << sv.reg);
                states.push_back(sv);
            }
            uint8_t cnt_r = alloc_pinned_r();
            emit_const_i64(cnt_r, max_iters);
            uint8_t chg_r = alloc_pinned_r();
            auto saved_env_multi = env;
            for (size_t i = 0; i < names.size(); ++i) {
                env[names[i]] = states[i];
            }
            auto restore_multi_env = [&]() {
                env = saved_env_multi;
            };
            TypedVal res{};
            try {
                size_t loop_head = b.pc();
                emit_const_i64(chg_r, 0);
                std::vector<TypedVal> nexts;
                {
                    PinGuard pg_step(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                    ++loop_depth;
                    try {
                        for (size_t i = 0; i < names.size(); ++i) {
                            TypedVal nv = eval_expr(step_elems[i + 1]);
                            if (nv.bank != states[i].bank || nv.dom_id != states[i].dom_id)
                                throw std::runtime_error("TYPE_MISMATCH: fixpoint-multi step type/domain mismatch");
                            pin_val(nv);
                            nexts.push_back(nv);
                        }
                    } catch (...) {
                        --loop_depth;
                        throw;
                    }
                    --loop_depth;
                    // Materialize any nexts[j] that aliases an earlier states[k] (k < j) so
                    // sequential OP_MOV.f updates do not clobber live source registers.
                    for (size_t j = 1; j < names.size(); ++j) {
                        bool aliased_earlier = false;
                        for (size_t k = 0; k < j; ++k) {
                            if (nexts[j].reg == states[k].reg) { aliased_earlier = true; break; }
                        }
                        if (aliased_earlier) {
                            uint8_t tmp_f = alloc_pinned_f();
                            b.emit(Opcode::OP_MOV, subop::kMOV_F, 0, tmp_f, nexts[j].reg, 0, 0, 0);
                            nexts[j].reg = tmp_f;
                        }
                    }
                    for (size_t i = 0; i < names.size(); ++i) {
                        b.emit(Opcode::OP_STABLE_CHECK, subop::kSTABLE_CHECK_FRONTIER_EQ, 0, 0, states[i].reg, nexts[i].reg, 0, 0);
                        b.emit(Opcode::OP_MOV, subop::kMOV_F, 0, states[i].reg, nexts[i].reg, 0, 0, 0);
                        size_t jst_pc = b.pc();
                        b.emit(Opcode::OP_JCC, subop::kJCC_JST, 0, 0, 0, 0, 0, 0);
                        emit_const_i64(chg_r, 1);
                        size_t after_chg = b.pc();
                        b.patch_imm32(jst_pc, static_cast<uint32_t>(after_chg - jst_pc));
                    }
                }
                size_t jcc_exit_pc = b.pc();
                b.emit(Opcode::OP_JCC, subop::kJCC_JFALSE_OR_NULL_R, 0, 0, chg_r, 0, 0, 0);
                size_t decr_pc = b.pc();
                b.emit(Opcode::OP_LOOP_DECR, subop::kLOOP_DECR_DECR, 0, cnt_r, 0, 0, 0,
                       static_cast<uint32_t>(static_cast<int32_t>(loop_head) - static_cast<int32_t>(decr_pc)));
                size_t exit_pc = b.pc();
                b.patch_imm32(jcc_exit_pc, static_cast<uint32_t>(exit_pc - jcc_exit_pc));
                res = eval_expr(e->elems[idx + 1]);
            } catch (...) {
                restore_multi_env();
                throw;
            }
            restore_multi_env();
            return res;
        }

        if (head == "implog" || head == "impk") {
            if (morsel) {
                throw std::runtime_error("PARSE_ERROR: embedded " + head + " is not allowed inside edge-stream morsels");
            }
            // Cross-DSL inline splicing: (implog "...") or (impk "...")
            if (e->elems.size() != 2 || e->elems[1]->kind != SExprKind::String) {
                throw std::runtime_error("PARSE_ERROR: (" + head + " \"source\")");
            }
            if (embedded_depth >= kMaxEmbeddedDepth) {
                throw std::runtime_error("PARSE_ERROR: cross-DSL nesting depth exceeds maximum (" +
                                         std::to_string(kMaxEmbeddedDepth) + ")");
            }
            struct DepthGuard {
                size_t& d;
                explicit DepthGuard(size_t& ref) : d(ref) { ++d; }
                ~DepthGuard() { --d; }
            } dg(embedded_depth);

            std::string lowered = (head == "implog")
                ? impulse::datalog::DatalogParser::lower_to_impscm(e->elems[1]->text, snap)
                : impulse::impk::ImpKCompiler::lower_to_impscm(e->elems[1]->text, snap);
            Parser embedded_p{lowered, 0, 0};
            SExprPtr parsed = embedded_p.parse_one();
            embedded_p.expect_eof();
            if (!parsed || parsed->kind != SExprKind::List || parsed->elems.size() < 2 ||
                parsed->elems[0]->kind != SExprKind::Symbol || parsed->elems[0]->text != "query") {
                throw std::runtime_error("PARSE_ERROR: embedded " + head + " did not lower to (query ...)");
            }
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            SpillPinGuard spg(pinned_spill_mask);
            pin_env(env);
            pin_active_spills();

            for (size_t i = 1; i + 1 < parsed->elems.size(); ++i) {
                const auto& f = parsed->elems[i];
                if (f->kind == SExprKind::List && !f->elems.empty() &&
                    f->elems[0]->kind == SExprKind::Symbol && f->elems[0]->text == "param") {
                    declare_param(f, true);
                }
            }
            std::function<SExprPtr(const SExprPtr&)> strip_collect = [&](const SExprPtr& node) -> SExprPtr {
                if (node && node->kind == SExprKind::List && !node->elems.empty() &&
                    node->elems[0]->kind == SExprKind::Symbol) {
                    const std::string& h = node->elems[0]->text;
                    if (h == "let" && node->elems.size() >= 3) {
                        auto copy = std::make_shared<SExpr>(*node);
                        copy->elems.back() = strip_collect(copy->elems.back());
                        return copy;
                    }
                    if (h == "collect" && node->elems.size() >= 4) {
                        return node->elems[3];
                    }
                }
                return node;
            };
            return eval_expr(strip_collect(parsed->elems.back()));
        }

        if (head == "cardinality") {
            if (e->elems.size() != 2) throw std::runtime_error("PARSE_ERROR: (cardinality f)");
            TypedVal f = eval_expr(e->elems[1]);
            if (f.bank != ValBank::Frontier) throw std::runtime_error("TYPE_MISMATCH: cardinality requires frontier");
            uint8_t dst = alloc_r();
            b.emit(Opcode::OP_SET_CARDINALITY, subop::kSET_CARDINALITY_CARD_1BIT, 0, dst, f.reg, 0, 0, 0);
            return TypedVal::scalar(ValBank::ScalarU64, dst);
        }

        if (head == "contains?") {
            if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (contains? f id)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal f = eval_expr(e->elems[1]);
            pin_val(f);
            TypedVal id = eval_expr(e->elems[2]);
            pin_val(id);
            if (f.bank != ValBank::Frontier) throw std::runtime_error("TYPE_MISMATCH: contains? requires frontier");
            if (!is_scalar_bank(id.bank) || !is_int_bank(id.bank))
                throw std::runtime_error("TYPE_MISMATCH: contains? id must be scalar integer");
            if (id.dom_id != 0xFFFFu && id.dom_id != f.dom_id)
                throw std::runtime_error("DOMAIN_MISMATCH: contains? id domain mismatch");
            uint8_t dst = alloc_r();
            b.emit(Opcode::OP_SET_CONTAINS, subop::kSET_CONTAINS_CONTAINS_1BIT, 0, dst, f.reg, id.reg, 0, 0);
            return TypedVal::scalar(ValBank::ScalarBool, dst);
        }

        if (head == "graph-kernel") {
            // (graph-kernel :cc|:kcore|:kcore-frontier|:triangles|:triangles-vec
            //               |:bfs-levels|:bfs-parent|:sssp-delta|:pagerank-pull "REL" ...)
            if (e->elems.size() < 3 || e->elems.size() > 6 ||
                e->elems[1]->kind != SExprKind::Keyword || e->elems[2]->kind != SExprKind::String) {
                throw std::runtime_error("PARSE_ERROR: (graph-kernel :kind \"REL\" ...)");
            }
            const std::string& kind = e->elems[1]->text;
            const std::string& rel_name = e->elems[2]->text;
            RelInfo rel = resolve_rel(rel_name);
            if (rel.src_dom != rel.tgt_dom) {
                throw std::runtime_error("DOMAIN_MISMATCH: graph-kernel requires endo relation '" + rel_name + "'");
            }
            validate_rel_topology(rel, ":fwd");
            if (kind == ":scc") {
                validate_rel_topology(rel, ":rev");
            }
            if (kind == ":bfs-levels" || kind == ":bfs-parent") {
                if (e->elems.size() < 4 || e->elems.size() > 5) {
                    throw std::runtime_error("PARSE_ERROR: (graph-kernel " + kind + " \"REL\" seed-frontier [max-depth])");
                }
                PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                TypedVal seed_f = eval_expr(e->elems[3]);
                pin_val(seed_f);
                if (seed_f.bank != ValBank::Frontier) {
                    throw std::runtime_error("TYPE_MISMATCH: " + kind + " requires frontier seed");
                }
                if (seed_f.dom_id != rel.src_dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: " + kind + " seed domain mismatch");
                }
                uint16_t max_depth = 0u;
                if (e->elems.size() == 5) {
                    if (e->elems[4]->kind != SExprKind::Int || e->elems[4]->i_val < 0 || e->elems[4]->i_val > 65535) {
                        throw std::runtime_error("PARSE_ERROR: " + kind + " max-depth must be u16");
                    }
                    max_depth = static_cast<uint16_t>(e->elems[4]->i_val);
                }
                uint8_t dst_v = alloc_v();
                uint8_t sub = (kind == ":bfs-levels") ? subop::kGRAPH_KERNEL_BFS_LEVELS
                                                      : subop::kGRAPH_KERNEL_BFS_PARENT;
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, sub, 0, dst_v, seed_f.reg, 0, 0, rel.rel_id, max_depth);
                return TypedVal::vec(ValBank::VecI64, dst_v, rel.src_dom);
            }
            if (kind == ":sssp-delta") {
                if (e->elems.size() < 4 || e->elems.size() > 5) {
                    throw std::runtime_error("PARSE_ERROR: (graph-kernel :sssp-delta \"REL\" seed-frontier [\"weight-attr\"])");
                }
                PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                TypedVal seed_f = eval_expr(e->elems[3]);
                pin_val(seed_f);
                if (seed_f.bank != ValBank::Frontier) {
                    throw std::runtime_error("TYPE_MISMATCH: :sssp-delta requires frontier seed");
                }
                if (seed_f.dom_id != rel.src_dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: :sssp-delta seed domain mismatch");
                }
                uint16_t attr_id = 0xFFFFu;
                if (e->elems.size() == 5) {
                    if (e->elems[4]->kind != SExprKind::String) {
                        throw std::runtime_error("PARSE_ERROR: :sssp-delta weight attr must be string");
                    }
                    AttrInfo ai = resolve_edge_attr(rel, e->elems[4]->text);
                    if (!is_numeric_attr(ai)) {
                        throw std::runtime_error("TYPE_MISMATCH: :sssp-delta weight attr must be numeric");
                    }
                    attr_id = ai.attr_id;
                }
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_SSSP_DELTA, 0, dst_v, seed_f.reg, 0, 0,
                           rel.rel_id, attr_id);
                return TypedVal::vec(ValBank::VecF64, dst_v, rel.src_dom);
            }
            if (kind == ":pagerank-pull") {
                if (e->elems.size() < 4 || e->elems.size() > 5) {
                    throw std::runtime_error("PARSE_ERROR: (graph-kernel :pagerank-pull \"REL\" damping [iters])");
                }
                PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                TypedVal damp_r = eval_expr(e->elems[3]);
                pin_val(damp_r);
                if (damp_r.bank != ValBank::ScalarF64) {
                    throw std::runtime_error("TYPE_MISMATCH: :pagerank-pull requires f64 damping scalar");
                }
                uint16_t iters = 20u;
                if (e->elems.size() == 5) {
                    if (e->elems[4]->kind != SExprKind::Int || e->elems[4]->i_val < 0 || e->elems[4]->i_val > 65535) {
                        throw std::runtime_error("PARSE_ERROR: :pagerank-pull iters must be u16");
                    }
                    iters = static_cast<uint16_t>(e->elems[4]->i_val);
                }
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_PAGERANK_PULL, 0, dst_v, damp_r.reg, 0, 0,
                           rel.rel_id, iters);
                return TypedVal::vec(ValBank::VecF64, dst_v, rel.src_dom);
            }
            if (kind == ":cc") {
                if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (graph-kernel :cc \"REL\") takes no extra args");
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_CC_AFFOREST, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":kcore") {
                if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (graph-kernel :kcore \"REL\") takes no extra args");
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_KCORE_NUMS, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":kcore-frontier") {
                if (e->elems.size() > 4) throw std::runtime_error("PARSE_ERROR: (graph-kernel :kcore-frontier \"REL\" [k])");
                uint16_t k_arg = 0u;
                if (e->elems.size() == 4) {
                    if (e->elems[3]->kind != SExprKind::Int || e->elems[3]->i_val < 0 || e->elems[3]->i_val > 65535) {
                        throw std::runtime_error("PARSE_ERROR: :kcore-frontier k must be u16");
                    }
                    k_arg = static_cast<uint16_t>(e->elems[3]->i_val);
                }
                uint8_t dst_f = alloc_f();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_KCORE_FRONTIER, 0, dst_f, 0, 0, 0,
                           rel.rel_id, k_arg);
                return TypedVal::frontier(dst_f, rel.src_dom);
            }
            if (kind == ":triangles") {
                if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (graph-kernel :triangles \"REL\") takes no extra args");
                uint8_t dst_r = alloc_r();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_TRI_COUNT_TOTAL, 0, dst_r, 0, 0, 0,
                           rel.rel_id, 0);
                return TypedVal::scalar(ValBank::ScalarU64, dst_r);
            }
            if (kind == ":triangles-vec") {
                if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (graph-kernel :triangles-vec \"REL\") takes no extra args");
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_TRI_COUNT_VEC, 0, dst_v, 0, 0, 0,
                           rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":scc") {
                if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (graph-kernel :scc \"REL\") takes no extra args");
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_SCC_FB_COLOR, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":topo-sort") {
                if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (graph-kernel :topo-sort \"REL\") takes no extra args");
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_TOPO_SORT, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":lpa") {
                if (e->elems.size() > 4) throw std::runtime_error("PARSE_ERROR: (graph-kernel :lpa \"REL\" [iters])");
                uint16_t iters = 10u;
                if (e->elems.size() == 4) {
                    if (e->elems[3]->kind != SExprKind::Int || e->elems[3]->i_val < 0 || e->elems[3]->i_val > 65535) {
                        throw std::runtime_error("PARSE_ERROR: :lpa iters must be u16");
                    }
                    iters = static_cast<uint16_t>(e->elems[3]->i_val);
                }
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_LPA, 0, dst_v, 0, 0, 0, rel.rel_id, iters);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":msf-boruvka") {
                if (e->elems.size() > 4) throw std::runtime_error("PARSE_ERROR: (graph-kernel :msf-boruvka \"REL\" [\"weight-attr\"])");
                uint16_t attr_id = 0xFFFFu;
                if (e->elems.size() == 4) {
                    if (e->elems[3]->kind != SExprKind::String) {
                        throw std::runtime_error("PARSE_ERROR: :msf-boruvka weight attr must be string");
                    }
                    AttrInfo ai = resolve_edge_attr(rel, e->elems[3]->text);
                    if (!is_numeric_attr(ai)) {
                        throw std::runtime_error("TYPE_MISMATCH: :msf-boruvka weight attr must be numeric");
                    }
                    attr_id = ai.attr_id;
                }
                uint8_t dst_r = alloc_r();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_MSF_BORUVKA, 0, dst_r, 0, 0, 0, rel.rel_id, attr_id);
                return TypedVal::scalar(ValBank::ScalarF64, dst_r);
            }
            if (kind == ":ppr-acl") {
                if (e->elems.size() < 5 || e->elems.size() > 6) {
                    throw std::runtime_error("PARSE_ERROR: (graph-kernel :ppr-acl \"REL\" seed-frontier alpha [eps-exp])");
                }
                PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                TypedVal seed_f = eval_expr(e->elems[3]);
                pin_val(seed_f);
                TypedVal alpha_r = eval_expr(e->elems[4]);
                pin_val(alpha_r);
                if (seed_f.bank != ValBank::Frontier || seed_f.dom_id != rel.src_dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: :ppr-acl seed frontier mismatch");
                }
                if (alpha_r.bank != ValBank::ScalarF64) {
                    throw std::runtime_error("TYPE_MISMATCH: :ppr-acl alpha must be f64");
                }
                uint16_t eps_exp = 4u;
                if (e->elems.size() == 6) {
                    if (e->elems[5]->kind != SExprKind::Int || e->elems[5]->i_val < 0 || e->elems[5]->i_val > 12) {
                        throw std::runtime_error("PARSE_ERROR: :ppr-acl eps-exp must be 0..12");
                    }
                    eps_exp = static_cast<uint16_t>(e->elems[5]->i_val);
                }
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_PPR_ACL, 0, dst_v, seed_f.reg, alpha_r.reg, 0,
                           rel.rel_id, eps_exp);
                return TypedVal::vec(ValBank::VecF64, dst_v, rel.src_dom);
            }
            if (kind == ":link-pred-cn" || kind == ":link-pred-jaccard") {
                if (e->elems.size() != 4) {
                    throw std::runtime_error("PARSE_ERROR: (graph-kernel " + kind + " \"REL\" seed-node-id)");
                }
                PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                TypedVal src_r = eval_expr(e->elems[3]);
                pin_val(src_r);
                if (src_r.bank != ValBank::ScalarI64 && src_r.bank != ValBank::ScalarU64) {
                    throw std::runtime_error("TYPE_MISMATCH: " + kind + " requires integer node id");
                }
                if (src_r.dom_id != 0xFFFFu && src_r.dom_id != rel.src_dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: " + kind + " seed node id domain mismatch");
                }
                uint8_t dst_v = alloc_v();
                uint8_t sub = (kind == ":link-pred-cn") ? subop::kGRAPH_KERNEL_LINK_PRED_CN
                                                        : subop::kGRAPH_KERNEL_LINK_PRED_JACCARD;
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, sub, 0, dst_v, src_r.reg, 0, 0, rel.rel_id, 0);
                return TypedVal::vec((kind == ":link-pred-cn") ? ValBank::VecU64 : ValBank::VecF64, dst_v, rel.src_dom);
            }
            throw std::runtime_error("PARSE_ERROR: unknown graph-kernel kind '" + kind + "'");
        }

        if (head == "load-node-attr") {
            if (e->elems.size() != 3 || e->elems[1]->kind != SExprKind::String || e->elems[2]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (load-node-attr \"Dom\" \"attr\")");
            uint16_t dom = resolve_domain(e->elems[1]->text);
            AttrInfo ai = resolve_node_attr(dom, e->elems[2]->text);
            if (ai.is_embedding()) {
                throw std::runtime_error("TYPE_MISMATCH: embedding attribute '" + e->elems[2]->text +
                                         "' cannot be loaded as a 1D vector; use vector-ann-search, vector-rerank, or vector-pool");
            }
            uint8_t dst_v = alloc_v();
            b.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0, dst_v, 0, 0, 0, dom, ai.attr_id);
            if (ai.is_decimal()) {
                return TypedVal::vec_decimal(dst_v, dom, ai.precision, ai.scale);
            }
            return TypedVal::vec(attr_type_to_vec_bank(ai), dst_v, dom);
        }

        if (head == "vec-fill") {
            if (e->elems.size() != 4 || e->elems[1]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (vec-fill \"Dom\" type val)");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            uint16_t dom = resolve_domain(e->elems[1]->text);
            TypeSpec ts = parse_scalar_type_spec(e->elems[2]);
            TypedVal init_val = eval_expr(e->elems[3]);
            pin_val(init_val);
            uint8_t dst_v = alloc_pinned_v();
            uint8_t sub = subop::kVEC_INIT_DOM_I64;
            switch (ts.scalar_bank) {
                case ValBank::ScalarI64:
                case ValBank::ScalarDecimal: sub = subop::kVEC_INIT_DOM_I64; break;
                case ValBank::ScalarU64: sub = subop::kVEC_INIT_DOM_U64; break;
                case ValBank::ScalarF64: sub = subop::kVEC_INIT_DOM_F64; break;
                case ValBank::ScalarBool: sub = subop::kVEC_INIT_DOM_BOOL_3VL; break;
                default: throw std::runtime_error("TYPE_MISMATCH: unsupported vec-fill type");
            }
            if (!is_scalar_bank(init_val.bank)) {
                throw std::runtime_error("TYPE_MISMATCH: vec-fill requires scalar initial value");
            }
            if (ts.scalar_bank == ValBank::ScalarDecimal) {
                TypedVal dv = ensure_decimal(init_val, "vec-fill");
                if (dv.is_const && dv.const_val == 0LL) {
                    b.emit_u16(Opcode::OP_VEC_INIT, sub, 0, dst_v, 0, 0, 0, dom, 0);
                } else {
                    TypedVal cast_val = eval_cast(dv, ts);
                    b.emit_u16(Opcode::OP_VEC_INIT, sub, FLAG_SCALAR_RHS, dst_v, 0, cast_val.reg, 0, dom, 0);
                }
                return TypedVal::vec_decimal(dst_v, dom, ts.precision, ts.scale);
            }
            if (!init_val.is_null_lit &&
                ((ts.scalar_bank == ValBank::ScalarF64 && !is_float_bank(init_val.bank)) ||
                 ((ts.scalar_bank == ValBank::ScalarI64 || ts.scalar_bank == ValBank::ScalarU64) && !is_int_bank(init_val.bank)) ||
                 (ts.scalar_bank == ValBank::ScalarBool && !is_bool_bank(init_val.bank)))) {
                throw std::runtime_error("TYPE_MISMATCH: vec-fill initial value type mismatch");
            }
            b.emit_u16(Opcode::OP_VEC_INIT, sub, FLAG_SCALAR_RHS, dst_v, 0, init_val.reg, 0, dom, 0);
            ValBank vb = ValBank::VecI64;
            if (ts.scalar_bank == ValBank::ScalarU64) vb = ValBank::VecU64;
            else if (ts.scalar_bank == ValBank::ScalarF64) vb = ValBank::VecF64;
            else if (ts.scalar_bank == ValBank::ScalarBool) vb = ValBank::VecBool;
            return TypedVal::vec(vb, dst_v, dom);
        }

        if (head == "node-filter") return eval_node_filter(e);
        if (head == "index-scan") return eval_index_scan(e);
        if (head == "edge-stream") return eval_edge_stream(e);

        if (head == "edge-attr") {
            if (!morsel) throw std::runtime_error("PARSE_ERROR: edge-attr only valid inside edge-stream");
            if (e->elems.size() != 3 || e->elems[1]->kind != SExprKind::Symbol || e->elems[2]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (edge-attr edge \"attr\")");
            if (e->elems[1]->text != morsel->edge_var) {
                throw std::runtime_error("UNBOUND_SYMBOL: edge-attr expects morsel edge cursor '" +
                                         morsel->edge_var + "', got '" + e->elems[1]->text + "'");
            }
            AttrInfo ai = resolve_edge_attr(morsel->rel, e->elems[2]->text);
            if (ai.is_embedding()) {
                throw std::runtime_error("TYPE_MISMATCH: embedding edge attribute '" + e->elems[2]->text +
                                         "' cannot be gathered as a 1D vector");
            }
            uint8_t dst_v = alloc_v();
            b.emit_u16(Opcode::OP_GATHER_EDGE_ATTR, subop::kGATHER_EDGE_ATTR_VEC, 0,
                       dst_v, 10u, 0, 0, morsel->rel.rel_id, ai.attr_id);
            if (ai.is_decimal()) {
                return TypedVal::vec_decimal(dst_v, morsel->rel.tgt_dom, ai.precision, ai.scale);
            }
            return TypedVal::vec(attr_type_to_vec_bank(ai), dst_v, morsel->rel.tgt_dom);
        }

        if (head == "attr") {
            if (e->elems.size() != 3 || e->elems[2]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (attr cursor \"attr\")");
            const std::string& cursor = e->elems[1]->text;
            if (!morsel && !node_filter_var.empty() && cursor == node_filter_var) {
                AttrInfo ai = resolve_node_attr(node_filter_dom, e->elems[2]->text);
                if (ai.is_embedding()) {
                    throw std::runtime_error("TYPE_MISMATCH: embedding attribute '" + e->elems[2]->text +
                                             "' cannot be compared or loaded as a 1D vector; use vector-ann-search or vector-rerank");
                }
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_LOAD_COLUMN, subop::kLOAD_COLUMN_NODE_ATTR, 0,
                           dst_v, 0, 0, 0, node_filter_dom, ai.attr_id);
                if (ai.is_decimal()) {
                    return TypedVal::vec_decimal(dst_v, node_filter_dom, ai.precision, ai.scale);
                }
                return TypedVal::vec(attr_type_to_vec_bank(ai), dst_v, node_filter_dom);
            }
            if (!morsel) throw std::runtime_error("PARSE_ERROR: attr only valid inside edge-stream/node-filter");
            uint8_t idx_v = 0;
            uint16_t dom_id = 0;
            if (cursor == morsel->src_var) {
                idx_v = 8u;
                dom_id = morsel->rel.src_dom;
            } else if (cursor == morsel->tgt_var) {
                idx_v = 9u;
                dom_id = morsel->rel.tgt_dom;
            } else {
                throw std::runtime_error("UNBOUND_SYMBOL: unknown morsel cursor '" + cursor + "'");
            }
            AttrInfo ai = resolve_node_attr(dom_id, e->elems[2]->text);
            if (ai.is_embedding()) {
                throw std::runtime_error("TYPE_MISMATCH: embedding attribute '" + e->elems[2]->text +
                                         "' cannot be gathered as a 1D vector in edge-stream");
            }
            uint8_t dst_v = alloc_v();
            b.emit_u16(Opcode::OP_GATHER_NODE_ATTR, subop::kGATHER_NODE_ATTR_VEC, 0,
                       dst_v, idx_v, 0, 0, dom_id, ai.attr_id);
            if (ai.is_decimal()) {
                return TypedVal::vec_decimal(dst_v, dom_id, ai.precision, ai.scale);
            }
            return TypedVal::vec(attr_type_to_vec_bank(ai), dst_v, dom_id);
        }

        if (head == "and" || head == "or") {
            if (e->elems.size() < 3) {
                throw std::runtime_error("PARSE_ERROR: (" + head + " a b ...) requires at least 2 operands");
            }
            TypedVal acc = eval_expr(e->elems[1]);
            for (size_t i = 2; i < e->elems.size(); ++i) {
                PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                pin_val(acc);
                TypedVal rhs = eval_expr(e->elems[i]);
                pin_val(rhs);
                const bool l_vec = (acc.bank == ValBank::VecBool);
                const bool r_vec = (rhs.bank == ValBank::VecBool);
                const bool l_sc = (acc.bank == ValBank::ScalarBool || acc.is_null_lit);
                const bool r_sc = (rhs.bank == ValBank::ScalarBool || rhs.is_null_lit);
                if (l_vec && r_vec) {
                    if (!morsel && acc.dom_id != rhs.dom_id) {
                        throw std::runtime_error("DOMAIN_MISMATCH: boolean vector op domain mismatch");
                    }
                    uint8_t dst = alloc_dst_v(&acc, &rhs, pg.saved_v);
                    uint8_t sub = (head == "and") ? subop::kVEC_3VL_OP_AND : subop::kVEC_3VL_OP_OR;
                    b.emit(Opcode::OP_VEC_3VL_OP, sub, 0, dst, acc.reg, rhs.reg, 0, 0);
                    acc = TypedVal::vec(ValBank::VecBool, dst, acc.dom_id);
                } else if (l_vec && r_sc) {
                    uint8_t dst = alloc_dst_v(&acc, nullptr, pg.saved_v);
                    uint8_t sub = (head == "and") ? subop::kVEC_3VL_OP_AND : subop::kVEC_3VL_OP_OR;
                    b.emit(Opcode::OP_VEC_3VL_OP, sub, FLAG_SCALAR_RHS, dst, acc.reg, rhs.reg, 0, 0);
                    acc = TypedVal::vec(ValBank::VecBool, dst, acc.dom_id);
                } else if (l_sc && r_vec) {
                    uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
                    uint8_t sub = (head == "and") ? subop::kVEC_3VL_OP_AND : subop::kVEC_3VL_OP_OR;
                    b.emit(Opcode::OP_VEC_3VL_OP, sub, FLAG_SCALAR_RHS, dst, rhs.reg, acc.reg, 0, 0);
                    acc = TypedVal::vec(ValBank::VecBool, dst, rhs.dom_id);
                } else if (l_sc && r_sc) {
                    if (acc.bank == ValBank::ScalarBool && rhs.bank == ValBank::ScalarBool &&
                        acc.is_const && rhs.is_const && !acc.is_null_lit && !rhs.is_null_lit) {
                        bool res = (head == "and")
                            ? (acc.const_val != 0LL && rhs.const_val != 0LL)
                            : (acc.const_val != 0LL || rhs.const_val != 0LL);
                        uint8_t dst = alloc_dst_r(&acc, &rhs, pg.saved_r);
                        emit_const_i64(dst, res ? 1LL : 0LL);
                        acc = TypedVal::const_bool(dst, res);
                    } else {
                        uint8_t dst = alloc_dst_r(&acc, &rhs, pg.saved_r);
                        uint8_t sub = (head == "and") ? subop::kSCALAR_3VL_AND : subop::kSCALAR_3VL_OR;
                        const_builder().emit(Opcode::OP_SCALAR_3VL, sub, 0, dst, acc.reg, rhs.reg, 0, 0);
                        note_hoisted_r(dst);
                        acc = TypedVal::scalar(ValBank::ScalarBool, dst);
                    }
                } else {
                    throw std::runtime_error("TYPE_MISMATCH: " + head + " expects BOOL vectors or scalars, got " +
                                             val_bank_name(acc.bank) + " and " + val_bank_name(rhs.bank));
                }
            }
            return acc;
        }

        if (head == "not") {
            if (e->elems.size() != 2) {
                throw std::runtime_error("PARSE_ERROR: (not expr) requires 1 operand");
            }
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal v = eval_expr(e->elems[1]);
            pin_val(v);
            if (v.bank == ValBank::VecBool) {
                uint8_t dst = alloc_dst_v(&v, nullptr, pg.saved_v);
                b.emit(Opcode::OP_VEC_3VL_OP, subop::kVEC_3VL_OP_NOT, 0, dst, v.reg, 0, 0, 0);
                return TypedVal::vec(ValBank::VecBool, dst, v.dom_id);
            }
            if (v.bank == ValBank::ScalarBool || v.is_null_lit) {
                uint8_t dst = alloc_dst_r(&v, nullptr, pg.saved_r);
                const_builder().emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_NOT, 0, dst, v.reg, 0, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::scalar(ValBank::ScalarBool, dst);
            }
            throw std::runtime_error(std::string("TYPE_MISMATCH: not expects BOOL vector or scalar, got ") +
                                     val_bank_name(v.bank));
        }

        if (head == "vec-at") {
            if (!morsel) throw std::runtime_error("PARSE_ERROR: vec-at only valid inside edge-stream");
            if (e->elems.size() != 3 || e->elems[2]->kind != SExprKind::Symbol) {
                throw std::runtime_error("PARSE_ERROR: (vec-at outer-vec cursor)");
            }
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal vec = eval_expr(e->elems[1]);
            if (!is_vec_bank(vec.bank)) {
                throw std::runtime_error("TYPE_MISMATCH: vec-at expects vector");
            }
            if (vec.reg >= 8u) {
                throw std::runtime_error("REGISTER_EXHAUSTION: vec-at source vector must be in V0..V7 inside edge-stream");
            }
            pin_val(vec);
            const std::string& cursor = e->elems[2]->text;
            int idx_v = (cursor == morsel->src_var) ? 8 : ((cursor == morsel->tgt_var) ? 9 : -1);
            if (idx_v < 0) throw std::runtime_error("UNBOUND_SYMBOL: unknown morsel cursor '" + cursor + "'");
            uint16_t va_cursor_dom = (idx_v == 9) ? morsel->rel.tgt_dom : morsel->rel.src_dom;
            if (vec.dom_id != 0xFFFFu && vec.dom_id != va_cursor_dom) {
                throw std::runtime_error("DOMAIN_MISMATCH: vec-at vector domain does not match cursor domain");
            }
            uint8_t dst_v = alloc_v();
            b.emit(Opcode::OP_GATHER_VEC, subop::kGATHER_VEC_GATHER, 0,
                   dst_v, vec.reg, static_cast<uint8_t>(idx_v), 0, 0);
            return is_decimal_bank(vec.bank)
                ? TypedVal::vec_decimal(dst_v, vec.dom_id, vec.precision, vec.scale)
                : TypedVal::vec(vec.bank, dst_v, vec.dom_id);
        }

        if (head == "reduce") {
            if (e->elems.size() != 3 &&
                !(e->elems.size() == 5 && e->elems[3]->kind == SExprKind::Keyword && e->elems[3]->text == ":mask")) {
                throw std::runtime_error("PARSE_ERROR: (reduce :kind v [:mask f])");
            }
            PinGuard pg_red(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            const std::string& kind = e->elems[1]->text;
            TypedVal v = eval_expr(e->elems[2]);
            if (!is_vec_bank(v.bank)) throw std::runtime_error("TYPE_MISMATCH: reduce expects vector");
            pin_val(v);
            uint8_t flags = 0;
            uint8_t mask_f = 0;
            if (e->elems.size() == 5) {
                TypedVal mf = eval_expr(e->elems[4]);
                if (mf.bank != ValBank::Frontier || mf.dom_id != v.dom_id) {
                    throw std::runtime_error("DOMAIN_MISMATCH: reduce :mask frontier mismatch");
                }
                pin_val(mf);
                flags = FLAG_MASKED_S3;
                mask_f = mf.reg;
            }
            if (v.bank == ValBank::VecDecimal) {
                if (kind == ":sum") {
                    uint8_t dst = alloc_r();
                    b.emit(Opcode::OP_VEC_REDUCE, subop::kVEC_REDUCE_SUM_I64_CHK, flags, dst, v.reg, 0, mask_f, 0);
                    return TypedVal::decimal(dst, 18u, v.scale);
                }
                if (kind == ":min" || kind == ":max") {
                    // Exact signed 64-bit integer min/max loop over active valid lanes (no f64 precision loss > 2^53)
                    bool is_min = (kind == ":min");
                    PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                    pin_v(v);
                    uint8_t r_acc = alloc_pinned_r();
                    uint8_t r_idx = alloc_pinned_r();
                    uint8_t r_len = alloc_pinned_r();
                    uint8_t r_one = alloc_pinned_r();
                    uint8_t r_cur = alloc_pinned_r();
                    uint8_t r_tmp = alloc_pinned_r();

                    b.emit(Opcode::OP_LOAD_CONST, subop::kLOAD_CONST_NULL, 0, r_acc, 0, 0, 0, 0);
                    b.emit_load_const_i64(r_idx, 0LL);
                    b.emit_load_const_i64(r_one, 1LL);
                    b.emit(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_LEN, 0, r_len, v.reg, 0, 0, 0);

                    size_t loop_pc = b.pc();
                    b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_I64, 0, r_tmp, r_idx, r_len, 0, 0);
                    size_t jcc_end_pc = b.emit(Opcode::OP_JCC, 7u, 0, 0, r_tmp, 0, 0, 0);

                    bool has_mask = (flags & FLAG_MASKED_S3) != 0u;
                    size_t jcc_skip_mask_pc = 0;
                    if (has_mask) {
                        b.emit(Opcode::OP_SET_CONTAINS, subop::kSET_CONTAINS_CONTAINS_1BIT, 0,
                               r_tmp, mask_f, r_idx, 0, 0);
                        jcc_skip_mask_pc = b.emit(Opcode::OP_JCC, 7u, 0, 0, r_tmp, 0, 0, 0);
                    }

                    b.emit(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_GET, 0, r_cur, v.reg, r_idx, 0, 0);
                    b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_IS_NULL, 0, r_tmp, r_cur, 0, 0, 0);
                    size_t jcc_skip_null_pc = b.emit(Opcode::OP_JCC, 6u, 0, 0, r_tmp, 0, 0, 0);

                    b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_IS_NULL, 0, r_tmp, r_acc, 0, 0, 0);
                    size_t jcc_take_first_pc = b.emit(Opcode::OP_JCC, 6u, 0, 0, r_tmp, 0, 0, 0);

                    if (is_min) {
                        b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_I64, 0, r_tmp, r_cur, r_acc, 0, 0);
                    } else {
                        b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_I64, 0, r_tmp, r_acc, r_cur, 0, 0);
                    }
                    size_t jcc_not_better_pc = b.emit(Opcode::OP_JCC, 7u, 0, 0, r_tmp, 0, 0, 0);

                    size_t take_pc = b.pc();
                    b.patch_imm32(jcc_take_first_pc, static_cast<uint32_t>(take_pc - jcc_take_first_pc));
                    b.emit(Opcode::OP_MOV, subop::kMOV_R, 0, r_acc, r_cur, 0, 0, 0);

                    size_t next_pc = b.pc();
                    if (has_mask) {
                        b.patch_imm32(jcc_skip_mask_pc, static_cast<uint32_t>(next_pc - jcc_skip_mask_pc));
                    }
                    b.patch_imm32(jcc_skip_null_pc, static_cast<uint32_t>(next_pc - jcc_skip_null_pc));
                    b.patch_imm32(jcc_not_better_pc, static_cast<uint32_t>(next_pc - jcc_not_better_pc));
                    b.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_ADD, 0, r_idx, r_idx, r_one, 0, 0);
                    size_t jmp_loop_pc = b.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
                    b.patch_imm32(jmp_loop_pc, static_cast<uint32_t>(static_cast<int32_t>(loop_pc) - static_cast<int32_t>(jmp_loop_pc)));

                    size_t end_pc = b.pc();
                    b.patch_imm32(jcc_end_pc, static_cast<uint32_t>(end_pc - jcc_end_pc));
                    return TypedVal::decimal(r_acc, v.precision, v.scale);
                }
                if (kind == ":count-valid") {
                    uint8_t dst = alloc_r();
                    b.emit(Opcode::OP_VEC_REDUCE, subop::kVEC_REDUCE_COUNT_VALID, flags, dst, v.reg, 0, mask_f, 0);
                    return TypedVal::scalar(ValBank::ScalarU64, dst);
                }
                if (kind == ":avg" || kind == ":mean") {
                    uint32_t saved_pin = pinned_r_mask;
                    uint8_t r_sum = alloc_pinned_r();
                    uint8_t r_cnt = alloc_pinned_r();
                    b.emit(Opcode::OP_VEC_REDUCE, subop::kVEC_REDUCE_SUM_I64_CHK, flags, r_sum, v.reg, 0, mask_f, 0);
                    b.emit(Opcode::OP_VEC_REDUCE, subop::kVEC_REDUCE_COUNT_VALID, flags, r_cnt, v.reg, 0, mask_f, 0);
                    uint8_t dst = alloc_r();
                    pinned_r_mask = saved_pin;
                    b.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_DIV_SAFE, 0,
                           dst, r_sum, r_cnt, 0, 0);
                    return TypedVal::decimal(dst, 18u, v.scale);
                }
                throw std::runtime_error("TYPE_MISMATCH: unsupported decimal reduction '" + kind + "'");
            }
            uint8_t rsub = subop::kVEC_REDUCE_SUM;
            if (kind == ":sum") rsub = subop::kVEC_REDUCE_SUM;
            else if (kind == ":min") rsub = subop::kVEC_REDUCE_MIN;
            else if (kind == ":max") rsub = subop::kVEC_REDUCE_MAX;
            else if (kind == ":count-valid") rsub = subop::kVEC_REDUCE_COUNT_VALID;
            else if (kind == ":mean" || kind == ":avg") rsub = subop::kVEC_REDUCE_MEAN;
            else throw std::runtime_error("PARSE_ERROR: unknown reduce kind '" + kind + "'");
            if (rsub != subop::kVEC_REDUCE_COUNT_VALID && (is_str_bank(v.bank) || is_bool_bank(v.bank))) {
                throw std::runtime_error("TYPE_MISMATCH: numeric reduce '" + kind + "' invalid on " +
                                         val_bank_name(v.bank));
            }
            uint8_t dst = alloc_r();
            b.emit(Opcode::OP_VEC_REDUCE, rsub, flags, dst, v.reg, 0, mask_f, 0);
            return TypedVal::scalar((kind == ":count-valid") ? ValBank::ScalarU64 : ValBank::ScalarF64, dst);
        }

        if (head == "abs" || head == "neg") {
            if (e->elems.size() != 2) throw std::runtime_error("PARSE_ERROR: unary op requires 1 operand");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal v = eval_expr(e->elems[1]);
            pin_val(v);
            if (is_decimal_bank(v.bank)) {
                if (is_scalar_bank(v.bank)) {
                    uint8_t dst = alloc_dst_r(&v, nullptr, pg.saved_r);
                    uint8_t sub = (head == "abs") ? subop::kSCALAR_DECIMAL_ALU_ABS_CHK
                                                  : subop::kSCALAR_DECIMAL_ALU_NEG_CHK;
                    const_builder().emit(Opcode::OP_SCALAR_DECIMAL_ALU, sub, 0, dst, v.reg, 0, 0, 0);
                    note_hoisted_r(dst);
                    return TypedVal::decimal(dst, v.precision, v.scale);
                }
                uint8_t dst = alloc_dst_v(&v, nullptr, pg.saved_v);
                uint8_t sub = (head == "abs") ? subop::kVEC_DECIMAL_ALU_ABS_CHK
                                              : subop::kVEC_DECIMAL_ALU_NEG_CHK;
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, sub, 0, dst, v.reg, 0, 0, 0);
                return TypedVal::vec_decimal(dst, v.dom_id, v.precision, v.scale);
            }
            if (v.bank == ValBank::ScalarI64) {
                uint8_t dst = alloc_dst_r(&v, nullptr, pg.saved_r);
                uint8_t sub = (head == "abs") ? subop::kSCALAR_DECIMAL_ALU_ABS_CHK
                                              : subop::kSCALAR_DECIMAL_ALU_NEG_CHK;
                const_builder().emit(Opcode::OP_SCALAR_DECIMAL_ALU, sub, 0, dst, v.reg, 0, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::scalar(ValBank::ScalarI64, dst);
            }
            if (v.bank == ValBank::ScalarF64) {
                uint8_t dst = alloc_dst_r(&v, nullptr, pg.saved_r);
                uint8_t sub = (head == "abs") ? subop::kSCALAR_FP_ALU_ABS : subop::kSCALAR_FP_ALU_NEG;
                const_builder().emit(Opcode::OP_SCALAR_FP_ALU, sub, 0, dst, v.reg, 0, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::scalar(ValBank::ScalarF64, dst);
            }
            if (v.bank == ValBank::VecI64) {
                uint8_t dst = alloc_dst_v(&v, nullptr, pg.saved_v);
                uint8_t sub = (head == "abs") ? subop::kVEC_DECIMAL_ALU_ABS_CHK
                                              : subop::kVEC_DECIMAL_ALU_NEG_CHK;
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, sub, 0, dst, v.reg, 0, 0, 0);
                return TypedVal::vec(ValBank::VecI64, dst, v.dom_id);
            }
            if (v.bank == ValBank::VecF64) {
                uint8_t dst = alloc_dst_v(&v, nullptr, pg.saved_v);
                uint8_t sub = (head == "abs") ? subop::kVEC_MATH_ARITH_ABS : subop::kVEC_MATH_ARITH_NEG;
                b.emit(Opcode::OP_VEC_MATH_ARITH, sub, 0, dst, v.reg, 0, 0, 0);
                return TypedVal::vec(ValBank::VecF64, dst, v.dom_id);
            }
            throw std::runtime_error("TYPE_MISMATCH: " + head + " unsupported on " + val_bank_name(v.bank));
        }

        if (head == "log" || head == "exp" || head == "sqrt") {
            if (e->elems.size() != 2) throw std::runtime_error("PARSE_ERROR: unary math requires 1 operand");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal v = eval_expr(e->elems[1]);
            pin_val(v);
            if (is_decimal_bank(v.bank)) {
                throw std::runtime_error("TYPE_MISMATCH: transcendental math '" + head +
                                         "' forbids DECIMAL; use (cast expr f64)");
            }
            if (v.bank == ValBank::VecF64) {
                uint8_t dst = alloc_dst_v(&v, nullptr, pg.saved_v);
                if (head == "sqrt") {
                    b.emit(Opcode::OP_VEC_MATH_ARITH, subop::kVEC_MATH_ARITH_SQRT, 0, dst, v.reg, 0, 0, 0);
                } else {
                    uint8_t esub = (head == "log") ? subop::kVEC_MATH_EXP_LOG_LOG : subop::kVEC_MATH_EXP_LOG_EXP;
                    b.emit(Opcode::OP_VEC_MATH_EXP_LOG, esub, 0, dst, v.reg, 0, 0, 0);
                }
                return TypedVal::vec(ValBank::VecF64, dst, v.dom_id);
            }
            if (v.bank == ValBank::ScalarF64 && head == "sqrt") {
                uint8_t dst = alloc_dst_r(&v, nullptr, pg.saved_r);
                const_builder().emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_SQRT, 0, dst, v.reg, 0, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::scalar(ValBank::ScalarF64, dst);
            }
            throw std::runtime_error("TYPE_MISMATCH: " + head + " requires f64 vector, got " + val_bank_name(v.bank));
        }

        if (head == "+" || head == "-" || head == "*" || head == "/" || head == "safe-div") {
            if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: arithmetic requires 2 operands");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lhs = eval_expr(e->elems[1]);
            pin_val(lhs);
            TypedVal rhs = eval_expr(e->elems[2]);
            pin_val(rhs);
            if (is_decimal_bank(lhs.bank) || is_decimal_bank(rhs.bank)) {
                return eval_decimal_binary(head, lhs, rhs, pg.saved_r, pg.saved_v);
            }
            if (is_any_frontier_bank(lhs.bank) || is_any_frontier_bank(rhs.bank) ||
                is_str_bank(lhs.bank) || is_str_bank(rhs.bank) ||
                is_bool_bank(lhs.bank) || is_bool_bank(rhs.bank)) {
                throw std::runtime_error("TYPE_MISMATCH: arithmetic operator '" + head + "' invalid on " +
                                         val_bank_name(lhs.bank) + " and " + val_bank_name(rhs.bank));
            }
            bool li = is_int_bank(lhs.bank);
            bool ri = is_int_bank(rhs.bank);
            bool lf = is_float_bank(lhs.bank);
            bool rf = is_float_bank(rhs.bank);
            if ((li && rf) || (lf && ri)) {
                throw std::runtime_error("TYPE_MISMATCH: implicit int/float mixing forbidden; use (cast ...)");
            }
            if (!is_vec_bank(lhs.bank) && !is_vec_bank(rhs.bank)) {
                const bool is_div = (head == "/" || head == "safe-div");
                if (li && ri && is_div) {
                    check_int_signedness_compat(lhs.bank, lhs.is_const, lhs.const_val,
                                                rhs.bank, rhs.is_const, rhs.const_val, "scalar division");
                }
                uint8_t dst = alloc_dst_r(&lhs, &rhs, pg.saved_r);
                auto& sb = const_builder();
                if (li && ri) {
                    const bool both_u64 = (lhs.bank == ValBank::ScalarU64 && rhs.bank == ValBank::ScalarU64);
                    const bool any_u64 = (lhs.bank == ValBank::ScalarU64 || rhs.bank == ValBank::ScalarU64);
                    const bool out_u64 = is_div ? any_u64 : both_u64;
                    uint8_t asub = subop::kSCALAR_INT_ALU_ADD;
                    if (head == "-") asub = subop::kSCALAR_INT_ALU_SUB;
                    else if (head == "*") asub = subop::kSCALAR_INT_ALU_MUL;
                    else if (is_div)
                        asub = any_u64 ? subop::kSCALAR_INT_ALU_DIV_U : subop::kSCALAR_INT_ALU_DIV_S;
                    sb.emit(Opcode::OP_SCALAR_INT_ALU, asub, 0, dst, lhs.reg, rhs.reg, 0, 0);
                    if (out_u64 && asub != subop::kSCALAR_INT_ALU_DIV_U) {
                        // Ensure runtime r_type[dst] is SCALAR_U64 (ADD/SUB/MUL write SCALAR_I64 per ISA)
                        sb.emit(Opcode::OP_SCALAR_INT_ALU, subop::kSCALAR_INT_ALU_SHR_U, 0, dst, dst, 0, 1, 0u);
                    }
                    note_hoisted_r(dst);
                    return TypedVal::scalar(out_u64 ? ValBank::ScalarU64 : ValBank::ScalarI64, dst);
                }
                uint8_t fsub = subop::kSCALAR_FP_ALU_ADD;
                if (head == "-") fsub = subop::kSCALAR_FP_ALU_SUB;
                else if (head == "*") fsub = subop::kSCALAR_FP_ALU_MUL;
                else if (head == "/" || head == "safe-div") fsub = subop::kSCALAR_FP_ALU_DIV;
                sb.emit(Opcode::OP_SCALAR_FP_ALU, fsub, 0, dst, lhs.reg, rhs.reg, 0, 0);
                note_hoisted_r(dst);
                return TypedVal::scalar(ValBank::ScalarF64, dst);
            }
            bool l_vec = is_vec_bank(lhs.bank);
            bool r_vec = is_vec_bank(rhs.bank);
            if (!morsel && l_vec && r_vec && lhs.dom_id != rhs.dom_id) {
                throw std::runtime_error("DOMAIN_MISMATCH: vector arithmetic domain mismatch");
            }
            uint16_t out_dom = l_vec ? lhs.dom_id : rhs.dom_id;
            if (li && ri) {
                check_int_signedness_compat(lhs.bank, lhs.is_const, lhs.const_val,
                                            rhs.bank, rhs.is_const, rhs.const_val, "vector arithmetic");
            }
            // Signed 64-bit integer vector arithmetic: preserve exact TAG_I64 via
            // OP_VEC_DECIMAL_ALU (MORSEL_BODY_OK, zero f64 coercion / precision loss).
            if (li && ri && lhs.bank != ValBank::VecU64 && rhs.bank != ValBank::VecU64 &&
                lhs.bank != ValBank::ScalarU64 && rhs.bank != ValBank::ScalarU64) {
                if (head == "/" || head == "safe-div") {
                    throw std::runtime_error(
                        "TYPE_MISMATCH: truncating integer vector division ('" + head +
                        "') is not supported directly on i64 vectors; cast operands to f64 or (decimal P S)");
                }
                uint8_t isub = subop::kVEC_DECIMAL_ALU_ADD_CHK;
                if (head == "-") isub = subop::kVEC_DECIMAL_ALU_SUB_CHK;
                else if (head == "*") isub = subop::kVEC_DECIMAL_ALU_MUL_CHK;
                if (l_vec && r_vec) {
                    uint8_t dst = alloc_dst_v(&lhs, &rhs, pg.saved_v);
                    b.emit(Opcode::OP_VEC_DECIMAL_ALU, isub, 0, dst, lhs.reg, rhs.reg, 0, 0);
                    return TypedVal::vec(ValBank::VecI64, dst, out_dom);
                }
                if (l_vec) {
                    uint8_t dst = alloc_dst_v(&lhs, nullptr, pg.saved_v);
                    b.emit(Opcode::OP_VEC_DECIMAL_ALU, isub, FLAG_SCALAR_RHS, dst, lhs.reg, rhs.reg, 0, 0);
                    return TypedVal::vec(ValBank::VecI64, dst, out_dom);
                }
                if (head == "+" || head == "*") {
                    uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
                    b.emit(Opcode::OP_VEC_DECIMAL_ALU, isub, FLAG_SCALAR_RHS, dst, rhs.reg, lhs.reg, 0, 0);
                    return TypedVal::vec(ValBank::VecI64, dst, out_dom);
                }
                if (head == "-") {
                    PinGuard pg_sub(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                    pin_v(rhs);
                    pin_r(lhs);
                    uint8_t v_lhs = alloc_pinned_v();
                    if (!morsel && out_dom != 0xFFFFu) {
                        b.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_I64, FLAG_SCALAR_RHS, v_lhs, 0, lhs.reg, 0, out_dom, 0);
                    } else {
                        // Exact morsel/domainless broadcast of lhs matching rhs->length & validity without negating INT64_MIN:
                        // v_lhs = (rhs - rhs) + lhs
                        b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_SUB_CHK, 0, v_lhs, rhs.reg, rhs.reg, 0, 0);
                        b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_ADD_CHK, FLAG_SCALAR_RHS, v_lhs, v_lhs, lhs.reg, 0, 0);
                    }
                    uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
                    b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_SUB_CHK, 0, dst, v_lhs, rhs.reg, 0, 0);
                    return TypedVal::vec(ValBank::VecI64, dst, out_dom);
                }
            }
            if (morsel && (lhs.bank == ValBank::VecU64 || rhs.bank == ValBank::VecU64)) {
                throw std::runtime_error("TYPE_MISMATCH: arithmetic on u64 vectors is not supported inside edge-stream morsels; cast to f64 or i64");
            }
            uint8_t msub = subop::kVEC_MATH_ARITH_ADD;
            if (head == "-") msub = subop::kVEC_MATH_ARITH_SUB;
            else if (head == "*") msub = subop::kVEC_MATH_ARITH_MUL;
            else if (head == "/" || head == "safe-div") msub = subop::kVEC_MATH_ARITH_DIV;
            // OP_VEC_MATH_ARITH always writes kVecTagF64 and expects F64 scalar operands (FLAG_SCALAR_RHS).
            ValBank out_bank = ValBank::VecF64;
            auto ensure_f64_scalar_reg = [&](const TypedVal& sv) -> uint8_t {
                if (is_float_bank(sv.bank)) return sv.reg;
                if (sv.bank == ValBank::ScalarU64) {
                    uint8_t fr = emit_u64_to_f64_scalar(sv.reg);
                    if (fr < 16u) pinned_r_mask |= (1u << fr);
                    return fr;
                }
                uint8_t fr = alloc_pinned_r();
                const_builder().emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_I64_TO_F64, 0, fr, sv.reg, 0, 0, 0);
                note_hoisted_r(fr);
                return fr;
            };
            if (l_vec && r_vec) {
                uint8_t dst = alloc_dst_v(&lhs, &rhs, pg.saved_v);
                b.emit(Opcode::OP_VEC_MATH_ARITH, msub, 0, dst, lhs.reg, rhs.reg, 0, 0);
                return TypedVal::vec(out_bank, dst, out_dom);
            }
            if (l_vec) {
                uint8_t sr = ensure_f64_scalar_reg(rhs);
                uint8_t dst = alloc_dst_v(&lhs, nullptr, pg.saved_v);
                b.emit(Opcode::OP_VEC_MATH_ARITH, msub, FLAG_SCALAR_RHS, dst, lhs.reg, sr, 0, 0);
                return TypedVal::vec(out_bank, dst, out_dom);
            }
            // scalar <op> vec
            uint8_t sl = ensure_f64_scalar_reg(lhs);
            if (head == "+" || head == "*") {
                uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
                b.emit(Opcode::OP_VEC_MATH_ARITH, msub, FLAG_SCALAR_RHS, dst, rhs.reg, sl, 0, 0);
                return TypedVal::vec(out_bank, dst, out_dom);
            }
            // Non-commutative scalar - vec: rewrite as (vec * -1.0) + scalar so it works on unbound vectors & morsels
            if (head == "-") {
                PinGuard pg_sub(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                pin_v(rhs);
                uint8_t neg_one_r = alloc_pinned_r();
                emit_const_f64(neg_one_r, -1.0);
                uint8_t neg_v = alloc_pinned_v();
                b.emit(Opcode::OP_VEC_MATH_ARITH, subop::kVEC_MATH_ARITH_MUL, FLAG_SCALAR_RHS, neg_v, rhs.reg, neg_one_r, 0, 0);
                uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
                b.emit(Opcode::OP_VEC_MATH_ARITH, subop::kVEC_MATH_ARITH_ADD, FLAG_SCALAR_RHS, dst, neg_v, sl, 0, 0);
                return TypedVal::vec(out_bank, dst, out_dom);
            }
            // Non-commutative scalar / vec: requires domain-bound vector outside morsels for OP_VEC_INIT
            if (morsel) {
                throw std::runtime_error("PARSE_ERROR: scalar / vector division is not supported inside edge-stream morsels");
            }
            if (out_dom == 0xFFFFu) {
                throw std::runtime_error("DOMAIN_MISMATCH: scalar / vector division requires domain-bound vector");
            }
            PinGuard pg_bcast(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            pin_v(rhs);
            uint8_t v_lhs = alloc_pinned_v();
            b.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_F64, FLAG_SCALAR_RHS, v_lhs, 0, sl, 0, out_dom, 0);
            uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
            b.emit(Opcode::OP_VEC_MATH_ARITH, msub, 0, dst, v_lhs, rhs.reg, 0, 0);
            return TypedVal::vec(out_bank, dst, out_dom);
        }

        if (head == "=" || head == "!=" || head == "<" || head == "<=" || head == ">" || head == ">=") {
            if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: comparison requires 2 operands");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal lhs = eval_expr(e->elems[1]);
            pin_val(lhs);
            TypedVal rhs = eval_expr(e->elems[2]);
            pin_val(rhs);
            return eval_comparison(head, lhs, rhs);
        }

        if (head == "cast") {
            if (e->elems.size() != 3) throw std::runtime_error("PARSE_ERROR: (cast expr T)");
            TypedVal v = eval_expr(e->elems[1]);
            TypeSpec target = parse_scalar_type_spec(e->elems[2]);
            return eval_cast(v, target);
        }

        if (head == "collect") {
            if (loop_depth > 0 || morsel) {
                throw std::runtime_error("PARSE_ERROR: collect is not allowed inside repeat, fixpoint, or edge-stream");
            }
            if ((e->elems.size() != 4 && e->elems.size() != 6) ||
                e->elems[1]->kind != SExprKind::Keyword || e->elems[2]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (collect :kind \"name\" expr [:mask f])");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            std::string kind = e->elems[1]->text;
            const std::string& cname = e->elems[2]->text;
            TypedVal v = eval_expr(e->elems[3]);
            pin_val(v);
            if (kind == ":auto") {
                if (v.bank == ValBank::Frontier) {
                    kind = ":frontier-bitset";
                } else if (is_vec_bank(v.bank)) {
                    kind = ":vec";
                } else if (is_scalar_bank(v.bank)) {
                    kind = ":scalar";
                } else {
                    throw std::runtime_error("TYPE_MISMATCH: cannot collect LANE_FRONTIER directly; extract or reduce first");
                }
            } else if (kind == ":frontier-bitset" || kind == ":frontier-ids") {
                if (v.bank != ValBank::Frontier) {
                    throw std::runtime_error("TYPE_MISMATCH: collect " + kind + " requires 1-bit FRONTIER");
                }
            } else if (kind == ":vec") {
                if (!is_vec_bank(v.bank)) {
                    throw std::runtime_error("TYPE_MISMATCH: collect :vec requires vector");
                }
            } else if (kind == ":scalar") {
                if (!is_scalar_bank(v.bank)) {
                    throw std::runtime_error("TYPE_MISMATCH: collect :scalar requires scalar");
                }
            } else {
                throw std::runtime_error("PARSE_ERROR: unknown collect kind '" + kind + "'");
            }
            uint8_t flags = 0;
            uint8_t mask_f = 0;
            uint8_t src_reg = v.reg;
            if (e->elems.size() == 6) {
                if (e->elems[4]->kind != SExprKind::Keyword || e->elems[4]->text != ":mask") {
                    throw std::runtime_error("PARSE_ERROR: collect only accepts :mask option");
                }
                if (kind == ":scalar") {
                    throw std::runtime_error("PARSE_ERROR: collect :mask is not supported on :scalar");
                }
                TypedVal mf = eval_expr(e->elems[5]);
                if (mf.bank != ValBank::Frontier) {
                    throw std::runtime_error("TYPE_MISMATCH: collect :mask requires 1-bit FRONTIER");
                }
                if (v.dom_id != 0xFFFFu && mf.dom_id != v.dom_id) {
                    throw std::runtime_error("DOMAIN_MISMATCH: collect :mask domain mismatch");
                }
                pin_val(mf);
                if (kind == ":frontier-bitset" || kind == ":frontier-ids") {
                    uint8_t masked_f = alloc_pinned_f();
                    b.emit(Opcode::OP_SET_OP, subop::kSET_OP_INTERSECT, 0, masked_f, v.reg, mf.reg, 0, 0);
                    src_reg = masked_f;
                } else {
                    flags = FLAG_MASKED_S3;
                    mask_f = mf.reg;
                }
            }
            uint16_t slot = output_slot++;
            output_names.push_back(cname);
            std::string ckind = (!kind.empty() && kind[0] == ':') ? kind.substr(1) : kind;
            output_schema.push_back(v.to_output_meta(cname, ckind));
            if (kind == ":frontier-bitset") {
                b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_BITSET, flags, 0, src_reg, 0, mask_f, slot, 0);
            } else if (kind == ":frontier-ids") {
                b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, flags, 0, src_reg, 0, mask_f, slot, 0);
            } else if (kind == ":vec") {
                b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, flags, 0, src_reg, 0, mask_f, slot, 0);
            } else {
                b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, flags, 0, src_reg, 0, mask_f, slot, 0);
            }
            return v;
        }

        throw std::runtime_error("PARSE_ERROR: unsupported ImpScheme v0.11 form '" + head + "'");
    }
