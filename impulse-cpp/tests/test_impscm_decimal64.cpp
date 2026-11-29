#include "vm/impulse_impscm.hpp"
#include "impulse_cypher.hpp"
#include "impulse_graph.h"
#include "impulse_index.h"
#include "impulse_vm.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace impulse::compiler;
using namespace impulse::compiler;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; \
            std::abort();                                                                       \
        }                                                                                       \
    } while (0)

namespace {

struct AlignedWorkspace {
    void* buf = nullptr;
    impulse_vm_workspace_t* ws = nullptr;
    explicit AlignedWorkspace(size_t bytes = 4 * 1024 * 1024) {
        size_t aligned = ((bytes + 127) / 128) * 128;
#if defined(_MSC_VER)
        buf = _aligned_malloc(aligned, 128);
#else
        if (posix_memalign(&buf, 128, aligned) != 0) buf = nullptr;
#endif
        CHECK(buf != nullptr);
        std::memset(buf, 0, aligned);
        impulse_vm_status_t rc = impulse_workspace_init(buf, aligned, &ws);
        CHECK(rc == IMPULSE_VM_OK && ws != nullptr);
    }
    ~AlignedWorkspace() {
        if (buf) {
#if defined(_MSC_VER)
            _aligned_free(buf);
#else
            std::free(buf);
#endif
        }
    }
};

static int64_t exec_scalar_i64(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap,
    const std::vector<impulse_vm_param_binding_t>& bindings = {},
    impulse_vm_status_t expected_status = IMPULSE_VM_OK
) {
    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    params.bindings = bindings.empty() ? nullptr : bindings.data();
    params.binding_count = static_cast<uint32_t>(bindings.size());
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, aw.ws, nullptr, 0, &out_bytes);
    CHECK(rc == expected_status);
    if (expected_status != IMPULSE_VM_OK) return 0;
    impulse_vm_output_view_t view{};
    CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
    CHECK(view.length == 1 && view.i64_data != nullptr);
    return view.i64_data[0];
}

static std::vector<int64_t> exec_vec_i64(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap,
    const std::vector<impulse_vm_param_binding_t>& bindings = {}
) {
    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    params.bindings = bindings.empty() ? nullptr : bindings.data();
    params.binding_count = static_cast<uint32_t>(bindings.size());
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, aw.ws, nullptr, 0, &out_bytes);
    if (rc != IMPULSE_VM_OK) {
        std::cerr << "exec_vec_i64 failed: rc=" << rc << "\n";
    }
    CHECK(rc == IMPULSE_VM_OK);
    impulse_vm_output_view_t view{};
    CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
    if (view.length == 0) return {};
    CHECK(view.i64_data != nullptr);
    return std::vector<int64_t>(view.i64_data, view.i64_data + view.length);
}

static void assert_compile_error(const std::string& src, const impulse_snapshot_t* snap, const std::string& expected_prefix) {
    bool threw = false;
    try {
        (void)ImpScmCompiler::compile(src, snap, true);
    } catch (const std::exception& ex) {
        threw = true;
        std::string msg = ex.what();
        CHECK(msg.find(expected_prefix) != std::string::npos);
    }
    CHECK(threw);
}

void test_exact_parser_and_boundary_folder() {
    CHECK(parse_decimal_unscaled_exact("19.99", 18, 2) == 1999LL);
    CHECK(parse_decimal_unscaled_exact("-0.05", 10, 2) == -5LL);
    CHECK(parse_decimal_unscaled_exact("42", 10, 2) == 4200LL);
    // Above 2^53 (exact base-10, no double drift)
    CHECK(parse_decimal_unscaled_exact("9007199254740993.01", 18, 2) == 900719925474099301LL);

    bool threw = false;
    try { (void)parse_decimal_unscaled_exact("1.234", 10, 2); } catch (const std::exception&) { threw = true; }
    CHECK(threw);

    threw = false;
    try { (void)parse_decimal_unscaled_exact("1000.00", 5, 2); } catch (const std::exception&) { threw = true; }
    CHECK(threw);

    // Boundary folding: DECIMAL(10, 2) vs 19.995 (scale 3)
    auto f_gt = fold_decimal_comparison(DecimalCmpOp::GT, 10, 2, 19995LL, 3);
    CHECK(f_gt.kind == DecimalFoldKind::COMPARE && f_gt.op == DecimalCmpOp::GE && f_gt.threshold_unscaled == 2000LL);

    auto f_le = fold_decimal_comparison(DecimalCmpOp::LE, 10, 2, 19995LL, 3);
    CHECK(f_le.kind == DecimalFoldKind::COMPARE && f_le.op == DecimalCmpOp::LE && f_le.threshold_unscaled == 1999LL);

    auto f_eq = fold_decimal_comparison(DecimalCmpOp::EQ, 10, 2, 19995LL, 3);
    CHECK(f_eq.kind == DecimalFoldKind::ALWAYS_FALSE);

    auto f_ne = fold_decimal_comparison(DecimalCmpOp::NE, 10, 2, 19995LL, 3);
    CHECK(f_ne.kind == DecimalFoldKind::ALWAYS_TRUE);

    // Negative fractional boundary folding: DECIMAL(10, 2) vs -19.995 (floorDiv(-19995, 10) == -2000)
    auto fn_gt = fold_decimal_comparison(DecimalCmpOp::GT, 10, 2, -19995LL, 3);
    CHECK(fn_gt.kind == DecimalFoldKind::COMPARE && fn_gt.op == DecimalCmpOp::GE && fn_gt.threshold_unscaled == -1999LL);

    auto fn_lt = fold_decimal_comparison(DecimalCmpOp::LT, 10, 2, -19995LL, 3);
    CHECK(fn_lt.kind == DecimalFoldKind::COMPARE && fn_lt.op == DecimalCmpOp::LE && fn_lt.threshold_unscaled == -2000LL);

    // Out-of-range saturation
    auto f_above = fold_decimal_comparison(DecimalCmpOp::GT, 4, 2, 10000LL, 2);
    CHECK(f_above.kind == DecimalFoldKind::ALWAYS_FALSE);
    auto f_below = fold_decimal_comparison(DecimalCmpOp::GT, 4, 2, -10000LL, 2);
    CHECK(f_below.kind == DecimalFoldKind::ALWAYS_TRUE);

    std::cout << "  [PASS] exact base-10 parser & DecimalBoundaryFolder\n";
}

