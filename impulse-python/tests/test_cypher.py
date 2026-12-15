"""Native C++ FFI openCypher parity tests (core#192 — legacy regex cypher.py removed)."""

import importlib
import os
import tempfile

import pytest

from impulse_graph import CompiledProgram, Snapshot, Writer, compile_cypher


@pytest.fixture
def cypher_snapshot():
    """
    Synthetic multi-domain biomedical graph for Cypher FFI parity testing:
    Domain 0: Disease (node 0)
    Domain 1: Gene (node 0, 1)
    Domain 2: Compound (node 0)

    Rel 0: DaG (Disease -> Gene): 0 -> [0, 1]
    Rel 1: GbC (Gene -> Compound): 0 -> [0], 1 -> []
    """
    with tempfile.TemporaryDirectory() as tmpdir:
        snap_path = os.path.join(tmpdir, "cypher_test.imps")
        with Writer(snap_path) as w:
            w.add_domain(0, 1, "Disease")
            w.set_domain_node_count(0, 1)
            w.add_domain(1, 1, "Gene")
            w.set_domain_node_count(1, 2)
            w.add_domain(2, 1, "Compound")
            w.set_domain_node_count(2, 1)

            w.add_relation(
                src_domain_id=0,
                tgt_domain_id=1,
                encoding_type=0,
                node_count=1,
                edge_count=2,
                section_features=0,
                row_offsets=[0, 2],
                col_indices=[0, 1],
            )
            w.add_relation(
                src_domain_id=1,
                tgt_domain_id=2,
                encoding_type=0,
                node_count=2,
                edge_count=1,
                section_features=0,
                row_offsets=[0, 1, 1],
                col_indices=[0],
            )
            w.set_metadata("relation.0.name", "DaG")
            w.set_metadata("relation.1.name", "GbC")
            w.finalize()
        yield snap_path


def test_legacy_regex_cypher_module_removed():
    from pathlib import Path
    import impulse_graph

    pkg_dir = Path(impulse_graph.__file__).resolve().parent
    assert not (pkg_dir / "cypher.py").exists()


def test_cypher_point_query_via_cpp_ffi(cypher_snapshot):
    with Snapshot(cypher_snapshot) as snap:
        query = (
            "MATCH (d:Disease)-[:DaG]->(g:Gene)-[:GbC]->(c:Compound) "
            "WHERE d.id = $diseaseId RETURN c"
        )
        results = snap.cypher(query, params={"diseaseId": 0})
        assert isinstance(results, list)
        assert results == [0]

        full = snap.imp_cypher(query, params={"diseaseId": 0})
        assert full == {"result": [0]}


def test_cypher_count_query_via_cpp_ffi(cypher_snapshot):
    with Snapshot(cypher_snapshot) as snap:
        query = (
            "MATCH (d:Disease)-[:DaG]->(g:Gene)-[:GbC]->(c:Compound) "
            "WHERE d.id = 0 RETURN count(c)"
        )
        count_res = snap.cypher(query)
        assert isinstance(count_res, int)
        assert count_res == 1

        full = snap.imp_cypher(query)
        assert full == {"count": 1}


def test_compile_cypher_returns_native_compiled_program(cypher_snapshot):
    with Snapshot(cypher_snapshot) as snap:
        query = "MATCH (d:Disease)-[:DaG]->(g:Gene) WHERE d.id = 0 RETURN g"
        prog = snap.compile_cypher(query)
        assert isinstance(prog, CompiledProgram)
        assert prog.instruction_count() > 0
        assert prog.impscm_source is not None and "(walk :fwd" in prog.impscm_source
        assert prog.execute(snap) == {"result": [0, 1]}


def test_cypher_id_func_and_catalog_override(cypher_snapshot):
    with Snapshot(cypher_snapshot) as snap:
        res = snap.cypher(
            "MATCH (d)-[:CUSTOM_REL]->(g) WHERE id(d) = 0 RETURN g",
            catalog={"CUSTOM_REL": 0},
        )
        assert set(res) == {0, 1}


def test_top_level_compile_cypher_parity(cypher_snapshot):
    with Snapshot(cypher_snapshot) as snap:
        q = "MATCH (d:Disease)-[:DaG]->(g:Gene) WHERE d.id = $src RETURN g"
        p1 = compile_cypher(q, snapshot=snap)
        p2 = snap.compile_cypher(q)
        assert p1.execute(snap, params={"src": 0}) == p2.execute(snap, params={"src": 0}) == {"result": [0, 1]}
