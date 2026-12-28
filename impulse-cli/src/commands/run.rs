//! Canonical v0.11 `.impb` execution command using the 2-buffer caller-owned lifecycle.

use impulse_graph::ffi::{
    impulse_sidecar_as_binding, impulse_sidecar_close, impulse_sidecar_export_opts_t,
    impulse_sidecar_open_npy, impulse_sidecar_open_opts_t, impulse_sidecar_open_raw,
    impulse_sidecar_t, impulse_snapshot_close, impulse_snapshot_open, impulse_snapshot_t,
    impulse_test_control, impulse_test_set_never_corrupt, impulse_test_set_opt_disable_mask,
    impulse_vm_branch_coverage_reset, impulse_vm_branch_coverage_set_enabled, impulse_vm_execute,
    impulse_vm_export_frontier, impulse_vm_export_output_vec, impulse_vm_get_output,
    impulse_vm_get_output_count, impulse_vm_memory_plan_t, impulse_vm_output_view_t,
    impulse_vm_param_binding_t, impulse_vm_params_t, impulse_vm_plan_memory,
    impulse_vm_prepare_snapshot, impulse_vm_validate, impulse_vm_workspace_t,
    impulse_workspace_init, IMPULSE_SIDECAR_DOMAIN_UNBOUND, IMPULSE_SIDECAR_DTYPE_AUTO,
    IMPULSE_SIDECAR_EXPORT_ATOMIC, IMPULSE_SIDECAR_F32, IMPULSE_SIDECAR_F64,
    IMPULSE_SIDECAR_FMT_NPY, IMPULSE_SIDECAR_FMT_RAW, IMPULSE_SIDECAR_FRONTIER_BITSET,
    IMPULSE_SIDECAR_FRONTIER_U32, IMPULSE_SIDECAR_FRONTIER_U64, IMPULSE_SIDECAR_I64,
    IMPULSE_SIDECAR_IO_MMAP, IMPULSE_SIDECAR_U64, IMPULSE_TESTCTRL_FAULT_CONFIG,
    IMPULSE_TESTCTRL_FAULT_INSTALL, IMPULSE_TESTCTRL_NEVER_CORRUPT, IMPULSE_TESTCTRL_OPTIMIZATIONS,
    IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL, IMPULSE_VM_PARAM_FRONTIER_IDS, IMPULSE_VM_PARAM_SCALAR_F64,
    IMPULSE_VM_PARAM_SCALAR_I64, IMPULSE_VM_PARAM_SCALAR_U64,
};
use std::alloc::{alloc_zeroed, dealloc, Layout};
use std::ffi::CString;
use std::fs::File;
use std::io::Read;
use std::path::Path;
use std::ptr;

#[derive(Debug, Clone, Default)]
pub struct RunVerifyOptions {
    pub input_f64: Option<f64>,
    pub verify: bool,
    pub never_corrupt: bool,
    pub opt_disable_mask: u64,
    pub diff_opt: bool,
    pub fault_sim: Option<(i32, i32)>,
    pub branch_cov: bool,
    pub param_files: Vec<String>,
    pub export_vecs: Vec<String>,
    pub export_frontiers: Vec<String>,
}

fn parse_dtype_str(s: &str) -> Result<u32, Box<dyn std::error::Error>> {
    match s {
        "" | "auto" => Ok(IMPULSE_SIDECAR_DTYPE_AUTO),
        "f32" | "float32" => Ok(IMPULSE_SIDECAR_F32),
        "f64" | "float64" => Ok(IMPULSE_SIDECAR_F64),
        "i64" | "int64" => Ok(IMPULSE_SIDECAR_I64),
        "u64" | "uint64" => Ok(IMPULSE_SIDECAR_U64),
        "bitset" | "bits" => Ok(IMPULSE_SIDECAR_FRONTIER_BITSET),
        "u32" | "ids32" => Ok(IMPULSE_SIDECAR_FRONTIER_U32),
        "ids64" => Ok(IMPULSE_SIDECAR_FRONTIER_U64),
        _ => Err(format!("Unsupported sidecar dtype '{}'", s).into()),
    }
}

struct SidecarGuard(*mut impulse_sidecar_t);

impl Drop for SidecarGuard {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe { impulse_sidecar_close(self.0) };
        }
    }
}

pub fn run(
    snapshot_path: &Path,
    bytecode_path: &Path,
    input_val: u64,
) -> Result<(), Box<dyn std::error::Error>> {
    run_with_options(
        snapshot_path,
        bytecode_path,
        input_val,
        &RunVerifyOptions::default(),
    )
}

