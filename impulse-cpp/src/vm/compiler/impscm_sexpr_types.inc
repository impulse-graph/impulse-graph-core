// ImpScheme v0.11 S-expression parser, type lattice, and selectivity helpers
constexpr uint8_t kTypeCodeDecimal64 = 0x15u;
constexpr uint8_t kTypeCodeDecimal64Nullable = 0x95u;

void validate_decimal_precision_scale(uint16_t precision, uint8_t scale) {
    if (precision < 1u || precision > 18u) {
        throw std::runtime_error("PARSE_ERROR: DECIMAL precision must be in [1, 18], got " +
                                 std::to_string(precision));
    }
    if (scale > precision) {
        throw std::runtime_error("PARSE_ERROR: DECIMAL scale must be in [0, " +
                                 std::to_string(precision) + "], got " + std::to_string(scale));
    }
}

std::string trim_ascii(const std::string& text) {
    size_t start = 0;
    while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) {
        ++start;
    }
    size_t end = text.size();
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return text.substr(start, end - start);
}

FoldedDecimalComparison fold_above_max(DecimalCmpOp op) noexcept {
    switch (op) {
        case DecimalCmpOp::EQ:
        case DecimalCmpOp::GT:
        case DecimalCmpOp::GE:
            return FoldedDecimalComparison::always_false();
        case DecimalCmpOp::NE:
        case DecimalCmpOp::LT:
        case DecimalCmpOp::LE:
            return FoldedDecimalComparison::always_true();
    }
    return FoldedDecimalComparison::always_false();
}

FoldedDecimalComparison fold_below_min(DecimalCmpOp op) noexcept {
    switch (op) {
        case DecimalCmpOp::EQ:
        case DecimalCmpOp::LT:
        case DecimalCmpOp::LE:
            return FoldedDecimalComparison::always_false();
        case DecimalCmpOp::NE:
        case DecimalCmpOp::GT:
        case DecimalCmpOp::GE:
            return FoldedDecimalComparison::always_true();
    }
    return FoldedDecimalComparison::always_false();
}

FoldedDecimalComparison fold_exact_at_col_scale(
    DecimalCmpOp op,
    int64_t t,
    int64_t col_min,
    int64_t col_max
) noexcept {
    if (t > col_max) return fold_above_max(op);
    if (t < col_min) return fold_below_min(op);
    switch (op) {
        case DecimalCmpOp::GT:
            return (t == col_max) ? FoldedDecimalComparison::always_false()
                                  : FoldedDecimalComparison::compare(DecimalCmpOp::GT, t);
        case DecimalCmpOp::LT:
            return (t == col_min) ? FoldedDecimalComparison::always_false()
                                  : FoldedDecimalComparison::compare(DecimalCmpOp::LT, t);
        case DecimalCmpOp::GE:
            return (t == col_min) ? FoldedDecimalComparison::always_true()
                                  : FoldedDecimalComparison::compare(DecimalCmpOp::GE, t);
        case DecimalCmpOp::LE:
            return (t == col_max) ? FoldedDecimalComparison::always_true()
                                  : FoldedDecimalComparison::compare(DecimalCmpOp::LE, t);
        case DecimalCmpOp::EQ:
        case DecimalCmpOp::NE:
            return FoldedDecimalComparison::compare(op, t);
    }
    return FoldedDecimalComparison::compare(op, t);
}

// Exact compile-time comparison folding for a full-range int64_t column (scale=0, [INT64_MIN, INT64_MAX])
// against a constant DECIMAL(P, S) literal, without truncating the int64_t range to DECIMAL(18, 0).
FoldedDecimalComparison fold_i64_decimal_comparison(
    DecimalCmpOp op,
    int64_t lit_unscaled,
    uint8_t lit_scale
) {
    if (lit_scale > 18u) {
        throw std::runtime_error("PARSE_ERROR: Literal scale must be in [0, 18], got " +
                                 std::to_string(lit_scale));
    }
    constexpr int64_t kI64Min = std::numeric_limits<int64_t>::min();
    constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();
    if (lit_scale == 0u) {
        return fold_exact_at_col_scale(op, lit_unscaled, kI64Min, kI64Max);
    }
    const int64_t d = kDecimalPow10[lit_scale];
    int64_t q = lit_unscaled / d;
    int64_t r = lit_unscaled % d;
    if (r < 0) {
        r += d;
        q -= 1;
    }
    if (r == 0LL) {
        return fold_exact_at_col_scale(op, q, kI64Min, kI64Max);
    }
    // Strictly between q and q + 1 (since d >= 10, |q| <= INT64_MAX / 10, so q + 1 never overflows)
    switch (op) {
        case DecimalCmpOp::EQ: return FoldedDecimalComparison::always_false();
        case DecimalCmpOp::NE: return FoldedDecimalComparison::always_true();
        case DecimalCmpOp::GT:
        case DecimalCmpOp::GE:
            return FoldedDecimalComparison::compare(DecimalCmpOp::GE, q + 1LL);
        case DecimalCmpOp::LT:
        case DecimalCmpOp::LE:
            return FoldedDecimalComparison::compare(DecimalCmpOp::LE, q);
    }
    return FoldedDecimalComparison::always_false();
}

