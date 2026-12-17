//! Spec v0.9.0 C-ABI FFI Exports

use crate::reader::SnapshotReader;
use crate::spec::*;
use std::ffi::CStr;
use std::os::raw::c_char;

pub const IMPULSE_TESTCTRL_NEVER_CORRUPT: i32 = 20;
pub const IMPULSE_TESTCTRL_OPTIMIZATIONS: i32 = 15;
pub const IMPULSE_TESTCTRL_FAULT_INSTALL: i32 = 5;
pub const IMPULSE_TESTCTRL_FAULT_CONFIG: i32 = 6;
pub const IMPULSE_TESTCTRL_FAULT_STATUS: i32 = 7;

#[no_mangle]
pub extern "C" fn impulse_rust_version() -> u32 {
    IMPULSE_VERSION_PACKED as u32
}

/// Opens an Impulse snapshot file via C-ABI FFI.
///
/// # Safety
/// Caller must ensure `file_path` is a valid null-terminated C string pointer and `out_status` points to valid memory or is null.
#[no_mangle]
pub unsafe extern "C" fn impulse_snapshot_open_rs(
    file_path: *const c_char,
    out_status: *mut ImpulseError,
) -> *mut SnapshotReader {
    if file_path.is_null() {
        if !out_status.is_null() {
            *out_status = ImpulseError::InvalidArgument;
        }
        return std::ptr::null_mut();
    }

    let c_str = CStr::from_ptr(file_path);
    let path_str = match c_str.to_str() {
        Ok(s) => s,
        Err(_) => {
            if !out_status.is_null() {
                *out_status = ImpulseError::InvalidArgument;
            }
            return std::ptr::null_mut();
        }
    };

    match SnapshotReader::open(path_str) {
        Ok(reader) => {
            if !out_status.is_null() {
                *out_status = ImpulseError::Ok;
            }
            Box::into_raw(Box::new(reader))
        }
        Err(err) => {
            if !out_status.is_null() {
                *out_status = err;
            }
            std::ptr::null_mut()
        }
    }
}

/// Closes a SnapshotReader handle previously returned by `impulse_snapshot_open_rs`.
///
/// # Safety
/// Caller must ensure `reader` was created by `impulse_snapshot_open_rs` and is not dereferenced after closing.
#[no_mangle]
pub unsafe extern "C" fn impulse_snapshot_close_rs(reader: *mut SnapshotReader) {
    if !reader.is_null() {
        let _ = Box::from_raw(reader);
    }
}

/// Queries whether an edge exists between `src_id` and `tgt_id` in the specified relation.
///
/// # Safety
/// Caller must ensure `reader` points to a valid `SnapshotReader` instance or is null.
#[no_mangle]
pub unsafe extern "C" fn impulse_snapshot_is_adjacent_rs(
    reader: *const SnapshotReader,
    relation_index: usize,
    src_id: u64,
    tgt_id: u64,
) -> bool {
    if reader.is_null() {
        return false;
    }
    let reader_ref = &*reader;
    let Ok(rel_idx) = u16::try_from(relation_index) else {
        return false;
    };
    reader_ref
        .is_adjacent(rel_idx, src_id, tgt_id)
        .unwrap_or(false)
}

#[repr(C)]
pub struct impulse_snapshot_t {
    _private: [u8; 0],
}

