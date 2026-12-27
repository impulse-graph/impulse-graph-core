/**
 * @file test_nanoimps.c
 * @brief Comprehensive ISO C99 unit tests for nanoimps (v0.11+ .imps reader).
 */

#include "nanoimps.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_tests_run = 0;
static int g_tests_failed = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: expected true: %s\n", __FILE__, __LINE__, #cond); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define EXPECT_EQ_U64(a, b) do { \
    uint64_t _a = (uint64_t)(a); \
    uint64_t _b = (uint64_t)(b); \
    if (_a != _b) { \
        fprintf(stderr, "FAIL %s:%d: %llu != %llu (%s == %s)\n", \
                __FILE__, __LINE__, (unsigned long long)_a, (unsigned long long)_b, #a, #b); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define EXPECT_STR_EQ(a, b) do { \
    const char* _a = (a); \
    const char* _b = (b); \
    if (!_a || !_b || strcmp(_a, _b) != 0) { \
        fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _a ? _a : "(null)", _b ? _b : "(null)"); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    int _before = g_tests_failed; \
    g_tests_run++; \
    fn(); \
    if (g_tests_failed == _before) { \
        printf("[PASS] %s\n", #fn); \
    } else { \
        printf("[FAIL] %s\n", #fn); \
    } \
} while (0)

/* --- Minimal In-Memory v0.11 Fixture Builder ----------------------------- */

typedef struct buf_t {
    uint8_t* data;
    size_t   size;
    size_t   cap;
} buf_t;

static void buf_reserve(buf_t* b, size_t need) {
    if (b->size + need <= b->cap) {
        return;
    }
    size_t ncap = b->cap ? b->cap * 2U : 8192U;
    while (ncap < b->size + need) {
        ncap *= 2U;
    }
    uint8_t* nd = (uint8_t*)realloc(b->data, ncap);
    if (!nd) {
        abort();
    }
    b->data = nd;
    b->cap = ncap;
}

static void buf_append(buf_t* b, const void* src, size_t n) {
    buf_reserve(b, n);
    if (n > 0U) {
        memcpy(b->data + b->size, src, n);
        b->size += n;
    }
}

static void buf_append_zeros(buf_t* b, size_t n) {
    buf_reserve(b, n);
    if (n > 0U) {
        memset(b->data + b->size, 0, n);
        b->size += n;
    }
}

static void buf_align(buf_t* b, size_t align) {
    size_t rem = b->size % align;
    if (rem != 0U) {
        buf_append_zeros(b, align - rem);
    }
}

static void put_u16_le(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_u32_le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void put_u64_le(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = (uint8_t)((v >> (8 * i)) & 0xFFULL);
    }
}

static uint16_t test_crc16(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc = (uint16_t)(crc ^ ((uint16_t)data[i] << 8));
        for (int j = 0; j < 8; ++j) {
            if ((crc & 0x8000U) != 0U) {
                crc = (uint16_t)(((uint32_t)crc << 1) ^ 0x1021U);
            } else {
                crc = (uint16_t)((uint32_t)crc << 1);
            }
        }
    }
    return crc;
}

static void write_v11_header(
    uint8_t* hdr,
    uint16_t version,
    uint16_t domain_count,
    uint16_t relation_count,
    uint16_t index_count,
    uint64_t required_features
) {
    memset(hdr, 0, 4096U);
    put_u32_le(hdr + 0x00, NANOIMPS_MAGIC);
    put_u16_le(hdr + 0x04, version);
    put_u32_le(hdr + 0x06, 4096U);
    put_u16_le(hdr + 0x0A, domain_count);
    put_u16_le(hdr + 0x0C, relation_count);
    put_u64_le(hdr + 0x0E, 1733000000000ULL);
    put_u64_le(hdr + 0x16, required_features);
    put_u16_le(hdr + 0x3E, test_crc16(hdr, 0x3EU));
    put_u16_le(hdr + 0x40, index_count);
}

/* Build a rich v0.11 snapshot with:
 * - Domain 0 "User" (3 nodes, dense_id_width=2, 2 attrs: nullable INT32 "age", var-string "handle")
 * - Domain 1 "Item" (4 nodes, dense_id_width=8, 2 attrs: BOOL_BITPACK "active", DECIMAL64 "price")
 * - Relation 0 "BOUGHT" (User -> Item, 4 edges: (0->1), (0->3), (2->0), (2->3))
 *   with CSR (u64 row_off, u64 col_idx), CSC (u64 col_off, u16 row_idx),
 *   COO (u16 src, u64 tgt, u64 explicit edge_ids, ORDER_SRC_TGT),
 *   and FLOAT64 edge attr "weight"
 * - Secondary Index 0 "idx_age" on Domain 0 attr 0
 * - Footer metadata: ("author", "old"), ("author", "impulse"), ("format", "v11")
 */
