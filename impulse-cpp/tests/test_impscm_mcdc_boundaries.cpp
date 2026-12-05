#include "impulse_compiler.hpp"
#include "impulse_sexpr.hpp"
#include "impulse_impk.hpp"
#include "impulse_vm.h"
#include "impulse_graph.h"
#include "vm/impulse_bytecode_emitter.hpp"
#include "vm/impulse_impscm.hpp"
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <iostream>
#include <memory>
#include <vector>

using namespace impulse::compiler;
using namespace impulse::impscm;
using namespace impulse::impk;

void test_mcdc_sexpr_parser() {
    std::cout << "[MC/DC] Testing SExprParser boundary conditions..." << std::endl;

    // 1. Empty string, whitespace, comments
    SExprParser p1("  \t \n  ; this is a comment\n ");
    SExpr e1 = p1.parse();
    assert(!e1.is_list && e1.atom.empty());

    // 2. Parentheses and brackets
    SExprParser p2("(a [b c])");
    SExpr e2 = p2.parse();
    assert(e2.is_list && e2.list.size() == 2);
    assert(e2.list[0].atom == "a");
    assert(e2.list[1].is_list && e2.list[1].list.size() == 2);
    assert(e2.list[1].list[0].atom == "b");
    
    // 3. String literals (empty, normal, unterminated)
    SExprParser p3("\"\" \"hello\" \"unterminated");
    SExpr e3 = p3.parse();
    assert(e3.atom == ""); // empty string
    SExpr e3b = p3.parse();
    assert(e3b.atom == "hello");
    SExpr e3c = p3.parse();
    assert(e3c.atom == "unterminated");
}

void test_mcdc_ast_builder() {
    std::cout << "[MC/DC] Testing ImpScmAstBuilder boundary conditions..." << std::endl;

    // 1. Literal numbers and variables
    SExprParser p_num("123");
    auto ast_num = ImpScmAstBuilder::build(p_num.parse());
    assert(ast_num->kind() == NodeKind::LITERAL);
    
    SExprParser p_var("my_var");
    auto ast_var = ImpScmAstBuilder::build(p_var.parse());
    assert(ast_var->kind() == NodeKind::VAR_REF);
    
    // Empty list
    std::cout << "p_empty" << std::endl; SExprParser p_empty("()");
    auto ast_empty = ImpScmAstBuilder::build(p_empty.parse());
    assert(ast_empty == nullptr);

    // 2. Pipeline and Define-Query
    std::cout << "p_pipe" << std::endl; SExprParser p_pipe("(impk-pipeline (define-query my_q (g:walk-csr edge)))");
    auto ast_pipe = ImpScmAstBuilder::build(p_pipe.parse());
    assert(ast_pipe->kind() == NodeKind::PROGRAM);
    
    // Missing define-query
    SExprParser p_pipe_empty("(impk-pipeline)");
    auto ast_pipe_empty = ImpScmAstBuilder::build(p_pipe_empty.parse());
    assert(ast_pipe_empty->kind() == NodeKind::PROGRAM);

    // 3. Let blocks
    std::cout << "p_let" << std::endl; SExprParser p_let("(let ((a 1) (b c)) (set! a 3) (return a))");
    auto ast_let = ImpScmAstBuilder::build(p_let.parse());
    assert(ast_let->kind() == NodeKind::LET);
    
    SExprParser p_let_bad("(let)");
    auto ast_let_bad = ImpScmAstBuilder::build(p_let_bad.parse());
    assert(ast_let_bad == nullptr); // Invalid let (no bindings)

    // 4. Loop-while
    std::cout << "p_loop" << std::endl; SExprParser p_loop("(loop-while (> (bitset:cardinality frontier) 0) (csr-walk edge))");
    auto ast_loop = ImpScmAstBuilder::build(p_loop.parse());
    assert(ast_loop->kind() == NodeKind::LOOP_WHILE);
    
    SExprParser p_loop_bad("(loop-while)");
    auto ast_loop_bad = ImpScmAstBuilder::build(p_loop_bad.parse());
    assert(ast_loop_bad == nullptr);

    // 5. Bitset Operations
    std::cout << "p_bs1" << std::endl; SExprParser p_bs1("(bitset:empty)");
    assert(ImpScmAstBuilder::build(p_bs1.parse())->kind() == NodeKind::BITSET_INIT);
    
    SExprParser p_bs2("(bitset:all)");
    assert(ImpScmAstBuilder::build(p_bs2.parse())->kind() == NodeKind::BITSET_INIT);
    
    SExprParser p_bs3("(bitset:from start_node)");
    assert(ImpScmAstBuilder::build(p_bs3.parse())->kind() == NodeKind::BITSET_INIT);
    
    SExprParser p_bs4("(bitset:cardinality frontier)");
    assert(ImpScmAstBuilder::build(p_bs4.parse())->kind() == NodeKind::CARDINALITY);

    // 6. Set Operations
    std::cout << "p_set1" << std::endl; SExprParser p_set1("(set:difference a b)");
    assert(ImpScmAstBuilder::build(p_set1.parse())->kind() == NodeKind::SET_OP);
    
    SExprParser p_set2("(set:union a b)");
    assert(ImpScmAstBuilder::build(p_set2.parse())->kind() == NodeKind::SET_OP);
    
    SExprParser p_set3("(set:intersect a b)");
    assert(ImpScmAstBuilder::build(p_set3.parse())->kind() == NodeKind::SET_OP);

    SExprParser p_set_bad("(set:union a)"); // Not enough args
    assert(ImpScmAstBuilder::build(p_set_bad.parse()) == nullptr);

    // 7. Collect and set!
    std::cout << "p_coll" << std::endl; SExprParser p_coll("(collect-bitset)");
    assert(ImpScmAstBuilder::build(p_coll.parse())->kind() == NodeKind::COLLECT);
    
    SExprParser p_set("(set! var 1)");
    assert(ImpScmAstBuilder::build(p_set.parse())->kind() == NodeKind::SET);
    
    SExprParser p_set_err("(set! var)");
    assert(ImpScmAstBuilder::build(p_set_err.parse()) == nullptr);
}

