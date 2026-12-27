/**
 * @file vm_internal.hpp
 * @brief Internal C++20 runtime data structures for ImpulseVM v0.11.0.
 *
 * All execution-time allocations are carved strictly from the caller-owned
 * 128B-aligned scratch_buf via VmArena (zero malloc/new in hot path).
 */
#pragma once

#include "impulse_vm.h"
#include "vm/impulse_vm_isa.hpp"
#include "vm/impulse_opcode_macros.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#ifdef IMPULSE_VM_OPCODE_PROFILE
  #include <time.h>
#endif

namespace impulse::vm {

inline constexpr uint64_t kWorkspaceMagic   = 0x494D505753303131ULL; // "IMPWS011"
inline constexpr uint32_t kMorselMax        = 2048u;
inline constexpr uint32_t kMaxCallDepth     = 16u;
inline constexpr uint32_t kSpillPerFrame    = 16u;
inline constexpr uint32_t kTotalSpillSlots  = (kMaxCallDepth + 1u) * kSpillPerFrame;
inline constexpr uint32_t kMaxOutputs       = 64u;
inline constexpr uint32_t kMaxConstPool     = 256u;
inline constexpr uint32_t kMaxParams        = 256u;
inline constexpr uint32_t kMaxScalarStrings = 512u;

// Frontier physical tiers (VM_ARCHITECTURE_v0_11.md §5.2)
inline constexpr uint8_t kTierEmpty       = 0u;
inline constexpr uint8_t kTier0Inline     = 1u;
inline constexpr uint8_t kTier1Paged      = 2u;
inline constexpr uint8_t kTier2Dense      = 3u;
inline constexpr uint8_t kTierAllSpan     = 4u;

// Vector element tags (matching V11_types.vec_elem_tag & VmVector.java)
inline constexpr uint8_t kVecTagI64       = 0u;
inline constexpr uint8_t kVecTagU64       = 1u;
inline constexpr uint8_t kVecTagF64       = 4u;
inline constexpr uint8_t kVecTagBool3vl   = 6u;
inline constexpr uint8_t kVecTagStr       = 7u;
inline constexpr uint8_t kVecTagEmb       = 8u;
inline constexpr uint8_t kVecTagLaneState = 9u;

// Spill kinds
inline constexpr uint8_t kSpillEmpty = 0u;
inline constexpr uint8_t kSpillR     = 1u;
inline constexpr uint8_t kSpillF     = 2u;
inline constexpr uint8_t kSpillV     = 3u;

inline constexpr impulse_vm_geometry_t kGeomP0 = {64u, 12u, 64u, 2048u, 1u};
inline constexpr impulse_vm_geometry_t kGeomP1 = {2u,  2u,  2u,  2048u, 1u};
inline constexpr impulse_vm_geometry_t kGeomP2 = {0u,  6u,  0u,  2048u, 1u};
inline constexpr impulse_vm_geometry_t kGeomP3 = {64u, 12u, 64u, 3u,    1u};
inline constexpr impulse_vm_geometry_t kGeomP4 = {2u,  2u,  4u,  4u,    4u};

inline uint8_t compute_tier(const impulse_vm_geometry_t& g,
                            uint64_t domain_card,
                            uint64_t card,
                            bool is_all_span) noexcept {
    if (card == 0) {
        return kTierEmpty;
    }
    if (is_all_span && card == domain_card) {
        return kTierAllSpan;
    }
    if (card <= g.tier0_max) {
        return kTier0Inline;
    }
    uint64_t page_size = (g.page_shift < 63u) ? (1ULL << g.page_shift) : UINT64_MAX;
    if (g.tier2_denom == 0u ||
        (card <= UINT64_MAX / g.tier2_denom && card * g.tier2_denom >= domain_card) ||
        (card > UINT64_MAX / (g.tier2_denom ? g.tier2_denom : 1u)) ||
        domain_card <= page_size) {
        return kTier2Dense;
    }
    return kTier1Paged;
}

/** Strict zero-malloc bump arena carved from caller scratch_buf. */
struct VmArena {
    uint8_t* base = nullptr;
    size_t   cap  = 0;
    size_t   pos  = 0;
    size_t   peak = 0; // high-water mark of pos before compaction/rewind
    size_t   mark = 0; // post-bindings reset watermark
    size_t   compact_threshold = 0; // trigger sliding compaction when pos > compact_threshold

    void* alloc(size_t bytes, size_t align = 64) noexcept {
        if (bytes == 0) {
            bytes = 1;
        }
        size_t mask = align - 1;
        if (pos > cap) return nullptr;
        size_t aligned = (pos + mask) & ~mask;
        if (aligned < pos || aligned > cap || bytes > cap - aligned) {
            return nullptr;
        }
        void* ptr = base + aligned;
        pos = aligned + bytes;
        if (pos > peak) peak = pos;
        return ptr;
    }

    template <typename T>
    T* alloc_array(size_t count, size_t align = alignof(T)) noexcept {
        if (count == 0) return nullptr;
        if (count > (std::numeric_limits<size_t>::max)() / sizeof(T)) return nullptr;
        return static_cast<T*>(alloc(count * sizeof(T), align < 8 ? 8 : align));
    }

    void reset_to_mark() noexcept {
        pos = mark;
    }
};

/** 16-byte string slice pointing into snapshot pool, const pool, or workspace arena. */
struct VmStrSlice {
    const char* ptr  = nullptr;
    uint32_t    len  = 0;
    uint8_t     valid = 0;
};

/** Typed nullable vector (V0..V15, const pool, params, outputs). */
struct VmVector {
    uint8_t  elem_tag        = kVecTagI64;
    bool     nullable        = false;
    bool     f32_nan_as_null = false;   // Treat NaN in f32_ro_data as Kleene NULL
    bool     f64_nan_as_null = false;   // Treat NaN in f64_data/f64_ro_bytes as Kleene NULL
    uint32_t length          = 0;

    int64_t*       i64_data       = nullptr; // TAG_I64, TAG_U64 (owned or 8B-aligned mmap)
    const uint8_t* int_ro_data    = nullptr; // TAG_I64, TAG_U64 zero-copy narrow/unaligned mmap
    uint8_t        int_ro_width   = 0;       // 1, 2, 4, or 8 bytes
    double*        f64_data       = nullptr; // TAG_F64 (owned/borrowed double*)
    const float*   f32_ro_data    = nullptr; // TAG_F64 Option B: 4B-aligned read-only mmap/caller float*
    const uint8_t* f32_ro_bytes   = nullptr; // TAG_F64 unaligned read-only float32 bytes
    const uint8_t* f64_ro_bytes   = nullptr; // TAG_F64 unaligned read-only mmap double bytes
    uint64_t*      valid_bits     = nullptr; // nullptr => all valid (unless valid_ro_bytes != nullptr)
    const uint8_t* valid_ro_bytes = nullptr; // zero-copy byte-addressed validity bitmap in mmap
    uint64_t*      bool_data_bits = nullptr; // TAG_BOOL_3VL (data & ~valid == 0)
    const uint8_t* bool_ro_bytes  = nullptr; // TAG_BOOL_3VL zero-copy packed 1-bit mmap bytes
    VmStrSlice*    str_data       = nullptr; // TAG_STR (materialized)
    const uint8_t* str_ro_offsets = nullptr; // TAG_STR zero-copy offsets[n+1] in mmap
    const uint8_t* str_ro_data    = nullptr; // TAG_STR zero-copy UTF-8 payload in mmap
    size_t         str_ro_bytes   = 0;
    bool           str_ro_off64   = false;

    uint32_t       emb_dim        = 0;
    double**       emb_rows       = nullptr; // TAG_EMB (nullptr row => NULL)
    double*        emb_flat_buf   = nullptr; // TAG_EMB backing contiguous arena flat buffer (when materialized)
    size_t         emb_flat_bytes = 0;       // byte length of emb_flat_buf
    const uint8_t* emb_f32_ro     = nullptr; // TAG_EMB zero-copy flat float32[length * emb_dim] in mmap

    // TAG_LANE_STATE (MITra)
    uint16_t     ls_dom           = 0;
    uint16_t     ls_k             = 0;
    double*      ls_vals          = nullptr; // flat [length * ls_k]
    uint8_t*     ls_valid         = nullptr; // flat [length * ls_k]
    int64_t*     ls_witness       = nullptr; // flat [length * ls_k]
    uint8_t*     ls_witness_valid = nullptr;

    inline bool raw_valid_bit(uint32_t idx) const noexcept {
        if (valid_ro_bytes != nullptr) {
            return ((valid_ro_bytes[idx >> 3] >> (idx & 7u)) & 1u) != 0u;
        }
        if (valid_bits != nullptr) {
            return ((valid_bits[idx >> 6] >> (idx & 63u)) & 1ULL) != 0ULL;
        }
        return true;
    }

    inline VmStrSlice read_str_at(uint32_t idx) const noexcept {
        if (str_data != nullptr) return str_data[idx];
        if (str_ro_offsets == nullptr || idx >= length || !raw_valid_bit(idx)) {
            return VmStrSlice{nullptr, 0u, 0u};
        }
        uint64_t start = 0u, end = 0u;
        if (str_ro_off64) {
            std::memcpy(&start, str_ro_offsets + static_cast<size_t>(idx) * sizeof(uint64_t), sizeof(uint64_t));
            std::memcpy(&end,   str_ro_offsets + (static_cast<size_t>(idx) + 1u) * sizeof(uint64_t), sizeof(uint64_t));
        } else {
            uint32_t s32 = 0u, e32 = 0u;
            std::memcpy(&s32, str_ro_offsets + static_cast<size_t>(idx) * sizeof(uint32_t), sizeof(uint32_t));
            std::memcpy(&e32, str_ro_offsets + (static_cast<size_t>(idx) + 1u) * sizeof(uint32_t), sizeof(uint32_t));
            start = s32;
            end = e32;
        }
        if (end < start || end > str_ro_bytes || (end - start) > UINT32_MAX) {
            return VmStrSlice{nullptr, 0u, 0u};
        }
        return VmStrSlice{reinterpret_cast<const char*>(str_ro_data + start), static_cast<uint32_t>(end - start), 1u};
    }

