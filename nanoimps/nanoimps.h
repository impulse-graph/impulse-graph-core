/**
 * @file nanoimps.h
 * @brief Standalone, zero-dependency ISO C99 reader for Impulse Binary Snapshot (.imps) v0.11+.
 *
 * Designed for drop-in vendoring (nanoimps.h + nanoimps.c) in C, C++, HPC,
 * SuiteSparse, and GraphBLAS projects.
 *
 * - Default open is strictly O(domains + relations + attrs + indexes + metadata):
 *   zero topology (CSR/CSC/COO) or attribute payload pages are touched on open.
 * - All topology and attribute payloads are exposed as zero-copy pointers into
 *   the underlying mmap'd file or caller-owned memory buffer.
 * - Define NANOIMPS_NO_MMAP before compiling nanoimps.c to omit OS file mapping
 *   (only nanoimps_open_buffer() is required).
 */

#ifndef NANOIMPS_H
#define NANOIMPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- Library Version ----------------------------------------------------- */

#define NANOIMPS_VERSION_MAJOR          0U
#define NANOIMPS_VERSION_MINOR          12U
#define NANOIMPS_VERSION_PATCH          0U
#define NANOIMPS_VERSION_STRING         "0.12.0"

/* --- Format Constants (Spec v0.11.0+) ------------------------------------ */

#define NANOIMPS_MAGIC                  0x494D5053U /* 'I' 'M' 'P' 'S' (LE) */
#define NANOIMPS_MIN_SPEC_VERSION       0x000BU     /* v0.11.0 */
#define NANOIMPS_HEADER_SIZE            4096U
#define NANOIMPS_SECTION_ALIGN          128U

/* Global Feature Flags (Header offset 0x16..0x1D) */
#define NANOIMPS_GLOBAL_FEAT_4KB_PAGE_ALIGNED  0x0000000000000001ULL
#define NANOIMPS_GLOBAL_FEAT_CRYPTO_SIGNED     0x0000000000000002ULL
#define NANOIMPS_GLOBAL_FEAT_FOOTER_CATALOG    0x0000000000000004ULL

/* Relation Section Feature Flags (Relation offset 0x20..0x27) */
#define NANOIMPS_REL_FEAT_INCLUDE_CSC          0x0000000000000001ULL
#define NANOIMPS_REL_FEAT_WEIGHTED             0x0000000000000002ULL
#define NANOIMPS_REL_FEAT_VIRTUAL              0x0000000000000004ULL
#define NANOIMPS_REL_CARDINALITY_MASK          0x0000000000000018ULL
#define NANOIMPS_REL_CARDINALITY_M_N           0x0000000000000000ULL
#define NANOIMPS_REL_CARDINALITY_M_1           0x0000000000000008ULL
#define NANOIMPS_REL_CARDINALITY_1_M           0x0000000000000010ULL
#define NANOIMPS_REL_CARDINALITY_1_1           0x0000000000000018ULL
#define NANOIMPS_REL_FEAT_HAS_COO              0x0000000000000100ULL
#define NANOIMPS_REL_FEAT_COO_EXPLICIT_EIDS    0x0000000000000200ULL
#define NANOIMPS_REL_FEAT_CSC_EDGE_IDS         0x0000000000000400ULL
#define NANOIMPS_REL_FEAT_CSR_SORTED           0x0000000000000800ULL
#define NANOIMPS_REL_FEAT_NO_SELF_LOOPS        0x0000000000001000ULL
#define NANOIMPS_REL_FEAT_SYMMETRIC            0x0000000000002000ULL
#define NANOIMPS_REL_FEAT_SIMPLE_UNDIRECTED \
    (NANOIMPS_REL_FEAT_CSR_SORTED | \
     NANOIMPS_REL_FEAT_NO_SELF_LOOPS | \
     NANOIMPS_REL_FEAT_SYMMETRIC)