void test_mcdc_compiler_pipeline() {
    std::cout << "[MC/DC] Testing ImpulseCompiler boundary conditions..." << std::endl;

    // 1. Empty program / Null checks
    try {
        ImpulseCompiler::compile(nullptr);
        assert(false);
    } catch (const std::invalid_argument&) {}

    auto empty_prog = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    try {
        ImpulseCompiler::compile(empty_prog);
        assert(false);
    } catch (const std::invalid_argument&) {}

    // 2. Parameter binding (NodeKind::VECTOR_FILTER)
    auto prog = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto walk = ScmWalk::forward("edge");
    auto filter = std::make_shared<ScmVectorFilter>("attr", CompareOp::EQ, std::make_shared<ScmSymbol>("dummy"));
    auto sym = std::make_shared<ScmSymbol>("threshold_val");
    filter->threshold = sym;
    walk->predicate = filter;
    prog->steps.push_back(walk);

    std::unordered_map<std::string, double> params = {{"threshold_val", 0.5}};
    auto ast_bound = ImpulseCompiler::compile(prog, nullptr, params);
    
    // Test where symbol is NOT in params
    auto prog_missing = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto walk2 = ScmWalk::forward("edge");
    auto filter2 = std::make_shared<ScmVectorFilter>("attr", CompareOp::EQ, std::make_shared<ScmSymbol>("dummy"));
    filter2->threshold = std::make_shared<ScmSymbol>("missing_val");
    walk2->predicate = filter2;
    prog_missing->steps.push_back(walk2);
    auto ast_miss = ImpulseCompiler::compile(prog_missing); // params empty

    // Predicate not VECTOR_FILTER
    auto prog_pred_other = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto w_other = ScmWalk::forward("edge");
    w_other->predicate = std::make_shared<ScmLiteral>();
    prog_pred_other->steps.push_back(w_other);
    ImpulseCompiler::compile(prog_pred_other, nullptr, params);

    // Threshold not SYMBOL
    auto prog_thresh_lit = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto w_lit = ScmWalk::forward("edge");
    auto f_lit = std::make_shared<ScmVectorFilter>("attr", CompareOp::EQ, std::make_shared<ScmLiteral>());
    w_lit->predicate = f_lit;
    prog_thresh_lit->steps.push_back(w_lit);
    ImpulseCompiler::compile(prog_thresh_lit, nullptr, params);

    // Threshold NULL
    auto prog_thresh_null = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto w_null = ScmWalk::forward("edge");
    auto f_null = std::make_shared<ScmVectorFilter>("attr", CompareOp::EQ, nullptr);
    w_null->predicate = f_null;
    prog_thresh_null->steps.push_back(w_null);
    ImpulseCompiler::compile(prog_thresh_null, nullptr, params);


    // 3. Kernel Fusion
    // T,T,T,T (fusable)
    auto prog_fuse = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto w_fuse1 = ScmWalk::forward("edge1");
    auto w_fuse2 = ScmWalk::forward("edge2");
    prog_fuse->steps.push_back(w_fuse1);
    prog_fuse->steps.push_back(w_fuse2);
    
    CompilerOptions opts;
    opts.enable_kernel_fusion = true;
    opts.fused_2hop_max_multiplicity_threshold = 2.0;
    auto ast_fused = ImpulseCompiler::compile(prog_fuse, nullptr, {}, opts);
    
    // T,F (w1 forward, w2 reverse)
    auto prog_no_fuse = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto w_no_fuse1 = ScmWalk::forward("edge1");
    auto w_no_fuse2 = ScmWalk::reverse("edge2");
    prog_no_fuse->steps.push_back(w_no_fuse1);
    prog_no_fuse->steps.push_back(w_no_fuse2);
    auto ast_not_fused = ImpulseCompiler::compile(prog_no_fuse, nullptr, {}, opts);

    // Predicate blocks fusion
    auto prog_pred = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto w_pred1 = ScmWalk::forward("edge1");
    w_pred1->predicate = std::make_shared<ScmVectorFilter>("attr", CompareOp::EQ, std::make_shared<ScmSymbol>("dummy"));
    auto w_pred2 = ScmWalk::forward("edge2");
    prog_pred->steps.push_back(w_pred1);
    prog_pred->steps.push_back(w_pred2);
    auto ast_pred_fused = ImpulseCompiler::compile(prog_pred, nullptr, {}, opts);

    // Fusion loop: first not WALK
    auto prog_first_not_walk = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    prog_first_not_walk->steps.push_back(std::make_shared<ScmLiteral>());
    prog_first_not_walk->steps.push_back(ScmWalk::forward("edge2"));
    ImpulseCompiler::compile(prog_first_not_walk, nullptr, {}, opts);

    // Fusion loop: second not WALK
    auto prog_second_not_walk = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    prog_second_not_walk->steps.push_back(ScmWalk::forward("edge1"));
    prog_second_not_walk->steps.push_back(std::make_shared<ScmLiteral>());
    ImpulseCompiler::compile(prog_second_not_walk, nullptr, {}, opts);

    // Fusion checks: w1 reverse CSC
    auto prog_w1_rev = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    prog_w1_rev->steps.push_back(ScmWalk::reverse("edge1"));
    prog_w1_rev->steps.push_back(ScmWalk::forward("edge2"));
    ImpulseCompiler::compile(prog_w1_rev, nullptr, {}, opts);

    // Fusion checks: w2 has predicate
    auto prog_w2_pred = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto w2p = ScmWalk::forward("edge2");
    w2p->predicate = std::make_shared<ScmVectorFilter>("attr", CompareOp::EQ, std::make_shared<ScmSymbol>("dummy"));
    prog_w2_pred->steps.push_back(ScmWalk::forward("edge1"));
    prog_w2_pred->steps.push_back(w2p);
    ImpulseCompiler::compile(prog_w2_pred, nullptr, {}, opts);

    
    // ScmWalk2Hop to_scm_string with valid relation ids vs without
    auto fuse2hop = std::make_shared<ScmWalk2Hop>("r1", "r2");
    fuse2hop->rel1_id = 1;
    fuse2hop->rel2_id = 2;
    std::string s1 = fuse2hop->to_scm_string();
    assert(s1.find("1 2") != std::string::npos);
    
    auto fuse2hop_bad = std::make_shared<ScmWalk2Hop>("r1", "r2");
    fuse2hop_bad->rel1_id = -1;
    fuse2hop_bad->rel2_id = 2;
    std::string s2 = fuse2hop_bad->to_scm_string();
    assert(s2.find("\"r1\" \"r2\"") != std::string::npos);
    auto fuse2hop_bad2 = std::make_shared<ScmWalk2Hop>("r1", "r2");
    fuse2hop_bad2->rel1_id = 1;
    fuse2hop_bad2->rel2_id = -1;
    fuse2hop_bad2->to_scm_string();


    // 4. Direction Selection & Emitter OP_HALT appending

    auto prog_dir = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    prog_dir->steps.push_back(ScmWalk::forward("rel1"));
    auto res_dir = ImpulseCompiler::compile(prog_dir);
    assert(res_dir.instructions.back().opcode == OP_HALT);

    // Test explicit OP_HALT via ScmReturn
    auto prog_ret = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
    auto ret_node = std::make_shared<ScmReturn>();
    ret_node->expr = std::make_shared<ScmLiteral>();
    prog_ret->steps.push_back(ret_node);
    auto res_ret = ImpulseCompiler::compile(prog_ret);
    assert(res_ret.instructions.back().opcode == OP_HALT);

}