    inline int64_t read_i64_at(uint32_t idx) const noexcept {
        if (i64_data != nullptr) return i64_data[idx];
        if (int_ro_data == nullptr) return 0;
        if (elem_tag == kVecTagU64) {
            uint64_t u = 0;
            if (int_ro_width == 1u) { uint8_t x = 0; std::memcpy(&x, int_ro_data + idx, 1); u = x; }
            else if (int_ro_width == 2u) { uint16_t x = 0; std::memcpy(&x, int_ro_data + static_cast<size_t>(idx) * 2u, 2); u = x; }
            else if (int_ro_width == 4u) { uint32_t x = 0; std::memcpy(&x, int_ro_data + static_cast<size_t>(idx) * 4u, 4); u = x; }
            else { std::memcpy(&u, int_ro_data + static_cast<size_t>(idx) * 8u, 8); }
            return static_cast<int64_t>(u);
        }
        if (int_ro_width == 1u) { int8_t x = 0; std::memcpy(&x, int_ro_data + idx, 1); return x; }
        if (int_ro_width == 2u) { int16_t x = 0; std::memcpy(&x, int_ro_data + static_cast<size_t>(idx) * 2u, 2); return x; }
        if (int_ro_width == 4u) { int32_t x = 0; std::memcpy(&x, int_ro_data + static_cast<size_t>(idx) * 4u, 4); return x; }
        int64_t x = 0; std::memcpy(&x, int_ro_data + static_cast<size_t>(idx) * 8u, 8); return x;
    }

    inline bool is_valid_at(uint32_t idx) const noexcept {
        if (elem_tag == kVecTagStr) {
            if (str_ro_offsets != nullptr) return read_str_at(idx).valid != 0;
            return str_data != nullptr && str_data[idx].valid != 0;
        }
        if (elem_tag == kVecTagEmb) {
            if (emb_f32_ro != nullptr) return raw_valid_bit(idx);
            return emb_rows != nullptr && emb_rows[idx] != nullptr;
        }
        if (!raw_valid_bit(idx)) return false;
        if (f32_ro_data != nullptr && f32_nan_as_null) {
            float f = 0.0f;
            std::memcpy(&f, reinterpret_cast<const uint8_t*>(f32_ro_data) + static_cast<size_t>(idx) * sizeof(float), sizeof(float));
            return !std::isnan(f);
        }
        if (f32_ro_bytes != nullptr && f32_nan_as_null) {
            float f = 0.0f;
            std::memcpy(&f, f32_ro_bytes + static_cast<size_t>(idx) * sizeof(float), sizeof(float));
            return !std::isnan(f);
        }
        if (f64_ro_bytes != nullptr && f64_nan_as_null) {
            double d = 0.0;
            std::memcpy(&d, f64_ro_bytes + static_cast<size_t>(idx) * sizeof(double), sizeof(double));
            return !std::isnan(d);
        }
        if (f64_data != nullptr && f64_nan_as_null) {
            return !std::isnan(f64_data[idx]);
        }
        return true;
    }

    inline bool has_i64_backing() const noexcept {
        return i64_data != nullptr || int_ro_data != nullptr;
    }

    inline bool has_f64_backing() const noexcept {
        return f64_data != nullptr || f32_ro_data != nullptr || f32_ro_bytes != nullptr || f64_ro_bytes != nullptr;
    }

    inline bool has_str_backing() const noexcept {
        return str_data != nullptr || str_ro_offsets != nullptr;
    }

    inline bool has_bool_backing() const noexcept {
        return bool_data_bits != nullptr || bool_ro_bytes != nullptr;
    }

    inline bool has_emb_backing() const noexcept {
        return emb_rows != nullptr || emb_f32_ro != nullptr;
    }

    inline double read_f64_at(uint32_t idx) const noexcept {
        if (f32_ro_data != nullptr) {
            float f = 0.0f;
            std::memcpy(&f, reinterpret_cast<const uint8_t*>(f32_ro_data) + static_cast<size_t>(idx) * sizeof(float), sizeof(float));
            double d = static_cast<double>(f);
            return (f32_nan_as_null && std::isnan(d)) ? 0.0 : d;
        }
        if (f32_ro_bytes != nullptr) {
            float f = 0.0f;
            std::memcpy(&f, f32_ro_bytes + static_cast<size_t>(idx) * sizeof(float), sizeof(float));
            double d = static_cast<double>(f);
            return (f32_nan_as_null && std::isnan(d)) ? 0.0 : d;
        }
        if (f64_ro_bytes != nullptr) {
            double d = 0.0;
            std::memcpy(&d, f64_ro_bytes + static_cast<size_t>(idx) * sizeof(double), sizeof(double));
            return (f64_nan_as_null && std::isnan(d)) ? 0.0 : d;
        }
        double d = f64_data[idx];
        return (f64_nan_as_null && std::isnan(d)) ? 0.0 : d;
    }

    inline double read_emb_elem_f64(uint32_t u, uint32_t d) const noexcept {
        if (emb_f32_ro != nullptr) {
            float f = 0.0f;
            std::memcpy(&f, emb_f32_ro + (static_cast<size_t>(u) * emb_dim + d) * sizeof(float), sizeof(float));
            return static_cast<double>(f);
        }
        return emb_rows[u][d];
    }

    inline bool bool_data_at(uint32_t idx) const noexcept {
        if (bool_ro_bytes != nullptr) {
            return raw_valid_bit(idx) && (((bool_ro_bytes[idx >> 3] >> (idx & 7u)) & 1u) != 0u);
        }
        return bool_data_bits != nullptr &&
               ((bool_data_bits[idx >> 6] >> (idx & 63u)) & 1ULL) != 0ULL;
    }

    inline bool needs_collect_materialization() const noexcept {
        return int_ro_data != nullptr || f32_ro_data != nullptr || f32_ro_bytes != nullptr ||
               f64_ro_bytes != nullptr || f64_nan_as_null || valid_ro_bytes != nullptr ||
               bool_ro_bytes != nullptr || str_ro_offsets != nullptr || emb_f32_ro != nullptr;
    }

    inline bool matches_expected_param_tag(uint16_t tag) const noexcept {
        if (tag == 0xFFFFu) return true;
        switch (elem_tag) {
            case kVecTagI64:     return tag == 1u;
            case kVecTagU64:     return tag == 2u;
            case kVecTagF64:     return tag == 3u || tag == 6u;
            case kVecTagBool3vl: return tag == 4u;
            case kVecTagStr:     return tag == 5u;
            default:             return false;
        }
    }
};

/** Unified 3-Tier Adaptive Frontier (F0..F15, F8..F15 = MF0..MF7). */
struct VmFrontier {
    uint16_t domain_id         = 0;
    uint64_t domain_card       = 0;
    uint8_t  tier              = kTierEmpty;
    bool     multi_lane        = false;
    uint8_t  alloc_width       = 1;
    uint8_t  active_lane_count = 1;
    int64_t  cached_card       = 0;

    // Single-lane sorted node IDs (canonical representation backed by arena)
    uint32_t* nodes      = nullptr;
    uint32_t  node_count = 0;

    // Dense bitset representation (used by TIER2_DENSE & fast set ops in Pillar 2+)
    uint64_t* dense_bits  = nullptr;
    uint32_t  dense_words = 0;

    // Multi-lane sorted (node_id, lane_mask) pairs
    uint64_t* ml_nodes = nullptr;
    uint64_t* ml_masks = nullptr;
    uint32_t  ml_count = 0;

    inline bool is_empty() const noexcept {
        if (multi_lane) return ml_count == 0;
        if (tier == kTierEmpty) return true;
        if (tier == kTierAllSpan) return domain_card == 0;
        return node_count == 0;
    }

    inline void reset_empty(uint16_t dom_id, uint64_t dom_card) noexcept {
        domain_id = dom_id;
        domain_card = dom_card;
        tier = kTierEmpty;
        multi_lane = false;
        alloc_width = 1;
        active_lane_count = 1;
        cached_card = 0;
        nodes = nullptr;
        node_count = 0;
        dense_bits = nullptr;
        dense_words = 0;
        ml_nodes = nullptr;
        ml_masks = nullptr;
        ml_count = 0;
    }

    inline void init_all_span(uint16_t dom_id, uint64_t dom_card) noexcept {
        reset_empty(dom_id, dom_card);
        tier = (dom_card > 0ULL) ? kTierAllSpan : kTierEmpty;
        cached_card = static_cast<int64_t>(dom_card);
    }

    inline uint64_t cardinality() noexcept {
        if (multi_lane) {
            cached_card = static_cast<int64_t>(ml_count);
            return static_cast<uint64_t>(ml_count);
        }
        if (tier == kTierEmpty) {
            cached_card = 0;
            return 0ULL;
        }
        if (tier == kTierAllSpan) {
            cached_card = static_cast<int64_t>(domain_card);
            return domain_card;
        }
        cached_card = static_cast<int64_t>(node_count);
        return static_cast<uint64_t>(node_count);
    }

    inline bool contains_1bit(uint32_t u) const noexcept {
        if (tier == kTierEmpty) return false;
        if (tier == kTierAllSpan) return static_cast<uint64_t>(u) < domain_card;
        if (node_count == 0u) return false;
        if (nodes == nullptr && dense_bits != nullptr) {
            uint32_t wi = u >> 6;
            return wi < dense_words && ((dense_bits[wi] >> (u & 63u)) & 1ULL) != 0ULL;
        }
        if (nodes == nullptr) return false;
        return std::binary_search(nodes, nodes + node_count, u);
    }

