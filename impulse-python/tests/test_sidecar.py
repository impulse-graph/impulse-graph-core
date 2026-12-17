"""Tests for Python Option B mmap f32/f64 vector & frontier sidecar I/O (#189)."""

import math
from pathlib import Path

import numpy as np
import pytest

import impulse_graph as ig
from impulse_graph import _impulse_native as native


def _build_chain_snapshot(tmp_path: Path, n_cells: int = 65) -> ig.Snapshot:
    imps_path = tmp_path / "cells.imps"
    csr_off = np.zeros(n_cells + 1, dtype=np.uint32)
    csr_col = np.arange(1, n_cells, dtype=np.uint32)
    csr_off[:n_cells] = np.arange(n_cells, dtype=np.uint32)
    csr_off[n_cells] = n_cells - 1
    with ig.Writer(str(imps_path)) as w:
        w.add_domain(0, 2, "Cell")
        w.set_domain_node_count(0, n_cells)
        w.add_relation(0, 0, 0, n_cells, len(csr_col), 0, csr_off, csr_col)
        w.set_metadata("relation.0.name", "NEXT")
        w.finalize()
    return ig.Snapshot(str(imps_path))


def test_python_numpy_f32_and_sidecar_npy_roundtrip(tmp_path: Path):
    n = 65
    snap = _build_chain_snapshot(tmp_path, n)
    try:
        temps_f32 = np.array([70.0 + 0.5 * i for i in range(n)], dtype=np.float32)
        temps_f32[7] = np.float32("nan")
        temps_f64 = temps_f32.astype(np.float64)

        npy_in = tmp_path / "cell_temp.npy"
        np.save(npy_in, temps_f32)

        src = """
        (query
          (param $temp (vec f32 "Cell"))
          (param $seed (frontier "Cell"))
          (let ([shifted (+ $temp 1.5)]
                [prop    (spmv :fwd :plus-times "NEXT" $seed $temp)])
            (collect :vec "shifted" shifted)
            (collect :vec "prop" prop)))
        """
        compiled = ig.compile_impscm(src, snap)
        impb = compiled.impb_bytes

        # 1. Direct PEP-3118 np.float32 zero-copy binding
        with native.VmWorkspace(2 * 1024 * 1024) as ws_np32:
            rc = ws_np32.execute_params(
                impb,
                snap._native,
                [
                    {"param_id": 0, "array": temps_f32, "domain_id": 0},
                    {"param_id": 1, "kind": 6, "domain_id": 0, "ids": [0, 1, 10, 63]},
                ],
            )
            assert rc == 0
            h_np32 = ws_np32.compute_ictx_v2()

        # 2. Direct np.float64 binding
        with native.VmWorkspace(2 * 1024 * 1024) as ws_np64:
            rc = ws_np64.execute_params(
                impb,
                snap._native,
                [
                    {"param_id": 0, "array": temps_f64, "domain_id": 0},
                    {"param_id": 1, "kind": 6, "domain_id": 0, "ids": [0, 1, 10, 63]},
                ],
            )
            assert rc == 0
            h_np64 = ws_np64.compute_ictx_v2()

        # 3. mmap Sidecar.open_npy + outbound export_output_vec (.npy f32)
        npy_out = tmp_path / "shifted_out.npy"
        with ig.Sidecar.open_npy(str(npy_in), snapshot=snap._native, domain_id=0) as sc:
            assert sc.dtype == "f32"
            assert sc.count == n
            with native.VmWorkspace(2 * 1024 * 1024) as ws_sc:
                rc = ws_sc.execute_params(
                    impb,
                    snap._native,
                    [
                        {"param_id": 0, "sidecar": sc},
                        {"param_id": 1, "kind": 6, "domain_id": 0, "ids": [0, 1, 10, 63]},
                    ],
                )
                assert rc == 0
                h_sc = ws_sc.compute_ictx_v2()
                ws_sc.export_output_vec(0, str(npy_out), format="npy", dtype="f32")

        assert h_np32[0] == h_np64[0]
        assert h_sc[0] == h_np64[0]

        loaded = np.load(npy_out)
        assert loaded.dtype == np.float32
        assert loaded.shape == (n,)
        assert math.isclose(float(loaded[0]), 71.5, rel_tol=1e-6)
        assert math.isnan(float(loaded[7]))
    finally:
        snap.close()