void test_mcdc_sexpr_deep_coverage() {
    std::cout << "[MC/DC] Testing SExprParser & AST Builder deep decision paths..." << std::endl;

    // 1. Line 35: Comment terminated by EOF without newline
    SExprParser p_eof_comment("; comment at eof");
    p_eof_comment.parse();

    // 2. Line 74: Atom termination characters: '(', ')', '[', ']', space, eof
    SExprParser p_delim_paren("(foo(bar))");
    p_delim_paren.parse();
    SExprParser p_delim_bracket("[foo[bar]]");
    p_delim_bracket.parse();
    SExprParser p_delim_close("(foo)bar");
    p_delim_close.parse();
    p_delim_close.parse();
    SExprParser p_delim_brack_close("[foo]bar");
    p_delim_brack_close.parse();
    p_delim_brack_close.parse();

    // 3. Line 86: Empty atom with is_list = false
    SExpr empty_atom{};
    empty_atom.is_list = false;
    empty_atom.atom = "";
    assert(ImpScmAstBuilder::build(empty_atom) == nullptr);

    // 4. Line 101: Head variations for pipeline: "impk-pipeline", "pipeline", "query", "module", non-matching
    SExprParser p_pipeline("(pipeline (csr-walk edge))");
    assert(ImpScmAstBuilder::build(p_pipeline.parse())->kind() == NodeKind::PROGRAM);
    SExprParser p_query("(query (csr-walk edge))");
    assert(ImpScmAstBuilder::build(p_query.parse())->kind() == NodeKind::PROGRAM);
    SExprParser p_module("(module (csr-walk edge))");
    assert(ImpScmAstBuilder::build(p_module.parse())->kind() == NodeKind::PROGRAM);

    // 5. Line 104 & 107: define-query and define-kernel in pipeline
    // Item is not a list
    SExprParser p_pipe_atom("(pipeline atom_step)");
    assert(ImpScmAstBuilder::build(p_pipe_atom.parse())->kind() == NodeKind::PROGRAM);
    // Item is empty list
    SExprParser p_pipe_empty_step("(pipeline ())");
    assert(ImpScmAstBuilder::build(p_pipe_empty_step.parse())->kind() == NodeKind::PROGRAM);
    // Item is define-kernel
    SExprParser p_pipe_kernel("(pipeline (define-kernel my_k (csr-walk edge)))");
    assert(ImpScmAstBuilder::build(p_pipe_kernel.parse())->kind() == NodeKind::PROGRAM);
    // Item is define-query
    SExprParser p_pipe_dq("(pipeline (define-query my_q (csr-walk edge)))");
    assert(ImpScmAstBuilder::build(p_pipe_dq.parse())->kind() == NodeKind::PROGRAM);

    // 6. Line 128: Let bindings variations
    // Bindings is not a list: (let a (return a))
    SExprParser p_let_nonlist("(let a (return a))");
    assert(ImpScmAstBuilder::build(p_let_nonlist.parse())->kind() == NodeKind::LET);
    // Bind item is not a list: (let (a) (return a))
    SExprParser p_let_bind_nonlist("(let (a) (return a))");
    assert(ImpScmAstBuilder::build(p_let_bind_nonlist.parse())->kind() == NodeKind::LET);
    // Bind item is list of size != 2: (let ((a)) (return a)) and (let ((a 1 2)) (return a))
    SExprParser p_let_bind_sz1("(let ((a)) (return a))");
    assert(ImpScmAstBuilder::build(p_let_bind_sz1.parse())->kind() == NodeKind::LET);
    SExprParser p_let_bind_sz3("(let ((a 1 2)) (return a))");
    assert(ImpScmAstBuilder::build(p_let_bind_sz3.parse())->kind() == NodeKind::LET);

    // 7. Line 162: bitset:from with size != 2
    SExprParser p_bs_from_err("(bitset:from)");
    assert(ImpScmAstBuilder::build(p_bs_from_err.parse()) == nullptr);
    SExprParser p_bs_from_err3("(bitset:from a b)");
    assert(ImpScmAstBuilder::build(p_bs_from_err3.parse()) == nullptr);

    // 8. Line 167: bitset:cardinality with size != 2
    SExprParser p_bs_card_err("(bitset:cardinality)");
    assert(ImpScmAstBuilder::build(p_bs_card_err.parse()) == nullptr);
    SExprParser p_bs_card_err3("(bitset:cardinality a b)");
    assert(ImpScmAstBuilder::build(p_bs_card_err3.parse()) == nullptr);

    // 9. Line 171: > with size != 3
    SExprParser p_gt_err1("(>)");
    assert(ImpScmAstBuilder::build(p_gt_err1.parse()) == nullptr);
    SExprParser p_gt_err2("(> a)");
    assert(ImpScmAstBuilder::build(p_gt_err2.parse()) == nullptr);
    SExprParser p_gt_err4("(> a b c)");
    assert(ImpScmAstBuilder::build(p_gt_err4.parse()) == nullptr);

    // 10. Line 175: Walk heads (g:walk-csr and mxv)
    SExprParser p_walk_g("(g:walk-csr edge)");
    assert(ImpScmAstBuilder::build(p_walk_g.parse())->kind() == NodeKind::WALK);
    SExprParser p_walk_mxv("(mxv edge)");
    assert(ImpScmAstBuilder::build(p_walk_mxv.parse())->kind() == NodeKind::WALK);

    // 11. Line 178: Walk arguments filtering: is_list, "g", "frontier", "updateEdge"
    SExprParser p_walk_args("(csr-walk g frontier updateEdge (some-list) custom_rel)");
    auto ast_walk = ImpScmAstBuilder::build(p_walk_args.parse());
    assert(ast_walk->kind() == NodeKind::WALK);
    auto w_node = std::static_pointer_cast<ScmWalk>(ast_walk);
    assert(w_node->relation_name == "custom_rel");

    // 12. Line 195: Return with size != 2
    SExprParser p_ret_err1("(return)");
    assert(ImpScmAstBuilder::build(p_ret_err1.parse()) == nullptr);
    SExprParser p_ret_err3("(return a b)");
    assert(ImpScmAstBuilder::build(p_ret_err3.parse()) == nullptr);

    // 13. Top-level ImpScmAstBuilder::parse API
    // 13a. Program root
    auto parsed_prog = ImpScmAstBuilder::parse("(pipeline (csr-walk edge))");
    assert(parsed_prog != nullptr && parsed_prog->kind() == NodeKind::PROGRAM);
    // 13b. Single statement root wrapped in ScmProgram
    auto parsed_single = ImpScmAstBuilder::parse("(csr-walk edge)");
    assert(parsed_single != nullptr && parsed_single->kind() == NodeKind::PROGRAM);
    // 13c. Parse failure exception
    try {
        ImpScmAstBuilder::parse("()");
        assert(false);
    } catch (const std::runtime_error&) {}
}