    bool materialize_1bit(VmArena& arena, const uint32_t** out_ptr, uint32_t* out_len) const noexcept {
        if (tier == kTierEmpty) {
            *out_ptr = nullptr;
            *out_len = 0u;
            return true;
        }
        if (tier == kTierAllSpan) {
            if (domain_card > UINT32_MAX) return false;
            uint32_t n = static_cast<uint32_t>(domain_card);
            uint32_t* buf = (n > 0u) ? arena.alloc_array<uint32_t>(n, 8) : nullptr;
            if (n > 0u && !buf) return false;
            for (uint32_t i = 0; i < n; ++i) buf[i] = i;
            *out_ptr = buf;
            *out_len = n;
            return true;
        }
        if (nodes == nullptr && dense_bits != nullptr && node_count > 0u) {
            uint32_t* buf = arena.alloc_array<uint32_t>(node_count, 8);
            if (!buf) return false;
            uint32_t k = 0u;
            for (uint32_t wi = 0u; wi < dense_words; ++wi) {
                uint64_t word = dense_bits[wi];
                uint32_t base = wi << 6;
                while (word != 0ULL) {
                    uint32_t b = static_cast<uint32_t>(std::countr_zero(word));
                    buf[k++] = base + b;
                    word &= (word - 1ULL);
                }
            }
            *out_ptr = buf;
            *out_len = k;
            return true;
        }
        *out_ptr = nodes;
        *out_len = node_count;
        return true;
    }

    bool init_from_sorted_ids(VmArena& arena,
                              uint16_t dom_id,
                              uint64_t dom_card,
                              const uint32_t* sorted_ids,
                              uint32_t count,
                              const impulse_vm_geometry_t& geom,
                              bool know_card) noexcept {
        uint32_t* dst = nullptr;
        if (count > 0u) {
            dst = arena.alloc_array<uint32_t>(count, 8);
            if (!dst) return false;
            std::memcpy(dst, sorted_ids, static_cast<size_t>(count) * sizeof(uint32_t));
        }
        reset_empty(dom_id, dom_card);
        if (count == 0u) {
            cached_card = 0;
            return true;
        }
        nodes = dst;
        node_count = count;
        tier = compute_tier(geom, dom_card, count, false);
        cached_card = (count == 0u || tier == kTier0Inline || tier == kTierAllSpan || know_card)
            ? static_cast<int64_t>(count) : -1;
        return true;
    }

    bool init_from_dense_bitset(VmArena& arena,
                                uint16_t dom_id,
                                uint64_t dom_card,
                                const uint64_t* words,
                                uint32_t nwords,
                                bool borrow_zero_copy,
                                const impulse_vm_geometry_t& geom) noexcept {
        const uint32_t expected_words = (dom_card > 0u) ? static_cast<uint32_t>((dom_card + 63ULL) >> 6) : 0u;
        if (nwords != expected_words) return false;
        if (expected_words > 0u && !words) return false;
        if (expected_words > 0u && (dom_card & 63ULL) != 0ULL) {
            const uint64_t tail_mask = ~((1ULL << (dom_card & 63ULL)) - 1ULL);
            if ((words[expected_words - 1u] & tail_mask) != 0ULL) return false;
        }
        uint64_t card = 0ULL;
        for (uint32_t wi = 0u; wi < expected_words; ++wi) {
            card += static_cast<uint64_t>(std::popcount(words[wi]));
        }
        if (card == 0ULL) {
            reset_empty(dom_id, dom_card);
            return true;
        }
        uint64_t* bits_ptr = nullptr;
        if (borrow_zero_copy && ((reinterpret_cast<uintptr_t>(words) & 7u) == 0u)) {
            bits_ptr = const_cast<uint64_t*>(words);
        } else {
            bits_ptr = arena.alloc_array<uint64_t>(expected_words, 64);
            if (!bits_ptr) return false;
            std::memcpy(bits_ptr, words, static_cast<size_t>(expected_words) * sizeof(uint64_t));
        }
        reset_empty(dom_id, dom_card);
        node_count = static_cast<uint32_t>(card);
        cached_card = static_cast<int64_t>(card);
        nodes = nullptr;
        dense_bits = bits_ptr;
        dense_words = expected_words;
        tier = compute_tier(geom, dom_card, node_count, false);
        if (tier == kTier0Inline || tier == kTier1Paged) tier = kTier2Dense;
        return true;
    }

    bool init_multi_lane(VmArena& arena,
                         uint16_t dom_id,
                         uint64_t dom_card,
                         uint8_t width,
                         uint8_t active_lanes,
                         const uint64_t* sorted_nodes,
                         const uint64_t* sorted_masks,
                         uint32_t count,
                         const impulse_vm_geometry_t& geom) noexcept {
        uint64_t* dn = nullptr;
        uint64_t* dm = nullptr;
        if (count > 0u) {
            dn = arena.alloc_array<uint64_t>(count, 8);
            dm = arena.alloc_array<uint64_t>(count, 8);
            if (!dn || !dm) return false;
            std::memcpy(dn, sorted_nodes, static_cast<size_t>(count) * sizeof(uint64_t));
            std::memcpy(dm, sorted_masks, static_cast<size_t>(count) * sizeof(uint64_t));
        }
        reset_empty(dom_id, dom_card);
        multi_lane = true;
        alloc_width = width;
        active_lane_count = active_lanes;
        ml_count = count;
        ml_nodes = dn;
        ml_masks = dm;
        tier = compute_tier(geom, dom_card, count, false);
        cached_card = static_cast<int64_t>(count);
        return true;
    }

    bool copy_from(VmArena& arena, const VmFrontier& src) noexcept {
        domain_id = src.domain_id;
        domain_card = src.domain_card;
        tier = src.tier;
        multi_lane = src.multi_lane;
        alloc_width = src.alloc_width;
        active_lane_count = src.active_lane_count;
        cached_card = src.cached_card;
        dense_bits = nullptr;
        dense_words = 0;
        if (!src.multi_lane) {
            ml_nodes = nullptr;
            ml_masks = nullptr;
            ml_count = 0;
            node_count = src.node_count;
            if (src.node_count > 0 && src.nodes != nullptr) {
                uint32_t* dst = arena.alloc_array<uint32_t>(src.node_count, 8);
                if (!dst) return false;
                std::memcpy(dst, src.nodes, static_cast<size_t>(src.node_count) * sizeof(uint32_t));
                nodes = dst;
            } else if (src.node_count > 0 && src.dense_bits != nullptr && src.dense_words > 0u) {
                uint64_t* dst_b = arena.alloc_array<uint64_t>(src.dense_words, 64);
                if (!dst_b) return false;
                std::memcpy(dst_b, src.dense_bits, static_cast<size_t>(src.dense_words) * sizeof(uint64_t));
                dense_bits = dst_b;
                dense_words = src.dense_words;
                nodes = nullptr;
            } else {
                nodes = nullptr;
            }
        } else {
            nodes = nullptr;
            node_count = 0;
            ml_count = src.ml_count;
            if (src.ml_count > 0 && src.ml_nodes != nullptr && src.ml_masks != nullptr) {
                uint64_t* dn = arena.alloc_array<uint64_t>(src.ml_count, 8);
                uint64_t* dm = arena.alloc_array<uint64_t>(src.ml_count, 8);
                if (!dn || !dm) return false;
                std::memcpy(dn, src.ml_nodes, static_cast<size_t>(src.ml_count) * sizeof(uint64_t));
                std::memcpy(dm, src.ml_masks, static_cast<size_t>(src.ml_count) * sizeof(uint64_t));
                ml_nodes = dn;
                ml_masks = dm;
            } else {
                ml_nodes = nullptr;
                ml_masks = nullptr;
            }
        }
        return true;
    }
};

/** Const pool & param bindings stored in caller workspace. */
enum class ConstPoolKind : uint8_t { Empty = 0, Vec = 1, Frontier = 2, Str = 3 };

struct VmConstPoolEntry {
    ConstPoolKind kind = ConstPoolKind::Empty;
    uint32_t      id   = 0;
    VmVector*    vec  = nullptr;
    uint64_t*     f_ids = nullptr;
    uint32_t      f_len = 0;
    VmStrSlice   str{};
};

enum class ParamKind : uint8_t { Empty = 0, Scalar = 1, Str = 2, Frontier = 3, MultiLane = 4, Vec = 5, FrontierBitset = 6 };

struct VmParamEntry {
    ParamKind   kind         = ParamKind::Empty;
    uint32_t    id           = 0;
    uint8_t     scalar_type  = 0;
    bool        scalar_valid = false;   // also f_bitset_borrow when kind == FrontierBitset
    uint64_t    scalar_bits  = 0;
    VmStrSlice  str{};
    uint16_t    dom_id       = 0;
    uint64_t*   f_ids        = nullptr; // also f_bitset_words when kind == FrontierBitset
    uint32_t    f_len        = 0;       // also f_bitset_card when kind == FrontierBitset
    uint8_t     ml_width     = 64;
    uint8_t     ml_active    = 0;
    uint64_t*   ml_nodes     = nullptr;
    uint64_t*   ml_masks     = nullptr;
    uint32_t    ml_len       = 0;
    VmVector*  vec          = nullptr;
};

/** Unified Snapshot View (adapts both .imps impulse_snapshot_t* and compliance fixtures). */
struct VmRelView {
    uint16_t   rel_id       = 0;
    uint16_t   src_dom      = 0;
    uint16_t   tgt_dom      = 0;
    // Direct zero-copy pointers into mmap_ptr (non-null for .imps snapshots)
    const uint8_t*  csr_row_off_raw = nullptr;
    const uint8_t*  csr_col_idx_raw = nullptr;
    const uint8_t*  csc_row_off_raw = nullptr;
    const uint8_t*  csc_col_idx_raw = nullptr;
    const uint8_t*  csc_edge_id_raw = nullptr;
    const uint8_t*  coo_src_raw     = nullptr;
    const uint8_t*  coo_tgt_raw     = nullptr;
    const uint8_t*  coo_edge_id_raw = nullptr;
    uint32_t        csc_row_off_len = 0;
    uint32_t        coo_edge_count  = 0;
    uint8_t         node_id_width   = 4;
    uint8_t         edge_idx_width  = 4;
    uint8_t         src_node_width  = 0;
    uint8_t         tgt_node_width  = 0;
    uint8_t         coo_src_width   = 4;
    uint8_t         coo_tgt_width   = 4;
    uint8_t         coo_order       = 0;
    // In-memory compliance fixture arrays (used only when raw mmap pointers == nullptr)
    const uint32_t* row_offsets = nullptr;
    uint32_t   row_off_len  = 0;
    const uint64_t* col_targets = nullptr;
    uint32_t   col_tgt_len  = 0;
    const uint64_t* coo_srcs    = nullptr;
    const uint64_t* coo_tgts    = nullptr;
    const uint64_t* coo_edge_ids = nullptr;
    bool       has_csr      = false;
    bool       has_csc      = false;
    bool       has_coo      = false;
    bool       has_dense    = false;
    uint64_t   section_features = 0ULL;
    // Edge attributes (indexed by attr_id)
    const uint32_t*  edge_attr_ids  = nullptr;
    VmVector* const* edge_attrs    = nullptr;
    uint32_t   edge_attr_count = 0;