enum class SExprKind { Symbol, Keyword, Param, String, Int, Float, Bool, Null, List };

struct SExpr {
    SExprKind kind = SExprKind::Null;
    std::string text;
    int64_t i_val = 0;
    bool is_u64 = false;
    double f_val = 0.0;
    bool b_val = false;
    std::vector<std::shared_ptr<SExpr>> elems;
};

using SExprPtr = std::shared_ptr<SExpr>;

struct Parser {
    static constexpr size_t kMaxParseDepth = 256u;
    const std::string& src;
    size_t pos = 0;
    size_t depth = 0;

    void skip_ws() {
        while (pos < src.size()) {
            char c = src[pos];
            if (std::isspace(static_cast<unsigned char>(c))) {
                ++pos;
            } else if (c == ';') {
                while (pos < src.size() && src[pos] != '\n') ++pos;
            } else {
                break;
            }
        }
    }

    void expect_eof() {
        skip_ws();
        if (pos < src.size()) {
            throw std::runtime_error("PARSE_ERROR: unexpected trailing tokens at offset " + std::to_string(pos));
        }
    }

    SExprPtr parse_one() {
        if (depth >= kMaxParseDepth) {
            throw std::runtime_error("PARSE_ERROR: nesting depth exceeds maximum (" + std::to_string(kMaxParseDepth) + ")");
        }
        skip_ws();
        if (pos >= src.size()) throw std::runtime_error("PARSE_ERROR: unexpected EOF");
        char c = src[pos];
        if (c == '(' || c == '[') {
            char close = (c == '(') ? ')' : ']';
            ++pos;
            ++depth;
            auto node = std::make_shared<SExpr>();
            node->kind = SExprKind::List;
            while (true) {
                skip_ws();
                if (pos >= src.size()) { --depth; throw std::runtime_error("PARSE_ERROR: unterminated list"); }
                if (src[pos] == close) { ++pos; break; }
                node->elems.push_back(parse_one());
            }
            --depth;
            return node;
        }
        if (c == '"') {
            ++pos;
            std::string s;
            while (pos < src.size() && src[pos] != '"') {
                if (src[pos] == '\\' && pos + 1 < src.size()) {
                    ++pos;
                    char esc = src[pos++];
                    if (esc == 'n') s.push_back('\n');
                    else if (esc == 't') s.push_back('\t');
                    else if (esc == 'r') s.push_back('\r');
                    else s.push_back(esc);
                } else {
                    s.push_back(src[pos++]);
                }
            }
            if (pos >= src.size() || src[pos] != '"') throw std::runtime_error("PARSE_ERROR: unterminated string");
            ++pos;
            auto node = std::make_shared<SExpr>();
            node->kind = SExprKind::String;
            node->text = std::move(s);
            return node;
        }
        if (c == ')' || c == ']') {
            throw std::runtime_error(std::string("PARSE_ERROR: unexpected closing delimiter '") + c + "'");
        }
        size_t start = pos;
        while (pos < src.size()) {
            char ch = src[pos];
            if (std::isspace(static_cast<unsigned char>(ch)) || ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == ';') break;
            ++pos;
        }
        if (pos == start) {
            throw std::runtime_error("PARSE_ERROR: empty token");
        }
        std::string tok = src.substr(start, pos - start);
        auto node = std::make_shared<SExpr>();
        node->text = tok;
        if (tok == "#t" || tok == "true") { node->kind = SExprKind::Bool; node->b_val = true; return node; }
        if (tok == "#f" || tok == "false") { node->kind = SExprKind::Bool; node->b_val = false; return node; }
        if (tok == "null") { node->kind = SExprKind::Null; return node; }
        if (!tok.empty() && tok[0] == ':') { node->kind = SExprKind::Keyword; return node; }
        if (!tok.empty() && tok[0] == '$') { node->kind = SExprKind::Param; return node; }
        auto starts_like_number = [&](const std::string& t) -> bool {
            if (t.empty()) return false;
            size_t i = 0;
            if (t[i] == '-' || t[i] == '+') {
                ++i;
                if (i >= t.size()) return false;
            }
            if (std::isdigit(static_cast<unsigned char>(t[i]))) return true;
            if (t[i] == '.' && i + 1 < t.size() && std::isdigit(static_cast<unsigned char>(t[i + 1]))) return true;
            return false;
        };
        if (starts_like_number(tok)) {
            const bool is_hex = (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X'));
            if (is_hex) {
                errno = 0;
                char* endp = nullptr;
                unsigned long long uv = std::strtoull(tok.c_str() + 2, &endp, 16);
                if (endp != tok.c_str() + tok.size() || errno == ERANGE) {
                    throw std::runtime_error("PARSE_ERROR: malformed or overflowing hex literal '" + tok + "'");
                }
                node->kind = SExprKind::Int;
                node->i_val = static_cast<int64_t>(uv);
                node->is_u64 = (uv > static_cast<unsigned long long>(INT64_MAX));
                return node;
            }
            if (tok.find('.') != std::string::npos || tok.find('e') != std::string::npos || tok.find('E') != std::string::npos) {
                errno = 0;
                char* endp = nullptr;
                double fv = std::strtod(tok.c_str(), &endp);
                if (endp != tok.c_str() + tok.size() || errno == ERANGE || !std::isfinite(fv)) {
                    throw std::runtime_error("PARSE_ERROR: malformed or overflowing float literal '" + tok + "'");
                }
                node->kind = SExprKind::Float;
                node->f_val = fv;
                return node;
            }
            errno = 0;
            char* endp = nullptr;
            long long iv = std::strtoll(tok.c_str(), &endp, 10);
            if (endp != tok.c_str() + tok.size() || errno == ERANGE) {
                if (!tok.empty() && tok[0] != '-') {
                    errno = 0;
                    endp = nullptr;
                    unsigned long long uv = std::strtoull(tok.c_str(), &endp, 10);
                    if (endp == tok.c_str() + tok.size() && errno != ERANGE) {
                        node->kind = SExprKind::Int;
                        node->i_val = static_cast<int64_t>(uv);
                        node->is_u64 = true;
                        return node;
                    }
                }
                throw std::runtime_error("PARSE_ERROR: malformed or overflowing integer literal '" + tok + "'");
            }
            node->kind = SExprKind::Int;
            node->i_val = static_cast<int64_t>(iv);
            return node;
        }
        node->kind = SExprKind::Symbol;
        return node;
    }
};

enum class ValBank {
    ScalarI64,
    ScalarU64,
    ScalarF64,
    ScalarBool,
    ScalarStr,
    ScalarDecimal,
    Frontier,
    LaneFrontier,
    VecI64,
    VecU64,
    VecF64,
    VecBool,
    VecStr,
    VecDecimal,
};

bool is_scalar_bank(ValBank b) noexcept {
    switch (b) {
        case ValBank::ScalarI64:
        case ValBank::ScalarU64:
        case ValBank::ScalarF64:
        case ValBank::ScalarBool:
        case ValBank::ScalarStr:
        case ValBank::ScalarDecimal:
            return true;
        default:
            return false;
    }
}

bool is_vec_bank(ValBank b) noexcept {
    switch (b) {
        case ValBank::VecI64:
        case ValBank::VecU64:
        case ValBank::VecF64:
        case ValBank::VecBool:
        case ValBank::VecStr:
        case ValBank::VecDecimal:
            return true;
        default:
            return false;
    }
}

bool is_decimal_bank(ValBank b) noexcept {
    return b == ValBank::ScalarDecimal || b == ValBank::VecDecimal;
}

bool is_int_bank(ValBank b) noexcept {
    return b == ValBank::ScalarI64 || b == ValBank::ScalarU64 ||
           b == ValBank::VecI64 || b == ValBank::VecU64;
}

bool is_float_bank(ValBank b) noexcept {
    return b == ValBank::ScalarF64 || b == ValBank::VecF64;
}

bool is_str_bank(ValBank b) noexcept {
    return b == ValBank::ScalarStr || b == ValBank::VecStr;
}

bool is_bool_bank(ValBank b) noexcept {
    return b == ValBank::ScalarBool || b == ValBank::VecBool;
}

bool is_any_frontier_bank(ValBank b) noexcept {
    return b == ValBank::Frontier || b == ValBank::LaneFrontier;
}

const char* val_bank_name(ValBank b) noexcept {
    switch (b) {
        case ValBank::ScalarI64: return "SCALAR_I64";
        case ValBank::ScalarU64: return "SCALAR_U64";
        case ValBank::ScalarF64: return "SCALAR_F64";
        case ValBank::ScalarBool: return "SCALAR_BOOL";
        case ValBank::ScalarStr: return "SCALAR_STR";
        case ValBank::ScalarDecimal: return "SCALAR_DECIMAL";
        case ValBank::Frontier: return "FRONTIER";
        case ValBank::LaneFrontier: return "LANE_FRONTIER";
        case ValBank::VecI64: return "VEC_I64";
        case ValBank::VecU64: return "VEC_U64";
        case ValBank::VecF64: return "VEC_F64";
        case ValBank::VecBool: return "VEC_BOOL";
        case ValBank::VecStr: return "VEC_STR";
        case ValBank::VecDecimal: return "VEC_DECIMAL";
    }
    return "UNKNOWN";
}

struct TypedVal {
    ValBank bank = ValBank::ScalarI64;
    uint8_t reg = 0;
    uint16_t dom_id = 0xFFFFu;
    uint16_t precision = 0;
    uint8_t scale = 0;
    bool is_const = false;
    int64_t const_val = 0;
    bool known_empty = false;
    bool is_domain_all = false;
    bool is_null_lit = false;
    bool is_spilled = false;
    uint8_t spill_slot = 0;
    bool is_lazy_param = false;
    uint16_t lazy_param_id = 0;
    uint16_t lazy_param_tag = 0;
    bool has_const_str = false;
    std::string const_str{};

