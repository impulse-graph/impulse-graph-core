/**
 * @file impulse_sidecar.h
 * @brief Public C-ABI for External Domain Vector & Frontier Sidecar I/O (v0.12).
 *
 * Supports zero-copy read-only mmap (default) and sequential chunked bulk I/O
 * for raw flat little-endian binaries and NumPy .npy (v1.0/v2.0/v3.0) files,
 * plus outbound streaming export from ImpulseVM outputs and frontier registers.
 */
#ifndef IMPULSE_SIDECAR_H
#define IMPULSE_SIDECAR_H

#include <stddef.h>
#include <stdint.h>

#include "impulse_vm.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque immutable handle to an open external vector or frontier sidecar. */
typedef struct impulse_sidecar impulse_sidecar_t;

/** Sidecar element/representation kind. */
typedef enum impulse_sidecar_dtype {
    IMPULSE_SIDECAR_DTYPE_AUTO      = 0, /* Export only: infer native output dtype */
    IMPULSE_SIDECAR_F32             = 1, /* IEEE-754 binary32 LE (4B/elem) */
    IMPULSE_SIDECAR_F64             = 2, /* IEEE-754 binary64 LE (8B/elem) */
    IMPULSE_SIDECAR_I64             = 3, /* Signed int64 LE (8B/elem) */
    IMPULSE_SIDECAR_U64             = 4, /* Unsigned uint64 LE (8B/elem) */
    IMPULSE_SIDECAR_FRONTIER_BITSET = 5, /* Packed uint64_t LE bitset (ceil(N/64) words) */
    IMPULSE_SIDECAR_FRONTIER_U32    = 6, /* Sparse dense node IDs uint32_t LE (4B/elem) */
    IMPULSE_SIDECAR_FRONTIER_U64    = 7, /* Sparse dense node IDs uint64_t LE (8B/elem) */
    /* Narrow integer storage types for Lifecycle-1 CompositeSnapshot attribute & CSR overlays */
    IMPULSE_SIDECAR_I8              = 8,  /* Signed int8 (1B/elem) */
    IMPULSE_SIDECAR_I16             = 9,  /* Signed int16 LE (2B/elem) */
    IMPULSE_SIDECAR_I32             = 10, /* Signed int32 LE (4B/elem) */
    IMPULSE_SIDECAR_U8              = 11, /* Unsigned uint8 (1B/elem) */
    IMPULSE_SIDECAR_U16             = 12, /* Unsigned uint16 LE (2B/elem) */
    IMPULSE_SIDECAR_U32             = 13  /* Unsigned uint32 LE (4B/elem) */
} impulse_sidecar_dtype_t;

/** Inbound I/O mode for opening sidecar files. */
typedef enum impulse_sidecar_io_mode {
    /** Default: read-only OS mmap (0 private RAM copy; immutable / atomic-rename contract). */
    IMPULSE_SIDECAR_IO_MMAP = 0,
    /** Opt-in: sequential 256 KB chunked read into 64B-aligned private buffer, closing FD on open. */
    IMPULSE_SIDECAR_IO_READ = 1
} impulse_sidecar_io_mode_t;

/** Outbound export file container format. */
typedef enum impulse_sidecar_format {
    IMPULSE_SIDECAR_FMT_RAW = 0, /* Zero-header flat little-endian binary */
    IMPULSE_SIDECAR_FMT_NPY = 1  /* NumPy .npy v1.0 with 64-byte aligned payload */
} impulse_sidecar_format_t;

/** Outbound export option flags. */
#define IMPULSE_SIDECAR_EXPORT_ATOMIC          0x0001u /* Write to <path>.tmp.<pid> and rename() */
#define IMPULSE_SIDECAR_EXPORT_STRICT_NO_NULLS 0x0002u /* Fail fast if nullable I64/U64 contains NULLs without valid_bits_path */

/** Domain ID sentinel indicating an unbound (non-domain-validated) sidecar. */
#define IMPULSE_SIDECAR_DOMAIN_UNBOUND 0xFFFFu

/** Configuration options for impulse_sidecar_open_raw / open_raw_range / open_npy / from_slice. */
typedef struct impulse_sidecar_open_opts {
    uint32_t    struct_size;     /* Must be sizeof(impulse_sidecar_open_opts_t) */
    uint32_t    io_mode;         /* impulse_sidecar_io_mode_t (default: IMPULSE_SIDECAR_IO_MMAP) */
    uint32_t    flags;           /* IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL | NAN_REJECT | RELATION_BOUND | STRICT_ALIGN_64 */
    uint16_t    domain_id;       /* IMPULSE_SIDECAR_DOMAIN_UNBOUND (0xFFFF), domain ID, or relation ID (if RELATION_BOUND) */
    uint16_t    reserved;        /* MBZ */
    const char* valid_bits_path; /* Optional paired .valid.bits file (NULL => none) */
} impulse_sidecar_open_opts_t;

