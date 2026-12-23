#include "vm/impulse_impscm.hpp"
#include "impulse_impk.hpp"
#include "impulse_datalog.hpp"
#include "../impulse_graph_internal.hpp"
#include "vm_internal.hpp"
#include "opcodes/shared/vm_decimal64.hpp"

#undef OP_HALT
#undef OP_NOP
#undef OP_MOV
#undef OP_JMP
#undef OP_SET_CARDINALITY
#undef OP_VEC_BLEND
#undef OP_NODE_FILTER
#undef OP_GATHER_NODE_ATTR
#undef OP_GATHER_EDGE_ATTR

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace impulse::compiler {

using namespace impulse::vm;

namespace {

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

enum class SExprKind { Symbol, Keyword, Param, String, Int, Float, Bool, Null, List };

struct SExpr {
    SExprKind kind = SExprKind::Null;
    std::string text;
    int64_t i_val = 0;
    double f_val = 0.0;
    bool b_val = false;
    std::vector<std::shared_ptr<SExpr>> elems;
};

using SExprPtr = std::shared_ptr<SExpr>;

struct Parser {
    const std::string& src;
    size_t pos = 0;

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

    SExprPtr parse_one() {
        skip_ws();
        if (pos >= src.size()) throw std::runtime_error("PARSE_ERROR: unexpected EOF");
        char c = src[pos];
        if (c == '(' || c == '[') {
            char close = (c == '(') ? ')' : ']';
            ++pos;
            auto node = std::make_shared<SExpr>();
            node->kind = SExprKind::List;
            while (true) {
                skip_ws();
                if (pos >= src.size()) throw std::runtime_error("PARSE_ERROR: unterminated list");
                if (src[pos] == close) { ++pos; break; }
                node->elems.push_back(parse_one());
            }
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
        size_t start = pos;
        while (pos < src.size()) {
            char ch = src[pos];
            if (std::isspace(static_cast<unsigned char>(ch)) || ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == ';') break;
            ++pos;
        }
        std::string tok = src.substr(start, pos - start);
        auto node = std::make_shared<SExpr>();
        node->text = tok;
        if (tok == "#t" || tok == "true") { node->kind = SExprKind::Bool; node->b_val = true; return node; }
        if (tok == "#f" || tok == "false") { node->kind = SExprKind::Bool; node->b_val = false; return node; }
        if (tok == "null") { node->kind = SExprKind::Null; return node; }
        if (!tok.empty() && tok[0] == ':') { node->kind = SExprKind::Keyword; return node; }
        if (!tok.empty() && tok[0] == '$') { node->kind = SExprKind::Param; return node; }
        if ((std::isdigit(static_cast<unsigned char>(tok[0])) ||
             (tok.size() > 1 && tok[0] == '-' && std::isdigit(static_cast<unsigned char>(tok[1]))))) {
            if (tok.find('.') != std::string::npos || tok.find('e') != std::string::npos || tok.find('E') != std::string::npos) {
                node->kind = SExprKind::Float;
                node->f_val = std::strtod(tok.c_str(), nullptr);
                return node;
            }
            node->kind = SExprKind::Int;
            node->i_val = std::strtoll(tok.c_str(), nullptr, 10);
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

    bool is_decimal() const noexcept {
        return type_code == kTypeCodeDecimal64 || type_code == kTypeCodeDecimal64Nullable;
    }

    bool is_nullable() const noexcept {
        return nullable || (type_code & 0x80u) != 0u;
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

struct CompilerCtx {
    const impulse_snapshot_t* snap = nullptr;
    uint64_t opt_flags = kOPT_DEFAULT;
    uint8_t next_r = 0;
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

    void emit_const_i64(uint8_t dst, int64_t val) {
        if (morsel && morsel->hoisted_b) {
            morsel->hoisted_r_mask |= (1u << dst);
            morsel->hoisted_b->emit_load_const_i64(dst, val);
        } else {
            b.emit_load_const_i64(dst, val);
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
            if (is_scalar_bank(kv.second.bank) && kv.second.reg < 16u) {
                mask |= (1u << kv.second.reg);
            }
        }
        return mask;
    }

    uint32_t live_f_mask() const noexcept {
        uint32_t mask = pinned_f_mask;
        for (const auto& kv : env) {
            if (is_any_frontier_bank(kv.second.bank) && kv.second.reg < 16u) {
                mask |= (1u << kv.second.reg);
            }
        }
        return mask;
    }

    uint32_t live_v_mask() const noexcept {
        uint32_t mask = pinned_v_mask;
        for (const auto& kv : env) {
            if (is_vec_bank(kv.second.bank) && kv.second.reg < 16u) {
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
        if (is_scalar_bank(v.bank) && v.reg < 16u) {
            pinned_r_mask |= (1u << v.reg);
        }
    }

    void pin_f(const TypedVal& v) noexcept {
        if (is_any_frontier_bank(v.bank) && v.reg < 16u) {
            pinned_f_mask |= (1u << v.reg);
        }
    }

    void pin_v(const TypedVal& v) noexcept {
        if (is_vec_bank(v.bank) && v.reg < 16u) {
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
                                    (desc.type_code & 0x80u) != 0u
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
                        (desc.type_code & 0x80u) != 0u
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

    TypedVal ensure_decimal(const TypedVal& v, const std::string& op_name) const {
        if (is_decimal_bank(v.bank)) return v;
        if (is_int_bank(v.bank)) {
            // Exact implicit promotion: INT -> DECIMAL(18, 0)
            if (is_scalar_bank(v.bank)) {
                return v.is_const ? TypedVal::const_decimal(v.reg, 18, 0, v.const_val)
                                  : TypedVal::decimal(v.reg, 18, 0);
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
            b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_RESCALE, 0,
                       dst, v.reg, 0, 0, delta, 0u);
            return TypedVal::decimal(dst, new_p, target_scale);
        }
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        pin_v(v);
        uint8_t dst = alloc_v();
        b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_RESCALE, 0,
                   dst, v.reg, 0, 0, delta, 0u);
        return TypedVal::vec_decimal(dst, v.dom_id, new_p, target_scale);
    }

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
        if (l_vec && r_vec && lhs.dom_id != rhs.dom_id) {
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
                b.emit(Opcode::OP_SCALAR_DECIMAL_ALU, sub, 0, dst, a.reg, bv.reg, 0, 0);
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
                if (div_pow == 0) {
                    b.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_MUL_CHK,
                           0, dst, lhs.reg, rhs.reg, 0, 0);
                } else {
                    uint8_t r_div = alloc_r();
                    b.emit_load_const_i64(r_div, kDecimalPow10[static_cast<size_t>(div_pow)]);
                    b.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND,
                           0, dst, lhs.reg, rhs.reg, r_div, 0);
                }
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
            if (!is_safe) {
                TypedVal num = lhs;
                int k = raw_k;
                if (k > 18) {
                    num = rescale_decimal_up(lhs, static_cast<uint8_t>(lhs.scale + (k - 18)));
                    pin_r(num);
                    k = 18;
                }
                uint8_t r_mul = alloc_r();
                b.emit_load_const_i64(r_mul, kDecimalPow10[static_cast<size_t>(k)]);
                b.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND,
                       0, dst, num.reg, r_mul, rhs.reg, 0);
            } else if (raw_k == 0) {
                b.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_DIV_SAFE,
                       0, dst, lhs.reg, rhs.reg, 0, 0);
            } else {
                // Safe-div with 128-bit scaling: check rhs IS NULL or rhs == 0 BEFORE any k > 18 pre-rescale!
                uint8_t r_zero = alloc_pinned_r();
                uint8_t r_is_bad = alloc_pinned_r();
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_IS_NULL, 0,
                       r_is_bad, rhs.reg, 0, 0, 0);
                size_t jcc_null_pc = b.emit(Opcode::OP_JCC, 6u, 0, 0, r_is_bad, 0, 0, 0);
                b.emit_load_const_i64(r_zero, 0LL);
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_I64, 0,
                       r_is_bad, rhs.reg, r_zero, 0, 0);
                size_t jcc_zero_pc = b.emit(Opcode::OP_JCC, 6u, 0, 0, r_is_bad, 0, 0, 0);
                TypedVal num = lhs;
                int k = raw_k;
                if (k > 18) {
                    num = rescale_decimal_up(lhs, static_cast<uint8_t>(lhs.scale + (k - 18)));
                    pin_r(num);
                    k = 18;
                }
                uint8_t r_mul = alloc_r();
                b.emit_load_const_i64(r_mul, kDecimalPow10[static_cast<size_t>(k)]);
                b.emit(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND,
                       0, dst, num.reg, r_mul, rhs.reg, 0);
                size_t jmp_end_pc = b.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
                size_t null_pc = b.pc();
                b.patch_imm32(jcc_null_pc, static_cast<uint32_t>(null_pc - jcc_null_pc));
                b.patch_imm32(jcc_zero_pc, static_cast<uint32_t>(null_pc - jcc_zero_pc));
                b.emit(Opcode::OP_LOAD_CONST, subop::kLOAD_CONST_NULL, 0, dst, 0, 0, 0, 0);
                size_t end_pc = b.pc();
                b.patch_imm32(jmp_end_pc, static_cast<uint32_t>(end_pc - jmp_end_pc));
            }
            return TypedVal::decimal(dst, p, s);
        }

        TypedVal num = lhs;
        if (!l_vec) {
            uint8_t v_num = alloc_pinned_v();
            b.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_I64, FLAG_SCALAR_RHS,
                       v_num, 0, num.reg, 0, out_dom, 0);
            num = TypedVal::vec_decimal(v_num, out_dom, num.precision, num.scale);
        }

        if (!r_vec) {
            int k = raw_k;
            if (is_safe && k > 18) {
                uint8_t dst = alloc_pinned_v();
                uint8_t r_zero = alloc_pinned_r();
                uint8_t r_is_bad = alloc_pinned_r();
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_IS_NULL, 0,
                       r_is_bad, rhs.reg, 0, 0, 0);
                size_t jcc_null_pc = b.emit(Opcode::OP_JCC, 6u, 0, 0, r_is_bad, 0, 0, 0);
                b.emit_load_const_i64(r_zero, 0LL);
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_I64, 0,
                       r_is_bad, rhs.reg, r_zero, 0, 0);
                size_t jcc_zero_pc = b.emit(Opcode::OP_JCC, 6u, 0, 0, r_is_bad, 0, 0, 0);
                TypedVal pre_num = rescale_decimal_up(num, static_cast<uint8_t>(num.scale + (k - 18)));
                pin_v(pre_num);
                uint8_t r_mul = alloc_r();
                b.emit_load_const_i64(r_mul, kDecimalPow10[18]);
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R,
                       FLAG_SCALAR_RHS, dst, pre_num.reg, r_mul, rhs.reg, 0);
                size_t jmp_end_pc = b.emit(Opcode::OP_JMP, 0, 0, 0, 0, 0, 0, 0);
                size_t null_pc = b.pc();
                b.patch_imm32(jcc_null_pc, static_cast<uint32_t>(null_pc - jcc_null_pc));
                b.patch_imm32(jcc_zero_pc, static_cast<uint32_t>(null_pc - jcc_zero_pc));
                uint8_t r_null = alloc_r();
                b.emit(Opcode::OP_LOAD_CONST, subop::kLOAD_CONST_NULL, 0, r_null, 0, 0, 0, 0);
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
                        uint8_t r1 = alloc_pinned_r();
                        b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_RESCALE, 0,
                                   r1, v.reg, 0, 0, delta, 0u);
                        uint8_t r2 = alloc_r();
                        b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                                   r2, r1, 0, 0, tp, 0u);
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
                        uint8_t r1 = alloc_pinned_r();
                        b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_ROUND_SCALE, 0,
                                   r1, v.reg, 0, 0, delta, 0u);
                        uint8_t r2 = alloc_r();
                        b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                                   r2, r1, 0, 0, tp, 0u);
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
                            b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                                       r2, v.reg, 0, 0, tp, 0u);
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
                    uint8_t cur_r = v.reg;
                    if (ts > 0u) {
                        uint8_t r1 = alloc_pinned_r();
                        b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_RESCALE, 0,
                                   r1, cur_r, 0, 0, ts, 0u);
                        cur_r = r1;
                    }
                    uint8_t r2 = alloc_r();
                    b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_BOUND_CHK, 0,
                               r2, cur_r, 0, 0, tp, 0u);
                    return TypedVal::decimal(r2, tp, ts);
                }
                uint8_t cur_v = v.reg;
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
                    b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_F64_TO_DEC, 0,
                               dst, v.reg, 0, 0, ts, tp);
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
            if (is_decimal_bank(v.bank)) {
                if (!is_vec) {
                    uint8_t dst = alloc_r();
                    b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_DEC_TO_F64, 0,
                               dst, v.reg, 0, 0, v.scale, 0u);
                    return TypedVal::scalar(ValBank::ScalarF64, dst);
                }
                uint8_t dst = alloc_v();
                b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_DEC_TO_F64, 0,
                           dst, v.reg, 0, 0, v.scale, 0u);
                return TypedVal::vec(ValBank::VecF64, dst, v.dom_id);
            }
            if (!is_vec) {
                uint8_t dst = alloc_r();
                b.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_I64_TO_F64, 0, dst, v.reg, 0, 0, 0);
                return TypedVal::scalar(ValBank::ScalarF64, dst);
            }
            uint8_t dst = alloc_v();
            b.emit_u16(Opcode::OP_VEC_POINT, subop::kVEC_POINT_VEC_CAST, 0, dst, v.reg, 0, 0, 4u, 0u);
            return TypedVal::vec(ValBank::VecF64, dst, v.dom_id);
        }

        if (target.scalar_bank == ValBank::ScalarI64 || target.scalar_bank == ValBank::ScalarU64) {
            if (is_decimal_bank(v.bank)) {
                if (!is_vec) {
                    if (v.scale == 0u) return TypedVal::scalar(target.scalar_bank, v.reg);
                    uint8_t dst = alloc_r();
                    b.emit_u16(Opcode::OP_SCALAR_DECIMAL_ALU, subop::kSCALAR_DECIMAL_ALU_TRUNC_SCALE, 0,
                               dst, v.reg, 0, 0, v.scale, 0u);
                    return TypedVal::scalar(target.scalar_bank, dst);
                }
                ValBank out_vb = (target.scalar_bank == ValBank::ScalarU64) ? ValBank::VecU64 : ValBank::VecI64;
                if (v.scale == 0u) return TypedVal::vec(out_vb, v.reg, v.dom_id);
                uint8_t dst = alloc_v();
                b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_TRUNC_SCALE, 0,
                           dst, v.reg, 0, 0, v.scale, 0u);
                return TypedVal::vec(out_vb, dst, v.dom_id);
            }
            if (!is_vec) {
                uint8_t dst = alloc_r();
                b.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_F64_TO_I64, 0, dst, v.reg, 0, 0, 0);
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

    void emit_scalar_i64_cmp(DecimalCmpOp op, uint8_t dst, uint8_t a, uint8_t b_reg) {
        switch (op) {
            case DecimalCmpOp::EQ:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::NE:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_NE_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LT:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LE:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_I64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::GT:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_I64, 0, dst, b_reg, a, 0, 0); break;
            case DecimalCmpOp::GE:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_I64, 0, dst, b_reg, a, 0, 0); break;
        }
    }

    void emit_scalar_f64_cmp(DecimalCmpOp op, uint8_t dst, uint8_t a, uint8_t b_reg) {
        switch (op) {
            case DecimalCmpOp::EQ:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_EQ_F64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::NE:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_NE_F64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LT:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_F64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::LE:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_F64, 0, dst, a, b_reg, 0, 0); break;
            case DecimalCmpOp::GT:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LT_F64, 0, dst, b_reg, a, 0, 0); break;
            case DecimalCmpOp::GE:
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_CMP_LE_F64, 0, dst, b_reg, a, 0, 0); break;
        }
    }

    TypedVal emit_folded_vec_cmp(DecimalCmpOp op, const TypedVal& vec_dec, const TypedVal& const_lit, uint16_t out_dom) {
        FoldedDecimalComparison fc = fold_decimal_comparison(
            op, vec_dec.precision, vec_dec.scale, const_lit.const_val, const_lit.scale);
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
        bool any_dec = is_decimal_bank(lhs.bank) || is_decimal_bank(rhs.bank);
        if (any_dec) {
            TypedVal dl = ensure_decimal(lhs, head);
            TypedVal dr = ensure_decimal(rhs, head);
            bool l_vec = is_vec_bank(dl.bank);
            bool r_vec = is_vec_bank(dr.bank);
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
                return emit_folded_vec_cmp(cmp_op, dl, dr, out_dom);
            }
            if (!l_vec && r_vec && dl.is_const) {
                return emit_folded_vec_cmp(flip_cmp_op(cmp_op), dr, dl, out_dom);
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

        if ((is_int_bank(lhs.bank) && is_float_bank(rhs.bank)) ||
            (is_float_bank(lhs.bank) && is_int_bank(rhs.bank))) {
            throw std::runtime_error("TYPE_MISMATCH: implicit int/float comparison forbidden; use (cast ...)");
        }
        if (!is_vec_bank(lhs.bank) && !is_vec_bank(rhs.bank)) {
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
                } else if (lhs.bank == ValBank::ScalarU64 && rhs.bank == ValBank::ScalarU64) {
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
            uint8_t dst = alloc_r();
            if (is_float_bank(lhs.bank)) {
                emit_scalar_f64_cmp(cmp_op, dst, lhs.reg, rhs.reg);
            } else {
                emit_scalar_i64_cmp(cmp_op, dst, lhs.reg, rhs.reg);
            }
            return TypedVal::scalar(ValBank::ScalarBool, dst);
        }
        uint16_t out_dom = is_vec_bank(lhs.bank) ? lhs.dom_id : rhs.dom_id;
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
                if (!is_int_bank(col_bank)) {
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
                FoldedDecimalComparison fc_lo = fold_decimal_comparison(
                    DecimalCmpOp::GE, col_prec, col_scale, dec_lo.const_val, dec_lo.scale);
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
                FoldedDecimalComparison fc_hi = fold_decimal_comparison(
                    hi_cmp, col_prec, col_scale, dec_hi.const_val, dec_hi.scale);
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
        ValBank col_bank = attr_type_to_vec_bank(ai);
        if ((is_int_bank(col_bank) && (is_float_bank(lo_val.bank) || is_float_bank(hi_val.bank))) ||
            (is_float_bank(col_bank) && (is_int_bank(lo_val.bank) || is_int_bank(hi_val.bank)))) {
            throw std::runtime_error("TYPE_MISMATCH: implicit int/float index-scan comparison forbidden; use (cast ...)");
        }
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
        pin_val(lo_val);
        if (ai.is_decimal() || is_decimal_bank(lo_val.bank)) {
            uint16_t col_prec = 0;
            uint8_t col_scale = 0;
            if (ai.is_decimal()) {
                col_prec = ai.precision;
                col_scale = ai.scale;
            } else {
                ValBank col_bank = attr_type_to_vec_bank(ai);
                if (!is_int_bank(col_bank)) {
                    throw std::runtime_error("TYPE_MISMATCH: cannot index-scan non-decimal column '" + attr_name +
                                             "' (" + val_bank_name(col_bank) + ") with DECIMAL; use (cast ...)");
                }
                col_prec = 18u;
                col_scale = 0u;
            }
            TypedVal dec_lo = ensure_decimal(lo_val, op_str);
            if (dec_lo.is_const) {
                FoldedDecimalComparison fc = fold_decimal_comparison(
                    cmp_op, col_prec, col_scale, dec_lo.const_val, dec_lo.scale);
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

        ValBank col_bank = attr_type_to_vec_bank(ai);
        if ((is_int_bank(col_bank) && is_float_bank(lo_val.bank)) ||
            (is_float_bank(col_bank) && is_int_bank(lo_val.bank))) {
            throw std::runtime_error("TYPE_MISMATCH: implicit int/float index-scan comparison forbidden; use (cast ...)");
        }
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
        pin_val(rhs_val);
        if (ai.is_decimal() || is_decimal_bank(rhs_val.bank)) {
            uint16_t col_prec = 0;
            uint8_t col_scale = 0;
            if (ai.is_decimal()) {
                col_prec = ai.precision;
                col_scale = ai.scale;
            } else {
                ValBank col_bank = attr_type_to_vec_bank(ai);
                if (!is_int_bank(col_bank)) {
                    throw std::runtime_error("TYPE_MISMATCH: cannot compare non-decimal column '" + attr_name +
                                             "' (" + val_bank_name(col_bank) + ") with DECIMAL; use (cast ...)");
                }
                col_prec = 18u;
                col_scale = 0u;
            }
            TypedVal dec_rhs = ensure_decimal(rhs_val, op_str);
            if (dec_rhs.is_const) {
                FoldedDecimalComparison fc = fold_decimal_comparison(
                    cmp_op, col_prec, col_scale, dec_rhs.const_val, dec_rhs.scale);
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

        ValBank col_bank = attr_type_to_vec_bank(ai);
        if ((is_int_bank(col_bank) && is_float_bank(rhs_val.bank)) ||
            (is_float_bank(col_bank) && is_int_bank(rhs_val.bank))) {
            throw std::runtime_error("TYPE_MISMATCH: implicit int/float node-filter comparison forbidden; use (cast ...)");
        }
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
                if (!is_int_bank(col_bank)) {
                    throw std::runtime_error("TYPE_MISMATCH: cannot compare non-decimal column '" + attr_name +
                                             "' (" + val_bank_name(col_bank) + ") with DECIMAL; use (cast ...)");
                }
                col_prec = 18u;
                col_scale = 0u;
            }
            TypedVal dec_rhs = ensure_decimal(rhs_val, op_str);
            if (dec_rhs.is_const) {
                FoldedDecimalComparison fc = fold_decimal_comparison(
                    cmp_op, col_prec, col_scale, dec_rhs.const_val, dec_rhs.scale);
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

        ValBank col_bank = attr_type_to_vec_bank(ai);
        if ((is_int_bank(col_bank) && is_float_bank(rhs_val.bank)) ||
            (is_float_bank(col_bank) && is_int_bank(rhs_val.bank))) {
            throw std::runtime_error("TYPE_MISMATCH: implicit int/float node-filter comparison forbidden; use (cast ...)");
        }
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
            return ensure_src_f();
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
                                is_numeric_attr(ai);
                if (can_fuse) {
                    ValBank col_bank = attr_type_to_vec_bank(ai);
                    can_fuse = (is_int_bank(col_bank) && is_int_bank(rhs_val.bank)) ||
                               (is_float_bank(col_bank) && is_float_bank(rhs_val.bank));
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
                                if (consumed[i] || !simple[i].valid) continue;
                                AttrInfo ai = resolve_node_attr(dom_id, simple[i].attr);
                                if (!is_numeric_attr(ai) || !has_range_index(dom_id, ai.attr_id)) continue;
                                if (simple[i].cmp_op == DecimalCmpOp::GE) {
                                    for (size_t j = i + 1u; j < m; ++j) {
                                        if (!consumed[j] && simple[j].valid &&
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
                                if (consumed[i] || !simple[i].valid || simple[i].cmp_op == DecimalCmpOp::NE) continue;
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

                        // C1: Emit index_plans
                        for (const auto& plan : index_plans) {
                            PinGuard step_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                            if (has_cur_f) {
                                pin_f(cur_f);
                            }
                            TypedVal next_f{};
                            if (plan.is_between) {
                                TypedVal lo_val = eval_expr(plan.lo_expr);
                                pin_val(lo_val);
                                TypedVal hi_val = eval_expr(plan.hi_expr);
                                if (is_vec_bank(lo_val.bank) || is_vec_bank(hi_val.bank)) {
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
                                bool always_true_non_null = false;
                                next_f = emit_single_index_scan_val(
                                    dom_id, plan.ai, plan.attr, plan.op_str, plan.cmp_op,
                                    rhs_val, always_true_non_null);
                                if (always_true_non_null) {
                                    continue;
                                }
                            }
                            if (next_f.known_empty) {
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
                        for (const auto& sc : residual_simple) {
                            if (cur_f.known_empty) return cur_f;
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
                            if (cur_f.known_empty) return cur_f;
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
            if (sf.known_empty) return sf;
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
        if (e->elems.size() < 5) throw std::runtime_error("PARSE_ERROR: malformed edge-stream");
        PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
        const std::string& dir = e->elems[1]->text;
        const std::string& rel_name = e->elems[2]->text;
        RelInfo rel = resolve_rel(rel_name);
        TypedVal src_f = eval_expr(e->elems[3]);
        if (src_f.bank != ValBank::Frontier) {
            throw std::runtime_error("TYPE_MISMATCH: edge-stream expects frontier");
        }
        if (src_f.reg >= 8u) {
            throw std::runtime_error("REGISTER_EXHAUSTION: edge-stream source frontier must be in F0..F7");
        }
        pin_f(src_f);
        // OP_WALK_MORSEL clears morsel-private F8..F15 and V8..V15 at morsel exit, so spill/reload live outer high regs.
        const uint32_t outer_live_high_f = live_f_mask() & 0xFF00u;
        const uint32_t outer_live_high_v = live_v_mask() & 0xFF00u;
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

        // Buffer morsel body words separately so any scalar OP_LOAD_CONST inside the body
        // is hoisted cleanly BEFORE OP_WALK_MORSEL (OP_LOAD_CONST is MorselRole::Forbidden).
        VmProgramBuilder outer_b = std::move(b);
        b = VmProgramBuilder();

        auto prev_morsel = std::move(morsel);
        morsel = std::make_unique<MorselScope>();
        morsel->rel = rel;
        morsel->src_var = src_var;
        morsel->tgt_var = tgt_var;
        morsel->edge_var = edge_var;
        morsel->hoisted_b = &outer_b;

        TypedVal result = src_f;
        try {
            for (size_t i = 2; i < lam->elems.size(); ++i) {
                const auto& stmt = lam->elems[i];
                if (stmt->kind != SExprKind::List || stmt->elems.empty()) {
                    throw std::runtime_error("PARSE_ERROR: malformed edge-stream statement");
                }
                const std::string& sh = stmt->elems[0]->text;
                if (sh == "where") {
                    TypedVal pred = eval_expr(stmt->elems[1]);
                    if (pred.bank != ValBank::VecBool) {
                        throw std::runtime_error("TYPE_MISMATCH: where requires bool vector predicate");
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
                    PinGuard stmt_pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                    TypedVal out_vec = eval_expr(stmt->elems[1]);
                    if (out_vec.reg >= 8u) {
                        throw std::runtime_error("REGISTER_EXHAUSTION: scatter-add accumulator must be in V0..V7");
                    }
                    pin_val(out_vec);
                    const std::string& idx_sym = stmt->elems[2]->text;
                    int idx_reg = (idx_sym == tgt_var) ? 9 : ((idx_sym == src_var) ? 8 : -1);
                    if (idx_reg < 0) {
                        throw std::runtime_error("PARSE_ERROR: scatter-add target must be src or tgt cursor");
                    }
                    TypedVal val_expr = eval_expr(stmt->elems[3]);
                    pin_val(val_expr);
                    uint8_t flags = (morsel->pred_reg >= 0) ? FLAG_MASKED_S3 : 0u;
                    uint8_t pred_r = (morsel->pred_reg >= 0) ? static_cast<uint8_t>(morsel->pred_reg) : 0u;
                    if (is_decimal_bank(out_vec.bank) || is_decimal_bank(val_expr.bank)) {
                        TypedVal dec_val = ensure_decimal(val_expr, "scatter-add");
                        if (!is_decimal_bank(out_vec.bank)) {
                            throw std::runtime_error("TYPE_MISMATCH: scatter-add decimal value into non-decimal accumulator");
                        }
                        if (dec_val.scale < out_vec.scale) {
                            dec_val = rescale_decimal_up(dec_val, out_vec.scale);
                        } else if (dec_val.scale > out_vec.scale) {
                            uint8_t v_round = alloc_v();
                            b.emit_u16(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_ROUND_SCALE, 0,
                                       v_round, dec_val.reg, 0, 0,
                                       static_cast<uint16_t>(dec_val.scale - out_vec.scale), 0u);
                            dec_val = TypedVal::vec_decimal(v_round, out_vec.dom_id, out_vec.precision, out_vec.scale);
                        }
                        b.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD_CHK,
                               flags, out_vec.reg, static_cast<uint8_t>(idx_reg), dec_val.reg, pred_r, 0);
                    } else {
                        b.emit(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_SCATTER_ADD,
                               flags, out_vec.reg, static_cast<uint8_t>(idx_reg), val_expr.reg, pred_r, 0);
                    }
                    result = out_vec;
                } else if (sh == "yield-frontier") {
                    TypedVal out_f = eval_expr(stmt->elems[1]);
                    if (out_f.bank != ValBank::Frontier) {
                        throw std::runtime_error("TYPE_MISMATCH: yield-frontier expects frontier");
                    }
                    if (out_f.reg >= 8u) {
                        throw std::runtime_error("REGISTER_EXHAUSTION: yield-frontier output register must be in F0..F7");
                    }
                    pin_val(out_f);
                    mutated_f_mask |= static_cast<uint16_t>(1u << out_f.reg);
                    const std::string& idx_sym = stmt->elems[2]->text;
                    uint8_t idx_reg = (idx_sym == tgt_var) ? 9u : 8u;
                    uint8_t flags = (morsel->pred_reg >= 0) ? FLAG_MASKED_S3 : 0u;
                    uint8_t pred_r = (morsel->pred_reg >= 0) ? static_cast<uint8_t>(morsel->pred_reg) : 0u;
                    b.emit_u16(Opcode::OP_MORSEL_COMMIT, subop::kMORSEL_COMMIT_YIELD_FRONTIER,
                               flags, out_f.reg, idx_reg, 0, pred_r, out_f.dom_id, 0);
                    result = TypedVal::frontier(out_f.reg, out_f.dom_id);
                } else {
                    result = eval_expr(stmt);
                }
            }
        } catch (...) {
            b = std::move(outer_b);
            morsel = std::move(prev_morsel);
            throw;
        }
        std::vector<uint64_t> body_words = b.words();
        b = std::move(outer_b);
        morsel = std::move(prev_morsel);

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

    TypedVal eval_expr(const SExprPtr& e) {
        const bool cur_tail = in_tail_pos;
        in_tail_pos = false;
        if (e->kind == SExprKind::Int) {
            uint8_t r = alloc_r();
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
            return TypedVal::scalar(ValBank::ScalarStr, r);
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
                const uint8_t vreg = alloc_v();
                b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, vreg, 0, 0, 0,
                           v.lazy_param_id, v.lazy_param_tag);
                TypedVal loaded = v;
                loaded.reg = vreg;
                loaded.is_lazy_param = false;
                return loaded;
            }
            if (v.is_spilled) {
                const uint8_t slot = v.spill_slot;
                const uint8_t sub = is_any_frontier_bank(v.bank) ? 1u
                                  : is_vec_bank(v.bank) ? 2u : 0u;
                const uint8_t new_reg = (sub == 1u) ? alloc_f()
                                      : (sub == 2u) ? alloc_v() : alloc_r();
                b.emit_u16(Opcode::OP_RELOAD, sub, 0, new_reg, 0, 0, 0, slot, 0);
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
                        bind_last_use[i] = (it != next_use.end()) ? it->second : 0u;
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
                    in_tail_pos = (i + 1u == e->elems.size());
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
                if (id0.dom_id != 0xFFFFu && id0.dom_id != dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: seed id domain mismatch");
                }
                b.emit_u16(Opcode::OP_FSEED, subop::kFSEED_SINGLE_REG, 0, dst, id0.reg, 0, 0, 0, dom);
                for (size_t i = 3; i < e->elems.size(); ++i) {
                    TypedVal idi = eval_expr(e->elems[i]);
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
            const std::string& dir = e->elems[1]->text;
            RelInfo rel = resolve_rel(e->elems[2]->text);
            TypedVal src_f = eval_expr(e->elems[3]);
            if (src_f.bank != ValBank::Frontier) throw std::runtime_error("TYPE_MISMATCH: walk expects frontier");
            pin_f(src_f);

            bool trans_plus = false, trans_star = false;
            bool has_exclude = false;
            TypedVal excl_f{};
            for (size_t i = 4; i < e->elems.size(); ++i) {
                if (e->elems[i]->kind == SExprKind::Keyword) {
                    const std::string& kw = e->elems[i]->text;
                    if (kw == ":transitive+") trans_plus = true;
                    else if (kw == ":transitive*") trans_star = true;
                    else if (kw == ":exclude" && i + 1 < e->elems.size()) {
                        excl_f = eval_expr(e->elems[++i]);
                        pin_f(excl_f);
                        has_exclude = true;
                    }
                }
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
                if (!uses_csc && rd.csr_row_off_bytes == 0u) {
                    throw std::runtime_error("MISSING_TOPOLOGY: relation '" + rel_name + "' does not have forward CSR topology");
                }
            }

            const uint16_t expected_src_dom = is_rev ? rel.tgt_dom : rel.src_dom;
            const uint16_t out_dom = is_rev ? rel.src_dom : rel.tgt_dom;

            uint16_t attr_id = 0xFFFFu;
            if (has_edge_attr) {
                AttrInfo ai = resolve_edge_attr(rel, edge_attr_name);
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

            uint8_t dst_v = alloc_v();
            if (has_accum) {
                b.emit(Opcode::OP_MOV, subop::kMOV_V, 0, dst_v, accum_v.reg, 0, 0, 0);
            }
            b.emit_u16(Opcode::OP_SPMV, sub, flags, dst_v, src_f.reg, s2, s3, rel.rel_id, attr_id);
            ValBank out_bank = (sub == subop::kSPMV_FWD_FIRST_SRC || sub == subop::kSPMV_FWD_ARGMIN_PLUS)
                                   ? ValBank::VecU64
                                   : ValBank::VecF64;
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
            RelInfo rel = resolve_rel(e->elems[2]->text);
            if (rel.src_dom != rel.tgt_dom)
                throw std::runtime_error("DOMAIN_MISMATCH: walk-bounded requires endo relation");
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
            RelInfo rel = resolve_rel(e->elems[2]->text);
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
            if (sub != subop::kLANE_REDUCE_ATTR_COUNT && !is_float_bank(vec.bank) &&
                !is_int_bank(vec.bank) && !is_decimal_bank(vec.bank))
                throw std::runtime_error("TYPE_MISMATCH: lane-reduce-attr requires numeric vector");
            uint8_t dst_v = alloc_v();
            b.emit(Opcode::OP_LANE_REDUCE_ATTR, sub, 0, dst_v, lf.reg, vec.reg, 0, 0);
            return TypedVal::vec((sub == subop::kLANE_REDUCE_ATTR_COUNT) ? ValBank::VecU64 : ValBank::VecF64, dst_v, 0xFFFFu);
        }

        if (head == "repeat") {
            // (repeat count (var init-expr) body-expr)
            if (e->elems.size() != 4 || e->elems[2]->kind != SExprKind::List ||
                e->elems[2]->elems.size() != 2 || e->elems[2]->elems[0]->kind != SExprKind::Symbol) {
                throw std::runtime_error("PARSE_ERROR: (repeat count (var init-expr) body-expr)");
            }
            const std::string& vname = e->elems[2]->elems[0]->text;
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal init_v = eval_expr(e->elems[2]->elems[1]);
            if (e->elems[1]->kind == SExprKind::Int && e->elems[1]->i_val == 0) {
                return init_v;
            }
            pin_val(init_v);
            TypedVal state_v = init_v;
            state_v.is_const = false;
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
            } else {
                TypedVal cv = eval_expr(e->elems[1]);
                if (!is_scalar_bank(cv.bank) || !is_int_bank(cv.bank))
                    throw std::runtime_error("TYPE_MISMATCH: repeat count must be scalar integer");
                b.emit(Opcode::OP_MOV, subop::kMOV_R, 0, cnt_r, cv.reg, 0, 0, 0);
                jcc_skip_pc = b.pc();
                b.emit(Opcode::OP_JCC, subop::kJCC_JFALSE_OR_NULL_R, 0, 0, cnt_r, 0, 0, 0);
            }
            size_t loop_head = b.pc();
            bool had_prev = env.count(vname) > 0;
            TypedVal prev_val{};
            if (had_prev) prev_val = env[vname];
            env[vname] = state_v;
            TypedVal next_v = eval_expr(e->elems[3]);
            if (had_prev) env[vname] = prev_val;
            else env.erase(vname);
            if (next_v.bank != state_v.bank || next_v.dom_id != state_v.dom_id)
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
                    idx += 2;
                } else {
                    throw std::runtime_error("PARSE_ERROR: unknown fixpoint option '" + kw + "'");
                }
            }
            if (idx + 1 != e->elems.size())
                throw std::runtime_error("PARSE_ERROR: fixpoint expects single body expression");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal init_v = eval_expr(e->elems[1]->elems[1]);
            pin_val(init_v);
            const bool is_f = is_any_frontier_bank(init_v.bank);
            const bool is_v = is_vec_bank(init_v.bank) && (is_float_bank(init_v.bank) || is_int_bank(init_v.bank) || is_decimal_bank(init_v.bank));
            if (!is_f && !is_v)
                throw std::runtime_error("TYPE_MISMATCH: fixpoint state must be frontier, lane-frontier, or numeric vector");
            TypedVal state_v = init_v;
            state_v.is_const = false;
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
            bool had_prev = env.count(vname) > 0;
            TypedVal prev_val{};
            if (had_prev) prev_val = env[vname];
            env[vname] = state_v;
            TypedVal next_v = eval_expr(e->elems[idx]);
            if (had_prev) env[vname] = prev_val;
            else env.erase(vname);
            if (next_v.bank != state_v.bank || next_v.dom_id != state_v.dom_id)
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
            std::vector<std::string> names;
            std::vector<TypedVal> states;
            std::vector<std::pair<bool, TypedVal>> saved;
            for (const auto& bind : bindings) {
                if (bind->kind != SExprKind::List || bind->elems.size() != 2 ||
                    bind->elems[0]->kind != SExprKind::Symbol)
                    throw std::runtime_error("PARSE_ERROR: malformed fixpoint-multi binding");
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
            for (size_t i = 0; i < names.size(); ++i) {
                bool had = env.count(names[i]) > 0;
                saved.push_back({had, had ? env[names[i]] : TypedVal{}});
                env[names[i]] = states[i];
            }
            size_t loop_head = b.pc();
            emit_const_i64(chg_r, 0);
            std::vector<TypedVal> nexts;
            {
                PinGuard pg_step(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                for (size_t i = 0; i < names.size(); ++i) {
                    TypedVal nv = eval_expr(step_elems[i + 1]);
                    if (nv.bank != states[i].bank || nv.dom_id != states[i].dom_id)
                        throw std::runtime_error("TYPE_MISMATCH: fixpoint-multi step type/domain mismatch");
                    pin_val(nv);
                    nexts.push_back(nv);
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
            TypedVal res = eval_expr(e->elems[idx + 1]);
            for (size_t i = 0; i < names.size(); ++i) {
                if (saved[i].first) env[names[i]] = saved[i].second;
                else env.erase(names[i]);
            }
            return res;
        }

        if (head == "implog" || head == "impk") {
            // Cross-DSL inline splicing: (implog "...") or (impk "...")
            if (e->elems.size() != 2 || e->elems[1]->kind != SExprKind::String) {
                throw std::runtime_error("PARSE_ERROR: (" + head + " \"source\")");
            }
            std::string lowered = (head == "implog")
                ? impulse::datalog::DatalogParser::lower_to_impscm(e->elems[1]->text, snap)
                : impulse::impk::ImpKCompiler::lower_to_impscm(e->elems[1]->text, snap);
            Parser embedded_p(lowered);
            SExprPtr parsed = embedded_p.parse_one();
            if (!parsed || parsed->kind != SExprKind::List || parsed->elems.empty() ||
                parsed->elems[0]->kind != SExprKind::Symbol || parsed->elems[0]->text != "query") {
                throw std::runtime_error("PARSE_ERROR: embedded " + head + " did not lower to (query ...)");
            }
            std::function<TypedVal(const SExprPtr&)> eval_embedded = [&](const SExprPtr& node) -> TypedVal {
                if (node->kind == SExprKind::List && !node->elems.empty() && node->elems[0]->kind == SExprKind::Symbol) {
                    const std::string& h = node->elems[0]->text;
                    if (h == "let" && node->elems.size() == 3) {
                        std::vector<std::pair<std::string, std::pair<bool, TypedVal>>> saved_b;
                        for (const auto& bnd : node->elems[1]->elems) {
                            const std::string& vn = bnd->elems[0]->text;
                            TypedVal vv = eval_expr(bnd->elems[1]);
                            bool had = env.count(vn) > 0;
                            saved_b.push_back({vn, {had, had ? env[vn] : TypedVal{}}});
                            env[vn] = vv;
                        }
                        TypedVal r = eval_embedded(node->elems[2]);
                        for (auto it = saved_b.rbegin(); it != saved_b.rend(); ++it) {
                            if (it->second.first) env[it->first] = it->second.second;
                            else env.erase(it->first);
                        }
                        return r;
                    }
                    if (h == "collect" && node->elems.size() >= 2) {
                        return eval_expr(node->elems.back());
                    }
                }
                return eval_expr(node);
            };
            return eval_embedded(parsed->elems.back());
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
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_CC_AFFOREST, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":kcore") {
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_KCORE_NUMS, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":kcore-frontier") {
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
                uint8_t dst_r = alloc_r();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_TRI_COUNT_TOTAL, 0, dst_r, 0, 0, 0,
                           rel.rel_id, 0);
                return TypedVal::scalar(ValBank::ScalarU64, dst_r);
            }
            if (kind == ":triangles-vec") {
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_TRI_COUNT_VEC, 0, dst_v, 0, 0, 0,
                           rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":scc") {
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_SCC_FB_COLOR, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":topo-sort") {
                uint8_t dst_v = alloc_v();
                b.emit_u16(Opcode::OP_GRAPH_KERNEL, subop::kGRAPH_KERNEL_TOPO_SORT, 0, dst_v, 0, 0, 0, rel.rel_id, 0);
                return TypedVal::vec(ValBank::VecU64, dst_v, rel.src_dom);
            }
            if (kind == ":lpa") {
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
                uint16_t attr_id = 0xFFFFu;
                if (e->elems.size() == 4) {
                    if (e->elems[3]->kind != SExprKind::String) {
                        throw std::runtime_error("PARSE_ERROR: :msf-boruvka weight attr must be string");
                    }
                    AttrInfo ai = resolve_edge_attr(rel, e->elems[3]->text);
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
            if (!is_scalar_bank(init_val.bank)) {
                throw std::runtime_error("TYPE_MISMATCH: vec-fill requires scalar initial value");
            }
            if ((ts.scalar_bank == ValBank::ScalarF64 && !is_float_bank(init_val.bank)) ||
                ((ts.scalar_bank == ValBank::ScalarI64 || ts.scalar_bank == ValBank::ScalarU64) && !is_int_bank(init_val.bank)) ||
                (ts.scalar_bank == ValBank::ScalarBool && !is_bool_bank(init_val.bank))) {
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
            if (e->elems.size() != 3 || e->elems[2]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (edge-attr edge \"attr\")");
            AttrInfo ai = resolve_edge_attr(morsel->rel, e->elems[2]->text);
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
                        b.emit(Opcode::OP_SCALAR_3VL, sub, 0, dst, acc.reg, rhs.reg, 0, 0);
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
                b.emit(Opcode::OP_SCALAR_3VL, subop::kSCALAR_3VL_NOT, 0, dst, v.reg, 0, 0, 0);
                return TypedVal::scalar(ValBank::ScalarBool, dst);
            }
            throw std::runtime_error(std::string("TYPE_MISMATCH: not expects BOOL vector or scalar, got ") +
                                     val_bank_name(v.bank));
        }

        if (head == "vec-at") {
            if (!morsel) throw std::runtime_error("PARSE_ERROR: vec-at only valid inside edge-stream");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            TypedVal vec = eval_expr(e->elems[1]);
            pin_val(vec);
            const std::string& cursor = e->elems[2]->text;
            int idx_v = (cursor == morsel->src_var) ? 8 : ((cursor == morsel->tgt_var) ? 9 : -1);
            if (idx_v < 0) throw std::runtime_error("UNBOUND_SYMBOL: unknown morsel cursor '" + cursor + "'");
            uint8_t dst_v = alloc_v();
            b.emit(Opcode::OP_GATHER_VEC, subop::kGATHER_VEC_GATHER, 0,
                   dst_v, vec.reg, static_cast<uint8_t>(idx_v), 0, 0);
            return is_decimal_bank(vec.bank)
                ? TypedVal::vec_decimal(dst_v, vec.dom_id, vec.precision, vec.scale)
                : TypedVal::vec(vec.bank, dst_v, vec.dom_id);
        }

        if (head == "reduce") {
            if (e->elems.size() < 3) throw std::runtime_error("PARSE_ERROR: (reduce :kind v [:mask f])");
            PinGuard pg_red(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            const std::string& kind = e->elems[1]->text;
            TypedVal v = eval_expr(e->elems[2]);
            if (!is_vec_bank(v.bank)) throw std::runtime_error("TYPE_MISMATCH: reduce expects vector");
            pin_val(v);
            uint8_t flags = 0;
            uint8_t mask_f = 0;
            if (e->elems.size() >= 5 && e->elems[3]->text == ":mask") {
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
                    b.emit(Opcode::OP_SCALAR_DECIMAL_ALU, sub, 0, dst, v.reg, 0, 0, 0);
                    return TypedVal::decimal(dst, v.precision, v.scale);
                }
                uint8_t dst = alloc_dst_v(&v, nullptr, pg.saved_v);
                uint8_t sub = (head == "abs") ? subop::kVEC_DECIMAL_ALU_ABS_CHK
                                              : subop::kVEC_DECIMAL_ALU_NEG_CHK;
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, sub, 0, dst, v.reg, 0, 0, 0);
                return TypedVal::vec_decimal(dst, v.dom_id, v.precision, v.scale);
            }
            if (v.bank == ValBank::ScalarF64) {
                uint8_t dst = alloc_dst_r(&v, nullptr, pg.saved_r);
                uint8_t sub = (head == "abs") ? subop::kSCALAR_FP_ALU_ABS : subop::kSCALAR_FP_ALU_NEG;
                b.emit(Opcode::OP_SCALAR_FP_ALU, sub, 0, dst, v.reg, 0, 0, 0);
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
                b.emit(Opcode::OP_SCALAR_FP_ALU, subop::kSCALAR_FP_ALU_SQRT, 0, dst, v.reg, 0, 0, 0);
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
            if (is_str_bank(lhs.bank) || is_str_bank(rhs.bank) ||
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
                uint8_t dst = alloc_dst_r(&lhs, &rhs, pg.saved_r);
                if (li && ri) {
                    uint8_t asub = subop::kSCALAR_INT_ALU_ADD;
                    if (head == "-") asub = subop::kSCALAR_INT_ALU_SUB;
                    else if (head == "*") asub = subop::kSCALAR_INT_ALU_MUL;
                    else if (head == "/" || head == "safe-div") asub = subop::kSCALAR_INT_ALU_DIV_S;
                    b.emit(Opcode::OP_SCALAR_INT_ALU, asub, 0, dst, lhs.reg, rhs.reg, 0, 0);
                    return TypedVal::scalar(ValBank::ScalarI64, dst);
                }
                uint8_t fsub = subop::kSCALAR_FP_ALU_ADD;
                if (head == "-") fsub = subop::kSCALAR_FP_ALU_SUB;
                else if (head == "*") fsub = subop::kSCALAR_FP_ALU_MUL;
                else if (head == "/" || head == "safe-div") fsub = subop::kSCALAR_FP_ALU_DIV;
                b.emit(Opcode::OP_SCALAR_FP_ALU, fsub, 0, dst, lhs.reg, rhs.reg, 0, 0);
                return TypedVal::scalar(ValBank::ScalarF64, dst);
            }
            bool l_vec = is_vec_bank(lhs.bank);
            bool r_vec = is_vec_bank(rhs.bank);
            if (l_vec && r_vec && lhs.dom_id != rhs.dom_id) {
                throw std::runtime_error("DOMAIN_MISMATCH: vector arithmetic domain mismatch");
            }
            uint16_t out_dom = l_vec ? lhs.dom_id : rhs.dom_id;
            // Signed 64-bit integer vector arithmetic: preserve exact TAG_I64 via
            // OP_VEC_DECIMAL_ALU (MORSEL_BODY_OK, zero f64 coercion / precision loss).
            if (li && ri && lhs.bank != ValBank::VecU64 && rhs.bank != ValBank::VecU64) {
                uint8_t isub = subop::kVEC_DECIMAL_ALU_ADD_CHK;
                if (head == "-") isub = subop::kVEC_DECIMAL_ALU_SUB_CHK;
                else if (head == "*") isub = subop::kVEC_DECIMAL_ALU_MUL_CHK;
                else if (head == "/") isub = subop::kVEC_DECIMAL_ALU_DIV_ROUND;
                else if (head == "safe-div") isub = subop::kVEC_DECIMAL_ALU_DIV_SAFE;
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
                    PinGuard pg_neg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                    pin_v(rhs);
                    uint8_t neg_v = alloc_pinned_v();
                    b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_NEG_CHK, 0, neg_v, rhs.reg, 0, 0, 0);
                    uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
                    b.emit(Opcode::OP_VEC_DECIMAL_ALU, subop::kVEC_DECIMAL_ALU_ADD_CHK, FLAG_SCALAR_RHS, dst, neg_v, lhs.reg, 0, 0);
                    return TypedVal::vec(ValBank::VecI64, dst, out_dom);
                }
                if (morsel) {
                    throw std::runtime_error("PARSE_ERROR: scalar / vector integer division is not supported inside edge-stream morsels");
                }
                if (out_dom == 0xFFFFu) {
                    throw std::runtime_error("DOMAIN_MISMATCH: scalar / vector integer division requires domain-bound vector");
                }
                PinGuard pg_bcast(pinned_r_mask, pinned_f_mask, pinned_v_mask);
                pin_v(rhs);
                uint8_t v_lhs = alloc_pinned_v();
                b.emit_u16(Opcode::OP_VEC_INIT, subop::kVEC_INIT_DOM_I64, FLAG_SCALAR_RHS, v_lhs, 0, lhs.reg, 0, out_dom, 0);
                uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
                b.emit(Opcode::OP_VEC_DECIMAL_ALU, isub, 0, dst, v_lhs, rhs.reg, 0, 0);
                return TypedVal::vec(ValBank::VecI64, dst, out_dom);
            }
            uint8_t msub = subop::kVEC_MATH_ARITH_ADD;
            if (head == "-") msub = subop::kVEC_MATH_ARITH_SUB;
            else if (head == "*") msub = subop::kVEC_MATH_ARITH_MUL;
            else if (head == "/" || head == "safe-div") msub = subop::kVEC_MATH_ARITH_DIV;
            ValBank out_bank = (lf || rf) ? ValBank::VecF64 : ValBank::VecI64;
            if (l_vec && r_vec) {
                uint8_t dst = alloc_dst_v(&lhs, &rhs, pg.saved_v);
                b.emit(Opcode::OP_VEC_MATH_ARITH, msub, 0, dst, lhs.reg, rhs.reg, 0, 0);
                return TypedVal::vec(out_bank, dst, out_dom);
            }
            if (l_vec) {
                uint8_t dst = alloc_dst_v(&lhs, nullptr, pg.saved_v);
                b.emit(Opcode::OP_VEC_MATH_ARITH, msub, FLAG_SCALAR_RHS, dst, lhs.reg, rhs.reg, 0, 0);
                return TypedVal::vec(out_bank, dst, out_dom);
            }
            // scalar <op> vec
            if (head == "+" || head == "*") {
                uint8_t dst = alloc_dst_v(&rhs, nullptr, pg.saved_v);
                b.emit(Opcode::OP_VEC_MATH_ARITH, msub, FLAG_SCALAR_RHS, dst, rhs.reg, lhs.reg, 0, 0);
                return TypedVal::vec(out_bank, dst, out_dom);
            }
            // Non-commutative scalar - vec or scalar / vec: broadcast scalar into domain vector
            PinGuard pg_bcast(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            pin_v(rhs);
            uint8_t v_lhs = alloc_pinned_v();
            uint8_t init_sub = (out_bank == ValBank::VecF64) ? subop::kVEC_INIT_DOM_F64 : subop::kVEC_INIT_DOM_I64;
            b.emit_u16(Opcode::OP_VEC_INIT, init_sub, FLAG_SCALAR_RHS, v_lhs, 0, lhs.reg, 0, out_dom, 0);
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
            if (e->elems.size() < 4 || e->elems[1]->kind != SExprKind::Keyword || e->elems[2]->kind != SExprKind::String)
                throw std::runtime_error("PARSE_ERROR: (collect :kind \"name\" expr [:mask f])");
            PinGuard pg(pinned_r_mask, pinned_f_mask, pinned_v_mask);
            const std::string& kind = e->elems[1]->text;
            const std::string& cname = e->elems[2]->text;
            TypedVal v = eval_expr(e->elems[3]);
            pin_val(v);
            uint16_t slot = output_slot++;
            output_names.push_back(cname);
            std::string ckind = (!kind.empty() && kind[0] == ':') ? kind.substr(1) : kind;
            output_schema.push_back(v.to_output_meta(cname, ckind));
            uint8_t flags = 0;
            uint8_t mask_f = 0;
            if (e->elems.size() >= 6 && e->elems[4]->text == ":mask") {
                TypedVal mf = eval_expr(e->elems[5]);
                pin_val(mf);
                flags = FLAG_MASKED_S3;
                mask_f = mf.reg;
            }
            if (kind == ":frontier-bitset") {
                b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_BITSET, flags, 0, v.reg, 0, mask_f, slot, 0);
            } else if (kind == ":frontier-ids") {
                b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_FRONTIER_IDS, flags, 0, v.reg, 0, mask_f, slot, 0);
            } else if (kind == ":vec") {
                b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_VEC, flags, 0, v.reg, 0, mask_f, slot, 0);
            } else if (kind == ":scalar") {
                b.emit_u16(Opcode::OP_COLLECT, subop::kCOLLECT_SCALAR, flags, 0, v.reg, 0, mask_f, slot, 0);
            } else {
                throw std::runtime_error("PARSE_ERROR: unknown collect kind '" + kind + "'");
            }
            return v;
        }

        throw std::runtime_error("PARSE_ERROR: unsupported ImpScheme v0.11 form '" + head + "'");
    }
};

bool is_cse_bailout_op(uint8_t op_raw) noexcept {
    switch (static_cast<Opcode>(op_raw)) {
        case Opcode::OP_JMP:
        case Opcode::OP_JCC:
        case Opcode::OP_LOOP_DECR:
        case Opcode::OP_CALL:
        case Opcode::OP_RET:
        case Opcode::OP_WALK_MORSEL:
        case Opcode::OP_FILTER_MORSEL:
        case Opcode::OP_MORSEL_COMMIT:
        case Opcode::OP_MORSEL_END:
        case Opcode::OP_SPILL:
        case Opcode::OP_RELOAD:
        case Opcode::OP_SWAP:
            return true;
        default:
            return false;
    }
}

bool is_dce_control_bailout_op(uint8_t op_raw) noexcept {
    switch (static_cast<Opcode>(op_raw)) {
        case Opcode::OP_JMP:
        case Opcode::OP_JCC:
        case Opcode::OP_LOOP_DECR:
        case Opcode::OP_CALL:
        case Opcode::OP_RET:
        case Opcode::OP_SWAP:
            return true;
        default:
            return false;
    }
}

// Returns destination bank for pure register-producing ops: 0=R, 1=F, 2=V, -1=unknown/bailout.
int pure_dst_bank(uint8_t op_raw, uint8_t subop) noexcept {
    switch (static_cast<Opcode>(op_raw)) {
        case Opcode::OP_LOAD_CONST:
        case Opcode::OP_SCALAR_INT_ALU:
        case Opcode::OP_SCALAR_FP_ALU:
        case Opcode::OP_SCALAR_3VL:
        case Opcode::OP_SCALAR_DECIMAL_ALU:
        case Opcode::OP_SET_CARDINALITY:
        case Opcode::OP_SET_CONTAINS:
        case Opcode::OP_VEC_REDUCE:
        case Opcode::OP_HAS_TOPOLOGY:
            return 0; // R
        case Opcode::OP_FSEED:
        case Opcode::OP_INIT_DOMAIN_SPAN:
        case Opcode::OP_SET_OP:
        case Opcode::OP_SET_COMPLEMENT:
        case Opcode::OP_WALK:
        case Opcode::OP_WALK_FILTERED:
        case Opcode::OP_NODE_FILTER:
        case Opcode::OP_INDEX_SCAN:
            return 1; // F
        case Opcode::OP_GRAPH_KERNEL:
            if (subop == subop::kGRAPH_KERNEL_TRI_COUNT_TOTAL || subop == subop::kGRAPH_KERNEL_MSF_BORUVKA) return 0;
            if (subop == subop::kGRAPH_KERNEL_KCORE_FRONTIER) return 1;
            if (subop <= 15u) return 2;
            return -1;
        case Opcode::OP_SPMV:
        case Opcode::OP_LOAD_COLUMN:
        case Opcode::OP_GATHER_VEC:
        case Opcode::OP_VEC_CMP:
        case Opcode::OP_VEC_STR_PRED:
        case Opcode::OP_VEC_MATH_ARITH:
        case Opcode::OP_VEC_MATH_EXP_LOG:
        case Opcode::OP_VEC_MATH_TRIG_HYP:
        case Opcode::OP_VEC_MATH_ACT:
        case Opcode::OP_VEC_INT_BITWISE:
        case Opcode::OP_VEC_TERNARY:
        case Opcode::OP_VEC_BLEND:
        case Opcode::OP_COALESCE:
        case Opcode::OP_VEC_INIT:
        case Opcode::OP_VEC_DECIMAL_ALU:
            return 2; // V
        case Opcode::OP_GATHER_NODE_ATTR:
            return (subop == subop::kGATHER_NODE_ATTR_SCALAR) ? 0 : 2;
        case Opcode::OP_GATHER_EDGE_ATTR:
            return (subop == subop::kGATHER_EDGE_ATTR_SCALAR) ? 0 : 2;
        case Opcode::OP_VEC_3VL_OP:
            return (subop == subop::kVEC_3VL_OP_ASSERT_FINITE) ? -1 : 2;
        case Opcode::OP_DEGREE:
            if (subop == subop::kDEGREE_VEC_FWD_V || subop == subop::kDEGREE_VEC_REV_V) return 2;
            if (subop == subop::kDEGREE_SUM_FWD_R || subop == subop::kDEGREE_SUM_REV_R ||
                subop == subop::kDEGREE_NODE_FWD_R || subop == subop::kDEGREE_NODE_REV_R) return 0;
            return -1;
        case Opcode::OP_LOAD_CONST_POOL:
            if (subop == subop::kLOAD_CONST_POOL_STR) return 0;
            if (subop == subop::kLOAD_CONST_POOL_FRONTIER) return 1;
            if (subop == subop::kLOAD_CONST_POOL_VEC) return 2;
            return -1;
        case Opcode::OP_LOAD_PARAM:
            return (subop == subop::kLOAD_PARAM_SCALAR) ? 0
                 : (subop == subop::kLOAD_PARAM_FRONTIER ? 1 : 2);
        case Opcode::OP_MOV:
            if (subop == subop::kMOV_R || subop == subop::kMOV_CLEAR_R) return 0;
            if (subop == subop::kMOV_F || subop == subop::kMOV_CLEAR_F) return 1;
            if (subop == subop::kMOV_V || subop == subop::kMOV_CLEAR_V) return 2;
            return -1;
        case Opcode::OP_SET_CONVERT:
            return (subop == subop::kSET_CONVERT_V2F_IDS || subop == subop::kSET_CONVERT_B2F) ? 1 : 2;
        case Opcode::OP_VEC_POINT:
            return (subop == subop::kVEC_POINT_VEC_GET || subop == subop::kVEC_POINT_VEC_LEN) ? 0 : 2;
        default:
            return -1;
    }
}

bool is_straight_line_root_op(uint8_t op_raw, uint8_t subop) noexcept {
    switch (static_cast<Opcode>(op_raw)) {
        case Opcode::OP_HALT:
        case Opcode::OP_NOP:
        case Opcode::OP_TRAP:
        case Opcode::OP_THROW:
        case Opcode::OP_SET_MAX_DOP:
        case Opcode::OP_ASSERT:
        case Opcode::OP_STABLE_CHECK:
        case Opcode::OP_COLLECT:
            return true;
        case Opcode::OP_VEC_3VL_OP:
            return subop == subop::kVEC_3VL_OP_ASSERT_FINITE;
        default:
            return false;
    }
}

// Returns a packed 32-bit mask of source registers read by instruction word w:
// bits 0..15 are R0..R15 and bits 16..31 are V0..V15.
uint32_t read_rv_masks(uint64_t w) noexcept {
    const Opcode op = static_cast<Opcode>(IMP_OPCODE(w));
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;
    uint16_t r_mask = 0u;
    uint16_t v_mask = 0u;

    switch (op) {
        case Opcode::OP_HALT:
        case Opcode::OP_NOP:
        case Opcode::OP_TRAP:
        case Opcode::OP_LOAD_CONST:
        case Opcode::OP_LOAD_CONST_POOL:
        case Opcode::OP_LOAD_PARAM:
        case Opcode::OP_LOAD_COLUMN:
        case Opcode::OP_HAS_TOPOLOGY:
        case Opcode::OP_SET_OP:
        case Opcode::OP_SET_COMPLEMENT:
        case Opcode::OP_SET_CARDINALITY:
        case Opcode::OP_WALK:
            break;
        case Opcode::OP_STABLE_CHECK:
            if (subop == subop::kSTABLE_CHECK_VEC_L1) {
                v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_THROW:
            if (subop == subop::kTHROW_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_SET_MAX_DOP:
            if (subop == subop::kSET_MAX_DOP_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_GRAPH_KERNEL:
            if (subop == subop::kGRAPH_KERNEL_PAGERANK_PULL ||
                subop == subop::kGRAPH_KERNEL_LINK_PRED_CN ||
                subop == subop::kGRAPH_KERNEL_LINK_PRED_JACCARD) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGRAPH_KERNEL_PPR_ACL) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_ASSERT:
            if (subop == subop::kASSERT_TRUE_R ||
                subop == subop::kASSERT_NOT_NULL_R ||
                subop == subop::kASSERT_IS_NULL_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_COLLECT:
            if (subop == subop::kCOLLECT_SCALAR) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kCOLLECT_VEC || subop == subop::kCOLLECT_TABLE_COL) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_INIT_DOMAIN_SPAN:
            if (subop != subop::kINIT_DOMAIN_SPAN_ALL_SPAN) {
                r_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            }
            break;
        case Opcode::OP_FSEED:
            if (subop == subop::kFSEED_SINGLE_REG ||
                subop == subop::kFSEED_INSERT_REG ||
                subop == subop::kFSEED_REMOVE_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_MOV:
            if (subop == subop::kMOV_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kMOV_V) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_SCALAR_INT_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSCALAR_INT_ALU_NOT && s3 == 0u) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_SCALAR_FP_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kSCALAR_FP_ALU_DIV ||
                subop == subop::kSCALAR_FP_ALU_MIN ||
                subop == subop::kSCALAR_FP_ALU_MAX ||
                subop == subop::kSCALAR_FP_ALU_FMA ||
                subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kSCALAR_FP_ALU_FMA) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_SCALAR_3VL:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSCALAR_3VL_NOT &&
                subop != subop::kSCALAR_3VL_IS_NULL &&
                subop != subop::kSCALAR_3VL_IS_NOT_NULL) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_SCALAR_DECIMAL_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kSCALAR_DECIMAL_ALU_DIV_ROUND ||
                subop == subop::kSCALAR_DECIMAL_ALU_DIV_SAFE) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_SET_CONTAINS:
            r_mask |= static_cast<uint16_t>(1u << s2);
            break;
        case Opcode::OP_SET_CONVERT:
            if (subop == subop::kSET_CONVERT_V2F_IDS || subop == subop::kSET_CONVERT_B2F) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_WALK_FILTERED:
            if ((subop & 7u) <= 5u) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_DEGREE:
            if (subop == subop::kDEGREE_NODE_FWD_R || subop == subop::kDEGREE_NODE_REV_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_SPMV:
            if (subop != subop::kSPMV_FWD_FIRST_SRC) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            {
                const uint16_t spmv_attr = IMP_IMM16_HI(w);
                if (spmv_attr >= 0xFFE0u && spmv_attr <= 0xFFEFu) {
                    v_mask |= static_cast<uint16_t>(1u << (spmv_attr & 0xFu));
                }
            }
            break;
        case Opcode::OP_GATHER_NODE_ATTR:
            if (subop == subop::kGATHER_NODE_ATTR_VEC) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGATHER_NODE_ATTR_SCALAR) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_GATHER_EDGE_ATTR:
            if (subop == subop::kGATHER_EDGE_ATTR_VEC) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGATHER_EDGE_ATTR_SCALAR) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_GATHER_VEC:
            v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            break;
        case Opcode::OP_NODE_FILTER:
            if (subop != subop::kNODE_FILTER_IS_NULL && subop != subop::kNODE_FILTER_IS_NOT_NULL) {
                if (scalar_rhs) {
                    r_mask |= static_cast<uint16_t>(1u << s2);
                    if (subop == subop::kNODE_FILTER_BETWEEN) r_mask |= static_cast<uint16_t>(1u << s3);
                } else {
                    v_mask |= static_cast<uint16_t>(1u << s2);
                    if (subop == subop::kNODE_FILTER_BETWEEN) v_mask |= static_cast<uint16_t>(1u << s3);
                }
            }
            break;
        case Opcode::OP_INDEX_SCAN:
            r_mask |= static_cast<uint16_t>(1u << s2);
            if (subop == subop::kINDEX_SCAN_BETWEEN_CC || subop == subop::kINDEX_SCAN_BETWEEN_CO) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_VEC_CMP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kVEC_CMP_IN_SET) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kVEC_CMP_BETWEEN) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s3);
                else v_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_VEC_3VL_OP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_3VL_OP_AND ||
                subop == subop::kVEC_3VL_OP_OR ||
                subop == subop::kVEC_3VL_OP_XOR) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_STR_PRED:
        case Opcode::OP_COALESCE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            break;
        case Opcode::OP_VEC_MATH_ARITH:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kVEC_MATH_ARITH_COPYSIGN) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_MATH_EXP_LOG:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_MATH_EXP_LOG_POW || subop == subop::kVEC_MATH_EXP_LOG_HYPOT) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_MATH_TRIG_HYP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_MATH_TRIG_HYP_ATAN2) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_MATH_ACT:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_MATH_ACT_LEAKY_RELU) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_INT_BITWISE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kVEC_INT_BITWISE_NOT &&
                subop != subop::kVEC_INT_BITWISE_POPCOUNT &&
                subop != subop::kVEC_INT_BITWISE_CLZ &&
                subop != subop::kVEC_INT_BITWISE_CTZ &&
                subop != subop::kVEC_INT_BITWISE_BSWAP) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_TERNARY:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if (subop == subop::kVEC_TERNARY_FMA_V ||
                subop == subop::kVEC_TERNARY_LERP_V ||
                subop == subop::kVEC_TERNARY_CLAMP_V ||
                subop == subop::kVEC_TERNARY_SAFE_DIV_V) {
                v_mask |= static_cast<uint16_t>(1u << s3);
            } else {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        case Opcode::OP_VEC_BLEND:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if ((subop & 1u) != 0u) r_mask |= static_cast<uint16_t>(1u << s3);
            else v_mask |= static_cast<uint16_t>(1u << s3);
            break;
        case Opcode::OP_VEC_INIT:
            if (scalar_rhs) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            break;
        case Opcode::OP_VEC_POINT:
            if (subop == subop::kVEC_POINT_VEC_GET) {
                v_mask |= static_cast<uint16_t>(1u << s1);
                r_mask |= static_cast<uint16_t>(1u << s2);
            } else if (subop == subop::kVEC_POINT_VEC_SET) {
                r_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            } else {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            break;
        case Opcode::OP_VEC_REDUCE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            break;
        case Opcode::OP_VEC_DECIMAL_ALU:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kVEC_DECIMAL_ALU_DIV_SAFE ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_R ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            } else if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_V) {
                v_mask |= static_cast<uint16_t>(1u << s3);
            }
            break;
        default:
            break;
    }
    return static_cast<uint32_t>(r_mask) | (static_cast<uint32_t>(v_mask) << 16);
}

inline uint64_t replace_s1(uint64_t w, uint8_t reg) noexcept {
    return (w & ~(0xFULL << 16)) | (static_cast<uint64_t>(reg & 0xFu) << 16);
}

inline uint64_t replace_s3(uint64_t w, uint8_t reg) noexcept {
    return (w & ~(0xFULL << 24)) | (static_cast<uint64_t>(reg & 0xFu) << 24);
}

inline uint64_t replace_s2(uint64_t w, uint8_t reg) noexcept {
    return (w & ~(0xFULL << 28)) | (static_cast<uint64_t>(reg & 0xFu) << 28);
}

uint64_t rewrite_src_operands(
    uint64_t w,
    const int8_t alias_r[16],
    const int8_t alias_v[16]
) noexcept {
    auto map_r = [&](uint8_t r) noexcept -> uint8_t {
        return (r < 16u && alias_r[r] >= 0) ? static_cast<uint8_t>(alias_r[r]) : r;
    };
    auto map_v = [&](uint8_t v) noexcept -> uint8_t {
        return (v < 16u && alias_v[v] >= 0) ? static_cast<uint8_t>(alias_v[v]) : v;
    };

    const Opcode op = static_cast<Opcode>(IMP_OPCODE(w));
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s2 = IMP_S2(w);
    const uint8_t s3 = IMP_S3(w);
    const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;

    switch (op) {
        case Opcode::OP_HALT:
        case Opcode::OP_NOP:
        case Opcode::OP_TRAP:
        case Opcode::OP_LOAD_CONST:
        case Opcode::OP_LOAD_CONST_POOL:
        case Opcode::OP_LOAD_PARAM:
        case Opcode::OP_LOAD_COLUMN:
        case Opcode::OP_HAS_TOPOLOGY:
        case Opcode::OP_SET_OP:
        case Opcode::OP_SET_COMPLEMENT:
        case Opcode::OP_SET_CARDINALITY:
        case Opcode::OP_WALK:
            return w;
        case Opcode::OP_STABLE_CHECK:
            if (subop == subop::kSTABLE_CHECK_VEC_L1) {
                w = replace_s1(w, map_v(s1));
                w = replace_s2(w, map_v(s2));
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_THROW:
            if (subop == subop::kTHROW_REG) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_SET_MAX_DOP:
            if (subop == subop::kSET_MAX_DOP_REG) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_GRAPH_KERNEL:
            if (subop == subop::kGRAPH_KERNEL_PAGERANK_PULL ||
                subop == subop::kGRAPH_KERNEL_LINK_PRED_CN ||
                subop == subop::kGRAPH_KERNEL_LINK_PRED_JACCARD) {
                w = replace_s1(w, map_r(s1));
            } else if (subop == subop::kGRAPH_KERNEL_PPR_ACL) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_ASSERT:
            if (subop == subop::kASSERT_TRUE_R ||
                subop == subop::kASSERT_NOT_NULL_R ||
                subop == subop::kASSERT_IS_NULL_R) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_COLLECT:
            if (subop == subop::kCOLLECT_SCALAR) {
                w = replace_s1(w, map_r(s1));
            } else if (subop == subop::kCOLLECT_VEC || subop == subop::kCOLLECT_TABLE_COL) {
                w = replace_s1(w, map_v(s1));
            }
            return w;
        case Opcode::OP_INIT_DOMAIN_SPAN:
            if (subop != subop::kINIT_DOMAIN_SPAN_ALL_SPAN) {
                w = replace_s1(w, map_r(s1));
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_FSEED:
            if (subop == subop::kFSEED_SINGLE_REG ||
                subop == subop::kFSEED_INSERT_REG ||
                subop == subop::kFSEED_REMOVE_REG) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_MOV:
            if (subop == subop::kMOV_R) {
                w = replace_s1(w, map_r(s1));
            } else if (subop == subop::kMOV_V) {
                w = replace_s1(w, map_v(s1));
            }
            return w;
        case Opcode::OP_SCALAR_INT_ALU:
            w = replace_s1(w, map_r(s1));
            if (subop != subop::kSCALAR_INT_ALU_NOT && s3 == 0u) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_SCALAR_FP_ALU:
            w = replace_s1(w, map_r(s1));
            if (subop <= subop::kSCALAR_FP_ALU_DIV ||
                subop == subop::kSCALAR_FP_ALU_MIN ||
                subop == subop::kSCALAR_FP_ALU_MAX ||
                subop == subop::kSCALAR_FP_ALU_FMA ||
                subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                w = replace_s2(w, map_r(s2));
            }
            if (subop == subop::kSCALAR_FP_ALU_FMA) {
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_SCALAR_3VL:
            w = replace_s1(w, map_r(s1));
            if (subop != subop::kSCALAR_3VL_NOT &&
                subop != subop::kSCALAR_3VL_IS_NULL &&
                subop != subop::kSCALAR_3VL_IS_NOT_NULL) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_SCALAR_DECIMAL_ALU:
            w = replace_s1(w, map_r(s1));
            if (subop <= subop::kSCALAR_DECIMAL_ALU_DIV_ROUND ||
                subop == subop::kSCALAR_DECIMAL_ALU_DIV_SAFE) {
                w = replace_s2(w, map_r(s2));
            }
            if (subop == subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND) {
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_SET_CONTAINS:
            w = replace_s2(w, map_r(s2));
            return w;
        case Opcode::OP_SET_CONVERT:
            if (subop == subop::kSET_CONVERT_V2F_IDS || subop == subop::kSET_CONVERT_B2F) {
                w = replace_s1(w, map_v(s1));
            }
            return w;
        case Opcode::OP_WALK_FILTERED:
            if ((subop & 7u) <= 5u) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_DEGREE:
            if (subop == subop::kDEGREE_NODE_FWD_R || subop == subop::kDEGREE_NODE_REV_R) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_SPMV:
            if (subop != subop::kSPMV_FWD_FIRST_SRC) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            {
                const uint16_t spmv_attr = IMP_IMM16_HI(w);
                if (spmv_attr >= 0xFFE0u && spmv_attr <= 0xFFEFu) {
                    const uint16_t mapped_attr = static_cast<uint16_t>(0xFFE0u | (map_v(static_cast<uint8_t>(spmv_attr & 0xFu)) & 0xFu));
                    w = (w & 0x0000FFFFFFFFFFFFULL) | (static_cast<uint64_t>(mapped_attr) << 48);
                }
            }
            return w;
        case Opcode::OP_GATHER_NODE_ATTR:
            if (subop == subop::kGATHER_NODE_ATTR_VEC) {
                w = replace_s1(w, map_v(s1));
            } else if (subop == subop::kGATHER_NODE_ATTR_SCALAR) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_GATHER_EDGE_ATTR:
            if (subop == subop::kGATHER_EDGE_ATTR_VEC) {
                w = replace_s1(w, map_v(s1));
            } else if (subop == subop::kGATHER_EDGE_ATTR_SCALAR) {
                w = replace_s1(w, map_r(s1));
            }
            return w;
        case Opcode::OP_GATHER_VEC:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, map_v(s2));
            return w;
        case Opcode::OP_NODE_FILTER:
            if (subop != subop::kNODE_FILTER_IS_NULL && subop != subop::kNODE_FILTER_IS_NOT_NULL) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
                if (subop == subop::kNODE_FILTER_BETWEEN) {
                    w = replace_s3(w, scalar_rhs ? map_r(s3) : map_v(s3));
                }
            }
            return w;
        case Opcode::OP_INDEX_SCAN:
            w = replace_s2(w, map_r(s2));
            if (subop == subop::kINDEX_SCAN_BETWEEN_CC || subop == subop::kINDEX_SCAN_BETWEEN_CO) {
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_VEC_CMP:
            w = replace_s1(w, map_v(s1));
            if (subop != subop::kVEC_CMP_IN_SET) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            if (subop == subop::kVEC_CMP_BETWEEN) {
                w = replace_s3(w, scalar_rhs ? map_r(s3) : map_v(s3));
            }
            return w;
        case Opcode::OP_VEC_3VL_OP:
            w = replace_s1(w, map_v(s1));
            if (subop == subop::kVEC_3VL_OP_AND ||
                subop == subop::kVEC_3VL_OP_OR ||
                subop == subop::kVEC_3VL_OP_XOR) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_STR_PRED:
        case Opcode::OP_COALESCE:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            return w;
        case Opcode::OP_VEC_MATH_ARITH:
            w = replace_s1(w, map_v(s1));
            if (subop <= subop::kVEC_MATH_ARITH_COPYSIGN) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_MATH_EXP_LOG:
            w = replace_s1(w, map_v(s1));
            if (subop == subop::kVEC_MATH_EXP_LOG_POW || subop == subop::kVEC_MATH_EXP_LOG_HYPOT) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_MATH_TRIG_HYP:
            w = replace_s1(w, map_v(s1));
            if (subop == subop::kVEC_MATH_TRIG_HYP_ATAN2) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_MATH_ACT:
            w = replace_s1(w, map_v(s1));
            if (subop == subop::kVEC_MATH_ACT_LEAKY_RELU) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_INT_BITWISE:
            w = replace_s1(w, map_v(s1));
            if (subop != subop::kVEC_INT_BITWISE_NOT &&
                subop != subop::kVEC_INT_BITWISE_POPCOUNT &&
                subop != subop::kVEC_INT_BITWISE_CLZ &&
                subop != subop::kVEC_INT_BITWISE_CTZ &&
                subop != subop::kVEC_INT_BITWISE_BSWAP) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            return w;
        case Opcode::OP_VEC_TERNARY:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            if (subop == subop::kVEC_TERNARY_FMA_V ||
                subop == subop::kVEC_TERNARY_LERP_V ||
                subop == subop::kVEC_TERNARY_CLAMP_V ||
                subop == subop::kVEC_TERNARY_SAFE_DIV_V) {
                w = replace_s3(w, map_v(s3));
            } else {
                w = replace_s3(w, map_r(s3));
            }
            return w;
        case Opcode::OP_VEC_BLEND:
            w = replace_s1(w, map_v(s1));
            w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            w = replace_s3(w, ((subop & 1u) != 0u) ? map_r(s3) : map_v(s3));
            return w;
        case Opcode::OP_VEC_INIT:
            if (scalar_rhs) {
                w = replace_s2(w, map_r(s2));
            }
            return w;
        case Opcode::OP_VEC_POINT:
            if (subop == subop::kVEC_POINT_VEC_GET) {
                w = replace_s1(w, map_v(s1));
                w = replace_s2(w, map_r(s2));
            } else if (subop == subop::kVEC_POINT_VEC_SET) {
                w = replace_s1(w, map_r(s1));
                w = replace_s2(w, map_r(s2));
            } else {
                w = replace_s1(w, map_v(s1));
            }
            return w;
        case Opcode::OP_VEC_REDUCE:
            w = replace_s1(w, map_v(s1));
            return w;
        case Opcode::OP_VEC_DECIMAL_ALU:
            w = replace_s1(w, map_v(s1));
            if (subop <= subop::kVEC_DECIMAL_ALU_DIV_SAFE ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                w = replace_s2(w, scalar_rhs ? map_r(s2) : map_v(s2));
            }
            if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_R ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                w = replace_s3(w, map_r(s3));
            } else if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_V) {
                w = replace_s3(w, map_v(s3));
            }
            return w;
        default:
            return w;
    }
}

// Post-lowering straight-line CSE & peephole deduplication pass over impOps v0.11 bytecode:
// deduplicates identical OP_LOAD_CONST and OP_LOAD_COLUMN instructions (with forward-span
// overwrite safety and FLAG_ACCUM exclusion), rewrites source R/V operands through aliases,
// and drops redundant self-OP_MOV instructions. Bails out unchanged on any control flow,
// morsel, spill/reload, swap, or unknown opcode.
void deduplicate_straight_line(std::vector<uint64_t>& words) {
    if (words.empty()) return;

    struct InsnSpan {
        size_t start;
        uint8_t len;
    };
    std::vector<InsnSpan> spans;
    std::vector<int8_t> write_bank;
    std::vector<uint8_t> write_dst;
    std::vector<uint16_t> read_r_mask;
    std::vector<uint16_t> read_v_mask;
    std::vector<uint8_t> is_raw_self_move;
    spans.reserve(words.size());
    write_bank.reserve(words.size());
    write_dst.reserve(words.size());
    read_r_mask.reserve(words.size());
    read_v_mask.reserve(words.size());
    is_raw_self_move.reserve(words.size());
    uint16_t accum_r_mask = 0u;
    uint16_t accum_v_mask = 0u;

    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const uint8_t op_raw = IMP_OPCODE(w);
        const Opcode op = static_cast<Opcode>(op_raw);
        const uint8_t subop = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        const uint8_t s1 = IMP_S1(w);
        const uint8_t dst = IMP_DST(w);
        const bool has_ext = (flags & FLAG_EXTENDED) != 0u;
        if (has_ext && i + 1u >= words.size()) {
            return;
        }
        const uint8_t len = has_ext ? 2u : 1u;
        if (is_cse_bailout_op(op_raw)) {
            return;
        }
        if (op == Opcode::OP_ASSERT &&
            (subop == subop::kASSERT_ZF_SET || subop == subop::kASSERT_ZF_CLEAR ||
             subop == subop::kASSERT_ST_SET)) {
            return;
        }
        int w_bank = -1;
        if (is_straight_line_root_op(op_raw, subop)) {
            if (op == Opcode::OP_STABLE_CHECK && subop == subop::kSTABLE_CHECK_VEC_L1) {
                w_bank = 0;
            } else {
                w_bank = -1;
            }
        } else {
            w_bank = pure_dst_bank(op_raw, subop);
            if (w_bank < 0) {
                return;
            }
        }
        if (w_bank == 0 && (flags & FLAG_ACCUM) != 0u) {
            accum_r_mask |= static_cast<uint16_t>(1u << dst);
        } else if (w_bank == 2 &&
                   (((flags & FLAG_ACCUM) != 0u) ||
                    (op == Opcode::OP_VEC_POINT && subop == subop::kVEC_POINT_VEC_SET))) {
            accum_v_mask |= static_cast<uint16_t>(1u << dst);
        }
        const uint32_t packed_reads = read_rv_masks(w);
        const bool raw_self_move =
            (op == Opcode::OP_MOV && flags == 0u &&
             (subop == subop::kMOV_R || subop == subop::kMOV_F || subop == subop::kMOV_V) &&
             dst == s1);
        spans.push_back({i, len});
        write_bank.push_back(static_cast<int8_t>(w_bank));
        write_dst.push_back(dst);
        read_r_mask.push_back(static_cast<uint16_t>(packed_reads & 0xFFFFu));
        read_v_mask.push_back(static_cast<uint16_t>((packed_reads >> 16) & 0xFFFFu));
        is_raw_self_move.push_back(raw_self_move ? 1u : 0u);
        i += len;
    }

    struct ConstVal {
        bool valid = false;
        uint8_t subop = 0;
        uint16_t imm_lo = 0;
        uint16_t imm_hi = 0;
        bool has_ext = false;
        uint64_t ext_word = 0;

        bool matches(uint8_t s, uint16_t lo, uint16_t hi, bool ext, uint64_t ew) const noexcept {
            return valid && subop == s && imm_lo == lo && imm_hi == hi && has_ext == ext && ext_word == ew;
        }
    };

    struct ColVal {
        bool valid = false;
        uint8_t subop = 0;
        uint16_t imm_lo = 0;
        uint16_t imm_hi = 0;

        bool matches(uint8_t s, uint16_t lo, uint16_t hi) const noexcept {
            return valid && subop == s && imm_lo == lo && imm_hi == hi;
        }
    };

    ConstVal const_val[16]{};
    ColVal col_val[16]{};
    int8_t alias_r[16];
    int8_t alias_v[16];
    std::fill_n(alias_r, 16, static_cast<int8_t>(-1));
    std::fill_n(alias_v, 16, static_cast<int8_t>(-1));

    auto invalidate_r = [&](uint8_t r) noexcept {
        const_val[r].valid = false;
        alias_r[r] = -1;
        for (int k = 0; k < 16; ++k) {
            if (alias_r[k] == static_cast<int8_t>(r)) {
                alias_r[k] = -1;
            }
        }
    };

    auto invalidate_v = [&](uint8_t v) noexcept {
        col_val[v].valid = false;
        alias_v[v] = -1;
        for (int k = 0; k < 16; ++k) {
            if (alias_v[k] == static_cast<int8_t>(v)) {
                alias_v[k] = -1;
            }
        }
    };

    auto is_alias_safe = [&](size_t cur_idx, int bank, uint8_t dst, uint8_t existing) noexcept -> bool {
        if (existing == dst) {
            return true;
        }
        const uint16_t dst_bit = static_cast<uint16_t>(1u << dst);
        bool existing_clobbered = false;
        for (size_t j = cur_idx + 1u; j < spans.size(); ++j) {
            if (is_raw_self_move[j] != 0u) {
                continue;
            }
            if (existing_clobbered) {
                const uint16_t rmask = (bank == 0) ? read_r_mask[j] : read_v_mask[j];
                if ((rmask & dst_bit) != 0u) {
                    return false;
                }
            }
            if (write_bank[j] == bank) {
                if (write_dst[j] == dst) {
                    return true;
                }
                if (write_dst[j] == existing) {
                    existing_clobbered = true;
                }
            }
        }
        return true;
    };

    std::vector<uint64_t> out;
    out.reserve(words.size());
    bool changed = false;

    for (size_t idx = 0; idx < spans.size(); ++idx) {
        const uint64_t orig_w = words[spans[idx].start];
        const bool has_ext = (spans[idx].len == 2u);
        const uint64_t ext_word = has_ext ? words[spans[idx].start + 1u] : 0ULL;

        const uint64_t w = rewrite_src_operands(orig_w, alias_r, alias_v);
        const uint8_t op_raw = IMP_OPCODE(w);
        const Opcode op = static_cast<Opcode>(op_raw);
        const uint8_t subop = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        const uint8_t s1 = IMP_S1(w);
        const uint8_t dst = IMP_DST(w);

        // Redundant self-move elimination
        if (op == Opcode::OP_MOV && flags == 0u &&
            (subop == subop::kMOV_R || subop == subop::kMOV_F || subop == subop::kMOV_V) &&
            dst == s1) {
            changed = true;
            continue;
        }

        // Duplicate OP_LOAD_CONST elimination
        if (op == Opcode::OP_LOAD_CONST &&
            (flags == 0u || flags == FLAG_EXTENDED) &&
            (accum_r_mask & static_cast<uint16_t>(1u << dst)) == 0u) {
            const uint16_t imm_lo = IMP_IMM16_LO(w);
            const uint16_t imm_hi = IMP_IMM16_HI(w);
            if (const_val[dst].matches(subop, imm_lo, imm_hi, has_ext, ext_word)) {
                changed = true;
                continue;
            }
            bool dropped = false;
            for (int r = 0; r < 16; ++r) {
                if (const_val[r].matches(subop, imm_lo, imm_hi, has_ext, ext_word) &&
                    is_alias_safe(idx, 0, dst, static_cast<uint8_t>(r))) {
                    invalidate_r(dst);
                    alias_r[dst] = static_cast<int8_t>(r);
                    changed = true;
                    dropped = true;
                    break;
                }
            }
            if (dropped) continue;
            invalidate_r(dst);
            const_val[dst] = {true, subop, imm_lo, imm_hi, has_ext, ext_word};
            if (w != orig_w) changed = true;
            out.push_back(w);
            if (has_ext) out.push_back(ext_word);
            continue;
        }

        // Duplicate OP_LOAD_COLUMN elimination
        if (op == Opcode::OP_LOAD_COLUMN &&
            flags == 0u &&
            (accum_v_mask & static_cast<uint16_t>(1u << dst)) == 0u) {
            const uint16_t imm_lo = IMP_IMM16_LO(w);
            const uint16_t imm_hi = IMP_IMM16_HI(w);
            if (col_val[dst].matches(subop, imm_lo, imm_hi)) {
                changed = true;
                continue;
            }
            bool dropped = false;
            for (int v = 0; v < 16; ++v) {
                if (col_val[v].matches(subop, imm_lo, imm_hi) &&
                    is_alias_safe(idx, 2, dst, static_cast<uint8_t>(v))) {
                    invalidate_v(dst);
                    alias_v[dst] = static_cast<int8_t>(v);
                    changed = true;
                    dropped = true;
                    break;
                }
            }
            if (dropped) continue;
            invalidate_v(dst);
            col_val[dst] = {true, subop, imm_lo, imm_hi};
            if (w != orig_w) changed = true;
            out.push_back(w);
            if (has_ext) out.push_back(ext_word);
            continue;
        }

        // General kept instruction: invalidate destination register if in R or V
        const int dst_bank = write_bank[idx];
        if (dst_bank == 0) {
            invalidate_r(dst);
        } else if (dst_bank == 2) {
            invalidate_v(dst);
        }
        if (w != orig_w) {
            changed = true;
        }
        out.push_back(w);
        if (has_ext) out.push_back(ext_word);
    }

    if (changed) {
        words = std::move(out);
    }
}

// Marks all source registers read by instruction word w into (r_mask, f_mask, v_mask).
// Returns false if the opcode is unrecognized so callers can bail out conservatively.
bool mark_insn_reads(
    uint64_t w,
    uint16_t& r_mask,
    uint16_t& f_mask,
    uint16_t& v_mask
) noexcept {
    const Opcode op = static_cast<Opcode>(IMP_OPCODE(w));
    const uint8_t subop = IMP_SUBOP(w);
    const uint8_t flags = IMP_FLAGS(w);
    const uint8_t s1 = IMP_S1(w);
    const uint8_t s3 = IMP_S3(w);
    const uint8_t s2 = IMP_S2(w);
    const bool masked = (flags & FLAG_MASKED_S3) != 0u;
    const bool scalar_rhs = (flags & FLAG_SCALAR_RHS) != 0u;

    switch (op) {
        case Opcode::OP_HALT:
        case Opcode::OP_NOP:
        case Opcode::OP_TRAP:
        case Opcode::OP_LOAD_CONST:
        case Opcode::OP_LOAD_CONST_POOL:
        case Opcode::OP_LOAD_PARAM:
        case Opcode::OP_LOAD_COLUMN:
        case Opcode::OP_HAS_TOPOLOGY:
            return true;
        case Opcode::OP_THROW:
            if (subop == subop::kTHROW_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_SET_MAX_DOP:
            if (subop == subop::kSET_MAX_DOP_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_ASSERT:
            if (subop == subop::kASSERT_NONEMPTY_F || subop == subop::kASSERT_EMPTY_F) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kASSERT_TRUE_R ||
                       subop == subop::kASSERT_NOT_NULL_R ||
                       subop == subop::kASSERT_IS_NULL_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_STABLE_CHECK:
            if (subop == subop::kSTABLE_CHECK_VEC_L1) {
                v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
                r_mask |= static_cast<uint16_t>(1u << s3);
            } else {
                f_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            }
            return true;
        case Opcode::OP_COLLECT:
            if (subop == subop::kCOLLECT_FRONTIER_BITSET || subop == subop::kCOLLECT_FRONTIER_IDS) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kCOLLECT_VEC || subop == subop::kCOLLECT_TABLE_COL) {
                v_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kCOLLECT_SCALAR) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            if (masked) {
                f_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_INIT_DOMAIN_SPAN:
            if (subop != subop::kINIT_DOMAIN_SPAN_ALL_SPAN) {
                r_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            }
            return true;
        case Opcode::OP_FSEED:
            if (subop == subop::kFSEED_SINGLE_REG ||
                subop == subop::kFSEED_INSERT_REG ||
                subop == subop::kFSEED_REMOVE_REG) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_MOV:
            if (subop == subop::kMOV_R) r_mask |= static_cast<uint16_t>(1u << s1);
            else if (subop == subop::kMOV_F) f_mask |= static_cast<uint16_t>(1u << s1);
            else if (subop == subop::kMOV_V) v_mask |= static_cast<uint16_t>(1u << s1);
            return true;
        case Opcode::OP_SCALAR_INT_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSCALAR_INT_ALU_NOT && s3 == 0u) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            return true;
        case Opcode::OP_SCALAR_FP_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kSCALAR_FP_ALU_DIV ||
                subop == subop::kSCALAR_FP_ALU_MIN ||
                subop == subop::kSCALAR_FP_ALU_MAX ||
                subop == subop::kSCALAR_FP_ALU_FMA ||
                subop == subop::kSCALAR_FP_ALU_SAFE_DIV) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kSCALAR_FP_ALU_FMA) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_SCALAR_3VL:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSCALAR_3VL_NOT &&
                subop != subop::kSCALAR_3VL_IS_NULL &&
                subop != subop::kSCALAR_3VL_IS_NOT_NULL) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            return true;
        case Opcode::OP_SCALAR_DECIMAL_ALU:
            r_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kSCALAR_DECIMAL_ALU_DIV_ROUND ||
                subop == subop::kSCALAR_DECIMAL_ALU_DIV_SAFE) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kSCALAR_DECIMAL_ALU_MUL_DIV_ROUND) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_SET_OP:
            f_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            return true;
        case Opcode::OP_SET_COMPLEMENT:
        case Opcode::OP_SET_CARDINALITY:
            f_mask |= static_cast<uint16_t>(1u << s1);
            return true;
        case Opcode::OP_SET_CONTAINS:
            f_mask |= static_cast<uint16_t>(1u << s1);
            r_mask |= static_cast<uint16_t>(1u << s2);
            return true;
        case Opcode::OP_SET_CONVERT:
            if (subop == subop::kSET_CONVERT_F2V_IDS || subop == subop::kSET_CONVERT_F2B) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            } else {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_WALK:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_GRAPH_KERNEL:
            if (subop == subop::kGRAPH_KERNEL_BFS_LEVELS ||
                subop == subop::kGRAPH_KERNEL_BFS_PARENT ||
                subop == subop::kGRAPH_KERNEL_SSSP_DELTA) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGRAPH_KERNEL_PAGERANK_PULL ||
                       subop == subop::kGRAPH_KERNEL_LINK_PRED_CN ||
                       subop == subop::kGRAPH_KERNEL_LINK_PRED_JACCARD) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kGRAPH_KERNEL_PPR_ACL) {
                f_mask |= static_cast<uint16_t>(1u << s1);
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_WALK_FILTERED:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if ((subop & 7u) <= 5u) {
                r_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_DEGREE:
            if (subop == subop::kDEGREE_NODE_FWD_R || subop == subop::kDEGREE_NODE_REV_R) {
                r_mask |= static_cast<uint16_t>(1u << s1);
            } else if (subop == subop::kDEGREE_SUM_FWD_R || subop == subop::kDEGREE_SUM_REV_R) {
                f_mask |= static_cast<uint16_t>(1u << s1);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_SPMV:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kSPMV_FWD_FIRST_SRC) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            {
                const uint16_t spmv_attr = IMP_IMM16_HI(w);
                if (spmv_attr >= 0xFFE0u && spmv_attr <= 0xFFEFu) {
                    v_mask |= static_cast<uint16_t>(1u << (spmv_attr & 0xFu));
                }
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_GATHER_NODE_ATTR:
            if (subop == subop::kGATHER_NODE_ATTR_VEC) v_mask |= static_cast<uint16_t>(1u << s1);
            else if (subop == subop::kGATHER_NODE_ATTR_SCALAR) r_mask |= static_cast<uint16_t>(1u << s1);
            else f_mask |= static_cast<uint16_t>(1u << s1);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_GATHER_EDGE_ATTR:
            if (subop == subop::kGATHER_EDGE_ATTR_VEC) v_mask |= static_cast<uint16_t>(1u << s1);
            else if (subop == subop::kGATHER_EDGE_ATTR_SCALAR) r_mask |= static_cast<uint16_t>(1u << s1);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_GATHER_VEC:
            v_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_NODE_FILTER:
            f_mask |= static_cast<uint16_t>(1u << s1);
            if (subop != subop::kNODE_FILTER_IS_NULL && subop != subop::kNODE_FILTER_IS_NOT_NULL) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
                if (subop == subop::kNODE_FILTER_BETWEEN) {
                    if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s3);
                    else v_mask |= static_cast<uint16_t>(1u << s3);
                }
            }
            return true;
        case Opcode::OP_INDEX_SCAN:
            r_mask |= static_cast<uint16_t>(1u << s2);
            if (subop == subop::kINDEX_SCAN_BETWEEN_CC || subop == subop::kINDEX_SCAN_BETWEEN_CO) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_VEC_CMP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_CMP_IN_SET) {
                f_mask |= static_cast<uint16_t>(1u << s2);
            } else {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kVEC_CMP_BETWEEN) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s3);
                else v_mask |= static_cast<uint16_t>(1u << s3);
            } else if (masked) {
                f_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_VEC_3VL_OP:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop == subop::kVEC_3VL_OP_AND ||
                subop == subop::kVEC_3VL_OP_OR ||
                subop == subop::kVEC_3VL_OP_XOR) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_STR_PRED:
        case Opcode::OP_COALESCE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_MATH_ARITH:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kVEC_MATH_ARITH_COPYSIGN) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_MATH_EXP_LOG:
        case Opcode::OP_VEC_MATH_TRIG_HYP:
        case Opcode::OP_VEC_MATH_ACT:
        case Opcode::OP_VEC_INT_BITWISE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_TERNARY:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if (subop == subop::kVEC_TERNARY_FMA_V ||
                subop == subop::kVEC_TERNARY_LERP_V ||
                subop == subop::kVEC_TERNARY_CLAMP_V ||
                subop == subop::kVEC_TERNARY_SAFE_DIV_V) {
                v_mask |= static_cast<uint16_t>(1u << s3);
            } else if (subop == subop::kVEC_TERNARY_FMA_R ||
                       subop == subop::kVEC_TERNARY_LERP_R ||
                       subop == subop::kVEC_TERNARY_CLAMP_R ||
                       subop == subop::kVEC_TERNARY_SAFE_DIV_R ||
                       subop == subop::kVEC_TERNARY_TIME_VALID_AT_R ||
                       subop == subop::kVEC_TERNARY_MUL_DIV_I64_R) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        case Opcode::OP_VEC_BLEND:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            else v_mask |= static_cast<uint16_t>(1u << s2);
            if ((subop & 1u) != 0u) r_mask |= static_cast<uint16_t>(1u << s3);
            else v_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_INIT:
            if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
            return true;
        case Opcode::OP_VEC_POINT:
            if (subop == subop::kVEC_POINT_VEC_GET) {
                v_mask |= static_cast<uint16_t>(1u << s1);
                r_mask |= static_cast<uint16_t>(1u << s2);
            } else if (subop == subop::kVEC_POINT_VEC_SET) {
                r_mask |= static_cast<uint16_t>((1u << s1) | (1u << s2));
            } else {
                v_mask |= static_cast<uint16_t>(1u << s1);
            }
            return true;
        case Opcode::OP_VEC_REDUCE:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (masked) f_mask |= static_cast<uint16_t>(1u << s3);
            return true;
        case Opcode::OP_VEC_DECIMAL_ALU:
            v_mask |= static_cast<uint16_t>(1u << s1);
            if (subop <= subop::kVEC_DECIMAL_ALU_DIV_SAFE ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                if (scalar_rhs) r_mask |= static_cast<uint16_t>(1u << s2);
                else v_mask |= static_cast<uint16_t>(1u << s2);
            }
            if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_R ||
                subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_SAFE_R) {
                r_mask |= static_cast<uint16_t>(1u << s3);
            } else if (subop == subop::kVEC_DECIMAL_ALU_MUL_DIV_V) {
                v_mask |= static_cast<uint16_t>(1u << s3);
            } else if (masked) {
                f_mask |= static_cast<uint16_t>(1u << s3);
            }
            return true;
        default:
            return false;
    }
}