static buf_t build_rich_v11_snapshot(size_t* out_csr_row_off_pos, size_t* out_csr_col_idx_pos) {
    buf_t b;
    memset(&b, 0, sizeof(b));

    /* Reserve Page 0 Header (4096B) */
    buf_append_zeros(&b, 4096U);

    /* String table pool */
    const char pool[] =
        "\0"               /* 0: "" */
        "User\0"           /* 1 */
        "Item\0"           /* 6 */
        "age\0"            /* 11 */
        "handle\0"         /* 15 */
        "active\0"         /* 22 */
        "price\0"          /* 29 */
        "BOUGHT\0"         /* 35 */
        "weight\0"         /* 42 */
        "idx_age\0";       /* 49 */
    uint32_t pool_len = (uint32_t)(sizeof(pool) - 1U);
    uint8_t u32_tmp[4];
    put_u32_le(u32_tmp, pool_len);
    buf_append(&b, u32_tmp, 4U);
    buf_append(&b, pool, pool_len);
    buf_align(&b, 128U);

    /* Record directory placeholders */
    size_t dom0_pos = b.size;
    buf_append_zeros(&b, 32U);
    size_t dom0_attr0_pos = b.size;
    buf_append_zeros(&b, 44U);
    size_t dom0_attr1_pos = b.size;
    buf_append_zeros(&b, 44U);

    size_t dom1_pos = b.size;
    buf_append_zeros(&b, 32U);
    size_t dom1_attr0_pos = b.size;
    buf_append_zeros(&b, 44U);
    size_t dom1_attr1_pos = b.size;
    buf_append_zeros(&b, 44U);
    buf_align(&b, 128U);

    size_t rel0_pos = b.size;
    buf_append_zeros(&b, 192U);
    size_t rel0_attr0_pos = b.size;
    buf_append_zeros(&b, 44U);
    buf_align(&b, 128U);

    size_t idx0_pos = b.size;
    buf_append_zeros(&b, 64U);
    buf_align(&b, 128U);

    /* --- Payloads (all 128B aligned) --- */

    /* Domain 0 Attr 0: nullable INT32 "age" (3 rows: 25, NULL, 40) */
    buf_align(&b, 128U);
    uint64_t age_off = (uint64_t)b.size;
    uint8_t bm_block[128];
    memset(bm_block, 0, sizeof(bm_block));
    put_u64_le(bm_block, 0x05ULL); /* bits 0 and 2 valid, bit 1 NULL */
    buf_append(&b, bm_block, sizeof(bm_block));
    int32_t ages[3] = { 25, 0, 40 };
    buf_append(&b, ages, sizeof(ages));
    uint64_t age_bytes = 128ULL + sizeof(ages);

    /* Domain 0 Attr 1: var-string "handle" (3 rows: "ada", "", "linus") using 64-bit offsets */
    buf_align(&b, 128U);
    uint64_t handle_off_off = (uint64_t)b.size;
    uint64_t handle_offs[4] = { 0ULL, 3ULL, 3ULL, 8ULL };
    buf_append(&b, handle_offs, sizeof(handle_offs));
    buf_align(&b, 128U);
    uint64_t handle_data_off = (uint64_t)b.size;
    const char handle_data[8] = { 'a', 'd', 'a', 'l', 'i', 'n', 'u', 's' };
    buf_append(&b, handle_data, sizeof(handle_data));

    /* Domain 1 Attr 0: BOOL_BITPACK "active" (4 rows, dim=1 -> 1 uint64_t word = 8 bytes: 0b1010) */
    buf_align(&b, 128U);
    uint64_t active_off = (uint64_t)b.size;
    uint8_t active_word[8];
    memset(active_word, 0, sizeof(active_word));
    put_u64_le(active_word, 0x0AULL);
    buf_append(&b, active_word, sizeof(active_word));

    /* Domain 1 Attr 1: DECIMAL64 "price" (4 rows, scale=2, precision=10) */
    buf_align(&b, 128U);
    uint64_t price_off = (uint64_t)b.size;
    int64_t prices[4] = { 1050, 2500, 999, 4200 };
    buf_append(&b, prices, sizeof(prices));

    /* Relation 0 CSR: u64 row_offsets[4] = {0, 2, 2, 4}, u64 col_indices[4] = {1, 3, 0, 3} */
    buf_align(&b, 128U);
    uint64_t csr_row_off = (uint64_t)b.size;
    if (out_csr_row_off_pos) *out_csr_row_off_pos = b.size;
    uint64_t csr_rows[4] = { 0ULL, 2ULL, 2ULL, 4ULL };
    buf_append(&b, csr_rows, sizeof(csr_rows));

    buf_align(&b, 128U);
    uint64_t csr_col_off = (uint64_t)b.size;
    if (out_csr_col_idx_pos) *out_csr_col_idx_pos = b.size;
    uint64_t csr_cols[4] = { 1ULL, 3ULL, 0ULL, 3ULL };
    buf_append(&b, csr_cols, sizeof(csr_cols));

    /* Relation 0 CSC: u64 col_offsets[5] = {0, 1, 2, 2, 4}, u16 row_indices[4] = {2, 0, 0, 2} */
    buf_align(&b, 128U);
    uint64_t csc_row_off = (uint64_t)b.size;
    uint64_t csc_cols[5] = { 0ULL, 1ULL, 2ULL, 2ULL, 4ULL };
    buf_append(&b, csc_cols, sizeof(csc_cols));

    buf_align(&b, 128U);
    uint64_t csc_col_off = (uint64_t)b.size;
    uint16_t csc_rows[4] = { 2U, 0U, 0U, 2U };
    buf_append(&b, csc_rows, sizeof(csc_rows));

    /* Relation 0 COO: u16 src[4], u64 tgt[4], u64 edge_ids[4] */
    buf_align(&b, 128U);
    uint64_t coo_src_off = (uint64_t)b.size;
    uint16_t coo_src[4] = { 0U, 0U, 2U, 2U };
    buf_append(&b, coo_src, sizeof(coo_src));

    buf_align(&b, 128U);
    uint64_t coo_tgt_off = (uint64_t)b.size;
    uint64_t coo_tgt[4] = { 1ULL, 3ULL, 0ULL, 3ULL };
    buf_append(&b, coo_tgt, sizeof(coo_tgt));

    buf_align(&b, 128U);
    uint64_t coo_eid_off = (uint64_t)b.size;
    uint64_t coo_eids[4] = { 0ULL, 1ULL, 2ULL, 3ULL };
    buf_append(&b, coo_eids, sizeof(coo_eids));

    /* Relation 0 Edge Attr 0: FLOAT64 "weight" (4 edges) */
    buf_align(&b, 128U);
    uint64_t weight_off = (uint64_t)b.size;
    double weights[4] = { 1.5, 2.25, 3.75, 4.0 };
    buf_append(&b, weights, sizeof(weights));

    /* Secondary Index 0 payload */
    buf_align(&b, 128U);
    uint64_t idx_data_off = (uint64_t)b.size;
    uint32_t idx_payload[4] = { 0U, 2U, 1U, 0U };
    buf_append(&b, idx_payload, sizeof(idx_payload));

    /* Footer Metadata Block + 16B Footer Trailer */
    size_t footer_start = b.size;
    put_u32_le(u32_tmp, 3U);
    buf_append(&b, u32_tmp, 4U);

    const char* keys[3] = { "author", "format", "author" };
    const char* vals[3] = { "old",    "v11",    "impulse" };
    for (int i = 0; i < 3; ++i) {
        uint8_t kl[2];
        uint8_t vl[4];
        uint16_t klen = (uint16_t)strlen(keys[i]);
        uint32_t vlen = (uint32_t)strlen(vals[i]);
        put_u16_le(kl, klen);
        put_u32_le(vl, vlen);
        buf_append(&b, kl, 2U);
        buf_append(&b, keys[i], klen);
        buf_append(&b, vl, 4U);
        buf_append(&b, vals[i], vlen);
    }

    uint64_t footer_len = (uint64_t)(b.size - footer_start) + 16ULL;
    uint8_t trailer[16];
    put_u64_le(trailer + 0x00, footer_len);
    put_u32_le(trailer + 0x08, NANOIMPS_MIN_SPEC_VERSION);
    put_u32_le(trailer + 0x0C, NANOIMPS_MAGIC);
    buf_append(&b, trailer, 16U);

    /* --- Backfill Header & Directory Entries --- */
    write_v11_header(b.data, NANOIMPS_MIN_SPEC_VERSION, 2U, 1U, 1U, 0ULL);

    /* Domain 0 */
    uint8_t* p = b.data + dom0_pos;
    put_u16_le(p + 0x00, 0U);
    p[0x02] = NANOIMPS_KEY_UINT32;
    p[0x03] = 2U; /* dense_id_width = 2B */
    put_u32_le(p + 0x04, 1U); /* "User" */
    put_u64_le(p + 0x08, 3ULL);
    put_u16_le(p + 0x10, 2U);
    put_u16_le(p + 0x12, 0xFFFFU);

    /* Domain 0 Attr 0: nullable INT32 "age" */
    p = b.data + dom0_attr0_pos;
    put_u32_le(p + 0x00, 11U); /* "age" */
    p[0x04] = (uint8_t)(NANOIMPS_ATTR_INT32 | 0x80U);
    put_u32_le(p + 0x08, 1U);
    put_u64_le(p + 0x0C, age_off);
    put_u64_le(p + 0x14, age_bytes);

    /* Domain 0 Attr 1: var-string "handle" (64-bit offsets) */
    p = b.data + dom0_attr1_pos;
    put_u32_le(p + 0x00, 15U); /* "handle" */
    p[0x04] = NANOIMPS_ATTR_STRING;
    p[0x05] = 0x01U; /* 64-bit offsets */
    put_u32_le(p + 0x08, 0U);
    put_u64_le(p + 0x0C, handle_data_off);
    put_u64_le(p + 0x14, sizeof(handle_data));
    put_u64_le(p + 0x1C, handle_off_off);
    put_u64_le(p + 0x24, sizeof(handle_offs));

    /* Domain 1 */
    p = b.data + dom1_pos;
    put_u16_le(p + 0x00, 1U);
    p[0x02] = NANOIMPS_KEY_UINT64;
    p[0x03] = 8U; /* dense_id_width = 8B */
    put_u32_le(p + 0x04, 6U); /* "Item" */
    put_u64_le(p + 0x08, 4ULL);
    put_u16_le(p + 0x10, 2U);
    put_u16_le(p + 0x12, 0xFFFFU);

    /* Domain 1 Attr 0: BOOL_BITPACK "active" */
    p = b.data + dom1_attr0_pos;
    put_u32_le(p + 0x00, 22U); /* "active" */
    p[0x04] = NANOIMPS_ATTR_BOOL_BITPACK;
    put_u32_le(p + 0x08, 1U);
    put_u64_le(p + 0x0C, active_off);
    put_u64_le(p + 0x14, 8ULL);

    /* Domain 1 Attr 1: DECIMAL64 "price" (scale=2, precision=10) */
    p = b.data + dom1_attr1_pos;
    put_u32_le(p + 0x00, 29U); /* "price" */
    p[0x04] = NANOIMPS_ATTR_DECIMAL64;
    p[0x05] = 2U;
    put_u16_le(p + 0x06, 10U);
    put_u32_le(p + 0x08, 1U);
    put_u64_le(p + 0x0C, price_off);
    put_u64_le(p + 0x14, sizeof(prices));

    /* Relation 0 */
    p = b.data + rel0_pos;
    put_u16_le(p + 0x00, 0U);
    put_u16_le(p + 0x02, 0U); /* User */
    put_u16_le(p + 0x04, 1U); /* Item */
    p[0x06] = NANOIMPS_ENC_RAW_UINT32;
    p[0x07] = 4U; /* fallback node width */
    p[0x08] = 8U; /* edge_index_width = 8B */
    put_u32_le(p + 0x0C, 35U); /* "BOUGHT" */
    put_u64_le(p + 0x10, 3ULL);
    put_u64_le(p + 0x18, 4ULL);
    put_u64_le(p + 0x20, NANOIMPS_REL_FEAT_INCLUDE_CSC | NANOIMPS_REL_FEAT_WEIGHTED |
                         NANOIMPS_REL_FEAT_HAS_COO | NANOIMPS_REL_FEAT_COO_EXPLICIT_EIDS);
    put_u64_le(p + 0x28, csr_row_off);
    put_u64_le(p + 0x30, sizeof(csr_rows));
    put_u64_le(p + 0x38, csr_col_off);
    put_u64_le(p + 0x40, sizeof(csr_cols));
    put_u64_le(p + 0x48, csc_row_off);
    put_u64_le(p + 0x50, sizeof(csc_cols));
    put_u64_le(p + 0x58, csc_col_off);
    put_u64_le(p + 0x60, sizeof(csc_rows));
    put_u16_le(p + 0x68, 1U);
    put_u64_le(p + 0x80, coo_src_off);
    put_u64_le(p + 0x88, sizeof(coo_src));
    put_u64_le(p + 0x90, coo_tgt_off);
    put_u64_le(p + 0x98, sizeof(coo_tgt));
    put_u64_le(p + 0xA0, coo_eid_off);
    put_u64_le(p + 0xA8, sizeof(coo_eids));
    p[0xB0] = NANOIMPS_COO_ORDER_SRC_TGT;

    /* Relation 0 Attr 0: FLOAT64 "weight" */
    p = b.data + rel0_attr0_pos;
    put_u32_le(p + 0x00, 42U); /* "weight" */
    p[0x04] = NANOIMPS_ATTR_FLOAT64;
    put_u32_le(p + 0x08, 1U);
    put_u64_le(p + 0x0C, weight_off);
    put_u64_le(p + 0x14, sizeof(weights));

    /* Secondary Index 0 */
    p = b.data + idx0_pos;
    put_u32_le(p + 0x00, 0U);
    put_u16_le(p + 0x04, 0U);
    put_u16_le(p + 0x06, 0xFFFFU);
    put_u16_le(p + 0x08, 0U);
    p[0x0A] = NANOIMPS_INDEX_PERMUTATION;
    put_u32_le(p + 0x0C, 49U); /* "idx_age" */
    put_u64_le(p + 0x10, idx_data_off);
    put_u64_le(p + 0x18, sizeof(idx_payload));

    return b;
}