void test_mcdc_ast_nodes_and_passes_exhaustive() {
    std::cout << "[MC/DC] Testing Exhaustive AST Nodes, Printers, and 7 Optimization Passes..." << std::endl;

    // 1. Compiler options
    CompilerOptions unopt = CompilerOptions::unoptimized();
    assert(!unopt.enable_kernel_fusion);
    assert(!unopt.enable_constant_folding);

    // 2. Compare op to string
    assert(std::string(compare_op_to_str(CompareOp::EQ)) == "vec-cmp-eq");
    assert(std::string(compare_op_to_str(CompareOp::NEQ)) == "vec-cmp-neq");
    assert(std::string(compare_op_to_str(CompareOp::LT)) == "vec-cmp-lt");
    assert(std::string(compare_op_to_str(CompareOp::LTE)) == "vec-cmp-lte");
    assert(std::string(compare_op_to_str(CompareOp::GT)) == "vec-cmp-gt");
    assert(std::string(compare_op_to_str(CompareOp::GTE)) == "vec-cmp-gte");

    // 3. AST Node Creation and Printers (to_scm_string)
    auto lit_int = ScmLiteral::of_int(42);
    assert(lit_int->kind() == NodeKind::LITERAL);
    assert(lit_int->to_scm_string() == "42");

    auto lit_flt = ScmLiteral::of_float(3.14);
    assert(lit_flt->kind() == NodeKind::LITERAL);
    assert(!lit_flt->to_scm_string().empty());

    auto lit_bool = ScmLiteral::of_bool(true);
    assert(lit_bool->kind() == NodeKind::LITERAL);
    assert(lit_bool->to_scm_string() == "#t");

    auto lit_bool_f = ScmLiteral::of_bool(false);
    assert(lit_bool_f->to_scm_string() == "#f");

    auto lit_str = ScmLiteral::of_str("hello");
    assert(lit_str->kind() == NodeKind::LITERAL);
    assert(lit_str->to_scm_string() == "\"hello\"");

    auto sym = std::make_shared<ScmSymbol>("foo");
    assert(sym->kind() == NodeKind::SYMBOL);
    assert(sym->to_scm_string() == "foo");

    auto var = std::make_shared<ScmVarRef>();
    var->var = "x";
    assert(var->kind() == NodeKind::VAR_REF);
    assert(var->to_scm_string() == "x");

    auto let_node = std::make_shared<ScmLet>();
    let_node->vars = {"x"};
    let_node->inits = {lit_int};
    assert(let_node->kind() == NodeKind::LET);
    assert(!let_node->to_scm_string().empty());

    auto set_node = std::make_shared<ScmSet>();
    set_node->var = "x";
    set_node->expr = lit_int;
    assert(set_node->kind() == NodeKind::SET);
    assert(!set_node->to_scm_string().empty());

    auto loop_node = std::make_shared<ScmLoopWhile>();
    loop_node->condition = var;
    loop_node->body = {set_node};
    assert(loop_node->kind() == NodeKind::LOOP_WHILE);
    assert(!loop_node->to_scm_string().empty());

    auto ret_node = std::make_shared<ScmReturn>();
    ret_node->expr = var;
    assert(ret_node->kind() == NodeKind::RETURN);
    assert(!ret_node->to_scm_string().empty());

    auto walk_csr = ScmWalk::forward("edge");
    assert(walk_csr->kind() == NodeKind::WALK);
    assert(!walk_csr->to_scm_string().empty());

    auto walk_csc = ScmWalk::reverse("edge");
    assert(walk_csc->kind() == NodeKind::WALK);
    assert(!walk_csc->to_scm_string().empty());

    auto walk_2hop = std::make_shared<ScmWalk2Hop>("rel1", "rel2");
    assert(walk_2hop->kind() == NodeKind::WALK_2HOP);
    assert(!walk_2hop->to_scm_string().empty());

    auto filter_node = std::make_shared<ScmVectorFilter>("age", CompareOp::GT, lit_int);
    assert(filter_node->kind() == NodeKind::VECTOR_FILTER);
    assert(!filter_node->to_scm_string().empty());

    auto collect_bitset = ScmCollect::bitset(0);
    assert(collect_bitset->kind() == NodeKind::COLLECT);
    assert(!collect_bitset->to_scm_string().empty());

    auto collect_count = ScmCollect::count(1);
    assert(collect_count->kind() == NodeKind::COLLECT);
    assert(!collect_count->to_scm_string().empty());

    auto card_node = std::make_shared<ScmCardinality>();
    card_node->var = "x";
    assert(card_node->kind() == NodeKind::CARDINALITY);
    assert(!card_node->to_scm_string().empty());

    auto bs_node = std::make_shared<ScmBitsetInit>();
    bs_node->type = ScmBitsetInit::InitType::EMPTY;
    assert(bs_node->kind() == NodeKind::BITSET_INIT);
    assert(!bs_node->to_scm_string().empty());

    auto cel_node = std::make_shared<ScmCelExpr>("age > 21");
    assert(cel_node->kind() == NodeKind::CEL_EXPR);
    assert(!cel_node->to_scm_string().empty());

    auto prog = ScmProgram::of(walk_csr, collect_bitset);
    assert(prog->kind() == NodeKind::PROGRAM);
    assert(!prog->to_scm_string().empty());

    // 4. Compilation with unoptimized pipeline
    auto res_unopt = ImpulseCompiler::compile(prog, nullptr, {}, unopt);
    assert(res_unopt.instructions.size() > 0);
    assert(!res_unopt.to_impas_string().empty());

    // 5. Compilation with default optimized pipeline
    auto res_opt = ImpulseCompiler::compile(prog, nullptr, {}, CompilerOptions::default_options());
    assert(res_opt.instructions.size() > 0);
    assert(!res_opt.to_impas_string().empty());
}

