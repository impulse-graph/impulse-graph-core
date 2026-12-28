/**
 * @file impulse_datalog.hpp
 * @brief Zero-Dependency C++20 Datalog (ImpLog) Frontend Compiler, Stratification Validator & Fixpoint Rewriter.
 *
 * Translates declarative Datalog logic rules, ReBAC security policies, and recursive transitive closures
 * directly into ImpScheme S-Expressions and optimized ImpulseVM pipelines.
 */

#ifndef IMPULSE_DATALOG_HPP
#define IMPULSE_DATALOG_HPP

#include "impulse_compiler.hpp"
#include "impulse_graph.h"
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <set>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>

namespace impulse::datalog {

struct DependencyEdge {
    std::string from;
    std::string to;
    bool is_negated{false};
};

class StratificationValidator {
public:
    static constexpr size_t MAX_PARSE_DEPTH = 256;

    static bool validate(const std::vector<DependencyEdge>& edges, std::string& error_msg) {
        std::vector<std::string> nodes;
        std::unordered_map<std::string, size_t> node_id;
        auto get_id = [&](const std::string& name) -> size_t {
            auto it = node_id.find(name);
            if (it != node_id.end()) return it->second;
            size_t id = nodes.size();
            node_id[name] = id;
            nodes.push_back(name);
            return id;
        };

        std::vector<std::vector<size_t>> adj;
        for (const auto& edge : edges) {
            size_t u = get_id(edge.from);
            size_t v = get_id(edge.to);
            if (adj.size() < nodes.size()) adj.resize(nodes.size());
            adj[u].push_back(v);
        }

        const size_t n = nodes.size();
        if (adj.size() < n) adj.resize(n);
        std::vector<int> index(n, -1);
        std::vector<int> lowlink(n, 0);
        std::vector<int> comp_id(n, -1);
        std::vector<uint8_t> on_stack(n, 0);
        std::vector<size_t> tarjan_stack;
        int cur_index = 0;
        int num_comps = 0;

        // Iterative Tarjan SCC — O(V + E) time, zero recursion-depth risk
        struct Frame { size_t u; size_t edge_i; };
        std::vector<Frame> call_stack;
        for (size_t start = 0; start < n; ++start) {
            if (index[start] != -1) continue;
            index[start] = lowlink[start] = cur_index++;
            tarjan_stack.push_back(start);
            on_stack[start] = 1;
            call_stack.push_back({start, 0});

            while (!call_stack.empty()) {
                auto& f = call_stack.back();
                if (f.edge_i < adj[f.u].size()) {
                    size_t w = adj[f.u][f.edge_i++];
                    if (index[w] == -1) {
                        index[w] = lowlink[w] = cur_index++;
                        tarjan_stack.push_back(w);
                        on_stack[w] = 1;
                        call_stack.push_back({w, 0});
                    } else if (on_stack[w]) {
                        lowlink[f.u] = std::min(lowlink[f.u], index[w]);
                    }
                } else {
                    size_t u = f.u;
                    call_stack.pop_back();
                    if (!call_stack.empty()) {
                        size_t parent = call_stack.back().u;
                        lowlink[parent] = std::min(lowlink[parent], lowlink[u]);
                    }
                    if (lowlink[u] == index[u]) {
                        int cid = num_comps++;
                        while (true) {
                            size_t w = tarjan_stack.back();
                            tarjan_stack.pop_back();
                            on_stack[w] = 0;
                            comp_id[w] = cid;
                            if (w == u) break;
                        }
                    }
                }
            }
        }

        // Stratifiable iff no SCC contains a negated internal edge
        for (const auto& edge : edges) {
            if (edge.is_negated) {
                size_t u = node_id[edge.from];
                size_t v = node_id[edge.to];
                if (comp_id[u] == comp_id[v]) {
                    error_msg = "Non-stratifiable negation cycle detected involving predicate: " + edge.from;
                    return false;
                }
            }
        }
        return true;
    }

    static bool is_recursive(const std::string& predicate, const std::vector<DependencyEdge>& edges) {
        std::unordered_map<std::string, std::vector<std::string>> adj;
        for (const auto& e : edges) {
            if (!e.is_negated) {
                adj[e.from].push_back(e.to);
            }
        }
        std::unordered_set<std::string> visited;
        std::vector<std::string> stack;
        auto it = adj.find(predicate);
        if (it != adj.end()) {
            stack = it->second;
        }
        while (!stack.empty()) {
            std::string cur = stack.back();
            stack.pop_back();
            if (cur == predicate) {
                return true;
            }
            if (visited.insert(cur).second) {
                auto nit = adj.find(cur);
                if (nit != adj.end()) {
                    for (const auto& nxt : nit->second) {
                        stack.push_back(nxt);
                    }
                }
            }
        }
        return false;
    }
};

class MagicSetsTransformation {
public:
    static std::pair<std::string, std::string> transform_query(const std::string& predicate, const std::string& bound_val) {
        std::string magic_name = "m_" + predicate + "_b";
        std::string magic_ast = "(magic:seed " + magic_name + " \"" + bound_val + "\")";
        return {magic_name, magic_ast};
    }

    static std::pair<std::string, std::shared_ptr<impulse::compiler::ScmLaneInitSeeds>> transform_multi_seed(
        const std::string& predicate,
        const std::vector<uint64_t>& seeds,
        uint16_t seed_reg = 0,
        uint8_t width_flag = 0)
    {
        std::string magic_name = "m_" + predicate + "_lanes";
        auto node = impulse::compiler::ScmLaneInitSeeds::from_inline_seeds(seeds, seed_reg, width_flag);
        return {magic_name, node};
    }

    static std::shared_ptr<impulse::compiler::ScmLaneInitSeeds> transform_multi_seed(
        const std::vector<uint64_t>& seeds,
        uint16_t seed_reg = 0,
        uint8_t width_flag = 0)
    {
        return impulse::compiler::ScmLaneInitSeeds::from_inline_seeds(seeds, seed_reg, width_flag);
    }

    static std::unordered_set<std::string> compute_reachable_predicates(
        const std::string& query_predicate,
        const std::vector<DependencyEdge>& edges)
    {
        std::unordered_set<std::string> reachable;
        if (query_predicate.empty()) return reachable;
        std::vector<std::string> queue;
        reachable.insert(query_predicate);
        queue.push_back(query_predicate);
        while (!queue.empty()) {
            std::string cur = queue.back();
            queue.pop_back();
            for (const auto& edge : edges) {
                if (edge.from == cur && reachable.insert(edge.to).second) {
                    queue.push_back(edge.to);
                }
            }
        }
        return reachable;
    }
};

class DatalogParser {
public:
    struct ParsedAtom {
        std::string predicate;
        std::vector<std::string> args;
        bool negated{false};
        bool reverse_direction{false};
    };

    struct ParsedRule {
        std::string head_predicate;
        std::vector<std::string> head_args;
        std::vector<ParsedAtom> body;
    };

    static std::shared_ptr<impulse::compiler::ScmProgram> parse(const std::string& source) {
        return compile_internal(source, {}, {}, 0, {});
    }

    static std::shared_ptr<impulse::compiler::ScmProgram> parse_multi_seed(
        const std::string& source,
        const std::vector<uint64_t>& seeds)
    {
        return compile_internal(source, seeds, {}, 0, {});
    }

    static std::shared_ptr<impulse::compiler::ScmProgram> parse_groups(
        const std::string& source,
        const std::vector<uint64_t>& node_group_pairs,
        uint16_t num_groups)
    {
        return compile_internal(source, {}, node_group_pairs, num_groups, {});
    }

    static std::shared_ptr<impulse::compiler::ScmProgram> parse_allow_deny_split(
        const std::string& source,
        const std::vector<uint64_t>& allow_seeds,
        const std::vector<uint64_t>& deny_seeds)
    {
        size_t half = std::max(allow_seeds.size(), deny_seeds.size());
        if (half == 0 || half > 32) {
            throw std::invalid_argument("Allow/deny split requires between 1 and 32 lanes per half");
        }
        std::vector<uint64_t> combined;
        combined.reserve(half * 2);
        for (size_t i = 0; i < half; ++i) {
            combined.push_back(i < allow_seeds.size() ? allow_seeds[i] : 0ULL);
        }
        for (size_t i = 0; i < half; ++i) {
            combined.push_back(i < deny_seeds.size() ? deny_seeds[i] : 0ULL);
        }
        auto base = compile_internal(source, combined, {}, 0, {});
        std::vector<impulse::compiler::AstPtr> steps;
        for (const auto& st : base->steps) {
            if (st->kind() == impulse::compiler::NodeKind::COLLECT) {
                steps.push_back(impulse::compiler::ScmLanePruneMask::allow_deny_split(static_cast<uint16_t>(half)));
            }
            steps.push_back(st);
        }
        return std::make_shared<impulse::compiler::ScmProgram>(std::move(steps));
    }

private:
    static std::string trim_str(const std::string& s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return "";
        size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    static std::string strip_inline_comment(const std::string& line) {
        std::string out = line;
        size_t slash = out.find("//");
        if (slash != std::string::npos) out = out.substr(0, slash);
        size_t pct = out.find('%');
        if (pct != std::string::npos) out = out.substr(0, pct);
        return out;
    }

    static std::vector<std::string> split_top_level_atoms(const std::string& body) {
        std::vector<std::string> out;
        int depth = 0;
        size_t start = 0;
        for (size_t i = 0; i < body.size(); ++i) {
            char c = body[i];
            if (c == '(') depth++;
            else if (c == ')') depth = std::max(0, depth - 1);
            else if (c == ',' && depth == 0) {
                std::string token = trim_str(body.substr(start, i - start));
                if (!token.empty()) out.push_back(token);
                start = i + 1;
            }
        }
        if (start < body.size()) {
            std::string token = trim_str(body.substr(start));
            if (!token.empty()) out.push_back(token);
        }
        return out;
    }

    static ParsedAtom parse_atom(const std::string& raw) {
        std::string t = trim_str(raw);
        bool neg = false;
        if (t.starts_with("!")) {
            neg = true;
            t = trim_str(t.substr(1));
        } else if (t.starts_with("not ") || t.starts_with("not\t") || t.starts_with("NOT ") || t.starts_with("NOT\t")) {
            neg = true;
            t = trim_str(t.substr(4));
        }

        bool rev = false;
        if (t.starts_with("^") || t.starts_with("~")) {
            rev = true;
            t = trim_str(t.substr(1));
        }

        size_t lp = t.find('(');
        size_t rp = t.rfind(')');
        std::string pred;
        std::vector<std::string> args;
        if (lp != std::string::npos) {
            pred = trim_str(t.substr(0, lp));
            if (rp != std::string::npos && rp > lp + 1) {
                std::string arg_str = t.substr(lp + 1, rp - lp - 1);
                std::istringstream as(arg_str);
                std::string tok;
                while (std::getline(as, tok, ',')) {
                    std::string clean = trim_str(tok);
                    if (!clean.empty()) args.push_back(clean);
                }
            }
        } else {
            pred = trim_str(t);
        }
        pred.erase(std::remove_if(pred.begin(), pred.end(), ::isspace), pred.end());
        return {pred, args, neg, rev};
    }

    static bool try_parse_u64(const std::string& tok, uint64_t& out) {
        std::string clean = trim_str(tok);
        if (clean.empty()) return false;
        for (char c : clean) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        }
        out = std::stoull(clean);
        return true;
    }