// Post-lowering backward register-liveness Dead Code Elimination (DCE) pass over straight-line
// impOps v0.11 bytecode, including well-formed atomic morsel blocks and OP_SPILL/OP_RELOAD.
// Preserves (word, ext_word) pairs when FLAG_EXTENDED is set, and safely bails out on
// control-flow jumps, calls, swaps, or malformed morsel/spill sequences.
void eliminate_dead_code(std::vector<uint64_t>& words) {
    if (words.empty()) return;

    struct InsnSpan {
        size_t start;
        uint8_t len;
    };
    std::vector<InsnSpan> spans;
    std::vector<int> morsel_start;
    spans.reserve(words.size());
    morsel_start.reserve(words.size());
    int active_morsel_start = -1;

    for (size_t i = 0; i < words.size();) {
        const uint64_t w = words[i];
        const uint8_t op_raw = IMP_OPCODE(w);
        const Opcode op = static_cast<Opcode>(op_raw);
        const uint8_t subop = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        const bool has_ext = (flags & FLAG_EXTENDED) != 0u;
        if (has_ext && i + 1u >= words.size()) {
            return;
        }
        const uint8_t len = has_ext ? 2u : 1u;
        if (is_dce_control_bailout_op(op_raw)) {
            return;
        }
        if (op == Opcode::OP_ASSERT &&
            (subop == subop::kASSERT_ZF_SET || subop == subop::kASSERT_ZF_CLEAR ||
             subop == subop::kASSERT_ST_SET)) {
            return;
        }

        if (op == Opcode::OP_WALK_MORSEL || op == Opcode::OP_FILTER_MORSEL) {
            if (active_morsel_start >= 0) {
                return;
            }
            active_morsel_start = static_cast<int>(spans.size());
            morsel_start.push_back(-1);
        } else if (op == Opcode::OP_MORSEL_END) {
            if (active_morsel_start < 0) {
                return;
            }
            morsel_start.push_back(active_morsel_start);
            active_morsel_start = -1;
        } else if (op == Opcode::OP_MORSEL_COMMIT) {
            if (active_morsel_start < 0) {
                return;
            }
            morsel_start.push_back(-1);
        } else if (op == Opcode::OP_SPILL || op == Opcode::OP_RELOAD) {
            if (active_morsel_start >= 0 || subop > 2u || IMP_IMM16_LO(w) >= 16u) {
                return;
            }
            morsel_start.push_back(-1);
        } else {
            if (active_morsel_start >= 0 &&
                !is_straight_line_root_op(op_raw, subop) &&
                pure_dst_bank(op_raw, subop) < 0) {
                return;
            }
            morsel_start.push_back(-1);
        }

        spans.push_back({i, len});
        i += len;
    }

    if (active_morsel_start >= 0) {
        return;
    }

    const size_t n_insns = spans.size();
    std::vector<uint8_t> keep(n_insns, 0u);
    uint16_t live_r = 0u;
    uint16_t live_f = 0u;
    uint16_t live_v = 0u;
    uint16_t live_spill_r = 0u;
    uint16_t live_spill_f = 0u;
    uint16_t live_spill_v = 0u;
    size_t kept_word_count = 0u;

    for (size_t rev = n_insns; rev > 0u; --rev) {
        const size_t idx = rev - 1u;
        const uint64_t w = words[spans[idx].start];
        const uint8_t op_raw = IMP_OPCODE(w);
        const Opcode op = static_cast<Opcode>(op_raw);
        const uint8_t subop = IMP_SUBOP(w);
        const uint8_t flags = IMP_FLAGS(w);
        const uint8_t s1 = IMP_S1(w);
        const uint8_t dst = IMP_DST(w);
        const bool accum = (flags & FLAG_ACCUM) != 0u;

        // Case 1: Atomic morsel block [start_idx .. idx]
        if (op == Opcode::OP_MORSEL_END) {
            const size_t start_idx = static_cast<size_t>(morsel_start[idx]);
            bool morsel_live = false;
            for (size_t k = start_idx + 1u; k < idx; ++k) {
                const uint64_t wk = words[spans[k].start];
                const uint8_t op_k_raw = IMP_OPCODE(wk);
                const Opcode op_k = static_cast<Opcode>(op_k_raw);
                const uint8_t subop_k = IMP_SUBOP(wk);
                const uint8_t dst_k = IMP_DST(wk);
                if (is_straight_line_root_op(op_k_raw, subop_k)) {
                    morsel_live = true;
                    break;
                }
                if (op_k == Opcode::OP_MORSEL_COMMIT) {
                    if (subop_k == subop::kMORSEL_COMMIT_YIELD_FRONTIER ||
                        subop_k == subop::kMORSEL_COMMIT_YIELD_LANE_OR) {
                        if ((live_f & static_cast<uint16_t>(1u << dst_k)) != 0u) {
                            morsel_live = true;
                            break;
                        }
                    } else if (subop_k >= 2u && subop_k <= 7u) {
                        if ((live_v & static_cast<uint16_t>(1u << dst_k)) != 0u) {
                            morsel_live = true;
                            break;
                        }
                    } else if (subop_k == subop::kMORSEL_COMMIT_COUNT_ADD_R) {
                        if ((live_r & static_cast<uint16_t>(1u << dst_k)) != 0u) {
                            morsel_live = true;
                            break;
                        }
                    } else {
                        // kMORSEL_COMMIT_SCATTER_ADD_CHK (9, can trap on overflow) or >= 10
                        morsel_live = true;
                        break;
                    }
                }
            }

            if (morsel_live) {
                for (size_t k = start_idx; k <= idx; ++k) {
                    keep[k] = 1u;
                    kept_word_count += spans[k].len;
                }
                const uint64_t wh = words[spans[start_idx].start];
                const Opcode header_op = static_cast<Opcode>(IMP_OPCODE(wh));
                const uint8_t header_flags = IMP_FLAGS(wh);
                const uint8_t header_s1 = IMP_S1(wh);
                const uint8_t header_s3 = IMP_S3(wh);
                live_f |= static_cast<uint16_t>(1u << header_s1);
                if (header_op == Opcode::OP_WALK_MORSEL && (header_flags & FLAG_MASKED_S3) != 0u) {
                    live_f |= static_cast<uint16_t>(1u << header_s3);
                }

                for (size_t k = start_idx + 1u; k < idx; ++k) {
                    const uint64_t wk = words[spans[k].start];
                    const Opcode op_k = static_cast<Opcode>(IMP_OPCODE(wk));
                    const uint8_t subop_k = IMP_SUBOP(wk);
                    const uint8_t flags_k = IMP_FLAGS(wk);
                    const uint8_t s1_k = IMP_S1(wk);
                    const uint8_t dst_k = IMP_DST(wk);
                    const uint8_t s3_k = IMP_S3(wk);
                    const uint8_t s2_k = IMP_S2(wk);
                    const bool masked_k = (flags_k & FLAG_MASKED_S3) != 0u;
                    const bool scalar_rhs_k = (flags_k & FLAG_SCALAR_RHS) != 0u;

                    if (op_k == Opcode::OP_MORSEL_COMMIT) {
                        if (subop_k == subop::kMORSEL_COMMIT_YIELD_FRONTIER ||
                            subop_k == subop::kMORSEL_COMMIT_YIELD_LANE_OR) {
                            live_f |= static_cast<uint16_t>(1u << dst_k);
                        } else if (subop_k == subop::kMORSEL_COMMIT_COUNT_ADD_R) {
                            live_r |= static_cast<uint16_t>(1u << dst_k);
                        } else if ((subop_k >= 2u && subop_k <= 7u) ||
                                   subop_k == subop::kMORSEL_COMMIT_SCATTER_ADD_CHK) {
                            live_v |= static_cast<uint16_t>(1u << dst_k);
                        }

                        if (subop_k != subop::kMORSEL_COMMIT_COUNT_ADD_R && s1_k < 8u) {
                            live_v |= static_cast<uint16_t>(1u << s1_k);
                        }
                        if ((subop_k >= 1u && subop_k <= 7u) ||
                            subop_k == subop::kMORSEL_COMMIT_SCATTER_ADD_CHK) {
                            if (scalar_rhs_k) {
                                live_r |= static_cast<uint16_t>(1u << s2_k);
                            } else if (s2_k < 8u) {
                                live_v |= static_cast<uint16_t>(1u << s2_k);
                            }
                        }
                        if (masked_k && s3_k < 8u) {
                            live_f |= static_cast<uint16_t>(1u << s3_k);
                        }
                    } else {
                        uint16_t r_mask = 0u;
                        uint16_t f_mask = 0u;
                        uint16_t v_mask = 0u;
                        if (!mark_insn_reads(wk, r_mask, f_mask, v_mask)) {
                            return;
                        }
                        live_r |= r_mask;
                        live_f |= static_cast<uint16_t>(f_mask & 0x00FFu);
                        live_v |= static_cast<uint16_t>(v_mask & 0x00FFu);
                    }
                }
            }
            rev = start_idx + 1u;
            continue;
        }

        // Case 2: OP_RELOAD
        if (op == Opcode::OP_RELOAD) {
            const uint16_t slot = IMP_IMM16_LO(w);
            const uint16_t dst_bit = static_cast<uint16_t>(1u << dst);
            const uint16_t slot_bit = static_cast<uint16_t>(1u << slot);
            uint16_t& live_bank = (subop == 0u) ? live_r : ((subop == 1u) ? live_f : live_v);
            uint16_t& spill_bank = (subop == 0u) ? live_spill_r : ((subop == 1u) ? live_spill_f : live_spill_v);
            if ((live_bank & dst_bit) != 0u) {
                keep[idx] = 1u;
                kept_word_count += spans[idx].len;
                live_bank = static_cast<uint16_t>(live_bank & ~dst_bit);
                spill_bank |= slot_bit;
            }
            continue;
        }

        // Case 3: OP_SPILL
        if (op == Opcode::OP_SPILL) {
            const uint16_t slot = IMP_IMM16_LO(w);
            const uint16_t slot_bit = static_cast<uint16_t>(1u << slot);
            const uint16_t s1_bit = static_cast<uint16_t>(1u << s1);
            uint16_t& live_bank = (subop == 0u) ? live_r : ((subop == 1u) ? live_f : live_v);
            uint16_t& spill_bank = (subop == 0u) ? live_spill_r : ((subop == 1u) ? live_spill_f : live_spill_v);
            if ((spill_bank & slot_bit) != 0u) {
                keep[idx] = 1u;
                kept_word_count += spans[idx].len;
                spill_bank = static_cast<uint16_t>(spill_bank & ~slot_bit);
                live_bank |= s1_bit;
            }
            continue;
        }

        // Case 4: Side-effecting / root ops: always keep
        if (is_straight_line_root_op(op_raw, subop)) {
            keep[idx] = 1u;
            kept_word_count += spans[idx].len;
            if (op == Opcode::OP_STABLE_CHECK && subop == subop::kSTABLE_CHECK_VEC_L1) {
                live_r = static_cast<uint16_t>(live_r & ~(1u << dst));
            }
            if (!mark_insn_reads(w, live_r, live_f, live_v)) {
                return;
            }
            continue;
        }

        const int dst_bank = pure_dst_bank(op_raw, subop);
        if (dst_bank < 0) {
            // Unknown / unhandled op: bail out conservatively
            return;
        }

        const uint16_t dst_bit = static_cast<uint16_t>(1u << dst);
        const bool dst_live = (dst_bank == 0) ? ((live_r & dst_bit) != 0u)
                            : ((dst_bank == 1) ? ((live_f & dst_bit) != 0u)
                                               : ((live_v & dst_bit) != 0u));
        if (!dst_live) {
            continue;
        }

        keep[idx] = 1u;
        kept_word_count += spans[idx].len;

        const bool in_place = accum
            || (op == Opcode::OP_FSEED &&
                (subop == subop::kFSEED_INSERT_REG || subop == subop::kFSEED_REMOVE_REG))
            || (op == Opcode::OP_VEC_POINT && subop == subop::kVEC_POINT_VEC_SET);
        if (!in_place) {
            if (dst_bank == 0) live_r = static_cast<uint16_t>(live_r & ~dst_bit);
            else if (dst_bank == 1) live_f = static_cast<uint16_t>(live_f & ~dst_bit);
            else live_v = static_cast<uint16_t>(live_v & ~dst_bit);
        }

        if (!mark_insn_reads(w, live_r, live_f, live_v)) {
            return;
        }
    }

    if (kept_word_count == words.size()) {
        return;
    }
    std::vector<uint64_t> out;
    out.reserve(kept_word_count);
    for (size_t idx = 0; idx < n_insns; ++idx) {
        if (!keep[idx]) continue;
        out.push_back(words[spans[idx].start]);
        if (spans[idx].len == 2u) {
            out.push_back(words[spans[idx].start + 1u]);
        }
    }
    words = std::move(out);
}

} // namespace

