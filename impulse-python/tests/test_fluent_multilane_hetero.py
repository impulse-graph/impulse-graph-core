"""
End-to-end tests for v0.11 Python fluent Traversal, MultiLaneTraversal (0x60..0x66),
and heterogeneous KG Writer constructors (`from_hetero_edgelists`, `from_pyg_hetero`,
and upgraded `from_networkx` / `from_scipy` with named relations + reverse CSC).
"""

import os
import tempfile
import types

import numpy as np
import pytest

from impulse_graph import Snapshot, Writer


def _build_mini_biomed_kg(path: str):
    """Build a small heterogeneous biomedical KG mirroring Hetionet schema."""
    drivers = ["BRCA1", "BRCA2", "EGFR", "MYC", "KRAS", "PIK3CA", "BRAF", "ERBB2"]
    safety = ["KCNH2_SAFE", "SCN5A_SAFE"]

    # Disease -> Gene (DaG)
    dag = [
        ("DOID:10652", "BRCA1"),
        ("DOID:10652", "EGFR"),
        ("DOID:99999", "KCNH2_SAFE"),
    ]
    # Gene -> Pathway (GpPW)
    gppw = [
        ("BRCA1", "PW_DNA_REPAIR"),
        ("BRCA2", "PW_DNA_REPAIR"),
        ("EGFR", "PW_RTK_SIG"),
        ("KRAS", "PW_RTK_SIG"),
        ("KCNH2_SAFE", "PW_CARDIAC"),
    ]
    # Gene -> Gene PPI (GiG) — each gene interacts with a signaling hub gene H_<g>
    # plus direct self/neighbor edges so 1-hop GiG reaches known target genes
    gig = [(g, f"T_{g}") for g in drivers + safety]
    gig += [("BRCA1", "BRCA2"), ("EGFR", "KRAS")]

    # Compound -> Gene (CbG)
    # DB_SAFE_HIT binds 6 driver targets (T_BRCA1..T_PIK3CA), 0 safety targets -> MUST PASS
    # DB_TOXIC    binds 6 driver targets + T_KCNH2_SAFE                       -> MUST BE EXCLUDED
    # DB_WEAK     binds only 4 driver targets                                 -> MUST BE EXCLUDED
    # DB_PATHWAY  binds BRCA2 & KRAS (reachable via 4-hop DOID:10652 -> DaG -> GpPW <- GpPW <- CbG)
    cbg = []
    for g in drivers[:6]:
        cbg.append(("DB_SAFE_HIT", f"T_{g}"))
        cbg.append(("DB_TOXIC", f"T_{g}"))
    cbg.append(("DB_TOXIC", "T_KCNH2_SAFE"))
    for g in drivers[:4]:
        cbg.append(("DB_WEAK", f"T_{g}"))
    cbg.append(("DB_PATHWAY", "BRCA2"))
    cbg.append(("DB_PATHWAY", "KRAS"))
    cbg.append(("DB_CARDIAC_ONLY", "KCNH2_SAFE"))

    return Writer.from_hetero_edgelists(
        path,
        {
            ("Disease", "DaG", "Gene"): dag,
            ("Gene", "GpPW", "Pathway"): gppw,
            ("Gene", "GiG", "Gene"): gig,
            ("Compound", "CbG", "Gene"): cbg,
        },
        include_csc=True,
    )


def test_hetero_kg_4hop_drug_repurposing():
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "mini_hetionet.imps")
        _build_mini_biomed_kg(path)

        with Snapshot(path) as snap:
            # 4-hop Hetionet pattern: Disease -> DaG -> Gene -> GpPW -> Pathway <- GpPW <- Gene <- CbG <- Compound
            candidates = (
                snap.domain("Disease")
                .from_key("DOID:10652")
                .out("DaG")
                .out("GpPW")
                .in_("GpPW")
                .in_("CbG")
                .to_key_set()
            )
            assert candidates == {"DB_PATHWAY"}

            # Verify reverse CSC works from Pathway -> Gene -> Disease
            diseases = (
                snap.domain("Pathway")
                .from_key("PW_DNA_REPAIR")
                .in_("GpPW")
                .in_("DaG")
                .to_key_set()
            )
            assert diseases == {"DOID:10652"}

            # Domain mismatch must fail fast
            with pytest.raises(ValueError, match="Cannot traverse relation"):
                snap.domain("Gene").from_key("BRCA1").out("DaG")


def test_multilane_oncology_panel_quorum_and_avoid():
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "mini_hetionet.imps")
        _build_mini_biomed_kg(path)

        drivers = ["BRCA1", "BRCA2", "EGFR", "MYC", "KRAS", "PIK3CA", "BRAF", "ERBB2"]
        safety = ["KCNH2_SAFE", "SCN5A_SAFE"]

        with Snapshot(path) as snap:
            safe_hits = (
                snap.domain("Gene")
                .multi_lane()
                .from_keys(drivers + safety)
                .out("GiG")
                .in_("CbG")
                .must_hit_at_least(5, drivers)
                .must_avoid_all(safety)
                .to_key_set()
            )
            assert safe_hits == {"DB_SAFE_HIT"}

            # Without safety avoidance, DB_TOXIC also meets the >=5 driver quorum
            unfiltered_hits = (
                snap.domain("Gene")
                .multi_lane()
                .from_keys(drivers + safety)
                .out("GiG")
                .in_("CbG")
                .must_hit_at_least(5, drivers)
                .to_key_set()
            )
            assert unfiltered_hits == {"DB_SAFE_HIT", "DB_TOXIC"}

            # Extract single lane for safety gene KCNH2_SAFE -> hits DB_TOXIC
            toxic_only = (
                snap.domain("Gene")
                .multi_lane()
                .from_keys(drivers + safety)
                .out("GiG")
                .in_("CbG")
                .extract_lane("KCNH2_SAFE")
                .to_key_set()
            )
            assert toxic_only == {"DB_TOXIC"}