    inline bool is_simple_undirected_csr() const noexcept {
        return has_csr && ((section_features & IMPULSE_SECTION_FEAT_SIMPLE_UNDIRECTED) == IMPULSE_SECTION_FEAT_SIMPLE_UNDIRECTED);
    }

    struct EdgeRange {
        uint32_t begin = 0;
        uint32_t end   = 0;
        inline uint32_t count() const noexcept { return (end >= begin) ? (end - begin) : 0u; }
        inline bool empty() const noexcept { return end <= begin; }
    };

    inline uint64_t csr_row_off64(uint32_t u) const noexcept {
        if (csr_row_off_raw) {
            if (edge_idx_width == 8u) {
                uint64_t v = 0;
                std::memcpy(&v, csr_row_off_raw + static_cast<size_t>(u) * 8u, 8u);
                return v;
            }
            uint32_t v = 0;
            std::memcpy(&v, csr_row_off_raw + static_cast<size_t>(u) * 4u, 4u);
            return static_cast<uint64_t>(v);
        }
        return static_cast<uint64_t>(row_offsets[u]);
    }

    inline uint64_t csc_row_off64(uint32_t v) const noexcept {
        if (edge_idx_width == 8u) {
            uint64_t x = 0;
            std::memcpy(&x, csc_row_off_raw + static_cast<size_t>(v) * 8u, 8u);
            return x;
        }
        uint32_t x = 0;
        std::memcpy(&x, csc_row_off_raw + static_cast<size_t>(v) * 4u, 4u);
        return static_cast<uint64_t>(x);
    }

    inline EdgeRange csr_range(uint64_t u) const noexcept {
        if ((!csr_row_off_raw && !row_offsets) || row_off_len == 0u ||
            u >= static_cast<uint64_t>(row_off_len - 1u)) {
            return EdgeRange{0u, 0u};
        }
        const uint32_t u32 = static_cast<uint32_t>(u);
        const uint64_t lo = csr_row_off64(u32);
        const uint64_t hi = csr_row_off64(u32 + 1u);
        return (hi >= lo && hi <= static_cast<uint64_t>(col_tgt_len))
            ? EdgeRange{static_cast<uint32_t>(lo), static_cast<uint32_t>(hi)}
            : EdgeRange{0u, 0u};
    }

    inline EdgeRange csc_range(uint64_t v) const noexcept {
        if (!csc_row_off_raw || csc_row_off_len == 0u ||
            v >= static_cast<uint64_t>(csc_row_off_len - 1u)) {
            return EdgeRange{0u, 0u};
        }
        const uint32_t v32 = static_cast<uint32_t>(v);
        const uint64_t lo = csc_row_off64(v32);
        const uint64_t hi = csc_row_off64(v32 + 1u);
        return (hi >= lo && hi <= static_cast<uint64_t>(col_tgt_len))
            ? EdgeRange{static_cast<uint32_t>(lo), static_cast<uint32_t>(hi)}
            : EdgeRange{0u, 0u};
    }

    inline uint32_t csr_row_off(uint32_t u) const noexcept {
        if (csr_row_off_raw) {
            if (edge_idx_width == 8u) {
                uint64_t v = 0;
                std::memcpy(&v, csr_row_off_raw + static_cast<size_t>(u) * 8u, 8u);
                return static_cast<uint32_t>(v);
            }
            uint32_t v = 0;
            std::memcpy(&v, csr_row_off_raw + static_cast<size_t>(u) * 4u, 4u);
            return v;
        }
        return row_offsets[u];
    }

    inline uint64_t csr_col_tgt(uint32_t e) const noexcept {
        if (csr_col_idx_raw) {
            const uint8_t w = (tgt_node_width != 0u) ? tgt_node_width : node_id_width;
            if (w == 4u) {
                uint32_t v = 0;
                std::memcpy(&v, csr_col_idx_raw + static_cast<size_t>(e) * 4u, 4u);
                return v;
            }
            if (w == 2u) {
                uint16_t v = 0;
                std::memcpy(&v, csr_col_idx_raw + static_cast<size_t>(e) * 2u, 2u);
                return v;
            }
            uint64_t v = 0;
            std::memcpy(&v, csr_col_idx_raw + static_cast<size_t>(e) * 8u, 8u);
            return v;
        }
        return col_targets[e];
    }

    inline uint64_t coo_src(uint32_t i) const noexcept {
        if (coo_src_raw) {
            if (coo_src_width == 4u) {
                uint32_t v = 0; std::memcpy(&v, coo_src_raw + static_cast<size_t>(i) * 4u, 4u); return v;
            }
            if (coo_src_width == 2u) {
                uint16_t v = 0; std::memcpy(&v, coo_src_raw + static_cast<size_t>(i) * 2u, 2u); return v;
            }
            uint64_t v = 0; std::memcpy(&v, coo_src_raw + static_cast<size_t>(i) * 8u, 8u); return v;
        }
        return coo_srcs[i];
    }

    inline uint64_t coo_tgt(uint32_t i) const noexcept {
        if (coo_tgt_raw) {
            if (coo_tgt_width == 4u) {
                uint32_t v = 0; std::memcpy(&v, coo_tgt_raw + static_cast<size_t>(i) * 4u, 4u); return v;
            }
            if (coo_tgt_width == 2u) {
                uint16_t v = 0; std::memcpy(&v, coo_tgt_raw + static_cast<size_t>(i) * 2u, 2u); return v;
            }
            uint64_t v = 0; std::memcpy(&v, coo_tgt_raw + static_cast<size_t>(i) * 8u, 8u); return v;
        }
        return coo_tgts[i];
    }

    inline uint64_t coo_edge_id(uint32_t i) const noexcept {
        if (coo_edge_id_raw) {
            if (edge_idx_width == 8u) {
                uint64_t v = 0; std::memcpy(&v, coo_edge_id_raw + static_cast<size_t>(i) * 8u, 8u); return v;
            }
            uint32_t v = 0; std::memcpy(&v, coo_edge_id_raw + static_cast<size_t>(i) * 4u, 4u); return v;
        }
        return coo_edge_ids ? coo_edge_ids[i] : static_cast<uint64_t>(i);
    }

    inline uint32_t csc_row_off(uint32_t v) const noexcept {
        if (edge_idx_width == 8u) {
            uint64_t x = 0;
            std::memcpy(&x, csc_row_off_raw + static_cast<size_t>(v) * 8u, 8u);
            return static_cast<uint32_t>(x);
        }
        uint32_t x = 0;
        std::memcpy(&x, csc_row_off_raw + static_cast<size_t>(v) * 4u, 4u);
        return x;
    }

    inline uint64_t csc_col_src(uint32_t e) const noexcept {
        const uint8_t w = (src_node_width != 0u) ? src_node_width : node_id_width;
        if (w == 4u) {
            uint32_t x = 0;
            std::memcpy(&x, csc_col_idx_raw + static_cast<size_t>(e) * 4u, 4u);
            return x;
        }
        if (w == 2u) {
            uint16_t x = 0;
            std::memcpy(&x, csc_col_idx_raw + static_cast<size_t>(e) * 2u, 2u);
            return x;
        }
        uint64_t x = 0;
        std::memcpy(&x, csc_col_idx_raw + static_cast<size_t>(e) * 8u, 8u);
        return x;
    }

    inline uint32_t csc_edge_id(uint32_t p) const noexcept {
        if (csc_edge_id_raw) {
            if (edge_idx_width == 8u) {
                uint64_t x = 0;
                std::memcpy(&x, csc_edge_id_raw + static_cast<size_t>(p) * 8u, 8u);
                return static_cast<uint32_t>(x);
            }
            uint32_t x = 0;
            std::memcpy(&x, csc_edge_id_raw + static_cast<size_t>(p) * 4u, 4u);
            return x;
        }
        return p;
    }
};

struct VmDomAttrEntry {
    uint16_t   dom_id  = 0;
    uint16_t   attr_id = 0;
    VmVector* vec     = nullptr;
};

struct VmKeyCatalog {
    uint16_t          dom_id  = 0;
    const VmStrSlice* keys    = nullptr;
    uint32_t          count   = 0;
    const VmVector*   key_vec = nullptr;