/* Open Option Flags */
#define NANOIMPS_OPEN_DEFAULT           0x00000000U /* O(metadata) open; zero payload touches */
#define NANOIMPS_OPEN_VERIFY_DATA       0x00000001U /* Opt-in O(|V|+|E|) element-level validation */
#define NANOIMPS_OPEN_PREFETCH          0x00000002U /* Opt-in madvise(MADV_WILLNEED) on mmap */

/* --- Status & Error Reporting -------------------------------------------- */

typedef enum nanoimps_status {
    NANOIMPS_OK                             = 0,
    NANOIMPS_ERR_INVALID_MAGIC              = 1,
    NANOIMPS_ERR_UNSUPPORTED_VERSION        = 2,
    NANOIMPS_ERR_UNSUPPORTED_GLOBAL_FEATURE = 3,
    NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE= 4,
    NANOIMPS_ERR_CORRUPT_CHECKSUM           = 5,
    NANOIMPS_ERR_IO_FAILURE                 = 6,
    NANOIMPS_ERR_INVALID_ARGUMENT           = 7,
    NANOIMPS_ERR_SIGNATURE_MISMATCH         = 8,
    NANOIMPS_ERR_BUFFER_OVERFLOW            = 9,
    NANOIMPS_ERR_OOM                        = 10,
    NANOIMPS_ERR_NOT_FOUND                  = 11
} nanoimps_status_t;

typedef struct nanoimps_error {
    nanoimps_status_t code;
    char              message[256];
} nanoimps_error_t;

/* --- Format Enums -------------------------------------------------------- */

typedef enum nanoimps_key_type {
    NANOIMPS_KEY_INT8       = 1,
    NANOIMPS_KEY_INT16      = 2,
    NANOIMPS_KEY_INT32      = 3,
    NANOIMPS_KEY_INT64      = 4,
    NANOIMPS_KEY_UINT8      = 5,
    NANOIMPS_KEY_UINT16     = 6,
    NANOIMPS_KEY_UINT32     = 7,
    NANOIMPS_KEY_UINT64     = 8,
    NANOIMPS_KEY_FLOAT32    = 9,
    NANOIMPS_KEY_FLOAT64    = 10,
    NANOIMPS_KEY_VAR_STRING = 11,
    NANOIMPS_KEY_UUID128    = 12
} nanoimps_key_type_t;

typedef enum nanoimps_encoding {
    NANOIMPS_ENC_RAW_UINT32     = 0,
    NANOIMPS_ENC_DELTA_VBYTE    = 1,
    NANOIMPS_ENC_RAW_UINT16     = 2,
    NANOIMPS_ENC_HYBRID_16_32   = 3,
    NANOIMPS_ENC_SIMDCOMP       = 4,
    NANOIMPS_ENC_SLICED_ELLPACK = 5,
    NANOIMPS_ENC_TPU_BCOO       = 6,
    NANOIMPS_ENC_RAW_UINT64     = 7,
    NANOIMPS_ENC_ROARING_BITMAP = 8
} nanoimps_encoding_t;

typedef enum nanoimps_coo_order {
    NANOIMPS_COO_ORDER_UNSORTED = 0,
    NANOIMPS_COO_ORDER_SRC      = 1,
    NANOIMPS_COO_ORDER_SRC_TGT  = 2,
    NANOIMPS_COO_ORDER_TGT      = 3,
    NANOIMPS_COO_ORDER_TGT_SRC  = 4
} nanoimps_coo_order_t;