void deduplicate_straight_line_pass(std::vector<uint64_t>& words) {
    deduplicate_straight_line(words);
}

void eliminate_dead_code_pass(std::vector<uint64_t>& words) {
    eliminate_dead_code(words);
}

FoldedDecimalComparison fold_decimal_comparison(
    DecimalCmpOp op,
    uint16_t col_precision,
    uint8_t col_scale,
    int64_t lit_unscaled,
    uint8_t lit_scale
) {
    validate_decimal_precision_scale(col_precision, col_scale);
    if (lit_scale > 18u) {
        throw std::runtime_error("PARSE_ERROR: Literal scale must be in [0, 18], got " +
                                 std::to_string(lit_scale));
    }
    int64_t col_max = kDecimalPow10[col_precision] - 1LL;
    int64_t col_min = -col_max;

    if (lit_scale <= col_scale) {
        uint8_t delta = static_cast<uint8_t>(col_scale - lit_scale);
        int64_t mult = kDecimalPow10[delta];
        if (lit_unscaled > col_max / mult) return fold_above_max(op);
        if (lit_unscaled < col_min / mult) return fold_below_min(op);
        int64_t t = lit_unscaled * mult;
        return fold_exact_at_col_scale(op, t, col_min, col_max);
    }

    uint8_t delta = static_cast<uint8_t>(lit_scale - col_scale);
    int64_t d = kDecimalPow10[delta];
    int64_t q = lit_unscaled / d;
    int64_t r = lit_unscaled % d;
    if (r < 0) {
        r += d;
        q -= 1;
    }

    if (r == 0LL) {
        return fold_exact_at_col_scale(op, q, col_min, col_max);
    }

    // Strictly between q and q + 1 at column scale: q < lit / d < q + 1
    switch (op) {
        case DecimalCmpOp::EQ: return FoldedDecimalComparison::always_false();
        case DecimalCmpOp::NE: return FoldedDecimalComparison::always_true();
        case DecimalCmpOp::GT:
        case DecimalCmpOp::GE: {
            if (q >= col_max) return FoldedDecimalComparison::always_false();
            int64_t bound = q + 1LL;
            if (bound <= col_min) return FoldedDecimalComparison::always_true();
            return FoldedDecimalComparison::compare(DecimalCmpOp::GE, bound);
        }
        case DecimalCmpOp::LT:
        case DecimalCmpOp::LE: {
            if (q < col_min) return FoldedDecimalComparison::always_false();
            if (q >= col_max) return FoldedDecimalComparison::always_true();
            return FoldedDecimalComparison::compare(DecimalCmpOp::LE, q);
        }
    }
    return FoldedDecimalComparison::always_false();
}