#[repr(C)]
pub struct impulse_vm_context_t {
    _private: [u8; 0],
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct impulse_instruction_t {
    pub opcode: u8,
    pub flags: u8,
    pub dst_reg: u16,
    pub payload: u32,
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct impulse_vm_state_t {
    pub pc: u32,
    pub reserved: u32,
    pub flags: u64,
    pub registers: [u64; 64],
    pub register_types: [u8; 64],
    pub query_context: *mut impulse_vm_context_t,
    pub call_stack: [u32; 8],
    pub call_stack_depth: u32,
    pub reserved_padding2: u32,
}

#[repr(C)]
pub struct impulse_stmt_t {
    _private: [u8; 0],
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct impulse_column_desc_t {
    pub name: [u8; 32],
    pub type_code: u8,
    pub element_size: u8,
    pub is_nullable: bool,
    pub reserved: u8,
    pub dimension: u32,
    pub byte_offset_in_buf: usize,
    pub data_ptr: *const std::ffi::c_void,
    pub null_bitmap: *const u64,
}

#[repr(C)]
#[derive(Debug, Copy, Clone)]
pub struct impulse_execution_result_t {
    pub status: i32,
    pub row_count: usize,
    pub column_count: u32,
    pub reserved: u32,
    pub total_bytes_written: usize,
    pub data_ptr: *const std::ffi::c_void,
    pub scalar_value: u64,
}

pub const IMPULSE_LANG_IMPSCM: i32 = 0;
pub const IMPULSE_LANG_IMPK: i32 = 1;
pub const IMPULSE_LANG_IMPLOG: i32 = 2;
pub const IMPULSE_LANG_CYPHER: i32 = 3;
pub const IMPULSE_LANG_CEL: i32 = 4;

extern "C" {
    pub fn impulse_snapshot_open(
        file_path: *const std::os::raw::c_char,
        out_status: *mut i32,
    ) -> *mut impulse_snapshot_t;
    pub fn impulse_snapshot_close(snapshot: *mut impulse_snapshot_t);
    pub fn impulse_snapshot_max_node_count(snapshot: *const impulse_snapshot_t) -> u64;

    pub fn impulse_vm_context_create(
        snapshot: *const impulse_snapshot_t,
    ) -> *mut impulse_vm_context_t;
    pub fn impulse_vm_context_destroy(ctx: *mut impulse_vm_context_t);
    pub fn impulse_vm_context_get_vector_size(ctx: *const impulse_vm_context_t) -> usize;
    pub fn impulse_vm_context_get_float_vector(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> *const f32;

    pub fn impulse_vm_context_acquire_bitset(ctx: *mut impulse_vm_context_t) -> i32;
    pub fn impulse_vm_context_release_bitset(ctx: *mut impulse_vm_context_t, handle: usize);
    pub fn impulse_vm_context_bitset_add(
        ctx: *mut impulse_vm_context_t,
        handle: usize,
        node_id: u64,
    );
    pub fn impulse_vm_context_bitset_test(
        ctx: *const impulse_vm_context_t,
        handle: usize,
        node_id: u64,
    ) -> bool;
    pub fn impulse_vm_context_bitset_get_word(
        ctx: *const impulse_vm_context_t,
        handle: usize,
        word_idx: usize,
    ) -> u64;

    pub fn impulse_vm_context_get_double_vector(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> *const f64;
    pub fn impulse_vm_context_get_node_vector(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> *const u64;
    pub fn impulse_vm_context_node_vector_size(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> usize;
    pub fn impulse_vm_context_float_vector_size(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> usize;
    pub fn impulse_vm_context_lane_frontier_num_lanes(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> u32;
    pub fn impulse_vm_context_lane_frontier_width(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> u32;
    pub fn impulse_vm_context_lane_frontier_active_mask(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> u64;
    pub fn impulse_vm_context_lane_frontier_node_count(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> usize;
    pub fn impulse_vm_context_lane_frontier_data(
        ctx: *const impulse_vm_context_t,
        handle: usize,
    ) -> *const u64;
    pub fn impulse_vm_context_set_fuel(ctx: *mut impulse_vm_context_t, fuel: u64);

    // SQLite-Style Runtime Test Control & Branch Coverage C-ABI Hooks
    pub fn impulse_test_control(op: i32, ...) -> i32;
    pub fn impulse_test_is_never_corrupt() -> i32;
    pub fn impulse_test_set_never_corrupt(flag: i32);
    pub fn impulse_test_get_opt_disable_mask() -> u32;
    pub fn impulse_test_set_opt_disable_mask(mask: u32);
    pub fn impulse_vm_branch_coverage_reset();
    pub fn impulse_vm_branch_coverage_set_enabled(enabled: i32);
    pub fn impulse_vm_branch_coverage_is_enabled() -> i32;
    pub fn impulse_vm_branch_coverage_summary(
        out_total_sites: *mut u32,
        out_fully_covered_sites: *mut u32,
        out_missing_branches: *mut u32,
    );

    // Compiler Functions
    pub fn impulse_compile_query(
        snapshot: *const impulse_snapshot_t,
        script: *const c_char,
        lang: i32,
        out_instructions: *mut impulse_instruction_t,
        out_capacity: usize,
        out_count: *mut usize,
    ) -> i32;

    pub fn impulse_compile_to_impas(
        snapshot: *const impulse_snapshot_t,
        script: *const c_char,
        lang: i32,
        out_impas_buffer: *mut c_char,
        out_capacity: usize,
        out_bytes_written: *mut usize,
    ) -> i32;

    pub fn impulse_compile_and_execute(
        snapshot: *const impulse_snapshot_t,
        script: *const c_char,
        lang: i32,
        state: *mut impulse_vm_state_t,
        input_seed: u64,
    ) -> i32;
}

#[repr(C)]
pub struct impulse_vm_workspace_t {
    _private: [u8; 0],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct impulse_vm_memory_plan_t {
    pub min_scratch_bytes: usize,
    pub guaranteed_scratch_bytes: usize,
    pub max_result_bytes: usize,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct impulse_vm_validation_t {
    pub status: i32,
    pub bad_pc: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct impulse_vm_param_binding_t {
    pub param_id: u32,
    pub kind: u32,
    pub domain_id: u16,
    pub reserved: u16,
    pub count: u32,
    pub scalar_bits: u64,
    pub data_ptr: *const std::ffi::c_void,
    pub valid_bits: *const u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct impulse_vm_params_t {
    pub gas_limit: u64,
    pub geometry_override: *const std::ffi::c_void,
    pub bindings: *const impulse_vm_param_binding_t,
    pub binding_count: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct impulse_vm_output_view_t {
    pub slot: u16,
    pub elem_tag: u8,
    pub reserved: u8,
    pub length: u32,
    pub i64_data: *const i64,
    pub f64_data: *const f64,
    pub valid_bits: *const u64,
    pub bool_data_bits: *const u64,
}

pub const IMPULSE_VM_PARAM_FRONTIER_IDS: u32 = 6;
pub const IMPULSE_VM_PARAM_VEC_I64: u32 = 7;
pub const IMPULSE_VM_PARAM_VEC_U64: u32 = 8;
pub const IMPULSE_VM_PARAM_VEC_F64: u32 = 9;
pub const IMPULSE_VM_PARAM_VEC_F32: u32 = 10;
pub const IMPULSE_VM_PARAM_FRONTIER_BITSET: u32 = 11;

pub const IMPULSE_VM_PARAM_FLAG_DOMAIN_BOUND: u16 = 0x0001;
pub const IMPULSE_VM_PARAM_FLAG_BORROW_ZERO_COPY: u16 = 0x0002;
pub const IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL: u16 = 0x0004;
pub const IMPULSE_VM_PARAM_FLAG_NAN_REJECT: u16 = 0x0008;

pub const IMPULSE_SIDECAR_DTYPE_AUTO: u32 = 0;
pub const IMPULSE_SIDECAR_F32: u32 = 1;
pub const IMPULSE_SIDECAR_F64: u32 = 2;
pub const IMPULSE_SIDECAR_I64: u32 = 3;
pub const IMPULSE_SIDECAR_U64: u32 = 4;
pub const IMPULSE_SIDECAR_FRONTIER_BITSET: u32 = 5;
pub const IMPULSE_SIDECAR_FRONTIER_U32: u32 = 6;
pub const IMPULSE_SIDECAR_FRONTIER_U64: u32 = 7;

pub const IMPULSE_SIDECAR_IO_MMAP: u32 = 0;
pub const IMPULSE_SIDECAR_IO_READ: u32 = 1;
pub const IMPULSE_SIDECAR_FMT_RAW: u32 = 0;
pub const IMPULSE_SIDECAR_FMT_NPY: u32 = 1;
pub const IMPULSE_SIDECAR_EXPORT_ATOMIC: u32 = 0x0001;
pub const IMPULSE_SIDECAR_EXPORT_STRICT_NO_NULLS: u32 = 0x0002;
pub const IMPULSE_SIDECAR_DOMAIN_UNBOUND: u16 = 0xFFFF;

#[repr(C)]
pub struct impulse_sidecar_t {
    _private: [u8; 0],
}

pub const IMPULSE_SIDECAR_I8: u32 = 8;
pub const IMPULSE_SIDECAR_I16: u32 = 9;
pub const IMPULSE_SIDECAR_I32: u32 = 10;
pub const IMPULSE_SIDECAR_U8: u32 = 11;
pub const IMPULSE_SIDECAR_U16: u32 = 12;
pub const IMPULSE_SIDECAR_U32: u32 = 13;

#[repr(C)]
pub struct impulse_composite_builder_t {
    _private: [u8; 0],
}

pub const IMPULSE_VM_ERR_ALIGNMENT: u32 = 19;
pub const IMPULSE_VM_PARAM_FLAG_RELATION_BOUND: u16 = 0x0010;
pub const IMPULSE_VM_PARAM_FLAG_STRICT_ALIGN_64: u16 = 0x0020;

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct impulse_slice_view_t {
    pub struct_size: u32,
    pub dtype: u32,
    pub count: u64,
    pub data_ptr: *const std::ffi::c_void,
    pub valid_bits_ptr: *const u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct impulse_sidecar_open_opts_t {
    pub struct_size: u32,
    pub io_mode: u32,
    pub flags: u32,
    pub domain_id: u16,
    pub reserved: u16,
    pub valid_bits_path: *const c_char,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct impulse_sidecar_export_opts_t {
    pub struct_size: u32,
    pub format: u32,
    pub target_dtype: u32,
    pub flags: u32,
    pub int_null_sentinel: i64,
    pub valid_bits_path: *const c_char,
}

extern "C" {
    pub fn impulse_vm_validate(
        impb_bytes: *const std::ffi::c_void,
        impb_len: usize,
    ) -> impulse_vm_validation_t;
    pub fn impulse_vm_plan_memory(
        impb_bytes: *const std::ffi::c_void,
        impb_len: usize,
        snapshot: *const impulse_snapshot_t,
        max_dop: u16,
        out_plan: *mut impulse_vm_memory_plan_t,
    ) -> i32;
    pub fn impulse_workspace_init(
        scratch_buf: *mut std::ffi::c_void,
        scratch_bytes: usize,
        out_ws: *mut *mut impulse_vm_workspace_t,
    ) -> i32;
    pub fn impulse_vm_prepare_snapshot(snapshot: *const impulse_snapshot_t) -> i32;
    pub fn impulse_vm_execute(
        impb_bytes: *const std::ffi::c_void,
        impb_len: usize,
        snapshot: *const impulse_snapshot_t,
        params: *const impulse_vm_params_t,
        scratch_ws: *mut impulse_vm_workspace_t,
        result_buf: *mut std::ffi::c_void,
        result_cap: usize,
        out_result_bytes: *mut usize,
    ) -> i32;
    pub fn impulse_vm_get_output_count(ws: *const impulse_vm_workspace_t) -> u32;
    pub fn impulse_vm_get_output(
        ws: *const impulse_vm_workspace_t,
        index: u32,
        out_view: *mut impulse_vm_output_view_t,
    ) -> i32;
}

extern "C" {
    // SQLite-Style Statement Lifecycle
    pub fn impulse_stmt_prepare(
        snapshot: *const impulse_snapshot_t,
        query_text: *const c_char,
        out_stmt: *mut *mut impulse_stmt_t,
    ) -> i32;
    pub fn impulse_stmt_buffer_size(stmt: *const impulse_stmt_t) -> usize;
    pub fn impulse_stmt_finalize(stmt: *mut impulse_stmt_t);

    pub fn impulse_stmt_bind_node(
        stmt: *mut impulse_stmt_t,
        param: *const c_char,
        node_id: u64,
    ) -> i32;
    pub fn impulse_stmt_bind_nodes(
        stmt: *mut impulse_stmt_t,
        param: *const c_char,
        node_ids: *const u64,
        count: usize,
    ) -> i32;
    pub fn impulse_stmt_bind_bitset(
        stmt: *mut impulse_stmt_t,
        param: *const c_char,
        words: *const u64,
        word_count: usize,
    ) -> i32;
    pub fn impulse_stmt_bind_roaring(
        stmt: *mut impulse_stmt_t,
        param: *const c_char,
        bytes: *const u8,
        len: usize,
    ) -> i32;
    pub fn impulse_stmt_bind_int(stmt: *mut impulse_stmt_t, param: *const c_char, val: i64) -> i32;
    pub fn impulse_stmt_bind_uint(stmt: *mut impulse_stmt_t, param: *const c_char, val: u64)
        -> i32;
    pub fn impulse_stmt_bind_float(
        stmt: *mut impulse_stmt_t,
        param: *const c_char,
        val: f64,
    ) -> i32;
    pub fn impulse_stmt_bind_str(
        stmt: *mut impulse_stmt_t,
        param: *const c_char,
        str: *const c_char,
    ) -> i32;
    pub fn impulse_stmt_bind_uuid(
        stmt: *mut impulse_stmt_t,
        param: *const c_char,
        uuid_bytes: *const u8,
    ) -> i32;
    pub fn impulse_stmt_bind_vector(
        stmt: *mut impulse_stmt_t,
        param: *const c_char,
        data: *const f32,
        dim: usize,
    ) -> i32;

    pub fn impulse_stmt_execute(
        stmt: *mut impulse_stmt_t,
        buffer: *mut std::ffi::c_void,
        buffer_size: usize,
    ) -> i32;
    pub fn impulse_stmt_row_count(stmt: *const impulse_stmt_t) -> usize;
    pub fn impulse_stmt_column_count(stmt: *const impulse_stmt_t) -> u32;
    pub fn impulse_stmt_column_name(stmt: *const impulse_stmt_t, col_idx: u32) -> *const c_char;
    pub fn impulse_stmt_column_type(stmt: *const impulse_stmt_t, col_idx: u32) -> u8;
    pub fn impulse_stmt_column_dim(stmt: *const impulse_stmt_t, col_idx: u32) -> u32;
    pub fn impulse_stmt_column_data(
        stmt: *const impulse_stmt_t,
        col_idx: u32,
    ) -> *const std::ffi::c_void;
    pub fn impulse_stmt_column_is_null(
        stmt: *const impulse_stmt_t,
        col_idx: u32,
        row_idx: usize,
    ) -> bool;

    pub fn impulse_exec(
        snapshot: *const impulse_snapshot_t,
        query_text: *const c_char,
        seed_node: u64,
        out_result: *mut impulse_execution_result_t,
    ) -> i32;

    // Secondary Non-Vector Index Construction C-ABI Functions (impulse_index.h)
    pub fn impulse_index_build_permutation(
        attr_data: *const std::ffi::c_void,
        element_count: usize,
        type_code: u8,
        out_bytes: *mut *mut std::ffi::c_void,
        out_size: *mut usize,
    ) -> i32;
    pub fn impulse_index_permutation_range_query(
        index_bytes: *const std::ffi::c_void,
        index_size: usize,
        min_val: f64,
        max_val: f64,
        attr_data: *const std::ffi::c_void,
        out_node_ids: *mut u32,
        max_nodes: usize,
        out_count: *mut usize,
    ) -> i32;

    pub fn impulse_index_build_zone_map(
        attr_data: *const std::ffi::c_void,
        element_count: usize,
        type_code: u8,
        out_bytes: *mut *mut std::ffi::c_void,
        out_size: *mut usize,
    ) -> i32;
    pub fn impulse_index_zone_map_filter(
        index_bytes: *const std::ffi::c_void,
        index_size: usize,
        min_val: f64,
        max_val: f64,
        out_page_bitmask: *mut u64,
        max_words: usize,
        out_eligible_pages: *mut usize,
    ) -> i32;

    pub fn impulse_index_build_inverted_bitset(
        keys: *const *const c_char,
        count: usize,
        out_bytes: *mut *mut std::ffi::c_void,
        out_size: *mut usize,
    ) -> i32;
    pub fn impulse_index_inverted_bitset_lookup(
        index_bytes: *const std::ffi::c_void,
        index_size: usize,
        query_key: *const c_char,
        out_words: *mut *const u64,
        out_num_words: *mut usize,
    ) -> i32;

    pub fn impulse_index_build_minimal_perfect_hash(
        keys: *const *const c_char,
        count: usize,
        out_bytes: *mut *mut std::ffi::c_void,
        out_size: *mut usize,
    ) -> i32;
    pub fn impulse_index_minimal_perfect_hash_lookup(
        index_bytes: *const std::ffi::c_void,
        index_size: usize,
        query_key: *const c_char,
        out_node_id: *mut u32,
    ) -> i32;

    pub fn impulse_index_build_trigram(
        keys: *const *const c_char,
        count: usize,
        out_bytes: *mut *mut std::ffi::c_void,
        out_size: *mut usize,
    ) -> i32;
    pub fn impulse_index_trigram_search(
        index_bytes: *const std::ffi::c_void,
        index_size: usize,
        query_str: *const c_char,
        out_words: *mut u64,
        max_words: usize,
        out_num_words: *mut usize,
    ) -> i32;

    pub fn impulse_index_build_domain_split(
        keys: *const *const c_char,
        count: usize,
        out_bytes: *mut *mut std::ffi::c_void,
        out_size: *mut usize,
    ) -> i32;
    pub fn impulse_index_domain_split_lookup(
        index_bytes: *const std::ffi::c_void,
        index_size: usize,
        domain_str: *const c_char,
        out_words: *mut *const u64,
        out_num_words: *mut usize,
    ) -> i32;

    pub fn impulse_index_build_temporal_interval(
        interval_data: *const std::ffi::c_void,
        count: usize,
        type_code: u8,
        out_bytes: *mut *mut std::ffi::c_void,
        out_size: *mut usize,
    ) -> i32;
    pub fn impulse_index_temporal_interval_query(
        index_bytes: *const std::ffi::c_void,
        index_size: usize,
        target_time: u64,
        out_node_ids: *mut u32,
        max_nodes: usize,
        out_count: *mut usize,
    ) -> i32;

    pub fn impulse_index_free(ptr: *mut std::ffi::c_void);

    // Sidecar Vector & Frontier I/O (v0.12)
    pub fn impulse_sidecar_open_raw(
        path: *const c_char,
        dtype: u32,
        snapshot: *const impulse_snapshot_t,
        opts: *const impulse_sidecar_open_opts_t,
        out_sidecar: *mut *mut impulse_sidecar_t,
    ) -> u32;
    pub fn impulse_sidecar_open_raw_range(
        path: *const c_char,
        byte_offset: u64,
        byte_len: u64,
        dtype: u32,
        snapshot: *const impulse_snapshot_t,
        opts: *const impulse_sidecar_open_opts_t,
        out_sidecar: *mut *mut impulse_sidecar_t,
    ) -> u32;
    pub fn impulse_sidecar_from_slice(
        slice: *const impulse_slice_view_t,
        snapshot: *const impulse_snapshot_t,
        opts: *const impulse_sidecar_open_opts_t,
        out_sidecar: *mut *mut impulse_sidecar_t,
    ) -> u32;
    pub fn impulse_vm_serialize_outputs_aligned(
        ws: *const impulse_vm_workspace_t,
        out_buf: *mut std::ffi::c_void,
        out_cap: usize,
        out_bytes: *mut usize,
    ) -> u32;
    pub fn impulse_vm_result_buf_get_output(
        aligned_buf: *const std::ffi::c_void,
        buf_bytes: usize,
        index: u32,
        out: *mut impulse_vm_output_view_t,
    ) -> i32;
    pub fn impulse_sidecar_open_npy(
        path: *const c_char,
        snapshot: *const impulse_snapshot_t,
        opts: *const impulse_sidecar_open_opts_t,
        out_sidecar: *mut *mut impulse_sidecar_t,
    ) -> u32;
    pub fn impulse_sidecar_as_binding(
        sidecar: *const impulse_sidecar_t,
        param_id: u32,
        out_binding: *mut impulse_vm_param_binding_t,
    ) -> u32;
    pub fn impulse_sidecar_dtype(sidecar: *const impulse_sidecar_t) -> u32;
    pub fn impulse_sidecar_count(sidecar: *const impulse_sidecar_t) -> u64;
    pub fn impulse_sidecar_close(sidecar: *mut impulse_sidecar_t);
    pub fn impulse_vm_export_output_vec(
        ws: *const impulse_vm_workspace_t,
        output_index: u32,
        path: *const c_char,
        opts: *const impulse_sidecar_export_opts_t,
    ) -> u32;
    pub fn impulse_vm_export_frontier(
        ws: *const impulse_vm_workspace_t,
        f_reg: u8,
        path: *const c_char,
        opts: *const impulse_sidecar_export_opts_t,
    ) -> u32;
    pub fn impulse_composite_builder_create(
        base_snapshot: *const impulse_snapshot_t,
        out_builder: *mut *mut impulse_composite_builder_t,
    ) -> u32;
    pub fn impulse_composite_attach_domain_attr(
        builder: *mut impulse_composite_builder_t,
        domain_id: u16,
        attr_name: *const c_char,
        slice: *const impulse_slice_view_t,
        flags: u32,
    ) -> u32;
    pub fn impulse_composite_attach_edge_attr(
        builder: *mut impulse_composite_builder_t,
        relation_id: u16,
        attr_name: *const c_char,
        slice: *const impulse_slice_view_t,
        flags: u32,
    ) -> u32;
    pub fn impulse_composite_attach_domain_sidecar(
        builder: *mut impulse_composite_builder_t,
        domain_id: u16,
        attr_name: *const c_char,
        sidecar: *const impulse_sidecar_t,
    ) -> u32;
    pub fn impulse_composite_attach_edge_sidecar(
        builder: *mut impulse_composite_builder_t,
        relation_id: u16,
        attr_name: *const c_char,
        sidecar: *const impulse_sidecar_t,
    ) -> u32;
    pub fn impulse_composite_attach_relation_csr(
        builder: *mut impulse_composite_builder_t,
        relation_name: *const c_char,
        src_domain_id: u16,
        tgt_domain_id: u16,
        csr_off: *const impulse_slice_view_t,
        csr_col: *const impulse_slice_view_t,
        csc_off: *const impulse_slice_view_t,
        csc_col: *const impulse_slice_view_t,
        csc_edge_ids: *const impulse_slice_view_t,
        out_relation_id: *mut u16,
    ) -> u32;
    pub fn impulse_composite_build(
        builder: *mut impulse_composite_builder_t,
        out_composite: *mut *mut impulse_snapshot_t,
    ) -> u32;
    pub fn impulse_composite_builder_destroy(builder: *mut impulse_composite_builder_t);
}