    inline VmStrSlice get_key(uint32_t i) const noexcept {
        if (key_vec != nullptr) return key_vec->read_str_at(i);
        return (keys != nullptr && i < count) ? keys[i] : VmStrSlice{nullptr, 0u, 0u};
    }
};

struct VmIndexEntry {
    uint16_t       dom_id       = 0;
    uint16_t       attr_id      = 0;
    VmStrSlice     kind{};
    uint8_t        index_type   = 0;
    const uint8_t* data_ptr     = nullptr;
    uint64_t       data_bytes   = 0;
    uint64_t       feature_mask = 0;
};

struct VmSnapshotView {
    const uint64_t*        domain_cards      = nullptr;
    uint32_t               domain_count      = 0;
    const VmRelView*      relations         = nullptr;
    uint32_t               relation_count    = 0;
    const VmDomAttrEntry* node_attrs        = nullptr;
    uint32_t               node_attr_count   = 0;
    const VmKeyCatalog*   key_catalogs      = nullptr;
    uint32_t               key_catalog_count = 0;
    const VmIndexEntry*   indexes           = nullptr;
    uint32_t               index_count       = 0;
    const impulse_snapshot_t* raw_snapshot   = nullptr;

    inline bool get_domain_card(uint16_t dom_id, uint64_t* out_card) const noexcept {
        if (dom_id >= domain_count) return false;
        *out_card = domain_cards[dom_id];
        return true;
    }
};

struct VmSpillSlot {
    uint8_t     kind    = kSpillEmpty;
    uint64_t    r_val   = 0;
    bool        r_valid = false;
    uint8_t     r_type  = 0;
    VmFrontier f_val{};
    VmVector*  v_val   = nullptr;
};

struct VmCallFrame {
    uint32_t    return_pc      = 0;
    uint8_t     r_stride       = 0;
    uint8_t     f_stride       = 0;
    uint8_t     v_stride       = 0;
    uint64_t    saved_r_val[16]{};
    uint16_t    saved_r_valid  = 0;
    uint64_t    saved_r_type   = 0;
    uint16_t    saved_f_valid  = 0;
    VmFrontier saved_f[16]{};
    VmVector*  saved_v[16]{};
};

struct VmOutputSlot {
    uint16_t   slot = 0;
    VmVector* vec  = nullptr;
};

bool vm_exec_morsel_p4_op(
    impulse_vm_workspace_t& ws,
    const VmSnapshotView* snap,
    uint64_t w,
    const uint64_t* words = nullptr,
    size_t word_count = 0u) noexcept;

const VmSnapshotView* vm_get_cached_snapshot_view(const impulse_snapshot_t* snapshot) noexcept;

impulse_vm_status_t execute_impb_internal(
    const void* impb_bytes,
    size_t impb_len,
    const impulse_snapshot_t* snapshot,
    const impulse_vm_params_t* params,
    impulse_vm_workspace_t* scratch_ws,
    void* result_buf,
    size_t result_cap,
    size_t* out_result_bytes,
    bool already_validated) noexcept;

} // namespace impulse::vm

/** Concrete definition of caller-owned workspace header (placement-initialized in scratch_buf). */
struct impulse_vm_workspace {
    impulse_vm_state_t state; // Exact 256B, 64B-aligned at offset 0

    uint64_t              magic;
    size_t                total_capacity;
    std::atomic<uint32_t> in_use;
    uint64_t              frontier_epoch;

    impulse_vm_status_t   status;
    uint32_t                  user_throw_code;
    bool                      has_user_throw_payload;
    uint64_t                  user_throw_payload;
    uint16_t                  host_max_threads;
    uint8_t                   max_call_depth;
    uint64_t                  gas_remaining;
    impulse_vm_geometry_t geometry;

    // Frontier & Vector register backing tables
    impulse::vm::VmFrontier f_regs[16];
    uint16_t                      f_valid_mask;
    impulse::vm::VmVector*  v_regs[16];

    // 16-deep sliding register window call stack & 256 spill slots
    impulse::vm::VmCallFrame call_frames[impulse::vm::kMaxCallDepth];
    impulse::vm::VmSpillSlot spill_slots[impulse::vm::kTotalSpillSlots];

    // Bindings (const pool, params, interned scalar strings, terminal outputs)
    impulse::vm::VmConstPoolEntry const_pool[impulse::vm::kMaxConstPool];
    uint32_t                            const_pool_count;
    impulse::vm::VmParamEntry     params[impulse::vm::kMaxParams];
    uint32_t                            param_count;
    impulse::vm::VmStrSlice       str_table[impulse::vm::kMaxScalarStrings];
    impulse::vm::VmStrSlice*      str_table_ptr;
    uint32_t                            str_count;
    uint32_t                            str_cap;
    impulse::vm::VmOutputSlot     outputs[impulse::vm::kMaxOutputs];
    uint32_t                            output_count;

    // Caller-owned bump arena (starts right after this struct, 128B aligned)
    impulse::vm::VmArena arena;

    // Fixed-size pool of arena-allocated f64 vectors for OP_SPMV buffer reuse
    static constexpr uint32_t kSpmvF64PoolCap = 4u;
    impulse::vm::VmVector*    spmv_f64_pool[kSpmvF64PoolCap];
    uint32_t                  spmv_f64_pool_count;

    inline void reset_arena_compact_threshold() noexcept {
        size_t half = arena.mark + ((arena.cap > arena.mark) ? ((arena.cap - arena.mark) / 2u) : 0u);
        size_t next = arena.pos + ((arena.cap > arena.pos) ? ((arena.cap - arena.pos) / 2u) : 0u);
        arena.compact_threshold = (next > half) ? next : half;
    }

