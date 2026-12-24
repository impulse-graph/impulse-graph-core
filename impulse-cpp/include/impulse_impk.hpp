/**
 * @file impulse_impk.hpp
 * @brief Canonical C++20 ImpK (.impk) Array & Vector DSL Compiler for Impulse Graph.
 *
 * Implements the GraphBLAS matrix mathematics, PageRank, connected components (Afforest),
 * and SIMD vector pipeline compiler translating .impk DSL scripts directly into
 * SIMD-vectorized impOps bytecode.
 */

#ifndef IMPULSE_IMPK_HPP
#define IMPULSE_IMPK_HPP

#include "impulse_compiler.hpp"
#include "impulse_vm.h"
#include <string>
#include <vector>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <cmath>
#include <algorithm>
#include <cctype>
#include <functional>

namespace impulse::impk {

enum class ImpKOpType {
    MatrixVectorMul,     // y = A * x (OP_MXV)
    VectorAdd,           // z = x + y (OP_EWISE_ADD)
    VectorMul,           // z = x .* y (OP_EWISE_MULT)
    DegreeNorm,          // d = degree(A) (OP_DEGREE_NORM)
    PageRankStep,        // pr = pagerank_step(A, p, damping)
    ConnectedComponents, // cc = afforest(A) / cc(A) (OP_GRAPH_KERNEL 0)
    KCore,               // k = kcore(A) (OP_GRAPH_KERNEL 1)
    KCoreFrontier,       // f = kcore_frontier(A, k) (OP_GRAPH_KERNEL 2)
    Triangles,           // t = triangles(A) (OP_GRAPH_KERNEL 3)
    TrianglesVec,        // tv = triangles_vec(A) (OP_GRAPH_KERNEL 4)
    BfsLevels,           // d = bfs_levels(A, seed [, max_depth]) (OP_GRAPH_KERNEL 5)
    BfsParent,           // p = bfs_parent(A, seed [, max_depth]) (OP_GRAPH_KERNEL 6)
    SsspDelta,           // dist = sssp_delta(A, seed [, "weight"]) (OP_GRAPH_KERNEL 7)
    PageRankPull,        // pr = pagerank_pull(A, damping [, iters]) (OP_GRAPH_KERNEL 8)
    Scc,                 // s = scc(A) (OP_GRAPH_KERNEL 9)
    TopoSort,            // o = topo_sort(A) (OP_GRAPH_KERNEL 10)
    Lpa,                 // c = lpa(A [, iters]) (OP_GRAPH_KERNEL 11)
    MsfBoruvka,          // w = msf_boruvka(A [, "weight"]) (OP_GRAPH_KERNEL 12)
    PprAcl,              // p = ppr_acl(A, seed, alpha [, eps_exp]) (OP_GRAPH_KERNEL 13)
    LinkPredCn,          // cn = link_pred_cn(A, src_node) (OP_GRAPH_KERNEL 14)
    LinkPredJaccard,     // j = link_pred_jaccard(A, src_node) (OP_GRAPH_KERNEL 15)
    TopK,                // top = topk(v, k)
    VectorAnnSearch,     // hits = ann_search(rel, q, k, ef_or_fused) (0xCA)
    VectorRerankDot,     // scores = rerank_dot(frontier, q, attr_id, metric) (0xCB)
    LaneInitSeeds,       // L = lane_seeds(s0, s1, ...) (0xC0)
    LaneInitGroups,      // L = lane_groups([u0, g0, ...], num_groups) (0xC1)
    LaneSetEdgeMask,     // L2 = lane_edge_mask(L, rel, ...) (0xC2)
    LaneSpmmCsr,         // Y = lane_spmm(A, L, flags) (0xC3)
    LaneSpmmCsc,         // Y = lane_spmm_csc(A, L, flags) (0xC4)
    LanePruneMask,       // L2 = lane_prune(L, mode, arg0, arg1) (0xC5)
    LaneFilterQuorum,    // bs = lane_quorum(L, min_k) (0xC6)
    LaneReduceAnd,       // mask = lane_reduce_and(L, mask) (0xC7)
    LaneReduceAttr,      // vals = lane_reduce_attr(L, attr_id, op) (0xC8)
    LaneSetCover,        // cover = lane_set_cover(L, req_mask) (0xC9)
};

struct ImpKStatement {
    std::string target_var;
    ImpKOpType op_type{ImpKOpType::MatrixVectorMul};
    std::string matrix_var;
    std::string vector_var1;
    std::string vector_var2;
    double scalar_param{0.0};
    uint32_t top_k{10};
    uint32_t int_param1{0};
    uint32_t int_param2{0};
    bool bool_param{false};
    std::vector<uint64_t> int_list{};
    std::vector<float> float_list{};

    ImpKStatement() = default;
    ImpKStatement(
        std::string target,
        ImpKOpType op,
        std::string mat,
        std::string v1,
        std::string v2,
        double sp = 0.0,
        uint32_t k = 10,
        uint32_t ip1 = 0,
        uint32_t ip2 = 0,
        bool bp = false,
        std::vector<uint64_t> il = {},
        std::vector<float> fl = {})
        : target_var(std::move(target)),
          op_type(op),
          matrix_var(std::move(mat)),
          vector_var1(std::move(v1)),
          vector_var2(std::move(v2)),
          scalar_param(sp),
          top_k(k),
          int_param1(ip1),
          int_param2(ip2),
          bool_param(bp),
          int_list(std::move(il)),
          float_list(std::move(fl)) {}
};


class ImpKCompiler {
    struct Token {
        enum Type { IDENT, PARAM, NUMBER, STRING, EQUALS, PLUS, STAR, LPAREN, RPAREN, LBRACKET, RBRACKET, COMMA, END } type;
        std::string text;
        double value = 0.0;
    };