def test_multilane_groups_and_reduce_and():
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "mini_hetionet.imps")
        _build_mini_biomed_kg(path)

        with Snapshot(path) as snap:
            # Group lane 0 = {BRCA1, BRCA2}, lane 1 = {EGFR, KRAS}
            # Both lanes hit DB_SAFE_HIT and DB_TOXIC via GiG -> in_("CbG")
            both_lanes = (
                snap.domain("Gene")
                .multi_lane()
                .from_key_groups([("BRCA1", 0), ("BRCA2", 0), ("EGFR", 1), ("KRAS", 1)])
                .out("GiG")
                .in_("CbG")
                .all_lanes_hit()
                .to_key_set()
            )
            assert "DB_SAFE_HIT" in both_lanes
            assert "DB_TOXIC" in both_lanes


def test_networkx_string_keys_fluent_and_fixpoint():
    nx = pytest.importorskip("networkx")
    G = nx.DiGraph()
    G.add_edges_from([
        ("A", "B"),
        ("B", "C"),
        ("C", "D"),
        ("A", "E"),
        ("E", "D"),
    ])

    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "nx_str.imps")
        Writer.from_networkx(path, G, domain_name="Gene", relation_name="REGULATES", include_csc=True)

        with Snapshot(path) as snap:
            # Forward 2-hop
            two_hop = snap.domain("Gene").from_key("A").out("REGULATES").out("REGULATES").to_key_set()
            assert two_hop == {"C", "D"}

            # Reverse CSC from D
            parents = snap.domain("Gene").from_key("D").in_("REGULATES").to_key_set()
            assert parents == {"C", "E"}

            # Transitive closure (repeat_until_stable)
            desc = snap.domain("Gene").from_key("A").repeat_until_stable("REGULATES").to_key_set()
            assert desc == {"A", "B", "C", "D", "E"}

            # Multi-lane fixpoint from A (lane 0) and C (lane 1) -> common reachable = {C, D}
            common = (
                snap.domain("Gene")
                .multi_lane()
                .from_keys(["A", "C"])
                .repeat_until_stable("REGULATES")
                .all_lanes_hit()
                .to_key_set()
            )
            assert common == {"C", "D"}


def test_scipy_named_relation_and_csc():
    sp = pytest.importorskip("scipy.sparse")
    # SciPy with named relation + reverse CSC
    A = sp.csr_matrix(
        ([1, 1, 1], ([0, 1, 2], [1, 2, 3])),
        shape=(4, 4),
        dtype=np.float32,
    )
    with tempfile.TemporaryDirectory() as d:
        sp_path = os.path.join(d, "sp.imps")
        Writer.from_scipy(sp_path, A, domain_name="Node", relation_name="LINK", include_csc=True)
        with Snapshot(sp_path) as snap:
            assert snap.domain("Node").from_node(0).out("LINK").out("LINK").to_list() == [2]
            assert snap.domain("Node").from_node(3).in_("LINK").in_("LINK").to_list() == [1]


def test_pyg_hetero_mock_and_bounds():
    with tempfile.TemporaryDirectory() as d:
        # Mock PyG HeteroData
        class _MockStore:
            def __init__(self, num_nodes=None, edge_index=None):
                self.num_nodes = num_nodes
                self.edge_index = edge_index

        class _MockHeteroData:
            node_types = ["Drug", "Target"]
            edge_types = [("Drug", "BINDS", "Target")]

            def __init__(self):
                self._stores = {
                    "Drug": _MockStore(num_nodes=3),
                    "Target": _MockStore(num_nodes=4),
                    ("Drug", "BINDS", "Target"): _MockStore(
                        edge_index=np.array([[0, 0, 1], [1, 2, 2]], dtype=np.int64)
                    ),
                }

            def __getitem__(self, key):
                return self._stores[key]

        pyg_path = os.path.join(d, "pyg_hetero.imps")
        Writer.from_pyg_hetero(
            pyg_path,
            _MockHeteroData(),
            node_keys={"Drug": ["ASPIRIN", "METFORMIN", "IMATINIB"], "Target": ["T0", "T1", "T2", "T3"]},
            include_csc=True,
        )
        with Snapshot(pyg_path) as snap:
            targets = snap.domain("Drug").from_key("ASPIRIN").out("BINDS").to_key_set()
            assert targets == {"T1", "T2"}
            drugs = snap.domain("Target").from_key("T2").in_("BINDS").to_key_set()
            assert drugs == {"ASPIRIN", "METFORMIN"}

            # >64 seeds rejected cleanly
            with pytest.raises(ValueError, match="at most 64"):
                snap.domain("Drug").multi_lane().from_seeds(list(range(65)))