typedef enum nanoimps_attr_type {
    NANOIMPS_ATTR_INT8            = 0x01,
    NANOIMPS_ATTR_INT16           = 0x02,
    NANOIMPS_ATTR_INT32           = 0x03,
    NANOIMPS_ATTR_INT64           = 0x04,
    NANOIMPS_ATTR_FLOAT16         = 0x05,
    NANOIMPS_ATTR_FLOAT32         = 0x06,
    NANOIMPS_ATTR_FLOAT64         = 0x07,
    NANOIMPS_ATTR_TIMESTAMP_MS    = 0x08,
    NANOIMPS_ATTR_TIMESTAMP_NS    = 0x09,
    NANOIMPS_ATTR_FIXED_BYTES     = 0x0A,
    NANOIMPS_ATTR_STRING          = 0x0B,
    NANOIMPS_ATTR_BYTES           = 0x0C,
    NANOIMPS_ATTR_INTERVAL_SEC_32 = 0x0D,
    NANOIMPS_ATTR_INTERVAL_MS_64  = 0x0E,
    NANOIMPS_ATTR_BOOL_BITPACK    = 0x0F,
    NANOIMPS_ATTR_UINT8           = 0x11,
    NANOIMPS_ATTR_UINT16          = 0x12,
    NANOIMPS_ATTR_UINT32          = 0x13,
    NANOIMPS_ATTR_UINT64          = 0x14,
    NANOIMPS_ATTR_DECIMAL64       = 0x15
} nanoimps_attr_type_t;

typedef enum nanoimps_index_type {
    NANOIMPS_INDEX_NONE                 = 0,
    NANOIMPS_INDEX_PERMUTATION          = 1,
    NANOIMPS_INDEX_ZONE_MAP             = 2,
    NANOIMPS_INDEX_INVERTED_BITSET      = 3,
    NANOIMPS_INDEX_MINIMAL_PERFECT_HASH = 4,
    NANOIMPS_INDEX_TRIGRAM_3GRAM        = 5,
    NANOIMPS_INDEX_DOMAIN_SPLIT_BITSET  = 6,
    NANOIMPS_INDEX_TEMPORAL_INTERVAL    = 7
} nanoimps_index_type_t;

/* --- Public Snapshot & View Structures ----------------------------------- */

typedef struct nanoimps_snapshot nanoimps_snapshot_t;

typedef struct nanoimps_header {
    uint32_t magic;
    uint16_t version;
    uint32_t data_offset;
    uint16_t domain_count;
    uint16_t relation_count;
    uint16_t index_count;
    uint16_t header_checksum;
    uint64_t timestamp_ms;
    uint64_t required_features;
    uint64_t footer_directory_offset;
    uint64_t footer_directory_bytes;
    uint64_t file_size;
    uint8_t  snapshot_uuid[16];
} nanoimps_header_t;

typedef struct nanoimps_domain {
    uint16_t    domain_id;
    uint8_t     key_type;
    uint8_t     dense_id_width;   /* 2, 4, 8, or 0 (fallback to relation node_id_width) */
    uint16_t    attr_count;
    uint16_t    key_attr_index;   /* 0xFFFF if none */
    uint64_t    node_count;
    const char* name;             /* NUL-terminated UTF-8 pointer into snapshot string pool */
} nanoimps_domain_t;

typedef struct nanoimps_relation {
    uint16_t    relation_id;
    uint16_t    src_domain_id;
    uint16_t    tgt_domain_id;
    uint8_t     encoding_id;
    uint8_t     src_node_width;   /* Effective byte width: 2, 4, or 8 */
    uint8_t     tgt_node_width;   /* Effective byte width: 2, 4, or 8 */
    uint8_t     edge_index_width; /* Effective byte width: 4 or 8 */
    uint8_t     coo_order;        /* nanoimps_coo_order_t */
    uint16_t    attr_count;
    bool        has_csr;
    bool        has_csc;
    bool        has_coo;
    bool        is_virtual;
    bool        is_flat_forward;
    bool        is_flat_reverse;
    uint64_t    src_node_count;
    uint64_t    tgt_node_count;
    uint64_t    edge_count;
    uint64_t    section_features;
    const char* name;             /* NUL-terminated UTF-8 pointer into snapshot string pool */
} nanoimps_relation_t;

