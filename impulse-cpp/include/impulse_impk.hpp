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
            if (c == '#' || c == '/') {
                while (i < script.size() && script[i] != '\n') i++;
                continue;
            }
            if (c == '"' || c == '\'') {
                char quote = c;
                i++;
                std::string str_lit;
                while (i < script.size() && script[i] != quote) {
                    str_lit += script[i++];
                }
                if (i < script.size()) i++;
                tokens.push_back({Token::STRING, str_lit, 0.0});
            } else if (c == '0' && i + 1 < script.size() && (script[i + 1] == 'x' || script[i + 1] == 'X')) {
                std::string hex_str = "0x";
                i += 2;
                while (i < script.size() && std::isxdigit(static_cast<unsigned char>(script[i]))) {
                    hex_str += script[i++];
                }
                double val = static_cast<double>(std::stoull(hex_str, nullptr, 16));
                tokens.push_back({Token::NUMBER, hex_str, val});
            } else if (c == '$') {
                std::string param = "$";
                i++;
                while (i < script.size() && (std::isalnum(static_cast<unsigned char>(script[i])) || script[i] == '_')) {
                    param += script[i++];
                }
                if (param.size() == 1) {
                    throw std::runtime_error("ImpK parse error: empty parameter name '$'");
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
                while (i < script.size() && (std::isdigit(static_cast<unsigned char>(script[i])) || script[i] == '.')) {
                    num += script[i++];
                }
                tokens.push_back({Token::NUMBER, num, std::stod(num)});
            } else if (c == '=' || c == ':') { tokens.push_back({Token::EQUALS, "=", 0.0}); i++; }
            else if (c == '+') { tokens.push_back({Token::PLUS, "+", 0.0}); i++; }
            else if (c == '*' || c == '@') { tokens.push_back({Token::STAR, "*", 0.0}); i++; }
            else if (c == '(') { tokens.push_back({Token::LPAREN, "(", 0.0}); i++; }
            else if (c == ')') { tokens.push_back({Token::RPAREN, ")", 0.0}); i++; }
            else if (c == '[') { tokens.push_back({Token::LBRACKET, "[", 0.0}); i++; }
            else if (c == ']') { tokens.push_back({Token::RBRACKET, "]", 0.0}); i++; }
            else if (c == ',') { tokens.push_back({Token::COMMA, ",", 0.0}); i++; }
            else { i++; } // Ignore unknown for now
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
        enum class ValKind { SCALAR, VEC, FRONTIER };
        auto trim_str = [](const std::string& s) -> std::string {
            size_t b = 0, e = s.size();
            while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
            while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
            return s.substr(b, e - b);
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
            if (t.size() >= 2 && t.front() == '"' && t.back() == '"') {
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
        auto resolve_rel_full = [&](const std::string& name, bool use_tgt_dom) -> std::pair<std::string, std::string> {
            if (!snapshot) {
                throw std::runtime_error("PARSE_ERROR: snapshot required to lower ImpK relation '" + name + "'");
            }
            std::string want_low = to_lower_copy(name);
            uint16_t rc = impulse_snapshot_relation_count(snapshot);
            auto resolve_dom_for_rel = [&](uint16_t r, const std::string& canon_rel) -> std::pair<std::string, std::string> {
                impulse_relation_directory_entry_t re{};
                if (impulse_snapshot_get_relation_entry(snapshot, r, &re) != IMPULSE_OK) {
                    throw std::runtime_error("PARSE_ERROR: failed to read relation entry '" + canon_rel + "'");
                }
                uint16_t dom_id = use_tgt_dom ? re.tgt_domain_id : re.src_domain_id;
                impulse_domain_catalog_entry_t de{};
                const char* dname = nullptr;
                if (impulse_snapshot_get_domain_entry(snapshot, dom_id, &de, &dname) != IMPULSE_OK || !dname) {
                    throw std::runtime_error("PARSE_ERROR: failed to resolve domain for relation '" + canon_rel + "'");
                }
                return {canon_rel, std::string(dname)};
            };
            for (uint16_t r = 0; r < rc; ++r) {
                const char* rname = nullptr;
                if (impulse_snapshot_get_relation_name(snapshot, r, &rname) == IMPULSE_OK && rname && rname[0] != '\0') {
                    if (to_lower_copy(rname) == want_low) {
                        return resolve_dom_for_rel(r, std::string(rname));
                    }
                }
            }
            for (uint16_t r = 0; r < rc; ++r) {
                std::string mkey = "relation." + std::to_string(r) + ".name";
                char mbuf[256] = {0};
                if (impulse_snapshot_get_metadata(snapshot, mkey.c_str(), mbuf, sizeof(mbuf)) == IMPULSE_OK && mbuf[0] != '\0') {
                    if (to_lower_copy(mbuf) == want_low) {
                        return resolve_dom_for_rel(r, std::string(mbuf));
                    }
                }
            }
            throw std::runtime_error("PARSE_ERROR: required relation '" + name + "' not found in snapshot");
        };
        auto resolve_rel = [&](const std::string& name) -> std::pair<std::string, std::string> {
            return resolve_rel_full(name, false);
        };

        auto split_v1_args = [&](const std::string& s) -> std::vector<std::string> {
            std::vector<std::string> out;
            std::string cur;
            int depth = 0;
            bool in_str = false;
            for (size_t i = 0; i < s.size(); ++i) {
                char c = s[i];
                if (c == '"' && (i == 0 || s[i - 1] != '\\')) in_str = !in_str;
                if (!in_str) {
                    if (c == '(' || c == '[') ++depth;
                    else if ((c == ')' || c == ']') && depth > 0) --depth;
                    else if ((c == ',' || c == ';') && depth == 0) {
                        out.push_back(trim_str(cur));
                        cur.clear();
                        continue;
                    }
                }
                cur.push_back(c);
            }
            if (!trim_str(cur).empty()) out.push_back(trim_str(cur));
            return out;
        };

        auto normalize_param_type = [&](const std::string& raw) -> std::string {
            std::string t = trim_str(raw);
            if (!t.empty() && t.front() == '(') return t;
            if (t.rfind("id(", 0) == 0 && t.back() == ')') {
                std::string inner = trim_str(t.substr(3, t.size() - 4));
                return "(id " + (!inner.empty() && inner.front() == '"' ? inner : quote_str(inner)) + ")";
            }
            if (t.rfind("frontier(", 0) == 0 && t.back() == ')') {
                std::string inner = trim_str(t.substr(9, t.size() - 10));
                return "(frontier " + (!inner.empty() && inner.front() == '"' ? inner : quote_str(inner)) + ")";
            }
            if (t.rfind("lane_frontier(", 0) == 0 && t.back() == ')') {
                std::string inner = trim_str(t.substr(14, t.size() - 15));
                return "(lane-frontier " + (!inner.empty() && inner.front() == '"' ? inner : quote_str(inner)) + ")";
            }
            if (t.rfind("vec(", 0) == 0 && t.back() == ')') {
                std::string inner = trim_str(t.substr(4, t.size() - 5));
                auto parts = split_v1_args(inner);
                if (parts.size() == 2) {
                    std::string a = parts[0], b = parts[1];
                    return "(vec " + a + " " + (!b.empty() && b.front() == '"' ? b : quote_str(b)) + ")";
                }
                return "(vec " + inner + ")";
            }
            return t;
        };

        // Split script into logical lines (balancing parentheses outside strings)
        std::vector<std::string> logical_lines;
        {
            std::istringstream iss(script);
            std::string line, cur;
            int paren = 0;
            bool in_str = false;
            while (std::getline(iss, line)) {
                // Strip // or # comments outside strings
                std::string cleaned;
                bool line_str = in_str;
                for (size_t i = 0; i < line.size(); ++i) {
                    char c = line[i];
                    if (c == '"' && (i == 0 || line[i - 1] != '\\')) line_str = !line_str;
                    if (!line_str && (c == '#' || (c == '/' && i + 1 < line.size() && line[i + 1] == '/'))) {
                        break;
                    }
                    cleaned.push_back(c);
                }
                if (!cur.empty()) cur.push_back('\n');
                cur += cleaned;
                for (size_t i = 0; i < cleaned.size(); ++i) {
                    char c = cleaned[i];
                    if (c == '"' && (i == 0 || cleaned[i - 1] != '\\')) in_str = !in_str;
                    else if (!in_str) {
                        if (c == '(') ++paren;
                        else if (c == ')' && paren > 0) --paren;
                    }
                }
                if (!in_str && paren == 0) {
                    std::string t = trim_str(cur);
                    if (!t.empty()) logical_lines.push_back(t);
                    cur.clear();
                }
            }
            std::string t = trim_str(cur);
            if (!t.empty()) logical_lines.push_back(t);
        }
        if (logical_lines.empty()) {
            throw std::runtime_error("PARSE_ERROR: empty ImpK script");
        }

        std::vector<std::pair<std::string, std::string>> param_decls;
        auto add_param = [&](const std::string& pname, const std::string& ptype) {
            for (const auto& kv : param_decls) {
                if (kv.first == pname) return;
            }
            param_decls.emplace_back(pname, ptype);
        };

        std::unordered_map<std::string, ValKind> var_kinds;
        std::vector<std::string> let_bindings;
        std::string last_target;
        ValKind last_kind = ValKind::SCALAR;
        std::string explicit_collect_var;
        std::string explicit_collect_mode;

        std::function<std::string(const std::string&)> lower_inline_expr;
        auto try_lower_v1_rhs = [&](const std::string& rhs_in, std::string& out_scm, ValKind& out_kind) -> bool {
            std::string rhs = trim_str(rhs_in);
            while (!rhs.empty() && rhs.back() == ';') rhs = trim_str(rhs.substr(0, rhs.size() - 1));
            size_t lp = rhs.find('(');
            if (lp == std::string::npos || lp == 0 || rhs.back() != ')') return false;
            // Ensure the opening '(' matches the final ')'
            int d = 0;
            bool ins = false;
            for (size_t i = lp; i + 1 < rhs.size(); ++i) {
                if (rhs[i] == '"' && (i == 0 || rhs[i - 1] != '\\')) ins = !ins;
                if (!ins) {
                    if (rhs[i] == '(') ++d;
                    else if (rhs[i] == ')') {
                        --d;
                        if (d == 0) return false; // closed before end (e.g. f(x) + g(y))
                    }
                }
            }
            std::string fn = to_lower_copy(trim_str(rhs.substr(0, lp)));
            std::string inner = trim_str(rhs.substr(lp + 1, rhs.size() - lp - 2));

            if (fn == "implog") {
                out_scm = "(implog " + quote_str(unquote_str(inner)) + ")";
                out_kind = ValKind::FRONTIER;
                return true;
            }
            if (fn == "impscm") {
                std::string expr = unquote_str(inner);
                out_scm = expr;
                out_kind = (expr.rfind("(seed ", 0) == 0 || expr.rfind("(domain-all ", 0) == 0 ||
                            expr.rfind("(walk ", 0) == 0 || expr.rfind("(set-", 0) == 0 ||
                            expr.rfind("(node-filter ", 0) == 0 || expr.rfind("(implog ", 0) == 0)
                               ? ValKind::FRONTIER
                               : ValKind::VEC;
                return true;
            }
            if (fn == "vec_fill") {
                auto args = split_v1_args(inner);
                if (args.size() != 3) {
                    throw std::runtime_error("PARSE_ERROR: vec_fill(\"Dom\", type, val)");
                }
                out_scm = "(vec-fill " + quote_str(unquote_str(args[0])) + " " + args[1] + " " + args[2] + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "spmv") {
                auto args = split_v1_args(inner);
                if (args.size() < 2) {
                    throw std::runtime_error("PARSE_ERROR: spmv(REL, vec, ...)");
                }
                std::string dir = ":fwd";
                std::string semiring = ":plus-times";
                std::string edge_attr;
                std::string mask_arg;
                std::string accum_arg;
                bool is_dag = false;
                for (size_t i = 2; i < args.size(); ++i) {
                    size_t aeq = args[i].find('=');
                    if (aeq != std::string::npos) {
                        std::string k = to_lower_copy(trim_str(args[i].substr(0, aeq)));
                        std::string v = unquote_str(args[i].substr(aeq + 1));
                        if (k == "dir") {
                            dir = (!v.empty() && v[0] == ':') ? v : (":" + v);
                        } else if (k == "semiring") {
                            for (char& ch : v) if (ch == '_') ch = '-';
                            semiring = (!v.empty() && v[0] == ':') ? v : (":" + v);
                        } else if (k == "edge_attr" || k == "weight") {
                            edge_attr = v;
                        } else if (k == "mask") {
                            mask_arg = v;
                        } else if (k == "accum") {
                            accum_arg = v;
                        } else if (k == "dag") {
                            is_dag = (to_lower_copy(v) == "true");
                        } else {
                            throw std::runtime_error("PARSE_ERROR: unknown spmv option '" + k + "'");
                        }
                    }
                }
                auto [rel, dom] = resolve_rel_full(unquote_str(args[0]), dir == ":rev");
                std::ostringstream sb;
                sb << "(spmv " << dir << ' ' << semiring << ' ' << quote_str(rel)
                   << " (domain-all " << quote_str(dom) << ") " << args[1];
                if (!edge_attr.empty()) sb << " :edge-attr " << quote_str(edge_attr);
                if (!mask_arg.empty()) sb << " :mask " << mask_arg;
                if (!accum_arg.empty()) sb << " :accum " << accum_arg;
                if (is_dag) sb << " :dag";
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
                out_scm = "(repeat " + args[0] + " (" + args[1] + " " + lower_inline_expr(args[2]) + ") " +
                          lower_inline_expr(args[3]) + ")";
                out_kind = ValKind::VEC;
                return true;
            }
            if (fn == "fixpoint") {
                auto args = split_v1_args(inner);
                if (args.size() < 3) {
                    throw std::runtime_error("PARSE_ERROR: fixpoint(var, init, body [, max_iters=N] [, eps=E])");
                }
                std::string max_iters = "100";
                std::string eps;
                for (size_t i = 3; i < args.size(); ++i) {
                    size_t aeq = args[i].find('=');
                    if (aeq != std::string::npos) {
                        std::string k = to_lower_copy(trim_str(args[i].substr(0, aeq)));
                        std::string v = trim_str(args[i].substr(aeq + 1));
                        if (k == "max_iters") max_iters = v;
                        else if (k == "eps") eps = v;
                    }
                }
                std::ostringstream sb;
                sb << "(fixpoint (" << args[0] << ' ' << lower_inline_expr(args[1]) << ") :max-iters " << max_iters;
                if (!eps.empty()) sb << " :eps " << eps;
                sb << ' ' << lower_inline_expr(args[2]) << ')';
                out_scm = sb.str();
                out_kind = ValKind::VEC;
                return true;
            }
            return false;
        };

        lower_inline_expr = [&](const std::string& expr_in) -> std::string {
            std::string t = trim_str(expr_in);
            if (t.size() >= 2 && t.front() == '(' && t.back() == ')') {
                return t;
            }
            std::string v1_scm;
            ValKind v1_kind = ValKind::VEC;
            if (try_lower_v1_rhs(t, v1_scm, v1_kind)) return v1_scm;
            // Simple top-level infix binary op (+, -, *, /)
            auto find_top_op = [&](const char* ops) -> size_t {
                int depth = 0;
                bool ins = false;
                for (size_t i = t.size(); i-- > 0;) {
                    char c = t[i];
                    if (c == '"' && (i == 0 || t[i - 1] != '\\')) ins = !ins;
                    if (!ins) {
                        if (c == ')') ++depth;
                        else if (c == '(' && depth > 0) --depth;
                        else if (depth == 0 && i > 0) {
                            for (const char* p = ops; *p; ++p) {
                                if (c == *p) return i;
                            }
                        }
                    }
                }
                return std::string::npos;
            };
            size_t pos = find_top_op("+-");
            if (pos == std::string::npos) pos = find_top_op("*/");
            if (pos != std::string::npos) {
                std::string op(1, t[pos]);
                return "(" + op + " " + lower_inline_expr(t.substr(0, pos)) + " " +
                       lower_inline_expr(t.substr(pos + 1)) + ")";
            }
            return t;
        };

        auto resolve_seed = [&](const ImpKStatement& s, const std::string& dom) -> std::string {
            if (!s.int_list.empty()) {
                std::ostringstream sb;
                sb << "(seed " << quote_str(dom);
                for (uint64_t id : s.int_list) sb << ' ' << id;
                sb << ')';
                return sb.str();
            }
            if (!s.vector_var1.empty() && s.vector_var1[0] == '$') {
                add_param(s.vector_var1, "(frontier " + quote_str(dom) + ")");
                return s.vector_var1;
            }
            if (s.vector_var1.empty()) {
                throw std::runtime_error("PARSE_ERROR: graph kernel requires seed frontier or node id");
            }
            auto it = var_kinds.find(s.vector_var1);
            if (it != var_kinds.end() && it->second != ValKind::FRONTIER) {
                throw std::runtime_error("TYPE_MISMATCH: graph kernel seed expects frontier");
            }
            return s.vector_var1;
        };
        auto resolve_scalar_f64 = [&](const std::string& var_or_param, double lit) -> std::string {
            if (var_or_param.empty()) return fmt_f64(lit);
            if (var_or_param[0] == '$') {
                add_param(var_or_param, "f64");
                return var_or_param;
            }
            return var_or_param;
        };
        auto resolve_node_id = [&](const ImpKStatement& s) -> std::string {
            if (!s.int_list.empty()) return std::to_string(s.int_list[0]);
            if (!s.vector_var1.empty() && s.vector_var1[0] == '$') {
                add_param(s.vector_var1, "u64");
                return s.vector_var1;
            }
            if (s.vector_var1.empty()) {
                throw std::runtime_error("PARSE_ERROR: link prediction kernel requires source node id");
            }
            return s.vector_var1;
        };

        for (const auto& line : logical_lines) {
            std::string low = to_lower_copy(line);
            if (low.rfind("param ", 0) == 0) {
                std::string rest = trim_str(line.substr(6));
                while (!rest.empty() && rest.back() == ';') rest = trim_str(rest.substr(0, rest.size() - 1));
                size_t col = rest.find(':');
                if (col == std::string::npos) {
                    throw std::runtime_error("PARSE_ERROR: expected 'param $name : type'");
                }
                std::string pname = trim_str(rest.substr(0, col));
                std::string ptype = normalize_param_type(rest.substr(col + 1));
                add_param(pname, ptype);
                if (ptype.rfind("(frontier ", 0) == 0 || ptype.rfind("(lane-frontier ", 0) == 0) {
                    var_kinds[pname] = ValKind::FRONTIER;
                } else if (ptype.rfind("(vec ", 0) == 0) {
                    var_kinds[pname] = ValKind::VEC;
                } else {
                    var_kinds[pname] = ValKind::SCALAR;
                }
                continue;
            }
            if (low.rfind("collect ", 0) == 0) {
                std::string rest = trim_str(line.substr(8));
                while (!rest.empty() && rest.back() == ';') rest = trim_str(rest.substr(0, rest.size() - 1));
                std::istringstream css(rest);
                css >> explicit_collect_var;
                if (css >> explicit_collect_mode) {
                    if (!explicit_collect_mode.empty() && explicit_collect_mode[0] != ':') {
                        explicit_collect_mode = ":" + explicit_collect_mode;
                    }
                }
                continue;
            }

            // Try ImpK v1 assignment forms first
            size_t eq = line.find('=');
            if (eq != std::string::npos && eq > 0 && (eq + 1 >= line.size() || line[eq + 1] != '=')) {
                std::string lhs = trim_str(line.substr(0, eq));
                if (lhs.find(':') == std::string::npos && lhs.find(' ') == std::string::npos &&
                    lhs.find('(') == std::string::npos) {
                    std::string v1_scm;
                    ValKind v1_kind = ValKind::VEC;
                    if (try_lower_v1_rhs(line.substr(eq + 1), v1_scm, v1_kind)) {
                        let_bindings.push_back("[" + lhs + " " + v1_scm + "]");
                        var_kinds[lhs] = v1_kind;
                        last_target = lhs;
                        last_kind = v1_kind;
                        continue;
                    }
                }
            }

            // Fallback to legacy single-statement parser (graph kernels, degree, topk)
            auto stmts = parse(line);
            for (const auto& s : stmts) {
                std::string rhs;
                ValKind kind = ValKind::VEC;
                switch (s.op_type) {
                    case ImpKOpType::ConnectedComponents: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(graph-kernel :cc " + quote_str(rel) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::KCore: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(graph-kernel :kcore " + quote_str(rel) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::KCoreFrontier: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        if (s.int_param1 > 65535u) {
                            throw std::runtime_error("PARSE_ERROR: kcore_frontier k out of u16 range");
                        }
                        rhs = "(graph-kernel :kcore-frontier " + quote_str(rel) + " " + std::to_string(s.int_param1) + ")";
                        kind = ValKind::FRONTIER;
                        break;
                    }
                    case ImpKOpType::Triangles: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(graph-kernel :triangles " + quote_str(rel) + ")";
                        kind = ValKind::SCALAR;
                        break;
                    }
                    case ImpKOpType::TrianglesVec: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(graph-kernel :triangles-vec " + quote_str(rel) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::BfsLevels:
                    case ImpKOpType::BfsParent: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        if (s.int_param1 > 65535u) {
                            throw std::runtime_error("PARSE_ERROR: bfs max_depth out of u16 range");
                        }
                        std::string gk = (s.op_type == ImpKOpType::BfsParent) ? ":bfs-parent" : ":bfs-levels";
                        rhs = "(graph-kernel " + gk + " " + quote_str(rel) + " " + resolve_seed(s, dom) +
                              (s.int_param1 > 0u ? (" " + std::to_string(s.int_param1)) : "") + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::SsspDelta: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(graph-kernel :sssp-delta " + quote_str(rel) + " " + resolve_seed(s, dom) +
                              (!s.vector_var2.empty() ? (" " + quote_str(s.vector_var2)) : "") + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::PageRankPull: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        if (s.int_param1 > 65535u) {
                            throw std::runtime_error("PARSE_ERROR: pagerank_pull iters out of u16 range");
                        }
                        rhs = "(graph-kernel :pagerank-pull " + quote_str(rel) + " " +
                              resolve_scalar_f64(s.vector_var1, s.scalar_param) + " " + std::to_string(s.int_param1) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::Scc: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(graph-kernel :scc " + quote_str(rel) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::TopoSort: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(graph-kernel :topo-sort " + quote_str(rel) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::Lpa: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        if (s.int_param1 > 65535u) {
                            throw std::runtime_error("PARSE_ERROR: lpa iters out of u16 range");
                        }
                        rhs = "(graph-kernel :lpa " + quote_str(rel) + " " + std::to_string(s.int_param1) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::MsfBoruvka: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(graph-kernel :msf-boruvka " + quote_str(rel) +
                              (!s.vector_var2.empty() ? (" " + quote_str(s.vector_var2)) : "") + ")";
                        kind = ValKind::SCALAR;
                        break;
                    }
                    case ImpKOpType::PprAcl: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        if (s.int_param1 > 12u) {
                            throw std::runtime_error("PARSE_ERROR: ppr_acl eps_exp must be in [0, 12]");
                        }
                        rhs = "(graph-kernel :ppr-acl " + quote_str(rel) + " " + resolve_seed(s, dom) + " " +
                              resolve_scalar_f64(s.vector_var2, s.scalar_param) + " " + std::to_string(s.int_param1) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::LinkPredCn:
                    case ImpKOpType::LinkPredJaccard: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        std::string gk = (s.op_type == ImpKOpType::LinkPredJaccard) ? ":link-pred-jaccard" : ":link-pred-cn";
                        rhs = "(graph-kernel " + gk + " " + quote_str(rel) + " " + resolve_node_id(s) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::DegreeNorm: {
                        auto [rel, dom] = resolve_rel(s.matrix_var);
                        rhs = "(degree :fwd " + quote_str(rel) + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    case ImpKOpType::TopK: {
                        rhs = "(top-k :desc " + std::to_string(s.top_k) + " " + s.vector_var1 + ")";
                        kind = ValKind::VEC;
                        break;
                    }
                    default:
                        throw std::runtime_error("PARSE_ERROR: ImpK op not supported in v0.11 lower_to_impscm");
                }
                let_bindings.push_back("[" + s.target_var + " " + rhs + "]");
                var_kinds[s.target_var] = kind;
                last_target = s.target_var;
                last_kind = kind;
            }
        }

        if (last_target.empty() && explicit_collect_var.empty()) {
            throw std::runtime_error("PARSE_ERROR: ImpK script produced no output");
        }
        std::string target_var = !explicit_collect_var.empty() ? explicit_collect_var : last_target;
        ValKind target_kind = var_kinds.count(target_var) ? var_kinds[target_var] : last_kind;
        std::string mode = !explicit_collect_mode.empty()
                               ? explicit_collect_mode
                               : ((target_kind == ValKind::FRONTIER) ? ":frontier-bitset"
                                  : (target_kind == ValKind::VEC)    ? ":vec"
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