int64_t parse_decimal_unscaled_exact(
    const std::string& text,
    uint16_t precision,
    uint8_t scale
) {
    validate_decimal_precision_scale(precision, scale);
    std::string s = trim_ascii(text);
    if (s.empty()) {
        throw std::runtime_error("PARSE_ERROR: Empty DECIMAL literal");
    }
    size_t idx = 0;
    bool neg = false;
    if (s[0] == '-') {
        neg = true;
        ++idx;
    } else if (s[0] == '+') {
        ++idx;
    }
    if (idx >= s.size()) {
        throw std::runtime_error("PARSE_ERROR: Malformed DECIMAL literal: '" + text + "'");
    }
    int64_t acc = 0;
    bool seen_dot = false;
    bool seen_digit = false;
    uint8_t frac_digits = 0;
    int64_t limit = kDecimalPow10[precision] - 1LL;
    for (; idx < s.size(); ++idx) {
        char c = s[idx];
        if (c == '.') {
            if (seen_dot) {
                throw std::runtime_error("PARSE_ERROR: Multiple decimal points in DECIMAL literal: '" + text + "'");
            }
            seen_dot = true;
        } else if (c >= '0' && c <= '9') {
            seen_digit = true;
            if (seen_dot) {
                ++frac_digits;
                if (frac_digits > scale) {
                    throw std::runtime_error("PARSE_ERROR: DECIMAL literal '" + text + "' has " +
                                             std::to_string(frac_digits) + " fractional digits, exceeding scale " +
                                             std::to_string(scale));
                }
            }
            int64_t d = static_cast<int64_t>(c - '0');
            if (acc > (limit - d) / 10LL) {
                throw std::runtime_error("PARSE_ERROR: DECIMAL literal '" + text + "' exceeds DECIMAL(" +
                                         std::to_string(precision) + ", " + std::to_string(scale) + ")");
            }
            acc = acc * 10LL + d;
        } else {
            throw std::runtime_error(std::string("PARSE_ERROR: Invalid character '") + c +
                                     "' in DECIMAL literal: '" + text + "'");
        }
    }
    if (!seen_digit) {
        throw std::runtime_error("PARSE_ERROR: No digits in DECIMAL literal: '" + text + "'");
    }
    uint8_t pad = static_cast<uint8_t>(scale - frac_digits);
    if (pad > 0u) {
        int64_t mult = kDecimalPow10[pad];
        if (acc > limit / mult) {
            throw std::runtime_error("PARSE_ERROR: DECIMAL literal '" + text + "' exceeds DECIMAL(" +
                                     std::to_string(precision) + ", " + std::to_string(scale) + ")");
        }
        acc *= mult;
    }
    return neg ? -acc : acc;
}