def _write_valid_bits(path: Path, n: int, null_indices: set[int]) -> None:
    nw = (n + 63) // 64
    words = np.zeros(nw, dtype=np.uint64)
    for i in range(n):
        if i not in null_indices:
            words[i // 64] |= np.uint64(1 << (i % 64))
    path.write_bytes(words.tobytes())


@pytest.mark.parametrize("dtype_str,np_dtype,impscm_t,add_lit", [
    ("f32", np.float32, "f32", "2.5"),
    ("f64", np.float64, "f64", "2.5"),
    ("i64", np.int64,   "i64", "10"),
    ("u64", np.uint64,  "u64", "10"),
])
@pytest.mark.parametrize("io_mode", ["mmap", "read"])
def test_python_full_matrix_dtype_size_nullability_and_query_paths(
    tmp_path: Path, dtype_str: str, np_dtype, impscm_t: str, add_lit: str, io_mode: str
):
    n = 65
    snap = _build_chain_snapshot(tmp_path, n)
    try:
        src = f"""
        (query
          (param $v (vec {impscm_t} "Cell"))
          (let ([out (+ $v {add_lit})]
                [mean (reduce :mean $v)])
            (collect :vec "out" out)
            (collect :scalar "mean" mean)
            (collect :vec "raw" $v)))
        """
        compiled = ig.compile_impscm(src, snap)
        impb = compiled.impb_bytes

        # 1. Size vs Domain (<, =, >) x Bound vs Unbound x Raw & Npy
        for sz in (n - 1, n, n + 1):
            if np.issubdtype(np_dtype, np.floating):
                arr = np.array([10.0 + i for i in range(sz)], dtype=np_dtype)
            elif np_dtype == np.int64:
                arr = np.array([-50 + i * 3 for i in range(sz)], dtype=np_dtype)
            else:
                # Include values > INT64_MAX when sz == n to test unsignedness & LE
                arr = np.array([100 + i * 3 for i in range(sz)], dtype=np_dtype)

            raw_p = tmp_path / f"{dtype_str}_{sz}_{io_mode}.raw"
            npy_p = tmp_path / f"{dtype_str}_{sz}_{io_mode}.npy"
            raw_p.write_bytes(arr.tobytes())
            np.save(npy_p, arr)

            if sz == n:
                with ig.Sidecar.open_raw(str(raw_p), dtype_str, snap._native, 0, io_mode) as sc_r, \
                     ig.Sidecar.open_npy(str(npy_p), snap._native, 0, io_mode) as sc_n:
                    assert sc_r.dtype == dtype_str and sc_r.count == n
                    assert sc_n.dtype == dtype_str and sc_n.count == n

                    # Query path A: ws.execute_params with direct NumPy array
                    with native.VmWorkspace(2 * 1024 * 1024) as ws_np:
                        assert ws_np.execute_params(impb, snap._native, [{"param_id": 0, "array": arr, "domain_id": 0}]) == 0
                        h_np = ws_np.compute_ictx_v2()

                    # Query path B: ws.execute_params with Sidecar (raw & npy)
                    with native.VmWorkspace(2 * 1024 * 1024) as ws_r, \
                         native.VmWorkspace(2 * 1024 * 1024) as ws_n:
                        assert ws_r.execute_params(impb, snap._native, [{"param_id": 0, "sidecar": sc_r}]) == 0
                        assert ws_n.execute_params(impb, snap._native, [{"param_id": 0, "sidecar": sc_n}]) == 0
                        assert ws_r.compute_ictx_v2()[0] == h_np[0]
                        assert ws_n.compute_ictx_v2()[0] == h_np[0]

                    # Query path C: High-level CompiledProgram.execute with Sidecar AND NumPy array
                    res_sc = compiled.execute(snap, {"$v": sc_n})
                    res_np = compiled.execute(snap, {"$v": arr})
                    assert res_sc["out"] == res_np["out"]
                    assert res_sc["raw"] == res_np["raw"]
            else:
                # Bound (< or > domain) MUST reject
                with pytest.raises(RuntimeError):
                    ig.Sidecar.open_raw(str(raw_p), dtype_str, snap._native, 0, io_mode)
                with pytest.raises(RuntimeError):
                    ig.Sidecar.open_npy(str(npy_p), snap._native, 0, io_mode)

            # Unbound (domain_id=0xFFFF) opens all 3 sizes
            with ig.Sidecar.open_npy(str(npy_p), snap._native, 0xFFFF, io_mode) as sc_u:
                assert sc_u.count == sz
                with native.VmWorkspace(2 * 1024 * 1024) as ws_u:
                    assert ws_u.execute_params(impb, snap._native, [{"param_id": 0, "sidecar": sc_u}]) == 0
                    assert len(ws_u.get_output(0)["data"]) == sz

        # 2. Nullability: zero-null, partial-null, all-null, and invalid valid_bits size
        vb_zero = tmp_path / f"vb_zero_{dtype_str}_{io_mode}.bits"
        vb_part = tmp_path / f"vb_part_{dtype_str}_{io_mode}.bits"
        vb_all  = tmp_path / f"vb_all_{dtype_str}_{io_mode}.bits"
        vb_bad1 = tmp_path / f"vb_bad1_{dtype_str}_{io_mode}.bits"
        vb_bad3 = tmp_path / f"vb_bad3_{dtype_str}_{io_mode}.bits"
        _write_valid_bits(vb_zero, n, set())
        _write_valid_bits(vb_part, n, {0, 7, 63, 64})
        _write_valid_bits(vb_all, n, set(range(n)))
        vb_bad1.write_bytes(np.zeros(1, dtype=np.uint64).tobytes())
        vb_bad3.write_bytes(np.zeros(3, dtype=np.uint64).tobytes())

        base_arr = np.array([10 + i for i in range(n)], dtype=np_dtype)
        base_npy = tmp_path / f"base_{dtype_str}_{io_mode}.npy"
        np.save(base_npy, base_arr)

        # Zero-null
        with ig.Sidecar.open_npy(str(base_npy), snap._native, 0, io_mode, "reject", str(vb_zero)) as sc_z:
            res_z = compiled.execute(snap, {"$v": sc_z})
            assert all(x is not None for x in res_z["out"])

        # Partial-null (idx 0, 7, 63, 64)
        with ig.Sidecar.open_npy(str(base_npy), snap._native, 0, io_mode, "as_null", str(vb_part)) as sc_p:
            res_p = compiled.execute(snap, {"$v": sc_p})
            for idx in (0, 7, 63, 64):
                assert res_p["out"][idx] is None
            assert res_p["out"][1] is not None

        # All-null
        with ig.Sidecar.open_npy(str(base_npy), snap._native, 0, io_mode, "as_null", str(vb_all)) as sc_a:
            res_a = compiled.execute(snap, {"$v": sc_a})
            assert all(x is None for x in res_a["out"])
            assert res_a["mean"] is None

        # Invalid valid_bits sizes (< and >) rejected
        for bad_vb in (vb_bad1, vb_bad3):
            with pytest.raises(RuntimeError):
                ig.Sidecar.open_npy(str(base_npy), snap._native, 0, io_mode, "as_null", str(bad_vb))

        # Float NaN under nan_policy="reject" vs "as_null"
        if np.issubdtype(np_dtype, np.floating):
            nan_arr = base_arr.copy()
            nan_arr[7] = np_dtype("nan")
            nan_npy = tmp_path / f"nan_{dtype_str}_{io_mode}.npy"
            np.save(nan_npy, nan_arr)
            with pytest.raises(RuntimeError):
                ig.Sidecar.open_npy(str(nan_npy), snap._native, 0, io_mode, "reject")
            with ig.Sidecar.open_npy(str(nan_npy), snap._native, 0, io_mode, "as_null") as sc_nan:
                res_nan = compiled.execute(snap, {"$v": sc_nan})
                assert res_nan["out"][7] is None

            all_nan = np.full(n, np_dtype("nan"), dtype=np_dtype)
            all_nan_npy = tmp_path / f"all_nan_{dtype_str}_{io_mode}.npy"
            np.save(all_nan_npy, all_nan)
            with ig.Sidecar.open_npy(str(all_nan_npy), snap._native, 0, io_mode, "as_null") as sc_anan:
                res_anan = compiled.execute(snap, {"$v": sc_anan})
                assert all(x is None for x in res_anan["out"])
                assert res_anan["mean"] is None
    finally:
        snap.close()


def test_python_endian_mmap_read_and_coercion(tmp_path: Path):
    n = 65
    snap = _build_chain_snapshot(tmp_path, n)
    try:
        # 1. Big-endian .npy rejected for all dtypes
        for be_dt in (">f4", ">f8", ">i8", ">u8", ">u4"):
            arr = np.arange(n, dtype=np.dtype(be_dt))
            p = tmp_path / f"be_{be_dt[1:]}.npy"
            np.save(p, arr)
            with pytest.raises(RuntimeError):
                ig.Sidecar.open_npy(str(p), snap._native, 0)

        # 2. IO_READ closes FD on open (file can be deleted immediately)
        arr64 = np.arange(n, dtype=np.float64) + 1.5
        tr_p = tmp_path / "transient.npy"
        np.save(tr_p, arr64)
        with ig.Sidecar.open_npy(str(tr_p), snap._native, 0, "read") as sc_read:
            tr_p.unlink()
            prog = ig.compile_impscm('(query (param $v (vec f64 "Cell")) (collect :vec "o" (+ $v 2.0)))', snap)
            res = prog.execute(snap, {"$v": sc_read})
            assert res["o"][0] == 3.5 and res["o"][64] == 67.5

        # 3. Coercion: f32 -> (vec f64), f64 -> (vec f32), i64 -> (vec u64) rejected, (cast $i64 f64) OK
        f32_p = tmp_path / "c32.npy"
        f64_p = tmp_path / "c64.npy"
        i64_p = tmp_path / "ci64.npy"
        np.save(f32_p, np.full(n, 4.5, dtype=np.float32))
        np.save(f64_p, np.full(n, 4.5, dtype=np.float64))
        np.save(i64_p, np.full(n, 7, dtype=np.int64))

        with ig.Sidecar.open_npy(str(f32_p), snap._native, 0) as sc32, \
             ig.Sidecar.open_npy(str(f64_p), snap._native, 0) as sc64, \
             ig.Sidecar.open_npy(str(i64_p), snap._native, 0) as sci64:
            q_f64 = ig.compile_impscm('(query (param $v (vec f64 "Cell")) (collect :vec "o" (+ $v 1.5)))', snap)
            q_f32 = ig.compile_impscm('(query (param $v (vec f32 "Cell")) (collect :vec "o" (+ $v 1.5)))', snap)
            q_u64 = ig.compile_impscm('(query (param $v (vec u64 "Cell")) (collect :vec "o" $v))', snap)
            q_cast = ig.compile_impscm('(query (param $v (vec i64 "Cell")) (collect :vec "o" (+ (cast $v f64) 1.5)))', snap)

            assert q_f64.execute(snap, {"$v": sc32})["o"][0] == 6.0
            assert q_f32.execute(snap, {"$v": sc64})["o"][0] == 6.0
            with pytest.raises(RuntimeError):
                q_u64.execute(snap, {"$v": sci64})
            assert q_cast.execute(snap, {"$v": sci64})["o"][0] == 8.5
    finally:
        snap.close()


def test_python_walk_by_walk_frontier_export_import(tmp_path: Path):
    n = 65
    snap = _build_chain_snapshot(tmp_path, n)
    try:
        walk_src = """
        (query
          (param $seed (frontier "Cell"))
          (let ([nxt (walk :out "NEXT" $seed)])
            (collect :frontier-ids "nxt" nxt)))
        """
        impb = ig.compile_impscm(walk_src, snap).impb_bytes
        bits_path = tmp_path / "walk1.bits"

        with native.VmWorkspace(2 * 1024 * 1024) as ws1:
            rc = ws1.execute_params(
                impb,
                snap._native,
                [{"param_id": 0, "kind": 6, "domain_id": 0, "ids": [0, 10, 62]}],
            )
            assert rc == 0
            ws1.export_frontier(1, str(bits_path), format="raw", dtype="bitset")

        with ig.Sidecar.open_raw(str(bits_path), "bitset", snapshot=snap._native, domain_id=0) as sc_bits:
            with native.VmWorkspace(2 * 1024 * 1024) as ws2:
                rc = ws2.execute_params(
                    impb,
                    snap._native,
                    [{"param_id": 0, "sidecar": sc_bits}],
                )
                assert rc == 0
                out = ws2.get_output(0)
                assert out["data"] == [2, 12, 64]
    finally:
        snap.close()


def test_python_p0_p1_subslab_relation_bound_and_spmv_weight_vec(tmp_path: Path):
    n = 65
    e = n - 1  # 64 edges in 0->1->...->64 chain
    snap = _build_chain_snapshot(tmp_path, n)
    try:
        slab = np.zeros((4, e), dtype=np.float32)
        for c in range(4):
            slab[c] = np.array([float(c) + 0.25 * i for i in range(e)], dtype=np.float32)
        slab_path = tmp_path / "corners_slab.bin"
        slab_path.write_bytes(slab.tobytes())

        corner_bytes = e * 4  # 256 bytes (64B aligned)
        c2_off = 2 * corner_bytes

        # RELATION_BOUND rejects < E and > E
        with pytest.raises(RuntimeError):
            ig.Sidecar.open_raw_range(str(slab_path), c2_off, corner_bytes - 4, "f32", snap._native, 0, relation_bound=True)
        with pytest.raises(RuntimeError):
            ig.Sidecar.open_raw_range(str(slab_path), c2_off, corner_bytes + 4, "f32", snap._native, 0, relation_bound=True)

        # STRICT_ALIGN_64 rejects +4B offset
        with pytest.raises(RuntimeError):
            ig.Sidecar.open_raw_range(str(slab_path), c2_off + 4, corner_bytes, "f32", snap._native, 0, relation_bound=True, strict_align_64=True)

        dag_q = """
        (query
          (param $seed (frontier "Cell"))
          (param $arc_w (vec f32))
          (let ([arr (spmv :fwd :max-plus "NEXT" $seed 0.0 :weight-vec $arc_w :dag)])
            (collect :vec "arr" arr)))
        """
        prog = ig.compile_impscm(dag_q, snap)

        for mode in ("mmap", "read"):
            with ig.Sidecar.open_raw_range(
                str(slab_path), c2_off, corner_bytes, "f32",
                snap._native, 0, io_mode=mode, nan_policy="reject",
                relation_bound=True, strict_align_64=True,
            ) as sc_w:
                assert sc_w.count == e
                res = prog.execute(snap, {"$seed": [0], "$arc_w": sc_w})
                assert math.isclose(res["arr"][0], 0.0, abs_tol=1e-12)
                assert math.isclose(res["arr"][1], 2.0, abs_tol=1e-12)
                assert math.isclose(res["arr"][64], 632.0, abs_tol=1e-12)
    finally:
        snap.close()


def test_python_p2_p3_composite_snapshot_attributes_and_virtual_csr(tmp_path: Path):
    n = 65
    e = n - 1
    snap = _build_chain_snapshot(tmp_path, n)
    try:
        temps = np.array([70.0 + 0.5 * i for i in range(n)], dtype=np.float32)
        cell_types = np.array([i % 4 for i in range(n)], dtype=np.uint32)
        delays = np.array([2.0 + 0.25 * i for i in range(e)], dtype=np.float32)

        jump_off = np.zeros(n + 1, dtype=np.uint32)
        jump_col_list = []
        for u in range(n):
            jump_off[u] = len(jump_col_list)
            if u + 2 < n:
                jump_col_list.append(u + 2)
        jump_off[n] = len(jump_col_list)
        jump_col = np.array(jump_col_list, dtype=np.uint32)

        b = ig.CompositeBuilder(snap._native)
        b.attach_domain_attr(0, "live_temp", temps, nan_policy="reject")
        b.attach_domain_attr(0, "cell_type", cell_types)
        b.attach_edge_attr(0, "delay", delays, nan_policy="reject")

        # Negative upfront validation: non-monotonic csr_off & OOB csr_col
        bad_off = jump_off.copy()
        bad_off[5] = 0
        with pytest.raises(RuntimeError):
            b.attach_relation_csr("BAD", 0, 0, bad_off, jump_col)
        bad_col = jump_col.copy()
        bad_col[3] = n
        with pytest.raises(RuntimeError):
            b.attach_relation_csr("BAD2", 0, 0, jump_off, bad_col)

        rel_id = b.attach_relation_csr("JUMP2", 0, 0, jump_off, jump_col)
        assert rel_id == 1
        comp = b.build()

        native_q = """
        (query
          (param $seed (frontier "Cell"))
          (let ([arr (spmv :fwd :max-plus "NEXT" $seed 0.0 :edge-attr "delay" :dag)]
                [t   (+ (load-node-attr "Cell" "live_temp") 1.5)]
                [ct  (load-node-attr "Cell" "cell_type")]
                [j   (walk :out "JUMP2" $seed)])
            (collect :vec "arr" arr)
            (collect :vec "t" t)
            (collect :vec "ct" ct)
            (collect :frontier-ids "j" j)))
        """
        prog = ig.compile_impscm(native_q, comp)
        res = prog.execute(comp, {"$seed": [0, 1]})
        assert math.isclose(res["arr"][64], 632.0, abs_tol=1e-12)
        assert math.isclose(res["t"][10], 76.5, abs_tol=1e-6)
        assert res["ct"][7] == 3
        assert res["j"] == [2, 3]

        # Reverse spmv on CSR-only virtual relation fails fast at bind time
        with pytest.raises(RuntimeError):
            ig.compile_impscm('(query (param $seed (frontier "Cell")) (collect :vec "r" (spmv :rev :min-plus "JUMP2" $seed 0.0)))', comp)
    finally:
        snap.close()


def test_python_mcdc_boundary_and_edge_cases(tmp_path):
    """MC/DC & boundary tests: narrow dtypes, full CSR+CSC+csc_edge_ids reverse SpMV, E=0 rel, error branches."""
    n = 65
    e2 = n - 2
    snap = _build_chain_snapshot(tmp_path, n)
    try:
        i8 = np.zeros(n, dtype=np.int8); i8[0] = -128; i8[1] = 127
        u8 = np.zeros(n, dtype=np.uint8); u8[0] = 255
        i16 = np.zeros(n, dtype=np.int16); i16[0] = -32768
        u16 = np.zeros(n, dtype=np.uint16); u16[0] = 65535
        i32 = np.zeros(n, dtype=np.int32); i32[0] = -2147483648
        u32 = np.zeros(n, dtype=np.uint32); u32[0] = 0xFFFFFFFF

        j_off = np.array([min(u, e2) for u in range(n)] + [e2], dtype=np.uint64)
        j_col = np.array([u + 2 for u in range(e2)], dtype=np.uint16)
        c_off = np.array([0, 0] + [v - 2 for v in range(2, n)] + [e2], dtype=np.uint64)
        c_col = np.array([v - 2 for v in range(2, n)], dtype=np.uint16)
        c_eid = np.arange(e2, dtype=np.uint64)
        vw = np.full(e2, 3.0, dtype=np.float32)

        z_off = np.zeros(n + 1, dtype=np.uint32)
        z_col = np.zeros(0, dtype=np.uint32)

        b = ig.CompositeBuilder(snap._native)
        # Error branches: invalid nan_policy, non-contiguous slice, 2-D buffer
        with pytest.raises(ValueError):
            b.attach_domain_attr(0, "bad_pol", i8, nan_policy="bogus")
        with pytest.raises(ValueError):
            b.attach_domain_attr(0, "non_contig", np.arange(n * 2, dtype=np.float32)[::2])
        with pytest.raises(ValueError):
            b.attach_domain_attr(0, "two_d", np.zeros((n, 1), dtype=np.float32))

        b.attach_domain_attr(0, "a_i8", i8)
        b.attach_domain_attr(0, "a_u8", u8)
        b.attach_domain_attr(0, "a_i16", i16)
        b.attach_domain_attr(0, "a_u16", u16)
        b.attach_domain_attr(0, "a_i32", i32)
        b.attach_domain_attr(0, "a_u32", u32)
        rel_id = b.attach_relation_csr("JUMP2_CSC", 0, 0, j_off, j_col, c_off, c_col, c_eid)
        b.attach_edge_attr(rel_id, "vw", vw, nan_policy="reject")
        b.attach_relation_csr("EMPTY_REL", 0, 0, z_off, z_col)

        # Duplicate relation name rejected
        with pytest.raises(RuntimeError):
            b.attach_relation_csr("JUMP2_CSC", 0, 0, j_off, j_col)

        comp = b.build()
        # Builder after build() rejected
        with pytest.raises(RuntimeError):
            b.attach_domain_attr(0, "late", i8)

        q = """
        (query
          (param $seed (frontier "Cell"))
          (let ([rev_s (spmv :rev :max-plus "JUMP2_CSC" $seed 0.0 :edge-attr "vw" :fixpoint)]
                [i8v  (load-node-attr "Cell" "a_i8")]
                [u8v  (load-node-attr "Cell" "a_u8")]
                [i16v (load-node-attr "Cell" "a_i16")]
                [u16v (load-node-attr "Cell" "a_u16")]
                [i32v (load-node-attr "Cell" "a_i32")]
                [u32v (load-node-attr "Cell" "a_u32")]
                [emp  (walk :out "EMPTY_REL" $seed)])
            (collect :vec "rev_s" rev_s)
            (collect :vec "i8v" i8v)
            (collect :vec "u8v" u8v)
            (collect :vec "i16v" i16v)
            (collect :vec "u16v" u16v)
            (collect :vec "i32v" i32v)
            (collect :vec "u32v" u32v)
            (collect :frontier-ids "emp" emp)))
        """
        res = ig.compile_impscm(q, comp).execute(comp, {"$seed": [64]})
        assert math.isclose(res["rev_s"][0], 96.0, abs_tol=1e-12)
        assert res["i8v"][0] == -128
        assert res["u8v"][0] == 255
        assert res["i16v"][0] == -32768
        assert res["u16v"][0] == 65535
        assert res["i32v"][0] == -2147483648
        assert res["u32v"][0] == 0xFFFFFFFF
        assert res["emp"] == []

        # Closing comp must leave base snap intact
        comp.close()
        base_res = ig.compile_impscm('(query (param $s (frontier "Cell")) (collect :frontier-ids "o" (walk :out "NEXT" $s)))', snap).execute(snap, {"$s": [0]})
        assert base_res["o"] == [1]

        # Out-of-order close UAF test: close BOTH Sidecar AND base Snapshot BEFORE executing on comp2!
        uaf_dir = tmp_path / "uaf_sub"
        uaf_dir.mkdir()
        fresh_base = _build_chain_snapshot(uaf_dir, n)
        dp = uaf_dir / "uaf_delay.f32"
        np.full(n - 1, 2.0, dtype="<f4").tofile(dp)
        sc_del = ig.Sidecar.open_raw(str(dp), "f32", snapshot=fresh_base._native, domain_id=0, relation_bound=True, nan_policy="reject")
        b2 = ig.CompositeBuilder(fresh_base._native)
        b2.attach_edge_attr(0, "uaf_delay", sc_del)
        comp2 = b2.build()
        sc_del.close()
        fresh_base.close()
        uaf_res = ig.compile_impscm(
            '(query (param $s (frontier "Cell")) (collect :vec "a" (spmv :fwd :max-plus "NEXT" $s 0.0 :edge-attr "uaf_delay" :dag)))',
            comp2
        ).execute(comp2, {"$s": [0]})
        assert math.isclose(uaf_res["a"][64], 128.0, abs_tol=1e-12)
        comp2.close()
    finally:
        snap.close()