/* --- Test Cases ---------------------------------------------------------- */

static void test_rich_v11_roundtrip(void) {
    buf_t b = build_rich_v11_snapshot(NULL, NULL);
    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;

    nanoimps_status_t st = nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err);
    EXPECT_EQ_U64(st, NANOIMPS_OK);
    EXPECT_TRUE(snap != NULL);

    nanoimps_header_t hdr;
    EXPECT_EQ_U64(nanoimps_header(snap, &hdr), NANOIMPS_OK);
    EXPECT_EQ_U64(hdr.version, NANOIMPS_MIN_SPEC_VERSION);
    EXPECT_EQ_U64(hdr.domain_count, 2U);
    EXPECT_EQ_U64(hdr.relation_count, 1U);
    EXPECT_EQ_U64(hdr.index_count, 1U);
    EXPECT_EQ_U64(hdr.file_size, b.size);

    /* Domains */
    EXPECT_EQ_U64(nanoimps_find_domain(snap, "User"), 0);
    EXPECT_EQ_U64(nanoimps_find_domain(snap, "Item"), 1);
    EXPECT_TRUE(nanoimps_find_domain(snap, "Missing") == -1);

    const nanoimps_domain_t* d0 = nanoimps_domain(snap, 0);
    EXPECT_TRUE(d0 != NULL);
    EXPECT_STR_EQ(d0->name, "User");
    EXPECT_EQ_U64(d0->node_count, 3U);
    EXPECT_EQ_U64(d0->dense_id_width, 2U);

    /* Nullable INT32 attr "age" */
    const nanoimps_attr_view_t* age = nanoimps_find_domain_attr(snap, 0, "age");
    EXPECT_TRUE(age != NULL);
    EXPECT_TRUE(age->is_nullable);
    EXPECT_EQ_U64(age->type_code, NANOIMPS_ATTR_INT32);
    EXPECT_TRUE(nanoimps_attr_is_valid(age, 0));
    EXPECT_TRUE(!nanoimps_attr_is_valid(age, 1));
    EXPECT_TRUE(nanoimps_attr_is_valid(age, 2));
    const int32_t* age_vals = (const int32_t*)age->data;
    EXPECT_EQ_U64(age_vals[0], 25);
    EXPECT_EQ_U64(age_vals[2], 40);

    /* 64-bit var-string attr "handle" */
    const nanoimps_attr_view_t* handle = nanoimps_find_domain_attr(snap, 0, "handle");
    EXPECT_TRUE(handle != NULL);
    EXPECT_TRUE(handle->offsets_64bit);
    const uint64_t* hoffs = (const uint64_t*)handle->offsets;
    EXPECT_EQ_U64(hoffs[0], 0U);
    EXPECT_EQ_U64(hoffs[1], 3U);
    EXPECT_EQ_U64(hoffs[2], 3U);
    EXPECT_EQ_U64(hoffs[3], 8U);
    EXPECT_TRUE(memcmp((const char*)handle->data + hoffs[2], "linus", 5U) == 0);

    /* DECIMAL64 attr "price" */
    const nanoimps_attr_view_t* price = nanoimps_find_domain_attr(snap, 1, "price");
    EXPECT_TRUE(price != NULL);
    EXPECT_EQ_U64(price->decimal_scale, 2U);
    EXPECT_EQ_U64(price->decimal_precision, 10U);
    EXPECT_EQ_U64(((const int64_t*)price->data)[3], 4200);

    /* Relation CSR / CSC / COO */
    EXPECT_EQ_U64(nanoimps_find_relation(snap, "BOUGHT"), 0);
    const nanoimps_relation_t* rel = nanoimps_relation(snap, 0);
    EXPECT_TRUE(rel != NULL);
    EXPECT_EQ_U64(rel->src_node_width, 2U);
    EXPECT_EQ_U64(rel->tgt_node_width, 8U);
    EXPECT_EQ_U64(rel->edge_index_width, 8U);
    EXPECT_TRUE(rel->has_csr && rel->has_csc && rel->has_coo);

    nanoimps_csr_view_t csr;
    EXPECT_EQ_U64(nanoimps_relation_csr(snap, 0, &csr), NANOIMPS_OK);
    EXPECT_EQ_U64(csr.num_rows, 3U);
    EXPECT_EQ_U64(csr.num_cols, 4U);
    EXPECT_EQ_U64(csr.nnz, 4U);
    uint64_t s = 0, e = 0;
    EXPECT_TRUE(nanoimps_csr_row_range(&csr, 0, &s, &e));
    EXPECT_EQ_U64(s, 0U);
    EXPECT_EQ_U64(e, 2U);
    EXPECT_EQ_U64(nanoimps_read_id(csr.col_indices, csr.col_idx_width, 0), 1U);
    EXPECT_EQ_U64(nanoimps_read_id(csr.col_indices, csr.col_idx_width, 1), 3U);

    nanoimps_csc_view_t csc;
    EXPECT_EQ_U64(nanoimps_relation_csc(snap, 0, &csc), NANOIMPS_OK);
    EXPECT_TRUE(nanoimps_csc_col_range(&csc, 3, &s, &e));
    EXPECT_EQ_U64(s, 2U);
    EXPECT_EQ_U64(e, 4U);
    EXPECT_EQ_U64(nanoimps_read_id(csc.row_indices, csc.row_idx_width, 2), 0U);
    EXPECT_EQ_U64(nanoimps_read_id(csc.row_indices, csc.row_idx_width, 3), 2U);

    nanoimps_coo_view_t coo;
    EXPECT_EQ_U64(nanoimps_relation_coo(snap, 0, &coo), NANOIMPS_OK);
    EXPECT_EQ_U64(coo.order, NANOIMPS_COO_ORDER_SRC_TGT);
    EXPECT_TRUE(coo.edge_ids != NULL);
    EXPECT_EQ_U64(nanoimps_read_id(coo.src_indices, coo.src_width, 2), 2U);
    EXPECT_EQ_U64(nanoimps_read_id(coo.tgt_indices, coo.tgt_width, 2), 0U);
    EXPECT_EQ_U64(nanoimps_read_id(coo.edge_ids, coo.edge_id_width, 2), 2U);

    /* Edge weight */
    const nanoimps_attr_view_t* w = nanoimps_find_relation_attr(snap, 0, "weight");
    EXPECT_TRUE(w != NULL);
    EXPECT_TRUE(fabs(((const double*)w->data)[2] - 3.75) < 1e-12);

    /* Secondary index */
    EXPECT_EQ_U64(nanoimps_index_count(snap), 1U);
    const nanoimps_index_view_t* idx = nanoimps_index(snap, 0);
    EXPECT_TRUE(idx != NULL);
    EXPECT_STR_EQ(idx->name, "idx_age");
    EXPECT_EQ_U64(((const uint32_t*)idx->data)[1], 2U);

    /* Footer metadata (deduplicated last-write-wins, sorted) */
    EXPECT_EQ_U64(nanoimps_metadata_count(snap), 2U);
    EXPECT_STR_EQ(nanoimps_metadata_find(snap, "author"), "impulse");
    EXPECT_STR_EQ(nanoimps_metadata_find(snap, "format"), "v11");
    EXPECT_TRUE(nanoimps_metadata_find(snap, "nope") == NULL);

    nanoimps_close(snap);
    free(b.data);
}