/**
 * @brief Flat in-memory / sub-slab slice descriptor (v0.12).
 *        Caller retains ownership of data_ptr and valid_bits_ptr for the lifetime of the sidecar.
 */
typedef struct impulse_slice_view {
    uint32_t        struct_size;    /* Must be sizeof(impulse_slice_view_t) */
    uint32_t        dtype;          /* impulse_sidecar_dtype_t (F32/F64/I64/U64/FRONTIER_*) */
    uint64_t        count;          /* Element count (or domain_card for FRONTIER_BITSET) */
    const void*     data_ptr;       /* Non-owning pointer (must satisfy alignof(T); 64B if STRICT_ALIGN_64) */
    const uint64_t* valid_bits_ptr; /* Optional validity bitmap (NULL => non-null fast path; must be 8B-aligned) */
} impulse_slice_view_t;

/** Configuration options for impulse_vm_export_output_vec / impulse_vm_export_frontier. */
typedef struct impulse_sidecar_export_opts {
    uint32_t    struct_size;       /* Must be sizeof(impulse_sidecar_export_opts_t) */
    uint32_t    format;            /* impulse_sidecar_format_t (RAW or NPY) */
    uint32_t    target_dtype;      /* impulse_sidecar_dtype_t (0 => native output dtype) */
    uint32_t    flags;             /* IMPULSE_SIDECAR_EXPORT_* */
    int64_t     int_null_sentinel; /* Replacement value for NULL I64/U64 if valid_bits_path == NULL */
    const char* valid_bits_path;   /* Optional path to write paired 3VL .valid.bits bitmap */
} impulse_sidecar_export_opts_t;

/**
 * @brief Open a raw flat little-endian binary sidecar file.
 *        When snapshot != NULL and domain_id != 0xFFFF, validates exact domain cardinality
 *        (or relation edge count when IMPULSE_VM_PARAM_FLAG_RELATION_BOUND is set).
 */
IMPULSE_API impulse_vm_status_t impulse_sidecar_open_raw(
    const char* path,
    impulse_sidecar_dtype_t dtype,
    const impulse_snapshot_t* snapshot,
    const impulse_sidecar_open_opts_t* opts,
    impulse_sidecar_t** out_sidecar
);

/**
 * @brief Open a byte-range sub-slice [byte_offset, byte_offset + byte_len) inside a packed
 *        raw binary slab file (e.g. multi-corner corners.bin) without per-vector FD sprawl.
 *        When byte_len == 0, maps from byte_offset to EOF.
 */
IMPULSE_API impulse_vm_status_t impulse_sidecar_open_raw_range(
    const char* path,
    uint64_t byte_offset,
    uint64_t byte_len,
    impulse_sidecar_dtype_t dtype,
    const impulse_snapshot_t* snapshot,
    const impulse_sidecar_open_opts_t* opts,
    impulse_sidecar_t** out_sidecar
);

/**
 * @brief Wrap a caller-owned in-memory / sub-slab slice with zero copy and upfront
 *        alignment, domain/relation cardinality, and optional NAN_REJECT validation.
 *        Caller must keep slice->data_ptr (and valid_bits_ptr) alive until impulse_sidecar_close().
 */
IMPULSE_API impulse_vm_status_t impulse_sidecar_from_slice(
    const impulse_slice_view_t* slice,
    const impulse_snapshot_t* snapshot,
    const impulse_sidecar_open_opts_t* opts,
    impulse_sidecar_t** out_sidecar
);

/**
 * @brief Open a NumPy .npy (v1.0 / v2.0 / v3.0) 1-D little-endian sidecar file.
 *        Infers dtype and count from the .npy header; validates against snapshot if provided.
 */
IMPULSE_API impulse_vm_status_t impulse_sidecar_open_npy(
    const char* path,
    const impulse_snapshot_t* snapshot,
    const impulse_sidecar_open_opts_t* opts,
    impulse_sidecar_t** out_sidecar
);

/**
 * @brief Populate an impulse_vm_param_binding_t referencing this open sidecar.
 *        Zero-copy borrow; the binding remains valid until impulse_sidecar_close(sidecar).
 */
IMPULSE_API impulse_vm_status_t impulse_sidecar_as_binding(
    const impulse_sidecar_t* sidecar,
    uint32_t param_id,
    impulse_vm_param_binding_t* out_binding
);