std::pair<uint16_t, uint8_t> infer_decimal_precision_scale(const std::string& text) {
    std::string s = trim_ascii(text);
    if (s.empty()) throw std::runtime_error("PARSE_ERROR: Empty DECIMAL literal");
    size_t idx = 0;
    if (s[0] == '-' || s[0] == '+') ++idx;
    if (idx >= s.size()) throw std::runtime_error("PARSE_ERROR: Malformed DECIMAL literal: '" + text + "'");

    bool seen_dot = false;
    bool seen_digit = false;
    bool seen_nonzero_int = false;
    int sig_int_digits = 0;
    int frac_digits = 0;
    for (; idx < s.size(); ++idx) {
        char c = s[idx];
        if (c == '.') {
            if (seen_dot) {
                throw std::runtime_error("PARSE_ERROR: Multiple decimal points in DECIMAL literal: '" + text + "'");
            }
            seen_dot = true;
        } else if (c >= '0' && c <= '9') {
            seen_digit = true;
            if (seen_dot) {
                ++frac_digits;
            } else if (c != '0' || seen_nonzero_int) {
                seen_nonzero_int = true;
                ++sig_int_digits;
            }
        } else {
            throw std::runtime_error(std::string("PARSE_ERROR: Invalid character '") + c +
                                     "' in DECIMAL literal: '" + text + "'");
        }
    }
    if (!seen_digit) throw std::runtime_error("PARSE_ERROR: No digits in DECIMAL literal: '" + text + "'");
    int prec = std::max(1, std::max(sig_int_digits + frac_digits, frac_digits));
    if (prec > 18 || frac_digits > 18) {
        throw std::runtime_error("PARSE_ERROR: DECIMAL literal '" + text + "' exceeds 18 digits");
    }
    uint16_t p = static_cast<uint16_t>(prec);
    uint8_t sc = static_cast<uint8_t>(frac_digits);
    (void)parse_decimal_unscaled_exact(text, p, sc);
    return {p, sc};
}