static void test_default_open_skips_edge_scan_vs_verify_data(void) {
    size_t csr_row_pos = 0, csr_col_pos = 0;
    buf_t b = build_rich_v11_snapshot(&csr_row_pos, &csr_col_pos);

    /* Corrupt target node ID 0 to 999 (>= tgt_node_count 4) */
    put_u64_le(b.data + csr_col_pos, 999ULL);

    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;

    /* Default open is O(metadata): MUST succeed without touching topology pages */
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err), NANOIMPS_OK);
    nanoimps_close(snap);

    /* Opt-in NANOIMPS_OPEN_VERIFY_DATA MUST catch the out-of-range node ID */
    snap = NULL;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(snap == NULL);

    /* Restore col_idx, corrupt CSR row_offsets monotonicity */
    put_u64_le(b.data + csr_col_pos, 1ULL);
    put_u64_le(b.data + csr_row_pos + 16U, 1ULL); /* {0, 2, 1, 4} -> non-monotonic */

    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err), NANOIMPS_OK);
    nanoimps_close(snap);

    snap = NULL;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(snap == NULL);

    free(b.data);
}

static void test_rejects_v09_v10_and_bad_headers(void) {
    buf_t b = build_rich_v11_snapshot(NULL, NULL);
    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;

    /* v0.9 rejected */
    write_v11_header(b.data, 0x0009U, 2U, 1U, 1U, 0ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_UNSUPPORTED_VERSION);

    /* v0.10 rejected */
    write_v11_header(b.data, 0x000AU, 2U, 1U, 1U, 0ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_UNSUPPORTED_VERSION);

    /* v0.12 (unknown future) rejected */
    write_v11_header(b.data, 0x000CU, 2U, 1U, 1U, 0ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_UNSUPPORTED_VERSION);

    /* Unsupported global feature */
    write_v11_header(b.data, 0x000BU, 2U, 1U, 1U, 1ULL << 40);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_UNSUPPORTED_GLOBAL_FEATURE);

    /* Corrupt CRC-16 */
    write_v11_header(b.data, 0x000BU, 2U, 1U, 1U, 0ULL);
    b.data[0x3E] ^= 0xFFU;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_CORRUPT_CHECKSUM);

    /* Bad magic */
    b.data[0] = 'X';
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_MAGIC);

    /* Truncated < 4096 */
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, 128U, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_IO_FAILURE);

    /* NULL arguments */
    EXPECT_EQ_U64(nanoimps_open_buffer(NULL, 4096U, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);

    free(b.data);
}