    /**
     * Deterministic, zero-malloc in-place sliding compaction of live arena allocations
     * above arena.mark. Called ONLY at instruction boundaries in vm_dispatch.cpp when
     * arena.pos > arena.compact_threshold, so no opcode holds transient stack pointers.
     */
    inline void compact_arena() noexcept {
        if (!arena.base || arena.pos <= arena.mark || arena.cap <= arena.mark) {
            reset_arena_compact_threshold();
            return;
        }
        uint8_t* const mark_ptr = arena.base + arena.mark;
        uint8_t* const end_ptr  = arena.base + arena.pos;

        auto in_movable = [&](const void* p) noexcept -> bool {
            const auto* b = static_cast<const uint8_t*>(p);
            return b >= mark_ptr && b < end_ptr;
        };

        struct Slice {
            uint8_t* old_ptr;
            uint8_t* new_ptr;
            size_t   bytes;
            size_t   align;
        };
        constexpr size_t kMaxSlices = 2048u;
        Slice slices[kMaxSlices];
        size_t n_slices = 0u;
        bool overflowed = false;

        auto compact_slices_in_place = [&]() noexcept {
            if (n_slices <= 1u) return;
            std::sort(slices, slices + n_slices, [](const Slice& a, const Slice& b) {
                if (a.old_ptr != b.old_ptr) return a.old_ptr < b.old_ptr;
                return a.bytes > b.bytes;
            });
            size_t m = 0u;
            for (size_t i = 0; i < n_slices; ++i) {
                if (m > 0u) {
                    Slice& prev = slices[m - 1u];
                    const uint8_t* prev_end = prev.old_ptr + prev.bytes;
                    if (slices[i].old_ptr <= prev_end) {
                        const uint8_t* cur_end = slices[i].old_ptr + slices[i].bytes;
                        const size_t rel_off = static_cast<size_t>(slices[i].old_ptr - prev.old_ptr);
                        const bool align_ok = (slices[i].align <= prev.align) ||
                            (((rel_off & (slices[i].align - 1u)) == 0u) &&
                             ((static_cast<size_t>(prev.old_ptr - arena.base) & (slices[i].align - 1u)) == 0u));
                        if (align_ok) {
                            if (slices[i].align > prev.align) prev.align = slices[i].align;
                            if (cur_end > prev_end) {
                                prev.bytes = static_cast<size_t>(cur_end - prev.old_ptr);
                            }
                            continue;
                        }
                    }
                }
                slices[m++] = slices[i];
            }
            n_slices = m;
        };

        auto add_slice = [&](const void* p, size_t bytes, size_t align) noexcept {
            if (!p || bytes == 0u || !in_movable(p)) return;
            if (n_slices >= kMaxSlices) {
                compact_slices_in_place();
                if (n_slices >= kMaxSlices) {
                    overflowed = true;
                    return;
                }
            }
            slices[n_slices++] = {
                const_cast<uint8_t*>(static_cast<const uint8_t*>(p)),
                nullptr,
                bytes,
                align < 1u ? 1u : align
            };
        };

        auto scan_frontier = [&](const impulse::vm::VmFrontier& f) noexcept {
            if (f.nodes && f.node_count > 0u)
                add_slice(f.nodes, static_cast<size_t>(f.node_count) * sizeof(uint32_t), 8u);
            if (f.dense_bits && f.dense_words > 0u)
                add_slice(f.dense_bits, static_cast<size_t>(f.dense_words) * sizeof(uint64_t), 64u);
            if (f.ml_nodes && f.ml_count > 0u)
                add_slice(f.ml_nodes, static_cast<size_t>(f.ml_count) * sizeof(uint64_t), 8u);
            if (f.ml_masks && f.ml_count > 0u)
                add_slice(f.ml_masks, static_cast<size_t>(f.ml_count) * sizeof(uint64_t), 8u);
        };

        // Track unique VmVector* roots so inner arrays are scanned & remapped once
        // (640 covers 16 v_regs + 16*16 call_frames + 272 spill_slots + 64 outputs = 608 max)
        constexpr size_t kMaxVecs = 640u;
        impulse::vm::VmVector* uniq_vecs[kMaxVecs];
        size_t n_vecs = 0u;

        auto scan_vec = [&](impulse::vm::VmVector* v) noexcept {
            if (!v) return;
            for (size_t i = 0; i < n_vecs; ++i) {
                if (uniq_vecs[i] == v) return;
            }
            if (n_vecs >= kMaxVecs) {
                overflowed = true;
                return;
            }
            uniq_vecs[n_vecs++] = v;
            add_slice(v, sizeof(impulse::vm::VmVector), alignof(impulse::vm::VmVector));
            const size_t len = static_cast<size_t>(v->length);
            const size_t vwords = (len > 0u) ? ((len + 63u) / 64u) : 1u;
            if (v->i64_data && len > 0u) {
                const size_t ib = len * sizeof(int64_t);
                const size_t ia = (ib >= 64u && (reinterpret_cast<uintptr_t>(v->i64_data) & 63u) == 0u) ? 64u : 8u;
                add_slice(v->i64_data, ib, ia);
            }
            if (v->f64_data && len > 0u) {
                const size_t fb = len * sizeof(double);
                const size_t fa = (fb >= 64u && (reinterpret_cast<uintptr_t>(v->f64_data) & 63u) == 0u) ? 64u : 8u;
                add_slice(v->f64_data, fb, fa);
            }
            if (v->valid_bits && vwords > 0u) add_slice(v->valid_bits, vwords * sizeof(uint64_t), 8u);
            if (v->bool_data_bits && vwords > 0u) add_slice(v->bool_data_bits, vwords * sizeof(uint64_t), 8u);
            if (v->str_data && len > 0u) {
                add_slice(v->str_data, len * sizeof(impulse::vm::VmStrSlice), alignof(impulse::vm::VmStrSlice));
                const uint8_t* run_start = nullptr;
                const uint8_t* run_end = nullptr;
                for (size_t i = 0; i < len && !overflowed; ++i) {
                    if (!v->str_data[i].valid || !v->str_data[i].ptr || v->str_data[i].len == 0u) continue;
                    const auto* sp = reinterpret_cast<const uint8_t*>(v->str_data[i].ptr);
                    if (!in_movable(sp)) continue;
                    const size_t slen = v->str_data[i].len;
                    if (run_start && sp >= run_start && sp + slen <= run_end) continue;
                    if (run_start && sp == run_end) {
                        run_end = sp + slen;
                    } else if (run_start && sp + slen == run_start) {
                        run_start = sp;
                    } else {
                        if (run_start) add_slice(run_start, static_cast<size_t>(run_end - run_start), 1u);
                        run_start = sp;
                        run_end = sp + slen;
                    }
                }
                if (run_start && !overflowed) add_slice(run_start, static_cast<size_t>(run_end - run_start), 1u);
            }
            if (v->emb_flat_buf && v->emb_flat_bytes > 0u) {
                add_slice(v->emb_flat_buf, v->emb_flat_bytes, 8u);
            }
            if (v->emb_rows && len > 0u) {
                add_slice(v->emb_rows, len * sizeof(double*), 8u);
                if (v->emb_dim > 0u) {
                    const size_t rbytes = static_cast<size_t>(v->emb_dim) * sizeof(double);
                    const auto* flat_lo = reinterpret_cast<const uint8_t*>(v->emb_flat_buf);
                    const auto* flat_hi = flat_lo ? (flat_lo + v->emb_flat_bytes) : nullptr;
                    const uint8_t* run_start = nullptr;
                    const uint8_t* run_end = nullptr;
                    for (size_t i = 0; i < len && !overflowed; ++i) {
                        if (!v->emb_rows[i]) continue;
                        const auto* rp = reinterpret_cast<const uint8_t*>(v->emb_rows[i]);
                        if (!in_movable(rp)) continue;
                        if (flat_lo && rp >= flat_lo && rp + rbytes <= flat_hi) continue;
                        if (run_start && rp >= run_start && rp + rbytes <= run_end) continue;
                        if (run_start && rp == run_end) {
                            run_end = rp + rbytes;
                        } else if (run_start && rp + rbytes == run_start) {
                            run_start = rp;
                        } else {
                            if (run_start) add_slice(run_start, static_cast<size_t>(run_end - run_start), 8u);
                            run_start = rp;
                            run_end = rp + rbytes;
                        }
                    }
                    if (run_start && !overflowed) add_slice(run_start, static_cast<size_t>(run_end - run_start), 8u);
                }
            }
            if (v->elem_tag == impulse::vm::kVecTagLaneState && len > 0u && v->ls_k > 0u) {
                const size_t cells = len * static_cast<size_t>(v->ls_k);
                if (v->ls_vals) add_slice(v->ls_vals, cells * sizeof(double), 8u);
                if (v->ls_valid) add_slice(v->ls_valid, cells * sizeof(uint8_t), 8u);
                if (v->ls_witness) add_slice(v->ls_witness, cells * sizeof(int64_t), 8u);
                if (v->ls_witness_valid) add_slice(v->ls_witness_valid, cells * sizeof(uint8_t), 8u);
            }
        };

        // 1. Scan all live roots
        for (uint32_t i = 0; i < 16u; ++i) {
            if (is_f_init(static_cast<uint8_t>(i))) scan_frontier(f_regs[i]);
            scan_vec(v_regs[i]);
        }
        const uint32_t depth = state.call_depth;
        for (uint32_t d = 0; d < depth && d < impulse::vm::kMaxCallDepth; ++d) {
            const uint8_t fs = call_frames[d].f_stride;
            const uint8_t vs = call_frames[d].v_stride;
            const uint16_t sfv = call_frames[d].saved_f_valid;
            for (uint32_t i = 0; i < fs && i < 16u; ++i) {
                if (((sfv >> i) & 1u) != 0u) scan_frontier(call_frames[d].saved_f[i]);
            }
            for (uint32_t i = 0; i < vs && i < 16u; ++i) {
                scan_vec(call_frames[d].saved_v[i]);
            }
        }
        const uint32_t max_spills = (depth + 1u) * impulse::vm::kSpillPerFrame;
        const uint32_t spill_lim = (max_spills < impulse::vm::kTotalSpillSlots) ? max_spills : impulse::vm::kTotalSpillSlots;
        for (uint32_t i = 0; i < spill_lim; ++i) {
            if (spill_slots[i].kind == impulse::vm::kSpillF) scan_frontier(spill_slots[i].f_val);
            else if (spill_slots[i].kind == impulse::vm::kSpillV) scan_vec(spill_slots[i].v_val);
        }
        for (uint32_t i = 0; i < output_count && i < impulse::vm::kMaxOutputs; ++i) {
            scan_vec(outputs[i].vec);
        }
        if (str_table_ptr && str_cap > 0u) {
            add_slice(str_table_ptr, static_cast<size_t>(str_cap) * sizeof(impulse::vm::VmStrSlice), alignof(impulse::vm::VmStrSlice));
            const uint8_t* run_start = nullptr;
            const uint8_t* run_end = nullptr;
            for (uint32_t i = 0; i < str_count && i < str_cap && !overflowed; ++i) {
                if (!str_table_ptr[i].valid || !str_table_ptr[i].ptr || str_table_ptr[i].len == 0u) continue;
                const auto* sp = reinterpret_cast<const uint8_t*>(str_table_ptr[i].ptr);
                if (!in_movable(sp)) continue;
                const size_t slen = str_table_ptr[i].len;
                if (run_start && sp >= run_start && sp + slen <= run_end) continue;
                if (run_start && sp == run_end) {
                    run_end = sp + slen;
                } else {
                    if (run_start) add_slice(run_start, static_cast<size_t>(run_end - run_start), 1u);
                    run_start = sp;
                    run_end = sp + slen;
                }
            }
            if (run_start && !overflowed) add_slice(run_start, static_cast<size_t>(run_end - run_start), 1u);
        }
        if (overflowed) {
            reset_arena_compact_threshold();
            return;
        }
        if (n_slices == 0u) {
            arena.pos = arena.mark;
            spmv_f64_pool_count = 0u;
            reset_arena_compact_threshold();
            return;
        }

        // 2. Sort slices and merge duplicates / overlapping / alignment-compatible touching intervals
        compact_slices_in_place();

        // 3. Dry-run layout to compute new_ptr and verify monotonicity (new_ptr <= old_ptr)
        size_t write_pos = arena.mark;
        size_t top_idx = 0u;
        bool has_top = false;
        for (size_t i = 0; i < n_slices; ++i) {
            if (has_top) {
                const Slice& prev = slices[top_idx];
                if (slices[i].old_ptr == prev.old_ptr) {
                    slices[i].new_ptr = prev.new_ptr;
                    continue;
                }
                if (slices[i].old_ptr > prev.old_ptr &&
                    slices[i].old_ptr + slices[i].bytes <= prev.old_ptr + prev.bytes) {
                    slices[i].new_ptr = prev.new_ptr + (slices[i].old_ptr - prev.old_ptr);
                    continue;
                }
                if (slices[i].old_ptr < prev.old_ptr + prev.bytes) {
                    // Partial overlap: bail safely without mutating memory
                    reset_arena_compact_threshold();
                    return;
                }
            }
            size_t mask = slices[i].align - 1u;
            size_t aligned = (write_pos + mask) & ~mask;
            uint8_t* dst_p = arena.base + aligned;
            if (dst_p > slices[i].old_ptr) {
                // Alignment rounding would move rightward; bail safely
                reset_arena_compact_threshold();
                return;
            }
            slices[i].new_ptr = dst_p;
            write_pos = aligned + slices[i].bytes;
            top_idx = i;
            has_top = true;
        }

        // 4. Slide non-duplicate, non-interior blocks leftwards and compact disjoint top-level list
        size_t n_top = 0u;
        for (size_t i = 0; i < n_slices; ++i) {
            if (n_top > 0u) {
                const Slice& prev = slices[n_top - 1u];
                if (slices[i].old_ptr >= prev.old_ptr &&
                    slices[i].old_ptr + slices[i].bytes <= prev.old_ptr + prev.bytes) {
                    continue;
                }
            }
            if (slices[i].new_ptr != slices[i].old_ptr) {
                std::memmove(slices[i].new_ptr, slices[i].old_ptr, slices[i].bytes);
            }
            slices[n_top++] = slices[i];
        }

        // 5. Remap all pointers (exact and interior) using binary search over disjoint sorted top slices
        auto lookup_new = [&](const void* p) noexcept -> void* {
            if (!p || !in_movable(p)) return const_cast<void*>(p);
            const auto* target = static_cast<const uint8_t*>(p);
            size_t lo = 0u, hi = n_top;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2u;
                if (slices[mid].old_ptr <= target) lo = mid + 1u;
                else hi = mid;
            }
            if (lo > 0u) {
                const Slice& s = slices[lo - 1u];
                if (target < s.old_ptr + s.bytes) {
                    return s.new_ptr + (target - s.old_ptr);
                }
            }
            return const_cast<void*>(p);
        };