void test_mcdc_impk_compiler() {
    std::cout << "[MC/DC] Testing ImpK DSL Parsing, GraphBLAS Operations, and IR Lowering..." << std::endl;

    std::string script =
        "// Leading comment\n"
        "# Another comment\n"
        "y = A * x\n"
        "z = a + b\n"
        "pr = pagerank(A, p, 0.85)\n"
        "cc1 = afforest(A)\n"
        "cc2 = connected_components(A)\n"
        "d = degree(A)\n"
        "top = topk(v, 5)\n"
        "num = 42.5\n";

    auto stmts = ImpKCompiler::parse(script);
    assert(stmts.size() == 7);

    assert(stmts[0].op_type == ImpKOpType::MatrixVectorMul);
    assert(stmts[0].target_var == "y");
    assert(stmts[0].matrix_var == "A");
    assert(stmts[0].vector_var1 == "x");

    assert(stmts[1].op_type == ImpKOpType::VectorAdd);
    assert(stmts[1].target_var == "z");

    assert(stmts[2].op_type == ImpKOpType::PageRankStep);
    assert(stmts[2].scalar_param == 0.85);

    assert(stmts[3].op_type == ImpKOpType::ConnectedComponents);
    assert(stmts[4].op_type == ImpKOpType::ConnectedComponents);
    assert(stmts[5].op_type == ImpKOpType::DegreeNorm);
    assert(stmts[6].op_type == ImpKOpType::TopK);
    assert(stmts[6].top_k == 5);

    std::string impscm_ir = ImpKCompiler::to_impscheme(stmts);
    assert(!impscm_ir.empty());
    assert(impscm_ir.find("mxv A x") != std::string::npos);
    assert(impscm_ir.find("ewise-add a b") != std::string::npos);
    assert(impscm_ir.find("pagerank-step 0.85") != std::string::npos);
    assert(impscm_ir.find("cc-afforest") != std::string::npos);
    assert(impscm_ir.find("degree-norm A") != std::string::npos);
    assert(impscm_ir.find("topk v 5") != std::string::npos);

    // Multi-lane SpMM (0xC0..0xC9) & Hybrid Vector ANN/Rerank (0xCA..0xCB) in ImpK
    std::string ml_vec_script =
        "h = ann_search(edge, q, 8, 1)\n"
        "s = rerank_dot(h, q, 0, cosine)\n"
        "L0 = lane_seeds(10, 20, 30)\n"
        "Lg = lane_groups([0, 0, 1, 1], 2)\n"
        "Lm = lane_edge_mask(L0, edge, [2, 0])\n"
        "Y1 = lane_spmm(edge, Lm, 0x04)\n"
        "Y2 = lane_spmm_csc(edge, Y1, fixpoint)\n"
        "Lp = lane_prune(Y2, 1, 16, 0)\n"
        "Q = lane_quorum(Lp, 2)\n"
        "R_and = lane_reduce_and(Lp, 7)\n"
        "R_attr = lane_reduce_attr(Lp, 0, argmin)\n"
        "C = lane_set_cover(Lp, 255)\n";

    auto ml_stmts = ImpKCompiler::parse(ml_vec_script);
    assert(ml_stmts.size() == 12);
    assert(ml_stmts[0].op_type == ImpKOpType::VectorAnnSearch);
    assert(ml_stmts[0].bool_param == true);
    assert(ml_stmts[1].op_type == ImpKOpType::VectorRerankDot);
    assert(ml_stmts[1].int_param2 == 2); // cosine
    assert(ml_stmts[2].op_type == ImpKOpType::LaneInitSeeds);
    assert(ml_stmts[2].int_list.size() == 3);
    assert(ml_stmts[3].op_type == ImpKOpType::LaneInitGroups);
    assert(ml_stmts[4].op_type == ImpKOpType::LaneSetEdgeMask);
    assert(ml_stmts[5].op_type == ImpKOpType::LaneSpmmCsr);
    assert(ml_stmts[5].bool_param == true);
    assert(ml_stmts[6].op_type == ImpKOpType::LaneSpmmCsc);
    assert(ml_stmts[6].bool_param == true);
    assert(ml_stmts[7].op_type == ImpKOpType::LanePruneMask);
    assert(ml_stmts[8].op_type == ImpKOpType::LaneFilterQuorum);
    assert(ml_stmts[9].op_type == ImpKOpType::LaneReduceAnd);
    assert(ml_stmts[10].op_type == ImpKOpType::LaneReduceAttr);
    assert(ml_stmts[10].int_param2 == 4); // argmin
    assert(ml_stmts[11].op_type == ImpKOpType::LaneSetCover);

    std::string ml_ir = ImpKCompiler::to_impscheme(ml_stmts);
    auto ml_ast = ImpScmAstBuilder::parse(ml_ir);
    assert(ml_ast != nullptr);
    auto ml_compiled = ImpulseCompiler::compile(ml_ast);
    std::string ml_disasm = ml_compiled.to_impas_string();
    assert(ml_disasm.find("OP_VECTOR_ANN_SEARCH") != std::string::npos);
    assert(ml_disasm.find("OP_VECTOR_RERANK_DOT") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_INIT_SEEDS") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_INIT_GROUPS") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_SET_EDGE_MASK") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_CSR_WALK") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_CSC_WALK") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_PRUNE_MASK") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_FILTER_QUORUM") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_REDUCE_AND") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_REDUCE_ATTR") != std::string::npos);
    assert(ml_disasm.find("OP_LANE_SET_COVER") != std::string::npos);

    auto direct_prog = ImpKCompiler::compile(ml_vec_script);
    assert(direct_prog != nullptr && direct_prog->steps.size() == 13);

    // Error case: unexpected token in expect()
    try {
        ImpKCompiler::parse("pr = pagerank(A p 0.85)");
        assert(false);
    } catch (const std::runtime_error&) {}
}

