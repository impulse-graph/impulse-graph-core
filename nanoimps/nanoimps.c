/**
 * @file nanoimps.c
 * @brief Standalone, zero-dependency ISO C99 reader for Impulse Binary Snapshot (.imps) v0.11+.
 */

#if !defined(_WIN32) && !defined(NANOIMPS_NO_MMAP)
  #ifndef _POSIX_C_SOURCE
    #define _POSIX_C_SOURCE 200809L
  #endif
  #if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
    #define _DARWIN_C_SOURCE
  #endif
  #if defined(__linux__) && !defined(_DEFAULT_SOURCE)
    #define _DEFAULT_SOURCE
  #endif
#endif

#include "nanoimps.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifndef NANOIMPS_NO_MMAP
  #ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
      #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
  #else
    #include <fcntl.h>
    #include <sys/mman.h>
    #include <sys/stat.h>
    #include <unistd.h>
  #endif
#endif

/* --- Internal On-Disk Constants (Spec v0.11.0) --------------------------- */

#define NANOIMPS_DOMAIN_ENTRY_BYTES   32U
#define NANOIMPS_RELATION_ENTRY_BYTES 192U
#define NANOIMPS_ATTR_DESC_BYTES      44U
#define NANOIMPS_INDEX_ENTRY_BYTES    64U
#define NANOIMPS_FOOTER_TRAILER_BYTES 16U

#define NANOIMPS_KNOWN_GLOBAL_FEATURES \
    (NANOIMPS_GLOBAL_FEAT_4KB_PAGE_ALIGNED | \
     NANOIMPS_GLOBAL_FEAT_CRYPTO_SIGNED | \
     NANOIMPS_GLOBAL_FEAT_FOOTER_CATALOG)

/* --- Internal Data Structures -------------------------------------------- */

typedef struct nanoimps_rel_storage {
    nanoimps_relation_t  info;
    nanoimps_csr_view_t  csr;
    nanoimps_csc_view_t  csc;
    nanoimps_coo_view_t  coo;
    nanoimps_attr_view_t* attrs;
    uint16_t*            virtual_children;
    uint16_t             virtual_child_count;
} nanoimps_rel_storage_t;

typedef struct nanoimps_dom_storage {
    nanoimps_domain_t     info;
    nanoimps_attr_view_t* attrs;
} nanoimps_dom_storage_t;

typedef struct nanoimps_meta_kv {
    char* key;
    char* value;
} nanoimps_meta_kv_t;

struct nanoimps_snapshot {
    const uint8_t*          base;
    size_t                  file_size;
    bool                    owns_mmap;
    nanoimps_header_t       header;
    nanoimps_dom_storage_t* domains;
    uint16_t                domain_count;
    nanoimps_rel_storage_t* relations;
    uint16_t                relation_count;
    nanoimps_index_view_t*  indexes;
    uint16_t                index_count;
    nanoimps_meta_kv_t*     metadata;
    uint32_t                metadata_count;
};

/* --- Error & Utility Helpers --------------------------------------------- */

static void set_error(nanoimps_error_t* err, nanoimps_status_t code, const char* msg) {
    if (!err) {
        return;
    }
    err->code = code;
    if (!msg) {
        err->message[0] = '\0';
        return;
    }
    size_t len = strlen(msg);
    if (len >= sizeof(err->message)) {
        len = sizeof(err->message) - 1U;
    }
    memcpy(err->message, msg, len);
    err->message[len] = '\0';
}

static uint16_t read_u16_le(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32_le(const uint8_t* p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_u64_le(const uint8_t* p) {
    return (uint64_t)p[0] |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static bool safe_add_u64(uint64_t a, uint64_t b, uint64_t* out) {
    if (a > UINT64_MAX - b) {
        return false;
    }
    *out = a + b;
    return true;
}

static bool safe_mul_u64(uint64_t a, uint64_t b, uint64_t* out) {
    if (a == 0ULL || b == 0ULL) {
        *out = 0ULL;
        return true;
    }
    if (a > UINT64_MAX / b) {
        return false;
    }
    *out = a * b;
    return true;
}

static bool check_alignment(uint64_t offset, uint64_t align) {
    if (offset == 0ULL || align <= 1ULL) {
        return true;
    }
    return (offset & (align - 1ULL)) == 0ULL;
}

static bool check_section_bounds(uint64_t offset, uint64_t bytes, uint64_t file_size, uint64_t align) {
    if (bytes == 0ULL) {
        if (offset == 0ULL) {
            return true;
        }
        if (offset < (uint64_t)NANOIMPS_HEADER_SIZE) {
            return false;
        }
        if (align > 0ULL && !check_alignment(offset, align)) {
            return false;
        }
        return offset <= file_size;
    }
    if (offset < (uint64_t)NANOIMPS_HEADER_SIZE) {
        return false;
    }
    if (align > 0ULL && !check_alignment(offset, align)) {
        return false;
    }
    if (offset > file_size) {
        return false;
    }
    if (bytes > file_size - offset) {
        return false;
    }
    return true;
}

static bool align_cur_128(size_t* cur, size_t limit) {
    size_t rem = *cur % (size_t)NANOIMPS_SECTION_ALIGN;
    if (rem == 0U) {
        return true;
    }
    size_t pad = (size_t)NANOIMPS_SECTION_ALIGN - rem;
    if (pad > limit - *cur) {
        return false;
    }
    *cur += pad;
    return true;
}

static uint16_t compute_crc16_ccitt(const uint8_t* data, size_t len) {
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

/* Strict RFC-3629 UTF-8 validator (rejects overlongs, UTF-16 surrogates, > U+10FFFF). */
static bool is_valid_utf8(const uint8_t* bytes, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = bytes[i];
        if (b0 <= 0x7FU) {
            i += 1U;
        } else if (b0 >= 0xC2U && b0 <= 0xDFU) {
            if (i + 1U >= len || (bytes[i + 1U] & 0xC0U) != 0x80U) {
                return false;
            }
            i += 2U;
        } else if (b0 >= 0xE0U && b0 <= 0xEFU) {
            if (i + 2U >= len) {
                return false;
            }
            uint8_t b1 = bytes[i + 1U];
            uint8_t b2 = bytes[i + 2U];
            if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U) {
                return false;
            }
            if (b0 == 0xE0U && b1 < 0xA0U) {
                return false;
            }
            if (b0 == 0xEDU && b1 >= 0xA0U) {
                return false;
            }
            i += 3U;
        } else if (b0 >= 0xF0U && b0 <= 0xF4U) {
            if (i + 3U >= len) {
                return false;
            }
            uint8_t b1 = bytes[i + 1U];
            uint8_t b2 = bytes[i + 2U];
            uint8_t b3 = bytes[i + 3U];
            if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U || (b3 & 0xC0U) != 0x80U) {
                return false;
            }
            if (b0 == 0xF0U && b1 < 0x90U) {
                return false;
            }
            if (b0 == 0xF4U && b1 >= 0x90U) {
                return false;
            }
            i += 4U;
        } else {
            return false;
        }
    }
    return true;
}

static nanoimps_status_t resolve_pool_string(
    const char* pool,
    uint32_t    pool_bytes,
    uint32_t    offset,
    const char** out_str
) {
    if (offset >= pool_bytes) {
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }
    const char* start = pool + offset;
    size_t max_len = (size_t)(pool_bytes - offset);
    const void* nul = memchr(start, '\0', max_len);
    if (!nul) {
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }
    size_t len = (size_t)((const char*)nul - start);
    if (!is_valid_utf8((const uint8_t*)start, len)) {
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    *out_str = start;
    return NANOIMPS_OK;
}

static bool compute_padded_validity_bytes(uint64_t row_count, uint64_t* out_padded) {
    uint64_t words = (row_count >> 6) + (((row_count & 63ULL) != 0ULL) ? 1ULL : 0ULL);
    uint64_t raw_bm = 0ULL;
    uint64_t padded = 0ULL;
    if (!safe_mul_u64(words, 8ULL, &raw_bm)) {
        return false;
    }
    if (!safe_add_u64(raw_bm, 127ULL, &padded)) {
        return false;
    }
    padded &= ~127ULL;
    *out_padded = padded;
    return true;
}

static uint64_t fixed_attr_type_width(uint8_t base_type) {
    switch (base_type) {
        case NANOIMPS_ATTR_INT8:
        case NANOIMPS_ATTR_FIXED_BYTES:
        case NANOIMPS_ATTR_UINT8:
            return 1ULL;
        case NANOIMPS_ATTR_INT16:
        case NANOIMPS_ATTR_FLOAT16:
        case NANOIMPS_ATTR_UINT16:
            return 2ULL;
        case NANOIMPS_ATTR_INT32:
        case NANOIMPS_ATTR_FLOAT32:
        case NANOIMPS_ATTR_UINT32:
            return 4ULL;
        case NANOIMPS_ATTR_INT64:
        case NANOIMPS_ATTR_FLOAT64:
        case NANOIMPS_ATTR_TIMESTAMP_MS:
        case NANOIMPS_ATTR_TIMESTAMP_NS:
        case NANOIMPS_ATTR_INTERVAL_SEC_32:
        case NANOIMPS_ATTR_UINT64:
        case NANOIMPS_ATTR_DECIMAL64:
            return 8ULL;
        case NANOIMPS_ATTR_INTERVAL_MS_64:
            return 16ULL;
        default:
            return 0ULL;
    }
}

static nanoimps_status_t parse_and_validate_attr(
    const uint8_t*        raw,
    uint64_t              file_size,
    const uint8_t*        desc_ptr,
    const char*           string_pool,
    uint32_t              string_pool_bytes,
    uint64_t              row_count,
    bool                  verify_data,
    nanoimps_attr_view_t* out_attr,
    nanoimps_error_t*     out_err
) {
    uint32_t name_offset    = read_u32_le(desc_ptr + 0x00);
    uint8_t  raw_type_code  = desc_ptr[0x04];
    uint8_t  reserved1      = desc_ptr[0x05];
    uint16_t reserved2      = read_u16_le(desc_ptr + 0x06);
    uint32_t dimension      = read_u32_le(desc_ptr + 0x08);
    uint64_t data_offset    = read_u64_le(desc_ptr + 0x0C);
    uint64_t data_bytes     = read_u64_le(desc_ptr + 0x14);
    uint64_t offsets_offset = read_u64_le(desc_ptr + 0x1C);
    uint64_t offsets_bytes  = read_u64_le(desc_ptr + 0x24);

    const char* name = NULL;
    nanoimps_status_t st = resolve_pool_string(string_pool, string_pool_bytes, name_offset, &name);
    if (st != NANOIMPS_OK) {
        set_error(out_err, st, "Corrupt attribute name in Section 2 Shared String Table");
        return st;
    }

    if (!check_alignment(data_offset, NANOIMPS_SECTION_ALIGN) ||
        !check_alignment(offsets_offset, NANOIMPS_SECTION_ALIGN)) {
        set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE,
                  "Unaligned attribute offset (must be 128B aligned)");
        return NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE;
    }

    if (!check_section_bounds(data_offset, data_bytes, file_size, NANOIMPS_SECTION_ALIGN) ||
        !check_section_bounds(offsets_offset, offsets_bytes, file_size, NANOIMPS_SECTION_ALIGN)) {
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Attribute section bounds check failed");
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }

    uint8_t base_type = (uint8_t)(raw_type_code & 0x7FU);
    bool is_nullable = (raw_type_code & 0x80U) != 0U;
    uint64_t padded_bm = 0ULL;
    uint64_t payload_bytes = data_bytes;

    if (base_type == NANOIMPS_ATTR_DECIMAL64) {
        if (reserved2 < 1U || reserved2 > 18U || (uint16_t)reserved1 > reserved2) {
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "DECIMAL64 attribute invalid precision/scale");
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
    }

    if (is_nullable && row_count > 0ULL) {
        if (data_offset == 0ULL || !compute_padded_validity_bytes(row_count, &padded_bm) || data_bytes < padded_bm) {
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                      "Nullable attribute data_bytes smaller than 128B-padded validity bitmap");
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        payload_bytes = data_bytes - padded_bm;
    }

    bool is_off64 = false;

    if (base_type == NANOIMPS_ATTR_BOOL_BITPACK) {
        if (dimension == 0U) {
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "BOOL attribute dimension must be >= 1");
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        if (row_count > 0ULL) {
            uint64_t total_bits = 0ULL;
            uint64_t req_words = 0ULL;
            uint64_t req_bytes = 0ULL;
            if (data_offset == 0ULL ||
                !safe_mul_u64(row_count, (uint64_t)dimension, &total_bits)) {
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "BOOL attribute bit count overflow or missing data_offset");
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            req_words = (total_bits >> 6) + (((total_bits & 63ULL) != 0ULL) ? 1ULL : 0ULL);
            if (!safe_mul_u64(req_words, 8ULL, &req_bytes) || payload_bytes < req_bytes) {
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "BOOL attribute payload smaller than ceil(row_count * dim / 64) * 8");
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
        }
    } else if (base_type == NANOIMPS_ATTR_DECIMAL64) {
        if (dimension == 0U) {
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "DECIMAL64 attribute dimension must be >= 1");
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        if (row_count > 0ULL) {
            uint64_t elem_bytes = 0ULL;
            uint64_t req_payload = 0ULL;
            if (data_offset == 0ULL ||
                !safe_mul_u64(8ULL, (uint64_t)dimension, &elem_bytes) ||
                !safe_mul_u64(row_count, elem_bytes, &req_payload) ||
                payload_bytes < req_payload) {
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "DECIMAL64 attribute payload smaller than row_count * dim * 8");
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
        }
    } else if (base_type == NANOIMPS_ATTR_STRING || base_type == NANOIMPS_ATTR_BYTES) {
        bool is_var_len = (offsets_offset > 0ULL) || (dimension == 0U);
        if (is_var_len && row_count > 0ULL) {
            if (offsets_offset == 0ULL) {
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "Variable-length attribute missing offsets_offset");
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            is_off64 = (reserved1 & 0x01U) != 0U;
            uint64_t off_elem_bytes = is_off64 ? 8ULL : 4ULL;
            uint64_t rows_plus_1 = 0ULL;
            uint64_t req_off_bytes = 0ULL;
            if (!safe_add_u64(row_count, 1ULL, &rows_plus_1) ||
                !safe_mul_u64(rows_plus_1, off_elem_bytes, &req_off_bytes) ||
                offsets_bytes < req_off_bytes ||
                (offsets_bytes % off_elem_bytes) != 0ULL) {
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "Variable-length attribute offsets_bytes smaller than (row_count + 1) * offset_width");
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            if (verify_data) {
                uint64_t max_payload = (data_offset > 0ULL) ? payload_bytes : 0ULL;
                uint64_t prev = 0ULL;
                const uint8_t* off_base = raw + offsets_offset;
                uint64_t first = is_off64 ? read_u64_le(off_base) : (uint64_t)read_u32_le(off_base);
                if (first != 0ULL) {
                    set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                              "Variable-length attribute offsets[0] must be 0");
                    return NANOIMPS_ERR_INVALID_ARGUMENT;
                }
                for (uint64_t r = 0ULL; r < row_count; ++r) {
                    const uint8_t* p = off_base + (r + 1ULL) * off_elem_bytes;
                    uint64_t cur_off = is_off64 ? read_u64_le(p) : (uint64_t)read_u32_le(p);
                    if (cur_off < prev) {
                        set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                  "Variable-length attribute offsets must be monotonically non-decreasing");
                        return NANOIMPS_ERR_INVALID_ARGUMENT;
                    }
                    prev = cur_off;
                }
                if (prev > max_payload) {
                    set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                              "Variable-length attribute terminal offset exceeds payload byte size");
                    return NANOIMPS_ERR_BUFFER_OVERFLOW;
                }
            }
        } else if (row_count > 0ULL && dimension > 0U) {
            uint64_t req_payload = 0ULL;
            if (data_offset == 0ULL ||
                !safe_mul_u64(row_count, (uint64_t)dimension, &req_payload) ||
                payload_bytes < req_payload) {
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "Fixed-width string/bytes attribute payload smaller than row_count * dimension");
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
        }
    } else if (row_count > 0ULL) {
        uint64_t type_w = fixed_attr_type_width(base_type);
        if (type_w == 0ULL) {
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "Unsupported fixed-width attribute type_code");
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        uint64_t dim = (dimension == 0U) ? 1ULL : (uint64_t)dimension;
        uint64_t elem_bytes = 0ULL;
        uint64_t req_payload = 0ULL;
        if (data_offset == 0ULL ||
            !safe_mul_u64(type_w, dim, &elem_bytes) ||
            !safe_mul_u64(row_count, elem_bytes, &req_payload) ||
            payload_bytes < req_payload) {
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                      "Fixed-width attribute payload smaller than row_count * elem_bytes");
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
    }

    memset(out_attr, 0, sizeof(*out_attr));
    out_attr->name              = name;
    out_attr->type_code         = base_type;
    out_attr->is_nullable       = is_nullable;
    out_attr->offsets_64bit     = is_off64;
    out_attr->decimal_scale     = (base_type == NANOIMPS_ATTR_DECIMAL64) ? reserved1 : 0U;
    out_attr->decimal_precision = (base_type == NANOIMPS_ATTR_DECIMAL64) ? reserved2 : 0U;
    out_attr->dimension         = dimension;
    out_attr->count             = row_count;
    if (is_nullable && row_count > 0ULL && data_offset > 0ULL) {
        out_attr->validity_bitmap = (const void*)(raw + data_offset);
        out_attr->data            = (payload_bytes > 0ULL) ? (const void*)(raw + data_offset + padded_bm) : NULL;
    } else {
        out_attr->validity_bitmap = NULL;
        out_attr->data            = (data_offset > 0ULL && data_bytes > 0ULL) ? (const void*)(raw + data_offset) : NULL;
    }
    out_attr->data_bytes    = payload_bytes;
    out_attr->offsets       = (offsets_offset > 0ULL && offsets_bytes > 0ULL) ? (const void*)(raw + offsets_offset) : NULL;
    out_attr->offsets_bytes = offsets_bytes;

    return NANOIMPS_OK;
}