    static std::string to_lower_copy(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    static uint8_t parse_metric_name(const std::string& name) {
        std::string low = to_lower_copy(name);
        if (low == "l2" || low == "neg_l2" || low == "euclid") return 1;
        if (low == "cosine" || low == "cos") return 2;
        if (low == "hamming" || low == "bq1") return 3;
        return 0;
    }

    static uint8_t parse_reduce_op_name(const std::string& name) {
        std::string low = to_lower_copy(name);
        if (low == "sum" || low == "add") return 0;
        if (low == "min") return 2;
        if (low == "max") return 3;
        if (low == "argmin") return 4;
        if (low == "argmax") return 5;
        return 0;
    }

    static std::vector<Token> tokenize(const std::string& script) {
        std::vector<Token> tokens;
        size_t i = 0;
        while (i < script.size()) {
            char c = script[i];
            if (std::isspace(static_cast<unsigned char>(c)) || c == ';') { i++; continue; }
            if (c == '#' || (c == '/' && i + 1 < script.size() && script[i + 1] == '/')) {
                while (i < script.size() && script[i] != '\n') i++;
                continue;
            }
            if (c == '"' || c == '\'') {
                char quote = c;
                i++;
                std::string str_lit;
                bool closed = false;
                while (i < script.size()) {
                    if (script[i] == '\\' && i + 1 < script.size()) {
                        char esc = script[++i];
                        if (esc == 'n') str_lit += '\n';
                        else if (esc == 'r') str_lit += '\r';
                        else if (esc == 't') str_lit += '\t';
                        else str_lit += esc;
                        i++;
                        continue;
                    }
                    if (script[i] == quote) {
                        i++;
                        closed = true;
                        break;
                    }
                    str_lit += script[i++];
                }
                if (!closed) {
                    throw std::runtime_error("PARSE_ERROR: unterminated string literal in ImpK");
                }
                tokens.push_back({Token::STRING, str_lit, 0.0});
            } else if (c == '0' && i + 1 < script.size() && (script[i + 1] == 'x' || script[i + 1] == 'X')) {
                std::string hex_str = "0x";
                i += 2;
                size_t hex_digits = 0;
                while (i < script.size() && std::isxdigit(static_cast<unsigned char>(script[i]))) {
                    hex_str += script[i++];
                    ++hex_digits;
                }
                if (hex_digits == 0) {
                    throw std::runtime_error("PARSE_ERROR: invalid hex literal '0x' in ImpK");
                }
                double val = 0.0;
                try {
                    val = static_cast<double>(std::stoull(hex_str, nullptr, 16));
                } catch (...) {
                    throw std::runtime_error("PARSE_ERROR: hex literal out of range '" + hex_str + "'");
                }
                tokens.push_back({Token::NUMBER, hex_str, val});
            } else if (c == '$') {
                std::string param = "$";
                i++;
                while (i < script.size() && (std::isalnum(static_cast<unsigned char>(script[i])) || script[i] == '_')) {
                    param += script[i++];
                }
                if (param.size() == 1) {
                    throw std::runtime_error("PARSE_ERROR: empty parameter name '$'");
                }
                tokens.push_back({Token::PARAM, param, 0.0});
            } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                std::string ident;
                while (i < script.size() && (std::isalnum(static_cast<unsigned char>(script[i])) || script[i] == '_' || script[i] == '.')) {
                    ident += script[i++];
                }
                tokens.push_back({Token::IDENT, ident, 0.0});
            } else if (std::isdigit(static_cast<unsigned char>(c)) ||
                       ((c == '-' || c == '.') && i + 1 < script.size() && std::isdigit(static_cast<unsigned char>(script[i + 1])))) {
                std::string num;
                if (c == '-') num += script[i++];
                bool seen_dot = false;
                while (i < script.size() && (std::isdigit(static_cast<unsigned char>(script[i])) || script[i] == '.')) {
                    if (script[i] == '.') {
                        if (seen_dot) throw std::runtime_error("PARSE_ERROR: malformed float literal in ImpK");
                        seen_dot = true;
                    }
                    num += script[i++];
                }
                if (i < script.size() && (script[i] == 'e' || script[i] == 'E')) {
                    num += script[i++];
                    if (i < script.size() && (script[i] == '+' || script[i] == '-')) num += script[i++];
                    size_t exp_digits = 0;
                    while (i < script.size() && std::isdigit(static_cast<unsigned char>(script[i]))) {
                        num += script[i++];
                        ++exp_digits;
                    }
                    if (exp_digits == 0) throw std::runtime_error("PARSE_ERROR: malformed exponent in '" + num + "'");
                }
                double dv = 0.0;
                try {
                    size_t parsed_len = 0;
                    dv = std::stod(num, &parsed_len);
                    if (parsed_len != num.size()) throw std::invalid_argument("trailing");
                } catch (...) {
                    throw std::runtime_error("PARSE_ERROR: invalid numeric literal '" + num + "'");
                }
                tokens.push_back({Token::NUMBER, num, dv});
            } else if (c == '=' || c == ':') { tokens.push_back({Token::EQUALS, "=", 0.0}); i++; }
            else if (c == '+') { tokens.push_back({Token::PLUS, "+", 0.0}); i++; }
            else if (c == '*' || c == '@') { tokens.push_back({Token::STAR, "*", 0.0}); i++; }
            else if (c == '(') { tokens.push_back({Token::LPAREN, "(", 0.0}); i++; }
            else if (c == ')') { tokens.push_back({Token::RPAREN, ")", 0.0}); i++; }
            else if (c == '[') { tokens.push_back({Token::LBRACKET, "[", 0.0}); i++; }
            else if (c == ']') { tokens.push_back({Token::RBRACKET, "]", 0.0}); i++; }
            else if (c == ',') { tokens.push_back({Token::COMMA, ",", 0.0}); i++; }
            else {
                throw std::runtime_error(std::string("PARSE_ERROR: unexpected character '") + c + "' in ImpK");
            }
        }
        tokens.push_back({Token::END, "", 0.0});
        return tokens;
    }

public:
    static std::vector<ImpKStatement> parse(const std::string& script) {
        std::vector<ImpKStatement> statements;
        auto tokens = tokenize(script);
        size_t pos = 0;

        auto peek_type = [&]() {
            return (pos < tokens.size()) ? tokens[pos].type : Token::END;
        };
        auto match = [&](Token::Type t) {
            if (pos < tokens.size() && tokens[pos].type == t) { pos++; return true; }
            return false;
        };
        auto expect = [&](Token::Type t) {
            if (pos < tokens.size() && tokens[pos].type == t) { pos++; return true; }
            throw std::runtime_error("ImpK parse error: unexpected token");
        };
        auto consume_ident_or_str = [&](const std::string& fallback) -> std::string {
            if (pos < tokens.size() && (tokens[pos].type == Token::IDENT || tokens[pos].type == Token::STRING)) {
                return tokens[pos++].text;
            }
            return fallback;
        };
        auto consume_ident_param_or_str = [&](const std::string& fallback) -> std::string {
            if (pos < tokens.size() && (tokens[pos].type == Token::IDENT || tokens[pos].type == Token::PARAM ||
                                        tokens[pos].type == Token::STRING)) {
                return tokens[pos++].text;
            }
            return fallback;
        };
        auto double_to_u32 = [](double v) -> uint32_t {
            if (!std::isfinite(v) || v < 0.0 || v > 4294967295.0) {
                throw std::runtime_error("ImpK parse error: integer out of uint32 range");
            }
            return static_cast<uint32_t>(v);
        };
        auto double_to_u64 = [](double v) -> uint64_t {
            if (!std::isfinite(v) || v < 0.0 || v >= 18446744073709551616.0) {
                throw std::runtime_error("ImpK parse error: integer out of uint64 range");
            }
            return static_cast<uint64_t>(v);
        };
        auto consume_number = [&](double fallback) -> double {
            if (pos < tokens.size() && tokens[pos].type == Token::NUMBER) {
                return tokens[pos++].value;
            }
            return fallback;
        };
        auto consume_u32 = [&](uint32_t fallback) -> uint32_t {
            return double_to_u32(consume_number(static_cast<double>(fallback)));
        };
        auto consume_bool_or_flags = [&]() -> bool {
            if (pos < tokens.size()) {
                if (tokens[pos].type == Token::IDENT) {
                    std::string low = to_lower_copy(tokens[pos++].text);
                    return (low == "true" || low == "fixpoint" || low == "fp");
                }
                if (tokens[pos].type == Token::NUMBER) {
                    double v = tokens[pos++].value;
                    return v != 0.0;
                }
            }
            return false;
        };
        auto consume_float_bracket_list = [&]() -> std::vector<float> {
            expect(Token::LBRACKET);
            std::vector<float> out;
            while (pos < tokens.size() && tokens[pos].type != Token::RBRACKET && tokens[pos].type != Token::END) {
                if (tokens[pos].type == Token::NUMBER) {
                    out.push_back(static_cast<float>(tokens[pos].value));
                }
                pos++;
                match(Token::COMMA);
            }
            expect(Token::RBRACKET);
            return out;
        };
        auto consume_u64_bracket_list = [&]() -> std::vector<uint64_t> {
            expect(Token::LBRACKET);
            std::vector<uint64_t> out;
            while (pos < tokens.size() && tokens[pos].type != Token::RBRACKET && tokens[pos].type != Token::END) {
                if (tokens[pos].type == Token::NUMBER) {
                    out.push_back(double_to_u64(tokens[pos].value));
                }
                pos++;
                match(Token::COMMA);
            }
            expect(Token::RBRACKET);
            return out;
        };
        auto consume_remaining_u64_args = [&]() -> std::vector<uint64_t> {
            std::vector<uint64_t> out;
            while (pos < tokens.size() && tokens[pos].type != Token::RPAREN && tokens[pos].type != Token::END) {
                if (tokens[pos].type == Token::NUMBER) {
                    out.push_back(double_to_u64(tokens[pos].value));
                }
                pos++;
                match(Token::COMMA);
            }
            return out;
        };

        while (pos < tokens.size() && tokens[pos].type != Token::END) {
            if (tokens[pos].type == Token::IDENT) {
                std::string target = tokens[pos].text;
                pos++;
                if (match(Token::EQUALS)) {
                    if (pos < tokens.size() && tokens[pos].type == Token::IDENT) {
                        std::string t1 = tokens[pos].text;
                        pos++;
                        if (match(Token::STAR)) {
                            if (pos < tokens.size() && tokens[pos].type == Token::IDENT) {
                                std::string t2 = tokens[pos].text; pos++;
                                ImpKStatement stmt{target, ImpKOpType::MatrixVectorMul, t1, t2, "", 0.0, 10};
                                statements.push_back(stmt);
                            }
                        } else if (match(Token::PLUS)) {
                            if (pos < tokens.size() && tokens[pos].type == Token::IDENT) {
                                std::string t2 = tokens[pos].text; pos++;
                                ImpKStatement stmt{target, ImpKOpType::VectorAdd, "", t1, t2, 0.0, 10};
                                statements.push_back(stmt);
                            }
                        } else if (match(Token::LPAREN)) {
                            std::string fn = to_lower_copy(t1);
                            if (fn == "pagerank") {
                                std::string mat = (pos < tokens.size()) ? tokens[pos].text : "edge"; if (pos < tokens.size()) pos++;
                                expect(Token::COMMA);
                                std::string vec = (pos < tokens.size()) ? tokens[pos].text : "x"; if (pos < tokens.size()) pos++;
                                expect(Token::COMMA);
                                double damp = (pos < tokens.size()) ? tokens[pos].value : 0.85; if (pos < tokens.size()) pos++;
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::PageRankStep, mat, vec, "", damp, 10};
                                statements.push_back(stmt);
                            } else if (fn == "afforest" || fn == "connected_components" || fn == "cc") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::ConnectedComponents, mat, "", "", 0.0, 10};
                                statements.push_back(stmt);
                            } else if (fn == "kcore" || fn == "k_core") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::KCore, mat, "", "", 0.0, 0);
                            } else if (fn == "kcore_frontier" || fn == "k_core_frontier") {
                                std::string mat = consume_ident_or_str("edge");
                                uint32_t k = 0;
                                if (match(Token::COMMA)) k = consume_u32(0);
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::KCoreFrontier, mat, "", "", 0.0, 0, k, 0);
                            } else if (fn == "triangles" || fn == "triangle_count") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::Triangles, mat, "", "", 0.0, 0);
                            } else if (fn == "triangles_vec" || fn == "triangle_count_vec") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::TrianglesVec, mat, "", "", 0.0, 0);
                            } else if (fn == "bfs_levels" || fn == "bfs" || fn == "bfs_parent") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::COMMA);
                                std::string seed_var;
                                std::vector<uint64_t> seed_ids;
                                if (peek_type() == Token::LBRACKET) {
                                    seed_ids = consume_u64_bracket_list();
                                } else if (peek_type() == Token::NUMBER) {
                                    seed_ids.push_back(double_to_u64(consume_number(0.0)));
                                } else {
                                    seed_var = consume_ident_param_or_str("");
                                }
                                uint32_t max_depth = 0;
                                if (match(Token::COMMA)) max_depth = consume_u32(0);
                                expect(Token::RPAREN);
                                ImpKOpType op = (fn == "bfs_parent") ? ImpKOpType::BfsParent : ImpKOpType::BfsLevels;
                                statements.emplace_back(target, op, mat, seed_var, "", 0.0, 0, max_depth, 0, false, seed_ids);
                            } else if (fn == "sssp_delta" || fn == "sssp") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::COMMA);
                                std::string seed_var;
                                std::vector<uint64_t> seed_ids;
                                if (peek_type() == Token::LBRACKET) {
                                    seed_ids = consume_u64_bracket_list();
                                } else if (peek_type() == Token::NUMBER) {
                                    seed_ids.push_back(double_to_u64(consume_number(0.0)));
                                } else {
                                    seed_var = consume_ident_param_or_str("");
                                }
                                std::string weight_attr;
                                if (match(Token::COMMA)) weight_attr = consume_ident_or_str("");
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::SsspDelta, mat, seed_var, weight_attr, 0.0, 0, 0, 0, false, seed_ids);
                            } else if (fn == "pagerank_pull") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::COMMA);
                                std::string damp_var;
                                double damp = 0.85;
                                if (peek_type() == Token::NUMBER) {
                                    damp = consume_number(0.85);
                                } else {
                                    damp_var = consume_ident_param_or_str("");
                                }
                                uint32_t iters = 20;
                                if (match(Token::COMMA)) iters = consume_u32(20);
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::PageRankPull, mat, damp_var, "", damp, 0, iters, 0);
                            } else if (fn == "scc" || fn == "scc_fb_color") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::Scc, mat, "", "", 0.0, 0);
                            } else if (fn == "topo_sort" || fn == "topological_sort") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::TopoSort, mat, "", "", 0.0, 0);
                            } else if (fn == "lpa" || fn == "label_propagation") {
                                std::string mat = consume_ident_or_str("edge");
                                uint32_t iters = 10;
                                if (match(Token::COMMA)) iters = consume_u32(10);
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::Lpa, mat, "", "", 0.0, 0, iters, 0);
                            } else if (fn == "msf_boruvka" || fn == "msf" || fn == "mst") {
                                std::string mat = consume_ident_or_str("edge");
                                std::string weight_attr;
                                if (match(Token::COMMA)) weight_attr = consume_ident_or_str("");
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::MsfBoruvka, mat, "", weight_attr, 0.0, 0);
                            } else if (fn == "ppr_acl" || fn == "ppr") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::COMMA);
                                std::string seed_var;
                                std::vector<uint64_t> seed_ids;
                                if (peek_type() == Token::LBRACKET) {
                                    seed_ids = consume_u64_bracket_list();
                                } else if (peek_type() == Token::NUMBER) {
                                    seed_ids.push_back(double_to_u64(consume_number(0.0)));
                                } else {
                                    seed_var = consume_ident_param_or_str("");
                                }
                                expect(Token::COMMA);
                                std::string alpha_var;
                                double alpha = 0.15;
                                if (peek_type() == Token::NUMBER) {
                                    alpha = consume_number(0.15);
                                } else {
                                    alpha_var = consume_ident_param_or_str("");
                                }
                                uint32_t eps_exp = 4;
                                if (match(Token::COMMA)) eps_exp = consume_u32(4);
                                expect(Token::RPAREN);
                                statements.emplace_back(target, ImpKOpType::PprAcl, mat, seed_var, alpha_var, alpha, 0, eps_exp, 0, false, seed_ids);
                            } else if (fn == "link_pred_cn" || fn == "common_neighbors" ||
                                       fn == "link_pred_jaccard" || fn == "jaccard") {
                                std::string mat = consume_ident_or_str("edge");
                                expect(Token::COMMA);
                                std::string src_var;
                                std::vector<uint64_t> src_id;
                                if (peek_type() == Token::NUMBER) {
                                    src_id.push_back(double_to_u64(consume_number(0.0)));
                                } else {
                                    src_var = consume_ident_param_or_str("");
                                }
                                expect(Token::RPAREN);
                                ImpKOpType op = (fn == "link_pred_jaccard" || fn == "jaccard")
                                                    ? ImpKOpType::LinkPredJaccard
                                                    : ImpKOpType::LinkPredCn;
                                statements.emplace_back(target, op, mat, src_var, "", 0.0, 0, 0, 0, false, src_id);
                            } else if (fn == "degree") {
                                std::string mat = (pos < tokens.size()) ? tokens[pos].text : "edge"; if (pos < tokens.size()) pos++;
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::DegreeNorm, mat, "", "", 0.0, 10};
                                statements.push_back(stmt);
                            } else if (fn == "ewise_mul" || fn == "vmul") {
                                std::string v1 = consume_ident_or_str("x");
                                expect(Token::COMMA);
                                std::string v2 = consume_ident_or_str("y");
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::VectorMul, "", v1, v2, 0.0, 10};
                                statements.push_back(stmt);
                            } else if (fn == "topk") {
                                std::string vec = (pos < tokens.size()) ? tokens[pos].text : "v"; if (pos < tokens.size()) pos++;
                                expect(Token::COMMA);
                                uint32_t k = consume_u32(10);
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::TopK, "", vec, "", 0.0, k};
                                statements.push_back(stmt);
                            } else if (fn == "ann_search" || fn == "vector_ann_search") {
                                std::vector<float> q_vec;
                                std::string rel_or_q;
                                std::string q_var;
                                uint32_t q_reg = 2;
                                if (peek_type() == Token::LBRACKET) {
                                    q_vec = consume_float_bracket_list();
                                } else if (peek_type() == Token::NUMBER) {
                                    q_reg = consume_u32(2);
                                } else {
                                    rel_or_q = consume_ident_or_str("q");
                                }
                                expect(Token::COMMA);
                                uint32_t k = 10;
                                uint32_t attr_id = 0;
                                bool fused = false;
                                if (peek_type() == Token::LBRACKET) {
                                    q_vec = consume_float_bracket_list();
                                    expect(Token::COMMA);
                                    k = consume_u32(10);
                                } else if (peek_type() == Token::IDENT || peek_type() == Token::STRING) {
                                    q_var = consume_ident_or_str("q");
                                    expect(Token::COMMA);
                                    k = consume_u32(10);
                                } else {
                                    k = consume_u32(10);
                                    q_var = rel_or_q;
                                }
                                if (match(Token::COMMA)) {
                                    if (peek_type() == Token::IDENT) {
                                        fused = consume_bool_or_flags();
                                    } else {
                                        uint32_t val = consume_u32(0);
                                        if (!q_var.empty() && q_var != rel_or_q) {
                                            // 4-arg form ann_search(rel, query_vec, k, ef_or_fused)
                                            if (val == 1) fused = true;
                                            else attr_id = 0;
                                        } else {
                                            attr_id = val;
                                        }
                                    }
                                }
                                if (match(Token::COMMA)) {
                                    fused = consume_bool_or_flags();
                                }
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::VectorAnnSearch, rel_or_q, q_var, "", 0.0, k, attr_id, q_reg, fused, {}, q_vec};
                                statements.push_back(stmt);
                            } else if (fn == "rerank_dot" || fn == "vector_rerank_dot" || fn == "rerank") {
                                std::string frontier_var = consume_ident_or_str("cands");
                                expect(Token::COMMA);
                                std::vector<float> q_vec;
                                std::string q_var;
                                uint32_t q_reg = 2;
                                if (peek_type() == Token::LBRACKET) {
                                    q_vec = consume_float_bracket_list();
                                } else if (peek_type() == Token::NUMBER) {
                                    q_reg = consume_u32(2);
                                } else {
                                    q_var = consume_ident_or_str("q");
                                }
                                uint32_t attr_id = 0;
                                uint32_t metric = 0;
                                if (match(Token::COMMA)) {
                                    if (peek_type() == Token::IDENT || peek_type() == Token::STRING) {
                                        metric = parse_metric_name(consume_ident_or_str("dot"));
                                    } else {
                                        attr_id = consume_u32(0);
                                    }
                                }
                                if (match(Token::COMMA)) {
                                    if (peek_type() == Token::IDENT || peek_type() == Token::STRING) {
                                        metric = parse_metric_name(consume_ident_or_str("dot"));
                                    } else {
                                        metric = consume_u32(0);
                                    }
                                }
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::VectorRerankDot, "", frontier_var, q_var, 0.0, q_reg, attr_id, metric, false, {}, q_vec};
                                statements.push_back(stmt);
                            } else if (fn == "lane_seeds" || fn == "lane_init_seeds") {
                                std::vector<uint64_t> seeds;
                                if (peek_type() == Token::LBRACKET) {
                                    seeds = consume_u64_bracket_list();
                                } else {
                                    seeds = consume_remaining_u64_args();
                                }
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::LaneInitSeeds, "", "", "", 0.0, static_cast<uint32_t>(seeds.size()), 0, 0, false, seeds, {}};
                                statements.push_back(stmt);
                            } else if (fn == "lane_groups" || fn == "lane_init_groups") {
                                std::vector<uint64_t> pairs;
                                uint32_t num_groups = 1;
                                if (peek_type() == Token::LBRACKET) {
                                    pairs = consume_u64_bracket_list();
                                    if (match(Token::COMMA)) {
                                        num_groups = consume_u32(1);
                                    }
                                } else {
                                    uint32_t preg = consume_u32(0);
                                    if (match(Token::COMMA)) {
                                        num_groups = consume_u32(1);
                                    }
                                    pairs.push_back(preg);
                                }
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::LaneInitGroups, "", "", "", 0.0, 0, num_groups, 0, false, pairs, {}};
                                statements.push_back(stmt);
                            } else if (fn == "lane_edge_mask" || fn == "lane_set_edge_mask") {
                                std::string arg0 = consume_ident_or_str("edge");
                                std::string rel = arg0;
                                std::vector<uint64_t> pairs;
                                if (match(Token::COMMA)) {
                                    if (peek_type() == Token::LBRACKET) {
                                        pairs = consume_u64_bracket_list();
                                    } else if (peek_type() == Token::IDENT || peek_type() == Token::STRING) {
                                        rel = consume_ident_or_str("edge");
                                        if (match(Token::COMMA)) {
                                            if (peek_type() == Token::LBRACKET) pairs = consume_u64_bracket_list();
                                            else pairs = consume_remaining_u64_args();
                                        }
                                    } else {
                                        pairs = consume_remaining_u64_args();
                                    }
                                }
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::LaneSetEdgeMask, rel, arg0, "", 0.0, 0, 0, 0, false, pairs, {}};
                                statements.push_back(stmt);
                            } else if (fn == "lane_spmm" || fn == "lane_walk_csr" || fn == "lane_spmm_csc" || fn == "lane_walk_csc") {
                                bool is_csc = (fn == "lane_spmm_csc" || fn == "lane_walk_csc");
                                std::string rel = consume_ident_or_str("edge");
                                std::string l_var;
                                bool fp = false;
                                if (match(Token::COMMA)) {
                                    if (peek_type() == Token::IDENT || peek_type() == Token::STRING) {
                                        std::string tok = consume_ident_or_str("");
                                        std::string low = to_lower_copy(tok);
                                        if (low == "true" || low == "fixpoint" || low == "fp") {
                                            fp = true;
                                        } else {
                                            l_var = tok;
                                        }
                                    } else {
                                        fp = consume_bool_or_flags();
                                    }
                                }
                                if (match(Token::COMMA)) {
                                    fp = consume_bool_or_flags();
                                }
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, is_csc ? ImpKOpType::LaneSpmmCsc : ImpKOpType::LaneSpmmCsr, rel, l_var, "", 0.0, 0, 0, 0, fp, {}, {}};
                                statements.push_back(stmt);
                            } else if (fn == "lane_prune" || fn == "lane_prune_mask") {
                                std::string l_var = consume_ident_or_str("L");
                                expect(Token::COMMA);
                                uint32_t mode = consume_u32(0);
                                uint32_t arg0 = 0;
                                uint32_t arg1 = 0;
                                if (match(Token::COMMA)) arg0 = consume_u32(0);
                                if (match(Token::COMMA)) arg1 = consume_u32(0);
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::LanePruneMask, "", l_var, "", 0.0, arg1, mode, arg0, false, {}, {}};
                                statements.push_back(stmt);
                            } else if (fn == "lane_quorum" || fn == "lane_filter_quorum") {
                                std::string l_var = consume_ident_or_str("L");
                                expect(Token::COMMA);
                                uint32_t min_k = consume_u32(1);
                                uint32_t mask_reg = 0xFF;
                                if (match(Token::COMMA)) mask_reg = consume_u32(0xFF);
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::LaneFilterQuorum, "", l_var, "", 0.0, min_k, mask_reg, 0, false, {}, {}};
                                statements.push_back(stmt);
                            } else if (fn == "lane_reduce_and") {
                                std::string l_var = consume_ident_or_str("L");
                                uint32_t mask = 0;
                                if (match(Token::COMMA)) mask = consume_u32(0);
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::LaneReduceAnd, "", l_var, "", 0.0, 0, mask, 0, false, {}, {}};
                                statements.push_back(stmt);
                            } else if (fn == "lane_reduce_attr") {
                                std::string l_var = consume_ident_or_str("L");
                                expect(Token::COMMA);
                                uint32_t attr_id = consume_u32(0);
                                uint32_t red_op = 0;
                                if (match(Token::COMMA)) {
                                    if (peek_type() == Token::IDENT || peek_type() == Token::STRING) {
                                        red_op = parse_reduce_op_name(consume_ident_or_str("sum"));
                                    } else {
                                        red_op = consume_u32(0);
                                    }
                                }
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::LaneReduceAttr, "", l_var, "", 0.0, 0, attr_id, red_op, false, {}, {}};
                                statements.push_back(stmt);
                            } else if (fn == "lane_set_cover") {
                                std::string l_var = consume_ident_or_str("L");
                                uint32_t mask_reg = 0xFF;
                                uint32_t mode = 0;
                                if (match(Token::COMMA)) mask_reg = consume_u32(0xFF);
                                if (match(Token::COMMA)) mode = consume_u32(0);
                                expect(Token::RPAREN);
                                ImpKStatement stmt{target, ImpKOpType::LaneSetCover, "", l_var, "", 0.0, 0, mask_reg, mode, false, {}, {}};
                                statements.push_back(stmt);
                            } else {
                                while (pos < tokens.size() && tokens[pos].type != Token::RPAREN && tokens[pos].type != Token::END) {
                                    pos++;
                                }
                                match(Token::RPAREN);
                            }
                        } else {
                            // Just an assignment or unary
                        }
                    } else if (pos < tokens.size() && tokens[pos].type == Token::NUMBER) {
                        pos++;
                    }
                }
            } else {
                pos++;
            }
        }
        IMPULSE_AUDIT_ASSERT(!tokens.empty());
        return statements;
    }

    static std::string to_impscheme(const std::vector<ImpKStatement>& stmts) {
        if (stmts.empty()) {
            return "(impk-pipeline (csr-walk \"edge\") (collect-bitset))";
        }
        std::ostringstream oss;
        oss << "(impk-pipeline";
        for (const auto& s : stmts) {
            IMPULSE_ASSERT(!s.target_var.empty() || s.op_type == ImpKOpType::ConnectedComponents);
            switch (s.op_type) {
                case ImpKOpType::MatrixVectorMul:
                    oss << " (mxv " << s.matrix_var << " " << s.vector_var1 << ")";
                    break;
                case ImpKOpType::VectorAdd:
                    oss << " (ewise-add " << s.vector_var1 << " " << s.vector_var2 << ")";
                    break;
                case ImpKOpType::VectorMul:
                    oss << " (ewise-mul " << s.vector_var1 << " " << s.vector_var2 << ")";
                    break;
                case ImpKOpType::DegreeNorm:
                    oss << " (degree-norm " << s.matrix_var << ")";
                    break;
                case ImpKOpType::PageRankStep:
                    oss << " (pagerank-step " << s.scalar_param << ")";
                    break;
                case ImpKOpType::ConnectedComponents:
                    oss << " (cc-afforest)";
                    break;
                case ImpKOpType::KCore:
                    oss << " (graph-kernel :kcore \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::KCoreFrontier:
                    oss << " (graph-kernel :kcore-frontier \"" << s.matrix_var << "\" " << s.int_param1 << ")";
                    break;
                case ImpKOpType::Triangles:
                    oss << " (graph-kernel :triangles \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::TrianglesVec:
                    oss << " (graph-kernel :triangles-vec \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::BfsLevels:
                    oss << " (graph-kernel :bfs-levels \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::BfsParent:
                    oss << " (graph-kernel :bfs-parent \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::SsspDelta:
                    oss << " (graph-kernel :sssp-delta \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::PageRankPull:
                    oss << " (graph-kernel :pagerank-pull \"" << s.matrix_var << "\" " << s.scalar_param << " " << s.int_param1 << ")";
                    break;
                case ImpKOpType::Scc:
                    oss << " (graph-kernel :scc \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::TopoSort:
                    oss << " (graph-kernel :topo-sort \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::Lpa:
                    oss << " (graph-kernel :lpa \"" << s.matrix_var << "\" " << s.int_param1 << ")";
                    break;
                case ImpKOpType::MsfBoruvka:
                    oss << " (graph-kernel :msf-boruvka \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::PprAcl:
                    oss << " (graph-kernel :ppr-acl \"" << s.matrix_var << "\" " << s.scalar_param << " " << s.int_param1 << ")";
                    break;
                case ImpKOpType::LinkPredCn:
                    oss << " (graph-kernel :link-pred-cn \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::LinkPredJaccard:
                    oss << " (graph-kernel :link-pred-jaccard \"" << s.matrix_var << "\")";
                    break;
                case ImpKOpType::TopK:
                    oss << " (topk " << s.vector_var1 << " " << s.top_k << ")";
                    break;
                case ImpKOpType::VectorAnnSearch:
                    oss << " (vector-ann-search " << s.int_param2 << " " << s.top_k << " "
                        << s.int_param1 << " " << (s.bool_param ? 1 : 0) << ")";
                    break;
                case ImpKOpType::VectorRerankDot:
                    oss << " (vector-rerank-dot " << s.top_k << " " << s.int_param1 << " " << s.int_param2 << ")";
                    break;
                case ImpKOpType::LaneInitSeeds:
                    oss << " (lane-init-seeds 0 0)";
                    break;
                case ImpKOpType::LaneInitGroups:
                    oss << " (lane-init-groups 0 " << std::max<uint32_t>(1, s.int_param1) << ")";
                    break;
                case ImpKOpType::LaneSetEdgeMask:
                    oss << " (lane-set-edge-mask 0 " << (s.matrix_var.empty() ? "edge" : s.matrix_var) << ")";
                    break;
                case ImpKOpType::LaneSpmmCsr:
                    oss << " (lane-walk-csr " << (s.matrix_var.empty() ? "edge" : s.matrix_var)
                        << (s.bool_param ? " 1" : "") << ")";
                    break;
                case ImpKOpType::LaneSpmmCsc:
                    oss << " (lane-walk-csc " << (s.matrix_var.empty() ? "edge" : s.matrix_var)
                        << (s.bool_param ? " 1" : "") << ")";
                    break;
                case ImpKOpType::LanePruneMask:
                    oss << " (lane-prune-mask " << s.int_param1 << " " << s.int_param2 << " " << s.top_k << ")";
                    break;
                case ImpKOpType::LaneFilterQuorum:
                    oss << " (lane-filter-quorum " << s.top_k << " " << s.int_param1 << ")";
                    break;
                case ImpKOpType::LaneReduceAnd:
                    oss << " (lane-reduce-and)";
                    break;
                case ImpKOpType::LaneReduceAttr:
                    oss << " (lane-reduce-attr " << s.int_param1 << " " << s.int_param2 << ")";
                    break;
                case ImpKOpType::LaneSetCover:
                    oss << " (lane-set-cover " << s.int_param1 << " " << s.int_param2 << ")";
                    break;
            }
        }
        oss << " (collect-bitset))";
        return oss.str();
    }

    static std::shared_ptr<impulse::compiler::ScmProgram> lower_to_program(const std::vector<ImpKStatement>& stmts) {
        using namespace impulse::compiler;
        std::vector<AstPtr> steps;
        for (const auto& s : stmts) {
            switch (s.op_type) {
                case ImpKOpType::MatrixVectorMul:
                case ImpKOpType::DegreeNorm:
                case ImpKOpType::PageRankStep:
                case ImpKOpType::ConnectedComponents:
                case ImpKOpType::KCore:
                case ImpKOpType::KCoreFrontier:
                case ImpKOpType::Triangles:
                case ImpKOpType::TrianglesVec:
                case ImpKOpType::BfsLevels:
                case ImpKOpType::BfsParent:
                case ImpKOpType::SsspDelta:
                case ImpKOpType::PageRankPull:
                case ImpKOpType::Scc:
                case ImpKOpType::TopoSort:
                case ImpKOpType::Lpa:
                case ImpKOpType::MsfBoruvka:
                case ImpKOpType::PprAcl:
                case ImpKOpType::LinkPredCn:
                case ImpKOpType::LinkPredJaccard:
                    steps.push_back(ScmWalk::forward(s.matrix_var.empty() ? "edge" : s.matrix_var));
                    break;
                case ImpKOpType::VectorAdd:
                case ImpKOpType::VectorMul:
                    steps.push_back(ScmWalk::forward("edge"));
                    break;
                case ImpKOpType::TopK:
                    steps.push_back(std::make_shared<ScmReduce>(ScmReduce::Op::ARGMAX));
                    break;
                case ImpKOpType::VectorAnnSearch:
                    steps.push_back(std::make_shared<ScmVectorAnnSearch>(
                        static_cast<uint16_t>(s.int_param2),
                        static_cast<uint16_t>(s.top_k),
                        static_cast<uint16_t>(s.int_param1),
                        s.bool_param));
                    break;
                case ImpKOpType::VectorRerankDot:
                    steps.push_back(std::make_shared<ScmVectorRerankDot>(
                        static_cast<uint16_t>(s.top_k),
                        static_cast<uint16_t>(s.int_param1),
                        static_cast<uint8_t>(s.int_param2)));
                    break;
                case ImpKOpType::LaneInitSeeds:
                    steps.push_back(ScmLaneInitSeeds::from_inline_seeds(s.int_list, 0, 0));
                    break;
                case ImpKOpType::LaneInitGroups:
                    steps.push_back(ScmLaneInitGroups::from_inline_pairs(
                        s.int_list, static_cast<uint16_t>(std::max<uint32_t>(1, s.int_param1)), 0));
                    break;
                case ImpKOpType::LaneSetEdgeMask:
                    steps.push_back(std::make_shared<ScmLaneSetEdgeMask>(
                        0, s.matrix_var.empty() ? "edge" : s.matrix_var));
                    break;
                case ImpKOpType::LaneSpmmCsr:
                    steps.push_back(ScmLaneWalk::forward(
                        s.matrix_var.empty() ? "edge" : s.matrix_var, s.bool_param, s.bool_param ? 0x04 : 0x00));
                    break;
                case ImpKOpType::LaneSpmmCsc:
                    steps.push_back(ScmLaneWalk::reverse(
                        s.matrix_var.empty() ? "edge" : s.matrix_var, s.bool_param, s.bool_param ? 0x04 : 0x00));
                    break;
                case ImpKOpType::LanePruneMask:
                    steps.push_back(std::make_shared<ScmLanePruneMask>(
                        static_cast<uint8_t>(s.int_param1),
                        static_cast<uint16_t>(s.int_param2),
                        static_cast<uint16_t>(s.top_k)));
                    break;
                case ImpKOpType::LaneFilterQuorum:
                    steps.push_back(std::make_shared<ScmLaneFilterQuorum>(
                        static_cast<uint16_t>(s.top_k),
                        static_cast<uint16_t>(s.int_param1)));
                    break;
                case ImpKOpType::LaneReduceAnd:
                    steps.push_back(std::make_shared<ScmLaneReduceAnd>());
                    break;
                case ImpKOpType::LaneReduceAttr:
                    steps.push_back(std::make_shared<ScmLaneReduceAttr>(
                        static_cast<uint16_t>(s.int_param1),
                        static_cast<uint8_t>(s.int_param2)));
                    break;
                case ImpKOpType::LaneSetCover:
                    steps.push_back(std::make_shared<ScmLaneSetCover>(
                        static_cast<uint16_t>(s.int_param1),
                        static_cast<uint8_t>(s.int_param2)));
                    break;
            }
        }
        if (steps.empty()) {
            steps.push_back(ScmWalk::forward("edge"));
        }
        steps.push_back(ScmCollect::bitset());
        return std::make_shared<ScmProgram>(std::move(steps));
    }

    static std::shared_ptr<impulse::compiler::ScmProgram> compile(const std::string& script) {
        return lower_to_program(parse(script));
    }

    /**
     * Lowers an ImpK v1 script into canonical ImpScheme v0.11 SSA IR
     * suitable for ImpScmCompiler::compile(), supporting param/collect,
     * spmv, vec_fill, repeat, fixpoint, implog/impscm cross-DSL splicing,
     * all 16 OP_GRAPH_KERNEL subops (0..15), degree, and topk with Java
     * ImpKCompiler parity.
     */
    static std::string lower_to_impscm(const std::string& script, const impulse_snapshot_t* snapshot) {
        enum class ValKind { SCALAR, VEC, FRONTIER, LANE_FRONTIER, AUTO };
        auto trim_str = [](const std::string& s) -> std::string {
            size_t b = 0, e = s.size();
            while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
            while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
            return s.substr(b, e - b);
        };
        auto is_valid_ident = [](const std::string& s) -> bool {
            if (s.empty()) return false;
            unsigned char c0 = static_cast<unsigned char>(s[0]);
            if (!(std::isalpha(c0) || c0 == '_')) return false;
            for (size_t i = 1; i < s.size(); ++i) {
                unsigned char c = static_cast<unsigned char>(s[i]);
                if (!(std::isalnum(c) || c == '_')) return false;
            }
            return true;
        };
        auto is_valid_param = [&](const std::string& s) -> bool {
            return s.size() >= 2 && s[0] == '$' && is_valid_ident(s.substr(1));
        };
        auto quote_str = [](const std::string& s) -> std::string {
            std::string out = "\"";
            for (char c : s) {
                if (c == '\\' || c == '"') out += '\\';
                out += c;
            }
            out += '"';
            return out;
        };
        auto unquote_str = [&](const std::string& s) -> std::string {
            std::string t = trim_str(s);
            if (t.size() >= 2 && ((t.front() == '"' && t.back() == '"') || (t.front() == '\'' && t.back() == '\''))) {
                std::string out;
                for (size_t i = 1; i + 1 < t.size(); ++i) {
                    if (t[i] == '\\' && i + 2 < t.size()) {
                        char esc = t[++i];
                        if (esc == 'n') out.push_back('\n');
                        else if (esc == 'r') out.push_back('\r');
                        else if (esc == 't') out.push_back('\t');
                        else out.push_back(esc);
                    } else {
                        out.push_back(t[i]);
                    }
                }
                return out;
            }
            return t;
        };
        auto fmt_f64 = [](double v) -> std::string {
            if (!std::isfinite(v)) {
                throw std::runtime_error("PARSE_ERROR: non-finite floating point literal in ImpK");
            }
            std::ostringstream os;
            os << v;
            std::string s = os.str();
            if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
                s.find('E') == std::string::npos) {
                s += ".0";
            }
            return s;
        };
        auto try_resolve_rel_full = [&](const std::string& name, bool use_tgt_dom,
                                        std::pair<std::string, std::string>& out) -> bool {
            if (!snapshot) return false;
            std::string want_low = to_lower_copy(name);
            uint16_t rc = impulse_snapshot_relation_count(snapshot);
            auto resolve_dom_for_rel = [&](uint16_t r, const std::string& canon_rel) -> std::pair<std::string, std::string> {
                impulse_relation_directory_entry_t re{};
                if (impulse_snapshot_get_relation_entry(snapshot, r, &re) != IMPULSE_OK) {
                    throw std::runtime_error("PARSE_ERROR: failed to read relation entry '" + canon_rel + "'");
                }
                uint16_t dom_id = use_tgt_dom ? re.tgt_domain_id : re.src_domain_id;
                uint16_t dc = impulse_snapshot_domain_count(snapshot);
                const char* dname = nullptr;
                for (uint16_t di = 0; di < dc; ++di) {
                    impulse_domain_catalog_entry_t de{};
                    const char* cand = nullptr;
                    if (impulse_snapshot_get_domain_entry(snapshot, di, &de, &cand) == IMPULSE_OK &&
                        de.domain_id == dom_id && cand) {
                        dname = cand;
                        break;
                    }
                }
                if (!dname) {
                    throw std::runtime_error("PARSE_ERROR: failed to resolve domain for relation '" + canon_rel + "'");
                }
                return {canon_rel, std::string(dname)};
            };
            for (uint16_t r = 0; r < rc; ++r) {
                const char* rname = nullptr;
                if (impulse_snapshot_get_relation_name(snapshot, r, &rname) == IMPULSE_OK && rname && rname[0] != '\0') {
                    if (to_lower_copy(rname) == want_low) {
                        out = resolve_dom_for_rel(r, std::string(rname));
                        return true;
                    }
                }
            }
            for (uint16_t r = 0; r < rc; ++r) {
                std::string mkey = "relation." + std::to_string(r) + ".name";
                char mbuf[256] = {0};
                if (impulse_snapshot_get_metadata(snapshot, mkey.c_str(), mbuf, sizeof(mbuf)) == IMPULSE_OK && mbuf[0] != '\0') {
                    if (to_lower_copy(mbuf) == want_low) {
                        out = resolve_dom_for_rel(r, std::string(mbuf));
                        return true;
                    }
                }
            }
            return false;
        };
        auto resolve_rel_full = [&](const std::string& name, bool use_tgt_dom) -> std::pair<std::string, std::string> {
            if (!snapshot) {
                throw std::runtime_error("PARSE_ERROR: snapshot required to lower ImpK relation '" + name + "'");
            }
            std::pair<std::string, std::string> res;
            if (try_resolve_rel_full(name, use_tgt_dom, res)) return res;
            throw std::runtime_error("PARSE_ERROR: required relation '" + name + "' not found in snapshot");
        };
        auto resolve_rel = [&](const std::string& name) -> std::pair<std::string, std::string> {
            return resolve_rel_full(name, false);
        };
        auto default_domain = [&]() -> std::string {
            if (!snapshot) throw std::runtime_error("PARSE_ERROR: snapshot required to infer default domain");
            if (impulse_snapshot_domain_count(snapshot) > 1u) {
                throw std::runtime_error("DOMAIN_MISMATCH: multi-domain snapshot requires an explicit domain name");
            }
            impulse_domain_catalog_entry_t de{};
            const char* dname = nullptr;
            if (impulse_snapshot_get_domain_entry(snapshot, 0, &de, &dname) == IMPULSE_OK && dname) {
                return std::string(dname);
            }
            throw std::runtime_error("PARSE_ERROR: snapshot has no domains");
        };

        auto split_v1_args = [&](const std::string& s) -> std::vector<std::string> {
            std::vector<std::string> out;
            std::string cur;
            int depth = 0;
            char str_q = 0;
            bool escaped = false;
            for (size_t i = 0; i < s.size(); ++i) {
                char c = s[i];
                if (str_q != 0) {
                    cur.push_back(c);
                    if (escaped) escaped = false;
                    else if (c == '\\') escaped = true;
                    else if (c == str_q) str_q = 0;
                    continue;
                }
                if (c == '"' || c == '\'') {
                    str_q = c;
                    cur.push_back(c);
                    continue;
                }
                if (c == '(' || c == '[') ++depth;
                else if ((c == ')' || c == ']') && depth > 0) --depth;
                else if ((c == ',' || c == ';') && depth == 0) {
                    out.push_back(trim_str(cur));
                    cur.clear();
                    continue;
                }
                cur.push_back(c);
            }
            if (!trim_str(cur).empty()) out.push_back(trim_str(cur));
            return out;
        };

        auto normalize_param_type = [&](const std::string& raw) -> std::string {
            auto quote_dom_arg = [&](const std::string& raw_d, const char* ctx) -> std::string {
                std::string d = trim_str(raw_d);
                if (d.empty()) {
                    throw std::runtime_error(std::string("PARSE_ERROR: empty domain in ") + ctx + " parameter type");
                }
                if ((d.front() == '"' || d.front() == '\'') && (d.size() < 2 || d.back() != d.front())) {
                    throw std::runtime_error(std::string("PARSE_ERROR: malformed quoted domain '") + d + "' in " + ctx);
                }
                std::string u = unquote_str(d);
                if (u.empty()) {
                    throw std::runtime_error(std::string("PARSE_ERROR: empty domain in ") + ctx + " parameter type");
                }
                return quote_str(u);
            };
            auto is_uint_tok = [](const std::string& s) -> bool {
                if (s.empty()) return false;
                for (char ch : s) if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
                return true;
            };
            std::string t = trim_str(raw);
            if (!t.empty() && t.front() == '(') return t;
            if (t.rfind("id(", 0) == 0 && t.back() == ')') {
                return "(id " + quote_dom_arg(t.substr(3, t.size() - 4), "id") + ")";
            }
            if (t.rfind("frontier(", 0) == 0 && t.back() == ')') {
                return "(frontier " + quote_dom_arg(t.substr(9, t.size() - 10), "frontier") + ")";
            }
            if (t.rfind("lane_frontier(", 0) == 0 && t.back() == ')') {
                return "(lane-frontier " + quote_dom_arg(t.substr(14, t.size() - 15), "lane_frontier") + ")";
            }
            if (t.rfind("decimal(", 0) == 0 && t.back() == ')') {
                auto parts = split_v1_args(t.substr(8, t.size() - 9));
                if (parts.size() != 2 || !is_uint_tok(parts[0]) || !is_uint_tok(parts[1])) {
                    throw std::runtime_error("PARSE_ERROR: decimal(P, S) expects 2 non-negative integer args");
                }
                return "(decimal " + parts[0] + " " + parts[1] + ")";
            }
            if (t.rfind("vec(", 0) == 0 && t.back() == ')') {
                std::string inner = trim_str(t.substr(4, t.size() - 5));
                auto parts = split_v1_args(inner);
                if (parts.size() == 2) {
                    auto is_elem_ty = [](const std::string& s) {
                        return s == "f64" || s == "f32" || s == "i64" || s == "i32" ||
                               s == "u64" || s == "u32" || s == "bool";
                    };
                    std::string a = parts[0], b = parts[1];
                    if (is_elem_ty(b) && !is_elem_ty(a)) {
                        return "(vec " + b + " " + quote_dom_arg(a, "vec") + ")";
                    }
                    return "(vec " + a + " " + quote_dom_arg(b, "vec") + ")";
                }
                return "(vec " + inner + ")";
            }
            return t;
        };

        // Split script into logical statements (balancing (), [], quotes, and top-level ';')
        std::vector<std::string> logical_lines;
        {
            std::istringstream iss(script);
            std::string line, cur;
            int paren = 0;
            int bracket = 0;
            char str_q = 0;
            bool escaped = false;
            auto push_stmt = [&]() {
                std::string t = trim_str(cur);
                if (!t.empty()) logical_lines.push_back(std::move(t));
                cur.clear();
            };
            while (std::getline(iss, line)) {
                std::string cleaned;
                char lq = str_q;
                bool lesc = (!cur.empty()) ? false : escaped;
                for (size_t i = 0; i < line.size(); ++i) {
                    char c = line[i];
                    if (lq != 0) {
                        cleaned.push_back(c);
                        if (lesc) lesc = false;
                        else if (c == '\\') lesc = true;
                        else if (c == lq) lq = 0;
                        continue;
                    }
                    if (c == '"' || c == '\'') {
                        lq = c;
                        cleaned.push_back(c);
                        continue;
                    }
                    if (c == '#' || (c == '/' && i + 1 < line.size() && line[i + 1] == '/')) {
                        break;
                    }
                    cleaned.push_back(c);
                }
                if (!cur.empty()) { cur.push_back('\n'); escaped = false; }
                for (size_t i = 0; i < cleaned.size(); ++i) {
                    char c = cleaned[i];
                    if (str_q != 0) {
                        cur.push_back(c);
                        if (escaped) escaped = false;
                        else if (c == '\\') escaped = true;
                        else if (c == str_q) str_q = 0;
                    } else {
                        if (c == '"' || c == '\'') { str_q = c; cur.push_back(c); }
                        else if (c == '(') { ++paren; cur.push_back(c); }
                        else if (c == ')' && paren > 0) { --paren; cur.push_back(c); }
                        else if (c == '[') { ++bracket; cur.push_back(c); }
                        else if (c == ']' && bracket > 0) { --bracket; cur.push_back(c); }
                        else if (c == ';' && paren == 0 && bracket == 0) { push_stmt(); }
                        else { cur.push_back(c); }
                    }
                }
                if (str_q == 0 && paren == 0 && bracket == 0) {
                    push_stmt();
                }
            }
            if (str_q != 0) throw std::runtime_error("PARSE_ERROR: unterminated string literal in ImpK");
            if (paren != 0 || bracket != 0) throw std::runtime_error("PARSE_ERROR: unbalanced delimiters in ImpK");
            push_stmt();
        }
        if (logical_lines.empty()) {
            throw std::runtime_error("PARSE_ERROR: empty ImpK script");
        }

        std::unordered_map<std::string, ValKind> var_kinds;
        std::vector<std::pair<std::string, std::string>> param_decls;
        auto add_param = [&](const std::string& pname, const std::string& ptype,
                             bool strict_conflict = false, bool is_explicit_decl = false) {
            if (!is_valid_param(pname)) {
                throw std::runtime_error("PARSE_ERROR: invalid parameter name '" + pname + "'");
            }
            for (const auto& kv : param_decls) {
                if (kv.first == pname) {
                    if (strict_conflict && kv.second != ptype) {
                        const bool compat_callsite_id =
                            !is_explicit_decl && (ptype.rfind("(id ", 0) == 0 && (kv.second == "u64" || kv.second == "i64"));
                        if (!compat_callsite_id) {
                            throw std::runtime_error("TYPE_MISMATCH: conflicting duplicate param '" + pname +
                                                     "' (" + kv.second + " vs " + ptype + ")");
                        }
                    }
                    return;
                }
            }
            param_decls.emplace_back(pname, ptype);
            if (!var_kinds.count(pname)) {
                if (ptype.rfind("(lane-frontier ", 0) == 0) var_kinds[pname] = ValKind::LANE_FRONTIER;
                else if (ptype.rfind("(frontier ", 0) == 0) var_kinds[pname] = ValKind::FRONTIER;
                else if (ptype.rfind("(vec ", 0) == 0) var_kinds[pname] = ValKind::VEC;
                else var_kinds[pname] = ValKind::SCALAR;
            }
        };

        std::vector<std::string> let_bindings;
        std::string last_target;
        ValKind last_kind = ValKind::SCALAR;
        std::string explicit_collect_var;
        std::string explicit_collect_mode;
        bool has_explicit_collect = false;
        size_t expr_depth = 0u;
        static constexpr size_t kMaxExprDepth = 256u;

        auto parse_u64_lit = [&](const std::string& tok, uint64_t& out) -> bool {
            std::string t = trim_str(tok);
            if (t.empty()) return false;
            try {
                size_t idx = 0;
                if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
                    out = std::stoull(t.substr(2), &idx, 16);
                    return idx == t.size() - 2;
                }
                for (char ch : t) if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
                out = std::stoull(t, &idx, 10);
                return idx == t.size();
            } catch (...) {
                return false;
            }
        };
        auto parse_u16_strict = [&](const std::string& tok, const char* label) -> uint16_t {
            uint64_t v = 0;
            if (!parse_u64_lit(tok, v) || v > 65535ULL) {
                throw std::runtime_error(std::string("PARSE_ERROR: ") + label + " must be u16 integer, got '" + tok + "'");
            }
            return static_cast<uint16_t>(v);
        };
        auto parse_f64_strict = [&](const std::string& tok, const char* label) -> double {
            std::string t = trim_str(tok);
            try {
                size_t idx = 0;
                double d = std::stod(t, &idx);
                if (idx != t.size() || !std::isfinite(d)) throw std::invalid_argument("bad");
                return d;
            } catch (...) {
                throw std::runtime_error(std::string("PARSE_ERROR: ") + label + " must be finite float, got '" + tok + "'");
            }
        };
        std::function<std::string(const std::string&, ValKind*)> lower_inline_expr;
        auto resolve_seed_arg = [&](const std::string& arg_in, const std::string& dom) -> std::string {
            std::string a = trim_str(arg_in);
            if (a.empty()) throw std::runtime_error("PARSE_ERROR: graph kernel requires seed frontier or node id");
            if (a.size() >= 2 && a.front() == '[' && a.back() == ']') {
                auto elems = split_v1_args(a.substr(1, a.size() - 2));
                if (elems.empty()) return "(empty-frontier " + quote_str(dom) + ")";
                std::ostringstream sb;
                sb << "(seed " << quote_str(dom);
                for (const auto& e : elems) {
                    uint64_t id = 0;
                    if (!parse_u64_lit(e, id)) {
                        throw std::runtime_error("PARSE_ERROR: invalid node id '" + e + "' in seed list");
                    }
                    sb << ' ' << id;
                }
                sb << ')';
                return sb.str();
            }
            uint64_t single_id = 0;
            if (parse_u64_lit(a, single_id)) {
                return "(seed " + quote_str(dom) + " " + std::to_string(single_id) + ")";
            }
            if (a[0] == '$') {
                for (const auto& kv : param_decls) {
                    if (kv.first == a) {
                        if (kv.second.rfind("(id ", 0) == 0 || kv.second == "u64" || kv.second == "i64") {
                            return "(seed " + quote_str(dom) + " " + a + ")";
                        }
                        return a;
                    }
                }
                add_param(a, "(frontier " + quote_str(dom) + ")");
                return a;
            }
            if (is_valid_ident(a)) {
                auto it = var_kinds.find(a);
                if (it != var_kinds.end() && it->second != ValKind::FRONTIER && it->second != ValKind::AUTO) {
                    throw std::runtime_error("TYPE_MISMATCH: graph kernel seed expects frontier");
                }
                return a;
            }
            if (a.find('(') != std::string::npos) {
                ValKind k = ValKind::FRONTIER;
                std::string lowered = lower_inline_expr(a, &k);
                if (k != ValKind::FRONTIER && k != ValKind::AUTO) {
                    throw std::runtime_error("TYPE_MISMATCH: graph kernel seed expression expects frontier");
                }
                return lowered;
            }
            throw std::runtime_error("PARSE_ERROR: invalid seed frontier '" + a + "'");
        };
        auto resolve_f64_arg = [&](const std::string& arg_in, const char* label) -> std::string {
            std::string a = trim_str(arg_in);
            if (!a.empty() && a[0] == '$') {
                add_param(a, "f64");
                return a;
            }
            if (is_valid_ident(a) && var_kinds.count(a)) return a;
            try {
                return fmt_f64(parse_f64_strict(a, label));
            } catch (...) {
                return lower_inline_expr(a, nullptr);
            }
        };
        auto resolve_node_id_arg = [&](const std::string& arg_in, const std::string& dom) -> std::string {
            std::string a = trim_str(arg_in);
            uint64_t nid = 0;
            if (parse_u64_lit(a, nid)) return std::to_string(nid);
            if (!a.empty() && a[0] == '$') {
                add_param(a, "(id " + quote_str(dom) + ")", true);
                return a;
            }
            if (is_valid_ident(a)) return a;
            return lower_inline_expr(a, nullptr);
        };
        auto try_lower_v1_call = [&](const std::string& rhs_in, std::string& out_scm, ValKind& out_kind) -> bool {
            if (expr_depth >= kMaxExprDepth) {
                throw std::runtime_error("PARSE_ERROR: ImpK expression nesting depth exceeds maximum (" +
                                         std::to_string(kMaxExprDepth) + ")");
            }
            struct DepthGuard {
                size_t& d;
                explicit DepthGuard(size_t& r) : d(r) { ++d; }
                ~DepthGuard() { --d; }
            } dg(expr_depth);

            std::string rhs = trim_str(rhs_in);
            while (!rhs.empty() && rhs.back() == ';') rhs = trim_str(rhs.substr(0, rhs.size() - 1));
            size_t lp = rhs.find('(');
            if (lp == std::string::npos || lp == 0 || rhs.back() != ')') return false;
            std::string fn_raw = trim_str(rhs.substr(0, lp));
            if (!is_valid_ident(fn_raw)) return false;
            int d = 0;
            char sq = 0;
            bool esc = false;
            for (size_t i = lp; i + 1 < rhs.size(); ++i) {
                char c = rhs[i];
                if (sq != 0) {
                    if (esc) esc = false;
                    else if (c == '\\') esc = true;
                    else if (c == sq) sq = 0;
                } else {
                    if (c == '"' || c == '\'') sq = c;
                    else if (c == '(') ++d;
                    else if (c == ')') {
                        --d;
                        if (d == 0) return false;
                    }
                }
            }
            std::string fn = to_lower_copy(fn_raw);
            std::string inner = trim_str(rhs.substr(lp + 1, rhs.size() - lp - 2));

            if (fn == "implog") {
                out_scm = "(implog " + quote_str(unquote_str(inner)) + ")";
                out_kind = ValKind::FRONTIER;
                return true;
            }
            if (fn == "impscm") {
                std::string expr = unquote_str(inner);
                out_scm = expr;
                out_kind = ValKind::AUTO;
                return true;
            }
            if (fn == "vec_fill") {
                auto args = split_v1_args(inner);
                if (args.size() != 3) {
                    throw std::runtime_error("PARSE_ERROR: vec_fill(\"Dom\", type, val)");
                }
                std::string ty_scm = normalize_param_type(args[1]);
                std::string val_scm = lower_inline_expr(args[2], nullptr);
                out_scm = "(vec-fill " + quote_str(unquote_str(args[0])) + " " + ty_scm + " " + val_scm + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "load" || fn == "attr") {
                auto args = split_v1_args(inner);
                if (args.size() != 2) {
                    throw std::runtime_error("PARSE_ERROR: load(\"Dom\", \"attr\")");
                }
                out_scm = "(load-node-attr " + quote_str(unquote_str(args[0])) + " " + quote_str(unquote_str(args[1])) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "sum" || fn == "min" || fn == "max") {
                auto args = split_v1_args(inner);
                if (args.size() != 1) throw std::runtime_error("PARSE_ERROR: " + fn + "(vec)");
                out_scm = "(reduce :" + fn + " " + lower_inline_expr(args[0], nullptr) + ")";
                out_kind = ValKind::SCALAR;
                return true;
            }
            if (fn == "spmv") {
                auto args = split_v1_args(inner);
                if (args.empty()) {
                    throw std::runtime_error("PARSE_ERROR: spmv(REL, [vec,] ...)");
                }
                std::string dir = ":fwd";
                std::string semiring = ":plus-times";
                std::string edge_attr;
                std::string mask_arg;
                std::string accum_arg;
                bool is_dag = false;
                bool is_fixpoint = false;
                std::string vec_arg_raw;
                size_t opt_start = 1;
                auto find_top_eq = [&](const std::string& s) -> size_t {
                    int pd = 0, bd = 0; char sq = 0; bool esc = false;
                    for (size_t j = 0; j < s.size(); ++j) {
                        char c = s[j];
                        if (sq != 0) { if (esc) esc = false; else if (c == '\\') esc = true; else if (c == sq) sq = 0; continue; }
                        if (c == '"' || c == '\'') { sq = c; continue; }
                        if (c == '(') ++pd; else if (c == ')') --pd;
                        else if (c == '[') ++bd; else if (c == ']') --bd;
                        else if (c == '=' && pd == 0 && bd == 0) {
                            if (j + 1 < s.size() && s[j + 1] == '=') { ++j; continue; }
                            if (j > 0 && (s[j - 1] == '!' || s[j - 1] == '<' || s[j - 1] == '>')) continue;
                            return j;
                        }
                    }
                    return std::string::npos;
                };
                if (args.size() >= 2 && find_top_eq(args[1]) == std::string::npos) {
                    vec_arg_raw = args[1];
                    opt_start = 2;
                }
                for (size_t i = opt_start; i < args.size(); ++i) {
                    size_t aeq = find_top_eq(args[i]);
                    if (aeq == std::string::npos) {
                        throw std::runtime_error("PARSE_ERROR: spmv option '" + args[i] + "' must be key=value");
                    }
                    std::string k = to_lower_copy(trim_str(args[i].substr(0, aeq)));
                    std::string v = unquote_str(args[i].substr(aeq + 1));
                    if (k == "dir") {
                        std::string lv = to_lower_copy(v);
                        dir = (!lv.empty() && lv[0] == ':') ? lv : (":" + lv);
                        if (dir != ":fwd" && dir != ":rev") {
                            throw std::runtime_error("PARSE_ERROR: spmv dir must be fwd or rev, got '" + v + "'");
                        }
                    } else if (k == "semiring") {
                        std::string lv = to_lower_copy(v);
                        for (char& ch : lv) if (ch == '_') ch = '-';
                        semiring = (!lv.empty() && lv[0] == ':') ? lv : (":" + lv);
                    } else if (k == "edge_attr" || k == "weight") {
                        edge_attr = v;
                    } else if (k == "mask") {
                        mask_arg = lower_inline_expr(v, nullptr);
                    } else if (k == "accum") {
                        accum_arg = lower_inline_expr(v, nullptr);
                    } else if (k == "dag") {
                        std::string lv = to_lower_copy(v);
                        if (lv != "true" && lv != "false") {
                            throw std::runtime_error("PARSE_ERROR: spmv dag must be true or false, got '" + v + "'");
                        }
                        is_dag = (lv == "true");
                    } else if (k == "fixpoint") {
                        std::string lv = to_lower_copy(v);
                        if (lv != "true" && lv != "false") {
                            throw std::runtime_error("PARSE_ERROR: spmv fixpoint must be true or false, got '" + v + "'");
                        }
                        is_fixpoint = (lv == "true");
                    } else {
                        throw std::runtime_error("PARSE_ERROR: unknown spmv option '" + k + "'");
                    }
                }
                if (semiring != ":first-src" && vec_arg_raw.empty()) {
                    throw std::runtime_error("PARSE_ERROR: spmv '" + semiring + "' requires vector argument");
                }
                auto [rel, dom] = resolve_rel_full(unquote_str(args[0]), dir == ":rev");
                std::ostringstream sb;
                sb << "(spmv " << dir << ' ' << semiring << ' ' << quote_str(rel)
                   << " (domain-all " << quote_str(dom) << ")";
                if (!vec_arg_raw.empty()) sb << ' ' << lower_inline_expr(vec_arg_raw, nullptr);
                if (!edge_attr.empty()) sb << " :edge-attr " << quote_str(edge_attr);
                if (!mask_arg.empty()) sb << " :mask " << mask_arg;
                if (!accum_arg.empty()) sb << " :accum " << accum_arg;
                if (is_dag) sb << " :dag";
                if (is_fixpoint) sb << " :fixpoint";
                sb << ')';
                out_scm = sb.str();
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "repeat") {
                auto args = split_v1_args(inner);
                if (args.size() != 4) {
                    throw std::runtime_error("PARSE_ERROR: repeat(count, var, init, body)");
                }
                if (!is_valid_ident(args[1])) {
                    throw std::runtime_error("PARSE_ERROR: invalid repeat loop variable '" + args[1] + "'");
                }
                std::string cnt_scm = lower_inline_expr(args[0], nullptr);
                ValKind init_kind = ValKind::VEC;
                std::string init_scm = lower_inline_expr(args[2], &init_kind);
                auto prev_it = var_kinds.find(args[1]);
                bool had_prev = prev_it != var_kinds.end();
                ValKind prev_kind = had_prev ? prev_it->second : ValKind::VEC;
                var_kinds[args[1]] = init_kind;
                std::string body_scm = lower_inline_expr(args[3], nullptr);
                if (had_prev) var_kinds[args[1]] = prev_kind;
                else var_kinds.erase(args[1]);
                out_scm = "(repeat " + cnt_scm + " (" + args[1] + " " + init_scm + ") " + body_scm + ")";
                out_kind = init_kind;
                return true;
            }
            if (fn == "fixpoint") {
                auto args = split_v1_args(inner);
                if (args.size() < 3) {
                    throw std::runtime_error("PARSE_ERROR: fixpoint(var, init, body [, max_iters=N] [, eps=E])");
                }
                if (!is_valid_ident(args[0])) {
                    throw std::runtime_error("PARSE_ERROR: invalid fixpoint loop variable '" + args[0] + "'");
                }
                std::string max_iters = "100";
                std::string eps;
                for (size_t i = 3; i < args.size(); ++i) {
                    size_t aeq = args[i].find('=');
                    if (aeq == std::string::npos) {
                        throw std::runtime_error("PARSE_ERROR: fixpoint option '" + args[i] + "' must be key=value");
                    }
                    std::string k = to_lower_copy(trim_str(args[i].substr(0, aeq)));
                    std::string v = trim_str(args[i].substr(aeq + 1));
                    if (k == "max_iters") {
                        try {
                            size_t idx = 0;
                            long long iv = std::stoll(v, &idx, 10);
                            if (idx != v.size() || iv <= 0) throw std::invalid_argument("bad");
                            max_iters = std::to_string(iv);
                        } catch (...) {
                            throw std::runtime_error("PARSE_ERROR: fixpoint max_iters must be positive integer, got '" + v + "'");
                        }
                    } else if (k == "eps") {
                        double ev = parse_f64_strict(v, "fixpoint eps");
                        if (ev < 0.0) throw std::runtime_error("PARSE_ERROR: fixpoint eps must be >= 0");
                        eps = fmt_f64(ev);
                    } else {
                        throw std::runtime_error("PARSE_ERROR: unknown fixpoint option '" + k + "'");
                    }
                }
                ValKind init_kind = ValKind::VEC;
                std::string init_scm = lower_inline_expr(args[1], &init_kind);
                auto prev_it = var_kinds.find(args[0]);
                bool had_prev = prev_it != var_kinds.end();
                ValKind prev_kind = had_prev ? prev_it->second : ValKind::VEC;
                var_kinds[args[0]] = init_kind;
                std::string body_scm = lower_inline_expr(args[2], nullptr);
                if (had_prev) var_kinds[args[0]] = prev_kind;
                else var_kinds.erase(args[0]);
                std::ostringstream sb;
                sb << "(fixpoint (" << args[0] << ' ' << init_scm << ") :max-iters " << max_iters;
                if (!eps.empty()) sb << " :eps " << eps;
                sb << ' ' << body_scm << ')';
                out_scm = sb.str();
                out_kind = init_kind;
                return true;
            }
            // All 16 OP_GRAPH_KERNEL built-ins + degree + topk
            if (fn == "cc" || fn == "afforest" || fn == "connected_components") {
                auto args = split_v1_args(inner);
                if (args.size() != 1) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                out_scm = "(graph-kernel :cc " + quote_str(rel) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "kcore" || fn == "k_core") {
                auto args = split_v1_args(inner);
                if (args.size() != 1) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                out_scm = "(graph-kernel :kcore " + quote_str(rel) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "kcore_frontier" || fn == "k_core_frontier") {
                auto args = split_v1_args(inner);
                if (args.size() != 2) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL, k)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                uint16_t k = parse_u16_strict(args[1], "kcore_frontier k");
                out_scm = "(graph-kernel :kcore-frontier " + quote_str(rel) + " " + std::to_string(k) + ")";
                out_kind = ValKind::FRONTIER;
                return true;
            }
            if (fn == "triangles" || fn == "triangle_count") {
                auto args = split_v1_args(inner);
                if (args.size() != 1) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                out_scm = "(graph-kernel :triangles " + quote_str(rel) + ")";
                out_kind = ValKind::SCALAR;
                return true;
            }
            if (fn == "triangles_vec" || fn == "triangle_count_vec") {
                auto args = split_v1_args(inner);
                if (args.size() != 1) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                out_scm = "(graph-kernel :triangles-vec " + quote_str(rel) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "bfs" || fn == "bfs_levels" || fn == "bfs_parent") {
                auto args = split_v1_args(inner);
                if (args.size() < 2 || args.size() > 3) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL, seed [, max_depth])");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                std::string gk = (fn == "bfs_parent") ? ":bfs-parent" : ":bfs-levels";
                std::string depth_s;
                if (args.size() == 3) {
                    uint16_t md = parse_u16_strict(args[2], "bfs max_depth");
                    if (md > 0) depth_s = " " + std::to_string(md);
                }
                out_scm = "(graph-kernel " + gk + " " + quote_str(rel) + " " + resolve_seed_arg(args[1], dom) + depth_s + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "sssp" || fn == "sssp_delta") {
                auto args = split_v1_args(inner);
                if (args.size() < 2 || args.size() > 3) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL, seed [, \"weight\"])");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                std::string wattr = (args.size() == 3) ? (" " + quote_str(unquote_str(args[2]))) : "";
                out_scm = "(graph-kernel :sssp-delta " + quote_str(rel) + " " + resolve_seed_arg(args[1], dom) + wattr + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "pagerank_pull" || fn == "pagerank") {
                auto args = split_v1_args(inner);
                if (args.size() < 2 || args.size() > 3) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL, damping [, iters])");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                std::string damp = resolve_f64_arg(args[1], "pagerank damping");
                uint16_t iters = (args.size() == 3) ? parse_u16_strict(args[2], "pagerank iters") : 20u;
                out_scm = "(graph-kernel :pagerank-pull " + quote_str(rel) + " " + damp + " " + std::to_string(iters) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "scc" || fn == "scc_fb_color") {
                auto args = split_v1_args(inner);
                if (args.size() != 1) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                out_scm = "(graph-kernel :scc " + quote_str(rel) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "topo_sort" || fn == "topological_sort") {
                auto args = split_v1_args(inner);
                if (args.size() != 1) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                out_scm = "(graph-kernel :topo-sort " + quote_str(rel) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "lpa" || fn == "label_propagation") {
                auto args = split_v1_args(inner);
                if (args.size() < 1 || args.size() > 2) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL [, iters])");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                uint16_t iters = (args.size() == 2) ? parse_u16_strict(args[1], "lpa iters") : 10u;
                out_scm = "(graph-kernel :lpa " + quote_str(rel) + " " + std::to_string(iters) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "mst" || fn == "msf" || fn == "msf_boruvka") {
                auto args = split_v1_args(inner);
                if (args.size() < 1 || args.size() > 2) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL [, \"weight\"])");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                std::string wattr = (args.size() == 2) ? (" " + quote_str(unquote_str(args[1]))) : "";
                out_scm = "(graph-kernel :msf-boruvka " + quote_str(rel) + wattr + ")";
                out_kind = ValKind::SCALAR;
                return true;
            }
            if (fn == "ppr" || fn == "ppr_acl") {
                auto args = split_v1_args(inner);
                if (args.size() < 3 || args.size() > 4) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL, seed, alpha [, eps_exp])");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                std::string alpha = resolve_f64_arg(args[2], "ppr alpha");
                uint16_t eps_exp = (args.size() == 4) ? parse_u16_strict(args[3], "ppr eps_exp") : 4u;
                if (eps_exp > 12u) throw std::runtime_error("PARSE_ERROR: ppr_acl eps_exp must be in [0, 12]");
                out_scm = "(graph-kernel :ppr-acl " + quote_str(rel) + " " + resolve_seed_arg(args[1], dom) + " " +
                          alpha + " " + std::to_string(eps_exp) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "common_neighbors" || fn == "link_pred_cn" || fn == "jaccard" || fn == "link_pred_jaccard") {
                auto args = split_v1_args(inner);
                if (args.size() != 2) throw std::runtime_error("PARSE_ERROR: " + fn + "(REL, src_node)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                std::string gk = (fn == "jaccard" || fn == "link_pred_jaccard") ? ":link-pred-jaccard" : ":link-pred-cn";
                out_scm = "(graph-kernel " + gk + " " + quote_str(rel) + " " + resolve_node_id_arg(args[1], dom) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "degree") {
                auto args = split_v1_args(inner);
                if (args.size() < 1 || args.size() > 2) throw std::runtime_error("PARSE_ERROR: degree(REL [, :fwd|:rev])");
                std::string dir = ":fwd";
                if (args.size() == 2) {
                    std::string d0 = to_lower_copy(unquote_str(args[1]));
                    dir = (!d0.empty() && d0[0] == ':') ? d0 : (":" + d0);
                    if (dir != ":fwd" && dir != ":rev") throw std::runtime_error("PARSE_ERROR: degree dir must be fwd or rev");
                }
                auto [rel, dom] = resolve_rel_full(unquote_str(args[0]), dir == ":rev");
                out_scm = "(degree " + dir + " " + quote_str(rel) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "topk") {
                auto args = split_v1_args(inner);
                if (args.size() < 2 || args.size() > 3) throw std::runtime_error("PARSE_ERROR: topk(vec, k [, :asc|:desc])");
                std::string ord = ":desc";
                if (args.size() == 3) {
                    std::string o0 = to_lower_copy(unquote_str(args[2]));
                    ord = (!o0.empty() && o0[0] == ':') ? o0 : (":" + o0);
                    if (ord != ":desc" && ord != ":asc") throw std::runtime_error("PARSE_ERROR: topk order must be desc or asc");
                }
                out_scm = "(top-k " + ord + " " + lower_inline_expr(args[1], nullptr) + " " + lower_inline_expr(args[0], nullptr) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "ann_search") {
                auto args = split_v1_args(inner);
                if (args.size() < 4 || args.size() > 5) {
                    throw std::runtime_error("PARSE_ERROR: ann_search(\"Dom\", \"attr\", query_vec, k [, mask])");
                }
                std::string dom = unquote_str(args[0]);
                std::string attr = unquote_str(args[1]);
                std::string qv = lower_inline_expr(args[2], nullptr);
                std::string kv = lower_inline_expr(args[3], nullptr);
                out_scm = "(vector-ann " + quote_str(dom) + " " + quote_str(attr) + " " + qv + " " + kv +
                          (args.size() == 5 ? (" :mask " + lower_inline_expr(args[4], nullptr)) : "") + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "rerank_dot") {
                auto args = split_v1_args(inner);
                if (args.size() < 4 || args.size() > 5) {
                    throw std::runtime_error("PARSE_ERROR: rerank_dot(\"Dom\", \"attr\", ids_vec, query_vec [, metric])");
                }
                std::string dom = unquote_str(args[0]);
                std::string attr = unquote_str(args[1]);
                std::string ids = lower_inline_expr(args[2], nullptr);
                std::string qv = lower_inline_expr(args[3], nullptr);
                std::string metric_opt;
                if (args.size() == 5) {
                    std::string m = to_lower_copy(unquote_str(args[4]));
                    if (!m.empty() && m[0] != ':') m = ":" + m;
                    for (char& ch : m) if (ch == '_') ch = '-';
                    metric_opt = " :metric " + m;
                }
                out_scm = "(vector-rerank " + quote_str(dom) + " " + quote_str(attr) + " " + ids + " " + qv + metric_opt + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "lane_seeds") {
                auto args = split_v1_args(inner);
                if (args.empty()) throw std::runtime_error("PARSE_ERROR: lane_seeds([\"Dom\",] id0, ...)");
                std::string dom;
                size_t start = 0;
                if (!args[0].empty() && (args[0].front() == '"' || args[0].front() == '\'')) {
                    dom = unquote_str(args[0]);
                    start = 1;
                } else {
                    dom = default_domain();
                }
                if (start >= args.size()) {
                    throw std::runtime_error("PARSE_ERROR: lane_seeds requires at least one seed node id");
                }
                std::ostringstream sb;
                sb << "(lane-init-seeds " << quote_str(dom);
                for (size_t i = start; i < args.size(); ++i) {
                    std::string a = args[i];
                    if (a.size() >= 2 && a.front() == '[' && a.back() == ']') {
                        for (const auto& elem : split_v1_args(a.substr(1, a.size() - 2))) {
                            sb << ' ' << lower_inline_expr(elem, nullptr);
                        }
                    } else {
                        sb << ' ' << lower_inline_expr(a, nullptr);
                    }
                }
                sb << ')';
                out_scm = sb.str();
                out_kind = ValKind::LANE_FRONTIER;
                return true;
            }
            if (fn == "lane_groups") {
                auto args = split_v1_args(inner);
                if (args.size() != 3) throw std::runtime_error("PARSE_ERROR: lane_groups(\"Dom\", nodes_vec, lanes_vec)");
                out_scm = "(lane-init-groups " + quote_str(unquote_str(args[0])) + " " +
                          lower_inline_expr(args[1], nullptr) + " " + lower_inline_expr(args[2], nullptr) + ")";
                out_kind = ValKind::LANE_FRONTIER;
                return true;
            }
            if (fn == "lane_spmm" || fn == "lane_spmm_csc") {
                auto args = split_v1_args(inner);
                if (args.size() < 2 || args.size() > 3) {
                    throw std::runtime_error("PARSE_ERROR: " + fn + "(REL, lf [, fixpoint])");
                }
                bool is_rev = (fn == "lane_spmm_csc");
                auto [rel, dom] = resolve_rel_full(unquote_str(args[0]), is_rev);
                std::string lf = lower_inline_expr(args[1], nullptr);
                std::string opt;
                if (args.size() == 3) {
                    std::string f = to_lower_copy(unquote_str(args[2]));
                    if (f == "true" || f == "fixpoint" || f == ":transitive*") opt = " :transitive*";
                    else if (f == ":transitive+") opt = " :transitive+";
                    else if (f != "false" && f != "0") {
                        throw std::runtime_error("PARSE_ERROR: unknown " + fn + " flag '" + args[2] + "'");
                    }
                }
                out_scm = std::string("(lane-walk ") + (is_rev ? ":rev " : ":fwd ") + quote_str(rel) + " " + lf + opt + ")";
                out_kind = ValKind::LANE_FRONTIER;
                return true;
            }
            if (fn == "lane_edge_mask") {
                auto args = split_v1_args(inner);
                if (args.size() != 3) throw std::runtime_error("PARSE_ERROR: lane_edge_mask(REL, lf, edge_mask_vec)");
                auto [rel, dom] = resolve_rel(unquote_str(args[0]));
                out_scm = "(lane-walk-edge-masked " + quote_str(rel) + " " +
                          lower_inline_expr(args[1], nullptr) + " " + lower_inline_expr(args[2], nullptr) + ")";
                out_kind = ValKind::LANE_FRONTIER;
                return true;
            }
            if (fn == "lane_quorum") {
                auto args = split_v1_args(inner);
                if (args.size() < 2 || args.size() > 3) throw std::runtime_error("PARSE_ERROR: lane_quorum(lf, k [, mode])");
                std::string mode;
                if (args.size() == 3) {
                    std::string m = to_lower_copy(unquote_str(args[2]));
                    for (char& ch : m) if (ch == '_') ch = '-';
                    mode = (!m.empty() && m[0] == ':') ? (" " + m) : (" :" + m);
                }
                out_scm = "(lane-filter-quorum " + lower_inline_expr(args[0], nullptr) + " " +
                          lower_inline_expr(args[1], nullptr) + mode + ")";
                out_kind = ValKind::FRONTIER;
                return true;
            }
            if (fn == "lane_reduce_and") {
                auto args = split_v1_args(inner);
                if (args.size() < 1 || args.size() > 2) throw std::runtime_error("PARSE_ERROR: lane_reduce_and(lf [, mask])");
                out_scm = "(lane-reduce-and " + lower_inline_expr(args[0], nullptr) +
                          (args.size() == 2 ? (" " + lower_inline_expr(args[1], nullptr)) : "") + ")";
                out_kind = ValKind::FRONTIER;
                return true;
            }
            if (fn == "lane_prune") {
                auto args = split_v1_args(inner);
                if (args.size() != 2) throw std::runtime_error("PARSE_ERROR: lane_prune(lf, mask)");
                out_scm = "(lane-prune-mask " + lower_inline_expr(args[0], nullptr) + " " +
                          lower_inline_expr(args[1], nullptr) + ")";
                out_kind = ValKind::LANE_FRONTIER;
                return true;
            }
            if (fn == "lane_keep") {
                auto args = split_v1_args(inner);
                if (args.size() != 2) throw std::runtime_error("PARSE_ERROR: lane_keep(lf, mask)");
                out_scm = "(lane-keep-mask " + lower_inline_expr(args[0], nullptr) + " " +
                          lower_inline_expr(args[1], nullptr) + ")";
                out_kind = ValKind::LANE_FRONTIER;
                return true;
            }
            if (fn == "lane_extract") {
                auto args = split_v1_args(inner);
                if (args.size() != 2) throw std::runtime_error("PARSE_ERROR: lane_extract(lf, lane_idx)");
                out_scm = "(lane-extract-lane " + lower_inline_expr(args[0], nullptr) + " " +
                          lower_inline_expr(args[1], nullptr) + ")";
                out_kind = ValKind::FRONTIER;
                return true;
            }
            if (fn == "lane_reduce_attr") {
                auto args = split_v1_args(inner);
                if (args.size() != 3) throw std::runtime_error("PARSE_ERROR: lane_reduce_attr(lf, vec, op)");
                std::string op = to_lower_copy(unquote_str(args[2]));
                if (!op.empty() && op[0] != ':') op = ":" + op;
                out_scm = "(lane-reduce-attr " + lower_inline_expr(args[0], nullptr) + " " +
                          lower_inline_expr(args[1], nullptr) + " " + op + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            return false;
        };

        // Recursive-descent expression parser (handles scientific notation, 0x hex literals,
        // unary minus -> (neg x), balanced parentheses, precedence, and nested v1/kernel calls)
        lower_inline_expr = [&](const std::string& expr_in, ValKind* out_kind) -> std::string {
            if (expr_depth >= kMaxExprDepth) {
                throw std::runtime_error("PARSE_ERROR: ImpK expression nesting depth exceeds maximum (" +
                                         std::to_string(kMaxExprDepth) + ")");
            }
            struct DepthGuard {
                size_t& d;
                explicit DepthGuard(size_t& r) : d(r) { ++d; }
                ~DepthGuard() { --d; }
            } dg(expr_depth);

            std::string src = trim_str(expr_in);
            if (src.empty()) throw std::runtime_error("PARSE_ERROR: empty expression in ImpK");

            struct ExprTok {
                enum Kind { NUM, IDENT, PARAM, STR, CALL, PLUS, MINUS, STAR, SLASH, LP, RP, END } kind;
                std::string text;
                ValKind call_kind = ValKind::VEC;
            };
            std::vector<ExprTok> toks;
            size_t p = 0;
            while (p < src.size()) {
                if (std::isspace(static_cast<unsigned char>(src[p]))) { ++p; continue; }
                char c = src[p];
                if (c == '+') { toks.push_back({ExprTok::PLUS, "+"}); ++p; continue; }
                if (c == '-') { toks.push_back({ExprTok::MINUS, "-"}); ++p; continue; }
                if (c == '*') { toks.push_back({ExprTok::STAR, "*"}); ++p; continue; }
                if (c == '/') { toks.push_back({ExprTok::SLASH, "/"}); ++p; continue; }
                if (c == '(') { toks.push_back({ExprTok::LP, "("}); ++p; continue; }
                if (c == ')') { toks.push_back({ExprTok::RP, ")"}); ++p; continue; }
                if (c == '"' || c == '\'') {
                    char qch = c;
                    size_t st = p++;
                    bool esc = false, closed = false;
                    while (p < src.size()) {
                        if (esc) { esc = false; ++p; }
                        else if (src[p] == '\\') { esc = true; ++p; }
                        else if (src[p] == qch) { ++p; closed = true; break; }
                        else ++p;
                    }
                    if (!closed) throw std::runtime_error("PARSE_ERROR: unterminated string in expression");
                    toks.push_back({ExprTok::STR, quote_str(unquote_str(src.substr(st, p - st)))});
                    continue;
                }
                if (c == '$') {
                    size_t st = p++;
                    while (p < src.size() && (std::isalnum(static_cast<unsigned char>(src[p])) || src[p] == '_')) ++p;
                    std::string pn = src.substr(st, p - st);
                    if (!is_valid_param(pn)) throw std::runtime_error("PARSE_ERROR: invalid parameter '" + pn + "'");
                    toks.push_back({ExprTok::PARAM, pn});
                    continue;
                }
                if (c == '0' && p + 1 < src.size() && (src[p + 1] == 'x' || src[p + 1] == 'X')) {
                    p += 2;
                    size_t hst = p;
                    while (p < src.size() && std::isxdigit(static_cast<unsigned char>(src[p]))) ++p;
                    if (p == hst) throw std::runtime_error("PARSE_ERROR: invalid hex literal '0x' in ImpK expression");
                    std::string hstr = src.substr(hst, p - hst);
                    uint64_t hv = 0;
                    try {
                        size_t idx = 0;
                        hv = std::stoull(hstr, &idx, 16);
                        if (idx != hstr.size()) throw std::invalid_argument("bad");
                    } catch (...) {
                        throw std::runtime_error("PARSE_ERROR: hex literal out of u64 range '0x" + hstr + "'");
                    }
                    toks.push_back({ExprTok::NUM, std::to_string(hv)});
                    continue;
                }
                if (std::isdigit(static_cast<unsigned char>(c)) ||
                    (c == '.' && p + 1 < src.size() && std::isdigit(static_cast<unsigned char>(src[p + 1])))) {
                    size_t st = p;
                    bool dot = false;
                    while (p < src.size() && (std::isdigit(static_cast<unsigned char>(src[p])) || src[p] == '.')) {
                        if (src[p] == '.') {
                            if (dot) throw std::runtime_error("PARSE_ERROR: invalid numeric literal in ImpK expression");
                            dot = true;
                        }
                        ++p;
                    }
                    if (p < src.size() && (src[p] == 'e' || src[p] == 'E')) {
                        ++p;
                        if (p < src.size() && (src[p] == '+' || src[p] == '-')) ++p;
                        size_t ed = 0;
                        while (p < src.size() && std::isdigit(static_cast<unsigned char>(src[p]))) { ++p; ++ed; }
                        if (ed == 0) throw std::runtime_error("PARSE_ERROR: invalid scientific notation literal");
                    }
                    toks.push_back({ExprTok::NUM, src.substr(st, p - st)});
                    continue;
                }
                if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                    size_t st = p;
                    while (p < src.size() && (std::isalnum(static_cast<unsigned char>(src[p])) || src[p] == '_')) ++p;
                    std::string id = src.substr(st, p - st);
                    size_t q_pos = p;
                    while (q_pos < src.size() && std::isspace(static_cast<unsigned char>(src[q_pos]))) ++q_pos;
                    if (q_pos < src.size() && src[q_pos] == '(') {
                        int d = 0;
                        char sq = 0;
                        bool esc = false;
                        size_t end_p = q_pos;
                        while (end_p < src.size()) {
                            char ch = src[end_p];
                            if (sq != 0) {
                                if (esc) esc = false;
                                else if (ch == '\\') esc = true;
                                else if (ch == sq) sq = 0;
                            } else {
                                if (ch == '"' || ch == '\'') sq = ch;
                                else if (ch == '(') ++d;
                                else if (ch == ')') {
                                    --d;
                                    if (d == 0) { ++end_p; break; }
                                }
                            }
                            ++end_p;
                        }
                        if (d != 0) throw std::runtime_error("PARSE_ERROR: unterminated call '" + id + "(...)'");
                        std::string call_str = src.substr(st, end_p - st);
                        std::string lowered_call;
                        ValKind ck = ValKind::VEC;
                        if (!try_lower_v1_call(call_str, lowered_call, ck)) {
                            throw std::runtime_error("PARSE_ERROR: unsupported function call '" + id + "' in ImpK expression");
                        }
                        toks.push_back({ExprTok::CALL, lowered_call, ck});
                        p = end_p;
                    } else {
                        toks.push_back({ExprTok::IDENT, id});
                    }
                    continue;
                }
                throw std::runtime_error(std::string("PARSE_ERROR: unexpected token '") + c + "' in ImpK expression");
            }
            toks.push_back({ExprTok::END, ""});

            size_t ti = 0;
            std::function<std::pair<std::string, ValKind>()> parse_add;
            std::function<std::pair<std::string, ValKind>()> parse_mul;
            std::function<std::pair<std::string, ValKind>()> parse_unary;
            std::function<std::pair<std::string, ValKind>()> parse_primary;

            parse_primary = [&]() -> std::pair<std::string, ValKind> {
                if (expr_depth >= kMaxExprDepth) {
                    throw std::runtime_error("PARSE_ERROR: ImpK expression nesting depth exceeds maximum (" +
                                             std::to_string(kMaxExprDepth) + ")");
                }
                const auto& tk = toks[ti];
                if (tk.kind == ExprTok::NUM) {
                    ++ti;
                    return {tk.text, ValKind::SCALAR};
                }
                if (tk.kind == ExprTok::STR) {
                    ++ti;
                    return {tk.text, ValKind::SCALAR};
                }
                if (tk.kind == ExprTok::PARAM) {
                    ++ti;
                    ValKind k = var_kinds.count(tk.text) ? var_kinds[tk.text] : ValKind::SCALAR;
                    return {tk.text, k};
                }
                if (tk.kind == ExprTok::IDENT) {
                    ++ti;
                    if (tk.text == "true" || tk.text == "false" || tk.text == "null") {
                        return {tk.text, ValKind::SCALAR};
                    }
                    ValKind k = var_kinds.count(tk.text) ? var_kinds[tk.text] : ValKind::VEC;
                    return {tk.text, k};
                }
                if (tk.kind == ExprTok::CALL) {
                    ++ti;
                    return {tk.text, tk.call_kind};
                }
                if (tk.kind == ExprTok::LP) {
                    ++ti;
                    struct ParenGuard {
                        size_t& d;
                        explicit ParenGuard(size_t& r) : d(r) { ++d; }
                        ~ParenGuard() { --d; }
                    } pg(expr_depth);
                    auto inner_res = parse_add();
                    if (toks[ti].kind != ExprTok::RP) {
                        throw std::runtime_error("PARSE_ERROR: missing ')' in ImpK expression");
                    }
                    ++ti;
                    return inner_res;
                }
                throw std::runtime_error("PARSE_ERROR: unexpected token '" + tk.text + "' in ImpK expression");
            };

            parse_unary = [&]() -> std::pair<std::string, ValKind> {
                size_t unary_count = 0;
                size_t neg_count = 0;
                while (toks[ti].kind == ExprTok::PLUS || toks[ti].kind == ExprTok::MINUS) {
                    if (++unary_count + expr_depth > kMaxExprDepth) {
                        throw std::runtime_error("PARSE_ERROR: ImpK expression nesting depth exceeds maximum (" +
                                                 std::to_string(kMaxExprDepth) + ")");
                    }
                    if (toks[ti].kind == ExprTok::MINUS) ++neg_count;
                    ++ti;
                }
                if (neg_count == 1u && toks[ti].kind == ExprTok::NUM) {
                    std::string n = "-" + toks[ti].text;
                    ++ti;
                    return {n, ValKind::SCALAR};
                }
                auto sub = parse_primary();
                if ((neg_count & 1u) != 0u) {
                    return {"(neg " + sub.first + ")", sub.second};
                }
                return sub;
            };

            parse_mul = [&]() -> std::pair<std::string, ValKind> {
                auto lhs = parse_unary();
                while (toks[ti].kind == ExprTok::STAR || toks[ti].kind == ExprTok::SLASH) {
                    bool is_star = (toks[ti].kind == ExprTok::STAR);
                    ++ti;
                    auto rhs = parse_unary();
                    std::pair<std::string, std::string> rel_info;
                    if (is_star && var_kinds.find(lhs.first) == var_kinds.end() &&
                        is_valid_ident(lhs.first) && try_resolve_rel_full(lhs.first, false, rel_info)) {
                        lhs = {"(spmv :fwd :plus-times " + quote_str(rel_info.first) +
                               " (domain-all " + quote_str(rel_info.second) + ") " + rhs.first + ")",
                               ValKind::VEC};
                    } else {
                        ValKind rk = (lhs.second == ValKind::VEC || rhs.second == ValKind::VEC)
                                         ? ValKind::VEC
                                         : (lhs.second == ValKind::AUTO || rhs.second == ValKind::AUTO)
                                               ? ValKind::AUTO
                                               : ValKind::SCALAR;
                        lhs = {std::string("(") + (is_star ? "* " : "/ ") + lhs.first + " " + rhs.first + ")", rk};
                    }
                }
                return lhs;
            };

            parse_add = [&]() -> std::pair<std::string, ValKind> {
                auto lhs = parse_mul();
                while (toks[ti].kind == ExprTok::PLUS || toks[ti].kind == ExprTok::MINUS) {
                    bool is_plus = (toks[ti].kind == ExprTok::PLUS);
                    ++ti;
                    auto rhs = parse_mul();
                    ValKind rk = (lhs.second == ValKind::VEC || rhs.second == ValKind::VEC)
                                     ? ValKind::VEC
                                     : (lhs.second == ValKind::AUTO || rhs.second == ValKind::AUTO)
                                           ? ValKind::AUTO
                                           : ValKind::SCALAR;
                    lhs = {std::string("(") + (is_plus ? "+ " : "- ") + lhs.first + " " + rhs.first + ")", rk};
                }
                return lhs;
            };

            auto res = parse_add();
            if (toks[ti].kind != ExprTok::END) {
                throw std::runtime_error("PARSE_ERROR: unexpected trailing token '" + toks[ti].text + "' in ImpK expression");
            }
            if (out_kind) *out_kind = res.second;
            return res.first;
        };

        for (const auto& line : logical_lines) {
            std::string low = to_lower_copy(line);
            if (low.size() > 5 && low.rfind("param", 0) == 0 && std::isspace(static_cast<unsigned char>(low[5]))) {
                std::string rest = trim_str(line.substr(5));
                while (!rest.empty() && rest.back() == ';') rest = trim_str(rest.substr(0, rest.size() - 1));
                size_t col = rest.find(':');
                if (col == std::string::npos) {
                    throw std::runtime_error("PARSE_ERROR: expected 'param $name : type'");
                }
                std::string pname = trim_str(rest.substr(0, col));
                std::string ptype = normalize_param_type(rest.substr(col + 1));
                add_param(pname, ptype, true, true);
                if (ptype.rfind("(lane-frontier ", 0) == 0) {
                    var_kinds[pname] = ValKind::LANE_FRONTIER;
                } else if (ptype.rfind("(frontier ", 0) == 0) {
                    var_kinds[pname] = ValKind::FRONTIER;
                } else if (ptype.rfind("(vec ", 0) == 0) {
                    var_kinds[pname] = ValKind::VEC;
                } else {
                    var_kinds[pname] = ValKind::SCALAR;
                }
                continue;
            }
            if (low.size() > 7 && low.rfind("collect", 0) == 0 && std::isspace(static_cast<unsigned char>(low[7]))) {
                if (has_explicit_collect) {
                    throw std::runtime_error("PARSE_ERROR: duplicate collect directive in ImpK");
                }
                has_explicit_collect = true;
                std::string rest = trim_str(line.substr(7));
                while (!rest.empty() && rest.back() == ';') rest = trim_str(rest.substr(0, rest.size() - 1));
                std::istringstream css(rest);
                std::string extra;
                if (!(css >> explicit_collect_var) || !is_valid_ident(explicit_collect_var)) {
                    throw std::runtime_error("PARSE_ERROR: invalid collect target '" + explicit_collect_var + "'");
                }
                explicit_collect_mode.clear();
                if (css >> explicit_collect_mode) {
                    if (!explicit_collect_mode.empty() && explicit_collect_mode[0] != ':') {
                        explicit_collect_mode = ":" + explicit_collect_mode;
                    }
                    if (css >> extra) {
                        throw std::runtime_error("PARSE_ERROR: unexpected token '" + extra + "' in collect");
                    }
                }
                continue;
            }

            size_t eq = line.find('=');
            if (eq == std::string::npos || eq == 0 || (eq + 1 < line.size() && line[eq + 1] == '=')) {
                throw std::runtime_error("PARSE_ERROR: expected assignment, param, or collect in ImpK line '" + line + "'");
            }
            std::string lhs = trim_str(line.substr(0, eq));
            if (!is_valid_ident(lhs)) {
                throw std::runtime_error("PARSE_ERROR: invalid ImpK variable name '" + lhs + "'");
            }
            std::string rhs_raw = trim_str(line.substr(eq + 1));
            while (!rhs_raw.empty() && rhs_raw.back() == ';') rhs_raw = trim_str(rhs_raw.substr(0, rhs_raw.size() - 1));

            ValKind expr_kind = ValKind::VEC;
            std::string expr_scm = lower_inline_expr(rhs_raw, &expr_kind);
            let_bindings.push_back("[" + lhs + " " + expr_scm + "]");
            var_kinds[lhs] = expr_kind;
            last_target = lhs;
            last_kind = expr_kind;
        }

        if (last_target.empty() && explicit_collect_var.empty()) {
            throw std::runtime_error("PARSE_ERROR: ImpK script produced no output");
        }
        std::string target_var = !explicit_collect_var.empty() ? explicit_collect_var : last_target;
        if (!explicit_collect_var.empty() && var_kinds.find(explicit_collect_var) == var_kinds.end()) {
            throw std::runtime_error("PARSE_ERROR: collect target '" + explicit_collect_var + "' is not defined");
        }
        ValKind target_kind = var_kinds.count(target_var) ? var_kinds[target_var] : last_kind;
        if (target_kind == ValKind::LANE_FRONTIER && explicit_collect_mode.empty()) {
            throw std::runtime_error("TYPE_MISMATCH: cannot collect LANE_FRONTIER directly; extract or reduce first");
        }
        std::string mode = !explicit_collect_mode.empty()
                               ? explicit_collect_mode
                               : ((target_kind == ValKind::AUTO)     ? ":auto"
                                  : (target_kind == ValKind::FRONTIER) ? ":frontier-bitset"
                                  : (target_kind == ValKind::VEC)      ? ":vec"
                                                                       : ":scalar");

        std::ostringstream scm;
        scm << "(query\n";
        for (const auto& kv : param_decls) {
            scm << "  (param " << kv.first << ' ' << kv.second << ")\n";
        }
        scm << "  (let (";
        for (size_t i = 0; i < let_bindings.size(); ++i) {
            if (i > 0) scm << "\n        ";
            scm << let_bindings[i];
        }
        scm << ")\n    (collect " << mode << ' ' << quote_str(target_var) << ' ' << target_var << ")))";
        return scm.str();
    }
};

} // namespace impulse::impk

#endif // IMPULSE_IMPK_HPP
