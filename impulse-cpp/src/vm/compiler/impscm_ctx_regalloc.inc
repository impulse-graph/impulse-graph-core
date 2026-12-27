// ImpScheme v0.11 CompilerCtx state, schema resolution, param binding, and register allocator
    const impulse_snapshot_t* snap = nullptr;
    uint64_t opt_flags = kOPT_DEFAULT;
    uint8_t next_r = 0;
    int loop_depth = 0;
    uint8_t next_f = 0;
    uint8_t next_v = 0;
    VmProgramBuilder b;

    bool has_opt(uint64_t f) const noexcept { return (opt_flags & f) != 0ULL; }
    uint32_t next_param_id = 0;
    uint16_t output_slot = 0;
    uint32_t pinned_r_mask = 0;
    uint32_t pinned_f_mask = 0;
    uint32_t pinned_v_mask = 0;
    uint16_t mutated_f_mask = 0u;

    std::unordered_map<std::string, TypedVal> env;
    std::unordered_map<std::string, uint32_t> param_map;
    std::vector<ParamMeta> param_schema;
    std::vector<std::string> output_names;
    std::vector<OutputColumnMeta> output_schema;
    std::unique_ptr<MorselScope> morsel;
    std::string node_filter_var;
    uint16_t node_filter_dom = 0;
    static constexpr size_t kMaxEmbeddedDepth = 8u;
    size_t embedded_depth = 0u;
    std::unordered_map<std::string, TypedVal> param_types;

    // RAII rollback for known_empty dry-run predicate validation so zero instructions,
    // registers, spill slots, const-pool entries, output slots, or params leak.
    struct DryRunRollback {
        CompilerCtx& ctx;
        std::unordered_map<std::string, TypedVal> saved_env;
        uint16_t saved_spill;
        uint16_t saved_pinned_spill;
        uint32_t saved_pinned_r;
        uint32_t saved_pinned_f;
        uint32_t saved_pinned_v;
        uint16_t saved_mutated_f;
        uint8_t saved_next_r;
        uint8_t saved_next_f;
        uint8_t saved_next_v;
        size_t saved_pc;
        size_t saved_cp;
        uint16_t saved_output_slot;
        size_t saved_output_names_sz;
        size_t saved_output_schema_sz;
        std::unordered_map<std::string, uint32_t> saved_param_map;
        std::vector<ParamMeta> saved_param_schema;
        std::unordered_map<std::string, TypedVal> saved_param_types;
        uint32_t saved_next_param_id;

        explicit DryRunRollback(CompilerCtx& c)
            : ctx(c),
              saved_env(c.env),
              saved_spill(c.used_spill_mask),
              saved_pinned_spill(c.pinned_spill_mask),
              saved_pinned_r(c.pinned_r_mask),
              saved_pinned_f(c.pinned_f_mask),
              saved_pinned_v(c.pinned_v_mask),
              saved_mutated_f(c.mutated_f_mask),
              saved_next_r(c.next_r),
              saved_next_f(c.next_f),
              saved_next_v(c.next_v),
              saved_pc(c.b.pc()),
              saved_cp(c.b.const_pool().size()),
              saved_output_slot(c.output_slot),
              saved_output_names_sz(c.output_names.size()),
              saved_output_schema_sz(c.output_schema.size()),
              saved_param_map(c.param_map),
              saved_param_schema(c.param_schema),
              saved_param_types(c.param_types),
              saved_next_param_id(c.next_param_id) {}

        ~DryRunRollback() {
            ctx.env = std::move(saved_env);
            ctx.used_spill_mask = saved_spill;
            ctx.pinned_spill_mask = saved_pinned_spill;
            ctx.pinned_r_mask = saved_pinned_r;
            ctx.pinned_f_mask = saved_pinned_f;
            ctx.pinned_v_mask = saved_pinned_v;
            ctx.mutated_f_mask = saved_mutated_f;
            ctx.next_r = saved_next_r;
            ctx.next_f = saved_next_f;
            ctx.next_v = saved_next_v;
            ctx.b.truncate_to(saved_pc);
            ctx.b.truncate_const_pool_to(saved_cp);
            ctx.output_slot = saved_output_slot;
            if (ctx.output_names.size() > saved_output_names_sz) ctx.output_names.resize(saved_output_names_sz);
            if (ctx.output_schema.size() > saved_output_schema_sz) ctx.output_schema.resize(saved_output_schema_sz);
            ctx.param_map = std::move(saved_param_map);
            ctx.param_schema = std::move(saved_param_schema);
            ctx.param_types = std::move(saved_param_types);
            ctx.next_param_id = saved_next_param_id;
        }
    };

    void validate_rel_topology(const RelInfo& rel, const std::string& dir) const {
        if (!snap || rel.rel_idx >= snap->relations.size()) return;
        const auto& r = snap->relations[rel.rel_idx];
        if ((dir == ":fwd" || dir == ":both") && r.csr_row_off_bytes == 0u) {
            throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSR");
        }
        if ((dir == ":rev" || dir == ":both") && r.csc_row_off_bytes == 0u) {
            throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel.name + "' lacks CSC");
        }
    }

    void pin_active_spills() noexcept {
        for (const auto& kv : env) {
            if (kv.second.is_spilled && kv.second.spill_slot < 16u) {
                pinned_spill_mask |= static_cast<uint16_t>(1u << kv.second.spill_slot);
            }
        }
    }

    void materialize_lazy_vec_params(const SExprPtr& scope_expr = nullptr, bool for_morsel = false) {
        std::unordered_map<std::string, size_t> refs;
        if (scope_expr) record_symbol_last_use(scope_expr, 1u, refs);
        const bool has_barrier = (refs.find("__imp_barrier__") != refs.end());
        std::vector<std::pair<uint32_t, std::string>> to_mat;
        for (const auto& kv : env) {
            if (!kv.second.is_lazy_param) continue;
            if (!scope_expr || has_barrier || refs.find(kv.first) != refs.end()) {
                to_mat.push_back({kv.second.lazy_param_id, kv.first});
            }
        }
        std::sort(to_mat.begin(), to_mat.end());
        for (const auto& item : to_mat) {
            TypedVal& tv = env[item.second];
            if (!tv.is_lazy_param) continue;
            uint8_t vreg = 0u;
            if (for_morsel) {
                const uint32_t busy = live_v_mask() | pinned_v_mask;
                int found = -1;
                for (uint8_t cand = 0u; cand < 8u; ++cand) {
                    if ((busy & (1u << cand)) == 0u) { found = cand; break; }
                }
                if (found < 0 && !has_barrier) {
                    for (auto& okv : env) {
                        if (!okv.second.is_spilled && !okv.second.is_lazy_param &&
                            is_vec_bank(okv.second.bank) && okv.second.reg < 8u &&
                            (pinned_v_mask & (1u << okv.second.reg)) == 0u &&
                            refs.find(okv.first) == refs.end()) {
                            const uint8_t cand_reg = okv.second.reg;
                            bool alias_in_refs = false;
                            for (const auto& akv : env) {
                                if (!akv.second.is_spilled && !akv.second.is_lazy_param &&
                                    is_vec_bank(akv.second.bank) && akv.second.reg == cand_reg &&
                                    refs.find(akv.first) != refs.end()) {
                                    alias_in_refs = true;
                                    break;
                                }
                            }
                            if (alias_in_refs) continue;
                            int slot = alloc_spill_slot();
                            if (slot >= 0) {
                                b.emit_u16(Opcode::OP_SPILL, 2u, 0, 0, cand_reg, 0, 0, static_cast<uint16_t>(slot), 0);
                                for (auto& akv : env) {
                                    if (!akv.second.is_spilled && !akv.second.is_lazy_param &&
                                        is_vec_bank(akv.second.bank) && akv.second.reg == cand_reg) {
                                        akv.second.is_spilled = true;
                                        akv.second.spill_slot = static_cast<uint8_t>(slot);
                                        akv.second.reg = 0xFFu;
                                    }
                                }
                                found = cand_reg;
                                break;
                            }
                        }
                    }
                }
                if (found < 0) {
                    throw std::runtime_error("REGISTER_EXHAUSTION: no free V0..V7 register for lazy vector param '" +
                                             item.second + "' in edge-stream morsel");
                }
                vreg = static_cast<uint8_t>(found);
            } else {
                vreg = alloc_v();
            }
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, vreg, 0, 0, 0,
                       tv.lazy_param_id, tv.lazy_param_tag);
            tv.reg = vreg;
            tv.is_lazy_param = false;
            if (for_morsel || std::popcount(static_cast<uint32_t>(pinned_v_mask & 0xFFFFu)) < 12) {
                pin_v(tv);
            }
        }
    }

    void declare_param(const SExprPtr& form, bool allow_existing = false) {
        if (form->elems.size() != 3 || form->elems[1]->kind != SExprKind::Param) {
            throw std::runtime_error("PARSE_ERROR: malformed (param $name Type)");
        }
        const std::string& pname = form->elems[1]->text;
        const auto& ty = form->elems[2];
        const bool already_exists = (param_map.count(pname) > 0);
        if (already_exists && !allow_existing) {
            throw std::runtime_error("PARSE_ERROR: duplicate param declaration '" + pname + "'");
        }

        // Parse requested param type spec upfront so existing params are strictly type/domain checked
        enum class PKind { ID, FRONTIER, LANE_FRONTIER, VEC, DECIMAL, SCALAR };
        PKind pk = PKind::SCALAR;
        ValBank vb = ValBank::ScalarI64;
        uint16_t dom = 0xFFFFu;
        uint16_t tag = static_cast<uint16_t>(ScalarType::SCALAR_I64);
        uint16_t prec = 0u;
        uint8_t scale = 0u;
        std::string ptype = "I64";

        if (ty->kind == SExprKind::List && ty->elems.size() == 2 &&
            ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "id" &&
            ty->elems[1]->kind == SExprKind::String) {
            pk = PKind::ID;
            dom = resolve_domain(ty->elems[1]->text);
            vb = ValBank::ScalarU64;
            tag = static_cast<uint16_t>(ScalarType::SCALAR_U64);
            ptype = "ID";
        } else if (ty->kind == SExprKind::List && ty->elems.size() == 2 &&
                   ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "frontier" &&
                   ty->elems[1]->kind == SExprKind::String) {
            pk = PKind::FRONTIER;
            dom = resolve_domain(ty->elems[1]->text);
            vb = ValBank::Frontier;
            ptype = "FRONTIER";
        } else if (ty->kind == SExprKind::List && ty->elems.size() == 2 &&
                   ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "lane-frontier" &&
                   ty->elems[1]->kind == SExprKind::String) {
            pk = PKind::LANE_FRONTIER;
            dom = resolve_domain(ty->elems[1]->text);
            vb = ValBank::LaneFrontier;
            ptype = "LANE_FRONTIER";
        } else if (ty->kind == SExprKind::List &&
                   (ty->elems.size() == 2 || ty->elems.size() == 3) &&
                   ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "vec") {
            pk = PKind::VEC;
            std::string elem_sym;
            if (ty->elems.size() == 2) {
                if (ty->elems[1]->kind != SExprKind::Symbol) {
                    throw std::runtime_error("PARSE_ERROR: malformed (vec elem_type [\"Domain\"])");
                }
                elem_sym = ty->elems[1]->text;
            } else {
                if (ty->elems[1]->kind == SExprKind::Symbol && ty->elems[2]->kind == SExprKind::String) {
                    elem_sym = ty->elems[1]->text;
                    dom = resolve_domain(ty->elems[2]->text);
                } else if (ty->elems[1]->kind == SExprKind::String && ty->elems[2]->kind == SExprKind::Symbol) {
                    dom = resolve_domain(ty->elems[1]->text);
                    elem_sym = ty->elems[2]->text;
                } else {
                    throw std::runtime_error("PARSE_ERROR: malformed (vec elem_type \"Domain\")");
                }
            }
            if (elem_sym == "f32" || elem_sym == "f64") {
                vb = ValBank::VecF64; tag = 3u; ptype = (elem_sym == "f32") ? "VEC<F32>" : "VEC<F64>";
            } else if (elem_sym == "i64" || elem_sym == "i32") {
                vb = ValBank::VecI64; tag = 1u; ptype = "VEC<I64>";
            } else if (elem_sym == "u64" || elem_sym == "u32") {
                vb = ValBank::VecU64; tag = 2u; ptype = "VEC<U64>";
            } else if (elem_sym == "bool") {
                vb = ValBank::VecBool; tag = 4u; ptype = "VEC<BOOL>";
            } else {
                throw std::runtime_error("PARSE_ERROR: unsupported vec element type '" + elem_sym + "'");
            }
        } else if (ty->kind == SExprKind::List && ty->elems.size() == 3 &&
                   ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "decimal") {
            pk = PKind::DECIMAL;
            TypeSpec ts = CompilerCtx::parse_scalar_type_spec(ty);
            vb = ValBank::ScalarDecimal;
            prec = ts.precision;
            scale = ts.scale;
            tag = static_cast<uint16_t>(ScalarType::SCALAR_I64);
            ptype = "DECIMAL";
        } else if (ty->kind == SExprKind::Symbol) {
            pk = PKind::SCALAR;
            if (ty->text == "i64" || ty->text == "i32") {
                vb = ValBank::ScalarI64; tag = static_cast<uint16_t>(ScalarType::SCALAR_I64); ptype = "I64";
            } else if (ty->text == "u64" || ty->text == "u32") {
                vb = ValBank::ScalarU64; tag = static_cast<uint16_t>(ScalarType::SCALAR_U64); ptype = "U64";
            } else if (ty->text == "f64" || ty->text == "f32") {
                vb = ValBank::ScalarF64; tag = static_cast<uint16_t>(ScalarType::SCALAR_F64); ptype = "F64";
            } else if (ty->text == "bool") {
                vb = ValBank::ScalarBool; tag = static_cast<uint16_t>(ScalarType::SCALAR_BOOL_3VL); ptype = "BOOL";
            } else if (ty->text == "str") {
                vb = ValBank::ScalarStr; tag = static_cast<uint16_t>(ScalarType::SCALAR_STR_HANDLE); ptype = "STR";
            } else {
                throw std::runtime_error("PARSE_ERROR: unsupported param scalar type '" + ty->text + "'");
            }
        } else {
            throw std::runtime_error("PARSE_ERROR: unsupported param type");
        }

        if (already_exists) {
            const auto& prev = param_types[pname];
            if (prev.bank != vb || prev.dom_id != dom ||
                (vb == ValBank::ScalarDecimal && (prev.precision != prec || prev.scale != scale))) {
                throw std::runtime_error("TYPE_MISMATCH: conflicting embedded param type/domain for '" + pname + "'");
            }
            if (env.find(pname) != env.end()) return;
            // Re-load into current scope using the existing param_id
            uint32_t pid = param_map[pname];
            if (pk == PKind::ID) {
                uint8_t r = alloc_r();
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0, static_cast<uint16_t>(pid), tag);
                env[pname] = TypedVal::scalar_with_dom(ValBank::ScalarU64, r, dom);
            } else if (pk == PKind::FRONTIER) {
                uint8_t f = alloc_f();
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, 0, f, 0, 0, 0, static_cast<uint16_t>(pid), dom);
                env[pname] = TypedVal::frontier(f, dom);
            } else if (pk == PKind::LANE_FRONTIER) {
                uint8_t f = alloc_f();
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, 0, f, 0, 0, 0, static_cast<uint16_t>(pid), dom);
                env[pname] = TypedVal::lane_frontier(f, dom);
            } else if (pk == PKind::VEC) {
                if (has_opt(kOPT_REGISTER_REUSE)) {
                    env[pname] = TypedVal::lazy_vec_param(vb, dom, static_cast<uint16_t>(pid), tag);
                } else {
                    uint8_t v = alloc_v();
                    b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, v, 0, 0, 0, static_cast<uint16_t>(pid), tag);
                    env[pname] = TypedVal::vec(vb, v, dom);
                }
            } else if (pk == PKind::DECIMAL) {
                uint8_t r = alloc_r();
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0, static_cast<uint16_t>(pid), tag);
                env[pname] = TypedVal::decimal(r, prec, scale);
            } else {
                uint8_t r = alloc_r();
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0, static_cast<uint16_t>(pid), tag);
                env[pname] = TypedVal::scalar(vb, r);
            }
            return;
        }

        uint32_t pid = next_param_id++;
        param_map[pname] = pid;
        if (pk == PKind::ID) {
            uint8_t r = alloc_r();
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0, static_cast<uint16_t>(pid), tag);
            env[pname] = TypedVal::scalar_with_dom(ValBank::ScalarU64, r, dom);
            param_schema.push_back({pname, pid, ptype, false, 0, 0, dom});
        } else if (pk == PKind::FRONTIER) {
            uint8_t f = alloc_f();
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, 0, f, 0, 0, 0, static_cast<uint16_t>(pid), dom);
            env[pname] = TypedVal::frontier(f, dom);
            param_schema.push_back({pname, pid, ptype, false, 0, 0, dom});
        } else if (pk == PKind::LANE_FRONTIER) {
            uint8_t f = alloc_f();
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, 0, f, 0, 0, 0, static_cast<uint16_t>(pid), dom);
            env[pname] = TypedVal::lane_frontier(f, dom);
            param_schema.push_back({pname, pid, ptype, false, 0, 0, dom});
        } else if (pk == PKind::VEC) {
            if (has_opt(kOPT_REGISTER_REUSE)) {
                env[pname] = TypedVal::lazy_vec_param(vb, dom, static_cast<uint16_t>(pid), tag);
            } else {
                uint8_t v = alloc_v();
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, v, 0, 0, 0, static_cast<uint16_t>(pid), tag);
                env[pname] = TypedVal::vec(vb, v, dom);
            }
            param_schema.push_back({pname, pid, ptype, false, 0, 0, dom});
        } else if (pk == PKind::DECIMAL) {
            uint8_t r = alloc_r();
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0, static_cast<uint16_t>(pid), tag);
            env[pname] = TypedVal::decimal(r, prec, scale);
            param_schema.push_back({pname, pid, ptype, true, prec, scale, 0xFFFFu});
        } else {
            uint8_t r = alloc_r();
            b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0, static_cast<uint16_t>(pid), tag);
            env[pname] = TypedVal::scalar(vb, r);
            param_schema.push_back({pname, pid, ptype, false, 0, 0, 0xFFFFu});
        }
        param_types[pname] = env[pname];
    }

    bool has_range_index(uint16_t dom_id, uint16_t attr_id) const noexcept {
        if (!snap) return false;
        const uint16_t cnt = impulse_snapshot_get_index_count(snap);
        for (uint16_t i = 0; i < cnt; ++i) {
            impulse_index_directory_entry_t entry{};
            if (impulse_snapshot_get_index_entry(snap, i, &entry, nullptr) == IMPULSE_OK) {
                if (entry.relation_id == 0xFFFFu &&
                    entry.domain_id == dom_id &&
                    entry.attribute_index == attr_id &&
                    (entry.index_type == 1u || entry.index_type == 2u)) {
                    return true;
                }
            }
        }
        return false;
    }

    std::optional<AttrStats> load_attr_stats(uint16_t dom_id, uint16_t attr_id) const noexcept {
        if (!snap) return std::nullopt;
        const std::string key = "impulse.stats.attr." + std::to_string(dom_id) + "." + std::to_string(attr_id);
        const uint32_t cnt = impulse_snapshot_get_metadata_count(snap);
        for (uint32_t i = 0; i < cnt; ++i) {
            const char* k = nullptr;
            const char* v = nullptr;
            if (impulse_snapshot_get_metadata_entry(snap, i, &k, &v) == IMPULSE_OK && k && v && key == k) {
                return parse_attr_stats_json(std::string_view(v));
            }
        }
        return std::nullopt;
    }

    VmProgramBuilder& const_builder() noexcept {
        return (morsel && morsel->hoisted_b) ? *morsel->hoisted_b : b;
    }

    void note_hoisted_r(uint8_t r) noexcept {
        if (morsel && morsel->hoisted_b && r < 16u) {
            morsel->hoisted_r_mask |= (1u << r);
        }
    }

    void emit_const_i64(uint8_t dst, int64_t val) {
        if (morsel && morsel->hoisted_b) {
            morsel->hoisted_r_mask |= (1u << dst);
            morsel->hoisted_b->emit_load_const_i64(dst, val);
        } else {
            b.emit_load_const_i64(dst, val);
        }
    }

    void emit_const_u64(uint8_t dst, uint64_t val) {
        if (morsel && morsel->hoisted_b) {
            morsel->hoisted_r_mask |= (1u << dst);
            morsel->hoisted_b->emit_load_const_u64(dst, val);
        } else {
            b.emit_load_const_u64(dst, val);
        }
    }

    void emit_const_f64(uint8_t dst, double val) {
        if (morsel && morsel->hoisted_b) {
            morsel->hoisted_r_mask |= (1u << dst);
            morsel->hoisted_b->emit_load_const_f64(dst, val);
        } else {
            b.emit_load_const_f64(dst, val);
        }
    }

    void emit_const_null(uint8_t dst) {
        if (morsel && morsel->hoisted_b) {
            morsel->hoisted_r_mask |= (1u << dst);
            morsel->hoisted_b->emit(Opcode::OP_LOAD_CONST, subop::kLOAD_CONST_NULL, 0, dst, 0, 0, 0, 0);
        } else {
            b.emit(Opcode::OP_LOAD_CONST, subop::kLOAD_CONST_NULL, 0, dst, 0, 0, 0, 0);
        }
    }

    uint32_t live_r_mask() const noexcept {
        uint32_t mask = pinned_r_mask;
        if (morsel) mask |= morsel->hoisted_r_mask;
        for (const auto& kv : env) {
            if (!kv.second.is_spilled && is_scalar_bank(kv.second.bank) && kv.second.reg < 16u) {
                mask |= (1u << kv.second.reg);
            }
        }
        return mask;
    }

    uint32_t live_f_mask() const noexcept {
        uint32_t mask = pinned_f_mask;
        for (const auto& kv : env) {
            if (!kv.second.is_spilled && is_any_frontier_bank(kv.second.bank) && kv.second.reg < 16u) {
                mask |= (1u << kv.second.reg);
            }
        }
        return mask;
    }

    uint32_t live_v_mask() const noexcept {
        uint32_t mask = pinned_v_mask;
        for (const auto& kv : env) {
            if (!kv.second.is_spilled && is_vec_bank(kv.second.bank) && kv.second.reg < 16u) {
                mask |= (1u << kv.second.reg);
            }
        }
        return mask;
    }

    uint16_t used_spill_mask = 0u;
    uint16_t pinned_spill_mask = 0u;

    int alloc_spill_slot() noexcept {
        for (uint8_t s = 0; s < 16u; ++s) {
            if ((used_spill_mask & (1u << s)) == 0u) {
                used_spill_mask |= static_cast<uint16_t>(1u << s);
                return static_cast<int>(s);
            }
        }
        return -1;
    }

    void free_spill_slot(uint8_t s) noexcept {
        if (s < 16u && (pinned_spill_mask & static_cast<uint16_t>(1u << s)) == 0u) {
            used_spill_mask = static_cast<uint16_t>(used_spill_mask & ~(1u << s));
        }
    }

    // Spill one unpinned live env variable of bank_kind (0=R, 1=F, 2=V) to a frame spill slot (0..15).
    // Returns freed register index (0..15), or -1 if none can be spilled.
    int spill_one_env_var(uint8_t bank_kind) {
        if (morsel) return -1;
        uint32_t pinned = (bank_kind == 0u) ? pinned_r_mask
                        : (bank_kind == 1u) ? pinned_f_mask
                                            : pinned_v_mask;
        for (auto& kv : env) {
            TypedVal& tv = kv.second;
            if (tv.is_spilled || tv.reg >= 16u) continue;
            bool match = (bank_kind == 0u) ? is_scalar_bank(tv.bank)
                       : (bank_kind == 1u) ? is_any_frontier_bank(tv.bank)
                                           : is_vec_bank(tv.bank);
            if (!match) continue;
            if ((pinned & (1u << tv.reg)) != 0u) continue;
            int slot = alloc_spill_slot();
            if (slot < 0) return -1;
            uint8_t freed_reg = tv.reg;
            b.emit_u16(Opcode::OP_SPILL, bank_kind, 0, 0, freed_reg, 0, 0, static_cast<uint16_t>(slot), 0);
            // Spill all env aliases pointing to the same physical register in this bank
            const bool f_was_mutated = (bank_kind == 1u) && ((mutated_f_mask & static_cast<uint16_t>(1u << freed_reg)) != 0u);
            for (auto& kv2 : env) {
                TypedVal& tv2 = kv2.second;
                if (!tv2.is_spilled && tv2.reg == freed_reg) {
                    bool m2 = (bank_kind == 0u) ? is_scalar_bank(tv2.bank)
                            : (bank_kind == 1u) ? is_any_frontier_bank(tv2.bank)
                                                : is_vec_bank(tv2.bank);
                    if (m2) {
                        tv2.is_spilled = true;
                        tv2.spill_slot = static_cast<uint8_t>(slot);
                        tv2.reg = 0xFFu;
                        if (f_was_mutated) tv2.known_empty = false;
                    }
                }
            }
            return static_cast<int>(freed_reg);
        }
        return -1;
    }

    uint8_t alloc_r() {
        if (!has_opt(kOPT_REGISTER_REUSE)) {
            if (next_r >= 16u) throw std::runtime_error("REGISTER_EXHAUSTION: R0..R15");
            return next_r++;
        }
        uint32_t live = live_r_mask();
        for (uint8_t r = 0; r < 16u; ++r) {
            if ((live & (1u << r)) == 0u) return r;
        }
        int spilled = spill_one_env_var(0u);
        if (spilled >= 0) return static_cast<uint8_t>(spilled);
        throw std::runtime_error("REGISTER_EXHAUSTION: R0..R15");
    }

    uint8_t alloc_f() {
        if (morsel) {
            if (!has_opt(kOPT_REGISTER_REUSE)) {
                if (morsel->next_morsel_f >= 16u) {
                    throw std::runtime_error("REGISTER_EXHAUSTION: morsel F9..F15");
                }
                uint8_t f = morsel->next_morsel_f++;
                mutated_f_mask = static_cast<uint16_t>(mutated_f_mask & ~(1u << f));
                return f;
            }
            uint32_t live = live_f_mask();
            // Inside a morsel, F8 is reserved for MF0 (active-lane mask) and
            // validator requires morsel F-writes and FLAG_MASKED_S3 masks to be in F8..F15.
            // Prefer F9..F15 not in outer env, then any unpinned F9..F15 (outer F8..F15 are spilled/reloaded).
            for (uint8_t f = 9u; f < 16u; ++f) {
                if ((live & (1u << f)) == 0u) {
                    mutated_f_mask = static_cast<uint16_t>(mutated_f_mask & ~(1u << f));
                    return f;
                }
            }
            for (uint8_t f = 9u; f < 16u; ++f) {
                if ((pinned_f_mask & (1u << f)) == 0u) {
                    mutated_f_mask = static_cast<uint16_t>(mutated_f_mask & ~(1u << f));
                    return f;
                }
            }
            throw std::runtime_error("REGISTER_EXHAUSTION: morsel F9..F15");
        }
        if (!has_opt(kOPT_REGISTER_REUSE)) {
            if (next_f >= 16u) throw std::runtime_error("REGISTER_EXHAUSTION: F0..F15");
            uint8_t f = next_f++;
            mutated_f_mask = static_cast<uint16_t>(mutated_f_mask & ~(1u << f));
            return f;
        }
        uint32_t live = live_f_mask();
        for (uint8_t f = 0; f < 16u; ++f) {
            if ((live & (1u << f)) == 0u) {
                mutated_f_mask = static_cast<uint16_t>(mutated_f_mask & ~(1u << f));
                return f;
            }
        }
        int spilled = spill_one_env_var(1u);
        if (spilled >= 0) {
            uint8_t f = static_cast<uint8_t>(spilled);
            mutated_f_mask = static_cast<uint16_t>(mutated_f_mask & ~(1u << f));
            return f;
        }
        throw std::runtime_error("REGISTER_EXHAUSTION: F0..F15");
    }

    uint8_t alloc_v() {
        if (morsel) return morsel->alloc_temp_v(live_v_mask(), has_opt(kOPT_REGISTER_REUSE));
        if (!has_opt(kOPT_REGISTER_REUSE)) {
            if (next_v >= 16u) throw std::runtime_error("REGISTER_EXHAUSTION: V0..V15");
            return next_v++;
        }
        uint32_t live = live_v_mask();
        for (uint8_t v = 0; v < 16u; ++v) {
            if ((live & (1u << v)) == 0u) return v;
        }
        int spilled = spill_one_env_var(2u);
        if (spilled >= 0) return static_cast<uint8_t>(spilled);
        throw std::runtime_error("REGISTER_EXHAUSTION: V0..V15");
    }

    void pin_r(const TypedVal& v) noexcept {
        if (!v.is_spilled && !v.is_lazy_param && is_scalar_bank(v.bank) && v.reg < 16u) {
            pinned_r_mask |= (1u << v.reg);
        }
    }

    void pin_f(const TypedVal& v) noexcept {
        if (!v.is_spilled && !v.is_lazy_param && is_any_frontier_bank(v.bank) && v.reg < 16u) {
            pinned_f_mask |= (1u << v.reg);
        }
    }

    void pin_v(const TypedVal& v) noexcept {
        if (!v.is_spilled && !v.is_lazy_param && is_vec_bank(v.bank) && v.reg < 16u) {
            pinned_v_mask |= (1u << v.reg);
        }
    }

    void pin_val(const TypedVal& v) noexcept {
        pin_r(v);
        pin_f(v);
        pin_v(v);
    }

    void pin_env(const std::unordered_map<std::string, TypedVal>& e) noexcept {
        for (const auto& kv : e) {
            pin_val(kv.second);
        }
    }

    uint8_t alloc_pinned_r() {
        uint8_t r = alloc_r();
        pinned_r_mask |= (1u << r);
        return r;
    }

    uint8_t alloc_pinned_f() {
        uint8_t f = alloc_f();
        pinned_f_mask |= (1u << f);
        return f;
    }

    uint8_t alloc_pinned_v() {
        uint8_t v = alloc_v();
        pinned_v_mask |= (1u << v);
        return v;
    }

    bool is_r_in_env(uint8_t reg) const noexcept {
        for (const auto& kv : env) {
            if (is_scalar_bank(kv.second.bank) && kv.second.reg == reg) return true;
        }
        return false;
    }

    bool is_vec_in_env(uint8_t reg) const noexcept {
        for (const auto& kv : env) {
            if (is_vec_bank(kv.second.bank) && kv.second.reg == reg) return true;
        }
        return false;
    }

    uint8_t alloc_dst_r(const TypedVal* t1, const TypedVal* t2, uint32_t outer_saved_r) {
        if (!has_opt(kOPT_REGISTER_REUSE)) {
            return alloc_r();
        }
        uint32_t live = live_r_mask();
        for (uint8_t r = 0; r < 16u; ++r) {
            if ((live & (1u << r)) == 0u) return r;
        }
        uint32_t hoisted = morsel ? morsel->hoisted_r_mask : 0u;
        if (t1 && is_scalar_bank(t1->bank) && t1->reg < 16u &&
            ((outer_saved_r | hoisted) & (1u << t1->reg)) == 0u && !is_r_in_env(t1->reg)) {
            return t1->reg;
        }
        if (t2 && is_scalar_bank(t2->bank) && t2->reg < 16u &&
            ((outer_saved_r | hoisted) & (1u << t2->reg)) == 0u && !is_r_in_env(t2->reg)) {
            return t2->reg;
        }
        if (spill_one_env_var(0u) >= 0) {
            uint32_t live2 = live_r_mask();
            for (uint8_t r = 0; r < 16u; ++r) {
                if ((live2 & (1u << r)) == 0u) return r;
            }
        }
        throw std::runtime_error("REGISTER_EXHAUSTION: R0..R15");
    }

    uint8_t alloc_dst_v(const TypedVal* t1, const TypedVal* t2, uint32_t outer_saved_v = 0u) {
        if (!has_opt(kOPT_REGISTER_REUSE)) {
            return alloc_v();
        }
        uint32_t live = live_v_mask();
        if (morsel) {
            for (int attempt = 0; attempt < 4; ++attempt) {
                uint8_t r = morsel->next_morsel_v++;
                if (morsel->next_morsel_v > 15u) morsel->next_morsel_v = 12u;
                if ((live & (1u << r)) != 0u) {
                    continue;
                }
                return r;
            }
            if (t1 && is_vec_bank(t1->bank) && t1->reg >= 12u && t1->reg <= 15u &&
                (outer_saved_v & (1u << t1->reg)) == 0u && !is_vec_in_env(t1->reg)) {
                return t1->reg;
            }
            if (t2 && is_vec_bank(t2->bank) && t2->reg >= 12u && t2->reg <= 15u &&
                (outer_saved_v & (1u << t2->reg)) == 0u && !is_vec_in_env(t2->reg)) {
                return t2->reg;
            }
            throw std::runtime_error("REGISTER_EXHAUSTION: morsel V12..V15");
        }
        for (uint8_t v = 0; v < 16u; ++v) {
            if ((live & (1u << v)) == 0u) return v;
        }
        if (t1 && is_vec_bank(t1->bank) && t1->reg < 16u &&
            (outer_saved_v & (1u << t1->reg)) == 0u && !is_vec_in_env(t1->reg)) {
            return t1->reg;
        }
        if (t2 && is_vec_bank(t2->bank) && t2->reg < 16u &&
            (outer_saved_v & (1u << t2->reg)) == 0u && !is_vec_in_env(t2->reg)) {
            return t2->reg;
        }
        int spilled = spill_one_env_var(2u);
        if (spilled >= 0) return static_cast<uint8_t>(spilled);
        throw std::runtime_error("REGISTER_EXHAUSTION: V0..V15");
    }

    uint16_t resolve_domain(const std::string& name) const {
        if (!snap) return 0u;
        for (size_t i = 0; i < snap->domain_names.size() && i < snap->domains.size(); ++i) {
            if (snap->domain_names[i] == name) return snap->domains[i].domain_id;
        }
        throw std::runtime_error("UNKNOWN_SCHEMA_ENTITY: unknown domain '" + name + "'");
    }

    RelInfo resolve_rel(const std::string& name) const {
        if (!snap) return {0u, 0u, 0u, 0u, name};
        for (size_t i = 0; i < snap->relation_names.size() && i < snap->relations.size(); ++i) {
            if (snap->relation_names[i] == name) {
                const auto& r = snap->relations[i];
                return {r.relation_id, i, r.src_domain_id, r.tgt_domain_id, name};
            }
        }
        for (size_t i = 0; i < snap->relations.size(); ++i) {
            const std::string* meta_name = snap->find_metadata("relation." + std::to_string(i) + ".name");
            if (meta_name && *meta_name == name) {
                const auto& r = snap->relations[i];
                return {r.relation_id, i, r.src_domain_id, r.tgt_domain_id, name};
            }
        }
        if (name.rfind("rel_", 0) == 0 && name.size() > 4) {
            bool all_dig = true;
            for (size_t k = 4; k < name.size(); ++k) {
                if (!std::isdigit(static_cast<unsigned char>(name[k]))) { all_dig = false; break; }
            }
            if (all_dig) {
                uint64_t rid = std::strtoull(name.c_str() + 4, nullptr, 10);
                for (size_t i = 0; i < snap->relations.size(); ++i) {
                    if (snap->relations[i].relation_id == rid) {
                        const auto& r = snap->relations[i];
                        return {r.relation_id, i, r.src_domain_id, r.tgt_domain_id, name};
                    }
                }
            }
        }
        if (name.size() >= 2 && name[0] == '#') {
            bool all_digits = true;
            for (size_t k = 1; k < name.size(); ++k) {
                if (name[k] < '0' || name[k] > '9') { all_digits = false; break; }
            }
            if (all_digits) {
                size_t idx = std::stoul(name.substr(1));
                if (idx < snap->relations.size()) {
                    const auto& r = snap->relations[idx];
                    return {r.relation_id, idx, r.src_domain_id, r.tgt_domain_id, name};
                }
            }
        }
        throw std::runtime_error("UNKNOWN_SCHEMA_ENTITY: unknown relation '" + name + "'");
    }

    AttrInfo resolve_node_attr(uint16_t dom_id, const std::string& attr_name) const {
        if (snap) {
            for (size_t di = 0; di < snap->domains.size(); ++di) {
                if (snap->domains[di].domain_id == dom_id) {
                    if (di < snap->domain_attribute_names.size() && di < snap->domain_attributes.size()) {
                        const auto& names = snap->domain_attribute_names[di];
                        const auto& attrs = snap->domain_attributes[di];
                        for (size_t ai = 0; ai < names.size() && ai < attrs.size(); ++ai) {
                            if (names[ai] == attr_name) {
                                const auto& desc = attrs[ai];
                                return {
                                    static_cast<uint16_t>(ai),
                                    desc.type_code,
                                    desc.reserved2,
                                    desc.reserved1,
                                    (desc.type_code & 0x80u) != 0u,
                                    desc.dimension
                                };
                            }
                        }
                    }
                    break;
                }
            }
        }
        throw std::runtime_error("UNKNOWN_SCHEMA_ENTITY: unknown node attribute '" + attr_name +
                                 "' on domain " + std::to_string(dom_id));
    }

    AttrInfo resolve_edge_attr(const RelInfo& rel, const std::string& attr_name) const {
        if (snap && rel.rel_idx < snap->relation_attribute_names.size() &&
            rel.rel_idx < snap->relation_attributes.size()) {
            const auto& names = snap->relation_attribute_names[rel.rel_idx];
            const auto& attrs = snap->relation_attributes[rel.rel_idx];
            for (size_t ai = 0; ai < names.size() && ai < attrs.size(); ++ai) {
                if (names[ai] == attr_name) {
                    const auto& desc = attrs[ai];
                    return {
                        static_cast<uint16_t>(ai),
                        desc.type_code,
                        desc.reserved2,
                        desc.reserved1,
                        (desc.type_code & 0x80u) != 0u,
                        desc.dimension
                    };
                }
            }
        }
        throw std::runtime_error("UNKNOWN_SCHEMA_ENTITY: unknown edge attribute '" + attr_name +
                                 "' on relation '" + rel.name + "'");
    }

    static ValBank attr_type_to_vec_bank(const AttrInfo& ai) noexcept {
        if (ai.is_decimal()) return ValBank::VecDecimal;
        uint8_t base = static_cast<uint8_t>(ai.type_code & 0x7Fu);
        switch (base) {
            case 0x05u:
            case 0x06u:
            case 0x07u: return ValBank::VecF64;
            case 0x08u:
            case 0x09u:
            case 0x11u:
            case 0x12u:
            case 0x13u:
            case 0x14u: return ValBank::VecU64;
            case 0x0Au:
            case 0x0Bu: return ValBank::VecStr;
            case 0x0Fu: return ValBank::VecBool;
            default: return ValBank::VecI64;
        }
    }

    static bool is_numeric_attr(const AttrInfo& ai) noexcept {
        if (ai.is_embedding()) return false;
        ValBank col_bank = attr_type_to_vec_bank(ai);
        return ai.is_decimal() || is_int_bank(col_bank) || is_float_bank(col_bank);
    }

    static TypeSpec parse_scalar_type_spec(const SExprPtr& ty) {
        if (ty->kind == SExprKind::List && ty->elems.size() == 3 &&
            ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "decimal") {
            if (ty->elems[1]->kind != SExprKind::Int || ty->elems[2]->kind != SExprKind::Int) {
                throw std::runtime_error("PARSE_ERROR: (decimal P S) requires integer P and S");
            }
            int64_t p_raw = ty->elems[1]->i_val;
            int64_t s_raw = ty->elems[2]->i_val;
            if (p_raw < 1 || p_raw > 18 || s_raw < 0 || s_raw > p_raw) {
                throw std::runtime_error("PARSE_ERROR: invalid DECIMAL(" + std::to_string(p_raw) + ", " +
                                         std::to_string(s_raw) + ")");
            }
            uint16_t p = static_cast<uint16_t>(p_raw);
            uint8_t s = static_cast<uint8_t>(s_raw);
            validate_decimal_precision_scale(p, s);
            return {ValBank::ScalarDecimal, p, s};
        }
        if (ty->kind == SExprKind::Symbol) {
            if (ty->text == "i64" || ty->text == "i32") return {ValBank::ScalarI64, 0, 0};
            if (ty->text == "u64" || ty->text == "u32") return {ValBank::ScalarU64, 0, 0};
            if (ty->text == "f64" || ty->text == "f32") return {ValBank::ScalarF64, 0, 0};
            if (ty->text == "bool") return {ValBank::ScalarBool, 0, 0};
            if (ty->text == "str") return {ValBank::ScalarStr, 0, 0};
            throw std::runtime_error("PARSE_ERROR: unknown type '" + ty->text + "'");
        }
        throw std::runtime_error("PARSE_ERROR: unsupported type expression");
    }

    void emit_check_scalar_u64_decimal_range(uint8_t src_reg, uint64_t max_allowed) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        if (src_reg < 16u) pinned_r_mask |= (1u << src_reg);
        auto& sb = const_builder();
        uint8_t r_lim = alloc_pinned_r();
        uint8_t r_bad = alloc_pinned_r();
        emit_const_u64(r_lim, max_allowed);
        sb.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_U64, 0, r_bad, r_lim, src_reg, 0, 0);
        note_hoisted_r(r_bad);
        size_t jcc_ok = sb.emit(Opcode::OP_JCC, subop::kJCC_JFALSE_OR_NULL_R, 0, 0, r_bad, 0, 0, 0);
        // Trap with ARITH_OVERFLOW via BOUND_CHK(p=1) on INT64_MAX
        uint8_t r_ovf = alloc_r();
        emit_const_i64(r_ovf, (std::numeric_limits<int64_t>::max)());
        sb.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                    r_ovf, r_ovf, 0, 0, 1u, 0u);
        size_t ok_pc = sb.pc();
        sb.patch_imm32(jcc_ok, static_cast<uint32_t>(ok_pc - jcc_ok));
    }

    uint8_t emit_checked_vec_u64_to_i64_decimal(uint8_t src_v, uint16_t bound_p) {
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        if (src_v < 16u) pinned_v_mask |= (1u << src_v);
        uint8_t r_lim = alloc_pinned_r();
        emit_const_u64(r_lim, 999999999999999999ULL);
        uint8_t v_bad = alloc_pinned_v();
        b.emit(Opcode::OP_VEC_CMP, subop::kVEC_CMP_GT, FLAG_SCALAR_RHS, v_bad, src_v, r_lim, 0, 0);
        uint8_t v_i64 = alloc_pinned_v();
        b.emit_u16(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_CAST, 0, v_i64, src_v, 0, 0, 0u, 0u);
        uint8_t r_ovf = alloc_pinned_r();
        emit_const_i64(r_ovf, (std::numeric_limits<int64_t>::max)());
        uint8_t v_chk = alloc_pinned_v();
        // OP_VEC_BLEND subop=2 (CASE, f_is_r=false) + FLAG_SCALAR_RHS (t_is_r=true):
        // lanes with u64 > kDecimalMaxAbs (incl. >= 2^63) become INT64_MAX, trapping BOUND_CHK.
        b.emit(Opcode::OP_VEC_BLEND, 2u, FLAG_SCALAR_RHS, v_chk, v_bad, r_ovf, v_i64, 0);
        uint8_t dst = alloc_v();
        b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_BOUND_CHK, 0,
                   dst, v_chk, 0, 0, bound_p, 0u);
        return dst;
    }

    TypedVal ensure_decimal(const TypedVal& v, const std::string& op_name) {
        if (is_decimal_bank(v.bank)) return v;
        if (is_int_bank(v.bank)) {
            // Exact implicit promotion: INT -> DECIMAL(18, 0)
            if (is_scalar_bank(v.bank)) {
                if (v.bank == ValBank::ScalarU64) {
                    if (v.is_const) {
                        uint64_t uv = static_cast<uint64_t>(v.const_val);
                        if (uv > 999999999999999999ULL) {
                            throw std::runtime_error(
                                "DECIMAL_OVERFLOW: unsigned integer literal exceeds DECIMAL(18, 0) range");
                        }
                        return TypedVal::const_decimal(v.reg, 18, 0, static_cast<int64_t>(uv));
                    }
                    emit_check_scalar_u64_decimal_range(v.reg, 999999999999999999ULL);
                    return TypedVal::decimal(v.reg, 18, 0);
                }
                return v.is_const ? TypedVal::const_decimal(v.reg, 18, 0, v.const_val)
                                  : TypedVal::decimal(v.reg, 18, 0);
            }
            if (v.bank == ValBank::VecU64) {
                if (morsel) {
                    throw std::runtime_error("TYPE_MISMATCH: cannot promote u64 vector to DECIMAL inside edge-stream morsels");
                }
                uint8_t v_dec = emit_checked_vec_u64_to_i64_decimal(v.reg, 18u);
                return TypedVal::vec_decimal(v_dec, v.dom_id, 18, 0);
            }
            return TypedVal::vec_decimal(v.reg, v.dom_id, 18, 0);
        }
        throw std::runtime_error("TYPE_MISMATCH: decimal operator '" + op_name +
                                 "' does not allow operand of type " + val_bank_name(v.bank) +
                                 "; use (cast ...)");
    }

    TypedVal rescale_decimal_up(const TypedVal& v, uint8_t target_scale) {
        if (target_scale <= v.scale) return v;
        uint8_t delta = static_cast<uint8_t>(target_scale - v.scale);
        uint16_t new_p = static_cast<uint16_t>(std::min<int>(18, static_cast<int>(v.precision) + delta));
        if (is_scalar_bank(v.bank)) {
            if (v.is_const) {
                int64_t res = 0;
                if (dec_rescale(v.const_val, static_cast<uint16_t>(delta), 0u, &res) == IMPULSE_VM_OK) {
                    uint8_t dst = alloc_r();
                    emit_const_i64(dst, res);
                    return TypedVal::const_decimal(dst, new_p, target_scale, res);
                }
            }
            uint32_t saved_pin = pinned_r_mask;
            pin_r(v);
            uint8_t dst = alloc_r();
            pinned_r_mask = saved_pin;
            if (morsel && morsel->hoisted_b) {
                morsel->hoisted_b->emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_RESCALE, 0,
                                            dst, v.reg, 0, 0, delta, 0u);
                morsel->hoisted_r_mask |= (1u << dst);
            } else {
                b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_RESCALE, 0,
                           dst, v.reg, 0, 0, delta, 0u);
            }
            return TypedVal::decimal(dst, new_p, target_scale);
        }
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        pin_v(v);
        uint8_t dst = alloc_v();
        b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_RESCALE, 0,
                   dst, v.reg, 0, 0, delta, 0u);
        return TypedVal::vec_decimal(dst, v.dom_id, new_p, target_scale);
    }