typedef struct nanoimps_csr_view {
    const void* row_offsets;       /* NULL if is_flat or empty; element width = row_ptr_width */
    uint64_t    row_offsets_bytes;
    const void* col_indices;       /* Element width = col_idx_width */
    uint64_t    col_indices_bytes;
    uint64_t    num_rows;          /* Source node count */
    uint64_t    num_cols;          /* Target node count */
    uint64_t    nnz;               /* Edge count */
    uint8_t     row_ptr_width;     /* 4 (uint32_t) or 8 (uint64_t) */
    uint8_t     col_idx_width;     /* 2 (uint16_t), 4 (uint32_t), or 8 (uint64_t) */
    bool        is_flat;           /* True for flat M:1 or 1:1 (direct target array, no row_offsets) */
} nanoimps_csr_view_t;

typedef struct nanoimps_csc_view {
    const void* col_offsets;       /* NULL if is_flat or empty; element width = col_ptr_width */
    uint64_t    col_offsets_bytes;
    const void* row_indices;       /* Element width = row_idx_width */
    uint64_t    row_indices_bytes;
    const void* edge_ids;          /* NULL if absent; element width = col_ptr_width */
    uint64_t    edge_ids_bytes;
    uint64_t    num_rows;          /* Source node count */
    uint64_t    num_cols;          /* Target node count */
    uint64_t    nnz;               /* Edge count */
    uint8_t     col_ptr_width;     /* 4 (uint32_t) or 8 (uint64_t) */
    uint8_t     row_idx_width;     /* 2 (uint16_t), 4 (uint32_t), or 8 (uint64_t) */
    bool        is_flat;           /* True for flat 1:M or 1:1 (direct source array, no col_offsets) */
} nanoimps_csc_view_t;

typedef struct nanoimps_coo_view {
    const void*          src_indices;    /* Element width = src_width */
    uint64_t             src_bytes;
    const void*          tgt_indices;    /* Element width = tgt_width */
    uint64_t             tgt_bytes;
    const void*          edge_ids;       /* NULL when identity (e = i); width = edge_id_width */
    uint64_t             edge_ids_bytes;
    uint64_t             num_rows;       /* Source node count */
    uint64_t             num_cols;       /* Target node count */
    uint64_t             nnz;            /* Edge count */
    uint8_t              src_width;      /* 2, 4, or 8 */
    uint8_t              tgt_width;      /* 2, 4, or 8 */
    uint8_t              edge_id_width;  /* 4 or 8 */
    nanoimps_coo_order_t order;
} nanoimps_coo_view_t;

typedef struct nanoimps_attr_view {
    const char*     name;              /* NUL-terminated UTF-8 pointer into snapshot string pool */
    uint8_t         type_code;         /* Base type (bits 0..6); see nanoimps_attr_type_t */
    bool            is_nullable;       /* Bit 7 of on-disk type_code */
    bool            offsets_64bit;     /* True if var-string/bytes offsets are uint64_t */
    uint8_t         decimal_scale;     /* Scale for NANOIMPS_ATTR_DECIMAL64 */
    uint16_t        decimal_precision; /* Precision (1..18) for NANOIMPS_ATTR_DECIMAL64 */
    uint32_t        dimension;         /* 1 for scalar, >1 for fixed vector, 0 for var-length */
    uint64_t        count;             /* Number of rows (node_count or edge_count) */
    const void*     validity_bitmap;   /* NULL if non-nullable; bit i = 1 means row i is valid (LE bitpack) */
    const void*     data;              /* Zero-copy payload pointer (past 128B-padded validity bitmap) */
    uint64_t        data_bytes;        /* Payload byte length (excluding validity bitmap) */
    const void*     offsets;           /* Zero-copy var-length offsets array (NULL if fixed-width) */
    uint64_t        offsets_bytes;
} nanoimps_attr_view_t;