    static void parse_fact_or_directive(
        const std::string& line,
        std::vector<uint64_t>& seeds,
        std::vector<uint64_t>& group_pairs,
        std::vector<uint64_t>& deny_nodes,
        uint16_t& allow_deny_half)
    {
        std::string s = line;
        while (!s.empty() && (s.back() == '.' || std::isspace(static_cast<unsigned char>(s.back())))) {
            s.pop_back();
        }
        if (!s.empty() && s.front() == '.') {
            s = trim_str(s.substr(1));
        }
        if (s.empty()) return;

        ParsedAtom atom = parse_atom(s);
        std::string lower_pred = atom.predicate;
        std::transform(lower_pred.begin(), lower_pred.end(), lower_pred.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (lower_pred == "seed" || lower_pred == "seeds") {
            for (const auto& a : atom.args) {
                uint64_t v = 0;
                if (try_parse_u64(a, v)) seeds.push_back(v);
            }
        } else if (lower_pred == "group" || lower_pred == "groups") {
            if (atom.args.size() >= 2) {
                uint64_t u = 0, g = 0;
                if (try_parse_u64(atom.args[0], u) && try_parse_u64(atom.args[1], g)) {
                    group_pairs.push_back(u);
                    group_pairs.push_back(g);
                }
            }
        } else if (lower_pred == "denied" || lower_pred == "deny") {
            for (const auto& a : atom.args) {
                uint64_t v = 0;
                if (try_parse_u64(a, v)) deny_nodes.push_back(v);
            }
        } else if (lower_pred == "rebac_allow_deny" || lower_pred == "allow_deny_split") {
            if (!atom.args.empty()) {
                uint64_t v = 0;
                if (try_parse_u64(atom.args[0], v)) allow_deny_half = static_cast<uint16_t>(v);
            }
        }
    }

    static std::shared_ptr<impulse::compiler::ScmProgram> compile_internal(
        const std::string& source,
        const std::vector<uint64_t>& explicit_seeds,
        const std::vector<uint64_t>& explicit_group_pairs,
        uint16_t explicit_num_groups,
        const std::vector<uint64_t>& explicit_deny_nodes)
    {
        std::vector<uint64_t> seeds = explicit_seeds;
        std::vector<uint64_t> group_pairs = explicit_group_pairs;
        std::vector<uint64_t> deny_nodes = explicit_deny_nodes;
        uint16_t allow_deny_half = 0;

        std::vector<ParsedRule> rules;
        std::vector<DependencyEdge> edges;

        std::istringstream stream(source);
        std::string raw_line;
        while (std::getline(stream, raw_line)) {
            std::string trimmed = trim_str(strip_inline_comment(raw_line));
            if (trimmed.empty() || trimmed.starts_with("//") || trimmed.starts_with("%") ||
                trimmed.starts_with("#") || trimmed.starts_with(".decl") || trimmed.starts_with("?-")) {
                continue;
            }

            size_t arrow_pos = trimmed.find(":-");
            if (arrow_pos == std::string::npos) {
                parse_fact_or_directive(trimmed, seeds, group_pairs, deny_nodes, allow_deny_half);
                continue;
            }

            std::string head_str = trim_str(trimmed.substr(0, arrow_pos));
            std::string body_str = trim_str(trimmed.substr(arrow_pos + 2));
            while (!body_str.empty() && (body_str.back() == '.' || std::isspace(static_cast<unsigned char>(body_str.back())))) {
                body_str.pop_back();
            }

            ParsedAtom head_atom = parse_atom(head_str);
            if (head_atom.predicate.empty()) continue;

            auto raw_terms = split_top_level_atoms(body_str);
            std::vector<ParsedAtom> body_atoms;
            for (const auto& rt : raw_terms) {
                ParsedAtom atom = parse_atom(rt);
                if (!atom.predicate.empty()) {
                    body_atoms.push_back(atom);
                    edges.push_back({head_atom.predicate, atom.predicate, atom.negated});
                }
            }
            rules.push_back({head_atom.predicate, head_atom.args, std::move(body_atoms)});
        }

        std::string strat_err;
        if (!StratificationValidator::validate(edges, strat_err)) {
            throw std::runtime_error("Datalog Stratification Error: " + strat_err);
        }

        uint16_t max_group_plus_one = explicit_num_groups;
        for (size_t i = 1; i < group_pairs.size(); i += 2) {
            uint16_t g1 = static_cast<uint16_t>(group_pairs[i] + 1);
            if (g1 > max_group_plus_one) max_group_plus_one = g1;
        }
        bool multi_lane = !seeds.empty() || !group_pairs.empty() || allow_deny_half > 0;

        std::unordered_map<std::string, std::vector<ParsedRule>> rules_by_head;
        std::vector<std::string> head_order;
        for (const auto& r : rules) {
            if (rules_by_head.find(r.head_predicate) == rules_by_head.end()) {
                head_order.push_back(r.head_predicate);
            }
            rules_by_head[r.head_predicate].push_back(r);
        }

        std::unordered_set<std::string> recursive_preds;
        for (const auto& hp : head_order) {
            if (StratificationValidator::is_recursive(hp, edges)) {
                recursive_preds.insert(hp);
            }
        }

        std::vector<impulse::compiler::AstPtr> steps;
        if (!group_pairs.empty()) {
            steps.push_back(impulse::compiler::ScmLaneInitGroups::from_inline_pairs(
                group_pairs, std::max<uint16_t>(1, max_group_plus_one)));
        } else if (!seeds.empty() || allow_deny_half > 0) {
            steps.push_back(impulse::compiler::ScmLaneInitSeeds::from_inline_seeds(seeds));
        }

        std::unordered_set<std::string> emitted_recursive_rels;
        std::vector<std::string> negated_preds;

        for (const auto& rule : rules) {
            bool rule_is_recursive = recursive_preds.count(rule.head_predicate) > 0;
            for (const auto& atom : rule.body) {
                if (atom.negated) {
                    negated_preds.push_back(atom.predicate);
                    continue;
                }
                if (atom.predicate == rule.head_predicate) {
                    continue;
                }
                if (rules_by_head.count(atom.predicate) > 0 && recursive_preds.count(atom.predicate) == 0) {
                    // Derived non-recursive IDB predicate already expanded by its own rule
                    continue;
                }
                auto dir = atom.reverse_direction
                    ? impulse::compiler::WalkDirection::REVERSE_CSC
                    : impulse::compiler::WalkDirection::FORWARD_CSR;

                if (multi_lane) {
                    if (!rule_is_recursive || emitted_recursive_rels.insert(atom.predicate).second) {
                        steps.push_back(std::make_shared<impulse::compiler::ScmLaneWalk>(
                            atom.predicate, -1, dir, rule_is_recursive, rule_is_recursive ? 0x04 : 0x00));
                    }
                } else {
                    if (rule_is_recursive) {
                        if (emitted_recursive_rels.insert(atom.predicate).second) {
                            auto inner_walk = (dir == impulse::compiler::WalkDirection::REVERSE_CSC)
                                ? impulse::compiler::ScmWalk::reverse(atom.predicate)
                                : impulse::compiler::ScmWalk::forward(atom.predicate);
                            steps.push_back(std::make_shared<impulse::compiler::ScmFixpoint>(
                                impulse::compiler::ScmProgram::of(inner_walk)));
                        }
                    } else {
                        auto w = (dir == impulse::compiler::WalkDirection::REVERSE_CSC)
                            ? impulse::compiler::ScmWalk::reverse(atom.predicate)
                            : impulse::compiler::ScmWalk::forward(atom.predicate);
                        steps.push_back(w);
                    }
                }
            }
        }

        if (multi_lane) {
            if (allow_deny_half > 0) {
                steps.push_back(impulse::compiler::ScmLanePruneMask::allow_deny_split(allow_deny_half));
            } else if (!deny_nodes.empty()) {
                steps.push_back(impulse::compiler::ScmLanePruneMask::from_inline_deny(deny_nodes));
            } else if (!negated_preds.empty()) {
                steps.push_back(impulse::compiler::ScmLanePruneMask::from_register(0, 0));
            }
        } else if (!negated_preds.empty()) {
            if (steps.empty()) {
                steps.push_back(impulse::compiler::ScmWalk::forward("default"));
            }
            impulse::compiler::AstPtr pos_node = (steps.size() == 1)
                ? steps[0]
                : std::make_shared<impulse::compiler::ScmProgram>(steps);
            steps.clear();
            for (const auto& neg_pred : negated_preds) {
                pos_node = impulse::compiler::ScmSetOp::diff(
                    pos_node, impulse::compiler::ScmWalk::forward(neg_pred));
            }
            steps.push_back(pos_node);
        }

        if (steps.empty()) {
            steps.push_back(impulse::compiler::ScmWalk::forward("default"));
        }
        steps.push_back(impulse::compiler::ScmCollect::bitset());
        IMPULSE_ASSERT(!steps.empty());
        IMPULSE_AUDIT_ASSERT(steps.back()->kind() == impulse::compiler::NodeKind::COLLECT);
        return std::make_shared<impulse::compiler::ScmProgram>(steps);
    }

public:
    /**
     * ImpLog v1 -> ImpScheme v0.11 SSA IR lowerer (Monadic / Bound-Seed Graph-Datalog).
     * Supports multi-line rules, .decl schema validation, .seed/.denied/?- goals,
     * stratified negation (rule-scoped set-diff), disjunction (set-union), converging
     * joins (set-intersect), automatic :fwd/:rev direction inference from variable order,
     * self-recursion (walk :transitive*), mutual recursion (fixpoint-multi), and node
     * attribute comparisons.
     */
    static std::string lower_to_impscm(const std::string& source, const impulse_snapshot_t* snapshot,
                                       bool statement_seed_mode = false) {
        auto trim = [](const std::string& s) -> std::string {
            size_t a = 0, b = s.size();
            while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
            while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
            return s.substr(a, b - a);
        };
        auto strip_comment = [](const std::string& line) -> std::string {
            bool in_str = false;
            bool escaped = false;
            for (size_t i = 0; i < line.size(); ++i) {
                char c = line[i];
                if (in_str) {
                    if (escaped) escaped = false;
                    else if (c == '\\') escaped = true;
                    else if (c == '"') in_str = false;
                } else {
                    if (c == '"') in_str = true;
                    else if (c == '%' || c == '#') return line.substr(0, i);
                    else if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') return line.substr(0, i);
                }
            }
            return line;
        };
        auto q = [](const std::string& s) -> std::string {
            std::string out = "\"";
            for (char c : s) {
                if (c == '\\' || c == '"') out.push_back('\\');
                out.push_back(c);
            }
            out.push_back('"');
            return out;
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
        auto normalize_param = [&](const std::string& tok) -> std::string {
            if (tok.size() < 2 || (tok[0] != '$' && tok[0] != '@')) {
                throw std::runtime_error("PARSE_ERROR: invalid parameter name '" + tok + "'");
            }
            std::string body = tok.substr(1);
            if (!is_valid_ident(body)) {
                throw std::runtime_error("PARSE_ERROR: invalid parameter identifier '" + tok + "'");
            }
            return "$" + body;
        };
        auto parse_i64_strict = [&](const std::string& tok, const char* ctx_label) -> int64_t {
            if (tok.empty()) throw std::runtime_error(std::string("PARSE_ERROR: empty integer in ") + ctx_label);
            size_t idx = 0;
            int64_t val = 0;
            try {
                val = std::stoll(tok, &idx, 10);
            } catch (...) {
                throw std::runtime_error(std::string("PARSE_ERROR: invalid integer '") + tok + "' in " + ctx_label);
            }
            if (idx != tok.size()) {
                throw std::runtime_error(std::string("PARSE_ERROR: trailing chars in integer '") + tok + "' in " + ctx_label);
            }
            return val;
        };
        auto try_parse_i64 = [](const std::string& tok, int64_t& out) -> bool {
            if (tok.empty()) return false;
            size_t i = (tok[0] == '-' || tok[0] == '+') ? 1u : 0u;
            if (i == tok.size()) return false;
            for (; i < tok.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(tok[i]))) return false;
            }
            try {
                size_t idx = 0;
                out = std::stoll(tok, &idx, 10);
                return idx == tok.size();
            } catch (...) {
                return false;
            }
        };

        // 1. Collect snapshot metadata (domains, relations, and node attribute types for comparison $param inference)
        struct SnapRel { std::string name; std::string src_dom; std::string tgt_dom; };
        std::unordered_map<std::string, SnapRel> rels_by_name;
        std::unordered_set<std::string> dom_names;
        std::unordered_map<std::string, uint64_t> dom_cards;
        std::unordered_map<std::string, std::unordered_map<std::string, std::string>> dom_attr_scm_types;
        if (snapshot) {
            uint16_t dc = impulse_snapshot_domain_count(snapshot);
            for (uint16_t d = 0; d < dc; ++d) {
                impulse_domain_catalog_entry_t de{};
                const char* dname = nullptr;
                if (impulse_snapshot_get_domain_entry(snapshot, d, &de, &dname) != IMPULSE_OK || !dname) continue;
                dom_names.insert(dname);
                dom_cards[dname] = de.node_count;
                uint16_t ac = impulse_snapshot_get_domain_attribute_count(snapshot, d);
                for (uint16_t a = 0; a < ac; ++a) {
                    impulse_attribute_descriptor_t ad{};
                    const char* aname = nullptr;
                    if (impulse_snapshot_get_domain_attribute_descriptor(snapshot, d, a, &ad, &aname) != IMPULSE_OK || !aname) continue;
                    uint16_t prec = 0; uint8_t scale = 0;
                    std::string sty = "i64";
                    if (impulse_snapshot_get_domain_attribute_decimal64_meta(snapshot, d, a, &prec, &scale) == IMPULSE_OK && prec > 0) {
                        sty = "(decimal " + std::to_string(prec) + " " + std::to_string(scale) + ")";
                    } else if (ad.dimension > 1u) {
                        sty = "embedding";
                    } else {
                        uint8_t base = static_cast<uint8_t>(ad.type_code & 0x7Fu);
                        switch (base) {
                            case 0x05u: case 0x06u: case 0x07u: sty = "f64"; break;
                            case 0x08u: case 0x09u: case 0x11u: case 0x12u: case 0x13u: case 0x14u: sty = "u64"; break;
                            case 0x0Au: case 0x0Bu: sty = "str"; break;
                            case 0x0Fu: sty = "bool"; break;
                            default: sty = "i64"; break;
                        }
                    }
                    dom_attr_scm_types[dname][aname] = sty;
                }
            }
            uint16_t dc_cnt = impulse_snapshot_domain_count(snapshot);
            auto lookup_dom_name_by_id = [&](uint16_t dom_id) -> const char* {
                for (uint16_t di = 0; di < dc_cnt; ++di) {
                    impulse_domain_catalog_entry_t de{};
                    const char* dn = nullptr;
                    if (impulse_snapshot_get_domain_entry(snapshot, di, &de, &dn) == IMPULSE_OK &&
                        de.domain_id == dom_id && dn) {
                        return dn;
                    }
                }
                return nullptr;
            };
            uint16_t rc = impulse_snapshot_relation_count(snapshot);
            for (uint16_t r = 0; r < rc; ++r) {
                impulse_relation_directory_entry_t re{};
                if (impulse_snapshot_get_relation_entry(snapshot, r, &re) != IMPULSE_OK) continue;
                const char* sname = lookup_dom_name_by_id(re.src_domain_id);
                const char* tname = lookup_dom_name_by_id(re.tgt_domain_id);
                const char* rname = nullptr;
                if (!sname || !tname) continue;
                dom_names.insert(sname);
                dom_names.insert(tname);
                std::string rn;
                if (impulse_snapshot_get_relation_name(snapshot, r, &rname) == IMPULSE_OK && rname && rname[0] != '\0') {
                    rn = rname;
                } else {
                    std::string mkey = "relation." + std::to_string(r) + ".name";
                    char mbuf[256] = {0};
                    if (impulse_snapshot_get_metadata(snapshot, mkey.c_str(), mbuf, sizeof(mbuf)) == IMPULSE_OK && mbuf[0] != '\0') {
                        rn = mbuf;
                    } else {
                        rn = "rel_" + std::to_string(re.relation_id);
                    }
                }
                rels_by_name[rn] = {rn, sname, tname};
                std::string rel_alias = "rel_" + std::to_string(re.relation_id);
                if (rels_by_name.find(rel_alias) == rels_by_name.end()) {
                    rels_by_name[rel_alias] = {rn, sname, tname};
                }
            }
        }

        // 2. Split into logical statements (multi-line rules AND multiple '.'-terminated statements per line)
        std::vector<std::string> stmts;
        {
            std::istringstream iss(source);
            std::string line, cur;
            int depth = 0;
            bool in_str = false;
            bool escaped = false;
            auto flush_line_chunks = [&](const std::string& text) {
                for (size_t i = 0; i < text.size(); ++i) {
                    char c = text[i];
                    if (in_str) {
                        cur.push_back(c);
                        if (escaped) escaped = false;
                        else if (c == '\\') escaped = true;
                        else if (c == '"') in_str = false;
                        continue;
                    }
                    if (c == '"') {
                        in_str = true;
                        cur.push_back(c);
                        continue;
                    }
                    if (c == '(') ++depth;
                    else if (c == ')' && depth > 0) --depth;
                    // Statement-terminating '.' at depth 0 (not leading directive, decimal .5, or attr var.attr)
                    if (c == '.' && depth == 0) {
                        std::string cur_trimmed = trim(cur);
                        bool is_directive_dot = cur_trimmed.empty();
                        bool prev_is_id_or_dig = !cur.empty() &&
                            (std::isalnum(static_cast<unsigned char>(cur.back())) || cur.back() == '_');
                        bool next_is_digit = (i + 1 < text.size()) &&
                            std::isdigit(static_cast<unsigned char>(text[i + 1]));
                        bool next_is_id_or_dig = (i + 1 < text.size()) &&
                            (std::isalnum(static_cast<unsigned char>(text[i + 1])) || text[i + 1] == '_');
                        if (!is_directive_dot && !next_is_digit && !(prev_is_id_or_dig && next_is_id_or_dig)) {
                            cur.push_back(c);
                            std::string s = trim(cur);
                            if (!s.empty()) stmts.push_back(std::move(s));
                            cur.clear();
                            continue;
                        }
                    }
                    cur.push_back(c);
                }
                std::string t = trim(cur);
                if (!t.empty() && !in_str && depth == 0) {
                    bool is_rule_pending_dot = (t.find(":-") != std::string::npos && t.back() != '.');
                    bool cont = is_rule_pending_dot || t.back() == ',' || t.back() == ';' ||
                                (t.size() >= 2 && t.substr(t.size() - 2) == ":-");
                    if (!cont) {
                        stmts.push_back(std::move(t));
                        cur.clear();
                    } else {
                        cur.push_back(' ');
                    }
                } else if (!cur.empty()) {
                    cur.push_back(' ');
                }
            };
            while (std::getline(iss, line)) {
                std::string t = trim(strip_comment(line));
                if (t.empty()) continue;
                if (cur.empty() && t.size() >= 2 && t[0] == ':' && t[1] == '-' &&
                    !stmts.empty() && stmts.back().find(":-") == std::string::npos &&
                    stmts.back().back() != '.') {
                    cur = std::move(stmts.back());
                    stmts.pop_back();
                    cur.push_back(' ');
                }
                flush_line_chunks(t);
            }
            if (in_str) throw std::runtime_error("PARSE_ERROR: unterminated string literal in ImpLog");
            std::string rem = trim(cur);
            if (!rem.empty()) stmts.push_back(std::move(rem));
        }

        struct V1Atom {
            std::string pred;
            std::vector<std::string> args;
            bool negated = false;
            bool explicit_rev = false;
        };
        struct V1Cmp {
            std::string lhs;
            std::string op;
            std::string rhs;
        };
        struct V1Rule {
            std::string head;
            std::vector<std::string> head_args;
            std::vector<V1Atom> body;
            std::vector<V1Cmp> cmps;
        };

        auto split_top_level = [&](const std::string& s, char sep) -> std::vector<std::string> {
            std::vector<std::string> parts;
            std::string cur;
            int depth = 0;
            bool in_str = false;
            bool escaped = false;
            for (size_t i = 0; i < s.size(); ++i) {
                char c = s[i];
                if (in_str) {
                    cur.push_back(c);
                    if (escaped) escaped = false;
                    else if (c == '\\') escaped = true;
                    else if (c == '"') in_str = false;
                    continue;
                }
                if (c == '"') {
                    in_str = true;
                    cur.push_back(c);
                    continue;
                }
                if (c == '(') ++depth;
                else if (c == ')' && depth > 0) --depth;
                else if (c == sep && depth == 0) {
                    parts.push_back(trim(cur));
                    cur.clear();
                    continue;
                }
                cur.push_back(c);
            }
            if (!trim(cur).empty()) parts.push_back(trim(cur));
            return parts;
        };

        auto parse_v1_atom = [&](std::string raw, bool allow_transpose = true) -> V1Atom {
            raw = trim(raw);
            V1Atom a{};
            if (!raw.empty() && raw[0] == '!') {
                a.negated = true;
                raw = trim(raw.substr(1));
            } else if (raw.size() > 3 &&
                       std::tolower(static_cast<unsigned char>(raw[0])) == 'n' &&
                       std::tolower(static_cast<unsigned char>(raw[1])) == 'o' &&
                       std::tolower(static_cast<unsigned char>(raw[2])) == 't' &&
                       std::isspace(static_cast<unsigned char>(raw[3]))) {
                a.negated = true;
                raw = trim(raw.substr(4));
            }
            if (!raw.empty() && (raw[0] == '^' || raw[0] == '~')) {
                a.explicit_rev = true;
                raw = trim(raw.substr(1));
            }
            size_t lp = raw.find('(');
            size_t rp = raw.rfind(')');
            if (lp == std::string::npos || rp == std::string::npos || rp < lp || rp + 1 != raw.size()) {
                throw std::runtime_error("PARSE_ERROR: malformed ImpLog atom '" + raw + "'");
            }
            a.pred = trim(raw.substr(0, lp));
            if (a.pred.size() > 2 && a.pred.substr(a.pred.size() - 2) == "^T") {
                a.explicit_rev = true;
                a.pred = a.pred.substr(0, a.pred.size() - 2);
            } else if (allow_transpose && a.pred.size() > 4 && a.pred.substr(a.pred.size() - 4) == "_rev" &&
                       rels_by_name.find(a.pred) == rels_by_name.end()) {
                std::string base_rel = a.pred.substr(0, a.pred.size() - 4);
                if (rels_by_name.find(base_rel) != rels_by_name.end()) {
                    a.explicit_rev = true;
                    a.pred = std::move(base_rel);
                }
            }
            if (!is_valid_ident(a.pred)) {
                throw std::runtime_error("PARSE_ERROR: invalid predicate identifier '" + a.pred + "'");
            }
            std::string inner = trim(raw.substr(lp + 1, rp - lp - 1));
            if (!inner.empty()) {
                a.args = split_top_level(inner, ',');
            }
            return a;
        };

        auto try_parse_cmp = [&](const std::string& term, V1Cmp& out) -> bool {
            static const char* kOps[] = {"==", "!=", ">=", "<=", ">", "<", "="};
            bool in_str = false;
            bool escaped = false;
            int depth = 0;
            for (size_t i = 0; i < term.size(); ++i) {
                char c = term[i];
                if (in_str) {
                    if (escaped) escaped = false;
                    else if (c == '\\') escaped = true;
                    else if (c == '"') in_str = false;
                    continue;
                }
                if (c == '"') { in_str = true; continue; }
                if (c == '(') ++depth;
                else if (c == ')' && depth > 0) --depth;
                else if (depth == 0) {
                    for (const char* op : kOps) {
                        size_t olen = std::strlen(op);
                        if (i + olen <= term.size() && term.compare(i, olen, op) == 0) {
                            out.lhs = trim(term.substr(0, i));
                            out.op = op;
                            out.rhs = trim(term.substr(i + olen));
                            return !out.lhs.empty() && !out.rhs.empty();
                        }
                    }
                }
            }
            return false;
        };

        std::vector<V1Rule> rules;
        std::vector<int64_t> seeds;
        std::vector<int64_t> directive_seeds;
        std::vector<int64_t> deny_nodes;
        std::string query_target;
        size_t query_goal_arity = 0;
        bool has_query_goal = false;
        bool has_goal_seed_lit = false;
        int64_t goal_seed_lit = 0;
        std::string goal_seed_param;
        bool has_unary_goal_filter = false;
        int64_t unary_goal_filter_id = 0;
        std::string unary_goal_filter_param;
        bool has_explicit_seed_directive = false;

        for (const std::string& stmt : stmts) {
            if (stmt.empty()) continue;
            if (stmt.rfind(".decl", 0) == 0) {
                if (snapshot) {
                    std::string rest = trim(stmt.substr(5));
                    while (!rest.empty() && rest.back() == '.') rest.pop_back();
                    size_t lp = rest.find('('), rp = rest.rfind(')');
                    if (lp == std::string::npos || rp == std::string::npos || rp < lp)
                        throw std::runtime_error("PARSE_ERROR: malformed .decl '" + stmt + "'");
                    std::string rn = trim(rest.substr(0, lp));
                    auto parts = split_top_level(rest.substr(lp + 1, rp - lp - 1), ',');
                    auto rit = rels_by_name.find(rn);
                    if (rit != rels_by_name.end() && parts.size() >= 2) {
                        auto check_dom = [&](const std::string& p, const std::string& exp_d) {
                            size_t col = p.find(':');
                            if (col != std::string::npos) {
                                std::string d = trim(p.substr(col + 1));
                                if (!d.empty() && d != exp_d)
                                    throw std::runtime_error("DOMAIN_MISMATCH: .decl '" + rn + "' domain '" + d + "' != '" + exp_d + "'");
                            }
                        };
                        check_dom(parts[0], rit->second.src_dom);
                        check_dom(parts[1], rit->second.tgt_dom);
                    }
                }
                continue;
            }
            if (stmt.rfind("?-", 0) == 0) {
                if (has_query_goal) {
                    throw std::runtime_error("PARSE_ERROR: duplicate query goal ('?-') in ImpLog program");
                }
                has_query_goal = true;
                std::string qstr = trim(stmt.substr(2));
                while (!qstr.empty() && qstr.back() == '.') qstr.pop_back();
                V1Atom qa = parse_v1_atom(qstr, false);
                if (qa.negated || qa.explicit_rev) {
                    throw std::runtime_error("PARSE_ERROR: negated or transposed query goal '" + qstr + "' is not allowed");
                }
                query_target = qa.pred;
                query_goal_arity = qa.args.size();
                if (qa.args.empty() || qa.args.size() > 2) {
                    throw std::runtime_error("UNSUPPORTED_DATALOG_FRAGMENT: goal '" + qa.pred +
                                             "' arity " + std::to_string(qa.args.size()) + " outside 1..2");
                }
                if (qa.args.size() == 2 && qa.args[0] == qa.args[1] && qa.args[0] != "_") {
                    throw std::runtime_error(
                        "UNSUPPORTED_DATALOG_FRAGMENT: repeated variable '" + qa.args[0] +
                        "' in query goal '" + qa.pred + "(" + qa.args[0] + ", " + qa.args[1] + ")'");
                }
                for (size_t ai = 0; ai < qa.args.size(); ++ai) {
                    const auto& arg = qa.args[ai];
                    if (arg.empty()) continue;
                    int64_t lit_id = 0;
                    const bool is_param = (arg[0] == '$' || arg[0] == '@');
                    const bool is_int = try_parse_i64(arg, lit_id);
                    if (is_param || is_int) {
                        if (is_int && lit_id < 0) {
                            throw std::runtime_error(
                                "PARSE_ERROR: negative node ID '" + arg + "' in query goal '" + qa.pred + "'");
                        }
                        if (is_param && !is_valid_ident(arg.substr(1))) {
                            throw std::runtime_error(
                                "PARSE_ERROR: invalid parameter '" + arg + "' in query goal '" + qa.pred + "'");
                        }
                        if (qa.args.size() == 1) {
                            // Unary goal constant/param filters the resulting unary frontier (NOT an input seed)
                            has_unary_goal_filter = true;
                            if (is_param) unary_goal_filter_param = normalize_param(arg);
                            else unary_goal_filter_id = lit_id;
                        } else {
                            if (ai == 1) {
                                throw std::runtime_error(
                                    "UNSUPPORTED_DATALOG_FRAGMENT: goal binding on 2nd argument ('" + arg +
                                    "') is not supported; bind the 1st argument (source seed)");
                            }
                            if (is_param) {
                                goal_seed_param = normalize_param(arg);
                            } else {
                                has_goal_seed_lit = true;
                                goal_seed_lit = lit_id;
                            }
                        }
                    } else if (arg != "_" && !is_valid_ident(arg)) {
                        throw std::runtime_error(
                            "UNSUPPORTED_DATALOG_FRAGMENT: unsupported constant '" + arg +
                            "' in query goal '" + qa.pred +
                            "' (expected variable, non-negative integer ID, or $param)");
                    }
                }
                continue;
            }
            if (stmt.rfind(".seed(", 0) == 0) {
                if (has_explicit_seed_directive) {
                    throw std::runtime_error("PARSE_ERROR: duplicate .seed(...) directive in ImpLog program");
                }
                size_t lp = stmt.find('('), rp = stmt.rfind(')');
                if (lp == std::string::npos || rp == std::string::npos || rp <= lp) {
                    throw std::runtime_error("PARSE_ERROR: malformed .seed directive '" + stmt + "'");
                }
                has_explicit_seed_directive = true;
                directive_seeds.clear();
                for (const auto& tok : split_top_level(stmt.substr(lp + 1, rp - lp - 1), ',')) {
                    if (!tok.empty()) {
                        int64_t sid = parse_i64_strict(tok, ".seed");
                        if (sid < 0) {
                            throw std::runtime_error("PARSE_ERROR: negative node ID '" + tok + "' in .seed directive");
                        }
                        directive_seeds.push_back(sid);
                    }
                }
                if (directive_seeds.empty()) {
                    throw std::runtime_error("PARSE_ERROR: .seed() directive requires at least one node ID");
                }
                continue;
            }
            if (stmt.rfind(".denied(", 0) == 0) {
                size_t lp = stmt.find('('), rp = stmt.rfind(')');
                if (lp == std::string::npos || rp == std::string::npos || rp <= lp) {
                    throw std::runtime_error("PARSE_ERROR: malformed .denied directive '" + stmt + "'");
                }
                for (const auto& tok : split_top_level(stmt.substr(lp + 1, rp - lp - 1), ',')) {
                    if (!tok.empty()) {
                        int64_t did = parse_i64_strict(tok, ".denied");
                        if (did < 0) {
                            throw std::runtime_error("PARSE_ERROR: negative node ID '" + tok + "' in .denied directive");
                        }
                        deny_nodes.push_back(did);
                    }
                }
                continue;
            }
            size_t arrow = stmt.find(":-");
            if (arrow == std::string::npos) {
                throw std::runtime_error("PARSE_ERROR: expected rule ':-' or directive in '" + stmt + "'");
            }
            std::string hstr = trim(stmt.substr(0, arrow));
            std::string bstr = trim(stmt.substr(arrow + 2));
            while (!bstr.empty() && (bstr.back() == '.' || std::isspace(static_cast<unsigned char>(bstr.back())))) {
                bstr.pop_back();
            }
            V1Atom ha = parse_v1_atom(hstr, false);
            if (ha.negated || ha.explicit_rev) {
                throw std::runtime_error("PARSE_ERROR: negated or transposed rule head '" + hstr + "'");
            }
            if (ha.args.empty() || ha.args.size() > 2) {
                throw std::runtime_error("UNSUPPORTED_DATALOG_FRAGMENT: IDB head '" + ha.pred + "' (arity " +
                                         std::to_string(ha.args.size()) + ") outside monadic/bound-seed fragment (arity 1..2)");
            }
            for (const auto& harg : ha.args) {
                if (harg == "_" || !is_valid_ident(harg)) {
                    throw std::runtime_error("UNSUPPORTED_DATALOG_FRAGMENT: invalid head argument '" + harg +
                                             "' in rule head '" + ha.pred + "' (expected variable identifier)");
                }
            }
            if (ha.args.size() == 2 && ha.args[0] == ha.args[1]) {
                throw std::runtime_error("UNSUPPORTED_DATALOG_FRAGMENT: repeated head variable '" + ha.args[0] +
                                         "' in rule head '" + ha.pred + "(" + ha.args[0] + ", " + ha.args[1] + ")'");
            }
            // Support ';' disjunction by expanding into separate rules
            for (const auto& branch : split_top_level(bstr, ';')) {
                V1Rule r{};
                r.head = ha.pred;
                r.head_args = ha.args;
                for (const auto& term : split_top_level(branch, ',')) {
                    if (term.empty()) continue;
                    V1Cmp cmp{};
                    if (try_parse_cmp(term, cmp)) {
                        r.cmps.push_back(cmp);
                    } else {
                        r.body.push_back(parse_v1_atom(term));
                    }
                }
                if (r.body.empty()) throw std::runtime_error("PARSE_ERROR: empty rule body for '" + ha.pred + "'");
                rules.push_back(std::move(r));
            }
        }
        if (rules.empty()) throw std::runtime_error("PARSE_ERROR: no Datalog rules found");

        // Order-independent reconciliation of .seed(...) directive vs ?- goal seed
        if (has_explicit_seed_directive) {
            if (!goal_seed_param.empty() ||
                (has_goal_seed_lit && (directive_seeds.size() != 1u || directive_seeds[0] != goal_seed_lit))) {
                throw std::runtime_error(
                    "PARSE_ERROR: conflicting seed in both .seed(...) directive and query goal '" + query_target + "'");
            }
            seeds = directive_seeds;
        } else if (has_goal_seed_lit) {
            seeds.push_back(goal_seed_lit);
        }

        // 3. Stratification validation across all rules
        std::vector<DependencyEdge> dep_edges;
        std::map<std::string, std::vector<V1Rule>> rules_by_head;
        std::unordered_map<std::string, size_t> idb_arity;
        for (const auto& r : rules) {
            auto ait = idb_arity.find(r.head);
            if (ait == idb_arity.end()) {
                idb_arity[r.head] = r.head_args.size();
            } else if (ait->second != r.head_args.size()) {
                throw std::runtime_error("PARSE_ERROR: conflicting arities for IDB predicate '" + r.head +
                                         "' (" + std::to_string(ait->second) + " vs " +
                                         std::to_string(r.head_args.size()) + ")");
            }
            rules_by_head[r.head].push_back(r);
            for (const auto& a : r.body) dep_edges.push_back({r.head, a.pred, a.negated});
        }
        std::string strat_err;
        if (!StratificationValidator::validate(dep_edges, strat_err)) {
            throw std::runtime_error("STRATIFICATION_ERROR: " + strat_err);
        }
        std::string target_pred = !query_target.empty() ? query_target : rules.back().head;
        if (rules_by_head.find(target_pred) == rules_by_head.end()) {
            throw std::runtime_error("PARSE_ERROR: query target predicate '" + target_pred + "' is undefined");
        }
        if (!query_target.empty() && query_goal_arity != idb_arity[target_pred]) {
            throw std::runtime_error("PARSE_ERROR: query goal '" + target_pred + "' arity (" +
                                     std::to_string(query_goal_arity) + ") does not match predicate definition (" +
                                     std::to_string(idb_arity[target_pred]) + ")");
        }
        const bool target_is_binary = (idb_arity[target_pred] == 2);

        // Reachable IDB predicates from target_pred
        std::set<std::string> reachable;
        {
            std::vector<std::string> st{target_pred};
            while (!st.empty()) {
                std::string cur = st.back(); st.pop_back();
                if (!reachable.insert(cur).second) continue;
                for (const auto& e : dep_edges) {
                    if (e.from == cur && rules_by_head.count(e.to)) st.push_back(e.to);
                }
            }
        }

        // Iterative Tarjan SCC on reachable IDB predicates (dependencies emitted first, zero recursion limit)
        std::vector<std::vector<std::string>> sccs;
        {
            std::vector<std::string> rnodes(reachable.begin(), reachable.end());
            std::unordered_map<std::string, size_t> r_id;
            for (size_t i = 0; i < rnodes.size(); ++i) r_id[rnodes[i]] = i;
            std::vector<std::vector<size_t>> radj(rnodes.size());
            for (const auto& e : dep_edges) {
                auto fi = r_id.find(e.from);
                auto ti = r_id.find(e.to);
                if (fi != r_id.end() && ti != r_id.end()) {
                    radj[fi->second].push_back(ti->second);
                }
            }
            const size_t rn = rnodes.size();
            std::vector<int> idx(rn, -1), low(rn, 0);
            std::vector<uint8_t> on_st(rn, 0);
            std::vector<size_t> st;
            int next_idx = 0;
            struct Frame { size_t u; size_t ei; };
            std::vector<Frame> call_st;
            for (size_t start = 0; start < rn; ++start) {
                if (idx[start] != -1) continue;
                idx[start] = low[start] = next_idx++;
                st.push_back(start);
                on_st[start] = 1;
                call_st.push_back({start, 0});
                while (!call_st.empty()) {
                    auto& f = call_st.back();
                    if (f.ei < radj[f.u].size()) {
                        size_t w = radj[f.u][f.ei++];
                        if (idx[w] == -1) {
                            idx[w] = low[w] = next_idx++;
                            st.push_back(w);
                            on_st[w] = 1;
                            call_st.push_back({w, 0});
                        } else if (on_st[w]) {
                            low[f.u] = std::min(low[f.u], idx[w]);
                        }
                    } else {
                        size_t u = f.u;
                        call_st.pop_back();
                        if (!call_st.empty()) {
                            size_t parent = call_st.back().u;
                            low[parent] = std::min(low[parent], low[u]);
                        }
                        if (low[u] == idx[u]) {
                            std::vector<std::string> comp;
                            while (true) {
                                size_t w = st.back(); st.pop_back();
                                on_st[w] = 0;
                                comp.push_back(rnodes[w]);
                                if (w == u) break;
                            }
                            sccs.push_back(std::move(comp));
                        }
                    }
                }
            }
        }

        // 4. Lower SCCs to ImpScheme v0.11
        struct LF { std::string var{}; std::string dom{}; std::string src_dom{}; };
        std::vector<std::pair<std::string, std::string>> params;
        std::unordered_map<std::string, std::string> param_type_map;
        std::vector<std::string> let_binds;
        std::unordered_map<std::string, LF> idb_map;
        int tmp_id = 0;

        auto register_param = [&](const std::string& pname, const std::string& ptype) {
            auto pit = param_type_map.find(pname);
            if (pit == param_type_map.end()) {
                param_type_map[pname] = ptype;
                params.push_back({pname, ptype});
            } else if (pit->second != ptype) {
                throw std::runtime_error("DOMAIN_MISMATCH: conflicting types for parameter '" + pname +
                                         "' (" + pit->second + " vs " + ptype + ")");
            }
        };

        auto fresh = [&](const std::string& pfx) { return "__" + pfx + std::to_string(++tmp_id); };
        auto emit_bind = [&](std::vector<std::string>& binds, const std::string& pfx, const std::string& expr) {
            std::string v = fresh(pfx);
            binds.push_back("[" + v + " " + expr + "]");
            return v;
        };
        std::string seeded_dom;
        auto check_seed_dom = [&](const std::string& dom) {
            if (!seeded_dom.empty() && seeded_dom != dom) {
                throw std::runtime_error(
                    "DOMAIN_MISMATCH: dense seed cannot be applied to multiple distinct domains ('" +
                    seeded_dom + "' vs '" + dom + "')");
            }
            seeded_dom = dom;
        };
        auto make_seed = [&](std::vector<std::string>& binds, const std::string& dom) -> std::string {
            if (!goal_seed_param.empty()) {
                check_seed_dom(dom);
                register_param(goal_seed_param, "(id " + q(dom) + ")");
                return emit_bind(binds, "seed", "(seed " + q(dom) + " " + goal_seed_param + ")");
            }
            if (!seeds.empty()) {
                check_seed_dom(dom);
                std::ostringstream ss;
                ss << "(seed " << q(dom);
                for (int64_t id : seeds) ss << " " << id;
                ss << ")";
                return emit_bind(binds, "seed", ss.str());
            }
            if (statement_seed_mode && query_target.empty()) {
                check_seed_dom(dom);
                const std::string sp = "$seeds";
                register_param(sp, "(frontier " + q(dom) + ")");
                return sp;
            }
            return emit_bind(binds, "all", "(domain-all " + q(dom) + ")");
        };
        auto flip_cmp_str = [](const std::string& op) -> std::string {
            if (op == "<") return ">";
            if (op == "<=") return ">=";
            if (op == ">") return "<";
            if (op == ">=") return "<=";
            return op;
        };
        auto validate_cmp_rhs = [&](const std::string& raw_rhs, const std::string& dom_name, const std::string& attr_name) -> std::string {
            std::string r = trim(raw_rhs);
            if (r.empty()) throw std::runtime_error("PARSE_ERROR: empty comparison RHS in ImpLog");
            {
                auto dit = dom_attr_scm_types.find(dom_name);
                if (dit != dom_attr_scm_types.end()) {
                    auto ait = dit->second.find(attr_name);
                    if (ait != dit->second.end() && ait->second == "embedding" && r != "null") {
                        throw std::runtime_error("TYPE_MISMATCH: embedding attribute '" + attr_name +
                                                 "' cannot be compared as a scalar in ImpLog");
                    }
                }
            }
            if (r[0] == '$' || r[0] == '@') {
                std::string np = normalize_param(r);
                std::string ptype = "i64";
                auto dit = dom_attr_scm_types.find(dom_name);
                if (dit != dom_attr_scm_types.end()) {
                    auto ait = dit->second.find(attr_name);
                    if (ait != dit->second.end()) ptype = ait->second;
                }
                register_param(np, ptype);
                return np;
            }
            if (r == "true" || r == "false" || r == "null") return r;
            if (r.size() >= 2 && r.front() == '"' && r.back() == '"') {
                // Reject unescaped internal quotes or trailing unescaped backslash (prevents S-expr injection)
                bool esc = false;
                for (size_t i = 1; i + 1 < r.size(); ++i) {
                    if (esc) { esc = false; continue; }
                    if (r[i] == '\\') { esc = true; continue; }
                    if (r[i] == '"') {
                        throw std::runtime_error("PARSE_ERROR: unescaped quote inside string literal in ImpLog");
                    }
                }
                if (esc) {
                    throw std::runtime_error("PARSE_ERROR: unterminated escape in string literal in ImpLog");
                }
                return r;
            }
            // Numeric literal check (int or float)
            size_t pos = 0;
            if (r[0] == '-' || r[0] == '+') pos = 1;
            bool has_digit = false, has_dot = false, has_exp = false;
            for (; pos < r.size(); ++pos) {
                char c = r[pos];
                if (std::isdigit(static_cast<unsigned char>(c))) has_digit = true;
                else if (c == '.' && !has_dot && !has_exp) has_dot = true;
                else if ((c == 'e' || c == 'E') && has_digit && !has_exp) {
                    has_exp = true;
                    has_digit = false;
                    if (pos + 1 < r.size() && (r[pos + 1] == '+' || r[pos + 1] == '-')) ++pos;
                } else {
                    throw std::runtime_error("PARSE_ERROR: invalid comparison literal '" + r + "' in ImpLog");
                }
            }
            if (!has_digit) throw std::runtime_error("PARSE_ERROR: invalid comparison literal '" + r + "' in ImpLog");
            return r;
        };

        auto lower_single_rule = [&](const V1Rule& rule, std::vector<std::string>& binds,
                                     const std::unordered_map<std::string, LF>& cur_idb,
                                     const std::set<std::string>& active_scc) -> LF {
            std::vector<V1Atom> pos_atoms;
            std::vector<V1Atom> neg_atoms;
            size_t scc_refs = 0;
            for (const auto& a : rule.body) {
                for (const auto& arg : a.args) {
                    int64_t dummy_i = 0;
                    if (try_parse_i64(arg, dummy_i) ||
                        (!arg.empty() && (arg[0] == '$' || arg[0] == '@' || arg[0] == '"' || arg[0] == '\''))) {
                        throw std::runtime_error(
                            "UNSUPPORTED_DATALOG_FRAGMENT: constant/param '" + arg +
                            "' in rule body atom '" + a.pred + "' is not supported");
                    }
                    if (arg.empty() || (arg != "_" && !is_valid_ident(arg))) {
                        throw std::runtime_error(
                            "PARSE_ERROR: invalid argument '" + arg +
                            "' in rule body atom '" + a.pred + "'");
                    }
                }
                if (a.args.size() >= 2 && a.args[0] == a.args[1] && a.args[0] != "_") {
                    throw std::runtime_error(
                        "UNSUPPORTED_DATALOG_FRAGMENT: self-loop atom '" + a.pred + "(" + a.args[0] + ", " +
                        a.args[1] + ")' is not supported by frontier-set lowering");
                }
                if (a.negated) {
                    neg_atoms.push_back(a);
                } else {
                    if (active_scc.count(a.pred)) ++scc_refs;
                    pos_atoms.push_back(a);
                }
            }
            if (scc_refs > 1) {
                throw std::runtime_error(
                    "UNSUPPORTED_DATALOG_FRAGMENT: non-linear recursion in rule '" + rule.head +
                    "' (" + std::to_string(scc_refs) + " recursive body atoms)");
            }
            if (pos_atoms.empty()) {
                throw std::runtime_error("UNSUPPORTED_DATALOG_FRAGMENT: rule '" + rule.head + "' has no positive body atoms");
            }

            // Pre-parse comparisons and count variable references before atom ordering so named
            // single-use existential variables (var_ref_count <= 1) schedule identically to '_'.
            struct ParsedCmp { std::string vname; std::string attr; std::string sop; std::string rhs_raw; bool applied = false; };
            std::vector<ParsedCmp> pending_cmps;
            pending_cmps.reserve(rule.cmps.size());
            auto try_parse_var_attr = [&](const std::string& raw, std::string& out_v, std::string& out_a) -> bool {
                std::string s = trim(raw);
                if (s.empty() || s[0] == '"' || s[0] == '\'' || s[0] == '$' || s[0] == '@' ||
                    s[0] == '-' || s[0] == '+' || std::isdigit(static_cast<unsigned char>(s[0]))) {
                    return false;
                }
                size_t dot = s.find('.');
                if (dot == std::string::npos || s.find('.', dot + 1) != std::string::npos) return false;
                std::string v = trim(s.substr(0, dot));
                std::string a = trim(s.substr(dot + 1));
                if (!is_valid_ident(v) || !is_valid_ident(a)) return false;
                out_v = std::move(v);
                out_a = std::move(a);
                return true;
            };
            for (const auto& c : rule.cmps) {
                std::string lv, la, rv, ra;
                const bool l_is_va = try_parse_var_attr(c.lhs, lv, la);
                const bool r_is_va = try_parse_var_attr(c.rhs, rv, ra);
                ParsedCmp pc{};
                if (l_is_va && !r_is_va) {
                    pc.vname = std::move(lv);
                    pc.attr = std::move(la);
                    pc.sop = (c.op == "==") ? "=" : c.op;
                    pc.rhs_raw = c.rhs;
                } else if (r_is_va && !l_is_va) {
                    pc.vname = std::move(rv);
                    pc.attr = std::move(ra);
                    pc.sop = flip_cmp_str((c.op == "==") ? "=" : c.op);
                    pc.rhs_raw = c.lhs;
                } else {
                    throw std::runtime_error(
                        "UNSUPPORTED_DATALOG_FRAGMENT: unsupported comparison '" + c.lhs + " " + c.op + " " + c.rhs +
                        "' (expected var.attr op literal/$param)");
                }
                pending_cmps.push_back(std::move(pc));
            }
            std::vector<bool> neg_applied(neg_atoms.size(), false);

            // Count references to each variable across head, body, negations, and comparisons to detect existential-only vars
            std::unordered_map<std::string, int> var_ref_count;
            for (const auto& ha : rule.head_args) if (ha != "_") var_ref_count[ha]++;
            for (const auto& pa : pos_atoms) for (const auto& av : pa.args) if (av != "_") var_ref_count[av]++;
            for (const auto& na : neg_atoms) for (const auto& av : na.args) if (av != "_") var_ref_count[av]++;
            for (const auto& pc : pending_cmps) if (!pc.vname.empty()) var_ref_count[pc.vname]++;

            // Reorder positive body atoms by variable connectivity:
            // 1) For unary heads, start with an IDB atom if present so s(Y) runs before NEXT(Y, Z).
            // 2) Prefer atoms that constrain ALREADY-known vars (all non-existential args in known_vars) before expanding new vars.
            std::vector<V1Atom> ordered;
            ordered.reserve(pos_atoms.size());
            std::vector<bool> used(pos_atoms.size(), false);
            std::unordered_set<std::string> known_vars;
            if (rule.head_args.size() == 2) known_vars.insert(rule.head_args[0]);

            auto atom_priority = [&](const V1Atom& a, bool any_known) -> int {
                bool touches = false;
                bool introduces_new = false;
                for (const auto& arg : a.args) {
                    if (arg == "_") continue;
                    if (known_vars.count(arg)) touches = true;
                    else if (var_ref_count[arg] > 1) introduces_new = true;
                }
                if (!any_known) {
                    return cur_idb.count(a.pred) ? 10 : 1;
                }
                if (!touches) return -1;
                if (!introduces_new) return cur_idb.count(a.pred) ? 40 : 30;
                return cur_idb.count(a.pred) ? 20 : 10;
            };

            for (size_t step = 0; step < pos_atoms.size(); ++step) {
                int pick = -1;
                int best_prio = -1;
                bool any_known = !known_vars.empty();
                for (size_t i = 0; i < pos_atoms.size(); ++i) {
                    if (used[i]) continue;
                    int pr = atom_priority(pos_atoms[i], any_known);
                    if (pr > best_prio) {
                        best_prio = pr;
                        pick = static_cast<int>(i);
                    }
                }
                if (pick < 0) {
                    if (step == 0) {
                        if (rule.head_args.size() == 2 && rule.head_args[0] != "_") {
                            throw std::runtime_error(
                                "UNSUPPORTED_DATALOG_FRAGMENT: unsafe binary rule '" + rule.head +
                                "' head source variable '" + rule.head_args[0] + "' does not appear in any positive body atom");
                        }
                        pick = 0;
                    } else {
                        throw std::runtime_error(
                            "UNSUPPORTED_DATALOG_FRAGMENT: disconnected join in rule '" + rule.head + "'");
                    }
                }
                used[pick] = true;
                ordered.push_back(pos_atoms[pick]);
                for (const auto& arg : pos_atoms[pick].args) {
                    if (arg != "_") known_vars.insert(arg);
                }
            }

            std::unordered_map<std::string, LF> var_frontiers;
            std::unordered_set<std::string> consumed_vars;
            std::string rule_src_dom;
            LF last_f{};

            auto check_or_set_src_dom = [&](const std::string& d, const char* ctx) {
                if (rule.head_args.size() == 2 && !d.empty()) {
                    if (rule_src_dom.empty()) {
                        rule_src_dom = d;
                    } else if (rule_src_dom != d) {
                        throw std::runtime_error(
                            std::string("DOMAIN_MISMATCH: conflicting source domains '") + rule_src_dom +
                            "' vs '" + d + "' in binary rule '" + rule.head + "' (" + ctx + ")");
                    }
                }
            };

            const bool head_src_is_singleton =
                (rule.head_args.size() == 2) &&
                (!goal_seed_param.empty() || seeds.size() == 1);

            auto is_singleton_var = [&](const std::string& v) -> bool {
                return head_src_is_singleton && v == rule.head_args[0];
            };

            auto check_not_consumed = [&](const std::string& v, const char* what) {
                if (consumed_vars.count(v)) {
                    throw std::runtime_error(
                        std::string("UNSUPPORTED_DATALOG_FRAGMENT: late ") + what + " constrains already-expanded variable '" +
                        v + "' in rule '" + rule.head + "'");
                }
            };

            auto is_avail = [&](const std::string& v) {
                return !v.empty() && v != "_" &&
                       (var_frontiers.count(v) > 0 ||
                        (rule.head_args.size() == 2 && v == rule.head_args[0]));
            };

            auto apply_ready_filters_and_negs = [&]() {
                bool progress = true;
                while (progress) {
                    progress = false;
                    for (auto& pc : pending_cmps) {
                        if (pc.applied || !var_frontiers.count(pc.vname)) continue;
                        check_not_consumed(pc.vname, "comparison");
                        LF target = var_frontiers[pc.vname];
                        std::string rhs_scm = validate_cmp_rhs(pc.rhs_raw, target.dom, pc.attr);
                        std::string fv = emit_bind(binds, "flt",
                            "(node-filter " + target.var + " " + q(pc.attr) + " " + pc.sop + " " + rhs_scm + ")");
                        LF updated{fv, target.dom};
                        var_frontiers[pc.vname] = updated;
                        if (last_f.var == target.var) last_f = updated;
                        pc.applied = true;
                        progress = true;
                    }
                    for (size_t ni = 0; ni < neg_atoms.size(); ++ni) {
                        if (neg_applied[ni]) continue;
                        const auto& na = neg_atoms[ni];
                        auto idb_it = cur_idb.find(na.pred);
                        std::string tv;
                        if (idb_it != cur_idb.end()) {
                            // Negated IDB: binary IDB targets arg[1] (arg[0] is head source); unary targets arg[0]
                            if (na.args.size() >= 2) tv = na.args[1];
                            else if (na.args.size() == 1) tv = na.args[0];
                        } else if (na.args.size() == 1) {
                            tv = na.args[0];
                        } else if (na.args.size() >= 2) {
                            // Wait until every rule-bound variable referenced by this negated EDB atom is available
                            bool waiting = false;
                            for (size_t ai = 0; ai < 2; ++ai) {
                                const std::string& av = na.args[ai];
                                if (av != "_" && known_vars.count(av) && !is_avail(av)) {
                                    waiting = true;
                                    break;
                                }
                            }
                            if (waiting) continue;
                            // Prefer an unconsumed bound variable so !B(Y, X) targets Y instead of consumed X
                            std::string pref = na.args[1];
                            std::string alt  = na.args[0];
                            if (var_frontiers.count(pref) && !consumed_vars.count(pref)) tv = pref;
                            else if (var_frontiers.count(alt) && !consumed_vars.count(alt)) tv = alt;
                            else if (var_frontiers.count(pref)) tv = pref;
                            else if (var_frontiers.count(alt)) tv = alt;
                        }
                        if (tv.empty() || !var_frontiers.count(tv)) continue;
                        check_not_consumed(tv, "negation");
                        LF target = var_frontiers[tv];
                        LF nf{};
                        if (idb_it != cur_idb.end()) {
                            if (na.explicit_rev) {
                                throw std::runtime_error(
                                    "UNSUPPORTED_DATALOG_FRAGMENT: transpose syntax on negated IDB predicate '" +
                                    na.pred + "' is not supported");
                            }
                            auto arit = idb_arity.find(na.pred);
                            if (arit != idb_arity.end() && na.args.size() != arit->second) {
                                throw std::runtime_error(
                                    "PARSE_ERROR: negated IDB '!" + na.pred + "' expects " +
                                    std::to_string(arit->second) + " arguments, got " + std::to_string(na.args.size()));
                            }
                            if (na.args.size() == 2) {
                                if (rule.head_args.size() != 2) {
                                    throw std::runtime_error(
                                        "UNSUPPORTED_DATALOG_FRAGMENT: negated binary IDB '!" + na.pred +
                                        "' inside unary rule '" + rule.head + "' is not supported");
                                }
                                if (na.args[0] != rule.head_args[0]) {
                                    throw std::runtime_error(
                                        "UNSUPPORTED_DATALOG_FRAGMENT: negated binary IDB '!" + na.pred +
                                        "' must bind 1st argument to rule head source '" + rule.head_args[0] + "'");
                                }
                                if (!is_singleton_var(rule.head_args[0])) {
                                    throw std::runtime_error(
                                        "UNSUPPORTED_DATALOG_FRAGMENT: negated binary IDB '!" + na.pred +
                                        "' requires a singleton source seed (multi-seed/unseeded subtraction is unsound)");
                                }
                                check_or_set_src_dom(idb_it->second.src_dom, "negated binary IDB");
                            }
                            nf = idb_it->second;
                        } else if (rels_by_name.count(na.pred)) {
                            if (na.args.size() != 2) {
                                throw std::runtime_error(
                                    "PARSE_ERROR: negated EDB relation '!" + na.pred + "' requires 2 arguments, got " +
                                    std::to_string(na.args.size()));
                            }
                            const SnapRel& sr = rels_by_name[na.pred];
                            bool arg_swapped = false;
                            std::string in_v;
                            if (na.args.size() >= 2) {
                                if (tv == na.args[0] && tv != na.args[1]) arg_swapped = true;
                                in_v = arg_swapped ? na.args[1] : na.args[0];
                            }
                            bool walk_rev = (arg_swapped != na.explicit_rev);
                            std::string in_dom = walk_rev ? sr.tgt_dom : sr.src_dom;
                            std::string out_dom = walk_rev ? sr.src_dom : sr.tgt_dom;
                            std::string nsrc;
                            if (in_v == tv && !tv.empty() && tv != "_") {
                                if (!is_singleton_var(tv)) {
                                    throw std::runtime_error(
                                        "UNSUPPORTED_DATALOG_FRAGMENT: negated self-loop '!" + na.pred + "(" + tv + ", " + tv +
                                        ")' over non-singleton frontier requires per-node edge correlation");
                                }
                                if (var_frontiers[tv].dom != in_dom) {
                                    throw std::runtime_error("DOMAIN_MISMATCH: negated relation '!" + na.pred + "' input domain mismatch");
                                }
                                nsrc = var_frontiers[tv].var;
                            } else if (!in_v.empty() && in_v != "_" && in_v != tv && var_frontiers.count(in_v)) {
                                if (!is_singleton_var(in_v)) {
                                    throw std::runtime_error(
                                        "UNSUPPORTED_DATALOG_FRAGMENT: negated relation '!" + na.pred +
                                        "' joining non-singleton variable '" + in_v + "' and '" + tv +
                                        "' requires pairwise edge correlation");
                                }
                                if (var_frontiers[in_v].dom != in_dom) {
                                    throw std::runtime_error("DOMAIN_MISMATCH: negated relation '!" + na.pred + "' input domain mismatch");
                                }
                                nsrc = var_frontiers[in_v].var;
                            } else if (!in_v.empty() && in_v != "_" && rule.head_args.size() == 2 && in_v == rule.head_args[0]) {
                                if (!is_singleton_var(in_v)) {
                                    throw std::runtime_error(
                                        "UNSUPPORTED_DATALOG_FRAGMENT: negated relation '!" + na.pred +
                                        "' requires singleton source seed for pairwise exclusion");
                                }
                                check_or_set_src_dom(in_dom, "negated relation");
                                nsrc = make_seed(binds, in_dom);
                            } else {
                                // Wildcard '_' or existential unbound source -> check across all nodes in in_dom!
                                nsrc = emit_bind(binds, "all", "(domain-all " + q(in_dom) + ")");
                            }
                            std::string nw = emit_bind(binds, "nw",
                                std::string("(walk ") + (walk_rev ? ":rev " : ":fwd ") + q(sr.name) + " " + nsrc + ")");
                            nf = {nw, out_dom};
                        } else {
                            throw std::runtime_error("SCHEMA_ERROR: unknown negated predicate '" + na.pred + "'");
                        }
                        if (nf.dom != target.dom) {
                            throw std::runtime_error("DOMAIN_MISMATCH: negated predicate '!" + na.pred + "' domain '" +
                                                     nf.dom + "' != target domain '" + target.dom + "'");
                        }
                        std::string dv = emit_bind(binds, "diff", "(set-diff " + target.var + " " + nf.var + ")");
                        LF updated{dv, target.dom};
                        var_frontiers[tv] = updated;
                        if (last_f.var == target.var) last_f = updated;
                        neg_applied[ni] = true;
                        progress = true;
                    }
                }
            };

            for (const auto& a : ordered) {
                auto idb_it = cur_idb.find(a.pred);
                if (idb_it != cur_idb.end()) {
                    if (a.explicit_rev) {
                        throw std::runtime_error(
                            "UNSUPPORTED_DATALOG_FRAGMENT: transpose syntax on IDB predicate '" +
                            a.pred + "' is not supported");
                    }
                    auto arit = idb_arity.find(a.pred);
                    if (arit != idb_arity.end() && a.args.size() != arit->second) {
                        throw std::runtime_error(
                            "PARSE_ERROR: IDB call '" + a.pred + "' expects " +
                            std::to_string(arit->second) + " arguments, got " + std::to_string(a.args.size()));
                    }
                    // Monadic slice soundness check: binary IDB body call must occur in a binary rule anchored to head source
                    if (a.args.size() == 2) {
                        if (rule.head_args.size() != 2) {
                            throw std::runtime_error(
                                "UNSUPPORTED_DATALOG_FRAGMENT: binary IDB call '" + a.pred + "(" + a.args[0] + ", " +
                                a.args[1] + ")' inside unary rule '" + rule.head + "' is not supported");
                        }
                        if (a.args[0] != rule.head_args[0]) {
                            throw std::runtime_error(
                                "UNSUPPORTED_DATALOG_FRAGMENT: binary IDB call '" + a.pred + "(" + a.args[0] + ", " +
                                a.args[1] + ")' must bind 1st argument to rule head source '" + rule.head_args[0] + "'");
                        }
                        check_or_set_src_dom(idb_it->second.src_dom, "binary IDB call");
                    }
                    LF lf = idb_it->second;
                    std::string out_v = a.args.empty() ? "" : a.args.back();
                    if (a.args.size() == 1 && rule.head_args.size() == 2 &&
                        out_v == rule.head_args[0] && !var_frontiers.count(out_v)) {
                        check_or_set_src_dom(lf.dom, "unary IDB");
                        var_frontiers[out_v] = {make_seed(binds, lf.dom), lf.dom};
                    }
                    if (!out_v.empty() && out_v != "_" && var_frontiers.count(out_v)) {
                        if (a.args.size() == 2 && rule.head_args.size() == 2 && !is_singleton_var(rule.head_args[0])) {
                            throw std::runtime_error(
                                "UNSUPPORTED_DATALOG_FRAGMENT: converging binary IDB join '" + a.pred +
                                "' requires a singleton source seed");
                        }
                        check_not_consumed(out_v, "IDB join");
                        if (var_frontiers[out_v].dom != lf.dom) {
                            throw std::runtime_error("DOMAIN_MISMATCH: incompatible domains on variable '" + out_v + "'");
                        }
                        std::string iv = emit_bind(binds, "inter", "(set-intersect " + var_frontiers[out_v].var + " " + lf.var + ")");
                        lf = {iv, lf.dom};
                    }
                    if (!out_v.empty() && out_v != "_") var_frontiers[out_v] = lf;
                    last_f = lf;
                    apply_ready_filters_and_negs();
                    continue;
                }
                auto rel_it = rels_by_name.find(a.pred);
                if (rel_it == rels_by_name.end()) {
                    throw std::runtime_error("SCHEMA_ERROR: unknown relation or predicate '" + a.pred + "'");
                }
                const SnapRel& sr = rel_it->second;
                if (a.args.size() != 2) {
                    throw std::runtime_error(
                        "PARSE_ERROR: EDB relation '" + a.pred + "' requires 2 arguments, got " +
                        std::to_string(a.args.size()));
                }
                bool arg_swapped = false;
                std::string in_var, out_var;
                {
                    const std::string& a0 = a.args[0];
                    const std::string& a1 = a.args[1];
                    // Separate argument-order reversal from explicit relation transposition (^R, ~R, R^T, R_rev)
                    if (var_frontiers.count(a1) && !var_frontiers.count(a0) &&
                        !(rule.head_args.size() == 2 && a0 == rule.head_args[0])) {
                        arg_swapped = true;
                    } else if (rule.head_args.size() == 2 &&
                               a1 == rule.head_args[0] && a0 != rule.head_args[0] && !var_frontiers.count(a0)) {
                        arg_swapped = true;
                    } else if (var_frontiers.count(a0) && var_frontiers.count(a1) &&
                               !is_singleton_var(a0) && is_singleton_var(a1)) {
                        arg_swapped = true;
                    } else if (rule.head_args.size() == 1 && ordered.size() == 1 &&
                               a0 == rule.head_args[0] && a1 != a0 && a1 != "_" &&
                               var_ref_count[a1] >= 2 && !has_explicit_seed_directive && seeds.empty() &&
                               !(statement_seed_mode && query_target.empty()) &&
                               !var_frontiers.count(a0)) {
                        arg_swapped = true;
                    }
                    in_var = arg_swapped ? a1 : a0;
                    out_var = arg_swapped ? a0 : a1;
                }
                bool walk_rev = (arg_swapped != a.explicit_rev);
                std::string in_dom = walk_rev ? sr.tgt_dom : sr.src_dom;
                std::string out_dom = walk_rev ? sr.src_dom : sr.tgt_dom;
                if (rule.head_args.size() == 2 && in_var == rule.head_args[0]) {
                    check_or_set_src_dom(in_dom, "relation");
                }

                // Only bind query/directive seeds to a binary rule's head source variable or a unary target's source.
                // Wildcards ('_'), existential helper variables, and unary helpers called from a binary query
                // must quantify over the entire domain via (domain-all ...).
                auto seed_or_all = [&](const std::string& v, const std::string& dom) -> std::string {
                    const bool use_seed =
                        !v.empty() && v != "_" &&
                        ((rule.head_args.size() == 2 && v == rule.head_args[0]) ||
                         (rule.head_args.size() == 1 && !target_is_binary));
                    return use_seed
                        ? make_seed(binds, dom)
                        : emit_bind(binds, "all", "(domain-all " + q(dom) + ")");
                };

                // Positive existential constraint on in_var (e.g. NEXT(V, _), NEXT(X, _), or dead side-branch E2(V, W)):
                // If in_var is not yet seeded (e.g. head source X at step 0), seed it first, then intersect with incident nodes!
                const bool out_is_existential_only =
                    !in_var.empty() && in_var != "_" &&
                    (out_var == "_" || (!out_var.empty() && var_ref_count[out_var] <= 1));
                if (out_is_existential_only) {
                    if (!var_frontiers.count(in_var)) {
                        std::string seeded = seed_or_all(in_var, in_dom);
                        var_frontiers[in_var] = {seeded, in_dom};
                        apply_ready_filters_and_negs();
                    }
                    check_not_consumed(in_var, "existential constraint");
                    if (var_frontiers[in_var].dom != in_dom) {
                        throw std::runtime_error("DOMAIN_MISMATCH: relation '" + sr.name + "' expects domain '" +
                                                 in_dom + "', got '" + var_frontiers[in_var].dom + "'");
                    }
                    std::string ex_all = emit_bind(binds, "all", "(domain-all " + q(out_dom) + ")");
                    std::string ex_w = emit_bind(binds, "ex",
                        std::string("(walk ") + (walk_rev ? ":fwd " : ":rev ") + q(sr.name) + " " + ex_all + ")");
                    std::string iv = emit_bind(binds, "inter",
                        "(set-intersect " + var_frontiers[in_var].var + " " + ex_w + ")");
                    LF updated{iv, in_dom};
                    if (last_f.var == var_frontiers[in_var].var) last_f = updated;
                    var_frontiers[in_var] = updated;
                    apply_ready_filters_and_negs();
                    continue;
                }

                if (!in_var.empty() && var_frontiers.count(in_var)) {
                    if (var_frontiers[in_var].dom != in_dom) {
                        throw std::runtime_error("DOMAIN_MISMATCH: relation '" + sr.name + "' expects domain '" +
                                                 in_dom + "', got '" + var_frontiers[in_var].dom + "'");
                    }
                } else {
                    std::string seeded = seed_or_all(in_var, in_dom);
                    if (!in_var.empty() && in_var != "_") {
                        var_frontiers[in_var] = {seeded, in_dom};
                        apply_ready_filters_and_negs();
                    } else {
                        // Anonymous '_' source: store transiently via local src_f
                        std::string walked = emit_bind(binds, "w",
                            std::string("(walk ") + (walk_rev ? ":rev " : ":fwd ") + q(sr.name) + " " + seeded + ")");
                        LF lf{walked, out_dom};
                        if (!out_var.empty() && out_var != "_" && var_frontiers.count(out_var)) {
                            check_not_consumed(out_var, "join");
                            if (var_frontiers[out_var].dom != out_dom) {
                                throw std::runtime_error("DOMAIN_MISMATCH: incompatible domains on variable '" + out_var + "'");
                            }
                            std::string iv = emit_bind(binds, "inter", "(set-intersect " + var_frontiers[out_var].var + " " + walked + ")");
                            lf = {iv, out_dom};
                        }
                        if (!out_var.empty() && out_var != "_") var_frontiers[out_var] = lf;
                        last_f = lf;
                        apply_ready_filters_and_negs();
                        continue;
                    }
                }
                const bool out_already_bound = (!out_var.empty() && out_var != "_" && var_frontiers.count(out_var) > 0);
                if (out_already_bound) {
                    if (!is_singleton_var(in_var)) {
                        throw std::runtime_error(
                            "UNSUPPORTED_DATALOG_FRAGMENT: converging join '" + sr.name + "(" + in_var + ", " +
                            out_var + ")' through non-singleton variable '" + in_var +
                            "' requires pairwise edge correlation");
                    }
                    check_not_consumed(out_var, "converging join");
                }
                std::string src_f = var_frontiers[in_var].var;
                if (!out_already_bound) {
                    consumed_vars.insert(in_var);
                }
                std::string walked = emit_bind(binds, "w",
                    std::string("(walk ") + (walk_rev ? ":rev " : ":fwd ") + q(sr.name) + " " + src_f + ")");
                LF lf{walked, out_dom};
                if (out_already_bound) {
                    if (var_frontiers[out_var].dom != out_dom) {
                        throw std::runtime_error("DOMAIN_MISMATCH: incompatible domains on variable '" + out_var + "'");
                    }
                    std::string iv = emit_bind(binds, "inter", "(set-intersect " + var_frontiers[out_var].var + " " + walked + ")");
                    lf = {iv, out_dom};
                }
                if (!out_var.empty() && out_var != "_") var_frontiers[out_var] = lf;
                last_f = lf;
                apply_ready_filters_and_negs();
            }

            // Verify all comparisons and negated atoms were applied
            for (const auto& pc : pending_cmps) {
                if (!pc.applied) {
                    throw std::runtime_error(
                        "UNSUPPORTED_DATALOG_FRAGMENT: comparison references unbound variable '" + pc.vname + "'");
                }
            }
            for (size_t ni = 0; ni < neg_atoms.size(); ++ni) {
                if (!neg_applied[ni]) {
                    throw std::runtime_error(
                        "UNSUPPORTED_DATALOG_FRAGMENT: negated atom '!" + neg_atoms[ni].pred +
                        "' does not constrain a bound variable");
                }
            }

            const std::string& hv = rule.head_args.back();
            if (!var_frontiers.count(hv)) {
                throw std::runtime_error(
                    "UNSUPPORTED_DATALOG_FRAGMENT: unsafe head variable '" + hv + "' in rule '" + rule.head + "'");
            }
            if (consumed_vars.count(hv)) {
                throw std::runtime_error(
                    "UNSUPPORTED_DATALOG_FRAGMENT: head variable '" + hv +
                    "' in rule '" + rule.head + "' was expanded into a multi-hop existential branch");
            }
            for (const auto& kv : var_frontiers) {
                if (kv.first != hv && !consumed_vars.count(kv.first)) {
                    throw std::runtime_error(
                        "UNSUPPORTED_DATALOG_FRAGMENT: auxiliary branch variable '" + kv.first +
                        "' in rule '" + rule.head + "' does not flow into head variable '" + hv + "'");
                }
            }
            LF res = var_frontiers[hv];
            res.src_dom = rule_src_dom;
            return res;
        };

        auto lower_pred_rules = [&](const std::vector<V1Rule>& prules, std::vector<std::string>& binds,
                                    const std::unordered_map<std::string, LF>& cur_idb,
                                    const std::set<std::string>& active_scc) -> LF {
            LF acc = lower_single_rule(prules[0], binds, cur_idb, active_scc);
            for (size_t i = 1; i < prules.size(); ++i) {
                LF nxt = lower_single_rule(prules[i], binds, cur_idb, active_scc);
                if (nxt.dom != acc.dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: disjunctive rules produce mismatched domains '" +
                                             acc.dom + "' vs '" + nxt.dom + "'");
                }
                if (!acc.src_dom.empty() && !nxt.src_dom.empty() && nxt.src_dom != acc.src_dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: disjunctive binary rules have mismatched source domains '" +
                                             acc.src_dom + "' vs '" + nxt.src_dom + "'");
                }
                std::string merged_src = !acc.src_dom.empty() ? acc.src_dom : nxt.src_dom;
                std::string uv = emit_bind(binds, "u", "(set-union " + acc.var + " " + nxt.var + ")");
                acc = {uv, acc.dom, merged_src};
            }
            return acc;
        };

