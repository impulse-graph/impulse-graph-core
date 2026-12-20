import os
import tempfile

import numpy as np

from impulse_graph import Snapshot, Writer, compile_impk


def _build_kernel_snapshot(path: str) -> None:
    w = Writer(path)
    w.add_domain(0, 1, "Node")
    w.set_domain_node_count(0, 4)

    # Relation 0: EDGE — undirected triangle {0, 1, 2} + tail 2-3 (symmetric CSR + CSC)
    edge_off = [0, 2, 4, 7, 8]
    edge_tgt = [1, 2, 0, 2, 0, 1, 3, 2]
    w.add_relation_ex(
        0, 0, 0, 4, 8, 0, edge_off, edge_tgt, edge_off, edge_tgt, name="EDGE"
    )

    # Relation 1: NEXT — directed 4-node DAG 0 -> 1 -> 2 -> 3 (CSR + CSC)
    w.add_relation_ex(
        0, 0, 0, 4, 3, 0, [0, 1, 2, 3, 3], [1, 2, 3], [0, 0, 1, 2, 3], [0, 1, 2], name="NEXT"
    )
    w.finalize()


def test_all_16_graph_kernels_python_fluent():
    with tempfile.TemporaryDirectory() as tmpdir:
        path = os.path.join(tmpdir, "kernels.imps")
        _build_kernel_snapshot(path)

        with Snapshot(path) as snap:
            k = snap.kernels()

            # 0: cc
            assert list(k.cc("EDGE")) == [0, 0, 0, 0]
            # 1: kcore
            assert list(k.kcore("EDGE")) == [2, 2, 2, 1]
            # 2: kcore_frontier
            assert list(k.kcore_frontier("EDGE", 2)) == [True, True, True, False]
            # 3: triangles
            assert k.triangles("EDGE") == 1
            # 4: triangles_vec
            assert list(k.triangles_vec("EDGE")) == [1, 1, 1, 0]
            # 5: bfs_levels (single seed + depth cap)
            assert list(k.bfs_levels("NEXT", 0)) == [0, 1, 2, 3]
            assert list(k.bfs_levels("NEXT", [0], max_depth=2)) == [0, 1, 2, -1]
            # 6: bfs_parent
            assert list(k.bfs_parent("NEXT", 0)) == [0, 0, 1, 2]
            # 7: sssp_delta
            assert np.isclose(k.sssp_delta("NEXT", 0)[3], 3.0)
            # 8: pagerank_pull
            assert np.isclose(np.sum(k.pagerank_pull("EDGE", 0.85, 10)), 1.0, atol=1e-6)
            # 9: scc
            assert list(k.scc("EDGE")) == [0, 0, 0, 0]
            # 10: topo_sort
            assert list(k.topo_sort("NEXT")) == [0, 1, 2, 3]
            # 11: lpa
            assert len(k.lpa("EDGE", 5)) == 4
            # 12: msf_boruvka
            assert np.isclose(k.msf_boruvka("EDGE"), 3.0)
            # 13: ppr_acl
            assert k.ppr_acl("EDGE", 0, 0.5, 2)[0] >= 0.5
            # 14: link_pred_cn
            assert k.link_pred_cn("EDGE", 0)[3] == 1
            # 15: link_pred_jaccard
            assert np.isclose(k.link_pred_jaccard("EDGE", 0)[3], 0.5)

            # Multi-statement ImpK composition via compile_impk
            prog = compile_impk("f = kcore_frontier(EDGE, 2)\nd = bfs_levels(EDGE, f)", snap)
            out = prog.execute(snap)
            assert list(out["d"]) == [0, 0, 0, 1]