typedef struct nanoimps_index_view {
    uint32_t    index_id;
    uint16_t    domain_id;
    uint16_t    relation_id;           /* 0xFFFF for node domain attributes */
    uint16_t    attribute_index;
    uint8_t     index_type;            /* nanoimps_index_type_t */
    uint64_t    payload_feature_mask;
    const char* name;                  /* NUL-terminated UTF-8 pointer into snapshot string pool */
    const void* data;                  /* Zero-copy index payload pointer */
    uint64_t    data_bytes;
} nanoimps_index_view_t;

/* --- Lifecycle API ------------------------------------------------------- */

#ifndef NANOIMPS_NO_MMAP
/**
 * @brief Memory-map and open a v0.11+ .imps file read-only.
 *
 * @param path     Filesystem path to the .imps file.
 * @param flags    Bitwise OR of NANOIMPS_OPEN_* flags (0 for default O(metadata) open).
 * @param out_snap Receives allocated snapshot handle on NANOIMPS_OK (must be closed via nanoimps_close).
 * @param out_err  Optional error detail struct (may be NULL).
 */
nanoimps_status_t nanoimps_open_file(
    const char*           path,
    uint32_t              flags,
    nanoimps_snapshot_t** out_snap,
    nanoimps_error_t*     out_err
);
#endif /* NANOIMPS_NO_MMAP */

/**
 * @brief Open a v0.11+ .imps snapshot from a caller-owned memory buffer.
 *
 * The caller MUST keep `data` alive and unmodified until nanoimps_close() is called.
 *
 * @param data     Pointer to the start of the .imps image (recommended 128B aligned).
 * @param size     Byte length of the .imps image.
 * @param flags    Bitwise OR of NANOIMPS_OPEN_* flags.
 * @param out_snap Receives allocated snapshot handle on NANOIMPS_OK.
 * @param out_err  Optional error detail struct (may be NULL).
 */
nanoimps_status_t nanoimps_open_buffer(
    const void*           data,
    size_t                size,
    uint32_t              flags,
    nanoimps_snapshot_t** out_snap,
    nanoimps_error_t*     out_err
);

/**
 * @brief Release metadata allocations and unmap file (if opened via nanoimps_open_file).
 */
void nanoimps_close(nanoimps_snapshot_t* snap);

/**
 * @brief Return the compile-time library version string (e.g. "0.12.0").
 */
const char* nanoimps_version_string(void);

/**
 * @brief Return a static human-readable name for a nanoimps_status_t code.
 */
const char* nanoimps_status_string(nanoimps_status_t status);

/* --- Header & Metadata API ----------------------------------------------- */

nanoimps_status_t nanoimps_header(
    const nanoimps_snapshot_t* snap,
    nanoimps_header_t*         out_header
);

uint32_t nanoimps_metadata_count(const nanoimps_snapshot_t* snap);

nanoimps_status_t nanoimps_metadata_at(
    const nanoimps_snapshot_t* snap,
    uint32_t                   index,
    const char**               out_key,
    const char**               out_value
);

/** Returns NUL-terminated value string for key, or NULL if not found. */
const char* nanoimps_metadata_find(
    const nanoimps_snapshot_t* snap,
    const char*                key
);

/* --- Domain API ---------------------------------------------------------- */

uint16_t nanoimps_domain_count(const nanoimps_snapshot_t* snap);

const nanoimps_domain_t* nanoimps_domain(
    const nanoimps_snapshot_t* snap,
    uint16_t                   domain_id
);

/** Returns domain_id (0..65535) or -1 if not found. */
int32_t nanoimps_find_domain(
    const nanoimps_snapshot_t* snap,
    const char*                name
);

/* --- Relation & Sparse Matrix View API ----------------------------------- */

uint16_t nanoimps_relation_count(const nanoimps_snapshot_t* snap);

const nanoimps_relation_t* nanoimps_relation(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id
);

/** Returns relation_id (0..65535) or -1 if not found. */
int32_t nanoimps_find_relation(
    const nanoimps_snapshot_t* snap,
    const char*                name
);

