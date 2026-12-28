/**
 * @file impulse_statement_c_api.cpp
 * @brief C-ABI Query Compiler entrypoints and SQLite-style Prepared Statement API (impulse_stmt_t)
 *        backed 100% by ImpulseVM v0.11.0 2-buffer execution.
 */

#include "impulse_vm.h"
#include "vm/vm_internal.hpp"
#include "vm/impulse_bytecode_emitter.hpp"
#include "vm/impulse_impscm.hpp"
#include "impulse_graph_internal.hpp"
#include "impulse_cel.h"
#include "impulse_cypher.hpp"
#include "impulse_datalog.hpp"
#include "impulse_impk.hpp"
#include "impulse_impscm.hpp"
#include "impulse_sexpr.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using namespace impulse::compiler;

static std::shared_ptr<ScmProgram> parse_script_to_ast(const char* script, impulse_language_t lang) {
    if (!script || script[0] == '\0') {
        throw std::invalid_argument("Empty script provided to compiler");
    }
    std::string script_str(script);
    switch (lang) {
        case IMPULSE_LANG_CYPHER: {
            auto res = CypherCompiler::compile(script_str);
            return res.ast;
        }
        case IMPULSE_LANG_IMPLOG: {
            return impulse::datalog::DatalogParser::parse(script_str);
        }
        case IMPULSE_LANG_IMPK: {
            auto stmts = impulse::impk::ImpKCompiler::parse(script_str);
            std::string ir = impulse::impk::ImpKCompiler::to_impscheme(stmts);
            return impulse::impscm::ImpScmAstBuilder::parse(ir);
        }
        case IMPULSE_LANG_IMPSCM:
        default: {
            return impulse::impscm::ImpScmAstBuilder::parse(script_str);
        }
    }
}

