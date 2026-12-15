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
    IMPULSE_SIDECAR_FRONTIER_U64    = 7  /* Sparse dense node IDs uint64_t LE (8B/elem) */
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

/** Configuration options for impulse_sidecar_open_raw / impulse_sidecar_open_npy. */
typedef struct impulse_sidecar_open_opts {
    uint32_t    struct_size;     /* Must be sizeof(impulse_sidecar_open_opts_t) */
    uint32_t    io_mode;         /* impulse_sidecar_io_mode_t (default: IMPULSE_SIDECAR_IO_MMAP) */
    uint32_t    flags;           /* IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL (default) | NAN_REJECT */
    uint16_t    domain_id;       /* IMPULSE_SIDECAR_DOMAIN_UNBOUND (0xFFFF) or target domain ID */
    uint16_t    reserved;        /* MBZ */
    const char* valid_bits_path; /* Optional paired .valid.bits file (NULL => none) */
} impulse_sidecar_open_opts_t;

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
 *        (and bitset tail padding / sparse ID bounds).
 */
IMPULSE_API impulse_vm_status_t impulse_sidecar_open_raw(
    const char* path,
    impulse_sidecar_dtype_t dtype,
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

#ifdef __cplusplus
}
#endif

#endif /* IMPULSE_SIDECAR_H */