/** Populate zero-copy CSR view. Returns NANOIMPS_ERR_NOT_FOUND if relation has no CSR. */
nanoimps_status_t nanoimps_relation_csr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    nanoimps_csr_view_t*       out_view
);

/** Populate zero-copy CSC view. Returns NANOIMPS_ERR_NOT_FOUND if relation has no CSC. */
nanoimps_status_t nanoimps_relation_csc(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    nanoimps_csc_view_t*       out_view
);

/** Populate zero-copy COO view. Returns NANOIMPS_ERR_NOT_FOUND if relation has no COO. */
nanoimps_status_t nanoimps_relation_coo(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    nanoimps_coo_view_t*       out_view
);

/**
 * @brief Retrieve child relation IDs of a virtual relation.
 *
 * Returns NANOIMPS_ERR_NOT_FOUND if relation_id is out of bounds or not virtual.
 */
nanoimps_status_t nanoimps_relation_virtual_children(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    const uint16_t**           out_children,
    uint16_t*                  out_count
);

/* --- Attribute API (Node Domain & Edge Relation) ------------------------- */

const nanoimps_attr_view_t* nanoimps_domain_attr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   domain_id,
    uint16_t                   attr_index
);

const nanoimps_attr_view_t* nanoimps_find_domain_attr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   domain_id,
    const char*                name
);

const nanoimps_attr_view_t* nanoimps_relation_attr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    uint16_t                   attr_index
);

const nanoimps_attr_view_t* nanoimps_find_relation_attr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    const char*                name
);

/* --- Secondary Index API ------------------------------------------------- */

uint16_t nanoimps_index_count(const nanoimps_snapshot_t* snap);

const nanoimps_index_view_t* nanoimps_index(
    const nanoimps_snapshot_t* snap,
    uint16_t                   index_pos
);

/* --- Inline Convenience Helpers (Alignment-, Aliasing-, & Endian-Safe) --- */