static bool dfs_virtual_dag(
    const nanoimps_rel_storage_t* rels,
    uint16_t                      rel_count,
    uint16_t                      u,
    uint32_t                      depth,
    uint8_t*                      color,
    uint32_t*                     max_height
) {
    if (depth > 16U) {
        return false;
    }
    color[u] = 1U;
    uint32_t h = 0U;
    for (uint16_t i = 0; i < rels[u].virtual_child_count; ++i) {
        uint16_t cid = rels[u].virtual_children[i];
        if (cid >= rel_count) {
            return false;
        }
        if (color[cid] == 1U) {
            return false;
        }
        if (color[cid] == 0U && rels[cid].virtual_child_count > 0U) {
            if (!dfs_virtual_dag(rels, rel_count, cid, depth + 1U, color, max_height)) {
                return false;
            }
        }
        uint32_t child_h = (rels[cid].virtual_child_count == 0U) ? 0U : (1U + max_height[cid]);
        if (child_h > h) {
            h = child_h;
        }
        if (h > 16U) {
            return false;
        }
    }
    max_height[u] = h;
    color[u] = 2U;
    return true;
}

typedef struct nanoimps_meta_raw {
    char*    key;
    char*    value;
    uint32_t orig_index;
} nanoimps_meta_raw_t;

static int cmp_meta_raw(const void* a, const void* b) {
    const nanoimps_meta_raw_t* ma = (const nanoimps_meta_raw_t*)a;
    const nanoimps_meta_raw_t* mb = (const nanoimps_meta_raw_t*)b;
    int c = strcmp(ma->key, mb->key);
    if (c != 0) {
        return c;
    }
    if (ma->orig_index < mb->orig_index) {
        return -1;
    }
    if (ma->orig_index > mb->orig_index) {
        return 1;
    }
    return 0;
}

/* --- Core Buffer Parser (v0.11+) ----------------------------------------- */