    static TypedVal scalar(ValBank bank, uint8_t reg) noexcept {
        return {bank, reg, 0xFFFFu, 0, 0, false, 0, false, false, false};
    }
    static TypedVal null_scalar(uint8_t reg) noexcept {
        return {ValBank::ScalarI64, reg, 0xFFFFu, 0, 0, false, 0, false, false, true};
    }
    static TypedVal scalar_with_dom(ValBank bank, uint8_t reg, uint16_t dom_id) noexcept {
        return {bank, reg, dom_id, 0, 0, false, 0, false, false, false};
    }
    static TypedVal const_int(uint8_t reg, int64_t val) noexcept {
        return {ValBank::ScalarI64, reg, 0xFFFFu, 0, 0, true, val, false, false, false};
    }
    static TypedVal const_u64(uint8_t reg, uint64_t val) noexcept {
        return {ValBank::ScalarU64, reg, 0xFFFFu, 0, 0, true, static_cast<int64_t>(val), false, false, false};
    }
    static TypedVal const_float(uint8_t reg, double val) noexcept {
        int64_t bits = 0;
        std::memcpy(&bits, &val, sizeof(bits));
        return {ValBank::ScalarF64, reg, 0xFFFFu, 0, 0, true, bits, false, false, false};
    }
    static TypedVal const_bool(uint8_t reg, bool val) noexcept {
        return {ValBank::ScalarBool, reg, 0xFFFFu, 0, 0, true, val ? 1LL : 0LL, false, false, false};
    }
    static TypedVal decimal(uint8_t reg, uint16_t precision, uint8_t scale) noexcept {
        return {ValBank::ScalarDecimal, reg, 0xFFFFu, precision, scale, false, 0, false, false, false};
    }
    static TypedVal const_decimal(uint8_t reg, uint16_t precision, uint8_t scale, int64_t unscaled) noexcept {
        return {ValBank::ScalarDecimal, reg, 0xFFFFu, precision, scale, true, unscaled, false, false, false};
    }
    static TypedVal frontier(uint8_t reg, uint16_t dom_id) noexcept {
        return {ValBank::Frontier, reg, dom_id, 0, 0, false, 0, false, false, false};
    }
    static TypedVal lane_frontier(uint8_t reg, uint16_t dom_id) noexcept {
        return {ValBank::LaneFrontier, reg, dom_id, 0, 0, false, 0, false, false, false};
    }
    static TypedVal domain_all_frontier(uint8_t reg, uint16_t dom_id) noexcept {
        return {ValBank::Frontier, reg, dom_id, 0, 0, false, 0, false, true, false};
    }
    static TypedVal empty_frontier(uint8_t reg, uint16_t dom_id) noexcept {
        return {ValBank::Frontier, reg, dom_id, 0, 0, false, 0, true, false, false};
    }
    static TypedVal vec(ValBank bank, uint8_t reg, uint16_t dom_id) noexcept {
        return {bank, reg, dom_id, 0, 0, false, 0, false, false, false};
    }
    static TypedVal vec_decimal(uint8_t reg, uint16_t dom_id, uint16_t precision, uint8_t scale) noexcept {
        return {ValBank::VecDecimal, reg, dom_id, precision, scale, false, 0, false, false, false};
    }
    static TypedVal lazy_vec_param(ValBank bank, uint16_t dom_id, uint16_t pid, uint16_t vtag) noexcept {
        TypedVal tv = vec(bank, 0xFFu, dom_id);
        tv.is_lazy_param = true;
        tv.lazy_param_id = pid;
        tv.lazy_param_tag = vtag;
        return tv;
    }