static inline uint16_t nanoimps_load_u16_le(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t nanoimps_load_u32_le(const uint8_t* p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t nanoimps_load_u64_le(const uint8_t* p) {
    return (uint64_t)p[0] |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static inline bool nanoimps_csr_row_range(
    const nanoimps_csr_view_t* csr,
    uint64_t                   row,
    uint64_t*                  out_start,
    uint64_t*                  out_end
) {
    if (!csr || !out_start || !out_end || csr->is_flat || !csr->row_offsets || row >= csr->num_rows) {
        return false;
    }
    const uint8_t* base = (const uint8_t*)csr->row_offsets;
    if (csr->row_ptr_width == 8U) {
        *out_start = nanoimps_load_u64_le(base + row * 8U);
        *out_end   = nanoimps_load_u64_le(base + (row + 1U) * 8U);
    } else {
        *out_start = (uint64_t)nanoimps_load_u32_le(base + row * 4U);
        *out_end   = (uint64_t)nanoimps_load_u32_le(base + (row + 1U) * 4U);
    }
    return true;
}

static inline bool nanoimps_csc_col_range(
    const nanoimps_csc_view_t* csc,
    uint64_t                   col,
    uint64_t*                  out_start,
    uint64_t*                  out_end
) {
    if (!csc || !out_start || !out_end || csc->is_flat || !csc->col_offsets || col >= csc->num_cols) {
        return false;
    }
    const uint8_t* base = (const uint8_t*)csc->col_offsets;
    if (csc->col_ptr_width == 8U) {
        *out_start = nanoimps_load_u64_le(base + col * 8U);
        *out_end   = nanoimps_load_u64_le(base + (col + 1U) * 8U);
    } else {
        *out_start = (uint64_t)nanoimps_load_u32_le(base + col * 4U);
        *out_end   = (uint64_t)nanoimps_load_u32_le(base + (col + 1U) * 4U);
    }
    return true;
}

static inline uint64_t nanoimps_read_id(const void* array, uint8_t width, uint64_t index) {
    const uint8_t* base = (const uint8_t*)array;
    if (width == 2U) {
        return (uint64_t)nanoimps_load_u16_le(base + index * 2U);
    }
    if (width == 8U) {
        return nanoimps_load_u64_le(base + index * 8U);
    }
    return (uint64_t)nanoimps_load_u32_le(base + index * 4U);
}

static inline bool nanoimps_attr_is_valid(const nanoimps_attr_view_t* attr, uint64_t row) {
    if (!attr || row >= attr->count) {
        return false;
    }
    if (!attr->is_nullable || !attr->validity_bitmap) {
        return true;
    }
    const uint8_t* bm = (const uint8_t*)attr->validity_bitmap;
    return ((bm[row >> 3] >> (row & 7U)) & 1U) != 0U;
}

static inline bool nanoimps_relation_is_simple_undirected(const nanoimps_relation_t* rel) {
    return rel != NULL && rel->has_csr &&
           ((rel->section_features & NANOIMPS_REL_FEAT_SIMPLE_UNDIRECTED) ==
            NANOIMPS_REL_FEAT_SIMPLE_UNDIRECTED);
}

static inline bool nanoimps_attr_bool_at(
    const nanoimps_attr_view_t* attr,
    uint64_t                    row,
    bool*                       out_val
) {
    if (!attr || !out_val || attr->type_code != NANOIMPS_ATTR_BOOL_BITPACK ||
        attr->dimension != 1U || row >= attr->count || !attr->data) {
        return false;
    }
    const uint8_t* bm = (const uint8_t*)attr->data;
    *out_val = ((bm[row >> 3] >> (row & 7U)) & 1U) != 0U;
    return true;
}

static inline bool nanoimps_attr_bytes_at(
    const nanoimps_attr_view_t* attr,
    uint64_t                    row,
    const void**                out_ptr,
    uint64_t*                   out_len
) {
    if (!attr || !out_ptr || !out_len || row >= attr->count ||
        (attr->type_code != NANOIMPS_ATTR_STRING && attr->type_code != NANOIMPS_ATTR_BYTES)) {
        return false;
    }
    if (attr->offsets != NULL) {
        const uint8_t* off_base = (const uint8_t*)attr->offsets;
        uint64_t start = 0ULL;
        uint64_t end = 0ULL;
        if (attr->offsets_64bit) {
            if ((row + 2ULL) * 8ULL > attr->offsets_bytes) {
                return false;
            }
            start = nanoimps_load_u64_le(off_base + row * 8ULL);
            end   = nanoimps_load_u64_le(off_base + (row + 1ULL) * 8ULL);
        } else {
            if ((row + 2ULL) * 4ULL > attr->offsets_bytes) {
                return false;
            }
            start = (uint64_t)nanoimps_load_u32_le(off_base + row * 4ULL);
            end   = (uint64_t)nanoimps_load_u32_le(off_base + (row + 1ULL) * 4ULL);
        }
        if (end < start || end > attr->data_bytes) {
            return false;
        }
        *out_len = end - start;
        *out_ptr = (attr->data != NULL) ? (const void*)((const uint8_t*)attr->data + start) : NULL;
        return true;
    }
    if (attr->dimension > 0U && attr->data != NULL) {
        uint64_t dim = (uint64_t)attr->dimension;
        uint64_t start = row * dim;
        if (start + dim > attr->data_bytes) {
            return false;
        }
        *out_ptr = (const void*)((const uint8_t*)attr->data + start);
        *out_len = dim;
        return true;
    }
    return false;
}

static inline bool nanoimps_attr_str_at(
    const nanoimps_attr_view_t* attr,
    uint64_t                    row,
    const char**                out_ptr,
    uint64_t*                   out_len
) {
    const void* raw_ptr = NULL;
    if (!out_ptr || !nanoimps_attr_bytes_at(attr, row, &raw_ptr, out_len)) {
        return false;
    }
    *out_ptr = (const char*)raw_ptr;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* NANOIMPS_H */