static void test_utf8_and_string_table_rejection(void) {
    buf_t b = build_rich_v11_snapshot(NULL, NULL);
    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;

    /* Inject invalid UTF-8 (overlong 0xC0 0xAF) into "User" at offset 4096 + 4 + 1 */
    b.data[4096U + 4U + 1U] = 0xC0U;
    b.data[4096U + 4U + 2U] = 0xAFU;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);

    /* Inject UTF-16 surrogate 0xED 0xA0 0x80 */
    b.data[4096U + 4U + 1U] = 0xEDU;
    b.data[4096U + 4U + 2U] = 0xA0U;
    b.data[4096U + 4U + 3U] = 0x80U;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);

    /* Missing leading NUL byte in string pool */
    b.data[4096U + 4U] = 'A';
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);

    free(b.data);
}

static void test_virtual_relation_cycle_rejection(void) {
    buf_t b;
    memset(&b, 0, sizeof(b));
    buf_append_zeros(&b, 4096U);

    const char pool[] = "\0V0\0V1\0";
    uint32_t pool_len = (uint32_t)(sizeof(pool) - 1U);
    uint8_t u32_tmp[4];
    put_u32_le(u32_tmp, pool_len);
    buf_append(&b, u32_tmp, 4U);
    buf_append(&b, pool, pool_len);
    buf_align(&b, 128U);

    /* 0 domains, 2 virtual relations forming cycle 0 -> 1 -> 0 */
    size_t r0 = b.size;
    buf_append_zeros(&b, 192U);
    size_t r1 = b.size;
    buf_append_zeros(&b, 192U);
    buf_align(&b, 128U);

    write_v11_header(b.data, 0x000BU, 0U, 2U, 0U, 0ULL);

    /* Rel 0 -> child 1 */
    uint8_t* p = b.data + r0;
    put_u16_le(p + 0x00, 0U);
    put_u32_le(p + 0x0C, 1U);
    put_u64_le(p + 0x20, NANOIMPS_REL_FEAT_VIRTUAL);
    put_u16_le(p + 0x6A, 1U); /* comp_count = 1 */
    put_u16_le(p + 0x6C, 1U); /* child = 1 */

    /* Rel 1 -> child 0 */
    p = b.data + r1;
    put_u16_le(p + 0x00, 1U);
    put_u32_le(p + 0x0C, 4U);
    put_u64_le(p + 0x20, NANOIMPS_REL_FEAT_VIRTUAL);
    put_u16_le(p + 0x6A, 1U);
    put_u16_le(p + 0x6C, 0U);

    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);
    EXPECT_TRUE(snap == NULL);

    free(b.data);
}