        for (const auto& scc : sccs) {
            std::set<std::string> scc_set(scc.begin(), scc.end());
            if (scc.size() == 1) {
                const std::string& pred = scc[0];
                const auto& prules = rules_by_head[pred];
                bool self_rec = StratificationValidator::is_recursive(pred, dep_edges);
                if (!self_rec) {
                    idb_map[pred] = lower_pred_rules(prules, let_binds, idb_map, {});
                } else {
                    std::vector<V1Rule> base_rules, rec_rules;
                    for (const auto& r : prules) {
                        bool is_r = false;
                        for (const auto& a : r.body) if (a.pred == pred) is_r = true;
                        if (is_r) rec_rules.push_back(r);
                        else base_rules.push_back(r);
                    }
                    if (base_rules.empty()) {
                        throw std::runtime_error("PARSE_ERROR: recursive predicate '" + pred + "' has no base rule");
                    }
                    LF base_f = lower_pred_rules(base_rules, let_binds, idb_map, {});
                    // Fast path for left-recursive single endo-relation linear recursion -> walk :transitive*
                    bool used_tc_fast = false;
                    if (rec_rules.size() == 1 && rec_rules[0].body.size() == 2 && rec_rules[0].cmps.empty() &&
                        rec_rules[0].head_args.size() == 2) {
                        const auto& rr = rec_rules[0];
                        const V1Atom* rec_a = (rr.body[0].pred == pred) ? &rr.body[0]
                                            : ((rr.body[1].pred == pred) ? &rr.body[1] : nullptr);
                        const V1Atom* edb = (rec_a == &rr.body[0]) ? &rr.body[1] : &rr.body[0];
                        if (rec_a && !rec_a->negated && !rec_a->explicit_rev && edb->pred != pred && !edb->negated &&
                            rec_a->args.size() == 2 && edb->args.size() == 2 &&
                            rec_a->args[0] == rr.head_args[0] && rels_by_name.count(edb->pred)) {
                            const std::string& mid = rec_a->args[1];
                            const std::string& h0 = rr.head_args[0];
                            const std::string& h1 = rr.head_args[1];
                            const bool valid_mid = (h0 != h1 && h0 != "_" && h1 != "_" &&
                                                    is_valid_ident(mid) && mid != "_" && mid != h0 && mid != h1);
                            bool fwd_link = (valid_mid && edb->args[0] == mid && edb->args[1] == h1);
                            bool rev_link = (valid_mid && edb->args[1] == mid && edb->args[0] == h1);
                            if (fwd_link || rev_link) {
                                const SnapRel& sr = rels_by_name[edb->pred];
                                if (sr.src_dom == sr.tgt_dom && sr.src_dom == base_f.dom) {
                                    bool eff_rev = rev_link ? !edb->explicit_rev : edb->explicit_rev;
                                    std::string tv = emit_bind(let_binds, "tc",
                                        std::string("(walk ") + (eff_rev ? ":rev " : ":fwd ") +
                                        q(sr.name) + " " + base_f.var + " :transitive*)");
                                    idb_map[pred] = {tv, base_f.dom, base_f.src_dom};
                                    used_tc_fast = true;
                                }
                            }
                        }
                    }
                    if (used_tc_fast) continue;
                    // General single-predicate fixpoint loop
                    std::string lv = fresh("fp_" + pred);
                    std::unordered_map<std::string, LF> sub_idb = idb_map;
                    sub_idb[pred] = {lv, base_f.dom, base_f.src_dom};
                    std::vector<std::string> step_binds;
                    LF step_f = lower_pred_rules(rec_rules, step_binds, sub_idb, scc_set);
                    if (!base_f.src_dom.empty() && !step_f.src_dom.empty() && step_f.src_dom != base_f.src_dom) {
                        throw std::runtime_error("DOMAIN_MISMATCH: recursive rule source domain '" + step_f.src_dom +
                                                 "' != base rule source domain '" + base_f.src_dom + "'");
                    }
                    std::string uv = emit_bind(step_binds, "fpu", "(set-union " + lv + " " + step_f.var + ")");
                    uint64_t fp_bound = 1000ULL;
                    auto dcit = dom_cards.find(base_f.dom);
                    if (dcit != dom_cards.end() && dcit->second + 1ULL > fp_bound) {
                        fp_bound = dcit->second + 1ULL;
                    }
                    if (fp_bound > static_cast<uint64_t>(INT64_MAX)) fp_bound = static_cast<uint64_t>(INT64_MAX);
                    std::ostringstream sb;
                    sb << "(fixpoint (" << lv << " " << base_f.var << ") :max-iters " << fp_bound << " (let (";
                    for (size_t i = 0; i < step_binds.size(); ++i) {
                        if (i > 0) sb << " ";
                        sb << step_binds[i];
                    }
                    sb << ") " << uv << "))";
                    std::string res_v = emit_bind(let_binds, "fpres", sb.str());
                    idb_map[pred] = {res_v, base_f.dom, !base_f.src_dom.empty() ? base_f.src_dom : step_f.src_dom};
                }
            } else {
                // Mutually recursive SCC -> (fixpoint-multi ...)
                std::unordered_map<std::string, std::string> dom_by_p, src_dom_by_p, base_by_p, lv_by_p;
                for (const auto& p : scc) {
                    std::vector<V1Rule> br;
                    for (const auto& r : rules_by_head[p]) {
                        bool refs = false;
                        for (const auto& a : r.body) if (scc_set.count(a.pred)) refs = true;
                        if (!refs) br.push_back(r);
                    }
                    if (!br.empty()) {
                        LF bf = lower_pred_rules(br, let_binds, idb_map, {});
                        dom_by_p[p] = bf.dom;
                        src_dom_by_p[p] = bf.src_dom;
                        base_by_p[p] = bf.var;
                    }
                }
                // Iterative domain inference for SCC predicates without base rules:
                // only infer from body atoms that bind the head output variable `hv`!
                bool progress = true;
                while (progress && dom_by_p.size() < scc.size()) {
                    progress = false;
                    for (const auto& p : scc) {
                        if (dom_by_p.count(p)) continue;
                        for (const auto& r : rules_by_head[p]) {
                            const std::string& hv = r.head_args.back();
                            for (const auto& a : r.body) {
                                if (a.negated) continue;
                                if (rels_by_name.count(a.pred)) {
                                    const SnapRel& sr = rels_by_name[a.pred];
                                    if (a.args.size() >= 2) {
                                        if (a.args[1] == hv) {
                                            std::string d = a.explicit_rev ? sr.src_dom : sr.tgt_dom;
                                            dom_by_p[p] = d;
                                            base_by_p[p] = emit_bind(let_binds, "empty", "(empty-frontier " + q(d) + ")");
                                            progress = true;
                                            break;
                                        } else if (a.args[0] == hv) {
                                            std::string d = a.explicit_rev ? sr.tgt_dom : sr.src_dom;
                                            dom_by_p[p] = d;
                                            base_by_p[p] = emit_bind(let_binds, "empty", "(empty-frontier " + q(d) + ")");
                                            progress = true;
                                            break;
                                        }
                                    }
                                } else if (dom_by_p.count(a.pred) && !a.args.empty() && a.args.back() == hv) {
                                    dom_by_p[p] = dom_by_p[a.pred];
                                    base_by_p[p] = emit_bind(let_binds, "empty", "(empty-frontier " + q(dom_by_p[a.pred]) + ")");
                                    progress = true;
                                    break;
                                }
                            }
                            if (dom_by_p.count(p)) break;
                        }
                    }
                }
                if (dom_by_p.size() < scc.size()) {
                    throw std::runtime_error("UNSUPPORTED_DATALOG_FRAGMENT: unable to infer domain for mutually recursive SCC");
                }
                std::unordered_map<std::string, LF> sub_idb = idb_map;
                for (const auto& p : scc) {
                    lv_by_p[p] = fresh("scc_" + p);
                    sub_idb[p] = {lv_by_p[p], dom_by_p[p], src_dom_by_p[p]};
                }
                std::ostringstream binds_ss, step_ss;
                binds_ss << "(";
                step_ss << "(step";
                for (size_t i = 0; i < scc.size(); ++i) {
                    const std::string& p = scc[i];
                    if (i > 0) binds_ss << " ";
                    binds_ss << "(" << lv_by_p[p] << " " << base_by_p[p] << ")";
                    std::vector<std::string> sb;
                    LF sf = lower_pred_rules(rules_by_head[p], sb, sub_idb, scc_set);
                    if (!src_dom_by_p[p].empty() && !sf.src_dom.empty() && sf.src_dom != src_dom_by_p[p]) {
                        throw std::runtime_error("DOMAIN_MISMATCH: mutually recursive rule '" + p + "' source domain mismatch");
                    }
                    if (src_dom_by_p[p].empty() && !sf.src_dom.empty()) {
                        src_dom_by_p[p] = sf.src_dom;
                        sub_idb[p].src_dom = sf.src_dom;
                    }
                    std::string uv = emit_bind(sb, "sccu", "(set-union " + lv_by_p[p] + " " + sf.var + ")");
                    step_ss << " (let (";
                    for (size_t j = 0; j < sb.size(); ++j) {
                        if (j > 0) step_ss << " ";
                        step_ss << sb[j];
                    }
                    step_ss << ") " << uv << ")";
                }
                // Cross-check source domain consistency across all binary SCC edges to fixpoint
                bool src_changed = true;
                while (src_changed) {
                    src_changed = false;
                    for (const auto& p : scc) {
                        for (const auto& r : rules_by_head[p]) {
                            if (r.head_args.size() != 2) continue;
                            for (const auto& a : r.body) {
                                if (a.args.size() == 2 && a.args[0] == r.head_args[0] && scc_set.count(a.pred)) {
                                    const std::string& sp = src_dom_by_p[p];
                                    const std::string& sq = src_dom_by_p[a.pred];
                                    if (!sp.empty() && !sq.empty() && sp != sq) {
                                        throw std::runtime_error(
                                            "DOMAIN_MISMATCH: mutually recursive binary predicates '" + p + "' and '" +
                                            a.pred + "' have mismatched source domains ('" + sp + "' vs '" + sq + "')");
                                    }
                                    if (sp.empty() && !sq.empty()) { src_dom_by_p[p] = sq; src_changed = true; }
                                    else if (!sp.empty() && sq.empty()) { src_dom_by_p[a.pred] = sp; src_changed = true; }
                                }
                            }
                        }
                    }
                }
                binds_ss << ")";
                step_ss << ")";
                // Only emit fixpoint-multi for SCC predicates actually consumed downstream (or target_pred)
                std::set<std::string> needed_exports;
                if (scc_set.count(target_pred)) needed_exports.insert(target_pred);
                for (const auto& e : dep_edges) {
                    if (reachable.count(e.from) && !scc_set.count(e.from) && scc_set.count(e.to)) {
                        needed_exports.insert(e.to);
                    }
                }
                uint64_t scc_bound = 1ULL;
                for (const auto& sp : scc) {
                    auto dcit = dom_cards.find(dom_by_p[sp]);
                    uint64_t c = (dcit != dom_cards.end()) ? dcit->second : 0ULL;
                    if (c > static_cast<uint64_t>(INT64_MAX) - scc_bound) {
                        scc_bound = static_cast<uint64_t>(INT64_MAX);
                    } else {
                        scc_bound += c;
                    }
                }
                if (scc_bound < 1000ULL) scc_bound = 1000ULL;
                for (const auto& p : needed_exports) {
                    std::string fp = "(fixpoint-multi " + binds_ss.str() + " :max-iters " +
                                     std::to_string(scc_bound) + " " + step_ss.str() + " " + lv_by_p[p] + ")";
                    std::string rv = emit_bind(let_binds, "fpres", fp);
                    idb_map[p] = {rv, dom_by_p[p], src_dom_by_p[p]};
                }
            }
        }