ImpScmCompileResult ImpScmCompiler::compile(
    const std::string& source,
    const impulse_snapshot_t* snapshot,
    bool enable_optimizations
) {
    return compile_with_flags(source, snapshot, enable_optimizations ? kOPT_DEFAULT : kOPT_NONE);
}

ImpScmCompileResult ImpScmCompiler::compile_with_flags(
    const std::string& source,
    const impulse_snapshot_t* snapshot,
    uint64_t opt_flags
) {
    Parser p{source, 0};
    SExprPtr root = p.parse_one();
    if (!root || root->kind != SExprKind::List || root->elems.empty() || root->elems[0]->kind != SExprKind::Symbol) {
        throw std::runtime_error("PARSE_ERROR: expected (query ...)");
    }
    const std::string& root_head = root->elems[0]->text;
    if (root_head != "query") {
        throw std::runtime_error("PARSE_ERROR: expected (query ...) root, got '" + root_head + "'");
    }

    CompilerCtx ctx;
    ctx.snap = snapshot;
    ctx.opt_flags = opt_flags;

    for (size_t i = 1; i < root->elems.size(); ++i) {
        const auto& form = root->elems[i];
        if (form->kind == SExprKind::List && !form->elems.empty() &&
            form->elems[0]->kind == SExprKind::Symbol && form->elems[0]->text == "param") {
            if (form->elems.size() != 3 || form->elems[1]->kind != SExprKind::Param) {
                throw std::runtime_error("PARSE_ERROR: malformed (param $name Type)");
            }
            const std::string& pname = form->elems[1]->text;
            uint32_t pid = ctx.next_param_id++;
            ctx.param_map[pname] = pid;
            const auto& ty = form->elems[2];
            if (ty->kind == SExprKind::List && ty->elems.size() == 2 &&
                ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "id" &&
                ty->elems[1]->kind == SExprKind::String) {
                uint16_t dom = ctx.resolve_domain(ty->elems[1]->text);
                uint8_t r = ctx.alloc_r();
                ctx.b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0,
                               static_cast<uint16_t>(pid), static_cast<uint16_t>(ScalarType::SCALAR_U64));
                ctx.env[pname] = TypedVal::scalar_with_dom(ValBank::ScalarU64, r, dom);
                ctx.param_schema.push_back({pname, pid, "ID", false, 0, 0, dom});
            } else if (ty->kind == SExprKind::List && ty->elems.size() == 2 &&
                       ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "frontier" &&
                       ty->elems[1]->kind == SExprKind::String) {
                uint16_t dom = ctx.resolve_domain(ty->elems[1]->text);
                uint8_t f = ctx.alloc_f();
                ctx.b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, 0, f, 0, 0, 0,
                               static_cast<uint16_t>(pid), dom);
                ctx.env[pname] = TypedVal::frontier(f, dom);
                ctx.param_schema.push_back({pname, pid, "FRONTIER", false, 0, 0, dom});
            } else if (ty->kind == SExprKind::List && ty->elems.size() == 2 &&
                       ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "lane-frontier" &&
                       ty->elems[1]->kind == SExprKind::String) {
                uint16_t dom = ctx.resolve_domain(ty->elems[1]->text);
                uint8_t f = ctx.alloc_f();
                ctx.b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_FRONTIER, 0, f, 0, 0, 0,
                               static_cast<uint16_t>(pid), dom);
                ctx.env[pname] = TypedVal::lane_frontier(f, dom);
                ctx.param_schema.push_back({pname, pid, "LANE_FRONTIER", false, 0, 0, dom});
            } else if (ty->kind == SExprKind::List &&
                       (ty->elems.size() == 2 || ty->elems.size() == 3) &&
                       ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "vec") {
                // Accept (vec f32), (vec f32 "Domain"), or (vec "Domain" f32)
                std::string elem_sym;
                uint16_t dom = 0xFFFFu;
                if (ty->elems.size() == 2) {
                    if (ty->elems[1]->kind != SExprKind::Symbol) {
                        throw std::runtime_error("PARSE_ERROR: malformed (vec elem_type [\"Domain\"])");
                    }
                    elem_sym = ty->elems[1]->text;
                } else {
                    if (ty->elems[1]->kind == SExprKind::Symbol && ty->elems[2]->kind == SExprKind::String) {
                        elem_sym = ty->elems[1]->text;
                        dom = ctx.resolve_domain(ty->elems[2]->text);
                    } else if (ty->elems[1]->kind == SExprKind::String && ty->elems[2]->kind == SExprKind::Symbol) {
                        dom = ctx.resolve_domain(ty->elems[1]->text);
                        elem_sym = ty->elems[2]->text;
                    } else {
                        throw std::runtime_error("PARSE_ERROR: malformed (vec elem_type \"Domain\")");
                    }
                }
                ValBank vb = ValBank::VecF64;
                uint16_t vtag = 3u; // F64
                std::string ptype = "VEC<F64>";
                if (elem_sym == "f32" || elem_sym == "f64") {
                    vb = ValBank::VecF64;
                    vtag = 3u;
                    ptype = (elem_sym == "f32") ? "VEC<F32>" : "VEC<F64>";
                } else if (elem_sym == "i64" || elem_sym == "i32") {
                    vb = ValBank::VecI64;
                    vtag = 1u;
                    ptype = "VEC<I64>";
                } else if (elem_sym == "u64" || elem_sym == "u32") {
                    vb = ValBank::VecU64;
                    vtag = 2u;
                    ptype = "VEC<U64>";
                } else if (elem_sym == "bool") {
                    vb = ValBank::VecBool;
                    vtag = 4u;
                    ptype = "VEC<BOOL>";
                } else {
                    throw std::runtime_error("PARSE_ERROR: unsupported vec element type '" + elem_sym + "'");
                }
                if (ctx.has_opt(kOPT_REGISTER_REUSE)) {
                    ctx.env[pname] = TypedVal::lazy_vec_param(vb, dom, static_cast<uint16_t>(pid), vtag);
                } else {
                    uint8_t v = ctx.alloc_v();
                    ctx.b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_VEC, 0, v, 0, 0, 0,
                                   static_cast<uint16_t>(pid), vtag);
                    ctx.env[pname] = TypedVal::vec(vb, v, dom);
                }
                ctx.param_schema.push_back({pname, pid, ptype, false, 0, 0, dom});
            } else if (ty->kind == SExprKind::List && ty->elems.size() == 3 &&
                       ty->elems[0]->kind == SExprKind::Symbol && ty->elems[0]->text == "decimal") {
                TypeSpec ts = CompilerCtx::parse_scalar_type_spec(ty);
                uint8_t r = ctx.alloc_r();
                ctx.b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0,
                               static_cast<uint16_t>(pid), static_cast<uint16_t>(ScalarType::SCALAR_I64));
                ctx.env[pname] = TypedVal::decimal(r, ts.precision, ts.scale);
                ctx.param_schema.push_back({pname, pid, "DECIMAL", true, ts.precision, ts.scale, 0xFFFFu});
            } else if (ty->kind == SExprKind::Symbol) {
                uint8_t r = ctx.alloc_r();
                ValBank vb = ValBank::ScalarI64;
                uint16_t stag = static_cast<uint16_t>(ScalarType::SCALAR_I64);
                std::string ptype = "I64";
                if (ty->text == "u64" || ty->text == "u32") {
                    vb = ValBank::ScalarU64;
                    stag = static_cast<uint16_t>(ScalarType::SCALAR_U64);
                    ptype = "U64";
                } else if (ty->text == "f64" || ty->text == "f32") {
                    vb = ValBank::ScalarF64;
                    stag = static_cast<uint16_t>(ScalarType::SCALAR_F64);
                    ptype = "F64";
                } else if (ty->text == "bool") {
                    vb = ValBank::ScalarBool;
                    stag = static_cast<uint16_t>(ScalarType::SCALAR_BOOL_3VL);
                    ptype = "BOOL";
                } else if (ty->text == "str") {
                    vb = ValBank::ScalarStr;
                    stag = static_cast<uint16_t>(ScalarType::SCALAR_STR_HANDLE);
                    ptype = "STR";
                }
                ctx.b.emit_u16(Opcode::OP_LOAD_PARAM, subop::kLOAD_PARAM_SCALAR, 0, r, 0, 0, 0,
                               static_cast<uint16_t>(pid), stag);
                ctx.env[pname] = TypedVal::scalar(vb, r);
                ctx.param_schema.push_back({pname, pid, ptype, false, 0, 0, 0xFFFFu});
            } else {
                throw std::runtime_error("PARSE_ERROR: unsupported param type");
            }
        } else {
            ctx.eval_expr(form);
        }
    }

    if (opt_flags == kOPT_NONE) {
        ctx.b.emit(Opcode::OP_NOP, 0, 0, 0, 0, 0, 0, 0);
    }
    ctx.b.emit(Opcode::OP_HALT, subop::kHALT_OK, 0, 0, 0, 0, 0, 0);

    if (ctx.has_opt(kOPT_CSE_PEEPHOLE) || ctx.has_opt(kOPT_DCE)) {
        std::vector<uint64_t> pruned = ctx.b.words();
        if (ctx.has_opt(kOPT_CSE_PEEPHOLE)) {
            deduplicate_straight_line(pruned);
        }
        if (ctx.has_opt(kOPT_DCE)) {
            eliminate_dead_code(pruned);
        }
        ctx.b.replace_words(std::move(pruned));
    }

    uint16_t req_doms = snapshot ? static_cast<uint16_t>(snapshot->domains.size()) : 0u;
    ImpScmCompileResult res;
    res.code_words = ctx.b.words();
    res.impb_bytes = ctx.b.build_impb(0, 0, req_doms);
    res.param_name_to_id = std::move(ctx.param_map);
    res.param_schema = std::move(ctx.param_schema);
    res.output_names = std::move(ctx.output_names);
    res.output_schema = std::move(ctx.output_schema);

    impulse_vm_validation_t vr = impulse_vm_validate(res.impb_bytes.data(), res.impb_bytes.size());
    if (vr.status != IMPULSE_VM_OK) {
        throw std::runtime_error("VALIDATION_ERROR: emitted invalid v0.11 bytecode at pc=" + std::to_string(vr.bad_pc));
    }
    return res;
}

} // namespace impulse::compiler