static impulse_language_t detect_language(const std::string& q) {
    // Strip leading whitespace and single-line comments (;, //, #, %)
    size_t pos = 0;
    while (pos < q.size()) {
        while (pos < q.size() && std::isspace(static_cast<unsigned char>(q[pos]))) ++pos;
        if (pos < q.size() && (q[pos] == ';' || q[pos] == '#' || q[pos] == '%' ||
                               (q[pos] == '/' && pos + 1 < q.size() && q[pos + 1] == '/'))) {
            while (pos < q.size() && q[pos] != '\n') ++pos;
            continue;
        }
        break;
    }
    if (pos < q.size() && q[pos] == '(') {
        return IMPULSE_LANG_IMPSCM;
    }

    auto is_id_ch = [](char ch) -> bool {
        unsigned char u = static_cast<unsigned char>(ch);
        return std::isalnum(u) || u == '_';
    };
    auto has_word_ci = [&](const std::string& hay, const char* needle) -> bool {
        const size_t nlen = std::strlen(needle);
        for (size_t k = 0; k + nlen <= hay.size(); ++k) {
            if (k > 0 && is_id_ch(hay[k - 1])) continue;
            if (k + nlen < hay.size() && is_id_ch(hay[k + nlen])) continue;
            bool ok = true;
            for (size_t m = 0; m < nlen; ++m) {
                if (std::toupper(static_cast<unsigned char>(hay[k + m])) != needle[m]) { ok = false; break; }
            }
            if (ok) return true;
        }
        return false;
    };

    // Build a comment- and string-stripped view of q[pos..] for unambiguous token scanning
    std::string clean;
    clean.reserve(q.size() - pos);
    {
        bool in_str = false;
        char sq = 0;
        bool line_start = true;
        char prev_non_ws = 0;
        for (size_t i = pos; i < q.size(); ++i) {
            char c = q[i];
            if (in_str) {
                if (c == '\n') { clean.push_back('\n'); continue; }
                if (c == '\\' && i + 1 < q.size()) { ++i; continue; }
                if (c == sq) { in_str = false; line_start = false; prev_non_ws = sq; }
                continue;
            }
            if (c == '"' || c == '\'') {
                in_str = true;
                sq = c;
                line_start = false;
                prev_non_ws = c;
                clean.push_back(' ');
                continue;
            }
            bool is_pct_comment = false;
            if (c == '%') {
                if (line_start || prev_non_ws == '.' || prev_non_ws == ';') {
                    is_pct_comment = true;
                } else if (!has_word_ci(clean, "MATCH") && !has_word_ci(clean, "UNWIND") &&
                           !has_word_ci(clean, "WITH") && !has_word_ci(clean, "RETURN")) {
                    // Valid Cypher modulo '%' always follows a Cypher clause keyword; otherwise '%' is an ImpLog line comment.
                    is_pct_comment = true;
                }
            }
            if (c == '#' || is_pct_comment ||
                (c == '/' && i + 1 < q.size() && q[i + 1] == '/')) {
                while (i < q.size() && q[i] != '\n') ++i;
                clean.push_back('\n');
                line_start = true;
                prev_non_ws = 0;
                continue;
            }
            if (c == '\n') { line_start = true; prev_non_ws = 0; }
            else if (c != ' ' && c != '\t' && c != '\r') { line_start = false; prev_non_ws = c; }
            clean.push_back(c);
        }
    }
    auto has_call_token = [&](const char* fn) -> bool {
        const size_t flen = std::strlen(fn);
        for (size_t i = 0; i + flen < clean.size(); ++i) {
            if (i > 0 && is_id_ch(clean[i - 1])) continue;
            if (clean.compare(i, flen, fn) != 0) continue;
            size_t j = i + flen;
            while (j < clean.size() && (clean[j] == ' ' || clean[j] == '\t')) ++j;
            if (j < clean.size() && clean[j] == '(') return true;
        }
        return false;
    };
    auto has_line_directive = [&](const char* kw) -> bool {
        const size_t klen = std::strlen(kw);
        size_t i = 0;
        while (i < clean.size()) {
            while (i < clean.size() && (clean[i] == ' ' || clean[i] == '\t' || clean[i] == '\r' || clean[i] == '\n')) ++i;
            if (i + klen < clean.size() && (clean[i + klen] == ' ' || clean[i + klen] == '\t')) {
                bool eq = true;
                for (size_t k = 0; k < klen; ++k) {
                    if (std::tolower(static_cast<unsigned char>(clean[i + k])) != kw[k]) { eq = false; break; }
                }
                if (eq) {
                    size_t j = i + klen;
                    while (j < clean.size() && (clean[j] == ' ' || clean[j] == '\t')) ++j;
                    if (j < clean.size() && clean[j] != '(' && clean[j] != '\n' && clean[j] != '\r') {
                        return true;
                    }
                }
            }
            while (i < clean.size() && clean[i] != '\n' && clean[i] != ';') ++i;
            if (i < clean.size()) ++i;
        }
        return false;
    };
    auto has_cypher_keyword = [&](const char* kw) -> bool {
        const size_t klen = std::strlen(kw);
        for (size_t i = 0; i + klen <= clean.size(); ++i) {
            if (i > 0 && is_id_ch(clean[i - 1])) continue;
            if (i + klen < clean.size() && is_id_ch(clean[i + klen])) continue;
            bool eq = true;
            for (size_t k = 0; k < klen; ++k) {
                if (std::toupper(static_cast<unsigned char>(clean[i + k])) != kw[k]) { eq = false; break; }
            }
            if (eq) return true;
        }
        return false;
    };

    // 1) ImpLog: Datalog rule operator ':-' or directives '.decl' / '?-' outside strings/comments
    // (Checked before MATCH/kImpKCalls so predicates named cc/bfs/match in Datalog rules route to ImpLog,
    //  while ImpK embedding implog("... :- ...") has its string literal stripped from `clean`!)
    // Guard against Cypher map literals like `{delta:-1}` and property names like `u.declined`:
    //   - `:-` must occur at brace depth 0 immediately after a rule head ending in `)`
    //   - `.decl` must occur at statement start (start, `\n`, `;`) followed by whitespace
    //   - `?-` must occur at statement start (start, `\n`, `;`, `.`)
    auto has_implog_syntax = [&]() -> bool {
        int brace_depth = 0;
        for (size_t i = 0; i < clean.size(); ++i) {
            const char c = clean[i];
            if (c == '{') { ++brace_depth; continue; }
            if (c == '}') { if (brace_depth > 0) --brace_depth; continue; }
            if (brace_depth == 0 && c == ':' && i + 1 < clean.size() && clean[i + 1] == '-') {
                size_t p = i;
                while (p > 0 && std::isspace(static_cast<unsigned char>(clean[p - 1]))) --p;
                if (p > 0 && clean[p - 1] == ')') return true;
            }
            if (c == '.' && i + 5 <= clean.size() &&
                std::strncmp(clean.c_str() + i, ".decl", 5) == 0 &&
                (i + 5 == clean.size() || std::isspace(static_cast<unsigned char>(clean[i + 5])))) {
                size_t p = i;
                while (p > 0 && (clean[p - 1] == ' ' || clean[p - 1] == '\t')) --p;
                if (p == 0 || clean[p - 1] == '\n' || clean[p - 1] == '\r' || clean[p - 1] == ';') {
                    return true;
                }
            }
            if (c == '?' && i + 1 < clean.size() && clean[i + 1] == '-') {
                size_t p = i;
                while (p > 0 && (clean[p - 1] == ' ' || clean[p - 1] == '\t')) --p;
                if (p == 0 || clean[p - 1] == '\n' || clean[p - 1] == '\r' ||
                    clean[p - 1] == ';' || clean[p - 1] == '.') {
                    return true;
                }
            }
        }
        return false;
    };
    if (has_implog_syntax()) {
        return IMPULSE_LANG_IMPLOG;
    }

    // 2) ImpK top-level directives ('param ...' / 'collect ...') never appear in Cypher
    if (has_line_directive("param") || has_line_directive("collect")) {
        return IMPULSE_LANG_IMPK;
    }

    // 3) Cypher: clause-leading MATCH followed by '(' or path assignment 'p = (' (including across newlines)
    {
        for (size_t i = 0; i + 5 <= clean.size(); ++i) {
            if (i > 0 && is_id_ch(clean[i - 1])) continue;
            if (i + 5 < clean.size() && is_id_ch(clean[i + 5])) continue;
            bool eq = true;
            const char* w = "MATCH";
            for (size_t k = 0; k < 5; ++k) {
                if (std::toupper(static_cast<unsigned char>(clean[i + k])) != w[k]) { eq = false; break; }
            }
            if (eq) {
                size_t j = i + 5;
                while (j < clean.size() && std::isspace(static_cast<unsigned char>(clean[j]))) ++j;
                if (j < clean.size() && clean[j] == '(') return IMPULSE_LANG_CYPHER;
                // Check Cypher path binding: MATCH p = (...)
                if (j < clean.size() && (std::isalpha(static_cast<unsigned char>(clean[j])) || clean[j] == '_')) {
                    while (j < clean.size() && is_id_ch(clean[j])) ++j;
                    while (j < clean.size() && std::isspace(static_cast<unsigned char>(clean[j]))) ++j;
                    if (j < clean.size() && clean[j] == '=') {
                        ++j;
                        while (j < clean.size() && std::isspace(static_cast<unsigned char>(clean[j]))) ++j;
                        if (j < clean.size() && clean[j] == '(') return IMPULSE_LANG_CYPHER;
                    }
                }
            }
        }
    }

    // 3b) Cypher clauses (UNWIND / RETURN) take precedence over ImpK builtin calls like sum()/min()/max()
    if (has_cypher_keyword("RETURN") || has_cypher_keyword("UNWIND")) {
        return IMPULSE_LANG_CYPHER;
    }

    // 4) ImpK: word-bounded function calls outside strings/comments
    static const char* kImpKCalls[] = {
        "vec_fill", "spmv", "repeat", "fixpoint", "implog", "impscm",
        "load", "attr", "sum", "min", "max",
        "pagerank_pull", "pagerank", "bfs_levels", "bfs_parent", "bfs",
        "sssp_delta", "sssp", "triangles", "triangles_vec", "triangle_count", "triangle_count_vec",
        "kcore", "k_core", "kcore_frontier", "k_core_frontier",
        "cc", "afforest", "connected_components", "scc", "scc_fb_color",
        "topo_sort", "topological_sort", "lpa", "label_propagation",
        "msf_boruvka", "msf", "mst", "ppr_acl", "ppr",
        "jaccard", "link_pred_jaccard", "common_neighbors", "link_pred_cn",
        "ann_search", "rerank_dot", "lane_seeds", "lane_groups", "lane_spmm", "lane_spmm_csc",
        "lane_prune", "lane_quorum", "lane_extract", "lane_reduce_and", "lane_reduce_attr",
        "degree", "topk", "PageRank", "mxv"
    };
    for (const char* fn : kImpKCalls) {
        if (has_call_token(fn)) {
            return IMPULSE_LANG_IMPK;
        }
    }

    // 4) ImpK bare assignment (e.g. "y = EDGE * x") without Datalog ':-' or Cypher 'MATCH'
    for (size_t i = 0; i < clean.size(); ++i) {
        if (clean[i] == '=' &&
            (i == 0 || (clean[i - 1] != '!' && clean[i - 1] != '<' && clean[i - 1] != '>' && clean[i - 1] != '=')) &&
            (i + 1 == clean.size() || clean[i + 1] != '=')) {
            return IMPULSE_LANG_IMPK;
        }
    }

    return IMPULSE_LANG_CYPHER;
}