static void test_p1_regressions(void) {
    /* 1. H1: Unaligned buffer open (+1 byte shift) under UBSan/alignment sanitizer */
    buf_t b = build_rich_v11_snapshot(NULL, NULL);
    uint8_t* unaligned_alloc = (uint8_t*)malloc(b.size + 3U);
    EXPECT_TRUE(unaligned_alloc != NULL);
    uint8_t* unaligned = unaligned_alloc + 1U;
    memcpy(unaligned, b.data, b.size);

    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;
    EXPECT_EQ_U64(nanoimps_open_buffer(unaligned, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err), NANOIMPS_OK);
    nanoimps_csr_view_t csr;
    EXPECT_EQ_U64(nanoimps_relation_csr(snap, 0, &csr), NANOIMPS_OK);
    uint64_t s = 0, e = 0;
    EXPECT_TRUE(nanoimps_csr_row_range(&csr, 0, &s, &e));
    EXPECT_EQ_U64(s, 0U);
    EXPECT_EQ_U64(e, 2U);
    EXPECT_EQ_U64(nanoimps_read_id(csr.col_indices, csr.col_idx_width, 1), 3U);
    const nanoimps_attr_view_t* age = nanoimps_find_domain_attr(snap, 0, "age");
    EXPECT_TRUE(nanoimps_attr_is_valid(age, 0));
    EXPECT_TRUE(!nanoimps_attr_is_valid(age, 1));
    nanoimps_close(snap);
    free(unaligned_alloc);

    /* Locate directory offsets in build_rich_v11_snapshot:
       string table at 4096 (4 + 57 = 61 -> aligned 128 => dom0 at 4224)
       dom0 (32 + 2*44 = 120), dom1 at 4344 (32 + 2*44 = 120 -> 4464 -> aligned 128 => rel0 at 4480) */
    const size_t dom0_pos = 4224U;
    const size_t dom1_attr0_pos = 4344U + 32U;
    const size_t rel0_pos = 4480U;

    /* 2. M3: Non-RAW encoding_id (SIMDCOMP, DELTA_VBYTE, 0xFF) rejected */
    snap = NULL;
    b.data[rel0_pos + 0x06] = NANOIMPS_ENC_SIMDCOMP;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE);
    b.data[rel0_pos + 0x06] = NANOIMPS_ENC_DELTA_VBYTE;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE);
    b.data[rel0_pos + 0x06] = 0xFFU;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE);
    b.data[rel0_pos + 0x06] = NANOIMPS_ENC_RAW_UINT32;

    /* 3. H2: Non-sequential domain_id and relation_id rejected */
    put_u16_le(b.data + dom0_pos + 0x00, 1U);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);
    put_u16_le(b.data + dom0_pos + 0x00, 0U);

    put_u16_le(b.data + rel0_pos + 0x00, 2U);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);
    put_u16_le(b.data + rel0_pos + 0x00, 0U);

    /* 4. M2: rel_nodes != src_domain.node_count rejected */
    put_u64_le(b.data + rel0_pos + 0x10, 2ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);
    put_u64_le(b.data + rel0_pos + 0x10, 3ULL);

    /* 5. M6: BOOL_BITPACK < 8 bytes (1 uint64_t word) rejected */
    put_u64_le(b.data + dom1_attr0_pos + 0x14, 1ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_BUFFER_OVERFLOW);
    put_u64_le(b.data + dom1_attr0_pos + 0x14, 8ULL);

    /* 6. M5: FOOTER_CATALOG with invalid trailer version rejected */
    write_v11_header(b.data, NANOIMPS_MIN_SPEC_VERSION, 2U, 1U, 1U, NANOIMPS_GLOBAL_FEAT_FOOTER_CATALOG);
    put_u32_le(b.data + b.size - 8U, 0x000AU); /* wrong spec_version in trailer */
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_BUFFER_OVERFLOW);
    put_u32_le(b.data + b.size - 8U, NANOIMPS_MIN_SPEC_VERSION);
    write_v11_header(b.data, NANOIMPS_MIN_SPEC_VERSION, 2U, 1U, 1U, 0ULL);

    /* 7. L5: Zero-byte section with offset < 4096 rejected */
    uint64_t orig_eid_off = 0, orig_eid_bytes = 0;
    memcpy(&orig_eid_off, b.data + rel0_pos + 0xA0, 8U);
    memcpy(&orig_eid_bytes, b.data + rel0_pos + 0xA8, 8U);
    put_u64_le(b.data + rel0_pos + 0xA0, 128ULL);
    put_u64_le(b.data + rel0_pos + 0xA8, 0ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_BUFFER_OVERFLOW);
    memcpy(b.data + rel0_pos + 0xA0, &orig_eid_off, 8U);
    memcpy(b.data + rel0_pos + 0xA8, &orig_eid_bytes, 8U);

    /* Confirm restored snapshot still opens cleanly */
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err), NANOIMPS_OK);
    nanoimps_close(snap);
    free(b.data);
}

