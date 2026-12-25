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
#include <bit>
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

#include "compiler/impscm_sexpr_types.inc"

struct CompilerCtx {
#include "compiler/impscm_ctx_regalloc.inc"
#include "compiler/impscm_arith_cmp.inc"
#include "compiler/impscm_scan_filter_morsel.inc"
#include "compiler/impscm_eval_expr.inc"
};

#include "compiler/impscm_opt_passes.inc"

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
    Parser p{source, 0, 0};
    SExprPtr root = p.parse_one();
    p.expect_eof();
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
            ctx.declare_param(form, false);
        } else {
            ctx.in_tail_pos = (i + 1u == root->elems.size());
            ctx.eval_expr(form);
            ctx.in_tail_pos = false;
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
    if (out_impb) *out_impb = nullptr;
    if (out_len) *out_len = 0;
    if (!impscm_src || !out_impb || !out_len) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "NULL_ARG: impscm_src, out_impb, out_len required");
        }
        return -1;
    }
    try {
        auto res = impulse::compiler::ImpScmCompiler::compile_with_flags(impscm_src, snapshot, opt_flags);
        auto* buf = static_cast<uint8_t*>(std::malloc(res.impb_bytes.size()));
        if (!buf) {
            if (err_buf && err_cap > 0) {
                std::snprintf(err_buf, err_cap, "OOM: failed to allocate bytecode buffer");
            }
            return -2;
        }
        std::memcpy(buf, res.impb_bytes.data(), res.impb_bytes.size());
        *out_impb = buf;
        *out_len = res.impb_bytes.size();
        return 0;
    } catch (const std::exception& ex) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "%s", ex.what());
        }
        return 1;
    } catch (...) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "INTERNAL_ERROR: unknown exception in impulse_compile_impscm_flags");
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
    if (out_impb) *out_impb = nullptr;
    if (out_len) *out_len = 0;
    if (!impk_src || !snapshot || !out_impb || !out_len) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "NULL_ARG: impk_src, snapshot, out_impb, out_len required");
        }
        return -1;
    }
    try {
        std::string scm = impulse::impk::ImpKCompiler::lower_to_impscm(impk_src, snapshot);
        return impulse_compile_impscm(scm.c_str(), snapshot, opt_level, out_impb, out_len, err_buf, err_cap);
    } catch (const std::exception& ex) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "%s", ex.what());
        }
        return 1;
    } catch (...) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "INTERNAL_ERROR: unknown exception in impulse_compile_impk");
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
    if (out_impb) *out_impb = nullptr;
    if (out_len) *out_len = 0;
    if (!implog_src || !snapshot || !out_impb || !out_len) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "NULL_ARG: implog_src, snapshot, out_impb, out_len required");
        }
        return -1;
    }
    try {
        std::string scm = impulse::datalog::DatalogParser::lower_to_impscm(implog_src, snapshot);
        return impulse_compile_impscm(scm.c_str(), snapshot, opt_level, out_impb, out_len, err_buf, err_cap);
    } catch (const std::exception& ex) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "%s", ex.what());
        }
        return 1;
    } catch (...) {
        if (err_buf && err_cap > 0) {
            std::snprintf(err_buf, err_cap, "INTERNAL_ERROR: unknown exception in impulse_compile_implog");
        }
        return 1;
    }
}

extern "C" IMPULSE_API void impulse_vm_free_bytes(uint8_t* ptr) {
    std::free(ptr);
}