static nanoimps_status_t parse_snapshot_buffer(
    const uint8_t*        raw,
    size_t                file_size,
    bool                  owns_mmap,
    uint32_t              flags,
    nanoimps_snapshot_t** out_snap,
    nanoimps_error_t*     out_err
) {
    const bool verify_data = (flags & NANOIMPS_OPEN_VERIFY_DATA) != 0U;

    if (file_size < (size_t)NANOIMPS_HEADER_SIZE) {
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "File size smaller than 4KB Page 0 header");
        return NANOIMPS_ERR_IO_FAILURE;
    }

    nanoimps_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic                   = read_u32_le(raw + 0x00);
    hdr.version                 = read_u16_le(raw + 0x04);
    hdr.data_offset             = read_u32_le(raw + 0x06);
    hdr.domain_count            = read_u16_le(raw + 0x0A);
    hdr.relation_count          = read_u16_le(raw + 0x0C);
    hdr.timestamp_ms            = read_u64_le(raw + 0x0E);
    hdr.required_features       = read_u64_le(raw + 0x16);
    hdr.footer_directory_offset = read_u64_le(raw + 0x1E);
    hdr.footer_directory_bytes  = read_u64_le(raw + 0x26);
    memcpy(hdr.snapshot_uuid, raw + 0x2E, 16U);
    hdr.header_checksum         = read_u16_le(raw + 0x3E);
    hdr.index_count             = read_u16_le(raw + 0x40);
    hdr.file_size               = (uint64_t)file_size;

    if (hdr.magic != NANOIMPS_MAGIC) {
        set_error(out_err, NANOIMPS_ERR_INVALID_MAGIC, "Invalid magic bytes (expected 'IMPS')");
        return NANOIMPS_ERR_INVALID_MAGIC;
    }

    if (hdr.version != NANOIMPS_MIN_SPEC_VERSION) {
        set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_VERSION,
                  "Unsupported snapshot version (nanoimps requires .imps v0.11)");
        return NANOIMPS_ERR_UNSUPPORTED_VERSION;
    }

    if ((hdr.required_features & ~NANOIMPS_KNOWN_GLOBAL_FEATURES) != 0ULL) {
        set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_GLOBAL_FEATURE, "Unsupported global feature bitmask");
        return NANOIMPS_ERR_UNSUPPORTED_GLOBAL_FEATURE;
    }

    uint16_t expected_crc = compute_crc16_ccitt(raw, 0x3EU);
    if (expected_crc != hdr.header_checksum) {
        set_error(out_err, NANOIMPS_ERR_CORRUPT_CHECKSUM, "Header CRC-16-CCITT checksum mismatch");
        return NANOIMPS_ERR_CORRUPT_CHECKSUM;
    }

    size_t dir_offset = (size_t)hdr.data_offset;
    if (hdr.footer_directory_offset > 0ULL) {
        if (hdr.footer_directory_offset > (uint64_t)file_size ||
            hdr.footer_directory_bytes > (uint64_t)file_size - hdr.footer_directory_offset) {
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                      "Footer directory offset or byte length out of bounds");
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        dir_offset = (size_t)hdr.footer_directory_offset;
    } else if ((hdr.required_features & NANOIMPS_GLOBAL_FEAT_FOOTER_CATALOG) != 0ULL) {
        if (file_size < (size_t)NANOIMPS_HEADER_SIZE + (size_t)NANOIMPS_FOOTER_TRAILER_BYTES) {
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "FOOTER_CATALOG set but file too small for trailer");
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        const uint8_t* tr = raw + file_size - NANOIMPS_FOOTER_TRAILER_BYTES;
        uint64_t footer_len   = read_u64_le(tr + 0x00);
        uint32_t footer_ver   = read_u32_le(tr + 0x08);
        uint32_t footer_magic = read_u32_le(tr + 0x0C);
        if (footer_magic != NANOIMPS_MAGIC || footer_ver != NANOIMPS_MIN_SPEC_VERSION) {
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                      "FOOTER_CATALOG set but EOF footer trailer magic or version is invalid");
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        if (footer_len < (uint64_t)NANOIMPS_FOOTER_TRAILER_BYTES ||
            footer_len > (uint64_t)file_size - (uint64_t)NANOIMPS_HEADER_SIZE) {
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Footer trailer length out of bounds");
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        dir_offset = file_size - (size_t)footer_len;
    }

    if (dir_offset < (size_t)NANOIMPS_HEADER_SIZE || dir_offset > file_size ||
        (dir_offset == file_size && (hdr.domain_count > 0U || hdr.relation_count > 0U))) {
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Directory offset out of bounds");
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }

    nanoimps_snapshot_t* snap = (nanoimps_snapshot_t*)calloc(1U, sizeof(nanoimps_snapshot_t));
    if (!snap) {
        set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory allocating snapshot handle");
        return NANOIMPS_ERR_OOM;
    }
    snap->base      = raw;
    snap->file_size = file_size;
    snap->owns_mmap = owns_mmap;
    snap->header    = hdr;

    size_t cur = dir_offset;

    /* --- Section 2.1: Shared String Table --- */
    if (file_size - cur < 4U) {
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Truncated Section 2 string table header");
        nanoimps_close(snap);
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }
    uint32_t string_table_bytes = read_u32_le(raw + cur);
    cur += 4U;

    if ((size_t)string_table_bytes > file_size - cur) {
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Section 2 string table overflows file size");
        nanoimps_close(snap);
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }
    const char* string_pool = (const char*)(raw + cur);
    cur += (size_t)string_table_bytes;

    if (string_table_bytes == 0U || string_pool[0] != '\0' || string_pool[string_table_bytes - 1U] != '\0') {
        set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                  "Invalid String Table: must be >= 1 byte, start with '\\0', and end with '\\0'");
        nanoimps_close(snap);
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }

    if (!align_cur_128(&cur, file_size)) {
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Buffer overflow aligning past string table");
        nanoimps_close(snap);
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }

    /* --- Section 2.2: Domain Catalog (32B + inline 44B attrs) --- */
    if (hdr.domain_count > 0U) {
        snap->domains = (nanoimps_dom_storage_t*)calloc((size_t)hdr.domain_count, sizeof(nanoimps_dom_storage_t));
        if (!snap->domains) {
            set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory allocating domain catalog");
            nanoimps_close(snap);
            return NANOIMPS_ERR_OOM;
        }
        snap->domain_count = hdr.domain_count;
    }

    for (uint16_t i = 0U; i < hdr.domain_count; ++i) {
        if (cur > file_size || file_size - cur < NANOIMPS_DOMAIN_ENTRY_BYTES) {
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Buffer overflow parsing v0.11 domain catalog");
            nanoimps_close(snap);
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        const uint8_t* dp = raw + cur;
        cur += NANOIMPS_DOMAIN_ENTRY_BYTES;

        nanoimps_domain_t* dom = &snap->domains[i].info;
        dom->domain_id      = read_u16_le(dp + 0x00);
        if (dom->domain_id != i) {
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "Domain catalog entry domain_id must match zero-indexed position");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        dom->key_type       = dp[0x02];
        dom->dense_id_width = dp[0x03];
        uint32_t name_off   = read_u32_le(dp + 0x04);
        dom->node_count     = read_u64_le(dp + 0x08);
        dom->attr_count     = read_u16_le(dp + 0x10);
        dom->key_attr_index = read_u16_le(dp + 0x12);

        if (dom->dense_id_width != 0U && dom->dense_id_width != 2U &&
            dom->dense_id_width != 4U && dom->dense_id_width != 8U) {
            set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE,
                      "Unsupported domain dense_id_width in v0.11 domain catalog");
            nanoimps_close(snap);
            return NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE;
        }
        if ((dom->dense_id_width == 2U && dom->node_count > 0x10000ULL) ||
            (dom->dense_id_width == 4U && dom->node_count > 0x100000000ULL)) {
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "Domain node_count exceeds configured dense_id_width capacity");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        if (dom->attr_count == 0U && dom->key_attr_index == 0U) {
            dom->key_attr_index = 0xFFFFU;
        }
        if (dom->key_attr_index != 0xFFFFU && dom->key_attr_index >= dom->attr_count) {
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "Domain key_attr_index out of bounds for domain attr_count");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }

        nanoimps_status_t st = resolve_pool_string(string_pool, string_table_bytes, name_off, &dom->name);
        if (st != NANOIMPS_OK) {
            set_error(out_err, st, "Corrupt domain name in Section 2 Shared String Table");
            nanoimps_close(snap);
            return st;
        }

        if (dom->attr_count > 0U) {
            snap->domains[i].attrs = (nanoimps_attr_view_t*)calloc((size_t)dom->attr_count, sizeof(nanoimps_attr_view_t));
            if (!snap->domains[i].attrs) {
                set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory allocating domain attributes");
                nanoimps_close(snap);
                return NANOIMPS_ERR_OOM;
            }
            for (uint16_t a = 0U; a < dom->attr_count; ++a) {
                if (cur > file_size || file_size - cur < NANOIMPS_ATTR_DESC_BYTES) {
                    set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                              "Buffer overflow parsing domain attribute descriptor");
                    nanoimps_close(snap);
                    return NANOIMPS_ERR_BUFFER_OVERFLOW;
                }
                st = parse_and_validate_attr(
                    raw, (uint64_t)file_size, raw + cur,
                    string_pool, string_table_bytes,
                    dom->node_count, verify_data,
                    &snap->domains[i].attrs[a], out_err
                );
                if (st != NANOIMPS_OK) {
                    nanoimps_close(snap);
                    return st;
                }
                cur += NANOIMPS_ATTR_DESC_BYTES;
            }
        }
    }

    if (!align_cur_128(&cur, file_size)) {
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Buffer overflow aligning past domain catalog");
        nanoimps_close(snap);
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }

    /* --- Section 2.3: Relation Directory (192B + inline 44B attrs) --- */
    if (hdr.relation_count > 0U) {
        snap->relations = (nanoimps_rel_storage_t*)calloc((size_t)hdr.relation_count, sizeof(nanoimps_rel_storage_t));
        if (!snap->relations) {
            set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory allocating relation directory");
            nanoimps_close(snap);
            return NANOIMPS_ERR_OOM;
        }
        snap->relation_count = hdr.relation_count;
    }

    /* Raw disk entries kept temporarily in a parallel array for pass-2 topology validation. */
    const uint8_t** rel_disk_ptrs = NULL;
    if (hdr.relation_count > 0U) {
        rel_disk_ptrs = (const uint8_t**)calloc((size_t)hdr.relation_count, sizeof(const uint8_t*));
        if (!rel_disk_ptrs) {
            set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory allocating temporary relation pointers");
            nanoimps_close(snap);
            return NANOIMPS_ERR_OOM;
        }
    }

    /* First pass over relations: parse headers & inline attribute descriptors to advance `cur`. */
    for (uint16_t j = 0U; j < hdr.relation_count; ++j) {
        if (cur > file_size || file_size - cur < NANOIMPS_RELATION_ENTRY_BYTES) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Buffer overflow parsing v0.11 relation directory");
            nanoimps_close(snap);
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        const uint8_t* rp = raw + cur;
        rel_disk_ptrs[j] = rp;
        cur += NANOIMPS_RELATION_ENTRY_BYTES;

        nanoimps_relation_t* rel = &snap->relations[j].info;
        rel->relation_id      = read_u16_le(rp + 0x00);
        if (rel->relation_id != j) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "Relation directory entry relation_id must match zero-indexed position");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        rel->src_domain_id    = read_u16_le(rp + 0x02);
        rel->tgt_domain_id    = read_u16_le(rp + 0x04);
        rel->encoding_id      = rp[0x06];
        uint32_t name_off     = read_u32_le(rp + 0x0C);
        uint64_t rel_nodes    = read_u64_le(rp + 0x10);
        rel->edge_count       = read_u64_le(rp + 0x18);
        rel->section_features = read_u64_le(rp + 0x20);
        rel->attr_count       = read_u16_le(rp + 0x68);
        rel->coo_order        = rp[0xB0];

        nanoimps_status_t st = resolve_pool_string(string_pool, string_table_bytes, name_off, &rel->name);
        if (st != NANOIMPS_OK) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, st, "Corrupt relation name in Section 2 Shared String Table");
            nanoimps_close(snap);
            return st;
        }

        if (rel->attr_count > 0U) {
            snap->relations[j].attrs = (nanoimps_attr_view_t*)calloc((size_t)rel->attr_count, sizeof(nanoimps_attr_view_t));
            if (!snap->relations[j].attrs) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory allocating relation attributes");
                nanoimps_close(snap);
                return NANOIMPS_ERR_OOM;
            }
            for (uint16_t a = 0U; a < rel->attr_count; ++a) {
                if (cur > file_size || file_size - cur < NANOIMPS_ATTR_DESC_BYTES) {
                    free((void*)rel_disk_ptrs);
                    set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                              "Buffer overflow parsing relation attribute descriptor");
                    nanoimps_close(snap);
                    return NANOIMPS_ERR_BUFFER_OVERFLOW;
                }
                const uint8_t* ap = raw + cur;
                uint8_t a_res1 = ap[0x05];
                uint64_t a_data_bytes = read_u64_le(ap + 0x14);
                uint64_t a_off_bytes  = read_u64_le(ap + 0x24);
                uint64_t min_off = ((a_res1 & 0x01U) != 0U) ? 8ULL : 4ULL;
                uint64_t rel_rows = (rel->edge_count > 0ULL || (a_data_bytes == 0ULL && a_off_bytes <= min_off))
                    ? rel->edge_count
                    : rel_nodes;

                st = parse_and_validate_attr(
                    raw, (uint64_t)file_size, ap,
                    string_pool, string_table_bytes,
                    rel_rows, verify_data,
                    &snap->relations[j].attrs[a], out_err
                );
                if (st != NANOIMPS_OK) {
                    free((void*)rel_disk_ptrs);
                    nanoimps_close(snap);
                    return st;
                }
                cur += NANOIMPS_ATTR_DESC_BYTES;
            }
        }
    }

    if (!align_cur_128(&cur, file_size)) {
        free((void*)rel_disk_ptrs);
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Buffer overflow aligning past relation directory");
        nanoimps_close(snap);
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }

    /* --- Section 2.6: Secondary Index Directory (64B entries) --- */
    if (hdr.index_count > 0U) {
        snap->indexes = (nanoimps_index_view_t*)calloc((size_t)hdr.index_count, sizeof(nanoimps_index_view_t));
        if (!snap->indexes) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory allocating index directory");
            nanoimps_close(snap);
            return NANOIMPS_ERR_OOM;
        }
        snap->index_count = hdr.index_count;
    }

    for (uint16_t k = 0U; k < hdr.index_count; ++k) {
        if (cur > file_size || file_size - cur < NANOIMPS_INDEX_ENTRY_BYTES) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Buffer overflow parsing index directory");
            nanoimps_close(snap);
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        const uint8_t* ip = raw + cur;
        cur += NANOIMPS_INDEX_ENTRY_BYTES;

        nanoimps_index_view_t* idx = &snap->indexes[k];
        idx->index_id             = read_u32_le(ip + 0x00);
        idx->domain_id            = read_u16_le(ip + 0x04);
        idx->relation_id          = read_u16_le(ip + 0x06);
        idx->attribute_index      = read_u16_le(ip + 0x08);
        idx->index_type           = ip[0x0A];
        uint32_t name_off         = read_u32_le(ip + 0x0C);
        uint64_t data_offset      = read_u64_le(ip + 0x10);
        idx->data_bytes           = read_u64_le(ip + 0x18);
        idx->payload_feature_mask = read_u64_le(ip + 0x20);

        nanoimps_status_t st = resolve_pool_string(string_pool, string_table_bytes, name_off, &idx->name);
        if (st != NANOIMPS_OK) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, st, "Corrupt secondary index name in Section 2 Shared String Table");
            nanoimps_close(snap);
            return st;
        }

        if (!check_alignment(data_offset, NANOIMPS_SECTION_ALIGN)) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE,
                      "Unaligned index data offset (must be 128B aligned)");
            nanoimps_close(snap);
            return NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE;
        }
        if (!check_section_bounds(data_offset, idx->data_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN)) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Index section bounds check failed");
            nanoimps_close(snap);
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }
        if (snap->domain_count > 0U && idx->domain_id != 0xFFFFU && idx->domain_id >= snap->domain_count) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "Secondary index domain_id out of bounds");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        if (idx->relation_id != 0xFFFFU && idx->relation_id >= snap->relation_count) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "Secondary index relation_id out of bounds");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        idx->data = (data_offset > 0ULL && idx->data_bytes > 0ULL) ? (const void*)(raw + data_offset) : NULL;
    }

    const size_t dir_end = cur;

    /* --- Pass 2 over Relations: Validate CSR / CSC / COO / Virtual Topology --- */
    bool has_any_virtual = false;

    for (uint16_t r = 0U; r < hdr.relation_count; ++r) {
        const uint8_t* rp = rel_disk_ptrs[r];
        nanoimps_rel_storage_t* rs = &snap->relations[r];
        nanoimps_relation_t* rel = &rs->info;

        uint8_t  raw_node_w = rp[0x07];
        uint8_t  raw_edge_w = rp[0x08];
        uint64_t rel_nodes  = read_u64_le(rp + 0x10);
        uint64_t csr_row_off   = read_u64_le(rp + 0x28);
        uint64_t csr_row_bytes = read_u64_le(rp + 0x30);
        uint64_t csr_col_off   = read_u64_le(rp + 0x38);
        uint64_t csr_col_bytes = read_u64_le(rp + 0x40);
        uint64_t csc_row_off   = read_u64_le(rp + 0x48);
        uint64_t csc_row_bytes = read_u64_le(rp + 0x50);
        uint64_t csc_col_off   = read_u64_le(rp + 0x58);
        uint64_t csc_col_bytes = read_u64_le(rp + 0x60);
        uint64_t coo_src_off   = read_u64_le(rp + 0x80);
        uint64_t coo_src_bytes = read_u64_le(rp + 0x88);
        uint64_t coo_tgt_off   = read_u64_le(rp + 0x90);
        uint64_t coo_tgt_bytes = read_u64_le(rp + 0x98);
        uint64_t coo_eid_off   = read_u64_le(rp + 0xA0);
        uint64_t coo_eid_bytes = read_u64_le(rp + 0xA8);
        uint64_t csc_eid_off   = read_u64_le(rp + 0xB8);

        if (snap->domain_count > 0U) {
            if (rel->src_domain_id >= snap->domain_count || rel->tgt_domain_id >= snap->domain_count) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                          "Relation src_domain_id or tgt_domain_id out of bounds");
                nanoimps_close(snap);
                return NANOIMPS_ERR_INVALID_ARGUMENT;
            }
        }

        if (raw_node_w != 0U && raw_node_w != 2U && raw_node_w != 4U && raw_node_w != 8U &&
            raw_node_w != 16U && raw_node_w != 32U && raw_node_w != 64U) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE, "Unsupported relation node_id_width");
            nanoimps_close(snap);
            return NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE;
        }
        if (raw_edge_w != 0U && raw_edge_w != 4U && raw_edge_w != 8U &&
            raw_edge_w != 32U && raw_edge_w != 64U) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE, "Unsupported relation edge_index_width");
            nanoimps_close(snap);
            return NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE;
        }

        if (!check_alignment(csr_row_off, NANOIMPS_SECTION_ALIGN) ||
            !check_alignment(csr_col_off, NANOIMPS_SECTION_ALIGN) ||
            !check_alignment(csc_row_off, NANOIMPS_SECTION_ALIGN) ||
            !check_alignment(csc_col_off, NANOIMPS_SECTION_ALIGN) ||
            !check_alignment(coo_src_off, NANOIMPS_SECTION_ALIGN) ||
            !check_alignment(coo_tgt_off, NANOIMPS_SECTION_ALIGN) ||
            !check_alignment(coo_eid_off, NANOIMPS_SECTION_ALIGN) ||
            !check_alignment(csc_eid_off, NANOIMPS_SECTION_ALIGN)) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE,
                      "Unaligned topology section offset (must be 128B aligned)");
            nanoimps_close(snap);
            return NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE;
        }

        uint64_t src_nodes = (rel->src_domain_id < snap->domain_count)
            ? snap->domains[rel->src_domain_id].info.node_count
            : rel_nodes;
        uint64_t tgt_nodes = (rel->tgt_domain_id < snap->domain_count)
            ? snap->domains[rel->tgt_domain_id].info.node_count
            : rel_nodes;

        uint8_t edge_w = (raw_edge_w == 8U || raw_edge_w == 64U) ? 8U : 4U;
        uint8_t def_node_w = (raw_node_w == 2U || raw_node_w == 16U)
            ? 2U
            : ((raw_node_w == 8U || raw_node_w == 64U) ? 8U : 4U);
        uint8_t src_dom_w = (rel->src_domain_id < snap->domain_count)
            ? snap->domains[rel->src_domain_id].info.dense_id_width
            : 0U;
        uint8_t tgt_dom_w = (rel->tgt_domain_id < snap->domain_count)
            ? snap->domains[rel->tgt_domain_id].info.dense_id_width
            : 0U;
        uint8_t src_w = (src_dom_w == 2U || src_dom_w == 4U || src_dom_w == 8U) ? src_dom_w : def_node_w;
        uint8_t tgt_w = (tgt_dom_w == 2U || tgt_dom_w == 4U || tgt_dom_w == 8U) ? tgt_dom_w : def_node_w;

        rel->src_node_count   = src_nodes;
        rel->tgt_node_count   = tgt_nodes;
        rel->src_node_width   = src_w;
        rel->tgt_node_width   = tgt_w;
        rel->edge_index_width = edge_w;

        bool is_virtual = (rel->section_features & NANOIMPS_REL_FEAT_VIRTUAL) != 0ULL;
        if (!is_virtual && snap->domain_count > 0U && rel_nodes != src_nodes) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "Relation node_count does not match source domain node_count");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        if (!is_virtual &&
            rel->encoding_id != NANOIMPS_ENC_RAW_UINT32 &&
            rel->encoding_id != NANOIMPS_ENC_RAW_UINT16 &&
            rel->encoding_id != NANOIMPS_ENC_RAW_UINT64) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE,
                      "Unsupported non-RAW topology encoding_id (nanoimps supports RAW encodings only)");
            nanoimps_close(snap);
            return NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE;
        }
        uint64_t mult = (rel->section_features >> 3) & 0x3ULL;
        bool has_csr_fields = (csr_row_off > 0ULL || csr_row_bytes > 0ULL ||
                               csr_col_off > 0ULL || csr_col_bytes > 0ULL);
        bool has_csc_fields = (csc_row_off > 0ULL || csc_row_bytes > 0ULL ||
                               csc_col_off > 0ULL || csc_col_bytes > 0ULL);
        bool has_coo_fields = ((rel->section_features & NANOIMPS_REL_FEAT_HAS_COO) != 0ULL ||
                               coo_src_off > 0ULL || coo_src_bytes > 0ULL ||
                               coo_tgt_off > 0ULL || coo_tgt_bytes > 0ULL ||
                               coo_eid_off > 0ULL || coo_eid_bytes > 0ULL);
        bool flat_forward = ((mult == 1ULL || mult == 3ULL) &&
                             csr_row_off == 0ULL && csr_row_bytes == 0ULL &&
                             csr_col_bytes > 0ULL);
        bool flat_reverse = ((mult == 2ULL || mult == 3ULL) &&
                             csc_row_off == 0ULL && csc_row_bytes == 0ULL &&
                             csc_col_bytes > 0ULL);

        rel->is_virtual      = is_virtual;
        rel->is_flat_forward = flat_forward;
        rel->is_flat_reverse = flat_reverse;

        if (!is_virtual && rel->edge_count > 0ULL && !has_csr_fields && !has_csc_fields && !has_coo_fields) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "v0.11 non-virtual relation with edge_count > 0 must provide at least one of CSR, CSC, or COO");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }

        if (!check_section_bounds(csr_row_off, csr_row_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN) ||
            !check_section_bounds(csr_col_off, csr_col_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN)) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "CSR section bounds check failed");
            nanoimps_close(snap);
            return NANOIMPS_ERR_BUFFER_OVERFLOW;
        }

        if (is_virtual) {
            if (csc_row_off != 0ULL || csc_row_bytes != 0ULL ||
                csc_col_off != 0ULL || csc_col_bytes != 0ULL ||
                csc_eid_off != 0ULL ||
                (rel->section_features & NANOIMPS_REL_FEAT_CSC_EDGE_IDS) != 0ULL ||
                coo_src_off != 0ULL || coo_src_bytes != 0ULL ||
                coo_tgt_off != 0ULL || coo_tgt_bytes != 0ULL ||
                coo_eid_off != 0ULL || coo_eid_bytes != 0ULL) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                          "Virtual super-relation must not contain CSC or COO topology buffers");
                nanoimps_close(snap);
                return NANOIMPS_ERR_INVALID_ARGUMENT;
            }
            has_any_virtual = true;
            uint16_t comp_count   = read_u16_le(rp + 0x6A);
            uint16_t tag_or_first = read_u16_le(rp + 0x6C);

            if (csr_col_off > 0ULL && (csr_col_bytes & 1ULL) != 0ULL) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                          "Virtual super-relation overflow component list must have even byte length");
                nanoimps_close(snap);
                return NANOIMPS_ERR_INVALID_ARGUMENT;
            }
            if (comp_count > 0U) {
                rs->virtual_children = (uint16_t*)calloc((size_t)comp_count, sizeof(uint16_t));
                if (!rs->virtual_children) {
                    free((void*)rel_disk_ptrs);
                    set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory allocating virtual relation children");
                    nanoimps_close(snap);
                    return NANOIMPS_ERR_OOM;
                }
                rs->virtual_child_count = comp_count;
                bool use_overflow = (comp_count > 10U) || (tag_or_first == 0xFFFFU);
                if (use_overflow) {
                    if (csr_col_off == 0ULL || csr_col_bytes < (uint64_t)comp_count * 2ULL) {
                        free((void*)rel_disk_ptrs);
                        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                                  "Virtual super-relation overflow component list truncated or missing");
                        nanoimps_close(snap);
                        return NANOIMPS_ERR_BUFFER_OVERFLOW;
                    }
                    for (uint16_t c = 0U; c < comp_count; ++c) {
                        uint16_t cid = read_u16_le(raw + csr_col_off + (size_t)c * 2U);
                        if (cid >= hdr.relation_count || cid == r) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "Virtual super-relation child ID out of bounds or self-loop");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                        rs->virtual_children[c] = cid;
                    }
                } else {
                    for (uint16_t c = 0U; c < comp_count; ++c) {
                        uint16_t cid = read_u16_le(rp + 0x6C + (size_t)c * 2U);
                        if (cid >= hdr.relation_count || cid == r) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "Virtual super-relation inline child ID out of bounds or self-loop");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                        rs->virtual_children[c] = cid;
                    }
                }
            }
            continue;
        }

        uint64_t max_tgt_sentinel = (tgt_w == 2U) ? 0xFFFFULL : ((tgt_w == 8U) ? UINT64_MAX : 0xFFFFFFFFULL);
        uint64_t max_src_sentinel = (src_w == 2U) ? 0xFFFFULL : ((src_w == 8U) ? UINT64_MAX : 0xFFFFFFFFULL);

        /* --- CSR / Flat Forward --- */
        if (flat_forward) {
            uint64_t req_col_bytes = 0ULL;
            if (!safe_mul_u64(rel_nodes, (uint64_t)tgt_w, &req_col_bytes) || csr_col_bytes < req_col_bytes) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "Flat M:1 / 1:1 col indices buffer smaller than required byte size");
                nanoimps_close(snap);
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            if (verify_data && csr_col_off > 0ULL && tgt_nodes > 0ULL) {
                const void* col_ptr = (const void*)(raw + csr_col_off);
                for (uint64_t u = 0ULL; u < rel_nodes; ++u) {
                    uint64_t v = nanoimps_read_id(col_ptr, tgt_w, u);
                    if (v != max_tgt_sentinel && v >= tgt_nodes) {
                        free((void*)rel_disk_ptrs);
                        set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                  "Flat M:1 / 1:1 target node ID exceeds target domain node_count");
                        nanoimps_close(snap);
                        return NANOIMPS_ERR_INVALID_ARGUMENT;
                    }
                }
            }
            rel->has_csr             = true;
            rs->csr.row_offsets      = NULL;
            rs->csr.row_offsets_bytes= 0ULL;
            rs->csr.col_indices      = (csr_col_off > 0ULL && csr_col_bytes > 0ULL) ? (const void*)(raw + csr_col_off) : NULL;
            rs->csr.col_indices_bytes= csr_col_bytes;
            rs->csr.num_rows         = rel_nodes;
            rs->csr.num_cols         = tgt_nodes;
            rs->csr.nnz              = rel->edge_count;
            rs->csr.row_ptr_width    = edge_w;
            rs->csr.col_idx_width    = tgt_w;
            rs->csr.is_flat          = true;
        } else if (has_csr_fields) {
            uint64_t n_plus_1 = 0ULL;
            uint64_t req_row_bytes = 0ULL;
            uint64_t req_col_bytes = 0ULL;
            if (!safe_add_u64(rel_nodes, 1ULL, &n_plus_1) ||
                !safe_mul_u64(n_plus_1, (uint64_t)edge_w, &req_row_bytes) ||
                csr_row_bytes < req_row_bytes) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "CSR row offsets buffer smaller than (node_count + 1) * edge_index_width");
                nanoimps_close(snap);
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            if (!safe_mul_u64(rel->edge_count, (uint64_t)tgt_w, &req_col_bytes) ||
                csr_col_bytes < req_col_bytes) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "CSR col indices buffer smaller than edge_count * tgt_node_width");
                nanoimps_close(snap);
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            if (verify_data) {
                if (csr_row_off > 0ULL) {
                    const uint8_t* ro = raw + csr_row_off;
                    uint64_t prev = (edge_w == 8U) ? read_u64_le(ro) : (uint64_t)read_u32_le(ro);
                    if (prev != 0ULL) {
                        free((void*)rel_disk_ptrs);
                        set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "CSR row_offsets[0] must be 0");
                        nanoimps_close(snap);
                        return NANOIMPS_ERR_INVALID_ARGUMENT;
                    }
                    for (uint64_t u = 0ULL; u < rel_nodes; ++u) {
                        const uint8_t* p = ro + (u + 1ULL) * (uint64_t)edge_w;
                        uint64_t next = (edge_w == 8U) ? read_u64_le(p) : (uint64_t)read_u32_le(p);
                        if (next < prev || next > rel->edge_count) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "CSR row_offsets non-monotonic or exceeding edge_count");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                        prev = next;
                    }
                }
                if (csr_col_off > 0ULL && tgt_nodes > 0ULL) {
                    const void* col_ptr = (const void*)(raw + csr_col_off);
                    for (uint64_t e = 0ULL; e < rel->edge_count; ++e) {
                        if (nanoimps_read_id(col_ptr, tgt_w, e) >= tgt_nodes) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "CSR target node ID exceeds target domain node_count");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                    }
                }
            }
            rel->has_csr             = true;
            rs->csr.row_offsets      = (csr_row_off > 0ULL && csr_row_bytes > 0ULL) ? (const void*)(raw + csr_row_off) : NULL;
            rs->csr.row_offsets_bytes= csr_row_bytes;
            rs->csr.col_indices      = (csr_col_off > 0ULL && csr_col_bytes > 0ULL) ? (const void*)(raw + csr_col_off) : NULL;
            rs->csr.col_indices_bytes= csr_col_bytes;
            rs->csr.num_rows         = rel_nodes;
            rs->csr.num_cols         = tgt_nodes;
            rs->csr.nnz              = rel->edge_count;
            rs->csr.row_ptr_width    = edge_w;
            rs->csr.col_idx_width    = tgt_w;
            rs->csr.is_flat          = false;
        }

        /* --- CSC / Flat Reverse --- */
        if ((!has_csc_fields || flat_reverse) &&
            ((rel->section_features & NANOIMPS_REL_FEAT_CSC_EDGE_IDS) != 0ULL || csc_eid_off != 0ULL)) {
            free((void*)rel_disk_ptrs);
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "CSC edge IDs require non-flat CSC topology");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
        if (has_csc_fields) {
            if (!check_section_bounds(csc_row_off, csc_row_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN) ||
                !check_section_bounds(csc_col_off, csc_col_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN)) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "CSC section bounds check failed");
                nanoimps_close(snap);
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            if (flat_reverse) {
                uint64_t req_csc_col_bytes = 0ULL;
                if (!safe_mul_u64(tgt_nodes, (uint64_t)src_w, &req_csc_col_bytes) ||
                    csc_col_bytes < req_csc_col_bytes) {
                    free((void*)rel_disk_ptrs);
                    set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                              "Flat 1:M / 1:1 reverse col indices buffer smaller than required byte size");
                    nanoimps_close(snap);
                    return NANOIMPS_ERR_BUFFER_OVERFLOW;
                }
                if (verify_data && csc_col_off > 0ULL && src_nodes > 0ULL) {
                    const void* row_ptr = (const void*)(raw + csc_col_off);
                    for (uint64_t v = 0ULL; v < tgt_nodes; ++v) {
                        uint64_t u = nanoimps_read_id(row_ptr, src_w, v);
                        if (u != max_src_sentinel && u >= src_nodes) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "Flat 1:M / 1:1 reverse source node ID exceeds source domain node_count");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                    }
                }
                rel->has_csc             = true;
                rs->csc.col_offsets      = NULL;
                rs->csc.col_offsets_bytes= 0ULL;
                rs->csc.row_indices      = (csc_col_off > 0ULL && csc_col_bytes > 0ULL) ? (const void*)(raw + csc_col_off) : NULL;
                rs->csc.row_indices_bytes= csc_col_bytes;
                rs->csc.edge_ids         = NULL;
                rs->csc.edge_ids_bytes   = 0ULL;
                rs->csc.num_rows         = src_nodes;
                rs->csc.num_cols         = tgt_nodes;
                rs->csc.nnz              = rel->edge_count;
                rs->csc.col_ptr_width    = edge_w;
                rs->csc.row_idx_width    = src_w;
                rs->csc.is_flat          = true;
            } else {
                uint64_t tgt_plus_1 = 0ULL;
                uint64_t req_csc_row_bytes = 0ULL;
                uint64_t req_csc_col_bytes = 0ULL;
                if (!safe_add_u64(tgt_nodes, 1ULL, &tgt_plus_1) ||
                    !safe_mul_u64(tgt_plus_1, (uint64_t)edge_w, &req_csc_row_bytes) ||
                    csc_row_bytes < req_csc_row_bytes) {
                    free((void*)rel_disk_ptrs);
                    set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                              "CSC col offsets buffer smaller than (tgt_node_count + 1) * edge_index_width");
                    nanoimps_close(snap);
                    return NANOIMPS_ERR_BUFFER_OVERFLOW;
                }
                if (!safe_mul_u64(rel->edge_count, (uint64_t)src_w, &req_csc_col_bytes) ||
                    csc_col_bytes < req_csc_col_bytes) {
                    free((void*)rel_disk_ptrs);
                    set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                              "CSC row indices buffer smaller than edge_count * src_node_width");
                    nanoimps_close(snap);
                    return NANOIMPS_ERR_BUFFER_OVERFLOW;
                }
                if (verify_data) {
                    if (csc_row_off > 0ULL) {
                        const uint8_t* co = raw + csc_row_off;
                        uint64_t prev = (edge_w == 8U) ? read_u64_le(co) : (uint64_t)read_u32_le(co);
                        if (prev != 0ULL) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "CSC col_offsets[0] must be 0");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                        for (uint64_t v = 0ULL; v < tgt_nodes; ++v) {
                            const uint8_t* p = co + (v + 1ULL) * (uint64_t)edge_w;
                            uint64_t next = (edge_w == 8U) ? read_u64_le(p) : (uint64_t)read_u32_le(p);
                            if (next < prev || next > rel->edge_count) {
                                free((void*)rel_disk_ptrs);
                                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                          "CSC col_offsets non-monotonic or exceeding edge_count");
                                nanoimps_close(snap);
                                return NANOIMPS_ERR_INVALID_ARGUMENT;
                            }
                            prev = next;
                        }
                    }
                    if (csc_col_off > 0ULL && src_nodes > 0ULL) {
                        const void* row_ptr = (const void*)(raw + csc_col_off);
                        for (uint64_t e = 0ULL; e < rel->edge_count; ++e) {
                            if (nanoimps_read_id(row_ptr, src_w, e) >= src_nodes) {
                                free((void*)rel_disk_ptrs);
                                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                          "CSC source node ID exceeds source domain node_count");
                                nanoimps_close(snap);
                                return NANOIMPS_ERR_INVALID_ARGUMENT;
                            }
                        }
                    }
                }
                uint64_t req_csc_eid_bytes = 0ULL;
                if ((rel->section_features & NANOIMPS_REL_FEAT_CSC_EDGE_IDS) != 0ULL || csc_eid_off > 0ULL) {
                    if (!safe_mul_u64(rel->edge_count, (uint64_t)edge_w, &req_csc_eid_bytes)) {
                        free((void*)rel_disk_ptrs);
                        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "CSC edge ID byte size overflow");
                        nanoimps_close(snap);
                        return NANOIMPS_ERR_BUFFER_OVERFLOW;
                    }
                    if (req_csc_eid_bytes > 0ULL &&
                        (csc_eid_off == 0ULL ||
                         !check_section_bounds(csc_eid_off, req_csc_eid_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN))) {
                        free((void*)rel_disk_ptrs);
                        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                                  "CSC edge IDs section bounds or alignment check failed");
                        nanoimps_close(snap);
                        return NANOIMPS_ERR_BUFFER_OVERFLOW;
                    }
                    if (verify_data && csc_eid_off > 0ULL && rel->edge_count > 0ULL) {
                        const void* eid_ptr = (const void*)(raw + csc_eid_off);
                        for (uint64_t p = 0ULL; p < rel->edge_count; ++p) {
                            if (nanoimps_read_id(eid_ptr, edge_w, p) >= rel->edge_count) {
                                free((void*)rel_disk_ptrs);
                                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                          "CSC edge ID exceeds relation edge_count");
                                nanoimps_close(snap);
                                return NANOIMPS_ERR_INVALID_ARGUMENT;
                            }
                        }
                    }
                }
                rel->has_csc             = true;
                rs->csc.col_offsets      = (csc_row_off > 0ULL && csc_row_bytes > 0ULL) ? (const void*)(raw + csc_row_off) : NULL;
                rs->csc.col_offsets_bytes= csc_row_bytes;
                rs->csc.row_indices      = (csc_col_off > 0ULL && csc_col_bytes > 0ULL) ? (const void*)(raw + csc_col_off) : NULL;
                rs->csc.row_indices_bytes= csc_col_bytes;
                rs->csc.edge_ids         = (csc_eid_off > 0ULL && req_csc_eid_bytes > 0ULL) ? (const void*)(raw + csc_eid_off) : NULL;
                rs->csc.edge_ids_bytes   = (csc_eid_off > 0ULL) ? req_csc_eid_bytes : 0ULL;
                rs->csc.num_rows         = src_nodes;
                rs->csc.num_cols         = tgt_nodes;
                rs->csc.nnz              = rel->edge_count;
                rs->csc.col_ptr_width    = edge_w;
                rs->csc.row_idx_width    = src_w;
                rs->csc.is_flat          = false;
            }
        }

        /* --- Dedicated v0.11 COO --- */
        if (has_coo_fields) {
            if (rel->coo_order > (uint8_t)NANOIMPS_COO_ORDER_TGT_SRC) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE,
                          "Unsupported COO ordering enum in v0.11 relation entry");
                nanoimps_close(snap);
                return NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE;
            }
            if (!check_section_bounds(coo_src_off, coo_src_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN) ||
                !check_section_bounds(coo_tgt_off, coo_tgt_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN) ||
                !check_section_bounds(coo_eid_off, coo_eid_bytes, (uint64_t)file_size, NANOIMPS_SECTION_ALIGN)) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "COO section bounds check failed");
                nanoimps_close(snap);
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            uint64_t req_coo_src = 0ULL;
            uint64_t req_coo_tgt = 0ULL;
            if (!safe_mul_u64(rel->edge_count, (uint64_t)src_w, &req_coo_src) || coo_src_bytes < req_coo_src ||
                !safe_mul_u64(rel->edge_count, (uint64_t)tgt_w, &req_coo_tgt) || coo_tgt_bytes < req_coo_tgt) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                          "COO source or target buffer smaller than required byte size");
                nanoimps_close(snap);
                return NANOIMPS_ERR_BUFFER_OVERFLOW;
            }
            if (rel->edge_count > 0ULL && (coo_src_off == 0ULL || coo_tgt_off == 0ULL)) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                          "COO relation with edge_count > 0 has zero coo_src_offset or coo_tgt_offset");
                nanoimps_close(snap);
                return NANOIMPS_ERR_INVALID_ARGUMENT;
            }
            if ((rel->section_features & NANOIMPS_REL_FEAT_COO_EXPLICIT_EIDS) != 0ULL &&
                rel->edge_count > 0ULL && coo_eid_off == 0ULL) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                          "COO_EXPLICIT_EIDS flag set with edge_count > 0 but coo_edge_id_offset is 0");
                nanoimps_close(snap);
                return NANOIMPS_ERR_INVALID_ARGUMENT;
            }
            if (coo_eid_off > 0ULL || coo_eid_bytes > 0ULL) {
                uint64_t req_eid = 0ULL;
                if (!safe_mul_u64(rel->edge_count, (uint64_t)edge_w, &req_eid) || coo_eid_bytes < req_eid) {
                    free((void*)rel_disk_ptrs);
                    set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                              "COO explicit edge ID buffer smaller than edge_count * edge_index_width");
                    nanoimps_close(snap);
                    return NANOIMPS_ERR_BUFFER_OVERFLOW;
                }
            }
            if (rel->edge_count > 0ULL && (src_nodes == 0ULL || tgt_nodes == 0ULL)) {
                free((void*)rel_disk_ptrs);
                set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                          "COO relation has edge_count > 0 on an empty domain");
                nanoimps_close(snap);
                return NANOIMPS_ERR_INVALID_ARGUMENT;
            }
            if (verify_data) {
                if (coo_src_off > 0ULL) {
                    const void* sptr = (const void*)(raw + coo_src_off);
                    for (uint64_t e = 0ULL; e < rel->edge_count; ++e) {
                        if (nanoimps_read_id(sptr, src_w, e) >= src_nodes) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "COO source node ID exceeds source domain node_count");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                    }
                }
                if (coo_tgt_off > 0ULL) {
                    const void* tptr = (const void*)(raw + coo_tgt_off);
                    for (uint64_t e = 0ULL; e < rel->edge_count; ++e) {
                        if (nanoimps_read_id(tptr, tgt_w, e) >= tgt_nodes) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "COO target node ID exceeds target domain node_count");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                    }
                }
                if (coo_eid_off > 0ULL) {
                    const void* eptr = (const void*)(raw + coo_eid_off);
                    for (uint64_t e = 0ULL; e < rel->edge_count; ++e) {
                        if (nanoimps_read_id(eptr, edge_w, e) >= rel->edge_count) {
                            free((void*)rel_disk_ptrs);
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "COO edge ID exceeds relation edge_count");
                            nanoimps_close(snap);
                            return NANOIMPS_ERR_INVALID_ARGUMENT;
                        }
                    }
                }
            }
            rel->has_coo           = true;
            rs->coo.src_indices    = (coo_src_off > 0ULL && coo_src_bytes > 0ULL) ? (const void*)(raw + coo_src_off) : NULL;
            rs->coo.src_bytes      = coo_src_bytes;
            rs->coo.tgt_indices    = (coo_tgt_off > 0ULL && coo_tgt_bytes > 0ULL) ? (const void*)(raw + coo_tgt_off) : NULL;
            rs->coo.tgt_bytes      = coo_tgt_bytes;
            rs->coo.edge_ids       = (coo_eid_off > 0ULL && coo_eid_bytes > 0ULL) ? (const void*)(raw + coo_eid_off) : NULL;
            rs->coo.edge_ids_bytes = coo_eid_bytes;
            rs->coo.num_rows       = src_nodes;
            rs->coo.num_cols       = tgt_nodes;
            rs->coo.nnz            = rel->edge_count;
            rs->coo.src_width      = src_w;
            rs->coo.tgt_width      = tgt_w;
            rs->coo.edge_id_width  = edge_w;
            rs->coo.order          = (nanoimps_coo_order_t)rel->coo_order;
        }
    }

    free((void*)rel_disk_ptrs);
    rel_disk_ptrs = NULL;

    /* --- Virtual Super-Relation DAG Cycle & Max Depth (<= 16) Validation --- */
    if (has_any_virtual && hdr.relation_count > 0U) {
        uint8_t*  color      = (uint8_t*)calloc((size_t)hdr.relation_count, sizeof(uint8_t));
        uint32_t* max_height = (uint32_t*)calloc((size_t)hdr.relation_count, sizeof(uint32_t));
        if (!color || !max_height) {
            free(color);
            free(max_height);
            set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory validating virtual relation DAG");
            nanoimps_close(snap);
            return NANOIMPS_ERR_OOM;
        }
        bool dag_ok = true;
        for (uint16_t r = 0U; r < hdr.relation_count; ++r) {
            if (snap->relations[r].virtual_child_count > 0U && color[r] == 0U) {
                if (!dfs_virtual_dag(snap->relations, hdr.relation_count, r, 0U, color, max_height)) {
                    dag_ok = false;
                    break;
                }
            }
        }
        free(color);
        free(max_height);
        if (!dag_ok) {
            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                      "Virtual super-relation graph contains a cycle or exceeds max nesting depth (16)");
            nanoimps_close(snap);
            return NANOIMPS_ERR_INVALID_ARGUMENT;
        }
    }

    /* --- Footer Key-Value Metadata (EOF - 16) --- */
    if (file_size >= (size_t)NANOIMPS_HEADER_SIZE + (size_t)NANOIMPS_FOOTER_TRAILER_BYTES) {
        const uint8_t* tr = raw + file_size - NANOIMPS_FOOTER_TRAILER_BYTES;
        uint64_t footer_len   = read_u64_le(tr + 0x00);
        uint32_t footer_ver   = read_u32_le(tr + 0x08);
        uint32_t footer_magic = read_u32_le(tr + 0x0C);

        if (footer_magic == NANOIMPS_MAGIC &&
            footer_ver == NANOIMPS_MIN_SPEC_VERSION &&
            footer_len >= (uint64_t)NANOIMPS_FOOTER_TRAILER_BYTES &&
            footer_len <= (uint64_t)file_size - (uint64_t)NANOIMPS_HEADER_SIZE) {
            size_t meta_offset = file_size - (size_t)footer_len;
            size_t meta_bytes  = (size_t)footer_len - (size_t)NANOIMPS_FOOTER_TRAILER_BYTES;

            if (hdr.footer_directory_offset > 0ULL && hdr.footer_directory_offset == (uint64_t)meta_offset) {
                if (hdr.footer_directory_bytes <= (uint64_t)meta_bytes) {
                    meta_offset += (size_t)hdr.footer_directory_bytes;
                    meta_bytes  -= (size_t)hdr.footer_directory_bytes;
                } else {
                    meta_bytes = 0U;
                }
            } else if ((hdr.required_features & NANOIMPS_GLOBAL_FEAT_FOOTER_CATALOG) != 0ULL &&
                       dir_offset == meta_offset) {
                size_t dir_span = (dir_end >= dir_offset) ? (dir_end - dir_offset) : 0U;
                if (dir_span <= meta_bytes) {
                    meta_offset += dir_span;
                    meta_bytes  -= dir_span;
                } else {
                    meta_bytes = 0U;
                }
            } else if (meta_offset < dir_end) {
                /* Footer cannot overlap Page 1 Section 2 directory; ignore false-positive magic. */
                meta_bytes = 0U;
            }

            if (meta_offset <= file_size && meta_bytes <= file_size - meta_offset && meta_bytes >= 4U) {
                size_t mcur = meta_offset;
                size_t meta_end = meta_offset + meta_bytes;
                uint32_t count = read_u32_le(raw + mcur);
                mcur += 4U;

                if (count > 0U) {
                    if ((uint64_t)count > (uint64_t)(meta_end - mcur) / 6ULL) {
                        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW,
                                  "Truncated footer metadata block: entry count exceeds footer size");
                        nanoimps_close(snap);
                        return NANOIMPS_ERR_BUFFER_OVERFLOW;
                    }
                    nanoimps_meta_raw_t* raw_entries = (nanoimps_meta_raw_t*)calloc((size_t)count, sizeof(nanoimps_meta_raw_t));
                    if (!raw_entries) {
                        set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory parsing footer metadata");
                        nanoimps_close(snap);
                        return NANOIMPS_ERR_OOM;
                    }
                    uint32_t parsed = 0U;
                    nanoimps_status_t meta_st = NANOIMPS_OK;
                    for (uint32_t k = 0U; k < count; ++k) {
                        if (meta_end - mcur < 2U) {
                            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Truncated footer metadata key length");
                            meta_st = NANOIMPS_ERR_BUFFER_OVERFLOW;
                            break;
                        }
                        uint16_t klen = read_u16_le(raw + mcur);
                        mcur += 2U;
                        if (meta_end - mcur < (size_t)klen) {
                            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Truncated footer metadata key payload");
                            meta_st = NANOIMPS_ERR_BUFFER_OVERFLOW;
                            break;
                        }
                        const uint8_t* kptr = raw + mcur;
                        if (memchr(kptr, '\0', (size_t)klen) != NULL || !is_valid_utf8(kptr, (size_t)klen)) {
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "Invalid footer metadata key (must be UTF-8 without NUL)");
                            meta_st = NANOIMPS_ERR_INVALID_ARGUMENT;
                            break;
                        }
                        mcur += (size_t)klen;

                        if (meta_end - mcur < 4U) {
                            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Truncated footer metadata value length");
                            meta_st = NANOIMPS_ERR_BUFFER_OVERFLOW;
                            break;
                        }
                        uint32_t vlen = read_u32_le(raw + mcur);
                        mcur += 4U;
                        if (meta_end - mcur < (size_t)vlen) {
                            set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "Truncated footer metadata value payload");
                            meta_st = NANOIMPS_ERR_BUFFER_OVERFLOW;
                            break;
                        }
                        const uint8_t* vptr = raw + mcur;
                        if (memchr(vptr, '\0', (size_t)vlen) != NULL || !is_valid_utf8(vptr, (size_t)vlen)) {
                            set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT,
                                      "Invalid footer metadata value (must be UTF-8 without NUL)");
                            meta_st = NANOIMPS_ERR_INVALID_ARGUMENT;
                            break;
                        }
                        mcur += (size_t)vlen;

                        char* ks = (char*)malloc((size_t)klen + 1U);
                        char* vs = (char*)malloc((size_t)vlen + 1U);
                        if (!ks || !vs) {
                            free(ks);
                            free(vs);
                            set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory copying footer metadata");
                            meta_st = NANOIMPS_ERR_OOM;
                            break;
                        }
                        if (klen > 0U) {
                            memcpy(ks, kptr, (size_t)klen);
                        }
                        ks[klen] = '\0';
                        if (vlen > 0U) {
                            memcpy(vs, vptr, (size_t)vlen);
                        }
                        vs[vlen] = '\0';

                        raw_entries[parsed].key        = ks;
                        raw_entries[parsed].value      = vs;
                        raw_entries[parsed].orig_index = k;
                        parsed++;
                    }

                    if (meta_st != NANOIMPS_OK) {
                        for (uint32_t i = 0U; i < parsed; ++i) {
                            free(raw_entries[i].key);
                            free(raw_entries[i].value);
                        }
                        free(raw_entries);
                        nanoimps_close(snap);
                        return meta_st;
                    }

                    qsort(raw_entries, (size_t)parsed, sizeof(nanoimps_meta_raw_t), cmp_meta_raw);

                    /* Deduplicate with last-write-wins semantics. */
                    snap->metadata = (nanoimps_meta_kv_t*)calloc((size_t)parsed, sizeof(nanoimps_meta_kv_t));
                    if (!snap->metadata) {
                        for (uint32_t i = 0U; i < parsed; ++i) {
                            free(raw_entries[i].key);
                            free(raw_entries[i].value);
                        }
                        free(raw_entries);
                        set_error(out_err, NANOIMPS_ERR_OOM, "Out of memory storing deduplicated metadata");
                        nanoimps_close(snap);
                        return NANOIMPS_ERR_OOM;
                    }

                    uint32_t unique_count = 0U;
                    for (uint32_t i = 0U; i < parsed; ++i) {
                        if (i + 1U < parsed && strcmp(raw_entries[i].key, raw_entries[i + 1U].key) == 0) {
                            free(raw_entries[i].key);
                            free(raw_entries[i].value);
                            continue;
                        }
                        snap->metadata[unique_count].key   = raw_entries[i].key;
                        snap->metadata[unique_count].value = raw_entries[i].value;
                        unique_count++;
                    }
                    snap->metadata_count = unique_count;
                    free(raw_entries);
                }
            }
        }
    }

    set_error(out_err, NANOIMPS_OK, "");
    *out_snap = snap;
    return NANOIMPS_OK;
}