        auto remap_frontier = [&](impulse::vm::VmFrontier& f) noexcept {
            if (f.nodes) f.nodes = static_cast<uint32_t*>(lookup_new(f.nodes));
            if (f.dense_bits) f.dense_bits = static_cast<uint64_t*>(lookup_new(f.dense_bits));
            if (f.ml_nodes) f.ml_nodes = static_cast<uint64_t*>(lookup_new(f.ml_nodes));
            if (f.ml_masks) f.ml_masks = static_cast<uint64_t*>(lookup_new(f.ml_masks));
        };

        for (uint32_t i = 0; i < 16u; ++i) {
            if (is_f_init(static_cast<uint8_t>(i))) remap_frontier(f_regs[i]);
            if (v_regs[i]) v_regs[i] = static_cast<impulse::vm::VmVector*>(lookup_new(v_regs[i]));
        }
        for (uint32_t d = 0; d < depth && d < impulse::vm::kMaxCallDepth; ++d) {
            const uint8_t fs = call_frames[d].f_stride;
            const uint8_t vs = call_frames[d].v_stride;
            const uint16_t sfv = call_frames[d].saved_f_valid;
            for (uint32_t i = 0; i < fs && i < 16u; ++i) {
                if (((sfv >> i) & 1u) != 0u) remap_frontier(call_frames[d].saved_f[i]);
            }
            for (uint32_t i = 0; i < vs && i < 16u; ++i) {
                if (call_frames[d].saved_v[i]) {
                    call_frames[d].saved_v[i] = static_cast<impulse::vm::VmVector*>(lookup_new(call_frames[d].saved_v[i]));
                }
            }
        }
        for (uint32_t i = 0; i < spill_lim; ++i) {
            if (spill_slots[i].kind == impulse::vm::kSpillF) remap_frontier(spill_slots[i].f_val);
            else if (spill_slots[i].kind == impulse::vm::kSpillV && spill_slots[i].v_val) {
                spill_slots[i].v_val = static_cast<impulse::vm::VmVector*>(lookup_new(spill_slots[i].v_val));
            }
        }
        for (uint32_t i = 0; i < output_count && i < impulse::vm::kMaxOutputs; ++i) {
            if (outputs[i].vec) outputs[i].vec = static_cast<impulse::vm::VmVector*>(lookup_new(outputs[i].vec));
        }

        // Remap inner pointers of each unique VmVector (using its new address).
        // Shallow-copied VmVectors (e.g. unmasked OP_COLLECT) can alias the same str_data or emb_rows array,
        // so deduplicate inner array pointers to guarantee each array's elements are remapped at most once.
        const void* remapped_inner[kMaxVecs * 2u]{};
        size_t n_remapped_inner = 0u;
        auto mark_inner_remapped = [&](const void* p) noexcept -> bool {
            for (size_t k = 0; k < n_remapped_inner; ++k) {
                if (remapped_inner[k] == p) return false;
            }
            if (n_remapped_inner < (kMaxVecs * 2u)) remapped_inner[n_remapped_inner++] = p;
            return true;
        };
        for (size_t vi = 0; vi < n_vecs; ++vi) {
            auto* v = static_cast<impulse::vm::VmVector*>(lookup_new(uniq_vecs[vi]));
            if (!v) continue;
            if (v->i64_data) v->i64_data = static_cast<int64_t*>(lookup_new(v->i64_data));
            if (v->f64_data) v->f64_data = static_cast<double*>(lookup_new(v->f64_data));
            if (v->valid_bits) v->valid_bits = static_cast<uint64_t*>(lookup_new(v->valid_bits));
            if (v->bool_data_bits) v->bool_data_bits = static_cast<uint64_t*>(lookup_new(v->bool_data_bits));
            if (v->str_data) {
                v->str_data = static_cast<impulse::vm::VmStrSlice*>(lookup_new(v->str_data));
                if (mark_inner_remapped(v->str_data)) {
                    for (uint32_t i = 0; i < v->length; ++i) {
                        if (v->str_data[i].valid && v->str_data[i].ptr) {
                            v->str_data[i].ptr = static_cast<const char*>(lookup_new(v->str_data[i].ptr));
                        }
                    }
                }
            }
            if (v->emb_flat_buf) {
                v->emb_flat_buf = static_cast<double*>(lookup_new(v->emb_flat_buf));
            }
            if (v->emb_rows) {
                v->emb_rows = static_cast<double**>(lookup_new(v->emb_rows));
                if (mark_inner_remapped(v->emb_rows)) {
                    for (uint32_t i = 0; i < v->length; ++i) {
                        if (v->emb_rows[i]) v->emb_rows[i] = static_cast<double*>(lookup_new(v->emb_rows[i]));
                    }
                }
            }
            if (v->elem_tag == impulse::vm::kVecTagLaneState) {
                if (v->ls_vals) v->ls_vals = static_cast<double*>(lookup_new(v->ls_vals));
                if (v->ls_valid) v->ls_valid = static_cast<uint8_t*>(lookup_new(v->ls_valid));
                if (v->ls_witness) v->ls_witness = static_cast<int64_t*>(lookup_new(v->ls_witness));
                if (v->ls_witness_valid) v->ls_witness_valid = static_cast<uint8_t*>(lookup_new(v->ls_witness_valid));
            }
        }
        if (str_table_ptr) {
            str_table_ptr = static_cast<impulse::vm::VmStrSlice*>(lookup_new(str_table_ptr));
            for (uint32_t i = 0; i < str_count && i < str_cap; ++i) {
                if (str_table_ptr[i].valid && str_table_ptr[i].ptr) {
                    str_table_ptr[i].ptr = static_cast<const char*>(lookup_new(str_table_ptr[i].ptr));
                }
            }
        }