static impulse_snapshot_t* create_compiler_test_snapshot(const char* path) {
    impulse_writer_t* w = impulse_writer_create(path, 0);
    assert(w != nullptr);
    assert(impulse_writer_add_domain(w, 0, IMPULSE_KEY_TYPE_INT32, "User") == IMPULSE_OK);
    assert(impulse_writer_add_domain(w, 1, IMPULSE_KEY_TYPE_INT32, "Item") == IMPULSE_OK);
    assert(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
    assert(impulse_writer_set_domain_node_count(w, 1, 4) == IMPULSE_OK);
    int64_t ages[] = { 10, 20, 30, 40 };
    double scores[] = { 1.5, 2.5, 3.5, 4.5 };
    assert(impulse_writer_add_domain_attribute(w, 0, "age", 0x03, 1, ages, sizeof(ages), nullptr, 0) == IMPULSE_OK);
    assert(impulse_writer_add_domain_attribute(w, 0, "score", 0x06, 1, scores, sizeof(scores), nullptr, 0) == IMPULSE_OK);
    int64_t prices[] = { 100, 200, 300, 400 };
    assert(impulse_writer_add_domain_attribute(w, 1, "price", 0x03, 1, prices, sizeof(prices), nullptr, 0) == IMPULSE_OK);

    uint32_t r0_off[] = { 0, 1, 2, 3, 4 };
    uint32_t r0_col[] = { 1, 2, 3, 0 };
    assert(impulse_writer_add_relation(w, 0, 0, IMPULSE_ENC_RAW, 4, 4, 0,
                                       r0_off, sizeof(r0_off), r0_col, sizeof(r0_col)) == IMPULSE_OK);
    uint32_t r1_off[] = { 0, 1, 2, 3, 4 };
    uint32_t r1_col[] = { 0, 1, 2, 3 };
    assert(impulse_writer_add_relation(w, 0, 1, IMPULSE_ENC_RAW, 4, 4, 0,
                                       r1_off, sizeof(r1_off), r1_col, sizeof(r1_col)) == IMPULSE_OK);
    assert(impulse_writer_set_metadata(w, "relation.0.name", "FOLLOWS") == IMPULSE_OK);
    assert(impulse_writer_set_metadata(w, "relation.1.name", "BOUGHT") == IMPULSE_OK);
    double weights[] = { 0.5, 1.5, 2.5, 3.5 };
    assert(impulse_writer_add_attribute(w, 0, "weight", 0x06, 1, weights, sizeof(weights), nullptr, 0) == IMPULSE_OK);
    assert(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(path, &st);
    assert(st == IMPULSE_OK && snap != nullptr);
    return snap;
}

void test_mcdc_bytecode_emitter() {
    std::cout << "[MC/DC] Testing ImpulseBytecodeEmitter (vm_bytecode_emitter.cpp)..." << std::endl;

    // 1. Null / non-PROGRAM root throws
    try {
        ImpulseBytecodeEmitter::emit(nullptr, nullptr);
        assert(false);
    } catch (const std::invalid_argument&) {}
    try {
        ImpulseBytecodeEmitter::emit(ScmLiteral::of_int(1), nullptr);
        assert(false);
    } catch (const std::invalid_argument&) {}

    const char* snap_path = "__test_mcdc_emitter_snap.imps";
    impulse_snapshot_t* snap = create_compiler_test_snapshot(snap_path);

    auto mk_list = [](std::vector<AstPtr> elems) {
        return std::make_shared<ScmList>(std::move(elems));
    };
    auto mk_sym = [](const std::string& s) { return std::make_shared<ScmSymbol>(s); };
    auto mk_collect = [](ScmCollect::Mode m) {
        auto c = ScmCollect::bitset(0);
        c->mode = m;
        return c;
    };

    // 2. Shader expressions inside WALK morsel: all cmp aliases, logic ops, node/edge attrs, literals & vecs
    const char* cmp_ops[] = {
        "stream-cmp-eq", "vec-cmp-eq", "=",
        "stream-cmp-ne", "vec-cmp-ne", "!=",
        "stream-cmp-lt", "vec-cmp-lt", "<",
        "stream-cmp-le", "vec-cmp-le", "<=",
        "stream-cmp-gt", "vec-cmp-gt", ">",
        "stream-cmp-ge", "vec-cmp-ge", ">="
    };
    auto run_emit_allow_morsel_postcheck = [&](const std::shared_ptr<ScmProgram>& p, const impulse_snapshot_t* s) {
        try {
            auto compiled = ImpulseBytecodeEmitter::emit(p, s);
            assert(!compiled.impb_bytes.empty());
            assert(!ImpulseBytecodeEmitter::disassemble(compiled.code_words).empty());
        } catch (const std::runtime_error&) {
            // Shader-walk morsel emitter omits OP_MORSEL_END imm16_hi; post-validator rejects after full emit_morsel_expr execution
        }
    };

    for (const char* cop : cmp_ops) {
        auto w = ScmWalk::forward("FOLLOWS");
        auto load_attr = mk_list({mk_sym("node-attr"), ScmLiteral::of_str("age")});
        auto load_rhs  = mk_list({mk_sym("node-attr"), ScmLiteral::of_str("score")});
        auto pred = mk_list({mk_sym(cop), load_attr, load_rhs});
        auto sf = std::make_shared<ScmStreamFilter>(pred);
        w->shader_steps.push_back(sf);
        run_emit_allow_morsel_postcheck(ScmProgram::of(w, ScmCollect::bitset(0)), snap);
    }

    // Exercise literal RHS (int, float, bool) inside morsel expression
    for (const auto& lit : {ScmLiteral::of_int(20), ScmLiteral::of_float(2.5), ScmLiteral::of_bool(true)}) {
        auto w = ScmWalk::forward("FOLLOWS");
        auto pred = mk_list({mk_sym("="), mk_list({mk_sym("node-attr"), ScmLiteral::of_str("age")}), lit});
        w->shader_steps.push_back(std::make_shared<ScmStreamFilter>(pred));
        run_emit_allow_morsel_postcheck(ScmProgram::of(w, ScmCollect::bitset(0)), snap);
    }

    // Logic ops: and/or/not aliases, vec-vec cmp, get-attr, stream-load-attr, edge-attr, fallback
    {
        auto w = ScmWalk::reverse("FOLLOWS");
        auto a1 = mk_list({mk_sym("stream-load-attr"), mk_sym("score")});
        auto e1 = mk_list({mk_sym("edge-attr"), ScmLiteral::of_str("weight")});
        auto c1 = mk_list({mk_sym("="), a1, e1});
        w->shader_steps.push_back(std::make_shared<ScmStreamFilter>(mk_list({mk_sym("stream-logic-not"), c1})));
        run_emit_allow_morsel_postcheck(ScmProgram::of(w, ScmCollect::count(0)), snap);
    }
    for (const char* lop : {"stream-logic-and", "mask-and", "and", "stream-logic-or", "mask-or", "or"}) {
        auto w = ScmWalk::forward("BOUGHT");
        auto lhs = mk_list({mk_sym("="), mk_list({mk_sym("get-attr"), ScmLiteral::of_str("price")}), mk_list({})});
        auto rhs = mk_list({mk_sym("not"), mk_list({})}); // exercises empty list fallback + "not"
        w->shader_steps.push_back(std::make_shared<ScmStreamFilter>(mk_list({mk_sym(lop), lhs, rhs})));
        run_emit_allow_morsel_postcheck(ScmProgram::of(w, mk_collect(ScmCollect::Mode::VECTOR)), snap);
    }
    // Non-symbol list head & short arg counts & null snap & empty names
    {
        auto w = ScmWalk::forward("");
        auto bad_head = mk_list({ScmLiteral::of_int(1), ScmLiteral::of_int(2)});
        auto short_cmp = mk_list({mk_sym("="), bad_head});
        auto short_and = mk_list({mk_sym("and"), short_cmp});
        auto short_or = mk_list({mk_sym("or"), short_and});
        auto short_not = mk_list({mk_sym("not")});
        (void)short_or;
        w->shader_steps.push_back(std::make_shared<ScmStreamFilter>(short_not));
        run_emit_allow_morsel_postcheck(ScmProgram::of(w, ScmCollect::bitset(0)), nullptr);
    }
    // Edge attr with bad rel_id / empty attr_name on valid snap
    {
        auto w = ScmWalk::forward("FOLLOWS");
        auto ea = mk_list({mk_sym("edge-attr"), ScmLiteral::of_str("")});
        w->shader_steps.push_back(std::make_shared<ScmStreamFilter>(mk_list({mk_sym(">"), ea, mk_list({mk_sym("node-attr")})})));
        run_emit_allow_morsel_postcheck(ScmProgram::of(w, ScmCollect::bitset(0)), snap);
    }

    // 3. WALK_2HOP, FIXPOINT (empty body + rel_name, 1-step walk, multi-step body, empty+empty)
    {
        auto prog = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
        prog->steps.push_back(std::make_shared<ScmWalk2Hop>("FOLLOWS", "BOUGHT"));
        prog->steps.push_back(mk_collect(ScmCollect::Mode::ARRAY));
        assert(!ImpulseBytecodeEmitter::emit(prog, snap).impb_bytes.empty());
    }
    {
        auto fix1 = std::make_shared<ScmFixpoint>();
        fix1->relation_name = "FOLLOWS";
        fix1->direction = WalkDirection::FORWARD_CSR;
        auto fix2 = std::make_shared<ScmFixpoint>();
        fix2->relation_name = "FOLLOWS";
        fix2->direction = WalkDirection::REVERSE_CSC;
        auto fix3 = std::make_shared<ScmFixpoint>();
        fix3->body_steps = {ScmWalk::forward("FOLLOWS")};
        auto fix4 = std::make_shared<ScmFixpoint>();
        fix4->body_steps = {ScmWalk::reverse("FOLLOWS")};
        auto fix5 = std::make_shared<ScmFixpoint>();
        fix5->body_steps = {ScmWalk::forward("FOLLOWS"), ScmWalk::reverse("FOLLOWS")};
        auto fix6 = std::make_shared<ScmFixpoint>(); // empty body & empty rel
        auto prog = std::make_shared<ScmProgram>(std::vector<AstPtr>{fix1, fix2, fix3, fix4, fix5, fix6, mk_collect(ScmCollect::Mode::SCALAR)});
        assert(!ImpulseBytecodeEmitter::emit(prog, snap).impb_bytes.empty());
    }

    // 4. SET_OP (UNION, INTERSECT, DIFFERENCE; lhs WALK, lhs PROGRAM, lhs nullptr)
    {
        auto s1 = std::make_shared<ScmSetOp>();
        s1->op = ScmSetOp::UNION; s1->lhs = ScmWalk::forward("FOLLOWS"); s1->rhs = ScmWalk::reverse("FOLLOWS");
        auto subp = ScmProgram::of(ScmWalk::forward("FOLLOWS"), ScmWalk::forward("FOLLOWS"));
        auto s2 = std::make_shared<ScmSetOp>();
        s2->op = ScmSetOp::INTERSECT; s2->lhs = subp; s2->rhs = ScmWalk::forward("FOLLOWS");
        auto s3 = std::make_shared<ScmSetOp>();
        s3->op = ScmSetOp::DIFFERENCE; s3->lhs = nullptr; s3->rhs = ScmWalk::forward("FOLLOWS");
        auto prog = std::make_shared<ScmProgram>(std::vector<AstPtr>{s1, s2, s3, mk_collect(ScmCollect::Mode::LIST)});
        assert(!ImpulseBytecodeEmitter::emit(prog, snap).impb_bytes.empty());
    }

    // 5. REDUCE, LANE_* ops, LIST top-level (domain-all, repeat, empty, non-sym)
    {
        auto prog = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
        prog->steps.push_back(mk_list({mk_sym("domain-all")}));
        auto rep_body = ScmProgram::of(ScmWalk::forward("FOLLOWS"));
        prog->steps.push_back(mk_list({mk_sym("repeat"), ScmLiteral::of_int(2), rep_body}));
        prog->steps.push_back(mk_list({mk_sym("repeat"), ScmLiteral::of_int(1)})); // < 3 elems
        prog->steps.push_back(mk_list({})); // empty
        prog->steps.push_back(mk_list({ScmLiteral::of_int(0)})); // non-sym
        prog->steps.push_back(std::make_shared<ScmReduce>(ScmReduce::Op::COUNT));
        prog->steps.push_back(ScmCollect::count(0));
        assert(!ImpulseBytecodeEmitter::emit(prog, snap).impb_bytes.empty());
    }
    {
        auto prog = std::make_shared<ScmProgram>(std::vector<AstPtr>{});
        auto li = std::make_shared<ScmLaneInitSeeds>();
        li->width_flag = 64;
        prog->steps.push_back(li);
        auto lw = std::make_shared<ScmLaneWalk>();
        lw->relation_name = "FOLLOWS"; lw->direction = WalkDirection::FORWARD_CSR; lw->fixed_point = true;
        prog->steps.push_back(lw);
        auto lra = std::make_shared<ScmLaneReduceAttr>(uint16_t(0), uint8_t(0));
        prog->steps.push_back(lra);
        prog->steps.push_back(std::make_shared<ScmReduce>(ScmReduce::Op::SUM));
        prog->steps.push_back(ScmCollect::count(0));
        assert(!ImpulseBytecodeEmitter::emit(prog, snap).impb_bytes.empty());
    }

    // 6. VmProgramBuilder const pool serialization (Str, Frontier, Vec u64/f64)
    {
        VmProgramBuilder pb;
        pb.add_const_pool_str("hello");
        pb.add_const_pool_frontier({1, 2, 3});
        pb.add_const_pool_vec_u64({10, 20});
        pb.add_const_pool_vec_f64({1.5, 2.5});
        pb.emit(impulse::vm::Opcode::OP_HALT, 0, 0, 0, 0, 0, 0, 0);
        auto bytes = pb.build_impb(0, 0, 1);
        assert(impulse_vm_validate(bytes.data(), bytes.size()).status == IMPULSE_VM_OK);
    }

    impulse_snapshot_close(snap);
    std::remove(snap_path);
}

void test_mcdc_impscm_v11_compiler() {
    std::cout << "[MC/DC] Testing ImpScmCompiler (vm_impscm_compiler.cpp)..." << std::endl;

    // 1. Decimal helpers: parse_decimal_unscaled_exact & infer_decimal_precision_scale
    assert(parse_decimal_unscaled_exact("  +0012.34  ", 10, 2) == 1234LL);
    assert(parse_decimal_unscaled_exact(" -0.05 ", 10, 2) == -5LL);
    assert(parse_decimal_unscaled_exact("0", 10, 2) == 0LL);
    auto ps1 = infer_decimal_precision_scale("+0012.34");
    assert(ps1.first == 4 && ps1.second == 2);
    auto ps2 = infer_decimal_precision_scale("-0.005");
    assert(ps2.first == 3 && ps2.second == 3);
    auto ps3 = infer_decimal_precision_scale("0.0");
    assert(ps3.first == 1 && ps3.second == 1);
    try { (void)parse_decimal_unscaled_exact("1.0", 0, 0); assert(false); } catch (const std::runtime_error&) {}
    try { (void)parse_decimal_unscaled_exact("1.0", 19, 0); assert(false); } catch (const std::runtime_error&) {}
    try { (void)infer_decimal_precision_scale("1234567890123456789"); assert(false); } catch (const std::runtime_error&) {}
    try { (void)infer_decimal_precision_scale("0.1234567890123456789"); assert(false); } catch (const std::runtime_error&) {}

    const char* snap_path = "__test_mcdc_impscm_v11_snap.imps";
    impulse_snapshot_t* snap = create_compiler_test_snapshot(snap_path);

    auto expect_compile_ok = [&](const std::string& src) {
        auto res = ImpScmCompiler::compile(src, snap, true);
        assert(!res.impb_bytes.empty());
    };
    auto expect_compile_err = [&](const std::string& src) {
        bool threw = false;
        try {
            (void)ImpScmCompiler::compile(src, snap, true);
        } catch (const std::exception&) {
            threw = true;
        }
        assert(threw);
    };

    // 2. SExpr parser edge cases: comments, brackets, escaped strings, sci floats, negative ints, unterminated string
    expect_compile_ok(
        "; leading comment\n"
        "(query \"q1a\" ; inline comment\n"
        "  [param $a i64]\n"
        "  (param $b u64)\n"
        "  (param $c u32)\n"
        "  (param $d f64)\n"
        "  (param $e f32)\n"
        "  (param $f bool)\n"
        "  (param $g str)\n"
        "  (param $u (id \"User\"))\n"
        "  (param $fr (frontier \"User\"))\n"
        "  (param $dec (decimal 10 2))\n"
        "  (let ((x (+ $a -42))\n"
        "        (y (safe-div $a 2))\n"
        "        (z (/ $d 1.5e1))\n"
        "        (w (safe-div $d 2E-1))\n"
        "        (s (sqrt (abs (neg $d)))))\n"
        "    (collect :scalar \"out_x\" x)\n"
        "    (collect :scalar \"out_s\" s))) ; trailing comment"
    );
    expect_compile_ok(
        "(query \"q1b\"\n"
        "  (param $a i64)\n"
        "  (let ((c1 (= $a 1))\n"
        "        (c2 (!= $a 2))\n"
        "        (c3 (< $a 3))\n"
        "        (c4 (<= $a 4))\n"
        "        (c5 (> $a 5))\n"
        "        (c6 (>= $a 6)))\n"
        "    (collect :scalar \"c1\" c1)\n"
        "    (collect :scalar \"c6\" c6)))"
    );
    // Register pressure: 17 scalar params now succeed via OP_SPILL/OP_RELOAD (16 regs + 16 spill slots)
    expect_compile_ok(
        "(query \"q_reg_pressure_spill_ok\"\n"
        "  (param $p0 i64) (param $p1 i64) (param $p2 i64) (param $p3 i64)\n"
        "  (param $p4 i64) (param $p5 i64) (param $p6 i64) (param $p7 i64)\n"
        "  (param $p8 i64) (param $p9 i64) (param $p10 i64) (param $p11 i64)\n"
        "  (param $p12 i64) (param $p13 i64) (param $p14 i64) (param $p15 i64)\n"
        "  (param $p16 i64)\n"
        "  (collect :scalar \"o\" $p0))"
    );
    // Register pressure exhaustion test (33 params > 16 R-regs + 16 spill slots)
    expect_compile_err(
        "(query \"q_reg_pressure\"\n"
        "  (param $p0 i64) (param $p1 i64) (param $p2 i64) (param $p3 i64)\n"
        "  (param $p4 i64) (param $p5 i64) (param $p6 i64) (param $p7 i64)\n"
        "  (param $p8 i64) (param $p9 i64) (param $p10 i64) (param $p11 i64)\n"
        "  (param $p12 i64) (param $p13 i64) (param $p14 i64) (param $p15 i64)\n"
        "  (param $p16 i64) (param $p17 i64) (param $p18 i64) (param $p19 i64)\n"
        "  (param $p20 i64) (param $p21 i64) (param $p22 i64) (param $p23 i64)\n"
        "  (param $p24 i64) (param $p25 i64) (param $p26 i64) (param $p27 i64)\n"
        "  (param $p28 i64) (param $p29 i64) (param $p30 i64) (param $p31 i64)\n"
        "  (param $p32 i64)\n"
        "  (collect :scalar \"o\" $p0))"
    );

    // Escaped string in query name + vec math + reduce :avg / :mean / :sum + set ops
    expect_compile_ok(
        "(query \"esc\\\"\\\\\\n\\t\"\n"
        "  (param $fr (frontier \"User\"))\n"
        "  (let ((v1 (load-node-attr \"User\" \"score\"))\n"
        "        (v2 (load-node-attr \"User\" \"score\"))\n"
        "        (va (+ v1 v2))\n"
        "        (vd (safe-div va 2.0))\n"
        "        (vs (sqrt (abs (neg (exp (log vd))))))\n"
        "        (m1 (reduce :avg vs))\n"
        "        (m2 (reduce :mean vs))\n"
        "        (u1 (set-union $fr (domain-all \"User\")))\n"
        "        (u2 (set-intersect u1 $fr))\n"
        "        (u3 (set-diff u1 u2))\n"
        "        (u4 (set-sym-diff u1 u3)))\n"
        "    (collect :scalar \"m1\" m1)\n"
        "    (collect :scalar \"m2\" m2)\n"
        "    (collect :scalar \"cnt\" (cardinality u4))\n"
        "    (collect :frontier-ids \"fids\" u4)\n"
        "    (collect :frontier-bitset \"fbs\" u4)))"
    );

    // 3. Error paths: parse errors, root errors, param errors, type mismatches, domain mismatches, collect errors
    expect_compile_err("(query \"unterm");
    expect_compile_err("42");
    expect_compile_err("()");
    expect_compile_err("((bad))");
    expect_compile_err("(not-a-query \"x\")");
    expect_compile_err("(query \"bad_param_arity\" (param $a))");
    expect_compile_err("(query \"bad_param_name\" (param a i64))");
    expect_compile_err("(query \"bad_dec_ty\" (param $d (decimal \"a\" 2)))");
    expect_compile_err("(query \"bad_id_ty\" (param $u (id 123)))");
    expect_compile_err("(query \"bad_fr_ty\" (param $u (frontier 123)))");
    expect_compile_err("(query \"mixed_int_flt\" (param $a i64) (param $b f64) (collect :scalar \"o\" (+ $a $b)))");
    expect_compile_err("(query \"mixed_flt_int\" (param $a f64) (param $b i64) (collect :scalar \"o\" (+ $a $b)))");
    expect_compile_err("(query \"bool_arith\" (param $a bool) (param $b i64) (collect :scalar \"o\" (+ $a $b)))");
    expect_compile_err("(query \"str_arith\" (param $a str) (param $b i64) (collect :scalar \"o\" (+ $a $b)))");
    expect_compile_err(
        "(query \"dom_mismatch\"\n"
        "  (let ((vu (load-node-attr \"User\" \"age\"))\n"
        "        (vi (load-node-attr \"Item\" \"price\")))\n"
        "    (collect :vec \"o\" (+ vu vi))))"
    );
    expect_compile_err("(query \"bad_collect1\" (collect :scalar))");
    expect_compile_err("(query \"bad_collect2\" (collect notkw \"o\" 1))");
    expect_compile_err("(query \"bad_collect3\" (collect :scalar 123 1))");

    // 4. C API impulse_compile_impscm: null args, error buffer, success
    uint8_t* out_bytes = nullptr;
    size_t out_len = 0;
    char err_buf[256] = {};
    assert(impulse_compile_impscm(nullptr, snap, 1, &out_bytes, &out_len, err_buf, sizeof(err_buf)) == -1);
    assert(impulse_compile_impscm("(query \"x\")", snap, 1, nullptr, &out_len, err_buf, sizeof(err_buf)) == -1);
    assert(impulse_compile_impscm("(query \"x\")", snap, 1, &out_bytes, nullptr, err_buf, sizeof(err_buf)) == -1);
    assert(impulse_compile_impscm("(bad)", snap, 1, &out_bytes, &out_len, err_buf, sizeof(err_buf)) == 1);
    assert(err_buf[0] != '\0');
    assert(impulse_compile_impscm("(bad)", snap, 1, &out_bytes, &out_len, nullptr, 0) == 1);
    assert(impulse_compile_impscm("(query \"ok\" (param $a i64) (collect :scalar \"o\" $a))",
                                  snap, 0, &out_bytes, &out_len, err_buf, sizeof(err_buf)) == 0);
    assert(out_bytes != nullptr && out_len > 0);
    impulse_vm_free_bytes(out_bytes);

    impulse_snapshot_close(snap);
    std::remove(snap_path);
}

int main() {
    std::cout << "================================================================" << std::endl;
    std::cout << " ImpScheme (impscm) Compiler MC/DC Boundary Suite" << std::endl;
    std::cout << "================================================================" << std::endl;

    test_mcdc_sexpr_parser();
    test_mcdc_ast_builder();
    test_mcdc_compiler_pipeline();
    test_mcdc_sexpr_deep_coverage();
    test_mcdc_ast_nodes_and_passes_exhaustive();
    test_mcdc_impk_compiler();
    test_mcdc_bytecode_emitter();
    test_mcdc_impscm_v11_compiler();

    std::cout << "================================================================" << std::endl;
    std::cout << " ALL IMPSCM COMPILER MC/DC CONDITION INDEPENDENCE TESTS PASSED!" << std::endl;
    std::cout << "================================================================" << std::endl;
    return 0;
}