static void test_csc_edge_ids_and_coo_explicit_eids_hardening(void) {
    buf_t b = build_rich_v11_snapshot(NULL, NULL);
    const size_t rel0_pos = 4480U;
    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;

    /* 1. Append a valid 128B-aligned CSC edge_ids section (4 edges * 8B = 32B, since edge_index_width=8) */
    buf_align(&b, 128U);
    const uint64_t csc_eid_off = (uint64_t)b.size;
    const uint64_t valid_csc_eids[4] = {0ULL, 2ULL, 1ULL, 3ULL};
    buf_append(&b, valid_csc_eids, sizeof(valid_csc_eids));
    buf_align(&b, 128U);

    uint64_t orig_feats = 0ULL;
    memcpy(&orig_feats, b.data + rel0_pos + 0x20, 8U);
    put_u64_le(b.data + rel0_pos + 0x20, orig_feats | NANOIMPS_REL_FEAT_CSC_EDGE_IDS);
    put_u64_le(b.data + rel0_pos + 0xB8, csc_eid_off);

    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err), NANOIMPS_OK);
    nanoimps_csc_view_t csc;
    EXPECT_EQ_U64(nanoimps_relation_csc(snap, 0, &csc), NANOIMPS_OK);
    EXPECT_TRUE(csc.edge_ids != NULL);
    EXPECT_EQ_U64(csc.edge_ids_bytes, 32ULL);
    EXPECT_EQ_U64(nanoimps_read_id(csc.edge_ids, csc.col_ptr_width, 0), 0ULL);
    EXPECT_EQ_U64(nanoimps_read_id(csc.edge_ids, csc.col_ptr_width, 1), 2ULL);
    EXPECT_EQ_U64(nanoimps_read_id(csc.edge_ids, csc.col_ptr_width, 2), 1ULL);
    EXPECT_EQ_U64(nanoimps_read_id(csc.edge_ids, csc.col_ptr_width, 3), 3ULL);
    nanoimps_close(snap);

    /* 2. Bad CSC edge_id >= edge_count rejected under VERIFY_DATA, allowed under DEFAULT */
    put_u64_le(b.data + csc_eid_off + 8U, 4ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err), NANOIMPS_OK);
    nanoimps_close(snap);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);
    put_u64_le(b.data + csc_eid_off + 8U, 2ULL);

    /* 3. Unaligned csc_edge_id_offset rejected */
    put_u64_le(b.data + rel0_pos + 0xB8, csc_eid_off + 4ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE);

    /* 4. OOB csc_edge_id_offset rejected */
    put_u64_le(b.data + rel0_pos + 0xB8, (uint64_t)b.size);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_BUFFER_OVERFLOW);
    put_u64_le(b.data + rel0_pos + 0xB8, csc_eid_off);

    /* 5. COO_EXPLICIT_EIDS flag set with edge_count > 0 and coo_eid_off == 0 rejected */
    uint64_t orig_coo_eid_off = 0ULL, orig_coo_eid_bytes = 0ULL;
    memcpy(&orig_coo_eid_off, b.data + rel0_pos + 0xA0, 8U);
    memcpy(&orig_coo_eid_bytes, b.data + rel0_pos + 0xA8, 8U);
    put_u64_le(b.data + rel0_pos + 0x20, orig_feats | NANOIMPS_REL_FEAT_COO_EXPLICIT_EIDS | NANOIMPS_REL_FEAT_CSC_EDGE_IDS);
    put_u64_le(b.data + rel0_pos + 0xA0, 0ULL);
    put_u64_le(b.data + rel0_pos + 0xA8, 0ULL);
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err),
                  NANOIMPS_ERR_INVALID_ARGUMENT);
    memcpy(b.data + rel0_pos + 0xA0, &orig_coo_eid_off, 8U);
    memcpy(b.data + rel0_pos + 0xA8, &orig_coo_eid_bytes, 8U);

    /* 6. Bad COO edge_id >= edge_count rejected under VERIFY_DATA */
    if (orig_coo_eid_off > 0ULL) {
        uint64_t saved_ceid = 0ULL;
        memcpy(&saved_ceid, b.data + orig_coo_eid_off, 8U);
        put_u64_le(b.data + orig_coo_eid_off, 99ULL);
        EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err),
                      NANOIMPS_ERR_INVALID_ARGUMENT);
        memcpy(b.data + orig_coo_eid_off, &saved_ceid, 8U);
    }

    free(b.data);
}

#ifndef NANOIMPS_NO_MMAP
static void test_mmap_file_open_roundtrip(void) {
    buf_t b = build_rich_v11_snapshot(NULL, NULL);
    const char* tmp_path = "test_nanoimps_tmp_v11.imps";

    FILE* f = fopen(tmp_path, "wb");
    EXPECT_TRUE(f != NULL);
    EXPECT_EQ_U64(fwrite(b.data, 1U, b.size, f), b.size);
    fclose(f);

    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;
    EXPECT_EQ_U64(nanoimps_open_file(tmp_path, NANOIMPS_OPEN_DEFAULT, &snap, &err), NANOIMPS_OK);
    EXPECT_EQ_U64(nanoimps_domain_count(snap), 2U);
    EXPECT_EQ_U64(nanoimps_relation_count(snap), 1U);
    nanoimps_close(snap);

    /* Also test prefetch + verify flags */
    snap = NULL;
    EXPECT_EQ_U64(nanoimps_open_file(tmp_path, NANOIMPS_OPEN_PREFETCH | NANOIMPS_OPEN_VERIFY_DATA, &snap, &err),
                  NANOIMPS_OK);
    nanoimps_close(snap);

    remove(tmp_path);
    free(b.data);
}
#endif

