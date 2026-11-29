/**
 * @file impulse_impscm.hpp
 * @brief ImpScheme v0.11.0 SSA IR Parser, Static Domain/Type Validator, DECIMAL(P, S)
 *        Boundary Folder, and .impb Compiler.
 */
#ifndef IMPULSE_VM_IMPSCM_HPP
#define IMPULSE_VM_IMPSCM_HPP

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "impulse_graph.h"
#include "vm/impulse_bytecode_emitter.hpp"

namespace impulse::compiler {

inline constexpr uint64_t kOPT_NONE                = 0ULL;
inline constexpr uint64_t kOPT_REGISTER_REUSE      = 1ULL << 0;
inline constexpr uint64_t kOPT_CSE_PEEPHOLE        = 1ULL << 1;
inline constexpr uint64_t kOPT_INDEX_PUSHDOWN      = 1ULL << 2;
inline constexpr uint64_t kOPT_CONJUNCTIVE_SPLIT   = 1ULL << 3;
inline constexpr uint64_t kOPT_DCE                 = 1ULL << 4;
inline constexpr uint64_t kOPT_WALK_FILTER_FUSION  = 1ULL << 5;
inline constexpr uint64_t kOPT_COST_BASED_PLANNING = 1ULL << 6;
inline constexpr uint64_t kOPT_DEFAULT             = (1ULL << 7) - 1ULL;

inline constexpr std::array<int64_t, 19> kDecimalPow10 = {
    1LL,
    10LL,
    100LL,
    1000LL,
    10000LL,
    100000LL,
    1000000LL,
    10000000LL,
    100000000LL,
    1000000000LL,
    10000000000LL,
    100000000000LL,
    1000000000000LL,
    10000000000000LL,
    100000000000000LL,
    1000000000000000LL,
    10000000000000000LL,
    100000000000000000LL,
    1000000000000000000LL,
};

enum class DecimalCmpOp { EQ, NE, LT, LE, GT, GE };

enum class DecimalFoldKind { COMPARE, ALWAYS_TRUE, ALWAYS_FALSE };

struct FoldedDecimalComparison {
    DecimalFoldKind kind = DecimalFoldKind::COMPARE;
    DecimalCmpOp op = DecimalCmpOp::EQ;
    int64_t threshold_unscaled = 0;

    static FoldedDecimalComparison compare(DecimalCmpOp op, int64_t threshold_unscaled) noexcept {
        return {DecimalFoldKind::COMPARE, op, threshold_unscaled};
    }
    static FoldedDecimalComparison always_true() noexcept {
        return {DecimalFoldKind::ALWAYS_TRUE, DecimalCmpOp::NE, 0};
    }
    static FoldedDecimalComparison always_false() noexcept {
        return {DecimalFoldKind::ALWAYS_FALSE, DecimalCmpOp::EQ, 0};
    }
};

/**
 * Compile-time literal comparison boundary folder for DECIMAL(col_precision, col_scale)
 * columns compared against a constant literal (lit_unscaled * 10^-lit_scale).
 */
FoldedDecimalComparison fold_decimal_comparison(
    DecimalCmpOp op,
    uint16_t col_precision,
    uint8_t col_scale,
    int64_t lit_unscaled,
    uint8_t lit_scale
);

/**
 * Exact base-10 integer parser returning unscaled int64 for DECIMAL(precision, scale)
 * without touching strtod / binary floating point.
 */
int64_t parse_decimal_unscaled_exact(
    const std::string& text,
    uint16_t precision,
    uint8_t scale
);

/**
 * Infers minimal exact (precision, scale) from a base-10 decimal literal string
 * without touching strtod / binary floating point.
 */
std::pair<uint16_t, uint8_t> infer_decimal_precision_scale(const std::string& text);

struct OutputColumnMeta {
    std::string name;
    std::string type; // "I64", "U64", "F64", "BOOL", "STR", "FRONTIER", "DECIMAL", "UNKNOWN"
    std::string collect_kind; // "scalar", "vec", "frontier-ids", "frontier-bitset"
    bool is_decimal = false;
    uint16_t precision = 0;
    uint8_t scale = 0;
};

struct ParamMeta {
    std::string name;
    uint32_t param_id = 0;
    std::string type; // "I64", "U64", "F64", "BOOL", "STR", "ID", "FRONTIER", "DECIMAL"
    bool is_decimal = false;
    uint16_t precision = 0;
    uint8_t scale = 0;
    uint16_t domain_id = 0xFFFFu;
};

struct ImpScmCompileResult {
    std::vector<uint8_t> impb_bytes;
    std::vector<uint64_t> code_words;
    std::unordered_map<std::string, uint32_t> param_name_to_id;
    std::vector<ParamMeta> param_schema;
    std::vector<std::string> output_names;
    std::vector<OutputColumnMeta> output_schema;
};

class ImpScmCompiler {
public:
    /**
     * Parses, statically validates (IMPSCM_SPECIFICATION_v0_11.md §7.1), and lowers
     * an ImpScheme v0.11 (query ...) program into a validated .impb v0.11 container.
     * Throws std::runtime_error prefixed with error category (DOMAIN_MISMATCH, TYPE_MISMATCH,
     * UNKNOWN_SCHEMA_ENTITY, UNBOUND_SYMBOL, PARSE_ERROR) on failure.
     */
    static ImpScmCompileResult compile(
        const std::string& source,
        const impulse_snapshot_t* snapshot,
        bool enable_optimizations = true
    );

    static ImpScmCompileResult compile_with_flags(
        const std::string& source,
        const impulse_snapshot_t* snapshot,
        uint64_t opt_flags
    );
};

} // namespace impulse::compiler

#endif /* IMPULSE_VM_IMPSCM_HPP */