    OutputColumnMeta to_output_meta(const std::string& name, const std::string& collect_kind) const {
        if (is_decimal_bank(bank)) {
            return {name, "DECIMAL", collect_kind, true, precision, scale};
        }
        std::string ty = "UNKNOWN";
        switch (bank) {
            case ValBank::ScalarI64:
            case ValBank::VecI64: ty = "I64"; break;
            case ValBank::ScalarU64:
            case ValBank::VecU64: ty = "U64"; break;
            case ValBank::ScalarF64:
            case ValBank::VecF64: ty = "F64"; break;
            case ValBank::ScalarBool:
            case ValBank::VecBool: ty = "BOOL"; break;
            case ValBank::ScalarStr:
            case ValBank::VecStr: ty = "STR"; break;
            case ValBank::Frontier: ty = "FRONTIER"; break;
            case ValBank::LaneFrontier: ty = "LANE_FRONTIER"; break;
            default: break;
        }
        return {name, ty, collect_kind, false, 0, 0};
    }
};

struct RelInfo {
    uint16_t rel_id = 0;
    size_t rel_idx = 0;
    uint16_t src_dom = 0;
    uint16_t tgt_dom = 0;
    std::string name;
};

struct AttrInfo {
    uint16_t attr_id = 0;
    uint8_t type_code = 0;
    uint16_t precision = 0;
    uint8_t scale = 0;
    bool nullable = false;
    uint32_t dimension = 1u;