static ImpulseCompiledProgram compile_v11_unified(
    const char* script,
    impulse_language_t lang,
    const impulse_snapshot_t* snapshot,
    bool statement_seed_mode = false,
    std::vector<impulse::compiler::ParamMeta>* out_param_schema = nullptr,
    std::vector<impulse::compiler::OutputColumnMeta>* out_output_schema = nullptr,
    bool* out_is_v11_unified = nullptr)
{
    if (out_is_v11_unified) *out_is_v11_unified = false;
    bool use_v11_impscm = false;
    if (lang == IMPULSE_LANG_IMPLOG || lang == IMPULSE_LANG_IMPK) {
        if (!snapshot) {
            throw std::invalid_argument("ImpK/ImpLog v0.11 compilation requires non-NULL snapshot");
        }
        use_v11_impscm = true;
    } else if (lang == IMPULSE_LANG_IMPSCM) {
        // Route canonical v0.11 (query ...) through ImpScmCompiler; preserve legacy (impk-pipeline ...) for old callers
        std::string s(script ? script : "");
        size_t p = 0;
        while (p < s.size()) {
            while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) ++p;
            if (p < s.size() && (s[p] == ';' || s[p] == '#' || s[p] == '%' ||
                                 (s[p] == '/' && p + 1 < s.size() && s[p + 1] == '/'))) {
                while (p < s.size() && s[p] != '\n') ++p;
                continue;
            }
            break;
        }
        if (s.compare(p, 6, "(query") == 0 &&
            (p + 6 == s.size() || std::isspace(static_cast<unsigned char>(s[p + 6])) || s[p + 6] == '(')) {
            use_v11_impscm = true;
        }
    }
    if (use_v11_impscm) {
        std::string scm;
        if (lang == IMPULSE_LANG_IMPLOG) {
            scm = impulse::datalog::DatalogParser::lower_to_impscm(script, snapshot, statement_seed_mode);
        } else if (lang == IMPULSE_LANG_IMPK) {
            scm = impulse::impk::ImpKCompiler::lower_to_impscm(script, snapshot);
        } else {
            scm = script;
        }
        auto res = ImpScmCompiler::compile_with_flags(scm, snapshot, IMPULSE_OPT_DEFAULT);
        ImpulseCompiledProgram prog;
        prog.impb_bytes = std::move(res.impb_bytes);
        prog.code_words = std::move(res.code_words);
        prog.param_name_to_id = std::move(res.param_name_to_id);
        prog.required_domains = snapshot ? static_cast<uint16_t>(snapshot->domains.size()) : 0u;
        if (!res.param_schema.empty() && res.param_schema[0].domain_id != 0xFFFFu) {
            prog.start_domain_id = res.param_schema[0].domain_id;
        }
        if (out_param_schema) *out_param_schema = std::move(res.param_schema);
        if (out_output_schema) *out_output_schema = std::move(res.output_schema);
        if (out_is_v11_unified) *out_is_v11_unified = true;
        return prog;
    }
    auto ast = parse_script_to_ast(script, lang);
    return impulse::compiler::ImpulseBytecodeEmitter::emit(ast, snapshot, 0);
}

} // anonymous namespace

struct impulse_stmt {
    const impulse_snapshot_t* snapshot{nullptr};
    std::string query_text;
    impulse_language_t lang{IMPULSE_LANG_CYPHER};
    impulse::compiler::ImpulseCompiledProgram v11_program;
    std::vector<impulse::compiler::ParamMeta> v11_param_schema;
    std::vector<std::string> v11_param_alt_names;
    std::vector<impulse::compiler::OutputColumnMeta> v11_output_schema;
    bool is_v11_unified{false};
    bool exec_seed_fallback{false};
    impulse_vm_memory_plan_t v11_plan{};

    size_t words_per_bitset{0};
    size_t max_nodes{0};
    size_t scratch_bytes_needed{0};
    size_t return_bytes_needed{0};
    size_t total_buffer_needed{0};

    uint64_t bound_seed_node{0};
    bool has_seed_node{false};
    std::unordered_map<std::string, uint64_t> node_params;
    std::unordered_map<std::string, std::vector<uint64_t>> nodes_params;
    std::unordered_map<std::string, std::vector<uint64_t>> bitset_params;
    std::unordered_map<std::string, std::vector<uint8_t>> roaring_params;
    std::unordered_map<std::string, int64_t> int_params;
    std::unordered_map<std::string, uint64_t> uint_params;
    std::unordered_map<std::string, double> float_params;
    std::unordered_map<std::string, std::string> str_params;
    std::unordered_map<std::string, std::array<uint8_t, 16>> uuid_params;
    std::unordered_map<std::string, std::vector<float>> vector_params;

    std::vector<impulse_vm_param_binding_t> exec_bindings;
    std::vector<impulse_column_desc_t> columns;
    std::vector<size_t> column_row_counts;
    size_t row_count{0};
    size_t total_bytes_written{0};
};