struct SnapshotGuard(*mut impulse_snapshot_t);

impl Drop for SnapshotGuard {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe { impulse_snapshot_close(self.0) };
        }
    }
}

pub fn run_with_options(
    snapshot_path: &Path,
    bytecode_path: &Path,
    input_val: u64,
    opts: &RunVerifyOptions,
) -> Result<(), Box<dyn std::error::Error>> {
    unsafe {
        impulse_test_set_never_corrupt(if opts.never_corrupt { 1 } else { 0 });
        let _ = impulse_test_control(
            IMPULSE_TESTCTRL_NEVER_CORRUPT,
            if opts.never_corrupt { 1i32 } else { 0i32 },
        );
        impulse_test_set_opt_disable_mask(opts.opt_disable_mask as u32);
        let _ = impulse_test_control(IMPULSE_TESTCTRL_OPTIMIZATIONS, opts.opt_disable_mask as u32);
        if let Some((delay, repeat)) = opts.fault_sim {
            let _ = impulse_test_control(IMPULSE_TESTCTRL_FAULT_INSTALL, 1i32);
            let _ = impulse_test_control(IMPULSE_TESTCTRL_FAULT_CONFIG, delay, repeat);
        }
        if opts.branch_cov {
            impulse_vm_branch_coverage_reset();
            impulse_vm_branch_coverage_set_enabled(1);
        }
    }

    let c_path = CString::new(snapshot_path.to_str().ok_or("Invalid snapshot path")?)?;
    let mut status = 0i32;
    let snap: *mut impulse_snapshot_t =
        unsafe { impulse_snapshot_open(c_path.as_ptr(), &mut status) };
    if snap.is_null() {
        return Err(format!("Failed to open snapshot: status code {}", status).into());
    }
    let _snap_guard = SnapshotGuard(snap);

    let mut prog_bytes = Vec::new();
    File::open(bytecode_path)?.read_to_end(&mut prog_bytes)?;
    if prog_bytes.len() < 32 {
        return Err("Bytecode file too small for IMPB v11 header".into());
    }

    unsafe {
        if opts.verify {
            let vr = impulse_vm_validate(prog_bytes.as_ptr().cast(), prog_bytes.len());
            if vr.status != 0 {
                return Err(format!(
                    "Validation failed: status={} at pc={}",
                    vr.status, vr.bad_pc
                )
                .into());
            }
        }

        let _ = impulse_vm_prepare_snapshot(snap);

        let mut plan = impulse_vm_memory_plan_t::default();
        let prc = impulse_vm_plan_memory(
            prog_bytes.as_ptr().cast(),
            prog_bytes.len(),
            snap,
            1,
            &mut plan,
        );
        if prc != 0 {
            return Err(format!("impulse_vm_plan_memory failed: {}", prc).into());
        }

        let scratch_len = plan.guaranteed_scratch_bytes.max(1024 * 1024);
        let layout = Layout::from_size_align(scratch_len, 128)?;
        let raw_buf = alloc_zeroed(layout);
        if raw_buf.is_null() {
            return Err("Failed to allocate aligned workspace buffer".into());
        }

        let mut ws: *mut impulse_vm_workspace_t = ptr::null_mut();
        let wrc = impulse_workspace_init(raw_buf.cast(), scratch_len, &mut ws);
        if wrc != 0 || ws.is_null() {
            dealloc(raw_buf, layout);
            return Err(format!("impulse_workspace_init failed: {}", wrc).into());
        }

        // Infer seed domain from first WALK/SPMV instruction's relation domain (fallback 0)
        // and inspect OP_LOAD_PARAM(0x07) for param_id=0 to bind scalar vs frontier accurately.
        let mut seed_domain: u16 = 0;
        let mut param0_scalar_kind: Option<u32> = None;
        {
            let reader_opt = impulse_graph::SnapshotReader::open(snapshot_path).ok();
            let word_count =
                u32::from_le_bytes(prog_bytes[8..12].try_into().unwrap_or([0; 4])) as usize;
            let code_end = (32 + word_count * 8).min(prog_bytes.len());
            let chunks = prog_bytes[32..code_end].as_chunks::<8>().0;
            let mut found_walk = false;
            let mut idx = 0usize;
            while idx < chunks.len() {
                let w = u64::from_le_bytes(chunks[idx]);
                let op = (w & 0xFF) as u8;
                let subop = ((w >> 8) & 0x0F) as u8;
                let flags = ((w >> 12) & 0x0F) as u8;
                if op == 0x07 && param0_scalar_kind.is_none() {
                    let param_id = ((w >> 32) & 0xFFFF) as u16;
                    let expected_hi = ((w >> 48) & 0xFFFF) as u16;
                    if param_id == 0 && subop == 0 {
                        param0_scalar_kind = Some(match expected_hi {
                            1 => IMPULSE_VM_PARAM_SCALAR_I64,
                            3 => IMPULSE_VM_PARAM_SCALAR_F64,
                            _ => IMPULSE_VM_PARAM_SCALAR_U64,
                        });
                    } else if param_id == 0 && subop == 1 && expected_hi != 0xFFFF {
                        seed_domain = expected_hi;
                        found_walk = true;
                    }
                }
                if !found_walk
                    && (op == 0x30 || op == 0x31 || op == 0x34 || op == 0x35 || op == 0x3B)
                {
                    let is_rev = match op {
                        0x30 => matches!(subop, 1 | 5 | 6 | 9),
                        0x31 => subop >= 8,
                        0x34 => matches!(subop, 1 | 3 | 10 | 12),
                        0x35 => matches!(subop, 1 | 3),
                        _ => false,
                    };
                    let rel_id = ((w >> 32) & 0xFFFF) as usize;
                    if let Some(ref reader) = reader_opt {
                        if let Some(rel) = reader.relations().get(rel_id) {
                            seed_domain = if is_rev {
                                rel.tgt_domain_id
                            } else {
                                rel.src_domain_id
                            };
                        }
                    }
                    found_walk = true;
                }
                // Skip trailing 64-bit payload word on FLAG_EXTENDED (0x08) instructions.
                idx += if (flags & 0x08) != 0 { 2 } else { 1 };
            }
        }

        let seed = input_val;
        let mut sidecars: Vec<SidecarGuard> = Vec::new();
        let mut bindings: Vec<impulse_vm_param_binding_t> = Vec::new();
        let mut param0_overridden = false;

        for spec in &opts.param_files {
            // Format: <param_id>=<path>[:<dtype>[:<domain_id>]]
            let (id_part, rhs) = spec.split_once('=').ok_or_else(|| {
                format!(
                    "Invalid --param-file spec '{}' (expected id=path[:dtype[:domain_id]])",
                    spec
                )
            })?;
            let param_id: u32 = id_part.parse()?;
            if param_id == 0 {
                param0_overridden = true;
            }
            let parts: Vec<&str> = rhs.split(':').collect();
            let path_str = parts[0];
            let dtype_str = if parts.len() >= 2 { parts[1] } else { "" };
            let domain_id: u16 = if parts.len() >= 3 && !parts[2].is_empty() {
                parts[2].parse()?
            } else {
                IMPULSE_SIDECAR_DOMAIN_UNBOUND
            };
            let c_p = CString::new(path_str)?;
            let open_opts = impulse_sidecar_open_opts_t {
                struct_size: std::mem::size_of::<impulse_sidecar_open_opts_t>() as u32,
                io_mode: IMPULSE_SIDECAR_IO_MMAP,
                flags: IMPULSE_VM_PARAM_FLAG_NAN_AS_NULL as u32,
                domain_id,
                reserved: 0,
                valid_bits_path: ptr::null(),
            };
            let mut sc: *mut impulse_sidecar_t = ptr::null_mut();
            let ost = if path_str.ends_with(".npy") {
                impulse_sidecar_open_npy(c_p.as_ptr(), snap, &open_opts, &mut sc)
            } else {
                let dt = parse_dtype_str(dtype_str)?;
                impulse_sidecar_open_raw(c_p.as_ptr(), dt, snap, &open_opts, &mut sc)
            };
            if ost != 0 || sc.is_null() {
                dealloc(raw_buf, layout);
                return Err(
                    format!("Failed to open sidecar '{}': status {}", path_str, ost).into(),
                );
            }
            let mut b = std::mem::zeroed::<impulse_vm_param_binding_t>();
            let bst = impulse_sidecar_as_binding(sc, param_id, &mut b);
            sidecars.push(SidecarGuard(sc));
            if bst != 0 {
                dealloc(raw_buf, layout);
                return Err(format!("impulse_sidecar_as_binding failed: {}", bst).into());
            }
            bindings.push(b);
        }

        if !param0_overridden {
            if let Some(scalar_kind) = param0_scalar_kind {
                let scalar_bits = if scalar_kind == IMPULSE_VM_PARAM_SCALAR_F64 {
                    opts.input_f64.unwrap_or(seed as f64).to_bits()
                } else {
                    seed
                };
                bindings.push(impulse_vm_param_binding_t {
                    param_id: 0,
                    kind: scalar_kind,
                    domain_id: seed_domain,
                    reserved: 0,
                    count: 0,
                    scalar_bits,
                    data_ptr: ptr::null(),
                    valid_bits: ptr::null(),
                });
            } else {
                bindings.push(impulse_vm_param_binding_t {
                    param_id: 0,
                    kind: IMPULSE_VM_PARAM_FRONTIER_IDS,
                    domain_id: seed_domain,
                    reserved: 0,
                    count: 1,
                    scalar_bits: 0,
                    data_ptr: (&seed as *const u64).cast(),
                    valid_bits: ptr::null(),
                });
            }
        }

        let params = impulse_vm_params_t {
            gas_limit: u64::MAX,
            geometry_override: ptr::null(),
            bindings: bindings.as_ptr(),
            binding_count: bindings.len() as u32,
        };

        let mut out_bytes = 0usize;
        let rc = impulse_vm_execute(
            prog_bytes.as_ptr().cast(),
            prog_bytes.len(),
            snap,
            &params,
            ws,
            ptr::null_mut(),
            0,
            &mut out_bytes,
        );

        let mut export_err: Option<String> = None;
        if rc == 0 {
            let out_cnt = impulse_vm_get_output_count(ws);
            println!("Execution succeeded (IMPULSE_VM_OK, outputs={})", out_cnt);
            if out_cnt > 0 {
                let mut ov = std::mem::zeroed::<impulse_vm_output_view_t>();
                if impulse_vm_get_output(ws, 0u32, &mut ov) == 1 {
                    println!("  slot[0]: elem_tag={}, length={}", ov.elem_tag, ov.length);
                }
            }
            for spec in &opts.export_vecs {
                if let Some((slot_part, rhs)) = spec.split_once('=') {
                    let slot: u32 = slot_part.parse()?;
                    let parts: Vec<&str> = rhs.split(':').collect();
                    let path_str = parts[0];
                    let dt = parse_dtype_str(if parts.len() >= 2 { parts[1] } else { "auto" })?;
                    let fmt = if path_str.ends_with(".npy") {
                        IMPULSE_SIDECAR_FMT_NPY
                    } else {
                        IMPULSE_SIDECAR_FMT_RAW
                    };
                    let c_out = CString::new(path_str)?;
                    let eopts = impulse_sidecar_export_opts_t {
                        struct_size: std::mem::size_of::<impulse_sidecar_export_opts_t>() as u32,
                        format: fmt,
                        target_dtype: dt,
                        flags: IMPULSE_SIDECAR_EXPORT_ATOMIC,
                        int_null_sentinel: 0,
                        valid_bits_path: ptr::null(),
                    };
                    let est = impulse_vm_export_output_vec(ws, slot, c_out.as_ptr(), &eopts);
                    if est != 0 {
                        export_err = Some(format!("export-vec '{}' failed: status {}", spec, est));
                        break;
                    }
                }
            }
            if export_err.is_none() {
                for spec in &opts.export_frontiers {
                    if let Some((reg_part, rhs)) = spec.split_once('=') {
                        let f_reg: u8 = reg_part.parse()?;
                        let parts: Vec<&str> = rhs.split(':').collect();
                        let path_str = parts[0];
                        let dt = parse_dtype_str(if parts.len() >= 2 { parts[1] } else { "auto" })?;
                        let fmt = if path_str.ends_with(".npy") {
                            IMPULSE_SIDECAR_FMT_NPY
                        } else {
                            IMPULSE_SIDECAR_FMT_RAW
                        };
                        let c_out = CString::new(path_str)?;
                        let eopts = impulse_sidecar_export_opts_t {
                            struct_size: std::mem::size_of::<impulse_sidecar_export_opts_t>()
                                as u32,
                            format: fmt,
                            target_dtype: dt,
                            flags: IMPULSE_SIDECAR_EXPORT_ATOMIC,
                            int_null_sentinel: 0,
                            valid_bits_path: ptr::null(),
                        };
                        let est = impulse_vm_export_frontier(ws, f_reg, c_out.as_ptr(), &eopts);
                        if est != 0 {
                            export_err =
                                Some(format!("export-frontier '{}' failed: status {}", spec, est));
                            break;
                        }
                    }
                }
            }
        }

        drop(sidecars);
        dealloc(raw_buf, layout);

        if let Some(err) = export_err {
            return Err(err.into());
        }
        if rc != 0 {
            return Err(format!("ImpulseVM execution failed with status {}", rc).into());
        }
    }
    Ok(())
}
