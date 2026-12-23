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
        std::unordered_set<std::string> predicates;
        std::unordered_map<std::string, std::vector<std::pair<std::string, bool>>> adj;

        for (const auto& edge : edges) {
            predicates.insert(edge.from);
            predicates.insert(edge.to);
            adj[edge.from].push_back({edge.to, edge.is_negated});
        }

        std::unordered_set<std::string> in_stack;
        std::vector<std::pair<std::string, bool>> path;
        std::unordered_set<std::string> memo_safe;

        for (const auto& pred : predicates) {
            if (memo_safe.find(pred) == memo_safe.end()) {
                bool reaches_stack = false;
                if (!dfs_check(pred, adj, in_stack, path, memo_safe, error_msg, reaches_stack, 0)) {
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

private:
    static bool dfs_check(
        const std::string& current,
        const std::unordered_map<std::string, std::vector<std::pair<std::string, bool>>>& adj,
        std::unordered_set<std::string>& in_stack,
        std::vector<std::pair<std::string, bool>>& path,
        std::unordered_set<std::string>& memo_safe,
        std::string& error_msg,
        bool& out_reaches_stack,
        size_t depth = 0)
    {
        if (depth > MAX_PARSE_DEPTH) {
            error_msg = "Datalog stratification recursion depth exceeded limit 256";
            return false;
        }

        in_stack.insert(current);
        bool reaches_stack = false;

        auto it = adj.find(current);
        if (it != adj.end()) {
            for (const auto& edge : it->second) {
                const std::string& next = edge.first;
                bool is_negated = edge.second;
                path.push_back({next, is_negated});

                if (in_stack.find(next) != in_stack.end()) {
                    reaches_stack = true;
                    auto pos_it = std::find_if(path.begin(), path.end(), [&](const auto& p) { return p.first == next; });
                    if (pos_it != path.end()) {
                        bool has_negation = false;
                        for (auto iter = pos_it; iter != path.end(); ++iter) {
                            if (iter->second) { has_negation = true; break; }
                        }
                        if (has_negation) {
                            error_msg = "Non-stratifiable negation cycle detected involving predicate: " + next;
                            return false;
                        }
                    }
                } else if (memo_safe.find(next) == memo_safe.end()) {
                    bool child_reaches_stack = false;
                    if (!dfs_check(next, adj, in_stack, path, memo_safe, error_msg, child_reaches_stack, depth + 1)) {
                        return false;
                    }
                    if (child_reaches_stack) {
                        reaches_stack = true;
                    }
                }
                path.pop_back();
            }
        }

        in_stack.erase(current);
        out_reaches_stack = reaches_stack;
        if (!reaches_stack) {
            memo_safe.insert(current);
        }
        return true;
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
    static std::string lower_to_impscm(const std::string& source, const impulse_snapshot_t* snapshot) {
        auto trim = [](const std::string& s) -> std::string {
            size_t a = 0, b = s.size();
            while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
            while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
            return s.substr(a, b - a);
        };
        auto strip_comment = [](const std::string& line) -> std::string {
            bool in_str = false;
            for (size_t i = 0; i < line.size(); ++i) {
                char c = line[i];
                if (c == '"' && (i == 0 || line[i - 1] != '\\')) in_str = !in_str;
                else if (!in_str) {
                    if (c == '%' || c == '#') return line.substr(0, i);
                    if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') return line.substr(0, i);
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

        // 1. Collect snapshot metadata (domains & relations)
        struct SnapRel { std::string name; std::string src_dom; std::string tgt_dom; };
        std::unordered_map<std::string, SnapRel> rels_by_name;
        std::unordered_set<std::string> dom_names;
        if (snapshot) {
            uint16_t rc = impulse_snapshot_relation_count(snapshot);
            for (uint16_t r = 0; r < rc; ++r) {
                impulse_relation_directory_entry_t re{};
                if (impulse_snapshot_get_relation_entry(snapshot, r, &re) != IMPULSE_OK) continue;
                impulse_domain_catalog_entry_t sde{}, tde{};
                const char* sname = nullptr;
                const char* tname = nullptr;
                const char* rname = nullptr;
                if (impulse_snapshot_get_domain_entry(snapshot, re.src_domain_id, &sde, &sname) != IMPULSE_OK || !sname) continue;
                if (impulse_snapshot_get_domain_entry(snapshot, re.tgt_domain_id, &tde, &tname) != IMPULSE_OK || !tname) continue;
                dom_names.insert(sname);
                dom_names.insert(tname);
                std::string rn;
                if (impulse_snapshot_get_relation_name(snapshot, r, &rname) == IMPULSE_OK && rname && rname[0] != '\0') {
                    rn = rname;
                } else {
                    rn = "rel_" + std::to_string(r);
                }
                rels_by_name[rn] = {rn, sname, tname};
            }
        }

        // 2. Split into logical statements (multi-line rule support)
        std::vector<std::string> stmts;
        {
            std::istringstream iss(source);
            std::string line, cur;
            int depth = 0;
            while (std::getline(iss, line)) {
                std::string t = trim(strip_comment(line));
                if (t.empty()) continue;
                if (!cur.empty()) cur.push_back(' ');
                cur += t;
                bool in_str = false;
                for (size_t i = 0; i < t.size(); ++i) {
                    char c = t[i];
                    if (c == '"' && (i == 0 || t[i - 1] != '\\')) in_str = !in_str;
                    else if (!in_str) {
                        if (c == '(') ++depth;
                        else if (c == ')' && depth > 0) --depth;
                    }
                }
                bool cont = depth > 0 || t.back() == ',' || t.back() == ';' ||
                            (t.size() >= 2 && t.substr(t.size() - 2) == ":-");
                if (!cont) {
                    stmts.push_back(trim(cur));
                    cur.clear();
                }
            }
            if (!cur.empty()) stmts.push_back(trim(cur));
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
            for (size_t i = 0; i < s.size(); ++i) {
                char c = s[i];
                if (c == '"' && (i == 0 || s[i - 1] != '\\')) in_str = !in_str;
                if (!in_str) {
                    if (c == '(') ++depth;
                    else if (c == ')' && depth > 0) --depth;
                    else if (c == sep && depth == 0) {
                        parts.push_back(trim(cur));
                        cur.clear();
                        continue;
                    }
                }
                cur.push_back(c);
            }
            if (!cur.empty()) parts.push_back(trim(cur));
            return parts;
        };

        auto parse_v1_atom = [&](std::string raw) -> V1Atom {
            raw = trim(raw);
            V1Atom a{};
            if (!raw.empty() && raw[0] == '!') {
                a.negated = true;
                raw = trim(raw.substr(1));
            } else if (raw.size() > 4 && raw.substr(0, 4) == "not " ) {
                a.negated = true;
                raw = trim(raw.substr(4));
            }
            if (!raw.empty() && (raw[0] == '^' || raw[0] == '~')) {
                a.explicit_rev = true;
                raw = trim(raw.substr(1));
            }
            size_t lp = raw.find('(');
            size_t rp = raw.rfind(')');
            if (lp == std::string::npos || rp == std::string::npos || rp < lp) {
                throw std::runtime_error("PARSE_ERROR: malformed ImpLog atom '" + raw + "'");
            }
            a.pred = trim(raw.substr(0, lp));
            if (a.pred.size() > 2 && a.pred.substr(a.pred.size() - 2) == "^T") {
                a.explicit_rev = true;
                a.pred = a.pred.substr(0, a.pred.size() - 2);
            } else if (a.pred.size() > 4 && a.pred.substr(a.pred.size() - 4) == "_rev" &&
                       rels_by_name.find(a.pred) == rels_by_name.end()) {
                a.explicit_rev = true;
                a.pred = a.pred.substr(0, a.pred.size() - 4);
            }
            std::string inner = trim(raw.substr(lp + 1, rp - lp - 1));
            if (!inner.empty()) {
                a.args = split_top_level(inner, ',');
            }
            return a;
        };

        auto try_parse_cmp = [&](const std::string& term, V1Cmp& out) -> bool {
            static const char* kOps[] = {"==", "!=", ">=", "<=", ">", "<"};
            bool in_str = false;
            int depth = 0;
            for (size_t i = 0; i < term.size(); ++i) {
                char c = term[i];
                if (c == '"' && (i == 0 || term[i - 1] != '\\')) in_str = !in_str;
                if (!in_str) {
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
            }
            return false;
        };

        std::vector<V1Rule> rules;
        std::vector<int64_t> seeds;
        std::vector<int64_t> deny_nodes;
        std::string query_target;
        std::string goal_seed_param;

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
                std::string qstr = trim(stmt.substr(2));
                while (!qstr.empty() && qstr.back() == '.') qstr.pop_back();
                V1Atom qa = parse_v1_atom(qstr);
                query_target = qa.pred;
                for (const auto& arg : qa.args) {
                    if (!arg.empty() && (arg[0] == '$' || arg[0] == '@')) {
                        goal_seed_param = arg;
                        break;
                    }
                }
                continue;
            }
            if (stmt.rfind(".seed(", 0) == 0) {
                size_t lp = stmt.find('('), rp = stmt.rfind(')');
                if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
                    for (const auto& tok : split_top_level(stmt.substr(lp + 1, rp - lp - 1), ',')) {
                        if (!tok.empty()) seeds.push_back(std::stoll(tok));
                    }
                }
                continue;
            }
            if (stmt.rfind(".denied(", 0) == 0) {
                size_t lp = stmt.find('('), rp = stmt.rfind(')');
                if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
                    for (const auto& tok : split_top_level(stmt.substr(lp + 1, rp - lp - 1), ',')) {
                        if (!tok.empty()) deny_nodes.push_back(std::stoll(tok));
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
            V1Atom ha = parse_v1_atom(hstr);
            if (ha.negated) throw std::runtime_error("PARSE_ERROR: negated rule head '" + hstr + "'");
            if (ha.args.size() > 2) {
                throw std::runtime_error("UNSUPPORTED_DATALOG_FRAGMENT: k-ary IDB head '" + ha.pred + "' (arity " +
                                         std::to_string(ha.args.size()) + ") exceeds fixed-memory monadic/bound-seed fragment");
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

        // 3. Stratification validation across all rules
        std::vector<DependencyEdge> dep_edges;
        std::map<std::string, std::vector<V1Rule>> rules_by_head;
        for (const auto& r : rules) {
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

        // Tarjan SCC on reachable IDB predicates (dependencies emitted first)
        std::vector<std::vector<std::string>> sccs;
        {
            std::unordered_map<std::string, int> idx_map, low_map;
            std::unordered_set<std::string> on_st;
            std::vector<std::string> st;
            int next_idx = 0;
            std::function<void(const std::string&)> dfs = [&](const std::string& v) {
                idx_map[v] = low_map[v] = next_idx++;
                st.push_back(v);
                on_st.insert(v);
                for (const auto& e : dep_edges) {
                    if (e.from != v || !reachable.count(e.to)) continue;
                    if (!idx_map.count(e.to)) {
                        dfs(e.to);
                        low_map[v] = std::min(low_map[v], low_map[e.to]);
                    } else if (on_st.count(e.to)) {
                        low_map[v] = std::min(low_map[v], idx_map[e.to]);
                    }
                }
                if (low_map[v] == idx_map[v]) {
                    std::vector<std::string> comp;
                    while (true) {
                        std::string w = st.back(); st.pop_back();
                        on_st.erase(w);
                        comp.push_back(w);
                        if (w == v) break;
                    }
                    sccs.push_back(std::move(comp));
                }
            };
            for (const auto& p : reachable) {
                if (!idx_map.count(p)) dfs(p);
            }
        }

        // 4. Lower SCCs to ImpScheme v0.11
        struct LF { std::string var; std::string dom; };
        std::vector<std::pair<std::string, std::string>> params;
        std::unordered_set<std::string> param_set;
        std::vector<std::string> let_binds;
        std::unordered_map<std::string, LF> idb_map;
        int tmp_id = 0;

        auto fresh = [&](const std::string& pfx) { return "__" + pfx + std::to_string(++tmp_id); };
        auto emit_bind = [&](std::vector<std::string>& binds, const std::string& pfx, const std::string& expr) {
            std::string v = fresh(pfx);
            binds.push_back("[" + v + " " + expr + "]");
            return v;
        };
        auto make_seed = [&](std::vector<std::string>& binds, const std::string& dom) -> std::string {
            if (!goal_seed_param.empty()) {
                if (param_set.insert(goal_seed_param).second) {
                    params.push_back({goal_seed_param, "(id " + q(dom) + ")"});
                }
                return emit_bind(binds, "seed", "(seed " + q(dom) + " " + goal_seed_param + ")");
            }
            if (!seeds.empty()) {
                std::ostringstream ss;
                ss << "(seed " << q(dom);
                for (int64_t id : seeds) ss << " " << id;
                ss << ")";
                return emit_bind(binds, "seed", ss.str());
            }
            return emit_bind(binds, "all", "(domain-all " + q(dom) + ")");
        };

        auto lower_single_rule = [&](const V1Rule& rule, std::vector<std::string>& binds,
                                     const std::unordered_map<std::string, LF>& cur_idb) -> LF {
            std::unordered_map<std::string, LF> var_frontiers;
            std::vector<V1Atom> neg_atoms;
            LF last_f{};

            for (const auto& a : rule.body) {
                if (a.negated) { neg_atoms.push_back(a); continue; }
                auto idb_it = cur_idb.find(a.pred);
                if (idb_it != cur_idb.end()) {
                    LF lf = idb_it->second;
                    std::string out_v = a.args.empty() ? "" : a.args.back();
                    if (!out_v.empty() && var_frontiers.count(out_v) && var_frontiers[out_v].dom == lf.dom) {
                        std::string iv = emit_bind(binds, "inter", "(set-intersect " + var_frontiers[out_v].var + " " + lf.var + ")");
                        lf = {iv, lf.dom};
                    }
                    if (!out_v.empty()) var_frontiers[out_v] = lf;
                    last_f = lf;
                    continue;
                }
                auto rel_it = rels_by_name.find(a.pred);
                if (rel_it == rels_by_name.end()) {
                    throw std::runtime_error("SCHEMA_ERROR: unknown relation or predicate '" + a.pred + "'");
                }
                const SnapRel& sr = rel_it->second;
                bool is_rev = a.explicit_rev;
                std::string in_var, out_var;
                if (a.args.size() >= 2) {
                    const std::string& a0 = a.args[0];
                    const std::string& a1 = a.args[1];
                    // Automatic direction inference from variable binding order!
                    if (!is_rev && var_frontiers.count(a1) && !var_frontiers.count(a0)) {
                        is_rev = true;
                    } else if (!is_rev && !goal_seed_param.empty() && a1 == rule.head_args.front() && a0 != rule.head_args.front() && !var_frontiers.count(a0)) {
                        is_rev = true;
                    }
                    in_var = is_rev ? a1 : a0;
                    out_var = is_rev ? a0 : a1;
                } else if (a.args.size() == 1) {
                    in_var = a.args[0];
                    out_var = a.args[0];
                }
                std::string in_dom = is_rev ? sr.tgt_dom : sr.src_dom;
                std::string out_dom = is_rev ? sr.src_dom : sr.tgt_dom;
                std::string src_f;
                if (!in_var.empty() && var_frontiers.count(in_var)) {
                    src_f = var_frontiers[in_var].var;
                } else {
                    src_f = make_seed(binds, in_dom);
                    if (!in_var.empty()) var_frontiers[in_var] = {src_f, in_dom};
                }
                std::string walked = emit_bind(binds, "w",
                    std::string("(walk ") + (is_rev ? ":rev " : ":fwd ") + q(sr.name) + " " + src_f + ")");
                LF lf{walked, out_dom};
                if (!out_var.empty() && out_var != "_" && var_frontiers.count(out_var) && var_frontiers[out_var].dom == out_dom) {
                    std::string iv = emit_bind(binds, "inter", "(set-intersect " + var_frontiers[out_var].var + " " + walked + ")");
                    lf = {iv, out_dom};
                }
                if (!out_var.empty() && out_var != "_") var_frontiers[out_var] = lf;
                last_f = lf;
            }

            // Apply node attribute comparisons (e.g. U.active == true, D.score >= 10)
            for (const auto& c : rule.cmps) {
                size_t dot = c.lhs.find('.');
                if (dot != std::string::npos) {
                    std::string vname = trim(c.lhs.substr(0, dot));
                    std::string attr = trim(c.lhs.substr(dot + 1));
                    LF target = var_frontiers.count(vname) ? var_frontiers[vname] : last_f;
                    std::string sop = (c.op == "==") ? "=" : c.op;
                    std::string rhs = c.rhs;
                    if (!rhs.empty() && (rhs[0] == '$' || rhs[0] == '@') && param_set.insert(rhs).second) {
                        params.push_back({rhs, "i64"});
                    }
                    std::string fv = emit_bind(binds, "flt",
                        "(node-filter " + target.var + " (" + sop + " (attr " + q(attr) + ") " + rhs + "))");
                    LF updated{fv, target.dom};
                    if (var_frontiers.count(vname)) var_frontiers[vname] = updated;
                    if (last_f.var == target.var) last_f = updated;
                }
            }

            // Apply rule-scoped stratified negation (set-diff)
            for (const auto& na : neg_atoms) {
                auto idb_it = cur_idb.find(na.pred);
                if (idb_it != cur_idb.end()) {
                    LF nf = idb_it->second;
                    std::string dv = emit_bind(binds, "diff", "(set-diff " + last_f.var + " " + nf.var + ")");
                    last_f = {dv, last_f.dom};
                } else if (rels_by_name.count(na.pred)) {
                    const SnapRel& sr = rels_by_name[na.pred];
                    std::string nsrc = make_seed(binds, sr.src_dom);
                    std::string nw = emit_bind(binds, "nw", "(walk :fwd " + q(sr.name) + " " + nsrc + ")");
                    std::string dv = emit_bind(binds, "diff", "(set-diff " + last_f.var + " " + nw + ")");
                    last_f = {dv, last_f.dom};
                } else {
                    throw std::runtime_error("SCHEMA_ERROR: unknown negated predicate '" + na.pred + "'");
                }
            }

            if (!rule.head_args.empty()) {
                const std::string& hv = rule.head_args.back();
                if (var_frontiers.count(hv)) last_f = var_frontiers[hv];
            }
            return last_f;
        };

        auto lower_pred_rules = [&](const std::vector<V1Rule>& prules, std::vector<std::string>& binds,
                                    const std::unordered_map<std::string, LF>& cur_idb) -> LF {
            LF acc = lower_single_rule(prules[0], binds, cur_idb);
            for (size_t i = 1; i < prules.size(); ++i) {
                LF nxt = lower_single_rule(prules[i], binds, cur_idb);
                if (nxt.dom != acc.dom) {
                    throw std::runtime_error("DOMAIN_MISMATCH: disjunctive rules produce mismatched domains '" +
                                             acc.dom + "' vs '" + nxt.dom + "'");
                }
                std::string uv = emit_bind(binds, "u", "(set-union " + acc.var + " " + nxt.var + ")");
                acc = {uv, acc.dom};
            }
            return acc;
        };

        for (const auto& scc : sccs) {
            if (scc.size() == 1) {
                const std::string& pred = scc[0];
                const auto& prules = rules_by_head[pred];
                bool self_rec = StratificationValidator::is_recursive(pred, dep_edges);
                if (!self_rec) {
                    idb_map[pred] = lower_pred_rules(prules, let_binds, idb_map);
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
                    LF base_f = lower_pred_rules(base_rules, let_binds, idb_map);
                    // Fast path for single endo-relation linear recursion -> walk :transitive*
                    if (rec_rules.size() == 1 && rec_rules[0].body.size() == 2 && rec_rules[0].cmps.empty()) {
                        const V1Atom* edb = (rec_rules[0].body[0].pred == pred) ? &rec_rules[0].body[1] : &rec_rules[0].body[0];
                        if (!edb->negated && rels_by_name.count(edb->pred)) {
                            const SnapRel& sr = rels_by_name[edb->pred];
                            if (sr.src_dom == sr.tgt_dom && sr.src_dom == base_f.dom) {
                                std::string tv = emit_bind(let_binds, "tc",
                                    std::string("(walk ") + (edb->explicit_rev ? ":rev " : ":fwd ") +
                                    q(sr.name) + " " + base_f.var + " :transitive*)");
                                idb_map[pred] = {tv, base_f.dom};
                                continue;
                            }
                        }
                    }
                    // General single-predicate fixpoint loop
                    std::string lv = fresh("fp_" + pred);
                    std::unordered_map<std::string, LF> sub_idb = idb_map;
                    sub_idb[pred] = {lv, base_f.dom};
                    std::vector<std::string> step_binds;
                    LF step_f = lower_pred_rules(rec_rules, step_binds, sub_idb);
                    std::string uv = emit_bind(step_binds, "fpu", "(set-union " + lv + " " + step_f.var + ")");
                    std::ostringstream sb;
                    sb << "(fixpoint (" << lv << " " << base_f.var << ") :max-iters 100 (let (";
                    for (size_t i = 0; i < step_binds.size(); ++i) {
                        if (i > 0) sb << " ";
                        sb << step_binds[i];
                    }
                    sb << ") " << uv << "))";
                    std::string res_v = emit_bind(let_binds, "fpres", sb.str());
                    idb_map[pred] = {res_v, base_f.dom};
                }
            } else {
                // Mutually recursive SCC -> (fixpoint-multi ...)
                std::set<std::string> scc_set(scc.begin(), scc.end());
                std::unordered_map<std::string, std::string> dom_by_p, base_by_p, lv_by_p;
                for (const auto& p : scc) {
                    std::vector<V1Rule> br;
                    for (const auto& r : rules_by_head[p]) {
                        bool refs = false;
                        for (const auto& a : r.body) if (scc_set.count(a.pred)) refs = true;
                        if (!refs) br.push_back(r);
                    }
                    if (!br.empty()) {
                        LF bf = lower_pred_rules(br, let_binds, idb_map);
                        dom_by_p[p] = bf.dom;
                        base_by_p[p] = bf.var;
                    }
                }
                for (const auto& p : scc) {
                    if (dom_by_p.count(p)) continue;
                    for (const auto& r : rules_by_head[p]) {
                        for (auto it = r.body.rbegin(); it != r.body.rend(); ++it) {
                            if (!it->negated && rels_by_name.count(it->pred)) {
                                const SnapRel& sr = rels_by_name[it->pred];
                                std::string d = it->explicit_rev ? sr.src_dom : sr.tgt_dom;
                                dom_by_p[p] = d;
                                base_by_p[p] = emit_bind(let_binds, "empty", "(empty-frontier " + q(d) + ")");
                                break;
                            }
                        }
                        if (dom_by_p.count(p)) break;
                    }
                }
                if (dom_by_p.size() < scc.size()) {
                    throw std::runtime_error("UNSUPPORTED_DATALOG_FRAGMENT: unable to infer domain for mutually recursive SCC");
                }
                std::unordered_map<std::string, LF> sub_idb = idb_map;
                for (const auto& p : scc) {
                    lv_by_p[p] = fresh("scc_" + p);
                    sub_idb[p] = {lv_by_p[p], dom_by_p[p]};
                }
                std::ostringstream binds_ss, step_ss;
                binds_ss << "(";
                step_ss << "(step";
                for (size_t i = 0; i < scc.size(); ++i) {
                    const std::string& p = scc[i];
                    if (i > 0) binds_ss << " ";
                    binds_ss << "(" << lv_by_p[p] << " " << base_by_p[p] << ")";
                    std::vector<std::string> sb;
                    LF sf = lower_pred_rules(rules_by_head[p], sb, sub_idb);
                    std::string uv = emit_bind(sb, "sccu", "(set-union " + lv_by_p[p] + " " + sf.var + ")");
                    step_ss << " (let (";
                    for (size_t j = 0; j < sb.size(); ++j) {
                        if (j > 0) step_ss << " ";
                        step_ss << sb[j];
                    }
                    step_ss << ") " << uv << ")";
                }
                binds_ss << ")";
                step_ss << ")";
                for (const auto& p : scc) {
                    std::string fp = "(fixpoint-multi " + binds_ss.str() + " :max-iters 100 " + step_ss.str() + " " + lv_by_p[p] + ")";
                    std::string rv = emit_bind(let_binds, "fpres", fp);
                    idb_map[p] = {rv, dom_by_p[p]};
                }
            }
        }

        LF target_f = idb_map[target_pred];
        std::string final_var = target_f.var;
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
        scm << ")\n    (collect :frontier-ids " << q(target_pred) << " " << final_var << ")))\n";
        return scm.str();
    }
};

} // namespace impulse::datalog

#endif // IMPULSE_DATALOG_HPP