extern "C" IMPULSE_API int impulse_compile_impscm_flags(
    const char* impscm_src,
    const impulse_snapshot_t* snapshot,
    uint64_t opt_flags,
    uint8_t** out_impb,
    size_t* out_len,
    char* err_buf,
    size_t err_cap
) {
    if (!impscm_src || !out_impb || !out_len) return -1;
    *out_impb = nullptr;
    *out_len = 0;
    try {
        auto res = impulse::compiler::ImpScmCompiler::compile_with_flags(impscm_src, snapshot, opt_flags);
        auto* buf = static_cast<uint8_t*>(std::malloc(res.impb_bytes.size()));
        if (!buf) return -2;
        std::memcpy(buf, res.impb_bytes.data(), res.impb_bytes.size());
        *out_impb = buf;
        *out_len = res.impb_bytes.size();
        return 0;
    } catch (const std::exception& ex) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "%s", ex.what());
        }
        return 1;
    }
}

extern "C" IMPULSE_API int impulse_compile_impscm(
    const char* impscm_src,
    const impulse_snapshot_t* snapshot,
    int opt_level,
    uint8_t** out_impb,
    size_t* out_len,
    char* err_buf,
    size_t err_cap
) {
    return impulse_compile_impscm_flags(
        impscm_src,
        snapshot,
        opt_level != 0 ? IMPULSE_OPT_DEFAULT : IMPULSE_OPT_NONE,
        out_impb,
        out_len,
        err_buf,
        err_cap
    );
}