        arena.pos = write_pos;
        spmv_f64_pool_count = 0u;
        reset_arena_compact_threshold();
    }

    inline bool is_vec_referenced(const impulse::vm::VmVector* v) const noexcept {
        if (!v) return false;
        auto aliases = [&](const impulse::vm::VmVector* other) noexcept -> bool {
            if (!other) return false;
            if (other == v) return true;
            if (v->f64_data != nullptr && other->f64_data == v->f64_data) return true;
            if (v->valid_bits != nullptr && other->valid_bits == v->valid_bits) return true;
            return false;
        };
        for (uint32_t i = 0; i < 16u; ++i) {
            if (aliases(v_regs[i])) return true;
        }
        const uint32_t depth = state.call_depth;
        for (uint32_t d = 0; d < depth && d < impulse::vm::kMaxCallDepth; ++d) {
            const uint8_t vs = call_frames[d].v_stride;
            for (uint32_t i = 0; i < vs && i < 16u; ++i) {
                if (aliases(call_frames[d].saved_v[i])) return true;
            }
        }
        const uint32_t max_spills = (depth + 1u) * impulse::vm::kSpillPerFrame;
        const uint32_t spill_lim = (max_spills < impulse::vm::kTotalSpillSlots) ? max_spills : impulse::vm::kTotalSpillSlots;
        for (uint32_t i = 0; i < spill_lim; ++i) {
            if (spill_slots[i].kind == impulse::vm::kSpillV && aliases(spill_slots[i].v_val)) return true;
        }
        for (uint32_t i = 0; i < output_count && i < impulse::vm::kMaxOutputs; ++i) {
            if (aliases(outputs[i].vec)) return true;
        }
        for (uint32_t i = 0; i < param_count && i < impulse::vm::kMaxParams; ++i) {
            if (params[i].kind == impulse::vm::ParamKind::Vec && aliases(params[i].vec)) return true;
        }
        return false;
    }

    inline impulse::vm::VmVector* acquire_spmv_f64_vec(uint32_t n_out, size_t vwords) noexcept {
        for (uint32_t i = 0; i < spmv_f64_pool_count; ++i) {
            impulse::vm::VmVector* cand = spmv_f64_pool[i];
            if (cand && cand->elem_tag == impulse::vm::kVecTagF64 &&
                cand->length == n_out && cand->valid_bits != nullptr &&
                (n_out == 0u || cand->f64_data != nullptr) &&
                !is_vec_referenced(cand)) {
                return cand;
            }
        }
        double* out = (n_out > 0u) ? arena.alloc_array<double>(n_out, 8) : nullptr;
        uint64_t* out_valid = arena.alloc_array<uint64_t>(vwords, 8);
        auto* ov = static_cast<impulse::vm::VmVector*>(arena.alloc(sizeof(impulse::vm::VmVector), alignof(impulse::vm::VmVector)));
        if ((n_out > 0u && !out) || !out_valid || !ov) return nullptr;
        new (ov) impulse::vm::VmVector();
        ov->elem_tag = impulse::vm::kVecTagF64;
        ov->length = n_out;
        ov->f64_data = out;
        ov->valid_bits = out_valid;
        if (spmv_f64_pool_count < kSpmvF64PoolCap) {
            spmv_f64_pool[spmv_f64_pool_count++] = ov;
        } else {
            for (uint32_t i = 0; i < kSpmvF64PoolCap; ++i) {
                if (!is_vec_referenced(spmv_f64_pool[i])) {
                    spmv_f64_pool[i] = ov;
                    break;
                }
            }
        }
        return ov;
    }

    // UB-free accessors for R0..R15 across the 3 cache-line sub-arrays
    inline uint64_t read_r_raw(uint8_t reg) const noexcept {
        if (reg < 4u)  return state.r_regs[reg];
        if (reg < 12u) return state.r_regs_4_11[reg - 4u];
        return state.r_regs_12_15[reg - 12u];
    }

    inline void write_r_raw(uint8_t reg, uint64_t val) noexcept {
        if (reg < 4u)       state.r_regs[reg] = val;
        else if (reg < 12u) state.r_regs_4_11[reg - 4u] = val;
        else                state.r_regs_12_15[reg - 12u] = val;
    }

    inline void clear_r_bank() noexcept {
        std::memset(state.r_regs, 0, sizeof(state.r_regs));
        std::memset(state.r_regs_4_11, 0, sizeof(state.r_regs_4_11));
        std::memset(state.r_regs_12_15, 0, sizeof(state.r_regs_12_15));
    }

    inline bool is_r_valid(uint8_t reg) const noexcept {
        return ((state.r_valid_mask >> reg) & 1u) != 0u;
    }

    inline uint8_t read_r_type(uint8_t reg) const noexcept {
        if (!is_r_valid(reg)) return 0u;
        return static_cast<uint8_t>((state.r_type_word >> (reg * 4u)) & 0xFULL);
    }

    inline void write_r_null(uint8_t reg) noexcept {
        write_r_raw(reg, 0ULL);
        state.r_valid_mask = static_cast<uint16_t>(state.r_valid_mask & ~(1u << reg));
        state.r_type_word &= ~(0xFULL << (reg * 4u));
    }

    inline void write_r(uint8_t reg, uint8_t scalar_type, uint64_t value) noexcept {
        write_r_raw(reg, value);
        state.r_valid_mask = static_cast<uint16_t>(state.r_valid_mask | (1u << reg));
        state.r_type_word = (state.r_type_word & ~(0xFULL << (reg * 4u))) |
                            (static_cast<uint64_t>(scalar_type & 0xFu) << (reg * 4u));
    }

    inline uint64_t canonical_r_type_word() const noexcept {
        uint64_t w = 0ULL;
        for (uint8_t i = 0; i < 16; ++i) {
            uint64_t nib = is_r_valid(i) ? read_r_type(i) : 0ULL;
            w |= (nib << (i * 4u));
        }
        return w;
    }

    inline bool flag_zf() const noexcept { return (state.vm_flags & impulse::vm::VM_FLAG_ZF) != 0u; }
    inline bool flag_st() const noexcept { return (state.vm_flags & impulse::vm::VM_FLAG_ST) != 0u; }
    inline bool flag_nf() const noexcept { return (state.vm_flags & impulse::vm::VM_FLAG_NF) != 0u; }

    inline void set_zf(bool v) noexcept {
        if (v) state.vm_flags |= impulse::vm::VM_FLAG_ZF;
        else   state.vm_flags &= static_cast<uint16_t>(~impulse::vm::VM_FLAG_ZF);
    }
    inline void set_st(bool v) noexcept {
        if (v) state.vm_flags |= impulse::vm::VM_FLAG_ST;
        else   state.vm_flags &= static_cast<uint16_t>(~impulse::vm::VM_FLAG_ST);
    }
    inline void set_nf(bool v) noexcept {
        if (v) state.vm_flags |= impulse::vm::VM_FLAG_NF;
        else   state.vm_flags &= static_cast<uint16_t>(~impulse::vm::VM_FLAG_NF);
    }

    inline bool is_f_init(uint8_t reg) const noexcept {
        return ((f_valid_mask >> reg) & 1u) != 0u;
    }
    inline void set_f_init(uint8_t reg, bool v) noexcept {
        if (v) f_valid_mask = static_cast<uint16_t>(f_valid_mask | (1u << reg));
        else   f_valid_mask = static_cast<uint16_t>(f_valid_mask & ~(1u << reg));
    }

    inline uint64_t intern_scalar_str(const char* ptr, uint32_t len) noexcept {
        if (len > 0u && ptr == nullptr) return 0ULL;
        if (!str_table_ptr || str_cap == 0u) {
            str_table_ptr = str_table;
            str_cap = impulse::vm::kMaxScalarStrings;
        }
        if (str_count >= str_cap) {
            uint32_t next_cap = str_cap * 2u;
            if (next_cap <= str_cap) return 0ULL;
            auto* grown = arena.alloc_array<impulse::vm::VmStrSlice>(next_cap, 8);
            if (!grown) return 0ULL;
            std::memcpy(grown, str_table_ptr, static_cast<size_t>(str_count) * sizeof(impulse::vm::VmStrSlice));
            str_table_ptr = grown;
            str_cap = next_cap;
        }
        char* copy = nullptr;
        if (len > 0) {
            copy = static_cast<char*>(arena.alloc(len, 1));
            if (!copy) return 0ULL;
            std::memcpy(copy, ptr, len);
        }
        uint32_t idx = str_count++;
        str_table_ptr[idx] = {copy, len, 1u};
        return static_cast<uint64_t>(idx + 1u);
    }

    inline impulse::vm::VmStrSlice resolve_scalar_str(uint64_t handle) const noexcept {
        if (handle == 0ULL || handle > str_count || !str_table_ptr) {
            return {nullptr, 0u, 0u};
        }
        return str_table_ptr[handle - 1u];
    }

    inline const impulse::vm::VmConstPoolEntry* find_const_pool(uint32_t id) const noexcept {
        for (uint32_t i = 0; i < const_pool_count; ++i) {
            if (const_pool[i].id == id) return &const_pool[i];
        }
        return nullptr;
    }

    inline const impulse::vm::VmParamEntry* find_param(uint32_t id) const noexcept {
        for (uint32_t i = 0; i < param_count; ++i) {
            if (params[i].id == id) return &params[i];
        }
        return nullptr;
    }

    inline void reset_execution_state() noexcept {
        state.pc = 0u;
        state.vm_flags = 0u;
        state.r_valid_mask = 0u;
        state.r_type_word = 0ULL;
        state.call_depth = 0u;
        state.max_dop = 1u;
        state.win_bases_packed = 0u;
        state.ws = this;
        clear_r_bank();
        std::memset(state.f_handles, 0, sizeof(state.f_handles));
        std::memset(state.f_handles_8_15, 0, sizeof(state.f_handles_8_15));
        std::memset(state.v_handles, 0, sizeof(state.v_handles));
        status = IMPULSE_VM_OK;
        user_throw_code = 0u;
        has_user_throw_payload = false;
        user_throw_payload = 0ULL;
        f_valid_mask = 0u;
        for (uint8_t i = 0; i < 16; ++i) {
            f_regs[i].reset_empty(0u, 0u);
            v_regs[i] = nullptr;
        }
        for (uint32_t i = 0; i < impulse::vm::kSpillPerFrame; ++i) {
            spill_slots[i].kind = impulse::vm::kSpillEmpty;
        }
        output_count = 0u;
        str_table_ptr = str_table;
        str_count = 0u;
        str_cap = impulse::vm::kMaxScalarStrings;
        frontier_epoch++;
        for (uint32_t i = 0; i < kSpmvF64PoolCap; ++i) {
            spmv_f64_pool[i] = nullptr;
        }
        spmv_f64_pool_count = 0u;
        arena.reset_to_mark();
    }

#ifdef IMPULSE_VM_OPCODE_PROFILE
    impulse_vm_opcode_stat_t op_stats[128]{};

    inline void reset_opcode_stats() noexcept {
        for (int i = 0; i < 128; ++i) {
            op_stats[i].calls = 0ULL;
            op_stats[i].total_ns = 0ULL;
            op_stats[i].min_ns = UINT64_MAX;
            op_stats[i].max_ns = 0ULL;
        }
    }
#endif
};

namespace impulse::vm {

#ifdef IMPULSE_VM_OPCODE_PROFILE
inline uint64_t vm_profile_now_ns() noexcept {
    struct timespec ts{};
#if defined(__APPLE__) && defined(CLOCK_UPTIME_RAW)
    clock_gettime(CLOCK_UPTIME_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

inline void vm_profile_record(impulse_vm_workspace_t& ws, uint8_t op, uint64_t dt_ns) noexcept {
    if (op >= 128u) return;
    auto& s = ws.op_stats[op];
    s.calls += 1ULL;
    s.total_ns += dt_ns;
    if (dt_ns < s.min_ns) s.min_ns = dt_ns;
    if (dt_ns > s.max_ns) s.max_ns = dt_ns;
}
#endif

impulse_vm_validation_t validate_words_in_arena(
    const uint64_t* words,
    size_t word_count,
    VmArena* arena) noexcept;

impulse_vm_validation_t validate_impb_in_arena(
    const void* impb_bytes,
    size_t impb_len,
    VmArena* arena) noexcept;

impulse_vm_status_t execute_words_internal(
    const uint64_t* words,
    size_t word_count,
    const VmSnapshotView* snap,
    impulse_vm_workspace_t& ws,
    uint64_t max_steps,
    uint32_t entry_pc = 0u,
    bool already_validated = false) noexcept;

bool vm_exec_morsel_p4_op(
    impulse_vm_workspace_t& ws,
    const VmSnapshotView* snap,
    uint64_t w,
    const uint64_t* words,
    size_t word_count) noexcept;

const VmSnapshotView* vm_get_cached_snapshot_view(const impulse_snapshot_t* snapshot) noexcept;

impulse_vm_status_t execute_impb_internal(
    const void* impb_bytes,
    size_t impb_len,
    const impulse_snapshot_t* snapshot,
    const impulse_vm_params_t* params,
    impulse_vm_workspace_t* scratch_ws,
    void* result_buf,
    size_t result_cap,
    size_t* out_result_bytes,
    bool already_validated) noexcept;

} // namespace impulse::vm