/* --- Public Lifecycle API ------------------------------------------------ */

#ifndef NANOIMPS_NO_MMAP
nanoimps_status_t nanoimps_open_file(
    const char*           path,
    uint32_t              flags,
    nanoimps_snapshot_t** out_snap,
    nanoimps_error_t*     out_err
) {
    if (!path || path[0] == '\0' || !out_snap) {
        set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "path or out_snap is NULL");
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    *out_snap = NULL;

#ifdef _WIN32
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "Failed to open snapshot file");
        return NANOIMPS_ERR_IO_FAILURE;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart < (LONGLONG)NANOIMPS_HEADER_SIZE) {
        CloseHandle(hFile);
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "File size smaller than 4KB Page 0 header");
        return NANOIMPS_ERR_IO_FAILURE;
    }
    if ((uint64_t)sz.QuadPart > (uint64_t)SIZE_MAX) {
        CloseHandle(hFile);
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "File size exceeds addressable size_t");
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }
    size_t file_size = (size_t)sz.QuadPart;
    HANDLE hMap = CreateFileMappingA(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hMap) {
        CloseHandle(hFile);
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "CreateFileMappingA failed");
        return NANOIMPS_ERR_IO_FAILURE;
    }
    void* mmap_ptr = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(hMap);
    CloseHandle(hFile);
    if (!mmap_ptr) {
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "MapViewOfFile failed");
        return NANOIMPS_ERR_IO_FAILURE;
    }
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "Failed to open snapshot file");
        return NANOIMPS_ERR_IO_FAILURE;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "Snapshot path is not a readable regular file");
        return NANOIMPS_ERR_IO_FAILURE;
    }
    if ((uint64_t)st.st_size > (uint64_t)SIZE_MAX) {
        close(fd);
        set_error(out_err, NANOIMPS_ERR_BUFFER_OVERFLOW, "File size exceeds addressable size_t");
        return NANOIMPS_ERR_BUFFER_OVERFLOW;
    }
    size_t file_size = (size_t)st.st_size;
    if (file_size < (size_t)NANOIMPS_HEADER_SIZE) {
        close(fd);
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "File size smaller than 4KB Page 0 header");
        return NANOIMPS_ERR_IO_FAILURE;
    }
    void* mmap_ptr = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mmap_ptr == MAP_FAILED) {
        set_error(out_err, NANOIMPS_ERR_IO_FAILURE, "mmap failed");
        return NANOIMPS_ERR_IO_FAILURE;
    }
  #if defined(MADV_WILLNEED) && (defined(__APPLE__) || defined(__linux__) || defined(__FreeBSD__))
    if ((flags & NANOIMPS_OPEN_PREFETCH) != 0U) {
        (void)madvise(mmap_ptr, file_size, MADV_WILLNEED);
    }
  #endif