extern "C" {

impulse_status_t impulse_compile_to_impas(
    const impulse_snapshot_t* snapshot,
    const char* script,
    impulse_language_t lang,
    char* out_impas_buffer,
    size_t out_capacity,
    size_t* out_bytes_written)
{
    if (!script || !out_impas_buffer || out_capacity == 0) {
        impulse_set_last_error("impulse_compile_to_impas: script, out_impas_buffer, and non-zero out_capacity are required");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        auto compiled = compile_v11_unified(script, lang, snapshot);
        std::string impas = impulse::compiler::ImpulseBytecodeEmitter::disassemble(compiled.code_words);
        if (impas.size() + 1 > out_capacity) {
            impulse_set_last_error("impulse_compile_to_impas: output buffer too small (required " +
                                   std::to_string(impas.size() + 1) + " bytes, provided " +
                                   std::to_string(out_capacity) + " bytes)");
            return IMPULSE_ERR_BUFFER_OVERFLOW;
        }
        std::memcpy(out_impas_buffer, impas.c_str(), impas.size() + 1);
        if (out_bytes_written) {
            *out_bytes_written = impas.size() + 1;
        }
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_prepare(
    const impulse_snapshot_t* snapshot,
    const char* query_text,
    impulse_stmt_t** out_stmt)
{
    if (!query_text || !out_stmt) {
        impulse_set_last_error("impulse_stmt_prepare: query_text and out_stmt must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        auto stmt = std::make_unique<impulse_stmt>();
        stmt->snapshot = snapshot;
        stmt->query_text = query_text;
        stmt->lang = detect_language(stmt->query_text);

        stmt->v11_program = compile_v11_unified(query_text, stmt->lang, snapshot, true,
                                                &stmt->v11_param_schema, &stmt->v11_output_schema, &stmt->is_v11_unified);
        if (stmt->v11_program.impb_bytes.empty()) {
            impulse_set_last_error("impulse_stmt_prepare: compiler emitted empty bytecode program");
            return IMPULSE_ERR_INVALID_ARGUMENT;
        }

        stmt->max_nodes = snapshot ? impulse_snapshot_max_node_count(snapshot) : 1024;
        if (stmt->max_nodes == 0) stmt->max_nodes = 1024;
        stmt->words_per_bitset = (stmt->max_nodes + 63) / 64;
        size_t min_ret_bytes = std::max<size_t>(
            stmt->words_per_bitset * sizeof(uint64_t),
            stmt->max_nodes * sizeof(uint64_t)
        );

        if (snapshot != nullptr) {
            impulse_vm_status_t prep_st = impulse_vm_prepare_snapshot(snapshot);
            if (prep_st != IMPULSE_VM_OK) {
                impulse_set_last_error(std::string("impulse_stmt_prepare: snapshot prepare failed: ") +
                                       impulse_vm_status_string(prep_st));
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }
        }
        impulse_vm_status_t plan_st = impulse_vm_plan_memory(
                stmt->v11_program.impb_bytes.data(),
                stmt->v11_program.impb_bytes.size(),
                snapshot,
                1,
                &stmt->v11_plan);
        if (plan_st != IMPULSE_VM_OK) {
            impulse_set_last_error(std::string("impulse_stmt_prepare: memory planning failed: ") +
                                   impulse_vm_status_string(plan_st));
            return IMPULSE_ERR_INVALID_ARGUMENT;
        }
        size_t planned_scratch = std::max<size_t>(stmt->v11_plan.guaranteed_scratch_bytes, 4096);
        stmt->scratch_bytes_needed = ((planned_scratch + 127) & ~127ULL) + 128;
        size_t planned_ret = std::max<size_t>(stmt->v11_plan.max_result_bytes, min_ret_bytes);
        stmt->return_bytes_needed = (planned_ret + 127) & ~127ULL;
        stmt->v11_param_alt_names.reserve(stmt->v11_param_schema.size());
        for (const auto& pm : stmt->v11_param_schema) {
            const std::string& pn = pm.name;
            stmt->v11_param_alt_names.push_back((!pn.empty() && pn[0] == '$') ? pn.substr(1) : ("$" + pn));
        }
        stmt->total_buffer_needed = stmt->scratch_bytes_needed + stmt->return_bytes_needed + 1024;
        stmt->exec_bindings.reserve(std::max<size_t>(16u, stmt->v11_param_schema.size()));
        stmt->columns.reserve(std::max<size_t>(8u, stmt->v11_output_schema.size()));
        stmt->column_row_counts.reserve(std::max<size_t>(8u, stmt->v11_output_schema.size()));

        *out_stmt = stmt.release();
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

size_t impulse_stmt_buffer_size(const impulse_stmt_t* stmt) {
    return stmt ? stmt->total_buffer_needed : 0;
}

void impulse_stmt_finalize(impulse_stmt_t* stmt) {
    delete stmt;
}

static void clear_param_binding(impulse_stmt_t* stmt, const char* param) {
    std::string pn(param);
    std::string alt = (!pn.empty() && pn[0] == '$') ? pn.substr(1) : ("$" + pn);
    auto erase_both = [&](auto& m) { m.erase(pn); m.erase(alt); };
    erase_both(stmt->node_params);
    erase_both(stmt->nodes_params);
    erase_both(stmt->bitset_params);
    erase_both(stmt->roaring_params);
    erase_both(stmt->int_params);
    erase_both(stmt->uint_params);
    erase_both(stmt->float_params);
    erase_both(stmt->str_params);
    erase_both(stmt->uuid_params);
    erase_both(stmt->vector_params);
}

impulse_status_t impulse_stmt_bind_node(impulse_stmt_t* stmt, const char* param, uint64_t node_id) {
    if (!stmt || !param) {
        impulse_set_last_error("impulse_stmt_bind_node: stmt and param must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->bound_seed_node = node_id;
        stmt->has_seed_node = true;
        stmt->node_params[param] = node_id;
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_nodes(impulse_stmt_t* stmt, const char* param, const uint64_t* node_ids, size_t count) {
    if (!stmt || !param || (!node_ids && count > 0)) {
        impulse_set_last_error("impulse_stmt_bind_nodes: invalid NULL argument");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->nodes_params[param] = std::vector<uint64_t>(node_ids, node_ids + count);
        if (count > 0 && !stmt->has_seed_node) {
            stmt->bound_seed_node = node_ids[0];
            stmt->has_seed_node = true;
        }
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_bitset(impulse_stmt_t* stmt, const char* param, const uint64_t* words, size_t word_count) {
    if (!stmt || !param || (!words && word_count > 0)) {
        impulse_set_last_error("impulse_stmt_bind_bitset: invalid NULL argument");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->bitset_params[param] = std::vector<uint64_t>(words, words + word_count);
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_roaring(impulse_stmt_t* stmt, const char* param, const uint8_t* bytes, size_t len) {
    if (!stmt || !param || (!bytes && len > 0)) {
        impulse_set_last_error("impulse_stmt_bind_roaring: invalid NULL argument");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->roaring_params[param] = std::vector<uint8_t>(bytes, bytes + len);
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_int(impulse_stmt_t* stmt, const char* param, int64_t val) {
    if (!stmt || !param) {
        impulse_set_last_error("impulse_stmt_bind_int: stmt and param must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->int_params[param] = val;
        if (!stmt->has_seed_node && val >= 0) {
            stmt->bound_seed_node = static_cast<uint64_t>(val);
            stmt->has_seed_node = true;
        }
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_uint(impulse_stmt_t* stmt, const char* param, uint64_t val) {
    if (!stmt || !param) {
        impulse_set_last_error("impulse_stmt_bind_uint: stmt and param must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->uint_params[param] = val;
        if (!stmt->has_seed_node) {
            stmt->bound_seed_node = val;
            stmt->has_seed_node = true;
        }
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_float(impulse_stmt_t* stmt, const char* param, double val) {
    if (!stmt || !param) {
        impulse_set_last_error("impulse_stmt_bind_float: stmt and param must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->float_params[param] = val;
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_str(impulse_stmt_t* stmt, const char* param, const char* str) {
    if (!stmt || !param || !str) {
        impulse_set_last_error("impulse_stmt_bind_str: stmt, param, and str must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->str_params[param] = str;
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_uuid(impulse_stmt_t* stmt, const char* param, const uint8_t uuid_bytes[16]) {
    if (!stmt || !param || !uuid_bytes) {
        impulse_set_last_error("impulse_stmt_bind_uuid: stmt, param, and uuid_bytes must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        std::array<uint8_t, 16> arr{};
        std::memcpy(arr.data(), uuid_bytes, 16);
        stmt->uuid_params[param] = arr;
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_bind_vector(impulse_stmt_t* stmt, const char* param, const float* data, size_t dim) {
    if (!stmt || !param || (!data && dim > 0)) {
        impulse_set_last_error("impulse_stmt_bind_vector: invalid NULL argument");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    try {
        clear_param_binding(stmt, param);
        stmt->vector_params[param] = std::vector<float>(data, data + dim);
        impulse_clear_last_error_fast();
        return IMPULSE_OK;
    } IMPULSE_C_ABI_CATCH_STATUS(IMPULSE_ERR_BUFFER_OVERFLOW, IMPULSE_ERR_INVALID_ARGUMENT)
}

impulse_status_t impulse_stmt_execute(impulse_stmt_t* stmt, void* buffer, size_t buffer_size) {
    if (stmt) {
        stmt->columns.clear();
        stmt->column_row_counts.clear();
        stmt->row_count = 0;
        stmt->total_bytes_written = 0;
    }
    if (!stmt || !buffer) {
        impulse_set_last_error("impulse_stmt_execute: stmt and buffer must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    if (!stmt->snapshot && stmt->v11_program.required_domains > 0u) {
        impulse_set_last_error("impulse_stmt_execute: statement requires a bound snapshot");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }
    if (buffer_size < stmt->total_buffer_needed) {
        impulse_set_last_error("impulse_stmt_execute: caller buffer too small (required " +
                               std::to_string(stmt->total_buffer_needed) + " bytes, provided " +
                               std::to_string(buffer_size) + " bytes)");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }

    uint8_t* raw_buf = static_cast<uint8_t*>(buffer);
    size_t scratch_size = stmt->scratch_bytes_needed;
    uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw_buf);
    uintptr_t aligned_addr = (raw_addr + 127u) & ~static_cast<uintptr_t>(127u);
    size_t pad = static_cast<size_t>(aligned_addr - raw_addr);
    if (pad >= scratch_size) {
        impulse_set_last_error("impulse_stmt_execute: alignment padding exhausted scratch buffer");
        return IMPULSE_ERR_BUFFER_OVERFLOW;
    }

    uintptr_t ret_raw = raw_addr + scratch_size;
    uintptr_t ret_aligned = (ret_raw + 63u) & ~static_cast<uintptr_t>(63u);
    uint8_t* return_area = reinterpret_cast<uint8_t*>(ret_aligned);
    uintptr_t buf_end = raw_addr + buffer_size;
    size_t avail_return_bytes = (buf_end > ret_aligned) ? static_cast<size_t>(buf_end - ret_aligned) : 0;

    impulse_vm_workspace_t* ws = nullptr;
    if (impulse_workspace_init(reinterpret_cast<void*>(aligned_addr), scratch_size - pad, &ws) != IMPULSE_VM_OK) {
        impulse_set_last_error("impulse_stmt_execute: failed to initialize VM workspace in scratch buffer");
        return IMPULSE_ERR_BUFFER_OVERFLOW;
    }

    auto& bindings = stmt->exec_bindings;
    bindings.clear();
    uint64_t single_seed = stmt->has_seed_node ? stmt->bound_seed_node : 0ULL;
    if (stmt->is_v11_unified) {
        // Unified v0.11 ImpScmCompiler binding: match declared params strictly by name -> exact param_id, kind, domain_id
        const bool single_param_exec_fallback =
            (stmt->exec_seed_fallback && stmt->v11_param_schema.size() == 1u && stmt->has_seed_node);
        for (size_t pi = 0; pi < stmt->v11_param_schema.size(); ++pi) {
            const auto& pm = stmt->v11_param_schema[pi];
            impulse_vm_param_binding_t pb{};
            pb.param_id = pm.param_id;
            pb.domain_id = (pm.domain_id != 0xFFFFu) ? pm.domain_id : 0u;
            const std::string& pn = pm.name;
            const std::string& alt = stmt->v11_param_alt_names[pi];
            auto has_key = [&](const auto& m) { return m.count(pn) > 0 || m.count(alt) > 0; };
            auto get_key = [&](const auto& m) -> const auto& { return m.count(pn) ? m.at(pn) : m.at(alt); };

            if (has_key(stmt->roaring_params)) {
                impulse_set_last_error("impulse_stmt_execute: roaring bitmap binding for '" + pn +
                                       "' is not supported by ImpulseVM v0.11; use impulse_stmt_bind_bitset or impulse_stmt_bind_nodes");
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }
            if (has_key(stmt->uuid_params)) {
                impulse_set_last_error("impulse_stmt_execute: UUID binding for '" + pn +
                                       "' is not supported by ImpulseVM v0.11; use impulse_stmt_bind_str or impulse_stmt_bind_node");
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }

            if (pm.type == "LANE_FRONTIER") {
                impulse_set_last_error("impulse_stmt_execute: LANE_FRONTIER parameter '" + pn +
                                       "' is not supported via impulse_stmt_bind_*; use impulse_vm_execute");
                return IMPULSE_ERR_INVALID_ARGUMENT;
            } else if (pm.type == "FRONTIER") {
                if (has_key(stmt->bitset_params)) {
                    const auto& w = get_key(stmt->bitset_params);
                    uint64_t dom_card = stmt->max_nodes;
                    impulse_domain_catalog_entry_t de{};
                    if (stmt->snapshot != nullptr) {
                        uint16_t dc = impulse_snapshot_domain_count(stmt->snapshot);
                        for (uint16_t di = 0; di < dc; ++di) {
                            if (impulse_snapshot_get_domain_entry(stmt->snapshot, di, &de, nullptr) == IMPULSE_OK &&
                                de.domain_id == pb.domain_id) {
                                dom_card = de.node_count;
                                break;
                            }
                        }
                    }
                    if (dom_card > UINT32_MAX) {
                        impulse_set_last_error("impulse_stmt_execute: domain cardinality exceeds UINT32_MAX");
                        return IMPULSE_ERR_BUFFER_OVERFLOW;
                    }
                    const size_t req_words = static_cast<size_t>((dom_card + 63ULL) / 64ULL);
                    if (w.size() < req_words) {
                        impulse_set_last_error("impulse_stmt_execute: bitset for parameter '" + pn + "' has " +
                                               std::to_string(w.size()) + " words, but domain " +
                                               std::to_string(pb.domain_id) + " requires at least " +
                                               std::to_string(req_words) + " words");
                        return IMPULSE_ERR_INVALID_ARGUMENT;
                    }
                    for (size_t wi = req_words; wi < w.size(); ++wi) {
                        if (w[wi] != 0ULL) {
                            impulse_set_last_error("impulse_stmt_execute: bitset for parameter '" + pn +
                                                   "' has out-of-range bits set beyond domain cardinality");
                            return IMPULSE_ERR_INVALID_ARGUMENT;
                        }
                    }
                    pb.kind = IMPULSE_VM_PARAM_FRONTIER_BITSET;
                    pb.data_ptr = w.data();
                    pb.count = static_cast<uint32_t>(dom_card);
                } else if (has_key(stmt->nodes_params)) {
                    const auto& v = get_key(stmt->nodes_params);
                    if (v.size() > UINT32_MAX) {
                        impulse_set_last_error("impulse_stmt_execute: node array exceeds UINT32_MAX");
                        return IMPULSE_ERR_BUFFER_OVERFLOW;
                    }
                    pb.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
                    pb.data_ptr = v.data();
                    pb.count = static_cast<uint32_t>(v.size());
                } else if (has_key(stmt->node_params)) {
                    pb.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
                    pb.data_ptr = &get_key(stmt->node_params);
                    pb.count = 1;
                } else if (single_param_exec_fallback) {
                    pb.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
                    pb.data_ptr = &single_seed;
                    pb.count = 1;
                } else {
                    impulse_set_last_error("impulse_stmt_execute: unbound frontier parameter '" + pn + "'");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
            } else if (pm.type == "ID" || pm.type == "U64") {
                pb.kind = IMPULSE_VM_PARAM_SCALAR_U64;
                if (has_key(stmt->node_params)) pb.scalar_bits = get_key(stmt->node_params);
                else if (has_key(stmt->uint_params)) pb.scalar_bits = get_key(stmt->uint_params);
                else if (has_key(stmt->int_params) && get_key(stmt->int_params) >= 0) {
                    pb.scalar_bits = static_cast<uint64_t>(get_key(stmt->int_params));
                } else if (single_param_exec_fallback) {
                    pb.scalar_bits = single_seed;
                } else {
                    impulse_set_last_error("impulse_stmt_execute: unbound ID/U64 parameter '" + pn + "'");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
            } else if (pm.type == "I64" || pm.type == "DECIMAL") {
                pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
                if (has_key(stmt->int_params)) {
                    pb.scalar_bits = static_cast<uint64_t>(get_key(stmt->int_params));
                } else if (has_key(stmt->uint_params)) {
                    const uint64_t uv = get_key(stmt->uint_params);
                    if (uv > static_cast<uint64_t>(INT64_MAX)) {
                        impulse_set_last_error("impulse_stmt_execute: uint64_t value exceeds INT64_MAX for I64/DECIMAL parameter '" + pn + "'");
                        return IMPULSE_ERR_INVALID_ARGUMENT;
                    }
                    pb.scalar_bits = uv;
                } else if (has_key(stmt->node_params)) {
                    const uint64_t uv = get_key(stmt->node_params);
                    if (uv > static_cast<uint64_t>(INT64_MAX)) {
                        impulse_set_last_error("impulse_stmt_execute: node_id value exceeds INT64_MAX for I64/DECIMAL parameter '" + pn + "'");
                        return IMPULSE_ERR_INVALID_ARGUMENT;
                    }
                    pb.scalar_bits = uv;
                } else {
                    impulse_set_last_error("impulse_stmt_execute: unbound I64/DECIMAL parameter '" + pn + "'");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
            } else if (pm.type == "F64") {
                if (!has_key(stmt->float_params)) {
                    impulse_set_last_error("impulse_stmt_execute: unbound F64 parameter '" + pn + "'");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
                pb.kind = IMPULSE_VM_PARAM_SCALAR_F64;
                double dv = get_key(stmt->float_params);
                uint64_t fbits = 0;
                std::memcpy(&fbits, &dv, sizeof(double));
                pb.scalar_bits = fbits;
            } else if (pm.type == "BOOL") {
                if (!has_key(stmt->int_params) && !has_key(stmt->uint_params)) {
                    impulse_set_last_error("impulse_stmt_execute: unbound BOOL parameter '" + pn + "'");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
                pb.kind = IMPULSE_VM_PARAM_SCALAR_BOOL;
                pb.scalar_bits = has_key(stmt->int_params) ? (get_key(stmt->int_params) != 0 ? 1ULL : 0ULL)
                                                           : (get_key(stmt->uint_params) != 0 ? 1ULL : 0ULL);
            } else if (pm.type == "STR") {
                if (!has_key(stmt->str_params)) {
                    impulse_set_last_error("impulse_stmt_execute: unbound STR parameter '" + pn + "'");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
                pb.kind = IMPULSE_VM_PARAM_SCALAR_STR;
                const auto& s = get_key(stmt->str_params);
                if (s.size() > UINT32_MAX) {
                    impulse_set_last_error("impulse_stmt_execute: string parameter exceeds UINT32_MAX");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                pb.data_ptr = s.c_str();
                pb.count = static_cast<uint32_t>(s.size());
            } else if (pm.type == "VEC<F32>" || pm.type == "VEC<F64>") {
                if (!has_key(stmt->vector_params)) {
                    impulse_set_last_error("impulse_stmt_execute: unbound float vector parameter '" + pn + "'");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
                const auto& fv = get_key(stmt->vector_params);
                if (fv.size() > UINT32_MAX) {
                    impulse_set_last_error("impulse_stmt_execute: vector parameter exceeds UINT32_MAX");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                pb.kind = IMPULSE_VM_PARAM_VEC_F32;
                pb.data_ptr = fv.data();
                pb.count = static_cast<uint32_t>(fv.size());
            } else if (pm.type == "VEC<U64>") {
                if (!has_key(stmt->nodes_params)) {
                    impulse_set_last_error("impulse_stmt_execute: unbound u64 vector parameter '" + pn + "'");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
                const auto& uv = get_key(stmt->nodes_params);
                if (uv.size() > UINT32_MAX) {
                    impulse_set_last_error("impulse_stmt_execute: vector parameter exceeds UINT32_MAX");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                pb.kind = IMPULSE_VM_PARAM_VEC_U64;
                pb.data_ptr = uv.data();
                pb.count = static_cast<uint32_t>(uv.size());
            } else if (pm.type == "VEC<I64>") {
                if (!has_key(stmt->nodes_params)) {
                    impulse_set_last_error("impulse_stmt_execute: unbound i64 vector parameter '" + pn +
                                           "' (or use impulse_vm_execute for typed i64 sidecar)");
                    return IMPULSE_ERR_INVALID_ARGUMENT;
                }
                const auto& iv = get_key(stmt->nodes_params);
                if (iv.size() > UINT32_MAX) {
                    impulse_set_last_error("impulse_stmt_execute: vector parameter exceeds UINT32_MAX");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                pb.kind = IMPULSE_VM_PARAM_VEC_I64;
                pb.data_ptr = iv.data();
                pb.count = static_cast<uint32_t>(iv.size());
            } else {
                impulse_set_last_error("impulse_stmt_execute: unsupported parameter type '" + pm.type + "'");
                return IMPULSE_ERR_INVALID_ARGUMENT;
            }
            bindings.push_back(pb);
        }
    } else {
        {
            impulse_vm_param_binding_t seed_b{};
            seed_b.param_id = 0;
            seed_b.kind = IMPULSE_VM_PARAM_FRONTIER_IDS;
            seed_b.domain_id = stmt->v11_program.start_domain_id;
            if (!stmt->nodes_params.empty()) {
                const auto& vec = stmt->nodes_params.begin()->second;
                if (vec.size() > UINT32_MAX) {
                    impulse_set_last_error("impulse_stmt_execute: seed node array exceeds UINT32_MAX");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                seed_b.count = static_cast<uint32_t>(vec.size());
                seed_b.data_ptr = vec.data();
            } else {
                seed_b.count = 1;
                seed_b.data_ptr = &single_seed;
            }
            bindings.push_back(seed_b);
        }
        uint32_t next_pid = 1;
        for (const auto& kv : stmt->int_params) {
            impulse_vm_param_binding_t pb{};
            pb.param_id = next_pid++;
            pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
            pb.scalar_bits = static_cast<uint64_t>(kv.second);
            bindings.push_back(pb);
        }
        for (const auto& kv : stmt->uint_params) {
            impulse_vm_param_binding_t pb{};
            pb.param_id = next_pid++;
            pb.kind = IMPULSE_VM_PARAM_SCALAR_U64;
            pb.scalar_bits = kv.second;
            bindings.push_back(pb);
        }
        for (const auto& kv : stmt->float_params) {
            impulse_vm_param_binding_t pb{};
            pb.param_id = next_pid++;
            pb.kind = IMPULSE_VM_PARAM_SCALAR_F64;
            uint64_t fbits = 0;
            std::memcpy(&fbits, &kv.second, sizeof(double));
            pb.scalar_bits = fbits;
            bindings.push_back(pb);
        }
        for (const auto& kv : stmt->str_params) {
            impulse_vm_param_binding_t pb{};
            pb.param_id = next_pid++;
            pb.kind = IMPULSE_VM_PARAM_SCALAR_STR;
            pb.data_ptr = kv.second.c_str();
            pb.count = static_cast<uint32_t>(kv.second.size());
            bindings.push_back(pb);
        }
    }

    impulse_vm_params_t v11_params{};
    v11_params.gas_limit = UINT64_MAX;
    v11_params.bindings = bindings.data();
    v11_params.binding_count = static_cast<uint32_t>(bindings.size());

    size_t out_res_bytes = 0;
    impulse_vm_status_t v11_rc = impulse::vm::execute_impb_internal(
        stmt->v11_program.impb_bytes.data(),
        stmt->v11_program.impb_bytes.size(),
        stmt->snapshot,
        &v11_params,
        ws,
        nullptr,
        0,
        &out_res_bytes,
        /*already_validated=*/true
    );
    if (v11_rc != IMPULSE_VM_OK) {
        if (g_last_error.empty()) {
            impulse_set_last_error(std::string("impulse_stmt_execute: VM execution failed: ") +
                                   impulse_vm_status_string(v11_rc));
        }
        switch (v11_rc) {
            case IMPULSE_VM_ERR_BUFFER_OVERFLOW: return IMPULSE_ERR_BUFFER_OVERFLOW;
            case IMPULSE_VM_ERR_OUT_OF_BOUNDS:
            case IMPULSE_VM_ERR_INVALID_OPERAND:
            case IMPULSE_VM_ERR_DOMAIN_MISMATCH:
            case IMPULSE_VM_ERR_TYPE_MISMATCH:
            case IMPULSE_VM_ERR_VALIDATION_FAILED:
            case IMPULSE_VM_ERR_NULL_SNAPSHOT: return IMPULSE_ERR_INVALID_ARGUMENT;
            default: return IMPULSE_ERR_IO_FAILURE;
        }
    }

    stmt->columns.clear();
    stmt->column_row_counts.clear();
    stmt->row_count = 0;
    stmt->total_bytes_written = 0;

    const uint32_t out_cnt = impulse_vm_get_output_count(ws);
    size_t cursor_off = 0;
    auto alloc_ret_slice = [&](size_t bytes, size_t align) -> uint8_t* {
        size_t aligned_off = (cursor_off + (align - 1u)) & ~(align - 1u);
        if (aligned_off > avail_return_bytes || bytes > avail_return_bytes - aligned_off) {
            return nullptr;
        }
        uint8_t* ptr = return_area + aligned_off;
        cursor_off = aligned_off + bytes;
        return ptr;
    };

    if (out_cnt > 0) {
        struct StmtRollback {
            impulse_stmt_t* s;
            bool committed;
            ~StmtRollback() {
                if (!committed) {
                    s->columns.clear();
                    s->column_row_counts.clear();
                    s->row_count = 0;
                    s->total_bytes_written = 0;
                }
            }
        } rollback{stmt, false};
        for (uint32_t ci = 0; ci < out_cnt; ++ci) {
            impulse_vm_output_view_t ov{};
            if (impulse_vm_get_output(ws, ci, &ov) != 1) continue;

            impulse_column_desc_t col{};
            const size_t schema_idx = static_cast<size_t>(ov.slot);
            if (schema_idx < stmt->v11_output_schema.size() && !stmt->v11_output_schema[schema_idx].name.empty()) {
                std::strncpy(col.name, stmt->v11_output_schema[schema_idx].name.c_str(), sizeof(col.name) - 1);
            } else {
                std::strncpy(col.name, "result", sizeof(col.name) - 1);
            }
            col.is_nullable = false;
            col.null_bitmap = nullptr;
            col.dimension = 1;

            size_t col_rows = 0;
            const bool is_bool_vec =
                (ov.elem_tag == 6 /* kVecTagBool3vl */ &&
                 schema_idx < stmt->v11_output_schema.size() &&
                 stmt->v11_output_schema[schema_idx].collect_kind == "vec");
            if (ov.elem_tag == 6 /* kVecTagBool3vl */) {
                if (is_bool_vec) {
                    size_t data_bytes = static_cast<size_t>(ov.length);
                    uint8_t* dst = alloc_ret_slice(data_bytes, sizeof(uint64_t));
                    if (!dst) {
                        impulse_set_last_error("impulse_stmt_execute: return buffer too small for bool vector output");
                        return IMPULSE_ERR_BUFFER_OVERFLOW;
                    }
                    for (uint32_t i = 0; i < ov.length; ++i) {
                        bool bit = ov.bool_data_bits &&
                                   ((ov.bool_data_bits[i >> 6] & (1ULL << (i & 63u))) != 0ULL);
                        dst[i] = bit ? 1u : 0u;
                    }
                    col.type_code = 0x0F;
                    col.element_size = 1;
                    col.data_ptr = dst;
                    col.byte_offset_in_buf = static_cast<size_t>(reinterpret_cast<uintptr_t>(dst) - raw_addr);
                    col_rows = ov.length;
                } else {
                    size_t n_words = (ov.length + 63u) / 64u;
                    if (n_words == 0) n_words = 1;
                    size_t data_bytes = n_words * sizeof(uint64_t);
                    uint8_t* dst = alloc_ret_slice(data_bytes, sizeof(uint64_t));
                    if (!dst) {
                        impulse_set_last_error("impulse_stmt_execute: return buffer too small for bitset output");
                        return IMPULSE_ERR_BUFFER_OVERFLOW;
                    }
                    if (ov.bool_data_bits) std::memcpy(dst, ov.bool_data_bits, data_bytes);
                    else std::memset(dst, 0, data_bytes);
                    col.type_code = 0x08;
                    col.element_size = sizeof(uint64_t);
                    col.data_ptr = dst;
                    col.byte_offset_in_buf = static_cast<size_t>(reinterpret_cast<uintptr_t>(dst) - raw_addr);
                    col_rows = n_words;
                }
            } else if (ov.elem_tag == 4 /* kVecTagF64 */) {
                size_t data_bytes = static_cast<size_t>(ov.length) * sizeof(double);
                uint8_t* dst = alloc_ret_slice(data_bytes, sizeof(double));
                if (!dst) {
                    impulse_set_last_error("impulse_stmt_execute: return buffer too small for f64 output");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                if (ov.f64_data && data_bytes > 0) std::memcpy(dst, ov.f64_data, data_bytes);
                else if (data_bytes > 0) std::memset(dst, 0, data_bytes);
                col.type_code = 0x0A;
                col.element_size = sizeof(double);
                col.data_ptr = dst;
                col.byte_offset_in_buf = static_cast<size_t>(reinterpret_cast<uintptr_t>(dst) - raw_addr);
                col_rows = ov.length;
            } else if (ov.elem_tag == 7 /* kVecTagStr */) {
                impulse_set_last_error("impulse_stmt_execute: string output columns are not supported by flat statement buffer");
                return IMPULSE_ERR_INVALID_ARGUMENT;
            } else if (ov.elem_tag == 8 /* kVecTagEmb */ || ov.elem_tag == 9 /* kVecTagLaneState */) {
                impulse_set_last_error("impulse_stmt_execute: embedding/lane-state vector columns are not supported by flat statement buffer");
                return IMPULSE_ERR_INVALID_ARGUMENT;
            } else if (ov.elem_tag == 1 /* kVecTagU64 */) {
                size_t data_bytes = static_cast<size_t>(ov.length) * sizeof(uint64_t);
                uint8_t* dst = alloc_ret_slice(data_bytes, sizeof(uint64_t));
                if (!dst) {
                    impulse_set_last_error("impulse_stmt_execute: return buffer too small for u64 output");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                if (ov.i64_data && data_bytes > 0) std::memcpy(dst, ov.i64_data, data_bytes);
                else if (data_bytes > 0) std::memset(dst, 0, data_bytes);
                col.type_code = 0x09;
                col.element_size = sizeof(uint64_t);
                col.data_ptr = dst;
                col.byte_offset_in_buf = static_cast<size_t>(reinterpret_cast<uintptr_t>(dst) - raw_addr);
                col_rows = ov.length;
            } else {
                size_t data_bytes = static_cast<size_t>(ov.length) * sizeof(int64_t);
                uint8_t* dst = alloc_ret_slice(data_bytes, sizeof(int64_t));
                if (!dst) {
                    impulse_set_last_error("impulse_stmt_execute: return buffer too small for i64 output");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                if (ov.i64_data && data_bytes > 0) std::memcpy(dst, ov.i64_data, data_bytes);
                else if (data_bytes > 0) std::memset(dst, 0, data_bytes);
                col.type_code = 0x04;
                col.element_size = sizeof(int64_t);
                col.data_ptr = dst;
                col.byte_offset_in_buf = static_cast<size_t>(reinterpret_cast<uintptr_t>(dst) - raw_addr);
                col_rows = ov.length;
            }

            // Preserve nullable validity bitmap when present (excluding frontier bitset word views)
            if (ov.valid_bits != nullptr && (ov.elem_tag != 6 || is_bool_vec) && ov.length > 0) {
                size_t vw = (static_cast<size_t>(ov.length) + 63u) / 64u;
                size_t vbytes = vw * sizeof(uint64_t);
                uint8_t* vdst = alloc_ret_slice(vbytes, sizeof(uint64_t));
                if (!vdst) {
                    impulse_set_last_error("impulse_stmt_execute: return buffer too small for validity bitmap");
                    return IMPULSE_ERR_BUFFER_OVERFLOW;
                }
                std::memcpy(vdst, ov.valid_bits, vbytes);
                col.is_nullable = true;
                col.null_bitmap = reinterpret_cast<const uint64_t*>(vdst);
            }

            if (ci == 0) stmt->row_count = col_rows;
            stmt->columns.push_back(col);
            stmt->column_row_counts.push_back(col_rows);
        }
        stmt->total_bytes_written = cursor_off;
        rollback.committed = true;
    } else {
        uint8_t* dst = alloc_ret_slice(sizeof(uint64_t), sizeof(uint64_t));
        if (!dst) {
            impulse_set_last_error("impulse_stmt_execute: return buffer too small");
            return IMPULSE_ERR_BUFFER_OVERFLOW;
        }
        std::memset(dst, 0, sizeof(uint64_t));
        impulse_column_desc_t col{};
        std::strncpy(col.name, "result", sizeof(col.name) - 1);
        col.type_code = 0x08;
        col.element_size = sizeof(uint64_t);
        col.dimension = 1;
        col.data_ptr = dst;
        col.byte_offset_in_buf = static_cast<size_t>(reinterpret_cast<uintptr_t>(dst) - raw_addr);
        stmt->columns.push_back(col);
        stmt->column_row_counts.push_back(1);
        stmt->row_count = 1;
        stmt->total_bytes_written = sizeof(uint64_t);
    }

    impulse_clear_last_error_fast();
    return IMPULSE_OK;
}

size_t impulse_stmt_row_count(const impulse_stmt_t* stmt) {
    return stmt ? stmt->row_count : 0;
}

uint32_t impulse_stmt_column_count(const impulse_stmt_t* stmt) {
    return stmt ? static_cast<uint32_t>(stmt->columns.size()) : 0;
}

const char* impulse_stmt_column_name(const impulse_stmt_t* stmt, uint32_t col_idx) {
    if (!stmt || col_idx >= stmt->columns.size()) return "";
    return stmt->columns[col_idx].name;
}

uint8_t impulse_stmt_column_type(const impulse_stmt_t* stmt, uint32_t col_idx) {
    if (!stmt || col_idx >= stmt->columns.size()) return 0;
    return stmt->columns[col_idx].type_code;
}

uint32_t impulse_stmt_column_dim(const impulse_stmt_t* stmt, uint32_t col_idx) {
    if (!stmt || col_idx >= stmt->columns.size()) return 1;
    return stmt->columns[col_idx].dimension;
}

const void* impulse_stmt_column_data(const impulse_stmt_t* stmt, uint32_t col_idx) {
    if (!stmt || col_idx >= stmt->columns.size()) return nullptr;
    return stmt->columns[col_idx].data_ptr;
}

bool impulse_stmt_column_is_null(const impulse_stmt_t* stmt, uint32_t col_idx, size_t row_idx) {
    if (!stmt || col_idx >= stmt->columns.size() || col_idx >= stmt->column_row_counts.size() ||
        row_idx >= stmt->column_row_counts[col_idx]) {
        return true;
    }
    const auto& col = stmt->columns[col_idx];
    if (!col.is_nullable || !col.null_bitmap) return false;
    return (col.null_bitmap[row_idx >> 6] & (1ULL << (row_idx & 63))) == 0;
}

impulse_status_t impulse_exec(
    const impulse_snapshot_t* snapshot,
    const char* query_text,
    uint64_t seed_node,
    impulse_execution_result_t* out_result)
{
    if (!snapshot || !query_text || !out_result) {
        impulse_set_last_error("impulse_exec: snapshot, query_text, and out_result must not be NULL");
        return IMPULSE_ERR_INVALID_ARGUMENT;
    }

    impulse_stmt_t* raw_stmt = nullptr;
    impulse_status_t rc = impulse_stmt_prepare(snapshot, query_text, &raw_stmt);
    if (rc != IMPULSE_OK) {
        return rc;
    }
    std::unique_ptr<impulse_stmt_t, decltype(&impulse_stmt_finalize)> stmt(raw_stmt, &impulse_stmt_finalize);

    stmt->exec_seed_fallback = true;
    rc = impulse_stmt_bind_node(stmt.get(), "$seed", seed_node);
    if (rc != IMPULSE_OK) {
        return rc;
    }

    static thread_local std::vector<uint8_t> tls_exec_buf;
    size_t buf_size = impulse_stmt_buffer_size(stmt.get());
    if (tls_exec_buf.size() < buf_size) {
        tls_exec_buf.resize(buf_size);
    }

    rc = impulse_stmt_execute(stmt.get(), tls_exec_buf.data(), tls_exec_buf.size());
    if (rc == IMPULSE_OK) {
        out_result->status = IMPULSE_VM_OK;
        out_result->row_count = impulse_stmt_row_count(stmt.get());
        out_result->column_count = impulse_stmt_column_count(stmt.get());
        out_result->total_bytes_written = stmt->total_bytes_written;
        out_result->data_ptr = impulse_stmt_column_data(stmt.get(), 0);
        if (out_result->row_count == 1 && out_result->data_ptr != nullptr &&
            stmt->columns[0].element_size == sizeof(uint64_t)) {
            uint64_t sv = 0;
            std::memcpy(&sv, out_result->data_ptr, sizeof(uint64_t));
            out_result->scalar_value = sv;
        } else {
            out_result->scalar_value = 0;
        }
    } else {
        out_result->data_ptr = nullptr;
        out_result->row_count = 0;
        out_result->column_count = 0;
        out_result->total_bytes_written = 0;
    }
    return rc;
}

} // extern "C"