    bool is_decimal() const noexcept {
        return type_code == kTypeCodeDecimal64 || type_code == kTypeCodeDecimal64Nullable;
    }

    bool is_nullable() const noexcept {
        return nullable || (type_code & 0x80u) != 0u;
    }

    bool is_embedding() const noexcept {
        return (type_code & 0x7Fu) == 6u && dimension > 1u;
    }
};

struct TypeSpec {
    ValBank scalar_bank = ValBank::ScalarI64;
    uint16_t precision = 0;
    uint8_t scale = 0;
};

struct MorselScope {
    RelInfo rel;
    std::string src_var;
    std::string tgt_var;
    std::string edge_var;
    int pred_reg = -1;
    uint8_t next_morsel_v = 12; // V8=src, V9=tgt, V10=edge, V11=pred, V12..V15=temps
    uint8_t next_morsel_f = 9;  // F8=active-lane mask (MF0), F9..F15=morsel-private frontiers
    uint32_t hoisted_r_mask = 0; // Scalar R-regs hoisted before OP_WALK_MORSEL (pinned for entire morsel)
    VmProgramBuilder* hoisted_b = nullptr; // Points to outer builder before OP_WALK_MORSEL

    uint8_t alloc_temp_v(uint32_t live_v_mask, bool reuse) {
        if (!reuse) {
            if (next_morsel_v > 15u) {
                throw std::runtime_error("REGISTER_EXHAUSTION: morsel V12..V15");
            }
            return next_morsel_v++;
        }
        for (int attempt = 0; attempt < 4; ++attempt) {
            uint8_t r = next_morsel_v++;
            if (next_morsel_v > 15u) next_morsel_v = 12u;
            if ((live_v_mask & (1u << r)) != 0u) {
                continue;
            }
            return r;
        }
        throw std::runtime_error("REGISTER_EXHAUSTION: morsel V12..V15");
    }
};

struct PinGuard {
    uint32_t& r_ref;
    uint32_t& f_ref;
    uint32_t& v_ref;
    uint32_t saved_r;
    uint32_t saved_f;
    uint32_t saved_v;
    PinGuard(uint32_t& r, uint32_t& f, uint32_t& v) noexcept
        : r_ref(r), f_ref(f), v_ref(v), saved_r(r), saved_f(f), saved_v(v) {}
    ~PinGuard() {
        r_ref = saved_r;
        f_ref = saved_f;
        v_ref = saved_v;
    }
};

struct SpillPinGuard {
    uint16_t& mask_ref;
    uint16_t saved;
    explicit SpillPinGuard(uint16_t& m) noexcept : mask_ref(m), saved(m) {}
    ~SpillPinGuard() { mask_ref = saved; }
};

bool expr_uses_symbol(const SExprPtr& node, const std::string& sym) noexcept {
    if (!node) return false;
    if (node->kind == SExprKind::Symbol || node->kind == SExprKind::Param) {
        return node->text == sym;
    }
    if (node->kind == SExprKind::List) {
        if (!node->elems.empty() && node->elems[0]->kind == SExprKind::Symbol &&
            node->elems[0]->text == "let" && node->elems.size() >= 3 &&
            node->elems[1]->kind == SExprKind::List) {
            for (const auto& bind : node->elems[1]->elems) {
                if (bind->kind == SExprKind::List && bind->elems.size() == 2) {
                    if (expr_uses_symbol(bind->elems[1], sym)) return true;
                    if (bind->elems[0]->kind == SExprKind::Symbol && bind->elems[0]->text == sym) {
                        return false;
                    }
                }
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                if (expr_uses_symbol(node->elems[i], sym)) return true;
            }
            return false;
        }
        if (!node->elems.empty() && node->elems[0]->kind == SExprKind::Symbol &&
            node->elems[0]->text == "lambda" && node->elems.size() >= 3 &&
            node->elems[1]->kind == SExprKind::List) {
            for (const auto& param : node->elems[1]->elems) {
                if (param->kind == SExprKind::Symbol && param->text == sym) {
                    return false;
                }
            }
            for (size_t i = 2; i < node->elems.size(); ++i) {
                if (expr_uses_symbol(node->elems[i], sym)) return true;
            }
            return false;
        }
        for (const auto& ch : node->elems) {
            if (expr_uses_symbol(ch, sym)) return true;
        }
    }
    return false;
}

void flatten_and_conjuncts(const SExprPtr& expr, std::vector<SExprPtr>& out) {
    if (expr && expr->kind == SExprKind::List && expr->elems.size() >= 3 &&
        expr->elems[0]->kind == SExprKind::Symbol && expr->elems[0]->text == "and") {
        for (size_t i = 1; i < expr->elems.size(); ++i) {
            flatten_and_conjuncts(expr->elems[i], out);
        }
        return;
    }
    if (expr) {
        out.push_back(expr);
    }
}

bool parse_cmp_op(const std::string& op, DecimalCmpOp& out) noexcept {
    if (op == "=") { out = DecimalCmpOp::EQ; return true; }
    if (op == "!=") { out = DecimalCmpOp::NE; return true; }
    if (op == "<") { out = DecimalCmpOp::LT; return true; }
    if (op == "<=") { out = DecimalCmpOp::LE; return true; }
    if (op == ">") { out = DecimalCmpOp::GT; return true; }
    if (op == ">=") { out = DecimalCmpOp::GE; return true; }
    return false;
}

uint8_t cmp_op_to_node_filter_subop(DecimalCmpOp op) noexcept {
    switch (op) {
        case DecimalCmpOp::EQ: return subop::kNODE_FILTER_EQ;
        case DecimalCmpOp::NE: return subop::kNODE_FILTER_NE;
        case DecimalCmpOp::LT: return subop::kNODE_FILTER_LT;
        case DecimalCmpOp::LE: return subop::kNODE_FILTER_LE;
        case DecimalCmpOp::GT: return subop::kNODE_FILTER_GT;
        case DecimalCmpOp::GE: return subop::kNODE_FILTER_GE;
    }
    return subop::kNODE_FILTER_EQ;
}

uint8_t cmp_op_to_index_scan_subop(DecimalCmpOp op) {
    switch (op) {
        case DecimalCmpOp::EQ: return subop::kINDEX_SCAN_EQ;
        case DecimalCmpOp::LT: return subop::kINDEX_SCAN_LT;
        case DecimalCmpOp::LE: return subop::kINDEX_SCAN_LE;
        case DecimalCmpOp::GT: return subop::kINDEX_SCAN_GT;
        case DecimalCmpOp::GE: return subop::kINDEX_SCAN_GE;
        case DecimalCmpOp::NE:
            throw std::runtime_error("PARSE_ERROR: OP_INDEX_SCAN does not support != operator");
    }
    throw std::runtime_error("PARSE_ERROR: unsupported index-scan op");
}

uint8_t cmp_op_to_vec_cmp_subop(DecimalCmpOp op) noexcept {
    switch (op) {
        case DecimalCmpOp::EQ: return subop::kVEC_CMP_EQ;
        case DecimalCmpOp::NE: return subop::kVEC_CMP_NE;
        case DecimalCmpOp::LT: return subop::kVEC_CMP_LT;
        case DecimalCmpOp::LE: return subop::kVEC_CMP_LE;
        case DecimalCmpOp::GT: return subop::kVEC_CMP_GT;
        case DecimalCmpOp::GE: return subop::kVEC_CMP_GE;
    }
    return subop::kVEC_CMP_EQ;
}

DecimalCmpOp flip_cmp_op(DecimalCmpOp op) noexcept {
    switch (op) {
        case DecimalCmpOp::LT: return DecimalCmpOp::GT;
        case DecimalCmpOp::LE: return DecimalCmpOp::GE;
        case DecimalCmpOp::GT: return DecimalCmpOp::LT;
        case DecimalCmpOp::GE: return DecimalCmpOp::LE;
        case DecimalCmpOp::EQ:
        case DecimalCmpOp::NE: return op;
    }
    return op;
}

const char* cmp_op_to_str(DecimalCmpOp op) noexcept {
    switch (op) {
        case DecimalCmpOp::EQ: return "=";
        case DecimalCmpOp::NE: return "!=";
        case DecimalCmpOp::LT: return "<";
        case DecimalCmpOp::LE: return "<=";
        case DecimalCmpOp::GT: return ">";
        case DecimalCmpOp::GE: return ">=";
    }
    return "=";
}

constexpr double kINDEX_SCAN_MAX_SELECTIVITY = 0.50;

struct AttrStats {
    bool has_min_max = false;
    double min_val = 0.0;
    double max_val = 0.0;
    bool has_ndv = false;
    double ndv = 0.0;
};

double clamp01(double v) noexcept {
    if (std::isnan(v)) return v;
    if (v <= 0.0) return 0.0;
    if (v >= 1.0) return 1.0;
    return v;
}

std::optional<AttrStats> parse_attr_stats_json(std::string_view json) noexcept {
    const size_t len = json.size();
    size_t pos = 0;
    auto is_json_ws = [](char c) noexcept -> bool {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    auto skip_ws = [&]() {
        while (pos < len && is_json_ws(json[pos])) {
            ++pos;
        }
    };
    auto skip_string = [&]() -> bool {
        if (pos >= len || json[pos] != '"') return false;
        ++pos;
        while (pos < len) {
            char c = json[pos++];
            if (c == '\\') {
                if (pos >= len) return false;
                ++pos;
            } else if (c == '"') {
                return true;
            }
        }
        return false;
    };

    skip_ws();
    if (pos >= len || json[pos] != '{') return std::nullopt;
    ++pos;
    skip_ws();
    if (pos >= len) return std::nullopt;
    if (json[pos] == '}') {
        ++pos;
        skip_ws();
        return std::nullopt;
    }

    bool has_min = false;
    bool has_max = false;
    bool has_ndv = false;
    double min_v = 0.0;
    double max_v = 0.0;
    double ndv_v = 0.0;

    while (pos < len) {
        skip_ws();
        if (pos >= len || json[pos] != '"') return std::nullopt;
        ++pos;
        const size_t key_start = pos;
        size_t key_end = pos;
        bool closed = false;
        while (pos < len) {
            char c = json[pos++];
            if (c == '\\') {
                if (pos >= len) return std::nullopt;
                ++pos;
            } else if (c == '"') {
                key_end = pos - 1;
                closed = true;
                break;
            }
        }
        if (!closed) return std::nullopt;
        const std::string_view key = json.substr(key_start, key_end - key_start);

        skip_ws();
        if (pos >= len || json[pos] != ':') return std::nullopt;
        ++pos;
        skip_ws();
        if (pos >= len) return std::nullopt;

        if (json[pos] == '"') {
            if (!skip_string()) return std::nullopt;
        } else if (json[pos] == '{' || json[pos] == '[') {
            int depth = 0;
            while (pos < len) {
                char c = json[pos];
                if (c == '"') {
                    if (!skip_string()) return std::nullopt;
                    continue;
                }
                if (c == '{' || c == '[') {
                    ++depth;
                    if (depth > 64) return std::nullopt;
                } else if (c == '}' || c == ']') {
                    --depth;
                    ++pos;
                    if (depth == 0) break;
                    continue;
                }
                ++pos;
            }
            if (depth != 0) return std::nullopt;
        } else {
            const size_t tok_start = pos;
            while (pos < len && json[pos] != ',' && json[pos] != '}' && json[pos] != ']' && !is_json_ws(json[pos])) {
                ++pos;
            }
            if (pos == tok_start) return std::nullopt;
            if (key == "min" || key == "max" || key == "ndv") {
                const char first = json[tok_start];
                bool valid_chars = (first == '-' || (first >= '0' && first <= '9'));
                for (size_t k = tok_start; valid_chars && k < pos; ++k) {
                    const char ch = json[k];
                    if (!((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.' || ch == 'e' || ch == 'E')) {
                        valid_chars = false;
                    }
                }
                if (valid_chars) {
                    std::string tok(json.substr(tok_start, pos - tok_start));
                    char* endptr = nullptr;
                    const double val = std::strtod(tok.c_str(), &endptr);
                    if (endptr == tok.c_str() + tok.size() && std::isfinite(val)) {
                        if (key == "min") {
                            has_min = true;
                            min_v = val;
                        } else if (key == "max") {
                            has_max = true;
                            max_v = val;
                        } else {
                            has_ndv = true;
                            ndv_v = val;
                        }
                    }
                }
            }
        }

        skip_ws();
        if (pos >= len) return std::nullopt;
        if (json[pos] == ',') {
            ++pos;
            skip_ws();
            if (pos >= len || json[pos] == '}') return std::nullopt;
            continue;
        }
        if (json[pos] == '}') {
            ++pos;
            break;
        }
        return std::nullopt;
    }

    skip_ws();
    if (pos != len) return std::nullopt;

    AttrStats st{};
    if (has_min && has_max && std::isfinite(min_v) && std::isfinite(max_v) && min_v <= max_v) {
        st.has_min_max = true;
        st.min_val = min_v;
        st.max_val = max_v;
    }
    if (has_ndv && std::isfinite(ndv_v) && ndv_v >= 1.0) {
        st.has_ndv = true;
        st.ndv = ndv_v;
    }
    if (!st.has_min_max && !st.has_ndv) return std::nullopt;
    return st;
}

bool extract_const_numeric(const SExprPtr& expr, double& out) noexcept {
    if (!expr) return false;
    if (expr->kind == SExprKind::Int) {
        out = static_cast<double>(expr->i_val);
        return true;
    }
    if (expr->kind == SExprKind::Float) {
        if (!std::isfinite(expr->f_val)) return false;
        out = expr->f_val;
        return true;
    }
    return false;
}

bool estimate_scalar_selectivity(
    const AttrStats& st,
    DecimalCmpOp op,
    double rhs,
    double& out_sel
) noexcept {
    if (!std::isfinite(rhs)) return false;
    switch (op) {
        case DecimalCmpOp::EQ:
            if (st.has_ndv) {
                out_sel = clamp01(1.0 / st.ndv);
                return true;
            }
            if (st.has_min_max && st.min_val == st.max_val) {
                out_sel = (rhs == st.min_val) ? 1.0 : 0.0;
                return true;
            }
            return false;
        case DecimalCmpOp::NE:
            if (st.has_ndv) {
                out_sel = clamp01(1.0 - 1.0 / st.ndv);
                return true;
            }
            if (st.has_min_max && st.min_val == st.max_val) {
                out_sel = (rhs != st.min_val) ? 1.0 : 0.0;
                return true;
            }
            return false;
        case DecimalCmpOp::LT:
        case DecimalCmpOp::LE:
            if (!st.has_min_max) return false;
            if (st.max_val == st.min_val) {
                out_sel = ((op == DecimalCmpOp::LT) ? (st.min_val < rhs) : (st.min_val <= rhs)) ? 1.0 : 0.0;
                return true;
            }
            out_sel = clamp01((rhs - st.min_val) / (st.max_val - st.min_val));
            return !std::isnan(out_sel);
        case DecimalCmpOp::GT:
        case DecimalCmpOp::GE:
            if (!st.has_min_max) return false;
            if (st.max_val == st.min_val) {
                out_sel = ((op == DecimalCmpOp::GT) ? (st.min_val > rhs) : (st.min_val >= rhs)) ? 1.0 : 0.0;
                return true;
            }
            out_sel = clamp01((st.max_val - rhs) / (st.max_val - st.min_val));
            return !std::isnan(out_sel);
    }
    return false;
}

bool estimate_between_selectivity(
    const AttrStats& st,
    double lo,
    double hi,
    bool is_cc,
    double& out_sel
) noexcept {
    if (!st.has_min_max || !std::isfinite(lo) || !std::isfinite(hi)) return false;
    if (lo > hi) {
        out_sel = 0.0;
        return true;
    }
    if (st.max_val == st.min_val) {
        out_sel = (st.min_val >= lo && (is_cc ? (st.min_val <= hi) : (st.min_val < hi))) ? 1.0 : 0.0;
        return true;
    }
    const double c_lo = std::clamp(lo, st.min_val, st.max_val);
    const double c_hi = std::clamp(hi, st.min_val, st.max_val);
    out_sel = clamp01((c_hi - c_lo) / (st.max_val - st.min_val));
    return !std::isnan(out_sel);
}

