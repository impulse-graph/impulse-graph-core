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