#endif

    nanoimps_status_t status = parse_snapshot_buffer(
        (const uint8_t*)mmap_ptr, file_size, false, flags, out_snap, out_err
    );
    if (status != NANOIMPS_OK) {
#ifdef _WIN32
        UnmapViewOfFile(mmap_ptr);
#else
        munmap(mmap_ptr, file_size);
#endif
        return status;
    }
    (*out_snap)->owns_mmap = true;
    return NANOIMPS_OK;
}
#endif /* NANOIMPS_NO_MMAP */

nanoimps_status_t nanoimps_open_buffer(
    const void*           data,
    size_t                size,
    uint32_t              flags,
    nanoimps_snapshot_t** out_snap,
    nanoimps_error_t*     out_err
) {
    if (!data || !out_snap) {
        set_error(out_err, NANOIMPS_ERR_INVALID_ARGUMENT, "data or out_snap is NULL");
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    *out_snap = NULL;
    return parse_snapshot_buffer((const uint8_t*)data, size, false, flags, out_snap, out_err);
}

void nanoimps_close(nanoimps_snapshot_t* snap) {
    if (!snap) {
        return;
    }
    if (snap->domains) {
        for (uint16_t i = 0U; i < snap->domain_count; ++i) {
            free(snap->domains[i].attrs);
        }
        free(snap->domains);
    }
    if (snap->relations) {
        for (uint16_t j = 0U; j < snap->relation_count; ++j) {
            free(snap->relations[j].attrs);
            free(snap->relations[j].virtual_children);
        }
        free(snap->relations);
    }
    free(snap->indexes);
    if (snap->metadata) {
        for (uint32_t k = 0U; k < snap->metadata_count; ++k) {
            free(snap->metadata[k].key);
            free(snap->metadata[k].value);
        }
        free(snap->metadata);
    }
#ifndef NANOIMPS_NO_MMAP
    if (snap->owns_mmap && snap->base && snap->file_size > 0U) {
  #ifdef _WIN32
        UnmapViewOfFile((LPCVOID)snap->base);
  #else
        munmap((void*)(uintptr_t)snap->base, snap->file_size);
  #endif
    }
#endif
    free(snap);
}

const char* nanoimps_version_string(void) {
    return NANOIMPS_VERSION_STRING;
}

const char* nanoimps_status_string(nanoimps_status_t status) {
    switch (status) {
        case NANOIMPS_OK:                              return "NANOIMPS_OK";
        case NANOIMPS_ERR_INVALID_MAGIC:               return "NANOIMPS_ERR_INVALID_MAGIC";
        case NANOIMPS_ERR_UNSUPPORTED_VERSION:         return "NANOIMPS_ERR_UNSUPPORTED_VERSION";
        case NANOIMPS_ERR_UNSUPPORTED_GLOBAL_FEATURE:  return "NANOIMPS_ERR_UNSUPPORTED_GLOBAL_FEATURE";
        case NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE: return "NANOIMPS_ERR_UNSUPPORTED_SECTION_FEATURE";
        case NANOIMPS_ERR_CORRUPT_CHECKSUM:            return "NANOIMPS_ERR_CORRUPT_CHECKSUM";
        case NANOIMPS_ERR_IO_FAILURE:                  return "NANOIMPS_ERR_IO_FAILURE";
        case NANOIMPS_ERR_INVALID_ARGUMENT:            return "NANOIMPS_ERR_INVALID_ARGUMENT";
        case NANOIMPS_ERR_SIGNATURE_MISMATCH:          return "NANOIMPS_ERR_SIGNATURE_MISMATCH";
        case NANOIMPS_ERR_BUFFER_OVERFLOW:             return "NANOIMPS_ERR_BUFFER_OVERFLOW";
        case NANOIMPS_ERR_OOM:                         return "NANOIMPS_ERR_OOM";
        case NANOIMPS_ERR_NOT_FOUND:                   return "NANOIMPS_ERR_NOT_FOUND";
        default:                                       return "NANOIMPS_ERR_UNKNOWN";
    }
}

/* --- Header & Metadata API ----------------------------------------------- */

nanoimps_status_t nanoimps_header(
    const nanoimps_snapshot_t* snap,
    nanoimps_header_t*         out_header
) {
    if (!snap || !out_header) {
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    *out_header = snap->header;
    return NANOIMPS_OK;
}

uint32_t nanoimps_metadata_count(const nanoimps_snapshot_t* snap) {
    return snap ? snap->metadata_count : 0U;
}

nanoimps_status_t nanoimps_metadata_at(
    const nanoimps_snapshot_t* snap,
    uint32_t                   index,
    const char**               out_key,
    const char**               out_value
) {
    if (!snap || !out_key || !out_value) {
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    if (index >= snap->metadata_count) {
        return NANOIMPS_ERR_NOT_FOUND;
    }
    *out_key   = snap->metadata[index].key;
    *out_value = snap->metadata[index].value;
    return NANOIMPS_OK;
}

const char* nanoimps_metadata_find(
    const nanoimps_snapshot_t* snap,
    const char*                key
) {
    if (!snap || !key || snap->metadata_count == 0U) {
        return NULL;
    }
    uint32_t lo = 0U;
    uint32_t hi = snap->metadata_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2U;
        int c = strcmp(snap->metadata[mid].key, key);
        if (c == 0) {
            return snap->metadata[mid].value;
        }
        if (c < 0) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

/* --- Domain API ---------------------------------------------------------- */

uint16_t nanoimps_domain_count(const nanoimps_snapshot_t* snap) {
    return snap ? snap->domain_count : 0U;
}

const nanoimps_domain_t* nanoimps_domain(
    const nanoimps_snapshot_t* snap,
    uint16_t                   domain_id
) {
    if (!snap || domain_id >= snap->domain_count) {
        return NULL;
    }
    return &snap->domains[domain_id].info;
}

int32_t nanoimps_find_domain(
    const nanoimps_snapshot_t* snap,
    const char*                name
) {
    if (!snap || !name) {
        return -1;
    }
    for (uint16_t i = 0U; i < snap->domain_count; ++i) {
        if (snap->domains[i].info.name && strcmp(snap->domains[i].info.name, name) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

/* --- Relation & Sparse Matrix View API ----------------------------------- */

uint16_t nanoimps_relation_count(const nanoimps_snapshot_t* snap) {
    return snap ? snap->relation_count : 0U;
}

const nanoimps_relation_t* nanoimps_relation(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id
) {
    if (!snap || relation_id >= snap->relation_count) {
        return NULL;
    }
    return &snap->relations[relation_id].info;
}

int32_t nanoimps_find_relation(
    const nanoimps_snapshot_t* snap,
    const char*                name
) {
    if (!snap || !name) {
        return -1;
    }
    for (uint16_t j = 0U; j < snap->relation_count; ++j) {
        if (snap->relations[j].info.name && strcmp(snap->relations[j].info.name, name) == 0) {
            return (int32_t)j;
        }
    }
    return -1;
}

nanoimps_status_t nanoimps_relation_csr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    nanoimps_csr_view_t*       out_view
) {
    if (!snap || !out_view) {
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    if (relation_id >= snap->relation_count || !snap->relations[relation_id].info.has_csr) {
        return NANOIMPS_ERR_NOT_FOUND;
    }
    *out_view = snap->relations[relation_id].csr;
    return NANOIMPS_OK;
}

nanoimps_status_t nanoimps_relation_csc(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    nanoimps_csc_view_t*       out_view
) {
    if (!snap || !out_view) {
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    if (relation_id >= snap->relation_count || !snap->relations[relation_id].info.has_csc) {
        return NANOIMPS_ERR_NOT_FOUND;
    }
    *out_view = snap->relations[relation_id].csc;
    return NANOIMPS_OK;
}

nanoimps_status_t nanoimps_relation_coo(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    nanoimps_coo_view_t*       out_view
) {
    if (!snap || !out_view) {
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    if (relation_id >= snap->relation_count || !snap->relations[relation_id].info.has_coo) {
        return NANOIMPS_ERR_NOT_FOUND;
    }
    *out_view = snap->relations[relation_id].coo;
    return NANOIMPS_OK;
}

nanoimps_status_t nanoimps_relation_virtual_children(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    const uint16_t**           out_children,
    uint16_t*                  out_count
) {
    if (!snap || !out_children || !out_count) {
        return NANOIMPS_ERR_INVALID_ARGUMENT;
    }
    if (relation_id >= snap->relation_count || !snap->relations[relation_id].info.is_virtual) {
        return NANOIMPS_ERR_NOT_FOUND;
    }
    *out_children = snap->relations[relation_id].virtual_children;
    *out_count    = snap->relations[relation_id].virtual_child_count;
    return NANOIMPS_OK;
}

/* --- Attribute API ------------------------------------------------------- */

const nanoimps_attr_view_t* nanoimps_domain_attr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   domain_id,
    uint16_t                   attr_index
) {
    if (!snap || domain_id >= snap->domain_count) {
        return NULL;
    }
    if (attr_index >= snap->domains[domain_id].info.attr_count) {
        return NULL;
    }
    return &snap->domains[domain_id].attrs[attr_index];
}

const nanoimps_attr_view_t* nanoimps_find_domain_attr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   domain_id,
    const char*                name
) {
    if (!snap || !name || domain_id >= snap->domain_count) {
        return NULL;
    }
    uint16_t n = snap->domains[domain_id].info.attr_count;
    for (uint16_t a = 0U; a < n; ++a) {
        if (snap->domains[domain_id].attrs[a].name &&
            strcmp(snap->domains[domain_id].attrs[a].name, name) == 0) {
            return &snap->domains[domain_id].attrs[a];
        }
    }
    return NULL;
}

const nanoimps_attr_view_t* nanoimps_relation_attr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    uint16_t                   attr_index
) {
    if (!snap || relation_id >= snap->relation_count) {
        return NULL;
    }
    if (attr_index >= snap->relations[relation_id].info.attr_count) {
        return NULL;
    }
    return &snap->relations[relation_id].attrs[attr_index];
}

const nanoimps_attr_view_t* nanoimps_find_relation_attr(
    const nanoimps_snapshot_t* snap,
    uint16_t                   relation_id,
    const char*                name
) {
    if (!snap || !name || relation_id >= snap->relation_count) {
        return NULL;
    }
    uint16_t n = snap->relations[relation_id].info.attr_count;
    for (uint16_t a = 0U; a < n; ++a) {
        if (snap->relations[relation_id].attrs[a].name &&
            strcmp(snap->relations[relation_id].attrs[a].name, name) == 0) {
            return &snap->relations[relation_id].attrs[a];
        }
    }
    return NULL;
}

/* --- Secondary Index API ------------------------------------------------- */

uint16_t nanoimps_index_count(const nanoimps_snapshot_t* snap) {
    return snap ? snap->index_count : 0U;
}

const nanoimps_index_view_t* nanoimps_index(
    const nanoimps_snapshot_t* snap,
    uint16_t                   index_pos
) {
    if (!snap || index_pos >= snap->index_count) {
        return NULL;
    }
    return &snap->indexes[index_pos];
}
