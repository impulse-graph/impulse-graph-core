use impulse_graph_tooling::commands;
use impulse_graph_tooling::compiler::{self, LanguageTarget};
use std::env;
use std::fs;
use std::path::{Path, PathBuf};

fn build_compiler_test_snapshot(tag: &str) -> PathBuf {
    let temp_dir = env::temp_dir().join("impulse_compiler_tests");
    let _ = fs::create_dir_all(&temp_dir);
    let snapshot_path = temp_dir.join(format!("{}.imps", tag));
    let manifest_path = Path::new("tests/fixtures/unified_benchmark_graph.json");
    assert!(
        manifest_path.exists(),
        "Test graph manifest missing at tests/fixtures/unified_benchmark_graph.json"
    );
    commands::compile::run(manifest_path, &snapshot_path)
        .expect("Failed to build temporary .imps snapshot for compiler tests");
    snapshot_path
}

#[test]
fn test_compile_cypher_to_impas() {
    let source = "MATCH (u:User)-[:Follows]->(v:User) RETURN v";
    let asm_res = compiler::compile_script_to_impas(source, LanguageTarget::Cypher);
    assert!(asm_res.is_ok(), "compile Cypher failed: {:?}", asm_res);

    let asm = asm_res.unwrap();
    assert!(
        asm.contains(".version"),
        "Assembly missing .version header: {}",
        asm
    );
    assert!(
        asm.contains("WALK") || asm.contains("SPMV"),
        "Assembly missing traversal opcode: {}",
        asm
    );
    assert!(asm.contains("HALT"), "Assembly missing HALT: {}", asm);
}

#[test]
fn test_compile_implog_to_impas() {
    let snapshot_path = build_compiler_test_snapshot("implog_compiler_test");
    let source = "can_view(U, D) :- direct_member(U, G), doc_viewer(G, D).\n?- can_view($u, D).";
    let asm_res = compiler::compile_script_to_impas_with_snapshot(
        Some(&snapshot_path),
        source,
        LanguageTarget::ImpLog,
    );
    assert!(asm_res.is_ok(), "compile ImpLog failed: {:?}", asm_res);

    let asm = asm_res.unwrap();
    assert!(
        asm.contains(".version"),
        "Assembly missing .version header: {}",
        asm
    );
    assert!(
        asm.contains("WALK") || asm.contains("COLLECT"),
        "Assembly missing expected instructions: {}",
        asm
    );
    assert!(asm.contains("HALT"), "Assembly missing HALT: {}", asm);

    // Negative: v0.11 ImpLog compilation without a snapshot must be rejected cleanly
    let no_snap = compiler::compile_script_to_impas(source, LanguageTarget::ImpLog);
    assert!(
        no_snap.is_err(),
        "Expected ImpLog compile without snapshot to fail"
    );
    let _ = fs::remove_file(&snapshot_path);
}

#[test]
fn test_compile_impk_to_impas() {
    let snapshot_path = build_compiler_test_snapshot("impk_compiler_test");
    let source = "x = vec_fill(\"Vertex\", f64, 1.0)\nv = spmv(FOLLOWS, x)\ncollect v";
    let asm_res = compiler::compile_script_to_impas_with_snapshot(
        Some(&snapshot_path),
        source,
        LanguageTarget::ImpK,
    );
    assert!(asm_res.is_ok(), "compile ImpK failed: {:?}", asm_res);

    let asm = asm_res.unwrap();
    assert!(
        asm.contains(".version"),
        "Assembly missing .version header: {}",
        asm
    );
    assert!(
        asm.contains("WALK") || asm.contains("SPMV"),
        "Assembly missing traversal opcode: {}",
        asm
    );

    // Negative: v0.11 ImpK compilation without a snapshot must be rejected cleanly
    let no_snap = compiler::compile_script_to_impas(source, LanguageTarget::ImpK);
    assert!(
        no_snap.is_err(),
        "Expected ImpK compile without snapshot to fail"
    );
    let _ = fs::remove_file(&snapshot_path);
}

#[test]
fn test_compile_impscm_to_impas() {
    let source = "(csr-walk \"edge\")";
    let asm_res = compiler::compile_to_impas(source);
    assert!(asm_res.is_ok(), "compile ImpScheme failed: {:?}", asm_res);

    let asm = asm_res.unwrap();
    assert!(
        asm.contains(".version"),
        "Assembly missing .version header: {}",
        asm
    );
    assert!(asm.contains("HALT"), "Assembly missing HALT: {}", asm);
}