        LF target_f = idb_map[target_pred];
        std::string final_var = target_f.var;
        if (has_unary_goal_filter) {
            std::string filt_arg;
            if (!unary_goal_filter_param.empty()) {
                register_param(unary_goal_filter_param, "(id " + q(target_f.dom) + ")");
                filt_arg = unary_goal_filter_param;
            } else {
                filt_arg = std::to_string(unary_goal_filter_id);
            }
            std::string uf = emit_bind(let_binds, "uf", "(seed " + q(target_f.dom) + " " + filt_arg + ")");
            final_var = emit_bind(let_binds, "uinter", "(set-intersect " + final_var + " " + uf + ")");
        }
        if (!deny_nodes.empty()) {
            std::ostringstream ds;
            ds << "(seed " << q(target_f.dom);
            for (int64_t id : deny_nodes) ds << " " << id;
            ds << ")";
            std::string df = emit_bind(let_binds, "deny", ds.str());
            final_var = emit_bind(let_binds, "diff", "(set-diff " + final_var + " " + df + ")");
        }

        std::ostringstream scm;
        scm << "(query\n";
        for (const auto& p : params) scm << "  (param " << p.first << " " << p.second << ")\n";
        scm << "  (let (";
        for (size_t i = 0; i < let_binds.size(); ++i) {
            if (i > 0) scm << "\n        ";
            scm << let_binds[i];
        }
        const char* collect_mode = (statement_seed_mode && query_target.empty()) ? ":frontier-bitset" : ":frontier-ids";
        scm << ")\n    (collect " << collect_mode << " " << q(target_pred) << " " << final_var << ")))\n";
        return scm.str();
    }
};

} // namespace impulse::datalog

#endif // IMPULSE_DATALOG_HPP