IMPULSE_API impulse_sidecar_dtype_t impulse_sidecar_dtype(const impulse_sidecar_t* sidecar);
IMPULSE_API uint64_t                impulse_sidecar_count(const impulse_sidecar_t* sidecar);
IMPULSE_API const void*             impulse_sidecar_data(const impulse_sidecar_t* sidecar);
IMPULSE_API void                    impulse_sidecar_close(impulse_sidecar_t* sidecar);

/**
 * @brief Stream-export a collected output vector slot from workspace directly to a raw or .npy file.
 *        Supports f64 -> f32 narrowing, Kleene NULL quiet-NaN / sentinel handling, and atomic rename.
 */
IMPULSE_API impulse_vm_status_t impulse_vm_export_output_vec(
    const impulse_vm_workspace_t* ws,
    uint32_t output_index,
    const char* path,
    const impulse_sidecar_export_opts_t* opts
);

/**
 * @brief Stream-export a frontier register (f_reg 0..15) directly as dense .bits or sparse .ids/.npy.
 */
IMPULSE_API impulse_vm_status_t impulse_vm_export_frontier(
    const impulse_vm_workspace_t* ws,
    uint8_t f_reg,
    const char* path,
    const impulse_sidecar_export_opts_t* opts
);

/* ============================================================================
 * Lifecycle-1 CompositeSnapshot Builder (P2 Attribute Overlays + P3 Virtual CSR)
 * ============================================================================ */

/** Opaque builder for an immutable CompositeSnapshot over a base .imps snapshot. */
typedef struct impulse_composite_builder impulse_composite_builder_t;

/** Create a builder copying structural metadata from base_snapshot (base_snapshot must outlive built composite). */
IMPULSE_API impulse_vm_status_t impulse_composite_builder_create(
    const impulse_snapshot_t* base_snapshot,
    impulse_composite_builder_t** out_builder
);

/** Add a new domain attribute or shadow an existing one by name (validates count == domain_card(domain_id)). */
IMPULSE_API impulse_vm_status_t impulse_composite_attach_domain_attr(
    impulse_composite_builder_t* builder,
    uint16_t domain_id,
    const char* attr_name,
    const impulse_slice_view_t* slice,
    uint32_t flags
);

/** Add a new relation (edge) attribute or shadow an existing one by name (validates count == edge_count(rel_id)). */
IMPULSE_API impulse_vm_status_t impulse_composite_attach_edge_attr(
    impulse_composite_builder_t* builder,
    uint16_t relation_id,
    const char* attr_name,
    const impulse_slice_view_t* slice,
    uint32_t flags
);

/** Convenience wrappers attaching an open impulse_sidecar_t* as a domain or edge attribute. */
IMPULSE_API impulse_vm_status_t impulse_composite_attach_domain_sidecar(
    impulse_composite_builder_t* builder,
    uint16_t domain_id,
    const char* attr_name,
    const impulse_sidecar_t* sidecar
);

IMPULSE_API impulse_vm_status_t impulse_composite_attach_edge_sidecar(
    impulse_composite_builder_t* builder,
    uint16_t relation_id,
    const char* attr_name,
    const impulse_sidecar_t* sidecar
);

/**
 * P3: Attach a virtual CSR (+ optional CSC) relation over existing base domains.
 * Enforces mandatory upfront O(N_src + E) CSR monotonicity & target-ID bounds validation
 * (and O(N_tgt + E) CSC validation when csc_off/csc_col are provided).
 * If csc_off == NULL, has_csc = false (reverse walks fail fast at bind time; zero VM synthesis).
 */
IMPULSE_API impulse_vm_status_t impulse_composite_attach_relation_csr(
    impulse_composite_builder_t* builder,
    const char* relation_name,
    uint16_t src_domain_id,
    uint16_t tgt_domain_id,
    const impulse_slice_view_t* csr_off,
    const impulse_slice_view_t* csr_col,
    const impulse_slice_view_t* csc_off,
    const impulse_slice_view_t* csc_col,
    const impulse_slice_view_t* csc_edge_ids,
    uint16_t* out_relation_id
);

/** Finalize into an immutable impulse_snapshot_t* (close with impulse_snapshot_close). */
IMPULSE_API impulse_vm_status_t impulse_composite_build(
    impulse_composite_builder_t* builder,
    impulse_snapshot_t** out_composite
);

IMPULSE_API void impulse_composite_builder_destroy(impulse_composite_builder_t* builder);

#ifdef __cplusplus
}
#endif

#endif /* IMPULSE_SIDECAR_H */