extern "C" IMPULSE_API int impulse_compile_impk(
    const char* impk_src,
    const impulse_snapshot_t* snapshot,
    int opt_level,
    uint8_t** out_impb,
    size_t* out_len,
    char* err_buf,
    size_t err_cap
) {
    if (!impk_src || !snapshot || !out_impb || !out_len) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "NULL_ARG: impk_src, snapshot, out_impb, out_len required");
        }
        return 1;
    }
    try {
        std::string scm = impulse::impk::ImpKCompiler::lower_to_impscm(impk_src, snapshot);
        return impulse_compile_impscm(scm.c_str(), snapshot, opt_level, out_impb, out_len, err_buf, err_cap);
    } catch (const std::exception& ex) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "%s", ex.what());
        }
        return 1;
    }
}

extern "C" IMPULSE_API int impulse_compile_implog(
    const char* implog_src,
    const impulse_snapshot_t* snapshot,
    int opt_level,
    uint8_t** out_impb,
    size_t* out_len,
    char* err_buf,
    size_t err_cap
) {
    if (!implog_src || !snapshot || !out_impb || !out_len) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "NULL_ARG: implog_src, snapshot, out_impb, out_len required");
        }
        return 1;
    }
    try {
        std::string scm = impulse::datalog::DatalogParser::lower_to_impscm(implog_src, snapshot);
        return impulse_compile_impscm(scm.c_str(), snapshot, opt_level, out_impb, out_len, err_buf, err_cap);
    } catch (const std::exception& ex) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "%s", ex.what());
        }
        return 1;
    }
}

extern "C" IMPULSE_API void impulse_vm_free_bytes(uint8_t* ptr) {
    std::free(ptr);
}