void test_coercion_matrix_and_casts() {
    // 1. DECIMAL(10, 2) + DECIMAL(10, 4) -> scale 4
    {
        auto r = ImpScmCompiler::compile(
            "(query (collect :scalar \"sum\" (+ (dec \"10.50\" 10 2) (dec \"1.2345\" 10 4))))",
            nullptr, true);
        CHECK(r.output_schema.size() == 1);
        CHECK(r.output_schema[0].is_decimal && r.output_schema[0].scale == 4);
        CHECK(exec_scalar_i64(r, nullptr) == 117345LL);
    }

    // 2. DECIMAL(10, 2) + INT (exact promotion to DECIMAL(18, 0))
    {
        auto r = ImpScmCompiler::compile(
            "(query (collect :scalar \"sum\" (+ (dec \"19.99\" 10 2) 5)))",
            nullptr, true);
        CHECK(r.output_schema[0].is_decimal && r.output_schema[0].scale == 2);
        CHECK(exec_scalar_i64(r, nullptr) == 2499LL);
    }

    // 3. DECIMAL * DECIMAL
    {
        auto r = ImpScmCompiler::compile(
            "(query (collect :scalar \"prod\" (* (dec \"12.50\" 10 2) (dec \"2.00\" 10 2))))",
            nullptr, true);
        CHECK(r.output_schema[0].is_decimal && r.output_schema[0].scale == 4);
        CHECK(exec_scalar_i64(r, nullptr) == 250000LL);
    }

    // 4. DECIMAL / DECIMAL and safe-div (0-guarded)
    {
        auto r = ImpScmCompiler::compile(
            "(query (collect :scalar \"q\" (/ (dec \"10.00\" 10 2) (dec \"4.00\" 10 2))))",
            nullptr, true);
        CHECK(r.output_schema[0].is_decimal && r.output_schema[0].scale == 6);
        CHECK(exec_scalar_i64(r, nullptr) == 2500000LL);

        // safe-div by zero returns NULL (status OK, valid_bits == 0)
        auto r_safe = ImpScmCompiler::compile(
            "(query (collect :scalar \"q\" (safe-div (dec \"10.00\" 10 2) (dec \"0.00\" 10 2))))",
            nullptr, true);
        AlignedWorkspace aw;
        impulse_vm_params_t params{};
        params.gas_limit = UINT64_MAX;
        size_t out_bytes = 0;
        CHECK(impulse_vm_execute(
            r_safe.impb_bytes.data(), r_safe.impb_bytes.size(),
            nullptr, &params, aw.ws, nullptr, 0, &out_bytes) == IMPULSE_VM_OK);
        impulse_vm_output_view_t view{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
        CHECK(view.valid_bits != nullptr && (view.valid_bits[0] & 1ULL) == 0ULL);
    }

    // 5. Explicit casts: DECIMAL -> DECIMAL (round_scale), INT -> DECIMAL, DECIMAL -> I64
    {
        auto r1 = ImpScmCompiler::compile(
            "(query (collect :scalar \"c\" (cast (dec \"19.995\" 10 3) (decimal 10 2))))",
            nullptr, true);
        CHECK(r1.output_schema[0].precision == 10 && r1.output_schema[0].scale == 2);
        CHECK(exec_scalar_i64(r1, nullptr) == 2000LL);

        auto r2 = ImpScmCompiler::compile(
            "(query (collect :scalar \"c\" (cast (dec \"19.99\" 10 2) i64)))",
            nullptr, true);
        CHECK(!r2.output_schema[0].is_decimal && r2.output_schema[0].type == "I64");
        CHECK(exec_scalar_i64(r2, nullptr) == 19LL);
    }

    // 6. Strict TYPE_MISMATCH rejections
    assert_compile_error("(query (+ (dec \"1.00\" 10 2) 1.5))", nullptr, "TYPE_MISMATCH");
    assert_compile_error("(query (+ (dec \"1.00\" 10 2) \"abc\"))", nullptr, "TYPE_MISMATCH");
    assert_compile_error("(query (+ (dec \"1.00\" 10 2) #t))", nullptr, "TYPE_MISMATCH");
    assert_compile_error("(query (log (dec \"1.00\" 10 2)))", nullptr, "TYPE_MISMATCH");

    std::cout << "  [PASS] DECIMAL coercion matrix, safe-div, casts, and TYPE_MISMATCH rejections\n";
}

void test_e2e_financial_ledger_and_cypher_v11() {
    const std::string snap_path =
        (std::filesystem::temp_directory_path() / "test_impscm_decimal64_ledger.imps").string();

    // Build a 4-account financial ledger .imps snapshot with DECIMAL(18, 2) balances
    // Includes values > 2^53 to verify exact 64-bit integer min/max with zero f64 loss.
    const int64_t balances[4] = {
        1000LL,                  // Account 0: 10.00
        2550LL,                  // Account 1: 25.50
        900719925474099301LL,    // Account 2: 9007199254740993.01 (> 2^53)
        900719925474099302LL     // Account 3: 9007199254740993.02 (> 2^53, differs by 1 cent)
    };
    const uint32_t row_offsets[5] = {0, 2, 3, 3, 3};
    const uint32_t col_indices[3] = {1, 2, 3};
    const int64_t transfer_amounts[3] = {525LL, 1000LL, 250LL}; // 5.25, 10.00, 2.50

    impulse_writer_t* w = impulse_writer_create(snap_path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, 1, "Account") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
    CHECK(impulse_writer_add_domain_attribute_decimal64(
        w, 0, "balance", 0x15, 1, 18, 2, balances, sizeof(balances)) == IMPULSE_OK);
    CHECK(impulse_writer_add_relation(
        w, 0, 0, 0, 4, 3, 0,
        row_offsets, sizeof(row_offsets),
        col_indices, sizeof(col_indices)) == IMPULSE_OK);
    CHECK(impulse_writer_set_metadata(w, "relation.0.name", "TRANSFER") == IMPULSE_OK);
    CHECK(impulse_writer_add_attribute_decimal64(
        w, 0, "amount", 0x15, 1, 18, 2, transfer_amounts, sizeof(transfer_amounts)) == IMPULSE_OK);
    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(snap_path.c_str(), &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);

    // 1. Exact reduce :max and :min above 2^53 (must distinguish ...302 vs ...301)
    {
        auto r_max = ImpScmCompiler::compile(
            "(query (let ((b (load-node-attr \"Account\" \"balance\"))) (collect :scalar \"mx\" (reduce :max b))))",
            snap, true);
        CHECK(r_max.output_schema[0].is_decimal && r_max.output_schema[0].precision == 18 && r_max.output_schema[0].scale == 2);
        CHECK(exec_scalar_i64(r_max, snap) == 900719925474099302LL);

        auto r_min = ImpScmCompiler::compile(
            "(query (let ((b (load-node-attr \"Account\" \"balance\"))) (collect :scalar \"mn\" (reduce :min b))))",
            snap, true);
        CHECK(exec_scalar_i64(r_min, snap) == 1000LL);
    }

    // 2. node-filter with compile-time boundary folding (19.995 -> >= 20.00 -> Accounts 1, 2, 3)
    {
        auto r = ImpScmCompiler::compile(
            "(query (let ((f (node-filter (domain-all \"Account\") \"balance\" > (dec \"19.995\" 5 3)))) "
            "  (collect :frontier-ids \"ids\" f)))",
            snap, true);
        auto ids = exec_vec_i64(r, snap);
        CHECK(ids.size() == 3 && ids[0] == 1 && ids[1] == 2 && ids[2] == 3);
    }

    // 3. edge-stream scatter-add (0x37.scatter_add_chk) over TRANSFER.amount
    {
        auto r = ImpScmCompiler::compile(
            "(query (let ((acc (vec-fill \"Account\" (decimal 18 2) 0)) "
            "             (f (domain-all \"Account\"))) "
            "  (edge-stream :fwd \"TRANSFER\" f (lambda (u v e) "
            "    (scatter-add acc v (edge-attr e \"amount\")))) "
            "  (collect :vec \"inflow\" acc)))",
            snap, true);
        CHECK(r.output_schema[0].is_decimal && r.output_schema[0].scale == 2);
        auto inflow = exec_vec_i64(r, snap);
        CHECK(inflow.size() == 4);
        CHECK(inflow[0] == 0LL && inflow[1] == 525LL && inflow[2] == 1000LL && inflow[3] == 250LL);
    }

    // 4. Cypher -> ImpScheme v11 with $min_bal DECIMAL(18, 2) param and 19.99d literal
    {
        std::unordered_map<std::string, CypherCompiler::ParamTypeSpec> ptypes;
        ptypes["min_bal"] = {"DECIMAL", 18, 2, ""};
        std::string scm = CypherCompiler::lower_to_impscm(
            "MATCH (a:Account) WHERE a.balance >= $min_bal RETURN count(a)", ptypes);
        auto compiled = ImpScmCompiler::compile(scm, snap, true);
        CHECK(compiled.param_schema.size() == 1);
        CHECK(compiled.param_schema[0].is_decimal && compiled.param_schema[0].scale == 2);

        impulse_vm_param_binding_t pb{};
        pb.param_id = 0;
        pb.kind = IMPULSE_VM_PARAM_SCALAR_I64;
        pb.scalar_bits = static_cast<uint64_t>(1999LL); // 19.99
        CHECK(exec_scalar_i64(compiled, snap, {pb}) == 3LL);
    }
    {
        std::string scm = CypherCompiler::lower_to_impscm(
            "MATCH (a:Account) WHERE a.balance >= 19.99d AND a.balance <= CAST(30.00 AS DECIMAL(18, 2)) RETURN sum(a.balance)");
        auto compiled = ImpScmCompiler::compile(scm, snap, true);
        CHECK(compiled.output_schema[0].is_decimal && compiled.output_schema[0].scale == 2);
        CHECK(exec_scalar_i64(compiled, snap) == 2550LL);
    }

    // 5. Audit regression #2: Cypher string escaping
    {
        std::string scm = CypherCompiler::lower_to_impscm(
            "MATCH (a:Account) WHERE a.tag = 'foo\"bar\\baz' RETURN count(a)");
        CHECK(scm.find("\"foo\\\"bar\\\\baz\"") != std::string::npos);
    }

    // 6. Audit regression #4: mixed-scale +/- inside filtered edge-stream (morsel V12..V15 reuse)
    //    and safe-div vec/vec inside edge-stream
    {
        auto r_ms = ImpScmCompiler::compile(
            "(query (let ((acc (vec-fill \"Account\" (decimal 18 4) 0)) "
            "             (f (domain-all \"Account\"))) "
            "  (edge-stream :fwd \"TRANSFER\" f (lambda (u v e) "
            "    (where (> (edge-attr e \"amount\") (dec \"1.00\" 10 2))) "
            "    (scatter-add acc v (+ (edge-attr e \"amount\") (cast (attr u \"balance\") (decimal 18 4)))))) "
            "  (collect :vec \"inflow\" acc)))",
            snap, true);
        auto res_ms = exec_vec_i64(r_ms, snap);
        CHECK(res_ms.size() == 4);

        auto r_sdiv_morsel = ImpScmCompiler::compile(
            "(query (let ((acc (vec-fill \"Account\" (decimal 18 6) 0)) "
            "             (f (domain-all \"Account\"))) "
            "  (edge-stream :fwd \"TRANSFER\" f (lambda (u v e) "
            "    (where (> (edge-attr e \"amount\") (dec \"1.00\" 10 2))) "
            "    (scatter-add acc v (safe-div (edge-attr e \"amount\") (attr u \"balance\"))))) "
            "  (collect :vec \"ratio\" acc)))",
            snap, true);
        auto res_sd = exec_vec_i64(r_sdiv_morsel, snap);
        CHECK(res_sd.size() == 4);
    }

    // 7. Audit regression #5 & #7: unary '-' in CAST and rounding CAST(19.995d AS DECIMAL(10, 2))
    {
        std::unordered_map<std::string, CypherCompiler::ParamTypeSpec> ptypes;
        ptypes["p"] = {"DECIMAL", 18, 2, ""};
        std::string scm_neg = CypherCompiler::lower_to_impscm(
            "MATCH (a:Account) WHERE a.balance >= CAST(-$p AS DECIMAL(18, 2)) RETURN count(a)", ptypes);
        CHECK(scm_neg.find("(cast (- 0 $p) (decimal 18 2))") != std::string::npos);

        bool threw_neg_str = false;
        try {
            (void)CypherCompiler::lower_to_impscm(
                "MATCH (a:Account) WHERE a.balance >= CAST(-'19.99' AS DECIMAL(18, 2)) RETURN count(a)");
        } catch (const std::exception&) {
            threw_neg_str = true;
        }
        CHECK(threw_neg_str);

        std::string scm_round = CypherCompiler::lower_to_impscm(
            "MATCH (a:Account) WHERE a.balance >= CAST(19.995d AS DECIMAL(10, 2)) RETURN count(a)");
        CHECK(scm_round.find("(cast (dec \"19.995\" 5 3) (decimal 10 2))") != std::string::npos);
        auto comp_round = ImpScmCompiler::compile(scm_round, snap, true);
        CHECK(exec_scalar_i64(comp_round, snap) == 3LL);
    }

    // 8. Audit regression #6: scalar NULL divisor in safe-div with raw_k > 18 must return NULL without overflow
    {
        auto r_null_div = ImpScmCompiler::compile(
            "(query (param $d (decimal 18 16)) "
            "  (collect :scalar \"q\" (safe-div (dec \"9999999999999999.00\" 18 2) $d)))",
            snap, true);
        AlignedWorkspace aw;
        impulse_vm_param_binding_t pb{};
        pb.param_id = 0;
        pb.kind = IMPULSE_VM_PARAM_SCALAR_NULL;
        impulse_vm_params_t params{};
        params.gas_limit = UINT64_MAX;
        params.bindings = &pb;
        params.binding_count = 1;
        size_t out_bytes = 0;
        CHECK(impulse_vm_execute(
            r_null_div.impb_bytes.data(), r_null_div.impb_bytes.size(),
            snap, &params, aw.ws, nullptr, 0, &out_bytes) == IMPULSE_VM_OK);
        impulse_vm_output_view_t view{};
        CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
        CHECK(view.valid_bits != nullptr && (view.valid_bits[0] & 1ULL) == 0ULL);
    }

    // 9. Audit regression #8 & #11: non-decimal scalar - vec, scalar + vec, and vec-fill type mismatch
    {
        auto exec_vec_f64 = [&](const ImpScmCompileResult& compiled) -> std::vector<double> {
            AlignedWorkspace aw;
            impulse_vm_params_t params{};
            params.gas_limit = UINT64_MAX;
            size_t out_bytes = 0;
            CHECK(impulse_vm_execute(
                compiled.impb_bytes.data(), compiled.impb_bytes.size(),
                snap, &params, aw.ws, nullptr, 0, &out_bytes) == IMPULSE_VM_OK);
            impulse_vm_output_view_t view{};
            CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
            CHECK(view.length > 0 && view.f64_data != nullptr);
            return std::vector<double>(view.f64_data, view.f64_data + view.length);
        };
        auto r_sub = ImpScmCompiler::compile(
            "(query (collect :vec \"v\" (- 100.0 (vec-fill \"Account\" f64 30.0))))", snap, true);
        auto v_sub = exec_vec_f64(r_sub);
        CHECK(v_sub.size() == 4 && v_sub[0] == 70.0 && v_sub[3] == 70.0);

        auto r_add = ImpScmCompiler::compile(
            "(query (collect :vec \"v\" (+ 10.0 (vec-fill \"Account\" f64 30.0))))", snap, true);
        auto v_add = exec_vec_f64(r_add);
        CHECK(v_add.size() == 4 && v_add[0] == 40.0);

        assert_compile_error("(query (vec-fill \"Account\" f64 10))", snap, "TYPE_MISMATCH");
    }

    impulse_snapshot_close(snap);
    std::remove(snap_path.c_str());
    std::cout << "  [PASS] E2E financial ledger (.imps) + Cypher v11 DECIMAL64 execution\n";
}

static size_t count_opcode(const ImpScmCompileResult& compiled, impulse::vm::Opcode op) {
    const uint8_t target = static_cast<uint8_t>(op);
    size_t count = 0;
    for (uint64_t w : compiled.code_words) {
        if (static_cast<uint8_t>(w & 0xFFu) == target) {
            ++count;
        }
    }
    return count;
}

void test_decimal_dce_and_constant_folding() {
    const std::string snap_path = "test_impscm_decimal_dce.imps";

    const int64_t balances[4] = {1000LL, 2550LL, 5000LL, 9999LL}; // 10.00, 25.50, 50.00, 99.99

    // Nullable DECIMAL(10, 2): 128-byte padded validity bitmap + 4 * int64_t payload
    // Valid accounts: 0 and 2 (bits 0 and 2 set => 0b0101 = 0x05); accounts 1 and 3 are NULL.
    std::vector<uint8_t> nullable_buf(128u + sizeof(balances), 0u);
    nullable_buf[0] = 0x05u;
    const int64_t nullable_vals[4] = {1000LL, 0LL, 5000LL, 0LL};
    std::memcpy(nullable_buf.data() + 128u, nullable_vals, sizeof(nullable_vals));

    const uint32_t row_offsets[5] = {0, 1, 2, 3, 3};
    const uint32_t col_indices[3] = {1, 2, 3};

    impulse_writer_t* w = impulse_writer_create(snap_path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, 1, "Account") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, 4) == IMPULSE_OK);
    CHECK(impulse_writer_add_domain_attribute_decimal64(
        w, 0, "balance", 0x15, 1, 10, 2, balances, sizeof(balances)) == IMPULSE_OK);
    CHECK(impulse_writer_add_domain_attribute_decimal64(
        w, 0, "nullable_bal", 0x95, 1, 10, 2, nullable_buf.data(), nullable_buf.size()) == IMPULSE_OK);
    CHECK(impulse_writer_add_relation(
        w, 0, 0, 0, 4, 3, 0,
        row_offsets, sizeof(row_offsets),
        col_indices, sizeof(col_indices)) == IMPULSE_OK);
    CHECK(impulse_writer_set_metadata(w, "relation.0.name", "TRANSFER") == IMPULSE_OK);
    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(snap_path.c_str(), &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);

    // 1. Non-nullable ALWAYS_TRUE elides OP_NODE_FILTER completely; nullable ALWAYS_TRUE emits IS_NOT_NULL
    {
        auto r_nonnull = ImpScmCompiler::compile(
            "(query (let ((f (node-filter (domain-all \"Account\") \"balance\" != (dec \"19.995\" 5 3)))) "
            "  (collect :frontier-ids \"ids\" f)))",
            snap, true);
        CHECK(count_opcode(r_nonnull, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        auto ids = exec_vec_i64(r_nonnull, snap);
        CHECK(ids.size() == 4 && ids[0] == 0 && ids[1] == 1 && ids[2] == 2 && ids[3] == 3);

        auto r_nullable = ImpScmCompiler::compile(
            "(query (let ((f (node-filter (domain-all \"Account\") \"nullable_bal\" != (dec \"19.995\" 5 3)))) "
            "  (collect :frontier-ids \"ids\" f)))",
            snap, true);
        CHECK(count_opcode(r_nullable, impulse::vm::Opcode::OP_NODE_FILTER) == 1u);
        auto nids = exec_vec_i64(r_nullable, snap);
        CHECK(nids.size() == 2 && nids[0] == 0 && nids[1] == 2);
    }

    // 2. Multi-hop ALWAYS_FALSE + (empty-frontier ...) + empty (seed ...) DCE
    {
        auto r_dead = ImpScmCompiler::compile(
            "(query (let ((f0 (node-filter (domain-all \"Account\") \"balance\" = (dec \"19.995\" 5 3))) "
            "             (f1 (node-filter f0 \"balance\" > (dec \"10.00\" 10 2))) "
            "             (f2 (walk :fwd \"TRANSFER\" f1)) "
            "             (f3 (node-filter f2 \"balance\" < (dec \"90.00\" 10 2))) "
            "             (f4 (set-intersect f3 (domain-all \"Account\"))) "
            "             (f5 (set-diff f4 (seed \"Account\" 1)))) "
            "  (collect :frontier-ids \"ids\" f5)))",
            snap, true);
        CHECK(count_opcode(r_dead, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(count_opcode(r_dead, impulse::vm::Opcode::OP_WALK) == 0u);
        CHECK(count_opcode(r_dead, impulse::vm::Opcode::OP_SET_OP) == 0u);
        auto ids = exec_vec_i64(r_dead, snap);
        CHECK(ids.empty());

        auto r_ef = ImpScmCompiler::compile(
            "(query (let ((f0 (empty-frontier \"Account\")) "
            "             (f1 (walk :fwd \"TRANSFER\" f0)) "
            "             (f2 (node-filter f1 \"balance\" > (dec \"1.00\" 10 2)))) "
            "  (collect :frontier-ids \"ids\" f2)))",
            snap, true);
        CHECK(count_opcode(r_ef, impulse::vm::Opcode::OP_WALK) == 0u);
        CHECK(count_opcode(r_ef, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(exec_vec_i64(r_ef, snap).empty());

        auto r_union = ImpScmCompiler::compile(
            "(query (let ((f (set-union (empty-frontier \"Account\") (seed \"Account\" 2)))) "
            "  (collect :frontier-ids \"ids\" f)))",
            snap, true);
        CHECK(count_opcode(r_union, impulse::vm::Opcode::OP_SET_OP) == 0u);
        auto uids = exec_vec_i64(r_union, snap);
        CHECK(uids.size() == 1 && uids[0] == 2);

        auto r_seed_empty = ImpScmCompiler::compile(
            "(query (let ((f (set-diff (seed \"Account\" 2) (seed \"Account\")))) "
            "  (collect :frontier-ids \"ids\" f)))",
            snap, true);
        CHECK(count_opcode(r_seed_empty, impulse::vm::Opcode::OP_SET_OP) == 0u);
        auto sids = exec_vec_i64(r_seed_empty, snap);
        CHECK(sids.size() == 1 && sids[0] == 2);
    }

    // 3. Compile-time DECIMAL64 constant folding (0 OP_SCALAR_DECIMAL_ALU)
    {
        auto r_mul = ImpScmCompiler::compile(
            "(query (collect :scalar \"v\" (* (dec \"10.00\" 10 2) (dec \"1.0825\" 10 4))))",
            nullptr, true);
        CHECK(count_opcode(r_mul, impulse::vm::Opcode::OP_SCALAR_DECIMAL_ALU) == 0u);
        CHECK(r_mul.output_schema[0].is_decimal && r_mul.output_schema[0].scale == 6);
        CHECK(exec_scalar_i64(r_mul, nullptr) == 10825000LL);

        auto r_add = ImpScmCompiler::compile(
            "(query (collect :scalar \"v\" (+ (dec \"1.50\" 10 2) (dec \"0.005\" 10 3))))",
            nullptr, true);
        CHECK(count_opcode(r_add, impulse::vm::Opcode::OP_SCALAR_DECIMAL_ALU) == 0u);
        CHECK(r_add.output_schema[0].scale == 3);
        CHECK(exec_scalar_i64(r_add, nullptr) == 1505LL);

        auto r_sub = ImpScmCompiler::compile(
            "(query (collect :scalar \"v\" (- (dec \"10.00\" 10 2) (dec \"0.005\" 10 3))))",
            nullptr, true);
        CHECK(count_opcode(r_sub, impulse::vm::Opcode::OP_SCALAR_DECIMAL_ALU) == 0u);
        CHECK(r_sub.output_schema[0].scale == 3);
        CHECK(exec_scalar_i64(r_sub, nullptr) == 9995LL);

        auto r_div = ImpScmCompiler::compile(
            "(query (collect :scalar \"v\" (/ (dec \"10.00\" 10 2) (dec \"4\" 10 0))))",
            nullptr, true);
        CHECK(count_opcode(r_div, impulse::vm::Opcode::OP_SCALAR_DECIMAL_ALU) == 0u);
        CHECK(r_div.output_schema[0].scale == 6);
        CHECK(exec_scalar_i64(r_div, nullptr) == 2500000LL);

        auto r_sdiv = ImpScmCompiler::compile(
            "(query (collect :scalar \"v\" (safe-div (dec \"10.00\" 10 2) (dec \"4\" 10 0))))",
            nullptr, true);
        CHECK(count_opcode(r_sdiv, impulse::vm::Opcode::OP_SCALAR_DECIMAL_ALU) == 0u);
        CHECK(exec_scalar_i64(r_sdiv, nullptr) == 2500000LL);

        // Chained constant folding straight into node-filter boundary folding:
        // balance > 10.00 * 1.0825 (= 10.825) => balance >= 10.83 => accounts {1, 2, 3}
        auto r_chain = ImpScmCompiler::compile(
            "(query (let ((f (node-filter (domain-all \"Account\") \"balance\" > "
            "                   (* (dec \"10.00\" 10 2) (dec \"1.0825\" 10 4))))) "
            "  (collect :frontier-ids \"ids\" f)))",
            snap, true);
        CHECK(count_opcode(r_chain, impulse::vm::Opcode::OP_SCALAR_DECIMAL_ALU) == 0u);
        auto cids = exec_vec_i64(r_chain, snap);
        CHECK(cids.size() == 3 && cids[0] == 1 && cids[1] == 2 && cids[2] == 3);

        // Graceful runtime fallback on compile-time overflow and div-by-zero
        auto r_ovf = ImpScmCompiler::compile(
            "(query (collect :scalar \"v\" (* (dec \"999999999999999999\" 18 0) (dec \"10\" 18 0))))",
            nullptr, true);
        CHECK(count_opcode(r_ovf, impulse::vm::Opcode::OP_SCALAR_DECIMAL_ALU) >= 1u);
        (void)exec_scalar_i64(r_ovf, nullptr, {}, IMPULSE_VM_ERR_ARITHMETIC_OVERFLOW);

        auto r_dbz = ImpScmCompiler::compile(
            "(query (collect :scalar \"v\" (/ (dec \"10.00\" 10 2) (dec \"0.00\" 10 2))))",
            nullptr, true);
        CHECK(count_opcode(r_dbz, impulse::vm::Opcode::OP_SCALAR_DECIMAL_ALU) >= 1u);
        (void)exec_scalar_i64(r_dbz, nullptr, {}, IMPULSE_VM_ERR_DIV_BY_ZERO);
    }

    impulse_snapshot_close(snap);
    std::remove(snap_path.c_str());
    std::cout << "  [PASS] non-nullable ALWAYS_TRUE elision, known_empty DCE, & DECIMAL64 constant folding\n";
}

static bool exec_scalar_3vl(
    const ImpScmCompileResult& compiled,
    const impulse_snapshot_t* snap,
    bool* out_valid,
    int64_t* out_val
) {
    AlignedWorkspace aw;
    impulse_vm_params_t params{};
    params.gas_limit = UINT64_MAX;
    size_t out_bytes = 0;
    impulse_vm_status_t rc = impulse_vm_execute(
        compiled.impb_bytes.data(), compiled.impb_bytes.size(),
        snap, &params, aw.ws, nullptr, 0, &out_bytes);
    CHECK(rc == IMPULSE_VM_OK);
    impulse_vm_output_view_t view{};
    CHECK(impulse_vm_get_output(aw.ws, 0, &view) != 0);
    CHECK(view.length == 1);
    bool valid = (view.valid_bits == nullptr) || ((view.valid_bits[0] & 1ULL) != 0ULL);
    *out_valid = valid;
    if (valid) {
        if (view.bool_data_bits != nullptr) {
            *out_val = (view.bool_data_bits[0] & 1ULL) ? 1LL : 0LL;
        } else {
            CHECK(view.i64_data != nullptr);
            *out_val = view.i64_data[0];
        }
    } else {
        *out_val = 0LL;
    }
    return true;
}

void test_index_scan_pushdown_and_3vl() {
    const std::string path_no_idx = "test_impscm_no_idx.imps";
    const std::string path_with_idx = "test_impscm_with_idx.imps";

    // 6 nodes in domain "Item" (id 0..5):
    // entrez_id: [9000, 7157, 7150, 100, 7160, 7155]
    // balance (DECIMAL(10,2)): [5.00, 10.00, 10.01, 20.00, 15.50, 10.00]
    // rank (i64): [10, 42, 30, 42, 50, 60]
    // tag (nullable i64): [1, 2, NULL, 1, 2, 1]
    const int64_t entrez_vals[6] = {9000, 7157, 7150, 100, 7160, 7155};
    const int64_t bal_vals[6]    = {500, 1000, 1001, 2000, 1550, 1000};
    const int64_t rank_vals[6]   = {10, 42, 30, 42, 50, 60};
    const int64_t tag_vals[6]    = {1, 2, 0, 1, 2, 1};
    // Nullable payload for tag: 128B-padded validity bitmap (bit 2 = 0 => node 2 is NULL) + 6 * i64
    std::vector<uint8_t> tag_nullable_payload(128 + 6 * sizeof(int64_t), 0u);
    tag_nullable_payload[0] = static_cast<uint8_t>(0b00111011u); // nodes 0,1,3,4,5 valid; node 2 NULL
    std::memcpy(tag_nullable_payload.data() + 128, tag_vals, sizeof(tag_vals));

    auto write_test_snap = [&](const std::string& path, bool add_indexes) {
        impulse_writer_t* w = impulse_writer_create(path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
        CHECK(w != nullptr);
        CHECK(impulse_writer_add_domain(w, 0, 1, "Item") == IMPULSE_OK);
        CHECK(impulse_writer_set_domain_node_count(w, 0, 6) == IMPULSE_OK);
        CHECK(impulse_writer_add_domain_attribute(w, 0, "entrez_id", 0x04, 1, entrez_vals, sizeof(entrez_vals), nullptr, 0) == IMPULSE_OK);
        CHECK(impulse_writer_add_domain_attribute_decimal64(w, 0, "balance", 0x15, 1, 10, 2, bal_vals, sizeof(bal_vals)) == IMPULSE_OK);
        CHECK(impulse_writer_add_domain_attribute(w, 0, "rank", 0x04, 1, rank_vals, sizeof(rank_vals), nullptr, 0) == IMPULSE_OK);
        CHECK(impulse_writer_add_domain_attribute(w, 0, "tag", 0x84, 1, tag_nullable_payload.data(), tag_nullable_payload.size(), nullptr, 0) == IMPULSE_OK);

        if (add_indexes) {
            void* perm_entrez = nullptr;
            size_t perm_entrez_sz = 0;
            CHECK(impulse_index_build_permutation(entrez_vals, 6, 0x04, &perm_entrez, &perm_entrez_sz) == IMPULSE_OK);
            CHECK(impulse_writer_add_index(w, 0, 0xFFFFu, 0, 1u, "idx_entrez_perm", perm_entrez, perm_entrez_sz, 0ULL) == IMPULSE_OK);
            impulse_index_free(perm_entrez);

            void* perm_bal = nullptr;
            size_t perm_bal_sz = 0;
            CHECK(impulse_index_build_permutation(bal_vals, 6, 0x15, &perm_bal, &perm_bal_sz) == IMPULSE_OK);
            CHECK(impulse_writer_add_index(w, 0, 0xFFFFu, 1, 1u, "idx_balance_perm", perm_bal, perm_bal_sz, 0ULL) == IMPULSE_OK);
            impulse_index_free(perm_bal);

            void* zm_rank = nullptr;
            size_t zm_rank_sz = 0;
            CHECK(impulse_index_build_zone_map(rank_vals, 6, 0x04, &zm_rank, &zm_rank_sz) == IMPULSE_OK);
            CHECK(impulse_writer_add_index(w, 0, 0xFFFFu, 2, 2u, "idx_rank_zm", zm_rank, zm_rank_sz, 0ULL) == IMPULSE_OK);
            impulse_index_free(zm_rank);
        }

        CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
        impulse_writer_destroy(w);
    };

    write_test_snap(path_no_idx, false);
    write_test_snap(path_with_idx, true);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap_no = impulse_snapshot_open(path_no_idx.c_str(), &st);
    CHECK(snap_no != nullptr && st == IMPULSE_OK);
    impulse_snapshot_t* snap_idx = impulse_snapshot_open(path_with_idx.c_str(), &st);
    CHECK(snap_idx != nullptr && st == IMPULSE_OK);

    // 1. Explicit (index-scan ...) on int64 (entrez_id) with Permutation index
    {
        auto r_eq = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"entrez_id\" = 7157)))", snap_idx, true);
        CHECK(count_opcode(r_eq, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        auto ids = exec_vec_i64(r_eq, snap_idx);
        CHECK(ids == (std::vector<int64_t>{1}));

        auto r_lt = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"entrez_id\" < 7155)))", snap_idx, true);
        CHECK(exec_vec_i64(r_lt, snap_idx) == (std::vector<int64_t>{2, 3}));

        auto r_le = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"entrez_id\" <= 7155)))", snap_idx, true);
        CHECK(exec_vec_i64(r_le, snap_idx) == (std::vector<int64_t>{2, 3, 5}));

        auto r_gt = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"entrez_id\" > 7157)))", snap_idx, true);
        CHECK(exec_vec_i64(r_gt, snap_idx) == (std::vector<int64_t>{0, 4}));

        auto r_ge = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"entrez_id\" >= 7157)))", snap_idx, true);
        CHECK(exec_vec_i64(r_ge, snap_idx) == (std::vector<int64_t>{0, 1, 4}));

        auto r_btw_cc = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"entrez_id\" between 7150 7160)))", snap_idx, true);
        CHECK(count_opcode(r_btw_cc, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(exec_vec_i64(r_btw_cc, snap_idx) == (std::vector<int64_t>{1, 2, 4, 5}));

        auto r_btw_co = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"entrez_id\" between-co 7150 7160)))", snap_idx, true);
        CHECK(exec_vec_i64(r_btw_co, snap_idx) == (std::vector<int64_t>{1, 2, 5}));

        // != is unsupported by OP_INDEX_SCAN
        assert_compile_error(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"entrez_id\" != 7157)))",
            snap_idx, "PARSE_ERROR");
    }

    // 2. Explicit (index-scan ...) on decimal64 (balance) + boundary folding
    {
        // balance = 10.00 -> nodes 1, 5
        auto r_deq = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"balance\" = (dec \"10.00\" 10 2))))", snap_idx, true);
        CHECK(count_opcode(r_deq, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(exec_vec_i64(r_deq, snap_idx) == (std::vector<int64_t>{1, 5}));

        // balance = 10.005 (unreachable scale) -> ALWAYS_FALSE -> 0 OP_INDEX_SCAN
        auto r_dfalse = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"balance\" = (dec \"10.005\" 10 3))))", snap_idx, true);
        CHECK(count_opcode(r_dfalse, impulse::vm::Opcode::OP_INDEX_SCAN) == 0u);
        CHECK(exec_vec_i64(r_dfalse, snap_idx).empty());

        // balance > 10.005 -> folded to >= 10.01 -> nodes 2, 3, 4
        auto r_dgt = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"balance\" > (dec \"10.005\" 10 3))))", snap_idx, true);
        CHECK(count_opcode(r_dgt, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(exec_vec_i64(r_dgt, snap_idx) == (std::vector<int64_t>{2, 3, 4}));

        // balance between 10.005 and 15.505 -> [10.01, 15.50] -> nodes 2, 4
        auto r_dbtw = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"balance\" between (dec \"10.005\" 10 3) (dec \"15.505\" 10 3))))",
            snap_idx, true);
        CHECK(count_opcode(r_dbtw, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(exec_vec_i64(r_dbtw, snap_idx) == (std::vector<int64_t>{2, 4}));

        // Non-nullable ALWAYS_TRUE elision: balance >= -99999999.99 -> OP_INIT_DOMAIN_SPAN (0 OP_INDEX_SCAN)
        auto r_dtrue = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"Item\" \"balance\" >= (dec \"-99999999.99\" 10 2))))",
            snap_idx, true);
        CHECK(count_opcode(r_dtrue, impulse::vm::Opcode::OP_INDEX_SCAN) == 0u);
        CHECK(count_opcode(r_dtrue, impulse::vm::Opcode::OP_INIT_DOMAIN_SPAN) == 1u);
        CHECK(exec_vec_i64(r_dtrue, snap_idx) == (std::vector<int64_t>{0, 1, 2, 3, 4, 5}));
    }

    // 3. Automatic node-filter (domain-all ...) -> OP_INDEX_SCAN pushdown vs OP_NODE_FILTER
    {
        const std::string q_eq =
            "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Item\") \"entrez_id\" = 7157)))";
        auto c_no = ImpScmCompiler::compile(q_eq, snap_no, true);
        auto c_idx = ImpScmCompiler::compile(q_eq, snap_idx, true);
        CHECK(count_opcode(c_no, impulse::vm::Opcode::OP_NODE_FILTER) == 1u);
        CHECK(count_opcode(c_no, impulse::vm::Opcode::OP_INDEX_SCAN) == 0u);
        CHECK(count_opcode(c_idx, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(count_opcode(c_idx, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(count_opcode(c_idx, impulse::vm::Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
        CHECK(exec_vec_i64(c_no, snap_no) == exec_vec_i64(c_idx, snap_idx));
        CHECK(exec_vec_i64(c_idx, snap_idx) == (std::vector<int64_t>{1}));

        // let-bound (domain-all "Item") also pushes down
        const std::string q_let =
            "(query (let ((all (domain-all \"Item\"))) (collect :frontier-ids \"ids\" (node-filter all \"entrez_id\" >= 7157))))";
        auto c_let_no = ImpScmCompiler::compile(q_let, snap_no, true);
        auto c_let_idx = ImpScmCompiler::compile(q_let, snap_idx, true);
        CHECK(count_opcode(c_let_no, impulse::vm::Opcode::OP_NODE_FILTER) == 1u);
        CHECK(count_opcode(c_let_idx, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(count_opcode(c_let_idx, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(exec_vec_i64(c_let_no, snap_no) == exec_vec_i64(c_let_idx, snap_idx));

        // Compound range lambda: (node-filter (domain-all "Item") (lambda (u) (and (>= (attr u "entrez_id") 7150) (<= (attr u "entrez_id") 7160))))
        const std::string q_rng =
            "(query (collect :frontier-ids \"ids\" "
            "  (node-filter (domain-all \"Item\") "
            "    (lambda (u) (and (>= (attr u \"entrez_id\") 7150) (<= (attr u \"entrez_id\") 7160))))))";
        auto c_rng_no = ImpScmCompiler::compile(q_rng, snap_no, true);
        auto c_rng_idx = ImpScmCompiler::compile(q_rng, snap_idx, true);
        CHECK(count_opcode(c_rng_no, impulse::vm::Opcode::OP_INDEX_SCAN) == 0u);
        CHECK(count_opcode(c_rng_idx, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(count_opcode(c_rng_idx, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(count_opcode(c_rng_idx, impulse::vm::Opcode::OP_INIT_DOMAIN_SPAN) == 0u);
        CHECK(exec_vec_i64(c_rng_no, snap_no) == (std::vector<int64_t>{1, 2, 4, 5}));
        CHECK(exec_vec_i64(c_rng_idx, snap_idx) == (std::vector<int64_t>{1, 2, 4, 5}));

        // ZoneMap (type=2) pushdown on rank = 42
        const std::string q_zm =
            "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Item\") \"rank\" = 42)))";
        auto c_zm_no = ImpScmCompiler::compile(q_zm, snap_no, true);
        auto c_zm_idx = ImpScmCompiler::compile(q_zm, snap_idx, true);
        CHECK(count_opcode(c_zm_no, impulse::vm::Opcode::OP_NODE_FILTER) == 1u);
        CHECK(count_opcode(c_zm_idx, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(exec_vec_i64(c_zm_no, snap_no) == (std::vector<int64_t>{1, 3}));
        CHECK(exec_vec_i64(c_zm_idx, snap_idx) == (std::vector<int64_t>{1, 3}));

        // Decimal64 node-filter pushdown on balance > 10.005
        const std::string q_dec =
            "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Item\") \"balance\" > (dec \"10.005\" 10 3))))";
        auto c_dec_no = ImpScmCompiler::compile(q_dec, snap_no, true);
        auto c_dec_idx = ImpScmCompiler::compile(q_dec, snap_idx, true);
        CHECK(count_opcode(c_dec_no, impulse::vm::Opcode::OP_NODE_FILTER) == 1u);
        CHECK(count_opcode(c_dec_idx, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(exec_vec_i64(c_dec_no, snap_no) == (std::vector<int64_t>{2, 3, 4}));
        CHECK(exec_vec_i64(c_dec_idx, snap_idx) == (std::vector<int64_t>{2, 3, 4}));

        // != does NOT push down to OP_INDEX_SCAN
        const std::string q_ne =
            "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"Item\") \"entrez_id\" != 7157)))";
        auto c_ne_idx = ImpScmCompiler::compile(q_ne, snap_idx, true);
        CHECK(count_opcode(c_ne_idx, impulse::vm::Opcode::OP_NODE_FILTER) == 1u);
        CHECK(count_opcode(c_ne_idx, impulse::vm::Opcode::OP_INDEX_SCAN) == 0u);
        CHECK(exec_vec_i64(c_ne_idx, snap_idx) == (std::vector<int64_t>{0, 2, 3, 4, 5}));
    }

    // 4. Scalar & Vector 3VL boolean logic: and, or, not
    {
        auto check_s3vl = [&](const std::string& expr, bool exp_valid, int64_t exp_val) {
            auto r = ImpScmCompiler::compile("(query (collect :scalar \"b\" " + expr + "))", nullptr, true);
            bool v = false;
            int64_t val = -1;
            exec_scalar_3vl(r, nullptr, &v, &val);
            CHECK(v == exp_valid);
            if (exp_valid) CHECK(val == exp_val);
        };
        // Kleene 3VL AND truth table
        check_s3vl("(and #t #t)", true, 1);
        check_s3vl("(and #t #f)", true, 0);
        check_s3vl("(and #f #t)", true, 0);
        check_s3vl("(and #f #f)", true, 0);
        check_s3vl("(and #f null)", true, 0);
        check_s3vl("(and null #f)", true, 0);
        check_s3vl("(and #t null)", false, 0);
        check_s3vl("(and null #t)", false, 0);
        check_s3vl("(and null null)", false, 0);

        // Kleene 3VL OR truth table
        check_s3vl("(or #t #t)", true, 1);
        check_s3vl("(or #t #f)", true, 1);
        check_s3vl("(or #f #t)", true, 1);
        check_s3vl("(or #f #f)", true, 0);
        check_s3vl("(or #t null)", true, 1);
        check_s3vl("(or null #t)", true, 1);
        check_s3vl("(or #f null)", false, 0);
        check_s3vl("(or null #f)", false, 0);
        check_s3vl("(or null null)", false, 0);

        // Kleene 3VL NOT truth table
        check_s3vl("(not #t)", true, 0);
        check_s3vl("(not #f)", true, 1);
        check_s3vl("(not null)", false, 0);

        // Vector 3VL in node-filter (nullable tag: [1, 2, NULL, 1, 2, 1])
        // (and (= tag 1) (> entrez_id 7000)) -> node 0 (9000,1) and node 5 (7155,1)
        auto r_vand = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" "
            "  (node-filter (domain-all \"Item\") "
            "    (lambda (u) (and (= (attr u \"tag\") 1) (> (attr u \"entrez_id\") 7000))))))",
            snap_no, true);
        CHECK(exec_vec_i64(r_vand, snap_no) == (std::vector<int64_t>{0, 5}));

        // (or (= entrez_id 7157) (= tag 1)):
        // node 0: F or T = T; node 1: T or F = T; node 2: F or NULL = NULL;
        // node 3: F or T = T; node 4: F or F = F; node 5: F or T = T => {0, 1, 3, 5}
        auto r_vor = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" "
            "  (node-filter (domain-all \"Item\") "
            "    (lambda (u) (or (= (attr u \"entrez_id\") 7157) (= (attr u \"tag\") 1))))))",
            snap_no, true);
        CHECK(exec_vec_i64(r_vor, snap_no) == (std::vector<int64_t>{0, 1, 3, 5}));

        // (not (= tag 1)):
        // tag = [1, 2, NULL, 1, 2, 1] -> (= tag 1) = [T, F, NULL, T, F, T]
        // not => [F, T, NULL, F, T, F] -> {1, 4} (node 2 is NULL, NOT true!)
        auto r_vnot = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" "
            "  (node-filter (domain-all \"Item\") "
            "    (lambda (u) (not (= (attr u \"tag\") 1))))))",
            snap_no, true);
        CHECK(exec_vec_i64(r_vnot, snap_no) == (std::vector<int64_t>{1, 4}));
    }

    impulse_snapshot_close(snap_no);
    impulse_snapshot_close(snap_idx);
    std::remove(path_no_idx.c_str());
    std::remove(path_with_idx.c_str());
    std::cout << "  [PASS] explicit index-scan, automatic node-filter -> OP_INDEX_SCAN pushdown, & 3VL and/or/not\n";
}

void test_f64_fseed_nonzero_domain_and_backward_dce() {
    const std::string snap_path = "test_impscm_f64_fseed_dce.imps";

    // Domain 0 ("User", 3 nodes):
    //   score (FLOAT64 = 0x07): [1.5, 3.25, 2.75]
    //   price (DECIMAL(10, 2)): [19.99, 20.00, 10.00]
    // Domain 1 ("NonZeroDomain", 2 nodes):
    //   weight (FLOAT64 = 0x07): [0.5, 4.5]
    // Relation 0 ("LIKES": User(0) -> NonZeroDomain(1)): edges 0->0, 1->1, 2->0
    //   CSR: row_offsets=[0, 1, 2, 3], col_indices=[0, 1, 0]
    //   CSC: row_offsets=[0, 2, 3], col_indices=[0, 2, 1]
    // Relation 1 ("OWNED_BY": NonZeroDomain(1) -> User(0)): edges 0->1, 1->2
    //   CSR: row_offsets=[0, 1, 2], col_indices=[1, 2]
    //   CSC: row_offsets=[0, 0, 1, 2], col_indices=[0, 1]
    const double user_scores[3] = {1.5, 3.25, 2.75};
    const int64_t user_prices[3] = {1999, 2000, 1000};
    const double nz_weights[2] = {0.5, 4.5};

    const uint32_t likes_csr_off[4] = {0, 1, 2, 3};
    const uint32_t likes_csr_col[3] = {0, 1, 0};
    const uint32_t likes_csc_off[3] = {0, 2, 3};
    const uint32_t likes_csc_col[3] = {0, 2, 1};

    const uint32_t owned_csr_off[3] = {0, 1, 2};
    const uint32_t owned_csr_col[2] = {1, 2};
    const uint32_t owned_csc_off[4] = {0, 0, 1, 2};
    const uint32_t owned_csc_col[2] = {0, 1};

    impulse_writer_t* w = impulse_writer_create(snap_path.c_str(), IMPULSE_GLOBAL_FEAT_4KB_PAGE_ALIGNED);
    CHECK(w != nullptr);
    CHECK(impulse_writer_add_domain(w, 0, 1, "User") == IMPULSE_OK);
    CHECK(impulse_writer_add_domain(w, 1, 1, "NonZeroDomain") == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 0, 3) == IMPULSE_OK);
    CHECK(impulse_writer_set_domain_node_count(w, 1, 2) == IMPULSE_OK);

    CHECK(impulse_writer_add_domain_attribute(w, 0, "score", 0x07, 1, user_scores, sizeof(user_scores), nullptr, 0) == IMPULSE_OK);
    CHECK(impulse_writer_add_domain_attribute_decimal64(w, 0, "price", 0x15, 1, 10, 2, user_prices, sizeof(user_prices)) == IMPULSE_OK);
    CHECK(impulse_writer_add_domain_attribute(w, 1, "weight", 0x07, 1, nz_weights, sizeof(nz_weights), nullptr, 0) == IMPULSE_OK);

    void* perm_score = nullptr;
    size_t perm_score_sz = 0;
    CHECK(impulse_index_build_permutation(user_scores, 3, 0x07, &perm_score, &perm_score_sz) == IMPULSE_OK);
    CHECK(impulse_writer_add_index(w, 0, 0xFFFFu, 0, 1u, "idx_score_perm", perm_score, perm_score_sz, 0ULL) == IMPULSE_OK);
    impulse_index_free(perm_score);

    CHECK(impulse_writer_add_relation_ex(
        w, 0, 1, 0, 4, 4, 3, 3, 0,
        likes_csr_off, sizeof(likes_csr_off), likes_csr_col, sizeof(likes_csr_col),
        likes_csc_off, sizeof(likes_csc_off), likes_csc_col, sizeof(likes_csc_col),
        nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
    CHECK(impulse_writer_set_metadata(w, "relation.0.name", "LIKES") == IMPULSE_OK);

    CHECK(impulse_writer_add_relation_ex(
        w, 1, 0, 0, 4, 4, 2, 2, 0,
        owned_csr_off, sizeof(owned_csr_off), owned_csr_col, sizeof(owned_csr_col),
        owned_csc_off, sizeof(owned_csc_off), owned_csc_col, sizeof(owned_csc_col),
        nullptr, 0, nullptr, 0, nullptr, 0, 0) == IMPULSE_OK);
    CHECK(impulse_writer_set_metadata(w, "relation.1.name", "OWNED_BY") == IMPULSE_OK);

    CHECK(impulse_writer_finalize(w) == IMPULSE_OK);
    impulse_writer_destroy(w);

    impulse_status_t st = IMPULSE_OK;
    impulse_snapshot_t* snap = impulse_snapshot_open(snap_path.c_str(), &st);
    CHECK(snap != nullptr && st == IMPULSE_OK);

    // 1. FLOAT64 (0x07) node-filter and index-scan (previously misclassified as VecU64)
    {
        auto r_nf = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"NonZeroDomain\") \"weight\" > 1.0)))",
            snap, true);
        CHECK(count_opcode(r_nf, impulse::vm::Opcode::OP_NODE_FILTER) == 1u);
        CHECK(exec_vec_i64(r_nf, snap) == (std::vector<int64_t>{1}));

        auto r_idx = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (index-scan \"User\" \"score\" >= 2.75)))",
            snap, true);
        CHECK(count_opcode(r_idx, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(exec_vec_i64(r_idx, snap) == (std::vector<int64_t>{1, 2}));

        auto r_push = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (node-filter (domain-all \"User\") \"score\" > 2.0)))",
            snap, true);
        CHECK(count_opcode(r_push, impulse::vm::Opcode::OP_INDEX_SCAN) == 1u);
        CHECK(count_opcode(r_push, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(exec_vec_i64(r_push, snap) == (std::vector<int64_t>{1, 2}));
    }

    // 2. (seed "NonZeroDomain" 0) on dom_id == 1 followed by (walk :rev "LIKES" ...)
    {
        auto r_rev = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (walk :rev \"LIKES\" (seed \"NonZeroDomain\" 0))))",
            snap, true);
        CHECK(exec_vec_i64(r_rev, snap) == (std::vector<int64_t>{0, 2}));

        auto r_rev_multi = ImpScmCompiler::compile(
            "(query (collect :frontier-ids \"ids\" (walk :rev \"LIKES\" (seed \"NonZeroDomain\" 0 1))))",
            snap, true);
        CHECK(exec_vec_i64(r_rev_multi, snap) == (std::vector<int64_t>{0, 1, 2}));
    }

    // 3. Constant-bool folding & backward register-liveness DCE
    {
        // seed -> walk A -> walk B -> node-filter(1 == 0) -> collect
        auto r_false_cmp = ImpScmCompiler::compile(
            "(query (let ((f0 (seed \"User\" 0)) "
            "             (f1 (walk :fwd \"LIKES\" f0)) "
            "             (f2 (walk :fwd \"OWNED_BY\" f1)) "
            "             (f3 (node-filter f2 (lambda (u) (= 1 0))))) "
            "  (collect :frontier-ids \"ids\" f3)))",
            snap, true);
        CHECK(count_opcode(r_false_cmp, impulse::vm::Opcode::OP_WALK) == 0u);
        CHECK(count_opcode(r_false_cmp, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(count_opcode(r_false_cmp, impulse::vm::Opcode::OP_LOAD_CONST) == 0u);
        CHECK(count_opcode(r_false_cmp, impulse::vm::Opcode::OP_FSEED) == 1u);
        CHECK(r_false_cmp.code_words.size() == 3u); // OP_FSEED.empty + OP_COLLECT + OP_HALT
        CHECK(exec_vec_i64(r_false_cmp, snap).empty());

        // seed -> walk A -> walk B -> node-filter(false) -> collect
        auto r_false_lit = ImpScmCompiler::compile(
            "(query (let ((f0 (seed \"User\" 0)) "
            "             (f1 (walk :fwd \"LIKES\" f0)) "
            "             (f2 (walk :fwd \"OWNED_BY\" f1)) "
            "             (f3 (node-filter f2 (lambda (u) false)))) "
            "  (collect :frontier-ids \"ids\" f3)))",
            snap, true);
        CHECK(count_opcode(r_false_lit, impulse::vm::Opcode::OP_WALK) == 0u);
        CHECK(count_opcode(r_false_lit, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(r_false_lit.code_words.size() == 3u);
        CHECK(exec_vec_i64(r_false_lit, snap).empty());

        // seed -> walk A -> walk B -> node-filter("price" = 19.995) -> collect
        auto r_dec_imp = ImpScmCompiler::compile(
            "(query (let ((f0 (seed \"User\" 0)) "
            "             (f1 (walk :fwd \"LIKES\" f0)) "
            "             (f2 (walk :fwd \"OWNED_BY\" f1)) "
            "             (f3 (node-filter f2 \"price\" = (dec \"19.995\" 5 3)))) "
            "  (collect :frontier-ids \"ids\" f3)))",
            snap, true);
        CHECK(count_opcode(r_dec_imp, impulse::vm::Opcode::OP_WALK) == 0u);
        CHECK(count_opcode(r_dec_imp, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(count_opcode(r_dec_imp, impulse::vm::Opcode::OP_LOAD_CONST) == 0u);
        CHECK(r_dec_imp.code_words.size() == 3u);
        CHECK(exec_vec_i64(r_dec_imp, snap).empty());

        // Constant true node-filter folds to src frontier directly (0 OP_NODE_FILTER)
        auto r_true_cmp = ImpScmCompiler::compile(
            "(query (let ((f0 (seed \"User\" 0)) "
            "             (f1 (walk :fwd \"LIKES\" f0)) "
            "             (f2 (node-filter f1 (lambda (u) (= 1 1))))) "
            "  (collect :frontier-ids \"ids\" f2)))",
            snap, true);
        CHECK(count_opcode(r_true_cmp, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(count_opcode(r_true_cmp, impulse::vm::Opcode::OP_WALK) == 1u);
        CHECK(exec_vec_i64(r_true_cmp, snap) == (std::vector<int64_t>{0}));

        auto r_true_lit = ImpScmCompiler::compile(
            "(query (let ((f0 (seed \"User\" 0)) "
            "             (f1 (walk :fwd \"LIKES\" f0)) "
            "             (f2 (node-filter f1 (lambda (u) true)))) "
            "  (collect :frontier-ids \"ids\" f2)))",
            snap, true);
        CHECK(count_opcode(r_true_lit, impulse::vm::Opcode::OP_NODE_FILTER) == 0u);
        CHECK(exec_vec_i64(r_true_lit, snap) == (std::vector<int64_t>{0}));

        // Unused let-bound walk eliminated by backward DCE
        auto r_unused_let = ImpScmCompiler::compile(
            "(query (let ((dead1 (walk :fwd \"LIKES\" (seed \"User\" 0))) "
            "             (dead2 (walk :fwd \"OWNED_BY\" dead1))) "
            "  (collect :frontier-ids \"ids\" (seed \"User\" 2))))",
            snap, true);
        CHECK(count_opcode(r_unused_let, impulse::vm::Opcode::OP_WALK) == 0u);
        CHECK(exec_vec_i64(r_unused_let, snap) == (std::vector<int64_t>{2}));

        // Constant scalar comparisons fold with 0 OP_SCALAR_3VL
        auto r_cmp_i64 = ImpScmCompiler::compile("(query (collect :scalar \"b\" (< 3 5)))", nullptr, true);
        CHECK(count_opcode(r_cmp_i64, impulse::vm::Opcode::OP_SCALAR_3VL) == 0u);
        CHECK(exec_scalar_i64(r_cmp_i64, nullptr) == 1LL);

        auto r_cmp_f64 = ImpScmCompiler::compile("(query (collect :scalar \"b\" (> 1.5 2.5)))", nullptr, true);
        CHECK(count_opcode(r_cmp_f64, impulse::vm::Opcode::OP_SCALAR_3VL) == 0u);
        CHECK(exec_scalar_i64(r_cmp_f64, nullptr) == 0LL);

        auto r_cmp_dec = ImpScmCompiler::compile(
            "(query (collect :scalar \"b\" (= (dec \"1.5\" 5 1) (dec \"1.50\" 5 2))))", nullptr, true);
        CHECK(count_opcode(r_cmp_dec, impulse::vm::Opcode::OP_SCALAR_3VL) == 0u);
        CHECK(exec_scalar_i64(r_cmp_dec, nullptr) == 1LL);

        // With enable_optimizations = false, DCE is bypassed
        auto r_no_opt = ImpScmCompiler::compile(
            "(query (let ((dead (walk :fwd \"LIKES\" (seed \"User\" 0)))) "
            "  (collect :frontier-ids \"ids\" (seed \"User\" 2))))",
            snap, false);
        CHECK(count_opcode(r_no_opt, impulse::vm::Opcode::OP_WALK) == 1u);
        CHECK(exec_vec_i64(r_no_opt, snap) == (std::vector<int64_t>{2}));
    }

    impulse_snapshot_close(snap);
    std::remove(snap_path.c_str());
    std::cout << "  [PASS] f64 (0x07) attr, nonzero-domain OP_FSEED, & backward register-liveness DCE\n";
}

} // namespace

int main() {
    std::cout << "Running test_impscm_decimal64...\n";
    test_exact_parser_and_boundary_folder();
    test_coercion_matrix_and_casts();
    test_e2e_financial_ledger_and_cypher_v11();
    test_decimal_dce_and_constant_folding();
    test_index_scan_pushdown_and_3vl();
    test_f64_fseed_nonzero_domain_and_backward_dce();
    std::cout << "ALL test_impscm_decimal64 TESTS PASSED!\n";
    return 0;
}