static void test_v012_api_version_flags_virtual_and_attr_helpers(void) {
    /* 1. Version macros and runtime string */
    EXPECT_STR_EQ(nanoimps_version_string(), NANOIMPS_VERSION_STRING);
    EXPECT_EQ_U64(NANOIMPS_VERSION_MAJOR, 0U);
    EXPECT_EQ_U64(NANOIMPS_VERSION_MINOR, 12U);
    EXPECT_EQ_U64(NANOIMPS_VERSION_PATCH, 0U);

    /* 2. Attr inline helpers on rich v0.11 snapshot */
    buf_t b = build_rich_v11_snapshot(NULL, NULL);
    nanoimps_snapshot_t* snap = NULL;
    nanoimps_error_t err;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_VERIFY_DATA, &snap, &err), NANOIMPS_OK);

    /* nanoimps_attr_str_at / bytes_at (64-bit offsets) */
    const nanoimps_attr_view_t* handle = nanoimps_find_domain_attr(snap, 0, "handle");
    const char* sptr = NULL;
    uint64_t slen = 0ULL;
    EXPECT_TRUE(nanoimps_attr_str_at(handle, 0, &sptr, &slen));
    EXPECT_EQ_U64(slen, 3U);
    EXPECT_TRUE(memcmp(sptr, "ada", 3U) == 0);
    EXPECT_TRUE(nanoimps_attr_str_at(handle, 1, &sptr, &slen));
    EXPECT_EQ_U64(slen, 0U);
    EXPECT_TRUE(nanoimps_attr_str_at(handle, 2, &sptr, &slen));
    EXPECT_EQ_U64(slen, 5U);
    EXPECT_TRUE(memcmp(sptr, "linus", 5U) == 0);
    EXPECT_TRUE(!nanoimps_attr_str_at(handle, 3, &sptr, &slen));

    /* nanoimps_attr_bool_at (BOOL_BITPACK 0x0A = 0b1010 -> false, true, false, true) */
    const nanoimps_attr_view_t* active = nanoimps_find_domain_attr(snap, 1, "active");
    bool bval = false;
    EXPECT_TRUE(nanoimps_attr_bool_at(active, 0, &bval) && !bval);
    EXPECT_TRUE(nanoimps_attr_bool_at(active, 1, &bval) && bval);
    EXPECT_TRUE(nanoimps_attr_bool_at(active, 2, &bval) && !bval);
    EXPECT_TRUE(nanoimps_attr_bool_at(active, 3, &bval) && bval);
    EXPECT_TRUE(!nanoimps_attr_bool_at(active, 4, &bval));

    /* Non-virtual relation returns NOT_FOUND for virtual_children */
    const uint16_t* kids = NULL;
    uint16_t kcnt = 0U;
    EXPECT_EQ_U64(nanoimps_relation_virtual_children(snap, 0, &kids, &kcnt), NANOIMPS_ERR_NOT_FOUND);
    EXPECT_TRUE(!nanoimps_relation_is_simple_undirected(nanoimps_relation(snap, 0)));

    nanoimps_close(snap);

    /* 3. SIMPLE_UNDIRECTED feature flag bitmask */
    const size_t rel0_pos = 4480U;
    uint64_t feats = 0ULL;
    memcpy(&feats, b.data + rel0_pos + 0x20, 8U);
    feats |= NANOIMPS_REL_FEAT_SIMPLE_UNDIRECTED;
    put_u64_le(b.data + rel0_pos + 0x20, feats);

    snap = NULL;
    EXPECT_EQ_U64(nanoimps_open_buffer(b.data, b.size, NANOIMPS_OPEN_DEFAULT, &snap, &err), NANOIMPS_OK);
    EXPECT_TRUE(nanoimps_relation_is_simple_undirected(nanoimps_relation(snap, 0)));
    nanoimps_close(snap);
    free(b.data);

    /* 4. Valid virtual relation children accessor (rel 0 = physical empty, rel 1 = virtual -> {0}) */
    buf_t vb;
    memset(&vb, 0, sizeof(vb));
    buf_append_zeros(&vb, 4096U);
    const char vpool[] = "\0P0\0V1\0";
    uint32_t vpool_len = (uint32_t)(sizeof(vpool) - 1U);
    uint8_t u32_tmp[4];
    put_u32_le(u32_tmp, vpool_len);
    buf_append(&vb, u32_tmp, 4U);
    buf_append(&vb, vpool, vpool_len);
    buf_align(&vb, 128U);

    size_t pr0 = vb.size;
    buf_append_zeros(&vb, 192U);
    size_t vr1 = vb.size;
    buf_append_zeros(&vb, 192U);
    buf_align(&vb, 128U);
    write_v11_header(vb.data, NANOIMPS_MIN_SPEC_VERSION, 0U, 2U, 0U, 0ULL);

    uint8_t* p = vb.data + pr0;
    put_u16_le(p + 0x00, 0U);
    put_u32_le(p + 0x0C, 1U); /* "P0" */
    p[0x06] = NANOIMPS_ENC_RAW_UINT32;

    p = vb.data + vr1;
    put_u16_le(p + 0x00, 1U);
    put_u32_le(p + 0x0C, 4U); /* "V1" */
    put_u64_le(p + 0x20, NANOIMPS_REL_FEAT_VIRTUAL);
    put_u16_le(p + 0x6A, 1U);
    put_u16_le(p + 0x6C, 0U);

    snap = NULL;
    EXPECT_EQ_U64(nanoimps_open_buffer(vb.data, vb.size, NANOIMPS_OPEN_DEFAULT, &snap, &err), NANOIMPS_OK);
    EXPECT_EQ_U64(nanoimps_relation_virtual_children(snap, 1, &kids, &kcnt), NANOIMPS_OK);
    EXPECT_EQ_U64(kcnt, 1U);
    EXPECT_EQ_U64(kids[0], 0U);
    nanoimps_close(snap);
    free(vb.data);
}

int main(void) {
    RUN_TEST(test_rich_v11_roundtrip);
    RUN_TEST(test_default_open_skips_edge_scan_vs_verify_data);
    RUN_TEST(test_rejects_v09_v10_and_bad_headers);
    RUN_TEST(test_utf8_and_string_table_rejection);
    RUN_TEST(test_virtual_relation_cycle_rejection);
    RUN_TEST(test_p1_regressions);
    RUN_TEST(test_csc_edge_ids_and_coo_explicit_eids_hardening);
    RUN_TEST(test_v012_api_version_flags_virtual_and_attr_helpers);
#ifndef NANOIMPS_NO_MMAP
    RUN_TEST(test_mmap_file_open_roundtrip);
#endif

    printf("\nSummary: %d tests run, %d failed.\n", g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
